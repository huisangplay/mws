// ===========================================================================
// mws_ws.hpp —— WebSocket 支持（基于 uWebSockets）
//
//   #include "mws.hpp"
//   #include "mws_ws.hpp"
//
// 快速上手：
//
//   mws::Server srv;
//
//   mws::ws::WsServer<MyState> ws(srv);          // 带类型化的连接状态
//   ws.route("/ws", {
//       .on_open = [](mws::ws::Conn<MyState>& c) {
//           c.send_text("hello");
//       },
//       .on_message = [](mws::ws::Conn<MyState>& c, std::string_view msg, bool is_text) {
//           c.send_text("echo: " + std::string(msg));
//       },
//   });
//
//   // 想要类型化的消息类型（和客户端 mws::ws::MsgType 一致）：
//   ws.route("/ws2", {
//       .on_message_typed = [](mws::ws::Conn<MyState>& c,
//                               std::string_view msg, mws::ws::MsgType type) {
//           if (type == mws::ws::MsgType::binary) { /* ... */ }
//       },
//   });
//
//   // 广播给所有连接
//   ws.broadcast_text("hello everyone");
//
// ===========================================================================
#pragma once

#ifndef MWS_MOD_WS
#define MWS_MOD_WS

#include "mws.hpp"

#include <algorithm>
#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace mws {
namespace ws {

// ===========================================================================
// 基础类型
// ===========================================================================

// 消息类型
enum class MsgType {
    text,
    binary,
};

// 关闭原因
struct CloseInfo {
    int code = 0;
    std::string reason;
};

// uWS 的 OpCode <-> MsgType
[[nodiscard]] inline uWS::OpCode to_opcode(MsgType type) noexcept {
    return (type == MsgType::text) ? uWS::OpCode::TEXT : uWS::OpCode::BINARY;
}

[[nodiscard]] inline MsgType to_msg_type(uWS::OpCode op) noexcept {
    return (op == uWS::OpCode::TEXT) ? MsgType::text : MsgType::binary;
}

// ===========================================================================
// EmptyState —— 「不需要每连接数据」时用的占位类型
//
// 不能用 void：uWS 的 WebSocketBehavior<UserData> 需要完整类型
// （alignof / 构造）。
// ===========================================================================
struct EmptyState {
    char pad[1] = {};
};

// ===========================================================================
// WsUserData —— 把「连接元信息」和用户的 UserData 打包
//
// upgrade 回调拿到的 path / query / 协商结果属于**这次连接**，而
// upgrade 和 open 是两个独立回调，中间可能插入别的连接的 upgrade。
// 若存在服务器级变量里，A 连接的消息会带上 B 连接的路径。
// res->upgrade(std::move(ud), ...) 会把 ud 移动构造到 socket 上，
// 数据跟 socket 走，天然不会串。
//
// UserData 必须可默认构造。
// ===========================================================================
template <typename UserData>
struct WsUserData {
    UserData user{};
    std::string path;
    std::string query;
    std::string protocol;    // 协商出的子协议（可能为空）
    std::string offered;     // 客户端候选列表（原始串）
};

// uWS 的 SendStatus -> 我们的语义
enum class SendResult {
    ok,          // 发送成功
    backpressure,// 缓冲区满，应该稍后重试
    dropped,     // 消息被丢弃（超过背压上限）
    closed,      // 连接已关闭
};

// ===========================================================================
// WsServer —— WebSocket 服务器
//
// 负责注册 ws 路由、管理在线连接、提供广播能力。
//
// 线程模型：uWS 的 ws 回调都在事件循环线程上跑；连接表用互斥量保护，
// 防止业务线程调用 broadcast 时竞争。
// ===========================================================================
// 默认模板参数是 EmptyState 而不是 void（void 不能有值）。
template <typename UserData = EmptyState>
class WsServer {
public:
    // uWS 原始 socket 类型。uWS 存的是**打包后**的类型（要带连接元信息）；
    // 用户看到的 Conn::user_data() 仍是内层 UserData。
    using UwsSocket = uWS::WebSocket<false, true, WsUserData<UserData>>;
    using Packed = WsUserData<UserData>;

