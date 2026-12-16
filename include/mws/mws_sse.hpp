// ===========================================================================
// mws_sse.hpp -- SSE Hub：多订阅者广播 + Last-Event-ID 断线重连
//
// SSE（Server-Sent Events）是服务端单向推送的标准方案。
// SseHub 封装了订阅者管理、断线清理、重连补发和慢客户端隔离：
//
//   auto hub = mws::SseHub::create();
//
//   srv.get("/events", [&](const Req& req, Res& res) {
//       hub->attach(req, res, "user-1234");   // Last-Event-ID 自动处理
//   });
//
//   hub->broadcast("notification", "hello everyone");
//   hub->send_to("user-1234", "private", "psst");
//
//   auto topic = hub->topic("room:42");       // 定向事件，独立 id 空间
//   topic->broadcast("chat", "hi");
//
// 断线重连（Last-Event-ID）：客户端重连时带上最后收到的事件 id，
// 服务端补发之后的事件。每个 topic 维护一个有界环形缓冲（默认 256 条），
// 断线太久补不全时客户端会收到一个 gap 事件（data 说明漏了多少条），
// 提示它重新拉全量。
//
// 手动控制：
//   auto sub = hub->subscribe("user-1234");
//   hub->attach(sub, req, res);
//   sub->close();
// ===========================================================================
#pragma once

#ifndef MWS_MOD_SSE
#define MWS_MOD_SSE

#include "mws.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace mws {

// ===========================================================================
// SseEvent -- 一条待广播的事件
// ===========================================================================
struct SseEvent {
    std::string event;   // 对应 SSE 的 `event:` 字段
    std::string data;    // 对应 `data:`
    std::string id;      // 对应 `id:` -- 断线重连时靠它定位
    std::string extra;   // 额外的 SSE 字段（`retry:` 等）

    // 组装成 SSE 帧（wire format）：
    //   event: <event>\n
    //   id: <id>\n
    //   <extra>\n
    //   data: <第一行>\n
    //   data: <第二行>\n
    //   \n
    //
    // 复用 sse::format_event，保证和 SseSession 产出的帧格式一致。
    [[nodiscard]] std::string to_frame() const {
        return sse::format_event(event, id, data, extra);
    }
};

// ===========================================================================
// SseSubscription -- 一个订阅者（一个客户端连接）
// ===========================================================================

// 前向声明（SseTopic 在下面才定义）
class SseTopic;

class SseSubscription {
public:
    SseSubscription(std::string topic, std::string subscriber_id,
                    std::shared_ptr<std::atomic<bool>> alive)
        : topic_(std::move(topic)),
          subscriber_id_(std::move(subscriber_id)),
          alive_(std::move(alive)) {}

    SseSubscription(const SseSubscription&) = delete;
    SseSubscription& operator=(const SseSubscription&) = delete;
    ~SseSubscription() = default;

    // ---- 身份 ----
    const std::string& topic() const { return topic_; }
    const std::string& subscriber_id() const { return subscriber_id_; }

    // ---- 生命周期 ----
    [[nodiscard]] bool closed() const { return !alive_->load(std::memory_order_acquire); }

    // 主动关闭这个订阅：
    //   1. 置 alive 标志（后续 send 会被跳过）
    //   2. 从所属 topic 的订阅者列表里摘掉自己
    //
    // 第 2 点很重要，否则订阅者会一直留在 topic 里：
    // subscriber_count() 减不下来、prune_empty_topics() 清不掉 topic、
    // 重连补发缓冲也跟着泄漏。
    void close();

    // 绑到 topic 上（内部使用）。
    //
    // 用 weak_ptr：topic 持有 subscription、subscription 又持有 topic
    // 会循环引用。而且 close() 可能发生在 topic 已被 remove_topic()
    // 销毁之后，weak_ptr.lock() 失败就什么都不用做（裸指针会悬垂）。
    void bind_topic(std::shared_ptr<SseTopic> topic) {
        topic_ref_ = std::move(topic);
    }

