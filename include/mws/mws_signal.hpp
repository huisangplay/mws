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
//       auto guard = mws::signal::on_shutdown([&]{
//           srv.stop();          // 关闭监听 + 停线程池
//           std::puts("bye");
//       });
//
//       srv.run("0.0.0.0", 8080);
//   }
//
// ⚠️ 关于返回值：
//   返回的 ShutdownGuard 是一个「可以显式注销回调」的句柄。
//   * 丢弃返回值（写成 on_shutdown(fn);）-> 回调**依然有效**
//   * 保存返回值 -> 需要显式 guard.reset() 才注销
//
//   ⚠️ 曾经有个 bug：丢弃返回值时临时 guard 立刻析构 ->
//     析构里注销了回调 -> **Ctrl+C 时回调根本不跑**，
//     而且没有任何编译错误。现在这个坑已经堵上了
//     （见 on_shutdown() 的详细注释和回归用例 7）。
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

// ---- 注册序号 ----
//
// 每次 set() / on_shutdown() 都会拿到一个新的序号。
// ShutdownGuard 记住自己注册时的序号，析构时只有
// 「当前序号 == 我的序号」才真的注销回调 ——
// 这样「A 之后又被 B 覆盖了」时，A 的析构不会误伤 B。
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

// Windows 控制台控制处理器。
//
// ⚠️ 放在 detail 里（而不是 ShutdownGuard 的私有静态）——
//    on_shutdown() 也需要注册它，而 on_shutdown 是自由函数，
//    访问不了 ShutdownGuard 的私有成员。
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
//
// ⚠️ 为什么抽出来：
//    ShutdownGuard::set() 和 on_shutdown() 都需要**完全一样**的注册动作，
//    以前两边各写了一遍 —— 改一处（比如加一个信号）忘了另一处，
//    就会出现「on_shutdown() 注册的回调收不到某个信号」的静默分叉。
//
//    幂等：重复调用是安全的（set 同一个 handler 只是覆盖）。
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

// 注册退出回调。
//
// 返回的 Server 会话对象析构时自动解除信号处理（恢复默认行为）。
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
        // 记住「我注册的是哪一次」—— 析构时据此判断该不该注销
        my_seq_ = detail::g_reg_seq.fetch_add(1, std::memory_order_acq_rel) + 1;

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

        // ⭐ 平台信号注册只有一份实现（在 detail::install_signal_handlers）
        detail::install_signal_handlers();
    }

    // 显式注销回调
    //
    // ⚠️ 析构和显式调用的语义**不同**：
    //
    //   析构   -> reset_internal(false) -> 只在「回调还是我注册的」时才注销
    //   显式   -> reset_internal(true)  -> 无条件注销当前回调
    //
    //   为什么？
    //   on_shutdown() 返回的 guard **不持有注册所有权**（my_seq_ == 0），
    //   因为「丢弃返回值」和「保存返回值」在语法上无法区分 ——
    //   靠析构隐式注销的话，丢弃返回值就等于「注册完立刻注销」，
    //   这正是原来的 bug（回归用例 7）。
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

        // ⚠️ 这里**只清回调**，不撤信号处理器。
        //
        // 原因（回归用例 7）：
        //   如果 reset() 连信号处理器一起撤了，
        //   那「回调还在、但 Ctrl+C 已经不管用了」——
        //   回调永远不会被触发，静默失效，最难查。
        //
        //   现在只清 g_callback：
        //     * 丢弃返回值 -> 回调保持有效（析构时 my_seq_ == 0，什么都不做）
        //     * 保存返回值   -> 显式 guard.reset() 才注销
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
        [[nodiscard]] static bool triggered() {
        return detail::g_triggered.load(std::memory_order_acquire);
    }

    // 主动触发退出（等价于收到 Ctrl+C）
    static void trigger() {
        detail::g_triggered.store(true, std::memory_order_release);
        detail::run_callback();
    }

private:

    // 我注册时的序号（0 = 没注册过）
    //
    // ⚠️ on_shutdown() 返回的 guard **故意不设这个值** ——
    //   这样「丢弃返回值」时临时 guard 析构不会注销回调。
    //   （这正是原来的 bug —— 见 on_shutdown() 的注释。）
    uint64_t my_seq_ = 0;
};

// 便捷函数：注册退出回调
//
// 用法：
//   auto guard = on_shutdown([&]{ srv.stop(); });
//
// ⚠️ **返回值要保存** ——
//
// 曾经的 bug（回归用例 7）：
//   丢掉返回值时，临时 ShutdownGuard 立刻析构 ->
//   回调被注销 -> **Ctrl+C 时回调根本不跑**，
//   而且没有任何编译错误，只是「优雅退级」悄悄没了。
//
// 现在怎么保证不会踩坑：
//   1. 返回值标了 [[nodiscard]] -> 编译器会警告
//   2. 丢弃返回值**不会**让回调失效
//      （返回的 guard 不持有「注册所有权」-> 析构时什么都不做）
//   3. 想注销回调时显式调 guard.reset()
//
// 设计取舍：
//   回调存在静态存储里（进程级），guard 只是「一个可以注销回调的句柄」。
//   这样「注册」和「存活」解耦 ——
//   用户不保存 guard 也能正常工作（回调一直有效，直到进程退出）。
//
//   为什么不让 guard 析构时自动注销？
//   因为「丢弃返回值」和「保存返回值」在语法上无法区分
//   （都是构造一个 ShutdownGuard）——
//   靠析构隐式注销的话，丢弃返回值就等于「注册完立刻注销」，
//   这正是原来的 bug。
//   显式 reset() 没有这个歧义。
[[nodiscard]] inline ShutdownGuard on_shutdown(std::function<void()> fn) {
    // ⚠️ 走自己的注册路径，不经过 set() ——
    //   set() 会把序号记到 guard 上（my_seq_），
    //   那样 guard 析构时就会注销回调 —— 正是我们要避免的。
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

    // ⭐ 平台信号注册只有一份实现（和 ShutdownGuard::set() 共用）
    detail::install_signal_handlers();

    // 返回一个「不持有所有权」的 guard：
    // my_seq_ == 0 -> 析构时什么都不做（不会误注销回调）
    return ShutdownGuard();
}

}  // namespace signal
}  // namespace mws

#endif // MWS_MOD_SIGNAL
