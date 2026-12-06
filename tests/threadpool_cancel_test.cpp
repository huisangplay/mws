// ===========================================================================
// ThreadPool 的 C++20 jthread / stop_token 改造测试
//
// ⚠️ 回归背景：
//    改造前 ThreadPool 用 std::thread + 手工 bool stopping：
//        std::vector<std::thread> workers_;
//        bool stopping = false;
//        ...
//        for (auto& t : workers_) if (t.joinable()) t.join();
//
//    两个问题：
//      1. std::thread 析构时如果还 joinable() -> **std::terminate()**
//         整个进程直接挂掉。异常路径上漏掉 join() 就会踩到。
//      2. **不能协作式取消** —— shutdown() 之后，正在执行的任务
//         没有任何办法知道「该收尾了」，只能跑完整个任务。
//
//    改造后：
//      * std::jthread    -> 析构自动 join，terminate 风险消除
//      * std::stop_source -> 协作式取消
//      * condition_variable_any::wait(lock, token, pred)
//                      -> 被 request_stop() 打断时**立刻醒**，零延迟
// ===========================================================================
#include "mws/mws.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

using namespace mws;

static int g_pass = 0, g_fail = 0;

static void check(bool cond, const char* name, std::string_view extra = "") {
    if (cond) {
        ++g_pass;
        std::printf("  [PASS] %s\n", name);
    } else {
        ++g_fail;
        std::printf("  [FAIL] %s  %.*s\n", name, static_cast<int>(extra.size()), extra.data());
    }
    std::fflush(stdout);
}

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);

    // ------------------------------------------------------------------
    // 1. 基本功能没坏
    // ------------------------------------------------------------------
    std::printf("== 基本功能 ==\n");
    {
        ThreadPool pool(4);
        check(pool.thread_count() == 4, "pool: 线程数正确",
              std::to_string(pool.thread_count()));

        auto f = pool.submit([] { return 42; });
        check(f.get() == 42, "pool: submit 返回正确结果");

        auto f2 = pool.submit([](int a, int b) { return a + b; }, 3, 4);
        check(f2.get() == 7, "pool: submit 带参数");

        // 多个任务并发跑
        std::atomic<int> counter{0};
        for (int i = 0; i < 50; ++i) {
            pool.submit([&counter] { counter.fetch_add(1); });
        }
        // 等待全部完成
        for (int i = 0; i < 50; ++i) {
            pool.submit([] {}).get();
        }
        check(counter.load() == 50, "pool: 50 个任务全部执行",
              std::to_string(counter.load()));
    }

    // ------------------------------------------------------------------
    // 2. jthread：析构自动 join（不调用 shutdown 也不会 terminate）
    // ------------------------------------------------------------------
    std::printf("== jthread 析构自动 join ==\n");
    {
        // 在一个作用域里创建池，**故意不调用 shutdown()**，
        // 靠析构收尾。改造前如果这里走了 std::thread 的路径，
        // 就会 std::terminate()。
        std::atomic<bool> ran{false};
        {
            ThreadPool pool(2);
            pool.submit([&ran] { ran.store(true); }).get();
        }
        check(ran.load(), "jthread: 析构自动 join（进程没崩）");
    }

    // ------------------------------------------------------------------
    // 3. 协作式取消：stop_token
    // ------------------------------------------------------------------
    std::printf("== 协作式取消（stop_token）==\n");
    {
        ThreadPool pool(2);

        check(!pool.stop_requested(), "pool: 初始未请求停止");

        std::atomic<bool> started{false};
        std::atomic<bool> saw_stop{false};

        // 一个「长任务」：一直转，直到被告知停止
        pool.submit([tok = pool.stop_token(), &started, &saw_stop] {
            started.store(true);
            while (!tok.stop_requested()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            saw_stop.store(true);
        });

        // 等任务真的开始跑
        while (!started.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        check(started.load(), "cancel: 长任务已启动");

        // shutdown -> request_stop()
        pool.shutdown();

        check(pool.stop_requested(), "cancel: shutdown 后 stop_requested 为真");
        check(saw_stop.load(),
              "cancel: 正在跑的任务感知到了 stop_requested 并自行收尾");
    }

    // ------------------------------------------------------------------
    // 4. shutdown 之后不能提交任务
    // ------------------------------------------------------------------
    std::printf("== shutdown 后的行为 ==\n");
    {
        ThreadPool pool(2);
        pool.shutdown();

        bool threw = false;
        try {
            pool.submit([] { return 1; });
        } catch (const std::exception&) {
            threw = true;
        }
        check(threw, "pool: shutdown 后 submit 抛异常");

        // push（fire-and-forget）不应该崩
        bool alive = true;
        pool.push([] {});
        (void)alive;
        check(true, "pool: shutdown 后 push 不崩溃");
    }

    // ------------------------------------------------------------------
    // 5. shutdown 能立刻唤醒空闲 worker（不用等新任务）
    // ------------------------------------------------------------------
    std::printf("== shutdown 的即时性 ==\n");
    {
        ThreadPool pool(4);

        // 让 worker 全部进入等待
        std::this_thread::sleep_for(std::chrono::milliseconds(50));

        auto t0 = std::chrono::steady_clock::now();
        pool.shutdown();
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0);

        // 改造前：worker 卡在 condition_variable::wait 上，
        // 必须靠 notify_all 才能醒 —— 这里是 notify_all 生效的。
        // 改造后：request_stop() 直接打断 wait，更快。
        check(elapsed.count() < 500, "pool: shutdown 快速返回（<500ms）",
              std::to_string(elapsed.count()) + "ms");
    }

    // ------------------------------------------------------------------
    // 6. 移动语义：stop_source 跟着一起走
    // ------------------------------------------------------------------
    std::printf("== 移动语义 ==\n");
    {
        ThreadPool a(2);
        std::atomic<bool> saw_stop{false};
        std::atomic<bool> started{false};

        a.submit([tok = a.stop_token(), &started, &saw_stop] {
            started.store(true);
            while (!tok.stop_requested()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            saw_stop.store(true);
        });
        while (!started.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        // 移动构造
        ThreadPool b(std::move(a));
        check(b.thread_count() == 2, "move: 线程数跟着走",
              std::to_string(b.thread_count()));
        check(b.stop_requested() == false, "move: stop 状态跟着走");

        // 移动后 shutdown，b 的任务应该感知到停止
        b.shutdown();
        check(b.stop_requested(), "move: shutdown 后 stop_requested 为真");
        check(saw_stop.load(), "move: 移动后任务仍能感知停止");
    }

    std::printf("\n结果: %d 通过, %d 失败\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
