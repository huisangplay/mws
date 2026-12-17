#define TOML_HEADER_ONLY 0
#define TOML_IMPLEMENTATION 0
#define CURL_STATICLIB 1

#include <curl/curl.h>

#include <toml++/toml.hpp>

#include "mws_static_bridge.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace {

struct HttpSessionImpl {
    CURL* curl = nullptr;
    std::string unix_socket;
    std::vector<std::string> header_storage;
    std::vector<curl_slist*> slists;
    int idle = 0;
    int created = 0;
    int reused = 0;
    int closed = 0;

    HttpSessionImpl() {
        curl = curl_easy_init();
        if (!curl) return;
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    }

    ~HttpSessionImpl() {
        for (auto* list : slists) curl_slist_free_all(list);
        if (curl) curl_easy_cleanup(curl);
    }
};

void set_result_error(mws_http_result* result, const char* message) {
  if (!result) return;
  result->error[0] = '\0';
  if (!message || !*message) message = "请求失败";
  const size_t len = std::strlen(message);
  const size_t copy_len = std::min(len, sizeof(result->error) - 1);
  std::memcpy(result->error, message, copy_len);
  result->error[copy_len] = '\0';
}

size_t write_cb(char* data, size_t size, size_t nmemb, void* userdata) {
    auto* req = static_cast<const mws_http_request*>(userdata);
    if (!req || !req->on_write || !req->userdata) return 0;
    return req->on_write(req->userdata, data, size * nmemb);
}

size_t header_cb(char* buffer, size_t size, size_t nitems, void* userdata) {
    auto* req = static_cast<const mws_http_request*>(userdata);
    if (!req || !req->on_header || !req->userdata) return 0;
    const size_t len = size * nitems;
    std::string line(buffer, len);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
        line.pop_back();
    }
    // 大小写不敏感；用 token 判定，兼容 "keep-alive, close" 并避免误判 "xclose"。
    auto ascii_lower = [](char c) {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    };
    auto equals_icase = [&](const std::string& text, size_t pos,
                            const char* expected, size_t expected_len) {
        if (pos + expected_len > text.size()) return false;
        for (size_t i = 0; i < expected_len; ++i) {
            if (ascii_lower(text[pos + i]) != expected[i]) return false;
        }
        return true;
    };
    auto has_close_token = [&](const std::string& value) {
        size_t begin = 0;
        while (begin < value.size()) {
            while (begin < value.size() &&
                   (value[begin] == ' ' || value[begin] == '\t')) ++begin;
            size_t end = begin;
            while (end < value.size() && value[end] != ',' &&
                   value[end] != ' ' && value[end] != '\t') ++end;
            if (equals_icase(value, begin, "close", 5)) return true;
            begin = end;
            while (begin < value.size() && value[begin] != ',') ++begin;
            if (begin < value.size()) ++begin;
        }
        return false;
    };
    if (line.size() >= 10 && equals_icase(line, 0, "connection", 10)) {
        const auto pos = line.find(':');
        if (pos != std::string::npos) {
            const std::string value = line.substr(pos + 1);
            if (has_close_token(value)) req->server_closed = 1;
        }
    }
    return static_cast<size_t>(req->on_header(req->userdata, buffer, len));
}

int socket_cb(void* userdata, curl_socket_t fd, curlsocktype, curl_sockaddr*) {
    auto* req = static_cast<const mws_http_request*>(userdata);
    if (req && req->on_socket && req->userdata) {
        req->on_socket(req->userdata, static_cast<uintptr_t>(fd));
    }
    return CURL_SOCKOPT_OK;
}

std::string flatten_key(const toml::key& key) {
    // toml::key 是单个键名（不是路径容器）—— 之前的逐字符拼接会把
    // "server" 拆成 "s.e.r.v.e.r"。
    return std::string(key.str());
}

std::string scalar_to_string(const toml::node& node) {
    if (const auto* v = node.as<std::string>()) return v->get();
    if (const auto* v = node.as<bool>()) return v->get() ? "true" : "false";
    if (const auto* v = node.as<int64_t>()) return std::to_string(v->get());
    if (const auto* v = node.as<double>()) {
        char buf[64] = {};
        std::snprintf(buf, sizeof(buf), "%.17g", v->get());
        return buf;
    }
    if (const auto* v = node.as<toml::date>()) {
        std::ostringstream os; os << *v; return os.str();
    }
    if (const auto* v = node.as<toml::time>()) {
        std::ostringstream os; os << *v; return os.str();
    }
    if (const auto* v = node.as<toml::date_time>()) {
        std::ostringstream os; os << *v; return os.str();
    }
    return {};
}

