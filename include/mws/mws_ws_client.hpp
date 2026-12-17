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
// 特性：RFC 6455 握手（Key / Accept 校验）、文本/二进制帧、ping/pong
// 自动应答、客户端帧 masking、分片消息重组、关闭握手。
//
// uWebSockets 只有服务端，客户端帧编解码是自己实现的。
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

// uSockets 的 Windows(libuv) 后端有 us_loop_pump（= uv_run(UV_RUN_NOWAIT)），
// 但没有在公开头文件里声明，这里补一个。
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

// Base64 编码用 mws::detail::base64_encode（HTTP Basic 认证也共用这一份）。

// 生成 16 字节随机 key（握手用）
inline std::string make_ws_key() {
    std::array<unsigned char, 16> buf{};
    // 时间 + 计数器做种子，避免 <random> 的实现差异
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

// 极简 SHA-1（只为算 WebSocket 握手 accept）
//
// 放在 detail_ws 里，测试用的裸服务器也能复用。
// 用 std::span 而不是 (const char*, size_t)：长度和指针绑定，
// 调用点不会漏传长度。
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
        // 下标用 size_t（与数组下标类型一致，避免 -Wsign-conversion）。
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

    // 下标用 size_t（out 是 span，size_type 是 size_t）。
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
// 客户端用它校验响应，服务端用它生成响应。放在这里让测试用的裸服务器
// 也能复用。
inline std::string compute_accept_key(std::string_view key) {
    std::string magic = std::string(key) + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    std::array<unsigned char, 20> digest{};
    sha1(std::span<const char>(magic.data(), magic.size()),
         std::span<unsigned char, 20>(digest));
    return mws::detail::base64_encode(digest);
}

}  // namespace detail_ws

// ===========================================================================
// permessage-deflate（RFC 7692）
//
// 核心机制：
//
//   * 协商：客户端在握手里发 Sec-WebSocket-Extensions: permessage-deflate，
//     服务端同意就回同一个头。
//   * 每条**消息**（不是每帧）单独压缩，压缩流在消息之间连续
//     （context takeover），整个连接共用一个 deflate 上下文。
//   * 用 raw deflate（windowBits = -15，无 zlib/gzip 头），
//     每条消息以 Z_SYNC_FLUSH 结束，解压端无需「块结束」标志即可拿到数据。
//   * Z_SYNC_FLUSH 产生的空存储块（00 00 FF FF）按 RFC 7692 §7.2.1 去掉。
//   * RSV1 = 1 表示该帧负载压缩过。
// ===========================================================================
namespace detail_ws {

// permessage-deflate 的尾部标记
//
// Z_SYNC_FLUSH 输出空存储块 00 00 FF FF：RFC 7692 §7.2.1 要求发送时去掉，
// §7.2.2 要求解压时加回去（zlib 需要它才知道消息结束）。
inline constexpr unsigned char kDeflateTail[4] = {0x00, 0x00, 0xFF, 0xFF};

// 压缩/解压的临时缓冲：热路径复用，避免每帧分配。
struct CodecBuffers {
    std::vector<unsigned char> input;
    std::vector<unsigned char> output;
};


// 压缩一条消息负载（raw deflate + Z_SYNC_FLUSH，去掉尾部标记）。
// 失败返回 false（调用方应回退到不压缩）。
//
// 不压缩空字符串：zlib 对 avail_in == 0 返回 Z_BUF_ERROR，会弄坏后续状态。
inline bool deflate_message(z_stream* zs, std::string_view in,
                            std::string& out, CodecBuffers* buffers = nullptr) {
    out.clear();

    if (in.empty()) {
        return true;
    }

    // 输入 -> 输出
    zs->next_in = detail::codec::zlib_in(in.data());
    zs->avail_in = static_cast<uInt>(in.size());

    // 输出缓冲区（raw deflate 最坏会膨胀一点，留足余量）
    std::vector<unsigned char> local;
    auto& buf = buffers ? buffers->output : local;
    buf.assign(in.size() + 64 + (in.size() / 8) + 128, 0);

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
        // 缓冲区满了 -> 扩容后继续
        if (zs->avail_out == 0) buf.resize(buf.size() * 2);
    } while (zs->avail_out == 0 || zs->avail_in > 0);

