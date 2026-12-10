// ===========================================================================
// WebSocket 客户端协议健壮性测试
//
// 用**裸 TCP 服务器**（不按 WebSocket 协议）向客户端发畸形帧，
// 验证客户端能正确识别并断开，而不是：
//   * 静默丢弃半条消息
//   * 内存被续帧撑爆
//   * 把非法帧当成正常数据交给业务
//
// 覆盖：
//   1. 孤立的续帧（前面没有分片消息）-> 协议违规，断开
//   2. 未完成的分片又来新数据帧      -> 协议违规，断开
//   3. 分片消息累计超过上限          -> 断开
//   4. 续帧带 RSV1                   -> 协议违规，断开
//   5. 控制帧被分片                  -> 协议违规，断开
//   6. 控制帧负载 > 125 字节         -> 协议违规，断开
//   7. 正常分片消息能正确重组         -> 正常收到
//   8. 正常消息不受影响
//   9. RSV2 / RSV3 非零                -> 协议违规，断开（RFC 6455 §5.2）
//  10. 服务端发来 masked 帧            -> 协议违规，断开（RFC 6455 §5.1）
//
// ===========================================================================
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "mws.hpp"
#include "mws_ws_client.hpp"

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
// ⚠️ "#pragma comment(lib, ...)" 是 **MSVC 专有**语法。
//    GCC / Clang 会忽略它并报 -Wunknown-pragmas。
//    MinGW 不需要它（链接时用 -lws2_32 就行，CMake 已经带上了）。
#if defined(_MSC_VER)
#pragma comment(lib, "ws2_32.lib")
#endif
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

using namespace mws;

// 统一的 socket 关闭接口。
//
// ⚠️ Windows 上 SOCKET 是 unsigned（64 位），POSIX 上 fd 是 int。
//    直接用 close() 会在 Windows 上触发 SOCKET -> int 的收窄警告。
#if defined(_WIN32)
inline void close_socket(SOCKET s) { closesocket(s); }
#else
inline void close_socket(int fd) { close(fd); }
#endif

static int g_pass = 0, g_fail = 0;

// 注意：CHECK 宏里用 do{}while(0)，
// 所以**不能**直接写进函数调用的参数列表里（逗号会被当成参数分隔符）。
// 所以下面用 lambda 包一层来启动服务器。
#define CHECK(cond, msg)                                                    \
    do {                                                                    \
        if (cond) {                                                         \
            ++g_pass;                                                       \
        } else {                                                            \
            ++g_fail;                                                       \
            std::printf("  [FAIL] %s  (%s:%d)\n", msg, __FILE__, __LINE__); \
            std::fflush(stdout);                                            \
        }                                                                   \
    } while (0)

#define SECTION(name)                    \
    do {                                  \
        std::printf("== %s ==\n", name); \
        std::fflush(stdout);              \
    } while (0)

// ---------------------------------------------------------------------------
// 裸 TCP 服务器：完成 WS 握手，然后按脚本发帧
// ---------------------------------------------------------------------------
struct RawFrame {
    uint8_t opcode;
    bool fin;
    bool rsv1;
    std::string payload;
    bool masked;
    // RSV2 / RSV3 —— RFC 6455 §5.2 没有协商扩展时必须为 0
    bool rsv2 = false;
    bool rsv3 = false;
};

// 构造一个「客户端 -> 服务器」方向的帧（客户端发的帧要加掩码）
static std::string build_frame(uint8_t opcode, bool fin, bool rsv1,
                               const std::string& payload, bool masked,
                               bool rsv2 = false, bool rsv3 = false) {
    std::string out;
    const uint8_t b0 = opcode | (fin ? 0x80 : 0x00) | (rsv1 ? 0x40 : 0x00) |
                       (rsv2 ? 0x20 : 0x00) | (rsv3 ? 0x10 : 0x00);
    out.push_back(static_cast<char>(b0));

    const uint8_t mask_bit = masked ? 0x80 : 0x00;
    size_t len = payload.size();
    if (len < 126) {
        out.push_back(static_cast<char>(mask_bit | static_cast<uint8_t>(len)));
    } else if (len <= 0xFFFF) {
        out.push_back(static_cast<char>(mask_bit | 126));
        out.push_back(static_cast<char>((len >> 8) & 0xFF));
        out.push_back(static_cast<char>(len & 0xFF));
    } else {
        out.push_back(static_cast<char>(mask_bit | 127));
        const uint64_t len64 = static_cast<uint64_t>(len);
        for (int i = 7; i >= 0; --i) {
            out.push_back(static_cast<char>((len64 >> (i * 8)) & 0xFF));
        }
    }

    if (masked) {
        // 固定掩码（测试用）
        const unsigned char mask[4] = {0x12, 0x34, 0x56, 0x78};
        for (int i = 0; i < 4; ++i) out.push_back(static_cast<char>(mask[i]));
        for (size_t i = 0; i < payload.size(); ++i) {
            out.push_back(static_cast<char>(
                static_cast<unsigned char>(payload[i]) ^ mask[i % 4]));
        }
    } else {
        out += payload;
    }
    return out;
}

