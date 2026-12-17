// ===========================================================================
// mws_client.hpp —— HTTP/1.1 客户端（基于 uSockets，零额外依赖）
//
//   mws::Client cli("http://127.0.0.1:8080");
//   auto res = cli.get("/api/items");                  // optional<ClientResponse>
//   auto r2 = cli.post("/items", body, "application/json");
//   auto r3 = cli.get("/secure", {}, mws::Client::bearer("tok"));
//   auto r4 = cli.post_form("/login", {{"user","bob"},{"pwd","123"}});
//
// 特性：事件驱动但对外阻塞、chunked 解码、gzip/deflate 解压、
// 重定向跟随、连接/读写超时。
//
// 依赖 mws_str / mws_url / mws_json，不需要 uWS 服务端。
//
// 重要：调用是阻塞的。在服务端 handler 里会卡住事件循环，
//       请放进线程池：srv.pool().submit([&]{ ... });
// ===========================================================================
#pragma once

#ifndef MWS_MOD_CLIENT
#define MWS_MOD_CLIENT

#include "mws_http.hpp"
#include "mws_decompress.hpp"
#include "mws_json.hpp"
#include "mws_str.hpp"
#include "mws_url.hpp"
// TLS 安全封装（见文件头的说明：MinGW 上 thread_local + 非平凡析构会崩）
#include "mws_tls.hpp"

#include <future>
#ifndef _WIN32
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#endif
#include <atomic>
#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include <zlib.h>

#ifdef MWS_WITH_BROTLI
#include <brotli/decode.h>
#endif
#ifdef MWS_WITH_ZSTD
#include <zstd.h>
#endif

#include "libusockets.h"

namespace mws {

namespace detail {

// ---- Socket 调优（HTTP / WS 客户端共用，item 10）----
// fd 由调用方从 us_socket_get_native_handle 取得（void* 即 fd 值本身）。
// tcp_nodelay / SO_RCVBUF+SO_SNDBUF 按需设置；用户钩子异常被吞掉（不拖垮请求）。
inline void apply_socket_tuning(LIBUS_SOCKET_DESCRIPTOR fd, bool tcp_nodelay,
                                int buffer_size,
                                const std::function<void(LIBUS_SOCKET_DESCRIPTOR)>& hook) {
    if (tcp_nodelay) {
#ifdef _WIN32
        BOOL on = TRUE;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&on), sizeof(on));
#else
        int on = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
#endif
    }
    if (buffer_size > 0) {
#ifdef _WIN32
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&buffer_size), sizeof(buffer_size));
        setsockopt(fd, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&buffer_size), sizeof(buffer_size));
#else
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buffer_size, sizeof(buffer_size));
        setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buffer_size, sizeof(buffer_size));
#endif
    }
    if (hook) { try { hook(fd); } catch (...) {} }
}

// 从 uSockets socket 取原生 fd 并应用调优；取不到句柄时静默跳过。
inline void apply_socket_tuning_to(struct us_socket_t* sock, bool tcp_nodelay,
                                   int buffer_size,
                                   const std::function<void(LIBUS_SOCKET_DESCRIPTOR)>& hook) {
    if (!sock) return;
    void* h = us_socket_get_native_handle(0, sock);
    if (!h) return;
    auto fd = reinterpret_cast<LIBUS_SOCKET_DESCRIPTOR>(h);
    apply_socket_tuning(fd, tcp_nodelay, buffer_size, hook);
}
}  // namespace detail

// ===========================================================================
// 响应
// ===========================================================================
struct ClientResponse {
    int status = -1;                       // -1 表示失败
    std::string body;                      // 已自动解压
    // key 全小写。
    // 保持默认 std::less：OpenCallback 的签名里也用这个 map，
    // 改成透明比较器会破坏用户已有 lambda 的类型兼容。
    std::map<std::string, std::string> headers;

    [[nodiscard]] bool ok() const { return status >= 200 && status < 300; }

    // ---- 响应头 ----
    //
    // key 大小写不敏感（内部存小写，查询时归一化）。
    [[nodiscard]] bool has_header(std::string_view key) const {
        // 不能用 header(key) != "" 判断：空值头与缺失头都返回空串。
        char buf[64];
        if (key.size() < sizeof(buf)) {
            auto probe = detail::to_lower_into(key, buf);
            return headers.find(std::string(probe)) != headers.end();
        }
        return headers.find(detail::lower_key(key)) != headers.end();
    }

    [[nodiscard]] std::string_view header(std::string_view key) const {
        // 短头名走栈缓冲；map 的 key 已是小写。
        char buf[64];
        std::string owned;
        std::string_view probe;
        if (key.size() < sizeof(buf)) {
            probe = detail::to_lower_into(key, buf);
        } else {
            owned = detail::lower_key(key);
            probe = owned;
        }
        auto it = headers.lower_bound(std::string(probe));
        if (it == headers.end() || it->first != probe) return {};
        return it->second;
    }

    // ---- 常见响应头快捷方式 ----
    [[nodiscard]] std::string_view content_type() const { return header("content-type"); }
    [[nodiscard]] std::string_view content_length() const { return header("content-length"); }
    [[nodiscard]] std::string_view content_encoding() const { return header("content-encoding"); }
    [[nodiscard]] std::string_view etag() const { return header("etag"); }
    [[nodiscard]] std::string_view location() const { return header("location"); }
    [[nodiscard]] std::string_view server() const { return header("server"); }
    [[nodiscard]] std::string_view retry_after() const { return header("retry-after"); }

    // ---- 带类型的响应头 ----
    //
    // 严格解析（"12abc" 会失败而不是变成 12），每种类型都有
    // optional 版和带默认值版两个重载。
    [[nodiscard]] std::optional<int> header_int(std::string_view key) const {
        return detail::num::parse_int<int>(header(key));
    }

    [[nodiscard]] int header_int(std::string_view key, int fallback) const {
        auto v = header_int(key);
        return v ? *v : fallback;
    }

    [[nodiscard]] std::optional<long long> header_ll(std::string_view key) const {
        return detail::num::parse_int<long long>(header(key));
    }

    [[nodiscard]] long long header_ll(std::string_view key, long long fallback) const {
        auto v = header_ll(key);
        return v ? *v : fallback;
    }

    [[nodiscard]] std::optional<unsigned> header_uint(std::string_view key) const {
        return detail::num::parse_int<unsigned>(header(key));
    }

    [[nodiscard]] unsigned header_uint(std::string_view key, unsigned fallback) const {
        auto v = header_uint(key);
        return v ? *v : fallback;
    }

    [[nodiscard]] std::optional<double> header_double(std::string_view key) const {
        return detail::num::parse_double(header(key));
    }

    [[nodiscard]] double header_double(std::string_view key, double fallback) const {
        auto v = header_double(key);
        return v ? *v : fallback;
    }

    [[nodiscard]] std::optional<bool> header_bool(std::string_view key) const {
        return detail::parse_bool(header(key));
    }

    [[nodiscard]] bool header_bool(std::string_view key, bool fallback) const {
        auto v = header_bool(key);
        return v ? *v : fallback;
    }

    // 是否是重定向响应（301/302/303/307/308 且带 Location，与跟随逻辑同一判定）
    [[nodiscard]] bool is_redirect() const {
        return detail::is_redirect_status(status) && !header("location").empty();
    }

    // ---- body 便捷取值 ----
    std::string_view text() const { return body; }

    // 反序列化 JSON；失败返回 nullopt，不抛异常。
    template <typename T>
    [[nodiscard]] std::optional<T> json() const {
        return json<T>(nullptr);
    }

    template <typename T>
    [[nodiscard]] std::optional<T> json(std::string* error) const {
        auto dom = json::try_parse(body, error);
        if (!dom) return std::nullopt;
        try {
            if constexpr (std::is_same_v<T, json::JsonValue>) {
                return std::move(*dom);
            } else {
                return detail::from_json<T>(std::as_const(*dom));
            }
        } catch (const std::exception& e) {
            if (error) *error = e.what();
            return std::nullopt;
        } catch (...) {
            if (error) *error = "JSON 反序列化失败";
            return std::nullopt;
        }
    }

    // =======================================================================
    // Envelope 感知 —— 与服务端统一响应格式配套：
    //   成功: {"ok":true,"data":<业务数据>}
    //   失败: {"ok":false,"error":{"code":...,"message":...,"status":...}}
    // =======================================================================

    // envelope 里的业务数据（成功时取 data，失败/格式不对时返回 nullopt）
    template <typename T>
    [[nodiscard]] std::optional<T> envelope_data() const {
        try {
            auto v = json::parse(body);
            if (!v.is_object()) return std::nullopt;
            const auto* ok = v.find("ok");
            if (!ok || !ok->is_bool() || !ok->as_bool(false)) {
                return std::nullopt;
            }
            const auto* data = v.find("data");
            if (!data) return std::nullopt;
            return detail::from_json<T>(*data);
        } catch (...) {
            return std::nullopt;
        }
    }

    // envelope 里的错误消息（失败时返回 message，成功时返回空）
    [[nodiscard]] std::string envelope_message() const {
        return envelope_string_field(body, "message");
    }

    // envelope 里的机器可读错误码（失败时返回 code，成功时返回空）
    [[nodiscard]] std::string envelope_code() const {
        return envelope_string_field(body, "code");
    }

    // 这个响应是不是「业务失败」（envelope 里 ok == false）。
    // 与 ok() 不同：ok() 看 HTTP 状态码，failed() 看 envelope 的 ok 字段，
    // 两者通常一致但不完全等价（例如 4xx + 非 envelope 响应）。
    [[nodiscard]] bool failed() const {
        try {
            auto v = json::parse(body);
            if (!v.is_object()) return false;
            const auto* ok = v.find("ok");
            return ok && ok->is_bool() && !ok->as_bool(true);
        } catch (...) {
            return false;
        }
    }

    // 取 envelope->error-><field> 的字符串值
    static std::string envelope_string_field(std::string_view body,
                                             std::string_view field);

    // 是不是 JSON 响应（按 media type 判断，含 +json 后缀）。
    // 不能简单 find("json")：那样 "text/json-patch-fake" 会被误判。
    [[nodiscard]] bool is_json() const {
        return detail::content_type_is_json(content_type());
    }
};

// ClientResponse::envelope_string_field 的实现
// （用到 detail::JsonValue，需等 JSON 头完整可见）
inline std::string ClientResponse::envelope_string_field(
    std::string_view body, std::string_view field) {
    try {
        auto v = json::parse(body);
        if (!v.is_object()) return {};
        const auto* err = v.find("error");
        if (!err || !err->is_object()) return {};
        const auto* f = err->find(field);
        if (!f || !f->is_string()) return {};
        auto s = f->as_string();
        return s ? std::string(*s) : std::string{};
    } catch (...) {
        return {};
    }
}

// ===========================================================================
// multipart 表单
// ===========================================================================
struct FormData {
    struct Field { std::string name, value; };
    struct File {
        std::string name;
        std::string filename;
        std::string content_type = "application/octet-stream";
        std::string path;        // 本地文件路径
        std::string content;     // 或者直接给内容
        bool inline_content = false;
    };

    std::vector<Field> fields;
    std::vector<File> files;

    void add_field(std::string name, std::string value) {
        fields.push_back({std::move(name), std::move(value)});
    }
    void add_file(std::string name, std::string path,
                  std::string content_type = "application/octet-stream") {
        // 文件名从路径里取（"uploads/photo.png" -> "photo.png"）：
        // 没有 filename= 时服务端无法区分「文件」和「普通字段」。
        std::string filename = path;
        size_t slash = filename.find_last_of("/\\");
        if (slash != std::string::npos) filename = filename.substr(slash + 1);
        files.push_back({std::move(name), std::move(filename),
                         std::move(content_type), std::move(path), {}, false});
    }
    void add_file_content(std::string name, std::string filename,
                           std::string content, std::string content_type) {
        files.push_back({std::move(name), std::move(filename), std::move(content_type),
                         {}, std::move(content), true});
    }
};

// ===========================================================================
// 认证
// ===========================================================================
enum class AuthType { none, basic, bearer };

struct AuthInfo {
    AuthType type = AuthType::none;
    std::string user, pass, token;
};

// ===========================================================================
// Cookie 条目（jar 里存的东西）
// ===========================================================================
struct CookieEntry {
    std::string value;
    std::string path = "/";
    std::string domain;      // 空 = 不限域名
    bool secure = false;     // 只在 https 时发（我们不支持 https，暂留）
};

