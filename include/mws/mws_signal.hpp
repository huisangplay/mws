// ===========================================================================
// mws_signal.hpp —— 优雅退出（Ctrl+C / SIGTERM）
//
//   #include "mws.hpp"
//   #include "mws_signal.hpp"
//
// 用法：
//   int main() {
//       mws::Server srv;
//       srv.get("/", [](const mws::Req&, mws::Res& res) { res.text("hi"); });
//
//       auto guard = mws::signal::on_shutdown([&]{
//           srv.stop();
//           std::puts("bye");
//       });
//
//       srv.run("0.0.0.0", 8080);
//   }
//
// on_shutdown() 返回的 ShutdownGuard 是可以显式注销回调的句柄：
//   * 丢弃返回值 -> 回调依然有效
//   * 保存返回值 -> 需要显式 guard.reset() 才注销
//
// 支持：Windows 的 Ctrl+C / Ctrl+Break / 关闭窗口；
//       Linux/mac 的 SIGINT / SIGTERM / SIGHUP。
//
// 信号处理函数里只做异步信号安全的操作：用自管道 / 自唤醒 socket
// 把信号转成普通事件，真正的清理逻辑在主线程里跑。
// ===========================================================================
#pragma once

#ifndef MWS_MOD_SIGNAL
#define MWS_MOD_SIGNAL

#include "mws.hpp"

#include <atomic>
#include <csignal>
#include <cstdio>
#include <functional>
#include <mutex>

#if defined(_WIN32)
#    ifndef WIN32_LEAN_AND_MEAN
#        define WIN32_LEAN_AND_MEAN
#    endif
#    ifndef NOMINMAX
#        define NOMINMAX
#    endif
#    include <windows.h>
#else
#    include <unistd.h>
#endif