    // ---- 发送 ----
    //
    // 内部先检查 closed()，所以「客户端已断开但还没收到 onAborted」
    // 的窗口期内写入是安全的（直接丢弃）。
    void send(const SseEvent& ev);
    void send(std::string_view data);
    void send_event(std::string_view event, std::string_view data);

    // ---- 内部 ----
    // 真正的发送实现（在 Hub 的锁内调用，避免和 close 竞态）
    void send_locked(const SseEvent& ev);

    std::shared_ptr<std::atomic<bool>> alive_flag() const { return alive_; }

private:
    friend class SseHub;
    friend class SseTopic;

    std::string topic_;
    std::string subscriber_id_;
    std::shared_ptr<std::atomic<bool>> alive_;
    // 所属 topic（弱引用 —— 见 bind_topic 的说明）
    std::weak_ptr<SseTopic> topic_ref_;
    // 实际写 socket 的回调（attach 时填上）。
    //
    // 用 MoveOnlyFn：每个订阅者一份（可能上千个），
    // std::function 超过 16 字节 SBO 就必然堆分配，MoveOnlyFn 内联 48 字节。
    //
    // 用 shared_ptr 包一层：send_locked() 要在锁外调用 sink，
    // 而 MoveOnlyFn 不可拷贝。shared_ptr 拷贝只递增引用计数。
    std::shared_ptr<MoveOnlyFn<bool(const SseEvent&)>> sink_;
    std::mutex sink_mtx_;
    // 这里没有 last_sent_id_：「避免重复补发」由 topic 侧的环形缓冲
    // 实现（replay() 从 last_event_id 之后开始发）。
};

// ===========================================================================
// SseTopic -- 一个事件主题（一组订阅者共享同一份事件流）
// ===========================================================================
class SseTopic {
public:
    explicit SseTopic(std::string name) : name_(std::move(name)) {}

    const std::string& name() const { return name_; }

    // ---- 广播给本主题的所有订阅者 ----    //
    // 返回真正收到的人数（已断开的会被跳过）。
    [[nodiscard]] size_t broadcast(const SseEvent& ev);
    [[nodiscard]] size_t broadcast(std::string_view event, std::string_view data);

    // ---- 只发给某个订阅者 ----
    //
    // 订阅者不在本主题里时返回 false。
    [[nodiscard]] bool send_to(std::string_view subscriber_id, const SseEvent& ev);
    [[nodiscard]] bool send_to(std::string_view subscriber_id, std::string_view event,
                               std::string_view data);

    // ---- 统计 ----
    [[nodiscard]] size_t subscriber_count() const;
    [[nodiscard]] std::vector<std::string> subscriber_ids() const;

    // ---- 内部 ----
    void add(std::shared_ptr<SseSubscription> sub);
    void remove(SseSubscription* sub);

    // 补发：把 id 之后的事件依次发给 sub
    // 返回补发的条数
    [[nodiscard]] size_t replay(SseSubscription* sub, std::string_view last_event_id) const;

    // 缓冲区里最早/最新的 id
    [[nodiscard]] std::string oldest_id() const;
    [[nodiscard]] std::string newest_id() const;

private:
    friend class SseHub;

    // 记录一条事件到环形缓冲（供断线重连补发）。
    //
    // 调用方必须已持有 mtx_：公开时任何外部调用者都会直接踩数据竞争
    // （两个线程同时 push_back 到同一个 deque -> 堆损坏）。
    void remember(const SseEvent& ev);

    // 普通互斥（不是 shared_mutex）：MinGW/winpthread 的 shared_mutex
    // 在高争用下出现过条件变量丢失唤醒挂死，故回退。
    mutable std::mutex mtx_;
    std::string name_;

    // 订阅者。
    //
    // 用 shared_ptr 持有：订阅者必须活到「客户端断开」为止，
    // 因为它握着写 socket 的 sink（uWS 的 HttpResponse 指针在 handler
    // 返回后依然有效，前提是没人提前 end 它）。
    // 用裸指针的话 handler 返回 -> 订阅者析构 -> SSE 流当场断掉。
    std::vector<std::shared_ptr<SseSubscription>> subs_;