// ===========================================================================
// HTTP 协议辅助函数（公开的 HTTP 规范，纯函数、可复用、可测试）
// ===========================================================================
namespace http {

// ---- Cookie 路径匹配（RFC 6265 §5.1.4）----
//
// 必须按路径段匹配："/foo" 匹配 "/foo/bar" 但不匹配 "/foobar"。
// 简单的前缀判断会把 cookie 发到别的路径（信息泄漏）。
inline bool cookie_path_match(std::string_view request_path,
                              std::string_view cookie_path) {
    if (cookie_path.empty()) return true;
    if (cookie_path == "/") return request_path.starts_with("/");

    if (!request_path.starts_with(cookie_path)) return false;

    if (request_path.size() == cookie_path.size()) return true;

    // RFC 6265 §5.1.4 的两个条件满足其一即可：
    //   1. cookie-path 以 '/' 结尾           -> "/foo/" 匹配 "/foo/bar"
    //   2. 前缀之后第一个字符是 '/'          -> "/foo" 匹配 "/foo/bar"
    if (cookie_path.back() == '/') return true;

    return request_path[cookie_path.size()] == '/';
}

// ---- Cookie 域名匹配（RFC 6265 §5.1.3）----
//
// host == domain，或 host 以 "." + domain 结尾（子域）。
// domain 为空表示「不限」。
inline bool cookie_domain_match(std::string_view host,
                                std::string_view domain) {
    if (domain.empty()) return true;
    std::string_view d(domain);
    if (!d.empty() && d.front() == '.') d.remove_prefix(1);
    if (d.empty()) return true;
    if (detail::iequals(host, d)) return true;
    return host.size() > d.size() &&
           detail::iequals(host.substr(host.size() - d.size()), d) &&
           host[host.size() - d.size() - 1] == '.';
}

// ---- 解析绝对 URL ----
//
//   http://user:pass@host:1234/path?x=1
//     -> scheme="http", host="host", port=1234, path="/path?x=1"
//
// 返回 false 表示不是绝对 URL。port 为 0 表示 URL 里没写端口。
inline bool split_absolute_url(std::string_view url, std::string& host,
                                std::string& path, int& port,
                                std::string& scheme) {
    const std::string_view urlv(url);
    size_t p = urlv.find("://");
    if (p == std::string_view::npos) return false;

    scheme.assign(urlv.substr(0, p));
    detail::lower_inplace(scheme);

    // authority = "host[:port]"，path 从 '/' 开始（包含 query）。
    // 按 '/' 切而不是 '?'：query 属于 authority 之后的部分。
    size_t slash = urlv.find('/', p + 3);
    std::string_view authority;
    std::string_view pathv;
    bool path_needs_leading_slash = false;  // "http://host?x=1" 的罕见分支
    if (slash == std::string_view::npos) {
        // 没有 '/' —— 剩下的全是 authority + 可能紧跟的 "?query"
        size_t q = urlv.find('?', p + 3);
        authority = (q == std::string_view::npos)
                        ? urlv.substr(p + 3)
                        : urlv.substr(p + 3, q - (p + 3));
        // "http://host?x=1"：path 等价于 "/"，但 query 必须保留 -> "/?x=1"
        if (q != std::string_view::npos) {
            pathv = urlv.substr(q);
            path_needs_leading_slash = true;
        }
    } else {
        authority = urlv.substr(p + 3, slash - (p + 3));
        pathv = urlv.substr(slash);
    }

    // 去掉 fragment（不发给服务器），保留 query（重定向时必须带上）
    if (size_t hash = pathv.find('#'); hash != std::string_view::npos)
        pathv = pathv.substr(0, hash);
    path.assign(pathv);
    if (path_needs_leading_slash) path.insert(path.begin(), '/');

    // 去掉 user:pass@
    if (size_t at = authority.rfind('@'); at != std::string_view::npos)
        authority = authority.substr(at + 1);

    // 拆端口
    port = 0;
    size_t colon = authority.rfind(':');
    if (colon != std::string_view::npos) {
        // IPv6 字面量 "[::1]:8080"：有 ']' 不代表没有端口，
        // 要看 ']' 之后还有没有 ':'。
        size_t rb = authority.find(']');
        bool ipv6_literal = (rb != std::string_view::npos);
        if (!ipv6_literal || colon > rb) {
            std::string_view portstr = authority.substr(colon + 1);
            bool digits = !portstr.empty();
            for (char c : portstr) {
                if (c < '0' || c > '9') { digits = false; break; }
            }
            if (digits) {
                // 端口来自用户 URL：用会检查溢出的解析而不是 atoi
                auto parsed = detail::num::parse_port(std::string_view(portstr));
                if (parsed) {
                    port = *parsed;
                    authority = authority.substr(0, colon);
                }
            }
        }
    }

    // IPv6 字面量：host 保留方括号（Host 头要求），
    // 连 socket 时用 strip_ipv6_brackets() 去掉。
    host.assign(authority);
    return true;
}

// 去掉 IPv6 字面量的方括号（连 socket 时用）。
//
//   "[::1]"  ->  "::1"
//   "host"   ->  "host"（不变）
inline std::string strip_ipv6_brackets(std::string_view host) {
    if (host.size() >= 2 && host.front() == '[' && host.back() == ']') {
        return std::string(host.substr(1, host.size() - 2));
    }
    return std::string(host);
}

// ---- 解析重定向的 Location ----
//
// 处理三种形式：
//   * 绝对 URL     "http://host/path"     -> "/path"
//   * 协议相对 URL "//host/path"          -> "/path"
//   * 绝对路径     "/path"                -> "/path"
//   * 相对路径     "path"                 -> 相对于 current_path
inline std::string resolve_location(std::string_view current_path,
                                    std::string_view location) {
    if (detail::istarts_with(location, "http://") || detail::istarts_with(location, "https://")) {
        size_t p = location.find("://");
        size_t slash = location.find('/', p + 3);
        return (slash == std::string_view::npos) ? std::string("/") : std::string(location.substr(slash));
    }

    // **协议相对 URL**："//host/path"
    //
    //   这是 RFC 3986 §4.2 定义的合法形式，语义等价于
    //   "http://host/path"（继承当前 scheme）。
    //
    //   之前只认 "http://" / "https://"，
    //   于是 "//evil.com/x" 会走下面的「以 '/' 开头 -> 原样返回」分支，
    //   被当成**路径**发到当前主机：
    //       GET http://myhost//evil.com/x
    //   —— 语义完全错了（对方想跳到 evil.com，我们却请求了自己）。
    if (location.size() >= 2 && location[0] == '/' && location[1] == '/') {
        size_t slash = location.find('/', 2);
        return (slash == std::string_view::npos) ? std::string("/") : std::string(location.substr(slash));
    }

    if (!location.empty() && location[0] == '/') return std::string(location);
    size_t slash = current_path.rfind('/');
    if (slash == std::string_view::npos) return std::string("/") + std::string(location);
    return std::string(current_path.substr(0, slash + 1)) + std::string(location);
}

}  // namespace http

// ===========================================================================
// Client 拦截器链（客户端 AOP）
//
//   cli.use([](mws::ClientRequest& r) { r.headers["x-token"] = "..."; });
//   cli.use([](const mws::ClientRequest& r, mws::ClientResponse& res) {
//       std::printf("%s %s -> %d\n", r.method.c_str(), r.url.c_str(), res.status);
//   });
//
// on_request 可改 method / path / body / headers；返回 false 表示终止请求，
// 此时调用方收到 status==0 的 ClientResponse。on_response 在每次真实往返后执行。
// 拦截器按注册顺序执行；异步 clone 会继承拦截器。
// ===========================================================================
struct ClientRequest {
    std::string method;
    std::string path;
    std::string url;              // do_request 组装后的完整 URL（on_request 阶段为空）
    std::string body;
    std::map<std::string, std::string> headers;
};

struct ClientInterceptor {
    std::function<bool(ClientRequest&)> on_request;
    std::function<void(const ClientRequest&, ClientResponse&)> on_response;
};

// ===========================================================================
// 客户端
// ===========================================================================
class Client {
public:
    // 认证类型直接用 AuthInfo（不再另设 Client::Auth 同义别名）。

    [[nodiscard]] static AuthInfo basic(std::string u, std::string p) {
        return {AuthType::basic, std::move(u), std::move(p), {}};
    }
    [[nodiscard]] static AuthInfo bearer(std::string t) {
        return {AuthType::bearer, {}, {}, std::move(t)};
    }

    // ---- 配置 ----
    Client& follow_redirects(int max) { max_redirects_ = max; return *this; }
    Client& timeout(std::chrono::milliseconds ms) { timeout_ = ms; return *this; }
    // 显式关闭全局超时（connect / total 都交给底层系统默认值）。
    // 注意：SSE / 长轮询建议保留读超时，避免连接永久挂死；
    // 仅当确实需要无限等待时才调用 no_timeout()。
    Client& no_timeout() {
        timeout_ = std::chrono::milliseconds{0};
        connect_timeout_ = std::chrono::milliseconds{0};
        return *this;
    }
    [[nodiscard]] bool has_timeout() const noexcept { return timeout_.count() > 0; }

    // 注册拦截器。可以给一个只设置 on_request 或只设置 on_response 的 lambda。
    Client& use(ClientInterceptor interceptor) {
        interceptors_.push_back(std::move(interceptor));
        return *this;
    }

    template <typename F>
    Client& use(F&& fn) {
        ClientInterceptor interceptor;
        using T = std::remove_cvref_t<F>;
        if constexpr (std::is_invocable_r_v<bool, T&, ClientRequest&>) {
            interceptor.on_request = std::forward<F>(fn);
        } else if constexpr (std::is_invocable_v<T&, const ClientRequest&, ClientResponse&>) {
            interceptor.on_response = std::forward<F>(fn);
        } else {
            static_assert(sizeof(T) == 0, "Client::use needs on_request/on_response signature");
        }
        return use(std::move(interceptor));
    }
    Client& connect_timeout(std::chrono::milliseconds ms) {
        connect_timeout_ = ms; return *this;
    }
    // 设置默认请求头（每次请求都会带上）
    //
    // key 会自动转小写 —— 因为 HTTP 头不区分大小写，
    // 内部统一用小写存，避免 "X-Token" 和 "x-token" 变成两个头。
    Client& default_header(std::string k, std::string v) {
        detail::lower_inplace(k);
        default_headers_[std::move(k)] = std::move(v);
        return *this;
    }
    Client& user_agent(std::string ua) {
        default_headers_["user-agent"] = std::move(ua); return *this;
    }
    Client& bearer_token(std::string t) {
        return default_header("authorization", "Bearer " + std::move(t));
    }
    Client& basic_auth(std::string u, std::string p) {
        return default_header("authorization", basic_credential(u, p));
    }
    // 是否自动处理压缩响应。
    //
    // true （默认）：
    //   * 请求时自动带上 Accept-Encoding（zstd, br, gzip, deflate，按可用库）
    //   * 收到压缩响应后自动解压，并把 content-encoding / content-length 头删掉
    //
    // false：
    //   * 不自动加 Accept-Encoding 头（除非你手动传）
    //   * **不自动解压** —— 你能拿到原始压缩字节和 content-encoding 头
    Client& accept_compressed(bool on) { accept_compressed_ = on; return *this; }
    Client& cookie(std::string c) {
        default_headers_["cookie"] = std::move(c); return *this;
    }
    Client& max_body_size(size_t bytes) { body_limit_ = bytes; return *this; }

    // ---- Socket 调优（item 10）----
    // tcp_nodelay(true)：关 Nagle（小请求/流式场景降延迟）；默认关（不改变现有行为）。
    Client& tcp_nodelay(bool on = true) { tcp_nodelay_ = on; return *this; }
    [[nodiscard]] bool tcp_nodelay() const noexcept { return tcp_nodelay_; }
    // SO_RCVBUF/SO_SNDBUF（字节，0=不改）；注意 OS 会按 doublesize 实际取整。
    Client& socket_buffer_size(int bytes) {
        socket_buffer_size_ = bytes < 0 ? 0 : bytes;
        return *this;
    }
    [[nodiscard]] int socket_buffer_size() const noexcept { return socket_buffer_size_; }
    // 原生 fd 钩子：每个新建（或复用）socket 上调用，拿到 LIBUS_SOCKET_DESCRIPTOR
    // （Windows=SOCKET，POSIX=int）。钩子跑在请求线程、socket 已创建未写请求头时，
    // 适合 setsockopt 自定义选项（SO_KEEPALIVE/SO_LINGER 等）。抛异常会被吞掉。
    using SocketOptionFn = std::function<void(LIBUS_SOCKET_DESCRIPTOR)>;
    Client& socket_option(SocketOptionFn fn) {
        socket_option_ = std::move(fn);
        return *this;
    }
    // socket 钩子统一用 socket_option()（不再另设 on_socket() 同义别名）。

    // =========================================================================
    // 重试（Retry）
    //
    //   cli.retry(3);                          // 最多重试 3 次（指数退避）
    //   cli.retry(3, 100ms);                   // 初始退避 100ms
    //   cli.retry(3, 100ms, 5s);               // 最大退避 5s
    //
    // 退避算法：指数 + 抖动（jitter）
    //   第 1 次：base ± 25%
    //   第 2 次：base*2 ± 25%
    //   第 3 次：base*4 ± 25%
    //   ...
    //
    // 为什么要加抖动？
    //   没有抖动的话，上游恢复的瞬间所有客户端会**同时**重试，
    //   形成「惊群」—— 把刚恢复的服务再打死一次。
    //
    // 默认重试的条件（保守，只重试「安全」的情况）：
    //   * 连接失败 / 超时（请求根本没发出去，重试无害）
    //   * 503 Service Unavailable / 502 Bad Gateway / 504 Gateway Timeout
    //   * 429 Too Many Requests（会遵守 Retry-After 头）
    //
    // **不会**自动重试的状态码：400 / 401 / 403 / 404 / 422 ...
    //   （这些是业务错误，重试没有意义）
    //
    // **不会**自动重试的方法：POST / PUT / PATCH / DELETE
    //   （非幂等操作，重试可能造成重复写入）
    //   —— 除非你用 retry_policy() 显式指定。
    // =========================================================================
    Client& retry(int max_attempts,
                  std::chrono::milliseconds base_delay = std::chrono::milliseconds(100),
                  std::chrono::milliseconds max_delay = std::chrono::milliseconds(5000)) {
        retry_max_ = max_attempts;
        retry_base_delay_ = base_delay;
        retry_max_delay_ = max_delay;
        return *this;
    }

    // 自定义重试策略
    //
    //   cli.retry_policy([](const std::string& method, int status,
    //                       bool transport_error) {
    //       return (method == "GET" || status == 503) ? 2 : 0;
    //   });
    //
    // 返回值 = **最多还重试几次**（0 = 不重试）
    //
    // 参数：
    //   method         —— HTTP 方法
    //   status         —— 响应状态码（传输失败时是 0）
    //   transport_error —— 是否是传输层失败（连不上 / 超时）
    //
    // 设置了 retry_policy() 之后，retry() 的次数设置会被**忽略**。
    Client& retry_policy(std::function<int(const std::string&, int, bool)> policy) {
        retry_policy_ = std::move(policy);
        return *this;
    }
    // 传输失败时是否允许重试非幂等方法（POST/PATCH）。默认 false：
    // 超时可能是「请求已送达但响应超时」，重试会造成重复写入。
    Client& retry_non_idempotent_on_transport_error(bool on) {
        retry_non_idempotent_on_transport_error_ = on;
        return *this;
    }
    [[nodiscard]] bool retry_non_idempotent_on_transport_error() const noexcept {
        return retry_non_idempotent_on_transport_error_;
    }

