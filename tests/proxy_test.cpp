// ===========================================================================
// 代理测试 —— HTTP CONNECT 隧道
//
// 用裸 uSockets 实现一个最小的 CONNECT 代理：
//   1. 客户端连到代理
//   2. 客户端发 "CONNECT host:port HTTP/1.1"
//   3. 代理连到目标，建立隧道
//   4. 代理回 "HTTP/1.1 200 Connection established"
//   5. 之后两边转发字节
//
// 然后用 mws::Client 的 proxy() 访问后端服务器，验证能拿到正确响应。
//
// 实现要点：用**两个 socket context** ——
//   client_ctx：面向客户端的连接（解析 CONNECT 请求）
//   server_ctx：面向目标的连接（隧道建立后转发数据）
// 这样回调不需要靠指针猜「我是客户端还是目标」。
// ===========================================================================
#include <atomic>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include <libusockets.h>

#include "mws.hpp"
#include "mws_client.hpp"

using namespace mws;

static int g_pass = 0, g_fail = 0;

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

#define SECTION(name)                       \
    do {                                     \
        std::printf("== %s ==\n", name);    \
        std::fflush(stdout);                 \
    } while (0)

// ===========================================================================
// 最小 CONNECT 代理（裸 uSockets）
// ===========================================================================
namespace proxy {

// 一个「连接对」的共享状态。
// 客户端 socket 和目标 socket 各自持有一份（用 shared_ptr）。
struct Pair {
    us_socket_t* client = nullptr;
    us_socket_t* server = nullptr;
    std::string buf;          // 客户端发来但还没处理的数据
    bool tunnel = false;      // 隧道是否已建立
    bool closed = false;
};

using PairPtr = std::shared_ptr<Pair>;

static us_loop_t* g_loop = nullptr;
static us_socket_context_t* g_client_ctx = nullptr;
static us_socket_context_t* g_server_ctx = nullptr;
static std::atomic<int> g_connects{0};
static std::atomic<bool> g_stop{false};

// 待建立连接队列（FIFO —— 解决 connect 与 on_open 的竞态）
static std::deque<PairPtr> g_pending_queue;

// ---- 目标侧（server_ctx）----

static us_socket_t* on_server_open(us_socket_t* s, int is_client, char* ip,
                                   int ip_length) {
    (void)is_client; (void)ip; (void)ip_length;

    // 找对应的 Pair
    //
    // 用 FIFO 队列配对（connect 之前压入，on_open 时取出）。
    // 代理的所有 CONNECT 都在同一个事件循环里串行发生，
    // 所以队列顺序和回调顺序一致。
    PairPtr p;
    if (!g_pending_queue.empty()) {
        p = g_pending_queue.front();
        g_pending_queue.pop_front();
    }
    if (!p) return s;

    // 挂到 ext 上（之后 on_server_data 就能拿到了）
    //
    // 注意：必须用 placement new ——
    //       ext 的内存是 uSockets 分配的，**没有构造过**，
    //       直接赋值会对未初始化的 shared_ptr 做析构 -> UB。
    new (us_socket_ext(0, s)) PairPtr(p);

    p->tunnel = true;

    // 回 "HTTP/1.1 200 Connection established"
    const char* ok = "HTTP/1.1 200 Connection established\r\n\r\n";
    if (p->client) {
        us_socket_write(0, p->client, ok, static_cast<int>(strlen(ok)), 0);
        // 客户端可能在 CONNECT 之后立刻发了业务请求 —— 补发
        if (!p->buf.empty()) {
            us_socket_write(0, s, p->buf.data(), static_cast<int>(p->buf.size()), 0);
            p->buf.clear();
        }
    }
    return s;
}

static us_socket_t* on_server_data(us_socket_t* s, char* data, int length) {
    auto* slot = static_cast<PairPtr*>(us_socket_ext(0, s));
    if (!slot || !*slot) return s;
    PairPtr p = *slot;
    if (p->client) us_socket_write(0, p->client, data, length, 0);
    return s;
}

static us_socket_t* on_server_close(us_socket_t* s, int code, void* reason) {
    (void)code; (void)reason;
    auto* slot = static_cast<PairPtr*>(us_socket_ext(0, s));
    if (slot && *slot) {
        PairPtr p = *slot;
        if (p->client) {
            us_socket_close(0, p->client, 0, nullptr);
            p->client = nullptr;
        }
    }
    return s;
}

static us_socket_t* on_server_end(us_socket_t* s) {
    auto* slot = static_cast<PairPtr*>(us_socket_ext(0, s));
    if (slot && *slot) {
        PairPtr p = *slot;
        if (p->client) us_socket_close(0, p->client, 0, nullptr);
    }
    return s;
}

// ---- 客户端侧（client_ctx）----

static us_socket_t* on_client_open(us_socket_t* s, int is_client, char* ip,
                                   int ip_length) {
    (void)is_client; (void)ip; (void)ip_length;
    auto p = std::make_shared<Pair>();
    p->client = s;
    new (us_socket_ext(0, s)) PairPtr(p);
    return s;
}

static us_socket_t* on_client_data(us_socket_t* s, char* data, int length) {
    auto* slot = static_cast<PairPtr*>(us_socket_ext(0, s));
    if (!slot || !*slot) return s;
    PairPtr p = *slot;

    if (p->tunnel) {
        // 隧道数据 -> 转发给目标
        if (p->server) us_socket_write(0, p->server, data, length, 0);
        return s;
    }

    // length 是 int（uWS 回调签名），append 要 size_t。
    // 负数（理论上不会发生）按 0 处理，避免转成巨大的 size_t。
    if (length <= 0) return s;
    p->buf.append(data, static_cast<size_t>(length));

    // 记下客户端 socket（隧道建立后要往它写数据）
    p->client = s;

    // 等 CONNECT 请求头结束
    size_t hdr_end = p->buf.find("\r\n\r\n");
    if (hdr_end == std::string::npos) return s;

    std::string head = p->buf.substr(0, hdr_end);
    p->buf.erase(0, hdr_end + 4);

    // 解析 "CONNECT host:port HTTP/1.1"
    size_t sp = head.find(' ');
    if (sp == std::string::npos) {
        us_socket_close(0, s, 0, nullptr);
        return s;
    }
    size_t sp2 = head.find(' ', sp + 1);
    std::string target = head.substr(sp + 1, sp2 - sp - 1);

    size_t colon = target.rfind(':');
    std::string host = (colon == std::string::npos)
                           ? target : target.substr(0, colon);
    int port = (colon == std::string::npos)
                   ? 80 : atoi(target.c_str() + colon + 1);

    ++g_connects;

    // 连目标（用 server_ctx —— 回调不同）
    //
    // 竞态问题：on_server_open 可能在 connect 返回**之前**就触发，
    //          所以「connect 返回后再登记」不可靠。
    //
    // 解法：用 FIFO 队列。connect 之前把 Pair 压进队列，
    //       on_server_open 的时候从队列头部取。
    //       —— 代理的 CONNECT 都是「一个客户端一个目标」，
    //          而且都在同一个事件循环里串行处理，
    //          所以 FIFO 是正确的配对方式。
    g_pending_queue.push_back(p);

    p->server = us_socket_context_connect(0, g_server_ctx, host.c_str(), port,
                                          nullptr, 0, sizeof(PairPtr));
    if (!p->server) {
        g_pending_queue.pop_back();
        const char* err = "HTTP/1.1 502 Bad Gateway\r\n\r\n";
        us_socket_write(0, s, err, static_cast<int>(strlen(err)), 0);
        return s;
    }
    return s;
}

static us_socket_t* on_client_close(us_socket_t* s, int code, void* reason) {
    (void)code; (void)reason;
    auto* slot = static_cast<PairPtr*>(us_socket_ext(0, s));
    if (slot && *slot) {
        PairPtr p = *slot;
        if (p->server) {
            us_socket_close(0, p->server, 0, nullptr);
            p->server = nullptr;
        }
    }
    return s;
}

static us_socket_t* on_client_end(us_socket_t* s) {
    auto* slot = static_cast<PairPtr*>(us_socket_ext(0, s));
    if (slot && *slot) {
        PairPtr p = *slot;
        if (p->server) us_socket_close(0, p->server, 0, nullptr);
    }
    return s;
}

// uSockets 要求 pre_cb / post_cb / wakeup_cb 非空（libuv 后端会崩溃）
static void loop_noop(us_loop_t*) {}

static void start(int listen_port) {
    g_loop = us_create_loop(nullptr, loop_noop, loop_noop, loop_noop, 0);

    g_client_ctx = us_create_socket_context(0, g_loop, 0, {});
    us_socket_context_on_open(0, g_client_ctx, on_client_open);
    us_socket_context_on_data(0, g_client_ctx, on_client_data);
    us_socket_context_on_close(0, g_client_ctx, on_client_close);
    us_socket_context_on_end(0, g_client_ctx, on_client_end);

    g_server_ctx = us_create_socket_context(0, g_loop, 0, {});
    us_socket_context_on_open(0, g_server_ctx, on_server_open);
    us_socket_context_on_data(0, g_server_ctx, on_server_data);
    us_socket_context_on_close(0, g_server_ctx, on_server_close);
    us_socket_context_on_end(0, g_server_ctx, on_server_end);

    // us_socket_context_listen 返回的是不完整的 us_listen_socket_t
    // （公开头文件里只有前向声明），所以用 void* 接。
    void* listen_sock =
        us_socket_context_listen(0, g_client_ctx, "127.0.0.1", listen_port,
                                 0, sizeof(PairPtr));
    if (!listen_sock) {
        std::fprintf(stderr, "[proxy] 监听失败\n");
    }
}

static void run() {
    while (!g_stop) {
        us_loop_pump(g_loop);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

static void stop() { g_stop = true; }

}  // namespace proxy

// ===========================================================================
// 主测试
// ===========================================================================
int main() {
    const int backend_port = 18791;
    const int proxy_port = 18792;

    // ---- 后端 ----
    Server backend;
    backend.get("/hello", [](const Req&, Res& res) {
        res.text("hello-from-backend");
    });
    backend.post("/hello", [](const Req&, Res& res) {
        res.text("hello-from-backend");
    });
    backend.get("/echo", [](const Req& req, Res& res) {
        res.text("host=" + std::string(req.header("host")));
    });
    std::thread backend_thread([&] { backend.run("127.0.0.1", backend_port); });

    {
        Client probe("http://127.0.0.1:" + std::to_string(backend_port));
        for (int i = 0; i < 200; ++i) {
            auto r = probe.get("/hello");
            if (r) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }

    // ---- 代理 ----
    proxy::start(proxy_port);
    std::thread proxy_thread([&] { proxy::run(); });
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    // =====================================================================
    SECTION("1. 直连后端（对照组）");
    {
        Client cli("http://127.0.0.1:" + std::to_string(backend_port));
        auto r = cli.get("/hello");
        CHECK(r.has_value(), "直连请求成功");
        if (r) {
            CHECK(r->status == 200, "状态码 200");
            CHECK(r->body == "hello-from-backend", "响应内容正确");
        }
    }

    // =====================================================================
    SECTION("2. 通过代理访问（CONNECT 隧道）");
    {
        proxy::g_connects = 0;
        Client cli("http://127.0.0.1:" + std::to_string(backend_port));
        cli.proxy("http://127.0.0.1:" + std::to_string(proxy_port));

        auto r = cli.get("/hello");
        CHECK(r.has_value(), "代理请求成功");
        if (r) {
            CHECK(r->status == 200, "状态码 200");
            CHECK(r->body == "hello-from-backend", "响应内容正确");
        }
        CHECK(proxy::g_connects == 1, "代理收到 1 次 CONNECT");
    }

    // =====================================================================
    SECTION("3. 代理下的 Host 头是目标主机（不是代理）");
    {
        Client cli("http://127.0.0.1:" + std::to_string(backend_port));
        cli.proxy("http://127.0.0.1:" + std::to_string(proxy_port));
        auto r = cli.get("/echo");
        CHECK(r.has_value(), "代理请求成功");
        if (r) {
            std::printf("     %s\n", r->body.c_str());
            CHECK(r->body.find("127.0.0.1:" + std::to_string(backend_port)) !=
                      std::string::npos,
                  "Host 头指向目标主机");
        }
    }

    // =====================================================================
    SECTION("4. 代理下的 POST");
    {
        Client cli("http://127.0.0.1:" + std::to_string(backend_port));
        cli.proxy("http://127.0.0.1:" + std::to_string(proxy_port));
        auto r = cli.post("/hello", "body-data", "text/plain");
        CHECK(r.has_value(), "代理 POST 成功");
        if (r) {
            CHECK(r->status == 200, "状态码 200");
            CHECK(r->body == "hello-from-backend", "响应内容正确");
        }
    }

    // =====================================================================
    SECTION("5. 代理不可达 -> 请求失败");
    {
        Client cli("http://127.0.0.1:" + std::to_string(backend_port));
        cli.proxy("http://127.0.0.1:1");   // 不存在的代理
        auto r = cli.get("/hello");
        CHECK(!r.has_value(), "代理不可达时返回 nullopt");
    }

    proxy::stop();
    proxy_thread.join();
    backend.stop();
    backend_thread.join();

    std::printf("\n通过 %d, 失败 %d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
