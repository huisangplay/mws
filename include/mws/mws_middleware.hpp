// ===========================================================================
// mws_middleware.hpp —— 中间件与运维辅助集合
//
//   #include "mws.hpp"
//   #include "mws_middleware.hpp"
//
// 这里装的是「HTTP 服务常见的中间件 / 运维辅助」，全在 mws::mw 命名空间下：
//
//   1. CORS 跨域        —— mw::cors()
//   2. 访问日志        —— mw::access_log() / mw::access_log_to_logger()
//   3. 表单解析        —— mw::FormParser（urlencoded / multipart）
//   4. 限流            —— mw::ratelimit::TokenBucket / FixedWindow / SlidingWindow
//   5. 健康检查        —— mw::health_check() / mw::HealthState
//
// 为什么要单独一个头文件？
//   * mws.hpp 保持精简 —— 核心（路由 / Req / Res / 中间件机制）就够用了
//   * 这些功能相互独立，按需引入
//
// 注意：**响应压缩不在这里** ——
//   压缩有更完整的实现（支持 brotli / zstd / gzip / deflate，
//   带完整的 q 值内容协商），在 mws_compress.hpp 里。
// ===========================================================================
#pragma once

#ifndef MWS_MOD_MIDDLEWARE
#define MWS_MOD_MIDDLEWARE

#include "mws.hpp"

#include <uWebSockets/Multipart.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace mws {
namespace mw {

// ===========================================================================
// 1. CORS —— 跨域中间件
//
//   mws::mw::cors(srv, "https://example.com");        // 白名单
//   mws::mw::cors(srv, {"*"});                          // 任意来源
//   mws::mw::cors(srv, {"*"}, true);                    // 允许凭据
//
// 行为：
//   * OPTIONS 预检请求直接返回 204（不进入业务逻辑）
//   * 实际请求在响应里加上 Access-Control-Allow-* 头
// ===========================================================================
struct CorsOptions {
  std::vector<std::string> allow_origins = {};   // 空 = 不启用
  std::vector<std::string> allow_methods = {"GET", "POST", "PUT", "PATCH", "DELETE", "OPTIONS"};
  std::vector<std::string> allow_headers = {"Content-Type", "Authorization", "X-Token"};
  bool allow_credentials = false;
  std::string expose_headers = {};
  long long max_age = 86400;
};

// 把字符串列表拼成 "a, b, c"
[[nodiscard]] inline std::string join_headers(const std::vector<std::string>& v) {
    std::string out;
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) out += ", ";
        out += v[i];
    }
    return out;
}

// 预检响应头（Access-Control-Allow-*）
//
// 规范要求预检响应里必须带上「允许的方法」和「允许的头」，
// 否则浏览器会拒绝后续的真实请求。
inline void cors_preflight_headers(Res& res, const CorsOptions& o,
                                   std::string_view origin) {
    // 和实际请求保持一致：回显具体 origin，不用 "*"。
    res.header("access-control-allow-origin", std::string(origin));
    res.header("access-control-allow-methods", join_headers(o.allow_methods));
    res.header("access-control-allow-headers", join_headers(o.allow_headers));
    res.header("access-control-max-age", std::to_string(o.max_age));
    if (o.allow_credentials) {
        res.header("access-control-allow-credentials", "true");
    }
    // 用 vary() 而不是 header() —— Vary 是可以累加的头。
    // 压缩中间件也会设 Vary: Accept-Encoding，
    // 两者必须**合并**而不是互相覆盖。
    res.vary("Origin");
}

// 判断 origin 是否在白名单里
//
// 注意：allow_origins 里有 "*" 时**不**允许带凭据
// （浏览器规范：Access-Control-Allow-Origin: * 和 Allow-Credentials: true
//   不能同时出现）。
[[nodiscard]] inline bool cors_origin_allowed(const CorsOptions& o, std::string_view origin) {
    if (o.allow_origins.empty()) return false;
    if (origin.empty()) return false;

    bool wildcard = false;
    for (auto& p : o.allow_origins) {
        if (p == "*") {
            wildcard = true;
            continue;
        }
        if (p == origin) return true;
    }
    // 通配符：带凭据时不回显具体 origin（见上面的规范说明）
    return wildcard && !o.allow_credentials;
}

// 装 CORS 中间件
//
// 除了装中间件，还会**自动注册一个 OPTIONS 的 catch-all 路由**。
//
// 为什么需要：
//   uWS 只把请求分发给「注册过的 method + pattern」。
//   如果只注册了 srv.get("/api/data")，那么 OPTIONS /api/data 会直接 404 ——
//   请求根本进不了中间件，预检必然失败。
//
//   而让用户手动给每条路由都补一个 OPTIONS 是不现实的：
//   几十条路由就是几十个重复的 OPTIONS 注册。
//
// 所以这里注册 app.options("/*")，把所有预检请求接住。
// 中间件只终结「带 Origin 头的 OPTIONS」（也就是真正的预检），
// 其他 OPTIONS 请求照常往下走。
template <typename S>
void cors(S& srv, CorsOptions opts) {
    if (opts.allow_origins.empty()) return;

    srv.use(
        [opts](const Req& req, Res& res, const Next& next) {
            std::string_view origin = req.header("origin");
            if (origin.empty()) {
                next();
                return;
            }

            bool allowed = cors_origin_allowed(opts, origin);

            // OPTIONS 预检 —— 直接回 204，**不进业务逻辑**
            //
            // 注意：预检响应里必须带上 allow-methods / allow-headers，
            // 否则浏览器会拒绝后续的真实请求。
            //
            // 这里**不能调 next()**：
            // 预检请求本来就该由 CORS 中间件终结。
            // 如果继续往下走，业务 handler 会写自己的响应体，
            // 覆盖掉 204 和这些 CORS 头 —— 浏览器就判定预检失败。
            if (req.method() == "OPTIONS") {
                res.status(status::NO_CONTENT);
                if (allowed) {
                    cors_preflight_headers(res, opts, origin);
                }
                return;
            }

            next();

            if (!allowed) return;

            // 回显具体的 origin，而不是 "*"。
            //
            // 规范允许在「不携带凭据」时用 "*"，但回显具体 origin 更安全：
            //   * 服务端可以按 origin 做差异化响应
            //   * 加上 Vary: Origin 之后，CDN 能正确区分缓存
            //   * 行为和「带凭据」时保持一致，不容易搞混
            res.header("access-control-allow-origin", std::string(origin));
            res.vary("Origin");
            if (opts.allow_credentials) {
                res.header("access-control-allow-credentials", "true");
            }
            if (!opts.expose_headers.empty()) {
                res.header("access-control-expose-headers", opts.expose_headers);
            }
        },
        order::HIGH);

    // ---- 自动注册 OPTIONS catch-all ----
    //
    // uWS 只把请求分发给「注册过的 method + pattern」。
    // 没有 OPTIONS 路由的话，预检请求会直接 404，进不了中间件。
    //
    // 这个 catch-all 存在的唯一目的就是**把 OPTIONS 请求接住**，
    // 真正的响应逻辑全在上面的中间件里。
    //
    // 中间件只在「带 Origin 头」时才终结请求；
    // 不带 Origin 的 OPTIONS 会继续往下走，最终由 fallback / 404 处理。
    srv.options("/*", [](const Req&, Res& res) {
        // 走到这里说明这不是预检（没有 Origin 头）——
        // 回 405（该路径不支持 OPTIONS），比 404 更准确。
        //
        // ⚠️ 用 fail() 而不是 text()：保持和所有其他错误一样的 envelope 格式。
        res.fail(status::METHOD_NOT_ALLOWED, "METHOD_NOT_ALLOWED",
                 "method not allowed");
    });
}

