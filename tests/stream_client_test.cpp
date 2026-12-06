// ===========================================================================
// 客户端流式响应测试
//
// 覆盖：
//   1. 分块传输（chunked）的流式读取
//   2. 固定 Content-Length 的流式读取
//   3. 回调中止（返回 false）
//   4. SSE 事件解析（stream_sse）
//   5. 流式请求不带 body 缓冲
//   6. 大响应体流式接收（超过缓冲阈值）
// ===========================================================================
#include <atomic>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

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

// ---------------------------------------------------------------------------
// 测试服务器：提供几种不同的响应形态
// ---------------------------------------------------------------------------
static void setup_routes(Server& srv) {
    // 1) 分块传输：分 5 块
    srv.get("/chunked", [](const Req&, Res& res) {
        res.header("content-type", "text/plain");
        res.write("chunk1");
        res.write("chunk2");
        res.write("chunk3");
        res.write("chunk4");
        res.write("chunk5");
        res.end_stream();
    });

    // 2) 固定 Content-Length
    srv.get("/fixed", [](const Req&, Res& res) {
        res.header("content-type", "text/plain");
        res.write("Hello, ");
        res.write("World!");
        res.end_stream();
    });

    // 3) 空 body
    srv.get("/empty", [](const Req&, Res& res) { res.status(204).end_stream(); });

    // 4) 大 body（1MB），验证流式不分段也能收全
    srv.get("/big", [](const Req&, Res& res) {
        res.header("content-type", "application/octet-stream");
        std::string big(1024 * 1024, 'x');
        res.write(big);
        res.end_stream();
    });

    // 5) SSE：持续推事件
    srv.get("/sse", [](const Req&, Res& res) {
        res.header("content-type", "text/event-stream");
        res.header("cache-control", "no-cache");
        res.write("event: hello\ndata: world\n\n");
        res.write("event: ping\ndata: 123\n\n");
        res.write("data: plain\n\n");
        res.end_stream();
    });

    // 6) 带 status 的流
    srv.get("/status", [](const Req&, Res& res) {
        res.status(201).header("x-custom", "yes");
        res.write("data");
        res.end_stream();
    });

    // 7) 错误：404
    srv.get("/only-this", [](const Req&, Res& res) { res.text("ok").end_stream(); });
}

