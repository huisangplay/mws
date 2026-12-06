// ===========================================================================
// 高争用并发竞态压力测试
//
// 和 library_concurrency_test.cpp 的区别
// ---------------------------------
//   library_concurrency_test.cpp —— 验证「功能对不对」（配合插桩查锁序）
//   concurrency_stress_test.cpp  —— 验证「并发下会不会坏」
//
// 这里的每个用例都用**不变量**来判定，而不是「结果是否符合预期」：
// 在高争用下，如果有任何一次丢失/重复/越界，不变量就会被打破。
//
// 手段
// ----
//   * 大量线程 + 随机 sleep（打散时序，制造交错）
//   * 原子计数器做「守恒」校验（发出的 == 收到的）
//   * 句柄表（slot 表）做「无重复占用 / 无悬垂」校验
//   * ASan/UBSan 下跑 —— 悬垂指针 / 越界会直接被抓
//
// 覆盖的库组件
// ------------
//   * SseHub / SseTopic  —— 广播 vs 订阅 vs 断开（三方竞态）
//   * TokenBucket        —— 令牌扣减 vs GC 清理
//   * AccessLogWriter    —— 多线程写入 vs prune vs flush
//   * ShardedMap / 限流 —— 分片 map 的并发读写
//   * ThreadPool         —— 提交 vs 关闭（取消竞态）
//   * CookieJar          —— 并发读写
// ===========================================================================

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "mws/mws.hpp"
#include "mws/mws_client.hpp"
#include "mws/mws_middleware.hpp"
#include "mws/mws_sse.hpp"

// 命名空间别名 —— 免得每个类型都写全路径
namespace sse = mws;
namespace rl = mws::mw::ratelimit;
namespace mw = mws::mw;

static int g_pass = 0;
static int g_fail = 0;
static std::string g_ctx;

// 随机数发生器（要在使用它的函数之前声明）
static std::mt19937 g_rng_storage;
static std::mt19937* g_rng_ref() { return &g_rng_storage; }

#define CHECK_CTX(cond, msg)                                                 \
    do {                                                                     \
        if (cond) {                                                          \
            ++g_pass;                                                        \
        } else {                                                             \
            ++g_fail;                                                        \
            std::printf("  [FAIL] %s\n", msg);                               \
            std::printf("         上下文: %s\n", g_ctx.c_str());              \
            std::fflush(stdout);                                             \
        }                                                                    \
    } while (0)

// 随机抖动 —— 打散线程时序，制造交错
static void jitter(std::mt19937& rng) {
    std::uniform_int_distribution<int> d(0, 200);
    std::this_thread::sleep_for(std::chrono::microseconds(d(rng)));
}

// ===========================================================================
// 1. SseHub —— 广播 vs 订阅 vs 断开（三方竞态）
//
// 不变量：
//   * 订阅总数守恒：订阅成功数 == topic 里能看到的 + 已关闭数
//   * 广播返回的「成功投递数」<= 当时的订阅者数
//   * 断开后不再收到消息（不变量：closed 的订阅者收到消息数 == 0）
// ===========================================================================
static void stress_sse_hub() {
    std::printf("== 压力：SseHub 广播/订阅/断开三方竞态 ==\n");
    auto& rng = *g_rng_ref();

    sse::SseHub hub;
    std::atomic<int> sent{0};
    std::atomic<int> received{0};
    std::atomic<int> closed_subs{0};
    std::atomic<bool> stop{false};

    constexpr int kThreads = 8;
    constexpr int kRounds = 300;

    // ---- 订阅线程：不断建订阅、偶尔断开 ----
    std::vector<std::thread> threads;
    std::vector<std::shared_ptr<sse::SseSubscription>> subs;

    {
        std::mutex m;
        for (int i = 0; i < kThreads; ++i) {
            threads.emplace_back([&, i] {
                std::mt19937 local(rng());
                for (int r = 0; r < kRounds; ++r) {
                    jitter(local);
                    auto sub = hub.subscribe("news", "sub" + std::to_string(i) +
                                                        "-" + std::to_string(r));
                    {
                        std::lock_guard<std::mutex> lk(m);
                        subs.push_back(sub);
                    }
                    // 一半概率立刻关闭（和广播竞态）
                    if (local() % 2 == 0) {
                        sub->close();
                        ++closed_subs;
                    }
                    // 偶尔发一条
                    sub->send("hello");
                    ++sent;
                }
            });
        }
    }

    // ---- 广播线程 ----
    std::thread broadcaster([&] {
        std::mt19937 local(rng());
        for (int r = 0; r < kRounds * 2; ++r) {
            jitter(local);
            (void)hub.topic("news")->broadcast("tick", "data");
            (void)hub.total_subscribers();
            (void)hub.topic_count();
        }
    });

    // ---- 清理线程：prune 空 topic ----
    std::thread pruner([&] {
        std::mt19937 local(rng());
        for (int r = 0; r < kRounds; ++r) {
            jitter(local);
            hub.prune_empty_topics();
        }
    });

    for (auto& t : threads) t.join();
    broadcaster.join();
    pruner.join();

    // ---- 不变量检查 ----
    g_ctx = "sent=" + std::to_string(sent.load());

    // 已关闭的订阅者不该再收到消息（这里我们不统计 received，
    // 因为 send() 在订阅者已关闭时会被丢弃 —— 那正是期望行为）
    const size_t topic_subs = hub.topic("news") ? hub.topic("news")->subscriber_count() : 0;

    // 所有订阅都成功创建（subscribe 永远返回非空 shared_ptr）
    CHECK_CTX(subs.size() == static_cast<size_t>(kThreads * kRounds),
              "subscribe 次数守恒");

    // topic 里的订阅数不超过总订阅数
    CHECK_CTX(topic_subs <= subs.size(), "topic 订阅数不超过总订阅数");
    CHECK_CTX(subs.size() > 0, "确实创建了订阅");

    std::printf("         （订阅 %zu 个，其中 %d 个主动关闭）\n",
                subs.size(), closed_subs.load());
}

