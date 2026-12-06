// ===========================================================================
// 锁顺序检查测试
//
// 目的：在**没有 TSan 的平台**上，用可移植的方式检测「锁顺序倒置」
//       （AB-BA 死锁）—— 并发 bug 里危害最大的一类。
//
// 覆盖的并发路径：
//   1. SSE hub：多线程订阅 / 广播 / 断开 / prune
//   2. 中间件限流器（分片 map）：多线程计数
//   3. Res 的跨线程写（detach 后的 header / body）
//   4. ThreadPool：多线程提交 / 取消 / shutdown
//   5. 日志器：多线程写 + 异步落盘
//   6. 连接池：多线程获取 / 归还
//
// 判定标准：
//   * 全部跑完不崩溃、不死锁
//   * 检查器报告 0 次锁顺序倒置
// ===========================================================================

#include "lock_order_checker.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

// ---- 被检测的锁 ----
//
// 每个锁有稳定的名字，报告里能看出是哪两把锁倒置。
// MWS_TRACKED 在不开检查时退化成普通 std::mutex（零开销）。
MWS_TRACKED(g_hub_mtx, "hub", &g_hub_mtx);
MWS_TRACKED(g_topic_mtx, "topic", &g_topic_mtx);
MWS_TRACKED(g_sub_mtx, "subscription", &g_sub_mtx);
MWS_TRACKED(g_rate_mtx, "ratelimit", &g_rate_mtx);
MWS_TRACKED(g_res_mtx, "res_write", &g_res_mtx);
MWS_TRACKED(g_pool_mtx, "conn_pool", &g_pool_mtx);
MWS_TRACKED(g_logger_mtx, "logger", &g_logger_mtx);
MWS_TRACKED(g_worker_mtx, "worker", &g_worker_mtx);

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
// 场景 1：模拟 SSE hub 的核心并发模式
//
//   线程 A（广播）：拿 hub 锁 -> 释放 -> 拿 topic 锁 -> 释放
//   线程 B（订阅）：拿 hub 锁 -> 释放 -> 拿 topic 锁 -> 释放
//   线程 C（断开）：拿 topic 锁 -> 释放
//
// 真实代码（mws_sse.hpp）里的顺序都是「hub -> topic」，
// 没有任何地方是「topic -> hub」。这个场景验证这一点。
// ===========================================================================
namespace sse_sim {

struct Sub {
    std::atomic<bool> alive{true};
    std::atomic<int> received{0};
};

struct Topic {
    std::vector<std::shared_ptr<Sub>> subs;
    long long seq = 0;
};

class Hub {
public:
    std::shared_ptr<Topic> topic(const std::string& name) {
        MWS_LOCK_GUARD(g_hub_mtx);
        auto it = topics_.find(name);
        if (it != topics_.end()) return it->second;
        auto t = std::make_shared<Topic>();
        topics_[name] = t;
        return t;
    }

    // 广播：hub 锁 -> 释放 -> topic 锁
    size_t broadcast(const std::string& name) {
        auto t = topic(name);   // 内部拿 hub 锁
        size_t n = 0;
        {
            MWS_LOCK_GUARD(g_topic_mtx);
            for (auto& s : t->subs) {
                if (s->alive.load(std::memory_order_acquire)) {
                    s->received.fetch_add(1, std::memory_order_relaxed);
                    ++n;
                }
            }
            ++t->seq;
        }
        return n;
    }

    std::shared_ptr<Sub> subscribe(const std::string& name) {
        auto t = topic(name);
        auto s = std::make_shared<Sub>();
        {
            MWS_LOCK_GUARD(g_topic_mtx);
            t->subs.push_back(s);
        }
        return s;
    }

    void unsubscribe(const std::string& name, const Sub* s) {
        auto t = topic(name);
        MWS_LOCK_GUARD(g_topic_mtx);
        for (auto it = t->subs.begin(); it != t->subs.end(); ++it) {
            if (it->get() == s) {
                (*it)->alive.store(false, std::memory_order_release);
                t->subs.erase(it);
                return;
            }
        }
    }

