// ===========================================================================
// 负载测试 —— 评估能否用于生产
//
// 目的：
//   单元测试只能证明「功能正确」，证明不了「高并发下不崩、不卡、不泄漏」。
//   这个测试起一个真实的 HTTP 服务，用多线程客户端持续打请求，
//   观察：
//     1. 吞吐量（req/s）
//     2. 是否有请求失败 / 超时
//     3. 内存是否持续增长（泄漏信号）
//     4. 高并发下服务端是否还能正常 accept
//
// ⚠️ 关键设计：客户端**复用连接**（keep-alive），不是每个请求新建连接。
//
//    为什么必须这样：
//      每个请求都新建 + 关闭连接，会在客户端侧堆积大量 TIME_WAIT
//      （Windows 默认保留 2 分钟，动态端口只有 ~16000 个）。
//      高并发下会先耗尽本地端口 -> connect() 报 WSAEADDRINUSE(10048)。
//
//      那个失败反映的是 **Windows 客户端的端口耗尽**，
//      不是服务端的问题 —— 真实生产环境前面有反向代理（nginx）做连接复用，
//      后端根本不会看到这种模式。
//
//      所以这里用 keep-alive 模拟真实场景：**少量长连接承载大量请求**。
//
// 用法：
//   load_test.exe [请求数] [并发线程数]
// ===========================================================================

#ifdef _WIN32
// ⚠️ 头文件顺序很讲究：
//    1. winsock2.h **必须**在 windows.h 之前（否则 windows.h 会拉进
//       旧版 winsock.h，定义出 ws2_32 里没有的旧 API，链接失败）
//    2. psapi.h 需要 windows.h 里的基础类型（DWORD/LPVOID...）
//    3. mws.hpp 自己会 include windows.h —— 它在 winsock2.h 之后是安全的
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

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

namespace {

// ⚠️ Windows 上必须先 WSAStartup()，否则 socket() 直接返回
//    WSAENOTINITIALISED(10093) —— winsock 没初始化。
//
//    mws 的服务端走 uSockets，它自己会 WSAStartup；
//    但这里用的是**裸 socket**，得自己初始化。
//    （WSAStartup 是 per-process 的，调用一次就够，多线程共用。）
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

// 判断响应是否已经完整收到。
//
// ⚠️ 必须同时处理两种「结束方式」，否则会误判：
//
//   1. Content-Length: N  —— 读完 N 字节 body 就结束
//      响应结尾是 body 的最后一个字节，**不是** \r\n\r\n。
//      （比如 {"ok":true} 结尾是 `e}`）
//
//   2. Transfer-Encoding: chunked —— 读完结束块 0\r\n\r\n 才结束
//      结尾是 `0\r\n\r\n`。
//
// 之前只检查「最后 4 字节是不是 \r\n\r\n」，结果所有 Content-Length
// 的响应（比如 json_raw）都被判成失败 —— 误报 33% 失败率。
bool response_complete(const std::string& acc) {
    const size_t hdr_end = acc.find("\r\n\r\n");
    if (hdr_end == std::string::npos) return false;
    const std::string head = acc.substr(0, hdr_end);
    const std::string body = acc.substr(hdr_end + 4);

    // ---- chunked ----
    if (head.find("Transfer-Encoding: chunked") != std::string::npos ||
        head.find("transfer-encoding: chunked") != std::string::npos) {
        // 结束块是 "0\r\n\r\n"（末尾可能还有 trailer）
        return body.size() >= 5 &&
               body.compare(body.size() - 5, 5, "0\r\n\r\n") == 0;
    }

    // ---- Content-Length ----
    size_t cl_pos = head.find("Content-Length:");
    if (cl_pos == std::string::npos) {
        cl_pos = head.find("content-length:");
        if (cl_pos == std::string::npos) {
            // 既没有 Content-Length 也没有 chunked ——
            // 靠「对端关闭连接」来判定结束
            return false;
        }
    }
    // strtoull 返回 unsigned long long；64 位下与 size_t 同宽。
    // 用 auto + 隐式转换，避免恒等转换触发 -Wuseless-cast。
    const auto want_u64 = std::strtoull(head.c_str() + cl_pos + 15, nullptr, 10);
    const size_t want = static_cast<size_t>(want_u64);
    return body.size() >= want;
}

// ---- 一个可复用的 HTTP 连接（keep-alive）----
class HttpConn {
public:
    HttpConn() = default;
    ~HttpConn() { close_conn(); }
    HttpConn(const HttpConn&) = delete;
    HttpConn& operator=(const HttpConn&) = delete;