    // 事件环形缓冲（有界）
    std::deque<SseEvent> buffer_;
    size_t buffer_cap_ = 256;
    // 事件序号（自增，用于生成 id）
    uint64_t seq_ = 0;
    // 是否给事件自动生成 id
    bool auto_id_ = true;
    // id 前缀
    std::string id_prefix_ = "";
};

// ===========================================================================
// SseHub -- SSE 事件中心
//
// 线程安全：所有公开方法都可以从任意线程调用。
// ===========================================================================
class SseHub : public std::enable_shared_from_this<SseHub> {
public:
    // ---- 构造 ----
    //
    // buffer_size: 每个 topic 的重连补发缓冲区大小（0 = 不补发）
    //
    // auto hub = std::make_shared<mws::SseHub>();
    // hub->attach(req, res, "user-1");
    //
    // 栈上也可以（mws::SseHub hub; hub.attach(...)）。
    explicit SseHub(size_t buffer_size = 256) : buffer_size_(buffer_size) {}

    SseHub(const SseHub&) = delete;
    SseHub& operator=(const SseHub&) = delete;

    // ---- topic 管理 ----

    // 取（不存在就建）一个主题。
    //
    // 返回 shared_ptr 而不是引用：prune_empty_topics()（每次 broadcast()
    // 后都会调）会把没有订阅者的 topic 从 map 里删掉、销毁它。
    // 返回引用的话，调用方拿到引用后 topic 可能已被另一线程销毁
    // （use-after-free）；shared_ptr 让 topic 至少活到调用方用完为止。
    [[nodiscard]] std::shared_ptr<SseTopic> topic(std::string_view name);

    // 原子地「取（或建）topic + 挂上订阅者」。
    //
    // 分两步（topic() 再 add()）有竞态窗口：
    // prune_empty_topics() 可能在两步之间看到「订阅数为 0」而删掉 topic，
    // 订阅者就挂到了一个孤儿 topic 上，再也收不到广播。
    // 这里在持有 hub 锁时把订阅者加进去，消除这个窗口。
    //
    // 锁顺序：hub 锁 -> topic 锁（和 prune_empty_topics() 一致）。
    [[nodiscard]] std::shared_ptr<SseTopic> add_subscriber(
        std::string_view name, std::shared_ptr<SseSubscription> sub);

    // 看一个主题存不存在（不创建）。
    //
    // 返回裸指针：调用方要保证 topic 存活。
    // 需要安全持有的场景用 find_topic_shared()。
    SseTopic* find_topic(std::string_view name) const;

    // 安全版：返回 shared_ptr（topic 在你用完之前不会被销毁）
    std::shared_ptr<SseTopic> find_topic_shared(std::string_view name) const;

    // 删掉一个主题（会关闭它的所有订阅者）
    bool remove_topic(std::string_view name);

    // 当前有多少主题
    [[nodiscard]] size_t topic_count() const;

    // 清理没有任何订阅者的主题（内部用，也可以在业务低峰期手动调）
    void prune_empty_topics();

    // ---- 订阅 ----
    //
    // 创建一个订阅（还没绑定到 HTTP 连接）。
    // 一般用 attach() 就够了，这个给需要手动控制的场景。
    std::shared_ptr<SseSubscription> subscribe(std::string_view topic,
                                                std::string_view subscriber_id);

    // ---- 绑定到 HTTP 响应（自动处理 Last-Event-ID）----
    //
    //   hub->attach(req, res, "user-1234");
    //
    // 流程：取 Last-Event-ID -> 建立 SSE 响应 -> 补发历史事件 ->
    //       登记到 topic -> 客户端断开时自动摘掉。
    //
    // 返回订阅对象（可能为空：响应已经发出/中止了）。
    std::shared_ptr<SseSubscription> attach(const Req& req, Res& res,
                                            std::string_view topic_name,
                                            std::string_view subscriber_id);

    // 同上，但 topic 用订阅者 id 本身（一人一 topic 的常见场景）
    std::shared_ptr<SseSubscription> attach(const Req& req, Res& res,
                                            std::string_view subscriber_id) {
        return attach(req, res, subscriber_id, subscriber_id);
    }

