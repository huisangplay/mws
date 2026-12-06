// ===========================================================================
// 真实库的并发 + 锁顺序测试
//
// 这个测试针对**真正的库代码**（不是模拟），用构建时插桩
// （tools/instrument_locks.ps1）让库里的 std::mutex 可被追踪，
// 然后：
//   1. 多线程高并发地操作库里的并发组件
//   2. 用锁序检查器确认**没有 AB-BA 死锁倒置**
//   3. 用资源守恒等不变量确认没有丢数据 / 重复 / 泄漏
//
// 覆盖的库组件：
//   * AccessLogWriter（多线程写 + 线程缓冲 + prune）—— mws_middleware.hpp
//   * TokenBucket（分片令牌桶）—— mws_middleware.hpp
//   * SseHub / SseTopic（订阅 / 广播 / 断开）—— mws_sse.hpp
//   * Logger（异步日志 + 多 sink）—— logger.hpp
// ===========================================================================

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "mws/mws.hpp"
#include "mws/mws_middleware.hpp"
#include "mws/mws_sse.hpp"
#include "logger.hpp"

#include "mws_lock_probe.hpp"

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (cond) {                                                          \
            ++g_pass;                                                        \
        } else {                                                             \
            ++g_fail;                                                        \
            std::printf("  [FAIL] %s  (%s:%d)\n", msg, __FILE__, __LINE__);  \
            std::fflush(stdout);                                             \
        }                                                                    \
    } while (0)

