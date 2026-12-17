// StaticFiles 挂载优先级回归测试
//
// 覆盖的问题：StaticFiles::serve() 注册通配路由时，
// 会不会和 mws 自己的 catch-all（兜底路由 / 带约束路由）互相顶掉。
//
// uWS 的路由树：
//   * 方法级：root.children 里 "ANY"(*) 排最后，具体方法排前面
//   * 模式级：同一方法节点下，通配 "*" 排在静态段之后
//
// ⚠️ 关键约束：HttpRouter::add() 开头会 remove(同 pattern + 同优先级)，
//    所以**两个 any("/*") 会互相替换**。
//    mws 的兜底路由走的也是 ANY 方法节点的 "/*"，
//    因此 StaticFiles 必须用具体的 GET / HEAD 方法，
//    否则会把兜底路由顶掉。
#include "mws.hpp"
#include "mws_client.hpp"
#include "mws_stream.hpp"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

using namespace mws;

static int g_pass = 0, g_fail = 0;
static void check(bool cond, const char* name, const std::string& extra = "") {
    if (cond) { ++g_pass; std::printf("  [PASS] %s\n", name); }
    else { ++g_fail; std::printf("  [FAIL] %s %s\n", name, extra.c_str()); }
    std::fflush(stdout);
}

static const char* kBase = "http://127.0.0.1:18196";

int main() {
    // ---- 准备一个临时静态目录 ----
    std::filesystem::path root =
        std::filesystem::temp_directory_path() / "mws_static_test";
    std::filesystem::create_directories(root);
    {
        std::ofstream f(root / "hello.txt");
        f << "static-content";
    }
    {
        std::ofstream f(root / "data.json");
        f << "{\"ok\":true}";
    }

    Server srv;

    // 静态文件服务（内部注册 GET "/*" + HEAD "/*"）
    staticfiles::StaticFiles files{root.string()};
    files.serve(srv, "/static");

    // 普通路由
    srv.get("/api/hello", [](const Req&, Res& res) { res.text("api-hello"); });
    srv.get("/api/json-file", [&root](const Req&, Res& res) {
        res.json_file(root / "data.json");
    });

    // 兜底路由
    srv.fallback([](const Req& req, Res& res) {
        res.text("fallback:" + std::string(req.path()));
    });

    std::thread th([&srv]() { srv.run("127.0.0.1", 18196); });
    std::this_thread::sleep_for(std::chrono::milliseconds(400));

    {
        Client cli(kBase);
        cli.timeout(std::chrono::seconds(5));

        // 1. 普通 GET 路由（不能被 /* 遮蔽）
        auto r = cli.get("/api/hello");
        check(r && r->status == 200, "/api/hello -> 200");
        check(r && r->body == "api-hello", "/api/hello body 正确",
              r ? ("body=" + r->body) : "no response");

        // 2. 静态文件（核心回归点）
        auto r2 = cli.get("/static/hello.txt");
        check(r2 && r2->status == 200, "/static/hello.txt -> 200",
              r2 ? ("status=" + std::to_string(r2->status)) : "no response");
        check(r2 && r2->body == "static-content", "/static/hello.txt 内容正确",
              r2 ? ("body=" + r2->body) : "no response");

        // 3. HEAD 静态文件（不能有 body，但状态码要对）
        auto r3 = cli.head("/static/hello.txt");
        check(r3 && r3->status == 200, "HEAD /static/hello.txt -> 200",
              r3 ? ("status=" + std::to_string(r3->status)) : "no response");

        // 4. 路径穿越防护
        auto r4 = cli.get("/static/../secret.txt");
        check(!r4 || r4->status == 403 || r4->status == 404,
              "路径穿越被拒绝（403/404）",
              r4 ? ("status=" + std::to_string(r4->status)) : "no response");

        // 5. json_file 便捷响应
        auto rj = cli.get("/api/json-file");
        check(rj && rj->status == 200 && rj->body == "{\"ok\":true}",
              "Res::json_file 返回 JSON 文件内容",
              rj ? ("body=" + rj->body) : "no response");

        // 6. 兜底路由对 **非 GET/HEAD** 方法仍然生效
        //    （GET 未命中会落到静态服务的 404 —— 这是 get("/*") 的已知代价，
        //      但兜底路由本身不能被顶掉）
        auto r5 = cli.post("/whatever", "x=1");
        check(r5 && r5->status == 200 && r5->body == "fallback:/whatever",
              "POST 未命中走兜底路由（兜底没被静态服务顶掉）",
              r5 ? ("status=" + std::to_string(r5->status) + " body=" + r5->body)
                 : "no response");
    }

    srv.stop();
    th.join();

    std::error_code ec;
    std::filesystem::remove_all(root, ec);

    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