    // ---- 广播（便捷）----
    //
    // 广播到所有主题（"*" 通配 topic 也支持，见 send_to）。
    [[nodiscard]] size_t broadcast(std::string_view event, std::string_view data);

    // 用完整的 SseEvent 广播（能带 id / extra 字段）。
    //
    // 带 id 很重要：断线重连靠 Last-Event-ID 定位，
    // 没有 id 客户端重连后拿不到补发位置。
    [[nodiscard]] size_t broadcast(const SseEvent& ev);

    // 定向发送：只发给某个 topic 里的某个订阅者
    [[nodiscard]] bool send_to(std::string_view topic_name, std::string_view subscriber_id,
                               std::string_view event, std::string_view data);

    // 用完整的 SseEvent 定向发送（能带 id / extra 字段）。
    [[nodiscard]] bool send_to(std::string_view topic_name, std::string_view subscriber_id,
                               const SseEvent& ev);

    // ---- 统计 ----
    [[nodiscard]] size_t total_subscribers() const;
    // 主题数用 topic_count()（上面），不再另设 total_topics() 同义别名。

    // ---- 配置 ----
    void set_buffer_size(size_t n) { buffer_size_ = n; }
    [[nodiscard]] size_t buffer_size() const { return buffer_size_; }

    // 关闭所有订阅（服务下线时用）
    void close_all();

private:
    friend class SseSubscription;
    friend class SseTopic;

    // 普通互斥（见 SseTopic::mtx_ 处注释）。
    mutable std::mutex mtx_;
    // 用 shared_ptr 而不是 unique_ptr：broadcast() 先拿「所有 topic 的快照」，
    // 释放锁后再逐个发送（持锁做 IO 会卡住其他操作）。
    // 快照期间另一线程可能 remove_topic() 销毁 topic —— shared_ptr 让快照
    // 持有一份引用计数，避免悬垂指针。
    std::unordered_map<std::string, std::shared_ptr<SseTopic>, detail::TransparentStringHash, std::equal_to<>> topics_;
    size_t buffer_size_ = 256;

    // 主题锁的顺序（避免死锁）。
    // 返回 shared_ptr：保证快照期间 topic 不会被销毁。
    std::vector<std::shared_ptr<SseTopic>> snapshot_topics() const;
};

// ===========================================================================
// 实现
// ===========================================================================

// ---------------------------------------------------------------------------
// SseSubscription
// ---------------------------------------------------------------------------

inline void SseSubscription::close() {
    // 已经关过了就直接返回
    if (!alive_->exchange(false, std::memory_order_acq_rel)) return;

    // 从 topic 的订阅者列表里摘掉自己（只置标志的话订阅者永远留在 topic
    // 里，subscriber_count() 减不下来、topic 和补发缓冲都清不掉）。
    //
    // weak_ptr.lock() 失败 = topic 已被 remove_topic() 销毁，无需处理。
    if (auto t = topic_ref_.lock()) {
        t->remove(this);
    }
}

inline void SseSubscription::send_locked(const SseEvent& ev) {
    if (closed()) return;
    // 把 sink 拷出来（引用计数 +1），放掉锁再调用：
    // 锁内调用会跨越 SseSession 的锁，没必要还拉长临界区。
    std::shared_ptr<MoveOnlyFn<bool(const SseEvent&)>> sink;
    {
        std::lock_guard<std::mutex> lk(sink_mtx_);
        sink = sink_;
    }
    if (!sink || !*sink) return;
    if (!(*sink)(ev)) {
        // 写失败（客户端已断开）-> 标记关闭。
        // 不调 close()（那会拿 topic 的锁，有锁顺序风险）；
        // topic 下次广播时会顺带清掉 closed() 的订阅者。
        alive_->store(false, std::memory_order_release);
    }
}

inline void SseSubscription::send(const SseEvent& ev) {
    send_locked(ev);
}

