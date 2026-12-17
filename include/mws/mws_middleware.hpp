// ===========================================================================
// mws_middleware.hpp -- 中间件与运维辅助集合
//
//   #include "mws.hpp"
//   #include "mws_middleware.hpp"
//
// 全部在 mws::mw 命名空间下：
//   1. CORS 跨域        -- mw::cors()
//   2. 访问日志        -- mw::access_log() / mw::access_log_to_logger()
//   3. 表单解析        -- mw::FormParser（urlencoded / multipart）
//   4. 限流            -- mw::ratelimit::TokenBucket / FixedWindow / SlidingWindow
//   5. 健康检查        -- mw::health_check() / mw::HealthState
//
// 响应压缩不在这里 —— 见 mws_compress.hpp。
// ===========================================================================
#pragma once

#ifndef MWS_MOD_MIDDLEWARE
#define MWS_MOD_MIDDLEWARE

#include "mws.hpp"
#include "mws_multipart.hpp"
#include "mws_crypto.hpp"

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
// 1. CORS -- 跨域中间件
//
//   mws::mw::cors(srv, "https://example.com");        // 白名单
//   mws::mw::cors(srv, {"*"});                          // 任意来源
//   mws::mw::cors(srv, {"*"}, true);                    // 允许凭据
//
// OPTIONS 预检请求直接返回 204（不进入业务逻辑），
// 实际请求在响应里加上 Access-Control-Allow-* 头。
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

// 预检响应头（Access-Control-Allow-*）。
//
// 规范要求预检响应带上允许的方法和头，否则浏览器会拒绝后续的真实请求。
inline void cors_preflight_headers(Res& res, const CorsOptions& o,
                                   std::string_view origin) {
    // 回显具体 origin，不用 "*"（和实际请求保持一致）。
    res.header("access-control-allow-origin", std::string(origin));
    res.header("access-control-allow-methods", join_headers(o.allow_methods));
    res.header("access-control-allow-headers", join_headers(o.allow_headers));
    {
        std::string v; v.reserve(24); detail::append_int(v, o.max_age);
        res.header("access-control-max-age", std::move(v));
    }
    if (o.allow_credentials) {
        res.header("access-control-allow-credentials", "true");
    }
    // 用 vary() 而不是 header()：Vary 是可累加的，压缩中间件也会设
    // Vary: Accept-Encoding，两者必须合并而不是互相覆盖。
    res.vary("Origin");
}

// 判断 origin 是否在白名单里。
//
// allow_origins 含 "*" 时不回显通配符（浏览器规范：
// Access-Control-Allow-Origin: * 与 Allow-Credentials: true 不能同时出现）。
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
    // 通配符：带凭据时不放行（见上面的规范说明）
    return wildcard && !o.allow_credentials;
}