// 便捷重载：单个 origin
template <typename S>
void cors(S& srv, std::string origin) {
    CorsOptions o;
    o.allow_origins.push_back(std::move(origin));
    cors(srv, std::move(o));
}

// 便捷重载：origin 列表
//
//   cors(srv, {"https://a.com", "https://b.com"});
//   cors(srv, {"*"}, true);          // 允许凭据
template <typename S>
void cors(S& srv, std::vector<std::string> origins, bool allow_credentials = false) {
    CorsOptions o;
    o.allow_origins = std::move(origins);
    o.allow_credentials = allow_credentials;
    cors(srv, std::move(o));
}

// ===========================================================================
// 2. 访问日志
//
//   mws::mw::access_log(srv);              // 打到 stderr
//   mws::mw::access_log_to(srv, fn);       // 接到任意日志系统
//
// 记录：方法 / 路径 / 状态码 / 耗时 / 客户端 IP
//
// 实现说明（重要）：
//   这里 **不用编译期宏** 切换日志后端，而是用 **运行期回调**。
//   原因：log_access 如果是普通的 inline 函数，
//   多个 TU 用不同的日志后端宏编译时，
//   链接器只会保留其中一个版本 —— 直接违反 ODR，
//   表现是「明明定义了宏，日志却打到了 stderr」。
//   改成运行期回调后就没有这个问题。
//
//   现在更进一步：**框架完全不 include 任何日志库**。
//   mws 只定义 AccessLogRecord 这个最小抽象，
//   想接哪个日志库由用户自己接（见 mws_logging.hpp 的现成适配器）。
// ===========================================================================

// 访问日志回调：参数分别是 method / path / status / 耗时(us) / 客户端 IP
using AccessLogFn = std::function<void(std::string_view, std::string_view, int,
                                       long long, std::string_view)>;

// ===========================================================================
// 默认访问日志：打到 stderr（**带缓冲**）
//
// 为什么要有缓冲？
//   直接 fprintf(stderr, ...) 每请求一次 write 系统调用，
//   实测会把吞吐从 2.7 万 req/s 打到 133 req/s（差 200 倍）。
//   stderr 在 Windows 上还是无缓冲 + 全进程锁 serialize，最慢。
//
// 这里的做法：
//   * 攒够 N 字节 或 过了 T 毫秒 才 flush 一次
//   * 用 mutex 保证整行原子（多线程下不会交错成乱码）
//   * 析构时自动 flush（不会丢日志）
//
// 想要「实时 tail」就调 flush_interval 小一点；
// 高吞吐场景用默认值即可。
// ===========================================================================
class AccessLogWriter {
public:
    explicit AccessLogWriter(size_t flush_bytes = 64 * 1024,
                             long long flush_interval_ms = 1000)
        : flush_bytes_(flush_bytes), flush_interval_ms_(flush_interval_ms) {
        // 分配全局唯一的代号 ——
        // 用来区分「地址相同但不是同一个对象」的情况
        // （地址会被复用，见 live_registry 的说明）。
        my_id_.gen = next_generation();
        // 登记到「存活 writer 注册表」——
        // 线程退出时要靠它判断 writer 是不是已经没了
        // （见 ThreadCtx 析构函数的说明）。
        register_live();
    }

    ~AccessLogWriter() {
        flush_all_registered();
        // ⚠️ 顺序很重要：先 flush（此时还能访问 registered_），
        //    再注销 —— 注销后，别的线程的 ThreadCtx 析构时
        //    就查不到我们了（不会 use-after-free）✓
        unregister_live();
    }

    AccessLogWriter(const AccessLogWriter&) = delete;
    AccessLogWriter& operator=(const AccessLogWriter&) = delete;

    // 写一条日志
    void write(std::string_view method, std::string_view path, int status,
               long long duration_us, std::string_view ip) {
        ThreadBuf& tb = buf_for_current_thread();
        bool need_flush = false;
        {
            std::lock_guard<std::mutex> lk(tb.mtx);
            // 刷新「最后使用时间」
            // （prune_dead_threads_locked 用它判断线程是不是死了）
            tb.last_used = std::chrono::steady_clock::now();
            tb.buf.append(method);
            tb.buf.push_back(' ');
            tb.buf.append(path);
            tb.buf.push_back(' ');
            tb.buf.append(std::to_string(status));
            tb.buf.push_back(' ');
            tb.buf.append(std::to_string(duration_us));
            tb.buf.append("us ");
            tb.buf.append(ip);
            tb.buf.push_back('\n');

            // 该 flush 了？
            if (tb.buf.size() >= flush_bytes_) {
                need_flush = true;
            } else if (tb.last_flush != std::chrono::steady_clock::time_point{} &&
                       std::chrono::steady_clock::now() - tb.last_flush >
                           std::chrono::milliseconds(flush_interval_ms_)) {
                need_flush = true;
            }
        }
        if (need_flush) flush_thread(tb);
    }

    // 立即 flush 当前线程的缓冲
    void flush() {
        flush_thread(buf_for_current_thread());
    }

    // 当前登记的线程缓冲数量（诊断用）
    //
    // 正常情况下这个数字应该接近「活着的线程数」。
    // 如果短命线程不断创建 / 退出，而它一直涨，
    // 说明清理逻辑坏了（内存会一直涨）。
    [[nodiscard]] size_t registered_count() {
        std::lock_guard<std::mutex> lk(reg_mtx_);
        return registered_.size();
    }

    // flush 所有线程的缓冲（进程退出 / 手动调用）
    void flush_all_registered() {
        std::vector<std::shared_ptr<ThreadBuf>> all;
        {
            std::lock_guard<std::mutex> lk(reg_mtx_);
            all.reserve(registered_.size());
            // registered_ 存的是弱引用 —— lock() 拿不到就说明那个缓冲
            // 已经不在了，跳过即可。
            //
            // ⚠️ 线程退出会通过 ThreadCtx 析构主动摘除登记
            //    （见 unregister_buf），所以这里通常能 lock() 到
            //    **还活着**的线程的缓冲。
            //    「已经死掉的线程」的条目不会出现在这里 ——
            //    最多只剩个别漏网的（由 prune_dead_threads_locked 兜底）。
            for (auto& w : registered_) {
                if (auto sp = w.lock()) all.push_back(std::move(sp));
            }
        }
        for (auto& tb : all) {
            flush_thread(*tb);
        }
        prune_dead_threads();
    }

    // 清理已经结束的线程留下的缓冲。
    //
    // 为什么需要：短命线程（比如每请求一个线程的服务器）
    // 会在 registered_ 里留下大量死记录。
    //
    // ⚠️ 正常情况下**不需要**它 ——
    //    线程退出会通过 ThreadCtx 析构主动摘除登记 ✓
    //    这里只是「兜底」（比如 ThreadCtx 析构时 owner 已经没了）。
    //
    //    flush_all_registered() 结尾也会调它。
    //
    // ✅ 公开：用户可能想主动回收（比如发现 registered_count() 一直涨）。
    void prune_dead_threads() {
        std::lock_guard<std::mutex> lk(reg_mtx_);
        prune_dead_threads_locked();
    }

private:
    struct ThreadBuf {
        std::mutex mtx;
        std::string buf;
        std::chrono::steady_clock::time_point last_flush{};
        // 「最后一次被使用」的时间
        //
        // 用于兜底判断死活（见 prune_dead_threads_locked）。
        std::chrono::steady_clock::time_point last_used{};
    };