    // 去掉尾部空存储块 00 00 FF FF（RFC 7692 §7.2.1）。
    // Z_SYNC_FLUSH 一定在最后输出这 4 字节，直接截掉即可；
    // 连续流下做特征匹配反而可能在消息边界误判。
    if (out.size() >= 4) {
        out.resize(out.size() - 4);
    }
    return true;
}

// 解压一条消息负载
//
// context takeover 下 inflate 流跨消息连续，所以 zs 是长期成员。
// 解压前必须把 00 00 FF FF 补回尾部（RFC 7692 §7.2.2），
// 否则 zlib 不知道消息结束、会一直等数据。
inline bool inflate_message(z_stream* zs, std::string_view in,
                            std::string& out, CodecBuffers* buffers = nullptr,
                            size_t max_output = std::numeric_limits<size_t>::max()) {
    out.clear();
    if (in.empty()) return true;

    // 补上尾部标记（复用输入缓冲，不每帧分配）。
    std::vector<unsigned char> local;
    auto& buf = buffers ? buffers->input : local;
    buf.assign(reinterpret_cast<const unsigned char*>(in.data()),
               reinterpret_cast<const unsigned char*>(in.data()) + in.size());
    buf.insert(buf.end(), kDeflateTail, kDeflateTail + 4);

    zs->next_in = buf.data();
    zs->avail_in = static_cast<uInt>(buf.size());

    auto& obuf = buffers ? buffers->output : local;
    if (&obuf == &buf || obuf.size() < 4096) obuf.assign(4096, 0);

    do {
        zs->next_out = obuf.data();
        zs->avail_out = static_cast<uInt>(obuf.size());

        int ret = inflate(zs, Z_SYNC_FLUSH);
        if (ret != Z_OK && ret != Z_BUF_ERROR && ret != Z_STREAM_END) {
            return false;
        }

        size_t produced = obuf.size() - zs->avail_out;
        if (produced > max_output - out.size()) return false;
        out.append(reinterpret_cast<const char*>(obuf.data()), produced);

        if (ret == Z_STREAM_END) break;
        if (produced == 0 && zs->avail_in == 0) break;
        if (zs->avail_out == 0 && &obuf != &buf) {
            // 输出上限也要约束解压缓冲，避免 zip bomb 把内存吃满。
            if (obuf.size() >= max_output) return false;
            obuf.resize(std::min(obuf.size() * 2, max_output));
        }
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
// 线程模型：对外是阻塞式的（与 mws::Client 一致），connect() / recv() /
// send_*() 都是同步阻塞调用。需要事件驱动时，可在自己线程里循环
// 调 recv(50ms) poll。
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
        extra_headers_[std::move(k)] = std::move(v);  // 头名统一小写（与 HTTP Client 一致）
        return *this;
    }
    WsClient& remove_header(std::string_view key) {
        detail::erase_lower_key(extra_headers_, key);
        return *this;
    }

    // ---- 子协议协商（RFC 6455 §4.1）----
    //
    // 服务端从候选列表里挑一个，用 subprotocol() 拿协商结果；
    // 没挑中时为空字符串。
    //
    //   WsClient cli("ws://host/ws");
    //   cli.subprotocols({"chat", "json"});   // 按偏好顺序
    //   cli.connect();
    //   cli.subprotocol();                    // -> "chat" / "json" / ""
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
    // 启用后握手时发
    //   Sec-WebSocket-Extensions: permessage-deflate; client_max_window_bits
    // 服务端同意就自动启用压缩（send_text / send_binary 都会压缩）。
    //
    //   WsClient cli("ws://host/ws");
    //   cli.deflate(true);
    //   cli.connect();
    //   cli.deflate_active();      // 服务端是否同意了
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
    // socket 钩子统一用 socket_option()。

    // 单条消息的最大字节数（分片消息按累计大小算）
    //
    // 默认 64MB。调小可防止恶意服务器用续帧把内存撑爆。
    WsClient& max_message_size(size_t bytes) {
        max_message_size_ = bytes;
        return *this;
    }

    // 收包缓冲区的上限（字节）
    //
    // 超过说明对端发来的数据凑不出完整帧 -> 断开。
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
        std::string conn_host = http::strip_ipv6_brackets(host_);
        sock_ = us_socket_context_connect(0, ctx_, conn_host.c_str(), port_,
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
    // 返回是否成功。-1 语义由 bool 承载。
    // 客户端发往服务器的帧必须 masked（RFC 6455 §5.3）。
    //
    // 协商成功 permessage-deflate 时默认压缩（RSV1 = 1）；
    // send_*_uncompressed 可关闭。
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
        detail::AdaptiveBackoff backoff;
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

            // 关闭/失败：队列已空（锁内确认过） -> 没有消息可等。
            // 不能在锁外再读 queue_.empty()，那是数据竞争。
            if (failed_ || closed_) return std::nullopt;

            us_loop_pump(loop_);

            if (std::chrono::steady_clock::now() > deadline) {
                return std::nullopt;
            }
            // 与 HttpClient 一致的自适应退避（自旋→50µs..1ms），取代固定 1ms。
            if (backoff.should_sleep())
                std::this_thread::sleep_for(backoff.delay());
        }
    }

    // ---- 推进事件循环（非阻塞）----
    //
    // 处理一次可读事件，把收到的数据喂给 on_text / on_binary。
    //
    // WsClient 是单线程 + 手动泵模型：connect() 泵到握手完成就返回，
    // 之后没人泵循环，数据就留在内核缓冲区。
    //   * 用 recv() 不用管（它内部会泵）。
    //   * 用回调风格（on_text / on_binary）则必须自己周期调用 poll()。
    //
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
        cleanup_loop();
    }