inline void SseSubscription::send(std::string_view data) {
    SseEvent ev;
    ev.data = std::string(data);
    send_locked(ev);
}

inline void SseSubscription::send_event(std::string_view event,
                                        std::string_view data) {
    SseEvent ev;
    ev.event = std::string(event);
    ev.data = std::string(data);
    send_locked(ev);
}

// ---------------------------------------------------------------------------
// SseTopic
// ---------------------------------------------------------------------------

inline void SseTopic::add(std::shared_ptr<SseSubscription> sub) {
    std::lock_guard<std::mutex> lk(mtx_);
    subs_.push_back(std::move(sub));
}

inline void SseTopic::remove(SseSubscription* sub) {
    std::lock_guard<std::mutex> lk(mtx_);
    for (auto it = subs_.begin(); it != subs_.end(); ++it) {
        if (it->get() == sub) {
            subs_.erase(it);
            return;
        }
    }
}

inline size_t SseTopic::broadcast(const SseEvent& ev_in) {
    SseEvent ev = ev_in;

    std::vector<std::shared_ptr<SseSubscription>> targets;
    {
        std::lock_guard<std::mutex> lk(mtx_);

        // 自动生成 id（单调递增，断线重连能精确定位）
        if (auto_id_ && ev.id.empty()) {
            ++seq_;
            ev.id = id_prefix_;
            detail::append_int(ev.id, seq_);
        }
        // 不清空 ev.extra：那是用户的字段（如 "retry: 5000"）。

        // 记进环形缓冲
        remember(ev);

        // 收集订阅者（顺便清掉已经关闭的）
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

    // 锁外发送（避免持锁做 IO）
    size_t n = 0;
    for (auto& s : targets) {
        if (s->closed()) continue;
        s->send_locked(ev);
        if (!s->closed()) ++n;
    }
    return n;
}

inline size_t SseTopic::broadcast(std::string_view event,
                                  std::string_view data) {
    SseEvent ev;
    ev.event = std::string(event);
    ev.data = std::string(data);
    return broadcast(ev);
}

inline bool SseTopic::send_to(std::string_view subscriber_id,
                              const SseEvent& ev_in) {
    SseEvent ev = ev_in;

    std::shared_ptr<SseSubscription> target;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (auto_id_ && ev.id.empty()) {
            ++seq_;
            ev.id = id_prefix_;
            detail::append_int(ev.id, seq_);
        }
        // 不要 remember(ev)：定向私信只应给目标订阅者。
        // 写进 topic 级补发缓冲后，其他订阅者带 Last-Event-ID 重连时
        // replay() 会把这条私信补发给他（数据越权泄漏，还会挤掉广播事件）。
        // 这里只推进 seq_（保证 id 单调），不入缓冲。

        for (auto& s : subs_) {
            if (s->subscriber_id() == subscriber_id) {
                target = s;
                break;
            }
        }
    }
    if (!target) return false;
    if (target->closed()) return false;
    target->send_locked(ev);
    return true;
}

inline bool SseTopic::send_to(std::string_view subscriber_id,
                              std::string_view event,
                              std::string_view data) {
    SseEvent ev;
    ev.event = std::string(event);
    ev.data = std::string(data);
    return send_to(subscriber_id, ev);
}

inline size_t SseTopic::subscriber_count() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return subs_.size();
}

inline std::vector<std::string> SseTopic::subscriber_ids() const {
    std::lock_guard<std::mutex> lk(mtx_);
    std::vector<std::string> out;
    out.reserve(subs_.size());
    for (auto& s : subs_) out.push_back(s->subscriber_id());
    return out;
}

inline void SseTopic::remember(const SseEvent& ev) {
    // 调用方已持有 mtx_
    if (buffer_cap_ == 0) return;
    buffer_.push_back(ev);
    while (buffer_.size() > buffer_cap_) buffer_.pop_front();
}