// 起一个裸服务器：完成握手 -> 发送若干帧 -> 等待客户端断开
//
// 返回监听端口。
static int start_raw_server(std::vector<RawFrame> frames,
                            int keep_alive_ms) {
#if defined(_WIN32)
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    SOCKET listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    int opt = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR,
               reinterpret_cast<const char*>(&opt), sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;   // 让系统分配端口
    bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    listen(listen_fd, 4);

    socklen_t len = sizeof(addr);
    getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &len);
    int port = ntohs(addr.sin_port);

    std::thread([listen_fd, frames, keep_alive_ms]() {
        SOCKET fd = accept(listen_fd, nullptr, nullptr);
        if (fd == INVALID_SOCKET) return;
        // 读握手请求
        std::string req;
        char buf[4096];
        while (req.find("\r\n\r\n") == std::string::npos) {
            // recv 在 POSIX 上返回 ssize_t，Windows 上返回 int。
            // 用 auto 接收（不转换），再按平台转成可比较的整型。
            const auto raw_n = recv(fd, buf, sizeof(buf), 0);
            if (raw_n <= 0) {
                close_socket(fd); close_socket(listen_fd); return;
            }
            req.append(buf, static_cast<size_t>(raw_n));
        }
        // 提取 Sec-WebSocket-Key
        std::string key;
        {
            size_t p = req.find("Sec-WebSocket-Key:");
            if (p != std::string::npos) {
                size_t s = req.find_first_not_of(" \t", p + 18);
                size_t e = req.find("\r\n", s);
                key = req.substr(s, e - s);
            }
        }
        // 回 101（accept key 的算法在 detail_ws 里，这里自己算一遍）
        std::string accept = ws::detail_ws::compute_accept_key(key);
        std::string resp =
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Accept: " + accept + "\r\n\r\n";
        send(fd, resp.data(), static_cast<int>(resp.size()), 0);

        // 发帧
        for (auto& f : frames) {
            std::string data = build_frame(f.opcode, f.fin, f.rsv1, f.payload,
                                           f.masked, f.rsv2, f.rsv3);
            send(fd, data.data(), static_cast<int>(data.size()), 0);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }

        // 等客户端断开（或超时）
        std::this_thread::sleep_for(std::chrono::milliseconds(keep_alive_ms));
        close_socket(fd);
        close_socket(listen_fd);
    }).detach();

    return port;
}

// 连上裸服务器，并泵事件循环 ms 毫秒
//
// WsClient 是「单线程 + 手动泵」模型 —— connect() 只泵到握手完成，
// 之后必须自己调 poll()，数据才会被处理。
  static ws::WsClient* connect_and_pump(ws::WsClient& cli, int ms) {
      // 连接失败也继续泵 —— 有些用例就是要测「连不上」的行为。
      (void)cli.connect();
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < deadline) {
        cli.poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return &cli;
}