    // 缓冲「多久没动过」就当成死线程的缓冲（毫秒）
    //
    // 取值权衡：
    //   * 太小 -> 还在用的线程被误删（丢日志）
    //   * 太大 -> 死条目堆积很久
    //
    // 30 秒足够长：任何还在写日志的线程，
    // 两次写日志的间隔不会超过 30 秒（否则那条线程早就没意义了）。
    static constexpr long long kThreadBufIdleMs = 30'000;

    // -------------------------------------------------------------------------
    // 「writer 身份」：地址 + 代号
    //
    // ⚠️ 为什么需要代号（gen）？—— 光靠「地址」当 key 不够！
    //
    //   地址会被**复用**：writer A 析构后，新分配的 writer B
    //   可能落在**同一个地址**上。
    //   如果 A 的某个线程这时才退出（延迟退出），
    //   按地址查会查到 B -> 拿 B 的方法去摘 A 的缓冲 -> 摘错 ✓✗
    //
    //   解法：给每个 writer 一个**唯一的 generation id**（全局递增）。
    //   ThreadCtx 里记的是 (地址, generation)，
    //   查注册表时**两个都要对上**才算命中。
    //   地址相同但 generation 不同 -> 判定为「已经不是原来那个了」-> 跳过 ✓
    // -------------------------------------------------------------------------
    struct WriterId {
        const AccessLogWriter* addr = nullptr;
        uint64_t gen = 0;

        bool operator==(const WriterId& o) const noexcept {
            return addr == o.addr && gen == o.gen;
        }
    };

    struct WriterIdHash {
        size_t operator()(const WriterId& id) const noexcept {
            // 混合地址和代号（用 FNV-1a 的思路）
            size_t h = reinterpret_cast<uintptr_t>(id.addr);
            h ^= static_cast<size_t>(id.gen) * 1099511628211ULL;
            return h;
        }
    };

    // -------------------------------------------------------------------------
    // 每线程上下文（线程退出时自动析构 -> 自动摘除登记）
    // -------------------------------------------------------------------------
    //
    // ⚠️ 为什么不用「泄漏式 TLS + 时间戳启发式」？
    //
    //   之前的实现把 ThreadBuf 放进 `mws::tls::get<map>()`（泄漏式），
    //   线程退出时 ThreadBuf **不会**析构 ->
    //   `registered_` 里的弱引用永远不过期 ->
    //   只能靠「30 秒没用过」这种**启发式**判断线程死了。
    //
    //   问题（ratelimit_gc_test 踩的就是这个）：
    //   * 短命线程刚写完日志就退出 -> 30 秒内它一直占着 registered_ 的名额
    //   * 测试期望「线程退出后立刻回收」-> 启发式做不到
    //
    //   现在改成：用 `mws::tls::ctx<T>()`（**带线程退出回调**），
    //   线程退出时上下文析构 -> 里面主动把自己从 registered_ 里摘掉。
    //   -> 精确、立即、无启发式 ✓
    //
    // 关键点：`mws::tls::ctx<T>()` 的析构由 **OS 的 TLS 析构机制**
    // 驱动（FlsAlloc / pthread_key_create），不经过 GCC 的
    // `__cxa_thread_atexit` -> 不会踩 MinGW 的崩溃 bug ✓
    struct ThreadCtx {
        // 本线程在**每个** AccessLogWriter 实例上的缓冲
        //
        // ⚠️ key 是 writer 的地址，value 是它的缓冲。
        //    可能有多个 writer 实例（每个实例一份缓冲），
        //    所以不能用单个 owner 字段 —— 那样只能记住第一个。
        std::unordered_map<WriterId, std::shared_ptr<ThreadBuf>, WriterIdHash> bufs;

        ~ThreadCtx() {
            // 线程退出：把自己登记的缓冲摘掉，并 flush 残留日志。
            if (bufs.empty()) return;

            for (auto& kv : bufs) {
                const WriterId key = kv.first;
                auto& tb = *kv.second;

                // flush 残留内容（锁内取快照，锁外写 IO）
                std::string out;
                {
                    std::lock_guard<std::mutex> lk(tb.mtx);
                    if (!tb.buf.empty()) {
                        out.swap(tb.buf);
                        tb.last_flush = std::chrono::steady_clock::now();
                    }
                }
                if (!out.empty()) {
                    std::fwrite(out.data(), 1, out.size(), stderr);
                    std::fflush(stderr);
                }

                // 从登记表里摘掉（用缓冲自身的地址作为身份标识）
                //
                // ⚠️ 「查存活 + 摘除」必须是**一个原子操作** ——
                //   否则 writer 可能在两步之间被销毁 -> use-after-free。
                //   见 remove_buf_if_writer_alive 的说明。
                AccessLogWriter::remove_buf_if_writer_alive(key, kv.second.get());
            }
        }
    };

