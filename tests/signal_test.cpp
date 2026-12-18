// ===========================================================================
// 退出信号（ShutdownGuard）测试
//
// 覆盖回归用例：
//   1. 同一代回调只跑一次
//   2. set() 之后新注册的回调能再跑一次
//   3. 并发触发不会并发执行回调
//   4. set() 与 trigger() 并发时不会并发执行回调
//      （原来 g_callback_ran 的布尔标记会被 set() 清掉，
//        导致同一个 shutdown 回调并发跑两次 —— 双重 stop / 双重关文件）
//   5. triggered() 标志
//   6. reset() 之后回调被清空
// ===========================================================================
#include <atomic>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "mws_signal.hpp"

using namespace mws;

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, msg)                                                   \
    do {                                                                   \
        if (cond) {                                                        \
            ++g_pass;                                                      \
        } else {                                                           \
            ++g_fail;                                                      \
            std::printf("  [FAIL] %s  (%s:%d)\n", std::string(msg).c_str(), __FILE__, __LINE__); \
            std::fflush(stdout);                                           \
        }                                                                  \
    } while (0)

#define SECTION(name)                    \
    do {                                 \
        std::printf("== %s ==\n", name); \
        std::fflush(stdout);             \
    } while (0)

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);

    // =====================================================================
    SECTION("1. 同一代回调只跑一次");
    {
        std::atomic<int> runs{0};
        signal::ShutdownGuard guard;
        guard.set([&] { ++runs; });

        for (int i = 0; i < 5; ++i)         signal::ShutdownGuard::trigger();

        // 回归：同一代连续触发必须只跑一次。旧实现里 set() 会清布尔 g_ran，
        // 连续两次 set()/trigger() 会让同一代回调重复执行。
        int before = runs.load();
        guard.set([&] { ++runs; });
        signal::ShutdownGuard::trigger();
        CHECK(runs.load() == before + 1, "连续触发只跑一次");
    }

    // =====================================================================
    SECTION("2. set() 之后新回调能再跑");
    {
        std::atomic<int> runs_a{0}, runs_b{0};
        signal::ShutdownGuard guard;
        guard.set([&] { ++runs_a; });
        signal::ShutdownGuard::trigger();

        guard.set([&] { ++runs_b; });
        signal::ShutdownGuard::trigger();

        CHECK(runs_a.load() == 1, "第一代回调跑了一次");
        CHECK(runs_b.load() == 1, "set() 之后的新回调也能跑");
    }

    // =====================================================================
    SECTION("3. 并发触发不会并发执行");
    {
        std::atomic<int> concurrent{0}, maxc{0}, runs{0};
        signal::ShutdownGuard guard;
        guard.set([&] {
            int c = ++concurrent;
            ++runs;
            int prev = maxc.load();
            while (c > prev && !maxc.compare_exchange_weak(prev, c)) {}
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            --concurrent;
        });

        std::vector<std::thread> ts;
        for (int i = 0; i < 8; ++i) {
            ts.emplace_back([&] { signal::ShutdownGuard::trigger(); });
        }
        for (auto& t : ts) t.join();

        CHECK(runs.load() == 1, "并发触发下只跑一次");
        CHECK(maxc.load() == 1, "并发触发下不会并发执行");
    }

    // =====================================================================
    SECTION("4. set() 与 trigger() 并发（原来的竞态）");
    {
        std::atomic<int> concurrent{0}, maxc{0}, runs{0};
        signal::ShutdownGuard guard;
        auto slow = [&] {
            int c = ++concurrent;
            ++runs;
            int prev = maxc.load();
            while (c > prev && !maxc.compare_exchange_weak(prev, c)) {}
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            --concurrent;
        };
        guard.set(slow);

        std::vector<std::thread> ts;
        // A: 开始跑慢回调
        ts.emplace_back([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            signal::ShutdownGuard::trigger();
        });
        // B: 回调正在跑的时候重新 set()（原来这里会清掉「只跑一次」标记）
        ts.emplace_back([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(80));
            guard.set(slow);
        });
        // C: 再触发一次
        ts.emplace_back([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(160));
            signal::ShutdownGuard::trigger();
        });
        for (auto& t : ts) t.join();

        // 关键：绝不能并发执行（对 srv.stop() 就是双重停服）
        CHECK(maxc.load() == 1, "set()+trigger() 并发时不会并发执行回调");
    }

    // =====================================================================
    SECTION("5. triggered() 标志");
    {
        signal::ShutdownGuard guard;
        guard.set([] {});
        signal::ShutdownGuard::trigger();
        CHECK(signal::ShutdownGuard::triggered(),
              "trigger() 之后 triggered() 为真");
    }

    // =====================================================================
    SECTION("6. reset() 清空回调");
    {
        std::atomic<int> runs{0};
        signal::ShutdownGuard guard;
        guard.set([&] { ++runs; });
        guard.reset();
        signal::ShutdownGuard::trigger();
        CHECK(runs.load() == 0, "reset() 之后回调不再执行");
    }

    // =====================================================================
    SECTION("7. on_shutdown() 的返回值被丢弃时，回调仍然有效");
    //
    // ⚠️ 回归用例 —— 这里曾经有一个**静默失效**的 bug：
    //
    //   on_shutdown(fn) 内部是：
    //       return ShutdownGuard(std::move(fn));
    //
    //   如果调用方**丢弃返回值**（很常见）：
    //       on_shutdown([&]{ srv.stop(); });
    //
    //   临时 ShutdownGuard 在语句结束时就析构了 ->
    //   析构函数调 reset() -> 取消注册信号处理器 ->
    //   **Ctrl+C 的时候回调根本不会跑**。
    //
    //   而且编译器只会给个 unused-result 警告（如果加了 nodiscard），
    //   不加的话连警告都没有 —— 静默失效，最难查的那种。
    //
    // 现在的语义：
    //   * 丢弃返回值 -> 回调**依然有效**（析构不会注销）
    //   * 保存返回值 -> 需要显式 guard.reset() 才注销
    {
        std::atomic<int> runs{0};

        // 故意丢弃返回值 —— 模拟「用户忘了保存」
        (void)signal::on_shutdown([&] { ++runs; });
        signal::ShutdownGuard::trigger();
        CHECK(runs.load() == 1,
              "丢弃 on_shutdown() 返回值时，回调依然会执行（不能被临时对象注销）");

        // 显式保存返回值 —— 正常用法
        std::atomic<int> runs2{0};
        auto guard = signal::on_shutdown([&] { ++runs2; });
        signal::ShutdownGuard::trigger();
        CHECK(runs2.load() == 1, "保存返回值时，回调正常执行");

        // 显式 reset() 后回调应该被注销
        guard.reset();
        signal::ShutdownGuard::trigger();
        CHECK(runs2.load() == 1, "显式 reset() 之后回调不再执行");
    }

    std::printf("\n通过 %d, 失败 %d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
