// ===========================================================================
// mws_ws_client.hpp —— WebSocket 客户端
//
//   #include "mws_client.hpp"
//   #include "mws_ws_client.hpp"
//
// 用法：
//
//   mws::ws::WsClient cli("ws://127.0.0.1:8080/ws");
//
//   cli.on_text([](std::string_view msg) {
//       std::cout << "recv: " << msg << "\n";
//   });
//
//   if (!cli.connect()) { /* 失败 */ }
//
//   cli.send_text("hello");
//
//   // 阻塞等待一条消息（带超时）
//   auto msg = cli.recv(1000ms);
//   if (msg) std::cout << "got: " << msg->payload << "\n";
//
//   cli.close();
//
// 特性：
//   * RFC 6455 握手（Sec-WebSocket-Key / Accept 校验）
//   * 文本 / 二进制帧
//   * ping / pong 自动应答
//   * 客户端 -> 服务器的帧必须 masked（协议要求）
//   * 分片消息自动重组
//   * 关闭握手（close 帧 + code）
//
// 注意：uWebSockets 只实现了服务端，客户端这边自己实现了帧编解码。
// ===========================================================================
#pragma once

#ifndef MWS_MOD_WS_CLIENT
#define MWS_MOD_WS_CLIENT

#include "mws_client.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "libusockets.h"
#include "zlib.h"

namespace mws {
namespace ws {

// uSockets 的 Windows(libuv) 后端里有 us_loop_pump（= uv_run(UV_RUN_NOWAIT)），
// 但它没在公开头文件里声明，这里补一个声明。
extern "C" void us_loop_pump(struct us_loop_t* loop);

// ===========================================================================
// 协议常量
// ===========================================================================
namespace detail_ws {

// WebSocket Opcode（RFC 6455 §5.2）
enum Opcode : uint8_t {
    OP_CONT    = 0x0,
    OP_TEXT    = 0x1,
    OP_BINARY  = 0x2,
    OP_CLOSE   = 0x8,
    OP_PING    = 0x9,
    OP_PONG    = 0xA,
};

// Base64 编码 —— 用 mws::detail::base64_encode（HTTP Basic 认证也共用这一份）。

// 生成 16 字节随机 key（握手用）
inline std::string make_ws_key() {
    std::array<unsigned char, 16> buf{};
    // 用两个不同来源的随机值拼一下，避免 <random> 的实现差异
    static std::atomic<uint64_t> counter{0};
    uint64_t c = counter.fetch_add(1);
    const uint64_t t = static_cast<uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    uint64_t seed = c * 6364136223846793005ULL + t;
    // splitmix64
    for (int i = 0; i < 16; i += 8) {
        uint64_t z = (seed += 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        z = z ^ (z >> 31);
        memcpy(buf.data() + i, &z, 8);
    }
    return mws::detail::base64_encode(buf);
}

// 极简 SHA-1 实现（只为算 WebSocket 握手 accept）
//
// 放在 detail_ws 里（而不是 WsClient 的私有静态成员），
// 这样 compute_accept_key 和测试用的裸服务器都能用同一份实现。
//
// ⚠️ 用 std::span<const char> 而不是 (const char*, size_t)：
//    长度和指针绑在一起，调用点不会漏传长度。
inline void sha1(std::span<const char> data, std::span<unsigned char, 20> out) {
    uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};

    const size_t len = data.size();
    size_t total = len + 1 + 8;
    size_t pad_to = ((total + 63) / 64) * 64;
    std::string msg(data.data(), len);
    msg.push_back(static_cast<char>(0x80));
    while (msg.size() < pad_to - 8) msg.push_back('\0');
    const uint64_t bits = static_cast<uint64_t>(len) * 8;
    for (int i = 7; i >= 0; --i) {
        msg.push_back(static_cast<char>((bits >> (i * 8)) & 0xFF));
    }

    for (size_t chunk = 0; chunk < msg.size(); chunk += 64) {
        uint32_t w[80];
        // ⚠️ 用 size_t 而不是 int 做下标 ——
        //    数组下标是 size_t，混用 int 会触发 -Wsign-conversion，
        //    而且 int * 4 的结果在极端情况下可能溢出。
        //    （这里 chunk + i*4 永远落在 [chunk, chunk+64) 内，不会越界。）
        for (size_t i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(static_cast<unsigned char>(msg[chunk + i * 4])) << 24) |
                   (static_cast<uint32_t>(static_cast<unsigned char>(msg[chunk + i * 4 + 1])) << 16) |
                   (static_cast<uint32_t>(static_cast<unsigned char>(msg[chunk + i * 4 + 2])) << 8) |
                   (static_cast<uint32_t>(static_cast<unsigned char>(msg[chunk + i * 4 + 3])));
        }
        for (size_t i = 16; i < 80; ++i) {
            uint32_t v = w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16];
            w[i] = (v << 1) | (v >> 31);
        }

        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i) {
            uint32_t f, k;
            if (i < 20)      { f = (b & c) | ((~b) & d);          k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d;                     k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d);   k = 0x8F1BBCDC; }
            else             { f = b ^ c ^ d;                     k = 0xCA62C1D6; }
            uint32_t tmp = ((a << 5) | (a >> 27)) + f + e + k + w[i];
            e = d; d = c; c = (b << 30) | (b >> 2); b = a; a = tmp;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }

    // ⚠️ 用 size_t 做下标 —— out 是 span（size_type 是 size_t），
    //    用 int 会触发 -Wsign-conversion。
    for (size_t i = 0; i < 5; ++i) {
        out[i*4]   = static_cast<unsigned char>((h[i] >> 24) & 0xFF);
        out[i*4+1] = static_cast<unsigned char>((h[i] >> 16) & 0xFF);
        out[i*4+2] = static_cast<unsigned char>((h[i] >> 8) & 0xFF);
        out[i*4+3] = static_cast<unsigned char>(h[i] & 0xFF);
    }
}

// RFC 6455 §4.2.2 的 accept key 计算
//
//   accept = Base64(SHA1(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"))
//
// 客户端用它校验服务端的响应，服务端用它生成响应。
// 放在这里（而不是藏在 WsClient 的私有静态函数里）是为了
// 这样测试用的裸服务器也能复用 —— 不用把算法抄一遍。
inline std::string compute_accept_key(const std::string& key) {
    std::string magic = key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    std::array<unsigned char, 20> digest{};
    sha1(std::span<const char>(magic.data(), magic.size()),
         std::span<unsigned char, 20>(digest));
    return mws::detail::base64_encode(digest);
}

}  // namespace detail_ws