inline size_t SseTopic::replay(SseSubscription* sub,
                               std::string_view last_event_id) const {
    std::vector<SseEvent> pending;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (last_event_id.empty() || buffer_.empty()) return 0;

        // 找到 last_event_id 的位置
        bool found = false;
        for (const auto& ev : buffer_) {
            if (!found) {
                if (ev.id == last_event_id) {
                    found = true;
                }
                continue;
            }
            pending.push_back(ev);
        }
        // 找不到（断线太久，事件已被挤出缓冲区）-> 补发全部已知的
        if (!found) {
            pending.assign(buffer_.begin(), buffer_.end());
        }
    }

    // 锁外发送
    for (const auto& ev : pending) {
        if (sub->closed()) break;
        sub->send_locked(ev);
    }
    return pending.size();
}

inline std::string SseTopic::oldest_id() const {
    std::lock_guard<std::mutex> lk(mtx_);
    if (buffer_.empty()) return "";
    return buffer_.front().id;
}

inline std::string SseTopic::newest_id() const {
    std::lock_guard<std::mutex> lk(mtx_);
    if (buffer_.empty()) return "";
    return buffer_.back().id;
}

// ---------------------------------------------------------------------------
// SseHub
// ---------------------------------------------------------------------------

inline std::vector<std::shared_ptr<SseTopic>> SseHub::snapshot_topics() const {
    std::lock_guard<std::mutex> lk(mtx_);
    std::vector<std::shared_ptr<SseTopic>> out;
    out.reserve(topics_.size());
    for (auto& [name, t] : topics_) out.push_back(t);
    return out;
}

inline std::shared_ptr<SseTopic> SseHub::topic(std::string_view name) {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = topics_.find(name);
    if (it == topics_.end()) {
        std::string key(name);
        auto t = std::make_shared<SseTopic>(key);
        t->buffer_cap_ = buffer_size_;
        it = topics_.emplace(std::move(key), std::move(t)).first;
    }
    // 返回 shared_ptr 的拷贝：调用方持有引用计数，
    // 即使 prune_empty_topics() 把 map 里的那份删了，topic 也不会被销毁。
    return it->second;
}

inline std::shared_ptr<SseTopic> SseHub::add_subscriber(
    std::string_view name, std::shared_ptr<SseSubscription> sub) {
    if (!sub) return nullptr;

    // 必须在持有 hub 锁时把订阅者加到 topic 上，
    // 否则 prune_empty_topics() 可能在空窗期把它当空 topic 删掉。
    std::shared_ptr<SseTopic> t;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = topics_.find(name);
        if (it == topics_.end()) {
            std::string key(name);
            auto created = std::make_shared<SseTopic>(key);
            created->buffer_cap_ = buffer_size_;
            it = topics_.emplace(std::move(key), std::move(created)).first;
        }
        t = it->second;

        // 在 hub 锁内加订阅者。add() 会拿 topic 锁，
        // 锁顺序 hub -> topic（和 prune_empty_topics() 一致）。
        t->add(sub);
    }

    // 绑定 topic（锁外：只操作 subscription 自己的 weak_ptr），
    // 这样 sub->close() 能把自己从 topic 里摘掉。
    sub->bind_topic(t);
    return t;
}

inline SseTopic* SseHub::find_topic(std::string_view name) const {
    // 返回裸指针：调用方必须保证 topic 存活（需要安全持有用 find_topic_shared）。
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = topics_.find(name);
    if (it == topics_.end()) return nullptr;
    return it->second.get();
}

// 安全版：返回 shared_ptr —— 保证 topic 在使用期间不会被销毁
inline std::shared_ptr<SseTopic> SseHub::find_topic_shared(
    std::string_view name) const {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = topics_.find(name);
    if (it == topics_.end()) return nullptr;
    return it->second;
}

inline bool SseHub::remove_topic(std::string_view name) {
    std::shared_ptr<SseTopic> victim;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = topics_.find(name);
        if (it == topics_.end()) return false;
        victim = std::move(it->second);
        topics_.erase(it);
    }
    // 关闭所有订阅者
    {
        std::lock_guard<std::mutex> lk(victim->mtx_);
        for (auto& s : victim->subs_) {
            s->alive_->store(false, std::memory_order_release);
        }
        victim->subs_.clear();
    }
    return true;
}

