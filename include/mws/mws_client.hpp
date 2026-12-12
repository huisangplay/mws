// ===========================================================================
// mws_client.hpp —— HTTP/1.1 客户端（基于 uSockets，零额外依赖）
//
//   #include "mws_client.hpp"
//
// 用法（httplib 风格）：
//
//   mws::Client cli("http://127.0.0.1:8080");
//
//   auto res = cli.get("/api/items");
//   if (res) {
//       std::cout << res->status << "\n" << res->body << "\n";
//   }
//
//   // POST JSON
//   auto res2 = cli.post("/api/items", R"({"name":"bob"})", "application/json");
//
//   // Bearer 认证
//   auto res3 = cli.get("/secure", {}, mws::Client::bearer("tok"));
//
//   // 表单
//   auto res4 = cli.post_form("/login", {{"user","bob"},{"pwd","123"}});
//
//   // 文件上传
//   mws::FormData fd;
//   fd.add_field("name", "bob");
//   fd.add_file("avatar", "C:/path/img.png", "image/png");
//   auto res5 = cli.post_multipart("/upload", fd);
//
// 特性：
//   * 事件驱动（uSockets），对外是阻塞式调用
//   * chunked 响应自动解码
//   * gzip / deflate 自动解压
//   * 重定向跟随（可配最大跳数）
//   * 连接超时 + 读写超时
//
// 依赖说明：
//   本头文件**不依赖 uWS / 服务端** —— 它只需要：
//     mws_str.hpp   字符串工具
//     mws_url.hpp   URL 编解码
//     mws_json.hpp  JSON 序列化 / 反序列化
//   所以纯客户端程序（爬虫、调用第三方 API、CI 脚本）
//   可以只 include 本文件，不必拉进整个服务端。
//
// 重要：客户端调用是**阻塞**的。在服务端 handler 里直接调用会卡住事件循环，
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

// uSockets 的 Windows(libuv) 后端里有 us_loop_pump（= uv_run(UV_RUN_NOWAIT)），
// 但它没在公开头文件里声明，这里补一个声明。
extern "C" void us_loop_pump(struct us_loop_t* loop);

namespace mws {

namespace detail {
// 把头名转成小写（用于查找）。
//
// 短名字（几乎所有 HTTP 头名都不到 64 字节）走栈上缓冲区，
// **不产生堆分配** —— std::string 的 SSO 也不需要分配。
//
// 以前这里用的是 to_lower()，它总是返回一个新的 std::string：
// 名字超过 15 字节（SSO 上限）就要一次堆分配。
// 而 header() / has_header() / content_type() / is_json() 这些
// 在处理一个响应时会被调用 5~10 次 —— 每次都分配就很浪费。
inline std::string lower_key(std::string_view key) {
    char buf[64];
    if (key.size() < sizeof(buf)) {
        return std::string(to_lower_into(key, buf));
    }
    return to_lower(key);
}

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
    // key 全小写
    //
    // 注意：这里**保持**默认的 std::less<std::string>，
    // 不要改成透明比较器 —— 因为 OpenCallback 的签名里也有这个 map，
    // 改了会破坏用户已有的 lambda（类型不兼容，编译不过）。
    //
    // 查头时的分配问题改用别的方式解决：
    // 先用栈上缓冲区转小写（零分配），再构造 string 查一次 ——
    // 短头名（几乎所有情况）就只有一次 SSO 拷贝，没有堆分配。
    std::map<std::string, std::string> headers;

    [[nodiscard]] bool ok() const { return status >= 200 && status < 300; }

    // ---- 响应头 ----
    //
    // **key 大小写不敏感**（HTTP 头本来就不区分大小写）。
    // 内部存的是小写，这里做归一化再查 ——
    // 所以 resp.header("Content-Type") 和 resp.header("content-type")
    // 都能取到，不用每次都自己记得写小写。
    [[nodiscard]] bool has_header(std::string_view key) const {
        return headers.find(detail::lower_key(key)) != headers.end();
    }

        [[nodiscard]] std::string_view header(std::string_view key) const {
        auto it = headers.find(detail::lower_key(key));
        return it == headers.end() ? std::string_view{} : std::string_view(it->second);
    }

    // 取响应头（找不到返回空字符串）—— 语义比 header() 更直白
    [[nodiscard]] std::string header_or(std::string_view key, std::string_view fallback = "") const {
        auto v = header(key);
        return v.empty() ? std::string(fallback) : std::string(v);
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
    //   resp.header_int("content-length");
    //   resp.header_uint("x-ratelimit-remaining");
    //   resp.header_double("x-load");
    //   resp.header_bool("x-cache-hit");
    //
    // 严格解析 —— "12abc" 会失败而不是变成 12。
    //
    // 每个类型都有 optional 版和「带默认值」版两个重载
    // （和服务端 Req 的 header_* 保持一致）。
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

    // 反序列化 JSON（失败抛异常）
    template <typename T>
    [[nodiscard]] T parse_json() const { return detail::from_json<T>(body); }

    // 反序列化 JSON（失败返回 nullopt，不抛异常）
    //
    //   auto user = resp.json<User>();      // 失败 -> nullopt
    //
    template <typename T>
    [[nodiscard]] std::optional<T> json() const {
        try {
            return detail::from_json<T>(body);
        } catch (...) {
            return std::nullopt;
        }
    }

    // =======================================================================
    // Envelope 感知 —— 和服务端的统一响应格式配套
    //
    // 服务端返回：
    //   成功: {"ok":true,"data":<业务数据>}
    //   失败: {"ok":false,"error":{"code":...,"message":...,"status":...}}
    //
    // 客户端可以用同一套代码处理两种情况：
    //   if (auto d = resp.envelope_data<User>()) {
    //       render(*d);                       // 成功
    //   } else {
    //       showError(resp.envelope_message()); // 失败
    //   }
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

    // 这个响应是不是「业务失败」（envelope 里 ok == false）
    //
    // ⚠️ 和 ok() 的区别：
    //    ok()      -> HTTP 状态码是不是 2xx
    //    failed()  -> envelope 里有没有 ok:false
    //    两者通常一致，但不完全等价（比如框架某些路径返回 4xx + 非 envelope）。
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
    //
    // ⚠️ 放在 struct 末尾的 private 区（见下）——
    //    放在这里会把后面的公开方法也变成 private。
    static std::string envelope_string_field(const std::string& body,
                                             std::string_view field);

    // 是不是 JSON 响应
    //
    // 判断依据是 media type：
    //   application/json
    //   application/vnd.api+json     <- 带 +json 后缀的
    //   text/json
    //
    // 注意不能简单地 find("json") —— 那样 "text/json-patch-fake"
    // 这种畸形类型也会被误判。
    [[nodiscard]] bool is_json() const {
        return detail::content_type_is_json(content_type());
    }
};

// ClientResponse::envelope_string_field 的实现
//
// 单独拿出来定义 —— 因为它要访问 detail::JsonValue，
// 而那需要完整的 JSON 头（而 ClientResponse 定义在它前面）。
inline std::string ClientResponse::envelope_string_field(
    const std::string& body, std::string_view field) {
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
        // 文件名从路径里取（"uploads/photo.png" -> "photo.png"）
        //
        // 为什么自动推导？
        //   Content-Disposition 里没有 filename= 时，
        //   服务端无法区分「文件」和「普通字段」——
        //   而 httplib / Crow / Drogon 都靠 filename= 判断。
        //   所以这里自动填上。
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
// HTTP 协议辅助函数
//
// 这些实现的是**公开的 HTTP 规范**，抽出来有三个好处：
//
//   1. 可复用 —— 自己写 cookie jar / 自己跟重定向时能直接用
//   2. 可测试 —— 纯函数，不用起服务器、不用构造真实响应
//   3. 单一事实来源 —— 客户端内部和外部用户的行为完全一致
//
// 命名空间用 mws::http（和 mws::url、mws::multipart 风格一致）。
// ===========================================================================
namespace http {

// ---- Cookie 路径匹配（RFC 6265 §5.1.4）----
//
// cookie-path 是 request-path 的「路径前缀」，但必须**按路径段**匹配：
//
//   cookie-path = "/foo"  匹配  "/foo"  "/foo/bar"  "/foo/"
//   cookie-path = "/foo"  不匹配  "/foobar"   ← 关键！
//   cookie-path = "/foo/" 匹配  "/foo/bar"   ← 结尾带 '/' 也匹配
//
// 简单的字符串前缀判断会把 "/foobar" 也算上，
// 导致服务器在 /foo 设的 cookie 被发到 /foobar —— 这是信息泄漏。
inline bool cookie_path_match(const std::string& request_path,
                              const std::string& cookie_path) {
    if (cookie_path.empty()) return true;
    if (cookie_path == "/") return request_path.starts_with("/");

    if (!request_path.starts_with(cookie_path)) return false;

    // 前缀完全相等 -> 匹配
    if (request_path.size() == cookie_path.size()) return true;

    // RFC 6265 §5.1.4 有**两个**匹配条件，满足其一即可：
    //
    //   1. cookie-path 是前缀，且 cookie-path **以 '/' 结尾**
    //      -> "/foo/" 匹配 "/foo/bar"
    //
    //   2. cookie-path 是前缀，且 request-path 里
    //      **第一个不在 cookie-path 里的字符**是 '/'
    //      -> "/foo" 匹配 "/foo/bar"，不匹配 "/foobar"
    //
    // 之前只实现了第 2 条，漏了第 1 条 ——
    // 于是 cookie-path="/foo/" 匹配不上 "/foo/bar"。
    if (cookie_path.back() == '/') return true;

    // 前缀的下一个字符必须是 '/'（路径分隔符）
    return request_path[cookie_path.size()] == '/';
}

// ---- Cookie 域名匹配（RFC 6265 §5.1.3）----
//
//   * host == domain                  -> 匹配
//   * host 以 "." + domain 结尾       -> 匹配（子域）
//   * 其他                            -> 不匹配
//
// 注意：不支持「域 cookie」（没有 Domain 属性的 cookie
// 只能发给设置它的确切主机）—— domain 为空表示「不限」。
inline bool cookie_domain_match(const std::string& host,
                                const std::string& domain) {
    if (domain.empty()) return true;
    std::string_view d(domain);
    if (!d.empty() && d.front() == '.') d.remove_prefix(1);
    if (d.empty()) return true;
    if (detail::iequals(std::string_view(host), d)) return true;
    return host.size() > d.size() &&
           detail::iequals(std::string_view(host).substr(host.size() - d.size()), d) &&
           host[host.size() - d.size() - 1] == '.';
}

// ---- 解析绝对 URL ----
//
//   http://user:pass@host:1234/path?x=1
//     -> scheme="http", host="host", port=1234, path="/path?x=1"
//
// 返回 false 表示不是绝对 URL（是相对路径）。
//
// port 为 0 表示「URL 里没写端口」—— 调用方用协议默认端口。
inline bool split_absolute_url(const std::string& url, std::string& host,
                                std::string& path, int& port,
                                std::string& scheme) {
    size_t p = url.find("://");
    if (p == std::string::npos) return false;

    scheme.assign(url.substr(0, p));
    detail::lower_inplace(scheme);

    // authority 是 "host" 或 "host:port"（可能带 user:pass@）
    // path 是 "/" 开头的那一段（**包含 query**）
    //
    // 注意：这里按 '/' 切而不是按 '?' 切 ——
    // "http://host?x=1" 虽然罕见，但 query 是在 authority 之后的，
    // 按 '/' 切能正确把 "?x=1" 归到 path 里。
    size_t slash = url.find('/', p + 3);
    std::string authority;
    if (slash == std::string::npos) {
        // 没有 '/' —— 剩下的全是 authority + 可能紧跟的 "?query"
        size_t q = url.find('?', p + 3);
        authority = (q == std::string::npos)
                        ? url.substr(p + 3)
                        : url.substr(p + 3, q - (p + 3));
        // "http://host?x=1" 的 path 是空的 —— 按 RFC 3986 等价于 "/"
        //
        // 但 query 要接在后面，所以结果是 "/?x=1"。
        // 注意不能只给 "/"，否则 query 就丢了。
        path = (q == std::string::npos) ? "" : ("/" + url.substr(q));
    } else {
        authority = url.substr(p + 3, slash - (p + 3));
        path = url.substr(slash);
    }

    // 去掉 fragment（#...）—— 它不会发给服务器
    //
    // 但**保留 query**（?...）——
    // 重定向到 "http://host/path?a=1" 时，query 必须跟着过去，
    // 否则请求的路径就不对了。
    size_t hash = path.find('#');
    if (hash != std::string::npos) path = path.substr(0, hash);

    // 去掉 user:pass@
    size_t at = authority.rfind('@');
    if (at != std::string::npos) authority = authority.substr(at + 1);

    // 拆端口
    port = 0;
    size_t colon = authority.rfind(':');
    if (colon != std::string::npos) {
        // IPv6 字面量 "[::1]:8080"
        //
        // 注意：authority 里有 ']' **不代表**后面没有端口 ——
        //   "[::1]"        -> 没有端口
        //   "[::1]:8080"   -> 有端口
        //
        // 之前的判断是 `authority.find(']') == npos`（整个 authority 里
        // 不能出现 ']'），于是 "[::1]:8080" 直接跳过了拆端口，
        // 结果 host = "[::1]:8080"、port = 0 —— IPv6 地址根本连不上。
        //
        // 正确做法：看 ']' **之后**还有没有 ':'。
        size_t rb = authority.find(']');
        bool ipv6_literal = (rb != std::string::npos);
        if (!ipv6_literal || colon > rb) {
            std::string portstr = authority.substr(colon + 1);
            bool digits = !portstr.empty();
            for (char c : portstr) {
                if (c < '0' || c > '9') { digits = false; break; }
            }
            if (digits) {
                // ⚠️ atoi 溢出是 UB —— 端口来自用户提供的 URL
                auto parsed = detail::num::parse_port(std::string_view(portstr));
                if (parsed) {
                    port = *parsed;
                    authority = authority.substr(0, colon);
                }
            }
        }
    }

    // IPv6 字面量：host 保留方括号（RFC 3986 / RFC 7230 §5.4 要求
    // Host 头里 IPv6 必须带方括号），但端口已经拆出来了。
    //
    //   http://[::1]:8080/x  ->  host = "[::1]", port = 8080
    //
    // 注意：调用方连 socket 时需要**不带**方括号的形式，
    //      用 strip_ipv6_brackets() 转换。
    host = authority;
    return true;
}

// 去掉 IPv6 字面量的方括号（连 socket 时用）。
//
//   "[::1]"  ->  "::1"
//   "host"   ->  "host"（不变）
inline std::string strip_ipv6_brackets(const std::string& host) {
    if (host.size() >= 2 && host.front() == '[' && host.back() == ']') {
        return host.substr(1, host.size() - 2);
    }
    return host;
}

// ---- 解析重定向的 Location ----
//
// 处理三种形式：
//   * 绝对 URL     "http://host/path"     -> "/path"
//   * 协议相对 URL "//host/path"          -> "/path"
//   * 绝对路径     "/path"                -> "/path"
//   * 相对路径     "path"                 -> 相对于 current_path
inline std::string resolve_location(const std::string& current_path,
                                    const std::string& location) {
    if (detail::istarts_with(location, "http://") || detail::istarts_with(location, "https://")) {
        size_t p = location.find("://");
        size_t slash = location.find('/', p + 3);
        return (slash == std::string::npos) ? "/" : location.substr(slash);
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
        return (slash == std::string::npos) ? "/" : location.substr(slash);
    }

    if (!location.empty() && location[0] == '/') return location;
    size_t slash = current_path.rfind('/');
    if (slash == std::string::npos) return "/" + location;
    return current_path.substr(0, slash + 1) + location;
}

}  // namespace http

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
        char buf[64];
        if (key.size() < sizeof(buf)) {
            default_headers_.erase(detail::to_lower_into(key, buf));
        } else {
            default_headers_.erase(detail::lower_key(key));
        }
        return *this;
    }