// 装 CORS 中间件。
//
// 除了装中间件，还会自动注册一个 OPTIONS catch-all 路由：
// uWS 只把请求分发给「注册过的 method + pattern」，没有 OPTIONS 路由时
// 预检请求会直接 404、根本进不了中间件。app.options("/*") 把所有 OPTIONS
// 接住；中间件只终结「带 Origin 头的 OPTIONS」（真正的预检），
// 其余 OPTIONS 照常往下走。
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

            // OPTIONS 预检：直接回 204，不调 next()。
            // 继续往下走会让业务 handler 写自己的响应体，
            // 覆盖掉 204 和 CORS 头，浏览器就判定预检失败。
            if (req.method() == "OPTIONS") {
                res.status(status::NO_CONTENT);
                if (allowed) {
                    cors_preflight_headers(res, opts, origin);
                }
                return;
            }

            next();

            if (!allowed) return;

            // 回显具体 origin（而不是 "*"）：结合 Vary: Origin，
            // CDN 能正确区分缓存，且与带凭据时的行为一致。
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

    // OPTIONS catch-all：唯一目的是把 OPTIONS 请求接住，
    // 真正的响应逻辑在上面的中间件里。
    srv.options("/*", [](const Req&, Res& res) {
        // 走到这里说明不是预检（没有 Origin 头）：
        // 该路径不支持 OPTIONS，回 405 比 404 更准确。
        // 用 fail() 保持和其它错误一致的 envelope 格式。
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
// 记录：方法 / 路径 / 状态码 / 耗时 / 客户端 IP。
//
// 日志后端用运行期回调而不是编译期宏：log_access 若是普通 inline 函数，
// 多个 TU 用不同宏编译时链接器只保留一个版本（ODR 违反，
// 表现为「明明定义了宏，日志却打到了 stderr」）。
// 框架本身不 include 任何日志库，只定义 AccessLogRecord 这个最小抽象。
// ===========================================================================

// 访问日志回调：参数分别是 method / path / status / 耗时(us) / 客户端 IP
using AccessLogFn = std::function<void(std::string_view, std::string_view, int,
                                       long long, std::string_view)>;

// ===========================================================================
// 默认访问日志：打到 stderr（带缓冲）
//
// 不缓冲的话每个请求一次 write 系统调用，吞吐会掉两个数量级；
// Windows 的 stderr 还是无缓冲 + 全进程锁。
//
// 做法：
//   * 攒够 N 字节或过了 T 毫秒才 flush 一次
//   * mutex 保证整行原子（多线程下不会交错）
//   * 析构时自动 flush
// ===========================================================================
class AccessLogWriter {
public:
    explicit AccessLogWriter(size_t flush_bytes = 64 * 1024,
                             long long flush_interval_ms = 1000)
        : flush_bytes_(flush_bytes), flush_interval_ms_(flush_interval_ms) {
        // 全局唯一的代号，用来区分「地址相同但不是同一个对象」。
        my_id_.gen = next_generation();
        // 登记到存活 writer 注册表（线程退出时靠它判断 writer 是否还在）。
        register_live();
    }

    ~AccessLogWriter() {
        flush_all_registered();
        // 顺序很重要：先 flush（这时还能访问 registered_），再注销。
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
            // prune_dead_threads_locked 用 last_used 判断线程是否已死。
            // 写在 tb.mtx 下，prune 在 reg_mtx_ 下读，因此必须是原子值。
            tb.last_used.store(std::chrono::steady_clock::now()
                                   .time_since_epoch()
                                   .count(),
                               std::memory_order_relaxed);
            tb.buf.append(method);
            tb.buf.push_back(' ');
            tb.buf.append(path);
            tb.buf.push_back(' ');
            detail::append_int(tb.buf, status);
            tb.buf.push_back(' ');
            detail::append_int(tb.buf, duration_us);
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

    // 当前登记的线程缓冲数量（诊断用）。
    //
    // 正常应接近活着的线程数；短命线程不断创建/退出而它一直涨，
    // 说明清理逻辑坏了。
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
            // registered_ 存的是弱引用：lock() 拿不到说明缓冲已经没了，跳过。
            // 线程退出时 ThreadCtx 析构会主动摘除登记，
            // 漏网的由 prune_dead_threads_locked 兜底。
            for (auto& w : registered_) {
                if (auto sp = w.lock()) all.push_back(std::move(sp));
            }
        }
        for (auto& tb : all) {
            flush_thread(*tb);
        }
        prune_dead_threads();
    }

    // 清理已经结束的线程留下的缓冲（兜底）。
    //
    // 正常路径是线程退出时 ThreadCtx 析构主动摘除登记；
    // 这里只处理 owner 已经没了的漏网条目。
    // flush_all_registered() 结尾也会调它。
    // 公开是因为用户可能想主动回收（比如发现 registered_count() 一直涨）。
    void prune_dead_threads() {
        std::lock_guard<std::mutex> lk(reg_mtx_);
        prune_dead_threads_locked();
    }

private:
    struct ThreadBuf {
        std::mutex mtx;
        std::string buf;
        std::chrono::steady_clock::time_point last_flush{};
        // 最后一次被使用的时间（steady_clock 纳秒；prune_dead_threads_locked
        // 用来兜底判断死活）。原子是为了跨 tb.mtx / reg_mtx_ 两个锁安全读取。
        std::atomic<long long> last_used{0};
    };

    // 缓冲「多久没动过」就当成死线程的缓冲（毫秒）。
    // 太小会误删还在用的线程（丢日志），太大死条目堆积很久。
    static constexpr long long kThreadBufIdleMs = 30'000;

    // -------------------------------------------------------------------------
    // writer 身份：地址 + 代号
    //
    // 光用地址当 key 不够：地址会被复用 —— writer A 析构后，
    // 新的 writer B 可能落在同一地址上，而 A 的某个线程延迟退出时
    // 会按地址查到 B，摘错缓冲。
    // 每个 writer 带一个全局递增的 generation，查表时 (地址, gen)
    // 都匹配才算命中。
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
    // 用 mws::tls::ctx<T>()（带线程退出回调）而不是泄漏式 tls::get<>：
    // 后者线程退出时不析构，只能靠「30 秒没用过」的启发式清理，
    // 短命线程会一直占着 registered_ 的名额。
    //
    // ctx<T>() 的析构由 OS 的 TLS 析构机制驱动（FlsAlloc /
    // pthread_key_create），不经过 __cxa_thread_atexit，
    // 避开 MinGW 上的崩溃 bug。
    struct ThreadCtx {
        // 本线程在每个 AccessLogWriter 实例上的缓冲。
        //
        // key 是 writer 身份：可能有多个 writer 实例，不能用单个 owner 字段。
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

                // 从登记表里摘掉。
                // 「查存活 + 摘除」必须是一个原子操作，否则 writer 可能在
                // 两步之间被销毁 -> use-after-free（见 remove_buf_if_writer_alive）。
                AccessLogWriter::remove_buf_if_writer_alive(key, kv.second.get());
            }
        }
    };

    // -------------------------------------------------------------------------
    // 存活 writer 注册表（进程级）
    // -------------------------------------------------------------------------
    //
    // 存的是裸指针，安全前提是：writer 析构时一定会把自己从表里摘掉
    // （见 ~AccessLogWriter）。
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

    // 摘除一个缓冲的登记。
    // 调用方必须持有 live_registry_mtx_，否则会有 TOCTOU 竞态：
    //   线程 A：查注册表拿到指针 -> 释放注册表锁
    //   线程 B：~AccessLogWriter() -> 销毁对象
    //   线程 A：unregister_buf_locked() -> use-after-free
    // 所以它是私有的，只由 remove_buf_if_writer_alive() 调用。
    void unregister_buf_locked(const ThreadBuf* id) {
        // 调用方已持有 reg_mtx_（见 remove_buf_if_writer_alive）
        for (auto it = registered_.begin(); it != registered_.end(); ++it) {
            auto sp = it->lock();
            if (!sp) continue;
            if (sp.get() == id) {
                registered_.erase(it);
                return;
            }
        }
    }

    // 「查 writer 还活着吗 + 摘除缓冲」—— 原子完成。
    //
    // 锁顺序：live_registry_mtx_ -> reg_mtx_（全程持有前者）。
    // ~AccessLogWriter 从不同时持有两把锁（先 flush 释放 reg_mtx_，
    // 再 unregister 释放 live_registry_mtx_），本函数是唯一同时持两者
    // 的地方且顺序固定，不会构成循环等待。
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

    // prune_dead_threads 的无锁版本（调用方已持有 reg_mtx_）。
    // 用 C++20 的 std::erase_if，比手写 erase(remove_if(...), end) 更简洁。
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
                          return sp->last_used.load(std::memory_order_relaxed) <
                                 cutoff.time_since_epoch().count();
                      });
    }

    // 取（必要时创建）当前线程的缓冲。
    //
    // 用 map 而不是单个 thread_local：可能有多个 AccessLogWriter 实例，
    // 单独的 thread_local 会被所有实例共享，按实例地址分开才不会写串。
    ThreadBuf& buf_for_current_thread() {
        // tls::ctx<> 带线程退出回调，ThreadCtx 析构时主动摘除登记。
        auto& ctx = mws::tls::ctx<ThreadCtx>();

        auto it = ctx.bufs.find(my_id_);
        if (it != ctx.bufs.end()) return *it->second;

        auto tb = std::make_shared<ThreadBuf>();
        // last_used 必须初始化，否则是 epoch，prune 会立刻把它当死缓冲删掉。
        tb->last_used.store(std::chrono::steady_clock::now()
                                .time_since_epoch()
                                .count(),
                            std::memory_order_relaxed);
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
        // 写 IO 在锁外，慢操作不阻塞其他线程。
        std::fwrite(out.data(), 1, out.size(), stderr);
        std::fflush(stderr);
    }

    size_t flush_bytes_;
    long long flush_interval_ms_;
    // 本 writer 的唯一身份（地址 + 全局代号，区分地址复用）。
    WriterId my_id_{this, 0};
    std::mutex reg_mtx_;
    // 所有活着的线程的缓冲（弱引用）。
    //
    // 强引用在各自的 thread_local 里，这里只做索引，
    // 供 flush_all_registered() 找到其他线程的缓冲。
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
// 访问日志 -- 接到任意日志系统
//
//   mws::mw::access_log_to(srv, [](const AccessLogRecord& r){ ... });
//
// 只定义最小抽象（AccessLogRecord + 回调），不 include 任何日志库：
// 换日志库不需要改框架代码，也不会出现多日志库共存的 ODR 问题。
//
//   mws::mw::access_log_to(srv, [](const mws::mw::AccessLogRecord& r) {
//       spdlog::info("{} {} {} {}us {}", r.method, r.path, r.status,
//                    r.duration_us, r.ip);
//   });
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
// flush 策略由用户回调决定（想实时 tail 就在回调里 flush）。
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
// 表单字段解码后拷进 std::string（生命周期安全）；
// 文件内容不读进内存，这里只是「把整个 body 读进内存」的便捷版。
// 大文件上传请用流式方案（mws::multipart::MultipartParser 或 Req::multipart()）。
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
        auto pairs = url::parse_query(body, /*plus_as_space=*/true);
        out.reserve(pairs.size());
        for (auto& [k, v] : pairs) {
            out.emplace(std::move(k), std::move(v));
        }
        return out;
    }

    // ---- multipart 边界提取 ----
    //
    // 从 Content-Type 里拿 boundary。uWS 的 MultipartParser 直接吃完整的
    // Content-Type，所以一般用 parse_multipart(body, content_type) 就行，
    // 这个函数只在需要单独拿 boundary 时用。
    //
    // 返回 std::string（不是 string_view）：content_type_boundary() 返回
    // std::string（去转义需要分配），返回 view 会指向临时对象。
    static std::string extract_boundary(std::string_view content_type) {
        return detail::content_type_boundary(content_type);
    }

    // ---- multipart 分段解析 ----
    //
    // 委托给 mws::multipart::MultipartParser（唯一的 multipart 实现）：
    // 把流式回调结果收集成 Part 向量以保持接口兼容；
    // 文件字段不把内容存进 value（需要内容用流式解析器）。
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
        std::string boundary = extract_boundary(content_type);
        if (boundary.empty()) return parts;

        multipart::MultipartParser parser(std::move(boundary));
        // 本便捷接口保持旧行为：不限部件数/总量（内容已整体在内存的 body）。
        parser.max_parts(0).max_total_bytes(0);
        parser.on_field([&parts](multipart::MultipartPart& mp) {
            Part p;
            p.name = mp.name();
            p.filename = mp.filename();
            p.is_file = mp.is_file();
            // 保持旧语义：无 Content-Type 头时 content_type 为空
            // （MultipartPart 默认 application/octet-stream）。
            for (auto& [k, v] : mp.headers()) {
                if (k == "content-type") { p.content_type = v; break; }
            }
            if (!p.is_file) p.value = mp.content();
            parts.push_back(std::move(p));
            return true;
        });
        parser.feed(body);
        parser.finish();
        if (!parser.ok()) parts.clear();
        return parts;
    }


};

