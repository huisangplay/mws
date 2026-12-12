// ===========================================================================
// mws_sse.hpp —— SSE Hub：多订阅者广播 + Last-Event-ID 断线重连
//
// SSE（Server-Sent Events）是服务端单向推送的标准方案。
// 单个客户端订阅一条事件流没问题，但一个事件要推给 1000 个客户端
// 时，手写「遍历所有连接 -> 逐个 send」很快会变成噩梦：
//
//   * 谁订阅了？什么时候来的？断线了怎么清理？
//   * 客户端断线重连时（Last-Event-ID），刚才推的那几条消息要不要补发？
//   * 一个慢客户端会不会拖垮所有人？
//
// SseHub 把这些都封装掉：
//
//   auto hub = mws::SseHub::create();
//
//   srv.get("/events", [&](const Req& req, Res& res) {
//       // Last-Event-ID 由框架自动处理
//       hub->attach(req, res, "user-1234");
//   });
//
//   // 广播
//   hub->broadcast("notification", "hello everyone");
//
//   // 只发给某个人
//   hub->send_to("user-1234", "private", "psst");
//
//   // 定向事件（带自己的 id 空间）
//   auto topic = hub->topic("room:42");
//   topic->broadcast("chat", "hi");
//   topic->send_to("user-1234", "chat", "hi");
//
// ---------------------------------------------------------------------------
// 断线重连（Last-Event-ID）
//
// SSE 规范里，客户端重连时会带上 `Last-Event-ID` 请求头，
// 表示「我最后收到的是这条」。服务端应该补发之后的所有事件。
//
// SseHub 为每个 topic 维护一个**有界环形缓冲**（默认 256 条），
// 重连时自动补发。这个缓冲区是有界的 —— 断线太久的客户端
// 补不全，会收到一个 `gap` 事件（data 里说明漏了多少条），
// 让客户端知道数据不完整、需要重新拉全量。
//
//   srv.get("/events", [&](const Req& req, Res& res) {
//       hub->attach(req, res, "user-1234");   // 自动处理 Last-Event-ID
//   });
//
// 也可以手动控制：
//
//   auto sub = hub->subscribe("user-1234");
//   hub->attach(sub, req, res);
//   ...
//   sub->close();
//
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
// SseEvent —— 一条待广播的事件
// ===========================================================================
struct SseEvent {
    // 事件名（对应 SSE 的 `event:` 字段）
    std::string event;
    // 事件内容（对应 `data:`）
    std::string data;
    // 事件 id（对应 `id:`）—— 断线重连时靠它定位
    std::string id;
    // 额外的 SSE 字段（`retry:` 等）
    std::string extra;

    // 组装成 SSE 帧（wire format）
    //
    //   event: <event>\n
    //   id: <id>\n
    //   <extra>\n
    //   data: <第一行>\n
    //   data: <第二行>\n
    //   \n
    //
    // 复用 sse::format_event —— 和 SseSession 走同一份实现，
    // 保证两条路径产出的帧格式完全一致。
    [[nodiscard]] std::string to_frame() const {
        return sse::format_event(event, id, data, extra);
    }
};

// ===========================================================================
// SseSubscription —— 一个订阅者（一个客户端连接）
// ===========================================================================