    // ---- 连接句柄 ----
    // 传给用户回调的轻量视图，生命周期 = 一次回调
    class Conn {
    public:
        Conn(UwsSocket* sock, std::string_view path, std::string_view query,
             std::string_view subprotocol)
            : sock_(sock), path_(path), query_(query),
              subprotocol_(subprotocol) {}

        // ---- 发送 ----

        // 发送文本
        [[nodiscard]] SendResult send_text(std::string_view msg) {
            return send(msg, uWS::OpCode::TEXT);
        }

        // 发送二进制
        [[nodiscard]] SendResult send_binary(std::string_view msg) {
            return send(msg, uWS::OpCode::BINARY);
        }

        // 发送任意类型
        [[nodiscard]] SendResult send(std::string_view msg, MsgType type) {
            return send(msg, to_opcode(type));
        }

        // 发送并压缩（需要协商成功才有效）
        [[nodiscard]] SendResult send_compressed(std::string_view msg, MsgType type) {
            if (!sock_) return SendResult::closed;
            auto st = sock_->send(msg, to_opcode(type),
                                  uWS::CompressFlags::COMPRESS);
            return to_result(st);
        }

        // 关闭连接
        void close(int code = 1000, std::string_view reason = {}) {
            if (sock_) {
                sock_->end(code, reason);
            }
        }

        // ---- 信息 ----

        [[nodiscard]] std::string_view path() const { return path_; }
        [[nodiscard]] std::string_view query() const { return query_; }

        // 协商成功的子协议（RFC 6455 §4.2.2）
        // 没配 subprotocols 时是空字符串。
        [[nodiscard]] std::string_view subprotocol() const { return subprotocol_; }

        // 客户端在握手时发来的候选子协议列表（原始逗号分隔字符串）
        [[nodiscard]] std::string_view offered_protocols() const { return offered_protocols_; }

        // 从连接元信息构造 Conn（内部使用，集中「建 Conn + 填候选列表」）。
        static Conn from_ud(UwsSocket* sock, const WsUserData<UserData>& ud) {
            Conn c(sock, ud.path, ud.query, ud.protocol);
            c.offered_protocols_.assign(ud.offered);
            return c;
        }

        // 每连接的用户数据（模板参数指定类型）
        //
        // 底层存的是打包类型（WsUserData），这里返回**用户的**那份。
        UserData* user_data() {
            if (!sock_) return nullptr;
            return &sock_->getUserData()->user;
        }

        // 底层 socket（高级用法）
        UwsSocket* raw() { return sock_; }

        // ---- 主题订阅 / 发布（MQTT 风格）----
        //
        //   c.subscribe("room/1");
        //   c.publish("room/1", "hi");       // 发给房间（不含自己）
        //
        // publish 不会发给自己：uWS 的 TopicTree 发布时跳过 sender。
        [[nodiscard]] bool subscribe(std::string_view topic) {
            return sock_ ? sock_->subscribe(topic) : false;
        }

        [[nodiscard]] bool unsubscribe(std::string_view topic) {
            return sock_ ? sock_->unsubscribe(topic) : false;
        }

        // 发布到主题（发给该主题的其他订阅者，不含自己）。
        //
        // uWS 的 WebSocket::publish() 要求发布者自己也订阅了该主题：
        // 从未 subscribe 过的连接内部 subscriber 是 nullptr，publish()
        // 直接返回 false，消息不会送达任何人。所以先确保自己订阅
        // （subscribe 幂等，且 uWS 允许「订阅了但收不到自己的消息」）。
        //
        // 返回 true = 消息已进入 uWS 投递队列（不代表已送达）。
        [[nodiscard]] bool publish(std::string_view topic, std::string_view msg,
                     MsgType type = MsgType::text) {
            if (!sock_) return false;
            // 确保有 subscriber 身份（否则 publish 会静默失败）
            sock_->subscribe(topic);
            return sock_->publish(topic, msg, to_opcode(type));
        }