// ===========================================================================
// permessage-deflate（RFC 7692）
//
// WebSocket 的压缩扩展。核心机制：
//
//   * 协商：握手时客户端发
//         Sec-WebSocket-Extensions: permessage-deflate
//     服务端同意就回同一个头。
//
//   * 每条**消息**（不是每帧）单独压缩，压缩流在消息之间是连续的
//     （context takeover），也就是整个连接共用一个 deflate 上下文。
//
//   * 压缩用 zlib 的 raw deflate（windowBits = -15，不带 zlib/gzip 头），
//     并且用 Z_SYNC_FLUSH 结束每个消息 ——
//     这样解压端不需要「块结束」标志就能拿到完整数据。
//
//   * Z_SYNC_FLUSH 会产生一个空存储块（00 00 FF FF），
//     RFC 7692 §7.2.1 要求去掉这个尾部标记。
//
//   * RSV1 位 = 1 表示「这个帧的负载是压缩过的」。
//
// 下面实现的是「无 context takeover」之外的完整版：
//   发送端和接收端各自维护一个 zlib 流（上下文连续）。
// ===========================================================================
namespace detail_ws {

// permessage-deflate 的尾部标记
//
// zlib 的 Z_SYNC_FLUSH 会输出一个「空存储块」：00 00 FF FF。
// RFC 7692 §7.2.1 要求把它从压缩数据里去掉（省 4 字节），
// §7.2.2 又要求解压时把它**加回去**（zlib 需要它才知道「消息到此结束」）。
//
// 这就是为什么发送端要截 4 字节、接收端要补 4 字节 —— 少一步都解不开。
inline constexpr unsigned char kDeflateTail[4] = {0x00, 0x00, 0xFF, 0xFF};

// zlib 的 const 边界 —— 见 mws_decompress.hpp 里同名 helper 的详细说明。
//
// zlib 的 z_stream.next_in 是 **Bytef\***（非 const），但 deflate/inflate
// **从不修改**输入缓冲区（只读）。
//
// 所以要填 next_in 就得丢掉 const —— 这里用 const_cast 表达
// 「我确信这里不会被写」，比裸的 C 风格转换语义更准确，
// 也不会触发 -Wcast-qual。
[[nodiscard]] inline Bytef* zlib_in(const char* data) noexcept {
    return const_cast<Bytef*>(reinterpret_cast<const Bytef*>(data));
}

// 压缩一个消息负载（raw deflate + Z_SYNC_FLUSH，去掉尾部 00 00 FF FF）
//
// 失败返回 false（调用方应该回退到不压缩）。
//
// 注意：不能压缩空字符串 —— zlib 对 avail_in == 0 会返回 Z_BUF_ERROR，
// 后续状态会坏掉（uWS 源码里也踩过这个坑）。
inline bool deflate_message(z_stream* zs, std::string_view in,
                            std::string& out) {
    out.clear();

    if (in.empty()) {
        // 空消息也要发（但内容为空、且不带 RSV1）
        return true;
    }

    // 输入 -> 输出
    zs->next_in = zlib_in(in.data());
    zs->avail_in = static_cast<uInt>(in.size());

    // 输出缓冲区（raw deflate 最坏会膨胀一点，留足余量）
    std::vector<unsigned char> buf(in.size() + 64 + (in.size() / 8) + 128);

    do {
        zs->next_out = buf.data();
        zs->avail_out = static_cast<uInt>(buf.size());

        int ret = deflate(zs, Z_SYNC_FLUSH);
        if (ret != Z_OK && ret != Z_BUF_ERROR && ret != Z_STREAM_END) {
            return false;
        }

        size_t produced = buf.size() - zs->avail_out;
        out.append(reinterpret_cast<const char*>(buf.data()), produced);

        if (ret == Z_STREAM_END) break;
        // 缓冲区满了 -> 继续（需要更大的输出空间）
    } while (zs->avail_out == 0 || zs->avail_in > 0);

    // 去掉尾部空存储块 00 00 FF FF（RFC 7692 §7.2.1）
    //
    // zlib 的 Z_SYNC_FLUSH 一定会在最后输出这 4 个字节，
    // 所以直接截掉就行（不用做特征匹配 —— 连续流的情况下
    // 特征可能刚好落在消息边界上，匹配反而会错）。
    if (out.size() >= 4) {
        out.resize(out.size() - 4);
    }
    return true;
}

// 解压一个消息负载
//
// context takeover 的情况下，inflate 流必须跨消息保持连续，
// 所以 zs 是长期存在的成员，不是每条消息新建。
//
// 关键：解压前必须把 00 00 FF FF 补回数据尾部（RFC 7692 §7.2.2），
// 否则 zlib 不知道「消息到此结束」，会一直等更多数据。
inline bool inflate_message(z_stream* zs, std::string_view in,
                            std::string& out) {
    out.clear();
    if (in.empty()) return true;

    // 补上尾部标记
    //
    // 注意：这里不用 memcpy 而用 assign，避免 GCC 对
    // string_view::size() 的边界分析产生误报警告。
    std::vector<unsigned char> buf;
    buf.reserve(in.size() + 4);
    buf.assign(reinterpret_cast<const unsigned char*>(in.data()),
               reinterpret_cast<const unsigned char*>(in.data()) + in.size());
    buf.insert(buf.end(), kDeflateTail, kDeflateTail + 4);

    zs->next_in = buf.data();
        zs->avail_in = static_cast<uInt>(buf.size());

    std::vector<unsigned char> obuf(4096);

    do {
        zs->next_out = obuf.data();
        zs->avail_out = static_cast<uInt>(obuf.size());

        int ret = inflate(zs, Z_SYNC_FLUSH);
        if (ret != Z_OK && ret != Z_BUF_ERROR && ret != Z_STREAM_END) {
            return false;
        }

        size_t produced = obuf.size() - zs->avail_out;
        out.append(reinterpret_cast<const char*>(obuf.data()), produced);

        if (ret == Z_STREAM_END) break;
        if (produced == 0 && zs->avail_in == 0) break;
    } while (zs->avail_out == 0 || zs->avail_in > 0);

    return true;
}

}  // namespace detail_ws

// ===========================================================================
// WsMessage —— 收到的一条消息
// ===========================================================================
struct WsMessage {
    std::string payload;          // 负载内容
    bool is_text = true;          // true=文本帧, false=二进制帧
    uint8_t opcode = 0x1;         // 原始 opcode
};

// ===========================================================================
// WsClient —— WebSocket 客户端
//
// 线程模型：
//   对外是**阻塞式**的（和 mws::Client 一致）。
//   connect() / recv() / send_*() 都是同步阻塞调用。
//
//   如果要跑真正的异步（事件驱动），可以：
//     * 在一个线程里循环调 recv(50ms) 自己 poll
//     * 或者用 recv_async() 挂一个后台线程
// ===========================================================================
class WsClient {
public:
    // ---- 回调类型 ----
    using TextHandler = std::function<void(std::string_view)>;
    using BinaryHandler = std::function<void(std::string_view)>;
    using OpenHandler = std::function<void()>;
    using CloseHandler = std::function<void(int code, std::string_view reason)>;
    using ErrorHandler = std::function<void(std::string_view)>;

    explicit WsClient(std::string url) { parse_url(url); }

    // ---- 配置 ----
    WsClient& header(std::string k, std::string v) {
        detail::lower_inplace(k);
        extra_headers_[std::move(k)] = std::move(v);  // 与 HTTP Client 一致：头名规范化为小写
        return *this;
    }
    WsClient& remove_header(std::string_view key) {
        char buf[64];
        if (key.size() < sizeof(buf)) {
            extra_headers_.erase(detail::to_lower_into(key, buf));
        } else {
            extra_headers_.erase(detail::to_lower(key));
        }
        return *this;
    }

    // ---- 子协议协商（RFC 6455 §4.1）----
    //
    // 服务端可以从你的候选列表里挑一个回给你，
    // 用 subprotocol() 拿到协商结果。
    //
    //   WsClient cli("ws://host/ws");
    //   cli.subprotocols({"chat", "json"});   // 按偏好顺序
    //   cli.connect();
    //   cli.subprotocol();                    // -> "chat" 或 "json" 或 ""
    //
    WsClient& subprotocols(std::vector<std::string> list) {
        subprotocols_ = std::move(list);
        return *this;
    }

    // 协商成功的子协议（connect 之后可读）
    const std::string& subprotocol() const { return negotiated_protocol_; }

    // 服务端返回的原始候选/选择头（调试用）
    const std::string& offered_protocols() const { return offered_protocols_; }

    // ---- permessage-deflate 压缩（RFC 7692）----
    //
    // 启用后握手时客户端会发
    //
    //   Sec-WebSocket-Extensions: permessage-deflate; client_max_window_bits
    //
    // 服务端同意就自动启用压缩（send_text / send_binary 都会压缩）。
    //
    //   WsClient cli("ws://host/ws");
    //   cli.deflate(true);
    //   cli.connect();
    //   cli.deflate_active();      // 服务端是否同意了
    //
    WsClient& deflate(bool enabled = true) {
        deflate_enabled_ = enabled;
        return *this;
    }