private:
    // ---- 客户端内部状态（挂在 socket 上）----
    struct WsSlot {
        WsClient* cli = nullptr;
    };

    // ---- URL 解析 ----
    void parse_url(std::string_view url) {
        url_ = url;
        // 复用 HTTP 客户端的绝对 URL 解析（IPv6 方括号、user:pass@、fragment 去除，只维护一份实现）。
        std::string normalized;
        std::string_view uv(url);
        bool secure = false;
        if (detail::istarts_with(uv, "wss://") || detail::istarts_with(uv, "https://")) {
            secure = true;
            normalized = std::string("https://") + std::string(uv.substr(uv.find("://") + 3));
        } else if (detail::istarts_with(uv, "ws://") || detail::istarts_with(uv, "http://")) {
            normalized = std::string("http://") + std::string(uv.substr(uv.find("://") + 3));
        } else {
            normalized = std::string("http://") + std::string(url);
        }
        scheme_ = secure ? "wss" : "ws";
        std::string scheme, host, path;
        int port = 0;
        if (http::split_absolute_url(normalized, host, path, port, scheme)) {
            host_ = host;
            path_ = path.empty() ? "/" : path;
            port_ = port != 0 ? port : (secure ? 443 : 80);
        } else {
            host_ = normalized.substr(std::string("http://").size());
            path_ = "/";
            port_ = secure ? 443 : 80;
        }
    }

    // 标记错误 + 通知用户（不关闭 socket）
    //
    // 与 set_error() 的区别：set_error() = mark_failed() + cleanup_socket()。
    //
    // 「还在连接中」的 socket 必须用 us_socket_close_connecting 关闭，
    // 不能用 us_socket_close（会重复关闭）—— 那种场景由调用方关闭，
    // 这里只标记状态。
    void mark_failed(std::string msg) {
        error_ = std::move(msg);
        failed_ = true;
        if (on_error_) on_error_(error_);
    }

    void set_error(std::string msg) {
        mark_failed(std::move(msg));
        // 失败即断连：所有调用点都意味着连接已不可用（握手失败、
        // 协议违规帧、帧过大 / 解压失败）。不断连会留下挂着但
        // connected() 为 false 的 socket，资源不释放。
        //
        // cleanup_socket() 会检查 sock_ 是否为空，握手前失败也安全。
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
            cleanup_loop();
            return false;
        }
        us_socket_context_on_open(0, ctx_, on_open);
        us_socket_context_on_data(0, ctx_, on_data);
        us_socket_context_on_writable(0, ctx_, on_writable);
        us_socket_context_on_close(0, ctx_, on_close);
        us_socket_context_on_connect_error(0, ctx_, on_connect_error);
        // on_end 必须注册：收到 FIN 时 uSockets 直接调用它，没注册会崩。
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

    // 释放 ensure_loop() 创建的 socket context / loop。
    // 必须在 socket 关闭之后调用；uSockets 不负责代为释放。
    void cleanup_loop() {
        if (ctx_) {
            us_socket_context_free(0, ctx_);
            ctx_ = nullptr;
        }
        if (loop_) {
            us_loop_free(loop_);
            loop_ = nullptr;
        }
    }

    // ---- zlib 上下文管理 ----
    //
    // permessage-deflate 用 raw deflate（windowBits = -15，无 zlib/gzip 头），
    // 帧头的 RSV1 已表明「压缩过」。
    void init_deflate() {
        if (deflate_zs_init_) return;
        std::memset(&deflate_zs_, 0, sizeof(deflate_zs_));
        if (deflateInit2(&deflate_zs_, Z_DEFAULT_COMPRESSION, Z_DEFLATED,
                         -15, 8, Z_DEFAULT_STRATEGY) == Z_OK) {
            deflate_zs_init_ = true;
        }
    }

    void init_inflate() {
        if (inflate_zs_init_) return;
        std::memset(&inflate_zs_, 0, sizeof(inflate_zs_));
        if (inflateInit2(&inflate_zs_, -15) == Z_OK) {
            inflate_zs_init_ = true;
        }
    }

    // 开始新消息时重置接收方向的解压上下文。
    // context takeover（RFC 7692 §7.1.1）默认跨消息连续，不能重置；
    // 只有服务端声明 server_no_context_takeover 时才需要。
    void reset_inflate() {
        if (!inflate_zs_init_) init_inflate();
        if (deflate_server_no_context_) {
            // 服务端每条消息都用新流 -> 我们也重置
            inflateReset(&inflate_zs_);
        }
    }

    // 发送方向：新消息前按需重置压缩上下文
    // （服务端声明 client_no_context_takeover 时它解压不保留上下文）。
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
    // compress=true 时对负载做 permessage-deflate 压缩并置 RSV1
    // （只对 TEXT / BINARY 有效，控制帧不压缩）。
    bool send_frame(uint8_t opcode, std::string_view payload,
                    bool compress = false) {
        if (!sock_) return false;

        std::string compressed;
        bool rsv1 = false;
        if (compress && deflate_active_ && !payload.empty() &&
            (opcode == detail_ws::OP_TEXT || opcode == detail_ws::OP_BINARY)) {
            // 新消息开始（服务端声明 client_no_context_takeover 时重置流）
            reset_deflate();
            detail_ws::CodecBuffers codec_bufs;
            if (detail_ws::deflate_message(&deflate_zs_, payload, compressed,
                                           &codec_bufs)) {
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

        // 写入（可能部分写入）。us_socket_write 返回 0 表示内核缓冲满，
        // uSockets 会在可写时回调 on_writable；此时把剩余帧挂起，不能误判失败。
        size_t written = write_all(sock_, frame.data(), frame.size());
        if (written < frame.size()) {
            std::lock_guard<std::mutex> lk(mtx_);
            pending_send_.assign(frame.data() + written, frame.size() - written);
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
            // RFC 6455 §5.2：未协商扩展时 MUST 为 0。我们只协商了
            // permessage-deflate（只用 RSV1），非零即协议违规，必须断开。
            if (rsv2 || rsv3) {
                set_error("收到未协商的 RSV2/RSV3 位");
                return false;
            }

            // ---- 服务端发来的帧不能是 masked 的 ----
            // RFC 6455 §5.1：服务端 MUST NOT mask，客户端收到 masked 帧
            // MUST 关闭连接（只有客户端 -> 服务端的帧必须 masked，§5.3）。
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

            // 服务端的帧一定不是 masked（上面已校验），无需掩码处理。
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
                // RFC 6455 §5.4：分片消息由连续续帧组成，中间不能插入新的
                // 数据帧；完整帧（fin=1）同样要检查，否则会静默丢弃
                // 上一条消息的前半截。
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
                // RFC 7692：RSV1 表示 permessage-deflate 压缩。
                // 压缩是按**消息**的，分片消息只有第一帧带 RSV1。
                if (rsv1) {
                    if (!deflate_active_) {
                        set_error("收到压缩帧，但握手时没有协商 permessage-deflate");
                        return;
                    }
                    // 第一帧：新消息开始。
                    // 服务端声明 server_no_context_takeover 时它每条消息
                    // 都用新流，我们也要重置解压流；否则保持连续。
                    reset_inflate();
                    std::string out;
                    detail_ws::CodecBuffers codec_bufs;
                    if (!detail_ws::inflate_message(&inflate_zs_, payload, out,
                                                    &codec_bufs,
                                                    max_message_size_)) {
                        set_error("解压失败或超过大小上限");
                        return;
                    }
                    payload = std::move(out);
                }
                if (payload.size() > max_message_size_) {
                    set_error("消息超过大小上限");
                    return;
                }
                dispatch_data(opcode, payload);
                break;
            }
            case detail_ws::OP_CONT: {
                // ---- 续帧的前置条件 ----
                // RFC 6455 §5.4：续帧必须跟在未结束的分片消息后面。
                // 用 frag_active_ 判断而不是 frag_buf_ 是否为空 ——
                // 长度 0 的分片也是合法的。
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
                    detail_ws::CodecBuffers codec_bufs;
                    const size_t remaining_limit =
                        frag_buf_.size() >= max_message_size_
                            ? 0
                            : max_message_size_ - frag_buf_.size();
                    if (!detail_ws::inflate_message(&inflate_zs_, payload, out,
                                                    &codec_bufs,
                                                    remaining_limit)) {
                        set_error("解压失败或超过大小上限");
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
                // 控制帧必须 FIN=1（不能分片）且负载 <= 125 字节（§5.5）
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

    void dispatch_data(uint8_t opcode, std::string_view payload) {
        bool text = opcode == detail_ws::OP_TEXT;
        if (text) {
            if (on_text_) on_text_(payload);
        } else {
            if (on_binary_) on_binary_(payload);
        }
        // 回调模式不需要队列；若同时用 recv()，仍保留一份供 poll 模式读取。
        // 队列有硬上限，防止只注册回调却不 recv() 时无限增长。
        std::lock_guard<std::mutex> lk(mtx_);
        if (queue_.size() >= kMaxQueuedMessages) {
            queue_.pop_front();
        }
        queue_.push_back(WsMessage{std::string(payload), text,
                                   static_cast<uint8_t>(text ? detail_ws::OP_TEXT
                                                              : detail_ws::OP_BINARY)});
    }

    // ---- uSockets 回调 ----
    static void loop_noop(struct us_loop_t*) {}

    // 安全写：us_socket_write 的长度参数是 int，超过 INT_MAX 会截断
    // （静默丢数据），这里钳到 INT_MAX。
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
        int default_port = c->scheme_ == "wss" ? 443 : 80;
        if (c->port_ != default_port) { hostport += ':'; detail::append_int(hostport, c->port_); }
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

        // 握手请求通常几百字节，但 extra_headers_ 由用户提供，可以任意大。
        // us_socket_write 的长度是 int，超过 INT_MAX 会截断，所以分块写。
        write_all(s, req.data(), req.size());
        return s;
    }

    static struct us_socket_t* on_data(struct us_socket_t* s, char* data, int length) {
        auto* slot = static_cast<WsSlot*>(us_socket_ext(0, s));
        if (!slot || !slot->cli) return s;
        WsClient* c = slot->cli;

        // length 来自 uSockets，是 signed int；负数转成 size_t 会回绕成
        // 巨大值导致越界读，先挡一道。
        if (length <= 0) return s;
        c->raw_.append(data, static_cast<size_t>(length));

        // ---- 缓冲区上限（防恶意对端撑爆内存）----
        // 对端永远凑不出完整帧时 raw_ 会一直涨，超过上限就断开。
        // 正常情况下 parse_frames 会 erase 掉已消费的字节，不会触发。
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
            // 握手状态码来自服务器响应（不可信输入），atoi 溢出是 UB，
            // 用 from_chars 安全解析。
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

        // 共享的 HeaderBlock 迭代器（mws_str.hpp，HTTP 客户端也用同一份），
        // 只产出合法头（名字非空、含冒号）。
        for (const auto& hf : mws::detail::HeaderBlock(head)) {
            // 头值已去掉首尾 OWS（含空格 / 制表符），
            // 否则 "upgrade: websocket " 会匹配失败。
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
        std::string expect = detail_ws::compute_accept_key(accept_key_);
        if (accept != expect) {
            set_error("握手失败：Sec-WebSocket-Accept 不匹配");
            return false;
        }

        // ---- 子协议校验（RFC 6455 §4.1）----
        //
        // 服务端必须从我们的候选列表里选一个：回一个没提过的协议、
        // 回了多个、或我们提了候选但服务端没选，都算违规。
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
        // 服务端回了 permessage-deflate 就启用压缩，同时解析两个标志：
        //
        //   client_no_context_takeover
        //     服务端解压不保留上下文 -> 我的 deflate 流每条消息重置
        //   server_no_context_takeover
        //     服务端压缩不保留上下文 -> 我的 inflate 流每条消息重置
        deflate_active_ = false;
        deflate_server_no_context_ = false;   // 服务端压缩不带上下文
        deflate_client_no_context_ = false;   // 服务端解压不带上下文

        if (!ext_hdr.empty()) {
        // 扩展参数名大小写不敏感：逐 token 用 iequals 比较，
        // 避免整串 to_lower 拷贝。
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

    static struct us_socket_t* on_writable(struct us_socket_t* s) {
        auto* slot = static_cast<WsSlot*>(us_socket_ext(0, s));
        if (!slot || !slot->cli) return s;
        WsClient* c = slot->cli;

        std::string pending;
        {
            std::lock_guard<std::mutex> lk(c->mtx_);
            pending.swap(c->pending_send_);
        }
        if (pending.empty()) return s;

        size_t written = write_all(s, pending.data(), pending.size());
        if (written < pending.size()) {
            std::lock_guard<std::mutex> lk(c->mtx_);
            c->pending_send_.assign(pending.data() + written,
                                    pending.size() - written);
        }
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
            // 不能用 set_error()：它会调 cleanup_socket() 关闭 socket，
            // 而「还在连接中」的 socket 要用 us_socket_close_connecting 关闭，
            // 两步都做会重复关闭。这里只标记状态，关闭交给下面。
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
    // 必须是 std::atomic<bool>：uSockets 网络线程写、
    // 用户线程读（连接等待 / 状态查询）。普通 bool 是数据竞争（UB），
    // 编译器可能把它缓存在寄存器里，用户线程永远看不到新值
    // （connect 死等超时、closed_ 永远为 false）。
    //
    // relaxed 足够：这些标志之间没有需要同步的数据依赖，
    // 需要的只是「不撕裂 + 最终可见」。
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
    // 是否正在等待续帧（RFC 6455 §5.4 的前置条件）。
    // 不能用 frag_buf_ 是否为空判断：长度 0 的分片也是合法的。
    bool frag_active_ = false;
    // 单条消息（分片累计）的最大字节数。
    // 单帧有 64MB 上限，但分片是累加的，恶意服务器可用续帧撑爆内存。
    size_t max_message_size_ = 64ull * 1024 * 1024;

    // 收包缓冲区（未解析字节）的上限。
    // 对端发来永远不完整的帧时 raw_ 会一直涨，超出即断开。
    // 取「单帧上限 + 最大帧头」，足够装下任何合法帧。
    size_t max_buffer_size_ = 64ull * 1024 * 1024 + 64;

    // 回调模式队列上限：防止只注册回调却从不 recv() 时无界增长。
    static constexpr size_t kMaxQueuedMessages = 1024;

    std::mutex mtx_;
    std::deque<WsMessage> queue_;
    std::string pending_send_;

    OpenHandler on_open_;
    TextHandler on_text_;
    BinaryHandler on_binary_;
    CloseHandler on_close_;
    ErrorHandler on_error_;
};

}  // namespace ws
}  // namespace mws

#endif // MWS_MOD_WS_CLIENT