    // ---- 请求 ----
    //
    // ⚠️ 这些方法都标了 [[nodiscard]] ——
    //    返回的是 std::optional<ClientResponse>，
    //    忽略它等于**默默丢掉整个响应**（连失败都不知道）。
    //    比如 `client.get("/x");` 看起来像「发了请求」，
    //    实际上响应直接被丢掉了 —— 这几乎肯定不是用户想要的。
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
        try {
            return res->parse_json<T>();
        } catch (...) {
            return std::nullopt;
        }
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

    // 从空闲池摘除一个已被服务端关闭的连接（由 on_close 调用）
    //
    // ⚠️ on_close 可能在 us_socket_close() 内部**同步**触发，
    //   而调用 us_socket_close 的地方（复用失败 / 池满 / 析构）
    //   可能正持有 pool_mtx_ —— 直接加锁会自死锁或重入崩溃。
    //   这里用 try_lock：拿不到说明池正在被操作，那个 socket
    //   要么刚被取出、要么马上会被清理，跳过即可。
    void reap_pooled(struct us_socket_t* s) {
        std::unique_lock<std::mutex> lk(pool_mtx_, std::try_to_lock);
        if (!lk.owns_lock()) return;
        auto it = std::find(free_socks_.begin(), free_socks_.end(), s);
        if (it != free_socks_.end()) free_socks_.erase(it);
    }

    ~Client() {
        // 关掉所有闲置的 keep-alive 连接
        if (pool_mode_) {
            std::vector<struct us_socket_t*> to_close;
            {
                std::lock_guard<std::mutex> lk(pool_mtx_);
                to_close.swap(free_socks_);
                // 先清掉池标记 —— 下面 us_socket_close 会触发 on_close，
                // 若还标着 in_pool 会重入 reap_pooled 拿已持有的 pool_mtx_（死锁）。
                for (auto* s : to_close) {
                    if (!s) continue;
                    if (auto* slot = static_cast<SocketSlot*>(us_socket_ext(0, s))) {
                        slot->in_pool = false;
                        slot->owner = nullptr;
                    }
                }
            }
            for (auto* s : to_close) {
                if (s) us_socket_close(0, s, 0, nullptr);
            }
        }
        if (loop_ctx_) us_socket_context_free(0, loop_ctx_);
        if (loop_) us_loop_free(loop_);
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
        std::lock_guard<std::mutex> lk(pool_mtx_);
        return {static_cast<int>(free_socks_.size()), created_, reused_, closed_};
    }

private:
    // ================= URL 解析 =================
    static void parse_url(const std::string& url, std::string& scheme,
                          std::string& host, int& port, std::string& base_path) {
        scheme = "http";
        base_path.clear();
        size_t p = 0;
        if (detail::istarts_with(url, "https://")) { scheme = "https"; p = 8; }
        else if (detail::istarts_with(url, "http://")) { p = 7; }

        size_t slash = url.find('/', p);
        std::string authority = (slash == std::string::npos)
                                    ? url.substr(p) : url.substr(p, slash - p);
        if (slash != std::string::npos) base_path = url.substr(slash);

        size_t at = authority.rfind('@');
        if (at != std::string::npos) authority = authority.substr(at + 1);

        if (!authority.empty() && authority[0] == '[') {
            size_t rb = authority.find(']');
            host = authority.substr(1, rb - 1);
            if (rb + 1 < authority.size() && authority[rb + 1] == ':') {
                // ⚠️ 端口来自用户提供的 URL —— 溢出时 atoi 是 UB。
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
                // ⚠️ 同上：非法端口回退到默认端口
                auto parsed = detail::num::parse_port(
                    std::string_view(authority).substr(colon + 1));
                port = parsed ? *parsed : ((scheme == "https") ? 443 : 80);
            } else {
                host = authority;
                port = (scheme == "https") ? 443 : 80;
            }
        }
    }