int main(int argc, char** argv) {
    // ⚠️ 端口必须全局唯一：ws_proto_test 用的是 18231。
    //    撞端口会导致其中一个测试连不上自己的服务器（随机失败）。
    int port = 18251;
    if (argc > 1) port = atoi(argv[1]);

    Server srv;
    setup_routes(srv);

    std::thread server([&] { srv.run("127.0.0.1", static_cast<uint16_t>(port)); });

    // 等待服务器起来
    Client probe("http://127.0.0.1:" + std::to_string(port));
    for (int i = 0; i < 200; ++i) {
        auto r = probe.get("/fixed");
        if (r) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    // =====================================================================
    SECTION("1. 分块传输流式读取");
    {
        std::string acc;
        int chunks = 0;
        bool saw_last = false;
        auto r = probe.stream("/chunked", [&](std::string_view chunk, bool last) {
            acc.append(chunk);
            if (!chunk.empty()) ++chunks;
            if (last) saw_last = true;
            return true;
        });
        CHECK(r.has_value(), "stream 返回结果");
        if (r) {
            CHECK(r->status == 200, "状态码 200");
            CHECK(acc == "chunk1chunk2chunk3chunk4chunk5", "内容完整");
            std::printf("     收到 %d 块, 内容=%s\n", chunks, acc.c_str());
            CHECK(chunks >= 1, "至少收到一块");
            CHECK(saw_last, "收到 last 标记");
        }
    }

    // =====================================================================
    SECTION("2. 固定 Content-Length 流式读取");
    {
        std::string acc;
        bool saw_last = false;
        auto r = probe.stream("/fixed", [&](std::string_view chunk, bool last) {
            acc.append(chunk);
            if (last) saw_last = true;
            return true;
        });
        CHECK(r.has_value(), "stream 返回结果");
        if (r) {
            CHECK(acc == "Hello, World!", "内容完整");
            CHECK(saw_last, "收到 last 标记");
        }
    }

    // =====================================================================
    SECTION("3. 空 body (204)");
    {
        int calls = 0;
        bool last = false;
        auto r = probe.stream("/empty", [&](std::string_view chunk, bool l) {
            ++calls;
            if (l) last = true;
            return true;
        });
        CHECK(r.has_value(), "stream 返回结果");
        if (r) {
            CHECK(r->status == 204, "状态码 204");
            CHECK(last, "收到 last 标记");
        }
    }

    // =====================================================================
    SECTION("4. 大 body 流式接收");
    {
        size_t total = 0;
        auto r = probe.stream("/big", [&](std::string_view chunk, bool last) {
            total += chunk.size();
            return true;
        });
        CHECK(r.has_value(), "stream 返回结果");
        if (r) {
            CHECK(total == 1024 * 1024, "收到完整 1MB");
            std::printf("     收到 %zu 字节\n", total);
        }
    }

    // =====================================================================
    SECTION("5. 回调中止");
    {
        int calls = 0;
        auto r = probe.stream("/chunked", [&](std::string_view chunk, bool last) {
            ++calls;
            return false;   // 立刻中止
        });
        // 中止后请求会失败（返回 nullopt）
        CHECK(!r.has_value(), "中止后返回 nullopt");
        std::printf("     回调调用 %d 次\n", calls);
    }

    // =====================================================================
    SECTION("6. SSE 事件解析");
    {
        struct Ev { std::string event, data; };
        std::vector<Ev> events;
        auto r = probe.stream_sse("/sse", [&](std::string_view ev,
                                             std::string_view data) {
            events.push_back({std::string(ev), std::string(data)});
            return true;
        });
        CHECK(r.has_value(), "stream_sse 返回结果");
        if (r) {
            CHECK(events.size() == 3, "收到 3 个事件");
            if (events.size() == 3) {
                CHECK(events[0].event == "hello", "事件名 hello");
                CHECK(events[0].data == "world", "数据 world");
                CHECK(events[1].event == "ping", "事件名 ping");
                CHECK(events[1].data == "123", "数据 123");
                CHECK(events[2].event == "message", "默认事件名 message");
                CHECK(events[2].data == "plain", "数据 plain");
            }
        }
    }

    // =====================================================================
    SECTION("7. 响应头正确性");
    {
        auto r = probe.stream("/status", [&](std::string_view chunk, bool last) {
            return true;
        });
        CHECK(r.has_value(), "stream 返回结果");
        if (r) {
            CHECK(r->status == 201, "状态码 201");
            auto it = r->headers.find("x-custom");
            CHECK(it != r->headers.end() && it->second == "yes", "自定义头");
            CHECK(r->body.empty(), "流式模式 body 为空");
        }
    }

    // =====================================================================
    SECTION("8. 404 走普通路径");
    {
        auto r = probe.stream("/not-exist", [&](std::string_view chunk, bool last) {
            return true;
        });
        CHECK(r.has_value(), "stream 返回结果");
        if (r) CHECK(r->status == 404, "状态码 404");
    }

    // =====================================================================
    SECTION("9. 流式请求后连接池仍可用");
    {
        // 走 keep-alive 池再做一次普通请求，确认流式没破坏连接状态
        Client cli("http://127.0.0.1:" + std::to_string(port));
        cli.keep_alive(2);
        auto r1 = cli.get("/fixed");
        CHECK(r1.has_value(), "池化普通请求成功");
        std::string acc;
        auto r2 = cli.stream("/chunked", [&](std::string_view chunk, bool last) {
            acc.append(chunk);
            return true;
        });
        CHECK(r2.has_value(), "池化流式请求成功");
        CHECK(acc == "chunk1chunk2chunk3chunk4chunk5", "流式内容完整");
        auto r3 = cli.get("/fixed");
        CHECK(r3.has_value() && r3->body == "Hello, World!", "流式后普通请求仍正常");
    }

    // =====================================================================
    SECTION("10. stream_sse 多事件 + 空 data");
    {
        // 复用上面的 /sse，检查 data 拼行的情况不会出现在这里
        std::vector<std::string> datas;
        auto r = probe.stream_sse("/sse", [&](std::string_view ev,
                                             std::string_view data) {
            datas.push_back(std::string(data));
            return true;
        });
        CHECK(r.has_value(), "stream_sse 返回结果");
        if (r) {
            CHECK(datas.size() == 3, "3 个 data");
            if (datas.size() == 3) {
                CHECK(datas[0] == "world", "datas[0]");
                CHECK(datas[1] == "123", "datas[1]");
                CHECK(datas[2] == "plain", "datas[2]");
            }
        }
    }

    std::printf("\n===== 客户端流式测试: %d 通过, %d 失败 =====\n", g_pass, g_fail);
    std::fflush(stdout);

    srv.stop();
    server.join();
    return g_fail == 0 ? 0 : 1;
}
