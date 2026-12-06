// ===========================================================================
// SSE Hub 的**独立**并发测试（sanitizer 版）
//
// 为什么单独一个文件
// ----------------
// mws_sse.hpp 依赖 mws.hpp（-> uWebSockets -> zlib），
// 和 clang 的 MSVC sanitizer runtime 混不到一起
// （MinGW 头文件和 MSVC 目标的 clang 不兼容）。
//
// 但 SseHub / SseTopic / SseSubscription 这三个类
// **除了 MoveOnlyFn 之外不依赖任何服务端东西**，
// 而 MoveOnlyFn 是纯工具类型（在 mws_str.hpp 里，零依赖）。
//
// 所以这里用一个**隔离的头文件**把 SSE 的并发逻辑单独拎出来跑 sanitizer：
//   * 覆盖的是**同一份逻辑**（下面 include 的 sse_hub_standalone.hpp
//     就是 mws_sse.hpp 的并发核心，逐字复制）
//   * 目的不是「测一份拷贝」，而是让 sanitizer 能抓到
//     **use-after-free / 数据竞争 / 越界**
//
// ⚠️ 这份拷贝必须和 mws_sse.hpp 保持同步 ——
//    改了 mws_sse.hpp 的并发逻辑，这里也要跟着改。
//    （两边都用同一套不变量断言，改一处就重跑两遍）
// ===========================================================================

#ifndef MWS_VALIDATE_STANDALONE
#define MWS_VALIDATE_STANDALONE
#endif

#include "mws/mws_str.hpp"   // MoveOnlyFn

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace mws {

// ===========================================================================
// 以下是从 mws_sse.hpp 复制过来的并发核心
// （只保留纯逻辑部分，去掉了依赖 Req/Res/SseSession 的 attach 路径）
// ===========================================================================

struct SseEvent {
    std::string event;
    std::string data;
    std::string id;
    std::string extra;
};

class SseTopic;
class SseHub;

class SseSubscription {
public:
    SseSubscription(std::string topic, std::string subscriber_id,
                    std::shared_ptr<std::atomic<bool>> alive)
        : topic_(std::move(topic)), subscriber_id_(std::move(subscriber_id)),
          alive_(std::move(alive)) {}

    [[nodiscard]] bool closed() const {
        return !alive_->load(std::memory_order_acquire);
    }

    // ⚠️ 定义必须在 SseTopic 之后（close() 要调 t->remove(this)）
    void close();

    void bind_topic(const std::shared_ptr<SseTopic>& t) { topic_ref_ = t; }

    // 测试专用：装 sink（库里的 attach 走的是同一条路径）
    void set_sink_for_test(
        std::shared_ptr<MoveOnlyFn<bool(const SseEvent&)>> sink) {
        std::lock_guard<std::mutex> lk(sink_mtx_);
        sink_ = std::move(sink);
    }

    [[nodiscard]] std::string_view subscriber_id() const { return subscriber_id_; }

    void send_locked(const SseEvent& ev) {
        if (closed()) return;
        std::shared_ptr<MoveOnlyFn<bool(const SseEvent&)>> sink;
        {
            std::lock_guard<std::mutex> lk(sink_mtx_);
            sink = sink_;
        }
        if (!sink || !*sink) return;
        if (!(*sink)(ev)) {
            alive_->store(false, std::memory_order_release);
        }
    }

    void send(const SseEvent& ev) { send_locked(ev); }

private:
    friend class SseHub;
    friend class SseTopic;

    std::string topic_;
    std::string subscriber_id_;
    std::shared_ptr<std::atomic<bool>> alive_;
    std::weak_ptr<SseTopic> topic_ref_;
    std::shared_ptr<MoveOnlyFn<bool(const SseEvent&)>> sink_;
    std::mutex sink_mtx_;
};

class SseTopic {
public:
    explicit SseTopic(std::string name) : name_(std::move(name)) {}

    [[nodiscard]] const std::string& name() const { return name_; }

    void add(std::shared_ptr<SseSubscription> sub) {
        std::lock_guard<std::mutex> lk(mtx_);
        subs_.push_back(std::move(sub));
    }

    void remove(SseSubscription* sub) {
        std::lock_guard<std::mutex> lk(mtx_);
        for (auto it = subs_.begin(); it != subs_.end(); ++it) {
            if (it->get() == sub) {
                subs_.erase(it);
                return;
            }
        }
    }

    [[nodiscard]] size_t subscriber_count() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return subs_.size();
    }

    [[nodiscard]] size_t broadcast(const SseEvent& ev_in) {
        SseEvent ev = ev_in;
        std::vector<std::shared_ptr<SseSubscription>> targets;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (auto_id_ && ev.id.empty()) {
                ++seq_;
                ev.id = id_prefix_ + std::to_string(seq_);
            }
            remember(ev);
            targets.reserve(subs_.size());
            for (auto it = subs_.begin(); it != subs_.end();) {
                auto& s = *it;
                if (s->closed()) {
                    it = subs_.erase(it);
                    continue;
                }
                targets.push_back(s);
                ++it;
            }
        }
        size_t n = 0;
        for (auto& s : targets) {
            if (s->closed()) continue;
            s->send_locked(ev);
            if (!s->closed()) ++n;
        }
        return n;
    }

    [[nodiscard]] size_t broadcast(std::string_view event,
                                   std::string_view data) {
        SseEvent ev;
        ev.event = std::string(event);
        ev.data = std::string(data);
        return broadcast(ev);
    }

    void remember(const SseEvent& ev) {
        if (buffer_cap_ == 0) return;
        buffer_.push_back(ev);
        while (buffer_.size() > buffer_cap_) buffer_.pop_front();
    }

    void set_buffer_cap(size_t cap) { buffer_cap_ = cap; }