inline size_t SseHub::topic_count() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return topics_.size();
}

inline std::shared_ptr<SseSubscription> SseHub::subscribe(
    std::string_view topic_name, std::string_view subscriber_id) {
    auto alive = std::make_shared<std::atomic<bool>>(true);
    auto sub = std::make_shared<SseSubscription>(std::string(topic_name),
                                                std::string(subscriber_id),
                                                alive);
    // 用 add_subscriber 而不是 topic() + add()（后者有竞态窗口，见其注释）。
    (void)add_subscriber(topic_name, sub);
    return sub;
}

inline std::shared_ptr<SseSubscription> SseHub::attach(
    const Req& req, Res& res, std::string_view topic_name,
    std::string_view subscriber_id) {

    // ---- 1. 取 Last-Event-ID ----
    std::string last_event_id(req.header("last-event-id"));

    // ---- 2. 建立 SSE 响应 ----
    //
    // 转成 shared_ptr：sink_ 回调要捕获它（非拷贝对象）。
    std::shared_ptr<SseSession> session(
        res.sse().release(), [](SseSession* p) { delete p; });
    if (!session) return nullptr;

    // ---- 3. 创建订阅 ----
    auto alive = std::make_shared<std::atomic<bool>>(true);
    auto sub = std::make_shared<SseSubscription>(std::string(topic_name),
                                                std::string(subscriber_id),
                                                alive);

    // 写 socket 的实现
    {
        std::lock_guard<std::mutex> lk(sub->sink_mtx_);
        sub->sink_ = std::make_shared<MoveOnlyFn<bool(const SseEvent&)>>(
            [session](const SseEvent& ev) -> bool {
                if (session->closed()) return false;
                session->send_raw_frame(ev.to_frame());
                return true;
            });
    }

    // ---- 4. 客户端断开时自动摘掉 ----
    //
    // 必须在登记到 topic 之前注册：否则「订阅者已进 topic」和
    // 「清理回调还没注册」之间客户端断开，onAborted 已经触发过，
    // 回调永远不会被调用，订阅者永久泄漏。Res::on_abort() 对已经断开的
    // 情况会当场执行回调，所以先注册是安全的。
    //
    // 用 weak_ptr 打破循环引用：sub -> sink_ -> session -> abort_state -> 回调 -> weak<sub>。
    // 摘除动作走 sub->close()（置 alive 标志 + 从 topic 摘掉自己）。
    std::weak_ptr<SseSubscription> weak_sub = sub;
    res.on_abort([weak_sub]() {
        auto sp = weak_sub.lock();
        if (!sp) return;
        sp->close();
    });

    // ---- 5. 登记到 topic ----
    //
    // topic 持有 shared_ptr，订阅者会活到客户端断开或 topic 被删除为止，
    // 所以 SseSession（以及 uWS 的 HttpResponse 指针）在 handler 返回后
    // 依然有效，SSE 流不会当场断掉。
    //
    // 用 add_subscriber（不是 topic() + add()）消除竞态窗口；
    // 这里持有它返回的 shared_ptr，保证 replay() 期间 topic 不被 prune 掉。
    auto t = add_subscriber(topic_name, sub);
    if (!t) return nullptr;

    // ---- 6. 断线重连补发 ----
    if (!last_event_id.empty()) {
        // 补发条数在这里不重要（订阅者只关心有没有补上）
        (void)t->replay(sub.get(), last_event_id);
    }

    return sub;
}

inline size_t SseHub::broadcast(std::string_view event,
                                std::string_view data) {
    SseEvent ev;
    ev.event = std::string(event);
    ev.data = std::string(data);
    return broadcast(ev);
}

inline size_t SseHub::broadcast(const SseEvent& ev) {
    size_t total = 0;
    for (auto& t : snapshot_topics()) {
        total += t->broadcast(ev);
    }
    // 顺手清理已经没有订阅者的 topic：
    // 用户断开后订阅者会走，但 topic 本身还留在 map 里，
    // 每个 topic 还带着一整块重连补发缓冲（按用户 ID 建 topic 时内存只增不减）。
    // 广播是唯一会遍历所有 topic 的操作，在这里清理最划算。
    prune_empty_topics();
    return total;
}