        // 是否还活着
        [[nodiscard]] bool alive() const { return sock_ != nullptr; }

    private:
        SendResult send(std::string_view msg, uWS::OpCode op) {
            if (!sock_) return SendResult::closed;
            return to_result(sock_->send(msg, op));
        }

        static SendResult to_result(typename UwsSocket::SendStatus st) {
            switch (st) {
                case UwsSocket::SendStatus::SUCCESS: return SendResult::ok;
                case UwsSocket::SendStatus::BACKPRESSURE: return SendResult::backpressure;
                case UwsSocket::SendStatus::DROPPED: return SendResult::dropped;
                default: return SendResult::closed;
            }
        }

        UwsSocket* sock_ = nullptr;
        std::string path_;
        std::string query_;
        std::string subprotocol_;          // 协商结果（可能为空）
        std::string offered_protocols_;    // 客户端候选列表（原始串）
    };

    // ---- 路由行为 ----
    struct Behavior {
        // 子协议协商（RFC 6455 §4.1 / §4.2.2）
        //
        // 客户端通过 `Sec-WebSocket-Protocol: chat, superchat` 发候选列表，
        // 服务端从中选一个并在响应头里回写。支持三种配置（可同时用）：
        //
        // 1) subprotocols = {"chat", "superchat"}
        //    按列表顺序（服务端偏好）挑第一个匹配的；
        //    都不匹配则拒绝握手（400）。
        // 2) on_negotiate = [](std::string_view offered, std::string& selected)
        //    收到原始候选串，写回 selected；返回 false 表示拒绝。
        //    可用于动态选择。
        // 3) 都不配 -> 不协商（响应不带该头）。
        //
        // 每个成员都显式默认初始化（= {}），因此 Behavior 不是聚合类型：
        // 不能再用位置初始化 `Behavior{fn1, fn2}`（9 个回调极易写错顺序），
        // 必须用具名初始化 `Behavior{.on_message = fn}`。
        std::vector<std::string> subprotocols = {};

        // 自定义选择逻辑（可选）。offered 是客户端原始的候选列表字符串。
        std::function<bool(std::string_view offered, std::string& selected)>
            on_negotiate = {};

        // 连接建立
        std::function<void(Conn&)> on_open = {};
        // 收到消息（is_text 表示是文本帧）
        //
        // 与客户端的 MsgType 词汇不同，新代码建议用 on_message_typed。
        // on_message 和 on_message_typed 可同时设，两者都会被调用
        // （on_message 先）。
        std::function<void(Conn&, std::string_view, bool)> on_message = {};
        // 收到消息（用 MsgType 表示类型 —— 和客户端 mws::ws::MsgType 一致）
        std::function<void(Conn&, std::string_view, MsgType)> on_message_typed = {};
        // 连接关闭
        std::function<void(Conn&, const CloseInfo&)> on_close = {};
        // 收到 ping
        std::function<void(Conn&, std::string_view)> on_ping = {};
        // 收到 pong
        std::function<void(Conn&, std::string_view)> on_pong = {};
        // 背压解除（可以继续发了）
        std::function<void(Conn&)> on_drain = {};
        // 升级完成前（可以在这里做鉴权，失败就 reject）
        std::function<bool(Conn&)> on_upgrade = {};
    };

    explicit WsServer(Server& srv) : srv_(srv) {}