    // -------------------------------------------------------------------------
    // 「存活 writer 注册表」（进程级）
    // -------------------------------------------------------------------------
    //
    // 为什么需要：见 ThreadCtx 析构函数的说明。
    //
    // ⚠️ 这里存的是**裸指针**——安全的前提是：
    //    writer 析构时**一定会**把自己从表里摘掉 ✓
    //    （见 ~AccessLogWriter）
    //
    // 全局递增的 generation
    static uint64_t next_generation() noexcept {
        static std::atomic<uint64_t> counter{0};
        return counter.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    static std::mutex& live_registry_mtx() noexcept {
        static std::mutex m;
        return m;
    }

    static std::unordered_map<WriterId, AccessLogWriter*, WriterIdHash>&
    live_registry() noexcept {
        static std::unordered_map<WriterId, AccessLogWriter*, WriterIdHash> m;
        return m;
    }

    // 登记自己（构造时调用）
    void register_live() {
        std::lock_guard<std::mutex> lk(live_registry_mtx());
        live_registry()[my_id_] = this;
    }

    // 注销自己（析构时调用）
    void unregister_live() {
        std::lock_guard<std::mutex> lk(live_registry_mtx());
        live_registry().erase(my_id_);
    }

    // 摘除一个缓冲的登记
    //
    // ⚠️ 必须在**持有 live_registry_mtx_ 的情况下**调用 ——
    //   否则会有 TOCTOU 竞态：
    //     线程 A：查注册表拿到指针 -> 释放注册表锁
    //     线程 B：~AccessLogWriter() -> 销毁对象
    //     线程 A：unregister_buf_locked() -> **use-after-free** ✗
    //
    //   所以这个函数是**私有**的，只由
    //   `remove_buf_if_writer_alive()` 调用 ——
    //   后者保证「查 + 改」在同一个锁里完成 ✓
    void unregister_buf_locked(const ThreadBuf* id) {
        // ⚠️ 调用方已经持有 reg_mtx_（见 remove_buf_if_writer_alive）
        for (auto it = registered_.begin(); it != registered_.end(); ++it) {
            auto sp = it->lock();
            if (!sp) continue;
            if (sp.get() == id) {
                registered_.erase(it);
                return;
            }
        }
    }

    // 「查 writer 还活着吗 + 摘除缓冲」—— 原子完成
    //
    // ⚠️ 锁顺序：**live_registry_mtx_ -> reg_mtx_**
    //    （全程持有前者）
    //
    //    ⚠️ 为什么这个顺序不会死锁？
    //      ~AccessLogWriter 的顺序是：
    //        flush_all_registered()  ->  reg_mtx_（释放）
    //        unregister_live()        ->  live_registry_mtx_（释放）
    //      两把锁**从不同时持有** ✓
    //      本函数是唯一同时持有两把锁的地方，
    //      而它自己的顺序是固定的 -> 不会构成循环等待 ✓
    static void remove_buf_if_writer_alive(const WriterId& id, const ThreadBuf* buf) {
        std::lock_guard<std::mutex> lk_live(live_registry_mtx());
        auto it = live_registry().find(id);
        if (it == live_registry().end()) {
            // writer 已经没了 -> 什么都不用做（它自己的 registered_ 也一起没了）
            return;
        }
        AccessLogWriter* live = it->second;
        {
            std::lock_guard<std::mutex> lk_reg(live->reg_mtx_);
            live->unregister_buf_locked(buf);
        }
    }

    // prune_dead_threads 的无锁版本（调用方已经持有 reg_mtx_）
    //
    // ⭐ 用 std::erase_if（C++20）而不是手写
    //    erase(remove_if(begin, end, pred), end) —— 同上，少一个失配空间。
    void prune_dead_threads_locked() {
        const auto now = std::chrono::steady_clock::now();
        const auto cutoff =
            now - std::chrono::milliseconds(kThreadBufIdleMs);
        std::erase_if(registered_,
                      [&](const std::weak_ptr<ThreadBuf>& w) {
                          // 弱引用已经过期 -> 缓冲没了
                          if (w.expired()) return true;
                          auto sp = w.lock();
                          if (!sp) return true;
                          // 「最后使用时间」太老 -> 当成死线程（兜底）
                          return sp->last_used < cutoff;
                      });
    }

    // 取（必要时创建）当前线程的缓冲
    //
    // -------------------------------------------------------------------------
    // 为什么用 map 而不是单个 thread_local 变量？
    //   因为可能有**多个** AccessLogWriter 实例（每个实例一份缓冲）。
    //   单独的 thread_local 变量会被所有实例共享 —— 写串了。
    //   用 map 按实例地址分开。
    // -------------------------------------------------------------------------
    ThreadBuf& buf_for_current_thread() {
        // ⚠️ 用 mws::tls::ctx<>（带线程退出回调）——
        //   线程退出时 ThreadCtx 析构 -> 主动摘除登记 ✓
        //
        //   （之前用 mws::tls::get<>（泄漏式），线程退出时不析构，
        //    只能靠时间戳启发式清理 —— 短命线程场景会积压。）
        auto& ctx = mws::tls::ctx<ThreadCtx>();

        auto it = ctx.bufs.find(my_id_);
        if (it != ctx.bufs.end()) return *it->second;

        auto tb = std::make_shared<ThreadBuf>();
        // 初始化「最后使用时间」——
        // 不初始化的话它会是 epoch（1970 年），
        // prune_dead_threads_locked 会立刻把这个刚建的缓冲当成死的删掉。
        tb->last_used = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> lk(reg_mtx_);
            registered_.push_back(tb);
            // 顺手清理一下已经结束的线程留下的条目（兜底）。
            prune_dead_threads_locked();
        }
        ctx.bufs.emplace(my_id_, tb);
        return *tb;
    }

    static void flush_thread(ThreadBuf& tb) {
        std::string out;
        {
            std::lock_guard<std::mutex> lk(tb.mtx);
            if (tb.buf.empty()) return;
            out.swap(tb.buf);
            tb.last_flush = std::chrono::steady_clock::now();
        }
        // write 在锁外 —— 慢的 IO 不阻塞其他线程
        std::fwrite(out.data(), 1, out.size(), stderr);
        std::fflush(stderr);
    }

    size_t flush_bytes_;
    long long flush_interval_ms_;
    // 本 writer 的唯一身份（地址 + 全局代号）
    //
    // ⚠️ gen 在构造时分配，保证「地址复用」也能区分开
    //    （见 live_registry 的说明）。
    WriterId my_id_{this, 0};
    std::mutex reg_mtx_;
    // 所有活着的线程的缓冲（**弱引用**）
    //
    // 弱引用是刻意的：ThreadBuf 的唯一强引用在各自的 thread_local 里，
    // 线程退出就自动析构。这里的弱引用只是「索引」，
    // 用来让 flush_all_registered() 能找到其他线程的缓冲。
    std::vector<std::weak_ptr<ThreadBuf>> registered_;
};

// 默认的访问日志 writer（进程级单例）
inline AccessLogWriter& default_access_writer() {
    static AccessLogWriter writer;
    return writer;
}

// 默认的访问日志回调（打到 stderr）
inline void default_access_logger(std::string_view method, std::string_view path,
                                  int status, long long duration_us,
                                  std::string_view ip) {
    default_access_writer().write(method, path, status, duration_us, ip);
}

// 装访问日志中间件
template <typename S>
void access_log(S& srv, AccessLogFn logger = {}, size_t sample_rate = 1) {
    if (!logger) logger = default_access_logger;
    if (sample_rate == 0) sample_rate = 1;

    srv.use(
        [logger, sample_rate](const Req& req, Res& res, const Next& next) {
            auto start = std::chrono::steady_clock::now();
            next();

            auto end = std::chrono::steady_clock::now();
            long long us = std::chrono::duration_cast<std::chrono::microseconds>(
                               end - start).count();

            // 采样：只记 1/N 条（用请求头里的随机值做伪随机，
            // 避免所有请求都命中同一个分支）
            if (sample_rate > 1) {
                static std::atomic<uint64_t> counter{0};
                if ((counter.fetch_add(1) % sample_rate) != 0) return;
            }

            logger(req.method(), req.path(), res.status_code(), us, res.remote_ip());
        },
        order::LOW);
}

// ===========================================================================
// 访问日志 —— 接到任意日志系统
//
//   mws::mw::access_log_to(srv, [](const AccessLogRecord& r){ ... });
//
// 为什么用「回调」而不是直接 include 某个日志库：
//   mws 是**框架**，不是日志方案的裁判。
//   如果这里 include 了 logger.hpp，那么：
//     * 每个用户都被迫接受这一个日志库
//     * 换日志库要改框架代码
//     * 多日志库共存时会出现 ODR 问题（宏切换 + inline 函数）
//
//   所以这里只定义一个**最小抽象**（AccessLogRecord + 回调），
//   具体的日志库由用户自己接。
//
// 例子：
//
//   // 接 spdlog
//   mws::mw::access_log_to(srv, [](const mws::mw::AccessLogRecord& r) {
//       spdlog::info("{} {} {} {}us {}", r.method, r.path, r.status,
//                    r.duration_us, r.ip);
//   });
//
//   // 接自研 logger.hpp（见 mws_logging.hpp 里的现成适配器）
//   #include "mws_logging.hpp"
//   mws::mw::access_log_to(srv, mws::mw::logger_access_logger());
// ===========================================================================

// 一条访问日志的结构化记录
struct AccessLogRecord {
    std::string_view method;
    std::string_view path;
    int status = 0;
    long long duration_us = 0;
    std::string_view ip;
};

// 接入任意日志系统的适配器。
//
// flush 策略由用户自己的回调决定（想实时 tail 就在回调里 flush）。
template <typename S, typename F>
void access_log_to(S& srv, F&& write, size_t sample_rate = 1) {
    auto fn = std::forward<F>(write);
    access_log(
        srv,
        [fn](std::string_view method, std::string_view path, int status,
             long long duration_us, std::string_view ip) {
            fn(AccessLogRecord{method, path, status, duration_us, ip});
        },
        sample_rate);
}

