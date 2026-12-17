// ===========================================================================
// mws 全功能演示 —— 一个 main.cpp 展示所有 API
//
// 用法：
//   mws_demo                 # 启动服务（Ctrl+C 退出）
//   mws_demo --selftest      # 启动服务 + 跑一遍自检，退出码非 0 表示有问题
//
// 默认监听 http://127.0.0.1:18099
// ===========================================================================
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <print>
#include <string>
#include <thread>
#include <vector>

#include "mws.hpp"
#include "mws_client.hpp"
#include "mws_sse.hpp"
#include "mws_validate.hpp"
#include "mws_ws.hpp"
#include "mws_ws_client.hpp"

using namespace mws;

static const char* kBase = "http://127.0.0.1:18099";

struct EchoRequest { std::string message; };
struct EchoResponse { bool ok; std::string message; };

// ---------------------------------------------------------------------------
// 全局状态
// ---------------------------------------------------------------------------
struct AppState {
    std::shared_ptr<SseHub> hub = std::make_shared<SseHub>(128);
    std::atomic<int> request_count{0};
    std::atomic<int> sse_clients{0};
};

static AppState g_state;

// WebSocket 服务端
//
// 注意：WsServer 内部捕获了 this（裸指针），所以它的生命周期
// 必须覆盖 Server —— 用 unique_ptr 挂在文件作用域上。
struct DemoWsState {
    std::string room = "lobby";
};
static std::unique_ptr<ws::WsServer<DemoWsState>> g_ws;

static void prepare_demo_files() {
    std::error_code ec;
    std::filesystem::create_directories("public/data", ec);
    {
        std::ofstream f("public/data/file.bin", std::ios::binary | std::ios::trunc);
        f << "mws demo download";
    }
    {
        std::ofstream f("public/data/data.json", std::ios::binary | std::ios::trunc);
        f << R"({"ok":true,"service":"mws"})";
    }
}