// ===========================================================================
// 4. 限流
//
// 三种算法：
//   * TokenBucket   -- 令牌桶（允许突发，最常用）
//   * FixedWindow   -- 固定窗口（简单，有边界突刺）
//   * SlidingWindow -- 滑动窗口（精确，内存稍大）
//
// 维度：按 IP / 用户 ID / 任意 key。
// 单进程内存实现；多实例部署需换成 Redis 版（接口设计成可替换的
// LimiterBackend）。
// ===========================================================================
namespace ratelimit {

// ===========================================================================
// ShardedMap -- 分片的哈希表（限流器的公共基础设施）
//
// 三个内置限流器原本都是「一个全局 unordered_map + 一把全局锁」，
// 有两个问题：
//   1) 每请求一次堆分配：std::string(key) 构造临时串，
//      operator[] 又拷贝一份（IP 长度常超过 SSO 的 15 字节）。
//   2) 全局锁把请求串行化，高 QPS 下锁竞争成为瓶颈。
//
// 解法：
//   * 按 key 哈希分 N 个 shard，每 shard 一把锁（N=16 即 16 倍并行度）。
//   * find 不分配，miss 才 try_emplace —— 稳态下零分配。
// ===========================================================================
template <typename V, size_t kShards = 16>
class ShardedMap {
public:
    // 取某个 key 对应的 shard 引用（调用方必须持有该 shard 的锁）。
    //
    // FNV-1a：简单、快、分布够好，可直接对 view 的字节做。
    static size_t hash_of(std::string_view key) noexcept {
        uint64_t h = 14695981039346656037ULL;  // FNV offset basis
        for (char ch : key) {
            // 必须转 unsigned char：FNV-1a 按字节计算，
            // 而 char 在平台上可能是 signed，高位字节会被算成负数。
            h ^= static_cast<unsigned char>(ch);
            h *= 1099511628211ULL;             // FNV prime
        }
        return static_cast<size_t>(h);
    }