    // ---- 注册路由 ----
    //
    // ws 和 http 路由是两套体系（ws 用 app_->ws()）。升级请求先走 http
    // 的 upgrade 回调，再交给 ws 上下文。
    void route(std::string pattern, Behavior behavior) {
        // 用 Packed（打包类型）：连接元信息跟着 socket 走，
        // 不能存在服务器级变量里。
        uWS::App::WebSocketBehavior<Packed> b;

        b.maxPayloadLength = max_payload_;
        b.idleTimeout = idle_timeout_;
        b.maxBackpressure = max_backpressure_;
        b.closeOnBackpressureLimit = close_on_backpressure_;
        b.sendPingsAutomatically = send_pings_;
        b.maxLifetime = max_lifetime_;
        b.compression = compression_;

        auto self = this;   // 捕获 this 的裸指针（Server 生命周期覆盖它）

        b.upgrade = [self, behavior](uWS::HttpResponse<false>* res,
                                    uWS::HttpRequest* req,
                                    struct us_socket_context_t* ctx) {
            // ---- 本次连接的元信息 ----
            // 装进 Packed 跟着 socket 走，open/message/close 都能拿到
            // 正确的值（不会串到别的连接）。
            Packed ud;
            ud.path = std::string(req->getUrl());
            ud.query = std::string(req->getQuery());

            std::string_view key = req->getHeader("sec-websocket-key");
            std::string_view proto = req->getHeader("sec-websocket-protocol");
            std::string_view ext = req->getHeader("sec-websocket-extensions");

            // ---- 子协议协商（RFC 6455 §4.1）----
            //
            // 服务端必须从客户端候选列表里选一个回写。
            // uWS 的 upgrade() 会把传入字符串第一个逗号前的部分原样写进
            // Sec-WebSocket-Protocol 响应头，所以这里传「选中的那一个」。
            std::string selected;
            if (!self->negotiate_subprotocol(behavior, proto, selected)) {
                // 协商失败 -> 拒绝升级（与其它错误路径共用 envelope 格式）
                detail::write_error_envelope(
                    res, 400,
                    Err::bad_request("UNSUPPORTED_SUBPROTOCOL",
                                     "unsupported subprotocol"));
                return;
            }
            ud.protocol = selected;
            ud.offered = std::string(proto);

            // ---- 升级前钩子（可以在这里做鉴权）----
            if (behavior.on_upgrade) {
                Conn conn = Conn::from_ud(nullptr, ud);
                if (!behavior.on_upgrade(conn)) {
                    // 鉴权失败 -> 拒绝升级。
                    // 必须自己响应，否则 uWS 会因为「handler 返回但没响应」而 terminate。
                    detail::write_error_envelope(
                        res, 401,
                        Err::unauthorized("UNAUTHORIZED", "unauthorized"));
                    return;
                }
            }

            // ---- 执行真正的升级 ----
            //
            // 提供了自定义 upgrade 回调后必须自己调用 res->upgrade()
            // （uWS 只在没有该回调时才自动升级）。upgrade() 后 res 失效，
            // 不要再碰它。
            //
            // 实参求值顺序是不确定序：第一个参数是 UserData&&，内部
            // 会 move 走 ud，所以不能写成
            //     res->upgrade(std::move(ud), key, ud.protocol, ext, ctx);
            // ud.protocol 可能在 move 之后才被读取（use-after-move）。
            // 先把需要的字符串复制到独立变量，再 move ud。
            const std::string selected_protocol = ud.protocol;
            res->upgrade(std::move(ud), key, selected_protocol, ext, ctx);
        };

        b.open = [self, behavior](UwsSocket* sock) {
            self->on_open(sock, behavior);
        };
        b.message = [self, behavior](UwsSocket* sock, std::string_view msg, uWS::OpCode op) {
            self->on_message(sock, msg, op, behavior);
        };
        b.close = [self, behavior](UwsSocket* sock, int code, std::string_view reason) {
            self->on_close(sock, code, reason, behavior);
        };
        b.ping = [self, behavior](UwsSocket* sock, std::string_view payload) {
            auto& ud = *sock->getUserData();
            Conn conn = Conn::from_ud(sock, ud);
            if (behavior.on_ping) behavior.on_ping(conn, payload);
        };
        b.pong = [self, behavior](UwsSocket* sock, std::string_view payload) {
            auto& ud = *sock->getUserData();
            Conn conn = Conn::from_ud(sock, ud);
            if (behavior.on_pong) behavior.on_pong(conn, payload);
        };
        b.drain = [self, behavior](UwsSocket* sock) {
            auto& ud = *sock->getUserData();
            Conn conn = Conn::from_ud(sock, ud);
            if (behavior.on_drain) behavior.on_drain(conn);
        };

        srv_.register_ws(pattern, std::move(b));
    }