// ===========================================================================
// 服务端
// ===========================================================================
static void setup_server(Server& srv) {
    // -----------------------------------------------------------------------
    // 1. 基础路由 + 链式响应
    // -----------------------------------------------------------------------
    srv.get("/", [](const Req&, Res& res) {
        res.text("mws demo server\n")
            .header("x-powered-by", "mws")
            .header("server", "mws/1.0");
    });

    // -----------------------------------------------------------------------
    // 2. 路由约束 + 带类型的参数
    // -----------------------------------------------------------------------
    srv.get("/users/:id<int>", [](const Req& req, Res& res) {
        int id = req.param_int("id").value_or(0);
        res.json_raw("{\"id\":" + std::to_string(id) + ",\"name\":\"user\"}");
    });

    srv.get("/posts/:slug<slug>", [](const Req& req, Res& res) {
        res.text("slug=" + std::string(req.param("slug")));
    });

    // -----------------------------------------------------------------------
    // 3. 请求校验 DSL
    // -----------------------------------------------------------------------
    srv.get("/search", [](const Req& req, Res& res) {
        auto v = validate(req)
                     .query("q", req_s().required().len(1, 64))
                     .query("page", req_i().optional().default_value("1").min(1).max(100))
                     .query("sort", req_s().optional().one_of("asc", "desc"))
                     .run();

        if (!v.ok()) {
            // ⚠️ 统一 envelope 格式。
            //    以前是 res.status(400).json_raw(v.error_json()) ——
            //    那样会把「JSON 数组」当成裸 body 发出去，
            //    格式和框架其他错误（envelope）不一致。
            res.fail(v.to_api_error());
            return;
        }
        res.json_raw("{\"q\":\"" + v.get("query.q") +
                      "\",\"page\":" + v.get("query.page") + "}");
    });

    srv.post("/users", [](const Req& req, Res& res, std::string body) {
        auto v = validate(req, body)
                     .body("name", req_s().required().len(1, 32))
                     .body("email", req_s().required().email())
                     .body("age", req_i().optional().min(0).max(150))
                     .run();

        if (!v.ok()) {
            res.fail(v.to_api_error());
            return;
        }
        res.status(201).json_raw("{\"name\":\"" + v.get("body.name") + "\"}");
    });

    // -----------------------------------------------------------------------
    // 4. 中间件（Around）+ 后置切面（After）
    // -----------------------------------------------------------------------
    srv.use([](const Req& req, Res& res, const Next& next) {
        res.header("x-request-id", "req-" + std::to_string(
            std::hash<std::thread::id>{}(std::this_thread::get_id())));
        next();
    }, order::HIGHEST);

    srv.use([](const Req& req, Res& res, const Next& next) {
        ++g_state.request_count;
        next();
    });

    // After：访问日志 + 响应头
    srv.after([](const Req& req, Res& res) {
        // ⭐ std::println 直接吃 string_view ——
        //    原来的 printf("%.*s") 需要手工传 (int)size + .data()，
        //    格式串和数据两处必须同步，错一个就是越界读。
        std::println("[after] {} {} -> {}", req.method(), req.path(),
                     res.status_code());
    }, order::LOW);

    // -----------------------------------------------------------------------
    // 5. 兜底（404 也走 after）
    // -----------------------------------------------------------------------
    srv.fallback([](const Req&, Res& res) {
        // ⚠️ 统一 envelope 格式（和其他错误一样）。
        //    以前是 res.status(404).json_raw("{\"error\":\"not found\"}") ——
        //    格式和框架其他错误不一致。
        res.fail(404, "ROUTE_NOT_FOUND", "route not found");
    });

    // -----------------------------------------------------------------------
    // 6. 流式响应
    // -----------------------------------------------------------------------
    srv.get("/stream", [](const Req&, Res& res) {
        res.header("content-type", "text/plain");
        for (int i = 0; i < 5; ++i) {
            res.write("chunk " + std::to_string(i) + "\n");
        }
        res.end_stream();
    });

    // -----------------------------------------------------------------------
    // 8. Req::json<T>（非抛异常）
    // -----------------------------------------------------------------------
    srv.post("/json-file-echo", [](const Req& req, Res& res) {
        std::string error;
        auto request = req.json<EchoRequest>(&error);
        mws::json::JsonValue out = mws::json::JsonValue::make_object();
        out["ok"] = request.has_value();
        out["message"] = request ? request->message : "";
        res.json(out);
    });

    // 9. Server response download / json_file helpers
    srv.get("/download-helper", [&](const Req&, Res& res) {
        (void)res.download("public/data/file.bin", "demo.bin");
    });
    srv.get("/api/json-file", [](const Req&, Res& res) {
        (void)res.json_file("public/data/data.json");
    });

    // -----------------------------------------------------------------------
    // 10. SSE Hub（多订阅者广播 + 断线重连）
    // -----------------------------------------------------------------------
    srv.get("/sse/:room", [](const Req& req, Res& res) {
        auto room = req.param("room");
        g_state.hub->attach(req, res, room, room);
        ++g_state.sse_clients;
    });

    srv.get("/sse-broadcast/:room/:msg", [](const Req& req, Res& res) {
        auto room = req.param("room");
        auto msg = req.param("msg");
        // topic() 返回 shared_ptr —— 持有期间 topic 一定存活
        // （否则 prune_empty_topics() 可能把它删了 -> use-after-free）
        auto topic = g_state.hub->topic(room);
        size_t n = topic ? topic->broadcast("news", msg) : 0;
        res.text("sent to " + std::to_string(n));
    });

    // -----------------------------------------------------------------------
    // 11. WebSocket（服务端）
    //
    // 注意：WsServer 内部捕获了 this（裸指针），
    // 所以它必须活得和 Server 一样久 —— 见文件作用域的 g_ws。
    // -----------------------------------------------------------------------
    g_ws = std::make_unique<ws::WsServer<DemoWsState>>(srv);
    g_ws->route("/ws", {
          .on_open = [](ws::WsServer<DemoWsState>::Conn& c) {
              auto* st = c.user_data();
              if (!st) return;   // 连接已断开，user_data 拿不到
              st->room = "lobby";
              if (!c.subscribe("lobby")) {
                  (void)c.send_text("subscribe failed");
                  return;
              }
              (void)c.send_text("welcome to lobby");
          },
        .on_message = [](ws::WsServer<DemoWsState>::Conn& c, std::string_view msg,
                         bool binary) {
            if (!binary) {
                (void)c.publish("lobby", "broadcast:" + std::string(msg));
            }
        },
    });
}