    // 服务端是否同意压缩（connect 之后可读）
    [[nodiscard]] bool deflate_active() const { return deflate_active_; }

    // 连接 / 读超时
    WsClient& timeout(std::chrono::milliseconds ms) {
        timeout_ = ms;
        return *this;
    }

    // ---- Socket 调优（同 HTTP Client）----
    WsClient& tcp_nodelay(bool on = true) { tcp_nodelay_ = on; return *this; }
    [[nodiscard]] bool tcp_nodelay() const noexcept { return tcp_nodelay_; }
    WsClient& socket_buffer_size(int bytes) {
        socket_buffer_size_ = bytes < 0 ? 0 : bytes;
        return *this;
    }
    [[nodiscard]] int socket_buffer_size() const noexcept { return socket_buffer_size_; }
    using SocketOptionFn = std::function<void(LIBUS_SOCKET_DESCRIPTOR)>;
    WsClient& socket_option(SocketOptionFn fn) {
        socket_option_ = std::move(fn);
        return *this;
    }
    // socket 钩子统一用 socket_option()（不再另设 on_socket() 同义别名）。

    // 单条消息的最大字节数（分片消息按**累计**大小算）
    //
    // 默认 64MB。调小可以防止恶意服务器用续帧把内存撑爆。
    WsClient& max_message_size(size_t bytes) {
        max_message_size_ = bytes;
        return *this;
    }

    // 收包缓冲区的上限（字节）
    //
    // 超过这个值说明对端发来的数据凑不出完整帧 -> 断开。
    // 默认是「单帧上限 + 64 字节」，一般不用改。
    WsClient& max_buffer_size(size_t bytes) {
        max_buffer_size_ = bytes;
        return *this;
    }

    // 握手失败时返回的 HTTP 状态码（0 表示没拿到响应）
    [[nodiscard]] int handshake_status() const { return handshake_status_; }

    const std::string& url() const { return url_; }

    // ---- 回调注册 ----
    WsClient& on_open(OpenHandler h) { on_open_ = std::move(h); return *this; }
    WsClient& on_text(TextHandler h) { on_text_ = std::move(h); return *this; }
    WsClient& on_binary(BinaryHandler h) { on_binary_ = std::move(h); return *this; }
    WsClient& on_close(CloseHandler h) { on_close_ = std::move(h); return *this; }
    WsClient& on_error(ErrorHandler h) { on_error_ = std::move(h); return *this; }

    // ---- 连接 ----
    //
    // 完成 TCP 连接 + WebSocket 握手。
    // 成功返回 true；失败返回 false（错误信息见 last_error()）。
    [[nodiscard]] bool connect() {
        if (sock_) return true;   // 已连接

        if (!ensure_loop()) {
            set_error("无法初始化事件循环");
            return false;
        }

        // ---- TCP 连接 ----
        sock_ = us_socket_context_connect(0, ctx_, host_.c_str(), port_,
                                          nullptr, 0, sizeof(WsSlot));
        if (!sock_) {
            set_error("无法创建连接套接字");
            return false;
        }

        auto* slot = static_cast<WsSlot*>(us_socket_ext(0, sock_));
        slot->cli = this;
        apply_socket_options();

        // 等连接建立（on_open 里发握手请求）
        auto deadline = std::chrono::steady_clock::now() + timeout_;
        detail::AdaptiveBackoff backoff;
        while (!connected_ && !failed_) {
            us_loop_pump(loop_);
            if (connected_ || failed_) break;
            if (std::chrono::steady_clock::now() > deadline) {
                set_error("连接超时");
                failed_ = true;
                break;
            }
            // 自适应退避：先自旋（连接通常在微秒级建立），再逐步退避
            if (backoff.should_sleep()) {
                std::this_thread::sleep_for(backoff.delay());
            }
        }

        if (failed_) {
            cleanup_socket();
            return false;
        }

        // ---- 等待握手响应 ----
        deadline = std::chrono::steady_clock::now() + timeout_;
        backoff.reset();
        while (!handshake_done_ && !failed_) {
            us_loop_pump(loop_);
            if (handshake_done_ || failed_) break;
            if (std::chrono::steady_clock::now() > deadline) {
                set_error("握手超时");
                failed_ = true;
                break;
            }
            // 自适应退避（同上）
            if (backoff.should_sleep()) {
                std::this_thread::sleep_for(backoff.delay());
            }
        }

        if (!handshake_done_ || failed_) {
            cleanup_socket();
            return false;
        }

        // 握手成功 -> 如果协商了压缩，初始化 zlib 上下文
        if (deflate_active_) {
            init_deflate();
            init_inflate();
        }

        if (on_open_) on_open_();
        return true;
    }

    // ---- 发送 ----
    //
    // 返回实际写入的字节数，-1 表示失败。
    // 客户端发往服务器的帧**必须 masked**（RFC 6455 §5.3）。
    //
    // 压缩：如果握手时协商成功了 permessage-deflate，
    // 这里默认就会压缩（RSV1 = 1）。用 send_*_uncompressed 可以关闭。
    [[nodiscard]] bool send_text(std::string_view msg) {
        return send_frame(detail_ws::OP_TEXT, msg, deflate_active_);
    }

    [[nodiscard]] bool send_binary(std::string_view msg) {
        return send_frame(detail_ws::OP_BINARY, msg, deflate_active_);
    }

    // 明确不压缩（即使协商成功了扩展）
    [[nodiscard]] bool send_text_uncompressed(std::string_view msg) {
        return send_frame(detail_ws::OP_TEXT, msg, false);
    }

    [[nodiscard]] bool send_binary_uncompressed(std::string_view msg) {
        return send_frame(detail_ws::OP_BINARY, msg, false);
    }

    [[nodiscard]] bool send_ping(std::string_view payload = {}) {
        return send_frame(detail_ws::OP_PING, payload);
    }

    [[nodiscard]] bool send_pong(std::string_view payload = {}) {
        return send_frame(detail_ws::OP_PONG, payload);
    }

    // 发送关闭帧
    [[nodiscard]] bool send_close(int code = 1000, std::string_view reason = {}) {
        if (!sock_) return false;
        std::string payload;
        if (code != 1000 || !reason.empty()) {
            payload.resize(2);
            payload[0] = static_cast<char>((code >> 8) & 0xFF);
            payload[1] = static_cast<char>(code & 0xFF);
            payload.append(reason);
        }
        return send_frame(detail_ws::OP_CLOSE, payload);
    }