    struct Shard {
        std::mutex mtx;
        // 透明哈希：find(string_view) 不需要构造临时 std::string。
        using TransparentStringHash = detail::TransparentStringHash;
        std::unordered_map<std::string, V, TransparentStringHash,
                           std::equal_to<>> map;
    };

    // 找到 key 对应的条目；不存在就在 shard 里新建一个。
    //
    // 调用方必须已经锁住 shard：本函数内部不再加锁（避免死锁）。
    // out_new = true 表示这次是新建的（调用方可以初始化它）。
    static V& get_or_create(Shard& shard, std::string_view key,
                             bool& out_new) {
        auto it = shard.map.find(key);
        if (it != shard.map.end()) {
            out_new = false;
            return it->second;
        }
        // miss -> 这时才分配 string（稳态下不会走到这里）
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
    // 尝试消耗一个令牌。
    //
    // [[nodiscard]]：返回值决定请求放不放行，忽略它限流就形同虚设。
    [[nodiscard]] virtual Result acquire(std::string_view key) = 0;

    // 清理长时间没用的条目（防止内存无限增长），返回清理掉的条目数。
    //
    // 默认实现为空（纯内存限流器不需要）。内置内存限流器由
    // rate_limit 中间件自动调用，用户通常不需要手动调。
    [[nodiscard]] virtual size_t gc(std::chrono::seconds /*idle*/) { return 0; }
};

// ---- 令牌桶 ----
//
// 允许突发：桶容量 = burst，补充速率 = rate（每秒）。
// 例：rate=10, burst=20 -> 每秒补 10 个，最多攒 20 个。
class TokenBucket final : public Limiter {
public:
    // 参数保护：rate_per_sec <= 0 夹成 1.0（否则 retry_after 除零崩溃），
    // burst < 1 夹成 1.0（否则永远拿不到令牌）。
    TokenBucket(double rate_per_sec, double burst)
        : rate_(rate_per_sec > 0.0 ? rate_per_sec : 1.0),
          burst_(burst >= 1.0 ? burst : 1.0) {}

    Result acquire(std::string_view key) override {
        // 分片 + 免分配的热路径：按 key 哈希选 shard，
        // find 命中就复用（零分配），miss 才 try_emplace。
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
            // double -> long long 越界是 UB（[conv.fpint]/1），
            // b.tokens 来自用户配置的 burst，可能极大；
            // 用 double_to_ll_sat 做饱和转换。
            r.remaining = detail::double_to_ll_sat(b.tokens);
        } else {
            r.allowed = false;
            r.remaining = 0;
            // 需要等多久能攒够 1 个令牌
            //
            // 至少 1 秒：Retry-After: 0 会让客户端立刻重试 -> 紧循环。
            double need = 1.0 - b.tokens;
            double secs = std::ceil(need / rate_);
            // 同上：secs 可能超出 long long 范围（rate_ 极小时）
            r.retry_after = detail::double_to_ll_sat(secs);
            if (r.retry_after < 1) r.retry_after = 1;
        }
        return r;
    }

    // 清理长时间没用的桶（防止内存无限增长）。
    //
    // idle == 0 表示「全部清掉」（无视时间）：
    // steady_clock 的差值可能正好是 0，用 `>` 比较会漏掉刚创建的桶。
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
// 每个时间窗口内最多 N 次。简单高效，但有窗口边界突刺
// （59.9s 发 100 个，60.1s 又能发 100 个）。
class FixedWindow final : public Limiter {
public:
    // 参数保护：window <= 0 夹成 1 秒，
    // 否则 acquire() 里的 epoch 计算会除零崩溃。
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

    // 清理长时间没用的计数器（防止内存无限增长）：
    // 每个见过的 key（每个 IP）都会留下一条记录，公网 IP 无限，必须清理。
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
    // 参数保护：window <= 0 夹成 1 秒
    // （window = 0 时 cutoff = now，所有命中立刻滑出，限流等于没开）。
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
            hits.pop_front();  // deque 头删 O(1)，erase(begin) 是 O(n)
        }
        entry.last = now;