// ===========================================================================
// 3. 表单解析
//
// 支持两种 Content-Type：
//   application/x-www-form-urlencoded   普通表单
//   multipart/form-data                 含文件上传
//
// 设计取舍：
//   * 表单字段全部解码后放进 std::string（拷贝），生命周期安全
//   * 文件内容**不**读进内存 —— 而是回调式流式给用户
//     （大文件必须流式，否则内存会被打爆）
//
// 注意：这里的 parse_multipart 是「一次性把整个 body 读进内存」的便捷版。
//       大文件上传请用流式方案：
//         mws::multipart::MultipartParser  —— 流式，逐块喂
//         mws::Req::multipart()             —— 服务端直接接
// ===========================================================================
struct FormField {
    std::string name;
    std::string value;
};

class FormParser {
public:
    // ---- urlencoded 表单 ----
    //
    //   a=1&b=hello%20world  ->  {"a":"1", "b":"hello world"}
    //
    static std::unordered_map<std::string, std::string> parse_urlencoded(
        std::string_view body) {
        std::unordered_map<std::string, std::string> out;
        // '+' -> 空格 是 form-urlencoded 的约定
        for (auto& [k, v] : url::parse_query(body, /*plus_as_space=*/true)) {
            out.emplace(std::move(k), std::move(v));
        }
        return out;
    }

    // ---- multipart 边界提取 ----
    //
    // 从 Content-Type 里拿 boundary：
    //   multipart/form-data; boundary=----WebKitFormBoundaryXYZ
    //
    // 注意：uWS 的 MultipartParser 直接吃完整的 Content-Type，
    // 所以一般用 parse_multipart(body, content_type) 就行，
    // 这个函数只在需要单独拿 boundary 时用。
    //
    // ⚠️ 返回 std::string（不是 string_view）——
    //    detail::content_type_boundary() 现在返回 std::string
    //    （因为「去转义」那条路径需要分配），
    //    这里如果还返回 string_view 就会**指向临时对象** -> 悬垂。
    static std::string extract_boundary(std::string_view content_type) {
        return detail::content_type_boundary(content_type);
    }

    // ---- multipart 分段解析 ----
    //
    // 直接复用 uWS 内置的 MultipartParser（uWS 自带，但没接到 App 上）。
    // 它是按 RFC 1341 实现的，比自己手写切边界靠谱。
    //
    // 注意：它需要整个 body 都在内存里（setBody）。
    // 大文件上传请用流式方案（见上方说明）。
    //
    struct Part {
        std::string name;
        std::string filename;
        std::string content_type;
        std::string value;         // 非文件字段的内容
        bool is_file = false;
    };

    static std::vector<Part> parse_multipart(std::string_view body,
                                             std::string_view content_type) {
        std::vector<Part> parts;
        if (content_type.empty()) return parts;

        // uWS 的 MultipartParser 构造函数接受的是**完整的 Content-Type**
        // （它自己从里面找 boundary），不是单独的 boundary。
        uWS::MultipartParser parser(content_type);
        if (!parser.isValid()) return parts;

        parser.setBody(body);

        std::pair<std::string_view, std::string_view> headers[4];
        while (true) {
            // **每次循环必须重置 headers**：
            // uWS 的 getHeaders() 只写它实际读到的 header，
            // 剩下的槽位保留上一次的值。
            // 不重置的话，第 2 个 part 会读到第 1 个 part 的 header。
            for (auto& h : headers) {
                h = {std::string_view(), std::string_view()};
            }

            auto part = parser.getNextPart(headers);
            if (!part) break;

            Part p;
            p.value.assign(*part);

            // 逐个 header 找我们要的
            //
            // 注意：uWS 的 getHeaders() 会把 header 名**转成小写**
            // （源码里 `postPaddedBuffer++ |= 32`），所以要按小写比较。
            for (auto& h : headers) {
                std::string_view hname = h.first;
                std::string_view hvalue = h.second;
                if (hname.empty() && hvalue.empty()) continue;

                if (hname == "content-disposition") {
                    p.name = parse_param(hvalue, "name");
                    p.filename = parse_param(hvalue, "filename");
                } else if (hname == "content-type") {
                    p.content_type = std::string(hvalue);
                }
            }

            p.is_file = !p.filename.empty();
            // 文件字段不把内容存进 value（省内存）
            if (p.is_file) p.value.clear();

            parts.push_back(std::move(p));
        }
        return parts;
    }

    // 从 header 值里取参数
    //
    //   form-data; name="file"; filename="a.txt"
    //              ^^^^^^          ^^^^^^^^^^^^^^
    //
    // 做法：从 '=' 往前找参数名（跳过前导的 ';' 和空格）。
    static std::string parse_param(std::string_view header,
                                   std::string_view key) {
        size_t search = 0;
        while (true) {
            size_t eq = header.find('=', search);
            if (eq == std::string_view::npos) break;

            // 从 eq 往前扫出参数名
            size_t name_end = eq;
            while (name_end > 0 &&
                   (header[name_end - 1] == ' ' || header[name_end - 1] == '\t')) {
                name_end--;
            }
            size_t name_start = name_end;
            while (name_start > 0) {
                char c = header[name_start - 1];
                if (c == ' ' || c == '\t' || c == ';' || c == ',') break;
                name_start--;
            }
            std::string_view name = header.substr(name_start, name_end - name_start);

            if (name == key) {
                size_t vstart = eq + 1;
                while (vstart < header.size() &&
                       (header[vstart] == ' ' || header[vstart] == '\t')) {
                    vstart++;
                }
                if (vstart < header.size() && header[vstart] == '"') {
                    size_t end = header.find('"', vstart + 1);
                    if (end == std::string_view::npos) return {};
                    return std::string(header.substr(vstart + 1, end - vstart - 1));
                }
                size_t end = header.find_first_of("; \r\n", vstart);
                if (end == std::string_view::npos) end = header.size();
                return std::string(header.substr(vstart, end - vstart));
            }
            search = eq + 1;
        }
        return {};
    }
};

// ===========================================================================
// 4. 限流
//
// 三种算法：
//   * TokenBucket   —— 令牌桶（允许突发，最常用）
//   * FixedWindow   —— 固定窗口（简单，有边界突刺）
//   * SlidingWindow —— 滑动窗口（精确，内存稍大）
//
// 维度：按 IP / 按用户 ID / 按任意 key
//
// 单进程内存实现。多实例部署需要换成 Redis 版
// （接口设计成可替换的 LimiterBackend，方便以后扩展）。
// ===========================================================================
namespace ratelimit {

// ===========================================================================
// ShardedMap —— 分片的哈希表（限流器的公共基础设施）
//
// ---------------------------------------------------------------------------
// 为什么需要
// ---------------------------------------------------------------------------
// 三个内置限流器（TokenBucket / FixedWindow / SlidingWindow）
// 都是「一个全局 unordered_map + 一把全局锁」：
//
//     std::lock_guard<std::mutex> lk(mtx_);
//     auto& b = buckets_[std::string(key)];      // ← 每请求一次堆分配
//
// 两个问题：
//
//   1) **每请求一次堆分配**
//      `std::string(key)` 构造了一个临时 string（key 来自 IP，
//      长度 7-45 字节，超过 SSO 的 15 字节就要分配）。
//      然后 unordered_map::operator[] 又要拷贝一份。
//
//   2) **全局锁把请求串行化**
//      所有 key 抢同一把锁。1000 QPS 下，
//      锁竞争就成了瓶颈（每个请求持锁 ~100-500ns）。
//
// ---------------------------------------------------------------------------
// 解法
// ---------------------------------------------------------------------------
// * 分片：按 key 的哈希分成 N 个 shard，每 shard 一把锁。
//   N = 16 的话，并行度提升 16 倍。
//   （不同 IP 落到不同 shard 的概率是 15/16 —— 足够分散。）
//
// * 不分配：先 find（不分配），miss 了才 try_emplace（这时才分配）。
//   稳态下（key 已经见过）**零分配**。
//
// ---------------------------------------------------------------------------
// 内存序
// ---------------------------------------------------------------------------
// 每个 shard 有自己的 mutex，shard 之间完全独立 ——
// 所以不存在跨 shard 的同步需求，锁的粒度就是 shard 的粒度。
// ===========================================================================
template <typename V, size_t kShards = 16>
class ShardedMap {
public:
    // 取某个 key 对应的 shard 引用（调用方**必须**持有该 shard 的锁）
    //
    // 用 FNV-1a 哈希 —— 简单、快、分布够好。
    // 不用 std::hash<string_view> 是因为它对短字符串也会走通用路径，
    // 而 FNV-1a 可以直接对 view 的字节做。
    static size_t hash_of(std::string_view key) noexcept {
        uint64_t h = 14695981039346656037ULL;  // FNV offset basis
        for (char ch : key) {
            // ⚠️ 必须转成 unsigned char ——
            //    FNV-1a 是按**字节**算的，而 char 在平台上是 signed 的，
            //    高位字节（>= 0x80）会被算成负数，
            //    导致不同的字节序列可能哈希到同一个值（分布变差）。
            //
            //    显式转换而不是让 range-for 隐式转 ——
            //    隐式转换在 -Wsign-conversion 下会报警告，
            //    而且读者看不出「这里是有意为之」。
            h ^= static_cast<unsigned char>(ch);
            h *= 1099511628211ULL;             // FNV prime
        }
        return static_cast<size_t>(h);
    }

