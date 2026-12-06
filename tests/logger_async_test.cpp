// ===========================================================================
// logger.hpp 异步写入器（async_writer）测试
//
// ⚠️ 背景：
//    tests/logging_test.cpp 是个**交互式演示**（会一直阻塞在 srv.run()），
//    不能当自动化测试跑 —— 它也不在 ctest 列表里。
//    这个文件才是 async_writer 的真正自动化测试。
//
// 覆盖点：
//    * 基本入队 / drain
//    * jthread 析构自动 join（不显式 stop 也不 terminate）
//    * 三种 overflow_policy（block / drop / drop_oldest）
//    * 并发 push 不丢消息
// ===========================================================================
#include "logger.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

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

namespace {

// 一个简单的 sink：把消息累加到 vector 里
struct collector {
    std::vector<std::string> lines;
    std::mutex mtx;

    void operator()(const lg::detail::log_msg& m) {
        std::lock_guard<std::mutex> lk(mtx);
        lines.push_back(m.text);
    }

    size_t count() {
        std::lock_guard<std::mutex> lk(mtx);
        return lines.size();
    }
};

}  // namespace

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);

    // ------------------------------------------------------------------
    // 1. 基本入队 + drain
    // ------------------------------------------------------------------
    std::printf("== 基本入队 / drain ==\n");
    {
        lg::detail::async_writer w(64);
        collector sink;
        w.set_handler([&sink](const lg::detail::log_msg& m) { sink(m); });

        for (int i = 0; i < 10; ++i) {
            lg::detail::log_msg m;
            m.text = "msg-" + std::to_string(i);
            auto r = w.push(m);
            check(r == lg::detail::async_writer::push_result::queued,
                  "push: 返回 queued");
        }

        w.drain();
        check(sink.count() == 10, "drain: 10 条全部落盘",
              std::to_string(sink.count()));
    }

    // ------------------------------------------------------------------
    // 2. jthread：析构自动 join（不显式调 stop 也不 terminate）
    // ------------------------------------------------------------------
    std::printf("== jthread 析构自动 join ==\n");
    {
        collector sink;
        {
            lg::detail::async_writer w(64);
            w.set_handler([&sink](const lg::detail::log_msg& m) { sink(m); });
            lg::detail::log_msg m;
            m.text = "bye";
            w.push(m);
        }
        // 析构 -> jthread 自动 join -> 消息应该已经写出去了
        check(sink.count() >= 1, "jthread: 析构后消息已写出",
              std::to_string(sink.count()));
    }

    // ------------------------------------------------------------------
    // 3. drain 之后 pending 归零
    // ------------------------------------------------------------------
    std::printf("== drain 后状态 ==\n");
    {
        lg::detail::async_writer w(64);
        collector sink;
        w.set_handler([&sink](const lg::detail::log_msg& m) { sink(m); });

        lg::detail::log_msg m;
        m.text = "y";
        w.push(m);
        w.drain();
        check(w.pending() == 0, "drain: pending 归零",
              std::to_string(w.pending()));
        check(sink.count() == 1, "drain: 消息已写出",
              std::to_string(sink.count()));
    }

    // ------------------------------------------------------------------
    // 4. overflow_policy = drop：队列满了就丢，并计数
    // ------------------------------------------------------------------
    std::printf("== overflow_policy::drop ==\n");
    {
        // capacity 很小，sink 故意阻塞，让队列塞满
        lg::detail::async_writer w(2, lg::detail::overflow_policy::drop);

        std::atomic<bool> release{false};
        w.set_handler([&release](const lg::detail::log_msg&) {
            while (!release.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });

        int queued = 0, dropped = 0;
        for (int i = 0; i < 20; ++i) {
            lg::detail::log_msg m;
            m.text = "m" + std::to_string(i);
            auto r = w.push(m);
            if (r == lg::detail::async_writer::push_result::queued) ++queued;
            else if (r == lg::detail::async_writer::push_result::dropped) ++dropped;
        }

        check(dropped > 0, "drop: 有消息被丢弃", std::to_string(dropped));
        check(queued > 0, "drop: 也有消息进了队列", std::to_string(queued));
        check(w.dropped() == static_cast<size_t>(dropped),
              "drop: dropped() 计数一致",
              std::to_string(w.dropped()));

        release.store(true);
        w.drain();
    }

    // ------------------------------------------------------------------
    // 5. overflow_policy = block：生产者会等空位
    // ------------------------------------------------------------------
    std::printf("== overflow_policy::block ==\n");
    {
        lg::detail::async_writer w(4, lg::detail::overflow_policy::block);

        std::atomic<int> written{0};
        std::atomic<bool> release{false};
        w.set_handler([&](const lg::detail::log_msg&) {
            while (!release.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            written.fetch_add(1);
        });

        // 生产者线程：连续 push 很多条（超过 capacity）
        std::atomic<bool> producer_done{false};
        std::thread producer([&] {
            for (int i = 0; i < 50; ++i) {
                lg::detail::log_msg m;
                m.text = "b" + std::to_string(i);
                w.push(m);
            }
            producer_done.store(true);
        });

        // 给消费者一点时间把队列填满
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        check(!producer_done.load(),
              "block: 生产者被阻塞（队列满时等待空位）");

        release.store(true);
        producer.join();
        check(producer_done.load(), "block: 消费者腾位后生产者完成");
        check(written.load() == 50, "block: 50 条全部写出",
              std::to_string(written.load()));
    }

    // ------------------------------------------------------------------
    // 6. drop_oldest：满了丢最旧的
    // ------------------------------------------------------------------
    std::printf("== overflow_policy::drop_oldest ==\n");
    {
        lg::detail::async_writer w(4, lg::detail::overflow_policy::drop_oldest);

        std::atomic<bool> release{false};
        w.set_handler([&release](const lg::detail::log_msg&) {
            while (!release.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });

        for (int i = 0; i < 20; ++i) {
            lg::detail::log_msg m;
            m.text = "d" + std::to_string(i);
            w.push(m);
        }
        check(w.dropped() > 0, "drop_oldest: 有消息被丢弃",
              std::to_string(w.dropped()));

        release.store(true);
        w.drain();
    }

    // ------------------------------------------------------------------
    // 7. 并发 push 不丢消息
    // ------------------------------------------------------------------
    std::printf("== 并发 push ==\n");
    {
        lg::detail::async_writer w(4096);
        collector sink;
        w.set_handler([&sink](const lg::detail::log_msg& m) { sink(m); });

        constexpr int kThreads = 4;
        constexpr int kPerThread = 250;
        std::vector<std::thread> ts;
        for (int i = 0; i < kThreads; ++i) {
            ts.emplace_back([&w] {
                for (int j = 0; j < kPerThread; ++j) {
                    lg::detail::log_msg m;
                    m.text = "c" + std::to_string(j);
                    w.push(m);
                }
            });
        }
        for (auto& t : ts) t.join();
        w.drain();

        check(sink.count() == kThreads * kPerThread,
              "concurrent: 所有消息都写出",
              std::to_string(sink.count()));
    }

    std::printf("\n结果: %d 通过, %d 失败\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