        Result r;
        if (limit_ == 0) {
            // limit = 0 表示「禁止所有请求」；此时 hits 一定是空的，
            // 绝不能走到下面 hits.front()（空 deque 取 front 是 UB）。
            r.allowed = false;
            r.remaining = 0;
            r.retry_after = 1;
            return r;
        }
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
            // double -> long long 越界是 UB（[conv.fpint]/1）
            r.retry_after = detail::double_to_ll_sat(secs);
            // 至少 1 秒，避免客户端紧循环重试
            if (r.retry_after < 1) r.retry_after = 1;
        }
        return r;
    }

    // 清理长时间没用的记录（防止内存无限增长）。
    //
    // 判断依据是「最后一次活动距今超过 idle」，和另外两个限流器一致；
    // 顺便把窗口外的时间戳滑掉，即使记录暂时不能删也不留过期数据。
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
                    hits.pop_front();  // deque 头删 O(1)，erase(begin) 是 O(n)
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
//   auto limiter = std::make_shared<mws::mw::ratelimit::TokenBucket>(10, 20);
//   mws::mw::rate_limit(srv, limiter, [](const mws::Req& r){ return r.remote_ip(); });
//
// key_fn 决定限流维度：IP / 用户 ID / API key。
// ===========================================================================
// 限流被拒时的统一响应（rate_limit / rate_limit_by_ip 共用，保证格式一致）。
inline void ratelimit_reject(Res& res, const ratelimit::Result& r,
                             int status_code = 429) {
    // Retry-After 最小 1 秒：0 的语义是「立刻重试」，
    // 客户端会立刻重试又被拒，形成紧循环。
    long long retry_after = r.retry_after > 0 ? r.retry_after : 1;

    res.status(status_code);
    {
        std::string v; v.reserve(24); detail::append_int(v, retry_after);
        res.header("retry-after", std::move(v));
    }
    res.header("x-ratelimit-limit", "0");
    res.header("x-ratelimit-remaining", "0");

    // 统一 envelope 格式：用 ApiError 的 details 字段承载额外信息，
    // retry_after 是 JSON number（不是 map<string,string> 强制成的字符串）。
    ApiError e = Err::make(status_code, "TOO_MANY_REQUESTS",
                           "too many requests");
    detail::JsonValue d = detail::JsonValue::make_object();
    d["retry_after"] = static_cast<double>(retry_after);
    e.set_details(std::move(d));
    res.fail(e);
}

// 限流通过时写回剩余额度
inline void ratelimit_ok(Res& res, const ratelimit::Result& r) {
    std::string v; v.reserve(24); detail::append_int(v, r.remaining);
    res.header("x-ratelimit-remaining", std::move(v));
}

template <typename S, typename KeyFn>
void rate_limit(S& srv, std::shared_ptr<ratelimit::Limiter> limiter,
                KeyFn key_fn, int status_code = 429) {
    // ---- 自动 GC ----
    //
    // 内存限流器会为每个 key（每个 IP）留一条记录，必须定期清理
    // limiter->gc()。自定义限流器（如 Redis 版）的 gc() 是空实现。
    // 线程用 weak_ptr 探测 limiter，limiter 释放后自行退出。
    //
    // 第一次 GC 在 30 秒后（不是 60 秒）：短命进程（测试 / CI）
    // 根本活不到 60 秒，30 秒是折中。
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

// 按 IP 限流（最常用）。
//
// IP 从 Res 上取（uWS 的 API 是这样），但 remote_ip() 在 next() 之前
// 就能拿到（getRemoteAddressAsText() 直接读 socket）。
// 必须先判限流再放行：先 next() 的话响应已经发出去，限流就写不进了。
//
// 优先用 X-Forwarded-For 第一段（反代场景，该头可伪造，仅可信反代后用），
// 没有就用 socket IP。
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
            next();
        },
        order::HIGH);
}

// ===========================================================================
// 5. 健康检查
//
// K8s / 负载均衡器需要：
//   /healthz   存活探针（进程还在吗）
//   /readyz    就绪探针（能接流量了吗）
//
// 停机时应让 readyz 返回 503，让 LB 把流量切走。
// ===========================================================================
class HealthState {
public:
    void set_ready(bool v) { ready_.store(v, std::memory_order_release); }
    bool ready() const { return ready_.load(std::memory_order_acquire); }

    // 标记为正在下线，就绪探针立刻返回 503
    void set_draining() { ready_.store(false, std::memory_order_release); }

private:
    std::atomic<bool> ready_{true};
};