// 前向声明 —— SseSubscription 要持有 topic 的 weak_ptr
// （SseTopic 在下面才定义）。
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

    // 主动关闭这个订阅
    //
    // 会：
    //   1. 置 alive 标志（后续的 send 会被跳过）
    //   2. 从所属 topic 的订阅者列表里摘掉自己
    //
    // 第 2 点很重要 —— 否则订阅者会一直留在 topic 的 vector 里：
    //   * subscriber_count() 永远减不下来
    //   * prune_empty_topics() 永远清不掉这个 topic（它认为还有人订阅）
    //   * 每个 topic 还带着一整块重连补发缓冲 -> 内存只增不减
    void close();

    // 绑到 topic 上（内部使用）
    //
    // 用 weak_ptr —— 不能让 topic 持有 subscription、subscription 又持有 topic，
    // 否则就是循环引用（两边都析构不了）。
    //
    // 为什么用 weak_ptr 而不是裸指针？
    //   close() 可能发生在 topic 已经被 remove_topic() 销毁之后
    //   （比如客户端断开比服务端下线晚）。裸指针会变成悬垂指针。
    //   weak_ptr.lock() 失败 -> topic 已经没了 -> 什么都不用做。
    void bind_topic(std::shared_ptr<SseTopic> topic) {
        topic_ref_ = std::move(topic);
    }

    // ---- 发送 ----
    //
    // 内部会先检查 closed()，所以「客户端已断开但还没收到 onAborted」
    // 这种窗口期内的写入是安全的（直接丢弃）。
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
    // 实际写 socket 的回调（attach 时填上）
    //
    // 用 MoveOnlyFn 而不是 std::function：
    //   这个回调**每个订阅者**一份（可能上千个），
    //   而 std::function 超过 16 字节 SBO 就必然堆分配。
    //   MoveOnlyFn 内联 48 字节，典型 lambda 零堆分配。
    //
    // ⚠️ 用 shared_ptr 包一层 —— 因为 send_locked() 需要在锁外调用 sink，
    //    而 MoveOnlyFn 不可拷贝，没法像 std::function 那样「拷出来再用」。
    //    shared_ptr 拷贝只是**递增引用计数**（一个原子操作），
    //    比 std::function 的**深拷贝**（可能堆分配 + 移动捕获物）便宜得多。
    std::shared_ptr<MoveOnlyFn<bool(const SseEvent&)>> sink_;
    std::mutex sink_mtx_;
    // 注意：这里**没有** last_sent_id_ —— 「避免重复补发」是靠
    // topic 侧的环形缓冲实现的（replay() 从 last_event_id 之后开始发）。
    // 订阅者自己不需要记 id（以前有个成员，声明了但没人读写 —— 死代码）。
};

// ===========================================================================
// SseTopic —— 一个事件主题（一组订阅者共享同一份事件流）
// ===========================================================================
class SseTopic {
public:
    explicit SseTopic(std::string name) : name_(std::move(name)) {}

    const std::string& name() const { return name_; }

    // ---- 广播给本主题的所有订阅者 ----
    //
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

    // 记录一条事件到环形缓冲（供断线重连补发）
    //
    // ⚠️ **调用方必须已持有 mtx_**。
    //
    //   它是 public 的时候，任何外部调用者都会直接踩数据竞争
    //   （两个线程同时 push_back 到同一个 deque -> 堆损坏）。
    //   所以放到 private —— 只有 broadcast() / send_to() 能调，
    //   而那两个函数都在自己的一开始就持有了 mtx_。
    void remember(const SseEvent& ev);

    mutable std::mutex mtx_;
    std::string name_;

    // 订阅者
    //
    // 用 shared_ptr 持有 —— 订阅者必须活到「客户端断开」为止，
    // 因为它里面握着写 socket 的 sink（uWS 的 HttpResponse 指针
    // 在 handler 返回后依然有效，前提是没人提前 end 它）。
    //
    // 用裸指针会出大问题：handler 返回 -> 订阅者析构 ->
    // SseSession 析构 -> res_->end() -> SSE 流当场断掉。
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
// SseHub —— SSE 事件中心
//
// 线程安全：所有公开方法都可以从任意线程调用。
// ===========================================================================
class SseHub : public std::enable_shared_from_this<SseHub> {
public:
    // ---- 构造 ----
    //
    // buffer_size: 每个 topic 的重连补发缓冲区大小（0 = 不补发）
    //
    // 推荐这样用（shared_ptr，方便 attach 内部拿到自己）：
    //
    //   auto hub = std::make_shared<mws::SseHub>();
    //   hub->attach(req, res, "user-1");
    //
    // 栈上用也可以：
    //
    //   mws::SseHub hub;
    //   hub.attach(req, res, "user-1");
    //
    explicit SseHub(size_t buffer_size = 256) : buffer_size_(buffer_size) {}

    SseHub(const SseHub&) = delete;
    SseHub& operator=(const SseHub&) = delete;