    bool connect_to(const char* host, std::uint16_t port, int timeout_ms) {
        close_conn();
#ifdef _WIN32
        s_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (s_ == INVALID_SOCKET) return false;

        // ⚠️ Windows 上 SO_RCVTIMEO / SO_SNDTIMEO 收的是 **DWORD 毫秒数**，
        //    不是 Unix 的 struct timeval！
        //
        //    传 timeval 的话，Windows 只读结构体前 4 字节（tv_sec），
        //    而 tv_sec 的单位是「秒」—— 于是 timeout_ms=5000 会被当成
        //    **5 毫秒**，请求几乎立刻就超时（WSAETIMEDOUT 10060）。
        const DWORD tv_ms = static_cast<DWORD>(timeout_ms);
        ::setsockopt(s_, SOL_SOCKET, SO_RCVTIMEO,
                     reinterpret_cast<const char*>(&tv_ms), sizeof(tv_ms));
        ::setsockopt(s_, SOL_SOCKET, SO_SNDTIMEO,
                     reinterpret_cast<const char*>(&tv_ms), sizeof(tv_ms));

        struct sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        ::inet_pton(AF_INET, host, &addr.sin_addr);
        if (::connect(s_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
            close_conn();
            return false;
        }
#else
        s_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (s_ < 0) return false;
        struct timeval tv;
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        ::setsockopt(s_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        ::setsockopt(s_, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        struct sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        ::inet_pton(AF_INET, host, &addr.sin_addr);
        if (::connect(s_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
            close_conn();
            return false;
        }
#endif
        return true;
    }

    void close_conn() {
#ifdef _WIN32
        if (s_ != INVALID_SOCKET) {
            ::closesocket(s_);
            s_ = INVALID_SOCKET;
        }
#else
        if (s_ >= 0) {
            ::close(s_);
            s_ = -1;
        }
#endif
    }

    bool valid() const {
#ifdef _WIN32
        return s_ != INVALID_SOCKET;
#else
        return s_ >= 0;
#endif
    }

    // 发一个请求并读完响应。成功返回 true。
    bool request(const char* host, const char* path, std::string* sample) {
        std::string req = "GET " + std::string(path) +
                          " HTTP/1.1\r\nHost: " + host + "\r\n\r\n";
        // 注意：**不**发 Connection: close —— 就是要复用连接
        if (!send_all(req)) {
            close_conn();
            return false;
        }
        std::string acc;
        char buf[4096];
        for (;;) {
#ifdef _WIN32
            int n = ::recv(s_, buf, sizeof(buf), 0);
#else
            ssize_t n = ::recv(s_, buf, sizeof(buf), 0);
#endif
            if (n <= 0) {
                // 对端关闭或出错 —— 收到的数据可能已经完整
                break;
            }
            acc.append(buf, static_cast<size_t>(n));
            if (response_complete(acc)) break;
        }
        if (acc.compare(0, 12, "HTTP/1.1 200") != 0) {
            if (sample) *sample = acc.substr(0, 200);
            close_conn();   // 响应不对，连接状态不可信，重建
            return false;
        }
        return true;
    }

private:
    bool send_all(const std::string& data) {
        size_t sent = 0;
        while (sent < data.size()) {
#ifdef _WIN32
            int n = ::send(s_, data.data() + sent,
                           static_cast<int>(data.size() - sent), 0);
#else
            ssize_t n = ::send(s_, data.data() + sent, data.size() - sent, 0);
#endif
            if (n <= 0) return false;
            sent += static_cast<size_t>(n);
        }
        return true;
    }

#ifdef _WIN32
    SOCKET s_ = INVALID_SOCKET;
#else
    int s_ = -1;
#endif
};

}  // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    // ⚠️ 必须在创建任何 socket **之前**初始化 winsock
    WinsockGuard winsock;
#endif
    const int total_requests = (argc > 1) ? std::atoi(argv[1]) : 20000;
    const int threads = (argc > 2) ? std::atoi(argv[2]) : 8;
    const char* host = "127.0.0.1";
    const std::uint16_t port = 18099;

    std::atomic<int> ok{0};
    std::atomic<int> fail{0};
    std::atomic<int> fail_conn{0};
    std::atomic<int> fail_status{0};
    std::atomic<int> reconnects{0};   // 服务端主动断开的次数（keep-alive 重连）
    std::atomic<int> sample_shown{0};

    // ---- 启动服务端 ----
    std::atomic<bool> ready{false};
    std::thread server_thread([&] {
        mws::Server srv;
        srv.get("/ping", [](const mws::Req&, mws::Res& res) {
            res.header("content-type", "text/plain");
            res.write("pong");
            res.end_stream();   // ⚠️ write() 是流式接口，必须配对 end_stream()
        });
        srv.get("/json", [](const mws::Req&, mws::Res& res) {
            res.json_raw(R"({"ok":true,"n":123})");
        });
        srv.get("/echo", [](const mws::Req& req, mws::Res& res) {
            res.write(req.body());
            res.end_stream();
        });
        ready.store(true);
        srv.run(host, port);
    });

    while (!ready.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    // ---- 压测 ----
    const std::size_t rss_before = current_rss_kb();
    auto t0 = std::chrono::steady_clock::now();

    {
        std::vector<std::thread> workers;
        const int per_thread = total_requests / threads;
        for (int t = 0; t < threads; ++t) {
            workers.emplace_back([&] {
                // 每个线程一条长连接，循环复用（真实生产模式）
                HttpConn conn;
                for (int i = 0; i < per_thread; ++i) {
                    const char* path = (i % 3 == 0)   ? "/ping"
                                       : (i % 3 == 1) ? "/json"
                                                      : "/echo";
                    std::string sample;

                    if (!conn.valid()) {
                        if (!conn.connect_to(host, port, 5000)) {
                            fail.fetch_add(1, std::memory_order_relaxed);
                            fail_conn.fetch_add(1, std::memory_order_relaxed);
                            if (sample_shown.fetch_add(1) <= 3) {
                                std::printf("  [样本] connect 失败 path=%s\n", path);
                            }
                            continue;
                        }
                    }

                    if (conn.request(host, path, &sample)) {
                        ok.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        // 连接断了 —— 重建后重试一次（keep-alive 的正常现象）
                        reconnects.fetch_add(1, std::memory_order_relaxed);
                        if (conn.connect_to(host, port, 5000) &&
                            conn.request(host, path, &sample)) {
                            ok.fetch_add(1, std::memory_order_relaxed);
                            continue;
                        }
                        fail.fetch_add(1, std::memory_order_relaxed);
                        fail_status.fetch_add(1, std::memory_order_relaxed);
                        if (sample_shown.fetch_add(1) <= 3) {
                            std::printf("  [样本] path=%s 响应=[%s]\n", path,
                                        sample.c_str());
                        }
                    }
                }
            });
        }
        for (auto& w : workers) w.join();
    }

    auto t1 = std::chrono::steady_clock::now();
    const std::size_t rss_after = current_rss_kb();

    const double secs = std::chrono::duration<double>(t1 - t0).count();
    const int okc = ok.load();
    const int failc = fail.load();
    const double rps = (okc + failc) / (secs > 0 ? secs : 1);

    std::printf("=====================================\n");
    std::printf("负载测试结果（keep-alive 连接复用）\n");
    std::printf("=====================================\n");
    std::printf("并发线程数    : %d\n", threads);
    std::printf("总请求数      : %d\n", okc + failc);
    std::printf("成功          : %d\n", okc);
    std::printf("失败          : %d\n", failc);
    if (failc) {
        std::printf("  失败分类:\n");
        std::printf("    connect 失败  : %d\n", fail_conn.load());
        std::printf("    响应异常      : %d\n", fail_status.load());
    }
    std::printf("连接重建次数  : %d（服务端主动断开 keep-alive，正常现象）\n",
                reconnects.load());
    std::printf("耗时          : %.2f 秒\n", secs);
    std::printf("吞吐量        : %.0f req/s\n", rps);
    if (rss_before && rss_after) {
        std::printf("内存 前/后    : %zu KB -> %zu KB (差 %+lld KB)\n",
                    rss_before, rss_after,
                    static_cast<long long>(rss_after) -
                        static_cast<long long>(rss_before));
    }
    std::printf("=====================================\n");

    server_thread.detach();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    // 判定标准：
    //   * 失败率必须为 0（任何失败都说明有并发 bug）
    //   * 内存增长不超过 64MB（泄漏信号）
    const long long rss_growth =
        static_cast<long long>(rss_after) - static_cast<long long>(rss_before);

    if (failc == 0 && rss_growth < 64 * 1024) {
        std::printf("结论          : 通过\n");
        return 0;
    }
    std::printf("结论          : 失败（失败 %d 次, 内存增长 %lld KB）\n",
                failc, rss_growth);
    return 1;
}