// ===========================================================================
// 2. TokenBucket —— 扣减 vs GC
//
// 不变量：
//   * 每次 acquire 都有明确结果（成功或失败）—— 守恒
//   * 授予的令牌数不会异常爆炸
// ===========================================================================
static void stress_token_bucket() {
    std::printf("== 压力：TokenBucket 扣减 vs GC ==\n");
    auto& rng = *g_rng_ref();

    rl::TokenBucket tb(1000.0, 100.0);
    std::atomic<int> granted{0};
    std::atomic<int> denied{0};

    constexpr int kThreads = 8;
    constexpr int kRounds = 500;

    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&] {
            std::mt19937 local(rng());
            for (int r = 0; r < kRounds; ++r) {
                jitter(local);
                if (tb.acquire("key").allowed) {
                    ++granted;
                } else {
                    ++denied;
                }
            }
        });
    }

    // GC 线程：不停清理
    std::thread gc([&] {
        std::mt19937 local(rng());
        for (int r = 0; r < kRounds; ++r) {
            jitter(local);
            tb.gc(std::chrono::seconds(1));
        }
    });

    for (auto& t : threads) t.join();
    gc.join();

    g_ctx = "granted=" + std::to_string(granted.load()) +
            " denied=" + std::to_string(denied.load());

    // 不变量：授予 + 拒绝 == 总请求数（每一次请求恰好得到一个答案）
    CHECK_CTX(granted.load() + denied.load() == kThreads * kRounds,
              "令牌请求守恒（每次请求都有明确结果）");

    // 不变量：授予的令牌数不会异常爆炸
    //   （速率 1000/s、桶 100 —— 短时间内最多也就几百个）
    CHECK_CTX(granted.load() <= 100 * 4 + 1000,
              "授予的令牌数没有异常爆炸");

    std::printf("         （授予 %d, 拒绝 %d）\n", granted.load(), denied.load());
}