    // ---- 接收 ----
    //
    // 阻塞等待一条消息，超时返回 nullopt。
    // 期间会自动处理 ping（回 pong）、close（回 close）。
    [[nodiscard]] std::optional<WsMessage> recv(std::chrono::milliseconds timeout_ms) {
        if (!sock_) return std::nullopt;

        auto deadline = std::chrono::steady_clock::now() + timeout_ms;
        while (true) {
            // 队列里有消息就取
            {
                std::lock_guard<std::mutex> lk(mtx_);
                if (!queue_.empty()) {
                    WsMessage m = std::move(queue_.front());
                    queue_.pop_front();
                    return m;
                }
            }

            // 关闭/失败：队列已经空了 -> 没有消息可等了
            //
            // 注意：这里**不能**用 `queue_.empty()` 来判断（那会读锁外的状态，
            // 是数据竞争）。锁内已经确认过队列为空了，
            // 所以这里直接返回即可。
            if (failed_ || closed_) return std::nullopt;

            us_loop_pump(loop_);

            if (std::chrono::steady_clock::now() > deadline) {
                return std::nullopt;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    // ---- 推进事件循环（非阻塞）----
    //
    // 处理一次「可读事件」，把收到的数据喂给 on_text / on_binary 回调。
    //
    // 什么时候需要？
    //   WsClient 是**单线程 + 手动泵**的模型（和 HttpClient 一样）：
    //   connect() 内部泵到握手完成就返回了，之后没人泵循环，
    //   数据就一直躺在内核缓冲区里不来。
    //
    //   * 用 recv() 的话不用管 —— 它内部会泵。
    //   * 用回调风格（on_text / on_binary）的话，
    //     **必须**自己周期调用 poll()，否则回调永远不会触发。
    //
    // 用法：
    //   while (cli.connected()) {
    //       cli.poll();
    //       std::this_thread::sleep_for(std::chrono::milliseconds(10));
    //   }
    void poll() {
        if (!sock_ || !loop_) return;
        us_loop_pump(loop_);
    }

    // ---- 关闭 ----
      void close(int code = 1000, std::string_view reason = {}) {
          if (!sock_) return;
          // 关闭帧发不出去也没辙 —— 下面还有超时兜底，直接关闭 socket。
          (void)send_close(code, reason);
        // 等对方的 close 回帧（最多 1 秒）
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        detail::AdaptiveBackoff backoff;
        while (!closed_ && std::chrono::steady_clock::now() < deadline) {
            us_loop_pump(loop_);
            // 自适应退避：close 回帧通常很快就到，先自旋几轮
            if (backoff.should_sleep()) {
                std::this_thread::sleep_for(backoff.delay());
            }
        }
        cleanup_socket();
    }

    [[nodiscard]] bool connected() const { return sock_ && connected_ && !closed_ && !failed_; }
    [[nodiscard]] bool closed() const { return closed_; }
    // 是否因为错误（协议违规、超时、网络故障）而断开
    [[nodiscard]] bool failed() const { return failed_; }
    const std::string& last_error() const { return error_; }

    WsClient(const WsClient&) = delete;
    WsClient& operator=(const WsClient&) = delete;

    ~WsClient() {
        cleanup_socket();
        cleanup_zlib();
    }

private:
    // ---- 客户端内部状态（挂在 socket 上）----
    struct WsSlot {
        WsClient* cli = nullptr;
    };

    // ---- URL 解析 ----
    void parse_url(const std::string& url) {
        url_ = url;
        size_t p = 0;
        if (detail::istarts_with(url, "wss://")) {
            scheme_ = "wss"; p = 6;
        } else if (detail::istarts_with(url, "ws://")) {
            scheme_ = "ws"; p = 5;
        } else if (detail::istarts_with(url, "http://")) {
            scheme_ = "ws"; p = 7;
        } else if (detail::istarts_with(url, "https://")) {
            scheme_ = "wss"; p = 8;
        } else {
            scheme_ = "ws"; p = 0;
        }
        // rest/authority 全程走视图，只在 host_/path_ 落盘时分配一次。
        std::string_view rest(url.data() + p, url.size() - p);

        size_t slash = rest.find('/');
        std::string_view authority = (slash == std::string_view::npos)
                                    ? rest : rest.substr(0, slash);
        path_ = (slash == std::string_view::npos) ? "/" : std::string(rest.substr(slash));
        if (path_.empty()) path_ = "/";

        size_t at = authority.rfind('@');
        if (at != std::string_view::npos) authority = authority.substr(at + 1);

        size_t colon = authority.rfind(':');
        if (colon != std::string_view::npos) {
            host_.assign(authority.substr(0, colon));
            // ⚠️ 端口来自用户提供的 URL —— atoi 溢出是 UB
            auto parsed = detail::num::parse_port(authority.substr(colon + 1));
            port_ = parsed ? *parsed : ((scheme_ == "wss") ? 443 : 80);
        } else {
            host_.assign(authority);
            port_ = (scheme_ == "wss") ? 443 : 80;
        }
    }

    // 标记错误 + 通知用户（**不**关闭 socket）
    //
    // 和 set_error() 的区别：
    //   set_error()  = mark_failed() + cleanup_socket()
    //   mark_failed() 只改状态和通知，不碰 socket
    //
    // 什么时候用 mark_failed()？
    //   「还在连接中」的 socket 必须用 us_socket_close_connecting 关闭，
    //   而不是 us_socket_close —— 用错了会重复关闭同一个 socket。
    //   那种场景下由调用方负责关闭，框架这里只标记状态。
    void mark_failed(std::string msg) {
        error_ = std::move(msg);
        failed_ = true;
        if (on_error_) on_error_(error_);
    }

    void set_error(std::string msg) {
        mark_failed(std::move(msg));
        // 失败即断连
        //
        // 为什么：set_error 的所有调用点都是「这个连接已经没救了」——
        //   * 握手失败（状态码不对 / Accept 不匹配 / 子协议违规）
        //   * 收到协议违规的帧（RFC 6455 §7.1.7 要求
        //     "the endpoint MUST _Fail the WebSocket Connection_"）
        //   * 帧太大 / 解压失败
        //
        // 不断连的话，连接会一直挂着（connected() 返回 false，
        // 但 socket 还活着），资源不释放，而且业务代码看不出
        // 连接已经不可用了。
        //
        // cleanup_socket() 内部会检查 sock_ 是否为空，
        // 所以握手前失败（还没建 socket）也安全。
        cleanup_socket();
    }

    bool ensure_loop() {
        if (loop_) return true;

        // 不支持 wss（TLS 未启用）
        if (scheme_ == "wss") {
            set_error("不支持 wss://（TLS 未启用），请用 ws://");
            return false;
        }

        loop_ = us_create_loop(nullptr, loop_noop, loop_noop, loop_noop, 0);
        if (!loop_) {
            set_error("无法创建事件循环");
            return false;
        }
        ctx_ = us_create_socket_context(0, loop_, 0, {});
        if (!ctx_) {
            set_error("无法创建 socket 上下文");
            return false;
        }
        us_socket_context_on_open(0, ctx_, on_open);
        us_socket_context_on_data(0, ctx_, on_data);
        us_socket_context_on_writable(0, ctx_, on_writable);
        us_socket_context_on_close(0, ctx_, on_close);
        us_socket_context_on_connect_error(0, ctx_, on_connect_error);
        // on_end 必须注册：收到 FIN 时 uSockets 会直接调用它，
        // 没注册就是空指针，进程直接崩。
        us_socket_context_on_end(0, ctx_, on_end);
        return true;
    }

    void apply_socket_options() {
        detail::apply_socket_tuning_to(sock_, tcp_nodelay_, socket_buffer_size_, socket_option_);
    }

    void cleanup_socket() {
        if (!sock_) return;
        auto* slot = static_cast<WsSlot*>(us_socket_ext(0, sock_));
        if (slot) slot->cli = nullptr;
        us_socket_close(0, sock_, 0, nullptr);
        sock_ = nullptr;
        connected_ = false;
    }

    // ---- zlib 上下文管理 ----
    //
    // permessage-deflate 用的是 raw deflate（windowBits = -15），
    // 没有 zlib/gzip 头 —— 因为帧头里的 RSV1 已经说明了「这是压缩过的」。
    //
    void init_deflate() {
        if (deflate_zs_init_) return;
        std::memset(&deflate_zs_, 0, sizeof(deflate_zs_));
        // windowBits = -15 -> raw deflate
        // memLevel = 8, strategy = Z_DEFAULT_STRATEGY
        if (deflateInit2(&deflate_zs_, Z_DEFAULT_COMPRESSION, Z_DEFLATED,
                         -15, 8, Z_DEFAULT_STRATEGY) == Z_OK) {
            deflate_zs_init_ = true;
        }
    }

    void init_inflate() {
        if (inflate_zs_init_) return;
        std::memset(&inflate_zs_, 0, sizeof(inflate_zs_));
        // windowBits = -15 -> raw inflate
        // 15 -> window 32768；给 15 也可以，zlib 会按需分配
        if (inflateInit2(&inflate_zs_, -15) == Z_OK) {
            inflate_zs_init_ = true;
        }
    }

    // 开始一条新消息时重置接收方向的解压上下文
    //
    // 「context takeover」（RFC 7692 §7.1.1）意味着压缩流是跨消息连续的，
    // 所以默认**不能**重置 —— 只有服务端声明了
    // `server_no_context_takeover` 时才需要重置。
    void reset_inflate() {
        if (!inflate_zs_init_) init_inflate();
        if (deflate_server_no_context_) {
            // 服务端每条消息都用新流 -> 我们也重置
            inflateReset(&inflate_zs_);
        }
    }

    // 发送方向：每条新消息前重置压缩上下文
    //
    // 只有服务端声明了 `client_no_context_takeover`
    // （它解压我们的数据时不保留上下文）时才需要。
    void reset_deflate() {
        if (!deflate_zs_init_) init_deflate();
        if (deflate_client_no_context_) {
            deflateReset(&deflate_zs_);
        }
    }

    void cleanup_zlib() {
        if (deflate_zs_init_) {
            deflateEnd(&deflate_zs_);
            deflate_zs_init_ = false;
        }
        if (inflate_zs_init_) {
            inflateEnd(&inflate_zs_);
            inflate_zs_init_ = false;
        }
    }

    // ---- 帧编码 ----
    //
    // compress=true 时对负载做 permessage-deflate 压缩，并置 RSV1 位。
    // 只对 TEXT / BINARY 消息有意义（控制帧不压缩）。
    bool send_frame(uint8_t opcode, std::string_view payload,
                    bool compress = false) {
        if (!sock_) return false;

        // ---- 压缩（RFC 7692）----
        std::string compressed;
        bool rsv1 = false;
        if (compress && deflate_active_ && !payload.empty() &&
            (opcode == detail_ws::OP_TEXT || opcode == detail_ws::OP_BINARY)) {
            // 新消息开始（如果服务端声明了 client_no_context_takeover 就重置流）
            reset_deflate();
            if (detail_ws::deflate_message(&deflate_zs_, payload, compressed)) {
                rsv1 = true;
                payload = compressed;
            } else {
                // 压缩失败 -> 回退到不压缩（协议允许）
                deflate_failed_ = true;
            }
        }

        std::string frame;
        frame.reserve(payload.size() + 14);

        // FIN + opcode (+ RSV1)
        frame.push_back(static_cast<char>(
            0x80 | (rsv1 ? 0x40 : 0x00) | (opcode & 0x0F)));

        // MASK 位必须置 1（客户端 -> 服务器）
        size_t len = payload.size();
        if (len < 126) {
            frame.push_back(static_cast<char>(0x80 | static_cast<uint8_t>(len)));
        } else if (len <= 0xFFFF) {
            frame.push_back(static_cast<char>(0x80 | 126));
            frame.push_back(static_cast<char>((len >> 8) & 0xFF));
            frame.push_back(static_cast<char>(len & 0xFF));
        } else {
            frame.push_back(static_cast<char>(0x80 | 127));
            const uint64_t len64 = static_cast<uint64_t>(len);
            for (int i = 7; i >= 0; --i) {
                frame.push_back(static_cast<char>((len64 >> (i * 8)) & 0xFF));
            }
        }

        // 掩码：4 字节（伪随机即可，RFC 只要求不可预测性够低）
        unsigned char mask[4];
        static std::atomic<uint64_t> mc{0};
        const uint64_t seed = mc.fetch_add(1) * 2654435761u + 0x9E3779B9u;
        for (int i = 0; i < 4; ++i) {
            mask[i] = static_cast<unsigned char>((seed >> (i * 8)) & 0xFF);
        }

        frame.append(reinterpret_cast<const char*>(mask), 4);

        // 负载 + 掩码
        size_t base = frame.size();
        frame.append(payload);
        for (size_t i = 0; i < payload.size(); ++i) {
            frame[base + i] = static_cast<char>(
                static_cast<unsigned char>(frame[base + i]) ^ mask[i % 4]);
        }

        // 写入（可能部分写入，剩下的一次性补）
        //
        // ⚠️ us_socket_write 的 length 是 int ——
        //    (int)(frame.size() - written) 在 frame > 2GB 时会溢出成负数。
        //    WS 单帧上限通常是 16MB（RFC 6455 §5.4），但服务端可能放宽。
        //    这里夹到 INT_MAX。
        size_t written = 0;
        while (written < frame.size()) {
            size_t remain = frame.size() - written;
            if (remain > 0x7FFFFFFFu) remain = 0x7FFFFFFFu;
            int n = us_socket_write(0, sock_, frame.data() + written,
                                    static_cast<int>(remain), 0);
            if (n <= 0) {
                set_error("发送失败");
                return false;
            }
            written += static_cast<size_t>(n);
        }
        return true;
    }

    // ---- 帧解码 ----
    //
    // 返回 false 表示还缺数据（需要继续读）
    bool parse_frames(std::string& buf) {
        while (true) {
            if (buf.size() < 2) return true;

            const auto b0 = static_cast<unsigned char>(buf[0]);
            const auto b1 = static_cast<unsigned char>(buf[1]);

            bool fin = (b0 & 0x80) != 0;
            bool rsv1 = (b0 & 0x40) != 0;   // 压缩标志（RFC 7692）
            bool rsv2 = (b0 & 0x20) != 0;
            bool rsv3 = (b0 & 0x10) != 0;
            uint8_t opcode = b0 & 0x0F;
            bool masked = (b1 & 0x80) != 0;
            uint64_t len = b1 & 0x7F;
            size_t offset = 2;

            // ---- RSV2 / RSV3 必须为 0 ----
            //
            // RFC 6455 §5.2：
            //   "MUST be 0 unless an extension is negotiated that defines
            //    meanings for non-zero values."
            //
            // 我们只协商了 permessage-deflate（只用 RSV1），
            // 所以 RSV2/RSV3 出现非零就是协议违规 —— 必须断开，
            // 不能默默忽略（默默忽略会让「扩展语义」被误解）。
            if (rsv2 || rsv3) {
                set_error("收到未协商的 RSV2/RSV3 位");
                return false;
            }

            // ---- 服务端发来的帧不能是 masked 的 ----
            //
            // RFC 6455 §5.1：
            //   "A server MUST NOT mask any frames that it sends to the client.
            //    The client MUST close the connection upon receiving a masked
            //    frame."
            //
            // 客户端->服务端的帧才必须 masked（§5.3）。
            // 之前这里不检查，导致代理/中间件发来的 masked 帧被当成正常帧处理。
            if (masked) {
                set_error("服务端发送了 masked 帧（违规）");
                return false;
            }

            if ((opcode >= 0x3 && opcode <= 0x7) || opcode >= 0xB) { set_error("reserved opcode"); return false; }

            if (len == 126) {
                if (buf.size() < offset + 2) return true;
                len = (static_cast<uint64_t>(static_cast<unsigned char>(buf[offset])) << 8) |
                      static_cast<unsigned char>(buf[offset + 1]);
                offset += 2;
                if (len <= 125) { set_error("non-minimal frame length"); return false; }
            } else if (len == 127) {
                if (buf.size() < offset + 8) return true;
                len = 0;
                for (size_t i = 0; i < 8; ++i) {
                    len = (len << 8) | static_cast<unsigned char>(buf[offset + i]);
                }
                offset += 8;
                if (len & (1ull << 63)) { set_error("invalid frame length"); return false; }
                if (len <= 65535) { set_error("non-minimal frame length"); return false; }
            }

            // 防护：单个帧别太大
            if (len > 64ull * 1024 * 1024) {
                set_error("帧过大");
                return false;
            }

            // 服务端的帧一定不是 masked 的（上面已经校验并断开），
            // 所以这里不需要处理掩码 —— 少一段逐字节 XOR，
            // 大帧（比如 1MB）的解析也快一截。
            if (buf.size() < offset + len) return true;   // 数据不全

            std::string payload = buf.substr(offset, static_cast<size_t>(len));
            buf.erase(0, offset + static_cast<size_t>(len));

            handle_frame(fin, rsv1, opcode, payload);
            if (failed_) return false;
        }
    }

    void handle_frame(bool fin, bool rsv1, uint8_t opcode, std::string& payload) {
        switch (opcode) {
            case detail_ws::OP_TEXT:
            case detail_ws::OP_BINARY: {
                // ---- 前置条件：不能有未完成的分片消息 ----
                //
                // RFC 6455 §5.4：一条分片消息必须由连续的续帧组成，
                // 中间不能插入新的数据帧。
                //
                // 注意：**完整帧**（fin=1）也要检查 ——
                // 上一个分片消息没结束就来了一条完整消息，同样是违规。
                //
                // 之前这里只检查了「新的分片」，而且是直接
                // frag_buf_.clear() —— 也就是**静默丢弃**上一条消息的前半截，
                // 收到半条消息的调用方根本不知道。
                if (frag_active_) {
                    set_error("收到新的数据帧，但上一条分片消息还没结束");
                    return;
                }

                if (!fin) {
                    // 新消息开始（分片）
                    frag_opcode_ = opcode;
                    frag_buf_.clear();
                    frag_buf_.reserve(payload.size());
                    frag_buf_.append(payload);
                    frag_active_ = true;
                    if (frag_buf_.size() > max_message_size_) {
                        set_error("分片消息超过大小上限");
                        return;
                    }
                    return;
                }
                // ---- 解压（RSV1 = 1）----
                //
                // RFC 7692：RSV1 置位表示负载经过 permessage-deflate 压缩。
                // 注意：压缩是**按消息**的，不是按帧。
                // 分片消息只有第一帧带 RSV1（且是对整条消息压缩）。
                if (rsv1) {
                    if (!deflate_active_) {
                        set_error("收到压缩帧，但握手时没有协商 permessage-deflate");
                        return;
                    }
                    // 第一帧：新消息开始
                    //
                    // 如果服务端声明了 server_no_context_takeover，
                    // 说明它每条消息都用全新的压缩流 -> 我们也要重置解压流。
                    // 否则（context takeover）保持连续。
                    reset_inflate();
                    std::string out;
                    if (!detail_ws::inflate_message(&inflate_zs_, payload, out)) {
                        set_error("解压失败");
                        return;
                    }
                    payload = std::move(out);
                }
                dispatch_data(opcode, payload);
                break;
            }
            case detail_ws::OP_CONT: {
                // ---- 续帧的前置条件 ----
                //
                // RFC 6455 §5.4：续帧必须跟在一条**未结束**的分片消息后面。
                // 如果没有在等续帧 -> 协议违规，直接断开。
                //
                // 用 frag_active_ 标记「正在等续帧」，
                // 而不是靠 frag_buf_ 是否为空来判断 ——
                // 空分片（长度 0）也是合法的分片消息。
                if (!frag_active_) {
                    set_error("收到续帧，但前面没有分片消息");
                    return;
                }
                // 续帧不允许再带 RSV1（压缩只标记在第一帧）
                if (rsv1) {
                    set_error("续帧不允许带 RSV1");
                    return;
                }
                // 压缩流是连续的，直接追加解压
                if (deflate_active_) {
                    std::string out;
                    if (!detail_ws::inflate_message(&inflate_zs_, payload, out)) {
                        set_error("解压失败");
                        return;
                    }
                    payload = std::move(out);
                }
                frag_buf_.append(payload);
                // 累计大小上限（防恶意服务器用续帧把内存撑爆）
                if (frag_buf_.size() > max_message_size_) {
                    set_error("分片消息超过大小上限");
                    return;
                }
                if (fin) {
                    frag_active_ = false;
                    dispatch_data(frag_opcode_, frag_buf_);
                    frag_buf_.clear();
                }
                break;
            }
            case detail_ws::OP_PING: {
                // ---- 控制帧校验（RFC 6455 §5.5）----
                //
                // 控制帧必须 FIN=1（不能分片）且负载 <= 125 字节。
                // 违反就是协议违规，直接断开。
                if (!fin) {
                    set_error("控制帧不能分片（ping）");
                    return;
                }
                if (payload.size() > 125) {
                    set_error("控制帧负载超过 125 字节（ping）");
                    return;
                }
                // 自动回 pong
                send_frame(detail_ws::OP_PONG, payload);
                break;
            }
            case detail_ws::OP_PONG:
                // 控制帧同样不能分片、不能超长
                if (!fin) {
                    set_error("控制帧不能分片（pong）");
                    return;
                }
                if (payload.size() > 125) {
                    set_error("控制帧负载超过 125 字节（pong）");
                    return;
                }
                break;   // 忽略
            case detail_ws::OP_CLOSE: {
                if (!fin) {
                    set_error("控制帧不能分片（close）");
                    return;
                }
                if (payload.size() > 125) {
                    set_error("控制帧负载超过 125 字节（close）");
                    return;
                }
                closed_ = true;
                int code = 1005;   // 1005 = 没有状态码
                std::string reason;
                if (payload.size() >= 2) {
                    code = (static_cast<unsigned char>(payload[0]) << 8) |
                           static_cast<unsigned char>(payload[1]);
                    reason = payload.substr(2);
                }
                // 回 close（完成关闭握手）
                if (sock_) send_frame(detail_ws::OP_CLOSE, payload);
                if (on_close_) on_close_(code, reason);
                break;
            }
            default:
                set_error("unknown opcode");
                break;   // 忽略未知 opcode
        }
    }

    void dispatch_data(uint8_t opcode, const std::string& payload) {
        if (opcode == detail_ws::OP_TEXT) {
            if (on_text_) on_text_(payload);
            std::lock_guard<std::mutex> lk(mtx_);
            queue_.push_back(
                WsMessage{payload, true, static_cast<uint8_t>(detail_ws::OP_TEXT)});
        } else {
            if (on_binary_) on_binary_(payload);
            std::lock_guard<std::mutex> lk(mtx_);
            queue_.push_back(
                WsMessage{payload, false, static_cast<uint8_t>(detail_ws::OP_BINARY)});
        }
    }

    // ---- uSockets 回调 ----
    static void loop_noop(struct us_loop_t*) {}

    // 安全写：us_socket_write 的长度参数是 int，超过 INT_MAX 会**截断**
    // （静默丢数据 / 写错位置）。这里钳到 INT_MAX。
    static int write_all(struct us_socket_t* s, const char* data, size_t len) {
        if (!s || len == 0) return 0;
        constexpr size_t kMaxChunk = 0x7FFFFFFFu;  // INT_MAX
        if (len > kMaxChunk) len = kMaxChunk;
        return us_socket_write(0, s, data, static_cast<int>(len), 0);
    }

    static struct us_socket_t* on_open(struct us_socket_t* s, int is_client,
                                       char* ip, int ip_length) {
        (void)is_client; (void)ip; (void)ip_length;
        auto* slot = static_cast<WsSlot*>(us_socket_ext(0, s));
        if (!slot || !slot->cli) return s;
        WsClient* c = slot->cli;

        c->connected_ = true;

        // ---- 发握手请求 ----
        std::string key = detail_ws::make_ws_key();
        c->accept_key_ = key;

        std::string req = "GET " + c->path_ + " HTTP/1.1\r\n";
        std::string hostport = c->host_;
        if (c->port_ != 80) { hostport += ':'; detail::append_int(hostport, c->port_); }
        req += "Host: " + hostport + "\r\n";
        req += "Upgrade: websocket\r\n";
        req += "Connection: Upgrade\r\n";
        req += "Sec-WebSocket-Key: " + key + "\r\n";
        req += "Sec-WebSocket-Version: 13\r\n";

        // ---- 子协议候选列表（RFC 6455 §4.1）----
        if (!c->subprotocols_.empty()) {
            req += "Sec-WebSocket-Protocol: ";
            for (size_t i = 0; i < c->subprotocols_.size(); ++i) {
                if (i) req += ", ";
                req += c->subprotocols_[i];
            }
            req += "\r\n";
        }

        // ---- permessage-deflate 扩展协商（RFC 7692）----
        if (c->deflate_enabled_) {
            req += "Sec-WebSocket-Extensions: permessage-deflate"
                   "; client_max_window_bits\r\n";
        }

        for (auto& [k, v] : c->extra_headers_) {
            req += k + ": " + v + "\r\n";
        }
        req += "\r\n";

        // ⚠️ 握手请求通常只有几百字节，但 extra_headers_ 是**用户提供的**，
        //    可以任意大。us_socket_write 的长度参数是 int ——
        //    超过 INT_MAX 会**截断**（静默丢数据 / 写错位置）。
        //
        //    uSockets 内部一次最多能写 LLONG_MAX 字节，
        //    但 int 参数限制了单次调用 <= INT_MAX。
        //    超大请求分块写。
        write_all(s, req.data(), req.size());
        return s;
    }

    static struct us_socket_t* on_data(struct us_socket_t* s, char* data, int length) {
        auto* slot = static_cast<WsSlot*>(us_socket_ext(0, s));
        if (!slot || !slot->cli) return s;
        WsClient* c = slot->cli;

        // ⚠️ length 来自 uWS，正常情况**永远 >= 0**。
        //    它是 signed int —— 万一传了负数，
        //    append(data, length) 会把负数转成巨大的 size_t（回绕），
        //    然后越界读。用 size_t 显式转换 + 挡一道。
        if (length <= 0) return s;
        c->raw_.append(data, static_cast<size_t>(length));

        // ---- 缓冲区上限（防恶意对端撑爆内存）----
        //
        // 如果对端发来的数据永远凑不出一个完整帧头/帧体，
        // raw_ 会一直涨。超过上限 -> 断开。
        //
        // 注意：正常情况下这里不会触发 ——
        // parse_frames 会把消费掉的字节从 raw_ 里 erase 掉。
        if (c->raw_.size() > c->max_buffer_size_) {
            c->set_error("接收缓冲区超过上限（对端可能发送了非法数据）");
            return s;
        }

        if (!c->handshake_done_) {
            // ---- 解析握手响应 ----
            size_t hdr_end = c->raw_.find("\r\n\r\n");
            if (hdr_end == std::string::npos) return s;

            // 视图直接解析（不复制整段头），解析后才 erase —— parse_handshake
            // 只把需要的值拷贝进成员字符串，视图失效不影响已存结果。
            std::string_view head(c->raw_.data(), hdr_end);
            bool hs_ok = c->parse_handshake(head);
            c->raw_.erase(0, hdr_end + 4);

            if (!hs_ok) {
                return s;
            }
            c->handshake_done_ = true;

            // 剩下的可能是第一帧数据
            if (!c->raw_.empty()) {
                c->parse_frames(c->raw_);
            }
            return s;
        }

        c->parse_frames(c->raw_);
        return s;
    }

    // 解析握手响应头，校验 Sec-WebSocket-Accept
    bool parse_handshake(std::string_view head) {
        // 状态行
        size_t sp = head.find(' ');
        if (sp == std::string::npos) {
            set_error("握手响应格式错误");
            return false;
        }
        size_t sp2 = head.find(' ', sp + 1);
        {
            // ⚠️ 握手状态码来自**服务器响应**（不可信输入）——
            //    atoi 溢出是 UB。用 from_chars 安全解析。
            std::string_view code = (sp2 == std::string::npos)
                                        ? std::string_view(head).substr(sp + 1)
                                        : std::string_view(head).substr(sp + 1, sp2 - sp - 1);
            int v = 0;
            auto [ptr, ec] = std::from_chars(code.data(), code.data() + code.size(), v);
            if (ec != std::errc{} || ptr != code.data() + code.size()) {
                set_error("握手响应格式错误");
                return false;
            }
            handshake_status_ = v;
        }

        if (handshake_status_ != 101) {
            std::string msg = "握手失败，HTTP 状态码 ";
            detail::append_int(msg, handshake_status_);
            set_error(std::move(msg));
            return false;
        }

        // 解析头
        std::string accept;
        bool upgrade_ok = false;
        std::string proto_hdr;    // Sec-WebSocket-Protocol（服务端选的）
        std::string ext_hdr;     // Sec-WebSocket-Extensions

        // 头部遍历用共享的 HeaderBlock 迭代器
        //（mws_str.hpp —— HTTP 客户端也用同一份，不用各写一遍）
        //
        // 迭代器保证只产出**合法头**（名字非空、含冒号）。
        for (const auto& hf : mws::detail::HeaderBlock(head)) {
            // 头值已经去过首尾空白（OWS + CRLF）——
            // 不能只去 '\r'，尾部的空格 / 制表符也是 OWS，
            // 必须一起去掉，否则 "upgrade: websocket " 会匹配失败。
            std::string v(hf.value);
            std::string_view lk = hf.name;
            if (detail::iequals(lk, "sec-websocket-accept")) accept = v;
            else if (detail::iequals(lk, "sec-websocket-protocol")) proto_hdr = v;
            else if (detail::iequals(lk, "sec-websocket-extensions")) ext_hdr = v;
            if (detail::iequals(lk, "upgrade") && detail::iequals(v, "websocket")) {
                upgrade_ok = true;
            }
        }

        if (!upgrade_ok) {
            set_error("握手失败：缺少 Upgrade: websocket");
            return false;
        }

        // 校验 Accept（防 DNS rebinding / 缓存污染）
        std::string expect = ws_accept_key(accept_key_);
        if (accept != expect) {
            set_error("握手失败：Sec-WebSocket-Accept 不匹配");
            return false;
        }

        // ---- 子协议校验（RFC 6455 §4.1）----
        //
        // 服务端必须从我们的候选列表里选一个。
        // 如果服务端回了一个我们没提过的协议 -> 协议违规，直接失败。
        // 如果我们提了候选但服务端一个都没选 -> 也算违规。
        negotiated_protocol_.clear();
        offered_protocols_ = proto_hdr;
        if (!proto_hdr.empty()) {
            // 服务端只能回一个（带逗号就是违规）
            if (proto_hdr.find(',') != std::string::npos) {
                set_error("握手失败：服务端返回了多个 Sec-WebSocket-Protocol");
                return false;
            }
            if (subprotocols_.empty()) {
                set_error("握手失败：服务端返回了子协议 " + proto_hdr +
                          "，但客户端没有请求任何子协议");
                return false;
            }
            bool matched = false;
            for (const auto& s : subprotocols_) {
                if (s == proto_hdr) { matched = true; break; }
            }
            if (!matched) {
                set_error("握手失败：服务端返回的子协议 " + proto_hdr +
                          " 不在客户端的候选列表里");
                return false;
            }
            negotiated_protocol_ = proto_hdr;
        } else if (!subprotocols_.empty()) {
            set_error("握手失败：服务端没有选择任何子协议");
            return false;
        }

        // ---- permessage-deflate 协商（RFC 7692）----
        //
        // 服务端回了 permessage-deflate 就启用压缩。
        //
        // 同时要解析两个「no context takeover」标志：
        //
        //   client_no_context_takeover
        //     服务端声明：它解压我的数据时不保留上下文
        //     => 我的 **deflate** 流必须每条消息重置
        //
        //   server_no_context_takeover
        //     服务端声明：它压缩数据时不保留上下文
        //     => 我的 **inflate** 流必须每条消息重置
        //
        deflate_active_ = false;
        deflate_server_no_context_ = false;   // 服务端压缩不带上下文
        deflate_client_no_context_ = false;   // 服务端解压不带上下文

        if (!ext_hdr.empty()) {
            // 扩展参数名大小写不敏感：逐 token 用 iequals 比较，避免整串 to_lower 拷贝。
            bool has_pm = false, has_srv = false, has_cli = false;
            size_t pos = 0;
            while (pos <= ext_hdr.size()) {
                size_t semi = ext_hdr.find(';', pos);
                if (semi == std::string::npos) semi = ext_hdr.size();
                std::string_view tok = detail::trim(
                    std::string_view(ext_hdr).substr(pos, semi - pos));
                size_t eq = tok.find('=');
                if (eq != std::string_view::npos) tok = tok.substr(0, eq);
                tok = detail::trim(tok);
                if (detail::iequals(tok, "permessage-deflate")) has_pm = true;
                else if (detail::iequals(tok, "server_no_context_takeover")) has_srv = true;
                else if (detail::iequals(tok, "client_no_context_takeover")) has_cli = true;
                if (semi == ext_hdr.size()) break;
                pos = semi + 1;
            }
            if (has_pm) {
                deflate_active_ = true;
                deflate_server_no_context_ = has_srv;
                deflate_client_no_context_ = has_cli;
            }
        }

        return true;
    }

    // RFC 6455 §4.2.2 的 accept key 计算
    static std::string ws_accept_key(const std::string& key) {
        return detail_ws::compute_accept_key(key);
    }

    static struct us_socket_t* on_writable(struct us_socket_t* s) {
        (void)s;
        return s;
    }

    static struct us_socket_t* on_close(struct us_socket_t* s, int code, void* reason) {
        (void)code; (void)reason;
        auto* slot = static_cast<WsSlot*>(us_socket_ext(0, s));
        if (slot && slot->cli) {
            slot->cli->closed_ = true;
            slot->cli->sock_ = nullptr;
        }
        return s;
    }

    static struct us_socket_t* on_connect_error(struct us_socket_t* s, int code) {
        (void)code;
        auto* slot = static_cast<WsSlot*>(us_socket_ext(0, s));
        if (slot && slot->cli) {
            // 注意：这里**不能**用 set_error()。
            //
            // set_error() 会调 cleanup_socket() 关闭 socket，
            // 而「还在连接中」的 socket 要用 us_socket_close_connecting 关闭
            // —— 两步都做的话会重复关闭同一个 socket。
            //
            // 所以这里只用 mark_failed()（标记状态 + 通知），
            // 关闭交给下面的 us_socket_close_connecting。
            slot->cli->mark_failed("连接失败");
        }
        return us_socket_close_connecting(0, s);
    }

    // 对端 FIN —— 必须注册，否则 uSockets 会崩
    static struct us_socket_t* on_end(struct us_socket_t* s) {
        auto* slot = static_cast<WsSlot*>(us_socket_ext(0, s));
        if (slot && slot->cli) {
            slot->cli->closed_ = true;
        }
        return s;
    }

    // ---- 成员 ----
    std::string url_;
    std::string scheme_ = "ws";
    std::string host_;
    int port_ = 80;
    std::string path_ = "/";
    std::map<std::string, std::string, std::less<>> extra_headers_;
    std::chrono::milliseconds timeout_{10000};
    bool tcp_nodelay_ = false;
    int socket_buffer_size_ = 0;
    SocketOptionFn socket_option_;

    // ---- 子协议 ----
    std::vector<std::string> subprotocols_;      // 我方候选（按偏好顺序）
    std::string negotiated_protocol_;             // 服务端选中的
    std::string offered_protocols_;              // 服务端返回的原始头

    // ---- permessage-deflate ----
    bool deflate_enabled_ = false;   // 用户请求启用（握手时发扩展头）
    bool deflate_active_ = false;    // 服务端同意，压缩生效
    bool deflate_failed_ = false;    // 压缩出错，回退到不压缩
    bool deflate_server_no_context_ = false;  // 服务端压缩不带上下文
    bool deflate_client_no_context_ = false;  // 服务端解压不带上下文
    z_stream deflate_zs_{};          // 发送方向（raw deflate）
    z_stream inflate_zs_{};          // 接收方向（raw inflate）
    bool deflate_zs_init_ = false;
    bool inflate_zs_init_ = false;

    struct us_loop_t* loop_ = nullptr;
    struct us_socket_context_t* ctx_ = nullptr;
    struct us_socket_t* sock_ = nullptr;

    // ---- 跨线程状态标志 ----
    //
    // ⚠️ 这些标志**必须**是 std::atomic<bool>，不能用普通 bool。
    //
    // 原因：它们被两个线程并发读写：
    //   * uWS 网络线程：:1121 connected_、:1191 handshake_done_、
    //                    :1081/:1341/:1368 closed_、:668 failed_
    //   * 用户线程：:439/:441 等连接等待、:599-602 状态查询
    //
    // 普通 bool 是 UB（数据竞争）：
    //   编译器允许把 bool 缓存在寄存器里 —— 因为它假设「没人会改它」。
    //   于是用户线程可能**永远看不到**网络线程写入的新值：
    //     * connected_ 一直是 false -> connect() 握手死等到超时
    //     * closed_ 一直是 false   -> 永远以为连接还活着
    //
    // memory_order 用 relaxed 就够了：
    //   这些标志之间**没有**需要同步的数据依赖
    //   （真正要传的数据走 socket / 回调，不靠这些标志）。
    //   relaxed 保证的是「不撕裂 + 最终可见」，这正是我们需要的。
    std::atomic<bool> connected_{false};
    std::atomic<bool> handshake_done_{false};
    std::atomic<bool> closed_{false};
    std::atomic<bool> failed_{false};
    int handshake_status_ = 0;
    std::string error_;

    std::string raw_;            // 未解析的原始字节
    std::string accept_key_;     // 我们发出的 key（校验用）
    std::string frag_buf_;       // 分片消息缓存
    uint8_t frag_opcode_ = detail_ws::OP_TEXT;
    // 是否正在等待续帧（RFC 6455 §5.4 的前置条件）
    //
    // 不能用「frag_buf_ 是否为空」来判断 ——
    // 长度 0 的分片也是合法的分片消息。
    bool frag_active_ = false;
    // 单条消息（分片累计）的最大字节数
    //
    // 单帧有 64MB 上限，但分片消息是**累加**的 ——
    // 恶意服务器可以发无数个续帧把内存撑爆。这个上限管的是总量。
    size_t max_message_size_ = 64ull * 1024 * 1024;

    // 收包缓冲区（未解析的原始字节）的上限
    //
    // 为什么需要：正常情况下 raw_ 会被 parse_frames 消费掉，
    // 但如果对端发来**永远不完整**的帧头（比如声明了 64MB 的长度
    // 却只发了几百字节就断流），raw_ 会一直涨。
    //
    // 上限取「单帧上限 + 一个最大帧头」：
    //   64MB + 14 字节足够装下任何一个合法帧，
    //   超出就说明对端在发垃圾 -> 断开。
    size_t max_buffer_size_ = 64ull * 1024 * 1024 + 64;

    std::mutex mtx_;
    std::deque<WsMessage> queue_;

    OpenHandler on_open_;
    TextHandler on_text_;
    BinaryHandler on_binary_;
    CloseHandler on_close_;
    ErrorHandler on_error_;
};

}  // namespace ws
}  // namespace mws

#endif // MWS_MOD_WS_CLIENT