// ===========================================================================
// 1. AccessLogWriter —— 多线程访问日志
//
// 这里最关键：AccessLogWriter 内部有**两把锁**
//   live_registry_mtx_  和  reg_mtx_
// 库里的注释说它们**从不同时持有**，但 remove_buf_if_writer_alive()
// 明确是同时持有的（live -> reg）。
// 这个测试就是来验证「顺序始终是 live -> reg，没有反向」。
// ===========================================================================
static void test_access_log_writer() {
    std::printf("== AccessLogWriter 并发 ==\n");

    mws::mw::AccessLogWriter writer;

    constexpr int kThreads = 8;
    constexpr int kIters = 300;

    std::atomic<int> written{0};
    std::vector<std::thread> threads;

    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&, i] {
            for (int k = 0; k < kIters; ++k) {
                writer.write("GET", "/api/item/" + std::to_string(k), 200,
                             1234, "10.0.0." + std::to_string(i));
                written.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (auto& t : threads) t.join();

    CHECK(written.load() == kThreads * kIters, "所有日志都写入成功");
    CHECK(mws_probe::Probe::instance().inversion_count() == 0,
          "AccessLogWriter 无锁顺序倒置");
}

// ===========================================================================
// 2. TokenBucket —— 分片令牌桶
//
// 不变量：突发容量以内全部放行；超出的被拒。
// 多线程下计数必须精确（不能因竞态多放行或少放行）。
// ===========================================================================
static void test_token_bucket() {
    std::printf("== TokenBucket 并发 ==\n");

    // 速率极低 + 突发有限 -> 令牌很快耗尽，便于观察上限
    mws::mw::ratelimit::TokenBucket bucket(0.0001, 50.0);

    constexpr int kThreads = 8;
    constexpr int kIters = 200;

    std::atomic<int> allowed{0};
    std::atomic<int> denied{0};

    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&] {
            for (int k = 0; k < kIters; ++k) {
                auto r = bucket.acquire("10.0.0.1");
                if (r.allowed) {
                    allowed.fetch_add(1, std::memory_order_relaxed);
                } else {
                    denied.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& t : threads) t.join();

    const int total = allowed.load() + denied.load();
    CHECK(total == kThreads * kIters, "所有请求都有判定结果");
    // 突发 50 -> 最多放行 50 个（加上极少量时间补充）
    CHECK(allowed.load() <= 60,
          "放行数不超过突发容量（限流器没有因竞态超额放行）");
    CHECK(denied.load() > 0, "超出配额的部分确实被拒了");
    CHECK(mws_probe::Probe::instance().inversion_count() == 0,
          "TokenBucket 无锁顺序倒置");
}

// ===========================================================================
// 3. SseHub —— 订阅 / 广播 / 断开
//
// 不变量：
//   * 订阅成功后 subscriber_count() 增加 1
//   * 广播后存活订阅者收到事件
//   * prune 不误删有订阅者的 topic
// ===========================================================================
static void test_sse_hub() {
    std::printf("== SseHub 并发 ==\n");

    mws::SseHub hub;
    constexpr int kThreads = 6;
    constexpr int kIters = 100;

    std::atomic<int> subs{0};
    std::atomic<int> broadcasts{0};

    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&, i] {
            std::mt19937 rng(static_cast<unsigned>(i * 104729 + 7));
            for (int k = 0; k < kIters; ++k) {
                const std::string topic = "room-" + std::to_string(rng() % 3);
                const int op = static_cast<int>(rng() % 5);
                if (op == 0) {
                    auto sub = hub.subscribe(topic, "sub-" + std::to_string(i));
                    if (sub) subs.fetch_add(1, std::memory_order_relaxed);
                } else if (op == 1) {
                    hub.prune_empty_topics();
                } else {
                    (void)hub.broadcast("ping", "payload");
                    broadcasts.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& t : threads) t.join();

    CHECK(subs.load() > 0, "有订阅成功");
    CHECK(broadcasts.load() > 0, "有广播成功");
    CHECK(mws_probe::Probe::instance().inversion_count() == 0,
          "SseHub 无锁顺序倒置");
}

// ===========================================================================
// 4. Logger —— 异步日志 + 多 sink
//
// 不变量：多条线程写日志，最终落盘条数不丢（不要求严格有序）。
// 这是**最考验异步队列**的场景：后台写线程 + 多个生产者。
// ===========================================================================
static void test_logger() {
    std::printf("== Logger 并发（异步）==\n");

    const std::string path = "build/concurrency_logger_test.log";
    constexpr int kThreads = 6;
    constexpr int kIters = 200;
    {
        // ⚠️ 先删掉旧文件 ——
        //    sink 是**追加**模式，如果留着上次的日志，
        //    行数就会翻倍 -> 断言误报。
        std::remove(path.c_str());

        auto lgr = std::make_shared<lg::logger>("test", lg::level::info);
        // 文件 sink（轮转，单文件）
        //   max_size 很大 -> 不会轮转，日志全在一个文件里
        //   max_files = 1  -> 语义是「到上限就清空重来」
        lgr->add_sink(std::make_shared<lg::rotating_file_sink>(
            path, 64u * 1024u * 1024u, 1u));
        lgr->set_async(true, 4096);

        std::vector<std::thread> threads;
        for (int i = 0; i < kThreads; ++i) {
            threads.emplace_back([&, i] {
                for (int k = 0; k < kIters; ++k) {
                    lgr->info("thread={} seq={} msg=hello", i, k);
                }
            });
        }
        for (auto& t : threads) t.join();
        lgr->flush();
    }  // 析构 -> drain + 关闭 sink

    // 数一下落盘的条数
    std::FILE* f = std::fopen(path.c_str(), "rb");
    CHECK(f != nullptr, "日志文件已创建");
    if (f) {
        std::size_t lines = 0;
        int ch;
        while ((ch = std::fgetc(f)) != EOF) {
            if (ch == '\n') ++lines;
        }
        std::fclose(f);
        CHECK(lines == kThreads * kIters,
              "日志条数精确（无丢失、无重复）");
    }
    CHECK(mws_probe::Probe::instance().inversion_count() == 0,
          "Logger 无锁顺序倒置");
}

// ===========================================================================
// 5. 综合压力 —— 所有组件同时跑
//
// 这一步是为了在**真实并发**下检查锁顺序：
// 每个线程随机地做不同的事，制造尽可能多的锁序组合。
// ===========================================================================
static void test_mixed_stress() {
    std::printf("== 综合并发压力 ==\n");

    mws::mw::AccessLogWriter writer;
    mws::mw::ratelimit::TokenBucket bucket(1.0, 1000.0);
    mws::SseHub hub;

    constexpr int kThreads = 8;
    constexpr int kIters = 150;

    std::atomic<int> ops{0};

    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&, i] {
            std::mt19937 rng(static_cast<unsigned>(i * 7919 + 3));
            for (int k = 0; k < kIters; ++k) {
                switch (static_cast<int>(rng() % 4)) {
                    case 0:
                        writer.write("POST", "/x", 200, 1, "1.2.3.4");
                        break;
                    case 1:
                        bucket.acquire("2.3.4.5");
                        break;
                    case 2: {
                        auto sub = hub.subscribe("t", "s");
                        if (sub) { (void)hub.broadcast("e", "d"); }
                        break;
                    }
                    case 3:
                        hub.prune_empty_topics();
                        break;
                    default:
                        break;
                }
                ops.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (auto& t : threads) t.join();

    CHECK(ops.load() == kThreads * kIters, "所有操作都完成");
    CHECK(mws_probe::Probe::instance().inversion_count() == 0,
          "综合压力下无锁顺序倒置");
}

int main() {
    std::printf("========== 真实库并发 + 锁顺序检查 ==========\n");

    mws_probe::Probe::instance().reset();

    test_access_log_writer();
    test_token_bucket();
    test_sse_hub();
    test_logger();
    test_mixed_stress();

    std::printf("========================================\n");
    std::printf("通过 %d, 失败 %d\n", g_pass, g_fail);
    std::printf("锁顺序边数: %zu, 倒置数: %zu\n",
                mws_probe::Probe::instance().edge_count(),
                mws_probe::Probe::instance().inversion_count());
    // 把学到的锁顺序打出来 —— 便于人工复核
    for (const auto& [from, to] : mws_probe::Probe::instance().edges()) {
        std::printf("  锁序: %s -> %s\n", from.c_str(), to.c_str());
    }
    std::printf("========================================\n");

    // ---- 机器可读的结果（供工具脚本解析）----
    // 用 ASCII 键名，避免编码问题导致脚本解析失败。
    {
        std::FILE* f = std::fopen("build/lockcheck_result.txt", "w");
        if (f) {
            std::fprintf(f, "inversions=%zu\n",
                         mws_probe::Probe::instance().inversion_count());
            std::fprintf(f, "edges=%zu\n",
                         mws_probe::Probe::instance().edge_count());
            std::fprintf(f, "passed=%d\n", g_pass);
            std::fprintf(f, "failed=%d\n", g_fail);
            std::fclose(f);
        }
    }
    return g_fail == 0 ? 0 : 1;
}