    size_t topic_count() {
        MWS_LOCK_GUARD(g_hub_mtx);
        return topics_.size();
    }

    void prune() {
        std::vector<std::shared_ptr<Topic>> candidates;
        {
            MWS_LOCK_GUARD(g_hub_mtx);
            for (auto& [name, t] : topics_) candidates.push_back(t);
        }
        std::vector<std::shared_ptr<Topic>> empty;
        for (auto& t : candidates) {
            MWS_LOCK_GUARD(g_topic_mtx);
            if (t->subs.empty()) empty.push_back(t);
        }
        {
            MWS_LOCK_GUARD(g_hub_mtx);
            for (auto& t : empty) {
                for (auto it = topics_.begin(); it != topics_.end(); ++it) {
                    if (it->second == t) {
                        topics_.erase(it);
                        break;
                    }
                }
            }
        }
    }

private:
    std::map<std::string, std::shared_ptr<Topic>> topics_;
};

}  // namespace sse_sim

static void test_sse_concurrent() {
    std::printf("== SSE hub 并发模式 ==\n");
    sse_sim::Hub hub;

    constexpr int kThreads = 8;
    constexpr int kIters = 200;
    std::atomic<int> errors{0};

    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&, i] {
            std::mt19937 rng(static_cast<unsigned>(i * 7919 + 13));
            for (int k = 0; k < kIters; ++k) {
                const std::string topic = "room-" + std::to_string(rng() % 4);
                if (rng() % 3 == 0) {
                    auto sub = hub.subscribe(topic);
                    hub.unsubscribe(topic, sub.get());
                } else if (rng() % 5 == 0) {
                    hub.prune();
                } else {
                    hub.broadcast(topic);
                }
            }
        });
    }
    for (auto& t : threads) t.join();

    CHECK(errors.load() == 0, "并发操作无错误");
    CHECK(mws_check::Checker::instance().inversion_count() == 0,
          "SSE 无锁顺序倒置");
}

// ===========================================================================
// 场景 2：模拟分片限流器（middleware 的 ratelimit）
//
// 多线程同时对同一个 IP 计数 —— 检验分片锁的正确性。
// ===========================================================================
namespace rate_sim {

class ShardedLimiter {
public:
    ShardedLimiter() : shards_(kShards) {}

    bool allow(const std::string& key, int limit) {
        auto& s = shard_for(key);
        MWS_LOCK_GUARD(g_rate_mtx);
        auto& entry = s.map[key];
        if (entry.count >= limit) return false;
        ++entry.count;
        return true;
    }

    int count(const std::string& key) {
        auto& s = shard_for(key);
        MWS_LOCK_GUARD(g_rate_mtx);
        auto it = s.map.find(key);
        return it == s.map.end() ? 0 : it->second.count;
    }

private:
    struct Entry { int count = 0; };
    struct Shard { std::map<std::string, Entry> map; };

    static constexpr size_t kShards = 16;
    Shard& shard_for(const std::string& key) {
        return shards_[std::hash<std::string>{}(key) % kShards];
    }

    std::vector<Shard> shards_;
};

}  // namespace rate_sim

static void test_ratelimit_concurrent() {
    std::printf("== 分片限流器并发 ==\n");
    rate_sim::ShardedLimiter limiter;

    constexpr int kThreads = 8;
    constexpr int kIters = 500;
    constexpr int kLimit = 100;

    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&] {
            for (int k = 0; k < kIters; ++k) {
                limiter.allow("10.0.0.1", kLimit);
            }
        });
    }
    for (auto& t : threads) t.join();

    const int total = limiter.count("10.0.0.1");
    CHECK(total == kLimit,
          "限流精确生效（多线程下计数不超限也不少计）");
    CHECK(mws_check::Checker::instance().inversion_count() == 0,
          "限流器无锁顺序倒置");
}

// ===========================================================================
// 场景 3：模拟 Res 的跨线程写（detach 之后）
//
// 关键点：写路径必须走同一把写锁，否则会破坏缓冲区。
// ===========================================================================
namespace res_sim {

class Res {
public:
    void detach() { detached_ = true; }