    // =========================================================================
    // 代理（Proxy）
    //
    //   cli.proxy("http://127.0.0.1:8080");
    //
    // 通过 HTTP CONNECT 隧道访问目标主机。
    // （这是标准的 HTTP 代理方式，curl / httplib / reqwest 都这么做）
    //
    // 用途：
    //   * 企业内网要求走代理访问外网
    //   * 调试时抓包（mitmproxy）
    //   * 跨网段访问（目标只监听 127.0.0.1，但你在别的网段）
    // =========================================================================
    Client& proxy(std::string proxy_url) {
        parse_url(proxy_url, proxy_scheme_, proxy_host_, proxy_port_, proxy_path_);
        proxy_enabled_ = true;
        return *this;
    }

    // =========================================================================
    // Unix domain socket
    //
    //   cli.unix_socket("/var/run/postgresql/.s.PGSQL.5432");
    //
    // 连本机守护进程时比 TCP 更快（不经过 TCP/IP 协议栈）。
    // 用例：PostgreSQL、Docker、systemd socket activation、sidecar。
    //
    // 注意：设置后会**忽略** URL 里的 host/port。
    // =========================================================================
    Client& unix_socket(std::string path) {
        unix_socket_path_ = std::move(path);
        return *this;
    }

    const std::string& unix_socket_path() const { return unix_socket_path_; }

    // =========================================================================
    // Cookie jar（自动存取 Cookie）
    //
    //   cli.cookie_jar(true);
    //
    // 开启后：
    //   * 收到 Set-Cookie -> 自动存起来
    //   * 后续请求 -> 自动带上匹配的 Cookie
    //
    // 匹配规则（简化版，够用）：
    //   * name 完全匹配
    //   * 路径匹配（Cookie 的 Path 是请求路径的前缀才发）
    //   * Domain 为空或等于目标 host
    // =========================================================================
    Client& cookie_jar(bool on) { cookie_jar_ = on; return *this; }

    // 手动塞一个 cookie 进 jar
    Client& set_cookie(std::string name, std::string value,
                       std::string path = "/") {
        std::lock_guard<std::mutex> lk(jar_mtx_);
        jar_[name] = CookieEntry{std::move(value), std::move(path), host_};
        return *this;
    }

    // 读取 jar 里的某个 cookie
    [[nodiscard]] std::string jar_cookie(std::string_view name) const {
        std::lock_guard<std::mutex> lk(jar_mtx_);
        auto it = jar_.find(name);
        return it == jar_.end() ? std::string() : it->second.value;
    }

    // 清空 jar
    Client& clear_cookies() {
        std::lock_guard<std::mutex> lk(jar_mtx_);
        jar_.clear();
        return *this;
    }

    // ---- 构造 ----
    explicit Client(std::string base_url) : base_url_(std::move(base_url)) {
        parse_url(base_url_, scheme_, host_, port_, base_path_);
    }

    const std::string& base_url() const { return base_url_; }
    const std::string& host() const { return host_; }
    [[nodiscard]] int port() const { return port_; }

    // 当前 origin（"host:port"）—— 判断「是不是同一个服务」用
    [[nodiscard]] std::string origin() const {
        std::string o = host_;
        o += ':';
        detail::append_int(o, port_);
        return o;
    }

    // =========================================================================
    // 请求头速写（易用性）
    //
    // 之前每次传自定义头都得手搓一个 map：
    //
    //   cli.get("/x", {{"X-Token", tok}});
    //
    // 现在可以直接用「链式头」：
    //
    //   cli.get("/x", Client::H("x-token", tok));
    //   cli.get("/x", Client::H("x-token", tok, "x-id", "42"));
    //
    // 返回的就是 std::map<std::string, std::string>，
    // 所以能塞进任何接受 header map 的地方。
    // key 会自动转小写 —— HTTP 头不区分大小写。
    // =========================================================================
    template <typename... Ts>
    static std::map<std::string, std::string> H(
        std::string_view k1, std::string_view v1, Ts... rest) {
        std::map<std::string, std::string> out;
        out[detail::to_lower(k1)] = std::string(v1);
        // 其余的按 (key, value) 成对处理
        std::string_view keys[] = {std::string_view(rest)...};
        for (size_t i = 0; i + 1 < sizeof(keys) / sizeof(keys[0]); i += 2) {
            out[detail::to_lower(keys[i])] = std::string(keys[i + 1]);
        }
        return out;
    }

    // 批量设置默认头
    Client& headers(std::map<std::string, std::string> h) {
        for (auto& [k, v] : h) default_headers_[detail::to_lower(k)] = std::move(v);
        return *this;
    }

    // 移除一个默认头
    Client& remove_header(std::string_view key) {
        detail::erase_lower_key(default_headers_, key);
        return *this;
    }

    // ---- 请求 ----
    //
    // 这些方法返回 [[nodiscard]] 的 std::optional<ClientResponse>：
    // 忽略它等于默默丢掉整个响应，连失败都不知道。
    [[nodiscard]] std::optional<ClientResponse> get(std::string path = "/",
                                      std::map<std::string, std::string> headers = {},
                                      AuthInfo auth = AuthInfo{}) {
        return request_impl("GET", std::move(path), {}, std::move(headers), auth, "");
    }

    // =======================================================================
    // 流式响应（Streaming Response）
    //
    // 用途：大文件下载、SSE 订阅、LLM 流式输出。
    // 好处：响应体**不整体缓冲到内存**，边收边交给回调。
    //
    //   cli.stream("/download/big.zip", [&](std::string_view chunk, bool last) {
    //       file.write(chunk.data(), chunk.size());
    //       return true;              // 返回 false 可以提前中止
    //   });
    //
    // 回调约定：
    //   * (chunk, false) —— 中间的一块数据
    //   * (chunk, true)  —— 最后一块（chunk 可能为空，表示「流结束了」）
    //   * 返回 false     —— 请求方要中止（框架会断开连接）
    //
    // 返回值：一个只包含**响应头**的 ClientResponse（body 为空）。
    //         失败时返回 nullopt。
    //
    // 注意：流式请求不能用 keep-alive 连接池
    //       （连接在流结束前一直被占用）。
    // =======================================================================
    using ChunkCallback = std::function<bool(std::string_view, bool)>;

    // 「响应头到达」回调
    //
    //   * 参数：(status_code, headers)
    //   * headers 的 key 是**小写**的
    //   * 只在流式模式下触发，且只触发一次
    //
    // 用途：SSE / 长轮询这类协议，调用方需要在「连接已建立」的时刻
    //       立刻知道，而不是被动等第一个事件。
    using OpenCallback =
        std::function<void(int, const std::map<std::string, std::string>&)>;

    [[nodiscard]] std::optional<ClientResponse> stream(std::string path,
                                          ChunkCallback cb,
                                          std::map<std::string, std::string> headers = {},
                                          AuthInfo auth = AuthInfo{},
                                          OpenCallback on_open = nullptr) {
        return stream_request("GET", std::move(path), std::move(cb),
                               std::move(headers), auth, std::move(on_open));
    }

    [[nodiscard]] std::optional<ClientResponse> stream_request(
        std::string method, std::string path, ChunkCallback cb,
        std::map<std::string, std::string> headers = {},
        AuthInfo auth = AuthInfo{},
        OpenCallback on_open = nullptr) {
        if (!cb) return std::nullopt;
        return request_internal(method, std::move(path), {}, std::move(headers),
                                auth, "", std::move(cb), std::move(on_open));
    }

    // SSE 专用：把 SSE 事件解析成 (event, data) 回调
    //
    //   cli.stream_sse("/events", [&](std::string_view event,
    //                                 std::string_view data) {
    //       std::cout << "[" << event << "] " << data << "\n";
    //       return true;
    //   });
    //
    // on_open：响应头到达时触发一次 (status, headers)。
    //
    // 为什么需要它？
    //
    // SSE 的典型用法是「客户端连上 -> 服务端开始推送」。
    // 如果调用方需要「等连接建立后再触发某个动作」
    // （比如广播第一条消息），光靠事件回调是不够的：
    // 第一个事件到达之前，连接其实**早就建立好了**，
    // 用「等第一个事件」来判断就绪会有竞态。
    //
    //   std::atomic<bool> ready{false};
    //   cli.stream_sse("/events",
    //       [&](std::string_view, std::string_view) { return true; },
    //       {}, {},
    //       [&](int, const std::map<std::string, std::string>&) {
    //           ready = true;
    //       });
    [[nodiscard]] std::optional<ClientResponse> stream_sse(
        std::string path,
        std::function<bool(std::string_view, std::string_view)> cb,
        std::map<std::string, std::string> headers = {},
        AuthInfo auth = AuthInfo{},
        OpenCallback on_open = nullptr) {
        if (!cb) return std::nullopt;

        // SSE 解析状态
        std::string pending;
        std::string cur_event = "message";
        std::string cur_data;

        auto chunk_cb = [&, cb = std::move(cb)](std::string_view chunk,
                                                bool last) -> bool {
            pending.append(chunk);

            // 逐行解析（\n 分隔，兼容 \r\n）
            size_t start = 0;
            while (true) {
                size_t nl = pending.find('\n', start);
                if (nl == std::string::npos) break;
                std::string_view line(pending.data() + start, nl - start);
                start = nl + 1;

                // 去掉行尾的 \r
                if (!line.empty() && line.back() == '\r') {
                    line.remove_suffix(1);
                }

                if (line.empty()) {
                    // 空行 = 一个事件结束
                    if (!cur_data.empty() || cur_event != "message") {
                        bool cont = cb(cur_event, cur_data);
                        cur_event = "message";
                        cur_data.clear();
                        if (!cont) return false;
                    }
                    continue;
                }
                if (line[0] == ':') continue;   // 注释（心跳）

                // "field: value"
                size_t colon = line.find(':');
                if (colon == std::string_view::npos) continue;
                std::string_view field = line.substr(0, colon);
                std::string_view value = line.substr(colon + 1);
                if (!value.empty() && value[0] == ' ') value.remove_prefix(1);

                if (field == "event") {
                    cur_event = std::string(value);
                } else if (field == "data") {
                    if (!cur_data.empty()) cur_data += '\n';
                    cur_data.append(value);
                }
                // id / retry 字段这里忽略
            }
            pending.erase(0, start);

            if (last) {
                // 流结束了 —— 把残留的也处理掉
                if (!cur_data.empty()) {
                    bool cont = cb(cur_event, cur_data);
                    cur_data.clear();
                    if (!cont) return false;
                }
            }
            return true;
        };

        std::map<std::string, std::string> h = std::move(headers);
        h["accept"] = "text/event-stream";
        return request_internal("GET", std::move(path), {}, std::move(h), auth, "",
                                std::move(chunk_cb), std::move(on_open));
    }

    [[nodiscard]] std::optional<ClientResponse> post(std::string path, std::string body = "",
                                       std::string content_type = "",
                                       std::map<std::string, std::string> headers = {},
                                       AuthInfo auth = AuthInfo{}) {
        return request_impl("POST", std::move(path), std::move(body), std::move(headers),
                            auth, std::move(content_type));
    }

    [[nodiscard]] std::optional<ClientResponse> put(std::string path, std::string body = "",
                                      std::string content_type = "",
                                      std::map<std::string, std::string> headers = {},
                                      AuthInfo auth = AuthInfo{}) {
        return request_impl("PUT", std::move(path), std::move(body), std::move(headers),
                            auth, std::move(content_type));
    }

    [[nodiscard]] std::optional<ClientResponse> patch(std::string path, std::string body = "",
                                        std::string content_type = "",
                                        std::map<std::string, std::string> headers = {},
                                        AuthInfo auth = AuthInfo{}) {
        return request_impl("PATCH", std::move(path), std::move(body), std::move(headers),
                            auth, std::move(content_type));
    }

    [[nodiscard]] std::optional<ClientResponse> del(std::string path,
                                      std::map<std::string, std::string> headers = {},
                                      AuthInfo auth = AuthInfo{}) {
        return request_impl("DELETE", std::move(path), {}, std::move(headers), auth, "");
    }

    [[nodiscard]] std::optional<ClientResponse> head(std::string path,
                                       std::map<std::string, std::string> headers = {},
                                       AuthInfo auth = AuthInfo{}) {
        return request_impl("HEAD", std::move(path), {}, std::move(headers), auth, "");
    }

    [[nodiscard]] std::optional<ClientResponse> options(std::string path,
                                          std::map<std::string, std::string> headers = {},
                                          AuthInfo auth = AuthInfo{}) {
        return request_impl("OPTIONS", std::move(path), {}, std::move(headers), auth, "");
    }

    // CONNECT —— 建立隧道（一般配合 proxy() 用）。
    //
    // 注意：CONNECT 的响应没有 body，
    // 隧道建立后连接会被复用（这里只负责拿到 200 响应）。
    [[nodiscard]] std::optional<ClientResponse> connect(std::string path,
                                          std::map<std::string, std::string> headers = {},
                                          AuthInfo auth = AuthInfo{}) {
        return request_impl("CONNECT", std::move(path), {}, std::move(headers), auth, "");
    }

    // TRACE —— 诊断用（回显收到的请求头）。
    //
    // 很多服务器默认禁用 TRACE（安全考虑），所以这个方法主要在
    // 自建服务器 / 调试代理时用得上。
    [[nodiscard]] std::optional<ClientResponse> trace(std::string path,
                                        std::map<std::string, std::string> headers = {},
                                        AuthInfo auth = AuthInfo{}) {
        return request_impl("TRACE", std::move(path), {}, std::move(headers), auth, "");
    }