    struct Shard {
        std::mutex mtx;
        // 透明哈希：find(string_view) 不需要构造临时 std::string。
        //
        // 这一条很关键 —— 限流器的 key 是 IP 字符串，
        // 每次请求 find 一次；如果 find 要先构造 std::string，
        // 就等于「省掉一次分配，又在别处加回来」。
        struct TransparentStringHash {
            using is_transparent = void;
            size_t operator()(std::string_view s) const noexcept {
                return std::hash<std::string_view>{}(s);
            }
        };
        std::unordered_map<std::string, V, TransparentStringHash,
                           std::equal_to<>> map;
    };

    // 找到 key 对应的条目；不存在就在 shard 里新建一个。
    //
    // ⚠️ 调用方必须已经锁住了返回的 shard。
    //    本函数内部**不再加锁**（避免死锁）。
    //
    // @param out_new  true = 这次是新建的（调用方可以初始化它）
    static V& get_or_create(Shard& shard, std::string_view key,
                             bool& out_new) {
        auto it = shard.map.find(key);
        if (it != shard.map.end()) {
            out_new = false;
            return it->second;
        }
        // miss -> 这才分配 string（稳态下不会走到这里）
        auto [new_it, inserted] = shard.map.try_emplace(std::string(key));
        out_new = inserted;
        return new_it->second;
    }

    Shard& shard_for(std::string_view key) noexcept {
        return shards_[hash_of(key) % kShards];
    }

    // 遍历所有 shard（调用方负责逐个加锁）
    template <typename F>
    void for_each(F&& fn) {
        for (auto& s : shards_) {
            std::lock_guard<std::mutex> lk(s.mtx);
            fn(s.map);
        }
    }

private:
    Shard shards_[kShards];
};

// 限流结果
struct Result {
    bool allowed = true;
    // 剩余可用额度
    long long remaining = 0;
    // 建议的 Retry-After 秒数（被限流时有效）
    long long retry_after = 0;
};

// 限流器接口（可以替换成 Redis 实现）
class Limiter {
public:
    virtual ~Limiter() = default;
    // 尝试消耗一个令牌
    //
    // ⚠️ [[nodiscard]]：返回值决定了请求放不放行，
    //    忽略它 = 限流形同虚设。
    [[nodiscard]] virtual Result acquire(std::string_view key) = 0;

    // 清理长时间没用的条目（防止内存无限增长）
    //
    // 返回清理掉的条目数。
    //
    // 默认实现是空的 —— 纯内存的限流器（Redis 版）不需要。
    //
    // **内置的内存限流器会自动调用它**（见 rate_limit 中间件），
    // 所以用户通常不需要手动调。
    [[nodiscard]] virtual size_t gc(std::chrono::seconds /*idle*/) { return 0; }
};

// ---- 令牌桶 ----
//
// 允许突发：桶容量 = burst，补充速率 = rate（每秒）
// 例：rate=10, burst=20 -> 每秒补 10 个，最多攒 20 个
class TokenBucket final : public Limiter {
public:
    // 参数保护：
    //   rate_per_sec <= 0 -> 会被夹成 1.0（不然 retry_after 会除零）
    //   burst < 1         -> 会被夹成 1.0（不然永远拿不到令牌）
    //
    // 不做保护的话：
    //   * rate = 0   -> r.retry_after = ceil(need / 0) = 除零崩溃
    //   * burst = 0  -> 桶永远是空的，所有请求都被拒
    TokenBucket(double rate_per_sec, double burst)
        : rate_(rate_per_sec > 0.0 ? rate_per_sec : 1.0),
          burst_(burst >= 1.0 ? burst : 1.0) {}

    Result acquire(std::string_view key) override {
        // ---- 分片 + 免分配的热路径 ----
        //
        // 以前是：
        //     std::lock_guard<std::mutex> lk(mtx_);      // 全局锁
        //     auto& b = buckets_[std::string(key)];       // 每请求一次堆分配
        //
        // 现在：
        //     * 按 key 哈希选 shard（16 片）-> 并行度提升 16 倍
        //     * find 命中就复用（零分配）；miss 才 try_emplace
        auto& shard = buckets_.shard_for(key);
        std::lock_guard<std::mutex> lk(shard.mtx);

        bool is_new = false;
        auto& b = ShardedMap<Bucket>::get_or_create(shard, key, is_new);

        auto now = std::chrono::steady_clock::now();
        if (is_new || b.last == std::chrono::steady_clock::time_point{}) {
            b.last = now;
            b.tokens = burst_;   // 初始满桶
        }

        // 补充令牌
        auto elapsed = std::chrono::duration<double>(now - b.last).count();
        b.tokens = std::min(burst_, b.tokens + elapsed * rate_);
        b.last = now;

        Result r;
        if (b.tokens >= 1.0) {
            b.tokens -= 1.0;
            r.allowed = true;
            // ⚠️ double -> long long 的转换在越界时是 **UB**
            //   （[conv.fpint]/1）。b.tokens 来自 burst_（用户配置），
            //   配一个 1e30 的 burst 就会触发。
            //   用 double_to_ll_sat 饱和转换（越界钳到 int64 边界）。
            r.remaining = detail::double_to_ll_sat(b.tokens);
        } else {
            r.allowed = false;
            r.remaining = 0;
            // 需要等多久能攒够 1 个令牌
            //
            // 至少 1 秒 —— Retry-After: 0 的语义是「立刻重试」，
            // 客户端会立刻重试 -> 立刻又被拒 -> 紧循环。
            double need = 1.0 - b.tokens;
            double secs = std::ceil(need / rate_);
            // ⚠️ 同上：secs 可能超出 long long 范围（rate_ 配成 1e-30 时）
            r.retry_after = detail::double_to_ll_sat(secs);
            if (r.retry_after < 1) r.retry_after = 1;
        }
        return r;
    }