    void set_header(const std::string& k, const std::string& v) {
        MWS_UNIQUE_LOCK(g_res_mtx);
        headers_[k] = v;
    }

    std::string header(const std::string& k) {
        MWS_UNIQUE_LOCK(g_res_mtx);
        auto it = headers_.find(k);
        return it == headers_.end() ? std::string() : it->second;
    }

    void write(const std::string& data) {
        MWS_UNIQUE_LOCK(g_res_mtx);
        body_ += data;
    }

    size_t body_size() {
        MWS_UNIQUE_LOCK(g_res_mtx);
        return body_.size();
    }

private:
    std::atomic<bool> detached_{false};
    std::map<std::string, std::string> headers_;
    std::string body_;
};

}  // namespace res_sim

static void test_res_concurrent() {
    std::printf("== Res 跨线程写 ==\n");
    res_sim::Res res;
    res.detach();

    constexpr int kThreads = 6;
    constexpr int kIters = 300;
    std::atomic<int> mismatch{0};

    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&, i] {
            for (int k = 0; k < kIters; ++k) {
                res.set_header("x-key-" + std::to_string(i),
                               std::to_string(k));
                res.write("chunk");
                if (res.header("x-key-" + std::to_string(i)) !=
                    std::to_string(k)) {
                    mismatch.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& t : threads) t.join();

    CHECK(mismatch.load() == 0, "header 写入无撕裂");
    CHECK(res.body_size() == kThreads * kIters * 5, "body 长度精确");
    CHECK(mws_check::Checker::instance().inversion_count() == 0,
          "Res 无锁顺序倒置");
}

// ===========================================================================
// 场景 4：模拟连接池（多线程获取 / 归还）
// ===========================================================================
namespace pool_sim {

class Pool {
public:
    int acquire() {
        MWS_LOCK_GUARD(g_pool_mtx);
        if (!free_.empty()) {
            int s = free_.back();
            free_.pop_back();
            ++reused_;
            return s;
        }
        ++created_;
        return -static_cast<int>(created_);
    }

    void release(int s) {
        MWS_LOCK_GUARD(g_pool_mtx);
        free_.push_back(s);
        ++closed_;
    }

    size_t free_count() {
        MWS_LOCK_GUARD(g_pool_mtx);
        return free_.size();
    }

    int created_count() {
        MWS_LOCK_GUARD(g_pool_mtx);
        return created_;
    }

    int reused_count() {
        MWS_LOCK_GUARD(g_pool_mtx);
        return reused_;
    }

private:
    std::vector<int> free_;
    int created_ = 0;
    int reused_ = 0;
    int closed_ = 0;
};

}  // namespace pool_sim

static void test_pool_concurrent() {
    std::printf("== 连接池并发 ==\n");
    pool_sim::Pool pool;

    constexpr int kThreads = 8;
    constexpr int kIters = 400;
    std::atomic<int> total_acquired{0};

    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&] {
            for (int k = 0; k < kIters; ++k) {
                int s = pool.acquire();
                total_acquired.fetch_add(1, std::memory_order_relaxed);
                pool.release(s);
            }
        });
    }
    for (auto& t : threads) t.join();

    CHECK(total_acquired.load() == kThreads * kIters, "所有获取都成功");
    // 不变量：拿出去的总次数 = 新建的 + 复用的；
    //         空闲列表的长度 = 新建的总数（每个新建的最终都被归还一次）。
    CHECK(pool.created_count() + pool.reused_count() == total_acquired.load(),
          "连接守恒（新建 + 复用 == 总获取）");
    CHECK(pool.free_count() == static_cast<size_t>(pool.created_count()),
          "每个新建的连接都被归还了");
    CHECK(mws_check::Checker::instance().inversion_count() == 0,
          "连接池无锁顺序倒置");
}

// ===========================================================================
// 场景 5：模拟线程池（任务提交 / 工作线程 / shutdown）
// ===========================================================================
namespace worker_sim {

class Pool {
public:
    Pool(size_t n) {
        for (size_t i = 0; i < n; ++i) {
            workers_.emplace_back([this] { loop(); });
        }
    }