private:
    friend class SseHub;

    mutable std::mutex mtx_;
    std::string name_;
    std::vector<std::shared_ptr<SseSubscription>> subs_;
    std::deque<SseEvent> buffer_;
    size_t buffer_cap_ = 0;
    bool auto_id_ = true;
    int64_t seq_ = 0;
    std::string id_prefix_ = "id-";
};

// SseSubscription::close 的定义（需要完整的 SseTopic 类型）
inline void SseSubscription::close() {
    if (!alive_->exchange(false, std::memory_order_acq_rel)) return;
    if (auto t = topic_ref_.lock()) {
        t->remove(this);
    }
}

class SseHub {
public:
    std::shared_ptr<SseSubscription> subscribe(std::string_view topic_name,
                                               std::string_view subscriber_id) {
        auto alive = std::make_shared<std::atomic<bool>>(true);
        auto sub = std::make_shared<SseSubscription>(std::string(topic_name),
                                                    std::string(subscriber_id),
                                                    alive);
        (void)add_subscriber(topic_name, sub);
        return sub;
    }

    std::shared_ptr<SseTopic> topic(std::string_view name) {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = topics_.find(std::string(name));
        if (it == topics_.end()) {
            auto t = std::make_shared<SseTopic>(std::string(name));
            it = topics_.emplace(std::string(name), std::move(t)).first;
        }
        return it->second;
    }

    std::shared_ptr<SseTopic> add_subscriber(std::string_view name,
                                             std::shared_ptr<SseSubscription> sub) {
        if (!sub) return nullptr;
        std::shared_ptr<SseTopic> t;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            auto it = topics_.find(std::string(name));
            if (it == topics_.end()) {
                auto created = std::make_shared<SseTopic>(std::string(name));
                it = topics_.emplace(std::string(name), std::move(created)).first;
            }
            t = it->second;
            t->add(sub);
        }
        sub->bind_topic(t);
        return t;
    }

    void prune_empty_topics() {
        std::vector<std::shared_ptr<SseTopic>> empty;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            for (auto& [name, t] : topics_) {
                if (t->subscriber_count() == 0) empty.push_back(t);
            }
        }
        if (empty.empty()) return;
        std::vector<std::shared_ptr<SseTopic>> still_empty;
        for (auto& t : empty) {
            if (t->subscriber_count() == 0) still_empty.push_back(t);
        }
        if (still_empty.empty()) return;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            for (auto& t : still_empty) {
                for (auto it = topics_.begin(); it != topics_.end(); ++it) {
                    if (it->second != t) continue;
                    topics_.erase(it);
                    break;
                }
            }
        }
    }

    [[nodiscard]] size_t topic_count() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return topics_.size();
    }

private:
    mutable std::mutex mtx_;
    std::unordered_map<std::string, std::shared_ptr<SseTopic>> topics_;
};

}  // namespace mws