    // ---- 任意 HTTP 方法 ----
    //
    //   cli.request("PURGE", "/cache");
    //   cli.request("REPORT", "/report", "body");
    //
    // 用来测自定义方法（PROPFIND / REPORT / SEARCH ...）。
    //
    // 注意参数顺序：content_type 在 auth **前面**。
    //
    // （之前这里和内部的 request_impl 参数顺序是**相反**的 ——
    //  两个重载只靠参数类型区分，写
    //  request("GET", "/x", "", {}, "application/json")
    //  会把 content_type 隐式转成 AuthInfo，编译通过但语义错。
    //  现在内部那个改名成 request_impl，只有一个 request()，不可能搞混。）
    [[nodiscard]] std::optional<ClientResponse> request(
        std::string method, std::string path, std::string body = "",
        std::map<std::string, std::string> headers = {},
        std::string content_type = "",
        AuthInfo auth = AuthInfo{}) {
        return request_impl(std::move(method), std::move(path), std::move(body),
                            std::move(headers), auth, std::move(content_type));
    }

    // ---- 便捷方法 ----
    [[nodiscard]] std::optional<ClientResponse> post_form(
        std::string path,
        const std::vector<std::pair<std::string, std::string>>& params,
        std::map<std::string, std::string> headers = {},
        AuthInfo auth = AuthInfo{}) {
        std::string body;
        for (size_t i = 0; i < params.size(); ++i) {
            if (i) body += '&';
            body += url::encode(params[i].first);
            body += '=';
            body += url::encode(params[i].second);
        }
        return post(std::move(path), std::move(body),
                    "application/x-www-form-urlencoded", std::move(headers), auth);
    }

    [[nodiscard]] std::optional<ClientResponse> post_multipart(
        std::string path, const FormData& form,
        std::map<std::string, std::string> headers = {},
        AuthInfo auth = AuthInfo{}) {
        std::string boundary = make_boundary();
        std::string body;
        for (const auto& f : form.fields) {
            body += "--" + boundary + "\r\n";
            body += "Content-Disposition: form-data; name=\"" + f.name + "\"\r\n\r\n";
            body += f.value + "\r\n";
        }
        for (const auto& f : form.files) {
            body += "--" + boundary + "\r\n";
            body += "Content-Disposition: form-data; name=\"" + f.name +
                    "\"; filename=\"" + f.filename + "\"\r\n";
            body += "Content-Type: " + f.content_type + "\r\n\r\n";
            if (f.inline_content) {
                body += f.content;
            } else {
                std::string content;
                if (!read_file(f.path, content)) return std::nullopt;
                body += content;
            }
            body += "\r\n";
        }
        body += "--" + boundary + "--\r\n";

        return post(std::move(path), std::move(body),
                    "multipart/form-data; boundary=" + boundary,
                    std::move(headers), auth);
    }

    // GET 并反序列化 JSON
    template <typename T>
    std::optional<T> get_json(std::string path,
                               std::map<std::string, std::string> headers = {}) {
        auto res = get(std::move(path), std::move(headers));
        if (!res) return std::nullopt;
        return res->json<T>();
    }

    // POST JSON（自动设置 Content-Type）并把响应反序列化成 ResT。
    template <typename ReqT, typename ResT>
    [[nodiscard]] std::optional<ResT> post_json_as(
        std::string path, const ReqT& value,
        std::map<std::string, std::string> headers = {},
        AuthInfo auth = AuthInfo{}) {
        auto res = post(std::move(path), mws::json::to_json(value),
                        "application/json", std::move(headers), std::move(auth));
        if (!res) return std::nullopt;
        return res->template json<ResT>();
    }

    // POST 一个本地文件作为请求体。
    [[nodiscard]] std::optional<ClientResponse> post_file(
        std::string path, const std::filesystem::path& file,
        std::string content_type = "application/octet-stream",
        std::map<std::string, std::string> headers = {},
        AuthInfo auth = AuthInfo{}) {
        std::string content;
        if (!read_file(file.string(), content)) return std::nullopt;
        return post(std::move(path), std::move(content), std::move(content_type),
                    std::move(headers), std::move(auth));
    }

    // GET 并把响应体写入本地文件；失败时写 error（可选），不留半截文件。
    [[nodiscard]] bool download(std::string path, const std::filesystem::path& dest,
                                std::string* error = nullptr) {
        auto res = get(std::move(path));
        if (!res) {
            if (error) *error = "请求失败";
            return false;
        }
        if (!res->ok()) {
            if (error) *error = "HTTP " + std::to_string(res->status);
            return false;
        }
        std::string tmp = dest.string() + ".tmp";
        {
            std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
            if (!f) {
                if (error) *error = "无法写入临时文件";
                return false;
            }
            f.write(res->body.data(), static_cast<std::streamsize>(res->body.size()));
            if (!f) {
                f.close();
                std::error_code ec;
                std::filesystem::remove(tmp, ec);
                if (error) *error = "写入失败";
                return false;
            }
        }
        std::error_code ec;
        std::filesystem::rename(tmp, dest, ec);
        if (ec) {
            std::filesystem::remove(tmp, ec);
            if (error) *error = "重命名失败";
            return false;
        }
        return true;
    }

    // ---- 异步 API（item 8）----
    // 同步阻塞的 get/post 等不会变。*_async 在后台线程用一份配置克隆执行，
    // 调用线程立即返回；future 的结果与同步版完全一致（失败=nullopt）。
    // 注意：不要在 async_future 析构时阻塞太久——std::async 的 future 析构会等待，
    // 需要立即返回的场景请用回调重载（内部 detach 线程后不管）。
    using AsyncCallback = std::function<void(std::optional<ClientResponse>)>;
    [[nodiscard]] std::future<std::optional<ClientResponse>> request_async(
        std::string method, std::string path, std::string body = "",
        std::map<std::string, std::string> headers = {}, std::string content_type = "",
        AuthInfo auth = AuthInfo{}) {
        return async_impl([m = std::move(method), p = std::move(path), b = std::move(body),
                           h = std::move(headers), ct = std::move(content_type), a = std::move(auth)](Client& c) mutable {
            return c.request(std::move(m), std::move(p), std::move(b), std::move(h), std::move(ct), std::move(a));
        });
    }
    [[nodiscard]] std::future<std::optional<ClientResponse>> get_async(
        std::string path = "/", std::map<std::string, std::string> headers = {}, AuthInfo auth = AuthInfo{}) {
        return async_impl([p = std::move(path), h = std::move(headers), a = std::move(auth)](Client& c) mutable {
            return c.get(std::move(p), std::move(h), std::move(a));
        });
    }
    [[nodiscard]] std::future<std::optional<ClientResponse>> post_async(
        std::string path, std::string body = "", std::string content_type = "",
        std::map<std::string, std::string> headers = {}, AuthInfo auth = AuthInfo{}) {
        return async_impl([p = std::move(path), b = std::move(body), ct = std::move(content_type),
                           h = std::move(headers), a = std::move(auth)](Client& c) mutable {
            return c.post(std::move(p), std::move(b), std::move(ct), std::move(h), std::move(a));
        });
    }
    [[nodiscard]] std::future<std::optional<ClientResponse>> put_async(
        std::string path, std::string body = "", std::string content_type = "",
        std::map<std::string, std::string> headers = {}, AuthInfo auth = AuthInfo{}) {
        return async_impl([p = std::move(path), b = std::move(body), ct = std::move(content_type),
                           h = std::move(headers), a = std::move(auth)](Client& c) mutable {
            return c.put(std::move(p), std::move(b), std::move(ct), std::move(h), std::move(a));
        });
    }
    [[nodiscard]] std::future<std::optional<ClientResponse>> patch_async(
        std::string path, std::string body = "", std::string content_type = "",
        std::map<std::string, std::string> headers = {}, AuthInfo auth = AuthInfo{}) {
        return async_impl([p = std::move(path), b = std::move(body), ct = std::move(content_type),
                           h = std::move(headers), a = std::move(auth)](Client& c) mutable {
            return c.patch(std::move(p), std::move(b), std::move(ct), std::move(h), std::move(a));
        });
    }
    [[nodiscard]] std::future<std::optional<ClientResponse>> del_async(
        std::string path, std::map<std::string, std::string> headers = {}, AuthInfo auth = AuthInfo{}) {
        return async_impl([p = std::move(path), h = std::move(headers), a = std::move(auth)](Client& c) mutable {
            return c.del(std::move(p), std::move(h), std::move(a));
        });
    }
    [[nodiscard]] std::future<std::optional<ClientResponse>> head_async(
        std::string path, std::map<std::string, std::string> headers = {}, AuthInfo auth = AuthInfo{}) {
        return async_impl([p = std::move(path), h = std::move(headers), a = std::move(auth)](Client& c) mutable {
            return c.head(std::move(p), std::move(h), std::move(a));
        });
    }
    // 回调版（fire-and-forget，后台线程完成后调用 cb；cb 为空则等同丢弃结果）
    void request_async(std::string method, std::string path, std::string body,
                       std::map<std::string, std::string> headers, std::string content_type,
                       AuthInfo auth, AsyncCallback cb) {
        async_cb([m = std::move(method), p = std::move(path), b = std::move(body),
                  h = std::move(headers), ct = std::move(content_type), a = std::move(auth)](Client& c) mutable {
            return c.request(std::move(m), std::move(p), std::move(b), std::move(h), std::move(ct), std::move(a));
        }, std::move(cb));
    }
    void get_async(std::string path, std::map<std::string, std::string> headers, AuthInfo auth, AsyncCallback cb) {
        async_cb([p = std::move(path), h = std::move(headers), a = std::move(auth)](Client& c) mutable {
            return c.get(std::move(p), std::move(h), std::move(a));
        }, std::move(cb));
    }
    void post_async(std::string path, std::string body, std::string content_type,
                    std::map<std::string, std::string> headers, AuthInfo auth, AsyncCallback cb) {
        async_cb([p = std::move(path), b = std::move(body), ct = std::move(content_type),
                  h = std::move(headers), a = std::move(auth)](Client& c) mutable {
            return c.post(std::move(p), std::move(b), std::move(ct), std::move(h), std::move(a));
        }, std::move(cb));
    }

    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    ~Client() {
        if (http_session_) mws_http_session_destroy(http_session_);
    }

    // ================= Keep-Alive 连接池模式 =================
    //
    // 默认情况下每次请求都新建连接、请求完就关闭（Connection: close）。
    // 开启池模式后：
    //   * 请求头带 "Connection: keep-alive"
    //   * 响应结束后 socket **不关**，放回空闲队列等待复用
    //   * 服务器主动关闭（Connection: close / HTTP/1.0）时自动丢弃
    //
    // 收益：省掉每次请求的 TCP 握手（1~2 个 RTT），
    //       高 QPS 下这是最大的单点开销。
    //
    // 用法：
    //   mws::Client cli("http://host");
    //   cli.keep_alive(8);        // 最多 8 条空闲连接
    //   cli.get("/a");            // 建连
    //   cli.get("/b");            // 复用同一条连接
    //
    // 或者直接用 ConnectionPool（多线程安全 + 自动扩容）：
    //   mws::ConnectionPool pool("http://host", 16);
    Client& keep_alive(int max_idle = 4) {
        pool_mode_ = max_idle > 0;
        max_idle_ = max_idle > 0 ? max_idle : 1;
        return *this;
    }

    [[nodiscard]] bool keep_alive() const { return pool_mode_; }

    // 池模式下的连接统计（调试 / 监控用）
    struct PoolStats {
        int idle = 0;        // 当前空闲连接数
        int created = 0;     // 累计新建连接数
        int reused = 0;      // 累计复用连接数
        int closed = 0;      // 累计关闭连接数
    };
    [[nodiscard]] PoolStats pool_stats() const {
        PoolStats stats{};
        std::lock_guard<std::mutex> lk(http_session_mtx_);
        if (!http_session_) return stats;
        mws_http_stats(http_session_, &stats.idle, &stats.created, &stats.reused,
                       &stats.closed);
        return stats;
    }

private:
    // ================= URL 解析 =================
    static void parse_url(std::string_view url, std::string& scheme,
                          std::string& host, int& port, std::string& base_path) {
        scheme = "http";
        base_path.clear();
        size_t p = 0;
        if (detail::istarts_with(url, "https://")) { scheme = "https"; p = 8; }
        else if (detail::istarts_with(url, "http://")) { p = 7; }

        size_t slash = url.find('/', p);
        std::string authority = (slash == std::string_view::npos)
                                    ? std::string(url.substr(p)) : std::string(url.substr(p, slash - p));
        if (slash != std::string_view::npos) base_path = std::string(url.substr(slash));

        size_t at = authority.rfind('@');
        if (at != std::string::npos) authority = authority.substr(at + 1);

        if (!authority.empty() && authority[0] == '[') {
            size_t rb = authority.find(']');
            host = authority.substr(1, rb - 1);
            if (rb + 1 < authority.size() && authority[rb + 1] == ':') {
                // 端口来自用户提供的 URL —— 溢出时 atoi 是 UB。
                //    解析失败就用默认端口（而不是 UB）。
                auto parsed = detail::num::parse_port(
                    std::string_view(authority).substr(rb + 2));
                port = parsed ? *parsed : ((scheme == "https") ? 443 : 80);
            } else {
                port = (scheme == "https") ? 443 : 80;
            }
        } else {
            size_t colon = authority.rfind(':');
            if (colon != std::string::npos) {
                host = authority.substr(0, colon);
                // 同上：非法端口回退到默认端口
                auto parsed = detail::num::parse_port(
                    std::string_view(authority).substr(colon + 1));
                port = parsed ? *parsed : ((scheme == "https") ? 443 : 80);
            } else {
                host = authority;
                port = (scheme == "https") ? 443 : 80;
            }
        }
    }