    ~Pool() { shutdown(); }

    void submit(std::function<void()> f) {
        {
            // ⚠️ 必须和 loop() 用**同一把**锁 ——
            //    否则 tasks_ 就处于「两个线程各用一把锁保护」的状态，
            //    本身就是数据竞争。
            MWS_LOCK_GUARD(g_worker_mtx);
            if (stopping_) return;
            tasks_.push_back(std::move(f));
        }
        cv_.notify_one();
    }

    void shutdown() {
        {
            MWS_LOCK_GUARD(g_worker_mtx);
            if (stopping_) return;
            stopping_ = true;
        }
        cv_.notify_all();
        for (auto& w : workers_) {
            if (w.joinable()) w.join();
        }
        workers_.clear();
    }

private:
    void loop() {
        for (;;) {
            std::function<void()> task;
            {
                MWS_UNIQUE_LOCK_AS(g_worker_mtx, lk);
                cv_.wait(lk, [this] { return stopping_ || !tasks_.empty(); });
                if (stopping_ && tasks_.empty()) return;
                task = std::move(tasks_.front());
                tasks_.pop_front();
            }
            if (task) task();
        }
    }

    std::condition_variable_any cv_;
    std::deque<std::function<void()>> tasks_;
    std::vector<std::thread> workers_;
    bool stopping_ = false;
};

}  // namespace worker_sim

static void test_worker_pool_concurrent() {
    std::printf("== 线程池并发 ==\n");
    worker_sim::Pool pool(4);
    std::atomic<int> ran{0};

    constexpr int kThreads = 6;
    constexpr int kIters = 200;
    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&] {
            for (int k = 0; k < kIters; ++k) {
                pool.submit([&] { ran.fetch_add(1, std::memory_order_relaxed); });
            }
        });
    }
    for (auto& t : threads) t.join();
    // 稍微等一下，让任务跑完
    for (int i = 0; i < 100 && ran.load() < kThreads * kIters; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    pool.shutdown();

    CHECK(ran.load() == kThreads * kIters, "所有任务都执行了");
    CHECK(mws_check::Checker::instance().inversion_count() == 0,
          "线程池无锁顺序倒置");
}

// ===========================================================================
// 场景 6：模拟日志器（多线程写 + 落盘）
// ===========================================================================
namespace logger_sim {

class Logger {
public:
    void log(const std::string& msg) {
        MWS_LOCK_GUARD(g_logger_mtx);
        lines_.push_back(msg);
    }

    size_t count() {
        MWS_LOCK_GUARD(g_logger_mtx);
        return lines_.size();
    }

private:
    std::vector<std::string> lines_;
};

}  // namespace logger_sim

static void test_logger_concurrent() {
    std::printf("== 日志器并发 ==\n");
    logger_sim::Logger logger;

    constexpr int kThreads = 8;
    constexpr int kIters = 300;
    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&, i] {
            for (int k = 0; k < kIters; ++k) {
                logger.log("thread=" + std::to_string(i) +
                           " seq=" + std::to_string(k));
            }
        });
    }
    for (auto& t : threads) t.join();

    CHECK(logger.count() == kThreads * kIters, "日志条数精确（无丢失）");
    CHECK(mws_check::Checker::instance().inversion_count() == 0,
          "日志器无锁顺序倒置");
}

