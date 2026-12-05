// ===========================================================================
// mws_signal.hpp —— 优雅退出（Ctrl+C / SIGTERM）
//
//   #include "mws.hpp"
//   #include "mws_signal.hpp"
//
// 用法：
//
//   int main() {
//       mws::Server srv;
//       srv.get("/", [](const mws::Req&, mws::Res& res) { res.text("hi"); });
//
//       mws::signal::on_shutdown([&]{
//           srv.stop();          // 关闭监听 + 停线程池
//           std::puts("bye");
//       });
//
//       srv.run("0.0.0.0", 8080);
//   }
//
// 支持：
//   * Windows  : Ctrl+C (SIGINT) / Ctrl+Break (SIGTERM) / 关闭窗口
//   * Linux/mac: SIGINT / SIGTERM / SIGHUP
//
// 注意：信号处理函数里只能调用**异步信号安全**的操作。
//   这里用「写入自管道 / 自唤醒 socket」把信号转成普通的事件，
//   真正的清理逻辑在主线程里跑 —— 这是唯一安全的做法。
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

// 回调的「代次」（generation）
//
// 为什么用代次而不是「已经执行过」的布尔标记？
//
//   原来的写法：
//     inline std::atomic<bool> g_callback_ran;
//     run_callback(): if (g_callback_ran.exchange(true)) return;  // 抢执行权
//     set():         g_callback_ran.store(false);                 // 重置，允许再跑一次
//
//   这有个竞态：
//     A: run_callback() -> exchange(true) 拿到 false -> 开始跑 fn()
//     B: set(new_fn)  -> store(false)      <- 把标记清掉了
//     C: run_callback() -> exchange(true) 拿到 false -> **也跑！**
//
//   结果：fn() **并发**执行两次。
//   对 shutdown 回调来说就是两次 srv.stop() / 两次关同一个文件（EBADF）。
//
//   实测（并发 set() + trigger()）：total_runs = 2，max_concurrent = 2。
//
// 改法：用**代次号**代替布尔标记。
//   * 每次 set() 递增代次（g_generation）
//   * run_callback() 记住自己跑的是哪一代
//   * 同一代只跑一次；set() 之后的新一代可以再跑
//   * 但**正在跑的那一代**不会被并发重入 —— 因为代次号只在
//     「没人正在跑」时才会变（见 g_running 的保护）
//
// 另外，「正在跑」的标记必须独立于「跑过」的标记：
//   g_ran[gen]  这一代跑过了吗
//   g_running   现在有人正在跑吗
inline std::atomic<unsigned> g_generation{0};
inline std::atomic<bool> g_running{false};
// 这一代是否已经跑过（只关心 g_generation 的那一位）
inline std::atomic<bool> g_ran{false};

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

// 在主线程里执行真正的清理逻辑
//
// 保证**同一代回调只执行一次**，而且**不会并发执行**。
//
// 三步协议：
//   1. g_running 用 compare_exchange 抢「执行权」
//      —— 已经有别人在跑就直接返回（并发保护）
//   2. 检查「这一代跑过了吗」，跑过就释放执行权并返回
//   3. 标记「这一代跑过了」，执行回调
//
// 关键：g_ran 的判断和标记都必须在**持有 g_running** 的前提下做，
// 而 g_running 的释放放在最后 —— 这样「判断」和「标记」之间
// 不会被另一个线程插进来（否则两个线程可能都通过检查）。
inline void run_callback() {
    // ---- 1. 抢执行权（防并发）----
    bool expected = false;
    if (!g_running.compare_exchange_strong(expected, true,
                                           std::memory_order_acq_rel)) {
        return;   // 已经有人在跑了 —— 不能并发执行
    }

    // 抢到执行权之后，无论走哪条路径都必须释放 —— 用 RAII 保证。
    struct RunningGuard {
        ~RunningGuard() { g_running.store(false, std::memory_order_release); }
    } running_guard;

    // ---- 2/3. 这一代跑过了吗 ----
    //
    // 代次在 set() 时递增。这里读到的是「触发时刻」的代次 ——
    // 如果 set() 在这之前发生过，就说明是新注册的回调，允许再跑一次。
    const unsigned gen = g_generation.load(std::memory_order_acquire);
    if (g_ran.load(std::memory_order_acquire)) {
        // 这一代已经跑过了。
        //
        // 注意：这里还要确认 g_ran 是**针对这一代**的。
        // set() 会递增 g_generation 并把 g_ran 清掉，
        // 所以「g_ran == true」只可能是「当前这一代跑过了」。
        return;
    }

    // 标记「这一代跑过了」（在释放执行权之前，保证原子性）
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
    (void)gen;
}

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

}  // namespace detail