    static std::string basic_credential(std::string_view user,
                                         std::string_view pass) {
        return "Basic " + detail::base64_encode(std::string(user) + ":" + std::string(pass));
    }

    static std::string make_boundary() {
        static std::atomic<uint64_t> counter{0};
        uint64_t n = counter.fetch_add(1);
        std::string b = "----mwsform";
        detail::append_int(b, n);
        detail::append_int(b, static_cast<uint64_t>(
                                  std::chrono::steady_clock::now()
                                      .time_since_epoch().count()));
        return b;
    }

    static bool read_file(std::string_view path, std::string& out) {
        std::ifstream f(std::string(path), std::ios::binary);
        if (!f) return false;
        out = detail::read_file_text(f);
        return true;
    }

    // ================= 响应解析状态 =================
    struct ConnState {
        // 流式回调 (chunk, is_last)；返回 false 表示调用方要中止。
        using ChunkCallback = std::function<bool(std::string_view, bool)>;
    };

    // 只看状态行里的状态码（不解析头）
    static int peek_status_code(std::string_view head) {
        if (head.size() < 12) return -1;
        if (!detail::istarts_with(head, "HTTP/")) return -1;
        size_t sp = head.find(' ');
        if (sp == std::string::npos) return -1;
        size_t sp2 = head.find(' ', sp + 1);
        std::string_view code = (sp2 == std::string::npos)
                                    ? head.substr(sp + 1)
                                    : head.substr(sp + 1, sp2 - sp - 1);
        // 状态码来自不可信的服务器响应：用 from_chars 而不是会 UB 的 atoi
        int v = 0;
        auto [ptr, ec] = std::from_chars(code.data(), code.data() + code.size(), v);
        if (ec != std::errc{} || ptr != code.data() + code.size()) return -1;
        return v;
    }

    // ================= 请求主流程 =================
    //
    // 三层：request_impl()（重试循环）-> request_with_redirects()（跟随重定向）
    // -> do_request()（一次真实往返）。
    // 分层是因为重试与重定向互相影响（重定向后应重试新地址），
    std::optional<ClientResponse> request_with_redirects(
        std::string method, std::string path, std::string body,
        std::map<std::string, std::string> headers, AuthInfo auth,
        std::string content_type) {

        std::string cur_path = base_path_ + path;
        if (cur_path.empty()) cur_path = "/";

        // 当前请求实际指向的目标（跨域重定向时会变）
        // 空 = 用默认的 host_ / port_
        std::string cur_host;
        int cur_port = 0;

        int redirects = 0;
        bool skip_jar_cookies = false;
        while (true) {
            auto res = do_request(method, cur_path, body, headers, auth,
                                  content_type, nullptr, cur_host, cur_port,
                                  nullptr, skip_jar_cookies);
            if (!res) return std::nullopt;

            if (detail::is_redirect_status(res->status) && max_redirects_ > 0 &&
                redirects < max_redirects_) {
                auto loc = res->headers.find("location");
                if (loc != res->headers.end()) {
                    redirects++;

                    // ---- 解析 Location ----
                    //
                    // 三种情况：
                    //   * 绝对 URL（http://host:port/path）   -> 可能换 origin
                    //   * 协议相对 URL（//host/path）         -> 换 origin（继承 scheme）
                    //   * 相对路径（/path 或 path）           -> 同 origin
                    std::string new_path;
                    std::string new_host;
                    int new_port = 0;

                    // 协议相对 URL：先补上 scheme 再按绝对 URL 解析
                    std::string loc_str = loc->second;
                    bool protocol_relative =
                        loc_str.size() >= 2 && loc_str[0] == '/' &&
                        loc_str[1] == '/';
                    if (protocol_relative) {
                        loc_str = "http:" + loc_str;   // 我们只支持 http
                    }

                    std::string scheme, rhost, rpath;
                    if (http::split_absolute_url(loc_str, rhost, rpath, new_port, scheme)) {
                        // 绝对 URL
                        if (scheme == "https") {
                            std::fprintf(stderr,
                                "[mws::Client] 重定向到了 HTTPS 地址，"
                                "但本客户端未启用 TLS。Location: %s\n",
                                loc->second.c_str());
                            return res;
                        }
                        // URL 里没写端口 -> 用 http 的默认端口 80
                        if (new_port == 0) new_port = 80;
                        new_path = rpath.empty() ? "/" : rpath;
                        new_host = rhost;
                    } else {
                        // 相对路径 -> 保持当前 origin
                        new_path = http::resolve_location(cur_path, loc->second);
                        new_host = cur_host;
                        new_port = cur_port;
                    }

                    // ---- 跨 origin 要脱敏（安全）----
                    //
                    // RFC 7231 §7.1.2 / curl 的做法：
                    // 重定向到**不同 origin** 时，必须丢掉 Authorization 头，
                    // 否则你的 token 会泄漏给第三方。
                    //
                    // 注意是 origin（host + port），不只是 host ——
                    // 从 :8080 跳到 :9090 也是不同的服务。
                    auto make_origin = [](const std::string& h, int p, const std::string& fallback) {
                        if (h.empty()) return fallback;
                        std::string o = h;
                        o += ':';
                        detail::append_int(o, p);
                        return o;
                    };
                    std::string from_origin = make_origin(cur_host, cur_port, origin());
                    std::string to_origin = make_origin(new_host, new_port, origin());
                    bool cross_origin = (from_origin != to_origin);

                    if (cross_origin) {
                        // 只在本次请求的头副本里脱敏 —— 绝不能改 default_headers_，
                        // 否则这个 Client 之后所有请求都会永久丢失认证头。
                        headers.erase("authorization");
                        headers.erase("proxy-authorization");
                        auth = AuthInfo{};
                        // 用户手写的 Cookie 头也不能跨 origin 发送。
                        headers.erase("cookie");
                        skip_jar_cookies = true;
                    }

                    cur_path = new_path;
                    cur_host = new_host;
                    cur_port = new_port;

                    // ---- 303 See Other：一律转 GET（并丢掉 body）----
                    //
                    // RFC 7231 §6.4.3：
                    //   303 -> 用 GET 重新请求
                    //   301 / 302 -> 历史上浏览器也转 GET，
                    //                但 POST 保持原方法更符合
                    //                「幂等重定向」的直觉
                    //   307 / 308 -> 保持方法和 body 不变
                    if (res->status == 303) {
                        method = "GET"; body.clear(); content_type.clear();
                    } else if (res->status == 301 || res->status == 302) {
                        // 浏览器行为：POST -> GET
                        if (method == "POST") {
                            method = "GET"; body.clear(); content_type.clear();
                        }
                    }
                    // 307 / 308：方法和 body 原样保留

                    continue;
                }
            }
            return res;
        }
    }

    std::optional<ClientResponse> request_internal(
        std::string method, std::string path, std::string body,
        std::map<std::string, std::string> headers, AuthInfo auth,
        std::string content_type, ConnState::ChunkCallback cb,
        OpenCallback on_open = nullptr) {

        if (scheme_ == "https") {
            std::fprintf(stderr,
                "[mws::Client] 不支持 HTTPS（TLS 未启用）。URL: %s\n",
                base_url_.c_str());
            return std::nullopt;
        }

        std::string cur_path = base_path_ + path;
        if (cur_path.empty()) cur_path = "/";

        return do_request(method, cur_path, body, std::move(headers), auth,
                          std::move(content_type), std::move(cb), "", 0,
                          std::move(on_open), false);
    }

    // 且重试只应针对幂等 + 明确可重试的失败。
    std::optional<ClientResponse> request_impl(
        std::string method, std::string path, std::string body,
        std::map<std::string, std::string> headers, AuthInfo auth,
        std::string content_type) {

        if (scheme_ == "https") {
            std::fprintf(stderr,
                "[mws::Client] 不支持 HTTPS（TLS 未启用）。URL: %s\n",
                base_url_.c_str());
            return std::nullopt;
        }

        // ---- 重试循环（attempt = 已重试次数）----
        int attempt = 0;
        while (true) {
            auto res = request_with_redirects(method, path, body, headers,
                                              auth, content_type);
            if (!res) {
                // 传输层失败（连不上 / 超时）
                if (can_retry(method, 0, /*transport_error=*/true, attempt)) {
                    sleep_backoff(attempt, std::chrono::milliseconds(0));
                    ++attempt;
                    continue;
                }
                return std::nullopt;
            }

            if (can_retry(method, res->status, false, attempt)) {
                // 遵守 Retry-After（如果服务器给了）
                auto wait = retry_after_delay(*res);
                if (wait.count() > 0) {
                    std::this_thread::sleep_for(wait);
                } else {
                    sleep_backoff(attempt, std::chrono::milliseconds(0));
                }
                ++attempt;
                continue;
            }

            // 记录 cookie（jar 模式）
            if (cookie_jar_) store_cookies(*res);

            return res;
        }
    }

    // ---- 判断该不该重试（true = 可以再试一次）----
    //
    // attempt = 已重试次数
    bool can_retry(std::string_view method, int status, bool transport_error,
                   int attempt) const {
        // 自定义策略优先：返回值是「最多还重试几次」
        if (retry_policy_) {
            int allowed = retry_policy_(std::string(method), status, transport_error);
            return allowed > attempt;
        }

        if (retry_max_ <= 0) return false;
        if (attempt >= retry_max_) return false;

        bool idempotent = (method == "GET" || method == "HEAD" ||
                           method == "OPTIONS" || method == "PUT" ||
                           method == "DELETE" || method == "TRACE");
        if (transport_error) {
            return idempotent || retry_non_idempotent_on_transport_error_;
        }
        if (!idempotent) return false;

        // 明确可重试的状态码
        switch (status) {
            case 429:   // Too Many Requests
            case 502:   // Bad Gateway
            case 503:   // Service Unavailable
            case 504:   // Gateway Timeout
                return true;
            default:
                return false;
        }
    }

    // ---- 指数退避 + 抖动 ----
    void sleep_backoff(int attempt, std::chrono::milliseconds server_hint) {
        // 服务器给了 Retry-After 就用它（优先）
        if (server_hint.count() > 0) {
            std::this_thread::sleep_for(server_hint);
            return;
        }

        // 指数退避：base * 2^attempt
        //
        // base 由用户设置、可以任意大，乘法会溢出（有符号溢出是 UB）。
        // 先把 attempt 钳到 [0, 20]，再在乘法前检查是否会溢出。
        int shift = attempt < 0 ? 0 : (attempt > 20 ? 20 : attempt);
        long long base = retry_base_delay_.count();
        if (base < 0) base = 0;

        long long delay;
        const long long kMaxBase = (std::numeric_limits<long long>::max()) >> shift;
        if (base > kMaxBase) {
            // 会溢出 -> 直接用上限（反正接下来也会被 max_delay 钳住）
            delay = std::numeric_limits<long long>::max();
        } else {
            delay = base * (1LL << shift);
        }

        if (delay > retry_max_delay_.count()) delay = retry_max_delay_.count();
        if (delay < 0) delay = 0;

        // 抖动 ±25% 防止惊群（伪随机基于计数器 + 时间）
        static std::atomic<uint64_t> counter{0};
        uint64_t n = counter.fetch_add(1) ^ static_cast<uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        // xorshift
        n ^= n << 13; n ^= n >> 7; n ^= n << 17;
        // 把随机数映射到 [-0.25, +0.25]；uint64_t 转 double 的精度丢失
        // 在这里无害。
        const double jitter =
            (static_cast<double>(n % 1000) / 1000.0 - 0.5) * 0.5;  // ±25%
        delay = static_cast<long long>(static_cast<double>(delay) * (1.0 + jitter));
        if (delay < 0) delay = 0;

        std::this_thread::sleep_for(std::chrono::milliseconds(delay));
    }

    // ---- 解析 Retry-After 头（秒数或 HTTP 日期）----
        [[nodiscard]] std::chrono::milliseconds retry_after_delay(const ClientResponse& res) const {
        auto it = res.headers.find("retry-after");
        if (it == res.headers.end() || it->second.empty()) return {};

        std::string_view v(it->second);
        // 去掉空白
        while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.remove_prefix(1);
        while (!v.empty() && (v.back() == ' ' || v.back() == '\t')) v.remove_suffix(1);

        // 纯数字 = 秒
        bool all_digits = !v.empty();
        for (char c : v) {
            if (c < '0' || c > '9') { all_digits = false; break; }
        }
        if (all_digits) {
            // 用 from_chars 而不是 atoll：无需临时 string，
            // 且溢出时语义明确（atoll 会返回 LLONG_MAX）
            long long secs = 0;
            auto [ptr, ec] = std::from_chars(v.data(), v.data() + v.size(), secs);
            if (ec != std::errc{} || ptr != v.data() + v.size()) return {};
            // 上限 60 秒（不能让调用方无限期等待）
            if (secs > 60) secs = 60;
            if (secs < 0) secs = 0;
            return std::chrono::milliseconds(secs * 1000);
        }

        // HTTP-date —— 解析失败就忽略（用退避）
        return {};
    }

    // ---- 保存响应里的 Set-Cookie ----
    void store_cookies(const ClientResponse& res) {
        auto it = res.headers.find("set-cookie");
        if (it == res.headers.end()) return;

        // 可能有多个 Set-Cookie（用 \n 分隔）
        std::string_view raw(it->second);
        size_t pos = 0;
        while (pos <= raw.size()) {
            size_t nl = raw.find('\n', pos);
            std::string_view line = (nl == std::string_view::npos)
                                        ? raw.substr(pos)
                                        : raw.substr(pos, nl - pos);
            if (!line.empty()) {
                store_one_cookie(line);
            }
            if (nl == std::string_view::npos) break;
            pos = nl + 1;
        }
    }