// ===========================================================================
// 测试
// ===========================================================================

static int g_pass = 0;
static int g_fail = 0;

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

static void jitter(std::mt19937& rng) {
    std::uniform_int_distribution<int> d(0, 200);
    std::this_thread::sleep_for(std::chrono::microseconds(d(rng)));
}

// ---------------------------------------------------------------------------
// 1. 广播 vs 订阅 vs 断开（三方竞态）
// ---------------------------------------------------------------------------
static void test_broadcast_vs_close() {
    std::printf("== SSE 并发：广播 / 订阅 / 断开 ==\n");
    std::mt19937 rng(0xC0FFEE);

    mws::SseHub hub;
    std::atomic<int> delivered{0};
    std::atomic<int> closed_count{0};

    constexpr int kThreads = 8;
    constexpr int kRounds = 400;

    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&, i] {
            std::mt19937 local(rng());
            for (int r = 0; r < kRounds; ++r) {
                jitter(local);
                auto sub = hub.subscribe("t", "s" + std::to_string(i));

                // 装一个 sink —— 模拟真正写 socket 的回调
                // （用 shared_ptr 装 MoveOnlyFn，和库里的做法一致）
                std::shared_ptr<mws::MoveOnlyFn<bool(const mws::SseEvent&)>> sink =
                    std::make_shared<mws::MoveOnlyFn<bool(const mws::SseEvent&)>>(
                        [&delivered](const mws::SseEvent&) -> bool {
                            delivered.fetch_add(1);
                            return true;
                        });
                sub->set_sink_for_test(std::move(sink));

                if (local() % 2 == 0) {
                    sub->close();
                    ++closed_count;
                }
                sub->send(mws::SseEvent{"ev", "data", "", ""});
            }
        });
    }

    std::thread broadcaster([&] {
        std::mt19937 local(rng());
        for (int r = 0; r < kRounds * 2; ++r) {
            jitter(local);
            (void)hub.topic("t")->broadcast("tick", "data");
        }
    });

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

    CHECK(closed_count.load() > 0, "确实有订阅被关闭");
    CHECK(delivered.load() > 0, "确实有消息被投递");
    // 不变量：投递次数不能超过「订阅数 * (广播次数 + 自己的 send 次数)」
    //   每个订阅最多收到 (kRounds*2 次广播 + 1 次自己的 send) 条
    const int ceiling = kThreads * kRounds * (kRounds * 2 + 1);
    CHECK(delivered.load() <= ceiling, "投递次数没有异常爆炸");
}

// ---------------------------------------------------------------------------
// 2. 断开后不再投递（不变量：关闭的订阅者收不到消息）
// ---------------------------------------------------------------------------
static void test_no_delivery_after_close() {
    std::printf("== SSE 并发：关闭后不再投递 ==\n");
    std::mt19937 rng(12345);

    mws::SseHub hub;
    std::atomic<int> after_close_delivered{0};

    constexpr int kRounds = 500;

    std::vector<std::thread> threads;
    for (int i = 0; i < 6; ++i) {
        threads.emplace_back([&, i] {
            std::mt19937 local(rng());
            for (int r = 0; r < kRounds; ++r) {
                jitter(local);
                auto sub = hub.subscribe("t2", "s" + std::to_string(i));
                std::shared_ptr<mws::MoveOnlyFn<bool(const mws::SseEvent&)>> sink =
                    std::make_shared<mws::MoveOnlyFn<bool(const mws::SseEvent&)>>(
                        [&after_close_delivered](const mws::SseEvent&) -> bool {
                            after_close_delivered.fetch_add(1);
                            return true;
                        });
                sub->set_sink_for_test(std::move(sink));

                sub->close();
                // 关闭后再发 —— **不应该**被投递
                sub->send(mws::SseEvent{"ev", "data", "", ""});
            }
        });
    }
    for (auto& t : threads) t.join();

    CHECK(after_close_delivered.load() == 0,
          "关闭后的订阅者没有收到任何消息");
}

int main() {
    std::printf("========== SSE 并发测试（sanitizer 版）==========\n");

    test_broadcast_vs_close();
    test_no_delivery_after_close();

    std::printf("==============================================\n");
    std::printf("通过 %d, 失败 %d\n", g_pass, g_fail);
    std::printf("==============================================\n");
    return g_fail == 0 ? 0 : 1;
}
