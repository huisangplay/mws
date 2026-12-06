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

// uWS 的 OpCode <-> 我们的 MsgType
//
// 这两个转换以前是散落的：
//   * 反向（OpCode -> MsgType）有个 to_msg_type()，但从来没人调用
//   * 正向（MsgType -> OpCode）在文件里手写了 **5 遍**
//     `type == MsgType::text ? uWS::OpCode::TEXT : uWS::OpCode::BINARY`
//
// 统一到这里之后，加一种消息类型只需要改一处。
[[nodiscard]] inline uWS::OpCode to_opcode(MsgType type) noexcept {
    return (type == MsgType::text) ? uWS::OpCode::TEXT : uWS::OpCode::BINARY;
}

[[nodiscard]] inline MsgType to_msg_type(uWS::OpCode op) noexcept {
    return (op == uWS::OpCode::TEXT) ? MsgType::text : MsgType::binary;
}

// ===========================================================================
// EmptyState —— 「不需要每连接数据」时用的占位类型
//
// 为什么不能直接用 void：
//   uWS 的 WebSocketBehavior<UserData> 会做 alignof(UserData) 和
//   UserData&& 的构造，void 是不合法的。
// ===========================================================================
struct EmptyState {
    // 故意留空，但必须是一个完整类型
    char pad[1] = {};
};

// ===========================================================================
// WsUserData —— 把「连接元信息」和用户的 UserData 打包
//
// 为什么需要这个？
//   upgrade 回调拿到的 path / query / 协商结果，是**这次连接**的信息。
//   但 uWS 的 upgrade 和 open 是两个独立回调，
//   中间可能插入**别的连接的 upgrade**（比如异步 upgrade 模式）。
//   如果把这些信息存在「服务器级变量」里，
//   A 连接的消息就会带上 B 连接的路径 —— 经典 bug。
//
//   uWS 的 UserData 机制正好解决这个：
//   res->upgrade(std::move(ud), ...) 会把 ud **移动构造**到 socket 上，
//   然后才调用 open 回调。数据跟 socket 走，天然不会串。
//
//   注意：UserData 必须可默认构造（原来的实现里就已经是 `UserData ud{}`）。
// ===========================================================================
template <typename UserData>
struct WsUserData {
    // 用户自己的数据
    UserData user{};
    // 连接元信息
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
// 职责：
//   * 注册 ws 路由
//   * 管理所有在线连接（连接表）
//   * 提供广播能力
//
// 线程模型：
//   uWS 的 ws 回调都在 uWS 的事件循环线程上跑，
//   所以连接表用互斥量保护，防止业务线程调用 broadcast 时竞争。
// ===========================================================================
// 注意：默认参数是 EmptyState 而不是 void ——
//   void 不能有值（`void ud{}` 非法），而 uWS 的 WebSocketBehavior<UserData>
//   需要 UserData 是一个完整类型。EmptyState 是零大小的占位类型。
template <typename UserData = EmptyState>
class WsServer {
public:
    // uWS 的原始 socket 类型
    //
    // 注意：uWS 那边存的是 **打包后** 的类型（WsUserData），
    // 因为要带「连接元信息」（path/query/subprotocol）。
    // 用户看到的 `Conn::user_data()` 仍然是内层的 UserData。
    using UwsSocket = uWS::WebSocket<false, true, WsUserData<UserData>>;
    // 打包类型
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

        // 从连接元信息构造 Conn（内部使用）。
        //
        // 这是最常见的构造路径 —— 六个 ws 回调都要用它，
        // 集中在一处避免重复「建 Conn + 填候选列表」两步走。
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
        //   c.subscribe("room/1");          // 订阅房间
        //   c.publish("room/1", "hi");       // 发给房间（不含自己）
        //
        // 规则：publish 不会发给自己 —— uWS 的 TopicTree 在发布时
        // 会跳过 sender 本身（即使 sender 也订阅了该主题）。
        [[nodiscard]] bool subscribe(std::string_view topic) {
            return sock_ ? sock_->subscribe(topic) : false;
        }

        [[nodiscard]] bool unsubscribe(std::string_view topic) {
            return sock_ ? sock_->unsubscribe(topic) : false;
        }