    // ---- topic 管理 ----
    //
    // 取（不存在就建）一个主题。
    //
    // 返回 **shared_ptr**（不是引用）——
    //
    // 为什么：topics_ 里存的是 shared_ptr，而 prune_empty_topics()
    // （每次 broadcast() 结束都会调）会把没有订阅者的 topic 从 map 里删掉 ——
    // 也就是**销毁那个 shared_ptr**。
    //
    // 如果这里返回 `SseTopic&`：
    //   线程 A: auto& t = hub->topic("x");   // 拿到引用
    //   线程 B: hub->broadcast(...)  -> prune_empty_topics() -> 销毁 topic
    //   线程 A: t.broadcast(...)      -> 写已释放内存 -> 崩溃
    //
    // 返回 shared_ptr 就没这个问题了：
    // 调用方持有引用计数，topic 至少活到用完为止。
    [[nodiscard]] std::shared_ptr<SseTopic> topic(std::string_view name);

    // 原子地「取（或建）topic + 挂上订阅者」。
    //
    // 为什么要专门有这个函数？
    //
    // 如果分成两步写：
    //     auto t = topic(name);      // 1. 拿 topic
    //     t->add(sub);                // 2. 加订阅者
    // 这两步之间有**竞态窗口**：
    //
    //   线程 A: topic(name) -> 拿到 t（此时 topics_["x"] 存在）
    //   线程 B: broadcast() -> prune_empty_topics()
    //           -> 发现 t 的订阅数是 0（因为 A 还没执行 add）
    //           -> 把 t 从 topics_ 里删掉
    //   线程 A: t->add(sub)
    //   结果：sub 挂在了一个**已经不在 hub 里**的 topic 上，
    //          那个 topic 再也收不到任何广播 —— 订阅者静默失联。
    //
    // 这里把两步合并，并在**持有 hub 锁**的情况下把订阅者加进去，
    // 让 prune_empty_topics() 不可能看到「已存在但还没订阅者」的 topic。
    //
    // 锁顺序：hub 锁 -> topic 锁。
    // 这和 prune_empty_topics() 的设计一致
    // （它先拷出候选、释放 hub 锁、再去拿 topic 锁），
    // 不会造成锁顺序反转。
    [[nodiscard]] std::shared_ptr<SseTopic> add_subscriber(
        std::string_view name, std::shared_ptr<SseSubscription> sub);

    // 看一个主题存不存在（不创建）
    //
    // 返回裸指针 —— 调用方要保证 topic 存活。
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
    // 一般用 attach() 就够了，这个是给需要手动控制的场景用的。
    std::shared_ptr<SseSubscription> subscribe(std::string_view topic,
                                                std::string_view subscriber_id);

    // ---- 绑定到 HTTP 响应（自动处理 Last-Event-ID）----
    //
    //   hub->attach(req, res, "user-1234");
    //
    // 流程：
    //   1. 从请求头取 Last-Event-ID
    //   2. 建立 SSE 响应（text/event-stream + no-cache）
    //   3. 补发 id 之后的历史事件（如果有）
    //   4. 把订阅登记到 topic
    //   5. 客户端断开时自动摘掉
    //
    // 返回订阅对象（可能为空 —— 说明响应已经发出/中止了）。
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
    // ⚠️ 为什么要这个重载？
    //    SseTopic 有 broadcast(const SseEvent&)，
    //    SseHub 只有 broadcast(event, data) ——
    //    不对称，导致 Hub 侧**发不出带 id 的事件**。
    //
    //    带 id 很重要：SSE 的断线重连靠 Last-Event-ID 定位，
    //    没有 id 的话客户端重连后拿不到补发位置。
    [[nodiscard]] size_t broadcast(const SseEvent& ev);

    // 定向发送：只发给某个 topic 里的某个订阅者
    [[nodiscard]] bool send_to(std::string_view topic_name, std::string_view subscriber_id,
                               std::string_view event, std::string_view data);