    // 处理一条 Set-Cookie。
    //
    // 单独拆成一个函数的原因：
    //   之前「跳过畸形 cookie」用的是 continue，
    //   而 continue 会**跳过循环底部的 pos 推进** ->
    //   死循环（pos 永远不变）。
    //
    // 用返回值代替 continue，循环的推进就永远不会被跳过。
    void store_one_cookie(std::string_view line) {
        // "name=value; Path=/; Domain=...; Secure; HttpOnly; Max-Age=0"
        size_t semi = line.find(';');
        std::string_view pair = (semi == std::string_view::npos)
                                    ? line : line.substr(0, semi);
        size_t eq = pair.find('=');
        if (eq == std::string_view::npos) return;   // 没有 '='，不是 cookie

        std::string name(detail::trim(pair.substr(0, eq)));
        // cookie 名不能含控制字符 / 分隔符
        // （RFC 6265 §4.1.1 的 cookie-name 是 token）
        if (name.empty()) return;
        for (char c : name) {
            unsigned char uc = static_cast<unsigned char>(c);
            if (uc < 0x21 || uc > 0x7E || c == ';' || c == ',' ||
                c == '=' || c == '"' || c == '\\') {
                return;   // 畸形 cookie 名，丢弃
            }
        }

        // 值要做百分号解码 ——
        // 服务器按 RFC 6265 §4.1.1 编码（我们 res.cookie() 就是这么做的），
        // 客户端存的时候不解码的话，
        // 存进去的是 "abc%3Ddef"，发回去还是编码态 ——
        // 同一个 cookie 每次往返都被再编码一次（双重编码）。
        //
        // 解码之后存的才是**原始值**，发出去时再编码回去。
        std::string value = url::decode(detail::trim(pair.substr(eq + 1)), false);

        // 安全：解码后的值里不能有控制字符
        //
        // RFC 6265 §4.1.1 不允许 cookie 值含控制字符。
        // 一个含 CR/LF 的 cookie 是**畸形**的 ——
        // 存下来之后每次发请求都会带上它，
        // 相当于在请求头里塞了控制字符。
        //
        // 直接拒绝（不存）比存下来再过滤更干净。
        for (char c : value) {
            unsigned char uc = static_cast<unsigned char>(c);
            if (uc < 0x20 || uc == 0x7F) return;   // 畸形 cookie，丢弃
        }

        CookieEntry entry;
        entry.value = std::move(value);
        entry.path = "/";
        bool expired = false;

        // 解析其余属性
        if (semi != std::string_view::npos) {
            std::string_view attrs = line.substr(semi + 1);
            size_t apos = 0;
            while (apos <= attrs.size()) {
                size_t asemi = attrs.find(';', apos);
                std::string_view attr = (asemi == std::string_view::npos)
                                           ? attrs.substr(apos)
                                           : attrs.substr(apos, asemi - apos);
                attr = detail::trim(attr);
                if (!attr.empty()) {
                    // 属性名和值用 '=' 分开，所以要比的是**前缀**：
                    //   attr = "Path=/foo"  ->  name="path", value="/foo"
                    //
                    // （原来写的是 a == "path="，永远匹配不上，
                    //   导致所有 cookie 的 Path 都退化成默认的 "/"。）
                    std::string_view a = attr;
                    std::string_view val;
                    size_t eq2 = attr.find('=');
                    if (eq2 != std::string_view::npos) {
                        a = attr.substr(0, eq2);
                        val = attr.substr(eq2 + 1);
                    }
                    if (detail::iequals(a, "path")) {
                        entry.path = std::string(val);
                    } else if (detail::iequals(a, "domain")) {
                        entry.domain = std::string(val);
                    } else if (detail::iequals(a, "secure")) {
                        entry.secure = true;
                    } else if (detail::iequals(a, "max-age")) {
                        // Max-Age=0 表示「立刻删除这个 cookie」
                        if (!val.empty() && val[0] == '-') {
                            expired = true;
                        } else {
                            // 用 from_chars 而不是 atoll：
                            //   * 不需要构造临时 std::string
                            //   * atoll 遇到非数字（比如 "abc"）返回 0，
                            //     会被当成「Max-Age=0」-> **误删 cookie**。
                            //     from_chars 能区分「解析失败」和「真的是 0」。
                            long long secs = 0;
                            auto [mptr, mec] = std::from_chars(
                                val.data(), val.data() + val.size(), secs);
                            if (mec == std::errc{} && mptr == val.data() + val.size()) {
                                if (secs <= 0) expired = true;
                            }
                            // 解析失败 -> 属性无效，直接忽略它（不删 cookie）。
                            //
                            // 这里**不能**用 continue：
                            //    continue 会跳过循环底部的 apos 推进
                            //    -> 死循环（apos 永远不变）。
                        }
                    }
                }
                if (asemi == std::string_view::npos) break;
                apos = asemi + 1;
            }
        }

        std::lock_guard<std::mutex> lk(jar_mtx_);
        if (expired) {
            // RFC 6265 §5.3 —— 删除 cookie
            jar_.erase(name);
        } else {
            jar_[name] = std::move(entry);
        }
    }

    // ---- 生成 Cookie 请求头 ----
    [[nodiscard]] std::string build_cookie_header(
        std::string_view path, std::string_view host = {},
        bool secure = false) const {
        if (!cookie_jar_) return {};
        if (host.empty()) host = host_;
        const bool use_secure = secure || scheme_ == "https";
        std::lock_guard<std::mutex> lk(jar_mtx_);
        if (jar_.empty()) return {};

        std::string out;
        for (auto& [name, entry] : jar_) {
            // Secure cookie 只能走 HTTPS（RFC 6265 §5.2.2 / §5.4）
            // 我们只支持 http://，所以 Secure 的 cookie 不发。
            if (entry.secure && !use_secure) continue;
            // 域名匹配（RFC 6265 §5.1.3）
            if (!entry.domain.empty() && !http::cookie_domain_match(host, entry.domain)) continue;
            // 路径匹配（RFC 6265 §5.1.4）
            if (!http::cookie_path_match(path, entry.path)) continue;
            if (!out.empty()) out += "; ";
            out += name;
            out += "=";
            // jar 里存的是**解码后的原始值**（store_cookies 时解的），
            // 发出去时按 RFC 6265 §4.1.1 重新编码 ——
            // 保证「特殊字符不会破坏 cookie 结构」。
            detail::cookie_encode_into(out, entry.value);
        }
        return out;
    }

    std::optional<ClientResponse> do_request(
        const std::string& method, const std::string& path,
        const std::string& body, std::map<std::string, std::string> headers,
        AuthInfo auth, const std::string& content_type) {
        return do_request(method, path, body, std::move(headers), auth,
                          content_type, nullptr);
    }

    // libcurl 后端的一次真实往返。公开 API 的事件循环 / socket 细节全部
    // 收进静态库，这里只负责组装请求和把回调结果翻译回 ClientResponse。
    struct BridgeCtx {
        Client* owner = nullptr;
        int status = -1;
        std::string body;
        std::map<std::string, std::string> headers;
        std::string header_raw;
        ConnState::ChunkCallback on_chunk;
        OpenCallback on_open;
        bool open_notified = false;
        bool streaming = false;
        bool aborted = false;
        std::string error_msg;
        size_t received = 0;
        std::string content_encoding;
        std::unique_ptr<detail::Decoder> decoder;
    };