    // ---- 配置 ----
    //
    // 这些 setter 的范围检查很重要：uWS 的字段类型是 unsigned int /
    // unsigned short，直接强转会静默截断（例如 idle_timeout(70000) 变成
    // 4464，idle_timeout(-1) 变成 65535）。负值几乎肯定是调用方的 bug，
    // 钳到 0（表示不限制）比绕回一个巨大的值更安全。
    WsServer& max_payload(size_t bytes) {
        max_payload_ = bytes > 0xFFFFFFFFull
                           ? 0xFFFFFFFFu
                           : static_cast<unsigned int>(bytes);
        return *this;
    }
    WsServer& idle_timeout(int seconds) {
        idle_timeout_ = seconds <= 0
                            ? 0
                            : static_cast<unsigned short>(
                                  seconds > 0xFFFF ? 0xFFFF : seconds);
        return *this;
    }
    WsServer& max_backpressure(size_t bytes) {
        max_backpressure_ = bytes > 0xFFFFFFFFull
                                ? 0xFFFFFFFFu
                                : static_cast<unsigned int>(bytes);
        return *this;
    }
    WsServer& close_on_backpressure(bool v) {
        close_on_backpressure_ = v;
        return *this;
    }
    WsServer& send_pings(bool v) {
        send_pings_ = v;
        return *this;
    }
    WsServer& max_lifetime(int minutes) {
        max_lifetime_ = minutes <= 0
                            ? 0
                            : static_cast<unsigned short>(
                                  minutes > 0xFFFF ? 0xFFFF : minutes);
        return *this;
    }
    WsServer& compression(uWS::CompressOptions opt) {
        compression_ = opt;
        return *this;
    }

    // ---- 广播 ----
    //
    // 线程模型：
    //   WebSocket::send() 直接操作 socket 的 cork 缓冲和 uSockets 写队列，
    //   不是线程安全的，必须在 uWS 事件循环线程上调用。
    //     * broadcast() / close_all() 只能在 ws 回调里调用；
    //       从别的线程调用会导致数据竞争（可能写坏帧 / 崩溃）。
    //     * publish_topic() 可从任意线程调用（走 TopicTree 队列）。
    //
    //   跨线程广播的正确做法：让客户端 subscribe 一个内部主题，
    //   再用 publish_topic 发布。
    //
    // 锁的边界：先在锁内快照连接，再在锁外发送。锁内直接 send 可能
    // 死锁 —— send 失败时可能同步触发 close 回调，而 close 回调
    // 又会去拿同一把锁（mtx_）。
    [[nodiscard]] size_t connection_count() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return conns_.size();
    }

    // 广播给所有连接（返回成功发送的个数）
    //
    // 只能在 uWS 的事件循环线程上调用。
    [[nodiscard]] size_t broadcast_text(std::string_view msg) {
        return broadcast(msg, MsgType::text);
    }

    [[nodiscard]] size_t broadcast_binary(std::string_view msg) {
        return broadcast(msg, MsgType::binary);
    }

    [[nodiscard]] size_t broadcast(std::string_view msg, MsgType type) {
        // 锁内快照，锁外发送（见上面的锁边界说明）
        std::vector<UwsSocket*> socks;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            socks.reserve(conns_.size());
            for (auto& [id, entry] : conns_) {
                if (entry.alive) socks.push_back(entry.sock);
            }
        }