        // 发布到主题（发给该主题的**其他**订阅者，不含自己）。
        //
        // ⚠️ uWS 的 WebSocket::publish() 要求**发布者自己也订阅了该主题**：
        //    如果这个连接从没 subscribe 过，uWS 内部的 subscriber 是 nullptr，
        //    publish() 会直接 return false —— 消息**不会送达任何人**。
        //
        //    所以这里先确保自己订阅了（subscribe 幂等，且 uWS 允许
        //    「订阅了但收不到自己的消息」这种语义）。
        //
        // 返回 true = 消息已入 uWS 的投递队列（不代表已送达）。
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
        // ---- 子协议协商（RFC 6455 §4.1 / §4.2.2）----
        //
        // 客户端在握手时通过 `Sec-WebSocket-Protocol` 发送**候选列表**：
        //
        //   Sec-WebSocket-Protocol: chat, superchat
        //
        // 服务端必须从候选列表里**选一个**（按服务端偏好顺序），
        // 并在响应里回：
        //
        //   Sec-WebSocket-Protocol: chat
        //
        // 选了之后，客户端会认为这个协议在整条连接上生效。
        //
        // 支持三种配置方式（可以同时用）：
        //
        // 1) subprotocols = {"chat", "superchat"}
        //    首选顺序 = 列表顺序。客户端发了其中之一就选它。
        //    客户端一个都没发（或者发的都不匹配）-> 拒绝握手（400）。
        //
        // 2) on_negotiate = [](std::string_view offered, std::string& selected)
        //    客户端的候选列表（逗号分隔的原始字符串）传进来，
        //    选中的协议写回 selected。返回 false 表示拒绝。
        //    可以在这里做「动态」选择（比如按负载均衡选后端）。
        //
        // 3) 都不配 -> 不做子协议协商（响应里不带该头）。
        //
        // ⚠️ 每个成员都有显式默认初始化（= {}）——
        //    这样 Behavior 就不是聚合类型了，用户**不能**再用
        //    `Behavior{fn1, fn2}` 这种位置初始化（顺序容易搞错）。
        //    必须写 `Behavior{.on_message = fn}` 这种具名初始化。
        //
        //    为什么要这么做？
        //      * 位置初始化对 9 个回调来说极易写错顺序
        //        （编译器只报 -Wmissing-field-initializers，不报错）
        //      * 具名初始化自解释，加字段也不会打乱已有代码
        //      * 顺带把那个 96 条的 -Wmissing-field-initializers 警告消掉
        std::vector<std::string> subprotocols = {};

        // 自定义选择逻辑（可选）。offered 是客户端原始的候选列表字符串。
        std::function<bool(std::string_view offered, std::string& selected)>
            on_negotiate = {};

        // 连接建立
        std::function<void(Conn&)> on_open = {};
        // 收到消息（is_text 表示是文本帧）
        //
        // 注意：这里用的是 `bool`，而客户端（WsMessage）用的是 `MsgType` ——
        // 两套词汇。新的代码建议用 `on_message_typed`（下面），
        // 它和客户端的 MsgType 一致。
        //
        // on_message 和 on_message_typed **可以同时设**，
        // 两个都会被调用（on_message 先）。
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
    // ws 路由和 http 路由是两套体系：ws 用 app_->ws()。
    // 注意升级请求会先走 http 的 upgrade 回调，再交给 ws 上下文。
    void route(std::string pattern, Behavior behavior) {
        // uWS 的 ws 行为对象
        //
        // 注意用的是 **Packed**（打包类型）——
        // 连接元信息要跟着 socket 走，不能存在服务器级变量里。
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
            //
            // 这些是**这次连接**的信息，不是服务器的。
            // 装进 Packed 里跟着 socket 走 —— 后面 open/message/close
            // 都能拿到正确的值（不会串到别的连接）。
            Packed ud;
            ud.path = std::string(req->getUrl());
            ud.query = std::string(req->getQuery());

            std::string_view key = req->getHeader("sec-websocket-key");
            std::string_view proto = req->getHeader("sec-websocket-protocol");
            std::string_view ext = req->getHeader("sec-websocket-extensions");

            // ---- 子协议协商（RFC 6455 §4.1）----
            //
            // 客户端发来的是「候选列表」（逗号分隔）。
            // 服务端必须从中选一个回写，否则握手无效。
            //
            // 注意 uWS 的 upgrade() 会把传入字符串的**第一个逗号前部分**
            // 原样写进 Sec-WebSocket-Protocol 响应头，所以这里要传
            // 「选中的那一个」，而不是整个列表。
            std::string selected;
            if (!self->negotiate_subprotocol(behavior, proto, selected)) {
                // 协商失败 -> 拒绝升级
                //
                // ⚠️ 用统一的 detail::write_error_envelope()，
                //    和服务端其它错误路径的 envelope 格式保持一致。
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
                    // 鉴权失败 -> 拒绝升级
                    // 必须自己响应，否则 uWS 会因为「handler 返回但没响应」而 terminate
                    detail::write_error_envelope(
                        res, 401,
                        Err::unauthorized("UNAUTHORIZED", "unauthorized"));
                    return;
                }
            }