void flatten_table(const toml::table& table, const std::string& prefix,
                   std::vector<std::pair<std::string, std::string>>& out) {
    table.for_each([&](const toml::key& key, const toml::node& node) {
        const std::string full =
            prefix.empty() ? flatten_key(key) : prefix + "." + flatten_key(key);
        if (const auto* child = node.as_table()) {
            flatten_table(*child, full, out);
        } else if (const auto* array = node.as_array()) {
            std::string value;
            for (const auto& item : *array) {
                if (!value.empty()) value += ',';
                value += scalar_to_string(item);
            }
            out.emplace_back(full, std::move(value));
        } else {
            out.emplace_back(full, scalar_to_string(node));
        }
    });
}

struct TomlStorage {
    std::vector<std::string> values;
};

void set_toml_error(char** error, const char* message) {
    if (!error) return;
    *error = nullptr;
    if (!message) return;
    const size_t len = std::strlen(message) + 1;
    auto* buf = static_cast<char*>(std::malloc(len));
    if (!buf) return;
    std::memcpy(buf, message, len);
    *error = buf;
}

}  // namespace

extern "C" {

struct mws_http_session* mws_http_session_create(void) {
    return reinterpret_cast<mws_http_session*>(new (std::nothrow) HttpSessionImpl());
}

void mws_http_session_destroy(struct mws_http_session* session) {
    delete reinterpret_cast<HttpSessionImpl*>(session);
}

int mws_http_perform(struct mws_http_session* session,
                     const struct mws_http_request* request,
                     struct mws_http_result* result) {
    if (!session || !request || !result) return 0;
    auto* impl = reinterpret_cast<HttpSessionImpl*>(session);
    if (!impl->curl) {
        set_result_error(result, "libcurl 初始化失败");
        return 0;
    }

    result->status = 0;
    result->ok = 0;
    result->error[0] = '\0';
    request->server_closed = 0;

    for (auto* list : impl->slists) curl_slist_free_all(list);
    impl->slists.clear();
    impl->header_storage.clear();

    curl_easy_reset(impl->curl);
    curl_easy_setopt(impl->curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(impl->curl, CURLOPT_FAILONERROR, 0L);
    curl_easy_setopt(impl->curl, CURLOPT_FOLLOWLOCATION, 0L);
    // 保留调用方传入的原始 path，不让 libcurl 折叠 "../"。
    curl_easy_setopt(impl->curl, CURLOPT_PATH_AS_IS, 1L);
    // CUSTOMREQUEST=HEAD 时 libcurl 仍按有 body 的响应处理，会卡到超时。
    if (request->method && std::strcmp(request->method, "HEAD") == 0) {
        curl_easy_setopt(impl->curl, CURLOPT_NOBODY, 1L);
    }
    curl_easy_setopt(impl->curl, CURLOPT_CUSTOMREQUEST, request->method);
    curl_easy_setopt(impl->curl, CURLOPT_URL, request->url);
    curl_easy_setopt(impl->curl, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(impl->curl, CURLOPT_WRITEDATA, request);
    curl_easy_setopt(impl->curl, CURLOPT_HEADERFUNCTION, header_cb);
    curl_easy_setopt(impl->curl, CURLOPT_HEADERDATA, request);
    curl_easy_setopt(impl->curl, CURLOPT_SOCKOPTFUNCTION, socket_cb);
    curl_easy_setopt(impl->curl, CURLOPT_SOCKOPTDATA, request);
    curl_easy_setopt(impl->curl, CURLOPT_TIMEOUT_MS, request->timeout_ms);
    curl_easy_setopt(impl->curl, CURLOPT_CONNECTTIMEOUT_MS,
                     request->connect_timeout_ms);
    // 流式请求用「低速率」判定读空闲，不受总下载时长限制。
    if (request->idle_timeout_ms > 0) {
        curl_easy_setopt(impl->curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
        curl_easy_setopt(impl->curl, CURLOPT_LOW_SPEED_TIME,
                         (request->idle_timeout_ms + 999) / 1000L);
    } else {
        curl_easy_setopt(impl->curl, CURLOPT_LOW_SPEED_LIMIT, 0L);
        curl_easy_setopt(impl->curl, CURLOPT_LOW_SPEED_TIME, 0L);
    }
    if (request->accept_encoding && *request->accept_encoding) {
        curl_easy_setopt(impl->curl, CURLOPT_ACCEPT_ENCODING,
                         request->accept_encoding);
    }

    if (request->body && request->body_len) {
        curl_easy_setopt(impl->curl, CURLOPT_POSTFIELDS, request->body);
        curl_easy_setopt(impl->curl, CURLOPT_POSTFIELDSIZE_LARGE,
                         static_cast<curl_off_t>(request->body_len));
    }

    curl_slist* headers = nullptr;
    for (size_t i = 0; i < request->header_count; ++i) {
        std::string item(request->headers[i].name);
        if (request->accept_encoding && *request->accept_encoding &&
            item == "accept-encoding") {
            continue;
        }
        item += ": ";
        item += request->headers[i].value;
        impl->header_storage.push_back(std::move(item));
        headers =
            curl_slist_append(headers, impl->header_storage.back().c_str());
    }
    if (request->keep_alive) {
        impl->header_storage.emplace_back("Connection: keep-alive");
    } else {
        impl->header_storage.emplace_back("Connection: close");
    }
    headers = curl_slist_append(headers, impl->header_storage.back().c_str());
    impl->slists.push_back(headers);
    curl_easy_setopt(impl->curl, CURLOPT_HTTPHEADER, headers);

    if (request->proxy && *request->proxy) {
        curl_easy_setopt(impl->curl, CURLOPT_PROXY, request->proxy);
        curl_easy_setopt(impl->curl, CURLOPT_HTTPPROXYTUNNEL, 1L);
    } else {
        curl_easy_setopt(impl->curl, CURLOPT_PROXY, "");
        curl_easy_setopt(impl->curl, CURLOPT_HTTPPROXYTUNNEL, 0L);
    }
    if (request->unix_socket && *request->unix_socket) {
        curl_easy_setopt(impl->curl, CURLOPT_UNIX_SOCKET_PATH, request->unix_socket);
    }

    curl_easy_setopt(impl->curl, CURLOPT_FRESH_CONNECT, 0L);
    curl_easy_setopt(impl->curl, CURLOPT_FORBID_REUSE, request->keep_alive ? 0L : 1L);

    const CURLcode code = curl_easy_perform(impl->curl);
    if (code != CURLE_OK) {
        set_result_error(result, curl_easy_strerror(code));
        impl->idle = 0;
        return 0;
    }

    long status = 0;
    curl_easy_getinfo(impl->curl, CURLINFO_RESPONSE_CODE, &status);
    result->status = status;
    result->ok = 1;
    if (request->keep_alive) {
        const bool reused = impl->idle != 0 && !request->server_closed;
        if (reused) {
            ++impl->reused;
        } else {
            ++impl->created;
        }
        impl->idle = request->server_closed ? 0 : 1;
    } else {
        impl->idle = 0;
    }
    return 1;
}

void mws_http_stats(const struct mws_http_session* session,
                    int* idle, int* created, int* reused, int* closed) {
    auto* impl = reinterpret_cast<const HttpSessionImpl*>(session);
    if (!impl) return;
    if (idle) *idle = impl->idle;
    if (created) *created = impl->created;
    if (reused) *reused = impl->reused;
    if (closed) *closed = impl->closed;
}

int mws_toml_flatten(const char* data, size_t len,
                     struct mws_toml_pair** pairs, int* count,
                     char** error) {
    if (!pairs || !count) return 0;
    *pairs = nullptr;
    *count = 0;
    if (error) *error = nullptr;

    try {
        auto result = toml::parse(std::string_view(data, len), "config.toml");
        std::vector<std::pair<std::string, std::string>> flat;
        flatten_table(result, "", flat);
        auto* storage = new TomlStorage();
        storage->values.reserve(flat.size() * 2);
        auto* out = static_cast<mws_toml_pair*>(
            std::calloc(flat.empty() ? 1 : flat.size() + 1, sizeof(mws_toml_pair)));
        if (!out) { delete storage; return 0; }
        for (size_t i = 0; i < flat.size(); ++i) {
            storage->values.push_back(flat[i].first);
            storage->values.push_back(flat[i].second);
            out[i].key = storage->values[i * 2].c_str();
            out[i].value = storage->values[i * 2 + 1].c_str();
        }
        out[flat.size()].key = reinterpret_cast<const char*>(storage);
        out[flat.size()].value = nullptr;
        *pairs = out;
        *count = static_cast<int>(flat.size());
        return 1;
    } catch (const std::exception& e) {
        set_toml_error(error, e.what());
        return 0;
    } catch (...) {
        set_toml_error(error, "TOML 解析失败");
        return 0;
    }
}

void mws_toml_pairs_free(struct mws_toml_pair* pairs, int count) {
    if (!pairs) return;
    delete reinterpret_cast<TomlStorage*>(const_cast<char*>(pairs[count].key));
    std::free(pairs);
}

void mws_toml_error_free(char* error) { std::free(error); }

}  // extern "C"
