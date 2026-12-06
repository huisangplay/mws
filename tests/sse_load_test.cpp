// ===========================================================================
// SSE 压力测试 —— SSE 是最容易出问题的路径（跨线程写 + 延迟队列 + 断开检测）
//
// 场景：
//   * 多个客户端同时订阅同一个 topic
//   * 服务端不断广播
//   * 同时不断有客户端连上/断开
//   * 观察：SSE 客户端能不能收到数据、有没有崩溃、有没有内存泄漏
//
// 用法：sse_load_test.exe [客户端数] [广播轮数]
// ===========================================================================

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <psapi.h>
#include <cstring>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cstring>
#endif

#include "mws/mws.hpp"
#include "mws/mws_sse.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

namespace {

struct WinsockGuard {
    WinsockGuard() { ::WSAStartup(MAKEWORD(2, 2), &wsd_); }
    ~WinsockGuard() { ::WSACleanup(); }
    WSADATA wsd_{};
};

std::size_t current_rss_kb() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        return pmc.WorkingSetSize / 1024;
    }
#endif
    return 0;
}

// 一个 SSE 客户端：连上，读若干条事件，然后断开。
//
// 返回收到的数据帧数。
int sse_client(const char* host, std::uint16_t port, int read_ms, int id) {
#ifdef _WIN32
    SOCKET s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s == INVALID_SOCKET) return -1;
    DWORD tv = static_cast<DWORD>(read_ms);
    ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO,
                 reinterpret_cast<const char*>(&tv), sizeof(tv));
    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    ::inet_pton(AF_INET, host, &addr.sin_addr);
    if (::connect(s, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::closesocket(s);
        return -1;
    }
    const std::string req = std::string("GET /events HTTP/1.1\r\nHost: ") +
                            host + "\r\nAccept: text/event-stream\r\nX-Sub-Id: c" +
                            std::to_string(id) + "\r\n\r\n";
    ::send(s, req.data(), static_cast<int>(req.size()), 0);

    char buf[4096];
    std::string acc;
    int frames = 0;
    auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(read_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        int n = ::recv(s, buf, sizeof(buf), 0);
        if (n <= 0) break;
        acc.append(buf, static_cast<std::size_t>(n));
        // 数 "data: " 的出现次数
        size_t pos = 0;
        while ((pos = acc.find("data: ", pos)) != std::string::npos) {
            ++frames;
            pos += 6;
        }
        // 只保留尾部，避免无限增长
        if (acc.size() > 65536) acc = acc.substr(acc.size() - 4096);
    }
    ::closesocket(s);
    return frames;
#else
    int s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    struct timeval tv;
    tv.tv_sec = read_ms / 1000;
    tv.tv_usec = (read_ms % 1000) * 1000;
    ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    ::inet_pton(AF_INET, host, &addr.sin_addr);
    if (::connect(s, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(s);
        return -1;
    }
    const std::string req = std::string("GET /events HTTP/1.1\r\nHost: ") +
                            host + "\r\nAccept: text/event-stream\r\nX-Sub-Id: c" +
                            std::to_string(id) + "\r\n\r\n";
    ::send(s, req.data(), static_cast<int>(req.size()), 0);
    char buf[4096];
    std::string acc;
    int frames = 0;
    auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(read_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        ssize_t n = ::recv(s, buf, sizeof(buf), 0);
        if (n <= 0) break;
        acc.append(buf, static_cast<std::size_t>(n));
        size_t pos = 0;
        while ((pos = acc.find("data: ", pos)) != std::string::npos) {
            ++frames;
            pos += 6;
        }
        if (acc.size() > 65536) acc = acc.substr(acc.size() - 4096);
    }
    ::close(s);
    return frames;
#endif
}

}  // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    WinsockGuard winsock;
#endif
    const int clients = (argc > 1) ? std::atoi(argv[1]) : 20;
    const int rounds = (argc > 2) ? std::atoi(argv[2]) : 10;
    const char* host = "127.0.0.1";
    const std::uint16_t port = 18097;

    std::atomic<bool> ready{false};
    std::atomic<int> broadcasts{0};
    std::atomic<int> conn_fail{0};

    std::thread server_thread([&] {
        mws::Server srv;

        // SSE hub（堆上，避免和 Server 一起析构时序混乱）
        auto hub = std::make_shared<mws::SseHub>();

        // 订阅端点：attach 会自动处理 Last-Event-ID / 断线清理
        srv.get("/events", [hub](const mws::Req& req, mws::Res& res) {
            // subscriber_id 用一个唯一值（这里用请求头里的 id）
            const std::string sid = std::string(req.header("x-sub-id").empty()
                                                   ? "anon"
                                                   : req.header("x-sub-id"));
            hub->attach(req, res, "news", sid);
            // 注意：attach 之后响应保持打开（由 hub 负责写）
        });

        // 广播端点
        srv.get("/broadcast", [hub, &broadcasts](const mws::Req& req,
                                                mws::Res& res) {
            const size_t n = hub->broadcast("news", "hello from server");
            broadcasts.fetch_add(1);
            res.write(std::to_string(n));
            res.end_stream();
        });

        ready.store(true);
        srv.run(host, port);
    });

    while (!ready.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(400));

    const std::size_t rss_before = current_rss_kb();
    auto t0 = std::chrono::steady_clock::now();

    int total_frames = 0;
    int zero_frame = 0;

    for (int round = 0; round < rounds; ++round) {
        std::vector<std::thread> subs;
        std::atomic<int> round_frames{0};
        for (int i = 0; i < clients; ++i) {
            subs.emplace_back([&, i] {
                int f = sse_client(host, port, 800, i);
                if (f < 0) {
                    conn_fail.fetch_add(1);
                } else {
                    round_frames.fetch_add(f);
                }
            });
        }
        // 等客户端连上，然后广播
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        for (int b = 0; b < 3; ++b) {
            // 用普通 HTTP 客户端触发广播
#ifdef _WIN32
            SOCKET s = ::socket(AF_INET, SOCK_STREAM, 0);
            struct sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_port = htons(port);
            ::inet_pton(AF_INET, host, &a.sin_addr);
            if (::connect(s, reinterpret_cast<struct sockaddr*>(&a), sizeof(a)) == 0) {
                const std::string req =
                    "GET /broadcast HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
                ::send(s, req.data(), static_cast<int>(req.size()), 0);
                char buf[1024];
                ::recv(s, buf, sizeof(buf), 0);
            }
            ::closesocket(s);
#else
            int s = ::socket(AF_INET, SOCK_STREAM, 0);
            struct sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_port = htons(port);
            ::inet_pton(AF_INET, host, &a.sin_addr);
            if (::connect(s, reinterpret_cast<struct sockaddr*>(&a), sizeof(a)) == 0) {
                const std::string req =
                    "GET /broadcast HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
                ::send(s, req.data(), req.size(), 0);
                char buf[1024];
                ::recv(s, buf, sizeof(buf), 0);
            }
            ::close(s);
#endif
            std::this_thread::sleep_for(std::chrono::milliseconds(80));
        }
        for (auto& t : subs) t.join();
        const int rf = round_frames.load();
        total_frames += rf;
        if (rf == 0) ++zero_frame;
        std::printf("  第 %d 轮: 收到 %d 个数据帧\n", round + 1, rf);
    }

    auto t1 = std::chrono::steady_clock::now();
    const std::size_t rss_after = current_rss_kb();
    const double secs = std::chrono::duration<double>(t1 - t0).count();
    const long long rss_growth =
        static_cast<long long>(rss_after) - static_cast<long long>(rss_before);

    std::printf("=====================================\n");
    std::printf("SSE 压力测试结果\n");
    std::printf("=====================================\n");
    std::printf("客户端数      : %d\n", clients);
    std::printf("轮数          : %d\n", rounds);
    std::printf("连接失败      : %d\n", conn_fail.load());
    std::printf("零帧轮数      : %d（客户端没收到任何数据 —— 可能是 bug）\n",
                zero_frame);
    std::printf("总数据帧      : %d\n", total_frames);
    std::printf("广播次数      : %d\n", broadcasts.load());
    std::printf("耗时          : %.2f 秒\n", secs);
    if (rss_before && rss_after) {
        std::printf("内存 前/后    : %zu KB -> %zu KB (差 %+lld KB)\n",
                    rss_before, rss_after, rss_growth);
    }
    std::printf("=====================================\n");

    server_thread.detach();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    const bool pass = (conn_fail.load() == 0) && (zero_frame == 0) &&
                      (total_frames > 0) && (rss_growth < 64 * 1024);
    std::printf("结论          : %s\n", pass ? "通过" : "失败");
    return pass ? 0 : 1;
}