// ===========================================================================
// 自检
// ===========================================================================
static int g_pass = 0, g_fail = 0;

static void check(bool cond, const std::string& name) {
    if (cond) {
        ++g_pass;
        std::println("  [PASS] {}", name);
    } else {
        ++g_fail;
        std::println("  [FAIL] {}", name);
    }
    std::fflush(stdout);
}

static int run_selftest() {
    Client cli(kBase);
    cli.timeout(std::chrono::milliseconds(5000));

    std::println("\n=== 1. 基础路由 ===");
    {
        auto r = cli.get("/");
        check(r.has_value(), "GET / 成功");
        if (r) {
            check(r->status == 200, "状态码 200");
            check(r->body.find("mws demo") != std::string::npos, "body 正确");
            auto it = r->headers.find("x-powered-by");
            check(it != r->headers.end(), "中间件加的头存在");
        }
    }

    std::println("\n=== 2. 路由约束 ===");
    {
        auto r = cli.get("/users/42");
        check(r.has_value() && r->status == 200, "合法 int 参数通过");
        if (r) check(r->body.find("\"id\":42") != std::string::npos, "id 正确");

        auto r2 = cli.get("/users/abc");
        check(r2.has_value() && r2->status == 400, "非 int -> 400");

        auto r3 = cli.get("/posts/hello-world");
        check(r3.has_value() && r3->status == 200, "slug 通过");
    }

    std::println("\n=== 3. 校验 DSL ===");
    {
        auto r = cli.get("/search?q=test");
        check(r.has_value() && r->status == 200, "合法 query 通过");
        if (r) check(r->body.find("\"page\":1") != std::string::npos, "默认值生效");

        auto r2 = cli.get("/search");
        check(r2.has_value() && r2->status == 422, "缺 q -> 422");
        if (r2) check(r2->body.find("query.q") != std::string::npos, "错误 JSON 正确");

        auto r3 = cli.get("/search?q=test&page=999");
        check(r3.has_value() && r3->status == 422, "page 超范围 -> 422");

        auto r4 = cli.post("/users", R"({"name":"bob","email":"b@c.com"})",
                           "application/json");
        check(r4.has_value() && r4->status == 201, "合法 body -> 201");

        auto r5 = cli.post("/users", R"({"name":"bob"})", "application/json");
        check(r5.has_value() && r5->status == 422, "缺 email -> 422");
    }

    std::println("\n=== 4. 流式响应（客户端） ===");
    {
        std::string acc;
        int chunks = 0;
        auto r = cli.stream("/stream", [&](std::string_view chunk, bool last) {
            acc.append(chunk);
            if (!chunk.empty()) ++chunks;
            return true;
        });
        check(r.has_value(), "stream 成功");
        check(acc.find("chunk 0") != std::string::npos, "收到 chunk 0");
        check(acc.find("chunk 4") != std::string::npos, "收到 chunk 4");
        check(chunks >= 1, "至少一块");
    }

    std::println("\n=== 5. JSON helper / 文件响应 ===");
    {
        auto r = cli.post_json_as<EchoRequest, EchoResponse>(
            "/json-file-echo", EchoRequest{"hello"});
        check(r.has_value() && r->ok && r->message.find("hello") != std::string::npos,
              "post_json_as + Req::json");

        auto d = cli.get("/download-helper");
        check(d.has_value() && d->status == 200 &&
                  d->header("content-disposition").find("attachment") != std::string_view::npos,
              "Res::download 设置下载头");

        auto j = cli.get("/api/json-file");
        check(j.has_value() && j->status == 200 && j->is_json(),
              "Res::json_file 返回 JSON");
    }

    std::println("\n=== 6. SSE Hub ===");
    {
        // 注意：got 被**两个线程**访问 ——
        //   客户端线程 push_back，主线程读。
        // 所以必须加锁，不然是数据竞争（vector 扩容时可能崩）。
        std::mutex got_mtx;
        std::vector<std::string> got;
        // 客户端真的收到响应头了吗？
        //
        // total_subscribers() >= 1 只说明**服务端**登记了订阅，
        // 不代表**客户端**已经拿到响应 —— 广播可能在
        // stream_sse 返回前就发出去，事件会被丢掉。
        //
        // 用 on_open 回调：响应头一到就置位（连接确实建立好了），
        // 不再依赖「等第一个事件」这种有竞态的判断。
        std::atomic<bool> client_ready{false};

        std::thread th([&] {
            Client c(kBase);
            c.timeout(std::chrono::milliseconds(5000));
            (void)c.stream_sse("/sse/room1", [&](std::string_view ev,
                                           std::string_view data) {
                {
                    std::lock_guard<std::mutex> lk(got_mtx);
                    got.push_back(std::string(data));
                }
                return true;
            }, {}, {}, [&](int status,
                           const std::map<std::string, std::string>& hdrs) {
                (void)hdrs;
                client_ready = (status == 200);
            });
        });

        // 等订阅建立（服务端登记 + 客户端收到响应头）
        for (int i = 0; i < 200; ++i) {
            if (g_state.hub->total_subscribers() >= 1 && client_ready) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }

        auto br = cli.get("/sse-broadcast/room1/hello");
        (void)br;

        // 等事件到达（最多 3 秒）
        for (int i = 0; i < 60; ++i) {
            {
                std::lock_guard<std::mutex> lk(got_mtx);
                if (!got.empty()) break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }

        {
            std::lock_guard<std::mutex> lk(got_mtx);
            check(!got.empty() && got[0] == "hello", "SSE 收到广播");
        }

        g_state.hub->close_all();
        if (th.joinable()) th.join();
    }

    std::println("\n=== 7. 连接池 ===");
    {
        ConnectionPool pool(kBase, 4);
        auto r1 = pool.get("/");
        check(r1.has_value(), "池请求 1 成功");
        auto r2 = pool.get("/");
        check(r2.has_value(), "池请求 2 成功");
            auto st = pool.stats();
            check(st.reused >= 1, "连接被复用");
            // ⭐ 原来写的是 %lld，但 st.created/reused 是 int ——
            //    变参类型和格式串不匹配（UB，某些 ABI 上会读错寄存器）。
            //    std::println 按实际类型格式化，不可能再错。
            std::println("     created={} reused={}", st.created, st.reused);
    }

    std::println("\n=== 8. WebSocket 客户端 ===");
    {
        ws::WsClient wsc("ws://127.0.0.1:18099/ws");
        std::vector<std::string> msgs;
        wsc.on_text([&](std::string_view m) { msgs.push_back(std::string(m)); });

        bool ok = wsc.connect();
        check(ok, "WS 连接成功");
          if (ok) {
              (void)wsc.send_text("hi");
            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (msgs.empty() && std::chrono::steady_clock::now() < deadline) {
                auto m = wsc.recv(std::chrono::milliseconds(100));
                if (m) break;
            }
            check(!msgs.empty(), "收到 WS 消息");
            if (!msgs.empty()) {
                    std::println("     首条: {}", msgs[0]);
                check(msgs[0].find("welcome") != std::string::npos, "收到欢迎消息");
            }
            wsc.close();
        }
    }

    std::println("\n=== 9. 404 走 fallback + after ===");
    {
        auto r = cli.get("/__not_exist__");
        check(r.has_value() && r->status == 404, "404 状态码");
        if (r) check(r->body.find("not found") != std::string::npos, "fallback body");
    }

        std::println("\n===== 自检: {} 通过, {} 失败 =====", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}

// ===========================================================================
// main
// ===========================================================================
int main(int argc, char** argv) {
    prepare_demo_files();

    bool selftest = false;
    int port = 18099;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--selftest") == 0) selftest = true;
        else if (std::strncmp(argv[i], "--port=", 7) == 0) port = atoi(argv[i] + 7);
    }

    Server srv;
    setup_server(srv);

    std::thread server([&] { srv.run("127.0.0.1", static_cast<uint16_t>(port)); });
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    int rc = 0;
    if (selftest) {
        rc = run_selftest();
    } else {
            std::println("\nmws demo server 正在运行: http://127.0.0.1:{}", port);
        std::println("按 Ctrl+C 退出\n");
        server.join();
    }

    if (selftest) {
        srv.stop();
        server.join();
    }
    return rc;
}