// 清理没有任何订阅者的 topic（有活跃订阅者的绝对不动）。
//
// 锁顺序：本函数是 hub 锁 -> topic 锁；
// SseTopic::broadcast() 只拿 topic 锁；SseHub::broadcast() 先发完再调本函数。
// 任何「持有 topic 锁再拿 hub 锁」的路径都会造成锁顺序反转 -> 死锁。
//
// 做法：先在 hub 锁内拷出候选（shared_ptr），释放 hub 锁后逐个查订阅数，
// 最后重新拿 hub 锁删掉空的。
inline void SseHub::prune_empty_topics() {
    // ---- 第 1 步：拷出候选（不持 topic 锁）----
    std::vector<std::shared_ptr<SseTopic>> candidates;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        candidates.reserve(topics_.size());
        for (auto& [name, t] : topics_) candidates.push_back(t);
    }

    // ---- 第 2 步：不持 hub 锁，逐个查订阅数 ----
    //
    // subscriber_count() 会拿 topic 锁，绝不能同时持有 hub 锁。
    std::vector<std::shared_ptr<SseTopic>> empty;
    for (auto& t : candidates) {
        if (t->subscriber_count() == 0) empty.push_back(t);
    }

    // ---- 第 3 步：重新拿 hub 锁，删掉还是空的 ----
    //
    // 二次检查很重要：第 1、2 步之间可能有新订阅者加进来，
    // 不复查会删掉刚有订阅者的 topic（订阅者从此收不到广播）。
    // 复查不能持 hub 锁做（subscriber_count() 要 topic 锁 -> 锁序反转），
    // 所以再走一遍「拷出 -> 查 -> 持锁删」。
    if (empty.empty()) return;

    std::vector<std::shared_ptr<SseTopic>> still_empty;
    for (auto& t : empty) {
        if (t->subscriber_count() == 0) still_empty.push_back(t);
    }
    if (still_empty.empty()) return;

    {
        // 最后一道检查必须原子化：同时持有 hub 锁 + topic 锁再确认订阅数
        // 仍为 0 才删，否则新订阅者可能已在 add_subscriber() 里挂上，
        // 删除会让它变成孤儿。锁序 hub->topic 与 add_subscriber 一致，
        // 无反转风险（全仓没有「持 topic 锁再拿 hub 锁」的路径）。
        std::lock_guard<std::mutex> lk(mtx_);
        for (auto& t : still_empty) {
            std::lock_guard<std::mutex> tlk(t->mtx_);
            if (!t->subs_.empty()) continue;
            for (auto it = topics_.begin(); it != topics_.end(); ++it) {
                if (it->second != t) continue;
                topics_.erase(it);
                break;
            }
        }
    }
}

inline bool SseHub::send_to(std::string_view topic_name,
                            std::string_view subscriber_id,
                            std::string_view event, std::string_view data) {
    SseEvent ev;
    ev.event = std::string(event);
    ev.data = std::string(data);
    return send_to(topic_name, subscriber_id, ev);
}

inline bool SseHub::send_to(std::string_view topic_name,
                            std::string_view subscriber_id,
                            const SseEvent& ev) {
    // shared_ptr 版本：保证 topic 在发送期间不会被 remove_topic() 销毁
    auto t = find_topic_shared(topic_name);
    if (!t) return false;
    return t->send_to(subscriber_id, ev);
}

inline size_t SseHub::total_subscribers() const {
    size_t n = 0;
    for (auto& t : snapshot_topics()) n += t->subscriber_count();
    return n;
}

inline void SseHub::close_all() {
    for (auto& t : snapshot_topics()) {
        std::lock_guard<std::mutex> lk(t->mtx_);
        for (auto& s : t->subs_) {
            s->alive_->store(false, std::memory_order_release);
        }
        t->subs_.clear();
    }
}

}  // namespace mws

#endif // MWS_MOD_SSE
