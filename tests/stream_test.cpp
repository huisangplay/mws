// ===========================================================================
// stream_test.cpp —— 流式响应测试
//
//   * SSE（Server-Sent Events）
//   * Content Provider（+ Range / 206）
//   * 文件流式发送（+ Range / ETag / 304 / 416）
//   * 目录列表
// ===========================================================================
#include "mws.hpp"
#include "mws_client.hpp"
#include "mws_stream.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <thread>

using namespace mws;

static int g_pass = 0;
static int g_fail = 0;

static void check(bool cond, const char* name, const std::string& extra = "") {
    if (cond) {
        ++g_pass;
        std::printf("  [PASS] %s\n", name);
    } else {
        ++g_fail;
        std::printf("  [FAIL] %s %s\n", name, extra.c_str());
    }
}

static const char* kBase = "http://127.0.0.1:18101";

int main() {
    // ---- 准备测试用的静态文件 ----
    std::filesystem::create_directories("tmp_webroot/sub");
    {
        std::ofstream f("tmp_webroot/data.bin", std::ios::binary);
        std::string chunk(1000, 'A');
        for (int i = 0; i < 5; ++i) f << chunk;   // 5000 字节
    }
    {
        std::ofstream f("tmp_webroot/sub/nested.txt");
        f << "nested";
    }

    Server srv;

    // ---- Content Provider ----
    srv.get("/provider", [](const Req&, Res& res) {
        // 假装是个 10000 字节的虚拟文件
        (void)res.content_provider(10000, [](size_t offset, size_t len, auto& sink) {
            size_t n = len < 1000 ? len : 1000;
            std::string data(n, 'X');
            sink.write(data.data(), data.size());
        }, "text/plain");
    });

    // ---- 文件流式发送 ----
    srv.get("/file", [](const Req& req, Res& res) {
        (void)res.file(std::filesystem::path("tmp_webroot/data.bin"));
    });

    // ---- 静态文件挂载（带目录列表）----
    mws::staticfiles::StaticFiles files("tmp_webroot");
    files.directory_listing(true);
    files.serve(srv, "/static");

    // ---- SSE ----
    srv.get("/sse", [](const Req&, Res& res) {
        auto sse = res.sse();
        if (!sse) return;
        sse->send("hello");
        sse->send_event("tick", "1");
        sse->id("42");
        sse->comment("ping");
        sse->done();
    });

    // ---- SSE retry 帧 ----
    // ⚠️ 回归用例：SseSession::retry() 原来用
    //    write("retry: " + std::to_string(ms.count()) + "\n\n")
    //    改造成了 reserve + append（少两次临时分配）——
    //    输出必须**逐字节相同**。
    srv.get("/sse_retry", [](const Req&, Res& res) {
        auto sse = res.sse();
        if (!sse) return;
        sse->retry(std::chrono::milliseconds(3000));
        sse->done();
    });

    // ---- 重定向（服务端）----
    // ⚠️ 回归用例：Res::redirect() 的响应体原来是
    //    send_raw(std::string("Redirecting to ") + std::string(location))
    //    改造成了 reserve + append —— 输出必须**逐字节相同**。
    srv.get("/go", [](const Req&, Res& res) {
        res.redirect("/target");
    });

    // ---- SSE（持续推送，测客户端断开）----
    srv.get("/sse_stream", [](const Req&, Res& res) {
        auto sse = res.sse();
        if (!sse) return;
        std::thread([sse = std::move(sse)]() mutable {
            for (int i = 0; i < 100 && !sse->closed(); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                sse->send("tick " + std::to_string(i));
            }
            sse->done();
        }).detach();
    });

    std::thread th([&srv]() {
        srv.run("127.0.0.1", 18101);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(400));

    Client cli(kBase);
    cli.timeout(std::chrono::milliseconds(5000));

    std::printf("\n=== 流式响应测试 ===\n");

    // 1. Content Provider 完整读取
    {
        auto res = cli.get("/provider");
        check(res && res->status == 200, "content_provider 200");
        check(res && res->body.size() == 10000, "content_provider 长度正确",
              res ? std::to_string(res->body.size()) : "null");
    }

    // 2. Content Provider + Range
    {
        auto res = cli.get("/provider", {{"Range", "bytes=0-99"}});
        check(res && res->status == 206, "content_provider Range -> 206");
        check(res && res->body.size() == 100, "content_provider Range 长度");
        check(res && res->header("content-range") == "bytes 0-99/10000",
              "content_provider Content-Range 正确",
              res ? std::string(res->header("content-range")) : "null");
    }

    // 3. Content Provider 后缀范围
    {
        auto res = cli.get("/provider", {{"Range", "bytes=-50"}});
        check(res && res->status == 206, "content_provider 后缀范围 -> 206");
        check(res && res->body.size() == 50, "content_provider 后缀范围长度");
    }

    // 4. Content Provider 开区间
    {
        auto res = cli.get("/provider", {{"Range", "bytes=9950-"}});
        check(res && res->status == 206, "content_provider 开区间 -> 206");
        check(res && res->body.size() == 50, "content_provider 开区间长度");
    }

    // 5. Range 不可满足 -> 416
    {
        auto res = cli.get("/provider", {{"Range", "bytes=99999-"}});
        check(res && res->status == 416, "Range 不可满足 -> 416");
        check(res && res->header("content-range") == "bytes */10000",
              "416 带 Content-Range");
    }

    // 6. 文件完整下载
    {
        auto res = cli.get("/file");
        check(res && res->status == 200, "文件 200");
        check(res && res->body.size() == 5000, "文件长度正确",
              res ? std::to_string(res->body.size()) : "null");
        check(res && res->header("accept-ranges") == "bytes", "文件带 Accept-Ranges");
        check(res && !res->header("etag").empty(), "文件带 ETag");
    }

    // 7. 文件 Range
    {
        auto res = cli.get("/file", {{"Range", "bytes=100-199"}});
        check(res && res->status == 206, "文件 Range -> 206");
        check(res && res->body.size() == 100, "文件 Range 长度");
        check(res && res->header("content-range") == "bytes 100-199/5000",
              "文件 Content-Range 正确");
        check(res && res->body == std::string(100, 'A'), "文件 Range 内容正确");
    }

    // 8. 文件 304
    {
        auto res1 = cli.get("/file");
        std::string etag = res1 ? std::string(res1->header("etag")) : "";
        auto res2 = cli.get("/file", {{"If-None-Match", etag}});
        check(res2 && res2->status == 304, "If-None-Match 命中 -> 304");
    }

    // 9. 文件 416
    {
        auto res = cli.get("/file", {{"Range", "bytes=99999-"}});
        check(res && res->status == 416, "文件 Range 越界 -> 416");
    }

    // 10. 文件 HEAD
    {
        auto res = cli.head("/file");
        check(res && res->status == 200, "文件 HEAD -> 200");
        check(res && res->body.empty(), "文件 HEAD 无 body");
        check(res && res->header("content-length") == "5000", "文件 HEAD Content-Length");
        check(res && res->header("accept-ranges") == "bytes", "文件 HEAD Accept-Ranges");
    }

    // 11. 静态文件 + 目录列表
    {
        auto res = cli.get("/static/data.bin");
        check(res && res->status == 200, "静态文件 200");
        check(res && res->body.size() == 5000, "静态文件长度");
    }
    {
        auto res = cli.get("/static/");
        check(res && res->status == 200, "目录列表 200");
        check(res && res->body.find("data.bin") != std::string::npos,
              "目录列表包含文件");
        check(res && res->body.find("sub") != std::string::npos,
              "目录列表包含子目录");
    }
    {
        auto res = cli.get("/static/sub/nested.txt");
        check(res && res->status == 200, "静态子目录文件");
        check(res && res->body == "nested", "静态子目录内容");
    }
    {
        // 路径穿越防护
        auto res = cli.get("/static/../../secret");
        check(res && res->status != 200, "路径穿越被拒绝");
    }

    // 12. SSE
    {
        auto res = cli.get("/sse");
        check(res && res->status == 200, "SSE 200");
        check(res && res->header("content-type").find("text/event-stream") !=
                  std::string_view::npos,
              "SSE Content-Type");
        check(res && res->body.find("data: hello\n\n") != std::string::npos,
              "SSE data 帧");
        check(res && res->body.find("event: tick\n") != std::string::npos,
              "SSE event 帧");
        check(res && res->body.find("id: 42\n\n") != std::string::npos,
              "SSE id 帧");
        check(res && res->body.find(": ping\n\n") != std::string::npos,
              "SSE 注释帧");
    }

    // 12b. SSE retry 帧（回归用例 —— 改造前后必须逐字节相同）
    {
        auto res = cli.get("/sse_retry");
        check(res && res->status == 200, "SSE retry 200");
        // 原始实现：write("retry: " + std::to_string(3000) + "\n\n")
        check(res && res->body.find("retry: 3000\n\n") != std::string::npos,
              "SSE retry 帧内容正确");
    }

    // 12c. 服务端重定向的响应体（回归用例 —— 改造前后必须逐字节相同）
    {
        // ⚠️ 必须关掉自动跟随 —— 默认 max_redirects_ = 3，
        //    会跟到 /target 去（那里没有路由），拿到的就不是 302 了。
        Client noredir(kBase);
        noredir.follow_redirects(0);
        auto res = noredir.get("/go");
        check(res && res->status == 302, "重定向状态码 302");
        check(res && res->header("location") == "/target", "Location 头正确");
        // 原始实现：std::string("Redirecting to ") + std::string(location)
        check(res && res->body == "Redirecting to /target",
              "重定向响应体逐字节相同");
        check(res && res->header("content-type").find("text/plain") !=
                  std::string_view::npos,
              "重定向 Content-Type");
    }

    // 13. SSE 持续推送（客户端提前断开不应崩溃）
    {
        Client c2(kBase);
        c2.timeout(std::chrono::milliseconds(300));
        auto res = c2.get("/sse_stream");
        check(!res.has_value(), "SSE 客户端超时（提前断开）");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        // 服务器还活着吗？
        auto res2 = cli.get("/hello_none");
        check(res2.has_value(), "SSE 断开后服务器仍正常");
    }

    std::printf("\n结果: %d 通过, %d 失败\n", g_pass, g_fail);

    srv.stop();
    th.join();
    std::filesystem::remove_all("tmp_webroot");
    return g_fail == 0 ? 0 : 1;
}