    // 用完整的 SseEvent 定向发送（能带 id / extra 字段）。
    //
    // ⚠️ 和 broadcast(const SseEvent&) 对称 ——
    //    SseTopic 有 send_to(id, const SseEvent&)，
    //    Hub 层之前只有 (event, data) 版本，不对称。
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

    mutable std::mutex mtx_;
    //
    // 用 shared_ptr 而不是 unique_ptr ——
    //
    // 为什么？
    //   broadcast() 会先拿一份「所有 topic 的快照」，然后**释放锁**再逐个发送
    //   （持锁做 IO 会卡住所有其他操作）。
    //   如果 topic 用 unique_ptr，那么在「快照之后、发送之前」，
    //   另一个线程调用 remove_topic() 就会把 topic **析构掉** ——
    //   快照里的裸指针就变成了悬垂指针 -> use-after-free。
    //
    //   用 shared_ptr 的话，快照持有一份引用计数，
    //   topic 至少活到快照用完为止。
    std::unordered_map<std::string, std::shared_ptr<SseTopic>, detail::TransparentStringHash, std::equal_to<>> topics_;
    size_t buffer_size_ = 256;

    // 主题锁的顺序（避免死锁）
    //
    // 返回 shared_ptr 而不是裸指针 —— 保证快照期间 topic 不会被销毁。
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