        size_t n = 0;
        for (UwsSocket* s : socks) {
            if (!s) continue;
            auto st = s->send(msg, to_opcode(type));
            if (st == UwsSocket::SendStatus::SUCCESS) n++;
        }
        return n;
    }

    // 关闭所有连接
    //
    // 只能在 uWS 的事件循环线程上调用（WebSocket::end() 不是线程安全的）。
    void close_all(int code = 1001, std::string_view reason = "server shutdown") {
        std::vector<UwsSocket*> socks;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            socks.reserve(conns_.size());
            for (auto& [id, entry] : conns_) {
                if (entry.alive) socks.push_back(entry.sock);
            }
        }
        for (UwsSocket* s : socks) {
            if (s) s->end(code, reason);
        }
    }

    // ---- 主题广播 ----
    //
    // 从任意线程调用（比如 HTTP handler 里通知所有 ws 客户端）。
    //
    // 必须走 uWS 的 TopicTree：
    //   * WebSocket::publish() 不安全：要求发布者自己订阅了该主题
    //     （否则消息根本不会送达），而且直接改 TopicTree 内部容器。
    //   * App::publish() 安全：sender 传 nullptr，消息进 outgoingMessages
    //     队列，由 uWS 在事件循环线程里 drain。
    //
    // 返回值：订阅者数量（0 = 没有订阅者 / 服务器未启动）。
    size_t publish_topic(std::string_view topic, std::string_view msg,
                         MsgType type = MsgType::text) {
        uWS::App* app = srv_.app();
        if (!app) return 0;

        // App::publish 是跨线程安全的唯一入口。
        // 返回 true 表示「消息已入队」（不是「已送达」）。
        if (!app->publish(topic, msg, to_opcode(type))) {
            // false = 该主题没有任何订阅者（或者 topic 不存在）
            return 0;
        }

        // 订阅者数量（供调用方判断规模）
        return app->numSubscribers(topic);
    }

    // 某主题的订阅者数量（0 = 服务器未启动或没人订阅）
    [[nodiscard]] size_t topic_subscriber_count(std::string_view topic) {
        uWS::App* app = srv_.app();
        if (!app) return 0;
        return app->numSubscribers(topic);
    }