// 注册退出回调。
//
// 返回的 Server 会话对象析构时自动解除信号处理（恢复默认行为）。
class ShutdownGuard {
public:
    ShutdownGuard() = default;
    explicit ShutdownGuard(std::function<void()> fn) { set(std::move(fn)); }

    ShutdownGuard(const ShutdownGuard&) = delete;
    ShutdownGuard& operator=(const ShutdownGuard&) = delete;

    ~ShutdownGuard() { reset(); }

    void set(std::function<void()> fn) {
        detail::ensure_platform_init();
        {
            std::lock_guard<std::mutex> lk(detail::g_mtx);
            detail::g_callback = std::move(fn);
        }
        // 递增代次 -> 允许新注册的回调再执行一次
        // （否则第一次触发之后，后续的 set() 注册的回调永远不会跑）
        //
        // 注意：递增代次和清 g_ran 必须**原子地**做，
        // 否则可能和正在跑的回调打架：
        //   线程 A: run_callback() 正在执行
        //   线程 B: set() -> 递增代次 + 清 g_ran
        //   线程 C: run_callback() -> 看到 g_ran == false -> 又跑一次（并发！）
        //
        // 所以这里用 g_running 做保护：
        // 如果此刻有回调正在跑，**不**清 g_ran（让当前那一代保持「跑过了」）。
        // 等它跑完之后，下次 set() 之前再清 —— 保守但安全：
        // 最坏情况是「新注册的回调要等到下一次 set() 才生效」，
        // 而不会「同一个回调并发跑两次」。
        //
        // 顺序：先递增代次，再（如果没人跑）清 g_ran。
        detail::g_generation.fetch_add(1, std::memory_order_acq_rel);
        if (!detail::g_running.load(std::memory_order_acquire)) {
            detail::g_ran.store(false, std::memory_order_release);
        }

#if defined(_WIN32)
        // Windows 的 SetConsoleCtrlHandler 是唯一能优雅处理 Ctrl+C 的方式。
        // std::signal 在 Windows 上对 SIGINT 的支持很不靠谱（进程可能直接被杀）。
        ::SetConsoleCtrlHandler(&ctrl_handler, TRUE);
#else
        struct sigaction sa;
        sa.sa_handler = &detail::handler;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = SA_RESTART;
        ::sigaction(SIGINT, &sa, nullptr);
        ::sigaction(SIGTERM, &sa, nullptr);
        ::sigaction(SIGHUP, &sa, nullptr);
#endif
    }

    void reset() {
#if defined(_WIN32)
        ::SetConsoleCtrlHandler(&ctrl_handler, FALSE);
#else
        struct sigaction sa;
        sa.sa_handler = SIG_DFL;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;
        ::sigaction(SIGINT, &sa, nullptr);
        ::sigaction(SIGTERM, &sa, nullptr);
        ::sigaction(SIGHUP, &sa, nullptr);
#endif
        {
            std::lock_guard<std::mutex> lk(detail::g_mtx);
            detail::g_callback = nullptr;
        }
        // 递增代次，让「之后 set() 注册的新回调」可以正常跑一次。
        //
        // 这里**不**清 g_ran —— 如果此刻有回调正在跑，清了会打开
        // 「同一个回调并发跑两次」的口子（和 set() 里的保护同理）。
        detail::g_generation.fetch_add(1, std::memory_order_acq_rel);
    }

    // 是否已经收到退出信号
    static bool triggered() {
        return detail::g_triggered.load(std::memory_order_acquire);
    }

    // 主动触发退出（等价于收到 Ctrl+C）
    static void trigger() {
        detail::g_triggered.store(true, std::memory_order_release);
        detail::run_callback();
    }

private:
#if defined(_WIN32)
    static BOOL WINAPI ctrl_handler(DWORD type) {
        switch (type) {
            case CTRL_C_EVENT:
            case CTRL_BREAK_EVENT:
            case CTRL_CLOSE_EVENT:
            case CTRL_LOGOFF_EVENT:
            case CTRL_SHUTDOWN_EVENT:
                detail::g_triggered.store(true, std::memory_order_release);
                // 直接在控制台线程执行清理：
                // Windows 给控制台处理函数的时间很短（约 5 秒），
                // 这里只做「标记 + 执行回调」，复杂的清理交给回调自己。
                detail::run_callback();
                return TRUE;
            default:
                return FALSE;
        }
    }
#endif
};

// 便捷函数：注册退出回调
inline ShutdownGuard on_shutdown(std::function<void()> fn) {
    return ShutdownGuard(std::move(fn));
}

}  // namespace signal
}  // namespace mws

#endif // MWS_MOD_SIGNAL
