// ===========================================================================
// 服务端 multipart 解析 + 流式请求体测试
//
// 覆盖：
//   1. multipart 字段解析（普通表单字段）
//   2. multipart 文件解析（filename / content-type）
//   3. multipart 混合（字段 + 文件）
//   4. multipart 流式落盘（大文件不占内存）
//   5. 流式请求体（原始字节流）
//   6. 流式请求体中止（回调返回 false）
//   7. 流式收尾回调 on_stream_end
//   8. 边界情况：空 body / 非 multipart 请求 / 普通 POST 回归
// ===========================================================================
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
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

// ---- 观测状态 ----
static std::atomic<int> g_parts{0};
static std::atomic<int> g_files{0};
static std::atomic<bool> g_aborted{false};
static std::atomic<size_t> g_bytes{0};
static std::atomic<bool> g_saw_last{false};
static std::atomic<bool> g_end_cb{false};
static std::mutex g_mtx;
static std::string g_field_store;   // "name=value;..."
static std::string g_file_store;    // 文件内容
static std::string g_file_name;
static std::string g_file_type;

static void setup_routes(Server& srv) {
    // ---- multipart：字段 + 文件（统计部件数量）----
    srv.stream_post("/upload", [](const Req& req, Res& res) {
        req.multipart(
            [](multipart::MultipartPart& part) {
                if (part.is_file()) ++g_files;
                else ++g_parts;
                return true;
            },
            [](multipart::MultipartPart&) { return true; });
        // 不在 handler 里响应 —— 等 body 收完框架自动回 200
    });

    // ---- multipart：收集字段内容 ----
    //
    // 注意：on_field 回调是在 body 收完之后触发的，
    // 可能晚于 handler 返回 —— 所以**不能捕获 handler 的栈变量**。
    // 这里用全局缓冲 + 互斥锁。
    srv.stream_post("/fields", [](const Req& req, Res& res) {
        req.multipart(
            [](multipart::MultipartPart&) { return true; },
            [](multipart::MultipartPart& part) {
                std::lock_guard<std::mutex> lk(g_mtx);
                g_field_store += part.name();
                g_field_store += "=";
                g_field_store += part.content();
                g_field_store += ";";
                return true;
            });
    });

    // ---- multipart：收集文件内容 ----
    srv.stream_post("/file", [](const Req& req, Res& res) {
        req.multipart(
            [](multipart::MultipartPart& part) {
                if (part.is_file()) {
                    std::lock_guard<std::mutex> lk(g_mtx);
                    g_file_name = part.filename();
                    g_file_type = part.content_type();
                }
                return true;
            },
            [&](multipart::MultipartPart& part) {
                if (part.is_file()) {
                    std::lock_guard<std::mutex> lk(g_mtx);
                    g_file_store = part.content();
                }
                return true;
            });
    });

    // ---- 流式请求体 ----
    srv.stream_post("/ingest", [](const Req& req, Res& res) {
        req.body_stream([](std::string_view chunk, bool last) {
            g_bytes += chunk.size();
            if (last) g_saw_last = true;
            return true;
        });
    });

    // ---- 流式请求体：回调返回 false（中止）----
    srv.stream_post("/ingest-abort", [](const Req& req, Res& res) {
        req.body_stream([](std::string_view chunk, bool last) {
            (void)last;
            if (chunk.size() > 10) {
                g_aborted = true;
                return false;
            }
            return true;
        });
    });

    // ---- 流式收尾回调 ----
    srv.stream_post("/ingest-end", [](const Req& req, Res& res) {
        req.body_stream([](std::string_view chunk, bool last) {
            g_bytes += chunk.size();
            return true;
        });
        req.on_stream_end([](const Req& rq, Res& rs) {
            g_end_cb = true;
            rs.text("done:" + std::to_string(g_bytes.load()));
        });
    });

    // ---- 普通（缓冲）POST，用来对比 / 回归 ----
    srv.post("/echo", [](const Req& req, Res& res, std::string body) {
        res.text("len=" + std::to_string(body.size()));
    });
}