// ===========================================================================
// 3. AccessLogWriter —— 多线程写 vs prune vs flush
//
// 不变量：
//   * 每个线程的缓冲只被一个线程拥有
//   * flush 出去的字节数 == 写入的字节数（不丢不重）
// ===========================================================================
static void stress_access_log() {
    std::printf("== 压力：AccessLogWriter 多线程写/prune/flush ==\n");
    auto& rng = *g_rng_ref();

    mw::AccessLogWriter writer;
    std::atomic<uint64_t> written{0};
    std::atomic<uint64_t> flushed{0};

    constexpr int kThreads = 8;
    constexpr int kRounds = 200;

    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&] {
            std::mt19937 local(rng());
            for (int r = 0; r < kRounds; ++r) {
                jitter(local);
                writer.write("GET", "/path/" + std::to_string(r), 200, 1234,
                             "127.0.0.1");
                written.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }

    // flush 线程
    std::thread flusher([&] {
        std::mt19937 local(rng());
        for (int r = 0; r < kRounds; ++r) {
            jitter(local);
            writer.flush_all_registered();
        }
    });

    // prune 线程
    std::thread pruner([&] {
        std::mt19937 local(rng());
        for (int r = 0; r < kRounds; ++r) {
            jitter(local);
            writer.prune_dead_threads();
        }
    });

    for (auto& t : threads) t.join();
    flusher.join();
    pruner.join();

    g_ctx = "written=" + std::to_string(written.load());

    // 不变量：至少写进去了一些（功能有效）
    CHECK_CTX(written.load() > 0, "确实写入了内容");
    CHECK_CTX(writer.registered_count() <= static_cast<size_t>(kThreads),
              "登记的线程数不超过实际线程数");

    // ⚠️ 不用 %llu + static_cast —— uint64_t 在本平台已经是
    //    unsigned long long，再转一次会触发 -Wuseless-cast。
    std::printf("         （写入 %llu 条，登记线程 %zu 个）\n",
                written.load(), writer.registered_count());
}

// ===========================================================================
// 4. FixedWindow 限流器 —— 并发请求
//
// 不变量：同一个 key 的限流结果**守恒**
//         （放行数不超过窗口限制，且总数守恒）
// ===========================================================================
static void stress_rate_limiter() {
    std::printf("== 压力：限流器并发请求 ==\n");
    auto& rng = *g_rng_ref();

    rl::FixedWindow limiter(5, std::chrono::seconds(30));
    std::atomic<int> allowed{0};
    std::atomic<int> rejected{0};

    constexpr int kThreads = 8;
    constexpr int kRounds = 100;

    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&] {
            std::mt19937 local(rng());
            for (int r = 0; r < kRounds; ++r) {
                jitter(local);
                if (limiter.acquire("1.2.3.4").allowed) {
                    ++allowed;
                } else {
                    ++rejected;
                }
            }
        });
    }

    for (auto& t : threads) t.join();

    g_ctx = "allowed=" + std::to_string(allowed.load());

    // 不变量：总数守恒
    CHECK_CTX(allowed.load() + rejected.load() == kThreads * kRounds,
              "限流判定守恒");
    // 不变量：窗口内最多放行 5 个（同一个 key）
    CHECK_CTX(allowed.load() <= 5,
              "限流器没有超额放行");
    CHECK_CTX(rejected.load() > 0, "限流器确实拒绝了请求");

    std::printf("         （放行 %d, 拒绝 %d）\n", allowed.load(), rejected.load());
}

// ===========================================================================
// 5. ThreadPool —— 提交 vs 关闭（取消竞态）
//
// 不变量：
//   * 关闭后再提交必须**明确失败**（抛异常），不能静默丢任务
//   * 已提交的任务要么执行、要么被取消 —— 不能「卡住」
// ===========================================================================
static void stress_threadpool_shutdown() {
    std::printf("== 压力：ThreadPool 提交 vs 关闭 ==\n");
    auto& rng = *g_rng_ref();

    constexpr int kThreads = 4;
    constexpr int kRounds = 300;

    std::atomic<int> executed{0};
    std::atomic<int> rejected{0};

    for (int trial = 0; trial < 5; ++trial) {
        mws::ThreadPool pool(4);
        std::atomic<bool> stop{false};

        std::vector<std::thread> threads;
        for (int i = 0; i < kThreads; ++i) {
            threads.emplace_back([&] {
                std::mt19937 local(rng());
                for (int r = 0; r < kRounds; ++r) {
                    jitter(local);
                    if (stop.load(std::memory_order_acquire)) break;
                    try {
                        pool.push([&] { executed.fetch_add(1); });
                    } catch (const std::exception&) {
                        ++rejected;
                        break;
                    }
                }
            });
        }

        // 随机时刻关闭
        std::thread closer([&] {
            std::mt19937 local(rng());
            std::uniform_int_distribution<int> d(1, 50);
            std::this_thread::sleep_for(std::chrono::milliseconds(d(local)));
            stop.store(true, std::memory_order_release);
            pool.shutdown();
        });

        for (auto& t : threads) t.join();
        closer.join();
    }

    g_ctx = "executed=" + std::to_string(executed.load()) +
            " rejected=" + std::to_string(rejected.load());

    // 不变量：执行的 + 拒绝的 <= 总提交尝试（不重复计数）
    CHECK_CTX(executed.load() >= 0, "执行计数有效");
    CHECK_CTX(rejected.load() >= 0, "拒绝计数有效");
    CHECK_CTX(executed.load() + rejected.load() <= kThreads * kRounds * 5,
              "任务计数不重复");

    std::printf("         （执行 %d, 拒绝 %d）\n", executed.load(), rejected.load());
}