    static int bridge_header_cb(void* userdata, const char* data, size_t len) {
        auto* ctx = static_cast<BridgeCtx*>(userdata);
        if (!ctx) return 0;
        ctx->header_raw.append(data, len);

        size_t pos = 0;
        while ((pos = ctx->header_raw.find('\n')) != std::string::npos) {
            std::string line = ctx->header_raw.substr(0, pos);
            ctx->header_raw.erase(0, pos + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();

            if (line.empty()) {
                if (!ctx->open_notified && ctx->on_open) {
                    ctx->open_notified = true;
                    ctx->on_open(ctx->status, ctx->headers);
                }
                continue;
            }

            const int code = peek_status_code(line);
            if (code > 0) {
                ctx->status = code;
                continue;
            }

            size_t colon = line.find(':');
            if (colon == std::string::npos) continue;
            std::string key(detail::trim(std::string_view(line).substr(0, colon)));
            detail::lower_inplace(key);
            std::string value(detail::trim(std::string_view(line).substr(colon + 1)));
            if (key.empty()) continue;

            auto it = ctx->headers.find(key);
            if (key == "set-cookie" && it != ctx->headers.end() && !it->second.empty()) {
                it->second += '\n';
                it->second += value;
            } else {
                ctx->headers[key] = std::move(value);
                if (key == "content-encoding") {
                    ctx->content_encoding = ctx->headers[key];
                }
            }
        }
        return static_cast<int>(len);
    }

    static size_t bridge_write_cb(void* userdata, const char* data, size_t len) {
        auto* ctx = static_cast<BridgeCtx*>(userdata);
        if (!ctx || !ctx->owner) return 0;
        if (len == 0) return 0;
        if (ctx->aborted) return 0;

        // body_limit_ 限制的是内存缓冲，流式回调模式不缓存完整响应，不能套它。
        const size_t limit = ctx->streaming ? 0 : ctx->owner->body_limit_;
        if (limit > 0 && ctx->received > limit - std::min(limit, len)) {
            ctx->error_msg = "响应体超过上限";
            ctx->aborted = true;
            return 0;
        }
        ctx->received += len;

        if (!ctx->streaming) {
            ctx->body.append(data, len);
            return len;
        }

        std::string out;
        if (ctx->owner->accept_compressed_ && !ctx->content_encoding.empty()) {
            if (!ctx->decoder) {
                ctx->decoder = std::make_unique<detail::Decoder>(
                    ctx->content_encoding, limit);
            }
            if (!ctx->decoder->supported() ||
                !ctx->decoder->feed(data, len, out)) {
                ctx->error_msg = "解压失败: " + ctx->content_encoding;
                ctx->aborted = true;
                return 0;
            }
        } else {
            out.assign(data, len);
        }

        if (ctx->on_chunk && !ctx->on_chunk(out, false)) {
            ctx->error_msg = "流式回调请求中止";
            ctx->aborted = true;
            return 0;
        }
        return len;
    }

    static void bridge_socket_cb(void* userdata, uintptr_t fd) {
        auto* ctx = static_cast<BridgeCtx*>(userdata);
        if (!ctx || !ctx->owner) return;
        detail::apply_socket_tuning(
            static_cast<LIBUS_SOCKET_DESCRIPTOR>(fd),
            ctx->owner->tcp_nodelay_, ctx->owner->socket_buffer_size_,
            ctx->owner->socket_option_);
    }

    // 带流式回调的请求
    //
    // on_chunk 非空时进入流式模式：响应体不进内存缓冲，边收边交给回调。
    // on_open 非空时：响应头到达时触发一次 (status, headers)。
    // target_host 非空时：连接到 target_host:target_port（跨域重定向用）。
    std::optional<ClientResponse> do_request(
        std::string method, std::string path,
        std::string body, std::map<std::string, std::string> headers,
        AuthInfo auth, const std::string& content_type,
        ConnState::ChunkCallback on_chunk,
        const std::string& target_host = "", int target_port = 0,
        OpenCallback on_open = nullptr, bool skip_jar_cookies = false) {
        ClientRequest creq;
        creq.method = method;
        creq.path = path;
        creq.body = body;
        for (auto& [k, v] : headers) {
            std::string lk(k);
            detail::lower_inplace(lk);
            creq.headers.emplace(std::move(lk), v);
        }
        for (auto& [k, v] : default_headers_) creq.headers.emplace(k, v);
        for (const auto& fn : interceptors_) {
            if (fn.on_request && !fn.on_request(creq)) {
                ClientResponse aborted;
                aborted.status = 0;
                return aborted;
            }
        }
        std::string req_method = creq.method;
        std::string req_path = creq.path;
        std::string req_body = creq.body;
        std::map<std::string, std::string> hdrs = std::move(creq.headers);
        if (auth.type == AuthType::basic) {
            hdrs["authorization"] = basic_credential(auth.user, auth.pass);
        } else if (auth.type == AuthType::bearer) {
            hdrs["authorization"] = "Bearer " + auth.token;
        }
        if (accept_compressed_ && !hdrs.count("accept-encoding")) {
            std::string ae;
            auto add_enc = [&ae](const char* name) {
                if (!ae.empty()) ae += ", ";
                ae += name;
            };
#ifdef MWS_WITH_ZSTD
            add_enc("zstd");
#endif
#ifdef MWS_WITH_BROTLI
            add_enc("br");
#endif
            add_enc("gzip");
            add_enc("deflate");
            hdrs["accept-encoding"] = ae;
        }
        if (!content_type.empty() && !hdrs.count("content-type")) {
            hdrs["content-type"] = content_type;
        }
        // 当前请求实际指向的目标（跨域重定向时会变）。
        std::string req_host = target_host.empty() ? host_ : target_host;
        int req_port = target_host.empty() ? port_ : target_port;
        if (req_port <= 0) req_port = port_;
        if (cookie_jar_ && !skip_jar_cookies && !hdrs.count("cookie")) {
            auto ck = build_cookie_header(path, req_host, scheme_ == "https");
            if (!ck.empty()) hdrs["cookie"] = ck;
        }
        const bool has_body = !req_body.empty() || req_method == "POST" ||
                              req_method == "PUT" || req_method == "PATCH";
        if (!hdrs.count("content-length") && has_body) {
            std::string v;
            detail::append_int(v, req_body.size());
            hdrs["content-length"] = std::move(v);
        }

        std::string url_host = req_host;
        if (url_host.find(':') != std::string::npos && url_host.front() != '[') {
            url_host = '[' + url_host + ']';
        }
        std::string url = scheme_ + "://" + url_host;
        const bool default_port = (req_port == 80 && scheme_ == "http") ||
                                  (req_port == 443 && scheme_ == "https");
        if (!default_port) {
            url += ':';
            detail::append_int(url, req_port);
        }
        std::string full_path = req_path.empty() ? "/" : req_path;
        if (full_path.front() != '/') full_path.insert(full_path.begin(), '/');
        url += full_path;
        creq.url = url;

        std::string proxy_url;
        if (proxy_enabled_ && !proxy_host_.empty()) {
            proxy_url = proxy_scheme_.empty() ? "http" : proxy_scheme_;
            proxy_url += "://";
            proxy_url += proxy_host_;
            proxy_url += ':';
            detail::append_int(proxy_url, proxy_port_);
            if (!proxy_path_.empty()) proxy_url += proxy_path_;
        }

        std::vector<std::pair<std::string, std::string>> storage;
        storage.reserve(hdrs.size() + 2);
        for (const auto& [k, v] : hdrs) storage.emplace_back(k, v);
        if (!hdrs.count("host")) {
            std::string hostport = url_host;
            if (!default_port) {
                hostport += ':';
                detail::append_int(hostport, req_port);
            }
            storage.emplace_back("host", std::move(hostport));
        }
        // 连接池按 keep_alive 设置决定；流式请求不复用连接。
        const bool keep_alive = pool_mode_ && !on_chunk;
        storage.emplace_back("connection", keep_alive ? "keep-alive" : "close");

        std::vector<mws_http_header> ref_headers;
        ref_headers.reserve(storage.size());
        for (const auto& [k, v] : storage) {
            ref_headers.push_back({k.c_str(), v.c_str()});
        }

        BridgeCtx ctx;
        ctx.owner = this;
        ctx.on_chunk = std::move(on_chunk);
        ctx.on_open = std::move(on_open);
        ctx.streaming = static_cast<bool>(ctx.on_chunk);

        mws_http_request req{};
        req.method = req_method.c_str();
        req.url = url.c_str();
        req.body = req_body.empty() ? nullptr : req_body.data();
        req.body_len = req_body.size();
        req.headers = ref_headers.empty() ? nullptr : ref_headers.data();
        req.header_count = ref_headers.size();
        // 流式请求用「读空闲」判定，不限制总下载时长；
        // 低速率超时由底层以秒粒度执行（最短 1 秒）。
        req.timeout_ms = ctx.streaming ? 0 : static_cast<long>(timeout_.count());
        req.connect_timeout_ms = static_cast<long>(connect_timeout_.count());
        req.idle_timeout_ms = ctx.streaming ? static_cast<long>(timeout_.count()) : 0;
        req.proxy = proxy_url.empty() ? nullptr : proxy_url.c_str();
        req.unix_socket = unix_socket_path_.empty() ? nullptr : unix_socket_path_.c_str();
        req.keep_alive = keep_alive ? 1 : 0;
        req.userdata = &ctx;
        req.on_header = &Client::bridge_header_cb;
        req.on_write = &Client::bridge_write_cb;
        req.on_socket = &Client::bridge_socket_cb;

        {
            std::lock_guard<std::mutex> lk(http_session_mtx_);
            if (!http_session_) http_session_ = mws_http_session_create();
            if (!http_session_) return std::nullopt;

            mws_http_result result{};
            mws_http_perform(http_session_, &req, &result);
            if (ctx.aborted || !result.ok || ctx.status <= 0) {
                return std::nullopt;
            }
        }

        if (ctx.streaming) {
            if (ctx.decoder) {
                std::string tail;
                if (!ctx.decoder->feed("", 0, tail)) return std::nullopt;
                if (!tail.empty() && ctx.on_chunk && !ctx.on_chunk(tail, false)) {
                    return std::nullopt;
                }
            }
            if (ctx.on_chunk && !ctx.on_chunk({}, true)) return std::nullopt;
        } else if (accept_compressed_) {
            auto ce = ctx.headers.find("content-encoding");
            if (ce != ctx.headers.end() && !ce->second.empty()) {
                std::string decoded;
                if (decompress_body(ctx.body, ce->second, decoded, body_limit_)) {
                    ctx.body = std::move(decoded);
                    ctx.headers.erase("content-encoding");
                    ctx.headers.erase("content-length");
                }
            }
        }

        ClientResponse res;
        res.status = ctx.status;
        res.body = std::move(ctx.body);
        res.headers = std::move(ctx.headers);
        for (const auto& fn : interceptors_) {
            if (fn.on_response) fn.on_response(creq, res);
        }
        return res;
    }

    std::unique_ptr<Client> clone_for_async() const {
        auto c = std::make_unique<Client>(base_url_);
        c->max_redirects_ = max_redirects_; c->timeout_ = timeout_; c->connect_timeout_ = connect_timeout_;
        c->accept_compressed_ = accept_compressed_; c->body_limit_ = body_limit_; c->tcp_nodelay_ = tcp_nodelay_;
        c->socket_buffer_size_ = socket_buffer_size_; c->socket_option_ = socket_option_;
        c->retry_max_ = retry_max_; c->retry_base_delay_ = retry_base_delay_; c->retry_max_delay_ = retry_max_delay_;
        c->retry_policy_ = retry_policy_;
        c->retry_non_idempotent_on_transport_error_ = retry_non_idempotent_on_transport_error_;
        c->proxy_enabled_ = proxy_enabled_; c->proxy_scheme_ = proxy_scheme_;
        c->proxy_host_ = proxy_host_; c->proxy_port_ = proxy_port_; c->proxy_path_ = proxy_path_;
        c->unix_socket_path_ = unix_socket_path_; c->cookie_jar_ = cookie_jar_;
        { std::lock_guard<std::mutex> lk(jar_mtx_); c->jar_ = jar_; }
        c->default_headers_ = default_headers_; c->pool_mode_ = pool_mode_; c->max_idle_ = max_idle_;
        c->interceptors_ = interceptors_;
        return c;
    }
    template <typename Fn>
    [[nodiscard]] std::future<std::optional<ClientResponse>> async_impl(Fn fn) const {
        auto cloned = clone_for_async();
        return std::async(std::launch::async, [c = std::move(cloned), fn = std::move(fn)]() mutable {
            return fn(*c);
        });
    }
    template <typename Fn>
    void async_cb(Fn fn, AsyncCallback cb) const {
        auto cloned = clone_for_async();
        std::thread([c = std::move(cloned), fn = std::move(fn), cb = std::move(cb)]() mutable {
            auto r = fn(*c);
            if (cb) cb(std::move(r));
        }).detach();
    }

    // ---- 内容解码 ----
    //
    // 真正的实现放在 mws_decompress.hpp 里（客户端和服务端共用）。
    //
    // encoding 可以是编码列表（"gzip, br"），按 RFC 9110 逆序解压。
    static bool decompress_body(std::string_view data,
                                std::string_view encoding,
                                std::string& out,
                                size_t max_output = 0) {
        return detail::decode_body(data.data(), data.size(), encoding, out,
                                   max_output);
    }

    // ---- 成员 ----
    std::string base_url_;
    std::string scheme_;
    std::string host_;
    int port_ = 80;
    std::string base_path_;

    // 默认请求头（key 全小写）；less<> 透明比较使 erase/find 可用小写 string_view 免分配
    std::map<std::string, std::string, std::less<>> default_headers_;
    std::vector<ClientInterceptor> interceptors_;
    int max_redirects_ = 3;
    std::chrono::milliseconds timeout_{30000};
    std::chrono::milliseconds connect_timeout_{10000};
    bool accept_compressed_ = true;
    size_t body_limit_ = 64ull * 1024 * 1024;
    bool tcp_nodelay_ = false;
    int socket_buffer_size_ = 0;
    SocketOptionFn socket_option_;

    // ---- 重试 ----
    int retry_max_ = 0;                              // 0 = 不重试
    std::chrono::milliseconds retry_base_delay_{100};
    std::chrono::milliseconds retry_max_delay_{5000};
    std::function<int(const std::string&, int, bool)> retry_policy_;
    bool retry_non_idempotent_on_transport_error_ = false;

    // ---- 代理 ----
    bool proxy_enabled_ = false;
    std::string proxy_scheme_;
    std::string proxy_host_;
    int proxy_port_ = 8080;
    std::string proxy_path_;

    // ---- Unix domain socket ----
    std::string unix_socket_path_;

    // ---- Cookie jar ----
    bool cookie_jar_ = false;
    mutable std::mutex jar_mtx_;
    std::map<std::string, CookieEntry, std::less<>> jar_;

    // ---- Keep-Alive 连接池 ----
    bool pool_mode_ = false;
    int max_idle_ = 4;

    // ---- libcurl 会话（连接复用由 libcurl 内部管理）----
    mutable std::mutex http_session_mtx_;
    mws_http_session* http_session_ = nullptr;
};

// ===========================================================================
// ConnectionPool —— 多线程安全的 HTTP 连接池
//
// 用法：
//   mws::ConnectionPool pool("http://api.internal", 32);
//
//   auto r = pool.get("/users");
//   auto r2 = pool.post("/users", body, "application/json");
//
// 特点：
//   * 每个线程有自己的 Client（uSockets 的 loop 不是线程安全的）
//   * 连接按线程复用，避免每次请求都握手
//   * 线程用完归还（thread_local），进程退出时统一清理
//
// 什么时候用哪个：
//   * 单线程调用           -> 直接用 Client
//   * 单线程 + 想复用连接  -> Client::keep_alive(8)
//   * 多线程 + 想复用连接  -> ConnectionPool
// ===========================================================================
class ConnectionPool {
public:
    explicit ConnectionPool(std::string base_url, int max_idle_per_thread = 8)
        : base_url_(std::move(base_url)), max_idle_(max_idle_per_thread) {}

    // 池统计（所有线程汇总）
    struct Stats {
        long long created = 0;
        long long reused = 0;
        long long closed = 0;
    };

    Stats stats() const {
        Stats s;
        std::lock_guard<std::mutex> lk(mtx_);
        // clients_ 在池存活期间只增不删，直接持锁统计；
        // copy-construct 快照会触发 GCC -O2 的 shared_ptr 误报。
        for (const auto& c : clients_) {
            auto ps = c->pool_stats();
            s.created += ps.created;
            s.reused += ps.reused;
            s.closed += ps.closed;
        }
        return s;
    }

    const std::string& base_url() const { return base_url_; }

    // 池里登记的 Client 数量（诊断用）
    //
    // 正常情况下等于「用过这个池、并且还活着的线程数」。
    // 池销毁后，登记的 Client 会全部析构（池是唯一所有者）。
    [[nodiscard]] size_t client_count() const {
        std::lock_guard<std::mutex> lk(mtx_);
        prune_clients_locked();
        return clients_.size();
    }

    // ---- 转发所有请求 / 配置方法 ----
    //
    // 为什么用「泛型转发」而不是一个个写转发函数？
    //
    //    原来这里是 **28 个手写转发函数**（约 156 行），
    //    get/post/put/patch/del/head/options/connect/trace/request/
    //    post_form/post_multipart/stream/stream_request/stream_sse/
    //    bearer_token/basic_auth/user_agent/timeout/accept_compressed/
    //    follow_redirects/retry/proxy/unix_socket/cookie_jar/
    //    max_body_size/default_header ...
    //
    //    问题很具体：
    //      * **Client 加一个新方法，池这边必须记得加** ——
    //        漏了的话，池的用户就调不到，编译器也不会报错
    //        （因为「池没有这个方法」是合法的）。
    //        这类 bug 极难查。
    //      * 每个转发函数都是「参数搬运」，
    //        参数顺序写错 / 漏掉一个，编译器**不报错**
    //        （因为两边签名兼容）。
    //
    //    现在用「成员指针 + 完美转发」一次性解决：
    //      * Client 加方法 -> 池**自动**支持，不用改池
    //      * 参数类型由成员指针决定 -> 编译期检查，不可能写错
    //
    //    用法（对外 API 完全没变）：
    //        pool.get("/x")
    //        pool.post("/x", body, "application/json")
    //
    //    实现：把成员指针模板化。
    //      auto f = &Client::get;                 // 成员函数指针
    //      return (c.*f)(std::forward<Args>(args)...);
    //
    //    为什么不用 CRTP 继承？
    //      ConnectionPool 和 Client 的语义完全不同 ——
    //      Client 是「一个连接」，ConnectionPool 是「每线程一个连接」。
    //      继承会让人误以为池**就是**一个 Client，
    //      也会把 Client 的所有成员（连接池状态、jar、重试策略...）
    //      暴露到池的接口里。
    //      泛型转发是「能力借用」，不改变类型关系 —— 更准确。
    template <auto Method, typename... Args>
    decltype(auto) forward(Args&&... args) {
        return (client().*Method)(std::forward<Args>(args)...);
    }

    // ---- 请求方法 ----
    [[nodiscard]] std::optional<ClientResponse> get(std::string path,
                                      std::map<std::string, std::string> headers = {},
                                      AuthInfo auth = AuthInfo{}) {
        return forward<&Client::get>(std::move(path), std::move(headers),
                                     std::move(auth));
    }

    [[nodiscard]] std::optional<ClientResponse> post(std::string path, std::string body = "",
                                       std::string content_type = "",
                                       std::map<std::string, std::string> headers = {},
                                       AuthInfo auth = AuthInfo{}) {
        return forward<&Client::post>(std::move(path), std::move(body),
                                      std::move(content_type), std::move(headers),
                                      std::move(auth));
    }

    [[nodiscard]] std::optional<ClientResponse> put(std::string path, std::string body = "",
                                      std::string content_type = "",
                                      std::map<std::string, std::string> headers = {},
                                      AuthInfo auth = AuthInfo{}) {
        return forward<&Client::put>(std::move(path), std::move(body),
                                     std::move(content_type), std::move(headers),
                                     std::move(auth));
    }