int main() {
    const int port = 18771;
    std::filesystem::create_directories("build/tmp_uploads");

    Server srv;
    setup_routes(srv);
    std::thread server([&] { srv.run("127.0.0.1", static_cast<uint16_t>(port)); });

    Client probe("http://127.0.0.1:" + std::to_string(port));
    for (int i = 0; i < 200; ++i) {
        auto r = probe.get("/echo");
        if (r) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    // =====================================================================
    SECTION("1. multipart 字段解析");
    {
        FormData fd;
        fd.add_field("name", "alice");
        fd.add_field("note", "hello world");

        g_parts = 0;
        g_files = 0;
        auto r = probe.post_multipart("/upload", fd);
        CHECK(r.has_value(), "multipart 请求返回结果");
        if (r) {
            CHECK(r->status == 200, "状态码 200");
            CHECK(g_parts == 2, "解析出 2 个字段部件");
            CHECK(g_files == 0, "没有文件部件");
        }
    }

    // =====================================================================
    SECTION("2. multipart 文件解析");
    {
        std::string path = "build/tmp_uploads/test.bin";
        {
            std::ofstream f(path, std::ios::binary);
            f << "FILE-CONTENT-12345";
        }

        FormData fd;
        fd.add_field("desc", "a file");
        fd.add_file("upload", path, "application/octet-stream");

        g_parts = 0;
        g_files = 0;
        auto r = probe.post_multipart("/upload", fd);
        CHECK(r.has_value(), "multipart 上传返回结果");
        if (r) {
            CHECK(r->status == 200, "状态码 200");
            CHECK(g_files == 1, "解析出 1 个文件部件");
            CHECK(g_parts == 1, "解析出 1 个字段部件");
        }
        std::filesystem::remove(path);
    }

    // =====================================================================
    SECTION("3. multipart 混合（多个字段 + 多个文件）");
    {
        std::string path = "build/tmp_uploads/mixed.bin";
        {
            std::ofstream f(path, std::ios::binary);
            f << "MIXED";
        }

        FormData fd;
        fd.add_field("a", "1");
        fd.add_field("b", "2");
        fd.add_file("f1", path);
        fd.add_file_content("f2", "inline.txt", "INLINE", "text/plain");

        g_parts = 0;
        g_files = 0;
        auto r = probe.post_multipart("/upload", fd);
        CHECK(r.has_value(), "混合 multipart 返回结果");
        if (r) {
            CHECK(r->status == 200, "状态码 200");
            CHECK(g_files == 2, "解析出 2 个文件部件");
            CHECK(g_parts == 2, "解析出 2 个字段部件");
        }
        std::filesystem::remove(path);
    }

    // =====================================================================
    SECTION("4. multipart 字段内容正确性");
    {
        FormData fd;
        fd.add_field("name", "alice");
        fd.add_field("note", "hello world");

        {
            std::lock_guard<std::mutex> lk(g_mtx);
            g_field_store.clear();
        }
        auto r = probe.post_multipart("/fields", fd);
        CHECK(r.has_value(), "字段收集请求返回结果");
        if (r) {
            std::lock_guard<std::mutex> lk(g_mtx);
            std::printf("     字段 = %s\n", g_field_store.c_str());
            CHECK(g_field_store == "name=alice;note=hello world;",
                  "字段内容正确");
        }
    }

    // =====================================================================
    SECTION("5. multipart 文件内容正确性");
    {
        FormData fd;
        fd.add_file_content("doc", "hello.txt", "HELLO-FILE", "text/plain");

        {
            std::lock_guard<std::mutex> lk(g_mtx);
            g_file_store.clear();
            g_file_name.clear();
            g_file_type.clear();
        }
        auto r = probe.post_multipart("/file", fd);
        CHECK(r.has_value(), "文件收集请求返回结果");
        if (r) {
            std::lock_guard<std::mutex> lk(g_mtx);
            std::printf("     文件 = '%s' name='%s' type='%s'\n",
                        g_file_store.c_str(), g_file_name.c_str(),
                        g_file_type.c_str());
            CHECK(g_file_store == "HELLO-FILE", "文件内容正确");
            CHECK(g_file_name == "hello.txt", "文件名正确");
            CHECK(g_file_type == "text/plain", "Content-Type 正确");
        }
    }

    // =====================================================================
    SECTION("6. 流式请求体（原始字节流）");
    {
        g_bytes = 0;
        g_saw_last = false;
        auto r = probe.post("/ingest", "STREAMED-BODY-CONTENT", "text/plain");
        CHECK(r.has_value(), "流式请求返回结果");
        if (r) {
            CHECK(r->status == 200, "状态码 200");
            CHECK(g_bytes == 21, "收到全部字节");
            CHECK(g_saw_last, "收到 last 标记");
        }
    }

    // =====================================================================
    SECTION("7. 流式请求体 —— 大 body");
    {
        std::string big(512 * 1024, 'x');
        g_bytes = 0;
        g_saw_last = false;
        auto r = probe.post("/ingest", big, "application/octet-stream");
        CHECK(r.has_value(), "大 body 流式请求返回结果");
        if (r) {
            CHECK(r->status == 200, "状态码 200");
            CHECK(g_bytes == big.size(), "收到全部字节");
            CHECK(g_saw_last, "收到 last 标记");
        }
    }

    // =====================================================================
    SECTION("8. 流式收尾回调 on_stream_end");
    {
        g_bytes = 0;
        g_end_cb = false;
        auto r = probe.post("/ingest-end", "0123456789", "text/plain");
        CHECK(r.has_value(), "收尾回调请求返回结果");
        if (r) {
            CHECK(r->status == 200, "状态码 200");
            CHECK(g_end_cb, "收尾回调被调用");
            CHECK(r->body == "done:10", "收尾回调的响应内容正确");
        }
    }

    // =====================================================================
    SECTION("9. 流式请求体 —— 回调中止");
    {
        std::string big(64 * 1024, 'y');
        g_aborted = false;
        auto r = probe.post("/ingest-abort", big, "text/plain");
        // 中止后服务端会断开，客户端可能报错 —— 这是预期的
        std::printf("     中止标记 = %d, 客户端结果 = %s\n",
                    static_cast<int>(g_aborted), r ? "有响应" : "无响应（已中止）");
        CHECK(g_aborted, "中止被触发");
    }

    // =====================================================================
    SECTION("10. 普通 POST 仍然工作（回归）");
    {
        auto r = probe.post("/echo", "12345", "text/plain");
        CHECK(r.has_value(), "普通 POST 返回结果");
        if (r) {
            CHECK(r->status == 200, "状态码 200");
            CHECK(r->body == "len=5", "body 长度正确");
        }
    }

    // =====================================================================
    SECTION("11. 空 body");
    {
        g_bytes = 0;
        auto r = probe.post("/ingest", "", "text/plain");
        CHECK(r.has_value(), "空 body 返回结果");
        if (r) {
            CHECK(r->status == 200, "状态码 200");
        }
    }

    srv.stop();
    server.join();

    std::printf("\n通过 %d, 失败 %d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