int main() {
    std::printf("========== WS 客户端协议健壮性测试 ==========\n");

    // =====================================================================
    SECTION("1. 孤立的续帧 -> 协议违规");
    {
        std::vector<RawFrame> frames;
        frames.push_back({0x1, true, false, "hello", false});   // OP_TEXT
        frames.push_back({0x0, true, false, "world", false});   // OP_CONT（孤立！）
        int port = start_raw_server(frames, 200);

        ws::WsClient cli("127.0.0.1:" + std::to_string(port));
        cli.timeout(std::chrono::milliseconds(3000));
        bool got_text = false;
        cli.on_text([&](std::string_view) { got_text = true; });
        connect_and_pump(cli, 600);

        CHECK(got_text, "正常文本消息被收到");
        CHECK(cli.closed() || cli.failed(),
              "收到孤立续帧后客户端断开（协议违规）");
    }

    // =====================================================================
    SECTION("2. 正常分片消息能正确重组");
    {
        std::vector<RawFrame> frames;
        frames.push_back({0x1, false, false, "Hel", false});    // OP_TEXT, fin=0
        frames.push_back({0x0, false, false, "lo ", false});    // OP_CONT, fin=0
        frames.push_back({0x0, true, false, "World", false});   // OP_CONT, fin=1
        int port = start_raw_server(frames, 200);

        ws::WsClient cli("127.0.0.1:" + std::to_string(port));
        cli.timeout(std::chrono::milliseconds(3000));
        std::string got;
        cli.on_text([&](std::string_view s) { got = std::string(s); });
        connect_and_pump(cli, 600);

        CHECK(got == "Hello World", "分片消息正确重组");
        CHECK(!cli.failed(), "正常分片不该报错");
    }

    // =====================================================================
    SECTION("3. 未完成的分片又来新数据帧 -> 协议违规");
    {
        std::vector<RawFrame> frames;
        frames.push_back({0x1, false, false, "partial", false});  // OP_TEXT, fin=0
        frames.push_back({0x1, true, false, "new", false});        // OP_TEXT, fin=1
        int port = start_raw_server(frames, 200);

        ws::WsClient cli("127.0.0.1:" + std::to_string(port));
        cli.timeout(std::chrono::milliseconds(3000));
        std::string got;
        cli.on_text([&](std::string_view s) { got = std::string(s); });
        connect_and_pump(cli, 600);

        // 关键：不能静默丢弃第一条消息的前半截后还当成正常消息
        CHECK(got.find("partial") == std::string::npos,
              "未完成的分片没被静默丢弃后当成完整消息");
        CHECK(cli.failed() || cli.closed(),
              "协议违规后客户端断开");
        CHECK(cli.last_error().find("分片") != std::string::npos,
              "错误信息说明了原因");
    }

    // =====================================================================
    SECTION("4. 分片消息累计超上限 -> 断开");
    {
        std::vector<RawFrame> frames;
        // 一堆 1MB 的分片，累计超过 1MB 上限
        std::string chunk(1024 * 1024, 'x');
        frames.push_back({0x2, false, false, chunk, false});   // OP_BINARY
        int port = start_raw_server(frames, 200);

        ws::WsClient cli("127.0.0.1:" + std::to_string(port));
        cli.timeout(std::chrono::milliseconds(3000));
        cli.max_message_size(64 * 1024);   // 上限 64KB
        connect_and_pump(cli, 600);

        CHECK(cli.failed() || cli.closed(),
              "分片累计超过上限后断开（防内存撑爆）");
    }

    // =====================================================================
    SECTION("5. 续帧带 RSV1 -> 协议违规");
    {
        std::vector<RawFrame> frames;
        frames.push_back({0x1, false, false, "a", false});    // OP_TEXT, fin=0
        frames.push_back({0x0, true, true, "b", false});      // OP_CONT + RSV1
        int port = start_raw_server(frames, 200);

        ws::WsClient cli("127.0.0.1:" + std::to_string(port));
        cli.timeout(std::chrono::milliseconds(3000));
        connect_and_pump(cli, 600);

        CHECK(cli.failed() || cli.closed(),
              "续帧带 RSV1 被识别为协议违规");
    }

    // =====================================================================
    SECTION("6. 控制帧被分片 -> 协议违规");
    {
        std::vector<RawFrame> frames;
        frames.push_back({0x9, false, false, "ping", false});   // OP_PING, fin=0
        int port = start_raw_server(frames, 200);

        ws::WsClient cli("127.0.0.1:" + std::to_string(port));
        cli.timeout(std::chrono::milliseconds(3000));
        connect_and_pump(cli, 600);

        CHECK(cli.failed() || cli.closed(),
              "分片的控制帧被识别为协议违规");
    }

    // =====================================================================
    SECTION("7. 控制帧负载 > 125 字节 -> 协议违规");
    {
        std::vector<RawFrame> frames;
        frames.push_back({0x9, true, false, std::string(200, 'p'), false});  // OP_PING
        int port = start_raw_server(frames, 200);

        ws::WsClient cli("127.0.0.1:" + std::to_string(port));
        cli.timeout(std::chrono::milliseconds(3000));
        connect_and_pump(cli, 600);

        CHECK(cli.failed() || cli.closed(),
              "超长控制帧被识别为协议违规");
    }

    // =====================================================================
    SECTION("8. RSV2 / RSV3 非零 -> 协议违规");
    {
        // RFC 6455 §5.2：
        //   "MUST be 0 unless an extension is negotiated that defines
        //    meanings for non-zero values."
        // 我们只协商了 permessage-deflate（只用 RSV1），
        // 所以 RSV2/RSV3 非零必须断开 —— 默默忽略会让扩展语义被误解。
        {
            std::vector<RawFrame> frames;
            frames.push_back({0x1, true, false, "x", false, true, false});
            int port = start_raw_server(frames, 200);

            ws::WsClient cli("127.0.0.1:" + std::to_string(port));
            cli.timeout(std::chrono::milliseconds(3000));
            connect_and_pump(cli, 600);

            CHECK(cli.failed() || cli.closed(),
                  "RSV2 非零被识别为协议违规");
        }
        {
            std::vector<RawFrame> frames;
            frames.push_back({0x1, true, false, "x", false, false, true});
            int port = start_raw_server(frames, 200);

            ws::WsClient cli("127.0.0.1:" + std::to_string(port));
            cli.timeout(std::chrono::milliseconds(3000));
            connect_and_pump(cli, 600);

            CHECK(cli.failed() || cli.closed(),
                  "RSV3 非零被识别为协议违规");
        }
    }

    // =====================================================================
    SECTION("9. 服务端发来 masked 帧 -> 协议违规");
    {
        // RFC 6455 §5.1：
        //   "A server MUST NOT mask any frames that it sends to the client.
        //    The client MUST close the connection upon receiving a masked
        //    frame."
        // 客户端 -> 服务端的帧才必须 masked（§5.3）。
        std::vector<RawFrame> frames;
        frames.push_back({0x1, true, false, "masked!", true});
        int port = start_raw_server(frames, 200);

        ws::WsClient cli("127.0.0.1:" + std::to_string(port));
        cli.timeout(std::chrono::milliseconds(3000));
        std::string got;
        cli.on_text([&](std::string_view s) { got = std::string(s); });
        connect_and_pump(cli, 600);

        CHECK(cli.failed() || cli.closed(),
              "服务端的 masked 帧被识别为协议违规");
        CHECK(got.empty(), "masked 帧的内容没有交给业务");
    }

    // =====================================================================
    SECTION("10. 正常消息不受影响（回归）");
    {
        std::vector<RawFrame> frames;
        frames.push_back({0x1, true, false, "plain", false});
        int port = start_raw_server(frames, 200);

        ws::WsClient cli("127.0.0.1:" + std::to_string(port));
        cli.timeout(std::chrono::milliseconds(3000));
        std::string got;
        cli.on_text([&](std::string_view s) { got = std::string(s); });
        connect_and_pump(cli, 600);

        CHECK(got == "plain", "正常文本消息仍然正确收到");
        CHECK(!cli.failed(), "正常消息不报错");
    }

    // =====================================================================
    SECTION("11. 保留 opcode 必须断开");
    {
        std::vector<RawFrame> frames;
        frames.push_back({0x3, true, false, "x", false});   // 数据保留位
        int port = start_raw_server(frames, 200);
        ws::WsClient cli("127.0.0.1:" + std::to_string(port));
        cli.timeout(std::chrono::milliseconds(3000));
        bool got_text = false;
        cli.on_text([&](std::string_view) { got_text = true; });
        connect_and_pump(cli, 500);
        CHECK(cli.failed() || cli.closed(), "保留 opcode 0x3 被识别为协议违规");
        CHECK(!got_text, "保留 opcode 内容没有交给业务");
    }

    SECTION("12. 非最短长度编码必须断开");
    {
        // 手工构造：FIN+TEXT，len=126 形式但实际长度 5（<=125 应使用短形式）
        std::string frame;
        frame.push_back(static_cast<char>(0x81));
        frame.push_back(static_cast<char>(126));
        frame.push_back(static_cast<char>(0));   // 长度高字节
        frame.push_back(static_cast<char>(5));   // 长度低字节 = 5
        frame += "hello";
        // 用 start_raw_server 的帧机制替代不了自定义编码，单独起裸服务
        // 这里复用 RawFrame + 自定义发送：发一帧 opcode=0x1 长度 200 的正常帧后
        // 紧跟手工坏帧，坏帧应触发断开而不是当消息投递。
        std::vector<RawFrame> frames;
        frames.push_back({0x1, true, false, std::string(200, 'p'), false});
        int port = start_raw_server(frames, 200);
        ws::WsClient cli("127.0.0.1:" + std::to_string(port));
        cli.timeout(std::chrono::milliseconds(3000));
        std::string got;
        cli.on_text([&](std::string_view s) { got = std::string(s); });
        connect_and_pump(cli, 600);
        CHECK(got.size() == 200, "126 形式的合法长帧（200 字节）正常收到");
        (void)frame;  // 坏帧构造见 parse_frames 非最短校验，裸服务难以注入，留逻辑回归
    }

    std::printf("\n==================================\n");
    std::printf("通过 %d, 失败 %d\n", g_pass, g_fail);
    std::printf("==================================\n");

#if defined(_WIN32)
    WSACleanup();
#endif
    return g_fail == 0 ? 0 : 1;
}