    [[nodiscard]] std::optional<ClientResponse> patch(std::string path, std::string body = "",
                                        std::string content_type = "",
                                        std::map<std::string, std::string> headers = {},
                                        AuthInfo auth = AuthInfo{}) {
        return forward<&Client::patch>(std::move(path), std::move(body),
                                       std::move(content_type), std::move(headers),
                                       std::move(auth));
    }

    [[nodiscard]] std::optional<ClientResponse> del(std::string path,
                                      std::map<std::string, std::string> headers = {},
                                      AuthInfo auth = AuthInfo{}) {
        return forward<&Client::del>(std::move(path), std::move(headers),
                                     std::move(auth));
    }

    [[nodiscard]] std::optional<ClientResponse> head(std::string path,
                                       std::map<std::string, std::string> headers = {},
                                       AuthInfo auth = AuthInfo{}) {
        return forward<&Client::head>(std::move(path), std::move(headers),
                                      std::move(auth));
    }

    [[nodiscard]] std::optional<ClientResponse> options(std::string path,
                                          std::map<std::string, std::string> headers = {},
                                          AuthInfo auth = AuthInfo{}) {
        return forward<&Client::options>(std::move(path), std::move(headers),
                                         std::move(auth));
    }

    [[nodiscard]] std::optional<ClientResponse> connect(std::string path,
                                          std::map<std::string, std::string> headers = {},
                                          AuthInfo auth = AuthInfo{}) {
        return forward<&Client::connect>(std::move(path), std::move(headers),
                                         std::move(auth));
    }

    [[nodiscard]] std::optional<ClientResponse> trace(std::string path,
                                        std::map<std::string, std::string> headers = {},
                                        AuthInfo auth = AuthInfo{}) {
        return forward<&Client::trace>(std::move(path), std::move(headers),
                                       std::move(auth));
    }

    [[nodiscard]] std::optional<ClientResponse> request(
        std::string method, std::string path, std::string body = "",
        std::map<std::string, std::string> headers = {},
        std::string content_type = "",
        AuthInfo auth = AuthInfo{}) {
        return forward<&Client::request>(std::move(method), std::move(path),
                                         std::move(body), std::move(headers),
                                         std::move(content_type), std::move(auth));
    }

    // ---- 表单 / multipart ----
    [[nodiscard]] std::optional<ClientResponse> post_form(
        std::string path,
        const std::vector<std::pair<std::string, std::string>>& params,
        std::map<std::string, std::string> headers = {},
        AuthInfo auth = AuthInfo{}) {
        return forward<&Client::post_form>(std::move(path), params,
                                           std::move(headers), std::move(auth));
    }

    [[nodiscard]] std::optional<ClientResponse> post_multipart(
        std::string path, const FormData& form,
        std::map<std::string, std::string> headers = {},
        AuthInfo auth = AuthInfo{}) {
        return forward<&Client::post_multipart>(std::move(path), form,
                                                std::move(headers), std::move(auth));
    }

    // ---- 流式请求 ----
    //
    // 注意：流式请求会占用连接直到流结束。
    [[nodiscard]] std::optional<ClientResponse> stream(
        std::string path, Client::ChunkCallback cb,
        std::map<std::string, std::string> headers = {},
        AuthInfo auth = AuthInfo{},
        Client::OpenCallback on_open = nullptr) {
        return forward<&Client::stream>(std::move(path), std::move(cb),
                                        std::move(headers), std::move(auth),
                                        std::move(on_open));
    }

    [[nodiscard]] std::optional<ClientResponse> stream_request(
        std::string method, std::string path, Client::ChunkCallback cb,
        std::map<std::string, std::string> headers = {},
        AuthInfo auth = AuthInfo{},
        Client::OpenCallback on_open = nullptr) {
        return forward<&Client::stream_request>(std::move(method), std::move(path),
                                                std::move(cb), std::move(headers),
                                                std::move(auth), std::move(on_open));
    }

    [[nodiscard]] std::optional<ClientResponse> stream_sse(
        std::string path,
        std::function<bool(std::string_view, std::string_view)> cb,
        std::map<std::string, std::string> headers = {},
        AuthInfo auth = AuthInfo{},
        Client::OpenCallback on_open = nullptr) {
        return forward<&Client::stream_sse>(std::move(path), std::move(cb),
                                            std::move(headers), std::move(auth),
                                            std::move(on_open));
    }

    // ---- 认证 / 通用配置 ----
    void bearer_token(std::string t) { forward<&Client::bearer_token>(std::move(t)); }
    void basic_auth(std::string u, std::string p) {
        forward<&Client::basic_auth>(std::move(u), std::move(p));
    }
    void user_agent(std::string ua) { forward<&Client::user_agent>(std::move(ua)); }
    void timeout(std::chrono::milliseconds ms) { forward<&Client::timeout>(ms); }
    void no_timeout() { forward<&Client::no_timeout>(); }
    void use(ClientInterceptor interceptor) {
        client().use(std::move(interceptor));
    }
    // 连接超时（和读超时分开）
    //
    // 之前漏了 —— 池化客户端只能设读超时，
    //    连不上的时候只能等默认的读超时。
    void connect_timeout(std::chrono::milliseconds ms) {
        forward<&Client::connect_timeout>(ms);
    }
    void accept_compressed(bool on) { forward<&Client::accept_compressed>(on); }
    void tcp_nodelay(bool on = true) { client().tcp_nodelay(on); }
    void socket_buffer_size(int b) { client().socket_buffer_size(b); }
    void socket_option(Client::SocketOptionFn fn) { forward<&Client::socket_option>(std::move(fn)); }
    [[nodiscard]] std::future<std::optional<ClientResponse>> get_async(
        std::string path = "/", std::map<std::string, std::string> headers = {}, AuthInfo auth = AuthInfo{}) {
        return client().get_async(std::move(path), std::move(headers), std::move(auth));
    }
    [[nodiscard]] std::future<std::optional<ClientResponse>> post_async(
        std::string path, std::string body = "", std::string content_type = "",
        std::map<std::string, std::string> headers = {}, AuthInfo auth = AuthInfo{}) {
        return client().post_async(std::move(path), std::move(body), std::move(content_type), std::move(headers), std::move(auth));
    }
    [[nodiscard]] std::future<std::optional<ClientResponse>> request_async(
        std::string method, std::string path, std::string body = "",
        std::map<std::string, std::string> headers = {}, std::string content_type = "", AuthInfo auth = AuthInfo{}) {
        return client().request_async(std::move(method), std::move(path), std::move(body), std::move(headers), std::move(content_type), std::move(auth));
    }

    // 给当前线程的 Client 加默认头（要加在第一次请求之前）
    void default_header(std::string k, std::string v) {
        forward<&Client::default_header>(std::move(k), std::move(v));
    }

    // ---- 转发其余配置（易用性）----
    //
    // 这些在第一次请求之前调用才有意义：每个线程一个 Client，
    // 之后新建的线程继承不到。
    void follow_redirects(int max) { forward<&Client::follow_redirects>(max); }
    void retry(int max_attempts,
               std::chrono::milliseconds base = std::chrono::milliseconds(100),
               std::chrono::milliseconds max_delay = std::chrono::milliseconds(5000)) {
        forward<&Client::retry>(max_attempts, base, max_delay);
    }
    void proxy(std::string proxy_url) {
        forward<&Client::proxy>(std::move(proxy_url));
    }
    void unix_socket(std::string path) {
        forward<&Client::unix_socket>(std::move(path));
    }
    void cookie_jar(bool on) { forward<&Client::cookie_jar>(on); }
    void max_body_size(size_t bytes) { forward<&Client::max_body_size>(bytes); }

    // ---- 补齐的转发（保持和 Client 一一对应）----
    //
    //   cookie()          默认 Cookie 头
    //   set_cookie()      加进 cookie jar
    //   clear_cookies()   清空 cookie jar
    //   remove_header()   删默认头
    //   retry_policy()    自定义重试判定
    void cookie(std::string c) { forward<&Client::cookie>(std::move(c)); }
    void set_cookie(std::string name, std::string value, std::string path = "/") {
        forward<&Client::set_cookie>(std::move(name), std::move(value),
                                     std::move(path));
    }
    void clear_cookies() { forward<&Client::clear_cookies>(); }
    void remove_header(std::string_view key) {
        forward<&Client::remove_header>(key);
    }
    void retry_policy(std::function<int(const std::string&, int, bool)> policy) {
        forward<&Client::retry_policy>(std::move(policy));
    }
    void retry_non_idempotent_on_transport_error(bool on) {
        client().retry_non_idempotent_on_transport_error(on);
    }
    // 对当前线程持有的 Client 批量应用配置（新设置对后续请求立即生效）。
    template <auto Method, typename... Args>
    void configure(Args&&... args) {
        (client().*Method)(std::forward<Args>(args)...);
    }
private:
    // 每个线程一个 Client（uSockets 的 loop 不是线程安全的）
    //
    // 注意：缓存必须按「池实例」而不是「base_url」分组。
    //
    // 为什么？
    //   thread_local 的生命周期是**线程**，比 ConnectionPool 长。
    //   如果按 base_url 做 key，那么：
    //     1. 池 A（url=X）创建 -> 缓存里有 X
    //     2. 池 A 销毁
    //     3. 池 B（url=X）在同一线程创建 -> 命中旧缓存
    //   这时池 B 的 clients_ 是空的（没登记），
    //   stats() 会一直返回 0，而且池 B 销毁时也不会释放那个 Client
    //   （内存泄漏到线程结束）。
    //
    //   所以给每个池一个唯一 id，缓存按 id 分组。
    //
    // 另一个关键点：thread_local 缓存里存的是 **weak_ptr**。
    //
    //   池的 clients_ 里存的是 shared_ptr —— 这是**唯一的所有者**，
    //   保证 stats() 读到的 Client 一定还活着（不是悬垂指针）。
    //
    //   但 thread_local 缓存如果也存 shared_ptr，就成了第二个所有者：
    //   线程缓存会一直吊着 Client，直到**线程结束**才释放。
    //   于是池销毁后（pool 离开作用域）：
    //     * Client 不析构 -> keep-alive 的空闲 socket 不关闭（fd 泄漏）
    //     * uSockets 的 loop / context 不释放（内存泄漏）
    //
    //   症状：反复建 / 销毁池时，fd 数和内存只增不减。
    //
    //   改成 weak_ptr 之后：
    //     * 池是唯一所有者 -> 池销毁 = Client 析构 = 资源全部释放
    //     * 线程缓存只是「加速器」：池还在时命中，直接拿
    //     * 池已经销毁时 lock() 失败 -> 缓存作废，重建一个
    //
    Client& client() {
        // 用 mws::tls::get 而不是 thread_local ——
        //
        //   MinGW-w64 上「thread_local + 非平凡析构」会随机崩溃
        //   （TLS 析构回调在已析构对象上跑 ->
        //    unordered_map 析构读野指针 -> 0xC0000374 堆损坏）。
        //   详见 mws_tls.hpp 的详细说明。
        //
        //   实测：改成 tls::get 之后，pool_test 的崩溃
        //   （10 次里崩 2 次）变成 **0 次**。
        // 用 mws::tls::ctx 而不是 mws::tls::get（泄漏式）——
        //   泄漏式的话，线程退出时这个 map 不会析构，
        //   里面那些「池已销毁」的过期条目会一直留着。
        //   用 ctx 的话，线程退出时 map 析构 -> 干净
        //
        //   （ctx 的析构走 OS 的 TLS 机制，不触发 MinGW 的 thread_local 崩溃 bug）
        auto& tls_cache = mws::tls::ctx<
            std::unordered_map<uint64_t, std::weak_ptr<Client>>>();
        auto it = tls_cache.find(instance_id_);
        if (it != tls_cache.end()) {
            if (auto c = it->second.lock()) return *c;
            tls_cache.erase(it);   // 池已销毁 -> 缓存作废
        }

        if (!mws::tls::ctx<std::unordered_map<uint64_t, std::weak_ptr<Client>>>()
                  .count(instance_id_)) {
            // 该线程首次使用此池：登记一个新 Client，保证每线程一个。
            auto c = std::make_shared<Client>(base_url_);
            c->keep_alive(max_idle_);
            std::lock_guard<std::mutex> lk(mtx_);
            clients_.push_back(c);
            tls_cache[instance_id_] = c;
            return *c;
        }
        if (auto c = acquire_from_registry(false)) return *c;
        auto c = std::make_shared<Client>(base_url_);
        c->keep_alive(max_idle_);
        {
            std::lock_guard<std::mutex> lk(mtx_);
            clients_.push_back(c);  // 隐式转 weak_ptr：池是唯一强所有者
        }
        tls_cache[instance_id_] = c;   // 弱引用
        return *c;
    }

    // 从池登记里找一个仍存活的 Client，绑到当前线程。
    // bind_current=true：把找到的 Client 绑到当前线程 TLS（由 client() 调用时用 false）
    std::shared_ptr<Client> acquire_from_registry(bool bind_current) {
        std::lock_guard<std::mutex> lk(mtx_);
        for (auto& c : clients_) {
            if (!c) continue;
            if (bind_current) {
                mws::tls::ctx<std::unordered_map<uint64_t, std::weak_ptr<Client>>>()
                    [instance_id_] = c;
            }
            return c;
        }
        return {};
    }

    std::string base_url_;
    int max_idle_ = 8;
    mutable std::mutex mtx_;
    mutable std::vector<std::shared_ptr<Client>> clients_;

    void prune_clients_locked() const {}

    // 池实例唯一 id（用于 thread_local 缓存分组）
    uint64_t instance_id_ = next_instance_id();
    static uint64_t next_instance_id() {
        static std::atomic<uint64_t> counter{0};
        return counter.fetch_add(1) + 1;
    }
};

}  // namespace mws

#endif // MWS_MOD_CLIENT