            // ---- 执行真正的升级 ----
            //
            // 注意：一旦提供了自定义 upgrade 回调，
            // **必须自己调用 res->upgrade()**，uWS 不会再兜底。
            // （uWS 只在「没有提供 upgrade 回调」时才自动升级。）
            //
            // 注意：upgrade() 会使 res 失效（socket 可能换位置），
            // 所以调用后不要再碰 res。
            //
            // ⚠️ 参数求值顺序：
            //    upgrade() 的第一个参数是 `UserData&&`，内部会 move 走 ud。
            //    C++17 起函数实参求值顺序仍是**不确定序**（indeterminately
            //    sequenced），所以**不能**写成
            //        res->upgrade(std::move(ud), key, ud.protocol, ext, ctx);
            //    —— `ud.protocol` 可能在 ud 被 move 之后才被读取
            //       （use-after-move，读到空串 / 悬垂引用）。
            //    正确做法：先把要用到的字符串**复制**到独立变量，
            //    再 move ud。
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
    // 注意：这些 setter 里的**范围检查**很重要。
    // uWS 的字段类型是固定的（unsigned int / unsigned short），
    // 直接强转会把超范围的值**静默截断**：
    //   * max_payload(-1)      -> 4294967295（4GB！几乎必然被拒）
    //   * idle_timeout(-1)     -> 65535（65535 秒 ≈ 18 小时）
    //   * idle_timeout(70000)  -> 4464（用户预期 70000 秒，实际只有 4464）
    //   * max_lifetime(-1)     -> 65535（分钟 ≈ 45 天）
    // 负值几乎肯定是调用方的 bug —— 直接**钳到 0**（表示「不限制」）
    // 比静默绕回到一个巨大的值安全得多。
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
    // ⚠️ **线程模型（重要）**：
    //
    //   WebSocket::send() 直接操作 socket 的 cork 缓冲和 uSockets 的
    //   写队列 —— **不是线程安全的**，必须在 uWS 的事件循环线程上调用。
    //
    //   所以：
    //     * broadcast() / close_all() —— **只能在 ws 回调里调用**
    //       （也就是 uWS 的事件循环线程上）。
    //       从别的线程调用 = 数据竞争 = 可能写坏帧 / 崩溃。
    //
    //     * publish_topic() —— **可以从任意线程调用**，
    //       因为它走 uWS 的 TopicTree（App::publish），
    //       消息进队列后由 uWS 在自己的线程里投递。
    //
    //   跨线程要「广播给所有连接」时，正确做法是：
    //       1) 让每个客户端 subscribe 一个内部主题（比如 "__broadcast__"）
    //       2) 跨线程用 publish_topic("__broadcast__", msg)
    //
    // **锁的边界很关键**：
    //   先在锁内把连接**快照**出来，再在锁外发送。
    //   如果在锁内直接 send，可能出现死锁 ——
    //   uWS 的 send 失败时可能同步触发 close 回调，
    //   而 close 回调又会去拿同一把锁（mtx_）-> 自死锁。
    //
    [[nodiscard]] size_t connection_count() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return conns_.size();
    }

    // 广播给所有连接（返回成功发送的个数）
    //
    // ⚠️ 只能在 uWS 的事件循环线程上调用（见上面的线程模型说明）。
    [[nodiscard]] size_t broadcast_text(std::string_view msg) {
        return broadcast(msg, MsgType::text);
    }

    [[nodiscard]] size_t broadcast_binary(std::string_view msg) {
        return broadcast(msg, MsgType::binary);
    }

    [[nodiscard]] size_t broadcast(std::string_view msg, MsgType type) {
        // ---- 1) 锁内快照 ----
        std::vector<UwsSocket*> socks;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            socks.reserve(conns_.size());
            for (auto& [id, entry] : conns_) {
                if (entry.alive) socks.push_back(entry.sock);
            }
        }

        // ---- 2) 锁外发送 ----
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
    // ⚠️ 只能在 uWS 的事件循环线程上调用（WebSocket::end() 不是线程安全的）。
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
    // ⚠️ 线程安全的唯一正确姿势是走 uWS 的 TopicTree：
    //
    //   * WebSocket::publish() —— **不安全**：
    //       1) 它要求发布者**自己订阅了该主题**，
    //          否则 `webSocketData->subscriber == nullptr` -> 直接 return false，
    //          消息**根本不会送达**任何订阅者。
    //       2) 它直接改 TopicTree 的内部容器，不是线程安全的。
    //
    //   * App::publish() —— 安全：
    //       sender 传 nullptr（无条件发布），
    //       消息进 TopicTree 的 outgoingMessages 队列，
    //       由 uWS 在自己的事件循环线程里 drain 出去。
    //
    // 所以这里用 Server::app() 拿到底层 App 来 publish。
    //
    // 返回值：**订阅者数量**（0 = 没有订阅者 / 服务器未启动）。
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
    // 连接元信息（路径 / query / 协商结果）不在这里存 ——
    // 它被打包进了 Packed（UserData），跟着 socket 走。
    //
    // 为什么：
    //   upgrade 回调里拿到的 path/query/subprotocol 是**这次连接**的，
    //   但 uWS 的 upgrade -> open 是两个独立事件，
    //   中间可能插入**别的连接的 upgrade**（比如异步 upgrade 模式）。
    //   存在「服务器级变量」里的话，
    //   A 连接的消息会带上 B 连接的路径 —— 经典 bug。
    //
    //   而 UserData 会被 uWS 移动构造到 socket 上，
    //   数据跟 socket 走，天然不会串。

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
    // maxPayload：单条 ws 消息的上限。
    //   16KB 对「聊天」够用，但对「文件/二进制传输」就太小了。
    //   1MB 是个更通用的默认值，超大消息可以自己调大。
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