namespace mws {
namespace signal {

namespace detail {

// 全局状态（信号处理函数只能访问这个）
inline std::atomic<bool> g_triggered{false};
inline std::mutex g_mtx;
inline std::function<void()> g_callback;
inline std::atomic<int> g_signo{0};

// 回调的「代次」（generation）。
//
// 用代次号而不是「已经执行过」的布尔标记：布尔标记有竞态 ——
// run_callback() 抢到执行权开始跑之后，set() 把标记清掉，
// 另一个 run_callback() 就能再跑一次，导致同一个回调并发执行两次
// （对 shutdown 回调就是两次 srv.stop() / 两次关同一个文件）。
//
// 现在：set() 递增代次，run_callback() 记住自己跑的是哪一代，
// 同一代只跑一次，新注册的下一代可以再跑；正在跑的那一代不会被
// 并发重入（由 g_running 保护）。
//
// 「正在跑」的标记必须独立于「跑过」的标记：g_ran（这一代跑过了吗）
// 和 g_running（现在有人正在跑吗）。
inline std::atomic<unsigned> g_generation{0};
inline std::atomic<bool> g_running{false};
// 这一代是否已经跑过（只关心 g_generation 的那一位）
inline std::atomic<bool> g_ran{false};

// ---- 注册序号 ----
//
// 每次 set() / on_shutdown() 都拿到一个新序号。ShutdownGuard 记住自己注册时
// 的序号，析构时只有「当前序号 == 我的序号」才真的注销回调，
// 这样 A 被 B 覆盖之后，A 的析构不会误伤 B。
inline std::atomic<uint64_t> g_reg_seq{0};

#if defined(_WIN32)
inline HANDLE g_event = nullptr;
#else
inline int g_pipe[2] = {-1, -1};
#endif

// 信号处理函数 —— 必须尽量简短
inline void handler(int signo) {
    g_signo.store(signo, std::memory_order_relaxed);
    g_triggered.store(true, std::memory_order_release);

#if defined(_WIN32)
    if (g_event) {
        SetEvent(g_event);
    }
#else
    // 自管道唤醒 select/poll
    if (g_pipe[1] >= 0) {
        char c = 1;
        ssize_t n = ::write(g_pipe[1], &c, 1);
        (void)n;
    }
#endif
}

// 在主线程里执行真正的清理逻辑，保证同一代回调只执行一次且不并发执行。
//
// 三步协议：
//   1. g_running 用 compare_exchange 抢执行权（已有别人在跑就返回）
//   2. 这一代跑过了就释放执行权并返回
//   3. 标记这一代跑过了，执行回调
// g_ran 的判断和标记都在持有 g_running 时做，释放放在最后，
// 否则两个线程可能都通过检查。
inline void run_callback() {
    // ---- 1. 抢执行权（防并发）----
    bool expected = false;
    if (!g_running.compare_exchange_strong(expected, true,
                                           std::memory_order_acq_rel)) {
        return;   // 已经有人在跑了
    }

    // 无论走哪条路径都必须释放执行权 —— 用 RAII 保证。
    struct RunningGuard {
        ~RunningGuard() { g_running.store(false, std::memory_order_release); }
    } running_guard;

    // ---- 2/3. 这一代跑过了吗 ----
    // set() 会递增 g_generation 并清 g_ran，所以必须原子地检查
    // 「generation 对应的 g_ran」；否则 set() 可能在这两步之间插入，
    // 让新一代的回调被错误地判定为“已跑过”。
    const unsigned gen = g_generation.load(std::memory_order_acquire);
    if (g_ran.load(std::memory_order_acquire)) {
        return;
    }
    if (g_generation.load(std::memory_order_acquire) != gen ||
        g_ran.load(std::memory_order_acquire)) {
        // 代次在检查期间变了：当前这一代由拿到新代次的调用方处理。
        return;
    }

        // 标记「这一代跑过了」。g_running 已经序列化了并发的 set()/reset()：
        // 它们只会在没人在跑时清 g_ran；这里持执行权，所以不会和它们交错。
        g_ran.store(true, std::memory_order_release);

    std::function<void()> fn;
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        fn = g_callback;
    }
    if (fn) {
        try {
            fn();
        } catch (...) {
            // 清理失败也不能让进程崩掉
        }
    }
}

// Windows 控制台控制处理器。
// 放在 detail 里是因为 on_shutdown()（自由函数）也要注册它，
// 访问不了 ShutdownGuard 的私有成员。
#if defined(_WIN32)
inline BOOL WINAPI ctrl_handler(DWORD type) {
    switch (type) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
        case CTRL_CLOSE_EVENT:
        case CTRL_LOGOFF_EVENT:
        case CTRL_SHUTDOWN_EVENT:
            g_triggered.store(true, std::memory_order_release);
            // 直接在控制台线程执行清理：
            // Windows 给控制台处理函数的时间很短（约 5 秒），
            // 这里只做「标记 + 执行回调」，复杂的清理交给回调自己。
            run_callback();
            return TRUE;
        default:
            return FALSE;
    }
}
#endif

inline void ensure_platform_init() {
#if defined(_WIN32)
    static std::once_flag once;
    std::call_once(once, [] {
        g_event = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    });
#else
    static std::once_flag once;
    std::call_once(once, [] {
        if (::pipe(g_pipe) == 0) {
            ::fcntl(g_pipe[0], F_SETFL, O_NONBLOCK);
            ::fcntl(g_pipe[1], F_SETFL, O_NONBLOCK);
        }
    });
#endif
}

// 安装平台信号处理器。
// ShutdownGuard::set() 和 on_shutdown() 共用同一份注册动作，避免静默分叉。
// 幂等：重复调用安全（set 同一个 handler 只是覆盖）。
inline void install_signal_handlers() {
#if defined(_WIN32)
    // Windows 的 SetConsoleCtrlHandler 是唯一能优雅处理 Ctrl+C 的方式。
    // std::signal 在 Windows 上对 SIGINT 的支持很不靠谱（进程可能直接被杀）。
    ::SetConsoleCtrlHandler(&ctrl_handler, TRUE);
#else
    struct sigaction sa;
    sa.sa_handler = &handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    ::sigaction(SIGINT, &sa, nullptr);
    ::sigaction(SIGTERM, &sa, nullptr);
    ::sigaction(SIGHUP, &sa, nullptr);
#endif
}

}  // namespace detail

// 注册退出回调。返回的 guard 析构时自动解除信号处理（恢复默认行为）。
class ShutdownGuard {
public:
    ShutdownGuard() = default;
    explicit ShutdownGuard(std::function<void()> fn) { set(std::move(fn)); }

    ShutdownGuard(const ShutdownGuard&) = delete;
    ShutdownGuard& operator=(const ShutdownGuard&) = delete;

    ~ShutdownGuard() { reset_internal(false); }