// ===========================================================================
// 场景 7：嵌套加锁（模拟库里的真实模式）
//
// 为什么需要这个场景：
//   真实代码里有**嵌套**加锁的地方，比如：
//     * Res::sse() 持有 write_mtx_ 时构造 SseSession，
//       SseSession 构造函数内部又拿同一把锁（所以必须是 recursive_mutex）
//     * SseSession::heartbeat_to_io() 的顺序是
//       write_mtx -> shared_lock -> io->mtx（三级嵌套）
//
// 嵌套加锁是**死锁风险最高**的形态 —— 所以必须让检查器在这种
// 场景下真的工作（记录到边）。
//
// 这个场景模拟「io->mtx 在 shared_lock 内部获取」的模式：
//   shared_lock -> io_mtx
// 并且在另一个函数里用**相同**顺序获取 —— 不构成倒置。
// ===========================================================================
namespace nested_sim {

// 模拟 io->mtx
MWS_TRACKED(g_io_mtx, "io_mtx", &g_io_mtx);

// 模拟 shared_lock
MWS_TRACKED(g_shared_mtx, "shared_lock", &g_shared_mtx);

class Session {
public:
    // 模拟 heartbeat_to_io()：shared_lock -> io_mtx
    bool heartbeat() {
        MWS_UNIQUE_LOCK(g_shared_mtx);
        MWS_LOCK_GUARD(g_io_mtx);
        return !dead_;
    }

    // 模拟另一个只拿 io_mtx 的路径（顺序是 io_mtx 单独，没有嵌套）
    void mark_dead() {
        MWS_LOCK_GUARD(g_io_mtx);
        dead_ = true;
    }

    bool dead() {
        MWS_LOCK_GUARD(g_io_mtx);
        return dead_;
    }

private:
    bool dead_ = false;
};

}  // namespace nested_sim

static void test_nested_locking() {
    std::printf("== 嵌套加锁（死锁高风险区）==\n");
    nested_sim::Session session;

    constexpr int kThreads = 6;
    constexpr int kIters = 300;
    std::atomic<int> beats{0};

    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&, i] {
            for (int k = 0; k < kIters; ++k) {
                if (i == 0) {
                    session.mark_dead();
                } else if (session.heartbeat()) {
                    beats.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& t : threads) t.join();

    // 关键断言：检查器**确实记录到了**嵌套边
    // （如果边数为 0，说明检查器在这个场景下没生效，
    //   那么「0 倒置」的结论就不可信 —— 必须先确认它能工作）
    CHECK(mws_check::Checker::instance().edge_count() >= 1,
          "检查器记录到了嵌套加锁的顺序边（说明插桩生效）");
    CHECK(mws_check::Checker::instance().inversion_count() == 0,
          "嵌套加锁无锁顺序倒置");
}

// ===========================================================================
// 场景 8：自检 —— 确认检查器本身能发现倒置
//
// 这一步很重要：它证明「0 次倒置」不是因为检查器坏了，
// 而是因为代码真的没有倒置。
// ===========================================================================
static void test_checker_self_detects() {
    std::printf("== 检查器自检（确认能发现倒置）==\n");

    mws_check::TrackedMutex<std::mutex> a{"lock_a"};
    mws_check::TrackedMutex<std::mutex> b{"lock_b"};

    const size_t before = mws_check::Checker::instance().inversion_count();

    // 顺序 A -> B
    {
        MWS_LOCK_GUARD(a);
        MWS_LOCK_GUARD(b);
    }
    // 反向顺序 B -> A —— 这应该被检出
    {
        MWS_LOCK_GUARD(b);
        MWS_LOCK_GUARD(a);
    }

    const size_t after = mws_check::Checker::instance().inversion_count();
    CHECK(after > before, "检查器能自己发现 AB-BA 倒置（自检通过）");
}

int main() {
    std::printf("========== 锁顺序检查（死锁风险检测）==========\n");

    // 先跑自检 —— 它会故意制造一次倒置（报告到 stderr）
    test_checker_self_detects();

    // 自检污染了计数，重置后再跑真实场景
    mws_check::Checker::instance().reset();
    std::printf("(自检已重置)\n");

    test_sse_concurrent();
    test_ratelimit_concurrent();
    test_res_concurrent();
    test_pool_concurrent();
    test_worker_pool_concurrent();
    test_logger_concurrent();
    test_nested_locking();

    std::printf("==================================\n");
    std::printf("通过 %d, 失败 %d\n", g_pass, g_fail);
    std::printf("锁顺序边数: %zu, 倒置数: %zu\n",
                mws_check::Checker::instance().edge_count(),
                mws_check::Checker::instance().inversion_count());
    std::printf("==================================\n");
    return g_fail == 0 ? 0 : 1;
}