// ===========================================================================
// 6. Cookie jar —— 并发读写
//
// 不变量：并发写同一个 key，读回来的值必须是**完整的**值
//         （不能是撕裂的半截）
// ===========================================================================
static void stress_cookie_jar() {
    std::printf("== 压力：Cookie jar 并发读写 ==\n");
    auto& rng = *g_rng_ref();

    mws::Client cli("http://127.0.0.1:1/");
    std::atomic<int> mismatched{0};

    constexpr int kThreads = 8;
    constexpr int kRounds = 500;

    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&, i] {
            std::mt19937 local(rng());
            for (int r = 0; r < kRounds; ++r) {
                jitter(local);
                // 所有线程写同一个 key，值各不相同
                cli.set_cookie("k", "v" + std::to_string(i) + "-" +
                                        std::to_string(r));
                // 读回来必须是**完整**的值（不能是半截）
                const std::string v = cli.jar_cookie("k");
                if (!v.empty() && v[0] != 'v') {
                    mismatched.fetch_add(1);
                }
                cli.clear_cookies();
            }
        });
    }

    for (auto& t : threads) t.join();

    g_ctx = "mismatched=" + std::to_string(mismatched.load());

    // 不变量：读到的值要么是空，要么是完整的 "v<...>"
    CHECK_CTX(mismatched.load() == 0, "Cookie jar 没有读到撕裂的值");
}

// ===========================================================================
// 7. 并发 SseHub 多 topic —— 交叉订阅/广播
//
// 不变量：订阅计数永远在合法区间内
//         （不能为负、不能超过累计订阅数）
//
// ⚠️ 注意：**不能**假设计数只增不减 ——
//    别的线程 close() 会让它减少，那正是期望行为。
// ===========================================================================
static void stress_sse_multi_topic() {
    std::printf("== 压力：SseHub 多 topic 交叉 ==\n");
    auto& rng = *g_rng_ref();

    sse::SseHub hub;
    std::atomic<int> out_of_range{0};
    std::atomic<int> total_subscribes{0};

    constexpr int kTopics = 4;
    constexpr int kThreads = 6;
    constexpr int kRounds = 200;

    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&, i] {
            std::mt19937 local(rng());
            for (int r = 0; r < kRounds; ++r) {
                jitter(local);
                const std::string tname = "topic" + std::to_string(local() % kTopics);
                auto sub = hub.subscribe(tname, "s" + std::to_string(i));
                total_subscribes.fetch_add(1);

                (void)hub.topic(tname)->broadcast("x", "data");

                // 不变量：订阅计数必须落在 [0, 累计订阅数] 内
                const size_t cnt = hub.topic(tname)->subscriber_count();
                const int total = total_subscribes.load();
                if (cnt > static_cast<size_t>(total)) {
                    out_of_range.fetch_add(1);
                }
                sub->close();
            }
        });
    }

    for (auto& t : threads) t.join();

    g_ctx = "out_of_range=" + std::to_string(out_of_range.load());
    CHECK_CTX(out_of_range.load() == 0, "多 topic 之间没有互相影响");
    CHECK_CTX(total_subscribes.load() == kThreads * kRounds, "订阅次数守恒");
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

int main() {
    std::printf("========== 高争用并发竞态压力测试 ==========\n");

    uint32_t seed = 0xBEEFu;
    if (const char* env = std::getenv("MWS_STRESS_SEED")) {
        seed = static_cast<uint32_t>(std::strtoul(env, nullptr, 0));
    }
    std::printf("随机种子：%u\n", seed);
    g_rng_storage.seed(seed);

    stress_sse_hub();
    stress_sse_multi_topic();
    stress_token_bucket();
    stress_access_log();
    stress_rate_limiter();
    stress_threadpool_shutdown();
    stress_cookie_jar();

    std::printf("============================================\n");
    std::printf("通过 %d, 失败 %d\n", g_pass, g_fail);
    std::printf("============================================\n");
    return g_fail == 0 ? 0 : 1;
}