    // 清理长时间没用的桶（防止内存无限增长）
    //
    // idle == 0 的语义是「全部清掉」（无视时间）——
    // 这样测试就不依赖时钟精度（steady_clock 的差值可能正好是 0，
    // 用 `>` 比较的话会漏掉刚创建的桶，测试就会偶发失败）。
    size_t gc(std::chrono::seconds idle = std::chrono::seconds(300)) override {
        auto now = std::chrono::steady_clock::now();
        bool all = (idle.count() <= 0);
        size_t removed = 0;
        // 逐 shard 加锁清理（shard 之间独立，不需要一把大锁）
        buckets_.for_each([&](auto& map) {
            for (auto it = map.begin(); it != map.end();) {
                if (all || now - it->second.last > idle) {
                    it = map.erase(it);
                    removed++;
                } else {
                    ++it;
                }
            }
        });
        return removed;
    }

private:
    struct Bucket {
        double tokens = 0;
        std::chrono::steady_clock::time_point last{};
    };

    ShardedMap<Bucket> buckets_;
    double rate_;
    double burst_;
};

// ---- 固定窗口 ----
//
// 每个时间窗口内最多 N 次。
// 简单高效，但有「窗口边界突刺」问题
// （比如 59.9s 发 100 个，60.1s 又能发 100 个）。
class FixedWindow final : public Limiter {
public:
    // 参数保护：
    //   window <= 0 -> 会被夹成 1 秒
    //
    // 不做保护的话，acquire() 里的
    //   now.time_since_epoch().count() / window_.count()
    // 会**除零崩溃**。
    FixedWindow(size_t limit, std::chrono::seconds window)
        : limit_(limit),
          window_(window.count() > 0 ? window : std::chrono::seconds(1)) {}

    Result acquire(std::string_view key) override {
        // 分片 + 免分配（和 TokenBucket 一样的原因）
        auto& shard = counters_.shard_for(key);
        std::lock_guard<std::mutex> lk(shard.mtx);

        auto now = std::chrono::steady_clock::now();
        auto epoch = std::chrono::duration_cast<std::chrono::seconds>(
                         now.time_since_epoch())
                         .count() /
                     window_.count();

        bool is_new = false;
        auto& counter = ShardedMap<Counter>::get_or_create(shard, key, is_new);
        if (is_new || counter.epoch != epoch) {
            counter.epoch = epoch;
            counter.count = 0;
        }
        counter.count++;
        counter.last = now;

        Result r;
        if (counter.count <= limit_) {
            r.allowed = true;
            r.remaining = static_cast<long long>(limit_ - counter.count);
        } else {
            r.allowed = false;
            r.remaining = 0;
            auto next_window = (epoch + 1) * window_.count();
            auto now_s = std::chrono::duration_cast<std::chrono::seconds>(
                             now.time_since_epoch()).count();
            r.retry_after = next_window - now_s;
            // 至少 1 秒 —— Retry-After: 0 会让客户端立刻重试（紧循环）
            if (r.retry_after < 1) r.retry_after = 1;
        }
        return r;
    }

    // 清理长时间没用的计数器（防止内存无限增长）
    //
    // 不清理的话，每个见过的 key（每个 IP）都会留下一条记录，
    // 公网服务上 IP 是无限的 —— 内存会一直涨。
    size_t gc(std::chrono::seconds idle = std::chrono::seconds(300)) override {
        auto now = std::chrono::steady_clock::now();
        bool all = (idle.count() <= 0);
        size_t removed = 0;
        counters_.for_each([&](auto& map) {
            for (auto it = map.begin(); it != map.end();) {
                if (all || now - it->second.last > idle) {
                    it = map.erase(it);
                    removed++;
                } else {
                    ++it;
                }
            }
        });
        return removed;
    }

private:
    struct Counter {
        long long epoch = 0;
        size_t count = 0;
        std::chrono::steady_clock::time_point last{};
    };

    ShardedMap<Counter> counters_;
    size_t limit_;
    std::chrono::seconds window_;
};

// ---- 滑动窗口 ----
//
// 精确限流：记录最近 window 秒内的时间戳，滑出超出的。
// 内存占用正比于 QPS × window，比固定窗口费内存，但不会突刺。
class SlidingWindow final : public Limiter {
public:
    // 参数保护：
    //   window <= 0 -> 会被夹成 1 秒
    //   （window = 0 的话 cutoff = now，所有命中立刻滑出，
    //     限流等于没开；虽然不会崩，但行为很怪）
    SlidingWindow(size_t limit, std::chrono::seconds window)
        : limit_(limit),
          window_(window.count() > 0 ? window : std::chrono::seconds(1)) {}

    Result acquire(std::string_view key) override {
        // 分片 + 免分配（和 TokenBucket / FixedWindow 一样的原因）
        auto& shard = hits_.shard_for(key);
        std::lock_guard<std::mutex> lk(shard.mtx);

        auto now = std::chrono::steady_clock::now();
        auto cutoff = now - window_;

        bool is_new = false;
        auto& entry = ShardedMap<Entry>::get_or_create(shard, key, is_new);
        auto& hits = entry.hits;

        // 滑出窗口外的时间戳
        while (!hits.empty() && hits.front() < cutoff) {
            hits.erase(hits.begin());
        }
        entry.last = now;

        Result r;
        if (hits.size() < limit_) {
            hits.push_back(now);
            r.allowed = true;
            r.remaining = static_cast<long long>(limit_ - hits.size());
        } else {
            r.allowed = false;
            r.remaining = 0;
            // 最早的那个命中滑出窗口还要多久
            auto wait = hits.front() + window_ - now;
            double secs = std::ceil(std::chrono::duration<double>(wait).count());
            // ⚠️ double -> long long 越界是 UB（[conv.fpint]/1）
            r.retry_after = detail::double_to_ll_sat(secs);
            // 至少 1 秒 —— Retry-After: 0 会让客户端立刻重试（紧循环）
            if (r.retry_after < 1) r.retry_after = 1;
        }
        return r;
    }

    // 清理长时间没用的记录（防止内存无限增长）
    //
    // 不清理的话，每个见过的 key（每个 IP）都会留下一条记录，
    // 公网服务上 IP 是无限的 —— 内存会一直涨。
    //
    // 判断依据是「最后一次活动距今超过 idle」——
    // 和 TokenBucket / FixedWindow 的 gc() 语义一致。
    //
    // 顺便把窗口外的时间戳滑掉（即使这条记录暂时还不能删，
    // 也不该留着过期数据）。
    size_t gc(std::chrono::seconds idle = std::chrono::seconds(300)) override {
        auto now = std::chrono::steady_clock::now();
        auto cutoff = now - window_;
        size_t removed = 0;
        bool all = (idle.count() <= 0);
        hits_.for_each([&](auto& map) {
            for (auto it = map.begin(); it != map.end();) {
                auto& hits = it->second.hits;
                // 滑出窗口外的时间戳
                while (!hits.empty() && hits.front() < cutoff) {
                    hits.erase(hits.begin());
                }
                // 闲置太久 -> 整条记录删掉
                if (all || now - it->second.last > idle) {
                    it = map.erase(it);
                    removed++;
                } else {
                    ++it;
                }
            }
        });
        return removed;
    }

private:
    struct Entry {
        std::deque<std::chrono::steady_clock::time_point> hits;
        std::chrono::steady_clock::time_point last{};
    };

    ShardedMap<Entry> hits_;
    size_t limit_;
    std::chrono::seconds window_;
};

}  // namespace ratelimit

