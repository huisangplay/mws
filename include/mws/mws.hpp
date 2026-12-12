// ===========================================================================
// mws.hpp —— 基于 uWebSockets 的易用 Web 框架（micro web server）
//
// 设计目标：
//   * 单文件 header-only，用户只需 #include "mws.hpp"
//   * 上手简单：res.json(obj) / req.param("id")，像 httplib 一样顺手
//   * 性能好：底层是 uWebSockets（per-core 事件循环）
//   * 自由搭配：不绑定数据库、配置格式、日志库
//   * C++26 原生反射：struct <-> JSON 双向自动转换（零宏、零样板）
//
// 依赖：uWebSockets(header-only) + uSockets(静态库) + zlib + libuv(Windows)
//
// ===========================================================================
#pragma once

#ifndef MWS_MOD_MWS
#define MWS_MOD_MWS

// ===========================================================================
// 版本信息
//
//   MWS_VERSION          —— 完整版本号 "0.1.0"
//   MWS_VERSION_MAJOR    —— 主版本号
//   MWS_VERSION_MINOR    —— 次版本号
//   MWS_VERSION_PATCH    —— 修订号
//   MWS_VERSION_HEX      —— 0x00MMmmpp，方便数值比较
//
//   HEX 的编码方式：**major<<16 | minor<<8 | patch**
//   所以 0.1.0 -> 0x00000100，1.2.3 -> 0x00010203。
//   （每个段占 8 位，够用到 255 —— 现实里版本号不会超过这个范围）
//
// 用法：
//   static_assert(MWS_VERSION_MAJOR >= 0);
//   if (MWS_VERSION_HEX >= 0x00010000) { /* 用了 1.x 才有的新 API */ }
//
// ⚠️ 这些宏是**编译期常量**，跟着头文件走 ——
//    升级库文件即可，不需要重新编译业务代码里的版本判断。
// ===========================================================================
#ifndef MWS_VERSION
#    define MWS_VERSION          "0.1.0"
#    define MWS_VERSION_MAJOR    0
#    define MWS_VERSION_MINOR    1
#    define MWS_VERSION_PATCH    0
//   major<<16 | minor<<8 | patch  ->  0.1.0 = 0x00000100
#    define MWS_VERSION_HEX      0x00000100
#endif

#include <uWebSockets/App.h>

// uSockets 的底层 API（us_socket_timeout / us_socket_t）
//
// App.h 会间接带上 libusockets.h，但那是「碰巧」——
// 显式 include 一下，依赖关系才清楚。
#include <uSockets/libusockets.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <concepts>
#include <condition_variable>
#include <stop_token>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

// ---------------------------------------------------------------------------
// uSockets 补充声明
//
// libusockets.h 里**没有**声明 us_loop_pump，但静态库里确实有这个符号。
// 它是「跑一轮事件循环然后立刻返回」的接口（libuv 后端 = uv_run(NOWAIT)）。
//
// 我们用它替代 uWS::App::run()，因为 App::run() 在 Windows 上永远不返回
// （详见 Server::run_loop() 的注释）。
// ---------------------------------------------------------------------------
extern "C" void us_loop_pump(struct us_loop_t* loop);

// SDK 内部共用的字符串工具（所有模块共用一份）
#include "mws_str.hpp"

// TLS 安全封装（MinGW 上 thread_local + 非平凡析构会崩，详见文件头）
#include "mws_tls.hpp"

// URL 编解码（纯字符串操作，不依赖服务端）
#include "mws_url.hpp"

// HTTP 协议头语义（Range / ETag / 条件请求，纯协议规则）
#include "mws_http.hpp"

// JSON 解析 / 序列化（纯数据处理，不依赖服务端）
#include "mws_json.hpp"

// 配置文件 / 环境变量解析（含 mws::env 简版入口）
#include "mws_config.hpp"

// 日期 / 时间工具（HTTP 日期、ISO 8601、时长解析）
#include "mws_time.hpp"

// 统一响应模型（ApiError / Result<T> / envelope 构造）
//
// 放在 mws_json.hpp 之后 —— ApiError::to_json() 需要 JsonValue。
#include "mws_result.hpp"

// 路由约束 + 路由元数据（ParamConstraint / RouteMeta / RouteBuilder）
//
// 注意：本文件不 include mws.hpp（避免循环依赖），
//       所以它被放在 mws.hpp 的标准头之后、类型定义之前。
#include "mws_router.hpp"

// 服务端 multipart/form-data 解析 + 流式请求体
#include "mws_multipart.hpp"

namespace mws {

// ===========================================================================
// MoveOnlyFn —— 只能移动的 std::function 替代品
//
// 定义在 mws_str.hpp（见该文件末尾），因为：
//   * 它是纯工具类型，不依赖服务端任何东西
//   * mws_router.hpp / mws_multipart.hpp 这些独立头也能用到
//
// 相比 std::function 的优势：
//   * 支持 move-only 捕获（std::function 根本存不进去）
//   * 内联存储 48 字节 —— 小 lambda **零堆分配**
//     （std::function 的 SBO 上限只有 16 字节）
//   * 只可移动，不可拷贝 —— 语义更准确（「注册一次，之后不改」）
// ===========================================================================

// ===========================================================================
// AbortState —— 「客户端断开」的状态和回调链
// ===========================================================================
//
// 「客户端断开」有**两条**触发路径：
//
//   1. uWS 的 onAborted（服务器自己发现 socket 关了）
//   2. Server 的 SSE 存活探测（发现客户端走了）
//
// 两条路径可能**同时**发生 —— 比如探测刚发现 socket 死了，
// 紧接着 uWS 也回调了 onAborted。
//
// 如果两条路径都执行一遍回调，用户回调会跑两次
//（比如 SseHub 的 close() 被调两次）。
//
// ⚠️ **CAS 必须在锁内** ——
//
//   如果在锁外 CAS：
//     线程 A: CAS 成功 -> 还没拿锁
//     线程 B: on_abort() 拿锁 -> 看到 aborted==true -> **当场执行回调**
//     线程 A: 拿锁 -> 搬空列表 -> 列表里也可能有同一个回调
//   -> 回调被执行**两次**。
//
//   在锁内 CAS（和搬空列表是一个原子步骤）：
//     * on_abort() 先跑 -> 读到 false -> push -> 被搬空带走 ✓
//     * onAborted 先跑 -> CAS + 搬空 ->
//       on_abort() 读到 true -> 当场执行 ✓
//   两种顺序都不丢回调，也不重复执行。
//
// ---------------------------------------------------------------------------
// 为什么抽成独立结构（而不是 Res 的嵌套类型）？
//
//   因为**两条路径**都要用同一套「CAS + 搬空 + 执行」逻辑：
//     * Req 的 onAborted 回调
//     * Res 的 SSE 存活探测回调
//
//   以前两边各写一遍 —— 而且**写错了**：
//   Req 那份没有 try/catch，回调抛异常会一路逃出去，
//   落到 uWS 的 noexcept 回调上下文里 -> std::terminate()。
//   Res 那份有 try/catch。
//
//   现在只有一份实现，行为必然一致。
// ===========================================================================
struct AbortState {
    // 必须是原子量：写发生在 uWS 事件循环线程（onAborted 回调里），
    // 读发生在业务线程池线程（Res::async() 里的 res.aborted()）。
    // 普通 bool 跨线程读写是数据竞争（UB）——
    // 实际后果是 worker 可能读到过期的 false，
    // 继续往已断开的 socket 写，uWS 会直接 std::terminate()。
    //
    // 同一文件里的 SseSession::alive_ 就是用 std::atomic<bool> 实现的，
    // 这里保持一致。
    std::atomic<bool> aborted{false};

    // 回调列表：onAborted 会遍历它，而业务线程可能同时往里 push_back
    //（比如 Res::sse() 在注册了 onAborted 之后才追加回调）。
    // 没有锁的话，push_back 可能触发 vector 扩容导致遍历中的迭代器失效。
    std::mutex cb_mtx;
    std::vector<std::function<void()>> callbacks;

    // ---- 断开时执行所有回调 ----
    //
    // ⚠️ 回调抛异常会被**吞掉**（记到 stderr）——
    //   因为调用方在 noexcept 上下文里
    //   （uWS 的 onAborted 回调、析构路径），
    //   让异常逃出去就是 std::terminate()。
    //   一个坏回调不该连累其它回调，也不该拖垮整个服务。
    void drain_callbacks() noexcept {
        std::vector<std::function<void()>> cbs;
        {
            // CAS：只有赢家继续往下走。
            std::lock_guard<std::mutex> lk(cb_mtx);
            bool expected = false;
            if (!aborted.compare_exchange_strong(expected, true,
                                                  std::memory_order_acq_rel)) {
                // 另一条路径已经触发过了 —— 什么都不做。
                return;
            }
            // 把回调列表**搬**一份出来再遍历：
            // 业务线程可能正在往 callbacks 里 push_back，
            // 直接遍历会撞上 vector 扩容（迭代器失效）。
            //
            // ⚠️ 用 std::move 而不是拷贝 ——
            //    回调类型是 MoveOnlyFn（不可拷贝）。
            //    在锁内把整个 vector 搬走，读端就拿到了**独占**的一份快照，
            //    不会和并发 push_back 打架；
            //    搬空之后新注册的回调会走 on_abort() 的「已断开」分支，
            //    当场执行，不会丢。
            cbs = std::move(callbacks);
            callbacks.clear();
        }
        // ⚠️ 在锁**外**执行 —— 用户回调可能很慢，
        //    不能占着锁（否则并发注册的回调会被卡住）。
        for (auto& cb : cbs) {
            if (!cb) continue;
            try {
                cb();
            } catch (...) {
                std::fprintf(stderr,
                             "[mws] on_abort 回调抛出异常（已忽略）\n");
            }
        }
    }
};

// ===========================================================================
// 状态码 / MIME
// ===========================================================================
//
// ⚠️ 定义在 mws_str.hpp（不是 mws.hpp）——
//    因为 mws_result.hpp（ApiError / Err 工厂）也要用它们，
//    而 mws_result.hpp 是比 mws.hpp **更低层**的独立头
//    （它只依赖 mws_json.hpp，不能拖进整个服务端）。
//
//    以前 status:: 在 mws.hpp 里，mws_result.hpp 只能用裸数字
//    （make(404, ...)），于是同一个状态码在两处各写一遍 ——
//    改一处忘了另一处就会漂移。

// ===========================================================================
// Env —— 环境变量辅助（替代配置文件的标准做法）
//
// ⚠️ 实现在 mws_config.hpp 里（连同完整的 config::Config）。
//    这里只做转出，方便 mws.hpp 的用户直接用 mws::env::get_int()。
// ===========================================================================

// ===========================================================================
// detail —— 内部工具
// ===========================================================================
namespace detail {

// to_lower / iequals / to_lower_into / trim / trim_crlf 都放在
// mws_str.hpp 里 —— 那是所有模块（含不依赖 mws.hpp 的独立头）共用的地方。

// 状态码 -> "200 OK"
//
// 返回 std::string（而不是 string_view）——
// 因为未知状态码要拼数字，没法指向字面量。
// 常见状态码依然零分配（SSO 小字符串优化）。
inline std::string status_line(int code) {
    switch (code) {
        case status::OK: return "200 OK";
        case status::CREATED: return "201 Created";
        case status::ACCEPTED: return "202 Accepted";
        case status::NON_AUTHORITATIVE_INFORMATION: return "203 Non-Authoritative Information";
        case status::NO_CONTENT: return "204 No Content";
        case status::RESET_CONTENT: return "205 Reset Content";
        case status::PARTIAL_CONTENT: return "206 Partial Content";
        case 300: return "300 Multiple Choices";
        case status::MOVED_PERMANENTLY: return "301 Moved Permanently";
        case status::FOUND: return "302 Found";
        case 303: return "303 See Other";
        case status::NOT_MODIFIED: return "304 Not Modified";
        case 305: return "305 Use Proxy";
        case status::TEMPORARY_REDIRECT: return "307 Temporary Redirect";
        case status::PERMANENT_REDIRECT: return "308 Permanent Redirect";
        case status::BAD_REQUEST: return "400 Bad Request";
        case status::UNAUTHORIZED: return "401 Unauthorized";
        case 402: return "402 Payment Required";
        case status::FORBIDDEN: return "403 Forbidden";
        case status::NOT_FOUND: return "404 Not Found";
        case status::METHOD_NOT_ALLOWED: return "405 Method Not Allowed";
        case status::NOT_ACCEPTABLE: return "406 Not Acceptable";
        case 407: return "407 Proxy Authentication Required";
        case status::REQUEST_TIMEOUT: return "408 Request Timeout";
        case status::CONFLICT: return "409 Conflict";
        case status::GONE: return "410 Gone";
        case 411: return "411 Length Required";
        case 412: return "412 Precondition Failed";
        case status::PAYLOAD_TOO_LARGE: return "413 Payload Too Large";
        case status::URI_TOO_LONG: return "414 URI Too Long";
        case status::UNSUPPORTED_MEDIA_TYPE: return "415 Unsupported Media Type";
        case status::RANGE_NOT_SATISFIABLE: return "416 Range Not Satisfiable";
        case status::EXPECTATION_FAILED: return "417 Expectation Failed";
        case 421: return "421 Misdirected Request";
        case status::UNPROCESSABLE_ENTITY: return "422 Unprocessable Entity";
        case 423: return "423 Locked";
        case 424: return "424 Failed Dependency";
        case 426: return "426 Upgrade Required";
        case 428: return "428 Precondition Required";
        case status::TOO_MANY_REQUESTS: return "429 Too Many Requests";
        case 431: return "431 Request Header Fields Too Large";
        case 451: return "451 Unavailable For Legal Reasons";
        case status::INTERNAL_SERVER_ERROR: return "500 Internal Server Error";
        case status::NOT_IMPLEMENTED: return "501 Not Implemented";
        case 502: return "502 Bad Gateway";
        case status::SERVICE_UNAVAILABLE: return "503 Service Unavailable";
        case 504: return "504 Gateway Timeout";
        case 505: return "505 HTTP Version Not Supported";
        case 506: return "506 Variant Also Negotiates";
        case 507: return "507 Insufficient Storage";
        case 508: return "508 Loop Detected";
        case 510: return "510 Not Extended";
        case 511: return "511 Network Authentication Required";

        // ---- 非标准状态码 ----
        //
        // 499 是 nginx 约定的「客户端主动关闭请求」。
        // 服务端用它表示「handler 回调返回 false，用户要中止」。
        case 499: return "499 Client Closed Request";

        // ---- 未知状态码 ----
        //
        // 原来这里直接返回 "200 OK"，等于**把状态码吞掉** ——
        // 比如 res.status(307) 会真的发出 200，客户端根本不会重定向。
        // 现在改成用标准的 "<code> Status" 形式（保留真实状态码）。
        default: {
            std::string s;
            s.reserve(16);
            detail::append_int(s, code);
            s += " Status";
            return s;
        }
    }
}



// MIME 推断（按扩展名）—— 零分配：扩展名视图 + iequals 大小写不敏感比较，
// 不再 to_lower 构造临时 std::string（每次 file()/静态服务都走这里）。
inline std::string_view mime_of(std::string_view path) {
    // 只看文件名最后一段里的点：目录里的点不应误判（如 "/a.b/noext"）。
    size_t slash = path.find_last_of("/\\");
    std::string_view fname = slash == std::string_view::npos ? path : path.substr(slash + 1);
    auto fdot = fname.rfind('.');
    if (fdot == std::string_view::npos || fdot == 0) return mime::OCTET;
    std::string_view e = fname.substr(fdot + 1);
    if (e.empty()) return mime::OCTET;
    if (detail::iequals(e, "html") || detail::iequals(e, "htm")) return mime::HTML;
    if (detail::iequals(e, "txt") || detail::iequals(e, "log")) return mime::TEXT;
    if (detail::iequals(e, "json")) return mime::JSON;
    if (detail::iequals(e, "xml")) return mime::XML;
    if (detail::iequals(e, "csv")) return mime::CSV;
    if (detail::iequals(e, "js") || detail::iequals(e, "mjs")) return mime::JAVASCRIPT;
    if (detail::iequals(e, "css")) return "text/css; charset=utf-8";
    if (detail::iequals(e, "png")) return "image/png";
    if (detail::iequals(e, "jpg") || detail::iequals(e, "jpeg")) return "image/jpeg";
    if (detail::iequals(e, "gif")) return "image/gif";
    if (detail::iequals(e, "svg")) return "image/svg+xml";
    if (detail::iequals(e, "ico")) return "image/x-icon";
    if (detail::iequals(e, "webp")) return "image/webp";
    if (detail::iequals(e, "woff")) return "font/woff";
    if (detail::iequals(e, "woff2")) return "font/woff2";
    if (detail::iequals(e, "ttf")) return "font/ttf";
    if (detail::iequals(e, "mp4")) return "video/mp4";
    if (detail::iequals(e, "webm")) return "video/webm";
    if (detail::iequals(e, "mp3")) return "audio/mpeg";
    if (detail::iequals(e, "pdf")) return "application/pdf";
    if (detail::iequals(e, "zip")) return "application/zip";
    if (detail::iequals(e, "gz")) return "application/gzip";
    if (detail::iequals(e, "wasm")) return "application/wasm";
    return mime::OCTET;
}

// 按 filesystem::path 推断 MIME（内部转 string_view 走同一逻辑，避免调用点
// 手写 .extension().string() 临时串）。
inline std::string_view mime_of(const std::filesystem::path& p) {
    // 返回值是内置字符串字面量视图（不指向下面的临时串），故临时串生命周期安全；
    // string_view 版共用同一套扩展名逻辑。
    // 注意：string_view 版按“最后一个点”切扩展名，且 fdot==0（隐藏文件）会
    // 直接返回 octet-stream，所以这里必须传完整路径（或完整文件名），
    // 不能把 extension() 的 ".html" 单独传进去。
    std::string full = p.string();
    return mime_of(std::string_view(full));
}

// ===========================================================================
// DataSink —— Content Provider 的写入端
// ===========================================================================
class DataSink {
public:
    explicit DataSink(uWS::HttpResponse<false>* res) : res_(res) {}

    // 写入数据，返回写入的字节数
    //
    // ⭐ 主接口用 std::span<const char> 而不是 (const char*, size_t)：
    //    指针和长度**打包成一个值**，不可能出现「指针对、长度错」
    //    这种失配（那会读到越界内存）。
    size_t write(std::span<const char> data) {
        if (!res_ || data.empty()) return 0;
        res_->write(std::string_view(data.data(), data.size()));
        written_ += data.size();
        return data.size();
    }

    size_t write(std::string_view s) {
        return write(std::span<const char>(s.data(), s.size()));
    }

    // 保留 (ptr, len) 形态的便利重载
    //
    // ⚠️ std::span **不能**从 `f(ptr, len)` 隐式构造
    //    （span 的两参构造函数不是隐式转换），所以这个重载必须显式保留，
    //    否则 `sink.write(buf.data(), buf.size())` 这种调用会编译失败。
    size_t write(const char* data, size_t len) {
        return write(std::span<const char>(data, len));
    }
    // 已写入的总字节数（框架用它判断 provider 是否还有数据）
    [[nodiscard]] size_t bytes_written() const noexcept { return written_; }

    [[nodiscard]] bool closed() const noexcept { return res_ == nullptr; }

private:
    uWS::HttpResponse<false>* res_;
    size_t written_ = 0;
};

// 直接往 uWS 的 res 上写一个错误响应（跳过 Res 包装）。
//
// ⚠️ 为什么需要这个 helper：
//    在「还没进入 Res 包装」的路径上（比如路由分派阶段的
//    参数约束失败、body 大小超限、流式上传中断、Range 不可满足），
//    只能直接操作 uWS 的 res 对象。
//    早期这些地方各写一遍
//        res->writeStatus(...);
//        res->writeHeader("Content-Type", mime::JSON);
//        res->end(detail::build_error_envelope(...));
//    —— 共 10 处。漏一处就会让某个错误路径返回**非 envelope 格式**，
//    客户端的 envelope 解析直接失效。
//
//    现在统一走这里，格式**只有一种**。
//
// extra_headers：额外要写的响应头（比如 416 的 "Content-Range"）。
template <typename ResPtr>
inline void write_error_envelope(ResPtr* res, int status, const ApiError& e,
                                 const std::vector<std::pair<std::string, std::string>>&
                                     extra_headers = {}) {
    res->writeStatus(status_line(status));
    res->writeHeader("Content-Type", mime::JSON);
    for (const auto& h : extra_headers) {
        res->writeHeader(h.first, h.second);
    }
    res->end(build_error_envelope(e));
}

// 413 / 408 unified senders (streaming multipart / body / collect_body shared)
template <typename ResPtr>
inline void write_payload_too_large(ResPtr* res) {
    write_error_envelope(res, status::PAYLOAD_TOO_LARGE, ApiError(status::PAYLOAD_TOO_LARGE, "PAYLOAD_TOO_LARGE", "payload too large"));
}
template <typename ResPtr>
inline void write_request_timeout(ResPtr* res, const char* msg) {
    write_error_envelope(res, status::REQUEST_TIMEOUT, ApiError(status::REQUEST_TIMEOUT, "REQUEST_TIMEOUT", msg));
}

// 416 Range Not Satisfiable
//
// ⚠️ 单独抽出来的原因：这个错误有**两个**发送路径
//    （content_provider 和 send_file），两处以前各写一遍，于是：
//      * 一处用 status::RANGE_NOT_SATISFIABLE，另一处用裸数字 416
//      * Content-Range 头可能只在一处加了
//
//    现在统一走这里 —— 状态码、错误码、响应头都只有一份定义。
template <typename ResPtr>
inline void write_range_not_satisfiable(ResPtr* res, uintmax_t total_size) {
    write_error_envelope(
        res, status::RANGE_NOT_SATISFIABLE,
        ApiError(status::RANGE_NOT_SATISFIABLE, "RANGE_NOT_SATISFIABLE",
                 "requested range not satisfiable"),
        {{"Content-Range", [total_size]{
            std::string v = "bytes */";
            detail::append_int(v, total_size);
            return v;
        }()}});
}

}  // namespace detail

// 前置声明：Res 的异步接口需要一个线程池指针
class ThreadPool;

// 前置声明（Req 里要持有「流式收尾回调」，它的签名用到 Res）
class Res;

// ===========================================================================
// Req —— 请求视图（零拷贝，仅在 handler 期间有效）
//
// 可写：中间件 / 切面可以通过 set()/get() 在请求上挂载「请求作用域数据」，
//       例如解析出的用户身份、trace id、请求上下文等。
// ===========================================================================
class Req {
public:
    explicit Req(uWS::HttpRequest* r) : r_(r) {}

    // ---- 请求元数据快照 ----
    //
    // 为什么需要快照？
    //
    // 带 body 的请求（POST/PUT/PATCH）是「延迟响应」：
    //   1. uWS 解析完请求行和头
    //   2. 我们挂 onData 回调，开始收 body
    //   3. body 收齐后，onData 回调里才跑中间件链和 handler
    //
    // 问题：第 3 步时，uWS 已经把「请求头缓冲区」回收/复用了，
    //       此时再调 req->getMethod() / req->getUrl() 拿到的是**垃圾或空**。
    //       （表现出来就是访问日志里 method/path 是空的。）
    //
    // 解决：在 dispatch 阶段（第 1 步之后、收 body 之前）把元数据**拷贝**出来，
    //       之后所有访问都从快照读。
    //
    // 只拷 method / path / query 三个最常用的，
    // 其它 header 仍然走 uWS（它们在 onData 时通常还有效，
    // 因为 uWS 的 header 数组在 body 期间不会被覆盖）。
    //
    // ---- 性能：单缓冲 + SSO ----
    //
    // 之前是 3 个独立的 std::string（method_snap_ / path_snap_ / query_snap_）。
    // 每个非空 string 至少一次堆分配 = **每个请求 2~3 次 malloc**。
    //
    // 现在打包到**一个** std::string 里：
    //   [method][\0][path][\0][query]
    //
    // 短请求（method 7B + path 20B + 无 query = 28 字节）
    // 落在 std::string 的 SSO 缓冲区里（libstdc++ 是 15 字节... 不够）。
    //
    // ⚠️ 所以用「一个独立的 SSO 缓冲」不现实 —— 路径动辄几十字节。
    //
    // 真正省下来的地方是**次数**：
    //   3 次分配 -> 1 次分配（一次 reserve 到位 + 一次 append）。
    // 对于高 QPS 服务，这是每请求 2 次 malloc 的差别。
    //
    // 布局：method\0path\0query
    //   method 偏移 0
    //   path   偏移 method_len + 1
    //   query  偏移 method_len + 1 + path_len + 1
    void snapshot() {
        if (snapshotted_) return;
        snapshotted_ = true;

        // getMethod() 会 **就地小写化** key 缓冲区，
        // 所以先取原始大小写版本，再自己转大写。
        std::string_view method = r_->getCaseSensitiveMethod();
        std::string_view path = r_->getUrl();
        std::string_view query = r_->getQuery();

        // 一次分配到位（+2 是两个 '\0'）
        snap_buf_.clear();
        snap_buf_.reserve(method.size() + path.size() + query.size() + 2);

        snap_buf_.append(method);
        for (auto& c : snap_buf_) {
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }
        snap_buf_.push_back('\0');

        snap_buf_.append(path);
        snap_buf_.push_back('\0');

        snap_buf_.append(query);

        // 记录各段偏移
        snap_method_off_ = 0;
        snap_path_off_ = method.size() + 1;
        snap_query_off_ = snap_path_off_ + path.size() + 1;
    }

    // ---- 快照各段的读取 ----
    //
    // 布局：[method]\0[path]\0[query]
    //   method 到第一个 '\0'
    //   path   到第二个 '\0'
    //   query  到结尾
    [[nodiscard]] std::string_view snap_method() const noexcept {
        return std::string_view(snap_buf_).substr(
            snap_method_off_, snap_path_off_ - snap_method_off_ - 1);
    }

    [[nodiscard]] std::string_view snap_path() const noexcept {
        return std::string_view(snap_buf_).substr(
            snap_path_off_, snap_query_off_ - snap_path_off_ - 1);
    }

    [[nodiscard]] std::string_view snap_query() const noexcept {
        return std::string_view(snap_buf_).substr(snap_query_off_);
    }

    // ---- 路由参数：/user/:id  ->  req.param("id") ----
    //
    // 注意：带约束的路由（"/users/:id<int>"）没有注册到 uWS，
    // 所以 uWS 的 getParameter() 取不到值。
    // 这类路由的参数由 mws 自己的路由器提取后放进 params_，
    // 这里优先从 params_ 里找。
    [[nodiscard]] std::string_view param(std::string_view name) const {
        if (!params_.empty()) {
            for (auto& [k, v] : params_) {
                if (k == name) return v;
            }
            return {};
        }
        return r_->getParameter(name);
    }

    [[nodiscard]] std::string_view param_at(size_t index) const {
        if (!params_.empty()) {
            if (index < params_.size()) return params_[index].second;
            return {};
        }
        return r_->getParameter(static_cast<unsigned short>(index));
    }

    // 注入由 mws 路由器提取的参数（内部使用）
    void set_params(std::vector<std::pair<std::string, std::string>> p) {
        params_ = std::move(p);
    }

    // ---- 带类型的路由参数 ----
    //
    // 如果路由声明了约束（"/users/:id<int>"），这些方法保证返回有效值。
    // 约束不满足时请求根本不会进入 handler，所以这里不会有解析失败的情况。
    //
    // 每个类型都有两个重载，语义完全一致：
    //
    //   req.param_int("id");        // std::optional<int>（可能为空）
    //   req.param_int("id", 0);     // int（失败用默认值）
    //
    //   req.param_ll / param_uint / param_double / param_bool 同理。
    //
    // （以前只有 int 有带默认值的重载，其它类型要写
    //   req.param_double("x").value_or(1.0)
    // 才行 —— 和 int 不对齐，写起来很别扭。）
    [[nodiscard]] std::optional<int> param_int(std::string_view name) const {
        return detail::num::parse_int<int>(param(name));
    }

    [[nodiscard]] int param_int(std::string_view name, int fallback) const {
        auto v = param_int(name);
        return v ? *v : fallback;
    }

    [[nodiscard]] std::optional<long long> param_ll(std::string_view name) const {
        return detail::num::parse_int<long long>(param(name));
    }

    [[nodiscard]] long long param_ll(std::string_view name, long long fallback) const {
        auto v = param_ll(name);
        return v ? *v : fallback;
    }

    [[nodiscard]] std::optional<unsigned> param_uint(std::string_view name) const {
        return detail::num::parse_int<unsigned>(param(name));
    }

    [[nodiscard]] unsigned param_uint(std::string_view name, unsigned fallback) const {
        auto v = param_uint(name);
        return v ? *v : fallback;
    }

    [[nodiscard]] std::optional<double> param_double(std::string_view name) const {
        return detail::num::parse_double(param(name));
    }

    [[nodiscard]] double param_double(std::string_view name, double fallback) const {
        auto v = param_double(name);
        return v ? *v : fallback;
    }

    // 布尔参数。
    //
    // 接受 "true"/"false"/"1"/"0"/"yes"/"no"/"on"/"off"（大小写不敏感）。
    [[nodiscard]] std::optional<bool> param_bool(std::string_view name) const {
        return detail::parse_bool(param(name));
    }

    [[nodiscard]] bool param_bool(std::string_view name, bool fallback) const {
        auto v = param_bool(name);
        return v ? *v : fallback;
    }

    // ---- Query 参数：?page=2  ->  req.query("page") ----
    //
    // **注意**：uWS 的 getQuery() 返回的是**已解码**的值！
    //   ?name=%E4%B8%AD%E6%96%87  ->  req.query("name") == "中文"
    //   ?msg=hello+world          ->  req.query("msg") == "hello world"（+ 转空格）
    //
    // uWS 是**就地解码**（原地修改 query 缓冲区），所以同一个 key
    // 重复取值也安全（第二次是幂等的，除了含 '+' 的值会变成空格）。
    //
    // 需要原始未解码的值用 req.raw_query() 自己解析。
    [[nodiscard]] std::string_view query(std::string_view key) const {
        return r_->getQuery(key);
    }

    // 原始 query string（不含 '?'，未解码）
    //
    // 注意：uWS 的 getQuery(key) 会**就地解码**（原地修改 query 缓冲区），
    // 所以 snapshot() 必须赶在任何人调用 getQuery(key) **之前**做，
    // 否则快照到的是已经被解码过的值。
    [[nodiscard]] std::string_view raw_query() const {
        if (snapshotted_) return snap_query();
        return r_->getQuery();
    }

    // 解析**全部** query 参数（已解码）
    //
    //   ?a=1&b=hello%20world  ->  {{"a","1"},{"b","hello world"}}
    //
    // 为什么需要这个：
    //   req.query(key) 走 uWS 的就地解码，行为是对的，
    //   但拿不到「全部参数」的集合（uWS 没有这个 API）。
    //   这个方法自己解析，返回稳定的结果（顺序按出现顺序）。
    std::vector<std::pair<std::string, std::string>> query_params() const {
        // uWS 的 getQuery() 可能已经就地改过缓冲区（把 %XX 解成了原字节），
        // 所以这里对同一份数据再解一次是幂等的（除了 '+'）。
        // 为了拿到「原样」的 '+'，我们优先用未解码的副本 —— 但 uWS 已经改了。
        // 折中：这里只做 %XX 解码，'+' 保持字面（query 里 '+' 本来就该编码成 %2B）。
        return url::parse_query(r_->getQuery(), /*plus_as_space=*/false);
    }

    // ---- 带类型的 query 参数 ----
    //
    // 和 param_int() 等同一套语义 —— 严格解析，「12abc」会失败而不是变成 12。
    //
    //   req.query_int("page");          // std::optional<int>
    //   req.query_int("page", 1);       // int（失败用默认值）
    //   req.query_double("rate");
    //   req.query_bool("debug");
    //
    // 每个类型都有 optional 版和「带默认值」版两个重载。
    [[nodiscard]] std::optional<int> query_int(std::string_view key) const {
        return detail::num::parse_int<int>(query(key));
    }

    [[nodiscard]] int query_int(std::string_view key, int fallback) const {
        auto v = query_int(key);
        return v ? *v : fallback;
    }

    [[nodiscard]] std::optional<long long> query_ll(std::string_view key) const {
        return detail::num::parse_int<long long>(query(key));
    }

    [[nodiscard]] long long query_ll(std::string_view key, long long fallback) const {
        auto v = query_ll(key);
        return v ? *v : fallback;
    }

    [[nodiscard]] std::optional<unsigned> query_uint(std::string_view key) const {
        return detail::num::parse_int<unsigned>(query(key));
    }

    [[nodiscard]] unsigned query_uint(std::string_view key, unsigned fallback) const {
        auto v = query_uint(key);
        return v ? *v : fallback;
    }

    [[nodiscard]] std::optional<double> query_double(std::string_view key) const {
        return detail::num::parse_double(query(key));
    }

    [[nodiscard]] double query_double(std::string_view key, double fallback) const {
        auto v = query_double(key);
        return v ? *v : fallback;
    }

    [[nodiscard]] std::optional<bool> query_bool(std::string_view key) const {
        return detail::parse_bool(query(key));
    }

    [[nodiscard]] bool query_bool(std::string_view key, bool fallback) const {
        auto v = query_bool(key);
        return v ? *v : fallback;
    }

    // ---- Header ----
    //
    // **key 大小写不敏感** —— HTTP 头本来就不区分大小写，
    // 所以 req.header("X-Request-Id") 和 req.header("x-request-id")
    // 都能取到，省得每次都自己记得写小写。
    //
    // 实现：uWS 的 getHeader 只认小写，这里先归一化再查。
    // 归一化用栈缓冲 —— 头名都很短，不值得为此堆分配。
    [[nodiscard]] std::string_view header(std::string_view name) const {
        char buf[128];
        if (name.size() < sizeof(buf)) {
            return r_->getHeader(detail::to_lower_into(name, buf));
        }
        return r_->getHeader(detail::to_lower(name));
    }

    // 读取请求头（header(name) 的转发）
    //
    // 和 Res::get_header() 命名对称 —— 读头统一用 get_header()。
    [[nodiscard]] std::string_view get_header(std::string_view name) const {
        return header(name);
    }

    [[nodiscard]] bool has_header(std::string_view name) const {
        return !header(name).empty();
    }

    // ---- 带类型的 header ----
    //
    //   req.header_int("content-length");
    //   req.header_double("x-weight");
    //   req.header_bool("x-debug");
    //
    // 注意：Content-Length 这类头本身已经是数字字符串，
    // 但 uWS 也提供了 res 侧的 Content-Length —— 用这个更方便。
    //
    // 每个类型都有 optional 版和「带默认值」版两个重载
    // （和 param_* / query_* 保持一致）。
    [[nodiscard]] std::optional<int> header_int(std::string_view name) const {
        return detail::num::parse_int<int>(header(name));
    }

    [[nodiscard]] int header_int(std::string_view name, int fallback) const {
        auto v = header_int(name);
        return v ? *v : fallback;
    }

    [[nodiscard]] std::optional<long long> header_ll(std::string_view name) const {
        return detail::num::parse_int<long long>(header(name));
    }

    [[nodiscard]] long long header_ll(std::string_view name, long long fallback) const {
        auto v = header_ll(name);
        return v ? *v : fallback;
    }

    [[nodiscard]] std::optional<unsigned> header_uint(std::string_view name) const {
        return detail::num::parse_int<unsigned>(header(name));
    }

    [[nodiscard]] unsigned header_uint(std::string_view name, unsigned fallback) const {
        auto v = header_uint(name);
        return v ? *v : fallback;
    }

    [[nodiscard]] std::optional<double> header_double(std::string_view name) const {
        return detail::num::parse_double(header(name));
    }

    [[nodiscard]] double header_double(std::string_view name, double fallback) const {
        auto v = header_double(name);
        return v ? *v : fallback;
    }

    [[nodiscard]] std::optional<bool> header_bool(std::string_view name) const {
        return detail::parse_bool(header(name));
    }

    [[nodiscard]] bool header_bool(std::string_view name, bool fallback) const {
        auto v = header_bool(name);
        return v ? *v : fallback;
    }

    // ---- 路径 / 方法 ----
    //
    // 优先读快照（snapshot() 之后有效），
    // 没快照时（比如流式接口提前访问）退回 uWS 的实时视图。
    [[nodiscard]] std::string_view path() const noexcept {
        if (snapshotted_) return snap_path();
        return r_->getUrl();
    }

    // 已解码的路径（%XX 解码，'+' 保持字面加号）
    //
    //   /user/%E4%B8%AD%E6%96%87  ->  req.path_decoded() == "/user/中文"
    //
    // 返回值指向内部缓存（decoded_path_），**在下一次调用前一直有效**。
    //
    // ⚠️ 但它不是线程安全的：多个线程同时调 path_decoded() 会互相覆盖缓存。
    //    正常用法（一个请求一个线程）没问题。
    [[nodiscard]] std::string_view path_decoded() const {
        decoded_path_ = url::decode(r_->getUrl(), false);
        return decoded_path_;
    }
    // HTTP 方法（大写，如 "GET" / "POST" / "HEAD"）
    //
    // 注意：uWS 内部的 getMethod() 返回小写，这里统一转成大写，
    //        免得用户每次都要自己 to_upper。
    [[nodiscard]] std::string_view method() const noexcept {
        if (snapshotted_) return snap_method();
        method_buf_ = r_->getMethod();
        for (auto& c : method_buf_) {
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }
        return method_buf_;
    }

    [[nodiscard]] std::string_view content_type() const noexcept {
        return r_->getHeader("content-type");
    }

    // =========================================================================
    // 流式请求体（Streaming Body）
    //
    //   srv.post("/ingest", [](const mws::Req& req, mws::Res& res) {
    //       req.body_stream([](std::string_view chunk, bool last) {
    //           fwrite(chunk.data(), 1, chunk.size(), fp);
    //           return true;      // 返回 false 可以提前中止
    //       });
    //   });
    //
    // 为什么需要：
    //   传统 handler 签名是 (req, res, body)，body **整体缓冲**到内存。
    //   1GB 上传 = 1GB 内存，每个并发请求都这样 —— 生产不可接受。
    //
    // 语义：
    //   * 回调收到 (chunk, is_last)，is_last=true 表示这是最后一块
    //   * 返回 false 表示「中止」，框架会停止接收并断开连接
    //   * Content-Type 无所谓，拿到的是原始字节
    //
    // 注意：这个接口和传统 body 签名**互斥** ——
    //       用 body_stream 就不要再用 (req, res, body) 签名。
    // =========================================================================
    void body_stream(multipart::BodyStream::ChunkHandler handler) const {
        if (!body_stream_) {
            body_stream_ = std::make_shared<multipart::BodyStream>();
        }
        body_stream_->on_data(std::move(handler));
    }

    // 访问底层流对象（一般用 body_stream() 就够了）
    multipart::BodyStream& body_stream_obj() const {
        if (!body_stream_) body_stream_ = std::make_shared<multipart::BodyStream>();
        return *body_stream_;
    }

    // 内部：拿到流式对象（可能为空）
    std::shared_ptr<multipart::BodyStream> body_stream_ptr() const {
        return body_stream_;
    }

    // 内部：拿到 multipart 解析器（可能为空）
    std::shared_ptr<multipart::MultipartParser> mp_parser_ptr() const {
        return mp_parser_;
    }

    // =========================================================================
    // 流式收尾回调
    //
    // body 全部收完后调用一次。此时可以安全地发响应。
    //
    //   srv.stream_post("/upload", [](const mws::Req& req, mws::Res& res) {
    //       req.body_stream([](std::string_view chunk, bool last) {
    //           fwrite(chunk.data(), 1, chunk.size(), fp);
    //           return true;
    //       });
    //       req.on_stream_end([](const mws::Req& req, mws::Res& res) {
    //           res.text("uploaded");
    //       });
    //   });
    //
    // 不挂也行 —— 框架会自动回一个空的 200。
    // =========================================================================
    void on_stream_end(MoveOnlyFn<void(const Req&, Res&)> cb) const {
        stream_end_cb_ = std::move(cb);
    }

    // 内部：取出（并清空）收尾回调
    [[nodiscard]] MoveOnlyFn<void(const Req&, Res&)> take_stream_end() const {
        auto cb = std::move(stream_end_cb_);
        stream_end_cb_ = nullptr;
        return cb;
    }

    // 内部：设置完整 body（流式路由退化成 buffered 模式时用）
    void set_body(std::string b) const { body_ = std::move(b); }

    // 内部：读取完整 body
    const std::string& body() const { return body_; }

    // =========================================================================
    // 服务端 multipart/form-data 解析
    //
    //   srv.post("/upload", [](const mws::Req& req, mws::Res& res) {
    //       req.multipart([](mws::multipart::MultipartPart& part) {
    //           if (part.is_file()) {
    //               part.stream_to_file("uploads/" + part.filename());
    //           } else {
    //               std::cout << part.name() << "=" << part.content() << "\n";
    //           }
    //           return true;      // 返回 false 中止解析
    //       });
    //   });
    //
    // 两种回调：
    //   * on_part  —— 每个部件**开始**时调用（只有头部信息）
    //   * on_field —— 部件**内容收齐**后调用（可拿到 content()）
    //
    // 流式落盘：
    //   在 on_part 里调 part.stream_to_file(path)，
    //   文件内容会边收边写，内存占用恒定。
    //
    // 返回 false 中止解析。
    // =========================================================================
    void multipart(multipart::MultipartParser::PartCallback on_part,
                   multipart::MultipartParser::PartCallback on_field = {}) const {
        // 需要 multipart/form-data（精确比较 media type，
        // 避免 "multipart/form-datax" 这种畸形值被误判）
        std::string_view ct = content_type();
        if (!detail::iequals(detail::content_type_media(ct),
                             "multipart/form-data")) {
            // 不是 multipart —— 什么都不做（body 依然会被正常缓冲）
            return;
        }
        auto boundary = detail::content_type_boundary(ct);
        if (boundary.empty()) return;

        if (!mp_parser_) {
            mp_parser_ = std::make_shared<multipart::MultipartParser>(boundary);

            // 重要：回调是在 body 收完之后才触发的（可能晚于 handler 返回），
            // 所以**不能捕获 handler 的栈变量**。
            //
            // 这里捕获的是 shared_ptr（堆上的共享状态），
            // 它和 Req 的拷贝无关 —— 生命周期跟随 mp_parser_。
            //
            // 代价：用户回调里捕获的局部变量仍然可能失效 ——
            //       所以文档里必须写清楚这个约定。
            auto parts = std::make_shared<
                std::vector<std::unique_ptr<multipart::MultipartPart>>>();

            // on_part：部件开始时（只有头部）
            mp_parser_->on_part([parts, on_part](multipart::MultipartPart& p) {
                // 部件对象要活到 on_field 之后 —— 存起来
                parts->push_back(std::make_unique<multipart::MultipartPart>(p));
                if (on_part) return on_part(p);
                return true;
            });
            // on_field：部件内容收齐时
            mp_parser_->on_field([parts, on_field](multipart::MultipartPart& p) {
                // 同步到 Req 里的部件列表（供 multipart_field() 等查询）
                if (!parts->empty()) {
                    // 找到刚加的那个（最后一个）并更新它的内容
                    auto& last = parts->back();
                    last->set_content(p.content());
                }
                if (on_field) return on_field(p);
                return true;
            });
            mp_parts_ref_ = parts;
        }
    }

    // 解析出的部件（on_field 回调里收集的）
    const std::vector<std::unique_ptr<multipart::MultipartPart>>&
    multipart_parts() const {
        static const std::vector<std::unique_ptr<multipart::MultipartPart>> empty;
        return mp_parts_ref_ ? *mp_parts_ref_ : empty;
    }

    // 取一个字段的值（按 name）
    [[nodiscard]] std::string multipart_field(std::string_view name) const {
        for (auto& p : multipart_parts()) {
            if (p->name() == name && !p->is_file()) return p->content();
        }
        return {};
    }

    // 取一个文件部件（按 name）
    multipart::MultipartPart* multipart_file(std::string_view name) const {
        for (auto& p : multipart_parts()) {
            if (p->name() == name && p->is_file()) return p.get();
        }
        return nullptr;
    }


    // ---- Cookie ----
    //
    //   req.cookie("session")  ->  "abc123"
    //   req.has_cookie("uid")  ->  true
    //
    // 解析规则：
    //   * Cookie 头格式：  name1=v1; name2=v2
    //   * 名称和值两边会去掉空白
    //   * 值不做 URL 解码（需要的话自己用 decode_uri_component）
    //   * 找不到返回空 string_view（用 has_cookie 区分「空值」和「不存在」）
    [[nodiscard]] std::string_view cookie(std::string_view name) const {
        std::string_view header = r_->getHeader("cookie");
        if (header.empty()) return {};

        // ⚠️ 解析规则见 detail::find_cookie() —— cookie() 和 has_cookie()
        //    必须用**同一套**规则（否则两个方法的答案会不一致）。
        std::string_view val;
        if (!detail::find_cookie(header, name, val)) return {};
        return val;
    }

    [[nodiscard]] bool has_cookie(std::string_view name) const {
        std::string_view header = r_->getHeader("cookie");
        if (header.empty()) return false;

        std::string_view val;
        return detail::find_cookie(header, name, val);
    }

    // =========================================================================
    // 请求作用域数据（AOP 的核心：切面之间传递解析结果）
    //
    //   srv.use([](const mws::Req& req, mws::Res& res, const mws::Next& next) {
    //       auto user = mws::auth::parse(req);      // 解析
    //       req.set("user", user);                   // 挂上
    //       next();
    //   });
    //
    //   srv.get("/api/me", [](const mws::Req& req, mws::Res& res) {
    //       auto& user = req.get<AuthUser>("user");  // 取用
    //   });
    // =========================================================================

    // 挂载一个值（类型擦除存储）
    //
    // 注意：slots_ 是 mutable —— 中间件/切面拿到的是 const Req&，
    // 但它们需要往请求上注入数据（这正是 AOP 的核心用途）。
    template <typename T>
    void set(std::string_view key, T value) const {
        if (auto* slot = find_slot(key)) {
            slot->value = std::make_shared<Holder<T>>(std::move(value));
            return;
        }
        slots_.emplace_back(std::string(key), std::make_shared<Holder<T>>(std::move(value)));
    }

    // 取一个值；类型不匹配或不存在时返回 nullptr
    template <typename T>
    [[nodiscard]] T* get(std::string_view key) {
        auto* slot = find_slot(key);
        if (!slot) return nullptr;
        auto* h = dynamic_cast<Holder<T>*>(slot->value.get());
        return h ? &h->value : nullptr;
    }

    template <typename T>
    [[nodiscard]] const T* get(std::string_view key) const {
        auto* slot = find_slot(key);
        if (!slot) return nullptr;
        auto* h = dynamic_cast<const Holder<T>*>(slot->value.get());
        return h ? &h->value : nullptr;
    }

    // 取值，不存在则用默认值
    template <typename T>
    [[nodiscard]] T get_or(std::string_view key, T fallback = T{}) const {
        if (const T* p = get<T>(key)) return *p;
        return fallback;
    }

    [[nodiscard]] bool has(std::string_view key) const {
        return find_slot(key) != nullptr;
    }

    // 移除
    [[nodiscard]] bool remove(std::string_view key) const {
        auto it = std::find_if(slots_.begin(), slots_.end(),
                               [&](const auto& s) { return s.key == key; });
        if (it == slots_.end()) return false;
        slots_.erase(it);
        return true;
    }

    uWS::HttpRequest* raw() const { return r_; }

private:
    struct HolderBase {
        virtual ~HolderBase() = default;
    };
    template <typename T>
    struct Holder : HolderBase {
        explicit Holder(T v) : value(std::move(v)) {}
        T value;
    };

    struct Slot {
        std::string key;
        std::shared_ptr<HolderBase> value;
    };

    Slot* find_slot(std::string_view key) const {
        for (auto& s : slots_) {
            if (s.key == key) return &s;
        }
        return nullptr;
    }

    uWS::HttpRequest* r_;
    // mutable：让 const Req& 也能注入请求作用域数据
    mutable std::vector<Slot> slots_;
    // 解码结果的暂存缓冲（让返回的 string_view 至少活到下一次调用）
    //
    // 注意：这里**没有** decoded_query_ —— query 的解码由 uWS 自己完成
    //（getQuery() 就地解码），不需要我们自己缓存。
    // （以前有个 decoded_query_ 成员，声明了但从来没人用 —— 死代码。）
    mutable std::string decoded_path_;
    mutable std::string method_buf_;

    // ---- 快照（见 snapshot() 的注释）----
    bool snapshotted_ = false;
    // 快照缓冲：[method]\0[path]\0[query]
    //
    // 三个字段共用一个 string —— 比三个独立的 string 少 2 次堆分配。
    std::string snap_buf_;
    size_t snap_method_off_ = 0;
    size_t snap_path_off_ = 0;
    size_t snap_query_off_ = 0;

    // ---- 路由参数（带约束的路由由 mws 路由器注入）----
    std::vector<std::pair<std::string, std::string>> params_;

    // ---- 流式请求体 / multipart ----
    //
    // shared_ptr：这些对象要活过 handler 返回（uWS 的 onData 回调
    // 可能在 handler 之后才被调用），所以用共享所有权。
    //
    // mutable：handler 拿到的是 const Req&，但流式回调要能挂上去。
    mutable std::shared_ptr<multipart::BodyStream> body_stream_;
    mutable std::shared_ptr<multipart::MultipartParser> mp_parser_;
    // 解析出的部件列表（shared_ptr：要在 handler 返回后仍然有效）
    mutable std::shared_ptr<
        std::vector<std::unique_ptr<multipart::MultipartPart>>> mp_parts_ref_;
    // 流式收尾回调
    //
    // 用 MoveOnlyFn 而不是 std::function：
    //   std::function 的捕获 lambda 超过 16 字节 SBO 就**必然堆分配**，
    //   而这个回调挂在**每个请求**上 —— 高 QPS 下就是持续的 malloc 压力。
    //   MoveOnlyFn 内联 48 字节，绝大多数情况零堆分配。
    mutable MoveOnlyFn<void(const Req&, Res&)> stream_end_cb_;
    // 完整 body（buffered 模式）
    mutable std::string body_;
};

// ===========================================================================
// SSE 帧组装 —— 全局共享
//
// SSE 的 wire format（RFC 9110 §9.8 / EventSource）：
//
//   event: message
//   id: 42
//   retry: 3000
//   data: hello
//   data: world
//   <空行>            <- 一个空行表示「这一条事件结束」
//
//   : this is comment  <- 以冒号开头的是注释（心跳常用）
//
// data 里的换行会拆成多个 `data:` 行（规范要求），
// 接收端拼回来时要把换行加回去。
//
// 两处都要用（SseSession 直接写 socket、SseHub 的订阅回调），
// 所以放成自由函数，避免两份实现漂移。
// ===========================================================================
namespace sse {

inline std::string format_event(std::string_view event, std::string_view id,
                                std::string_view data,
                                std::string_view extra = {}) {
    std::string buf;
    buf.reserve(data.size() + event.size() + id.size() + extra.size() + 24);
    if (!event.empty()) {
        buf += "event: ";
        buf.append(event);
        buf += '\n';
    }
    if (!id.empty()) {
        buf += "id: ";
        buf.append(id);
        buf += '\n';
    }
    if (!extra.empty()) {
        buf.append(extra);
        if (buf.back() != '\n') buf += '\n';
    }
    // 多行 data 需要每行前缀 "data: "
    size_t start = 0;
    while (start <= data.size()) {
        size_t nl = data.find('\n', start);
        size_t len = (nl == std::string_view::npos ? data.size() : nl) - start;
        buf += "data: ";
        buf.append(data.substr(start, len));
        buf += '\n';
        if (nl == std::string_view::npos) break;
        start = nl + 1;
    }
    buf += '\n';  // 空行 = 事件结束
    return buf;
}

}  // namespace sse

// ===========================================================================
// SseProbeEntry —— SSE 存活探测的登记条目
//
// uWS 不会通知「客户端断开」（详见 Server::probe_sse_sessions 的说明），
// 所以 SSE 必须自己定期问 uSockets「这个 socket 关了吗」。
//
// 为什么用 shared_ptr 而不是把字段直接塞进 SseSession？
//
//   Server 持有的是 **weak_ptr** —— 会话随时可能被业务线程销毁，
//   裸指针会悬垂。weak_ptr 在会话死掉后自动 expired()，
//   探测时能安全地跳过。
//
//   而 SseSession 内部持有 **shared_ptr** —— 保证 entry 的生命周期
//   不短于会话，且探测回调执行期间 entry 一定还活着。
// ===========================================================================
struct SseProbeEntry {
    // 「客户端还在吗」—— 返回 false 表示已经断开。
    //
    // ⚠️ 只在**事件循环线程**上被调用（Server::probe_sse_sessions）。
    std::function<bool()> probe;

    // 「客户端断了」的处置动作（跑在事件循环线程上）。
    //
    // 负责：置位 socket 指针、执行用户的 on_abort 回调、
    // 让 SseHub 摘掉订阅者。
    std::function<void()> on_disconnect;

    // 「已经判定为断开」的标志 —— 保证 on_disconnect 只跑一次。
    std::atomic<bool> aborted{false};
};

// ===========================================================================
// SseSession —— Server-Sent Events 会话
//
// SSE 协议（text/event-stream）：
//
//   event: message
//   id: 42
//   retry: 3000
//   data: hello
//   data: world
//   <空行>            <- 一个空行表示「这一条事件结束」
//
//   : this is comment  <- 以冒号开头的是注释（心跳常用）
//
// 用法：
//
//   srv.get("/events", [](const Req&, Res& res) {
//       auto sse = res.sse();
//       sse->send("hello");
//       sse->comment("keep-alive");
//
//       std::thread([sse]() mutable {
//           for (int i = 0; i < 10 && !sse->closed(); ++i) {
//               std::this_thread::sleep_for(std::chrono::seconds(1));
//               sse->send("tick " + std::to_string(i));
//           }
//           sse->done();
//       }).detach();
//   });
//
// 线程安全：
//   send() / comment() 内部有锁，可以从多个线程调用。
//   closed() 用来判断客户端是否已经断开（应该停止推送）。
// ===========================================================================
class SseSession {
public:
    using DataSink = uWS::HttpResponse<false>;

    // extra_headers：用户通过 res.header(...) 设置的自定义响应头
    //
    // 为什么需要这个参数？
    //
    // SSE 的响应头是 SseSession **直接写到 socket** 的
    // （不走 Res 的 headers_ 列表）——
    // 因为 SSE 要在 handler 返回后还能继续写，
    // 头必须现在就发出去。
    //
    // 但这带来一个副作用：如果用户在 res.sse() 之前调了
    // res.header("x-trace-id", "...")，那个头会被**丢掉**
    // （因为 Res 的 headers_ 还没被写出去，Res 就已经标记成 sent_ 了）。
    //
    // 所以 res.sse() 会把当前 headers_ 传进来，由 SseSession 一并写出。
    //
    // 参数是 (key, value) 的列表，按写入顺序发出。
    using ExtraHeader = std::pair<std::string, std::string>;

    // 用户是否设过某个头（大小写不敏感）
    static bool has_header(const std::vector<ExtraHeader>* hs,
                            std::string_view name) {
        if (!hs) return false;
        for (const auto& [k, v] : *hs) {
            (void)v;
            if (detail::iequals(k, name)) return true;
        }
        return false;
    }

    // ---- 共享的 IO 状态 ----
    //
    // socket 指针 + 保护它的锁，放在**独立的 shared_ptr** 里。
    //
    // 为什么不能直接用成员变量？
    //   因为「客户端断开」回调（uWS 的 onAborted）必须能把 socket 指针
    //   置空，而这个回调：
    //     * 跑在事件循环线程
    //     * 可能活得比 SseSession 本身还久（session 析构了，回调还在
    //       AbortState 里等着）
    //
    //   如果 socket 指针是 session 的普通成员，回调就够不着它 ——
    //   只能靠一个标志位来「间接」阻止写入，
    //   而标志位和「真正在写」之间有 TOCTOU 窗口：
    //
    //       广播线程: 检查标志(false) -> 写 socket
    //       断开线程:                 置标志(true) -> 释放 socket
    //                                ^^^^^^^^^^^^^^
    //                                广播线程正在写的时候 socket 被释放了
    //
    //   把指针和锁放进共享状态之后，断开回调可以直接
    //   「拿锁 -> 置空指针」，和写路径完全互斥：
    //       写路径:    拿锁 -> 判空 -> 写 -> 解锁
    //       断开回调: 拿锁 -> 置空 -> 解锁
    //
    //   两者严格串行，绝不会出现「写已释放内存」。
    struct IoState {
        std::mutex mtx;
        DataSink* res = nullptr;
        // 「socket 已经死了」标志。
        //
        // ⚠️ 这个标志存在的唯一原因：
        //    断开回调跑在**事件循环线程**上，
        //    而它原来要去抢 io_->mtx —— 那把锁可能被**广播线程**持有，
        //    而广播线程正卡在一次**阻塞式 socket 写**里
        //    （客户端不读 -> 发送缓冲区满 -> send() 阻塞）。
        //
        //    结果：事件循环线程被断开回调卡住 -> 事件循环停摆 ->
        //    客户端的断开永远处理不完 -> 整个服务卡死。
        //
        //    所以断开回调改成：
        //      1. 先用**原子量**置位（永远不阻塞）
        //      2. 再用 try_lock 尝试把指针置空（拿不到就算了 ——
        //         写方在写之前一定会看到 dead 标志）
        //
        // 写方（write / done）必须先看这个标志：
        //   看到 dead 就直接返回，绝不往已死的 socket 写。
        std::atomic<bool> dead{false};

        // ---- 以下是为了让「延迟写任务」不依赖 SseSession 而存在的 ----
        //
        // ⚠️ **为什么需要它们**：
        //
        //   defer 排队的写任务是在**下一轮事件循环**才执行的。
        //   而这期间 SseSession 可能已经被销毁了
        //   （业务线程 close() 了订阅 / Hub 摘掉了订阅者）。
        //
        //   老写法：
        //       defer_hook_([this, io, buf]() { if (!io) return; write_now(buf); });
        //   **完全无效** ——
        //       任务里持有的是 io_ 的**副本**（shared_ptr），
        //       session 析构后 io 依然非空（IoState 被副本续命了），
        //       于是 write_now() 在**已析构的 session** 上执行
        //       -> 访问已释放的 this->mtx_ -> **段错误**。
        //
        //   新写法：
        //       把写路径需要的所有状态搬进 IoState（共享的），
        //       延迟任务只捕获 io_ 的 shared_ptr 副本，
        //       **完全不碰 this** -> session 死了也不怕。✓
        //
        // 「写路径需要的所有状态」：
        //   * res          —— socket 指针（已有）
        //   * dead         —— 已死标志（已有）
        //   * shared_lock  —— 与 Res 其他写路径串行化用的锁
        //   * abort_flag   —— 客户端断开标志
        //   * closed       —— 「客户端已断开」标志
        //   * write_mtx    —— session 级的写串行化锁
        //
        // ⚠️ **锁顺序（全局唯一，必须一致）**：
        //
        //     write_mtx  ->  shared_lock  ->  io->mtx
        //
        //   1. write_mtx   —— 同一 session 的写不能并发
        //   2. shared_lock —— 和 Res 的其他写路径串行化
        //   3. io->mtx     —— 保护 socket 指针（res）
        //
        //   Res 那边只碰 shared_lock（不碰 write_mtx / io->mtx），
        //   所以不存在环路。✓
        std::shared_ptr<std::recursive_mutex> shared_lock;
        std::shared_ptr<std::atomic<bool>> abort_flag;
        std::atomic<bool> closed{false};
        // session 级的写串行化锁。
        //
        // ⚠️ 原来这是 SseSession 的成员 `mtx_`，
        //    延迟任务无法安全访问（this 可能已析构）-> 搬到这里。
        std::mutex write_mtx;
    };

    SseSession(DataSink* res, std::chrono::milliseconds retry_default,
               const std::vector<ExtraHeader>* extra_headers = nullptr,
               std::shared_ptr<std::recursive_mutex> shared_lock = nullptr,
               std::function<void(std::function<void()>)> defer_hook = nullptr,
               std::function<void(std::function<void()>)> defer_critical_hook = nullptr)
        :         io_(std::make_shared<IoState>()),
          retry_default_(retry_default),
          // ⚠️ 初始化列表的顺序必须和**成员声明顺序**一致 ——
          //    否则编译器会报 -Wreorder（而且这种警告往往是真 bug 的信号：
          //    成员 A 的初始化表达式用到了尚未初始化的成员 B）。
          //
          //    声明顺序（见下方 private 段）：
          //      io_ -> retry_default_ -> defer_hook_ -> defer_critical_hook_
          //      -> shared_lock_ -> done_ -> abort_flag_ -> probe_entry_
          defer_hook_(std::move(defer_hook)),
          defer_critical_hook_(std::move(defer_critical_hook)),
          shared_lock_(std::move(shared_lock)) {
        io_->res = res;
        // 把写路径需要的状态同步到共享的 IoState ——
        // 这样「延迟写任务」可以只捕获 io_，完全不依赖 this。
        // （详见 IoState 里那段注释）
        io_->shared_lock = shared_lock_;
        if (!res) return;
        // SSE 专用响应头
        //   Content-Type: text/event-stream   —— 事件流类型
        //   Cache-Control: no-cache           —— 不要缓存
        //   Connection: keep-alive           —— 保持连接
        //   X-Accel-Buffering: no             —— 让 nginx 不缓冲（重要！）
        //
        // uWS 的 writeHeader 是**追加**语义 —— 同一个头名写两次
        // 就会发出两个 Content-Type（无效的 HTTP）。
        //
        // 所以：用户设过的头名，**不写默认值**，只写用户的。
        // 这样用户既能覆盖默认值，又不会出现重复头。
        res->writeStatus("200 OK");
        if (!has_header(extra_headers, "Content-Type")) {
            res->writeHeader("Content-Type", mime::EVENT_STREAM);
        }
        if (!has_header(extra_headers, "Cache-Control")) {
            res->writeHeader("Cache-Control", "no-cache, no-transform");
        }
        if (!has_header(extra_headers, "Connection")) {
            res->writeHeader("Connection", "keep-alive");
        }
        if (!has_header(extra_headers, "X-Accel-Buffering")) {
            res->writeHeader("X-Accel-Buffering", "no");
        }
        // 用户自定义的头
        if (extra_headers) {
            for (const auto& [k, v] : *extra_headers) {
                res->writeHeader(k, v);
            }
        }
        // 告诉 uWS 用 chunked 传输（长度未知）
        res->beginWrite();
    }
    SseSession(const SseSession&) = delete;
    SseSession& operator=(const SseSession&) = delete;

    ~SseSession() { done(); }

    // ---- 发送一条已经组装好的 SSE 帧 ----
    //
    // 帧格式：多行文本，每行以 \n 结尾，最后一个空行表示事件结束。
    // 格式完全符合 SSE 规范，可以直接丢给 write()。
    //
    // 高级用法（比如 SSE Hub 需要精确控制 id / retry 字段）用这个。
    void send_raw_frame(std::string_view frame) {
        write(frame);
    }

    // ---- 发送一条事件 ----
    //
    // data 里的换行会被拆成多个 data: 行（符合 SSE 规范）。
    void send(std::string_view data) {
        write(sse::format_event("", "", data));
    }

    // ---- 发送一条带 event 名的消息 ----
    void send_event(std::string_view event, std::string_view data) {
        write(sse::format_event(event, "", data));
    }

    // ---- 设置事件 id（客户端会记在 Last-Event-ID 里）----
    //
    // 注意：按 SSE 规范，id 之后必须跟一个空行才会被「提交」。
    void id(std::string_view v) {
        // ⚠️ 用 reserve + append，而不是 "id: " + std::string(v) + "\n\n"：
        //    后者是「const char* + std::string」-> 先构造一个临时 string，
        //    再 + std::string(v) 又构造一个，再拼接 —— 至少两次堆分配。
    std::string buf;
        buf.reserve(4 + v.size() + 2);
        buf.append("id: ");
        buf.append(v);
        buf.append("\n\n");
        write(buf);
    }

    // ---- 设置重连间隔（毫秒）----
    void retry(std::chrono::milliseconds ms) {
        // ⚠️ 同 id()：先 reserve 再 append，避免多次临时分配。
        const auto count = ms.count();
        std::string buf;
        buf.reserve(7 + 20 + 2);
        buf.append("retry: ");
        detail::append_int(buf, count);
        buf.append("\n\n");
        write(buf);
    }

    // ---- 注释 / 心跳 ----
    //
    // 最常见的用法是定期发心跳，防止中间代理因为空闲而断开连接：
    //   sse->comment("ping");
    void comment(std::string_view v) {
        // 注释里不能有换行，换成空格
        std::string buf;
        buf.reserve(2 + v.size() + 2);
        buf += ": ";
        for (char c : v) buf += (c == '\n' || c == '\r') ? ' ' : c;
        buf += "\n\n";
        write(buf);
    }

    // ---- 客户端是否已断开 ----
    [[nodiscard]] bool closed() const noexcept {
        // ⚠️ closed_ 现在住在 io_ 里（共享状态）——
        //    这样延迟任务也能安全地看到它（不依赖 this）。
        if (!io_) return true;
        return io_->closed.load(std::memory_order_acquire);
    }

    // ---- 发送心跳（同时探测客户端是否还在）----
    //
    // ⚠️ **为什么用「写」来探测，而不用 us_socket_is_closed**：
    //
    //   `us_socket_is_closed(s)` 的文档明确说：
    //       "Only valid if memory has not yet been released"
    //   也就是**必须在 uWS 释放 socket 内存之前**问。
    //   而 uWS 释放 socket 内存发生在 on_close 里 ——
    //   on_close 和我们的探测**都在事件循环线程**，
    //   但**先后顺序无法保证**：
    //       探测跑了 -> on_close 跑 -> socket 内存释放
    //              -> 下一次探测读已释放的内存 -> **堆损坏**（0xC0000374）
    //
    //   **写**就安全了：
    //   uWS 的 `HttpResponse::write()` 内部自己判断 socket 是否已关闭
    //   （writeChunk -> us_socket_is_closed），
    //   而且它是在**当前还在处理这个 socket 的上下文**里被调用的。
    //   写失败（返回 false）= 客户端已经走了。✓
    //
    // 返回 true = 写入成功（客户端还在）。
    //
    // ⚠️ 必须在**事件循环线程**上调用（写 socket 的线程约束）。
    //
    // ⚠️ 锁顺序必须和 write_to_io() 一致：
    //    **先 io->write_mtx，再共享锁**。否则会形成环路死锁。
    //
    // ⚠️ 这是 static 的 —— 只依赖 io_（共享状态），
    //    所以探测条目（活得比 session 久）也能安全调用。
    static bool heartbeat_to_io(const std::shared_ptr<IoState>& io) {
        if (!io) return false;
        if (io->closed.load(std::memory_order_acquire)) return false;
        std::lock_guard<std::mutex> wlk(io->write_mtx);
        std::unique_lock<std::recursive_mutex> slk;
        if (io->shared_lock) {
            slk = std::unique_lock<std::recursive_mutex>(*io->shared_lock);
        }
        {
            std::lock_guard<std::mutex> ilk(io->mtx);
            if (io->dead.load(std::memory_order_acquire)) {
                io->closed.store(true, std::memory_order_release);
                io->res = nullptr;
                return false;
            }
            if (!io->res) return false;
            if (io->abort_flag &&
                io->abort_flag->load(std::memory_order_acquire)) {
                io->closed.store(true, std::memory_order_release);
                io->res = nullptr;
                return false;
            }
            // 写一个 SSE 注释（心跳）——
            // 同时也是「客户端还在不在」的探测。
            //
            // ⚠️ 写失败不能直接返回 false 就完事 ——
            //    还得把「已断开」的状态记下来（closed / dead），
            //    否则下次探测还会再写一次（往死 socket 上写）。
            bool ok = io->res->write(": hb\n\n");
            if (!ok) {
                io->closed.store(true, std::memory_order_release);
                io->dead.store(true, std::memory_order_release);
                io->res = nullptr;
            }
            return ok;
        }
    }

    // 成员版本（转发到 heartbeat_to_io）
    //
    // ⚠️ 返回 false 表示「心跳没发出去」——
    //    调用方如果关心连接是否还活着，应该检查这个返回值。
    [[nodiscard]] bool heartbeat() { return heartbeat_to_io(io_); }

    // ---- 结束事件流 ----
    //
    // ⚠️ 和 write() 一样：跨线程时排到事件循环线程上做。
    //    end() 也是一次 socket 写（发 0\r\n\r\n），同样可能阻塞。
    //
    // ⚠️ **必须和 write() 走同一条路径（defer 队列）** ——
    //
    //   否则会出现「数据帧丢失」：
    //
    //     handler 里:
    //         sse->send("hello");   -> 排到 defer 队列（本轮结束才写）
    //         sse->done();          -> 如果直接写，立刻发 0\r\n\r\n
    //
    //   结果：**结束标记先出去**，数据帧后出去 ——
    //   而 uWS 的 end() 之后 socket 就结束了，
    //   排队中的数据帧再也写不出去 -> **客户端收不到数据**。
    //
    //   排到同一个队列里就能保证**顺序**：
    //     队列: [write("hello"), end()]
    //   事件循环按 FIFO 执行 -> 先写数据，再结束。✓
    //
    // ⚠️ **done() 走的是「关键任务」入口**（defer_critical_hook_）——
    //
    //   原因：done() 是「结束响应」——
    //   丢了它 socket 就永远不结束 -> 客户端一直挂着 -> **连接泄漏**。
    //   所以它不能被普通队列的容量限制挤掉。
    //
    //   ⚠️ **但顺序不会乱** ——
    //   关键任务和普通任务在**同一个队列**里（DeferTask.critical 标记），
    //   drain_deferred() 严格按 FIFO 执行。
    //   所以：
    //       sse->send("hello")  -> 队列位置 1
    //       sse->done()         -> 队列位置 2
    //   -> 先写数据，再结束。✓
    //
    //   （之前试过「两个独立队列 + 关键队列优先」——
    //    那会破坏顺序：end() 先执行 -> 数据帧再也写不出去。
    //    实测：stream_test 的 SSE 帧全部丢失。）
    void done() {
        // ⚠️ CAS **立刻**做（不是在延迟任务里）——
        //    否则 done() 被调两次会排两个 end() 任务，
        //    第二个会往已经结束的 socket 上写。
        bool expected = false;
        if (!done_.compare_exchange_strong(expected, true)) return;

        // 优先用「关键任务」入口（不可丢弃）
        if (defer_critical_hook_) {
            // ⚠️ 排队执行（只捕获 io_，不捕获 this）
            auto io = io_;
            defer_critical_hook_([io]() {
                if (!io) return;
                end_io(io);
            });
            return;
        }
        if (defer_hook_) {
            auto io = io_;
            defer_hook_([io]() {
                if (!io) return;
                end_io(io);
            });
            return;
        }
        // 没有钩子 -> 就地同步结束（调用者本来就在事件循环线程上）
        if (io_) end_io(io_);
    }

    // 真正结束流（内部使用）
    void done_now() {
        bool expected = false;
        if (!done_.compare_exchange_strong(expected, true)) return;
        if (!io_) return;
        end_io(io_);
    }

    // 结束 chunked 响应（只依赖共享的 IoState）
    //
    // ⚠️ 这是 static 的 —— 延迟任务可以安全调用（不依赖 session 存活）。
    static void end_io(const std::shared_ptr<IoState>& io) {
        if (!io) return;
        // ⚠️ 锁顺序和 write_to_io() 一致：先 write_mtx，再共享锁。
        std::lock_guard<std::mutex> wlk(io->write_mtx);
        std::unique_lock<std::recursive_mutex> slk;
        if (io->shared_lock) {
            slk = std::unique_lock<std::recursive_mutex>(*io->shared_lock);
        }
        {
            // ⚠️ 和 write() 一样，socket 指针的访问必须在 io->mtx 下 ——
            //    「客户端断开」回调用同一把锁把指针置空。
            std::lock_guard<std::mutex> ilk(io->mtx);
            // ⚠️ 先看 dead 标志（见 IoState::dead 的说明）。
            if (io->dead.load(std::memory_order_acquire)) {
                io->closed.store(true, std::memory_order_release);
                io->res = nullptr;
                return;
            }
            if (!io->res) return;
            // 客户端已经断开了 —— 不能再往这个 socket 写。
            //
            // uWS 在这种情况下已经回收了 HttpResponse，
            // 调 end() 会写进野指针。
            if (io->abort_flag &&
                io->abort_flag->load(std::memory_order_acquire)) {
                io->closed.store(true, std::memory_order_release);
                io->res = nullptr;
                return;
            }
            // 结束 chunked 响应（uWS 会自动写 0\r\n\r\n）
            io->res->end();
            io->res = nullptr;
        }
    }

    // ---- 标记「socket 已经死了」----
    //
    // 由客户端断开回调（uWS 的 onAborted）调用。
    //
    // ⚠️ **必须**在 mtx_ 保护下把 res_ 置空 —— 这是整个 SSE 生命周期的
    //    **唯一**安全点：
    //
    //   uWS 在 socket 关闭时的顺序是：
    //       1. onAborted() 回调        <- 我们在这里
    //       2. ~HttpResponseData()
    //       3. socket 内存被释放
    //
    //   如果别的线程（比如 hub 广播线程）正好在第 1 步和第 3 步之间
    //   调用 res_->write()，就是往已释放的内存里写 —— use-after-free。
    //
    //   加上 mtx_ 之后：
    //     * 广播线程写 socket 时持有 mtx_
    //     * 断开回调想置空 res_ 也必须拿 mtx_
    //   于是两者**互斥**：
    //     - 断开回调先拿到锁 -> res_ 置空 -> 广播线程看到 res_ == nullptr，跳过
    //     - 广播线程先拿到锁 -> 写完（此时 socket 还活着，因为 uWS 的
    //       on_close 还没跑到第 3 步）-> 断开回调再置空
    //
    //   绝不会出现「写已释放内存」。
    //
    // ⚠️ 这个回调跑在**事件循环线程**（uWS 的 on_close）。
    //    而广播可能跑在任意业务线程 —— 两边靠 mtx_ 同步。
    void mark_socket_dead() {
        // ⚠️ **先置原子标志**（永不阻塞）——
        //    这个回调跑在**事件循环线程**上。
        //    如果它去抢 io_->mtx，而广播线程正持有那把锁卡在
        //    一次阻塞式 socket 写里（客户端不读 -> 缓冲区满），
        //    事件循环线程就被卡住了 -> 整个服务停摆。
        //
        //    置了 dead 之后，写方在拿到 io_->mtx 的第一件事就是检查它，
        //    看到就直接返回 —— 绝不会往已死的 socket 写。
        if (io_) {
            io_->dead.store(true, std::memory_order_release);
            // 再尽力把指针置空（拿不到锁就算了，dead 标志已经够用了）。
            //
            // ⚠️ 用 try_lock 而不是 lock ——
            //    事件循环线程**绝对不能**在这里阻塞。
            std::unique_lock<std::mutex> lk(io_->mtx, std::try_to_lock);
            if (lk.owns_lock()) {
                io_->res = nullptr;
            }
        }
        if (io_) {
            io_->closed.store(true, std::memory_order_release);
        }
    }

    // 绑定「客户端断开」标志（由 Res::sse() 调用）
    void bind_abort_flag(std::shared_ptr<std::atomic<bool>> flag) {
        abort_flag_ = std::move(flag);
        // 同步到共享的 IoState ——
        // 延迟写任务要能独立看到「客户端已断开」。
        if (io_ && abort_flag_) {
            io_->abort_flag = abort_flag_;
        }
    }

    // ---- 存活探测条目 ----
    //
    // 返回给 Server 登记用的条目。
    //
    // ⚠️ 返回的是 **weak_ptr**：
    //   Server 只能持有弱引用 —— 会话随时可能被业务线程销毁，
    //   Server 绝不能因为它而延长会话寿命
    //   （SSE 会话可能活很久，服务器不该「钉住」它）。
    //
    //   会话自己持有 shared_ptr（probe_entry_）——
    //   保证条目不会在会话活着的时候被销毁。
    [[nodiscard]] std::weak_ptr<SseProbeEntry> probe_entry() const {
        return probe_entry_;
    }

    // 构造探测条目（由 Res::sse() 调用）
    //
    // on_disconnect 做的事等价于「服务器自己关闭 socket」时
    // uWS 触发的 onAborted 路径：
    //   1. 置位 io_->dead（写方会立刻停止写入）
    //   2. 尽力把 io_->res 置空（防止往死 socket 写）
    //   3. 置位 closed_ / abort_flag_
    //   4. 执行用户注册的 on_abort 回调
    void setup_probe_entry(std::function<void()> on_disconnect) {
        auto entry = std::make_shared<SseProbeEntry>();
        // ⚠️ **只捕获 io_，绝不捕获 this** ——
        //    探测条目活得可能比 session 久
        //    （Server 持弱引用，但 entry 自己被 session 持有；
        //    session 析构后 entry 也会析构 ——
        //    不过 entry 的 lambda 里如果捕获了 this，
        //    在 entry 析构前被调用就会访问已释放的 this）。
        //
        //    保险起见：全部通过 io_ 操作，不碰 session。
        auto io = io_;
        // probe 用「写心跳」来探测 ——
        // 见 heartbeat() 的说明（为什么不能用 us_socket_is_closed）。
        entry->probe = [io]() { return heartbeat_to_io(io); };
        entry->on_disconnect = [io, on_disconnect = std::move(on_disconnect)]() {
            // 1. 置位「socket 已死」
            if (io) {
                io->dead.store(true, std::memory_order_release);
                // ⚠️ try_lock —— 绝不能在事件循环线程上阻塞
                //    （广播线程可能正持有 io->mtx 卡在一次阻塞式写里）。
                std::unique_lock<std::mutex> lk(io->mtx, std::try_to_lock);
                if (lk.owns_lock()) {
                    io->res = nullptr;
                }
                // 2. 置位标志
                io->closed.store(true, std::memory_order_release);
                if (io->abort_flag) {
                    io->abort_flag->store(true, std::memory_order_release);
                }
            }
            // 3. 执行用户的断开回调
            if (on_disconnect) on_disconnect();
        };
        probe_entry_ = std::move(entry);
    }

    // ---- 断开回调的「句柄」----
    //
    // Res::sse() 需要在 uWS 的 onAborted 里把 socket 指针置空，
    // 但那个回调活得可能比 SseSession 本身还久
    // （session 析构了，回调还在 AbortState 里等着）。
    //
    // 所以这里导出一个**共享的 IO 状态**：
    // 里面装着「socket 指针 + 保护它的锁」。
    // 回调拿到它之后可以直接「拿锁 -> 置空指针」，
    // 不需要 session 还活着。
    std::shared_ptr<IoState> io_state() const { return io_; }

private:

    // ---- 写数据 ----
    //
    // ⚠️ **跨线程写必须排到事件循环线程上**（defer_hook_ 存在时）：
    //
    //   uWS 的 socket 写是**阻塞式**的 ——
    //   客户端不读数据时，发送缓冲区填满，send() 就一直卡着。
    //
    //   SSE 广播通常跑在**业务线程**上。如果在业务线程直接写：
    //     * 广播线程被一个慢客户端卡住 -> 广播线程再也不出来
    //     * 所有订阅者的推送都停摆（不只是那个慢客户端）
    //
    //   排到事件循环线程上之后：
    //     * uWS 在事件循环线程上的写是**非阻塞**的
    //       （缓冲区满了就标记失败，不会卡住事件循环）
    //     * 业务线程只负责排队，瞬间返回
    //
    //   于是慢客户端只影响**它自己**那条连接。
    //
    // 没有 defer_hook_（独立创建的 SseSession）时就地同步写 ——
    // 此时调用者本来就在事件循环线程上。
    void write(std::string_view s) {
        if (!defer_hook_) {
            write_now(s);
            return;
        }
        // 复制一份再排队 ——
        // s 可能指向调用方的临时缓冲（比如 format_event 的结果），
        // 排队是异步的，必须拷贝。
        std::string buf(s);
        // ⚠️ **只捕获 io_ 的副本，绝不捕获 this**。
        //
        // 延迟任务在**下一轮事件循环**才执行，
        // 而这期间 SseSession 可能已经被销毁
        // （业务线程 close() 了订阅 / Hub 摘掉了订阅者）。
        //
        // 如果捕获 this（老写法），任务就会在**已析构的 session**
        // 上执行 -> 访问已释放的 this->mtx_ -> **段错误**。
        //
        // 捕获 io_（shared_ptr）就安全了：
        //   * session 死了 -> IoState 依然被这个副本续命
        //   * 任务只操作 IoState 里的状态，不碰 session
        //   * 写一个已经没人关心的 socket 是无害的（socket 本身
        //     由 uWS 管，dead 标志会让它变成 no-op）
        auto io = io_;
        defer_hook_([io, buf = std::move(buf)]() {
            if (!io) return;
            write_to_io(io, buf);
        });
    }

    // 真正往 socket 写（内部使用）
    void write_now(std::string_view s) {
        if (!io_) return;
        write_to_io(io_, s);
    }

    // 往 socket 写（只依赖共享的 IoState，不依赖 SseSession）
    //
    // ⚠️ 这是**唯一**真正写 socket 的地方。
    //    它只操作 io_ 里的状态 —— 所以延迟任务可以安全地调用它，
    //    即使 SseSession 已经析构。
    static void write_to_io(const std::shared_ptr<IoState>& io,
                            std::string_view s) {
        if (!io) return;
        // session 级的写串行化锁（同一 session 的写不能并发）
        std::lock_guard<std::mutex> wlk(io->write_mtx);
        // 共享锁：和 Res 的其他写路径串行化。
        //
        // 锁顺序：先 write_mtx，再共享锁。
        // Res 那边是「先 write_mtx（Res 自己的），再 ensure_headers
        // （不碰这里的锁）」，所以两边不存在环路，不会死锁。
        //
        // ⚠️ 共享锁可能为空（独立创建的 SseSession）——
        //    用 shared_lock_guard 统一处理「可空锁」。
        std::unique_lock<std::recursive_mutex> slk;
        if (io->shared_lock) {
            slk = std::unique_lock<std::recursive_mutex>(*io->shared_lock);
        }
        // ⚠️ socket 指针的读写必须在 io->mtx 保护下 ——
        //    「客户端断开」回调会在同一个锁下把指针置空。
        //    这样「判空 + 写」和「置空」严格互斥，
        //    绝不会出现「写一个已经被 uWS 释放的 socket」。
        {
            std::lock_guard<std::mutex> ilk(io->mtx);
            // ⚠️ 先看 dead 标志（见 IoState::dead 的说明）：
            //    断开回调可能正在等这把锁（或者已经等不到），
            //    但它**一定**已经置了 dead —— 所以这里能立刻停下来。
            if (io->dead.load(std::memory_order_acquire)) {
                io->closed.store(true, std::memory_order_release);
                io->res = nullptr;
                return;
            }
            if (!io->res) return;
            // 客户端断开 -> 停止写入
            if (io->abort_flag &&
                io->abort_flag->load(std::memory_order_acquire)) {
                io->closed.store(true, std::memory_order_release);
                io->res = nullptr;
                return;
            }
            io->res->write(s);
        }
    }

    // 共享的 IO 状态（socket 指针 + 保护它的锁）
    //
    // ⚠️ 必须是 shared_ptr：断开回调（uWS 的 onAborted）要靠它
    //    把 socket 指针置空，而那个回调可能比 session 活得久。
    std::shared_ptr<IoState> io_;
    std::chrono::milliseconds retry_default_;
    // 「事件循环延迟执行」钩子（可为空）。
    //
    // 有钩子时，跨线程的写会被**排到事件循环线程**上执行；
    // 没有钩子时（独立创建的 SseSession），就地同步写。
    std::function<void(std::function<void()>)> defer_hook_;
    // 「关键任务」的延迟执行钩子（可为空）
    //
    // 有钩子时，done()（结束响应）会走关键队列 ——
    // 关键任务**不可丢弃**（丢了会导致连接泄漏）。
    //
    // 没有钩子时（独立创建的 SseSession），就地同步结束。
    std::function<void(std::function<void()>)> defer_critical_hook_;
    // 与 Res 共享的写锁（可选）。
    //
    // 为什么需要共享？
    //   SSE 和 Res 的其他写路径（write / end_stream / send_raw）
    //   写的是**同一个 socket**。如果它们各自用自己的锁，
    //   两个线程同时写就会破坏 uWS 的 cork 缓冲。
    //
    //   共享一把锁就能把所有写路径串行化。
    //
    // ⚠️ 必须是 shared_ptr，**不能**是裸指针：
    //
    //   Res（连同它的 write_mtx_）是请求级对象 ——
    //   handler 返回后 Ctx 被销毁，Res 也就没了。
    //   而 SseSession 由 SseHub 持有，可能活得**比 Res 久得多**
    //   （SSE 就是要跨请求存活的）。
    //
    //   如果这里存裸指针 `&res.write_mtx_`：
    //     handler 返回 -> Res 析构 -> write_mtx_ 被销毁
    //     -> 之后 hub 广播 -> SseSession::write() 锁一把**已销毁的 mutex**
    //     -> 未定义行为（实测：直接段错误）
    //
    //   用 shared_ptr 双方各持一份引用计数，
    //   只要还有人在用，锁就活着 —— 生命周期自动对齐。
    std::shared_ptr<std::recursive_mutex> shared_lock_;
    std::atomic<bool> done_{false};
    // 「客户端断开」标志
    //
    // ⚠️ 真正的状态住在 io_->abort_flag（共享）——
    //    延迟写任务要能独立看到它。
    //    这个成员只是 session 侧的引用。
    std::shared_ptr<std::atomic<bool>> abort_flag_;
    // 存活探测条目（Server 持有弱引用，这里持强引用）
    //
    // 为什么 Server 持弱引用、这里持强引用？
    //   * 强引用保证条目在会话活着期间不会被销毁
    //     （探测回调通过 io_ 访问状态，不依赖 session ——
    //      但条目本身必须活着，Server 才能探测到它）
    //   * 弱引用保证 Server 不会「钉住」会话
    //     （否则会话永远不会被回收 -> 内存泄漏）
    std::shared_ptr<SseProbeEntry> probe_entry_;
};

// ===========================================================================
// Res —— 响应构建器
//
// 生命周期：
//   * Res 必须在 handler 内构造
//   * 析构时若还没发送过，会自动 end()（RAII 兜底），避免连接挂死
//
// ===========================================================================
// 线程安全
// ===========================================================================
//
// 正常路径（不 detach）：
//   整个请求处理都在 uWS 事件循环线程里 —— **没有任何并发**，
//   所有成员都可以当普通变量用。
//
// 异步路径（detach() / async()）：
//   Res 的所有权被转移到业务线程池线程。此时：
//
//   * **状态标志**（sent_ / detached_ / deferred_ / deferred_sent_）
//     是 std::atomic —— 事件循环线程可能同时在 finalize() 里读它们。
//
//   * **写操作**（write / end_stream / send_raw / ensure_headers）
//     受 write_mtx_ 保护 —— uWS 的 cork 缓冲区不是线程安全的。
//     锁只在 detached_ 为 true 时才真正获取（正常路径零开销）。
//
//   * **响应头**（headers_ / owned_headers_ / header_index_）
//     **不是线程安全的** —— 约定是「detach 之后不要再改 header」。
//     如果确实需要，改成「在 detach 之前设置好所有 header」。
//
//   * **客户端断开检测**（aborted()）是安全的 ——
//     用 acquire/release 配对的原子量。
//
// ===========================================================================
class Res {
  public:
    explicit Res(uWS::HttpResponse<false>* r) : r_(r) {
        // 立刻挂上 onAborted：uWS 要求「handler 返回时如果还没写完响应，
        // 必须有 onAborted 回调」，否则 std::terminate()。
        //
        // 顺带用它在客户端断开时把 aborted_ 置位，
        // 让异步 handler 知道「别再往这个 socket 写了」。
        //
        // 用 shared_ptr 持有，Res 析构后回调依然安全（flag 指针指向堆上状态）。
        if (r_) {
            auto state = std::make_shared<AbortState>();
            abort_state_ = state;
            r_->onAborted([state]() {
                // 断开协议（CAS + 搬空 + 执行）见 AbortState::drain_callbacks()。
                //
                // ⚠️ 两条触发路径（uWS 的 onAborted / Server 的 SSE 存活探测）
                //    共用这一份实现 —— 保证「回调只执行一次、不丢失」，
                //    而且异常不会逃进 uWS 的 noexcept 上下文。
                state->drain_callbacks();
            });
        }
    }

    Res(const Res&) = delete;
    Res& operator=(const Res&) = delete;

    Res(Res&& other) noexcept
        // ⚠️ 初始化列表的顺序必须和**成员声明顺序**一致 ——
        //    否则编译器会报 -Wreorder（而且这种警告往往是真 bug 的信号：
        //    成员 A 的初始化表达式用到了尚未初始化的成员 B）。
        //
        //    声明顺序（private 段，从 3707 行开始）：
        //      keep_alive_timeout_sec_ -> r_ -> write_mtx_ -> sent_
        //      -> detached_ -> abort_state_ -> default_pool_ -> defer_hook_
        //      -> req_range_header_ -> ... -> close_after_response_
        //      -> status_ -> ... -> owned_headers_ -> header_index_
        : keep_alive_timeout_sec_(other.keep_alive_timeout_sec_),
          r_(other.r_),
          write_mtx_(std::move(other.write_mtx_)),
          sent_(other.sent_.load(std::memory_order_acquire)),
          detached_(other.detached_.load(std::memory_order_acquire)),
          abort_state_(std::move(other.abort_state_)),
          default_pool_(other.default_pool_),
          defer_hook_(std::move(other.defer_hook_)),
          req_range_header_(std::move(other.req_range_header_)),
          req_if_none_match_(std::move(other.req_if_none_match_)),
          req_if_range_(std::move(other.req_if_range_)),
          is_head_request_(other.is_head_request_),
          expect_continue_(other.expect_continue_),
          continued_(other.continued_),
          close_after_response_(other.close_after_response_),
          status_(other.status_),
          mime_(other.mime_),
          owned_mime_(std::move(other.owned_mime_)),
          deferred_(other.deferred_.load(std::memory_order_acquire)),
          deferred_sent_(other.deferred_sent_.load(std::memory_order_acquire)),
          async_finished_(other.async_finished_.load(std::memory_order_acquire)),
          deferred_body_(std::move(other.deferred_body_)),
          headers_(std::move(other.headers_)),
          owned_headers_(std::move(other.owned_headers_)),
          header_index_(std::move(other.header_index_)) {
        other.r_ = nullptr;
        other.sent_.store(true, std::memory_order_release);
        other.detached_.store(true, std::memory_order_release);
        // ⚠️ 被移走的 Res 不能留下空的写锁：
        //    它的 write_mtx_ 可能已经被 SseSession 共享走了，
        //    而 moved-from 的 Res 理论上还能被调用（比如放进容器后又被析构）。
        //    留一把新锁，任何后续调用都不会解引用空指针。
        if (!other.write_mtx_) {
            other.write_mtx_ = std::make_shared<std::recursive_mutex>();
        }
        // mime_ 可能指向 other.owned_mime_ 的内部缓冲区 ——
        // 移动之后那个缓冲区换地址了（甚至已经被销毁），
        // 所以必须重新指向自己的 owned_mime_。
        // （不修这里就是悬垂指针 —— 移动构造出的 Res 的 Content-Type 会变乱码。）
        if (!owned_mime_.empty()) {
            mime_ = owned_mime_;
        } else {
            mime_ = {};
        }
        reindex_headers();
    }

    Res& operator=(Res&& other) noexcept {
        if (this != &other) {
            finalize();
            r_ = other.r_;
            sent_.store(other.sent_.load(std::memory_order_acquire),
                        std::memory_order_release);
            detached_.store(other.detached_.load(std::memory_order_acquire), std::memory_order_release);
            abort_state_ = std::move(other.abort_state_);
            default_pool_ = other.default_pool_;
            defer_hook_ = std::move(other.defer_hook_);
            defer_critical_hook_ = std::move(other.defer_critical_hook_);
            req_range_header_ = std::move(other.req_range_header_);
            req_if_none_match_ = std::move(other.req_if_none_match_);
            req_if_range_ = std::move(other.req_if_range_);
            is_head_request_ = other.is_head_request_;
            expect_continue_ = other.expect_continue_;
            continued_ = other.continued_;
            close_after_response_ = other.close_after_response_;
            keep_alive_timeout_sec_ = other.keep_alive_timeout_sec_;
            status_ = other.status_;
            mime_ = other.mime_;
            owned_mime_ = std::move(other.owned_mime_);
            // mime_ 可能指向 other.owned_mime_，移动后要重新指向自己的
            if (!owned_mime_.empty()) {
                mime_ = owned_mime_;
            } else {
                mime_ = {};
            }
            deferred_.store(other.deferred_.load(std::memory_order_acquire), std::memory_order_release);
            deferred_sent_.store(other.deferred_sent_.load(std::memory_order_acquire), std::memory_order_release);
            async_finished_.store(other.async_finished_.load(std::memory_order_acquire), std::memory_order_release);
            deferred_body_ = std::move(other.deferred_body_);
            headers_ = std::move(other.headers_);
            owned_headers_ = std::move(other.owned_headers_);
            header_index_ = std::move(other.header_index_);
            // 写锁一起搬过来（可能被 SseSession 共享着）
            write_mtx_ = std::move(other.write_mtx_);
            other.r_ = nullptr;
            other.sent_.store(true, std::memory_order_release);
            // 被移走的对象不能留下空的写锁（见移动构造里的说明）
            if (!other.write_mtx_) {
                other.write_mtx_ = std::make_shared<std::recursive_mutex>();
            }
            reindex_headers();
        }
        return *this;
    }

    ~Res() { finalize(); }

    // ---- 把响应交给后台线程（异步响应）----
    //
    // 用法：
    //
    //   srv.get("/slow", [](const Req&, Res& res) {
    //       auto a = res.detach();          // 交出所有权
    //       pool().push([a = std::move(a)]() {
    //           std::this_thread::sleep_for(1s);
    //           a->text("done");            // 在别的线程写
    //       });
    //   });
    //
    // 为什么要 detach？
    //   Res 默认是栈对象，handler 返回就析构。
    //   如果要把响应写到别的线程，就必须让 Res 活到那时。
    //
    // 安全性：
    //   * 客户端断开时，aborted() 会变成 true，
    //     此时 text()/write() 自动变成空操作（不会崩，也不会卡住 cork）。
    //   * detach() 之后 Res 不会再自动 end()，需要你自己调 end()/text()。
    std::unique_ptr<Res> detach() {
        if (!r_) return nullptr;
        // 标记为「已接管」：析构时不再自动 end()
        detached_.store(true, std::memory_order_release);
        return std::make_unique<Res>(std::move(*this));
    }

    // ---- 异步执行（在线程池里跑，回调里写响应）----
    //
    //   srv.get("/slow", [](const Req&, Res& res) {
    //       res.async([](Res& r) {
    //           do_slow_work();
    //           r.text("done");
    //       });
    //   });
    //
    // 内部做了三件事：
    //   1. detach 响应（让它活到异步任务结束）
    //   2. 把任务丢进服务器的线程池
    //   3. 任务开始前检查客户端是否已断开
    //
    // 客户端断开时，任务依然会跑，但写响应会被自动忽略 ——
    // 这样既不会崩，也不会让 uWS 的 cork 缓冲区跨事件循环保留。
    void async(std::function<void(Res&)> fn, ThreadPool* pool = nullptr);

    // ---- 链式配置 ----
    Res& status(int code) {
        status_ = code;
        return *this;
    }

    // ---- 设置响应头（覆盖同名）----
    //
    //   res.header("x-request-id", id);
    //
    // ⚠️ 为什么同时提供 header() 和 set_header()？
    //    Res 上既有 getter（header(name)）又有 setter（header(key, value)），
    //    靠参数个数区分。名字不同更不容易看错，
    //    也让「读」和「写」在代码里一眼可辨。
    //
    //    **header() 是推荐用法** —— Express / Gin / FastAPI 都是这个名字，
    //    迁移过来不用改。set_header() 是显式版本，给需要强调「写」的场景用。
    //
    // 同名 header 覆盖而不是追加 —— 多个切面设置同一个 header 时，
    // 后设置的那个生效（而不是出现两个同名 header）。
    // header 名大小写不敏感，按小写比较。
    //
    // Content-Type 特殊处理：
    //   它存放在 mime_ 里（type() 也写这里），单独放一份会出现两个
    //   Content-Type 头。所以设置 content-type 时统一写 mime_。
    //
    // ⚠️ 跨线程保护：
    //   headers_ / owned_headers_ / header_index_ **不是原子容器**。
    //   detach() 之后 Res 可能被业务线程持有，
    //   如果另一个线程同时 set_header() ->
    //   vector/deque 扩容 + unordered_map 扩容 -> 数据竞争 -> 崩溃。
    //
    //   所以这里用 write_mtx_ 保护（和 write() 同一把锁），
    //   但只在 detached_ 为 true 时才真正获取 ——
    //   正常路径（事件循环线程内）零开销。
    //
    //   ⚠️ 锁顺序：write_mtx_ -> （不碰别的锁）-> 释放。
    //      ensure_headers() 在锁内，但它不碰 header_index_，
    //      所以不会和这里形成环路。
    Res& set_header(std::string_view key, std::string_view value) {
        std::unique_lock<std::recursive_mutex> lk(*write_mtx_, std::defer_lock);
        if (detached_.load(std::memory_order_acquire)) {
            lk.lock();
        }
        if (detail::iequals(key, "content-type")) {
            set_mime(value);
            return *this;
        }

        // ---- O(1) 查找（响应头多的时候）----
        //
        // 以前的实现是线性扫描 headers_（每次设置/读取都扫一遍），
        // 典型响应 12-15 个头 -> 总体 O(n^2)。
        //
        // 现在：header 数量超过阈值时启用索引
        //   header_index_: 小写 header 名 -> owned_headers_ 下标
        //
        // 阈值存在的原因：绝大多数响应只有 1-3 个头，
        // 建索引反而更慢（一次 unordered_map 构造 + 分配）。
        if (use_header_index()) {
            auto it = header_index_.find(lower_key(key));
            if (it != header_index_.end()) {
                size_t idx = it->second;
                owned_headers_[idx].second.assign(value);
                headers_[idx].second = owned_headers_[idx].second;
                return *this;
            }
            // 不存在 -> 新增，并记进索引
            owned_headers_.emplace_back(key, value);
            headers_.emplace_back(owned_headers_.back().first,
                                  owned_headers_.back().second);
            // ⚠️ lower_key() 返回的是线程局部缓冲的 view ——
            //    这里必须**立刻**拷贝成 std::string（emplace 会拷贝），
            //    不能把 view 存进 map。
            header_index_.emplace(std::string(lower_key(key)),
                                  owned_headers_.size() - 1);
            return *this;
        }

        for (size_t i = 0; i < headers_.size(); ++i) {
            if (detail::iequals(headers_[i].first, key)) {
                owned_headers_[i].second.assign(value);
                headers_[i].second = owned_headers_[i].second;
                return *this;
            }
        }

        // 关键：先存进 owned_headers_，再让 view 指向它。
        // （如果 view 直接指向调用方的临时对象，临时销毁后就是悬垂指针。）
        owned_headers_.emplace_back(key, value);
        headers_.emplace_back(owned_headers_.back().first,
                              owned_headers_.back().second);
        // 头数刚超过阈值 -> 现在建索引
        maybe_build_header_index();
        return *this;
    }

    // 设置响应头（set_header() 的转发）
    //
    // ⚠️ header() 是**推荐用法** —— Express / Gin / FastAPI 都是这个名字，
    //    迁移过来不用改。
    //    set_header() 是显式版本（读起来更强调「写」），完全等价。
    Res& header(std::string_view key, std::string_view value) {
        return set_header(key, value);
    }

    // ---- 追加响应头（不覆盖同名）----
    //
    //   res.add_header("set-cookie", "a=1");
    //   res.add_header("set-cookie", "b=2");
    //   // -> Set-Cookie: a=1
    //   //    Set-Cookie: b=2
    //
    // 为什么需要单独一个方法？
    //   header() 是「覆盖」语义（同名替换）—— 这是绝大多数头的正确行为
    //   （Content-Type 只能有一个）。
    //
    //   但有些头**允许重复**，而且必须重复发送：
    //     * Set-Cookie   —— 一个响应可以设置多个 cookie
    //     * Link          —— 关系型链接
    //     * Warning       —— 可以有多个
    //     * Vary          —— 理论上可以累加
    //
    //   用 header() 发多个 Set-Cookie 的话，前一个会被后一个覆盖掉 ——
    //   cookie 就丢了。add_header() 解决这个。
    Res& add_header(std::string_view key, std::string_view value) {
        // ⚠️ 跨线程保护（见 set_header 的说明）。
        std::unique_lock<std::recursive_mutex> lk(*write_mtx_, std::defer_lock);
        if (detached_.load(std::memory_order_acquire)) {
            lk.lock();
        }
        // Content-Type 不允许重复 —— 还是走 mime_（覆盖）
        if (detail::iequals(key, "content-type")) {
            set_mime(value);
            return *this;
        }

        // 关键：先存进 owned_headers_，再让 view 指向它。
        owned_headers_.emplace_back(key, value);
        headers_.emplace_back(owned_headers_.back().first,
                              owned_headers_.back().second);
        // ⚠️ 索引失效：add_header 允许重名，
        //    新增的这条和已有的同名头指向不同的值。
        //    索引（key -> 下标）指向的是「某一个」，
        //    这里直接作废重建，保证 header() 读到的一定是有效的。
        if (!header_index_.empty()) {
            build_header_index();
        }
        return *this;
    }

    Res& type(std::string_view m) {
        // ⚠️ 跨线程保护（见 set_header 的说明）：
        //    type() 改的是 mime_ / owned_mime_，
        //    和 set_header("content-type", ...) 是同一份状态。
        std::unique_lock<std::recursive_mutex> lk(*write_mtx_, std::defer_lock);
        if (detached_.load(std::memory_order_acquire)) {
            lk.lock();
        }
        set_mime(m);
        return *this;
    }

    // ---- Vary ----
    //
    //   res.vary("Origin");
    //   res.vary("Accept-Encoding");
    //   // -> Vary: Origin, Accept-Encoding
    //
    // 为什么不能直接用 header("vary", ...)？
    //
    //   Vary 是**可以累加**的头（RFC 9110 §8.8.3）：
    //   多个组件（中间件、handler）各自声明「我的输出依赖这些请求头」，
    //   正确做法是**全部列出来**：
    //       Vary: Origin, Accept-Encoding
    //
    //   但 header() 是「覆盖」语义 ——
    //   CORS 中间件设 "Vary: Origin"，
    //   压缩中间件再设 "Vary: Accept-Encoding"，
    //   后者会把前者**冲掉**。
    //
    //   后果：CDN / 浏览器缓存**分不清**响应变体 ——
    //   一个带 Origin 的响应被当成通用响应缓存，
    //   另一个 Origin 的用户拿到了错的 CORS 头。
    //   这是真实存在的缓存投毒 / 串味问题。
    //
    //   vary() 会合并已有的 Vary 值（去重、不重复添加）。
    Res& vary(std::string_view field) {
        if (field.empty()) return *this;

        // 找已有的 Vary
        for (size_t i = 0; i < headers_.size(); ++i) {
            if (!detail::iequals(headers_[i].first, "vary")) continue;

            std::string& cur = owned_headers_[i].second;
            // 已经列过了就不重复加
            if (has_vary_token(cur, field)) return *this;

            if (!cur.empty()) cur += ", ";
            cur += field;
            headers_[i].second = cur;
            return *this;
        }

        // 没有 Vary 头 -> 新建一个
        return header("vary", field);
    }

    // 判断 Vary 值里是否已经列了某个字段（大小写不敏感）
    [[nodiscard]] static bool has_vary_token(std::string_view vary_value,
                               std::string_view field) {
        size_t pos = 0;
        while (pos <= vary_value.size()) {
            size_t comma = vary_value.find(',', pos);
            std::string_view item =
                (comma == std::string_view::npos) ? vary_value.substr(pos)
                                                  : vary_value.substr(pos, comma - pos);
            // 去掉 OWS
            while (!item.empty() && (item.front() == ' ' || item.front() == '\t'))
                item.remove_prefix(1);
            while (!item.empty() && (item.back() == ' ' || item.back() == '\t'))
                item.remove_suffix(1);
            if (detail::iequals(item, field)) return true;
            if (comma == std::string_view::npos) break;
            pos = comma + 1;
        }
        return false;
    }

    // ---- 重定向 ----
    //
    //   res.redirect("/login");                 // 302（默认，临时重定向）
    //   res.redirect("/login", 301);            // 永久重定向
    //   res.redirect("https://example.com");    // 站外跳转
    //
    // 响应体里会带一个纯文本的提示，浏览器会显示出来（如果用户禁用了自动跳转）。
    Res& redirect(std::string_view location, int code = status::FOUND) {
        status(code);
        header("location", location);
        type(mime::TEXT);
        // ⚠️ 用 append 而不是 std::string("...") + std::string(location)：
        //    后者会构造**两个**临时 string（一次字面量拷贝 + 一次 location 拷贝），
        //    再做一次拼接 —— 至少两次堆分配。
        //    这里先 reserve 一次容量，再直接追加 —— 一次分配。
        std::string body;
        body.reserve(std::string_view("Redirecting to ").size() + location.size());
        body.append("Redirecting to ");
        body.append(location);
        send_raw(body);
        return *this;
    }

    // 只设 Location 头，不发响应体（用于自定义跳转页）
    Res& location(std::string_view loc) {
        header("location", loc);
        return *this;
    }

    // ---- Cookie（响应）----
    //   res.cookie("session", "abc123");
    //   res.cookie("session", "abc123", {{"Path", "/"}, {"HttpOnly", ""}});
    //   res.cookie("session", "abc123", {{"Max-Age", "3600"}}, true);  // 同时删 cookie
    //
    // 删 cookie 的标准做法是设 Max-Age=0 + Expires 过去时间，
    // 这里用 max_age=0 简化（浏览器会当作立即过期）。
    //
    // ---- 安全性：值会做百分号编码 ----
    //
    // RFC 6265 §4.1.1 规定 cookie 的值只能包含有限的字符，
    // '\r' '\n' ';' ',' '"' '\\' 空格 等都不允许。
    //
    // 不编码的话有两个问题：
    //   1. 值里的 ';' 会**截断** cookie（值只拿到前半截）
    //   2. 值里的 '\r\n' 会造成 **HTTP 响应头注入**：
    //        res.cookie("a", "b\r\nX-Injected: evil")
    //        -> 攻击者能往响应里插入任意头
    //
    // 所以这里统一做百分号编码（RFC 6265 §4.1.1 推荐的写法）。
    Res& cookie(std::string_view name, std::string_view value,
                std::initializer_list<std::pair<std::string_view, std::string_view>> attrs = {},
                bool delete_cookie = false) {
        std::string out;
        out.reserve(name.size() + value.size() + 64);
        detail::cookie_encode_into(out, name);
        out += '=';
        detail::cookie_encode_into(out, value);

        for (auto& [k, v] : attrs) {
            out += "; ";
            // 属性名也挡掉控制字符（CRLF 注入）
            for (char c : k) {
                unsigned char uc = static_cast<unsigned char>(c);
                if (uc < 0x20 || uc == 0x7F) {
                    out += ' ';
                } else {
                    out += c;
                }
            }
            if (!v.empty()) {
                out += '=';
                // 属性值**不编码** ——
                // 属性有自己的一套语法（Expires 是日期、Path 是路径、
                // SameSite 是关键字），百分号编码会让它们全部失效。
                //
                // 但 CRLF 依然要挡掉 —— 那才是真正的头注入风险。
                // 这里只把控制字符（CR / LF / NUL）替换掉。
                for (char c : v) {
                    unsigned char uc = static_cast<unsigned char>(c);
                    if (uc < 0x20 || uc == 0x7F) {
                        out += ' ';
                    } else {
                        out += c;
                    }
                }
            }
        }

        if (delete_cookie) {
            out += "; Max-Age=0";
            out += "; Expires=Thu, 01 Jan 1970 00:00:00 GMT";
        }

        // 用 add_header 而不是 header ——
        // Set-Cookie 允许重复出现，一个响应可以设置多个 cookie。
        // 用 header（覆盖语义）的话，前一个 cookie 会被后一个冲掉。
        return add_header("set-cookie", out);
    }

    [[nodiscard]] int status_code() const noexcept { return status_; }
    [[nodiscard]] bool sent() const noexcept {
        return sent_.load(std::memory_order_acquire);
    }

    // 标记「响应已经写到 socket 了」。
    //
    // 用于绕过 Res 直接操作 raw() 的场景（比如文件流式发送）：
    // 框架内部知道响应已经出去了，就不该再自动 end()。
    void mark_sent() { sent_.store(true, std::memory_order_release); }

    // ---- 客户端断开检测 ----
    //
    // 客户端在响应写完之前断开连接（超时、关标签页、网络抖动）时，
    // uWS 会调用 onAborted 回调。此时继续往 socket 写是危险的：
    //   * 写到已关闭的 socket -> uSockets 内部状态错乱
    //   * 更糟的是 uWS 会「cork」这个 socket（写入被缓冲），
    //     而 cork 必须在本轮事件循环结束前释放，
    //     否则 uWS 直接 std::terminate()，进程崩溃：
    //        "Error: Cork buffer must not be held across event loop iterations!"
    //
    // 所以异步 handler（在线程池里跑的那种）写响应前，
    // 必须先检查 res.aborted()。
    [[nodiscard]] bool aborted() const noexcept {
        // 跨线程读：写方在 uWS 事件循环线程，读方在业务线程池线程。
        // 必须用 acquire/release 配对，保证读到 true 时
        // 后续「客户端已断开」相关的状态也可见。
        return abort_state_ &&
               abort_state_->aborted.load(std::memory_order_acquire);
    }

    // 由 Server 在分发请求时注入（用户一般不需要手动调用）
    void set_pool(ThreadPool* p) { default_pool_ = p; }

    // 由 Server 在分发请求时注入「事件循环延迟执行」的钩子。
    //
    // 用途：让**跨线程**的 socket 写回到事件循环线程上做。
    //
    // ⚠️ 为什么需要这个：
    //   uWS 的 socket 写（HttpResponse::write）是**阻塞式**的 ——
    //   客户端不读数据时，发送缓冲区填满，send() 就会一直卡着。
    //
    //   如果在**业务线程**上做这个写（比如 SSE 广播线程），
    //   那个线程就被一个慢客户端拖住了 —— 广播线程再也不出来，
    //   所有订阅者都跟着停摆。
    //
    //   把写挪到事件循环线程上之后：
    //     * uWS 在事件循环线程上的写是**非阻塞**的
    //       （缓冲区满了就丢/标记失败，不会卡住事件循环）
    //     * 业务线程只负责「排队」，瞬间返回
    //
    //   这样慢客户端只会影响**它自己**的那条连接，
    //   不会拖垮整个 SSE 广播。
    //
    // 类型：std::function<void(std::function<void()>)>
    //   —— 传入一个任务，钩子负责把它排到事件循环上执行。
    void set_defer_hook(std::function<void(std::function<void()>)> h) {
        defer_hook_ = std::move(h);
    }

    // ---- 「关键任务」的延迟执行钩子 ----
    //
    // ⚠️ 和普通 defer 钩子的区别：
    //   * 关键任务**不可丢弃**（丢了会导致资源泄漏）
    //   * 走**独立队列**，永远优先执行
    //
    // 用途：SSE 的 done()（结束 chunked 响应）。
    // 丢了它 -> socket 永远不结束 -> 客户端一直挂着 -> 连接泄漏。
    void set_defer_critical_hook(std::function<void(std::function<void()>)> h) {
        defer_critical_hook_ = std::move(h);
    }

    // 拿到 defer 钩子（可能为空 —— 意味着「没有事件循环可用」）
    [[nodiscard]] const std::function<void(std::function<void()>)>& defer_hook()
        const noexcept {
        return defer_hook_;
    }

    // ---- SSE 存活探测注册 ----
    //
    // 为什么需要这个？
    //
    // uWS 的 HTTP 层**不会**在客户端断开时通知我们：
    //   * `onAborted` 只在**服务器自己**关闭 socket 时才触发
    //   * 客户端断开时 uWS 直接关掉 socket，服务端收不到任何通知
    //
    // 所以 SSE 必须**自己**定期问 uSockets「这个 socket 关了吗」。
    //
    // 探测必须在**事件循环线程**上做：
    //   us_socket_is_closed 的文档说「Only valid if memory has not
    //   yet been released」—— uWS 释放 socket 内存是在 on_close 里，
    //   而 on_close 跑在事件循环线程上。
    //   事件循环线程上问，一定问在释放之前。✓
    //
    // 类型：std::function<void(SseSession*)>
    //   —— 传入一个「待探测的会话」，由 Server 登记到探测名单里。
    void set_sse_probe_hook(std::function<void(SseSession*)> h) {
        sse_probe_hook_ = std::move(h);
    }

    // 在事件循环线程上执行任务（如果没有钩子，就地同步执行）
    //
    // ⚠️ 没有钩子时同步执行 —— 此时调用者本来就在事件循环线程上
    //    （比如 handler 里直接调用），同步执行是对的。
    void run_on_loop(std::function<void()> fn) {
        if (!fn) return;
        if (defer_hook_) {
            defer_hook_(std::move(fn));
        } else {
            fn();
        }
    }

    // 由 Server 在分发请求时注入 keep-alive 空闲超时（秒）。
    //
    // 0 = 不限制（沿用 uWS 原生行为）。
    void set_keep_alive_timeout(int seconds) {
        keep_alive_timeout_sec_ = seconds;
    }

    // 由 Server 在分发请求时注入 Range 头（content_provider / file 用）
    void set_range_header(std::string_view v) {
        req_range_header_.assign(v);
    }

    // 由 Server 在分发请求时注入条件请求头
    void set_conditional_headers(std::string_view if_none_match,
                                  std::string_view if_range,
                                  bool is_head) {
        req_if_none_match_.assign(if_none_match);
        req_if_range_.assign(if_range);
        is_head_request_ = is_head;
    }

    // 由 Server 在分发请求时注入 Expect 头信息
    void set_expect_continue(bool has_expect) {
        expect_continue_ = has_expect;
    }

    // 挂一个「客户端断开」回调（可选，多个会依次触发）。
    // 典型用途：SSE / 长连接里，客户端断开时清理资源、停止推送。
    //
    // 线程安全：可以和安全线程并发调用（比如业务线程在写响应时，
    // 事件循环线程正好触发了 onAborted）。
    //
    // ⚠️ **已经断开的情况必须立即执行回调**：
    //
    //   onAborted 是 uWS 在客户端断开时触发**一次**的回调。
    //   如果断开发生在 on_abort() 被调用**之前**（比如 handler 里
    //   先建立 SSE 响应、过了几毫秒才注册清理回调），
    //   那时 uWS 已经触发过了 —— 再往 callbacks 里塞就是**永远不会被调用**：
    //     * 清理逻辑不执行（订阅者永远留在 topic 里 -> 内存泄漏）
    //     * subscriber_count() 永远减不下来
    //     * prune_empty_topics() 永远清不掉那个 topic
    //
    //   所以：加锁检查 aborted 标志，已经断了就**当场**执行回调。
    //   （在锁外执行 —— 回调可能会反过来拿锁。）
    void on_abort(std::function<void()> fn) {
        if (!fn) return;
        if (!abort_state_) return;

        bool already_aborted = false;
        {
            std::lock_guard<std::mutex> lk(abort_state_->cb_mtx);
            already_aborted =
                abort_state_->aborted.load(std::memory_order_acquire);
            if (!already_aborted) {
                abort_state_->callbacks.push_back(std::move(fn));
                return;
            }
        }

        // 已经断开了 -> 立即执行（不放锁里，避免回调重入死锁）
        try {
            fn();
        } catch (...) {
            // 清理回调抛异常不应该影响业务流程
        }
    }

    // ---- 手动触发「客户端断开」----
    //
    // ⚠️ **为什么需要这个**：
    //
    //   uWS 的 HTTP 层**不会**在客户端断开时通知我们。
    //   `onAborted` 只在**服务器自己**关闭 socket 时才触发；
    //   客户端断开时 uWS 直接关掉 socket（onAborted 已被
    //   markDone() 置空）—— 服务端**收不到任何通知**。
    //
    //   于是 SSE 订阅者永远摘不掉（内存泄漏），
    //   推送还在往一个已死的 socket 上写。
    //
    //   解决办法：Server 定期探测（us_socket_is_closed），
    //   发现 socket 死了就调这个方法，**手动补上** uWS 不给的通知。
    //
    // 语义和 uWS 的 onAborted 完全一致：
    //   * 置位 aborted 标志
    //   * 执行所有注册的 on_abort 回调（**只执行一次**）
    //   * 后续再调 on_abort() 会**当场**执行新注册的回调
    //     （因为 aborted 已经置位）
    //
    // ⚠️ **线程安全**：可以从任意线程调用。
    //    内部有锁保护 callbacks 列表，且用 CAS 保证「只执行一次」。
    void trigger_abort() {
        if (!abort_state_) return;

        // CAS：保证「置位 + 取出回调」这一步只发生一次。
        bool expected = false;
        if (!abort_state_->aborted.compare_exchange_strong(
                expected, true, std::memory_order_acq_rel)) {
            // 已经触发过了 —— 什么都不做。
            // （回调已经执行过一遍了，不该重复执行。）
            return;
        }

        // 取出回调（在锁内拷贝，锁外执行 ——
        //  回调可能反过来调 on_abort()，不能持锁执行）
        std::vector<std::function<void()>> cbs;
        {
            std::lock_guard<std::mutex> lk(abort_state_->cb_mtx);
            cbs.swap(abort_state_->callbacks);
        }
        for (auto& cb : cbs) {
            if (!cb) continue;
            try {
                cb();
            } catch (...) {
                // 回调抛异常不应该影响其他回调
                std::fprintf(stderr, "[mws] on_abort 回调抛出异常（已忽略）\n");
            }
        }
    }

    // ---- Expect: 100-continue ----
    //
    // 客户端发 "Expect: 100-continue" 时，
    // 意味着「我想发一个大 body，你确认后我再发」。
    // 服务器要么回 100 Continue（放行），要么回 417 Expectation Failed（拒绝）。
    //
    // res.expect_continue()  -> 这次请求带了 Expect 头吗？
    // res.continue_()        -> 手动回 100 Continue
    // res.reject_expect()    -> 回 417 Expectation Failed（并关闭连接）
    //
    // ⚠️ 重要限制（uWS 的行为）：
    //    uWS 在调用 handler **之前**就自动回了 100 Continue
    //    （见 HttpContext::onHttp 里硬编码的 writeContinue）。
    //    所以：
    //      * 「阻止 uWS 自动回 100」做不到
    //      * 客户端在进入 handler 时**已经开始上传 body**
    //      * 回 417 只是事后告知 —— 真正能阻止上传的是**关闭连接**
    //
    //    所以 reject_expect() 会顺带把连接关掉
    //    （uWS 在响应发完后 shutdown+close，
    //     注释原文："hinder clients from keeping to send their huge data"）。
    [[nodiscard]] bool expect_continue() const { return expect_continue_; }

    // 标记「100 Continue 已经回过了」。
    //
    // 由 Server 在自动应答模式下调用 ——
    // 因为 uWS 已经抢先发过 100 了，这里只是把状态同步过来，
    // 避免 res.continue_() 又发第二个 100。
    void mark_continued() { continued_ = true; }

    // 手动回 100 Continue（告诉客户端「可以发 body 了」）
    //
    // 注意：uWS 通常已经自动回过了，这里是幂等的 ——
    // 第二次调用不会有任何效果（continued_ 保护）。
    void continue_() {
        if (!r_ || continued_) return;
        continued_ = true;
        r_->writeContinue();
    }

    // 拒绝（回 417 Expectation Failed，客户端不该再发 body）
    //
    // 会顺带关闭连接 —— 这是唯一能真正阻止大 body 上传的办法
    // （详见上面的说明）。
    void reject_expect() {
        if (!r_) return;
        continued_ = true;
        status(status::EXPECTATION_FAILED);
        type(mime::TEXT);
        close_after_response();
        send_raw("expectation failed");
    }

    // ---- 响应发完后关闭连接 ----
    //
    // 用途：拒绝 Expect: 100-continue 的请求时用。
    //
    // 背景：
    //   uWS 在调用 handler **之前**就自动回了 100 Continue
    //   （见 HttpContext::onHttp 里硬编码的 writeContinue）。
    //   所以客户端已经开始上传 body 了。
    //   这时候回 417 只是「事后告知」—— 客户端可能已经在传了。
    //
    //   但如果我们**在回完 417 之后关闭连接**，
    //   uWS 会在数据发完后强制 shutdown + close
    //   （见 HttpContext.h 里 "hinder clients from keeping to send their huge data"），
    //   客户端就会**立刻收到 FIN/RST**，停止上传。
    //   这才是真正拦住大 body 上传的办法。
    //
    // 语义：置位后，本次响应用 end(data, /*closeConnection=*/true) 发出。
    void close_after_response() {
        close_after_response_ = true;
    }

    // ---- 读取 / 替换响应内容 ----
    //
    // body_view()  返回当前缓存的响应体（未发送时）
    //
    // 用途：给中间件用。比如 gzip 中间件要在 next() 之后
    // 拿到最终 body 做压缩。
    //
    // 注意：如果响应已经发到 socket 了（sent() == true），
    // 这里返回的是空 —— 内容已经出去了，改不了。
        [[nodiscard]] std::string_view body_view() const {
        if (!deferred_.load(std::memory_order_acquire) || !deferred_sent_.load(std::memory_order_acquire)) return {};
        // ⚠️ 跨线程保护（见 set_header 的说明）：
        //    deferred_body_ 是 std::string，detach 之后可能和
        //    另一个线程的 replace_body() 并发访问 -> 数据竞争。
        std::unique_lock<std::recursive_mutex> lk(*write_mtx_, std::defer_lock);
        if (detached_.load(std::memory_order_acquire)) {
            lk.lock();
        }
        return deferred_body_;
    }

    // 替换响应内容（必须在 deferred 模式下才有效）
    //
    // 用途：gzip 压缩中间件 —— 拿到原文，压缩，再换回去。
    void replace_body(std::string_view data) {
        if (!deferred_.load(std::memory_order_acquire) || !deferred_sent_.load(std::memory_order_acquire)) return;
        std::unique_lock<std::recursive_mutex> lk(*write_mtx_, std::defer_lock);
        if (detached_.load(std::memory_order_acquire)) {
            lk.lock();
        }
        deferred_body_.assign(data);
    }

    // 读取响应头（大小写不敏感，找不到返回空）
    //
    // 注意：Content-Type 是特殊处理的 —— 它存在 mime_ 里（由 type() 设置），
    // 但对外表现上就是普通的响应头，所以这里也查得到。
    [[nodiscard]] std::string_view get_header(std::string_view name) const {
        // ⚠️ 跨线程保护（见 set_header 的说明）：
        //    读路径同样要加锁 —— 否则和另一个线程的 set_header()
        //    并发时会读到扩容到一半的容器。
        //
        //    write_mtx_ 是 shared_ptr<recursive_mutex>，
        //    指向的对象本身非 const，所以 const 方法里也能加锁。
        std::unique_lock<std::recursive_mutex> lk(*write_mtx_, std::defer_lock);
        if (detached_.load(std::memory_order_acquire)) {
            lk.lock();
        }
        if (detail::iequals(name, "content-type") && !mime_.empty()) {
            return mime_;
        }
        // ---- O(1) 查找（响应头多的时候）----
        if (use_header_index()) {
            // lower_key() 返回线程局部缓冲的 view ——
            // find() 只是查找，不存 key，所以传 view 是安全的。
            auto it = header_index_.find(lower_key(name));
            if (it == header_index_.end()) return {};
            return headers_[it->second].second;
        }
        for (auto& [key, value] : headers_) {
            if (detail::iequals(key, name)) return value;
        }
        return {};
    }

    // 读取响应头（get_header() 的转发）
    //
    // ⚠️ header() 是**推荐用法** —— Express / Gin / FastAPI 都是这个名字，
    //    迁移过来不用改。
    //    get_header() 是显式版本（读起来更强调「读」），完全等价。
    [[nodiscard]] std::string_view header(std::string_view name) const {
        return get_header(name);
    }

    // 响应头是否存在
    [[nodiscard]] bool has_header(std::string_view name) const {
        return !get_header(name).empty();
    }

    // Content-Type 快捷访问
    //
    // 和 header("content-type") 等价，但更直观。
    // 没设置过就是空字符串。
    [[nodiscard]] std::string_view content_type() const noexcept { return mime_; }

    // ---- 发送响应 ----
    //
    // 注意：这组方法**返回 Res&**，所以可以链式调用：
    //
    //   res.status(201).header("x-id", "42").text("ok");
    //
    // （以前它们返回 void，需要另有一套 text_() / json_() 才能链式。
    //   现在统一了 —— 忽略返回值的老代码完全不受影响。）
    Res& text(std::string_view body) {
        type(mime::TEXT);
        send_raw(body);
        return *this;
    }

    Res& html(std::string_view body) {
        type(mime::HTML);
        send_raw(body);
        return *this;
    }

    Res& json_raw(std::string_view raw) {
        type(mime::JSON);
        send_raw(raw);
        return *this;
    }

    // 任意对象 -> JSON（C++26 反射 / ADL）
    template <typename T>
    Res& json(const T& obj) {
        type(mime::JSON);
        send_raw(detail::to_json(obj));
        return *this;
    }

    Res& bytes(std::string_view data, std::string_view m = mime::OCTET) {
        type(m);
        send_raw(data);
        return *this;
    }

    Res& send() {
        type(mime::TEXT);
        send_raw("");
        return *this;
    }

    // =======================================================================
    // 常用状态码快捷方式
    //
    // 这些直接生成标准响应，省掉「设状态码 + 写 body」两步：
    //
    //   res.success(data);              // 200 + envelope
    //   res.created();                  // 201（纯文本）
    //   res.no_content();               // 204（无 body）
    //   res.bad_request("参数错误");     // 400
    //   res.not_found();                // 404
    //   res.unauthorized();             // 401
    //   res.forbidden();                // 403
    //   res.not_implemented();          // 501
    //   res.internal_error();           // 500
    //
    // ⚠️ 错误类统一返回 **envelope**：
    //   {"ok":false,"error":{"code":"NOT_FOUND","message":"not found","status":404}}
    //
    // ⚠️ 成功类分两种：
    //
    //   * res.success(data) —— **envelope**（{"ok":true,"data":...}）
    //       用于结构化数据。客户端能用同一套代码处理成功和失败。
    //
    //   * res.created() / res.accepted() —— **text/plain**
    //       纯文本快捷回复。纯文本用 envelope 没意义。
    //
    //   * 想发纯文本 200？用 res.text("...")（默认 200）。
    //       刻意**不提供** res.ok() —— "ok" 这个词和 envelope 里的
    //       "ok":true 撞车，容易让人以为是 envelope 成功响应。
    // =======================================================================

    // 200 + envelope
    //
    //   res.success(User{42, "bob"});
    //   → {"ok":true,"data":{"id":42,"name":"bob"}}
    //
    // T 必须能 to_json。
    template <typename T>
    Res& success(const T& data) {
        type(mime::JSON);
        send_raw(detail::build_ok_envelope(data));
        return *this;
    }

    // 200 + envelope（无 data 字段）
    //
    //   res.success();
    //   → {"ok":true}
    Res& success() {
        type(mime::JSON);
        send_raw(detail::build_ok_envelope());
        return *this;
    }

    // 201/202：状态码 + 可选文本 body
    //
    // 三者行为完全一致（body 为空时只改状态码），只是状态码不同，
    // 所以共用一个私有实现。
    Res& created(std::string_view body = "") { return status_with_text(status::CREATED, body); }
    Res& accepted(std::string_view body = "") { return status_with_text(status::ACCEPTED, body); }

    // 204 No Content（不带 body）
    Res& no_content() {
        status_ = status::NO_CONTENT;
        return *this;
    }

    // 400 Bad Request
    Res& bad_request(std::string_view msg = "bad request") {
        return fail(status::BAD_REQUEST, msg);
    }

    // 401 Unauthorized
    Res& unauthorized(std::string_view msg = "unauthorized") {
        return fail(status::UNAUTHORIZED, msg);
    }

    // 403 Forbidden
    Res& forbidden(std::string_view msg = "forbidden") {
        return fail(status::FORBIDDEN, msg);
    }

    // 404 Not Found
    Res& not_found(std::string_view msg = "not found") {
        return fail(status::NOT_FOUND, msg);
    }

    // 405 Method Not Allowed
    Res& method_not_allowed(std::string_view msg = "method not allowed") {
        return fail(status::METHOD_NOT_ALLOWED, msg);
    }

    // 406 Not Acceptable
    Res& not_acceptable(std::string_view msg = "not acceptable") {
        return fail(status::NOT_ACCEPTABLE, msg);
    }

    // 408 Request Timeout
    Res& request_timeout(std::string_view msg = "request timeout") {
        return fail(status::REQUEST_TIMEOUT, msg);
    }

    // 409 Conflict
    Res& conflict(std::string_view msg = "conflict") {
        return fail(status::CONFLICT, msg);
    }

    // 410 Gone
    Res& gone(std::string_view msg = "gone") {
        return fail(status::GONE, msg);
    }

    // 413 Payload Too Large
    Res& payload_too_large(std::string_view msg = "payload too large") {
        return fail(status::PAYLOAD_TOO_LARGE, msg);
    }

    // 414 URI Too Long
    Res& uri_too_long(std::string_view msg = "uri too long") {
        return fail(status::URI_TOO_LONG, msg);
    }

    // 415 Unsupported Media Type
    Res& unsupported_media_type(std::string_view msg = "unsupported media type") {
        return fail(status::UNSUPPORTED_MEDIA_TYPE, msg);
    }

    // 416 Range Not Satisfiable
    Res& range_not_satisfiable(std::string_view msg = "range not satisfiable") {
        return fail(status::RANGE_NOT_SATISFIABLE, msg);
    }

    // 417 Expectation Failed
    Res& expectation_failed(std::string_view msg = "expectation failed") {
        return fail(status::EXPECTATION_FAILED, msg);
    }

    // 422 Unprocessable Entity（语义不合法 —— 校验失败常用）
    Res& unprocessable_entity(std::string_view msg = "unprocessable entity") {
        return fail(status::UNPROCESSABLE_ENTITY, msg);
    }

    // 429 Too Many Requests
    Res& too_many_requests(std::string_view msg = "too many requests") {
        return fail(status::TOO_MANY_REQUESTS, msg);
    }

    // 431 Request Header Fields Too Large
    Res& header_fields_too_large(std::string_view msg = "request header fields too large") {
        return fail(status::REQUEST_HEADER_FIELDS_TOO_LARGE, msg);
    }

    // 500 Internal Server Error
    Res& internal_error(std::string_view msg = "internal server error") {
        return fail(status::INTERNAL_SERVER_ERROR, msg);
    }

    // 501 Not Implemented
    Res& not_implemented(std::string_view msg = "not implemented") {
        return fail(status::NOT_IMPLEMENTED, msg);
    }

    // 503 Service Unavailable
    Res& service_unavailable(std::string_view msg = "service unavailable") {
        return fail(status::SERVICE_UNAVAILABLE, msg);
    }

    // =======================================================================
    // 错误响应（统一 envelope 格式）
    //
    // 框架**所有**错误响应都用同一个形状：
    //
    //   {
    //     "ok": false,
    //     "error": {
    //       "code": "NOT_FOUND",        // 机器可读
    //       "message": "not found",     // 人读
    //       "status": 404,              // HTTP 状态码
    //       "details": [...]            // 可选
    //     }
    //   }
    //
    // 和成功响应的形状对称：
    //
    //   { "ok": true, "data": <业务数据> }
    //
    // 这样客户端可以用**同一套代码**处理所有响应：
    //   body = JSON.parse(res.body)
    //   if (!body.ok) { showError(body.error.message) }
    //   else { render(body.data) }
    //
    // ⚠️ 这是 breaking change：
    //    旧格式 {"error":"msg"} 不再出现。
    // =======================================================================

    // 结构化错误（推荐）
    //
    //   res.fail(Err::not_found("USER_NOT_FOUND", "用户不存在"));
    //
    // ApiError 里带 details 时，错误对象里会多一个 "details" 字段。
    Res& fail(const ApiError& e) {
        status(e.status());
        type(mime::JSON);
        send_raw(detail::build_error_envelope(e));
        return *this;
    }

    // 便捷重载：状态码 + 错误码 + 消息
    Res& fail(int st, std::string_view code, std::string_view msg) {
        return fail(ApiError(st, std::string(code), std::string(msg)));
    }

    // 便捷重载：状态码 + 消息（错误码自动派生）
    Res& fail(int st, std::string_view msg) {
        return fail(Err::make(st, std::string(msg)));
    }

    // 统一错误响应（旧 API 的 envelope 版本）
    //
    //   res.fail(400, "参数错误")
    //   → {"ok":false,"error":{"code":"BAD_REQUEST","message":"参数错误","status":400}}
    //
    // ---- 流式响应 ----
    //
    // 注意：客户端断开后不要再写，否则 uWS 的 cork 缓冲区
    // 会跨事件循环保留 -> uWS std::terminate()。
    void write(std::string_view chunk) {
        // ⚠️ r_ 可能为 null：
        //    detach() 之后所有权被移走，源对象的 r_ 被置空；
        //    对源对象再调 write() 就是空指针解引用（实测：段错误）。
        //    这里当成「已经发过了」静默忽略。
        if (!r_) return;
        if (aborted()) return;
        // ⚠️ 跨线程写保护：
        //    detach() 之后 Res 可能被多个业务线程共享
        //    （比如「后台任务 + SSE 推送」同时写）。
        //    uWS 的 cork 缓冲区不是线程安全的 ——
        //    两个线程同时 r_->write() 会让 cork 缓冲错乱。
        //
        //    正常路径（不 detach）不加锁 —— 那是最热路径，
        //    加锁会白白引入 contention（ uncontended mutex 很便宜，
        //    但仍然是一次原子操作 + 可能的缓存行竞争）。
        //
        //    用 try_lock 失败就退化成「本次跳过」？不行 ——
        //    那样会丢数据。必须阻塞等待。
        std::unique_lock<std::recursive_mutex> lk(*write_mtx_, std::defer_lock);
        if (detached_.load(std::memory_order_acquire)) {
            lk.lock();
        }
        // ensure_headers() 内部会置 sent_ = true ——
        // 标记「响应已经开始输出」。
        //
        // 这很重要：流式响应一旦写出第一个 chunk，响应就**已经出去了**。
        // 这时候 Server 的「延迟模式收尾」（flush_deferred）不能再调
        // r_->end()，否则会把流提前关掉（客户端看不到后续数据）。
        //
        // 对照 send_raw()：它在延迟模式下只缓存不写，
        // 所以 flush_deferred 负责最终发出 —— 那里 sent_ 不会被提前置位。
        ensure_headers();
        // HEAD 请求不发送 body
        if (is_head_request_) return;
        r_->write(chunk);
    }

    void end_stream() {
        // ⚠️ r_ 可能为 null（detach() 之后所有权已被移走）——
        //    空指针解引用会段错误。这里静默忽略。
        if (!r_) return;
        if (aborted()) return;
        std::unique_lock<std::recursive_mutex> lk(*write_mtx_, std::defer_lock);
        if (detached_.load(std::memory_order_acquire)) {
            lk.lock();
        }
        ensure_headers();
        r_->end();
        // 装上 keep-alive 空闲超时（防 Slowloris）
        arm_keep_alive_timeout();
        // ensure_headers() 已经置了 sent_ —— 收尾阶段不会再 end() 一次
    }

    // ---- Server-Sent Events（SSE）----
    //
    //   srv.get("/events", [](const Req&, Res& res) {
    //       auto sse = res.sse();
    //       sse->send("hello");
    //   });
    //
    // 返回的会话对象可以搬到别的线程去推送（内部有锁）。
    std::unique_ptr<SseSession> sse(
        std::chrono::milliseconds retry_default = std::chrono::milliseconds(0)) {
        if (!r_) return nullptr;
        // CAS：只有一个线程能拿到「开始 SSE」的资格。
        // 如果已经有线程写过了（sent_ == true），返回 nullptr ——
        // 否则会往同一个 socket 写两套响应头（彻底损坏的响应）。
        bool expected = false;
        if (!sent_.compare_exchange_strong(expected, true,
                                         std::memory_order_release,
                                         std::memory_order_relaxed)) {
            return nullptr;
        }
        if (aborted()) return nullptr;
        // 把用户设置的自定义响应头一起交给 SseSession ——
        // SSE 的头是直接写 socket 的（不走 Res 的 headers_），
        // 所以必须在这里传过去，否则 res.header(...) 设的头会丢。
        std::vector<SseSession::ExtraHeader> extra;
        extra.reserve(headers_.size() + 1);
        for (auto& [k, v] : headers_) {
            extra.emplace_back(k, v);
        }
        // Content-Type 特殊：它存在 mime_ 里（header() / type() 都写这里）。
        //
        // mime_ 为空 -> 用户没设过 -> SseSession 用默认值
        // （text/event-stream）。
        // mime_ 非空 -> 用户设过 -> 放进 extra，SseSession 会跳过默认值，
        // 只发用户的那个（不会发两个 Content-Type）。
        if (!mime_.empty()) {
            extra.emplace_back("Content-Type", std::string(mime_));
        }
        // 把 Res 的写锁共享给 SseSession ——
        // 这样 SSE 的 send() 和 Res 的其他写路径（write / end_stream / send_raw）
        // 写同一个 socket 时会被串行化，不会破坏 uWS 的 cork 缓冲。
        //
        // ⚠️ 注意锁顺序：
        //    这里持有 write_mtx_，SseSession 构造函数内部又拿它 ——
        //    所以必须用 recursive_mutex（同线程重复加锁），
        //    普通 mutex 在这里会死锁。
        //
        // ⚠️ 传的是 shared_ptr（不是 &write_mtx_）：
        //    SseSession 会活得比 Res 久（SSE 是跨请求的），
        //    锁必须双方共同持有，否则 Res 一析构锁就没了。
        std::unique_lock<std::recursive_mutex> lk(*write_mtx_, std::defer_lock);
        if (detached_.load(std::memory_order_acquire)) {
            lk.lock();
        }
        auto session = std::make_unique<SseSession>(r_, retry_default, &extra,
                                                    write_mtx_,
                                                    defer_hook_,
                                                    defer_critical_hook_);
        // 客户端断开时：
        //   1. 置位标志，让推送方知道要停
        //   2. **把 socket 指针置空** —— 这是防 use-after-free 的关键
        //
        // ⚠️ 必须用 on_abort()（它内部处理了「已经断开」的情况），
        //    不能直接往 callbacks 里 push_back：
        //
        //   * on_abort() 会加锁（callbacks 和 onAborted 的读取端同步）
        //   * on_abort() 还会检查「是不是**已经**断开了」——
        //     如果断了，就**当场**执行回调。
        //     否则这个回调会进到一个**永远不会被触发**的列表里
        //     （uWS 的 onAborted 只触发一次）——
        //     于是 SSE 推送方永远不知道客户端已经走了，
        //     继续往一个已死的 socket 写。
        //
        //   直接 push_back 的老写法还有第二个问题：
        //   读端（onAborted）加锁了、写端没加锁 -> 数据竞争
        //   -> vector 扩容时可能被读到半成品 -> 崩溃。
        //
        // ⚠️ 回调捕获的是 **IoState**（不是 session 本身）：
        //    断开回调可能比 session 活得久（session 被 move 到调用方手里了，
        //    甚至已经被销毁），所以回调不能依赖 session 的生命周期。
        //    IoState 里装着「socket 指针 + 保护它的锁」，
        //    回调可以直接「拿锁 -> 置空指针」。
        //
        //    这一步是防 use-after-free 的**关键**：
        //    uWS 关闭 socket 的顺序是
        //        onAborted() -> ~HttpResponseData() -> 释放 socket 内存
        //    如果别的线程（hub 广播）正好在这之间写 socket，
        //    就是往已释放内存里写。
        //    有了 io_->mtx，「判空 + 写」和「置空」严格互斥，
        //    不可能交错。
        if (abort_state_) {
            auto flag = std::make_shared<std::atomic<bool>>(false);
            auto io = session->io_state();
            on_abort([flag, io]() {
                flag->store(true, std::memory_order_release);
                if (io) {
                    // ⚠️ **先置原子标志**（见 IoState::dead 的说明）——
                    //    这个回调跑在**事件循环线程**上，
                    //    绝不能在这里阻塞（广播线程可能正持有 io->mtx
                    //    卡在一次阻塞式 socket 写里）。
                    io->dead.store(true, std::memory_order_release);
                    // 再尽力把指针置空（拿不到锁就算了 ——
                    // dead 标志已经让写方停下来了）。
                    std::unique_lock<std::mutex> io_lk(io->mtx, std::try_to_lock);
                    if (io_lk.owns_lock()) {
                        io->res = nullptr;
                    }
                }
            });
            session->bind_abort_flag(flag);
        }

        // ---- 登记到「存活探测」名单 ----
        //
        // uWS 不会通知「客户端断开」（onAborted 只在服务器自己关闭
        // socket 时触发）。所以 SSE 必须自己定期探测：
        //
        //   探测线程（事件循环线程）往 socket 写一个心跳：
        //       写成功 -> 客户端还在
        //       写失败 -> 客户端已经走了 -> 触发断开回调链
        //                 （订阅者摘除、socket 指针置空、推送停止）
        //
        // ⚠️ 探测钩子只在「Server 注入了」时才有。
        //    独立使用 Res::sse()（没有 Server）时没有探测 ——
        //    那种场景下用户可以自己用 session->heartbeat() 检查。
        if (sse_probe_hook_) {
            // on_disconnect 走「手动触发 on_abort 回调链」：
            //   它会执行**所有**已注册的 on_abort 回调 ——
            //   包括上面那个「置位 socket 指针」的，
            //   以及用户自己注册的那些。
            //
            // ⚠️ 捕获 abort_state_（shared_ptr）而不是 this（Res）——
            //    Res 是请求级对象，handler 返回就没了；
            //    abort_state_ 活得比 Res 久（shared_ptr）。
            session->setup_probe_entry([state = abort_state_]() {
                if (!state) return;
                // ⚠️ 和 uWS 的 onAborted 回调走**完全相同**的协议 ——
                //    见 AbortState::drain_callbacks()。
                //
                //   两条路径（uWS 的 onAborted / 我们的存活探测）
                //   可能同时触发「断开」——
                //   必须保证：
                //     * 回调**只执行一次**（不能两条路径各跑一遍）
                //     * 回调**不丢**（注册和触发之间不能有空隙）
                state->drain_callbacks();
            });
            sse_probe_hook_(session.get());
        }
        return session;
    }

    // ---- Content Provider（内容提供者）----
    //
    //   res.content_provider(total_size, [](size_t offset, size_t len, auto& sink) {
    //       std::string data = make_data(offset, len);
    //       sink.write(data.data(), data.size());
    //   });
    //
    // 回调签名是 size_t offset, size_t len, DataSink& sink
    // 支持 Range 请求（自动变成 206 + Content-Range）。
    //
    // 返回值：是否成功发送（false 表示响应已发出，跳过）
    template <typename Provider>
    [[nodiscard]] bool content_provider(size_t total_size, Provider&& provider,
                          std::string_view content_type = mime::OCTET) {
        if (!r_) return false;
        if (aborted()) { sent_.store(true, std::memory_order_release); return false; }

        // 跨线程写保护（只在 detach 之后才有并发可能）。
        // content_provider 直接操作 socket（writeStatus / beginWrite / end），
        // 必须和其他写路径（write / end_stream / send_raw）串行化。
        std::unique_lock<std::recursive_mutex> lk(*write_mtx_, std::defer_lock);
        if (detached_.load(std::memory_order_acquire)) {
            lk.lock();
        }
        if (sent_.load(std::memory_order_acquire)) return false;

        // 内容是流式产生的，没法缓存，所以延迟模式不支持
        type(content_type);
        // CAS 抢占「发送权」：如果别的线程在这期间已经开始了响应，
        // 就直接放弃（否则会写出两个状态行）。
        bool expected = false;
        if (!sent_.compare_exchange_strong(expected, true,
                                         std::memory_order_release,
                                         std::memory_order_relaxed)) {
            return false;
        }

        uWS::HttpResponse<false>* raw = r_;
        std::string range_hdr(req_range_header_);

        // 解析 Range
        detail::ByteRange br = detail::parse_range(range_hdr, total_size);
        size_t offset = 0;
        size_t length = total_size;
        bool partial = false;

        if (!range_hdr.empty()) {
            if (!br.valid) {
                // Range 头存在但不可满足 -> 416
                //
                // ⚠️ 统一 envelope 格式（和所有其他错误一样）。
                //    以前这里是空 body。
                detail::write_range_not_satisfiable(raw, total_size);
                return true;
            }
            offset = br.offset;
            length = br.length;
            partial = true;
        }

        raw->writeStatus(partial ? "206 Partial Content" : "200 OK");
        raw->writeHeader("Accept-Ranges", "bytes");
        if (partial) {
            raw->writeHeader("Content-Range",
                             detail::make_content_range(br, total_size));
        }
        if (!mime_.empty()) {
            raw->writeHeader("Content-Type", mime_);
        }

        // HEAD 请求：只发头，不发 body
        if (is_head_request_) {
            raw->endWithoutBody(length);
            return true;
        }

        // 注意：走 chunked 传输，不能手动写 Content-Length
        // （uWS 的 beginWrite() 会写 Transfer-Encoding: chunked）
        raw->beginWrite();

        // 调用 provider 把数据写进去
        //
        // provider 的契约是「给我 offset 和还差多少字节，你把能给的都写进 sink」。
        // 如果 provider 一次只给一部分（比如分页读文件），
        // 这里会循环调用，直到写满 length 或者 provider 不再产出。
        detail::DataSink sink(raw);
        size_t written = 0;
        // 单次调用最多给 1MB，防止 provider 一次要太多内存
        constexpr size_t kMaxChunk = 1024 * 1024;
        while (written < length) {
            size_t want = std::min(length - written, kMaxChunk);
            size_t before = sink.bytes_written();
            provider(offset + written, want, sink);
            size_t after = sink.bytes_written();
            if (after == before) break;   // provider 没产出数据 -> 结束
            written += after - before;
        }
        raw->end();
        return true;
    }

    // ---- 文件流式发送 ----
    //
    //   res.file("movie.mp4");                 完整文件（支持 Range）
    //   res.file("movie.mp4", 1000, 2000);     指定区间
    //
    // 特性：
    //   * Range 请求 -> 206 Partial Content + Content-Range
    //   * Range 不可满足 -> 416 Range Not Satisfiable
    //   * If-None-Match 命中 -> 304 Not Modified
    //   * 分块读取，不会把整个文件读进内存
    //
    // ⚠️ 返回 false 表示「没发出去」（文件不存在 / 客户端已断开 / 已被发送过）。
    //    忽略返回值的话，调用方会以为文件已经发出去了。
    // content_encoding 非空时作为 Content-Encoding 头发出（预压缩文件用，
    //   如 .gz/.br 变体），content_type_override 非空时覆盖按扩展名推断的
    //   Content-Type（预压缩文件的扩展名是 .gz/.br，真实类型在被压缩文件上）。
    [[nodiscard]] bool file(const std::filesystem::path& path,
              std::optional<size_t> offset = std::nullopt,
              std::optional<size_t> length = std::nullopt,
              std::string_view content_encoding = {},
              std::string_view content_type_override = {}) {
        if (!r_) return false;
        if (aborted()) { sent_.store(true, std::memory_order_release); return false; }

        // 跨线程写保护（只在 detach 之后才有并发可能）。
        // file() 直接操作 socket（writeStatus / beginWrite / end），
        // 必须和其他写路径（write / end_stream / send_raw / content_provider）
        // 串行化，否则两个线程同时写会破坏 cork 缓冲。
        std::unique_lock<std::recursive_mutex> lk(*write_mtx_, std::defer_lock);
        if (detached_.load(std::memory_order_acquire)) {
            lk.lock();
        }
        if (sent_.load(std::memory_order_acquire)) return false;

        std::error_code ec;
        if (!std::filesystem::is_regular_file(path, ec) || ec) {
            fail(status::NOT_FOUND, "not found");
            return false;
        }

        uintmax_t total_size = 0;
        std::string etag = detail::file_etag(path, total_size);
        if (ec) {
            fail(status::NOT_FOUND, "not found");
            return false;
        }

        // ---- 304 Not Modified ----
        if (!etag.empty() && detail::if_none_match(req_if_none_match_, etag)) {
            status(status::NOT_MODIFIED);
            header("ETag", etag);
            header("Accept-Ranges", "bytes");
            send();
            return true;
        }

        // ---- 确定要发送的范围 ----
        detail::ByteRange range;
        bool partial = false;

        if (offset.has_value()) {
            size_t off = *offset;
            if (off > total_size) off = static_cast<size_t>(total_size);
            range.offset = off;
            range.length = length.value_or(static_cast<size_t>(total_size) - off);
            if (range.offset + range.length > total_size) {
                range.length = static_cast<size_t>(total_size) - range.offset;
            }
            range.valid = true;
            partial = true;
        } else if (!req_range_header_.empty() &&
                   detail::if_range_ok(req_if_range_, etag)) {
            range = detail::parse_range(req_range_header_, total_size);
            if (!range.valid) {
                // Range 不可满足 -> 416
                //
                // 先 CAS 抢占发送权，再写响应 —— 否则 finalize() 收尾时
                // 会因为 sent_ 还是 false 又 end() 一次（双响应）。
                bool expected416 = false;
                if (!sent_.compare_exchange_strong(expected416, true,
                                                  std::memory_order_release,
                                                  std::memory_order_relaxed)) {
                    return false;
                }
                uWS::HttpResponse<false>* raw = r_;
                detail::write_range_not_satisfiable(raw, total_size);
                return true;
            }
            partial = true;
        } else {
            range.offset = 0;
            range.length = static_cast<size_t>(total_size);
        }

        size_t off = range.offset;
        size_t len = range.length;

        // ---- 响应头 ----
        //
        // CAS 抢占「发送权」：如果别的线程已经开始了响应，放弃 ——
        // 否则会写出两个状态行。
        bool expected = false;
        if (!sent_.compare_exchange_strong(expected, true,
                                         std::memory_order_release,
                                         std::memory_order_relaxed)) {
            return false;
        }
        uWS::HttpResponse<false>* raw = r_;

        raw->writeStatus(partial ? "206 Partial Content" : "200 OK");
        raw->writeHeader("Content-Type",
                         content_type_override.empty()
                             ? std::string(detail::mime_of(path))
                             : std::string(content_type_override));
        if (!content_encoding.empty())
            raw->writeHeader("Content-Encoding", content_encoding);
        // 用户在调用 file() 前设置的头（如 Cache-Control / Vary）也要发出：
        // 以前 file() 直接写 raw 头，Res 里攒的头会被丢弃。
        for (auto& [k, v] : headers_) {
            // 框架自己要写的头不能让用户先设的版本重复发出（重复 ETag 等会让缓存判定出错）
            if (!detail::iequals(k, "content-type") &&
                !detail::iequals(k, "content-encoding") &&
                !detail::iequals(k, "etag") &&
                !detail::iequals(k, "accept-ranges") &&
                !detail::iequals(k, "content-range") &&
                !detail::iequals(k, "content-length"))
                raw->writeHeader(k, v);
        }
        if (!etag.empty()) raw->writeHeader("ETag", etag);
        raw->writeHeader("Accept-Ranges", "bytes");
        if (partial) {
            raw->writeHeader("Content-Range",
                             detail::make_content_range(range, total_size));
        }

        // HEAD 请求：只发头，不发 body
        //
        // endWithoutBody(len) 让 uWS 自己写 Content-Length: len，
        // 这样客户端拿到的长度和 GET 时一致（RFC 7231 要求）。
        if (is_head_request_) {
            raw->endWithoutBody(len);
            return true;
        }

        // GET：走 chunked 分块传输。
        //
        // 注意：这里**不能**手动写 Content-Length ——
        //   uWS 的 beginWrite() 会写 "Transfer-Encoding: chunked"，
        //   两个头同时出现是无效的 HTTP。
        //   长度信息由 Content-Range（部分响应时）承载。

        // ---- 分块读文件并流式发送 ----
        std::ifstream ifs(path, std::ios::binary);
        if (!ifs) {
            fail(status::NOT_FOUND, "not found");
            return false;
        }
        ifs.seekg(static_cast<std::streamoff>(off), std::ios::beg);

        constexpr size_t kChunk = 64 * 1024;
        std::string buf;
        buf.resize(kChunk);

        raw->beginWrite();
        size_t remaining = len;
        while (remaining > 0) {
            size_t want = std::min(remaining, kChunk);
            ifs.read(buf.data(), static_cast<std::streamsize>(want));
            size_t got = static_cast<size_t>(ifs.gcount());
            if (got == 0) break;
            raw->write(std::string_view(buf.data(), got));
            remaining -= got;
        }
        raw->end();
        return true;
    }

    uWS::HttpResponse<false>* raw() const { return r_; }

    // ---- 客户端信息 ----
    [[nodiscard]] std::string_view remote_ip() const {
        return r_ ? r_->getRemoteAddressAsText() : std::string_view{};
    }
    [[nodiscard]] unsigned int remote_port() const noexcept {
        return r_ ? r_->getRemotePort() : 0;
    }

    // ---- 底层 socket 句柄（用于自己实现心跳 / 断线探测）----
    //
    // 返回的是**原生** socket 句柄（Windows 上是 SOCKET，
    // POSIX 上是 int fd），可以直接交给 select()/poll()/WSAPoll()。
    //
    // ⚠️ 用途很特殊，但绕不开：
    //
    //   uWS 的 HTTP 层**不会**通知「客户端断开」——
    //   onAborted 只在**服务器自己**关闭 socket 时才触发。
    //   而客户端断开时（FIN / RST），uWS 那边没有任何回调。
    //
    //   后果：SSE / 长连接场景下，服务端会一直以为客户端还在，
    //   订阅者永远摘不掉（内存泄漏），推送也白做。
    //
    //   所以 SSE 需要**自己**轮询这个句柄：
    //   收到 FIN 时 socket 变成可读，recv() 返回 0 —— 那就是「对端走了」。
    //
    // ⚠️ 约束：
    //   * 句柄在 Res / SseSession 存活期间有效
    //   * **不要**用它做别的操作（关掉它会破坏 uWS 的状态机）
    //   * 线程安全：句柄本身可以跨线程用，但**不要**和 uWS 的写路径并发 recv
    [[nodiscard]] int native_handle() const noexcept {
        return r_ ? static_cast<int>(reinterpret_cast<std::uintptr_t>(
                        us_socket_get_native_handle(
                            0, reinterpret_cast<us_socket_t*>(r_))))
                  : -1;
    }

    // ---- 延迟响应（供中间件链使用）----
    //
    // 打开后，text()/json()/error() 等只把响应缓存起来，
    // 不立刻写到 socket。整条链退栈后由 Server 统一发出。
    //
    // 用途：让 Around 切面在 next() 返回后仍能修改响应头 / 状态码。
    //   （否则 handler 里 res.json() 一写，切面的后置逻辑就来不及了）
    //
    // 一般不需要手动调用 —— Server 在有中间件/切面时会自动开启。
    void enable_deferred() {
        deferred_.store(true, std::memory_order_release);
    }

    [[nodiscard]] bool deferred_pending() const noexcept {
        return deferred_.load(std::memory_order_acquire) && deferred_sent_.load(std::memory_order_acquire);
    }

    // 响应是否已经写出（用于流式路由判断「handler 是否已经回了响应」）
    [[nodiscard]] bool responded() const noexcept {
        if (sent_.load(std::memory_order_acquire)) return true;
        // 延迟模式下，deferred_sent_ 表示「内容已缓存待发出」
        if (deferred_.load(std::memory_order_acquire) && deferred_sent_.load(std::memory_order_acquire)) return true;
        return false;
    }

    // 把缓存的响应真正写出去
    void flush_deferred() {
        if (!deferred_.load(std::memory_order_acquire) || !r_) return;

        // ---- 异步响应不能被 Server 收尾提前冲刷 ----
        // handler 用 res.async() detach 后立即返回，Server 链退栈调用
        // flush_deferred() 时后台任务可能还没写响应。此时直接发会把
        // 空响应发给客户端、真响应被丢弃。detached 且尚无缓存内容时
        // 跳过本次冲刷（保留 deferred 状态），等后台线程写完后由它
        // 再次调用 flush_deferred() 时 deferred_sent_ 已为 true，
        // 正常发出。非 detached 的「仅设头无 body」场景不受影响。
        if (detached_.load(std::memory_order_acquire) &&
            !async_finished_.load(std::memory_order_acquire) &&
            !deferred_sent_.load(std::memory_order_acquire) &&
            !sent_.load(std::memory_order_acquire)) return;

        // ---- 重要：响应已经写出去了（SSE / 流式）就别再 end() ----
        //
        // 什么情况会走到这里？
        //
        //   Server 在有中间件 / 切面 / 后置切面时会开启「延迟模式」，
        //   等整条链退栈后统一调用 flush_deferred()。
        //
        // 但流式接口（SSE、res.write + end_stream）是**即时写出的**：
        //   * res.sse() 已经 beginWrite() 开了 chunked 流
        //   * res.write() 已经把数据写进 socket
        //
        // 这时候再调 r_->end(...) 会：
        //   1. 发一个 0\r\n\r\n —— 相当于「结束响应」
        //   2. 客户端立刻看到流结束，收不到后续推送
        //
        // 表现就是：加了中间件之后 SSE 完全不工作
        //（没加中间件时 need_deferred == false，反而正常 —— 很容易踩坑）。
        //
        // 所以这里必须先判断「响应是不是已经出去了」。
        // sent_ == true 表示用户已经显式写过了（send_raw / sse / write）。
        if (sent_.load(std::memory_order_acquire)) {
            deferred_.store(false, std::memory_order_release);
            deferred_sent_.store(false, std::memory_order_release);
            return;
        }

        // 注意：**不能**要求 deferred_sent_ 才发。
        //
        // 有一种合法的用法：中间件终结了链，只设了状态码和响应头，
        // 没有写 body —— 典型就是 CORS 预检：
        //
        //     res.status(204);
        //     res.header("access-control-allow-origin", origin);
        //     return;              // 不调 next()，也不写 body
        //
        // 这时候 deferred_sent_ 是 false（没走过 send_raw），
        // 但响应**必须**发出去 —— 否则连接会一直挂着。
        //
        // 所以这里只要进入延迟模式就发：body 可能是空的，但头要齐。
        deferred_.store(false, std::memory_order_release);
        deferred_sent_.store(false, std::memory_order_release);
        ensure_headers();
        // HEAD 请求：只发头，不发 body
        if (is_head_request_) {
            r_->end({}, close_after_response_);
            if (!close_after_response_) arm_keep_alive_timeout();
            return;
        }
        r_->end(deferred_body_, close_after_response_);
        if (!close_after_response_) arm_keep_alive_timeout();
    }

private:
    // 设置 Content-Type。
    //
    // mime_ 是 string_view，如果直接指向调用方的临时对象（比如
    // res.header("content-type", std::string("text/plain"))），
    // 临时销毁后就悬垂了。
    //
    // 所以：字符串字面量（mime::TEXT 这种 constexpr）直接存 view；
    // 其他情况拷贝到 owned_mime_ 里，让 view 指向它。
    void set_mime(std::string_view m) {
        // 常见情况：静态字面量（长度小且以 ';' 或已知的 MIME 结尾），
        // 直接存 view 即可（调用方保证生命周期，比如 mime::TEXT）。
        // 但我们无法区分「字面量」和「临时对象」，
        // 所以统一拷贝一份 —— 一次小分配，换来绝对不会悬垂。
        owned_mime_.assign(m);
        mime_ = owned_mime_;
    }

    // ---- keep-alive 空闲超时 ----
    //
    // uWS 在每次请求解析完后会调 `us_socket_timeout(s, 0)` ——
    // 也就是**彻底关闭**空闲超时（0 -> s->timeout = 255 = 永不超时）。
    // 然后它就无限期等下一个请求。
    //
    // 这是个 Slowloris 攻击面：
    //   客户端发一个**合法**的请求头，然后什么都不做。
    //   服务端认为这是个正常的 keep-alive 连接，一直留着。
    //   攻击者可以挂住成千上万个连接，耗尽 fd 和内存。
    //
    // 这里在响应发完后**重新装上**超时：
    //   us_socket_timeout(s, N) 让 socket 在 N 秒内没有新数据就断开。
    //
    // 关于粒度：uSockets 的超时是 4 秒一档（见 us_socket_timeout 实现：
    //   ((seconds + 3) >> 2)），所以实际超时是「向上取整到 4 秒的倍数」。
    //   10 秒 -> 12 秒。这是 uSockets 的硬限制，改不了。
    //
    // keep_alive_timeout_sec_ == 0 表示不设超时（保持 uWS 原生行为）。
    void arm_keep_alive_timeout() {
        if (!r_ || keep_alive_timeout_sec_ <= 0) return;
        // HttpResponse 继承自 AsyncSocket，而 AsyncSocket 就是 us_socket_t ——
        // uWS 内部自己也是这么转的（见 HttpResponse.h 的 internalEnd）。
        us_socket_timeout(0, reinterpret_cast<us_socket_t*>(r_),
                          static_cast<unsigned int>(keep_alive_timeout_sec_));
    }

    // keep-alive 空闲超时（秒）。0 = 不限制。
    //
    // 由 Server 在分发时注入。0 表示沿用 uWS 的默认行为（永不超时）。
    int keep_alive_timeout_sec_ = 0;

    // 移动之后 owned_headers_ 里的 string 可能换了地址，
    // 重新把 headers_ 的 view 指回新的数据。
    void reindex_headers() {
        headers_.clear();
        headers_.reserve(owned_headers_.size());
        for (auto& [k, v] : owned_headers_) {
            headers_.emplace_back(k, v);
        }
        // 索引里的下标没变（owned_headers_ 的顺序没变），
        // 但 key 是小写字符串 —— 移动后字符串换了地址，
        // unordered_map 的 key 是**拷贝**，所以不用动。
        // （unordered_map<string, size_t> 存的是值拷贝，不是 view。）
    }

    // ---- 响应头 O(1) 索引 ----
    //
    // 为什么要索引：
    //   典型的 HTTP 响应有 12-15 个头（CORS、安全头、缓存头...）。
    //   每次 header() 都要线性扫描一遍 + 大小写不敏感比较，
    //   N 个头就是 O(N^2) 次比较。
    //
    // 为什么要有阈值：
    //   绝大多数响应只有 1-3 个头（很多接口就一个 content-type）。
    //   这种规模下建 unordered_map 的成本（一次堆分配 + 哈希计算）
    //   反而**高于**线性扫描（3 次字符串比较）。
    //   所以超过阈值才启用索引。
    //
    // 阈值 8 的依据：
    //   线性扫描 8 个头 = 8 次 iequals（每个约 10-20ns）
    //   = 80-160ns，和一次 unordered_map 查找 + 哈希小写化成本相当。
    //   超过 8 个头，索引开始明显占优。
    static constexpr size_t kHeaderIndexThreshold = 8;

    [[nodiscard]] bool use_header_index() const noexcept {
        return !header_index_.empty();
    }

    // 头数刚超过阈值时建索引（只建一次）
    void maybe_build_header_index() {
        if (!header_index_.empty()) return;
        if (owned_headers_.size() < kHeaderIndexThreshold) return;
        build_header_index();
    }

    void build_header_index() {
        header_index_.clear();
        header_index_.reserve(owned_headers_.size() * 2);
        for (size_t i = 0; i < owned_headers_.size(); ++i) {
            // 重复的 header（add_header 允许重名）-> 索引指向**最后一个**
            // （和线性扫描的「第一个匹配」不同，但 header() 读的是
            //   set-header 覆盖后的值，实践中重名只出现在 add_header，
            //   那里语义就是「都能发出去」，索引只影响读取）
            header_index_.emplace(lower_key(owned_headers_[i].first), i);
        }
    }

    // header 名归一化成小写（用作索引的 key）
    //
    // ⚠️ 返回的是**临时 string 的 view** —— 只在当前完整表达式内有效。
    //
    //    为什么用 thread_local 缓冲而不是返回 std::string：
    //    HTTP 头名几乎都 < 64 字节，走栈上/线程局部缓冲不分配堆内存。
    //
    //    ⚠️ 但这有个坑：**同一个表达式里不能用两次**。
    //       比如 `f(lower_key(a), lower_key(b))` —— 两次调用共享同一个缓冲，
    //       第二次会覆盖第一次的内容，参数求值顺序还不确定。
    //       所以调用方要么只用一次，要么分开写。
    //
    //    用法（本文件里的用法都遵守这条）：
    //       auto it = header_index_.find(lower_key(name));   // 单次
    //       header_index_.emplace(lower_key(key), idx);      // 单次
    static std::string_view lower_key(std::string_view s) {
        // ⚠️ 用 mws::tls::get 而不是 thread_local ——
        //   MinGW-w64 上「thread_local + 非平凡析构」会随机崩溃
        //   （详见 mws_tls.hpp 的说明）。
        auto& buf = mws::tls::get<std::string>();
        buf.assign(s);
        for (auto& c : buf) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        return buf;
    }

    // created()/accepted() 的公共实现：
    // 设状态码，body 非空时以 text/plain 发出。
    Res& status_with_text(int code, std::string_view body) {
        status_ = code;
        if (!body.empty()) {
            type(mime::TEXT);
            send_raw(body);
        }
        return *this;
    }

    void ensure_headers() {
        // ⚠️ r_ 可能为 null（detach() 之后所有权已被移走，
        //    或者 Res 被 move 成了另一个对象）。
        //    没有这个守卫的话下面 r_->writeStatus() 就是空指针解引用。
        if (!r_) return;
        // ---- 并发安全：CAS 保证「只写一次」----
        //
        // detach() 之后 Res 可能被多个业务线程共享。
        // 如果用「先 load 再写」的两步检查，两个线程可能同时看到
        // sent_ == false，然后**都**去写 status 行和响应头 ——
        // 表现是客户端收到两个 HTTP 状态行（响应彻底损坏）。
        //
        // 用 compare_exchange 把「检查 + 置位」合成一个原子操作：
        // 只有一个线程能抢到 false -> true 的转换权，它负责写头；
        // 其他线程看到转换失败，直接返回。
        //
        // 注意：compare_exchange 的「写内存序」用 release ——
        // 保证「写头完成」这个动作对后续 acquire 读 sent_ 的线程可见。
        // 「读内存序」用 relaxed 就够（只需要一个单向的 happens-before）。
        bool expected = false;
        if (!sent_.compare_exchange_strong(expected, true,
                                         std::memory_order_release,
                                         std::memory_order_relaxed)) {
            // 已经有线程写过头了（或者响应已发出）
            return;
        }
        if (aborted()) return;
        r_->writeStatus(detail::status_line(status_));
        for (auto& [k, v] : headers_) {
            r_->writeHeader(k, v);
        }
        if (!mime_.empty()) {
            r_->writeHeader("Content-Type", mime_);
        }
    }

    void send_raw(std::string_view data) {
        if (!r_) return;
        if (aborted()) { sent_.store(true, std::memory_order_release); return; }

        // 跨线程写保护（只在 detach 之后才有并发可能）
        std::unique_lock<std::recursive_mutex> lk(*write_mtx_, std::defer_lock);
        if (detached_.load(std::memory_order_acquire)) {
            lk.lock();
        }

        // ⚠️ sent_ 的检查必须在**锁内**：
        //    detach 之后两个线程可能同时进入 send_raw()，
        //    如果在加锁前检查 sent_，两个线程可能都看到 false，
        //    然后都去写响应（double end）。
        //    放到锁内之后，第二个线程进来时看到的就是 true，直接返回。
        if (sent_.load(std::memory_order_acquire)) return;

        if (deferred_.load(std::memory_order_acquire)) {
            // 延迟模式：先缓存，等整条中间件链退栈后由 Server 统一发出。
            // 这样 Around 切面在 next() 之后还能修改 header（比如 x-elapsed-us）。
            deferred_body_.assign(data);
            deferred_sent_.store(true, std::memory_order_release);
            return;
        }

        ensure_headers();
        // HEAD 请求：只发头，不发 body（但 Content-Length 照常）
        if (is_head_request_) {
            r_->end({}, close_after_response_);
            // 装上 keep-alive 空闲超时（防 Slowloris）
            // 注意：close_after_response_ 时不该装超时 —— 连接马上要关了。
            if (!close_after_response_) arm_keep_alive_timeout();
            return;
        }
        r_->end(data, close_after_response_);
        // 装上 keep-alive 空闲超时（防 Slowloris）
        // 注意：close_after_response_ 时不该装超时 —— 连接马上要关了。
        if (!close_after_response_) arm_keep_alive_timeout();
    }

    void finalize() {
        if (detached_.load(std::memory_order_acquire)) {
            // 已经 detach 出去交给别的线程了，这里不自动结束响应。
            // （由持有者负责在合适的时候调用 text()/write()/end_stream()）
            return;
        }
        if (deferred_.load(std::memory_order_acquire)) {
            // 延迟模式下，链已经退栈但还没发出去 —— 这里兜底发出去。
            //
            // 注意：即使 deferred_sent_ 是 false 也要发 ——
            // 中间件可能只设了状态码和响应头就终结了链（比如 CORS 预检），
            // 这时候响应同样必须发出去，否则连接会一直挂着。
            flush_deferred();
            return;
        }
        if (!sent_.load(std::memory_order_acquire) && r_) {
            // RAII 兜底：用户没调任何发送函数时，返回一个最小响应，
            // 而不是让连接一直挂着（uWS 会 terminate 掉这种请求）。
            //
            // 注意：这里必须走 ensure_headers()，不能只写 status 行 ——
            // 否则 handler 里 res.header("Location", ...) 设置的头会丢失
            // （典型场景：只设状态码 + 响应头，不写 body）。
            ensure_headers();
            r_->end({}, close_after_response_);
            // 装上 keep-alive 空闲超时（防 Slowloris）
            if (!close_after_response_) arm_keep_alive_timeout();
        }
    }

    uWS::HttpResponse<false>* r_ = nullptr;
    // 写操作的互斥锁（只在 detached_ 为 true 时才真正加锁）。
    //
    // uWS 的 cork 缓冲区**不是线程安全的** —— 两个线程同时
    // r_->write() / r_->end() 会让缓冲错乱（表现为响应体乱序或崩溃）。
    //
    // 什么时候需要？
    //   detach() 之后 Res 交给了别的线程。如果那个 Res 又被多个线程共享
    //   （比如「后台任务写结果 + SSE 推送同时进行」），就需要串行化。
    //
    // 什么时候不需要？
    //   正常路径（不 detach）：整个请求都在事件循环线程里处理，
    //   没有并发。加锁只会白白多一次原子操作。
    //   所以用 detached_ 做门控：只在真正需要时加锁。
    //
    // ⚠️ 用 recursive_mutex 而不是 mutex：
    //    有些公开方法在持有锁的情况下会调用其他写路径，比如
    //    file() -> error() -> send_raw()。
    //    普通 mutex 在这里会**死锁**（同线程重复加锁）。
    //    recursive_mutex 允许同线程重复加锁，代价只是一点点计数开销
    //    （而且这条路径只在 detach 之后才会走到）。
    //
    // ⚠️ 用 shared_ptr 而不是直接内嵌：
    //    SSE 会把这把锁**借给 SseSession** 用（SseSession 的写路径
    //    和 Res 的写路径写的是同一个 socket，必须串行化）。
    //    但 SseSession 由 SseHub 持有，生命周期**比 Res 长得多**
    //    （SSE 本来就是要跨请求存活的）。
    //
    //    如果锁是 Res 的普通成员，SseSession 只能存裸指针
    //    `&res.write_mtx_` —— handler 一返回，Res 析构，
    //    那把锁就没了，SseSession 之后写入时锁一把已析构的 mutex
    //    -> 未定义行为（实测：段错误）。
    //
    //    改成 shared_ptr 之后双方各持一份引用计数，
    //    谁先走谁释放，但只要还有人用，锁就一定活着。
    std::shared_ptr<std::recursive_mutex> write_mtx_ =
        std::make_shared<std::recursive_mutex>();
    // 响应是否已经发出。
    //
    // ⚠️ 必须是原子量：detach() 之后 Res 可能被交给业务线程池，
    //    而 uWS 事件循环线程也可能同时在 finalize() 里读它。
    //    普通 bool 的并发读写是数据竞争（UB）。
    //
    // 用 acquire/release 配对：写方（发送路径）用 release，
    // 读方（finalize / sent()）用 acquire ——
    // 保证读到 sent_ == true 时，之前写的响应体内容也可见。
    std::atomic<bool> sent_{false};
    // 是否已经 detach 给后台线程（析构时不再自动结束响应）
    std::atomic<bool> detached_{false};
    // 客户端断开状态（与 uWS 的 onAborted 回调共享生命周期）
    //
    // ⚠️ AbortState 现在是**命名空间级**的结构（不在 Res 里面）——
    //    因为 Req 的 onAborted 回调和 Res 的 SSE 存活探测回调
    //    都要用它的 drain_callbacks()（同一套协议）。
    using AbortState = mws::AbortState;
    std::shared_ptr<AbortState> abort_state_;
    // 默认线程池（Server 在 dispatch 时注入），async() 用它
    ThreadPool* default_pool_ = nullptr;
    // 「事件循环延迟执行」钩子（Server 在 dispatch 时注入）
    //
    // 让跨线程的 socket 写回到事件循环线程上做 ——
    // 详见 set_defer_hook() 的说明。
    std::function<void(std::function<void()>)> defer_hook_;
    // 「关键任务」的延迟执行钩子（Server 在 dispatch 时注入）
    //
    // 见 set_defer_critical_hook() 的说明 ——
    // 关键任务不可丢弃（丢了会导致资源泄漏）。
    std::function<void(std::function<void()>)> defer_critical_hook_;
    // 「SSE 存活探测」注册钩子（Server 在 dispatch 时注入）
    //
    // 见 set_sse_probe_hook() 的说明 ——
    // uWS 不会通知客户端断开，SSE 必须自己定期探测。
    std::function<void(SseSession*)> sse_probe_hook_;
    // 请求的 Range 头（Server 在 dispatch 时注入）
    std::string req_range_header_;
    // 请求的条件头（Server 在 dispatch 时注入）
    std::string req_if_none_match_;
    std::string req_if_range_;
    // 当前请求是不是 HEAD（HEAD 只发头不发 body）
    bool is_head_request_ = false;
    // 请求是否带了 "Expect: 100-continue"
    bool expect_continue_ = false;
    // 是否已经回过 100 Continue / 417
    bool continued_ = false;
    // 响应发完后是否关闭连接
    //
    // 用于拒绝 Expect: 100-continue 的请求 ——
    // uWS 已经抢先回了 100，客户端开始上传了；
    // 我们回 417 之后关连接，客户端才会真的停下来。
    bool close_after_response_ = false;
    int status_ = status::OK;
    std::string_view mime_;
    // mime_ 的实际数据（防止指向临时对象）
    std::string owned_mime_;
    // ---- 延迟响应状态 ----
    //
    // ⚠️ 用原子量：detach() 之后 Res 可能被交给业务线程池，
    //    事件循环线程也可能同时读这些标志。
    std::atomic<bool> deferred_{false};
    std::atomic<bool> deferred_sent_{false};
    // res.async() 的后台任务是否已跑完（跑完后由它把延迟响应排回事件循环冲刷）。
    // Server 收尾时若任务还没完、又没写任何内容，flush 必须跳过——
    // 否则会发出空响应且把真响应吞掉（连接挂死或误回 200 空 body）。
    std::atomic<bool> async_finished_{false};
    // 延迟模式下缓存的响应体。
    //
    // ⚠️ 这个 string **不是线程安全的**。
    //    延迟模式只在「中间件链执行期间」使用 —— 那是在事件循环线程里
    //    同步完成的，detach 出去的 Res 不会走延迟模式
    //    （detach 之前 Server 就已经 flush_deferred 了）。
    std::string deferred_body_;
    // headers_ 里存的是 view，实际数据由 owned_headers_ 持有。
    // 用 deque 而不是 vector：deque 扩容不会移动已有元素，
    // 所以 view 不会因为新增 header 而失效。
    std::vector<std::pair<std::string_view, std::string_view>> headers_;
    std::deque<std::pair<std::string, std::string>> owned_headers_;
    // 响应头 O(1) 索引：小写 header 名 -> owned_headers_ 下标。
    //
    // 只有当 owned_headers_.size() >= kHeaderIndexThreshold 时才非空
    // （见 use_header_index()）。空 map 表示「走线性扫描」。
    //
    // key 是 std::string（值拷贝），不是 view ——
    // 否则 owned_headers_ 里的 string 移动/销毁后索引就悬垂了。
    //
    // 用透明哈希（std::hash<std::string_view>），
    // 这样 find(string_view) 不用构造临时 std::string —— 不分配。
    using TransparentStringHash = detail::TransparentStringHash;
    std::unordered_map<std::string, size_t, TransparentStringHash,
                       std::equal_to<>> header_index_;
};

// ===========================================================================
// 把 Result 转成响应
//
// 框架在 handler 包装层调用它：
//   * 失败 -> res.fail(e)   （统一错误 envelope）
//   * 成功 + T != void -> res.success(value)  （统一成功 envelope）
//   * 成功 + T == void -> 什么也不做（handler 自己写响应）
//
// ⚠️ 放在这里（而不是 mws_result.hpp）是因为它需要 Res 的完整定义，
//    而 mws_result.hpp 要能独立使用（不依赖 mws.hpp）。
// ===========================================================================
namespace detail {

// 把 Result 转成响应
//
// ⚠️ **必须检查 res.responded()** ——
//    handler 的签名可以是 (Req) / (Req, Res) / (Req, Res, string)，
//    其中带 Res 的那种**可能自己已经写了响应**：
//
//      srv.get("/x", [](const Req&, Res& res) -> Result<int> {
//          res.text("already sent");
//          return 42;          // <- 这里如果再写一次，就是 double end
//      });
//
//    uWS 在「响应已发出后再 end()」会崩（不是静默出错，是直接崩）。
//
//    为什么用 responded() 而不是 sent()？
//    responded() 还覆盖了**延迟模式**（deferred）——
//    中间件链里的 Around 切面会把响应缓存起来，等整条链退栈后再发。
//    这时候 sent_ 还是 false，但 deferred_sent_ 已经 true 了。
//    只看 sent() 会漏掉这种情况，导致缓存的 body 被 Result 的值覆盖。
template <typename T>
void apply_result(Res& res, Result<T> r) {
    // handler 已经自己写完响应了 —— 不能再写
    if (res.responded()) return;

    if (!r) {
        res.fail(r.error());
        return;
    }
    if constexpr (!std::is_void_v<T>) {
        res.success(r.value());
    }
}

}  // namespace detail

// ===========================================================================
// 处理器签名
//
// ⚠️ 用 MoveOnlyFn 而不是 std::function 的三个原因：
//
//   1) **std::function 要求可拷贝** —— 捕获了 move-only 资源
//      （unique_ptr、文件句柄、socket）的 handler 根本存不进去。
//
//   2) **std::function 的 SBO 上限只有 16 字节** —— 超过就必然堆分配。
//      典型 handler 捕获 {this, 服务对象, 配置指针} 常常超过 16 字节。
//      MoveOnlyFn 内联 48 字节，**大多数情况零堆分配**。
//
//   3) 语义更准确：handler「注册一次，之后不改」—— 不需要拷贝语义。
//
// ⚠️ 兼容性：调用方式完全一样（`h(req, res)`）。
//    但 `std::function<void(...)> f = srv.get(...)` 这种写法会失效
//    （不能拷贝）。如果需要，请显式 `std::move`。
using Handler = MoveOnlyFn<void(const Req&, Res&)>;
using BodyHandler = MoveOnlyFn<void(const Req&, Res&, std::string)>;
// 流式处理器：body 边收边给回调，handler 在收 body **之前**就跑
using StreamHandler = MoveOnlyFn<void(const Req&, Res&)>;

// ---- Next：中间件的「继续」回调 ----
//
// 它只做一件事：调用链上的下一个中间件（或者最终的 handler）。
//
// 为什么不用 std::function：
//   std::function<void()> 的捕获 lambda 一定**堆分配** ——
//   std::function 的小对象优化（SBO）上限是 16 字节，
//   而这里的捕获是 {this(8), ctx(16 shared_ptr), idx(8)} = 32 字节。
//
//   也就是说：**每个中间件、每个请求**都要 malloc + free 一次。
//   一次请求跑 5 个中间件 = 5 次堆分配。
//   高 QPS 下这就是 GC 压力（虽然 C++ 没有 GC，但堆分配本身不便宜）。
//
// 现在用一个**固定大小、不分配**的 callable：
//   * 类型擦除用「void* + 函数指针」（经典的 hand-rolled type erasure）
//   * 捕获数据直接存在对象里（this + ctx + idx）
//   * sizeof(Next) = 8(void*) + 8(fn*) + 16(shared_ptr) + 8(idx) = 40 字节
//     —— 栈上对象，零堆分配
//
// 用法不变：
//   void my_mw(const Req& req, Res& res, const Next& next) {
//       if (!auth(req)) { res.fail(401, ""); return; }
//       next();          // 继续
//   }
//
// ⚠️ 兼容性：Next 从 std::function 换成了自有类型。
//    现有代码里 `const Next&` 的用法完全不受影响。
//    只有「把 Next 存起来 / 传给 std::function」这种写法会受影响 ——
//    那种写法本来也不该有（Next 只在调用期间有效）。
class Next {
public:
    Next() = default;

    // 从「无捕获 lambda」构造（给用户提供便利）
    //
    // ⚠️ 这里有个**曾经的致命 bug**：
    //
    //   Next(std::function<void()> fn)
    //       : fn_(fn ? &Next::invoke_std : nullptr),
    //         std_fn_(std::move(fn)) {}
    //
    //   invoke_std 的实现是：
    //       (*static_cast<std::function<void()>*>(p))();
    //
    //   它把 ctx_ 当成 std::function 的地址来解引用 ——
    //   但这个构造函数**从来没给 ctx_ 赋值**！
    //   ctx_ 保持默认的 nullptr ->
    //   invoke_std(nullptr) -> 空指针解引用 -> **进程崩溃**。
    Next(std::function<void()> fn)
        : fn_(fn ? &Next::invoke_std : nullptr),
          std_fn_(std::move(fn)) {
        if (fn_) ctx_ = &std_fn_;
    }

    // 内部用的构造（不分配）
    Next(void* ctx, void (*fn)(void*)) noexcept
        : ctx_(ctx), fn_(fn) {}

    // ---- 拷贝 / 移动 ----
    //
    // ⚠️ 必须**自定义**，不能用编译器自动生成的。
    //
    // 原因：std::function 版本的 ctx_ 指向的是**本对象自己的** std_fn_。
    // 编译器生成的拷贝构造会把 ctx_ 原样复制过去 ——
    // 于是新对象的 ctx_ 指向**源对象**的 std_fn_：
    //
    //   * 源对象还在 -> 调新对象会调到源对象的函数（行为诡异，
    //     而且源对象一旦析构就是**悬垂指针**）。
    //   * 源对象已被 move 走 -> std_fn_ 是空的 ->
    //     调用抛 std::bad_function_call。
    //
    // 正确做法：拷贝时把 ctx_ **重新指向自己的** std_fn_。
    Next(const Next& other)
        : fn_(other.fn_ == &Next::invoke_std ? &Next::invoke_std : other.fn_),
          std_fn_(other.std_fn_) {
        if (fn_ == &Next::invoke_std) ctx_ = &std_fn_;
        else ctx_ = other.ctx_;   // 内部版本：ctx 指向外部对象，原样保留
    }

    Next& operator=(const Next& other) {
        if (this == &other) return *this;
        bool was_std = (fn_ == &Next::invoke_std);
        fn_ = (other.fn_ == &Next::invoke_std) ? &Next::invoke_std : other.fn_;
        std_fn_ = other.std_fn_;
        if (fn_ == &Next::invoke_std) ctx_ = &std_fn_;
        else ctx_ = other.ctx_;
        (void)was_std;
        return *this;
    }

    Next(Next&& other) noexcept
        : fn_(other.fn_), std_fn_(std::move(other.std_fn_)) {
        // 关键：ctx_ 必须指向**自己**的 std_fn_，不能继承 other's。
        if (fn_ == &Next::invoke_std) ctx_ = &std_fn_;
        else ctx_ = other.ctx_;
        // 让源对象失效（避免 double-call）
        other.fn_ = nullptr;
        other.ctx_ = nullptr;
    }

    Next& operator=(Next&& other) noexcept {
        if (this == &other) return *this;
        fn_ = other.fn_;
        std_fn_ = std::move(other.std_fn_);
        if (fn_ == &Next::invoke_std) ctx_ = &std_fn_;
        else ctx_ = other.ctx_;
        other.fn_ = nullptr;
        other.ctx_ = nullptr;
        return *this;
    }

    ~Next() = default;

    void operator()() const {
        if (!fn_) return;
        fn_(ctx_);
    }

    explicit operator bool() const noexcept { return fn_ != nullptr; }

    // 内部使用：取回类型擦除前携带的上下文指针
    void* raw_ctx() const noexcept { return ctx_; }

private:
    static void invoke_std(void* p) {
        // p 一定指向有效的 std_fn_（构造时保证了），
        // 但还是判一下空 —— 万一有人手工构造了一个 Next{} 又调了 operator()。
        if (!p) return;
        (*static_cast<std::function<void()>*>(p))();
    }

    void* ctx_ = nullptr;
    void (*fn_)(void*) = nullptr;
    // std::function 版本用的存储（只有 std::function 构造时才非空）
    std::function<void()> std_fn_;
};

using Middleware = MoveOnlyFn<void(const Req&, Res&, const Next&)>;
using ErrorHandler = MoveOnlyFn<void(const Req&, Res&, std::exception_ptr)>;

// ===========================================================================
// Aspect —— 切面
//
// 这是「注解式 AOP」的等价物：C++26 反射拿不到标注（attribute），
// 所以用「显式挂载」代替 @Aspect，但语义完全一致：
//   * 切面可以环绕（Around）目标函数
//   * 切面有优先级（order），小的先执行
//   * 切面可以绑定到单个路由，也可以全局 / 按前缀生效
//
// 用法 1：作为可调用对象的切面
//   struct AuthAspect {
//       void operator()(const mws::Req& req, mws::Res& res, const mws::Next& next) const {
//           if (!check(req)) { res.fail(401, "unauthorized"); return; }
//           next();
//       }
//   };
//   srv.get("/api/user", handler, aspects::AuthAspect{});
//
// 用法 2：切面可以带状态（用 lambda 捕获）
//   auto limiter = RateLimit{100};
//   srv.get("/api/x", handler, limiter.aspect());
//
// 用法 3：全局切面
//   srv.use(aspects::AuthAspect{});
//
// 约定：切面的 operator() 签名可以是
//   void(const Req&, Res&, const Next&)      —— Around（可环绕）
//   void(const Req&, Res&)                   —— Before（前置）
//   void(const Req&)                         —— Before（只读）
// ===========================================================================

// 切面优先级常量
namespace order {
inline constexpr int HIGHEST = -1000;   // 最先执行（如：请求 ID 注入）
inline constexpr int HIGH = -100;       // 早（如：认证）
inline constexpr int NORMAL = 0;        // 默认
inline constexpr int LOW = 100;         // 晚（如：访问日志）
inline constexpr int LOWEST = 1000;     // 最后
}  // namespace order

// 判断一个 callable 的返回类型是不是 Result<T>
//
// ⚠️ 必须用**嵌套的 requires**（而不是 `&&`）：
//    `A && B` 里的 B 仍然会被实例化 —— 就算 A 是 false。
//    而 std::invoke_result_t<F, Args...> 对「不可调用」的 F
//    没有 `type` 成员 -> 直接编译错误。
//
//    写成嵌套形式：
//        requires { typename std::invoke_result_t<F, Args...>; }
//        requires is_result_type_v<std::invoke_result_t<F, Args...>>
//    第二个 requires 只有在第一个满足时才被检查。
//
// ⚠️ 这里的 typename 是必需的 ——
//    std::invoke_result_t 是**类型别名**（不是表达式），
//    在 requires 表达式里必须写成 typename std::invoke_result<...>::type。
template <typename F, typename... Args>
concept ReturnsResult =
    requires { typename std::invoke_result<F, Args...>::type; } &&
    requires { is_result_type_v<std::invoke_result_t<F, Args...>>; } &&
    is_result_type_v<std::invoke_result_t<F, Args...>>;

template <typename F, typename... Args>
inline constexpr bool returns_result_v = ReturnsResult<F, Args...>;

// 切面约束：至少支持 Around / Before 两种签名
//
// 注意：检查的是 **底层类型 T**（去掉引用和 const），
// 因为 as_middleware 内部会把切面包进 shared_ptr<T>。
//
// ⚠️ 必须排除「返回 Result<T>」的可调用对象：
//    它们有专门的注册路径（use(F&&) / as_result_middleware），
//    错误由框架统一写成标准错误响应。
//    如果这里也匹配上，use(prefix, lambda) 就会**重载歧义**
//    （AspectLike 版本和 Result 版本同时可行）。
template <typename A>
concept AspectLike = [] {
    using T = std::remove_cvref_t<A>;

    // 返回 Result 的不算「普通切面」
    constexpr bool around_is_result =
        std::is_invocable_v<const T&, const Req&, Res&, const Next&> &&
        ReturnsResult<const T&, const Req&, Res&, const Next&>;
    constexpr bool before_is_result =
        std::is_invocable_v<const T&, const Req&, Res&> &&
        ReturnsResult<const T&, const Req&, Res&>;
    constexpr bool req_only_is_result =
        std::is_invocable_v<const T&, const Req&> &&
        ReturnsResult<const T&, const Req&>;

    if (around_is_result || before_is_result || req_only_is_result) {
        return false;
    }

    return std::is_invocable_v<const T&, const Req&, Res&, const Next&> ||
           std::is_invocable_v<const T&, const Req&, Res&> ||
           std::is_invocable_v<const T&, const Req&>;
}();

// ===========================================================================
// AfterAspect —— 后置切面（After）
//
// 在 handler 执行**之后**调用，可以：
//   * 读响应状态码 / 头（做访问日志、指标采集）
//   * 追加响应头（如 x-elapsed-us、x-request-id）
//   * 改状态码 / 改 body（做统一的后处理）
//
// 签名约定（按优先级从宽到窄匹配）：
//   void(const Req&, Res&)        —— 最常用
//   void(const Req&)              —— 只读请求（比如指标计数）
//   void(Res&)                    —— 只看响应
//
// 用法：
//   struct Timing {
//       void operator()(const mws::Req& req, mws::Res& res) const {
//           res.header("x-elapsed-us", "123");
//       }
//   };
//   srv.after(Timing{});                    // 全局
//   srv.after(Timing{}, "/api/*");           // 只对某些路径
//
// 注意：After 切面在响应**还没写出去**之前执行（因为延迟响应机制），
//       所以改 header / 状态码是有效的。
//       但如果 handler 用了流式接口（write / end_stream），
//       响应已经即时写出，After 就只能读了。
// ===========================================================================
using AfterHandler = MoveOnlyFn<void(const Req&, Res&)>;

template <typename A>
concept AfterAspectLike = [] {
    using T = std::remove_cvref_t<A>;
    return std::is_invocable_v<const T&, const Req&, Res&> ||
           std::is_invocable_v<const T&, const Req&> ||
           std::is_invocable_v<const T&, Res&>;
}();

// 把任意「后置切面对象」适配成 AfterHandler
template <typename A>
    requires AfterAspectLike<A>
inline AfterHandler as_after(A&& a) {
    using T = std::remove_cvref_t<A>;
    auto shared = std::make_shared<T>(std::forward<A>(a));

    return [shared](const Req& req, Res& res) {
        if constexpr (std::is_invocable_v<const T&, const Req&, Res&>) {
            (*shared)(req, res);
        } else if constexpr (std::is_invocable_v<const T&, const Req&>) {
            (*shared)(req);
        } else {
            (*shared)(res);
        }
    };
}

// 把任意「切面对象」统一适配成 Middleware
//
// 支持三种签名：
//   void(Req, Res, Next)  —— Around（完全控制链）
//   void(Req, Res)        —— Before（前置）-> 自动 next()
//   void(Req)             —— Before（只读）-> 自动 next()
//
// ⚠️ Before 形态在调 next() 之前必须检查「响应是否已经写了」——
//    用户的前置切面可能自己终结了请求（比如缓存命中直接返回）：
//
//      srv.use([](const Req& req, Res& res) {
//          if (auto cached = cache.get(req)) {
//              res.text(*cached);   // <- 响应已经写完了
//              return;              //    这里不能 next()
//          }
//      });
//
//    不检查的话，next() 会继续跑 handler，handler 再写一次 ——
//    uWS 在「已发出的响应上再 end()」会直接崩。
template <typename A>
    requires AspectLike<A>
inline Middleware as_middleware(A&& a, int priority = order::NORMAL) {
    using T = std::remove_cvref_t<A>;
    auto shared = std::make_shared<T>(std::forward<A>(a));

    return [shared, priority](const Req& req, Res& res, const Next& next) {
        if constexpr (std::is_invocable_v<const T&, const Req&, Res&, const Next&>) {
            (*shared)(req, res, next);
        } else if constexpr (std::is_invocable_v<const T&, const Req&, Res&>) {
            (*shared)(req, res);
            // ⚠️ 前置切面可能已经终结了请求 —— 别再往下走
            if (!res.responded()) next();
        } else {
            (*shared)(req);
            if (!res.responded()) next();
        }
    };
}

// ===========================================================================
// Result 感知的中间件 / 切面
//
// ---------------------------------------------------------------------------
// 问题：中间件返回 Result<void> 时，错误怎么传给框架？
//
//   srv.use([](const Req& req, Res& res, const Next& next) -> Result<void> {
//       if (!auth(req)) return Err::unauthorized("AUTH_REQUIRED", "需要登录");
//       next();
//       return {};
//   });
//
// 这里有个**结构性的难点**：
//
//   Middleware 的类型是 MoveOnlyFn<void(const Req&, Res&, const Next&)>
//   —— **返回 void**。中间件的错误没有地方「返回」给谁。
//
// 两种解法：
//
//   A) 让中间件自己写响应（传统方式）
//        if (!auth(req)) { res.fail(Err::unauthorized(...)); return; }
//        next();
//      —— 但这又回到「每个分支手写响应」的老问题。
//
//   B) 在**注册时**包一层：框架记住中间件返回了错误，
//      由框架统一写成标准错误响应。
//      —— 本文件采用这个。
//
// ---------------------------------------------------------------------------
// 实现方式：
//
//   包装后的中间件：
//       auto r = user_mw(req, res, next);   // 用户代码
//       if (!r) {
//           // 出错了 —— 写标准错误响应
//           res.fail(r.error());
//       }
//
// ⚠️ 关键：用户代码里 `return Err::xxx(...)` 时**没有调用 next()**，
//    所以后面的中间件和 handler 都不会执行。
//    这正是「拦截」的语义。
//
// ⚠️ 另一个关键：如果用户既调了 next()（handler 已经响应了）
//    又返回了错误，那错误响应会被框架**覆盖**掉。
//    为了避免这种困惑，包装层会检查 res.sent()：
//    已经发过了就不再写错误。
//
// ===========================================================================

// ===========================================================================
// Handler 返回类型探测
//
// ⚠️ 难点：handler 的参数列表是**可变**的：
//
//    [](const Req&) -> Result<User>                  // 1 个参数
//    [](const Req&, Res&) -> Result<User>            // 2 个参数
//    [](const Req&, Res&, std::string) -> Result<X>  // 3 个参数（带 body）
//
//    传统模式（void 返回）也是同样的三种形态。
//
// 所以不能用单一的 invoke_result_t<F, const Req&, Res&> ——
// 对只接受 (const Req&) 的 lambda，它没有 type 成员 -> 编译错误。
//
// 解法：按「最宽的参数列表」依次尝试，找到第一个能调用的就算。
//    （invoke_result 的重载决议会自动忽略多余的参数吗？不会 ——
//      所以要显式枚举。）
//
// 优先级（从宽到窄）：
//    (Req, Res, string) -> (Req, Res) -> (Req)
// ===========================================================================

// 返回类型（void 或 Result<T>）
//
// ⚠️ 必须用 **requires 约束**，否则对不可调用的 F 会直接硬报错
//    （std::invoke_result_t 在替换失败时是硬错误，不是 SFINAE）。
//
//    所以：先用一个 concept 判断「能不能这样调」，
//    只有能调的重载才参与判断。
template <typename F, typename... Args>
concept InvocableWith = requires { typename std::invoke_result<F, Args...>::type; };

// 取出 handler 的返回类型
//
// handler 的参数列表可变：
//    [](const Req&)               { ... }
//    [](const Req&, Res&)         { ... }
//    [](const Req&, Res&, string) { ... }
//
// 优先按 (Req, Res) 探测（最常见），不行再退到 (Req)。
//
// ⚠️ 不能用 std::conditional_t —— 它会**同时实例化两个分支**，
//    对不可调用的那个分支就是硬错误（不是 SFINAE）。
//    所以用偏特化（partial specialization）做惰性求值。
//
// ⚠️ 这里只处理「不带 body」的两档（(Req) / (Req,Res)）。
//    带 body 的 handler 走 handler_body_result_t（另一条路）——
//    因为 (Req,Res,string) 的 lambda 没法按 (Req) 调用，
//    如果 fallback 分支实例化它就会硬报错。
template <typename F, bool = InvocableWith<std::remove_cvref_t<F>, const Req&, Res&>>
struct handler_ret_selector {
    using type = std::invoke_result_t<std::remove_cvref_t<F>, const Req&, Res&>;
};

template <typename F>
struct handler_ret_selector<F, false> {
    using type = std::invoke_result_t<std::remove_cvref_t<F>, const Req&>;
};

template <typename F>
using handler_result_t = typename handler_ret_selector<F>::type;

// 带 body 的 handler 的返回类型
//
// ⚠️ 必须单独一个 trait —— 带 body 的 lambda 只能按 (Req,Res,string) 调，
//    用 handler_result_t 会实例化「按 (Req) 调」的分支 -> 硬报错。
template <typename F>
using handler_body_result_t =
    std::invoke_result_t<std::remove_cvref_t<F>, const Req&, Res&, std::string>;

// 判断 handler 返回的是不是 Result<T>
template <typename F>
inline constexpr bool handler_returns_result_v =
    is_result_type_v<handler_result_t<F>>;

// 把「返回 Result<void> 的中间件」适配成标准 Middleware
//
// ⚠️ 调用约定：
//   * 返回 Ok   -> 什么都不做（用户已经自己 next() 了）
//   * 返回 Err  -> res.fail(err)（如果响应还没发出去）
//
// ⚠️ 用 responded() 而不是 sent() 判断「响应是否已经写了」——
//    responded() 还覆盖延迟模式（deferred）。
//    Around 切面把响应缓存起来等整条链退栈后再发，
//    这时候 sent_ 还是 false，但内容已经定了 —— 再写会覆盖它。
template <typename F>
inline Middleware as_result_middleware(F&& f) {
    return [fn = std::forward<F>(f)](const Req& req, Res& res,
                                     const Next& next) {
        auto r = fn(req, res, next);
        if (!r) {
            // ⚠️ 响应已经发出去了就不要再写 ——
            //    否则会 double end（uWS 会崩）。
            if (!res.responded()) {
                res.fail(r.error());
            }
        }
    };
}

// 把任意「中间件形态」统一转成 Middleware
//
// 支持三种：
//   1. Middleware（用户自己写的 std::function 风格）
//   2. 返回 Result<void> 的可调用对象（错误由框架统一写）
//   3. 切面（Around / Before）
//
// ⚠️ 判定顺序不能改 ——
//    返回 Result 的 lambda **同时**满足 AspectLike
//    （切面的 Around 签名也是 (Req, Res, Next)），
//    必须在 Aspect 之前判定，否则会走错分支：
//    Result 风格会被当成普通切面，错误就**不会**被框架拦截。
template <typename F>
inline Middleware to_middleware(F&& f) {
    using Fn = std::remove_cvref_t<F>;
    if constexpr (std::same_as<Fn, Middleware>) {
        return std::forward<F>(f);
    } else if constexpr (returns_result_v<Fn&, const Req&, Res&, const Next&>) {
        return as_result_middleware(std::forward<F>(f));
    } else if constexpr (AspectLike<Fn>) {
        return as_middleware(std::forward<F>(f));
    } else {
        static_assert(sizeof(F) == 0,
            "mws: use() 的参数必须是 Middleware、返回 Result<void> 的"
            "中间件，或切面（Around / Before）");
    }
}

// ===========================================================================
// invoke_handler —— 按 handler 的实际 arity 调用它
//
// handler 可以写成：
//    [](const Req&)               { ... }
//    [](const Req&, Res&)         { ... }
//    [](const Req&, Res&, string) { ... }
//
// 框架统一按 (Req, Res) 调用 —— 但用户写的 lambda 可能只接受 (Req)。
// 所以这里按「能调用的最宽形态」分派。
//
// ⚠️ 返回值统一按 Result<T> 处理（void 会被包成 Result<void> 的成功态）。
//    调用方（register_route）用 if constexpr 区分处理。
// ===========================================================================
namespace detail {

// 调用 handler，返回它的返回值。
//
// ⚠️ 返回类型用 handler_result_t 显式指定 ——
//    不能用 auto + if constexpr（两个分支的返回类型可能不同，
//    而且 void 分支会让调用方的 `auto r = ...` 报 "deduced type 'void'"）。
template <typename F>
handler_result_t<F> invoke_handler(F&& fn, const Req& req, Res& res) {
    if constexpr (std::is_invocable_v<F, const Req&, Res&>) {
        return std::invoke(std::forward<F>(fn), req, res);
    } else {
        // 只接受 (const Req&)
        return std::invoke(std::forward<F>(fn), req);
    }
}

}  // namespace detail

// 带优先级的中间件条目
struct MwEntry {
    Middleware fn;
    int priority = order::NORMAL;
    std::string prefix;       // 空 = 全局
    size_t seq = 0;          // 注册序号，保证同优先级下顺序稳定
};

// 后置切面条目
struct AfterEntry {
    AfterHandler fn;
    int priority = order::NORMAL;
    std::string prefix;       // 空 = 全局
    size_t seq = 0;          // 注册序号
};

// ===========================================================================
// ThreadPool —— 阻塞操作（DB / 文件 / 网络）跑在工作线程
//
// 用法：
//   mws::ThreadPool pool(4);
//   auto fut = pool.submit([]{ return slow_db_query(); });
//   auto result = fut.get();
//
// 实现说明：
//   队列 / 互斥量放在 **shared_ptr<State>** 里，工作线程捕获 State 而不是 this。
//   这样 ThreadPool 被移动后，worker 依然指向正确的共享状态。
//   （早期版本 worker 捕获 this，移动池之后 worker 还在看被销毁的旧对象，导致死锁。）
//
// C++20 现代写法（jthread + stop_token）：
//   * workers_ 用 std::jthread 而不是 std::thread
//     —— jthread 析构时**自动 join**，消除「忘记 join ->
//        std::terminate() 直接干掉整个进程」这个雷。
//        （std::thread 析构时如果还 joinable()，行为是 std::terminate。）
//   * stop_source_ 提供协作式取消
//     —— shutdown() 之后，**正在执行**的任务可以通过
//        stop_token() 感知到「该收尾了」，提前退出。
//        这是 std::thread 方案做不到的。
//   * 等待用 condition_variable_any::wait(lock, token, pred)
//     —— 被 request_stop() 打断时**立刻醒**，不用轮询、无延迟。
//
// ⚠️ 关于 condition_variable_any：
//   它比 condition_variable 慢一点（每次唤醒要查一次 stop_token），
//   但线程池的等待是「任务来了才醒」，不是每请求一次，
//   这个开销可以忽略。换来的是「取消零延迟」。
// ===========================================================================
class ThreadPool {
public:
    explicit ThreadPool(size_t threads = std::thread::hardware_concurrency()) {
        if (threads == 0) threads = 1;
        state_ = std::make_shared<State>();
        workers_.reserve(threads);
        for (size_t i = 0; i < threads; ++i) {
            auto st = state_;
            // 捕获 stop_token（而不是 stop_source）——
            // worker 只能「感知取消」，不能「发起取消」。
            auto tok = stop_source_.get_token();
            workers_.emplace_back([st, tok] { worker_loop(st, tok); });
        }
    }

    ~ThreadPool() { shutdown(); }

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    // 移动：把共享状态和线程都接管过来
    ThreadPool(ThreadPool&& other) noexcept { *this = std::move(other); }

    ThreadPool& operator=(ThreadPool&& other) noexcept {
        if (this != &other) {
            shutdown();
            state_ = std::move(other.state_);
            workers_ = std::move(other.workers_);
            // stop_source 也一起接管
            stop_source_ = std::move(other.stop_source_);
        }
        return *this;
    }

    // 提交任务，返回 future
    template <typename F, typename... Args>
    auto submit(F&& f, Args&&... args)
        -> std::future<std::invoke_result_t<F, Args...>> {
        using R = std::invoke_result_t<F, Args...>;
        auto task = std::make_shared<std::packaged_task<R()>>(
            [f = std::forward<F>(f),
             tup = std::make_tuple(std::forward<Args>(args)...)]() mutable -> R {
                return std::apply(f, std::move(tup));
            });
        auto fut = task->get_future();

        auto st = state_;
        {
            std::lock_guard<std::mutex> lk(st->mtx);
            if (st->stopping || stop_source_.stop_requested()) {
                throw std::runtime_error("ThreadPool: 已关闭，无法提交任务");
            }
            st->tasks.emplace([task] { (*task)(); });
        }
        st->cv.notify_one();
        return fut;
    }

    // 关闭线程池：请求取消 -> 唤醒所有 worker -> join
    //
    // C++20 jthread 版：
    //   * request_stop() 让所有 worker 的 stop_token 变成「已请求停止」
    //   * condition_variable_any::wait(lock, token, pred) 会被立刻唤醒
    //     （不用等轮询，也不用等新任务到来）
    //   * workers_.clear() 触发 jthread 析构 -> 自动 join
    //     （就算这里抛异常，jthread 也不会 std::terminate）
    void shutdown() {
        if (!state_) return;
        auto st = state_;
        {
            std::lock_guard<std::mutex> lk(st->mtx);
            st->stopping = true;
        }
        // ⭐ 协作式取消：正在跑的任务可以感知到「该收尾了」
        stop_source_.request_stop();
        st->cv.notify_all();
        // 清空 vector -> jthread 析构自动 join
        workers_.clear();
    }

    // 取消令牌 —— 提交的任务可以拿它做协作式取消：
    //
    //   pool.submit([tok = pool.stop_token()]{
    //       while (!tok.stop_requested()) {
    //           do_something();
    //       }
    //   });
    //
    // shutdown() 之后 token 变成「已请求停止」，
    // 正在跑的任务就能提前收尾，不用等整个 shutdown 完成。
    [[nodiscard]] std::stop_token stop_token() const noexcept {
        return stop_source_.get_token();
    }

    // 是否已请求停止
    [[nodiscard]] bool stop_requested() const noexcept {
        return stop_source_.stop_requested();
    }

    // 只执行、不要返回值的任务（fire-and-forget）
    //
    // 接受 move-only 的可调用对象（比如捕获了 unique_ptr 的 lambda），
    // 异常会被吞掉（记到 stderr），不会让 worker 线程死掉。
    void push(MoveOnlyFn<void()> fn) {
        auto st = state_;
        {
            std::lock_guard<std::mutex> lk(st->mtx);
            if (st->stopping || stop_source_.stop_requested()) {
                std::fprintf(stderr, "[mws] ThreadPool 已关闭，任务被丢弃\n");
                return;
            }
            st->tasks.emplace([fn = std::move(fn)]() mutable {
                try {
                    fn();
                } catch (const std::exception& e) {
                    std::fprintf(stderr, "[mws] 异步任务异常: %s\n", e.what());
                } catch (...) {
                    std::fprintf(stderr, "[mws] 异步任务异常（未知类型）\n");
                }
            });
        }
        st->cv.notify_one();
    }

    [[nodiscard]] size_t pending() const {
        if (!state_) return 0;
        std::lock_guard<std::mutex> lk(state_->mtx);
        return state_->tasks.size();
    }

    [[nodiscard]] size_t thread_count() const noexcept { return workers_.size(); }

private:
    struct State {
        mutable std::mutex mtx;
        // ⭐ condition_variable_any（不是 condition_variable）
        //    —— 只有它支持 wait(lock, stop_token, pred) 重载，
        //       被 request_stop() 打断时立刻返回 false。
        std::condition_variable_any cv;
        // 用 MoveOnlyFn：任务可以捕获 unique_ptr（move-only）对象
        std::queue<MoveOnlyFn<void()>> tasks;
        bool stopping = false;
    };

    static void worker_loop(const std::shared_ptr<State>& st, std::stop_token tok) {
        while (true) {
            MoveOnlyFn<void()> task;
            {
                std::unique_lock<std::mutex> lk(st->mtx);
                // ⭐ wait(lock, stop_token, pred)：
                //    - pred 为 true        -> 返回 true，继续干活
                //    - 被 request_stop()   -> 返回 false，立刻醒
                //    - 被 notify_one()     -> 重新检查 pred
                //   三个条件任一满足就返回，不需要轮询。
                st->cv.wait(lk, tok, [&st] { return st->stopping || !st->tasks.empty(); });
                if (st->stopping && st->tasks.empty()) return;
                task = std::move(st->tasks.front());
                st->tasks.pop();
            }
            task();
        }
    }

    std::shared_ptr<State> state_;
    // ⭐ std::jthread：析构自动 join（std::thread 忘记 join -> std::terminate）
    std::vector<std::jthread> workers_;
    // ⭐ 协作式取消源
    std::stop_source stop_source_;
};

// ===========================================================================
// Res::async —— 定义在这里（因为要用到完整的 ThreadPool 类型）
// ===========================================================================
inline void Res::async(std::function<void(Res&)> fn, ThreadPool* pool) {
    auto owned = detach();
    if (!owned || !fn) return;
    // finish 按值持有 Res 的 shared_ptr 副本：排回事件循环的冲刷任务执行前，
    // 即使调用方已释放引用，Res 也不会被销毁（裸指针捕获会悬垂）。
    std::shared_ptr<Res> a(std::move(owned));
    auto finish = [a]() {
        a->async_finished_.store(true, std::memory_order_release);
        // 延迟模式下任务写的内容只缓存在 Res 里，必须排回事件循环冲刷，
        // 否则连接永远等不到 end()。没有 defer 钩子时就地冲刷——
        // 此时发送路径已用锁串行化，且 Server 收尾已跳过本次冲刷。
        a->run_on_loop([a]() { a->flush_deferred(); });
    };
    auto* p = pool ? pool : default_pool_;
    if (!p) {
        // 没有线程池：退化成同步执行
        fn(*a);
        finish();
        return;
    }
    p->push([a = std::move(a), fn = std::move(fn), finish = std::move(finish)]() mutable {
        // 客户端已经断开了就别写了（写了会让 uWS 的 cork 缓冲区跨循环保留 -> 崩溃）
        if (!a->aborted()) fn(*a);
        finish();
    });
}

// ===========================================================================
// RouteGroup —— 路由分组（路径前缀）
//
// 声明在这里，定义在 Server 之后（因为要用到 Server 的完整定义）。
//
//   auto api = srv.group("/api/v1");
//   api.get("/users",   list_users);
//   api.post("/users",  create_user);
//   api.get("/users/:id", get_user);
//
//   // 等价于：
//   //   srv.get("/api/v1/users", ...)
//   //   srv.post("/api/v1/users", ...)
//   //   srv.get("/api/v1/users/:id", ...)
//
// 嵌套分组也支持：
//   auto v1 = srv.group("/api/v1");
//   auto admin = v1.group("/admin");
//   admin.get("/stats", show_stats);   // -> /api/v1/admin/stats
// ===========================================================================
class RouteGroup;

// ===========================================================================
// RouteEntry —— 一条路由的注册信息
//
// 放在 Server 外面（namespace 级别），因为：
//   * Server 的 public 接口要用到它（method() 注册自定义方法）
//   * 自定义 HTTP 方法直接复用它
// ===========================================================================
struct RouteEntry {
    std::string method;              // "GET" / "POST" / ... 或自定义方法名
    std::string pattern;             // 路径模式（uWS 语法）
    std::string raw_pattern;         // 原始路径（含约束语法，文档用）
    Handler handler;                 // 不需要 body 的处理器
    BodyHandler body_handler;        // 需要 body 的处理器
    bool wants_body = false;
    // 是否是「流式路由」：body 边收边处理，handler 不等 body 收齐
    bool streaming = false;
    // 该路由专属的切面（per-route AOP）
    std::vector<Middleware> aspects;
    // 路由参数约束（"/users/:id<int>" -> {name:"id", kind:integer}）
    std::vector<ParamConstraint> constraints;
    // 是否是「带约束的路由」（走 mws 自己的路由器，不注册到 uWS）
    bool constrained = false;
    // ---- 中间件链（拆成两段，避免每条路由复制全局中间件）----
    //
    // 全局链：所有路由**共享**同一份（setup_app 时构建一次）。
    // 专属链：这条路由自己的切面（可能为空）。
    //
    // 运行时执行顺序：全局链 -> 专属链 -> handler。
    //
    // 为什么要拆：
    //   之前是每条路由一个 chain，把全局中间件 copy 进每条路由。
    //   N 条路由 = N 份全局中间件的拷贝（内存 + 构造开销都是 N 倍）。
    //
    // ⚠️ 全局链存的是**指针**（指向 Server::mws_ 里的 MwEntry::fn），
    //    不是 Middleware 对象本身。
    //
    //    为什么不能存对象？
    //      Middleware 是 MoveOnlyFn（不可拷贝）。如果把全局中间件
    //      move 进全局链，mws_ 里那份就变成**空**了。
    //      而慢路径（有前缀中间件时）恰恰是通过
    //      `sorted_mws_[i]->fn` 取中间件的 ——
    //      于是全局中间件在慢路径下被**静默跳过**（不报错、不执行）。
    //
    //    存指针就没有这个问题：mws_ 里的中间件永远是活的，
    //    全局链和慢路径引用的是同一份。
    //
    //    生命周期：mws_ 在 setup_app() 之后不再修改（add_mw 会被拒绝），
    //    所以指针一直有效。
    std::shared_ptr<const std::vector<const Middleware*>> global_chain;
    std::shared_ptr<const std::vector<Middleware>> own_chain;
};

// ===========================================================================
// RouteMatcher —— 带约束的路由匹配器
//
// uWS 的路由只能按「段数 + 字面量」匹配，参数名和类型它不管。
// 所以带约束的路由（":id<int>"）必须由我们自己匹配：
//
//   * 按段数快速筛（段数不同的直接排除）
//   * 逐段比较：字面量段必须相等，参数段交给约束校验
//   * 第一个完全匹配的路由获胜
//
// 匹配成功后会**顺便把参数值取出来**（因为这些路由没注册到 uWS，
// uWS 的 getParameter() 取不到值）。
//
// 只在「有约束的路由存在」时才启用，不影响普通路由的性能。
// ===========================================================================
class RouteMatcher {
public:
    // 注册一条带约束的路由
    void add(RouteEntry* entry, std::vector<detail_route::PathSegment> segs) {
        Route r;
        r.entry = entry;
        r.segs = std::move(segs);
        routes_.push_back(std::move(r));
    }

    [[nodiscard]] bool empty() const noexcept { return routes_.empty(); }

    // 尝试匹配。返回匹配的路由（按注册顺序，第一个匹配的获胜），
    // 没匹配上返回 nullptr。
    //
    // 匹配成功时，参数值写入 out_params（按参数名索引）。
    //
    // constraint_failed：路径形状对得上，但**类型约束不满足**。
    //   这时返回 nullptr，但把 constraint_failed 置为 true ——
    //   调用方据此回 400（而不是 404）。
    RouteEntry* match(std::string_view path,
                      std::vector<std::pair<std::string, std::string>>& out_params,
                      bool* constraint_failed = nullptr)
        const {
        if (constraint_failed) *constraint_failed = false;

        // 去掉 query
        if (auto q = path.find('?'); q != std::string_view::npos) {
            path = path.substr(0, q);
        }

        // 段数只跟 path 有关，跟路由无关 —— 在循环外算一次。
        //
        // 以前是放在 match_one() 里，每试一条路由就把整个 path
        // 又扫一遍。N 条路由就是 O(N × path_length)，
        // 现在是 O(path_length + N)。
        //
        // ⚠️ 但「允许空段的路由」（含 <len=0> 参数的）需要**另一种**段数 ——
        //    那种路由下空段也算一段，否则 "/x//y" 算出 2 段，
        //    而路由 "/x/:id<len=0>/y" 是 3 段，段数筛不上，永远 404。
        //    所以两种段数各算一次，按路由选用。
        const size_t seg_count = count_segments(path, /*allow_empty_seg=*/false);
        const size_t seg_count_with_empty = count_segments(path, /*allow_empty_seg=*/true);

        // 复用的参数缓冲区：匹配失败时直接 clear() 重用，
        // 不用每次都重新分配一个 vector（那是一次堆分配）。
        std::vector<std::pair<std::string, std::string>> scratch;
        scratch.reserve(4);

        for (auto& r : routes_) {
            scratch.clear();
            // 选对该路由适用的段数：
            //   - 允许空段的路由 -> 用「空段也算一段」的那个
            //   - 普通路由       -> 用「跳过空段」的那个
            const bool allow_empty = route_allows_empty_seg(r);
            const size_t use_count = allow_empty ? seg_count_with_empty : seg_count;
            int state = match_one(r, path, use_count, scratch);
            if (state == 1) {
                out_params = std::move(scratch);
                return r.entry;         // 完全匹配
            }
            if (state == 2) {
                // 形状对但约束不满足 —— 记下来，继续看别的路由
                if (constraint_failed) *constraint_failed = true;
            }
        }
        return nullptr;
    }

private:
    struct Route {
        RouteEntry* entry = nullptr;
        std::vector<detail_route::PathSegment> segs;
    };

    // 数路径有多少段（忽略开头的 '/'）
    //
    // ⚠️ 语义必须和 detail_route::parse_path() **完全一致** ——
    //    否则段数筛不上，路由永远匹配不到。
    //
    //    parse_path 的规则是「跳过空段」：
    //      "/"        -> 0 段
    //      "//"       -> 0 段
    //      "/a/"      -> 1 段
    //      "/a//b"    -> 2 段
    //
    //    以前的实现是「数 '/' 的个数再减 1」，
    //    对 "/" 算出 1 段，而 parse_path 算出 0 段 —— 根路由匹配不上。
    //
    // ⚠️ allow_empty_seg：允许「空段也算一段」吗？
    //
    //    这是给 <len=0> 这类「参数可以取空值」的约束用的。
    //    普通路由必须保持「跳过空段」的语义（否则 "/a//b" 会变成 3 段，
    //    把所有已有的 2 段路由全部打乱）。
    //
    //    所以这里按调用方的路由决定：
    //      - 路由里没有任何「允许空值」的参数 -> 跳过空段（普通语义）
    //      - 路由里有 -> 空段保留，交给 match_one 逐段判断
    //
    // ⚠️ **前导 '/' 不算段**：
    //    "/a/b" 的前导 '/' 前面是空的，如果算进去就会多出一段。
    //    所以先把开头的 '/' 去掉再数。
    static size_t count_segments(std::string_view path, bool allow_empty_seg) {
        // 去掉前导 '/'（只去一个 —— "//a" 的第二个 '/' 是真的空段）
        if (!path.empty() && path[0] == '/') path.remove_prefix(1);

        size_t seg_count = 0;
        size_t i = 0;
        while (i <= path.size()) {
            size_t slash = path.find('/', i);
            size_t end = (slash == std::string_view::npos) ? path.size() : slash;
            // 空段：allow_empty_seg 时也算一段（由 match_one 再判断能不能匹配）
            if (end > i || allow_empty_seg) ++seg_count;
            if (slash == std::string_view::npos) break;
            i = slash + 1;
        }
        return seg_count;
    }

    // 这条路由里有没有「允许取空值」的参数？
    //
    // 有的话，段数统计必须把空段也算进去 —— 否则 "/x//y" 算出 2 段，
    // 而路由 "/x/:id<len=0>/y" 是 3 段，段数筛不上，永远匹配不上。
    static bool route_allows_empty_seg(const Route& r) {
        for (const auto& s : r.segs) {
            if (s.is_param && s.constraint.may_be_empty) return true;
        }
        return false;
    }

    // 返回值：
    //   0 = 路径形状不匹配（段数或字面量不对）
    //   1 = 完全匹配（约束也满足）
    //   2 = 路径形状对，但类型约束不满足
    static int match_one(
        const Route& r, std::string_view path, size_t seg_count,
        std::vector<std::pair<std::string, std::string>>& found) {
        // 快速筛：段数必须一致（seg_count 由调用方算好）
        if (seg_count != r.segs.size()) return 0;

        // 逐段比较
        // （参数收集到 found —— 匹配成功了调用方才会把它搬进 out_params，
        //  失败时不会污染上一次的匹配结果）
        bool constraint_failed = false;

        // 这条路由允许「空段当参数值」吗？
        const bool allow_empty_seg = route_allows_empty_seg(r);

        // ⚠️ **去掉前导 '/'** ——
        //    "/a/b" 的第一个 '/' 前面是空的，
        //    不去掉的话会被当成一个空段（allow_empty_seg 时），
        //    或者让所有段错位一格。
        //    count_segments 里也做了同样的处理 —— 两边必须一致。
        if (!path.empty() && path[0] == '/') path.remove_prefix(1);

        // 逐段推进（跳过空段 —— 和 count_segments / parse_path 一致）
        //
        // ⚠️ 不能用「for i + continue」来跳过空段 ——
        //    continue 会跳过底部的 pos 推进，导致后面所有段
        //    都在比较同一段内容（结果完全错乱）。
        //    所以这里用 while 手动推进。
        size_t pos = 0;
        size_t i = 0;
        while (i < r.segs.size()) {
            // 找下一个段。
            //
            // ⚠️ allow_empty_seg 时**不能跳过空段** ——
            //    空段可能是「允许取空值的参数」的值本身
            //    （"/x//y" 的中间那个空段就是 ":id<len=0>" 的值）。
            //    空段保留下来，交给下面的参数分支判断能不能接住。
            //
            //    但这里有个细节：普通路由语义下空段要被跳过，
            //    所以「跳过空段」和「保留空段」的区别在于
            //    找到空段之后是否还要继续往后找非空段。
            size_t slash = std::string_view::npos;
            size_t start = pos;
            size_t end = pos;
            bool is_empty_seg = false;
            while (true) {
                slash = path.find('/', start);
                end = (slash == std::string_view::npos) ? path.size() : slash;
                if (end > start) break;         // 非空段
                // 空段
                if (slash == std::string_view::npos) break;  // 到头了
                if (allow_empty_seg) {
                    // 保留这个空段 —— 交给参数分支处理
                    is_empty_seg = true;
                    break;
                }
                start = slash + 1;
            }
            if (end <= start && !is_empty_seg) break;   // 没有更多段了

            std::string_view part = path.substr(start, end - start);

            const auto& s = r.segs[i];
            if (!s.is_param) {
                // 字面量段不能是空段 —— 路由模式里不会有空字面量段
                if (part.empty()) return 0;
                if (part != s.literal) return 0;
            } else {
                // 参数段：
                //   - 普通参数：不能为空（parse_path 也不会生成空参数段，
                //     但这里再挡一次，防止 ".." 之类的退化输入）
                //   - 允许空值的参数（<len=0> 等）：空段就是它的值（空串）
                if (part.empty() && !s.constraint.may_be_empty) return 0;
                // 校验约束
                bool need_check =
                    (s.constraint.kind != ParamConstraint::Kind::any) ||
                    s.constraint.has_len;
                if (need_check && !s.constraint.matches(part)) {
                    // 形状对，约束不满足
                    //
                    // ⚠️ 这里**不能**用 continue：
                    //    continue 会跳过循环底部的 pos 推进，
                    //    导致后面每一段都在比较同一段内容（结果全错）。
                    constraint_failed = true;
                } else {
                    found.emplace_back(s.param_name, std::string(part));
                }
            }

            ++i;
            pos = (slash == std::string_view::npos) ? path.size() : slash + 1;
        }

        // ⚠️ 所有段都消耗完了才算出匹配成功 ——
        //    否则 "/x//y/extra" 会被 "/x/:id<len=0>/y" 误判为匹配
        //    （段数筛已经挡住了大部分情况，但这里再兜一层更稳）。
        if (i != r.segs.size()) return 0;

        if (constraint_failed) return 2;

        // 匹配成功 —— 参数已经在 found 里了，
        // 由调用方负责搬进 out_params。
        return 1;
    }

    std::vector<Route> routes_;
};

// ===========================================================================
// DeferTask —— 跨线程延迟任务
//
// ⚠️ 为什么不是裸的 std::function：
//
//   有些任务**绝对不能丢** —— 比如 SSE 的 `done()`
//   （结束 chunked 响应）。丢了它，socket 就永远不结束，
//   客户端会一直挂着等（连接泄漏）。
//
//   所以队列满了的时候，需要能区分「可以丢」和「不能丢」的任务。
//
// ⚠️ 但关键任务和普通任务**必须在同一个队列里** ——
//    否则 FIFO 顺序会被破坏：
//        sse->send("hello");   -> 写数据
//        sse->done();          -> 结束响应
//    必须「先写数据，再结束」，否则客户端收不到数据。
//
// ===========================================================================
struct DeferTask {
    std::function<void()> fn;
    // 「不可丢弃」标记（true = 关键任务）
    bool critical = false;
};

// ===========================================================================
// Server
// ===========================================================================
class Server : public RouteSupport {
public:
    Server() = default;
    ~Server() { stop(); }

    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    // ---- 配置 ----

    // ---- 请求体大小限制 ----
    //
    // 默认 8 MB。设为 0 表示不限制（不推荐，除非你确定不会被刷）。
    //
    // 为什么必须有：
    //   客户端可以声明 Content-Length: 10GB 然后慢慢发。
    //   没有限制的话，服务端的内存会被打光 —— 这是最常见的 DoS 手法。
    //
    // 超限时直接回 413 Payload Too Large 并中断读取。
    Server& max_body_size(size_t bytes) {
        max_body_ = bytes;
        return *this;
    }
    [[nodiscard]] size_t max_body_size() const noexcept { return max_body_; }

    // ---- keep-alive 空闲超时（秒）----
    //
    // 默认 10 秒。0 表示不限制（沿用 uWS 原生行为 —— 连接永久保留）。
    //
    // 为什么需要它：
    //   uWS 在每次请求解析完后会调 `us_socket_timeout(s, 0)`，
    //   也就是**彻底关闭**空闲超时（0 -> s->timeout = 255 = 永不超时）。
    //   然后无限期等下一个请求。
    //
    //   这是个 Slowloris 攻击面：客户端发一个**合法**的请求头然后挂着，
    //   服务端就一直留着这个连接。攻击者可以挂住成千上万个连接，
    //   耗尽 fd 和内存。
    //
    //   mws 在响应发完后**重新装上**这个超时：
    //   超过 keep_alive_timeout_ 秒没有新数据的连接会被断开。
    //
    // 关于粒度：uSockets 的超时是 4 秒一档（us_socket_timeout 的实现：
    //   ((seconds + 3) >> 2)），所以实际生效的是「向上取整到 4 秒的倍数」。
    //   10 秒 -> 实际 12 秒。这是 uSockets 的硬限制。
    //
    // 注意：这是**空闲**超时（两个请求之间的间隔），
    // 和「正在收 body 时的超时」是两回事 —— 后者由 uWS 的
    // HTTP_IDLE_TIMEOUT_S 负责（也是 10 秒）。
    Server& keep_alive_timeout(int seconds) {
        keep_alive_timeout_ = seconds < 0 ? 0 : seconds;
        return *this;
    }
    // 与 header_timeout/body_timeout/drain_timeout 一致的毫秒接口（推荐）。
    Server& keep_alive_timeout(std::chrono::milliseconds ms) {
        long long sec = ms.count() / 1000;
        keep_alive_timeout_ = sec < 0 ? 0 : static_cast<int>(sec);
        return *this;
    }
    [[nodiscard]] int keep_alive_timeout() const noexcept {
        return keep_alive_timeout_;
    }
    [[nodiscard]] std::chrono::milliseconds keep_alive_timeout_ms() const noexcept {
        return std::chrono::milliseconds(keep_alive_timeout_) * 1000;
    }

    // ---- 最大并发连接数（0 = 不限制）----
    //
    // 通过 uWS 的连接 filter 计数：accept 时登记，close 时注销。
    // 超限的新连接被立即关掉（不进路由、不占线程池）。
    // 这是挡住突发连接洪水（耗尽 fd）的第一道闸。
    Server& max_connections(size_t n) {
        max_connections_ = n;
        return *this;
    }
    [[nodiscard]] size_t max_connections() const noexcept {
        return max_connections_;
    }
    // 当前活跃连接数（原子计数，任意线程可安全读；map 本身仍只在事件循环线程用）
    [[nodiscard]] size_t connection_count() const noexcept {
        return static_cast<size_t>(conn_count_.load(std::memory_order_acquire));
    }

    // ---- 头部接收超时（毫秒，0 = 不限制）----
    //
    // 从 accept 到 dispatch 的墙钟时间：慢速发送请求头
    // （Slowloris 经典手法：逐字节发完头再挂着）超过它就回 408。
    // 在 dispatch 入口按 accept 时间戳检查；
    // uWS 自身的 idle timeout（10s）管「收了头还没 body」，两者互补。
    Server& header_timeout(std::chrono::milliseconds ms) {
        header_timeout_ms_ = ms.count() < 0 ? 0 : ms.count();
        return *this;
    }
    [[nodiscard]] std::chrono::milliseconds header_timeout() const noexcept {
        return std::chrono::milliseconds(header_timeout_ms_);
    }

    // ---- body 接收超时 / 最小速率（毫秒 / 字节每秒，0 = 不限制）----
    //
    // body_timeout：从开始收 body 到收齐的总时长上限。
    // body_min_rate：收满 2 秒后平均速率低于它即判定慢速攻击（408）。
    // 只作用于缓冲式 collect_body 路径；流式(multipart)路径用 max_body_size。
    Server& body_timeout(std::chrono::milliseconds ms) {
        body_timeout_ms_ = ms.count() < 0 ? 0 : ms.count();
        return *this;
    }
    [[nodiscard]] std::chrono::milliseconds body_timeout() const noexcept {
        return std::chrono::milliseconds(body_timeout_ms_);
    }
    Server& body_min_rate(size_t bytes_per_second) {
        body_min_rate_ = bytes_per_second;
        return *this;
    }
    [[nodiscard]] size_t body_min_rate() const noexcept { return body_min_rate_; }

    // ---- 单连接最大请求数（keep-alive 复用上限，0 = 不限制）----
    //
    // 超限的那个响应带 Connection: close 并在发完后关连接，
    // 防止单个长连接无限复用、也限制慢速轮询拖住连接。
    Server& keep_alive_requests(size_t n) {
        keep_alive_requests_max_ = n;
        return *this;
    }
    [[nodiscard]] size_t keep_alive_requests() const noexcept {
        return keep_alive_requests_max_;
    }

    // ---- 优雅停机排空超时（毫秒，0 = 立即停，默认）----
    //
    // stop() 置位后：先关监听 socket 拒新连接，事件循环继续 pump，
    // 等在途请求（Ctx 析构即归零）完成或超时后才关 app / 停线程池。
    // 必须从非事件循环线程调用 stop() 才能真正排空（循环线程调用
    // 会等到超时——它自己就是那个在途请求）。
    Server& drain_timeout(std::chrono::milliseconds ms) {
        drain_timeout_ms_ = ms.count() < 0 ? 0 : ms.count();
        return *this;
    }
    [[nodiscard]] std::chrono::milliseconds drain_timeout() const noexcept {
        return std::chrono::milliseconds(drain_timeout_ms_);
    }
    // 在途请求数（停机排空探针 / 监控用）
    [[nodiscard]] long long in_flight_requests() const noexcept {
        return in_flight_->load(std::memory_order_acquire);
    }

    // ---- 独占端口（LIBUS_LISTEN_EXCLUSIVE_PORT）----
    //
    // 默认 uSockets 在 Linux 上开 SO_REUSEPORT（允许多进程绑同端口
    // 做负载均衡）、Windows 上 SO_REUSEADDR。exclusive_port(true) 后
    // 绑第二个实例会直接失败——适合「只允许单实例」的守护进程部署。
    Server& exclusive_port(bool v) {
        exclusive_port_ = v;
        return *this;
    }
    [[nodiscard]] bool exclusive_port() const noexcept { return exclusive_port_; }

    // ---- 自定义线程池注入 ----
    //
    //   mws::ThreadPool my_pool(16);
    //   srv.thread_pool(std::move(my_pool));
    //
    // 用途：
    //   * 精确控制 worker 数量（默认 = 硬件并发数）
    //   * 和应用其它地方的线程池共享，避免线程爆炸
    //   * 在测试里换成单线程池，让行为可复现
    Server& thread_pool(ThreadPool pool) {
        pool_ = std::move(pool);
        return *this;
    }
    ThreadPool& thread_pool() { return pool_; }

    // ---- 连接拦截器（Accept Interceptor）----
    //
    // 在请求进来之前判断要不要放行。用来做 IP 黑名单 / 白名单。
    //
    //   srv.accept_filter([](std::string_view ip) {
    //       return ip != "10.0.0.5";            // 黑名单
    //   });
    //
    // 返回 false -> 直接回 403，不进业务逻辑。
    //
    // 注意：
    //   * 拦截器在**每个请求**上都会跑，是热路径上的代码，
    //     所以别在里面做慢操作（比如查数据库）。
    //   * 拿到的 IP 是客户端地址；如果是反向代理，
    //     应该读 X-Forwarded-For（见下面那个重载）。
    using AcceptFilter = std::function<bool(std::string_view)>;

    Server& accept_filter(AcceptFilter fn) {
        accept_filter_ = std::move(fn);
        return *this;
    }

    // 带 X-Forwarded-For 支持的版本
    //
    //   srv.accept_filter(
    //       [](std::string_view ip, std::string_view xff) { ... },
    //       /*use_xff=*/true);
    //
    // use_xff = true 时，优先用 X-Forwarded-For 的第一个 IP。
    using AcceptFilter2 = std::function<bool(std::string_view, std::string_view)>;

    Server& accept_filter(AcceptFilter2 fn, bool use_xff) {
        accept_filter2_ = std::move(fn);
        use_xff_ = use_xff;
        return *this;
    }

    // 被拦截时返回的状态码（默认 403 Forbidden）
    Server& reject_status(int code) {
        reject_status_ = code;
        return *this;
    }

    // ---- 自定义 HTTP 方法 ----
    //
    //   srv.method("PURGE", "/cache", [](const Req&, Res& res) {
    //       res.text("purged");
    //   });
    //
    // 非标准方法（比如 PROPFIND / REPORT / 自定义的 SEARCH）。
    // uWS 只认识标准方法，所以这里用 catch-all 路由 + 方法名匹配来实现。
    template <typename F>
    void method(std::string m, std::string pattern, F&& f) {
        using Fn = std::remove_cvref_t<F>;
        constexpr bool is_body_handler =
            std::is_invocable_v<Fn, const Req&, Res&, std::string>;

        CustomMethod cm;
        cm.method = std::move(m);
        // 方法名统一大写
        for (auto& c : cm.method) {
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }
        cm.pattern = std::move(pattern);
        if constexpr (is_body_handler) {
            cm.wants_body = true;
            using Ret = handler_body_result_t<Fn>;
            if constexpr (is_result_type_v<Ret>) {
                cm.body_handler = [fn = std::forward<F>(f)](const Req& req, Res& res, std::string body) {
                    auto r = fn(req, res, std::move(body));
                    detail::apply_result(res, std::move(r));
                };
            } else {
                static_assert(std::is_void_v<Ret>,
                              "handler 返回值必须是 void 或 Result<T>");
                cm.body_handler = [fn = std::forward<F>(f)](const Req& req, Res& res, std::string body) {
                    fn(req, res, std::move(body));
                };
            }
        } else {
            using Ret = handler_result_t<Fn>;
            if constexpr (is_result_type_v<Ret>) {
                cm.handler = [fn = std::forward<F>(f)](const Req& req, Res& res) {
                    auto r = detail::invoke_handler(fn, req, res);
                    detail::apply_result(res, std::move(r));
                };
            } else {
                static_assert(std::is_void_v<Ret>,
                              "handler 返回值必须是 void 或 Result<T>");
                cm.handler = [fn = std::forward<F>(f)](const Req& req, Res& res) {
                    detail::invoke_handler(fn, req, res);
                };
            }
        }
        custom_methods_.push_back(std::move(cm));
    }

    // ---- Expect: 100-continue ----
    //
    // 默认行为（auto_expect_continue(true)）：
    //   uWS 自动对 "Expect: 100-continue" 回一个 100 Continue，
    //   然后正常收 body。
    //
    // 关掉后（auto_expect_continue(false)）：
    //   由你自己的 expect_handler 决定要不要收 body。
    //
    // ⚠️ 关于「关掉自动应答」的**真实能力边界**（重要）：
    //
    //   uWS 在调用 handler **之前**就自动回了 100 Continue
    //   （硬编码在 HttpContext::onHttp 里，见 vendor/uWebSockets/HttpContext.h）。
    //   所以：
    //     * 我们**拦不住** uWS 自动回 100 —— 客户端进入 handler 时
    //       已经在上传 body 了
    //     * res.continue_() 不会真的补发第二个 100
    //       （已自动发过了，res.continue_() 是幂等的 no-op）
    //     * res.reject_expect() 回 417 之后**会关闭连接** ——
    //       这是真正能拦住大 body 上传的办法
    //       （uWS 在响应发完后 shutdown+close，
    //        注释原文："hinder clients from keeping to send their huge data"）
    //
    //   也就是说：关掉自动应答**不能**阻止客户端开始上传，
    //   但配合 res.reject_expect() 可以**立刻**掐断上传。
    //
    // 用途：上传接口在真正收 body 之前先校验（比如配额满了就别浪费带宽）。
    Server& auto_expect_continue(bool v) {
        auto_expect_continue_ = v;
        return *this;
    }

    // Expect 处理回调（在开始收 body 之前调用）
    //
    //   srv.expect_handler([](const Req& req, Res& res) {
    //       if (req.header("x-quota") == "0") {
    //           res.reject_expect();   // 回 417
    //           return false;           // 不要继续收 body
    //       }
    //       return true;                // 继续
    //   });
    //
    // 返回 false 表示拒绝（响应已经由回调发出）。
    using ExpectHandler = std::function<bool(const Req&, Res&)>;

    Server& expect_handler(ExpectHandler fn) {
        expect_handler_ = std::move(fn);
        return *this;
    }

    // ---- 中间件 / 切面 ----
    //
    //   use(mw)                       全局，优先级 NORMAL
    //   use(mw, priority)             全局，指定优先级（小 = 先执行）
    //   use(prefix, mw)               仅对某前缀路径生效
    //   use(prefix, mw, priority)
    //
    // ⚠️ 这一组是「统一模板」而不是一堆重载 ——
    //    之前有 12 个重载（4 个 Middleware + 4 个 Result + 4 个 Aspect），
    //    逻辑完全一样，只是最后一步「把 callable 转成 Middleware」不同。
    //
    //    现在用一个模板 + detail::to_middleware 收敛（见上）：
    //      * Middleware  -> 直接用
    //      * 返回 Result -> as_result_middleware()
    //      * 切面        -> as_middleware()
    //
    //    好处：
    //      1. 少 11 个重载，编译器报错信息短得多
    //      2. 新增一种中间件形态只要改 traits 一处
    //      3. 三种形态的「优先级 / 前缀」处理保证一致
    //
    // 判定顺序很重要（Result 优先于 Aspect）：
    //   返回 Result 的 lambda 同时满足 AspectLike，
    //   必须在 Aspect 之前判定，否则会走错分支。
    template <typename F>
    void use(F&& f) {
        add_mw(to_middleware(std::forward<F>(f)), order::NORMAL, {});
    }

    template <typename F>
    void use(F&& f, int priority) {
        add_mw(to_middleware(std::forward<F>(f)), priority, {});
    }

    template <typename F>
    void use(std::string prefix, F&& f) {
        add_mw(to_middleware(std::forward<F>(f)), order::NORMAL,
               std::move(prefix));
    }

    template <typename F>
    void use(std::string prefix, F&& f, int priority) {
        add_mw(to_middleware(std::forward<F>(f)), priority,
               std::move(prefix));
    }

    // ---- 路由分组 ----
    //
    //   auto api = srv.group("/api");
    //   api.get("/users", handler);
    //
    // 注意：定义在 Server 之后（返回类型 RouteGroup 必须完整）。
    [[nodiscard]] RouteGroup group(std::string prefix);

    // ---- 切面：挂到单个路由上 ----
    //
    //   srv.get("/api/user", handler, aspects::AuthAspect{});
    //   srv.get("/api/admin", handler, aspects::AuthAspect{}, aspects::LogAspect{});
    //
    // 多个切面按「注册顺序」执行；可用 order 指定相对顺序。
    template <typename... As>
        requires(sizeof...(As) > 0) && (... && AspectLike<As>)
    void use_aspect(As&&... as) {
        (add_aspect(as, order::NORMAL), ...);
    }

    // 带优先级的切面
    template <typename... As>
        requires(sizeof...(As) > 0) && (... && AspectLike<As>)
    void use_aspect(int priority, As&&... as) {
        (add_aspect(as, priority), ...);
    }

    // ---- 后置切面（After）----
    //
    // 在 handler 执行完之后调用，用于访问日志、指标采集、统一后处理。
    //
    //   srv.after([](const Req& req, Res& res) {
    //       res.header("x-served-by", "mws");
    //   });
    //
    // 带优先级版本（小的先执行）：
    //   srv.after(order::HIGH, handler);
    //
    // 带路径前缀版本（只对匹配前缀的请求生效）：
    //   srv.after("/api/*", handler);
    //
    // 多个后置切面按注册顺序执行（每个都会跑）。
    void after(AfterHandler h) { add_after(std::move(h), order::NORMAL, {}); }

    void after(AfterHandler h, int priority) {
        add_after(std::move(h), priority, {});
    }

    void after(std::string prefix, AfterHandler h) {
        add_after(std::move(h), order::NORMAL, std::move(prefix));
    }

    void after(std::string prefix, AfterHandler h, int priority) {
        add_after(std::move(h), priority, std::move(prefix));
    }

    // 切面对象版本（自动适配签名）
    template <typename A>
        requires AfterAspectLike<A>
    void after(A&& a) {
        add_after(as_after(std::forward<A>(a)), order::NORMAL, {});
    }

    template <typename A>
        requires AfterAspectLike<A>
    void after(int priority, A&& a) {
        add_after(as_after(std::forward<A>(a)), priority, {});
    }

    template <typename A>
        requires AfterAspectLike<A>
    void after(std::string prefix, A&& a) {
        add_after(as_after(std::forward<A>(a)), order::NORMAL, std::move(prefix));
    }

    template <typename A>
        requires AfterAspectLike<A>
    void after(std::string prefix, A&& a, int priority) {
        add_after(as_after(std::forward<A>(a)), priority, std::move(prefix));
    }

    void on_error(ErrorHandler h) { error_handler_ = std::move(h); }

    // ---- 兜底路由（404 / 405 处理）----
    //
    // 没有匹配到任何路由时，走这里。
    //
    //   srv.fallback([](const Req& req, Res& res) {
    //       res.not_found();
    //   });
    //
    // 好处：
    //   * 404 也能走中间件链和后置切面（访问日志能记录到 404）
    //   * 可以自定义 404 页面（比如返回 HTML 错误页而不是默认纯文本）
    //
    // 注意：兜底路由会**吞掉**所有未匹配的请求，
    //       所以 uWS 的内置 404 不再触发。
    void fallback(Handler h) { fallback_ = std::move(h); }

    // 兜底路由（需要 body 的版本）
    void fallback(BodyHandler h) {
        fallback_body_ = std::move(h);
        fallback_wants_body_ = true;
    }

    // ---- WebSocket 路由 ----
    //
    // 通常不直接用这个，而是通过 mws_ws.hpp 的 WsServer 包装：
    //   mws::ws::WsServer<MyState> ws(srv);
    //   ws.route("/ws", { ... });
    //
    // 这里只负责把 uWS 的 WebSocketBehavior 存下来，
    // 在 setup_app() 里统一 app_->ws() 注册。
    template <typename UserData>
    void register_ws(std::string pattern,
                     uWS::App::WebSocketBehavior<UserData>&& behavior) {
        // uWS 的 App::ws() 是模板成员，不同 UserData 类型要各自实例化，
        // 所以这里做 type erasure：把「注册动作」推迟到 setup_app。
        //
        // 注意：WebSocketBehavior 里装的是 MoveOnlyFunction（不可拷贝），
        // 所以不能用 std::function（要求可拷贝），
        // 这里用 MoveOnlyFn。
        ws_registrars_.push_back(
            MoveOnlyFn<void(uWS::App&)>(
                [pattern, behavior = std::move(behavior)](
                    uWS::App& app) mutable {
                    app.ws(pattern, std::move(behavior));
                }));
    }

    // ---- 底层 App 访问 ----
    //
    // 用途：跨线程的 ws 广播必须走 uWS 的 TopicTree
    //（App::publish / App::numSubscribers），
    // 这些是**唯一**线程安全的 ws 投递接口。
    //
    // 返回 nullptr 表示还没 setup_app()（或者已经 stop()）。
    // 调用方**必须**判空 —— 拿到引用之后也不保证一直有效
    //（stop() 会 reset app_）。
    uWS::App* app() noexcept { return app_.get(); }
    const uWS::App* app() const noexcept { return app_.get(); }

    // ---- 线程池（供异步任务用）----
    ThreadPool& pool() { return pool_; }
    Server& pool_threads(size_t n) {
        // 移动赋值内部会先 shutdown 旧的池
        pool_ = ThreadPool(n);
        return *this;
    }

    // =========================================================================
    // 跨线程投递（defer）
    //
    // 用途：把一段代码放到**事件循环线程**上执行。
    //
    // 为什么需要？
    //   uWS 的 socket 写操作（write / end / cork 缓冲）**不是线程安全的**。
    //   业务线程直接往 socket 写，会破坏 uWS 的 cork 缓冲
    //   （表现：响应体乱序，或者 uWS 直接 terminate：
    //    "Cork buffer must not be held across event loop iterations!"）。
    //
    //   WebSocket 已经有对应的机制（App::publish 走 TopicTree），
    //   但 HTTP / SSE 没有 —— 所以这里补一个通用的。
    //
    // 用法：
    //   srv.defer([sse = std::move(sse)]() {
    //       sse->send("hello");     // 现在在事件循环线程上，安全
    //   });
    //
    // 线程安全：defer() 可以从任意线程调用。
    //
    // ⚠️ 注意：
    //   * 任务在**下一轮**事件循环才执行（不是立即执行）。
    //   * stop() 之后 defer() 会**丢弃**任务（不执行）——
    //     因为已经没有事件循环在跑了，执行了也没意义。
    //
    // ⚠️ **「不可丢弃」任务**：
    //
    //   有些任务**绝对不能丢** —— 比如 SSE 的 `done()`
    //   （结束 chunked 响应）。丢了它，socket 就永远不结束，
    //   客户端会一直挂着等（连接泄漏）。
    //
    //   所以有两个入口：
    //     * defer(fn)           —— 普通任务（可丢弃）
    //     * defer_critical(fn)  —— 关键任务（不参与普通队列的容量限制）
    //
    //   关键任务走**单独的队列**，永远优先执行。✓
    // =========================================================================
    void defer(std::function<void()> fn) {
        if (!fn) return;
        {
            std::lock_guard<std::mutex> lk(defer_mtx_);
            if (stop_requested_.load(std::memory_order_acquire)) return;            // ⚠️ 队列**必须有上限**。
            //
            // 如果生产者比消费者快（死循环广播、或者事件循环被卡住），
            // 队列会无限增长 -> 内存被撑爆（每个 std::function 几十字节，
            // 几百万个就是几百 MB）。
            //
            // 超过上限时丢**最旧的、且可丢弃的**任务
            // （见 drop_oldest_droppable_locked 的注释）。
            if (defer_q_.size() >= kDeferQueueMax) {
                drop_oldest_droppable_locked();
            }
            defer_q_.push_back(DeferTask{std::move(fn), false});
        }
        // 唤醒事件循环，让任务尽快被执行
        // （否则要等最多 1ms 的轮询间隔）。
        wake_loop();
    }

    // 排一个**不可丢弃**的任务（关键任务）
    //
    // ⚠️ 和 defer() 的区别：
    //   * **不可丢弃** —— 队列满了也不会被挤掉
    //   * 和普通任务在**同一个队列**里（FIFO 顺序必须保持）
    //
    // 用途：SSE 的 done()（结束响应）、
    //       以及任何「丢了会导致资源泄漏」的动作。
    void defer_critical(std::function<void()> fn) {
        if (!fn) return;
        {
            std::lock_guard<std::mutex> lk(defer_mtx_);
            if (stop_requested_.load(std::memory_order_acquire)) return;
            // ⚠️ 关键任务**不参与**容量淘汰：
            //   队列满了也照样排进去（否则丢了就泄漏连接）。
            //
            //   但要有兜底：全是关键任务时无限增长会 OOM。
            //   到那一步只能丢最旧的（两害相权取其轻）。
            if (defer_q_.size() >= kDeferQueueMax + kDeferCriticalMax) {
                defer_q_.pop_front();
            }
            defer_q_.push_back(DeferTask{std::move(fn), true});
        }
        wake_loop();
    }

    // 唤醒事件循环（从任意线程调用）。
    //
    // ⚠️ 不能直接用 uWS::Loop::get()：它是 thread_local 的，
    //   在非事件循环线程上调用会**惰性新建**一个没人 run 的 loop
    //   （泄漏一套 fd/定时器），而且唤醒的是那个假 loop，真正的
    //   事件循环根本没被唤醒。所以用 run_loop() 里存下的指针。
    void wake_loop() {
        us_loop_t* raw = loop_ptr_.load(std::memory_order_acquire);
        if (raw) us_wakeup_loop(raw);
    }

    // 丢掉队列里**最旧的、且可丢弃的**任务（调用方必须持有 defer_mtx_）
    //
    // ⚠️ 找不到可丢弃的任务时（队列里全是关键任务）——
    //    退化成「丢最旧的」（宁可丢一个 end()，
    //    也不能让队列无限增长把进程 OOM 掉）。
    void drop_oldest_droppable_locked() {
        for (auto it = defer_q_.begin(); it != defer_q_.end(); ++it) {
            if (!it->critical) {
                defer_q_.erase(it);
                return;
            }
        }
        // 全是关键任务 -> 丢最旧的（兜底）
        if (!defer_q_.empty()) {
            defer_q_.pop_front();
        }
    }

    // 在事件循环线程上执行排队中的任务（内部使用）
    //
    // ⚠️ **每轮最多执行 kDeferBatchMax 个任务** —— 不能一次排空。
    //
    // 为什么？
    //
    // 假设有个业务线程在死循环里调 defer()（比如 SSE 广播线程
    // 以极限速度推送）。如果 drain_deferred() 每次都把队列**排空**，
    // 那么：
    //
    //   广播线程 push 的速度 >= 事件循环消费的速度
    //   -> drain_deferred() 永远「排不完」
    //   -> run_loop() 永远回不到 us_loop_pump()
    //   -> **事件循环彻底饿死**：
    //      * 新连接不被 accept
    //      * 新请求不被解析
    //      * 已连接但没数据的客户端永远收不到响应
    //
    // 实测症状：SSE 生命周期测试里 15 个 SSE 请求只到了 1 个，
    // 测试从 8 秒变成 107 秒（最后超时被杀）。
    //
    // 修法：**限量**。
    //   * 每轮最多执行 N 个任务，剩下的留到下一轮
    //   * 队列长度有上限（超出就丢弃最旧的），防止内存被撑爆
    //
    // 这样事件循环就有了「喘息机会」——
    // 每轮都留一点时间给 us_loop_pump()，
    // 网络事件就能被正常处理。
    //
    // ⚠️ 丢弃策略：**丢最旧的、且可丢弃的**任务。
    //   跨线程任务通常是「推送一条消息」这种瞬时动作，
    //   丢掉最旧的和丢最新的效果差不多（客户端都会少收几条），
    //   但丢最旧的能保证「最新的状态」一定送出去
    //   （比如「房间已解散」这种终结状态比「又来了一条消息」更重要）。
    //
    //   ⚠️ **关键任务（defer_critical）不参与淘汰** ——
    //      丢了就等于泄漏一条连接，比丢一条消息严重得多。
    void drain_deferred() {
        constexpr size_t kDeferBatchMax = 256;

        std::deque<DeferTask> batch;
        {
            std::lock_guard<std::mutex> lk(defer_mtx_);
            // 只取前 kDeferBatchMax 个，剩下的留在队列里等下一轮。
            //
            // ⚠️ FIFO 顺序必须严格保持 ——
            //    SSE 的「写数据」和「结束响应」在同一个队列里，
            //    顺序错了客户端就收不到数据。
            size_t n = std::min(kDeferBatchMax, defer_q_.size());
            for (size_t i = 0; i < n; ++i) {
                batch.push_back(std::move(defer_q_.front()));
                defer_q_.pop_front();
            }
        }
        for (auto& t : batch) {
            if (!t.fn) continue;
            try {
                t.fn();
            } catch (...) {
                // 任务抛异常不应该拖垮整个事件循环
                std::fprintf(stderr, "[mws] defer 任务抛出异常（已忽略）\n");
            }
        }
    }

    // =========================================================================
    // SSE 存活探测
    //
    // 背景：uWS **不会**通知「客户端断开」。
    //   * onAborted 只在**服务器自己**关闭 socket 时触发
    //   * 客户端断开时 uWS 直接关掉 socket（onAborted 已被 markDone() 置空）
    //
    //   结果：SSE 订阅者永远摘不掉（内存泄漏），推送还在往死 socket 上写。
    //
    // 解法：定期问 uSockets「这个 socket 关了吗」
    //   （us_socket_is_closed —— 只读内部状态，不碰 socket，绝对安全）。
    //
    // ⚠️ 探测必须在**事件循环线程**上做：
    //   us_socket_is_closed 文档说「Only valid if memory has not yet
    //   been released」。uWS 释放 socket 内存是在 on_close 里，
    //   而 on_close 跑在事件循环线程上 ——
    //   所以在事件循环线程上问，一定问在释放之前。✓
    // =========================================================================

    // 登记一个 SSE 会话到探测名单
    //
    // ⚠️ 用 **weak_ptr** 而不是裸指针：
    //   会话随时可能被业务线程销毁（close() 订阅、Res 析构）。
    //   裸指针会悬垂 -> 探测时访问已释放内存。
    //
    //   weak_ptr 的做法：SseSession 内部持有一个 shared_ptr<SseProbeEntry>，
    //   Server 只持 weak_ptr。session 死了 -> shared_ptr 计数归零 ->
    //   entry 销毁 -> weak_ptr 自动失效（expired()）。
    void register_sse_probe(SseSession* s) {
        if (!s) return;
        std::weak_ptr<SseProbeEntry> entry = s->probe_entry();
        if (entry.expired()) return;
        std::lock_guard<std::mutex> lk(sse_probe_mtx_);
        // 清理掉已经失效的条目（顺便防止名单无限增长）
        prune_sse_probes_locked();
        sse_probes_.push_back(std::move(entry));
    }

    // 清理失效条目（调用方必须持有 sse_probe_mtx_）
    //
    // ⭐ 用 std::erase_if（C++20）而不是手写
    //    erase(remove_if(begin, end, pred), end)：
    //    手写版里 erase 和 remove_if 的参数必须**配对**，
    //    漏掉中间的 remove_if 会变成「什么都没删」（静默 bug），
    //    写错迭代器范围则直接 UB。std::erase_if 没有这种失配空间。
    void prune_sse_probes_locked() {
        std::erase_if(sse_probes_,
                      [](const std::weak_ptr<SseProbeEntry>& w) {
                          return w.expired();
                      });
    }

    // 探测所有活着的 SSE 会话，找出已经断开的
    //
    // ⚠️ **必须在事件循环线程上调用**（见上面的说明）。
    void probe_sse_sessions() {
        std::vector<std::shared_ptr<SseProbeEntry>> entries;
        {
            std::lock_guard<std::mutex> lk(sse_probe_mtx_);
            prune_sse_probes_locked();
            entries.reserve(sse_probes_.size());
            for (auto& w : sse_probes_) {
                if (auto sp = w.lock()) entries.push_back(std::move(sp));
            }
        }

        for (auto& e : entries) {
            if (!e) continue;
            // 已经判定为断开过了 —— 不用再探
            if (e->aborted.load(std::memory_order_acquire)) continue;

            // ---- 探测 ----
            bool alive = true;
            if (e->probe) {
                alive = e->probe();
            }
            if (alive) continue;

            // ---- 客户端走了 ----
            //
            // 触发「断开」回调链：
            //   * socket 指针置空（io->res = nullptr）
            //   * 置位 aborted / closed 标志
            //   * 执行用户注册的 on_abort 回调
            //   * SseHub 里的订阅者被摘除
            //
            // 这些动作等价于「服务器自己关闭 socket」时 uWS 触发的
            // onAborted 路径 —— 我们只是**手动补上** uWS 不给的通知。
            if (e->aborted.exchange(true, std::memory_order_acq_rel)) continue;

            if (e->on_disconnect) {
                try {
                    e->on_disconnect();
                } catch (...) {
                    std::fprintf(stderr, "[mws] SSE 断开回调抛出异常（已忽略）\n");
                }
            }
        }
    }

    // ---- 路由注册 ----
    //
    // 三种调用形态共用同一套实现（靠 requires 区分）：
    //
    //   srv.get("/x", handler);                       // 普通
    //   srv.get("/x", handler, aspect1, aspect2...);  // per-route 切面
    //   srv.get("/x", handler, RouteBuilder{...});    // 路由元数据
    //
    // 之前这是 8 个方法 × 3 种形态 = 24 个几乎一样的重载，
    // 现在收敛成一个模板 —— 新增形态不用再复制 8 遍。
    template <typename F, typename... Rest>
    void get(std::string pattern, F&& f, Rest&&... rest) {
        register_route("GET", std::move(pattern), std::forward<F>(f),
                       std::forward<Rest>(rest)...);
    }
    template <typename F, typename... Rest>
    void post(std::string pattern, F&& f, Rest&&... rest) {
        register_route("POST", std::move(pattern), std::forward<F>(f),
                       std::forward<Rest>(rest)...);
    }
    template <typename F, typename... Rest>
    void put(std::string pattern, F&& f, Rest&&... rest) {
        register_route("PUT", std::move(pattern), std::forward<F>(f),
                       std::forward<Rest>(rest)...);
    }
    template <typename F, typename... Rest>
    void patch(std::string pattern, F&& f, Rest&&... rest) {
        register_route("PATCH", std::move(pattern), std::forward<F>(f),
                       std::forward<Rest>(rest)...);
    }
    template <typename F, typename... Rest>
    void del(std::string pattern, F&& f, Rest&&... rest) {
        register_route("DELETE", std::move(pattern), std::forward<F>(f),
                       std::forward<Rest>(rest)...);
    }
    template <typename F, typename... Rest>
    void head(std::string pattern, F&& f, Rest&&... rest) {
        register_route("HEAD", std::move(pattern), std::forward<F>(f),
                       std::forward<Rest>(rest)...);
    }
    template <typename F, typename... Rest>
    void options(std::string pattern, F&& f, Rest&&... rest) {
        register_route("OPTIONS", std::move(pattern), std::forward<F>(f),
                       std::forward<Rest>(rest)...);
    }
    template <typename F, typename... Rest>
    void any(std::string pattern, F&& f, Rest&&... rest) {
        register_route("*", std::move(pattern), std::forward<F>(f),
                       std::forward<Rest>(rest)...);
    }

    // ---- 自定义 HTTP 方法 ----
    //
    //   srv.method("PURGE", "/cache", handler);
    //   srv.method("LOCK",   "/doc",   handler);
    //
    // 标准动词（GET/POST/...）用上面那些快捷方法；
    // 非标准动词（WebDAV 的 PROPFIND/MKCOL、Redis 的 PURGE 等）
    // 用这个。
    //
    // ⚠️ 为什么要有它：
    //    之前只能用 register_route("PURGE", ...) —— 能用，
    //    但 register_route 是**内部实现**（签名和参数顺序会变），
    //    把它当公开 API 用有风险。
    //    README 里一度写的是不存在的 custom_method()，
    //    照着写直接编译不过。
    template <typename F, typename... Rest>
    void method(std::string verb, std::string pattern, F&& f, Rest&&... rest) {
        // 方法名统一转大写 —— HTTP 方法是大小写敏感的（RFC 9110 §9.1），
        // 但大家习惯写小写。转大写能避免 "get" 和 "GET" 注册成两条路由。
        std::string upper = std::move(verb);
        for (auto& c : upper) {
            if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
        }
        register_route(std::move(upper), std::move(pattern),
                       std::forward<F>(f), std::forward<Rest>(rest)...);
    }

    // =========================================================================
    // 流式路由（Streaming Route）
    //
    //   srv.stream_post("/upload", [](const mws::Req& req, mws::Res& res) {
    //       req.body_stream([](std::string_view chunk, bool last) {
    //           fwrite(chunk.data(), 1, chunk.size(), fp);
    //           return true;
    //       });
    //   });
    //
    // 和普通 post 的区别：
    //   * 普通 post：body **整体缓冲**到内存，收齐后才跑 handler
    //   * stream_post：handler **先跑**，body 边收边交给回调
    //
    // 内存占用恒定 —— 1GB 上传不会吃 1GB 内存。
    //
    // 注意：handler 签名是 (req, res)（没有 body 参数）。
    //       body 通过 req.body_stream(...) 拿。
    //
    // 和普通路由一样支持尾参（RouteBuilder 元数据 / Aspect）：
    //   srv.stream_post("/upload", handler, .tag("files").summary("上传"));
    // =========================================================================
    template <typename F, typename... Rest>
    void stream_post(std::string pattern, F&& f, Rest&&... rest) {
        register_stream_route("POST", std::move(pattern), std::forward<F>(f),
                              std::forward<Rest>(rest)...);
    }
    template <typename F, typename... Rest>
    void stream_put(std::string pattern, F&& f, Rest&&... rest) {
        register_stream_route("PUT", std::move(pattern), std::forward<F>(f),
                              std::forward<Rest>(rest)...);
    }
    template <typename F, typename... Rest>
    void stream_patch(std::string pattern, F&& f, Rest&&... rest) {
        register_stream_route("PATCH", std::move(pattern), std::forward<F>(f),
                              std::forward<Rest>(rest)...);
    }
    template <typename F, typename... Rest>
    void stream_delete(std::string pattern, F&& f, Rest&&... rest) {
        register_stream_route("DELETE", std::move(pattern), std::forward<F>(f),
                              std::forward<Rest>(rest)...);
    }

    // 把 RouteBuilder 的元数据应用到「最后注册的那条路由」。
    //
    // 调用时机：record_meta() 之后（这样 route_meta_.back() 就是刚登记的那条）。
    //
    // ⚠️ 之前的实现有个恒假守卫：
    //
    //     void apply_meta(const RouteBuilder& meta, const std::string& path) {
    //         if (route_meta_.empty()) return;
    //         RouteMeta& m = route_meta_.back();
    //         if (!path.empty() && m.path != path) return;   // ← 永远不成立
    //         ...
    //     }
    //
    //   而调用方传进来的 path 正是 `route_meta_.back().path` ——
    //   所以 `m.path != path` 恒为 false，整个守卫是死代码。
    //
    //   删掉它，逻辑更直白：就是「写进最后登记的那条」。
    void apply_meta(const RouteBuilder& meta) {
        if (route_meta_.empty()) return;
        RouteMeta& m = route_meta_.back();
        m.tag = meta.meta().tag;
        m.summary = meta.meta().summary;
        m.description = meta.meta().description;
        m.version = meta.meta().version;
        m.deprecated = meta.meta().deprecated;
    }

    // ---- 运行 ----
    void run(std::string_view host = "0.0.0.0", uint16_t port = 8080) {
        if (setup_done_) {
            std::fprintf(stderr, "[mws] 警告：该 Server 已启动过，重复 run() 已忽略\n");
            return;
        }
        setup_app();
        listen_one(host, port);
        run_loop();
    }

    // ---- 多地址绑定 ----
    //
    //   srv.run_multi({
    //       {"0.0.0.0",  8080},      // 所有 IPv4
    //       {"::",       8080},      // 所有 IPv6
    //       {"127.0.0.1", 8081},     // 只监听本地
    //   });
    //
    // 每个地址一个独立的 listen socket，但共享同一套路由和线程池。
    //
    // 典型用途：
    //   * 同时监听 IPv4 和 IPv6（双栈）
    //   * 一个端口对外（内网网卡），另一个端口只对本地（管理接口）
    //   * 多网卡机器上每个网卡一个端口
    //
    // 注意：任何一个地址绑定失败都会打印错误，但**不会**影响其它地址。
    //       （比如 IPv6 被禁用时，IPv4 照常工作。）
    struct BindAddr {
        std::string host;
        uint16_t port;
    };

    void run_multi(const std::vector<BindAddr>& addrs) {
        if (setup_done_) {
            std::fprintf(stderr, "[mws] 警告：该 Server 已启动过，重复 run_multi() 已忽略\n");
            return;
        }
        setup_app();
        for (const auto& a : addrs) {
            listen_one(a.host, a.port);
        }
        run_loop();
    }

    // 监听一个地址（内部用）
    void listen_one(std::string_view host, uint16_t port) {
        int opts = exclusive_port_ ? LIBUS_LISTEN_EXCLUSIVE_PORT : LIBUS_LISTEN_DEFAULT;
        app_->listen(std::string(host), int(port), opts, [this, host, port](
                                                  struct us_listen_socket_t* s) {
            if (s) listen_socks_.push_back(s);
            if (!s) {
                std::fprintf(stderr, "[mws] listen failed on %s:%u\n",
                             std::string(host).c_str(), unsigned(port));
                std::fflush(stderr);
                return;
            }
            std::printf("[mws] listening on http://%s:%u\n",
                        std::string(host).c_str(), unsigned(port));
            std::fflush(stdout);
        });
    }

    // ---- 运行事件循环（内部用）----
    //
    // 为什么不用 app_->run()：
    //   uWS::App::run() -> uWS::Loop::run() -> us_loop_run()。
    //   在 Windows（libuv 后端）下 us_loop_run 内部是
    //   `uv_run(uv_loop, UV_RUN_DEFAULT)` —— **它永远不会自己返回**：
    //   uv_run 只在收到 uv_stop() 或所有被引用的 handle 全部关闭时才退出，
    //   而 uSockets 的 libuv 后端只 unref 了 sweep_timer / wakeup_async，
    //   监听 socket 的 uv_poll_t 是被引用的。
    //
    //   结果：app_->close() 关掉了 socket，但 run() 依然阻塞 ->
    //   `srv.stop(); th.join();` 永远挂死 -> Ctrl+C 也退不出进程。
    //   （epoll/kqueue 后端有 `while (loop->num_polls)` 判断，能正常退出，
    //     所以这个 bug 只在 Windows 上暴露。）
    //
    // 现在改成自己 pump：
    //   us_loop_pump() -> uv_run(UV_RUN_NOWAIT)，跑一轮就返回，
    //   我们在两轮之间检查停止标志。
    //
    // 代价：每轮多一次原子读 + 一次 select（uv_run 的 NOWAIT 模式）。
    //   相比原来阻塞在 epoll_wait 里，唤醒延迟增加约几十微秒 ——
    //   但换来 stop() 真的能停下来。
    void run_loop() {
        stop_requested_.store(false, std::memory_order_release);

        uWS::Loop* loop = uWS::Loop::get();
        us_loop_t* raw = reinterpret_cast<us_loop_t*>(loop);
        loop_ptr_.store(raw, std::memory_order_release);

        // SSE 探测的计时器
        auto last_probe = std::chrono::steady_clock::now();

        while (!stop_requested_.load(std::memory_order_acquire)) {
            // ---- 1. 先处理排队中的跨线程任务（defer）----
            //
            // ⚠️ 顺序很重要：**defer 必须在 pump 之前**。
            //
            // 原因：drain_deferred() 是**限量**的（每轮最多 256 个，
            // 见 drain_deferred 的注释）。如果放在 pump 之后，
            // 一个源源不断的生产者（死循环广播）会让每轮的时间
            // 全花在排空队列上 —— pump 反而被拖到很晚才跑，
            // 网络事件（accept / read / write）就得不到及时处理。
            //
            // 放在前面的话：先干一点活，然后**一定**会走到 pump，
            // 网络事件每轮至少被处理一次。事件循环不会饿死。
            drain_deferred();

            // ---- 2. 跑一轮事件循环（非阻塞）。没有事件时立刻返回。----
            us_loop_pump(raw);

            // ---- 3. SSE 存活探测（定期）----
            //
            // uWS 不会通知「客户端断开」，所以要自己定期问
            // uSockets「这个 socket 关了吗」。
            //
            // ⚠️ 必须在**事件循环线程**上做 ——
            //    us_socket_is_closed 的文档说「Only valid if memory
            //    has not yet been released」，而 uWS 释放 socket 内存
            //    是在 on_close 里（跑在事件循环线程上）。
            //    在这里问，一定问在释放之前。✓
            //
            // 用时间间隔控制频率（不是每轮都探）——
            // 每轮都探的话，连接数多时开销明显。
            auto now = std::chrono::steady_clock::now();
            if (now - last_probe >= std::chrono::milliseconds(kSseProbeIntervalMs)) {
                last_probe = now;
                probe_sse_sessions();
            }

            // 极短睡眠，避免空转烧 CPU。
            //
            // 不睡的话：没有网络事件时 us_loop_pump 立刻返回 ->
            //   100% CPU 占用。
            // 睡太久的话：stop() 的响应会变慢。
            // 1ms 是延迟和 CPU 的平衡点（uSockets 的超时粒度是 4s，
            // 1ms 的唤醒延迟完全够用）。
            //
            // 注意：这里用 sleep 而不是阻塞等待，因为 stop() 可能
            // 从**另一个线程**调用，我们需要定期醒来检查标志。
            // us_wakeup_loop() 会唤醒 sleep —— 但 sleep 本身不可中断，
            // 所以最坏情况延迟就是 1ms。
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        // 循环已退出 —— 清掉指针，避免 stop() 之后（App 正被销毁时）
        // 还有线程来唤醒一个即将失效的 loop。
        loop_ptr_.store(nullptr, std::memory_order_release);
    }

    // ---- 优雅停机 ----
    //
    //   srv.stop();          关闭监听 + 停线程池 + 让 run() 返回
    //
    // 线程安全：可以从任意线程调用（包括信号处理线程）。
    void stop() {
        // ---- 优雅停机排空（drain_timeout > 0 时）----
        // 先拒新连接（关监听），事件循环继续跑，等在途请求完成或超时，
        // 再置 stop_requested_ 让 run_loop() 退出。
        for (auto* ls : listen_socks_) {
            if (ls) us_listen_socket_close(0, ls);
        }
        listen_socks_.clear();
        if (drain_timeout_ms_ > 0) {
            auto deadline = std::chrono::steady_clock::now() +
                            std::chrono::milliseconds(drain_timeout_ms_);
            while (in_flight_->load(std::memory_order_acquire) > 0 &&
                   std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        stop_requested_.store(true, std::memory_order_release);

        if (app_) {
            app_->close();
            app_.reset();
        }
        pool_.shutdown();

        // 唤醒事件循环（如果它正阻塞在 poll 里）。
        // 没有 app_ 的时候（还没 setup_app 就 stop），忽略即可。
        wake_loop();
    }

private:
    // ---- 注册中间件 ----
    void add_mw(Middleware mw, int priority, std::string prefix) {
        // setup_app() 之后就不能再改了：
        // sorted_mws_ 里存的是指向 mws_ 元素的裸指针，
        // mws_ 一旦扩容（vector 重新分配），这些指针就全部悬垂。
        if (setup_done_) {
            std::fprintf(stderr,
                         "[mws] 警告：服务器启动后再注册中间件已不生效"
                         "（请在 run() 之前注册）\n");
            return;
        }
        mws_.push_back(MwEntry{std::move(mw), priority, std::move(prefix), seq_++});
    }

    // ---- 注册切面（全局或 per-route）----
    template <typename A>
        requires AspectLike<A>
    void add_aspect(A&& a, int priority) {
        add_mw(as_middleware(std::forward<A>(a), priority), priority, {});
    }

    // Result 风格的切面（返回 Result<void>）
    template <typename A>
        requires(returns_result_v<std::remove_cvref_t<A>&, const Req&, Res&,
                                   const Next&>)
    void add_aspect(A&& a, int priority) {
        add_mw(as_result_middleware(std::forward<A>(a)), priority, {});
    }

    // ---- 注册后置切面 ----
    void add_after(AfterHandler h, int priority, std::string prefix) {
        if (setup_done_) {
            std::fprintf(stderr,
                         "[mws] 警告：服务器启动后再注册后置切面已不生效"
                         "（请在 run() 之前注册）\n");
            return;
        }
        afters_.push_back(AfterEntry{std::move(h), priority, std::move(prefix), seq_++});
    }

    // ---- 路由参数约束 ----
    //
    // 解析 "/users/:id<int>/posts/:pid" 这样的路径，
    // 把每个参数的类型约束存进 RouteEntry::constraints。
    static void parse_constraints(RouteEntry& e) {
        auto segs = detail_route::parse_path(e.raw_pattern);
        for (auto& s : segs) {
            if (!s.is_param) continue;
            // ⚠️ 约束串里的类型名打错了 -> 约束**完全失效**。
            //    比如 ":id<bogus>" 会被当成"无约束"，任何值都能匹配。
            //    这里告警一次（注册期），比上线后排查半天强。
            if (!s.constraint.unknown_type.empty()) {
                std::fprintf(stderr,
                             "[mws] 路由 %s %s 的参数 :%s 使用了未知的约束类型 '%s'"
                             "（该约束不生效）\n",
                             e.method.c_str(), e.raw_pattern.c_str(),
                             s.constraint.name.c_str(),
                             s.constraint.unknown_type.c_str());
            }
            e.constraints.push_back(std::move(s.constraint));
        }
    }

    // ---- 把带约束的路由加进约束路由器 ----
    //
    // 只有**带类型约束**的路由需要走我们自己的路由器。
    // 没有约束的路由（比如 "/users/:id"）交给 uWS 原生路由（更快）。
    void add_to_matcher(RouteEntry& e) {
        bool has_constraint = false;
        for (auto& c : e.constraints) {
            if (c.kind != ParamConstraint::Kind::any || c.has_len) {
                has_constraint = true;
                break;
            }
        }
        if (!has_constraint) return;

        matcher_.add(&e, detail_route::parse_path(e.raw_pattern));
        e.constrained = true;
    }

    // ---- 校验请求参数是否满足路由约束 ----
    //
    // 不满足就返回 false（调用方回 400）。
    // 没有约束的路由直接返回 true（零开销 —— constraints 为空时直接跳过）。
    static bool check_constraints(const RouteEntry& e, const Req& req) {
        if (e.constraints.empty()) return true;
        for (auto& c : e.constraints) {
            if (c.kind == ParamConstraint::Kind::any && !c.has_len) continue;
            if (!c.matches(req.param(c.name))) return false;
        }
        return true;
    }

    // ---- handler 分派 ----
    //
    // Rest... 可以是：
    //   * 空            —— 普通路由
    //   * 若干 Aspect   —— per-route 切面（按注册顺序附加）
    //   * 一个 RouteBuilder —— 路由元数据（tag / summary / description）
    //
    // 三种形态共用这一份实现 —— 之前是三份几乎一样的代码。
    //
    // ---------------------------------------------------------------------------
    // handler 的三种返回形态（自动识别，不用显式指定）：
    //
    //   1) void            —— 传统模式，handler 自己写响应
    //        [](const Req& req, Res& res) { res.json(obj); }
    //
    //   2) Result<T>       —— 自动模式
    //        [](const Req& req) -> Result<User> {
    //            if (!ok) return Err::not_found("USER_NOT_FOUND", "用户不存在");
    //            return user;                    // 隐式转 Result<User>
    //        }
    //        失败 -> 统一错误 envelope
    //        成功 -> 统一成功 envelope {"ok":true,"data":<T>}
    //
    //   3) Result<void>    —— 自动模式，只判成败，响应自己写
    //        [](const Req& req, Res& res) -> Result<void> {
    //            if (!ok) return Err::forbidden("NO_PERM");
    //            res.text("done");
    //            return {};
    //        }
    //
    // ⚠️ 为什么不用「多一个重载/模板参数」来区分？
    //    因为 handler 的返回类型在 C++ 里是**擦除**的 ——
    //    RouteEntry 存的是 MoveOnlyFn<void(const Req&, Res&)>，
    //    框架调用时已经看不到原始返回类型了。
    //    所以必须在**注册时**（模板还没擦除）就把返回值处理掉：
    //    包装成一个 void lambda，内部调用 apply_result()。
    //
    //    这样：
    //      * RouteEntry 结构不变（不用加字段、不用改类型系统）
    //      * 运行期零额外开销（void 路径的代码完全没变）
    //      * 中间件/切面链也不受影响
    template <typename F, typename... Rest>
    void register_route(std::string method, std::string pattern, F&& f,
                        Rest&&... rest) {
        using Fn = std::remove_cvref_t<F>;

        constexpr bool is_body_handler =
            std::is_invocable_v<Fn, const Req&, Res&, std::string>;

        RouteEntry e;
        e.method = std::move(method);
        e.raw_pattern = std::move(pattern);
        e.pattern = detail_route::uws_pattern(e.raw_pattern);
        parse_constraints(e);
        if constexpr (is_body_handler) {
            e.wants_body = true;
            using Ret = handler_body_result_t<Fn>;
            if constexpr (is_result_type_v<Ret>) {
                // Result 模式：把返回值转成响应
                e.body_handler = [fn = std::forward<F>(f)](const Req& req, Res& res, std::string body) {
                    auto r = fn(req, res, std::move(body));
                    detail::apply_result(res, std::move(r));
                };
            } else {
                // 传统模式：void 返回值
                static_assert(std::is_void_v<Ret>,
                              "handler 返回值必须是 void 或 Result<T>"
                              "（Result 的用法：见 mws_result.hpp）");
                e.body_handler = [fn = std::forward<F>(f)](const Req& req, Res& res, std::string body) {
                    fn(req, res, std::move(body));
                };
            }
        } else {
            // ⚠️ handler 的参数可以是 (Req) / (Req, Res) ——
            //    返回值探测用 handler_result_t（自动适配各种 arity）。
            using Ret = handler_result_t<Fn>;
            if constexpr (is_result_type_v<Ret>) {
                // Result 模式：把返回值转成响应
                e.handler = [fn = std::forward<F>(f)](const Req& req, Res& res) {
                    auto r = detail::invoke_handler(fn, req, res);
                    detail::apply_result(res, std::move(r));
                };
            } else {
                // 传统模式：void 返回值
                static_assert(std::is_void_v<Ret>,
                              "handler 返回值必须是 void 或 Result<T>"
                              "（Result 的用法：见 mws_result.hpp）");
                e.handler = [fn = std::forward<F>(f)](const Req& req, Res& res) {
                    detail::invoke_handler(fn, req, res);
                };
            }
        }

        // ---- 尾参处理（切面 + 元数据）----
        //
        // 一次 fold 同时处理两种尾参：
        //   * Aspect     -> 挂到路由的切面链
        //   * RouteBuilder -> 写进路由元数据
        //
        // ⚠️ 为什么必须**一次** fold，不能分两次：
        //   之前是
        //       (attach_aspect(e, std::forward<Rest>(rest)), ...);
        //       record_meta(e);
        //       (attach_meta(e, std::forward<Rest>(rest)), ...);
        //   同一个尾参被 forward 了两次。如果它是右值（临时对象），
        //   第一次 forward 可能已经被 move 走（as_middleware 里
        //   `std::forward<X>(x)` 会移走），第二次拿到的是**已移空**的对象。
        //
        //   今天恰好没出问题 —— 因为 attach_meta 里
        //   `if constexpr (std::same_as<Xx, RouteBuilder>)` 把 Aspect 排除了，
        //   移空的 Aspect 不会被用到。
        //   但这是「靠巧合正确」—— 以后加个新尾参类型就可能炸。
        //
        // 现在一次 fold，每个尾参只被处理一次，问题从根上消失。
        //
        // ---- 顺序 ----
        // 元数据必须**先** record_meta 再 apply_meta：
        // apply_meta 要写进「刚登记的那一条」（route_meta_.back()）。
        record_meta(e);
        (attach_tail(e, std::forward<Rest>(rest)), ...);

        routes_.push_back(std::move(e));
        add_to_matcher(routes_.back());

        // ---- 记住「用户自己注册过 HEAD 路由」----
        //
        // ⚠️ 为什么需要记这个：
        //   setup_app() 里，兜底路由（fallback）会注册一个
        //   `app_->head("/*", catch_all)` —— 让 HEAD 请求也能走到兜底。
        //
        //   但 uWS 的 HttpRouter::add() 开头是：
        //       remove(methods[0], pattern, priority);
        //   —— **先删掉同 pattern 的旧 handler**。
        //
        //   所以如果用户注册过 `srv.head("/*", handler)`，
        //   兜底路由的 head("/*") 会把用户的**覆盖掉**：
        //   HEAD 请求全跑到兜底 -> 404。
        //
        //   （GET 路由不受影响：GET 同时注册 head(pattern)，
        //     但那是不同的 pattern。）
        //
        // 记录下来，setup_app 时只在**用户没注册过 HEAD 路由**的情况下
        // 才装兜底的 head("/*")。
        if (routes_.back().method == "HEAD") {
            has_user_head_route_ = true;
        }
    }

    // 单个尾参：按类型分派。
    //
    //   Aspect       -> 挂到路由切面链
    //   RouteBuilder -> 写进刚登记的路由元数据
    //   其它         -> 忽略
    template <typename X>
    void attach_tail(RouteEntry& e, X&& x) {
        using Xx = std::remove_cvref_t<X>;
        if constexpr (AspectLike<Xx>) {
            // ⚠️ 切面返回 Result<void> 时走 Result 适配器 ——
            //    返回错误时框架统一写错误响应。
            if constexpr (returns_result_v<Xx&, const Req&, Res&, const Next&>) {
                e.aspects.push_back(as_result_middleware(std::forward<X>(x)));
            } else {
                e.aspects.push_back(as_middleware(std::forward<X>(x)));
            }
        } else if constexpr (std::same_as<Xx, RouteBuilder>) {
            apply_meta(x);
        }
    }

    // ---- 注册流式路由 ----
    //
    // 流式路由的 handler 签名是 (req, res) —— 没有 body 参数。
    // body 通过 req.body_stream(cb) 拿。
    template <typename F, typename... Rest>
    void register_stream_route(std::string method, std::string pattern, F&& f,
                               Rest&&... rest) {
        RouteEntry e;
        e.method = std::move(method);
        e.raw_pattern = pattern;
        e.pattern = detail_route::uws_pattern(pattern);
        e.streaming = true;
        e.wants_body = true;
        parse_constraints(e);
        e.body_handler = [fn = std::forward<F>(f)](const Req& req, Res& res, std::string body) {
            fn(req, res);
        };

        // 尾参处理（和普通路由一样：一次 fold，避免重复 forward）
        record_meta(e);
        (attach_tail(e, std::forward<Rest>(rest)), ...);

        routes_.push_back(std::move(e));
        add_to_matcher(routes_.back());
    }

    // ---- 记录路由元数据（供反射 / 文档生成）----
    void record_meta(const RouteEntry& e) {
        RouteMeta m;
        m.method = (e.method == "*") ? "ANY" : e.method;
        m.path = e.raw_pattern.empty() ? e.pattern : e.raw_pattern;
        m.constraints = e.constraints;
        for (auto& c : e.constraints) m.params.push_back(c.name);
        add_route_meta(std::move(m));
    }

    void setup_app() {
        // 重复 run()/run_multi() 时 setup_done_ 已为 true：再次构建会重复注册
        // 路由、重复 push 兜底条目并泄漏旧 App。直接返回，由 run() 的守卫拦截。
        if (setup_done_) return;
        app_ = std::make_unique<uWS::App>();
        setup_done_ = true;
        listen_socks_.clear();
        app_->filter([this](uWS::HttpResponse<false>* r, int ev) {
            void* key = static_cast<void*>(r);
            if (ev == 1) {
                if (max_connections_ > 0 &&
                    static_cast<size_t>(conn_count_.load(std::memory_order_acquire)) >= max_connections_) {
                    us_socket_close(0, reinterpret_cast<us_socket_t*>(r), 0, nullptr);
                    return;
                }
                conns_[key] = ConnInfo{std::chrono::steady_clock::now(), 0};
                conn_count_.fetch_add(1, std::memory_order_acq_rel);
            } else if (ev == -1) {
                if (conns_.erase(key) > 0)
                    conn_count_.fetch_sub(1, std::memory_order_acq_rel);
            }
        });

        // ---- 预构建中间件链（热路径优化）----
        //
        // 把中间件按优先级排序一次，之后每条路由都直接复用排序结果。
        // （以前是每个请求都 sort 一次。）
        sorted_mws_.clear();
        sorted_mws_.reserve(mws_.size());
        for (auto& mw : mws_) {
            sorted_mws_.push_back(&mw);
        }
        std::stable_sort(sorted_mws_.begin(), sorted_mws_.end(),
                         [](const MwEntry* a, const MwEntry* b) {
                             return a->priority < b->priority;
                         });

        // 是否有「按前缀生效」的中间件？
        // 没有的话，请求处理时可以直接用预拼好的链，连路径过滤都省了。
        has_prefix_mw_ = false;
        for (auto& mw : mws_) {
            if (!mw.prefix.empty()) {
                has_prefix_mw_ = true;
                break;
            }
        }

        // ---- 后置切面：同样预排序 ----
        sorted_afters_.clear();
        sorted_afters_.reserve(afters_.size());
        for (auto& a : afters_) {
            sorted_afters_.push_back(&a);
        }
        std::stable_sort(sorted_afters_.begin(), sorted_afters_.end(),
                         [](const AfterEntry* a, const AfterEntry* b) {
                             return a->priority < b->priority;
                         });

        has_prefix_after_ = false;
        for (auto& a : afters_) {
            if (!a.prefix.empty()) {
                has_prefix_after_ = true;
                break;
            }
        }

        // 为每条路由预拼装完整的中间件链
        //
        // 注意：兜底路由必须在这里**之前**加进 routes_，
        // 因为下面的循环会拿 &e 存进 uWS 的 lambda 里。
        // 如果之后再 push_back，vector 扩容会让那些指针全部悬垂。
        bool has_fallback = false;
        RouteEntry* fallback_entry = nullptr;
        if (fallback_ || fallback_body_) {
            RouteEntry fb;
            fb.method = "ANY";
            fb.pattern = "/*";
            fb.wants_body = fallback_wants_body_;
            fb.handler = std::move(fallback_);
            fb.body_handler = std::move(fallback_body_);
            routes_.push_back(std::move(fb));
            has_fallback = true;
        }

        // ---- 全局中间件链：只构建一次，所有路由共享 ----
        //
        // ⚠️ 关键设计：全局中间件（prefix 为空的那些）是**所有路由共用**的。
        //    如果每条路由各自 copy 一份到自己的 chain 里：
        //      * Middleware 是 MoveOnlyFn -> 不能 copy
        //      * 即使能 copy（比如改成 shared_ptr 包装），
        //        每条路由都存一份也是 N 倍内存 + N 倍构造开销。
        //
        //    所以：全局链构建一次，所有路由共享这一个链。
        //
        // ⚠️⚠️ 关键：全局链存的是**指针**，不是 Middleware 对象！
        //
        //    如果这里写成 `g->push_back(std::move(mw->fn))`：
        //      * mws_ 里那份 Middleware 被 move 走，变成**空**的
        //      * 而慢路径（has_prefix_mw_ == true）是通过
        //        `sorted_mws_[i]->fn` 取中间件的
        //      * => 全局中间件在慢路径下被**静默跳过**
        //         （既不报错也不执行，非常难查）
        //
        //    存指针就彻底避开了这个问题：中间件本体一直活在 mws_ 里，
        //    全局链和慢路径引用的是同一份。
        //
        //    生命周期安全：mws_ 在 setup_app() 之后不再修改
        //    （add_mw 会检查 setup_done_ 并拒绝），
        //    routes_ 的指针也不会让 mws_ 扩容。
        std::shared_ptr<const std::vector<const Middleware*>> global_chain;
        {
            auto g = std::make_shared<std::vector<const Middleware*>>();
            g->reserve(sorted_mws_.size());
            for (auto* mw : sorted_mws_) {
                if (mw->prefix.empty()) {
                    // 只取地址，不 move —— 中间件本体留在 mws_ 里
                    g->push_back(&mw->fn);
                }
            }
            global_chain = std::move(g);
        }

        for (auto& e : routes_) {
            // 路由专属的切面链（每条路由独立）
            if (!e.aspects.empty()) {
                auto own = std::make_shared<std::vector<Middleware>>();
                own->reserve(e.aspects.size());
                for (auto& a : e.aspects) {
                    own->push_back(std::move(a));
                }
                e.own_chain = std::move(own);
            }
            e.global_chain = global_chain;
        }

        // 兜底路由的入口指针（在 routes_ 扩容完成后再取，保证稳定）
        if (has_fallback) {
            fallback_entry = &routes_.back();
        }

        for (auto& e : routes_) {
            RouteEntry* entry = &e;
            bool want_body = e.wants_body;
            bool streaming = e.streaming;

            // ⚠️ 带 body 的 HTTP 方法（POST/PUT/PATCH）**一律要收 body**，
            // 即使 handler 签名是 (req, res)（wants_body == false）。
            //
            // 为什么？
            //   wants_body 只表示「handler 签名里有没有 body 参数」，
            //   但用户完全可能在 (req, res) 的 handler 里用 req.body()
            //   读请求体 —— 这是更自然、更常用的写法（httplib 就是这样）。
            //   如果这里不收，req.body() 永远是空的，所有 POST 接口全废。
            //
            // 代价：GET 之类的路由不受影响（body 本来就没有），
            //       POST 空 body 的请求会多走一次 onData 回调 ——
            //       uWS 保证「即使没有数据也会给一个空 chunk」，
            //       所以不会挂住。
            if (!want_body && !streaming) {
                const std::string& m = e.method;
                if (m == "POST" || m == "PUT" || m == "PATCH" || m == "DELETE") {
                    want_body = true;
                }
            }

            // 带约束的路由**不注册到 uWS** ——
            // uWS 分不清 ":id<int>" 和 ":name<slug>"（它把参数名都抹成 ":"），
            // 所以这类路由统一由 mws 自己的路由器处理（在 catch-all 里先匹配）。
            if (e.constrained) continue;

            // 注意：uWS 的 handler 是 MoveOnlyFunction（不可拷贝），
            // 而且传空 handler 给 uWS 的语义是「**删除**这个路由」。
            // 所以每个方法都要造一个**独立的** lambda，
            // 不能 std::move 同一个对象两次。
            using UwsHandler = uWS::MoveOnlyFunction<void(uWS::HttpResponse<false>*,
                                                         uWS::HttpRequest*)>;
            auto make_handler = [this, entry, want_body, streaming]() -> UwsHandler {
                return UwsHandler([this, entry, want_body, streaming](
                                       uWS::HttpResponse<false>* res,
                                       uWS::HttpRequest* req) {
                    if (streaming) {
                        dispatch_streaming(entry, res, req);
                    } else {
                        dispatch(entry, want_body, res, req);
                    }
                });
            };

            if (e.method == "GET") {
                app_->get(e.pattern, make_handler());
                // GET 路由同时响应 HEAD（和 httplib 的行为一致）——
                // HEAD 的语义就是「GET 但不要 body」。
                app_->head(e.pattern, make_handler());
            } else if (e.method == "POST") {
                app_->post(e.pattern, make_handler());
            } else if (e.method == "PUT") {
                app_->put(e.pattern, make_handler());
            } else if (e.method == "PATCH") {
                app_->patch(e.pattern, make_handler());
            } else if (e.method == "DELETE") {
                app_->del(e.pattern, make_handler());
            } else if (e.method == "HEAD") {
                app_->head(e.pattern, make_handler());
            } else if (e.method == "OPTIONS") {
                app_->options(e.pattern, make_handler());
            } else if (e.method == "ANY") {
                // 兜底路由：不在这里注册 ——
                // 它和自定义方法的 catch-all 用的是同一个 any("/*")，
                // 统一在下面那个分支里注册，避免 uWS 里出现两个相同 pattern。
                continue;
            } else {
                app_->any(e.pattern, make_handler());
            }
        }

        // ---- 自定义 HTTP 方法 ----
        //
        // uWS 的 App 只暴露标准方法（GET/POST/PUT/PATCH/DELETE/HEAD/OPTIONS/
        // CONNECT/TRACE），但底层 httpContext->onHttp() 接受任意方法名。
        // TemplatedApp 的 httpContext 是 private，所以这里用「catch-all 路由
        // + 方法名匹配」的方式实现：
        //
        //   * 注册一个 any("/*") 路由（LOW_PRIORITY，不会抢标准路由）
        //   * 请求进来后看 method 是不是我们注册过的自定义方法
        //   * 是 -> 走对应的 handler；不是 -> 走兜底路由 / 404
        //
        // 代价：多一次字符串比较（热路径上的小开销）。
        // 如果自定义方法用得很频繁，可以改成直接改 uWS 源码暴露 onHttp。
        //
        // 注意：如果注册了兜底路由，兜底的 any("/*") 就是这里的这个 handler
        //       （两者合并成一个，避免 uWS 里出现两个相同 pattern 的路由）。
        //
        // 带约束的路由也走这里（它们没有注册到 uWS）。
        if (!custom_methods_.empty() || has_fallback || !matcher_.empty()) {
            // 给每个自定义方法也挂上**共享的全局中间件链**
            // （和普通路由一样，否则 run_chain 里 entry->global_chain 是空的）
            for (auto& cm : custom_methods_) {
                cm.global_chain = global_chain;
            }

            // 把自定义方法按「方法名」分组，同一个方法可能有多个 pattern
            std::vector<CustomMethod*> cmds;
            cmds.reserve(custom_methods_.size());
            for (auto& cm : custom_methods_) cmds.push_back(&cm);

            // 兜底路由的入口（可能是 nullptr）
            RouteEntry* fb_entry = fallback_entry;

            // ANY 和 HEAD 共用同一个分派逻辑（只是 HEAD 额外匹配 GET 路由），
            // 所以写成一个 lambda 复用，避免两份几乎一样的代码。
            auto catch_all = [this, cmds, fb_entry](
                                 uWS::HttpResponse<false>* res,
                                 uWS::HttpRequest* req, bool is_head) {
                std::string_view m = req->getMethod();
                // uWS 返回的是小写
                std::string upper;
                upper.reserve(m.size());
                for (char c : m) upper += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));

                // ---- 带约束的路由（优先）----
                //
                // 这些路由没有注册到 uWS（uWS 分不清参数类型），
                // 所以在这里由 mws 自己的路由器匹配。
                if (!matcher_.empty()) {
                    std::vector<std::pair<std::string, std::string>> params;
                    bool constraint_failed = false;
                    RouteEntry* ce = matcher_.match(req->getUrl(), params,
                                                    &constraint_failed);
                    // HEAD 请求也匹配 GET 路由（HTTP 规范要求）
                    if (ce && (ce->method == upper || ce->method == "*" ||
                               (is_head && ce->method == "GET"))) {
                        dispatch(ce, ce->wants_body, res, req, std::move(params));
                        return;
                    }
                    if (constraint_failed) {
                        // 路径形状对，但类型约束不满足 -> 400
                        //
                        // ⚠️ 这里直接操作 uWS 的 res（没有 Res 包装），
                        //    所以要手写 envelope —— 用同一个构造函数，
                        //    保证格式和 Res::fail() 完全一致。
                        detail::write_error_envelope(
                            res, 400,
                            Err::bad_request("INVALID_PATH_PARAM",
                                             "invalid path parameter"));
                        return;
                    }
                }

                for (auto* cm : cmds) {
                    if (cm->method != upper) continue;
                    // pattern 匹配：简单通配（只支持尾部 * 和 :param）
                    if (!match_pattern(cm->pattern, req->getUrl())) {
                        continue;
                    }
                    // 自定义方法和普通路由走同一条分派路径
                    dispatch(cm, cm->wants_body, res, req);
                    return;
                }

                // 不是自定义方法 -> 走兜底路由
                if (fb_entry) {
                    dispatch(fb_entry, fb_entry->wants_body, res, req);
                    return;
                }

                // 没有兜底路由 -> 404
                //
                // ⚠️ 统一 envelope：以前这里是空 body，
                //    客户端拿到 404 什么信息都没有。
                //    现在和其他错误一样是 {"ok":false,"error":{...}}。
                detail::write_error_envelope(
                    res, 404,
                    Err::not_found("ROUTE_NOT_FOUND", "route not found"));
            };

            app_->any("/*", [catch_all](uWS::HttpResponse<false>* res,
                                        uWS::HttpRequest* req) {
                catch_all(res, req, /*is_head=*/false);
            });

            // HEAD 也走兜底 / 自定义方法的 catch-all
            //
            // ⚠️ 只有在用户**没有**自己注册过 HEAD 路由时才装这个。
            //
            // uWS 的 HttpRouter::add() 开头是：
            //     remove(methods[0], pattern, priority);
            // —— 先删掉同 pattern 的旧 handler。
            //
            // 所以如果用户注册过 `srv.head("/*", handler)`，
            // 这里再注册 head("/*") 会把用户的**覆盖掉**，
            // 导致 HEAD 请求全跑到兜底 -> 404。
            //
            // （GET 路由不受影响：GET 会同时注册 head(pattern)，
            //   但 pattern 不同，不会互相 remove。）
            if (!has_user_head_route_) {
                app_->head("/*", [catch_all](uWS::HttpResponse<false>* res,
                                            uWS::HttpRequest* req) {
                    catch_all(res, req, /*is_head=*/true);
                });
            }
        }
        // ---- WebSocket 路由 ----
        // ws 和 http 是两套独立的路由表，最后统一注册。
        // 用 lambda 列表做 type erasure（不同 UserData 类型各自实例化）。
        for (auto& reg : ws_registrars_) {
            reg(*app_);
        }
    }

    // ---- 请求上下文 ----
    //
    // 一次请求的处理上下文。用 shared_ptr 持有，
    // 这样 uWS 的 onData 回调（可能在 handler 返回之后才触发）
    // 还能安全地访问它。
    struct Ctx {
        Ctx(uWS::HttpRequest* r, uWS::HttpResponse<false>* s, RouteEntry* e)
            : req(r), res(s), entry(e) {}
        ~Ctx() {
            if (flight_)
                flight_->fetch_sub(1, std::memory_order_acq_rel);
        }
        Ctx(const Ctx&) = delete;
        Ctx& operator=(const Ctx&) = delete;
        std::shared_ptr<std::atomic<long long>> flight_;

        Req req;
        Res res;
        RouteEntry* entry = nullptr;
        bool want_body = false;
        // 流式路由：body 边收边处理
        bool streaming = false;
        std::string body;
        // ---- 中间件链（两段）----
        //
        // seg0 = 全局链（所有路由共享，零拷贝）
        // seg1 = 路由专属切面链（可能为空）
        //
        // 有前缀中间件时会额外构建 seg0（按路径过滤过的全局+前缀）。
        //
        // 用 shared_ptr 持有是为了：
        //   * 保证链的生命周期覆盖整个请求处理
        //   * 慢路径构建的临时链能安全存活
        std::shared_ptr<const std::vector<const Middleware*>> seg0_ref;
        std::shared_ptr<const std::vector<Middleware>> seg1_ref;
        const std::vector<const Middleware*>* seg0 = nullptr;
        const std::vector<Middleware>* seg1 = nullptr;
        size_t seg1_base = 0;  // seg1 在「逻辑链」里的起始下标
        // 慢路径（有前缀中间件）：全局/前缀中间件不能直接用共享链
        // （Middleware 不可拷贝），所以这里存**匹配的中间件下标**。
        bool prefix_mode = false;
        // 匹配的中间件在 sorted_mws_ 里的下标（升序）
        //
        // ⚠️ 用 uint32_t 而不是 uint16_t：
        //    uint16_t 最多表示 65535，下标超过时会**截断**
        //    （65536 -> 0），导致跑到完全错误的中间件上。
        //    注册时就限制中间件数量不超过 uint16_t 上限也可以，
        //    但用 uint32_t 更省事，且一个中间件只占 4 字节。
        std::vector<uint32_t> prefix_idx;
    };

    // ---- 分派 ----

    // 把运行时钩子注入 Res
    //
    // ⚠️ 普通分发路径和流式分发路径**共用**这一份实现 ——
    //    以前两边各写一遍，于是：
    //      * 改一个漏了另一个 -> 两条路径行为不一致
    //        （比如流式路径忘了注入 keep-alive 超时，
    //          就留下了 Slowloris 攻击面 —— 而且很难发现）
    //
    //    注入的内容：
    //      * 线程池 —— res.async() 会用它
    //      * 延迟执行钩子 —— SSE 广播线程把 socket 写挪回事件循环线程
    //      * 关键任务钩子 —— SSE 的 done() 走这条路（不可丢弃）
    //      * SSE 存活探测 —— uWS 不通知客户端断开，要自己探测
    //      * keep-alive 空闲超时 —— 防 Slowloris
    void inject_res_hooks(Res& res) {
        // 把线程池注入 Res，res.async() 会用它
        res.set_pool(&pool_);
        // 把「事件循环延迟执行」钩子注入 Res。
        //
        // SSE 广播线程会用它把 socket 写挪回事件循环线程 ——
        // 避免慢客户端把广播线程（和整个服务）卡死。
        res.set_defer_hook([this](std::function<void()> fn) {
            defer(std::move(fn));
        });
        // 把「关键任务」的延迟执行钩子注入 Res。
        //
        // SSE 的 done()（结束响应）走这条路 ——
        // 关键任务不可丢弃（丢了会导致连接泄漏）。
        res.set_defer_critical_hook([this](std::function<void()> fn) {
            defer_critical(std::move(fn));
        });
        // 把「SSE 存活探测」钩子注入 Res。
        //
        // uWS 不会通知「客户端断开」，所以 SSE 要自己定期探测
        // （写心跳 + 看写是否失败）。详见 set_sse_probe_hook() 的说明。
        res.set_sse_probe_hook([this](SseSession* s) {
            register_sse_probe(s);
        });
        // 把 keep-alive 空闲超时注入 Res —— 响应发完后重新装上，
        // 否则 uWS 会把 socket 的超时设成 0（永不超时），留下 Slowloris 攻击面。
        res.set_keep_alive_timeout(keep_alive_timeout_);
    }

    // ---- 请求准入：头部超时 + keep-alive 请求数上限 ----
    // 返回 false 表示已回错误响应，调用方应直接返回。
    bool admit_request(uWS::HttpResponse<false>* res, Res& res_obj) {
        void* key = static_cast<void*>(res);
        auto it = conns_.find(key);
        if (it == conns_.end()) return true;
        auto now = std::chrono::steady_clock::now();
        // header_timeout 只量「建连 → 首个请求头到达」：keep-alive 的后续请求
        // 在连接空闲多久之后才发不该算慢速头部（那是 keep-alive 空闲超时管的）。
        bool first_request = (it->second.requests == 0);
        ++it->second.requests;
        if (first_request && header_timeout_ms_ > 0 &&
            now - it->second.accepted >
                std::chrono::milliseconds(header_timeout_ms_)) {
            res_obj.close_after_response();
            // write_request_timeout 直接对 raw 写响应，Res 自己的 sent_ 不知情；
            // 不标记的话 Ctx 析构时 finalize() 会再 end() 一次（双响应）。
            res_obj.mark_sent();
            detail::write_request_timeout(res, "header timeout");
            return false;
        }
        if (keep_alive_requests_max_ > 0 &&
            it->second.requests > keep_alive_requests_max_) {
            res_obj.header("Connection", "close");
            res_obj.close_after_response();
        }
        return true;
    }

    // ---- 连接拦截器（IP 黑名单 / 白名单），普通与流式共用 ----
    // 返回 false 表示已回拒绝响应，调用方应直接返回。
    // （流式路径以前漏了这一关：黑名单 IP 能直达流式上传 handler。）
    bool accept_client(uWS::HttpResponse<false>* res, uWS::HttpRequest* req) {
        if (!accept_filter_ && !accept_filter2_) return true;
        std::string_view ip = res->getRemoteAddressAsText();
        bool allow = true;
        if (accept_filter2_) {
            std::string_view xff = req->getHeader("x-forwarded-for");
            if (use_xff_ && !xff.empty()) {
                auto comma = xff.find(',');
                ip = xff.substr(0, comma);
                while (!ip.empty() && (ip.front() == ' ' || ip.front() == '\t')) {
                    ip.remove_prefix(1);
                }
            }
            allow = accept_filter2_(ip, xff);
        } else {
            allow = accept_filter_(ip);
        }
        if (!allow) {
            detail::write_error_envelope(
                res, reject_status_,
                Err::make(reject_status_, "CONNECTION_REJECTED",
                          "connection rejected"));
            return false;
        }
        return true;
    }

    // ---- 建请求上下文并做两条分发路径共用的前置步骤 ----
    // 在途计数 + 准入 + 快照 + 路由参数 + 约束检查 + Res 钩子/请求头注入。
    // 任一步拒绝都已回过响应，返回 nullptr，调用方直接返回。
    std::shared_ptr<Ctx> begin_request(RouteEntry* entry, bool want_body,
                                       bool streaming,
                                       uWS::HttpResponse<false>* res,
                                       uWS::HttpRequest* req,
                                       std::vector<std::pair<std::string, std::string>> route_params = {}) {
        auto ctx = std::make_shared<Ctx>(req, res, entry);
        ctx->flight_ = in_flight_;
        in_flight_->fetch_add(1, std::memory_order_acq_rel);
        ctx->want_body = want_body;
        ctx->streaming = streaming;
        if (!admit_request(res, ctx->res)) return nullptr;
        ctx->req.snapshot();
        if (!route_params.empty()) {
            ctx->req.set_params(std::move(route_params));
        }
        if (!entry->constraints.empty() && !check_constraints(*entry, ctx->req)) {
            ctx->res.fail(status::BAD_REQUEST, "invalid path parameter");
            return nullptr;
        }
        inject_res_hooks(ctx->res);
        inject_request_headers(ctx->res, req);
        return ctx;
    }

    void dispatch(RouteEntry* entry, bool want_body,
                  uWS::HttpResponse<false>* res, uWS::HttpRequest* req,
                  std::vector<std::pair<std::string, std::string>> route_params = {}) {
        if (!accept_client(res, req)) return;
        auto ctx = begin_request(entry, want_body, /*streaming=*/false, res, req, std::move(route_params));
        if (!ctx) return;
        try {
            if (want_body) {
                // ---- Expect: 100-continue 处理 ----
                //
                // has_expect 现在由 Res 持有（inject_request_headers 里注入），
                // 所以直接问 res.expect_continue()，
                // 不用再在本地存一份。
                //
                // ⚠️ 重要：uWS 在调用 handler **之前**就自动回了
                //    100 Continue（见 HttpContext::onHttp 里硬编码的
                //    writeContinue）。所以：
                //      * 我们拦不住「自动回 100」这件事本身
                //      * 客户端已经开始上传 body 了
                //
                //    能做的是：
                //      1) auto_expect_continue_ == false 时，
                //         **不要**再额外回 100（continued_ 标记）
                //      2) 用户拒绝时回 417 **并关闭连接** ——
                //         这是唯一能真正阻止大 body 上传的办法
                //         （uWS 会在响应发完后 shutdown+close，
                //          注释原文："hinder clients from keeping to send
                //          their huge data"）。
                //
                //    所以 auto_expect_continue_ 的真实语义是：
                //      true  -> 框架替你回 100（uWS 已经回了，等价于默认）
                //      false -> 由用户自己决定：res.continue_() 或 res.reject_expect()
                if (ctx->res.expect_continue()) {
                    if (!auto_expect_continue_) {
                        // 手动模式：告诉 Res「100 还没回过」，
                        // 这样 res.continue_() 才知道要不要补发。
                        //
                        // 实际上 uWS 已经发过了，所以这里标记成「已回」，
                        // 避免 res.continue_() 重复发第二个 100
                        // （多个 100 Continue 会让部分客户端困惑）。
                        ctx->res.mark_continued();
                    }
                    if (expect_handler_) {
                        bool ok = true;
                        try {
                            ok = expect_handler_(ctx->req, ctx->res);
                        } catch (...) {
                            handle_exception(ctx->req, ctx->res, std::current_exception());
                            return;
                        }
                        if (!ok) {
                            // 回调已经自己回了响应（比如 417），不用再收 body。
                            //
                            // 关键：关闭连接 —— 否则客户端还在传 body，
                            // 我们回 417 也拦不住。
                            ctx->res.close_after_response();
                            return;
                        }
                    }
                }
                collect_body(ctx->res, res, [this, ctx](std::string body) mutable {
                    ctx->body = std::move(body);
                    // ⚠️ 必须把 body 同步到 req 上！
                    //
                    // handler 签名是 (req, res)（wants_body == false）时，
                    // body 只会存在 ctx->body 里，req.body() 会返回空字符串。
                    // 而很多用户习惯用 req.body() 读请求体（更自然，
                    // 不需要多传一个参数），所以这里必须同步过去。
                    //
                    // 流式退化路径（dispatch_streaming）里本来就有这一行，
                    // 普通路径之前漏了 —— 导致所有用 req.body() 的
                    // POST 接口都拿到空 body。
                    ctx->req.set_body(ctx->body);
                    run_chain(ctx);
                });
            } else {
                run_chain(ctx);
            }
        } catch (...) {
            handle_exception(ctx->req, ctx->res, std::current_exception());
        }
    }

    // =========================================================================
    // 流式请求处理
    //
    // 与 collect_body 的区别：
    //   * collect_body：body **整体缓冲**到内存，收齐后才跑 handler
    //   * 流式：handler **先跑**，body 边收边交给 handler 挂的回调
    //
    // 为什么要分开？
    //   文件上传场景，buffered 模式 1GB 文件 = 1GB 内存。
    //   流式模式下内存占用恒定，而且可以边收边落盘 / 边收边校验。
    //
    // 流程：
    //   1. 跑链 -> handler 里调 req.body_stream(cb) 挂上回调
    //   2. 挂 onData，把收到的每块喂给回调
    //   3. body 收完后，**再**跑一次「收尾回调」把响应发出去
    //
    // 关键设计：响应在 body 收完之前**不能**发出去。
    //   uWS 的规则是：响应一旦 end()，就不会再收 body 了。
    //   所以流式 handler 里如果直接 res.text("ok")，body 就收不到。
    //
    //   正确用法（handler 里不直接响应）：
    //     srv.stream_post("/upload", [](const mws::Req& req, mws::Res& res) {
    //         req.body_stream([](std::string_view chunk, bool last) {
    //             fwrite(chunk.data(), 1, chunk.size(), fp);
    //             return true;
    //         });
    //         req.on_stream_end([](const mws::Req& req, mws::Res& res) {
    //             res.text("uploaded");      // 这里才响应
    //         });
    //     });
    //
    //   但这样太啰嗦。所以提供更方便的写法：
    //   - handler 里不调任何 res 响应函数 -> 框架在 body 收完后自动回 200
    //   - req.on_stream_end(cb) -> 收完时执行 cb（可以自定义响应）
    // =========================================================================
    // =========================================================================
    // 把「请求相关的头」注入 Res
    //
    // Res 里的这些方法（file() / content_provider() 的 Range 支持、
    // 条件请求的 304、Expect 的判断）都需要请求头的信息，
    // 但 uWS 的 HttpResponse 上没有 —— 只能在分发时从 request 拿一份塞进去。
    //
    // 为什么要抽出来？
    //   普通分发和流式分发都要做这一套。
    //   之前是抄了两份，结果**流式那份漏了 Expect** ——
    //   导致 res.expect_continue() 在流式请求里永远返回 false。
    //   抄一份漏一份，正是抽函数的理由。
    // =========================================================================
    static void inject_request_headers(Res& res, uWS::HttpRequest* req) {
        // Range 头（content_provider() / file() 会用它）
        res.set_range_header(req->getHeader("range"));
        // 条件请求头（304 / If-Range）
        // 注意：uWS 的 getMethod() 返回**小写**的 method
        res.set_conditional_headers(
            req->getHeader("if-none-match"),
            req->getHeader("if-range"),
            req->getMethod() == "head");
        // Expect: 100-continue
        //
        // uWS 内部会自动回 100 Continue（它自己判断 header 值），
        // 这里只是把「这次请求带没带 Expect」告诉 handler，
        // 让用户知道可以主动回 417 拒绝。
        std::string_view expect_hdr = req->getHeader("expect");
        // ⭐ starts_with（C++20）而不是
        //    `size() >= 15 && compare(0, 15, "100-continue") == 0`：
        //    * starts_with 自带长度检查，短字符串安全 —— 不需要额外守卫
        //    * 原来那个 `15` 是手数的，和字面量长度重复 —— 改字面量就可能漏改
        bool has_expect = detail::expect_continue_value(expect_hdr);
        res.set_expect_continue(has_expect);
    }
    void dispatch_streaming(RouteEntry* entry, uWS::HttpResponse<false>* res,
                            uWS::HttpRequest* req) {
        if (!accept_client(res, req)) return;
        auto ctx = begin_request(entry, /*want_body=*/true, /*streaming=*/true, res, req);
        if (!ctx) return;
        // ---- 挂 onAborted（必须在 handler 返回前挂，否则 uWS 会 terminate）----
        //
        // ⚠️ **不能**用 res->onAborted(...)：
        //
        //   uWS 的 onAborted 是**单槽**（赋值语义）：
        //       httpResponseData->onAborted = std::move(handler);
        //
        //   而 Res 的构造函数**已经**注册了一个 onAborted
        //   （置 aborted 标志 + 跑用户的 on_abort 回调）。
        //   这里再注册一次会把**前面那个覆盖掉** ——
        //   后果是 Res::aborted() 永远返回 false，
        //   而且所有 res.on_abort(...) 回调永远不会被触发。
        //
        //   用 on_abort()（追加语义）就没事：
        //   回调挂到 Res 自己的 AbortState 上，
        //   由 Res 构造函数注册的那个 onAborted 统一分发。
        //
        //   （Res 构造函数已经挂了 onAborted，所以 uWS 的 terminate 条件
        //     本来就满足了 —— 这里只是额外挂一个「客户端断了就别收了」的标记。）

        // 先跑链，让 handler 挂上流式回调
        run_chain(ctx);

        // handler 已经自己回了响应（比如直接 413）—— 不用再收 body
        if (ctx->res.responded()) return;

        // ---- multipart 模式 ----
        //
        // 如果 handler 调了 req.multipart(...)，body 不是原始字节流，
        // 而是结构化的 multipart 报文 —— 需要先用 parser 解析。
        auto parser = ctx->req.mp_parser_ptr();
        if (parser) {
            auto finished = std::make_shared<bool>(false);
            size_t limit = max_body_;

            res->onData([finished, limit, res, parser, this, ctx](
                            std::string_view chunk, bool is_last) {
                if (*finished) return;

                if (limit > 0 &&
                    parser->bytes_received() + chunk.size() > limit) {
                    *finished = true;
                    // 直接对 raw 写响应，Res 的 sent_ 不知情；不标记的话
                    // Ctx 析构时 finalize() 会再写一次（双响应 / 协议错乱）。
                    // 同时关连接，否则客户端会继续上传、连接一直挂在 Established。
                    ctx->res.mark_sent();
                    ctx->res.close_after_response();
                    detail::write_payload_too_large(res);
                    return;
                }

                parser->feed(chunk);
                if (!parser->ok()) {
                    // 解析出错（或者用户中止了）
                    *finished = true;
                    ctx->res.mark_sent();
                    ctx->res.close_after_response();
                    detail::write_error_envelope(
                        res, 400,
                        Err::bad_request("INVALID_BODY", parser->error()));
                    return;
                }
                if (is_last) {
                    *finished = true;
                    parser->finish();
                    finish_stream(ctx);
                }
            });
            return;
        }

        auto stream = ctx->req.body_stream_ptr();
        if (!stream || !stream->has_handler()) {
            // handler 没挂流式回调 —— 退化成普通模式（缓冲 body）
            collect_body(ctx->res, res, [this, ctx](std::string body) mutable {
                ctx->body = std::move(body);
                ctx->req.set_body(std::move(ctx->body));
                // 已经跑过链了，这里只需要把 body 交给 handler
                // （handler 是 streaming 类型，重新调用一次）
                invoke_body(ctx);
            });
            return;
        }

        // ---- 挂 onData，开始流式接收 ----
        auto finished = std::make_shared<bool>(false);
        size_t limit = max_body_;

        res->onData([finished, limit, res, stream, this, ctx](
                        std::string_view chunk, bool is_last) {
            if (*finished) return;

            if (limit > 0 && stream->bytes_received() + chunk.size() > limit) {
                *finished = true;
                ctx->res.mark_sent();
                ctx->res.close_after_response();
                detail::write_payload_too_large(res);
                return;
            }

            bool cont = stream->feed(chunk, is_last);
            if (!cont) {
                // 回调返回 false —— 用户要中止
                *finished = true;
                ctx->res.mark_sent();
                ctx->res.close_after_response();
                detail::write_error_envelope(
                    res, 499,
                    Err::make(499, "CLIENT_ABORTED", "client aborted"));
                return;
            }
            if (is_last) {
                *finished = true;
                finish_stream(ctx);
            }
        });
    }

    // ---- 流式收尾 ----
    //
    // body 收完了。此时：
    //   * 如果用户挂了 on_stream_end 回调 -> 执行它（用户自己响应）
    //   * 否则 -> 自动回一个 200（空 body）
    void finish_stream(std::shared_ptr<Ctx> ctx) {
        // 用户自定义的收尾处理
        auto cb = ctx->req.take_stream_end();
        if (cb) {
            try {
                cb(ctx->req, ctx->res);
            } catch (...) {
                handle_exception(ctx->req, ctx->res, std::current_exception());
            }
            if (!ctx->res.responded()) {
                // 用户回调没响应 —— 兜底
                ctx->res.text("");
            }
            return;
        }

        // 没挂收尾回调：用户如果在 handler 里已经响应了，就不用再动
        if (ctx->res.responded()) return;

        // 默认：回 200 空 body
        ctx->res.text("");
    }

    // 流式模式下 body 已经收完，交给 handler
    void invoke_body(std::shared_ptr<Ctx> ctx) {
        try {
            if (ctx->entry->wants_body) {
                ctx->entry->body_handler(ctx->req, ctx->res, std::move(ctx->body));
            } else {
                ctx->entry->handler(ctx->req, ctx->res);
            }
        } catch (...) {
            handle_exception(ctx->req, ctx->res, std::current_exception());
        }
    }

    // 收集完整 body
    //
    // 重要：uWS 的规则是「handler 返回时如果没有响应，
    // 就必须已经挂上 onAborted 回调，否则 std::terminate()」。
    // 带 body 的请求属于「延迟响应」，所以这里必须挂 onAborted。
    //
    // ⚠️ **不能**直接用 res->onAborted(...)：
    //
    //   uWS 的 onAborted 是**单槽**（赋值，不是追加）：
    //       httpResponseData->onAborted = std::move(handler);
    //
    //   而 Res 的构造函数**已经**注册了一个 onAborted
    //   （用来置 aborted 标志 + 跑用户的 on_abort 回调）。
    //
    //   如果这里再调一次 res->onAborted(...)，
    //   **前面那个就被覆盖掉了** —— 后果：
    //     * Res::aborted() 永远返回 false
    //       -> 异步 handler 以为客户端还连着 -> 往死 socket 写
    //     * 所有 res.on_abort(...) 回调**永远不会被触发**
    //       -> SSE 订阅者永远留在 topic 里（内存泄漏）
    //       -> 限流/清理逻辑不执行
    //
    //   所以这里改用 Res::on_abort() —— 它是**追加**语义，
    //   会把回调挂到 Res 自己的 AbortState 上，
    //   由 Res 构造函数注册的那个 onAborted 统一分发。
    void collect_body(Res& res_obj, uWS::HttpResponse<false>* res,
                      std::function<void(std::string)> done) {
        auto buffer = std::make_shared<std::string>();
        auto finished = std::make_shared<bool>(false);
        size_t limit = max_body_;
        // 按值捕获起始时刻（time_point 仅 8 字节），避免每请求一次堆分配；
        // 两个上限都关时下面完全跳过时钟检查（热路径零开销）。
        auto body_start = std::chrono::steady_clock::now();
        long long body_timeout_ms = body_timeout_ms_;
        size_t body_min_rate = body_min_rate_;

        // 客户端中途断开时，丢弃这次请求（避免往已关闭的 socket 写）
        //
        // ⚠️ 用 on_abort()（追加语义），不要用 res->onAborted()（单槽，会覆盖）。
        res_obj.on_abort([finished]() { *finished = true; });

        res->onData([buffer, done, finished, limit, res, body_start,
                     body_timeout_ms, body_min_rate, &res_obj](
                        std::string_view chunk, bool is_last) {
            if (*finished) return;  // 已被 abort
            if (body_timeout_ms > 0 || body_min_rate > 0) {
                auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - body_start).count();
                if (body_timeout_ms > 0 && elapsed > body_timeout_ms) {
                    *finished = true;
                    res_obj.mark_sent();
                    res_obj.close_after_response();
                    detail::write_request_timeout(res, "body timeout");
                    return;
                }
                // 整数交叉相乘避免浮点与 -Wconversion：bytes/elapsed_ms*1000 < rate
                if (body_min_rate > 0 && elapsed >= 2000 &&
                    buffer->size() * 1000ull <
                        static_cast<unsigned long long>(body_min_rate) *
                            static_cast<unsigned long long>(elapsed)) {
                    *finished = true;
                    res_obj.mark_sent();
                    res_obj.close_after_response();
                    detail::write_request_timeout(res, "body too slow");
                    return;
                }
            }

            // ---- 大小限制（防止超大 body 打爆内存）----
            //
            // 没有限制的话，一个 10GB 的 Content-Length 就能把内存吃光。
            // 这是最容易被利用的 DoS 手法之一，必须在框架层兜住。
            if (limit > 0 && buffer->size() + chunk.size() > limit) {
                *finished = true;
                // 直接回 413 并断开，不继续收数据
                res_obj.mark_sent();
                res_obj.close_after_response();
                detail::write_payload_too_large(res);
                return;
            }

            buffer->append(chunk);
            if (is_last) {
                *finished = true;
                done(*buffer);
            }
        });
    }

    // ---- 中间件链 ----
    void run_chain(std::shared_ptr<Ctx> ctx) {
        // ---- 热路径优化 ----
        //
        // 以前每个请求都要：
        //   1) new 一个 vector 收集中间件
        //   2) stable_sort 排序
        //   3) new 一个 vector 拼装链
        // 这在每秒几万请求时是明显的浪费。
        //
        // 现在：
        //   * 全局/前缀中间件在 setup_app() 里就排好序（sorted_mws_）
        //   * 每条路由的完整链在路由注册时就拼好（entry->chain）
        //   * 请求到来时只是「按 prefix 过滤 + 拷贝指针」，不再排序
        //
        // 绝大多数服务没有前缀中间件，此时链是固定的，
        // 直接用预拼好的 chain，连过滤都省了。

        const auto& entry = *ctx->entry;

        // 快路径：没有前缀中间件 -> 直接用路由预拼好的链（零拷贝）
        //
        // 链分两段：
        //   seg0 = 全局链（所有路由共享）
        //   seg1 = 路由专属切面链
        if (!has_prefix_mw_) {
            ctx->seg0_ref = entry.global_chain;
            ctx->seg0 = entry.global_chain ? entry.global_chain.get() : nullptr;
            ctx->seg1_ref = entry.own_chain;
            ctx->seg1 = entry.own_chain ? entry.own_chain.get() : nullptr;
            ctx->seg1_base = ctx->seg0 ? ctx->seg0->size() : 0;
        } else {
            // 慢路径：有前缀中间件 -> 需要按路径过滤
            //
            // ⚠️ 这里必须构建「自己的」链 —— 因为前缀过滤的结果
            //    因路径而异，不能用共享的全局链。
            //
            //    但是 Middleware 是 MoveOnlyFn（不可拷贝）！
            //    所以这里不能 push_back(mw->fn) —— 那会 move 掉原中间件。
            //
            //    解法：慢路径的链存「索引」而不是存 Middleware 本身。
            //    下面用 mws_ref + mws_idx 两级下标。
            ctx->prefix_mode = true;
            ctx->prefix_idx.clear();
            ctx->prefix_idx.reserve(sorted_mws_.size());
            std::string_view path = ctx->req.path();
            for (size_t i = 0; i < sorted_mws_.size(); ++i) {
                const auto* mw = sorted_mws_[i];
                if (mw->prefix.empty() || path.starts_with(mw->prefix)) {
                    ctx->prefix_idx.push_back(static_cast<uint32_t>(i));
                }
            }
            ctx->seg1_ref = entry.own_chain;
            ctx->seg1 = entry.own_chain ? entry.own_chain.get() : nullptr;
            ctx->seg1_base = 0;  // 慢路径下 seg1_base 无意义
        }

        // ---- 延迟响应 ----
        //
        // 为什么要延迟？
        //   Around 切面（next() 前后都能执行）在 next() 返回后还想改响应头，
        //   比如打一个 x-elapsed-us。如果 handler 里 res.json() 就立刻
        //   把响应写了 socket，切面的后置逻辑就来不及生效。
        //
        //   所以这里先把响应缓存起来，等整条链退栈后再统一发出。
        //
        // 什么时候需要延迟？
        //   只有当链上有「可能写响应头」的切面时才需要。
        //   为了不多一次内存拷贝，这里按需开启：
        //   - 有 per-route 切面      -> 开
        //   - 有用户注册的中间件      -> 开（用户可能改 header）
        //   - 都没有                  -> 不开（直接写，零开销）
        //
        // 流式接口（write/end_stream）始终是即时写出的，不受延迟影响。
        //
        // 后置切面（after）也需要延迟响应 —— 它要在响应写出**之前**
        // 改 header / 状态码，否则改了也没用。
        //
        // ⚠️ per-route 切面要看 **own_chain**（真正会被执行的那条链），
        //    不要看 entry.aspects：
        //
        //    setup_app() 里构建 own_chain 时是这么写的：
        //        for (auto& a : e.aspects) own->push_back(std::move(a));
        //    —— 元素被 **move 走**了（变成空的 MoveOnlyFn），
        //       虽然 vector 的**长度**没变（所以 .empty() 仍然是 false），
        //       但内容已经空了。
        //
        //    现在两个条件都成立（长度不变 + own_chain 非空），
        //    判断结果一样 —— 但用 own_chain 语义更准确：
        //    它直接回答「这条路由的切面链上真的有东西要执行吗」。
        bool need_deferred = (entry.own_chain && !entry.own_chain->empty()) ||
                             !mws_.empty() ||
                             !afters_.empty();
        if (need_deferred) {
            ctx->res.enable_deferred();
        }

        invoke(ctx, 0);

        // ---- 后置切面（After）----
        //
        // 在链退栈、响应还没写出去的时候执行。
        // 这样后置切面可以：
        //   * 读响应状态码（做访问日志）
        //   * 追加 / 修改响应头
        //   * 甚至改状态码或 body
        if (!sorted_afters_.empty()) {
            run_afters(ctx);
        }

        // 链退栈了 -> 把缓存的响应发出去
        if (need_deferred) {
            ctx->res.flush_deferred();
        }
    }

    // 执行所有匹配的后置切面
    void run_afters(std::shared_ptr<Ctx> ctx) {
        // 快路径：没有任何带前缀的后置切面 -> 全部匹配，
        // 省掉每个切面一次的 starts_with 判断。
        //
        // ⚠️ 这和 has_prefix_mw_ 是**对称**的：
        //    中间件链有「无前缀 = 走预拼好的共享链」快路径，
        //    后置切面链有「无前缀 = 不用过滤」快路径。
        if (!has_prefix_after_) {
            for (const auto* a : sorted_afters_) {
                try {
                    a->fn(ctx->req, ctx->res);
                } catch (...) {
                    // 后置切面抛异常不应该影响已经生成的响应。
                    // 记录一下然后继续跑下一个。
                    std::fprintf(stderr, "[mws] 后置切面抛出异常（已忽略）\n");
                }
            }
            return;
        }

        std::string_view path = ctx->req.path();
        for (const auto* a : sorted_afters_) {
            // 前缀过滤（全局切面 prefix 为空，永远匹配）
            if (!a->prefix.empty() && !path.starts_with(a->prefix)) {
                continue;
            }
            try {
                a->fn(ctx->req, ctx->res);
            } catch (...) {
                // 后置切面抛异常不应该影响已经生成的响应。
                // 记录一下然后继续跑下一个。
                std::fprintf(stderr, "[mws] 后置切面抛出异常（已忽略）\n");
            }
        }
    }

    // 取链上的第 idx 个中间件。
    //
    // 链分两段：
    //   * 快路径（无前缀中间件）：seg0 = 共享的全局链，seg1 = 路由专属切面
    //   * 慢路径（有前缀中间件）：seg0 用 prefix_idx 索引 sorted_mws_
    //
    // 返回 nullptr 表示链已走完。
    const Middleware* chain_at(const Ctx& ctx, size_t idx) const {
        if (ctx.prefix_mode) {
            if (idx < ctx.prefix_idx.size()) {
                return &sorted_mws_[ctx.prefix_idx[idx]]->fn;
            }
            // 慢路径下 seg1 接在 prefix_idx 之后
            if (ctx.seg1) {
                size_t j = idx - ctx.prefix_idx.size();
                if (j < ctx.seg1->size()) {
                    return &(*ctx.seg1)[j];
                }
            }
            return nullptr;
        }
        // 快路径
        if (ctx.seg0) {
            if (idx < ctx.seg0->size()) {
                // seg0 存的是指针（指向 mws_ 里的 Middleware）
                return (*ctx.seg0)[idx];
            }
        }
        if (ctx.seg1) {
            size_t j = idx - (ctx.seg0 ? ctx.seg0->size() : 0);
            if (j < ctx.seg1->size()) {
                return &(*ctx.seg1)[j];
            }
        }
        return nullptr;
    }

    void invoke(std::shared_ptr<Ctx> ctx, size_t idx) {
        const Middleware* mw = chain_at(*ctx, idx);
        if (mw) {
            // ---- Next 的构造：零堆分配 ----
            //
            // 以前是 `Next next = [this, ctx, idx]{...}` ——
            // 那是个 std::function，捕获 32 字节 -> **必然堆分配**。
            // 每个中间件、每个请求都 malloc + free 一次。
            //
            // 现在用 Next 的「无分配构造」：
            //   * ctx_ / fn_  是两个指针
            //
            // ⚠️ ctx_ 是 void*，指向栈上的一个 InvokeState ——
            //    那个结构体在 invoke() 的栈帧里，
            //    中间件调用期间一直有效（next() 只能在调用期间调）。
            //
            //    结论：next() 只在中间件调用期间有效。
            //    这是所有「洋葱模型」中间件的通用约定
            //    （express / koa 的 next 也是这样）。
            InvokeState st{this, std::move(ctx), idx};
            Next next(&st, &invoke_next);
            try {
                auto* sp = static_cast<InvokeState*>(next.raw_ctx());
                (*mw)(sp->req(), sp->res(), next);
            } catch (...) {
                auto* sp = static_cast<InvokeState*>(next.raw_ctx());
                handle_exception(sp->req(), sp->res(), std::current_exception());
            }
            return;
        }

        try {
            if (ctx->entry->wants_body) {
                ctx->entry->body_handler(ctx->req, ctx->res, std::move(ctx->body));
            } else {
                ctx->entry->handler(ctx->req, ctx->res);
            }
        } catch (...) {
            handle_exception(ctx->req, ctx->res, std::current_exception());
        }
    }

    // Next 的类型擦除载体（栈上，调用期间有效）
    struct InvokeState {
        Server* server;
        std::shared_ptr<Ctx> ctx;
        size_t idx;

        Req& req() { return ctx->req; }
        Res& res() { return ctx->res; }
    };

    static void invoke_next(void* p) {
        auto* st = static_cast<InvokeState*>(p);
        st->server->invoke(st->ctx, st->idx + 1);
    }

    void handle_exception(const Req& r, Res& rs, std::exception_ptr eptr) {
        // ⚠️ 响应已经写出去了就不要再写错误响应 ——
        //    否则 uWS 会在「已发出的响应上再 end()」，直接崩。
        //
        //    典型场景：handler 写了响应之后又抛异常
        //      res.text("partial");
        //      throw std::runtime_error("boom");
        //
        //    这种情况下 500 写不进去（连接已经结束了），
        //    能做的只是记日志。
        const bool already_sent = rs.responded();

        if (error_handler_) {
            try {
                error_handler_(r, rs, eptr);
                return;
            } catch (...) {
                // error_handler 自己抛了，落到下面
            }
        }
        if (already_sent) return;

        try {
            std::rethrow_exception(eptr);
        } catch (const std::exception& e) {
            rs.fail(status::INTERNAL_SERVER_ERROR, e.what());
        } catch (...) {
            rs.fail(status::INTERNAL_SERVER_ERROR, "internal error");
        }
    }

    std::unique_ptr<uWS::App> app_;
    // 事件循环的裸指针（run_loop() 启动时写入）。
    //
    // 跨线程 defer() / stop() 需要唤醒它。不能每次调 uWS::Loop::get()：
    // 那是 thread_local 的，在别的线程上会**新建**一个假 loop（泄漏资源，
    // 且唤醒的是假 loop）。所以存下来，只对真正的那个唤醒。
    // 生命周期：run_loop() 运行期间有效；stop 之后停用即忽略唤醒。
    std::atomic<us_loop_t*> loop_ptr_{nullptr};
    // 停机标志：stop() 置位，run_loop() 每轮检查。
    //
    // 必须是 atomic —— stop() 可能在另一个线程调用（比如信号处理线程）。
    std::atomic<bool> stop_requested_{false};
    // 跨线程任务队列（defer）
    //
    // defer() 从任意线程 push，run_loop() 每轮在事件循环线程上 drain。
    //
    // 为什么用 deque：
    //   任务在 push 和执行之间可能跨越很多轮循环，
    //   deque 的 push_back 不会让已有元素的引用/指针失效
    //   （vector 扩容会 —— 那会让排队中的 std::function 全部搬家）。
    //
    // ⚠️ 用 DeferTask（带 critical 标记）而不是裸 std::function：
    //    关键任务（defer_critical）**不参与**容量淘汰，
    //    但和普通任务在**同一个队列**里（FIFO 顺序必须保持）。
    std::deque<DeferTask> defer_q_;
    std::mutex defer_mtx_;
    // 跨线程任务队列的**容量上限**。
    //
    // 生产者（业务线程）可能比消费者（事件循环）快 ——
    // 极端情况下（死循环广播）队列会无限增长，把内存撑爆。
    //
    // 上限的作用是「有界化」：超出就丢最旧的（见 defer()）。
    //
    // 取值：8192 足够正常业务用（一个事件循环毫秒级能处理掉几百个），
    // 同时又能在极端情况下把内存占用限制在几百 KB 量级。
    static constexpr size_t kDeferQueueMax = 8192;
    // 关键任务数量的**额外容忍上限**。
    //
    // 关键任务 = 「丢了会导致资源泄漏」的动作
    // （比如 SSE 的 done() —— 丢了 socket 永远不结束）。
    //
    // 它们不参与普通队列的淘汰，所以队列最多能到
    //     kDeferQueueMax + kDeferCriticalMax
    // 个任务。超出这个数就丢最旧的（兜底，防 OOM）。
    //
    // 正常情况下这个数永远碰不到
    // （每个连接最多一两个 end()），
    // 所以 4096 是「理论上碰不到，但万一碰了也不会 OOM」的值。
    static constexpr size_t kDeferCriticalMax = 4096;
    // ---- SSE 存活探测名单 ----
    //
    // 存放待探测的 SSE 会话（弱引用）。
    //
    // ⚠️ 弱引用（weak_ptr）而不是强引用：
    //   Server 绝不能因为探测而「钉住」会话 ——
    //   SSE 会话可能活很久（甚至直到服务器关闭），
    //   强引用会导致会话永远不被回收 -> 内存泄漏。
    //
    //   会话销毁后 weak_ptr 自动 expired()，探测时安全跳过。
    std::vector<std::weak_ptr<SseProbeEntry>> sse_probes_;
    std::mutex sse_probe_mtx_;
    // SSE 探测的间隔（毫秒）
    //
    // 取值权衡：
    //   * 太频繁 -> 每个会话每秒被探测多次，白白消耗 CPU
    //   * 太稀疏 -> 客户端断开后，「停止推送」的延迟变大
    //
    // 250ms 是个平衡点：断开后最多 250ms 就停止推送，
    // 而每秒每会话只有 4 次探测（几乎可以忽略）。
    static constexpr int kSseProbeIntervalMs = 250;
    // 用 deque 而不是 vector：deque 的 push_back **不会**让已有元素的引用/指针失效。
    // 而 RouteEntry* 会被存进 RouteMatcher 和 uWS 的 handler lambda 里，
    // 必须保证地址稳定。
    std::deque<RouteEntry> routes_;
    // 带约束的路由（走 mws 自己的路由器）
    RouteMatcher matcher_;
    // WebSocket 路由注册器（type-erased，move-only）
    std::vector<MoveOnlyFn<void(uWS::App&)>> ws_registrars_;
    std::vector<MwEntry> mws_;   // 全部中间件 / 切面（按优先级排序执行）
    // 排序后的中间件指针（setup_app 时构建，避免每请求排序）
    // sorted_mws_ 里存的是指向 mws_ 元素的裸指针。
    //
    // ⚠️ 不是 const：setup_app() 之后 mws_ 里的中间件**本体**仍然保留
    //    （全局链存的是指向它们的指针，不是 move 走）。
    //    所以排序结果必须一直有效，不能被重新排序。
    //
    //    （以前 setup_app() 会把全局中间件 move 进共享链，
    //      导致慢路径下全局中间件被静默跳过 —— 已修复。）
    std::vector<MwEntry*> sorted_mws_;
    // ---- 后置切面 ----
    std::vector<AfterEntry> afters_;
    // 排序后的后置切面指针（setup_app 时构建）
    std::vector<const AfterEntry*> sorted_afters_;
    // 是否存在「按前缀生效」的后置切面（有则运行时需要路径过滤）
    bool has_prefix_after_ = false;
    // 是否存在「按前缀生效」的中间件（有则运行时需要路径过滤）
    bool has_prefix_mw_ = false;
    // setup_app() 是否已执行（之后禁止再改中间件/路由）
    bool setup_done_ = false;
    size_t seq_ = 0;             // 注册序号，用于同优先级下的稳定排序
    ErrorHandler error_handler_;
    // ---- 兜底路由 ----
    Handler fallback_;
    BodyHandler fallback_body_;
    bool fallback_wants_body_ = false;
    // 用户是否自己注册过 HEAD 路由。
    //
    // 兜底路由会注册 `head("/*")` 让 HEAD 请求也能走到兜底，
    // 但 uWS 的 add() 会先 remove 同 pattern 的旧 handler ——
    // 会把用户注册的 `srv.head("/*")` 覆盖掉（HEAD 请求全 404）。
    //
    // 所以记下来，setup_app 时只在用户没注册过 HEAD 路由时才装兜底的 HEAD。
    bool has_user_head_route_ = false;
    ThreadPool pool_;
    // 请求体大小上限（0 = 不限制），默认 8 MB
    size_t max_body_ = 8 * 1024 * 1024;
    int keep_alive_timeout_ = 10;
    // 安全默认：有界连接/超时/复用上限（显式传 0 可恢复“不限制”）
    size_t max_connections_ = 1024;
    long long header_timeout_ms_ = 10000;
    long long body_timeout_ms_ = 30000;
    size_t body_min_rate_ = 0;
    size_t keep_alive_requests_max_ = 1000;
    long long drain_timeout_ms_ = 0;
    bool exclusive_port_ = false;
    std::shared_ptr<std::atomic<long long>> in_flight_ =
        std::make_shared<std::atomic<long long>>(0);
    struct ConnInfo {
        std::chrono::steady_clock::time_point accepted;
        size_t requests = 0;
    };
    std::unordered_map<void*, ConnInfo> conns_;
    std::atomic<long long> conn_count_{0};
    std::vector<struct us_listen_socket_t*> listen_socks_;

    // ---- 连接拦截器 ----
    AcceptFilter accept_filter_;
    AcceptFilter2 accept_filter2_;
    bool use_xff_ = false;
    int reject_status_ = status::FORBIDDEN;

    // ---- 自定义 HTTP 方法 ----
    //
    // 复用 RouteEntry 的结构（handler / body_handler / 中间件链），
    // 只是 method 字段存的是自定义方法名。
    using CustomMethod = RouteEntry;
    std::vector<CustomMethod> custom_methods_;

    // 是否自动应答 Expect: 100-continue
    bool auto_expect_continue_ = true;
    // Expect 处理回调
    ExpectHandler expect_handler_;

    // 简单的路径模式匹配（支持尾部 * 和 :param 占位）
    //
    //   "/api/*"        匹配 "/api/..." 的所有路径
    //   "/user/:id"     匹配 "/user/123"（:id 匹配一段）
    //   "/exact"        只匹配完全相同的
    [[nodiscard]] static bool match_pattern(std::string_view pattern, std::string_view url) {
        // url 可能带 query，先剥掉
        if (auto q = url.find('?'); q != std::string_view::npos) {
            url = url.substr(0, q);
        }
        if (pattern == "*") return true;

        // 尾部通配
        if (!pattern.empty() && pattern.back() == '*') {
            std::string_view prefix = pattern.substr(0, pattern.size() - 1);
            // ⭐ starts_with（C++20）—— 自带长度检查，
            //    不用手写 `url.size() >= prefix.size() &&`。
            return url.starts_with(prefix);
        }

        // 逐段比较（:param 匹配任意一段）
        size_t pi = 0, ui = 0;
        while (pi < pattern.size()) {
            if (pattern[pi] == ':') {
                // 跳到下一个 '/'
                size_t next = pattern.find('/', pi);
                size_t seg_end = (next == std::string_view::npos)
                                     ? pattern.size() : next;
                // URL 里对应的一段
                size_t u_end = url.find('/', ui);
                if (u_end == std::string_view::npos) u_end = url.size();
                if (u_end == ui) return false;   // 空段不匹配
                ui = u_end;
                pi = seg_end;
                continue;
            }
            if (ui >= url.size() || url[ui] != pattern[pi]) return false;
            ++pi;
            ++ui;
        }
        return ui == url.size();
    }
};

// ===========================================================================
// RouteGroup —— 路由分组（定义）
// ===========================================================================
class RouteGroup {
public:
    RouteGroup(Server* srv, std::string prefix)
        : srv_(srv), prefix_(std::move(prefix)) {}

    // 前缀拼接规则：
    //   "/api" + "/v1"  -> "/api/v1"
    //   "/api" + ""     -> "/api"
    //   "/api" + "/"    -> "/api"
    [[nodiscard]] static std::string join(std::string_view base, std::string_view sub) {
        if (sub.empty() || sub == "/") return std::string(base);
        std::string out(base);
        if (out.empty()) {
            out = "/";
        } else if (out.back() != '/') {
            out += '/';
        }
        // 去掉 sub 前面的 '/'
        while (!sub.empty() && sub.front() == '/') sub.remove_prefix(1);
        out += sub;
        return out;
    }

    // ---- 嵌套分组 ----
    [[nodiscard]] RouteGroup group(std::string sub) {
        return RouteGroup(srv_, join(prefix_, sub));
    }

    [[nodiscard]] std::string prefix() const { return prefix_; }

    // ---- 注册路由（自动加前缀）----
    //
    // 和 Server 一样支持三种尾参形态（切面 / 元数据），
    // 所以这里也是每个动词一个变参模板，不用写两套。
    template <typename F, typename... Rest>
    void get(std::string pattern, F&& f, Rest&&... rest) {
        srv_->get(join(prefix_, pattern), std::forward<F>(f),
                  std::forward<Rest>(rest)...);
    }
    template <typename F, typename... Rest>
    void post(std::string pattern, F&& f, Rest&&... rest) {
        srv_->post(join(prefix_, pattern), std::forward<F>(f),
                   std::forward<Rest>(rest)...);
    }
    template <typename F, typename... Rest>
    void put(std::string pattern, F&& f, Rest&&... rest) {
        srv_->put(join(prefix_, pattern), std::forward<F>(f),
                  std::forward<Rest>(rest)...);
    }
    template <typename F, typename... Rest>
    void patch(std::string pattern, F&& f, Rest&&... rest) {
        srv_->patch(join(prefix_, pattern), std::forward<F>(f),
                    std::forward<Rest>(rest)...);
    }
    template <typename F, typename... Rest>
    void del(std::string pattern, F&& f, Rest&&... rest) {
        srv_->del(join(prefix_, pattern), std::forward<F>(f),
                  std::forward<Rest>(rest)...);
    }
    template <typename F, typename... Rest>
    void head(std::string pattern, F&& f, Rest&&... rest) {
        srv_->head(join(prefix_, pattern), std::forward<F>(f),
                   std::forward<Rest>(rest)...);
    }
    template <typename F, typename... Rest>
    void options(std::string pattern, F&& f, Rest&&... rest) {
        srv_->options(join(prefix_, pattern), std::forward<F>(f),
                      std::forward<Rest>(rest)...);
    }
    template <typename F, typename... Rest>
    void any(std::string pattern, F&& f, Rest&&... rest) {
        srv_->any(join(prefix_, pattern), std::forward<F>(f),
                  std::forward<Rest>(rest)...);
    }
    // 非标准 HTTP 方法（和 Server::method() 对称）
    template <typename F, typename... Rest>
    void method(std::string verb, std::string pattern, F&& f, Rest&&... rest) {
        srv_->method(std::move(verb), join(prefix_, pattern),
                     std::forward<F>(f), std::forward<Rest>(rest)...);
    }

    // ---- 流式路由（自动加前缀）----
    //
    // （以前分组里没有流式路由 —— 只能写 srv_->stream_post("/api/x", ...)。
    //  现在和普通路由一样，前缀自动拼上。）
    template <typename F, typename... Rest>
    void stream_post(std::string pattern, F&& f, Rest&&... rest) {
        srv_->stream_post(join(prefix_, pattern), std::forward<F>(f),
                          std::forward<Rest>(rest)...);
    }
    template <typename F, typename... Rest>
    void stream_put(std::string pattern, F&& f, Rest&&... rest) {
        srv_->stream_put(join(prefix_, pattern), std::forward<F>(f),
                         std::forward<Rest>(rest)...);
    }
    template <typename F, typename... Rest>
    void stream_patch(std::string pattern, F&& f, Rest&&... rest) {
        srv_->stream_patch(join(prefix_, pattern), std::forward<F>(f),
                           std::forward<Rest>(rest)...);
    }
    template <typename F, typename... Rest>
    void stream_delete(std::string pattern, F&& f, Rest&&... rest) {
        srv_->stream_delete(join(prefix_, pattern), std::forward<F>(f),
                            std::forward<Rest>(rest)...);
    }

    // ---- 分组级中间件（只对该前缀下的路由生效）----
    void use(Middleware mw) { srv_->use(prefix_, std::move(mw)); }
    void use(Middleware mw, int priority) { srv_->use(prefix_, std::move(mw), priority); }

    // ---- 分组级全局切面 ----
    template <typename A>
        requires AspectLike<A>
    void use_aspect(A&& a) {
        srv_->use(prefix_, as_middleware(std::forward<A>(a)));
    }

private:
    Server* srv_;
    std::string prefix_;
};

// ---- Server::group（定义在 RouteGroup 之后）----
inline RouteGroup Server::group(std::string prefix) {
    return RouteGroup(this, std::move(prefix));
}

}  // namespace mws

#endif // MWS_MOD_MWS