    void set(std::function<void()> fn) {
        detail::ensure_platform_init();
        {
            std::lock_guard<std::mutex> lk(detail::g_mtx);
            detail::g_callback = std::move(fn);
        }
        // 记住「我注册的是哪一次」，析构时据此判断该不该注销
        my_seq_ = detail::g_reg_seq.fetch_add(1, std::memory_order_acq_rel) + 1;

        // 递增代次，允许新注册的回调再执行一次（否则第一次触发之后，
        // 后续 set() 注册的回调永远不会跑）。
        //
        // 递增代次和清 g_ran 必须原子地做，否则会和正在跑的回调打架
        // （另一个线程清掉 g_ran 后，第三个线程的 run_callback 会再跑一次）。
        // 所以用 g_running 保护：有回调正在跑就不清 g_ran，保守但安全
        // （最坏是「新回调要等下一次 set() 才生效」，不会并发跑两次）。
        detail::g_generation.fetch_add(1, std::memory_order_acq_rel);
        if (!detail::g_running.load(std::memory_order_acquire)) {
            detail::g_ran.store(false, std::memory_order_release);
        }

        // 平台信号注册只有一份实现（在 detail::install_signal_handlers）
        detail::install_signal_handlers();
    }

    // 显式注销回调。
    //
    // 析构和显式调用的语义不同：
    //   析构 -> 只在「回调还是我注册的」时才注销
    //   显式 -> 无条件注销当前回调
    // on_shutdown() 返回的 guard 不持有注册所有权（my_seq_ == 0），
    // 因为「丢弃返回值」和「保存返回值」在语法上无法区分。
    void reset() {
        reset_internal(true);
    }

    void reset_internal(bool explicit_call) {
        if (!explicit_call) {
            // my_seq_ == 0 -> 这个 guard 不拥有注册权
            //（默认构造，或 on_shutdown() 返回的那种）
            if (my_seq_ == 0) return;
            // 当前回调已经不是「我注册的那个」了 —— 别人覆盖过了，我不管。
            if (detail::g_reg_seq.load(std::memory_order_acquire) != my_seq_) {
                my_seq_ = 0;
                return;
            }
            my_seq_ = 0;
        }

        // 这里只清回调，不撤信号处理器：撤了的话「回调还在、但 Ctrl+C
        // 已经不管用了」，回调永远不会触发，静默失效最难查。
        {
            std::lock_guard<std::mutex> lk(detail::g_mtx);
            detail::g_callback = nullptr;
        }
        // 递增代次，让之后 set() 注册的新回调能正常跑一次。
        // 不清 g_ran：有回调正在跑时清了会打开「并发跑两次」的口子。
        detail::g_generation.fetch_add(1, std::memory_order_acq_rel);
    }

    // 是否已经收到退出信号
    [[nodiscard]] static bool triggered() {
        return detail::g_triggered.load(std::memory_order_acquire);
    }

    // 主动触发退出（等价于收到 Ctrl+C）
    static void trigger() {
        detail::g_triggered.store(true, std::memory_order_release);
        detail::run_callback();
    }

private:

    // 我注册时的序号（0 = 没注册过）。
    // on_shutdown() 返回的 guard 故意不设这个值，这样丢弃返回值时
    // 临时 guard 析构也不会注销回调。
    uint64_t my_seq_ = 0;
};

// 便捷函数：注册退出回调
//
// 用法：
//   auto guard = on_shutdown([&]{ srv.stop(); });
//
// 返回值可以不保存：guard 只是「一个可以注销回调的句柄」，
// 回调存在静态存储里，不保存 guard 也一直有效，直到进程退出。
// 返回值标了 [[nodiscard]]；想注销时显式调 guard.reset()。
[[nodiscard]] inline ShutdownGuard on_shutdown(std::function<void()> fn) {
    // 走自己的注册路径，不经过 set()：set() 会把序号记到 guard 上，
    // 那样 guard 析构时就会注销回调。
    detail::ensure_platform_init();
    {
        std::lock_guard<std::mutex> lk(detail::g_mtx);
        detail::g_callback = std::move(fn);
    }
    detail::g_reg_seq.fetch_add(1, std::memory_order_acq_rel);
    detail::g_generation.fetch_add(1, std::memory_order_acq_rel);
    if (!detail::g_running.load(std::memory_order_acquire)) {
        detail::g_ran.store(false, std::memory_order_release);
    }

    // 平台信号注册只有一份实现（和 ShutdownGuard::set() 共用）
    detail::install_signal_handlers();

    // 返回一个「不持有所有权」的 guard：
    // my_seq_ == 0 -> 析构时什么都不做（不会误注销回调）
    return ShutdownGuard();
}

}  // namespace signal
}  // namespace mws

#endif // MWS_MOD_SIGNAL