template <typename S>
void health_check(S& srv, std::shared_ptr<HealthState> state = nullptr,
                  std::string_view live_path = "/healthz",
                  std::string_view ready_path = "/readyz") {
    if (!state) state = std::make_shared<HealthState>();

    // 统一 envelope 格式：
    //   成功 -> {"ok":true,"data":{"status":"ok"}}
    //   失败 -> {"ok":false,"error":{...}}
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


// ===========================================================================
// 指标 / Request ID / 认证工具包
//
//   auto reg = mws::mw::prometheus(srv);          // /metrics + 全请求采集
//   srv.use(mws::mw::request_id());              // X-Request-ID 透传/生成
//   mws::mw::auth::jwt_sign(claims, secret);     // HS256 JWT
// ===========================================================================

// ---------------- Prometheus / OpenMetrics ----------------
// 由 Server 在分派前写入，供指标中间件使用稳定的路由模板 label。
inline constexpr std::string_view kRoutePatternKey = "mws.route_pattern";

struct MetricsOptions {
    std::string metrics_path = "/metrics";
    std::vector<double> buckets = {0.005, 0.01, 0.025, 0.05, 0.1,
                                   0.25, 0.5, 1.0, 2.5, 5.0};
    bool use_path_label = false;  // 默认不用原始 path，避免高基数时间序列
};

class MetricsRegistry {
public:
    explicit MetricsRegistry(std::vector<double> buckets = {0.005, 0.01, 0.025, 0.05, 0.1,
                                                             0.25, 0.5, 1.0, 2.5, 5.0}) {
        set_buckets(std::move(buckets));
    }

    void set_buckets(std::vector<double> buckets) {
        std::lock_guard<std::mutex> lk(mu_);
        buckets_ = std::move(buckets);
        std::sort(buckets_.begin(), buckets_.end());
        buckets_.erase(std::unique(buckets_.begin(), buckets_.end()), buckets_.end());
        if (buckets_.empty()) buckets_.push_back(1.0);
        hist_.clear();
    }

    void inc_in_flight() { in_flight_.fetch_add(1, std::memory_order_relaxed); }
    void dec_in_flight() { in_flight_.fetch_sub(1, std::memory_order_relaxed); }

    void observe(std::string_view route, std::string_view method, int status,
                 double seconds, size_t req_bytes, size_t res_bytes = 0) {
        std::string key = make_key(route, method);
        std::lock_guard<std::mutex> lk(mu_);
        requests_[key + "|" + std::to_string(status)]++;
        request_bytes_[key] += req_bytes;
        response_bytes_[key] += res_bytes;
        auto& h = hist_[key];
        if (h.size() != buckets_.size()) h.assign(buckets_.size(), 0);
        for (size_t i = 0; i < buckets_.size(); ++i) {
            if (seconds <= buckets_[i]) h[i]++;
        }
        count_[key]++;
        sum_[key] += seconds;
    }

    // 分位数（测试 / 管理接口用，q 为 0~1 的比例，非法值返回 0）
    double quantile(std::string_view route, std::string_view method, double q) const {
        if (q <= 0 || q >= 1) return 0;
        std::lock_guard<std::mutex> lk(mu_);
        auto ck = count_.find(make_key(route, method));
        if (ck == count_.end() || ck->second == 0) return 0;
        size_t rank = static_cast<size_t>(std::ceil(q * static_cast<double>(ck->second)));
        auto h = hist_.find(make_key(route, method));
        if (h != hist_.end()) {
            size_t seen = 0;
            for (size_t i = 0; i < buckets_.size() && i < h->second.size(); ++i) {
                seen += h->second[i];
                if (seen >= rank) return buckets_[i];
            }
        }
        return buckets_.back();
    }

    std::string exposition() const {
        std::lock_guard<std::mutex> lk(mu_);
        std::string out;
        out += "# HELP mws_http_requests_total Total HTTP requests.\n"
               "# TYPE mws_http_requests_total counter\n";
        for (const auto& [k, v] : requests_) {
            auto [route, method, status] = split_request_key(k);
            out += "mws_http_requests_total{route=\"" + esc(route) + "\",method=\"" +
                   esc(method) + "\",status=\"" + esc(status) + "\"} " +
                   std::to_string(v) + "\n";
        }

        out += "# HELP mws_http_request_duration_seconds Request duration in seconds.\n"
               "# TYPE mws_http_request_duration_seconds histogram\n";
        for (const auto& [key, buckets] : hist_) {
            auto [route, method] = split_key(key);
            auto count = value_of(count_, key);
            for (size_t i = 0; i < buckets_.size() && i < buckets.size(); ++i) {
                out += "mws_http_request_duration_seconds_bucket{route=\"" + esc(route) +
                       "\",method=\"" + esc(method) + "\",le=\"" + fmt_bucket(buckets_[i]) +
                       "\"} " + std::to_string(buckets[i]) + "\n";
            }
            out += "mws_http_request_duration_seconds_bucket{route=\"" + esc(route) +
                   "\",method=\"" + esc(method) + "\",le=\"+Inf\"} " +
                   std::to_string(count) + "\n";
            out += "mws_http_request_duration_seconds_sum{route=\"" + esc(route) +
                   "\",method=\"" + esc(method) + "\"} " +
                   std::to_string(value_of(sum_, key)) + "\n";
            out += "mws_http_request_duration_seconds_count{route=\"" + esc(route) +
                   "\",method=\"" + esc(method) + "\"} " +
                   std::to_string(count) + "\n";
        }

        out += "# HELP mws_http_requests_in_flight Current in-flight requests.\n"
               "# TYPE mws_http_requests_in_flight gauge\n"
               "mws_http_requests_in_flight " +
               std::to_string(in_flight_.load(std::memory_order_relaxed)) + "\n";

        emit_bytes(out, "mws_http_request_bytes_total", request_bytes_);
        emit_bytes(out, "mws_http_response_bytes_total", response_bytes_);
        return out;
    }

private:
    using Counter = std::map<std::string, uint64_t>;
    using Sums = std::map<std::string, double>;
    using Hist = std::map<std::string, std::vector<uint64_t>>;

    static std::string make_key(std::string_view route, std::string_view method) {
        std::string key;
        key.reserve(route.size() + method.size() + 1);
        key.append(route); key.push_back('|'); key.append(method);
        return key;
    }
    static std::pair<std::string_view, std::string_view> split_key(std::string_view key) {
        auto p = key.find('|');
        if (p == std::string_view::npos) return {key, {}};
        return {key.substr(0, p), key.substr(p + 1)};
    }
    static std::tuple<std::string, std::string, std::string>
    split_request_key(std::string_view key) {
        auto p = key.rfind('|');
        if (p == std::string_view::npos) return {std::string(key), "", ""};
        auto [route, method] = split_key(key.substr(0, p));
        return {std::string(route), std::string(method), std::string(key.substr(p + 1))};
    }
    static std::string fmt_bucket(double v) {
        std::string s = std::to_string(v);
        while (s.size() > 1 && s.back() == '0') s.pop_back();
        if (s.back() == '.') s.pop_back();
        return s;
    }
    static std::string esc(std::string_view v) {
        std::string out;
        for (char c : v) {
            if (c == '\\' || c == '"') out.push_back('\\');
            if (c == '\n') out += "\\n";
            else out.push_back(c);
        }
        return out;
    }
    template <typename M>
    static auto value_of(const M& m, const std::string& key) ->
        typename M::mapped_type {
        auto it = m.find(key);
        return it == m.end() ? typename M::mapped_type{} : it->second;
    }
    static void emit_bytes(std::string& out, std::string_view name, const Counter& values) {
        for (const auto& [key, value] : values) {
            auto [route, method] = split_key(key);
            out += std::string(name) + "{route=\"" + esc(route) + "\",method=\"" +
                   esc(method) + "\"} " + std::to_string(value) + "\n";
        }
    }

    mutable std::mutex mu_;
    std::vector<double> buckets_;
    Counter requests_, request_bytes_, response_bytes_;
    Hist hist_;
    Counter count_;
    Sums sum_;
    std::atomic<uint64_t> in_flight_{0};
};

// 注册 /metrics 并采集所有请求。返回的 registry 与传入的是同一个对象。
struct InFlightGuard {
    std::shared_ptr<MetricsRegistry> registry;
    explicit InFlightGuard(std::shared_ptr<MetricsRegistry> r)
        : registry(std::move(r)) {
        registry->inc_in_flight();
    }
    InFlightGuard(const InFlightGuard&) = delete;
    InFlightGuard& operator=(const InFlightGuard&) = delete;
    ~InFlightGuard() { registry->dec_in_flight(); }
};

template <typename S>
std::shared_ptr<MetricsRegistry> prometheus(S& srv,
                                            std::shared_ptr<MetricsRegistry> reg = nullptr,
                                            MetricsOptions opts = {}) {
    if (!reg) reg = std::make_shared<MetricsRegistry>(opts.buckets);
    auto registry = reg;
    auto path_label = opts.use_path_label;
    srv.use([registry, path_label](const Req& req, Res& res, const Next& next) {
        InFlightGuard guard(registry);
        auto start = std::chrono::steady_clock::now();
        next();
        auto sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        std::string route;
        if (path_label) {
            route.assign(req.path());
        } else {
            auto pattern = req.get_or<std::string>(kRoutePatternKey, std::string{});
            route = pattern.empty() ? std::string(req.path()) : std::move(pattern);
        }
        registry->observe(route, req.method(), res.status_code(), sec,
                          req.body().size(), res.bytes_written());
    }, order::HIGH);
    srv.get(opts.metrics_path, [registry](const Req&, Res& res) {
        res.type("text/plain; version=0.0.4; charset=utf-8");
        res.text(registry->exposition());
    });
    return registry;
}

// ---------------- Request ID ----------------
inline constexpr std::string_view kRequestIdKey = "mws.request_id";

inline std::string make_request_id() {
    static std::atomic<uint64_t> seq{0};
    uint64_t n = seq.fetch_add(1, std::memory_order_relaxed);
    uint64_t t = static_cast<uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    uint64_t x = n ^ (t * 0x9E3779B97F4A7C15ULL);
    x ^= x >> 30; x *= 0xBF58476D1CE4E5B9ULL;
    x ^= x >> 27; x *= 0x94D049BB133111EBULL;
    x ^= x >> 31;
    static constexpr char hex[] = "0123456789abcdef";
    std::string out(16, '0');
    for (size_t i = 0; i < 16; ++i) out[i] = hex[(x >> ((15 - i) * 4)) & 0xF];
    return out;
}

inline std::string request_id_of(const Req& req) {
    return req.get_or<std::string>(kRequestIdKey, std::string{});
}

struct RequestIdOptions {
    std::string header = "X-Request-ID";
    bool trust_incoming = true;
    bool echo_response = true;
    size_t max_length = 128;
};

inline Middleware request_id(RequestIdOptions opts = {}) {
    return [opts](const Req& req, Res& res, const Next& next) {
        std::string id;
        if (opts.trust_incoming) {
            id = std::string(req.header(opts.header));
            if (id.empty()) id = std::string(req.header("X-Trace-ID"));
        }
        bool valid = !id.empty() && id.size() <= opts.max_length;
        for (char c : id) {
            auto u = static_cast<unsigned char>(c);
            if (u < 0x20 || u == 0x7F) { valid = false; break; }
        }
        if (!valid) id = make_request_id();
        req.set<std::string>(kRequestIdKey, id);
        if (opts.echo_response) res.header(opts.header, id);
        next();
    };
}

// ---------------- 认证工具包 ----------------
namespace auth {

namespace detail {
inline std::span<const unsigned char> bytes(std::string_view s) {
    return {reinterpret_cast<const unsigned char*>(s.data()), s.size()};
}
inline std::string b64url(std::span<const unsigned char> data) {
    std::string s = mws::detail::base64_encode(data);
    for (char& c : s) {
        if (c == '+') c = '-';
        else if (c == '/') c = '_';
    }
    while (!s.empty() && s.back() == '=') s.pop_back();
    return s;
}
inline std::optional<std::vector<unsigned char>> unb64url(std::string_view s) {
    std::string tmp(s);
    for (char& c : tmp) {
        if (c == '-') c = '+';
        else if (c == '_') c = '/';
    }
    while (tmp.size() % 4) tmp.push_back('=');
    return mws::crypto::base64_decode(tmp);
}
inline bool ct_equal(std::span<const unsigned char> a, std::span<const unsigned char> b) {
    if (a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i) diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    return diff == 0;
}
inline std::optional<std::string> verify_signed(std::string_view value,
                                                 std::string_view secret) {
    auto dot = value.rfind('.');
    if (dot == std::string_view::npos || dot == 0) return std::nullopt;
    auto payload = value.substr(0, dot);
    auto sig = unb64url(value.substr(dot + 1));
    auto expected = mws::crypto::hmac_sha256(bytes(secret), bytes(payload));
    if (!sig || !expected || !ct_equal(*sig, *expected)) return std::nullopt;
    return std::string(payload);
}
}  // namespace detail

// 签名 Cookie：<payload>.<base64url(HMAC-SHA256)>
inline std::string sign_cookie(std::string_view value, std::string_view secret) {
    auto mac = mws::crypto::hmac_sha256(detail::bytes(secret), detail::bytes(value));
    std::string out(value);
    out.push_back('.');
    if (mac) out += detail::b64url(*mac);
    return out;
}
inline std::optional<std::string> verify_cookie(std::string_view signed_value,
                                                 std::string_view secret) {
    return detail::verify_signed(signed_value, secret);
}

// JWT HS256
inline std::string jwt_sign(const mws::json::JsonValue& claims, std::string_view secret,
                             std::chrono::seconds ttl = std::chrono::seconds{3600}) {
    mws::json::JsonValue header = mws::json::JsonValue::make_object();
    header["alg"] = std::string_view("HS256");
    header["typ"] = std::string_view("JWT");
    std::string hjson = header.dump(-1);
    std::string h = detail::b64url(detail::bytes(hjson));

    mws::json::JsonValue body = claims;
    // 调用方显式提供 exp 时尊重它；只有未提供时才按 ttl 生成。
    // ttl <= 0 表示「不自动加过期时间」（可用于长期 token）。
    auto existing_exp = body["exp"].as_number();
    if (!existing_exp && ttl.count() > 0) {
        body["exp"] = static_cast<double>(
            std::chrono::system_clock::to_time_t(std::chrono::system_clock::now() + ttl));
    }
    std::string pjson = body.dump(-1);
    std::string p = detail::b64url(detail::bytes(pjson));
    std::string input = h + "." + p;
    auto mac = mws::crypto::hmac_sha256(detail::bytes(secret), detail::bytes(input));
    if (!mac) return {};
    return input + "." + detail::b64url(*mac);
}

inline std::optional<mws::json::JsonValue> jwt_verify(std::string_view token,
                                                       std::string_view secret) {
    if (!detail::verify_signed(token, secret)) return std::nullopt;
    auto d1 = token.find('.');
    if (d1 == std::string_view::npos) return std::nullopt;
    auto d2 = token.find('.', d1 + 1);
    if (d2 == std::string_view::npos) return std::nullopt;
    auto hb = detail::unb64url(token.substr(0, d1));
    auto pb = detail::unb64url(token.substr(d1 + 1, d2 - d1 - 1));
    if (!hb || !pb) return std::nullopt;
    std::string herr;
    auto header = mws::json::try_parse(
        {reinterpret_cast<const char*>(hb->data()), hb->size()}, &herr);
    if (!header || (*header)["alg"].as_string("") != "HS256") return std::nullopt;
    auto typ = (*header)["typ"].as_string("");
    if (!typ.empty() && typ != "JWT") return std::nullopt;
    auto claims = mws::json::try_parse(
        {reinterpret_cast<const char*>(pb->data()), pb->size()}, &herr);
    if (!claims) return std::nullopt;
    if (auto exp = (*claims)["exp"].as_number()) {
        auto now = static_cast<double>(std::chrono::system_clock::to_time_t(
            std::chrono::system_clock::now()));
        if (*exp <= now) return std::nullopt;
    }
    return *claims;
}

inline std::optional<std::pair<std::string, std::string>>
parse_basic(std::string_view authorization) {
    if (!mws::detail::istarts_with(authorization, "Basic ")) return std::nullopt;
    auto decoded = mws::crypto::base64_decode(authorization.substr(6));
    if (!decoded) return std::nullopt;
    std::string text(reinterpret_cast<const char*>(decoded->data()), decoded->size());
    auto colon = text.find(':');
    if (colon == std::string::npos) return std::nullopt;
    return std::make_pair(text.substr(0, colon), text.substr(colon + 1));
}

struct BasicAuthOptions {
    std::vector<std::pair<std::string, std::string>> credentials;
    std::string realm = "mws";
};

inline Middleware basic_auth(BasicAuthOptions opts) {
    return [opts](const Req& req, Res& res, const Next& next) {
        auto parsed = parse_basic(req.header("authorization"));
        bool ok = false;
        if (parsed) {
            for (const auto& [u, p] : opts.credentials) {
                bool user_ok = parsed->first.size() == u.size() &&
                    detail::ct_equal(detail::bytes(parsed->first), detail::bytes(u));
                bool pass_ok = parsed->second.size() == p.size() &&
                    detail::ct_equal(detail::bytes(parsed->second), detail::bytes(p));
                if (user_ok && pass_ok) { ok = true; break; }
            }
        }
        if (!ok) {
            res.status(status::UNAUTHORIZED);
            res.header("WWW-Authenticate", "Basic realm=\"" + opts.realm + "\"");
            res.text("unauthorized");
            return;
        }
        next();
    };
}

// Bearer JWT + 角色校验。role 可以是字符串或字符串数组。
inline Middleware require_roles(std::vector<std::string> allowed, std::string_view secret,
                                bool any_of = true) {
    auto key = std::string(secret);
    return [allowed, key, any_of](const Req& req, Res& res, const Next& next) {
        auto auth = req.header("authorization");
        if (!mws::detail::istarts_with(auth, "Bearer ")) {
            res.status(status::UNAUTHORIZED).text("unauthorized");
            return;
        }
        auto claims = jwt_verify(auth.substr(7), key);
        if (!claims) {
            res.status(status::UNAUTHORIZED).text("invalid token");
            return;
        }
        auto role = (*claims)["role"];
        std::vector<std::string> roles;
        if (auto s = role.as_string()) roles.emplace_back(*s);
        else if (auto arr = role.try_array()) {
            for (const auto& r : **arr) {
                if (auto item = r.as_string()) roles.emplace_back(*item);
            }
        }
        bool ok = any_of ? false : true;
        for (const auto& need : allowed) {
            bool found = std::find(roles.begin(), roles.end(), need) != roles.end();
            if (any_of && found) { ok = true; break; }
            if (!any_of && !found) { ok = false; break; }
        }
        if (!ok) {
            res.status(status::FORBIDDEN).text("forbidden");
            return;
        }
        req.set<std::string>("mws.jwt_sub", std::string((*claims)["sub"].as_string("")));
        next();
    };
}

}  // namespace auth
}  // namespace mw
}  // namespace mws

#endif // MWS_MOD_MIDDLEWARE