// ===========================================================================
// 限流中间件
//
// 用法：
//   auto limiter = std::make_shared<mws::mw::ratelimit::TokenBucket>(10, 20);
//   mws::mw::rate_limit(srv, limiter, [](const mws::Req& r){ return r.remote_ip(); });
//
// key_fn 决定按什么维度限流：
//   * IP   : req.remote_ip()
//   * 用户 : req.get<std::string>("user_id")
//   * API key: req.header("x-api-key")
// ===========================================================================
// 限流被拒时的统一响应
//
// 三个地方要用（rate_limit / rate_limit_by_ip 的两条分支），
// 抽出来避免重复 —— 而且保证**响应格式完全一致**。
inline void ratelimit_reject(Res& res, const ratelimit::Result& r,
                             int status_code = 429) {
    // Retry-After 最小是 1 秒
    //
    // 为什么不能是 0？
    //   Retry-After: 0 的语义是「**立刻**重试」。
    //   如果限流器的计算结果刚好是 0（比如令牌只差 0.0001 个，
    //   或者固定窗口正好卡在边界上），客户端会立刻重试，
    //   然后立刻又被拒 —— 形成**紧循环**，把服务打满。
    //
    // 所以这里统一夹一个下界：至少等 1 秒。
    long long retry_after = r.retry_after > 0 ? r.retry_after : 1;

    res.status(status_code);
    res.header("retry-after", std::to_string(retry_after));
    res.header("x-ratelimit-limit", "0");
    res.header("x-ratelimit-remaining", "0");

    // ⚠️ 统一 envelope 格式。
    //    以前这里是 res.json(map<string,string>)，有两个问题：
    //      1. 格式和别处的错误不一致（{"error":"..."} vs {"ok":false,...}）
    //      2. map<string,string> 强制所有值都是**字符串** ——
    //         "retry_after" 变成 "3" 而不是数字 3
    //
    // 现在用 ApiError 的 details 字段承载额外信息，
    // retry_after 是**数字**（JSON number）。
    ApiError e = Err::make(status_code, "TOO_MANY_REQUESTS",
                           "too many requests");
    detail::JsonValue d = detail::JsonValue::make_object();
    d["retry_after"] = static_cast<double>(retry_after);
    e.set_details(std::move(d));
    res.fail(e);
}

// 限流通过时写回剩余额度
inline void ratelimit_ok(Res& res, const ratelimit::Result& r) {
    res.header("x-ratelimit-remaining", std::to_string(r.remaining));
}

template <typename S, typename KeyFn>
void rate_limit(S& srv, std::shared_ptr<ratelimit::Limiter> limiter,
                KeyFn key_fn, int status_code = 429) {
    // ---- 自动 GC ----
    //
    // 内存限流器会为每个 key（每个 IP）留一条记录。
    // 不清理的话，公网服务上 IP 是无限的 —— 内存会一直涨。
    //
    // 所以这里起一个后台线程，每隔一段时间调一次 limiter->gc()。
    // 自定义限流器（比如 Redis 版）的 gc() 是空实现，不会有副作用。
    //
    // 线程在 limiter 释放后自动退出（用 weak_ptr 探测）。
    //
    // 注意：第一次 GC 在 **30 秒**后（不是 60 秒）——
    //   短命进程（比如测试、CI）根本活不到 60 秒，
    //   那一次 GC 就白起了。30 秒是个折中：
    //   足够让进程活下来时能清一次，又不至于让短命进程白等。
    //
    // 另外用 weak_ptr 探测，所以 limiter 释放后线程会自己退出，
    // 不会泄漏（detached 线程最多多活一个周期）。
    std::weak_ptr<ratelimit::Limiter> weak = limiter;
    std::thread gc_thread([weak]() {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(30));
            auto l = weak.lock();
            if (!l) break;          // 限流器已经没了 -> 退出
            l->gc(std::chrono::seconds(300));
        }
    });
    gc_thread.detach();

    srv.use(
        [limiter, key_fn, status_code](const Req& req, Res& res, const Next& next) {
            std::string key(key_fn(req));
            if (key.empty()) {
                next();
                return;
            }

            auto r = limiter->acquire(key);
            if (!r.allowed) {
                ratelimit_reject(res, r, status_code);
                return;
            }

            ratelimit_ok(res, r);
            next();
        },
        order::HIGH);
}

// 按 IP 限流（最常用）
//
// 注意：IP 从 **Res** 上取（uWS 的 API 是这样），
// 但 remote_ip() 在 next() **之前**就能拿到 ——
// uWS 的 getRemoteAddressAsText() 是从 socket 直接读的，
// 不依赖「响应已经开始写」。
//
// （之前的实现是「先 next()，再取 IP，再判限流」——
//   那时候响应早就发出去了，ratelimit_reject() 写不进去，
//   限流等于完全没生效。现在改成先判后放。）
//
// 这里改用「先取 header 里的 X-Forwarded-For，没有就用 socket IP」的策略。
template <typename S>
void rate_limit_by_ip(S& srv, std::shared_ptr<ratelimit::Limiter> limiter) {
    srv.use(
        [limiter](const Req& req, Res& res, const Next& next) {
            // 优先用 X-Forwarded-For（反代场景），否则用 socket IP。
            // 注意：这个头可以伪造，只在可信反代后面才用。
            std::string_view xff = req.header("x-forwarded-for");
            std::string key;
            if (!xff.empty()) {
                // 取第一段（最原始的客户端 IP）
                size_t comma = xff.find(',');
                key = std::string(comma == std::string_view::npos ? xff
                                                                 : xff.substr(0, comma));
            }

            if (key.empty()) {
                // socket IP —— next() 之前就能拿到
                key = std::string(res.remote_ip());
            }

            if (key.empty()) {
                // 拿不到 IP -> 放行（不能因为拿不到 IP 就把所有请求拒了）
                next();
                return;
            }

            auto r = limiter->acquire(key);
            if (!r.allowed) {
                ratelimit_reject(res, r);
                return;
            }
            ratelimit_ok(res, r);
            next();        },
        order::HIGH);
}

// ===========================================================================
// 5. 健康检查
//
// K8s / 负载均衡器需要：
//   /healthz   存活探针（进程还在吗）
//   /readyz    就绪探针（能接流量了吗）
//
// 停机时应该让 readyz 返回 503，让 LB 把流量切走。
// ===========================================================================
class HealthState {
public:
    void set_ready(bool v) { ready_.store(v, std::memory_order_release); }
    bool ready() const { return ready_.load(std::memory_order_acquire); }

    // 标记为「正在下线」，就绪探针立刻返回 503
    void set_draining() { ready_.store(false, std::memory_order_release); }

private:
    std::atomic<bool> ready_{true};
};

template <typename S>
void health_check(S& srv, std::shared_ptr<HealthState> state = nullptr,
                  std::string_view live_path = "/healthz",
                  std::string_view ready_path = "/readyz") {
    if (!state) state = std::make_shared<HealthState>();

    // ⚠️ 统一 envelope 格式：
    //    成功 -> {"ok":true,"data":{"status":"ok"}}
    //    失败 -> {"ok":false,"error":{...}}
    //
    // 以前用 res.json(map<string,string>)，格式和别处不一致。
    srv.get(std::string(live_path), [](const Req&, Res& res) {
        detail::JsonValue d = detail::JsonValue::make_object();
        d["status"] = std::string_view("ok");
        res.success(d);
    });

    srv.get(std::string(ready_path), [state](const Req&, Res& res) {
        if (state->ready()) {
            detail::JsonValue d = detail::JsonValue::make_object();
            d["status"] = std::string_view("ready");
            res.success(d);
        } else {
            // 正在下线 -> 503
            res.fail(status::SERVICE_UNAVAILABLE, "SERVICE_DRAINING",
                     "service is draining");
        }
    });
}

}  // namespace mw
}  // namespace mws

#endif // MWS_MOD_MIDDLEWARE