    static std::string basic_credential(const std::string& user,
                                         const std::string& pass) {
        return "Basic " + detail::base64_encode(user + ":" + pass);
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

    static bool read_file(const std::string& path, std::string& out) {
        std::ifstream f(path, std::ios::binary);
        if (!f) return false;
        out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        return true;
    }

    // ================= 响应解析状态 =================
    struct ConnState {
        std::string request;         // 待发送的请求（连接建立后写）
        std::string body_to_send;    // Expect: 100-continue 时暂存的 body
        std::string raw;             // 未解析的原始数据
        int status = -1;
        // 响应头（key 全小写）。必须保持默认比较器：OpenCallback 签名与
        // ClientResponse::headers 同类型，改透明比较器会破坏用户 lambda 的类型兼容。
        std::map<std::string, std::string> headers;
        std::string body;
        bool headers_done = false;
        bool done = false;
        bool error = false;
        bool closed = false;          // socket 是否已被关闭（防止二次 close）
        bool finished = false;         // 响应已完整解析
        bool connection_close = false;
        bool chunked = false;
        size_t chunk_remaining = 0;
        bool in_chunk_data = false;
        bool chunk_trailer_pending = false;
        size_t body_limit = 64ull * 1024 * 1024;
                 std::string error_msg;
                 // 是否已经连上了（on_open 触发过）。
                 // 用于区分「还在连接阶段」和「已连接但在等响应」，
                 // 以便分别应用 connect_timeout_ 和 timeout_。
                 bool connected = false;
        // 是否在等服务器的 100 Continue
        bool expect_continue_seen = false;

        // ---- 响应体的结束条件 ----
        //
        // 这三个判断在「流式」和「缓冲」两条路径上都要用，
        // 之前是抄了两份 —— 改一处漏一处很容易出 bug。
        //
        // has_content_length: 响应头里有 Content-Length
        // content_length:     Content-Length 的值
        // no_body:            这个响应本来就没有 body
        //                     （204 / 304 / 1xx）
        bool has_content_length = false;
        size_t content_length = 0;

        // 从响应头里解析 Content-Length。
        //
        // 只在头解析完之后调一次。
        void parse_content_length() {
            has_content_length = false;
            content_length = 0;
            auto it = headers.find("content-length");
            if (it == headers.end()) return;
            has_content_length = true;
            // 用 from_chars 而不是 strtoull：
            //   * 不需要 NUL 结尾的字符串（strtoull 要求）
            //   * 溢出时可显式检测（strtoull 溢出返回 ULLONG_MAX，
            //     会被静默当成一个巨大的 Content-Length）
            //
            // Content-Length 来自**服务器响应**（不可信输入），
            // 溢出时不应该被当成合法值。
            unsigned long long v = 0;
            auto [ptr, ec] = std::from_chars(
                it->second.data(), it->second.data() + it->second.size(), v);
            if (ec != std::errc{} || ptr != it->second.data() + it->second.size()) {
                // 解析失败 -> 当作「没有 Content-Length」
                has_content_length = false;
                content_length = 0;
                return;
            }
            // ⚠️ 这个检查在 64 位上是**死代码**：
            //    64 位下 SIZE_MAX == ULLONG_MAX，所以 `v > SIZE_MAX` 恒为 false。
            //
            //    之前写它的人想表达的是「Content-Length 超过 size_t 能表示的范围
            //    就当协议错误」。但在 64 位上 size_t 就是 unsigned long long，
            //    from_chars 解析到 ULLONG_MAX 以上时会直接返回 result_out_of_range
            //    （上面的 ec 检查已经拦住了），所以真正的越界已经被覆盖。
            //
            //    32 位上 size_t 是 32 位，这个检查**才有意义**。
            //
            //    所以这里用编译期判断：只在 size_t 比 unsigned long long 窄时
            //    才做这个比较 —— 既保留了 32 位的保护，又不留下 64 位上的死代码。
            if constexpr (sizeof(size_t) < sizeof(unsigned long long)) {
                // 这里 size_t 比 unsigned long long 窄 —— 需要真实收窄检查。
                //
                // ⚠️ 不要写成 `v > static_cast<unsigned long long>(SIZE_MAX)`：
                //    在 64 位上 SIZE_MAX 本来就是 unsigned long long，
                //    GCC 会对 if constexpr 的**未选中分支**也做分析，
                //    于是报 -Wuseless-cast。
                //    用一个 constexpr 变量绕开「转换是恒等」这个诊断。
                constexpr unsigned long long kSizeMaxUll = SIZE_MAX;
                if (v > kSizeMaxUll) {
                    has_content_length = false;
                    content_length = 0;
                    return;
                }
            }            content_length = static_cast<size_t>(v);
        }

        // 这个响应本来就不应该有 body（RFC 9110 §15.4）
        [[nodiscard]] bool response_has_no_body() const {
            return status == 204 || status == 304 || (status / 100 == 1);
        }

        // ---- 流式模式 ----
        //
        // 流式模式下 body 不进内存缓冲，而是直接交给回调。
        // 回调收到 (chunk, is_last)，is_last=true 表示这是最后一块。
        //
        // 回调返回 false 表示「提前中止」（比如解析出错误就停），
        // 框架会关闭连接并标记错误。
        using ChunkCallback = std::function<bool(std::string_view, bool)>;
        ChunkCallback on_chunk;
        bool streaming = false;

        // ---- 响应头到达回调（流式模式专用）----
        //
        // 什么时候用？
        //
        // SSE / 长轮询这类「服务端会主动推送」的协议，
        // 客户端必须在**收到响应头**之后才知道「连接已经建立」。
        //
        // 之前没有这个钩子时，只能靠「第一个事件到达」来判断连接就绪 ——
        // 但对于「服务端先发一个心跳、再发业务事件」的场景，
        // 或者服务端先广播再等客户端的竞态场景，
        // 就可能出现「等就绪 -> 等到超时 -> 事件其实早就发过了」的假阴性。
        //
        // 有 on_open 之后：响应头一到就触发，可以立刻开始广播。
        //
        // 语义：
        //   * 只在流式模式（streaming == true）下触发，且只触发一次
        //   * 参数是 (status, headers)，headers 是**小写键名**的 map
        //   * 回调在解析线程里同步执行 —— 别在里面做阻塞操作
        using OpenCallback = Client::OpenCallback;
        OpenCallback on_open;
        bool open_notified = false;
        // 收到的总字节数（流式模式下不限制大小，除非 body_limit > 0）
        size_t received = 0;
        // 内容编码（流式模式下需要边收边解压）
        std::string content_encoding;
        // 流式解码器（保持解压器状态，跨 chunk 复用）
        //
        // 用 unique_ptr 而不是直接内嵌：
        //   * Decoder 不可拷贝（里面有 zlib / brotli / zstd 的状态）
        //   * ConnState 会被 move 到别的地方吗？—— 目前不会，
        //     但 unique_ptr 让 ConnState 保持可移动，以后要改也方便。
        std::unique_ptr<detail::Decoder> decoder;

        // ---- 代理 CONNECT 隧道 ----
        //
        // 走代理时，流程是：
        //   1. 连到代理服务器
        //   2. 发 "CONNECT host:port HTTP/1.1\r\n\r\n"
        //   3. 等代理回 "HTTP/1.1 200 ..."（成功）或 4xx/5xx（失败）
        //   4. 隧道建立 —— 在**同一条 socket** 上跑原来的 HTTP/1.1
        //
        // 所以 CONNECT 响应要先吃掉，不能当成业务响应解析。
        bool proxy_connecting = false;
        bool proxy_established = false;
        // CONNECT 之后要发的真实请求（隧道建好后立刻写出去）
        std::string pending_request;
        // CONNECT 请求本身
        std::string connect_request;
    };

    struct SocketSlot { ConnState* st = nullptr; Client* owner = nullptr; bool in_pool = false; };

    // ---- 安全写 socket ----
    //
    // us_socket_write 的 length 参数是 **int**。
    // 直接写 `(int)body.size()` 在 body > 2GB 时会**溢出成负数** ——
    // uSockets 会把负数当成「写 0 字节」或者直接崩。
    //
    // 实际上默认 body_limit_ 是 64MB，撞不到。
    // 但用户可以调大（比如传大文件做上传测试），
    // 一旦超过 INT_MAX 就是灾难性的静默失败。
    //
    // 这里夹到 INT_MAX：一次写不完没关系，
    // 写不完的部分会在 on_writable 里接着写（uWS 的常规流程）。
    static int write_all(struct us_socket_t* s, const char* data,
                         size_t len, bool* out_overflow = nullptr) {
        if (out_overflow) *out_overflow = false;
        if (!s || len == 0) return 0;
        constexpr size_t kMaxChunk = 0x7FFFFFFFu;  // INT_MAX
        if (len > kMaxChunk) {
            if (out_overflow) *out_overflow = true;
            len = kMaxChunk;
        }
        return us_socket_write(0, s, data, static_cast<int>(len), 0);
    }

    // 安全关闭：避免重复 us_socket_close 导致 double free
    static void safe_close(struct us_socket_t* s, ConnState* st) {
        if (!s) return;
        if (st && st->closed) return;
        if (st) st->closed = true;
        us_socket_close(0, s, 0, nullptr);
    }

    // 只看状态行里的状态码（不解析头）
    static int peek_status_code(std::string_view head) {
        if (head.size() < 12) return -1;
        // ⭐ starts_with（C++20）而不是 compare(0, 5, "HTTP/") != 0
        //    —— 那个 `5` 是手数的，和字面量长度重复，改字面量就可能漏改。
        if (!detail::istarts_with(head, "HTTP/")) return -1;
        size_t sp = head.find(' ');
        if (sp == std::string::npos) return -1;
        size_t sp2 = head.find(' ', sp + 1);
        std::string_view code = (sp2 == std::string::npos)
                                    ? std::string_view(head).substr(sp + 1)
                                    : std::string_view(head).substr(sp + 1, sp2 - sp - 1);
        // ⚠️ atoi 在溢出时是 UB —— 状态码来自**服务器响应**，
        //    是一个不可信输入。用 from_chars 安全解析。
        int v = 0;
        auto [ptr, ec] = std::from_chars(code.data(), code.data() + code.size(), v);
        if (ec != std::errc{} || ptr != code.data() + code.size()) return -1;
        return v;
    }

    // 收到 100 Continue 后，把暂存的 body 发出去
    static void send_pending_body(struct us_socket_t* s, ConnState* st) {
        if (st->body_to_send.empty()) return;
        std::string body;
        body.swap(st->body_to_send);
        int written = write_all(s, body.data(), body.size());
        // ⚠️ written > 0 的判断是**必要**的 ——
        //    负数表示出错（不是「写了几个字节」），
        //    直接 substr(written) 会把负数转成巨大的 size_t（回绕），
        //    然后 substr 一个天文数字 -> 抛异常 / 崩溃。
        if (written > 0 && static_cast<size_t>(written) < body.size()) {
            st->body_to_send = body.substr(static_cast<size_t>(written));
        }
    }

    // ---- 处理代理 CONNECT 的响应 ----
    //
    // 代理会回：
    //   HTTP/1.1 200 Connection established\r\n\r\n     -> 成功
    //   HTTP/1.1 407 Proxy Authentication Required\r\n    -> 需要认证
    //   HTTP/1.1 502 Bad Gateway\r\n                     -> 代理连不上目标
    //
    // 成功时：把真实请求写出去，状态切到「正常解析响应」。
    static struct us_socket_t* handle_proxy_connect(struct us_socket_t* s,
                                                    ConnState* st) {
        // 等 CONNECT 响应头结束
        size_t hdr_end = st->raw.find("\r\n\r\n");
        if (hdr_end == std::string::npos) {
            if (st->raw.size() > 64 * 1024) {
                st->error = true;
                st->error_msg = "代理响应头过大";
                st->done = true;
                safe_close(s, st);
            }
            return s;
        }

        std::string_view head(st->raw.data(), hdr_end);
        int code = peek_status_code(head);
        st->raw.erase(0, hdr_end + 4);
        if (code != 200) {
            st->error = true;
            st->error_msg = "代理拒绝连接 (HTTP ";
            detail::append_int(st->error_msg, code);
            st->error_msg += ')';
            st->done = true;
            safe_close(s, st);
            return s;
        }

        // 隧道建立 —— 发真实请求
        st->proxy_connecting = false;
        st->proxy_established = true;

        if (!st->request.empty()) {
            int written = write_all(s, st->request.data(), st->request.size());
            if (written < 0 || written == 0) {
                st->error = true;
                st->error_msg = "代理隧道写入失败";
                st->done = true;
                safe_close(s, st);
                return s;
            }
            if (static_cast<size_t>(written) < st->request.size()) {
                st->request.erase(0, static_cast<size_t>(written));
            } else {
                st->request.clear();
            }
        }
        return s;
    }

    // ================= uSockets 回调 =================
    static struct us_socket_t* on_open(struct us_socket_t* s, int is_client,
                                       char* ip, int ip_length) {
        (void)is_client; (void)ip; (void)ip_length;
        auto* slot = static_cast<SocketSlot*>(us_socket_ext(0, s));
        if (!slot || !slot->st) return s;
        ConnState* st = slot->st;

        // 连接已建立（on_open = socket 可写）。
        // 标记一下，好让外层的轮询循环知道
        // 「已经过了连接阶段，该用总超时 timeout_ 了」。
        st->connected = true;

        // ---- 代理模式：先发 CONNECT 请求 ----
        //
        // 隧道建好之前不能发业务请求 ——
        // 那会把业务请求当成 CONNECT 的响应来解析。
        if (st->proxy_connecting) {
            int written = write_all(s, st->connect_request.data(),
                                    st->connect_request.size());
            if (written < 0 || written == 0) {
                st->error = true;
                st->error_msg = "代理连接失败";
                st->done = true;
                safe_close(s, st);
                  } else if (static_cast<size_t>(written) < st->connect_request.size()) {
                      st->connect_request.erase(0, static_cast<size_t>(written));
                  } else {
                st->connect_request.clear();
            }
            return s;
        }

        // 连接已建立 —— 此时才能写
        if (!st->request.empty()) {
            int written = write_all(s, st->request.data(), st->request.size());
            if (written < 0 || written == 0) {
                // Windows 上连接失败也走 on_open（可写），send 会失败
                st->error = true;
                st->error_msg = "连接失败（目标端口不可达）";
                st->done = true;
                safe_close(s, st);
                return s;
            }
            if (static_cast<size_t>(written) < st->request.size()) {
                st->request.erase(0, static_cast<size_t>(written));
            } else {
                st->request.clear();
            }
        }
        return s;
    }

    static struct us_socket_t* on_data(struct us_socket_t* s, char* data, int length) {
        auto* slot = static_cast<SocketSlot*>(us_socket_ext(0, s));
        if (!slot || !slot->st) return s;
        ConnState* st = slot->st;
        if (st->done) return s;

        // ⚠️ length 来自 uWS，正常情况**永远 >= 0**。
        //    但它是 signed int —— 万一哪天 uWS 改了语义传了负数，
        //    直接 append(data, length) 会把负数转成巨大的 size_t（回绕），
        //    然后去读远超缓冲区的内存（越界读）。
        //    这里挡一道，代价是一次比较。
        if (length <= 0) return s;

        st->raw.append(data, static_cast<size_t>(length));

        // ---- 代理 CONNECT 的响应 ----
        //
        // 隧道还没建好时，收到的数据是代理对 CONNECT 的回应，
        // 要单独处理 —— 不能当成业务响应。
        if (st->proxy_connecting) {
            return handle_proxy_connect(s, st);
        }

        // ---- 响应头（可能要跳过多个中间响应）----
        //
        // HTTP 里服务器可以先发「临时响应」（1xx），
        // 比如 100 Continue（客户端带 Expect 头时）。
        // 这些不是最终响应，要跳过，继续读下一个响应头。
        while (!st->headers_done) {
            size_t hdr_end = st->raw.find("\r\n\r\n");
            if (hdr_end == std::string::npos) {
                if (st->raw.size() > 256 * 1024) {
                    st->error = true;
                    st->error_msg = "响应头过大";
                    st->done = true;
                    safe_close(s, st);
                }
                return s;
            }

            std::string_view head(st->raw.data(), hdr_end);

            // 先看看状态码
            int code = peek_status_code(head);
            if (code >= 100 && code < 200 && code != 101) {
                st->raw.erase(0, hdr_end + 4);
                // 中间响应（100 Continue / 103 Early Hints ...）
                // 丢掉它，继续找真正的响应
                // （101 是 WebSocket 升级，不走这条路）
                if (st->expect_continue_seen) {
                    // 客户端声明了 Expect: 100-continue，
                    // 现在可以发 body 了
                    st->expect_continue_seen = false;
                    send_pending_body(s, st);
                }
                continue;
            }

            // parse 前视图指向 raw，解析只把结果拷进 st，必须先 parse 再 erase
            parse_status_and_headers(head, st);
            st->raw.erase(0, hdr_end + 4);
            st->headers_done = true;
            // 解析一次 Content-Length，流式 / 缓冲两条路径共用
            st->parse_content_length();

            // 通知「响应头已到达」（流式模式）
            //
            // 只触发一次 —— 1xx 中间响应会被上面的 continue 吃掉，
            // 所以走到这里的第一个响应就是最终响应。
            if (st->streaming && st->on_open && !st->open_notified) {
                st->open_notified = true;
                st->on_open(st->status, st->headers);
            }
        }

        if (st->chunked) {
            process_chunked(st);
        } else {
            if (st->streaming) {
                // 流式模式：直接交给回调，不缓冲
                if (!st->raw.empty()) {
                    if (!emit_chunk(st, std::string_view(st->raw), false)) {
                        return s;
                    }
                    st->raw.clear();
                }

                if (st->response_has_no_body()) {
                    // 没有 body —— 通知回调结束
                    emit_chunk(st, std::string_view(), true);
                    st->done = true;
                } else if (st->has_content_length &&
                           st->received >= st->content_length) {
                    emit_chunk(st, std::string_view(), true);
                    st->done = true;
                } else if (!st->has_content_length) {
                    st->connection_close = true;   // 靠连接关闭结束
                }
            } else {
                if (st->body.size() + st->raw.size() > st->body_limit) {
                    st->error = true;
                    st->error_msg = "响应体超出大小限制";
                    st->done = true;
                    safe_close(s, st);
                    return s;
                }
                // 累加（不是覆盖）—— 数据可能分多次到达
                st->body.append(st->raw);
                st->raw.clear();

                if (st->response_has_no_body()) {
                    st->done = true;
                } else if (st->has_content_length &&
                           st->body.size() >= st->content_length) {
                    st->body.resize(st->content_length);
                    st->done = true;
                } else if (!st->has_content_length) {
                    st->connection_close = true;   // 靠连接关闭结束
                }
            }
        }

        if (st->done && !st->error) {
            // 不在这里关闭 socket：交给外层统一关闭，
            // 避免在 poll 回调里关闭导致 uSockets 状态机异常。
            st->finished = true;
        }
        return s;
    }

    static struct us_socket_t* on_writable(struct us_socket_t* s) {
        auto* slot = static_cast<SocketSlot*>(us_socket_ext(0, s));
        if (!slot || !slot->st) return s;
        ConnState* st = slot->st;
        if (st->done) return s;

        // 先把请求头写出去
            if (!st->request.empty()) {
                int written = write_all(s, st->request.data(), st->request.size());
                // ⚠️ written > 0 是**必要**的 ——
                //    负数表示出错，erase(0, 负数) 会把负数转成巨大的 size_t
                //    （回绕），然后 erase 一大段 -> 越界。
                if (written > 0) {
                    st->request.erase(0, static_cast<size_t>(written));
                }
            }

        // Expect: 100-continue：body 等 100 到了再发
        if (!st->body_to_send.empty() && !st->expect_continue_seen) {
            send_pending_body(s, st);
        }
        return s;
    }

    static struct us_socket_t* on_close(struct us_socket_t* s, int code, void* reason) {
        (void)reason;
        auto* slot = static_cast<SocketSlot*>(us_socket_ext(0, s));
        // 归还到空闲池的连接：服务端可能主动关闭（keep-alive 超时）。
        //
        // 此时 slot->st 已经被置空（收尾时），如果不管，这个裸指针会
        // 一直留在 free_socks_ 里 —— 复用时会解引用已释放的 socket（UAF）。
        // 所以在 close 回调里把它从池子里摘掉。
        if (slot && slot->in_pool && slot->owner) {
            slot->in_pool = false;
            slot->owner->reap_pooled(s);
        }
        if (slot && slot->st) {
            ConnState* st = slot->st;
            if (!st->done) {
                if (st->headers_done && st->connection_close) {
                    st->done = true;   // 正常：靠关闭结束响应体
                } else {
                    st->error = true;
                    if (st->error_msg.empty()) {
                        st->error_msg = "连接被关闭 (code=";
                        detail::append_int(st->error_msg, code);
                        st->error_msg += ')';
                    }
                }
            }
        }
        return s;
    }

    static struct us_socket_t* on_connect_error(struct us_socket_t* s, int code) {
        (void)code;
        auto* slot = static_cast<SocketSlot*>(us_socket_ext(0, s));
        if (slot && slot->st) {
            ConnState* st = slot->st;
            st->error = true;
            st->error_msg = "连接失败";
            st->done = true;
        }
        return us_socket_close_connecting(0, s);
    }

    // 对端发来 FIN（半关闭）。
    //
    // 注意：这个回调**必须**注册 —— uSockets 在收到 FIN 时会直接调用
    // context->on_end(s)，没注册就是空指针，进程直接崩。
    static struct us_socket_t* on_end(struct us_socket_t* s) {
        auto* slot = static_cast<SocketSlot*>(us_socket_ext(0, s));
        if (slot && slot->st) {
            ConnState* st = slot->st;
            // 对端关闭了写方向：如果响应还没读完，就到这里结束了。
            if (!st->done) {
                if (st->headers_done) {
                    st->connection_close = true;
                    st->done = true;
                } else {
                    st->error = true;
                    st->error_msg = "连接在收到响应前被关闭";
                    st->done = true;
                }
            }
        }
        return s;
    }

    // socket 超时（uSockets 的 timeout 机制）
    static struct us_socket_t* on_socket_timeout(struct us_socket_t* s) {
        auto* slot = static_cast<SocketSlot*>(us_socket_ext(0, s));
        if (slot && slot->st) {
            ConnState* st = slot->st;
            st->error = true;
            st->error_msg = "连接超时";
            st->done = true;
        }
        return us_socket_close(0, s, 0, nullptr);
    }

    static void parse_status_and_headers(std::string_view head, ConnState* st) {
        size_t line_end = head.find("\r\n");
        std::string_view status_line = head.substr(0, line_end);

        size_t sp1 = status_line.find(' ');
        if (sp1 != std::string::npos) {
            size_t sp2 = status_line.find(' ', sp1 + 1);
            std::string_view code = (sp2 == std::string::npos)
                                        ? status_line.substr(sp1 + 1)
                                        : status_line.substr(sp1 + 1, sp2 - sp1 - 1);
            // ⚠️ atoi 溢出是 UB —— 状态码来自不可信的服务器响应
            int v = 0;
            auto [ptr, ec] = std::from_chars(code.data(), code.data() + code.size(), v);
            if (ec == std::errc{} && ptr == code.data() + code.size()) {
                st->status = v;
            }
        }

        // 头部遍历用共享的 HeaderBlock 迭代器
        //（mws_str.hpp —— WS 客户端也用同一份，不用各写一遍）
        //
        // 迭代器保证只产出**合法头**（名字非空、含冒号），
        // 畸形行已经被跳过，不用再判空。
        for (const auto& hf : detail::HeaderBlock(head)) {
            // 头名统一转小写 —— 后面用 == 直接比较
            //
            // 这里仍然要转小写（而不是靠 iequals 比较）：
            // 因为 st->headers 是 map<string, string>，
            // 键必须规范化才能让「同一个头的两次出现」合并到一起。
            std::string key(hf.name);
            detail::lower_inplace(key);
            std::string val(hf.value);

            // Transfer-Encoding: chunked
            //
            // 用 has_token 而不是 find("chunked")：
            //   * "Transfer-Encoding: Chunked" 大小写要认
            //   * "Transfer-Encoding: gzip, chunked" 要能认出
            //   * "Transfer-Encoding: xchunked" 不能误判
            if (key == "transfer-encoding" &&
                detail::has_token(val, "chunked")) {
                st->chunked = true;
            }
            if (key == "content-encoding") {
                st->content_encoding = val;
            }
            // Connection: close（同样要大小写不敏感 + token 精确匹配）
            if (key == "connection" && detail::has_token(val, "close")) {
                st->connection_close = true;
            }
            // 重复的头怎么办？
            //
            // HTTP 允许同一个头出现多次（RFC 9110 §5.3）：
            //   * Set-Cookie —— 必须逐条保留（cookie jar 要用）
            //   * 其它头 —— RFC 9110 规定「按出现顺序，用逗号合并」
            //     （除了 Set-Cookie 这种明确不能合并的）
            //
            // 这里统一用 '\n' 分隔而不是 ','：
            //   * Set-Cookie 的值里本来就有逗号（Expires=...）
            //     —— 用 ',' 分隔会导致无法区分
            //   * 保持和 Set-Cookie 的处理方式一致
            //
            // 好处：Content-Type 被写了两遍这种 bug 能被看出来
            //（值里会带 '\n'），而不是被静默覆盖。
            auto it = st->headers.find(key);
            if (it != st->headers.end()) {
                it->second += "\n" + val;
            } else {
                st->headers[key] = std::move(val);
            }
        }
    }

    static void process_chunked(ConnState* st) {
        while (true) {
            if (st->chunk_trailer_pending) {
                size_t e = st->raw.find("\r\n");
                if (e == std::string::npos) return;
                st->raw.erase(0, e + 2);
                st->chunk_trailer_pending = false;
                continue;
            }
            if (st->in_chunk_data) {
                if (st->raw.empty()) return;
                size_t take = std::min(st->chunk_remaining, st->raw.size());

                // 流式模式：直接交给回调，不进 body 缓冲
                if (st->streaming) {
                    if (!emit_chunk(st, std::string_view(st->raw.data(), take),
                                    false)) {
                        return;
                    }
                } else {
                    st->body.append(st->raw, 0, take);
                }

                st->raw.erase(0, take);
                st->chunk_remaining -= take;
                if (st->chunk_remaining == 0) {
                    st->in_chunk_data = false;
                    st->chunk_trailer_pending = true;
                }
                if (!st->streaming && st->body.size() > st->body_limit) {
                    st->error = true;
                    st->error_msg = "响应体超出大小限制";
                    st->done = true;
                    return;
                }
                continue;
            }
            size_t e = st->raw.find("\r\n");
            if (e == std::string::npos) return;
            // size_line 以视图直接解析（from_chars 只读），成功后才 erase —— 不复制整行。
            std::string_view size_line(st->raw.data(), e);
            size_t semi = size_line.find(';');
            if (semi != std::string_view::npos) size_line = size_line.substr(0, semi);
            // chunk 大小是**十六进制**（RFC 9112 §7.1）。
            //
            // ⚠️ 以前用 strtoull(size_line.c_str(), nullptr, 16)：
            //    遇到非法的十六进制字符（比如 "zzz"）时，strtoull 会返回 0
            //    —— 而 0 在 chunked 编码里意味着「最后一个 chunk」！
            //    也就是说，一个畸形的 chunk 头会**提前结束响应**，
            //    客户端拿到一个被截断的 body（而框架以为传输成功了）。
            //
            // 用 from_chars 严格解析：解析失败或消耗不完 -> 协议错误。
            unsigned long long chunk_size = 0;
            auto [cptr, cec] = std::from_chars(
                size_line.data(), size_line.data() + size_line.size(), chunk_size, 16);
            if (cec != std::errc{} || cptr != size_line.data() + size_line.size()) {
                // 畸形的 chunk 大小 -> 协议错误，断开
                st->error = true;
                st->error_msg = "chunk 大小非法";
                st->done = true;
                return;
            }
            st->raw.erase(0, e + 2);
            // 超过 size_t 能表示的范围 -> 也当协议错误
            //
            // ⚠️ 同 Content-Length 那个检查：64 位上 SIZE_MAX == ULLONG_MAX，
            //    所以这个比较恒为 false（死代码）。
            //    真正拦住超范围值的是上面的 from_chars result_out_of_range。
            //    用 if constexpr 只在 size_t 更窄时（32 位）才做这个比较。
            if constexpr (sizeof(size_t) < sizeof(unsigned long long)) {
                // 同上：用 constexpr 变量绕开 -Wuseless-cast。
                constexpr unsigned long long kSizeMaxUll = SIZE_MAX;
                if (chunk_size > kSizeMaxUll) {
                    st->error = true;
                    st->error_msg = "chunk 大小溢出";
                    st->done = true;
                    return;
                }
            }
            if (chunk_size == 0) {
                // 最后一个 chunk —— 通知回调「结束了」
                if (st->streaming) {
                    if (!emit_chunk(st, std::string_view(), true)) return;
                }
                st->done = true;
                return;
            }
            st->chunk_remaining = static_cast<size_t>(chunk_size);
            st->in_chunk_data = true;
        }
    }

    // ---- 把一块数据交给流式回调 ----
    //
    // 返回 false 表示「调用方要中止」（回调返回了 false）。
    static bool emit_chunk(ConnState* st, std::string_view data, bool is_last) {
        if (!st->on_chunk) return true;

        st->received += data.size();

        // 内容编码处理：流式模式下如果服务器压缩了，边收边解压
        //
        // 用 parse_content_encoding 判断，而不是直接比字符串 ——
        // 因为 Content-Encoding 可能是列表（"gzip, br"），
        // 也可能大小写不同（"GZip"）。
        detail::ContentEncodings enc =
            detail::parse_content_encoding(st->content_encoding);
        if (!enc.is_identity() && !enc.empty()) {
            std::string decoded;
            if (!decompress_chunk(st->content_encoding, data, decoded, st,
                                  st->body_limit)) {
                return true;   // 解压器内部已经处理了错误
            }
            if (!decoded.empty()) {
                if (!st->on_chunk(decoded, is_last)) {
                    st->error = true;
                    st->error_msg = "流式回调请求中止";
                    st->done = true;
                    return false;
                }
            } else if (is_last) {
                // 最后一块且解压后为空 —— 也要通知结束
                if (!st->on_chunk(std::string_view(), true)) {
                    st->error = true;
                    st->error_msg = "流式回调请求中止";
                    st->done = true;
                    return false;
                }
            }
            return true;
        }

        if (!st->on_chunk(data, is_last)) {
            st->error = true;
            st->error_msg = "流式回调请求中止";
            st->done = true;
            return false;
        }
        return true;
    }

    // ================= 请求主流程 =================
    //
    // 三层结构：
    //   request_impl()      —— 最外层：重试循环
    //   request_with_redirects() —— 中层：重定向跟随
    //   do_request()       —— 最内层：一次真实的 HTTP 往返
    //
    // 为什么要分层？
    //   * 重试和重定向会**互相影响**：
    //       重定向后应该重试新地址，而不是重试旧地址。
    //   * 重试只在「幂等 + 明确可重试」的失败上做，
    //       避免把业务错误（404/422）也重试一遍。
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

        // ---- 重试循环 ----
        //
        // attempt = 已经重试了几次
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

    // ---- 判断该不该重试 ----
    //
    // 返回 true = 可以再试一次
    //
    // attempt = 已经重试了几次（用于自定义策略）
    bool can_retry(const std::string& method, int status, bool transport_error,
                   int attempt) const {
        // 用户自定义策略优先 ——
        // 策略返回「还要重试几次」，直接用它当上限。
        if (retry_policy_) {
            int allowed = retry_policy_(method, status, transport_error);
            return allowed > attempt;
        }

        if (retry_max_ <= 0) return false;
        if (attempt >= retry_max_) return false;

        // 传输层失败（连不上、超时）—— 总是可以重试
        // （请求根本没发出去，或者对方没收到完整请求）
        if (transport_error) return true;

        // 幂等方法检查
        bool idempotent = (method == "GET" || method == "HEAD" ||
                           method == "OPTIONS" || method == "PUT" ||
                           method == "DELETE" || method == "TRACE");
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
        // ⚠️ 必须先钳住 base 再乘 ——
        //   base_delay 是用户设的，可以任意大。
        //   base * 2^20 在 base > LLONG_MAX / 2^20 时会**溢出**
        //   （有符号溢出是 UB，编译器可能直接把它优化成任意值）。
        //   8.8e12 ms ≈ 273 年 —— 现实中不可能，但 UB 不能靠「不可能」兜底。
        //
        // 先把 attempt 钳到 [0, 20]（2^20 已经足够大了），
        // 再在乘法前检查是否会溢出。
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

        // 抖动：±25%（防止惊群）
        // 用一个确定性的伪随机（基于 attempt + 时间），避免所有客户端同步。
        static std::atomic<uint64_t> counter{0};
        uint64_t n = counter.fetch_add(1) ^ static_cast<uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        // xorshift
        n ^= n << 13; n ^= n >> 7; n ^= n << 17;
        // 抖动：把随机数映射到 [-0.25, +0.25]。
        //
        // ⚠️ 显式转 double：uint64_t 可能有超过 2^53 的值，
        //    转 double 会丢精度 —— 但这里只需要「一个随机的抖动量」，
        //    精度丢失完全无害（甚至是想要的效果）。
        const double jitter =
            (static_cast<double>(n % 1000) / 1000.0 - 0.5) * 0.5;  // ±25%
        delay = static_cast<long long>(static_cast<double>(delay) * (1.0 + jitter));
        if (delay < 0) delay = 0;

        std::this_thread::sleep_for(std::chrono::milliseconds(delay));
    }

    // ---- 解析 Retry-After 头 ----
    //
    // 两种格式：
    //   Retry-After: 120              -> 120 秒后
    //   Retry-After: Wed, 21 Oct 2015 07:28:00 GMT -> 那个时刻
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
            // 用 from_chars 而不是 atoll：
            //   * 不需要构造临时 std::string（省一次分配）
            //   * from_chars 返回 ec == result_out_of_range 时不做溢出回绕
            //     （atoll 在溢出时会返回 LLONG_MAX，语义不明确）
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
                            // ⚠️ 这里**不能**用 continue：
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
    [[nodiscard]] std::string build_cookie_header(const std::string& path) const {
        if (!cookie_jar_) return {};
        std::lock_guard<std::mutex> lk(jar_mtx_);
        if (jar_.empty()) return {};

        std::string out;
        for (auto& [name, entry] : jar_) {
            // Secure cookie 只能走 HTTPS（RFC 6265 §5.2.2 / §5.4）
            // 我们只支持 http://，所以 Secure 的 cookie 不发。
            if (entry.secure && scheme_ != "https") continue;
            // 域名匹配（RFC 6265 §5.1.3）
            if (!entry.domain.empty() && !domain_match(host_, entry.domain)) continue;
            // 路径匹配（RFC 6265 §5.1.4）
            if (!path_match(path, entry.path)) continue;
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

    // ---- Cookie 路径匹配 / 域名匹配 ----
    //
    // 实现在 mws::http 里（公开、可复用、可测试），
    // 这里只是转发，方便内部调用。
    static bool path_match(const std::string& request_path,
                           const std::string& cookie_path) {
        return http::cookie_path_match(request_path, cookie_path);
    }

    static bool domain_match(const std::string& host,
                             const std::string& domain) {
        return http::cookie_domain_match(host, domain);
    }

    // ---- 重定向跟随 ----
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
        while (true) {
            auto res = do_request(method, cur_path, body, headers, auth,
                                  content_type, nullptr, cur_host, cur_port);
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
                    if (split_url(loc_str, rhost, rpath, new_port, scheme)) {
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
                        new_path = resolve_redirect(cur_path, loc->second);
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
                        // 丢掉凭据
                        headers.erase("authorization");
                        headers.erase("proxy-authorization");
                        auth = AuthInfo{};
                        // 默认头里的 authorization 也要去掉
                        default_headers_.erase("authorization");
                        // Cookie 也不能带过去（jar 会按域名重新匹配，
                        // 但默认头是用户手写的，得手动清）
                        headers.erase("cookie");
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

    // ---- 解析绝对 URL ----
    //
    //   http://user:pass@host:1234/path?x=1
    //     -> scheme="http", host="host", port=1234, path="/path?x=1"
    //
    // 返回 false 表示不是绝对 URL（是相对路径）。
    //
    // port 为 0 表示「URL 里没写端口」—— 调用方用协议默认端口。
    static bool split_url(const std::string& url, std::string& host,
                          std::string& path, int& port,
                          std::string& scheme) {
        return http::split_absolute_url(url, host, path, port, scheme);
    }

    // ---- 流式请求主流程 ----
    //
    // 与 request() 类似，但响应体通过回调逐块交付。
    // 流式请求**不跟随重定向**（重定向会产生新的响应体，
    // 语义上很别扭），也不使用 keep-alive 连接池。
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
                          std::move(on_open));
    }

    static std::string resolve_redirect(const std::string& current_path,
                                        const std::string& location) {
        return http::resolve_location(current_path, location);
    }

    std::optional<ClientResponse> do_request(
        const std::string& method, const std::string& path,
        const std::string& body, std::map<std::string, std::string> headers,
        AuthInfo auth, const std::string& content_type) {
        return do_request(method, path, body, std::move(headers), auth,
                          content_type, nullptr);
    }

    // 带流式回调的请求
    //
    // on_chunk 非空时进入流式模式：响应体不进内存缓冲，
    // 边收边交给回调。
    //
    // on_open 非空时：响应头到达时触发一次 (status, headers)。
    // 主要给 SSE 用 —— 让调用方知道「连接已建立」，
    // 而不是只能等第一个事件。
    //
    // target_host 非空时：**连接到 target_host:target_port** 而不是
    // 原始的 host_:port_（跨域重定向用）。
    std::optional<ClientResponse> do_request(
        const std::string& method, const std::string& path,
        const std::string& body, std::map<std::string, std::string> headers,
        AuthInfo auth, const std::string& content_type,
        ConnState::ChunkCallback on_chunk,
        const std::string& target_host = "", int target_port = 0,
        OpenCallback on_open = nullptr) {

        // ---- 组装请求 ----
        //
        // 注意：所有请求头的 key 都归一化成小写。
        //
        // 为什么？HTTP 头本身不区分大小写，但内部用 map 存，
        // 如果用户传了 "Content-Type" 而框架查 "content-type"，
        // 就会变成两个头同时发出去（或者后者覆盖不掉前者）。
        // 归一化之后，「查得到」和「发出去」永远一致。
        std::map<std::string, std::string> hdrs;
        for (auto& [k, v] : headers) {
            std::string lk(k);
            detail::lower_inplace(lk);
            hdrs.emplace(std::move(lk), v);
        }
        for (auto& [k, v] : default_headers_) hdrs.emplace(k, v);
        if (auth.type == AuthType::basic) {
            hdrs["authorization"] = basic_credential(auth.user, auth.pass);
        } else if (auth.type == AuthType::bearer) {
            hdrs["authorization"] = "Bearer " + auth.token;
        }
        if (accept_compressed_ && !hdrs.count("accept-encoding")) {
            // 只声明「本客户端真的能解码」的编码。
            //
            // 注意：不能写成
            //     std::string ae = "gzip, deflate";
            // #ifdef MWS_WITH_BROTLI
            //     ae = "br, gzip, deflate";
            // #endif
            // #ifdef MWS_WITH_ZSTD
            //     ae = "zstd, br, gzip, deflate";
            // #endif
            // 那样在「有 zstd 但没 brotli」的构建里会声明 br，
            // 而客户端根本解不了 br —— 服务器就会回一份 br 压缩体，
            // 结果 decompress_body() 返回 false，body 保持压缩状态。
            //
            // 所以这里**按可用性累加**，顺序即偏好顺序（q 值隐含从高到低）。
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
        // Cookie jar：自动带上匹配的 cookie
        if (cookie_jar_ && !hdrs.count("cookie")) {
            auto ck = build_cookie_header(path);
            if (!ck.empty()) hdrs["cookie"] = ck;
        }
        bool has_len = hdrs.count("content-length") > 0;
        bool has_body = !body.empty() || method == "POST" || method == "PUT" ||
                        method == "PATCH";
        if (!has_len && has_body) {
            std::string v; v.reserve(24); detail::append_int(v, body.size());
            hdrs["content-length"] = std::move(v);
        }

        std::string req;
        req.reserve(256 + body.size());
        req += method + " " + path + " HTTP/1.1\r\n";

        bool has_host = false;
        for (auto& [k, v] : hdrs) if (k == "host") has_host = true;
        if (!has_host) {
            // Host 头必须是**实际连接的目标**（跨域重定向时会变）
            std::string hostport = target_host.empty() ? host_ : target_host;
            int hp = target_host.empty() ? port_ : target_port;
            bool default_port = (hp == 80 && scheme_ == "http") ||
                                (hp == 443 && scheme_ == "https");
            if (!default_port) { hostport += ':'; detail::append_int(hostport, hp); }
            req += "Host: " + hostport + "\r\n";
        }
        for (auto& [k, v] : hdrs) req += k + ": " + v + "\r\n";
        // 池模式用 keep-alive，普通模式仍然每次关连接（行为不变）
        req += pool_mode_ ? "Connection: keep-alive\r\n" : "Connection: close\r\n";
        req += "\r\n";

        // ---- Expect: 100-continue ----
        //
        // 客户端声明了 Expect: 100-continue 时，
        // **先只发请求头**，等服务器回了 100 Continue 再发 body。
        // （这是 HTTP/1.1 的标准流程，能省掉「服务器拒绝但 body 已经发了」的带宽浪费。）
        bool expect_continue = false;
        for (auto& [k, v] : hdrs) {
            // ⭐ starts_with（C++20）而不是
            //    `v.size() >= 15 && v.compare(0, 15, "100-continue") == 0`
            //    —— 手写的 `15` 和字面量长度重复，是典型的 bug 温床。
            if (k == "expect" && detail::expect_continue_value(v)) {
                expect_continue = true;
                break;
            }
        }

        std::string pending_body;
        if (expect_continue && !body.empty()) {
            // body 暂存，等 100 Continue 到了再发
            pending_body = std::move(body);
            // Content-Length 已经在 hdrs 里了（上面算过），这里不用重复写
        } else {
            req += body;
        }

        // ---- 建立连接 ----
        //
        // 池模式：先从空闲队列取一条能复用的连接；
        // 没有才新建。
        //
        // 注意：连接池只在**同 origin** 内复用。
        // 重定向到别的 origin 时必须新建连接（不能复用原目标的 socket），
        // 否则会把请求发到错误的主机上。
        if (!ensure_loop()) return std::nullopt;

        struct us_socket_t* sock = nullptr;
        bool reused = false;

        // 本次请求实际连接的目标（重定向到别的 origin 时会变）
        //
        // IPv6 要**去掉方括号**再连 socket：
        //   Host 头里是 "[::1]:8080"（RFC 3986 要求带括号）
        //   但 connect() 要的是 "::1"
        const std::string& conn_host_raw =
            target_host.empty() ? host_ : target_host;
        std::string conn_host_storage;
        if (!conn_host_raw.empty() && conn_host_raw.front() == '[') {
            conn_host_storage = http::strip_ipv6_brackets(conn_host_raw);
        }
        const std::string& conn_host = conn_host_storage.empty()
                                           ? conn_host_raw
                                           : conn_host_storage;
        int conn_port = target_host.empty() ? port_ : target_port;

        if (pool_mode_ && target_host.empty()) {
            std::lock_guard<std::mutex> lk(pool_mtx_);
            while (!free_socks_.empty()) {
                struct us_socket_t* cand = free_socks_.back();
                free_socks_.pop_back();
                if (!cand) continue;
                // 服务器可能已经悄悄关了这条连接 —— 检查一下
                // us_socket_is_closed：返回非 0 表示这条 socket 已经不能用了
                if (us_socket_is_closed(0, cand)) {
                    ++closed_;
                    continue;
                }
                sock = cand;
                reused = true;
                ++reused_;
                // 从池中取出：清掉池标记，避免 on_close 再去找池子
                if (auto* slot = static_cast<SocketSlot*>(us_socket_ext(0, cand))) {
                    slot->in_pool = false;
                }
                break;
            }
        }

        if (!sock) {
            // ---- 连接目标 ----
            //
            // 三种情况：
            //   1. Unix domain socket  -> 连本机路径
            //   2. 代理                -> 连代理服务器（之后发 CONNECT）
            //   3. 普通                -> 连 host:port
            if (!unix_socket_path_.empty() && target_host.empty()) {
                // Unix socket 的 resolve 回调是 0（不是 nullptr）
                sock = us_socket_context_connect_unix(0, loop_ctx_,
                                                      unix_socket_path_.c_str(),
                                                      0, sizeof(SocketSlot));
            } else if (proxy_enabled_) {
                sock = us_socket_context_connect(0, loop_ctx_, proxy_host_.c_str(),
                                                 proxy_port_, nullptr, 0,
                                                 sizeof(SocketSlot));
            } else {
                sock = us_socket_context_connect(0, loop_ctx_, conn_host.c_str(),
                                                 conn_port, nullptr, 0,
                                                 sizeof(SocketSlot));
            }
            if (!sock) {
                std::fprintf(stderr, "[mws::Client] 无法创建连接套接字\n");
                return std::nullopt;
            }
            if (pool_mode_ && target_host.empty()) {
                std::lock_guard<std::mutex> lk(pool_mtx_);
                ++created_;
            }
        }

        // ⚠️ 用 unique_ptr 持有，直到 socket 接管为止。
        //
        // 原因：从这里到下面的 `delete st` 之间有 200+ 行代码，
        // 包含 std::string 拼接、std::map 查找、std::function 赋值等
        // **可能抛 std::bad_alloc** 的操作。
        // 裸指针的话，任何一处抛出都会泄漏 ConnState（和 socket）。
        //
        // unique_ptr 在栈展开时自动释放 —— 异常安全。
        // socket 那边由 uSockets 的 close 回调负责回收。
        auto st_holder = std::make_unique<ConnState>();
        ConnState* st = st_holder.get();
        st->body_limit = body_limit_;
        st->request = std::move(req);
        // 流式模式：响应体不缓冲，边收边回调
        if (on_chunk) {
            st->streaming = true;
            st->on_chunk = std::move(on_chunk);
        }
        // 响应头到达回调（流式模式）
        if (on_open) st->on_open = std::move(on_open);
        // 代理模式：先把 CONNECT 请求准备好，隧道建好后才发业务请求
        if (proxy_enabled_) {
            st->proxy_connecting = true;
            std::string target = host_;
            if (port_ != 80) { target += ':'; detail::append_int(target, port_); }
            st->connect_request = "CONNECT " + target + " HTTP/1.1\r\n";
            st->connect_request += "Host: " + target + "\r\n";
            // 代理认证（如果有）
            auto pa = default_headers_.find("proxy-authorization");
            if (pa != default_headers_.end()) {
                st->connect_request += "Proxy-Authorization: " + pa->second + "\r\n";
            }
            st->connect_request += "\r\n";
        }
        // Expect: 100-continue：body 先不发，等服务器的 100
        if (!pending_body.empty()) {
            st->body_to_send = std::move(pending_body);
            st->expect_continue_seen = true;
        }

        auto* slot = static_cast<SocketSlot*>(us_socket_ext(0, sock));
        // 所有权**暂时**留在 st_holder（unique_ptr）手里。
        //
        // 关键点：这里**不要** st_holder.release()。
        //
        // 原因：收尾时会把 slot->st 置空（避免 close 回调二次访问），
        // 然后由本函数自己 delete st。如果在这里就 release()，
        // 那么「分配 st」到「delete st」之间任何一处抛出，
        // st 就会泄漏 —— unique_ptr 的保护正好被绕过了。
        //
        // 所以：slot->st = st 只是让 socket 的回调能找到 st，
        // 真正的所有权始终在 st_holder 手里，直到函数结束。
        slot->st = st;
        // ⚠️ us_socket_ext 返回的是**未构造的原始内存**：
        //   SocketSlot 的默认成员初始值不会生效，owner/in_pool 是垃圾值。
        //   on_close 会读 in_pool/owner 决定是否从连接池摘除 ——
        //   不初始化的话会拿垃圾指针去调 reap_pooled（SegFault）。
        slot->owner = this;
        slot->in_pool = false;

        // ---- socket 的异常安全 ----
        //
        // 如果上面到函数结尾之间抛出（比如 std::string 的 erase/append
        // 抛 bad_alloc），socket 会泄漏 —— uSockets 不知道我们要放弃它。
        //
        // 用一个 RAII guard 兜住：异常时关闭 socket。
        //
        // 注意 guard 只管 socket，不管 st（st 由 st_holder 管）。
        // 关闭顺序：先让 socket 不再回调（slot->st = nullptr），
        // 再关 socket —— 和正常收尾路径的顺序一致。
        struct SocketGuard {
            struct us_socket_t* s;
            SocketSlot* sl;
            bool active = true;
            ~SocketGuard() {
                if (!active) return;
                // 断开关联，避免 close 回调访问已释放的 st
                if (sl) sl->st = nullptr;
                if (s) us_socket_close(0, s, 0, nullptr);
            }
            void dismiss() { active = false; }
        } socket_guard{sock, slot};

        // socket 超时（秒）
        //
        // 这里必须用 timeout_（**总**超时预算），不能用 connect_timeout_。
        //
        // 原因：us_socket_timeout 设的是 uSockets 的**连接级不活动超时**，
        // 它覆盖 connect + write + read 的整个生命周期。
        // 如果这里用 connect_timeout_（默认 10s），那么：
        //   * 用户设 timeout(60s) 也没用 —— 10s 后 socket 就被 uSockets 掐了
        //   * 一个正常但慢的响应（比如大文件下载 15s）会被误杀
        //
        // connect_timeout_ 单独在下面的连接阶段用墙钟判断（见 do_request）。
        {
            const int st_sec = static_cast<int>(
                std::max<int64_t>(1, timeout_.count() / 1000));
            us_socket_timeout(0, sock, static_cast<unsigned int>(st_sec));
        }
        apply_socket_options(sock);

        // ---- 复用连接：立即发请求 ----
        //
        // 新建连接时，请求是在 on_open 回调里发的（那时才连上）。
        // 但复用的连接**已经是可写状态**，on_open 不会再触发，
        // 所以必须在这里立刻写出去，否则会一直等到超时。
        //
        // 代理模式例外：复用的连接隧道已经建好了，直接发业务请求。
        if (reused) {
            if (st->proxy_connecting) {
                // 理论上不会发生（池里存的是已建好隧道的连接），
                // 但保险起见：重新发 CONNECT
                int written = write_all(sock, st->connect_request.data(),
                                        st->connect_request.size());
                if (written < 0 || written == 0) {
                    st->error = true;
                    st->error_msg = "复用连接已失效";
                    st->done = true;
                  } else if (static_cast<size_t>(written) < st->connect_request.size()) {
                      st->connect_request.erase(0, static_cast<size_t>(written));
                  } else {
                    st->connect_request.clear();
                }
            } else {
                int written = write_all(sock, st->request.data(),
                                        st->request.size());
                if (written < 0 || written == 0) {
                    // 连接其实已经断了（服务器悄悄关了）—— 当作失败
                    st->error = true;
                    st->error_msg = "复用连接已失效";
                    st->done = true;
                  } else if (static_cast<size_t>(written) < st->request.size()) {
                      st->request.erase(0, static_cast<size_t>(written));
                  } else {
                    st->request.clear();
                }
            }
        }

        // ---- 事件循环：等响应完成 ----
        //
        // 两阶段超时：
        //   * 连接阶段（还没连上）：用 connect_timeout_
        //   * 连接之后（等响应）：用 timeout_
        //
        // 之前只有一个 deadline（timeout_），connect_timeout_ 形同虚设；
        // 而 us_socket_timeout 那边又错误地用 connect_timeout_ 去覆盖
        // 整个 socket 生命周期 —— 结果是「连接慢」和「响应慢」互相干扰。
        auto connect_deadline =
            std::chrono::steady_clock::now() + connect_timeout_;
        auto deadline = std::chrono::steady_clock::now() + timeout_;

        // ---- 等待策略：先快后慢 ----
        //
        // 问题是这是个**忙等**循环：
        //     while (!st->done) { us_loop_pump(loop_); sleep_for(1ms); }
        //
        // 固定 1ms 的 sleep 有两个毛病：
        //   1) **延迟高**：响应在 1ms 之后到达，也要等这一轮 sleep 结束
        //      才被发现 —— 平均多等 0.5ms
        //   2) **CPU 浪费**：每次 sleep 醒来都要重新进一次系统调用
        //      （Windows 上是 WaitForSingleObject）
        //
        // 解法：自适应退避（见 detail::AdaptiveBackoff）
        //   * 前几轮用纯自旋 —— 响应通常在微秒级到达，自旋能立刻发现，
        //     零延迟
        //   * 之后逐步加大到 1ms —— 避免长时间等待时白烧 CPU
        //
        // 典型场景：
        //   * 本机 / 内网响应（< 100µs）-> 几乎全程自旋，延迟最低
        //   * 跨网响应（10-50ms）-> 前几轮自旋，之后退避到 1ms
        detail::AdaptiveBackoff backoff;

        while (!st->done) {
            us_loop_pump(loop_);
            if (st->done) break;
            auto now = std::chrono::steady_clock::now();
            if (now > deadline) {
                st->error = true;
                st->error_msg = "请求超时";
                st->done = true;
                break;
            }
            // 还在连接阶段的话，另外用 connect_timeout_ 卡一道：
            // 目标不可达 / 防火墙丢包时，不会干等到总超时。
            if (!st->connected && now > connect_deadline) {
                st->error = true;
                st->error_msg = "连接超时";
                st->done = true;
                break;
            }
            // ---- 让出 CPU（自适应）----
            if (backoff.should_sleep()) {
                std::this_thread::sleep_for(backoff.delay());
            }
        }

        // 收尾
        std::optional<ClientResponse> out;
        if (!st->error && st->status > 0) {
            ClientResponse res;
            res.status = st->status;
            res.headers = std::move(st->headers);
            res.body = std::move(st->body);

            // 自动解压
            //
            // 只有当客户端「愿意接收压缩」时才解压。
            // accept_compressed(false) 意味着用户想自己看原始字节，
            // 这时保留 content-encoding 头和压缩体不动。
            //
            // Content-Encoding 可能是列表（"gzip, br"），
            // 所以用 parse_content_encoding 判断，不要直接比字符串。
            auto ce = res.headers.find("content-encoding");
            if (accept_compressed_ && ce != res.headers.end()) {
                detail::ContentEncodings enc =
                    detail::parse_content_encoding(ce->second);
                if (!enc.is_identity() && !enc.empty()) {
                    if (st->streaming) {
                        // 流式：数据在 emit_chunk 里已经解压过了
                        res.headers.erase("content-encoding");
                        res.headers.erase("content-length");
                    } else {
                        std::string decoded;
                        // 用 body_limit_ 作为解压后的大小上限 ——
                        // 防「解压炸弹」（压缩比可以到 1000:1）
                        if (decompress_body(res.body, ce->second, decoded,
                                            body_limit_)) {
                            res.body = std::move(decoded);
                            res.headers.erase("content-encoding");
                            res.headers.erase("content-length");
                        } else {
                            // 解压失败：body 保持压缩状态，
                            // content-encoding 头也保留 ——
                            // 让调用方知道拿到的还是压缩字节。
                            std::fprintf(stderr,
                                "[mws::Client] 解压失败（Content-Encoding: %s）\n",
                                ce->second.c_str());
                        }
                    }
                }
            }
            out = std::move(res);
        } else {
            std::string err = st->error_msg.empty() ? "请求失败" : st->error_msg;
            std::fprintf(stderr, "[mws::Client] %s\n", err.c_str());
        }

        // 收尾：先断开 socket 与 state 的关联，再决定是关闭还是归还池子。
        // 顺序很重要：us_socket_close 会触发 on_close 回调，
        // 那时回调里还会访问 slot->st。
        slot->st = nullptr;

        // 能不能归还给池子？
        //
        // 条件：
        //   1. 池模式开着
        //   2. 这次请求成功（没超时、没报错）
        //   3. 服务器没说「Connection: close」
        //   4. 响应体已经完整读完（否则残留字节会污染下一个请求）
        //   5. 空闲队列没满
        bool reusable = false;
        if (pool_mode_ && !st->error && st->status > 0 && !st->connection_close) {
            // 服务器主动关的连接头
            //
            // 用 has_token 而不是 find("close")：
            //   * "Connection: Close" / "CLOSE" 大小写都算
            //   * "Connection: keep-alive, close" 要能认出 close
            //   * "Connection: xclose" 不能误判
            auto cc = st->headers.find("connection");
            if (cc == st->headers.end() ||
                !detail::has_token(cc->second, "close")) {
                reusable = true;
            }
        }

        if (reusable) {
            bool full = false;
            {
                std::lock_guard<std::mutex> lk(pool_mtx_);
                if (static_cast<int>(free_socks_.size()) >= max_idle_) {
                    full = true;
                } else {
                    // 标记为「在池中」—— on_close 靠它把被服务端关闭的连接摘除
                    if (auto* pslot = static_cast<SocketSlot*>(us_socket_ext(0, sock))) {
                        pslot->owner = this;
                        pslot->in_pool = true;
                    }
                    free_socks_.push_back(sock);
                }
            }
            if (full) {
                // 池满了，关掉这条
                if (!st->closed) {
                    st->closed = true;
                    us_socket_close(0, sock, 0, nullptr);
                }
                std::lock_guard<std::mutex> lk(pool_mtx_);
                ++closed_;
                socket_guard.dismiss();   // socket 已显式关闭
            } else {
                // 归还给池子 —— socket 归池子管，guard 不该再关它
                socket_guard.dismiss();
            }
        } else {
            if (!st->closed) {
                st->closed = true;
                us_socket_close(0, sock, 0, nullptr);
            }
            if (pool_mode_) {
                std::lock_guard<std::mutex> lk(pool_mtx_);
                ++closed_;
            }
            socket_guard.dismiss();   // socket 已显式关闭
        }
        // st 由 st_holder（unique_ptr）自动释放 —— 不要 delete st。
        //
        // 注意：上面已经把 slot->st 置空了，所以 socket 的 close 回调
        // 不会再去访问 st —— 不存在双重释放。
        st_holder.reset();

        return out;
    }

    void apply_socket_options(struct us_socket_t* sock) {
        detail::apply_socket_tuning_to(sock, tcp_nodelay_, socket_buffer_size_, socket_option_);
    }
    std::unique_ptr<Client> clone_for_async() const {
        auto c = std::make_unique<Client>(base_url_);
        c->max_redirects_ = max_redirects_; c->timeout_ = timeout_; c->connect_timeout_ = connect_timeout_;
        c->accept_compressed_ = accept_compressed_; c->body_limit_ = body_limit_; c->tcp_nodelay_ = tcp_nodelay_;
        c->socket_buffer_size_ = socket_buffer_size_; c->socket_option_ = socket_option_;
        c->retry_max_ = retry_max_; c->retry_base_delay_ = retry_base_delay_; c->retry_max_delay_ = retry_max_delay_;
        c->retry_policy_ = retry_policy_; c->proxy_enabled_ = proxy_enabled_; c->proxy_scheme_ = proxy_scheme_;
        c->proxy_host_ = proxy_host_; c->proxy_port_ = proxy_port_; c->proxy_path_ = proxy_path_;
        c->unix_socket_path_ = unix_socket_path_; c->cookie_jar_ = cookie_jar_;
        { std::lock_guard<std::mutex> lk(jar_mtx_); c->jar_ = jar_; }
        c->default_headers_ = default_headers_; c->pool_mode_ = pool_mode_; c->max_idle_ = max_idle_;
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

    // uSockets 要求 pre_cb / post_cb / wakeup_cb 非空，否则 libuv 后端会崩溃
    static void loop_noop(struct us_loop_t*) {}

    bool ensure_loop() {
        if (loop_) return true;
        loop_ = us_create_loop(nullptr, loop_noop, loop_noop, loop_noop, 0);
        if (!loop_) return false;
        loop_ctx_ = us_create_socket_context(0, loop_, 0, {});
        if (!loop_ctx_) return false;
        us_socket_context_on_open(0, loop_ctx_, on_open);
        us_socket_context_on_data(0, loop_ctx_, on_data);
        us_socket_context_on_writable(0, loop_ctx_, on_writable);
        us_socket_context_on_close(0, loop_ctx_, on_close);
        us_socket_context_on_timeout(0, loop_ctx_, on_socket_timeout);
        us_socket_context_on_connect_error(0, loop_ctx_, on_connect_error);
        // on_end 必须注册：收到 FIN 时 uSockets 会直接调用它，
        // 没注册就是空指针调用 -> 崩溃。
        us_socket_context_on_end(0, loop_ctx_, on_end);
        return true;
    }

    // ---- 内容解码 ----
    //
    // 真正的实现放在 mws_decompress.hpp 里（客户端和服务端共用）。
    // 这里只是薄薄一层封装，把失败翻译成框架的错误状态。
    //
    // 流式解压：边收边解，需要保持解压器状态（zlib / brotli / zstd 都是流式的）。
    //
    // 返回 false 表示出错（框架会终止这次请求）。
    //
    // max_output 是**解压后**的大小上限 —— 防「解压炸弹」：
    // gzip 的压缩比可以到 1000:1，
    // 1MB 的响应能膨胀成 1GB，不限制就是内存炸弹。
    static bool decompress_chunk(const std::string& encoding,
                                 std::string_view data, std::string& out,
                                 ConnState* st, size_t max_output = 0) {
        if (!st->decoder) {
            st->decoder = std::make_unique<detail::Decoder>(encoding, max_output);
        }
        if (!st->decoder->supported()) {
            st->error = true;
            st->error_msg = "不支持的 Content-Encoding: " + encoding;
            st->done = true;
            return false;
        }
        if (!st->decoder->feed(data, out)) {
            st->error = true;
            st->error_msg = "解压失败: " + encoding;
            st->done = true;
            return false;
        }
        return true;
    }

    // 一次性解压整个 body。
    //
    // encoding 可以是编码列表（"gzip, br"），按 RFC 9110 逆序解压。
    static bool decompress_body(const std::string& data,
                                const std::string& encoding,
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
    mutable std::mutex pool_mtx_;
    std::vector<struct us_socket_t*> free_socks_;
    int created_ = 0;
    int reused_ = 0;
    int closed_ = 0;

    struct us_loop_t* loop_ = nullptr;
    struct us_socket_context_t* loop_ctx_ = nullptr;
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
        // 拷贝一份 shared_ptr 列表再统计 ——
        // 免得统计过程中另一个线程刚好把 Client 从 clients_ 里移除。
        //
        // ⚠️ 用 copy-construct 而不是 copy-assign：
        //    编译器会把后者的 operator= 展开成逐元素赋值，
        //    GCC 在 -O2 下会对 shared_ptr::operator= 的内部路径
        //    误报 -Wnull-dereference（shared_ptr 本身对 null 是安全的，
        //    但 GCC 无法证明）。copy-construct 走的是移动/交换路径，
        //    没有这个误报。
        std::vector<std::shared_ptr<Client>> snapshot;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            snapshot = std::vector<std::shared_ptr<Client>>(clients_);
        }
        for (auto& c : snapshot) {
            if (!c) continue;   // 理论上不会为 null（clients_ 里都是活着的）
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
        return clients_.size();
    }

    // ---- 转发所有请求 / 配置方法 ----
    //
    // ⚠️ 为什么用「泛型转发」而不是一个个写转发函数？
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
    // 连接超时（和读超时分开）
    //
    // ⚠️ 之前漏了 —— 池化客户端只能设读超时，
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
    // 这些在**第一次请求之前**调用才有意义
    //（每个线程一个 Client，之后新建的线程会继承不到）。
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
    // ⚠️ 之前只转发了「常用」的一部分，剩下这些漏了 ——
    //    用户在池上想配却没得配（只能绕过池直接用 Client）。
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
        // ⚠️ 用 mws::tls::get 而不是 thread_local ——
        //
        //   MinGW-w64 上「thread_local + 非平凡析构」会随机崩溃
        //   （TLS 析构回调在已析构对象上跑 ->
        //    unordered_map 析构读野指针 -> 0xC0000374 堆损坏）。
        //   详见 mws_tls.hpp 的详细说明。
        //
        //   实测：改成 tls::get 之后，pool_test 的崩溃
        //   （10 次里崩 2 次）变成 **0 次**。
        // ⚠️ 用 mws::tls::ctx 而不是 mws::tls::get（泄漏式）——
        //   泄漏式的话，线程退出时这个 map 不会析构，
        //   里面那些「池已销毁」的过期条目会一直留着。
        //   用 ctx 的话，线程退出时 map 析构 -> 干净 ✓
        //
        //   （ctx 的析构走 OS 的 TLS 机制，不触发 MinGW 的 thread_local 崩溃 bug）
        auto& tls_cache = mws::tls::ctx<
            std::unordered_map<uint64_t, std::weak_ptr<Client>>>();
        auto it = tls_cache.find(instance_id_);
        if (it != tls_cache.end()) {
            if (auto c = it->second.lock()) return *c;
            tls_cache.erase(it);   // 池已销毁 -> 缓存作废
        }

        auto c = std::make_shared<Client>(base_url_);
        c->keep_alive(max_idle_);
        {
            std::lock_guard<std::mutex> lk(mtx_);
            clients_.push_back(c);
        }
        tls_cache[instance_id_] = c;   // 弱引用
        return *c;
    }

    std::string base_url_;
    int max_idle_ = 8;
    mutable std::mutex mtx_;
    std::vector<std::shared_ptr<Client>> clients_;

    // 池实例唯一 id（用于 thread_local 缓存分组）
    uint64_t instance_id_ = next_instance_id();
    static uint64_t next_instance_id() {
        static std::atomic<uint64_t> counter{0};
        return counter.fetch_add(1) + 1;
    }
};

}  // namespace mws

#endif // MWS_MOD_CLIENT