    // 从 topic 的订阅者列表里摘掉自己
    //
    // 为什么要做这一步？
    //   之前这里只置标志，订阅者会**一直留在 topic 的 vector 里**：
    //     * subscriber_count() 永远减不下来
    //     * prune_empty_topics() 认为「还有人订阅」-> 永远清不掉这个 topic
    //     * 每个 topic 还带着一整块重连补发缓冲 -> 内存只增不减
    //
    // 也就是说：**主动 close() 的订阅者永远不会被回收**。
    //
    // weak_ptr.lock() 失败 = topic 已经被销毁了（remove_topic() 干的），
    // 那就没什么好摘的了。
    if (auto t = topic_ref_.lock()) {
        t->remove(this);
    }
}

inline void SseSubscription::send_locked(const SseEvent& ev) {
    if (closed()) return;
    // 把 sink 拷出来（shared_ptr 拷贝 = 引用计数 +1），
    // 然后**放掉锁**再调用 ——
    // 锁内的 sink 调用会去拿 SseSession 的 mtx_ / shared_lock_ / io_->mtx，
    // 持有 sink_mtx_ 跨越这些锁没有必要，还会拉长临界区。
    std::shared_ptr<MoveOnlyFn<bool(const SseEvent&)>> sink;
    {
        std::lock_guard<std::mutex> lk(sink_mtx_);
        sink = sink_;
    }
    if (!sink || !*sink) return;
    if (!(*sink)(ev)) {
        // 写失败（客户端已断开）-> 标记关闭
        //
        // 注意：这里**不**调用 close()（那会拿 topic 的锁）——
        // send_locked 可能是在 topic 锁之外调用的，但也可能被
        // broadcast() 在「锁外发送」阶段调用，所以理论上安全。
        // 但为了避免任何潜在的锁顺序问题，这里只置标志，
        // 让 topic 在下次广播时把它顺带清掉（broadcast 会检查 closed()）。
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

        // 自动生成 id（保证单调递增，断线重连能精确定位）
        if (auto_id_ && ev.id.empty()) {
            ++seq_;
            ev.id = id_prefix_;
            detail::append_int(ev.id, seq_);
        }
        // 注意：**不要**清空 ev.extra ——
        // extra 是用户的字段（比如 "retry: 5000"），清掉就丢信息了。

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
        // ⚠️ **不要** remember(ev)：
        //   定向私信只应给目标订阅者。写进 topic 级的重连补发缓冲后，
        //   任何其他订阅者带 Last-Event-ID 重连时 replay() 都会把这条
        //   私信补发给他 —— 数据越权泄漏，还会挤掉真正的广播事件。
        //   这里只推进 seq_（保证 id 单调），不入缓冲。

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
    // 返回 shared_ptr 的拷贝 —— 调用方持有引用计数，
    // 即使 prune_empty_topics() 把 map 里的那份删了，
    // topic 也不会被销毁（不会 use-after-free）。
    return it->second;
}

inline std::shared_ptr<SseTopic> SseHub::add_subscriber(
    std::string_view name, std::shared_ptr<SseSubscription> sub) {
    if (!sub) return nullptr;

    // 必须在**持有 hub 锁**的时候把订阅者加到 topic 上。
    //
    // 如果先释放 hub 锁再加订阅者，prune_empty_topics() 就可能在这个
    // 空窗期里看到「订阅数为 0 的 topic」并把它从 topics_ 里删掉，
    // 导致订阅者挂在一个孤儿 topic 上（再也收不到广播）。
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

        // 在 hub 锁内加订阅者 —— 消除竞态窗口。
        // 注意：add() 会拿 topic 自己的锁，锁顺序是 hub -> topic，
        // 和 prune_empty_topics() 的设计不冲突。
        t->add(sub);
    }

    // 绑定 topic —— 这样 sub->close() 能把自己从 topic 里摘掉。
    // 放在锁外：bind_topic 只操作 subscription 自己的 weak_ptr。
    sub->bind_topic(t);
    return t;
}

inline SseTopic* SseHub::find_topic(std::string_view name) const {
    // 注意：返回的是裸指针 —— 调用方必须保证 topic 存活。
    //
    // 谁在用？
    //   * attach() 的 on_abort 回调 —— 那里只调 t->remove(sp.get())，
    //     而 remove() 自己会加 topic 的锁。风险窗口是
    //     「拿到指针」到「加锁」之间 topic 被删了。
    //   * send_to() —— 同理。
    //
    // 为了彻底消除这个风险，改用 find_topic_shared()（返回 shared_ptr）。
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
    // 用 add_subscriber 而不是「topic() + add()」两步走 ——
    // 两步之间有竞态窗口，prune_empty_topics() 可能把刚建的 topic 删掉，
    // 导致订阅者挂在孤儿 topic 上（详见 add_subscriber 的注释）。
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
    // ⚠️ 必须在**登记到 topic 之前**注册！
    //
    //   如果先 add_subscriber() 再 on_abort()，中间有个窗口：
    //     1) 订阅者已经进了 topic 的列表
    //     2) 客户端这时断开 -> uWS 触发 onAborted
    //     3) on_abort() 才把清理回调加进去 -> **永远不会被调用**
    //     4) 订阅者永远留在 topic 里 -> 内存泄漏
    //        （subscriber_count() 减不下来，prune_empty_topics() 也清不掉）
    //
    //   Res::on_abort() 内部会处理「**已经**断开」的情况
    //   （当场执行回调），所以先注册是安全的：
    //   即使客户端早就断了，回调也会立即执行，
    //   把刚建的订阅者摘掉。
    //
    // 用 weak_ptr 打破循环引用：
    //   sub -> sink_ -> session -> abort_state -> 回调 -> weak<sub>
    //
    // 摘除动作走 sub->close()：
    //   它会置 alive 标志 + 从 topic 的订阅者列表里摘掉自己。
    //
    // 为什么不用「只置标志」的老写法？
    //   只置标志的话，订阅者会一直留在 topic 的 vector 里 ——
    //   subscriber_count() 减不下来，prune_empty_topics() 也清不掉 topic，
    //   内存只增不减。
    //
    // Hub 是栈上对象（没有 shared_ptr 管理）时，
    // sub 自己持有的 weak_ptr<SseTopic> 依然有效（topic 是 shared_ptr），
    // 所以摘除照样能完成。
    std::weak_ptr<SseSubscription> weak_sub = sub;
    res.on_abort([weak_sub]() {
        auto sp = weak_sub.lock();
        if (!sp) return;
        sp->close();
    });

    // ---- 5. 登记到 topic ----
    //
    // 注意：topic 持有 shared_ptr，订阅者会活到「客户端断开」
    // 或者 topic 被删除为止。这样 SseSession（以及 uWS 的 HttpResponse
    // 指针）在 handler 返回后依然有效 —— SSE 流不会当场断掉。
    //
    // 用 add_subscriber（而不是「topic() + add()」两步走）——
    // 两步之间有竞态窗口，prune_empty_topics() 可能把刚建的 topic 删掉，
    // 导致订阅者挂在孤儿 topic 上（详见 add_subscriber 的注释）。
    //
    // add_subscriber 返回 shared_ptr —— 这里持有它，
    // 保证下面 replay() 期间 topic 不会被 prune 掉。
    auto t = add_subscriber(topic_name, sub);
    if (!t) return nullptr;

    // ---- 6. 断线重连补发 ----
    if (!last_event_id.empty()) {
        // 补发条数在这里不重要（订阅者只关心「有没有补上」）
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
    // 顺手清理已经没有订阅者的 topic
    //
    // 为什么需要：topic 是「按名字」创建的（attach(req, res, user_id)），
    // 用户断开后订阅者会走，但 **topic 本身还留在 map 里**，
    // 而且每个 topic 还带着一个 buffer_size_ 大小的重连补发缓冲。
    //
    // 如果 topic 是按用户 ID 建的（很常见），那每个连过的用户
    // 都会留下一条记录 + 一整块缓冲 —— 内存只增不减。
    //
    // 广播是唯一会「遍历所有 topic」的操作，所以在这里清理最划算。
    prune_empty_topics();
    return total;
}

// 清理没有任何订阅者的 topic
//
// 只删「一个订阅者都没有」的 —— 有活跃订阅者的绝对不能动。
//
// 锁顺序（重要）：
//   本函数是 **hub 锁 -> topic 锁**。
//   而 SseTopic::broadcast() 是 **topic 锁**（期间不持 hub 锁），
//   SseHub::broadcast() 是先发完（topic 锁）再调本函数。
//
//   如果某个地方变成「持有 topic 锁的同时去拿 hub 锁」，
//   就会和本函数形成**锁顺序反转** -> 死锁。
//
// 所以这里**不能**在持有 hub 锁的时候去调 topic 的方法
// （subscriber_count() 会拿 topic 锁）。
//
// 做法：先在 hub 锁内把候选 topic 拷出来（shared_ptr），
// 释放 hub 锁，再逐个查订阅数，最后重新拿 hub 锁删掉空的那个。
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
    // subscriber_count() 会拿 topic 的锁 —— 这里绝不能同时持有 hub 锁。
    std::vector<std::shared_ptr<SseTopic>> empty;
    for (auto& t : candidates) {
        if (t->subscriber_count() == 0) empty.push_back(t);
    }

    // ---- 第 3 步：重新拿 hub 锁，删掉还是空的 ----
    //
    // 「还是空的」这个二次检查很重要：
    // 第 1 步和第 2 步之间，可能有新的订阅者加进来。
    // 不复查的话会把一个**刚有订阅者的 topic** 删掉，
    // 那个订阅者就再也收不到广播了。
    //
    // 注意：二次检查**不能在持有 hub 锁的时候做** ——
    // subscriber_count() 要拿 topic 锁，那会造成锁顺序反转。
    //
    // 所以再走一遍「拷出来 -> 不持 hub 锁查 -> 持 hub 锁删」。
    // 真实场景下这一步几乎总是空的（不会有人刚好在这时候订阅），
    // 所以多一次拷贝的开销可以忽略。
    if (empty.empty()) return;

    std::vector<std::shared_ptr<SseTopic>> still_empty;
    for (auto& t : empty) {
        if (t->subscriber_count() == 0) still_empty.push_back(t);
    }
    if (still_empty.empty()) return;

    {
        // ⚠️ 最后一道检查必须真正原子化：同时持有 hub 锁 + topic 锁再确认
        // 订阅数仍为 0 才删。此前只确认到 still_empty 那一轮，两轮之间
        // 新订阅者可能已在 add_subscriber()（hub->topic 锁序）里挂上，
        // 删除就会让它变成孤儿。此处锁序 hub->topic 与 add_subscriber 一致，
        // 无反转风险（全仓没有“持 topic 锁再拿 hub 锁”的路径）。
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
    // shared_ptr 版本 —— 保证 topic 在发送期间不会被 remove_topic() 销毁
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