private:
    struct ConnEntry {
        UwsSocket* sock = nullptr;
        bool alive = true;
    };

    // ---- 子协议协商 ----
    //
    // 规则（RFC 6455 §4.1 / §4.2.2）：
    //   * 客户端发 `Sec-WebSocket-Protocol: a, b, c`（候选列表）
    //   * 服务端从列表里挑一个，回 `Sec-WebSocket-Protocol: <选中>`
    //   * 服务端不能回列表外的协议，客户端也必须接受它
    //
    // 三种模式：
    //   1) 配了 subprotocols（服务端偏好顺序）-> 挑第一个匹配的
    //   2) 配了 on_negotiate -> 交给用户逻辑
    //   3) 都没配 -> 不协商（响应里不带该头）
    //
    // 返回 false 表示「应该拒绝这次握手」。
    bool negotiate_subprotocol(const Behavior& behavior,
                               std::string_view offered,
                               std::string& selected) {
        selected.clear();

        // 没配任何东西 -> 不做协商
        if (behavior.subprotocols.empty() && !behavior.on_negotiate) {
            return true;
        }

        // 解析客户端的候选列表
        std::vector<std::string> offered_list;
        {
            size_t start = 0;
            while (start <= offered.size()) {
                size_t comma = offered.find(',', start);
                std::string_view item = offered.substr(
                    start, comma == std::string::npos ? std::string_view::npos
                                                     : comma - start);
                // trim（RFC 允许 token 前后有 OWS）
                item = mws::detail::trim(item);
                if (!item.empty()) {
                    offered_list.push_back(std::string(item));
                }
                if (comma == std::string::npos) break;
                start = comma + 1;
            }
        }

        // ---- 模式 2：自定义逻辑优先 ----
        if (behavior.on_negotiate) {
            std::string chosen;
            if (!behavior.on_negotiate(offered, chosen)) {
                return false;
            }
            chosen = detail::trim(chosen);
            // 自定义逻辑必须从客户端的候选里选（否则协议无效）
            if (chosen.empty()) return true;   // 显式选择「不协商」
            for (const auto& o : offered_list) {
                if (o == chosen) {
                    selected = chosen;
                    return true;
                }
            }
            return false;   // 选了个客户端没提的协议 -> 拒绝
        }

        // ---- 模式 1：按服务端偏好顺序挑 ----
        for (const auto& pref : behavior.subprotocols) {
            for (const auto& o : offered_list) {
                if (o == pref) {
                    selected = pref;
                    return true;
                }
            }
        }

        // 配了 subprotocols 但一个都不匹配 -> 拒绝握手
        return false;
    }

    // ---- 内部回调 ----
    //
    // 连接元信息（路径 / query / 协商结果）不存在这里，而是打包进
    // Packed（UserData）跟着 socket 走：upgrade -> open 是两个独立事件，
    // 中间可能插入别的连接的 upgrade，存服务器级变量会串连接。
    void on_open(UwsSocket* sock, const Behavior& behavior) {
        auto& ud = *sock->getUserData();
        Conn conn = Conn::from_ud(sock, ud);

        {
            std::lock_guard<std::mutex> lk(mtx_);
            uint64_t id = ++next_id_;
            conns_[id] = ConnEntry{sock, true};
            ids_[sock] = id;
        }

        if (behavior.on_open) {
            behavior.on_open(conn);
        }
    }

    void on_message(UwsSocket* sock, std::string_view msg, uWS::OpCode op,
                    const Behavior& behavior) {
        auto& ud = *sock->getUserData();
        Conn conn = Conn::from_ud(sock, ud);
        if (behavior.on_message) {
            behavior.on_message(conn, msg, op == uWS::OpCode::TEXT);
        }
        if (behavior.on_message_typed) {
            behavior.on_message_typed(conn, msg, to_msg_type(op));
        }
    }

    void on_close(UwsSocket* sock, int code, std::string_view reason,
                  const Behavior& behavior) {
        auto& ud = *sock->getUserData();
        Conn conn = Conn::from_ud(sock, ud);
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (auto it = ids_.find(sock); it != ids_.end()) {
                if (auto e = conns_.find(it->second); e != conns_.end()) {
                    e->second.alive = false;
                }
                conns_.erase(it->second);
                ids_.erase(it);
            }
        }

        if (behavior.on_close) {
            CloseInfo info{code, std::string(reason)};
            behavior.on_close(conn, info);
        }
    }

    Server& srv_;
    mutable std::mutex mtx_;
    std::unordered_map<uint64_t, ConnEntry> conns_;
    std::unordered_map<UwsSocket*, uint64_t> ids_;
    uint64_t next_id_ = 0;

    // 默认配置
    //
    // maxPayload 是单条 ws 消息的上限；1MB 比 16KB 更通用，
    // 超大消息（文件 / 二进制传输）可以自己调大。
    unsigned int max_payload_ = 1024 * 1024;
    unsigned short idle_timeout_ = 120;
    unsigned int max_backpressure_ = 1024 * 1024;
    bool close_on_backpressure_ = false;
    bool send_pings_ = true;
    unsigned short max_lifetime_ = 0;
    uWS::CompressOptions compression_ = uWS::DISABLED;
};

// ===========================================================================
// 无状态版本（不需要每连接数据时更轻量）
//
//   mws::ws::SimpleWs ws(srv);
//   ws.route("/ws", {
//       .on_message = [](mws::ws::SimpleWs::Conn& c, std::string_view msg, bool) {
//           c.send_text(msg);
//       },
//   });
// ===========================================================================
using SimpleWs = WsServer<EmptyState>;

}  // namespace ws
}  // namespace mws

#endif // MWS_MOD_WS
