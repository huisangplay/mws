// ===========================================================================
// mws 演示 —— 完整功能总览
//
// 本文件把 mws 的所有能力集中演示一遍：
//
//   1.  AOP / 切面（Around + Before、优先级顺序、请求作用域数据）
//   2.  中间件（CORS、访问日志、压缩、限流、健康检查）
//   3.  SSE（Server-Sent Events）—— 服务器主动推送
//   4.  Content Provider —— 零拷贝流式响应
//   5.  文件流式传输 + HTTP Range（206 / 416 / ETag / 304）
//   6.  静态文件 + 目录列表
//   7.  自定义 HTTP 方法（PURGE / PROPFIND / REPORT）
//   8.  Accept 拦截器（IP 黑名单 + X-Forwarded-For）
//   9.  Expect: 100-continue（上传前先校验）
//  10. 自定义线程池注入
//  11. 多地址绑定（IPv4 + IPv6 双栈）
//  12. 路由分组 / 参数路由 / 反射序列化
//  13. WebSocket（类型化状态 + 主题广播）
//  14. HTTP 客户端（自动解压、重定向、JSON、表单、文件上传）
//  15. 优雅退出（Ctrl+C）
//
// 启动：
//   cmake --build build && ./build/demo.exe
//
// 测试（PowerShell / curl）：
//   curl -i http://127.0.0.1:38082/api/hello
//   curl -i http://127.0.0.1:38082/api/profile                 # 401（切面短路）
//   curl -i -H "x-token: valid" http://127.0.0.1:38082/api/profile
//   curl -i http://127.0.0.1:38082/api/order                    # HNL（优先级顺序）
//   curl -i http://127.0.0.1:38082/events                       # SSE（按住 Ctrl+C 断开）
//   curl -i http://127.0.0.1:38082/stream                       # Content Provider
//   curl -i -r 0-99 http://127.0.0.1:38082/download/file.bin   # 206 Partial Content
//   curl -i -r 999999999- http://127.0.0.1:38082/download/file.bin  # 416
//   curl -i http://127.0.0.1:38082/static/                      # 目录列表
//   curl -i -X PURGE http://127.0.0.1:38082/cache/warm
//   curl -i -X REPORT -H "Expect: 100-continue" --data "x" http://127.0.0.1:38082/report
//   curl -i -H "Accept-Encoding: br" http://127.0.0.1:38082/api/big   # Brotli
//   curl -i -H "Accept-Encoding: zstd" http://127.0.0.1:38082/api/big # Zstd
// ===========================================================================
#include "mws.hpp"
#include "mws_client.hpp"
#include "mws_compress.hpp"
#include "mws_middleware.hpp"
#include "mws_signal.hpp"
#include "mws_stream.hpp"
#include "mws_ws.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <print>
#include <string>
#include <thread>
#include <vector>

// ===========================================================================
// 业务对象（C++26 静态反射自动序列化）
// ===========================================================================
struct User {
    int id;
    std::string name;
    std::vector<std::string> roles;
};

// ===========================================================================
// 请求作用域数据（切面注入 -> handler 读取）
//
// 注意：这个类型必须定义在 **命名空间作用域**。
// 如果定义在切面的 operator() 内部（局部 struct），
// handler 里再写一遍就是「两个不同的类型」，dynamic_cast 会失败。
// ===========================================================================
struct Identity {
    int user_id;
    std::string role;
};

// ===========================================================================
// WebSocket 每连接状态
// ===========================================================================
struct WsState {
    std::string room;
};

// ===========================================================================
// 切面 1：认证（Around，可短路）
// ===========================================================================
struct AuthAspect {
    void operator()(const mws::Req& req, mws::Res& res, const mws::Next& next) const {
        std::string_view token = req.header("x-token");
        if (token != "valid") {
            res.fail(mws::status::UNAUTHORIZED, "invalid token");
            return;  // 短路：不调用 next()，链在这里终止
        }
        // 认证通过 -> 解析出用户身份，挂到请求上（这就是 AOP 的核心价值）
        req.set("identity", Identity{42, "admin"});
        next();
    }
};

// ===========================================================================
// 切面 2：耗时统计（Around，next() 前后的代码都能执行）
// ===========================================================================
struct TimingAspect {
    void operator()(const mws::Req&, mws::Res& res, const mws::Next& next) const {
        auto t0 = std::chrono::steady_clock::now();
        next();  // <- 前置逻辑
        auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                      std::chrono::steady_clock::now() - t0)
                      .count();
        res.header("x-elapsed-us", std::to_string(us));  // <- 后置逻辑
    }
};

// ===========================================================================
// 切面 3：限流（Before 切面，只读 Req）
// ===========================================================================
struct RateLimitAspect {
    void operator()(const mws::Req& req, mws::Res& res) const {
        if (req.header("x-block") == "1") {
            res.fail(mws::status::TOO_MANY_REQUESTS, "rate limited");
        }
    }
};

// ===========================================================================
// 准备演示用的目录和文件
// ===========================================================================
static void prepare_demo_files() {
    namespace fs = std::filesystem;
    std::error_code ec;

    fs::create_directories("public/sub", ec);
    fs::create_directories("public/data", ec);

    // index.html
    {
        FILE* f = nullptr;
        if (fopen_s(&f, "public/index.html", "wb") == 0 && f) {
            const char* html =
                "<!doctype html><html><head><meta charset=utf-8>"
                "<title>mws demo</title></head><body>"
                "<h1>mws demo</h1>"
                "<p>uWebSockets + C++26 反射的单文件 Web 框架</p>"
                "<ul>"
                "<li><a href=\"/api/hello\">/api/hello</a></li>"
                "<li><a href=\"/events\">/events (SSE)</a></li>"
                "<li><a href=\"/stream\">/stream (Content Provider)</a></li>"
                "<li><a href=\"/download/file.bin\">/download/file.bin</a></li>"
                "<li><a href=\"/static/\">/static/ (目录列表)</a></li>"
                "</ul></body></html>";
            fwrite(html, 1, strlen(html), f);
            fclose(f);
        }
    }

    // 一个 1MB 的二进制文件，用来演示 Range 请求
    {
        FILE* f = nullptr;
        if (fopen_s(&f, "public/data/file.bin", "wb") == 0 && f) {
            std::vector<unsigned char> buf(1024 * 1024);
            for (size_t i = 0; i < buf.size(); ++i) {
                buf[i] = static_cast<unsigned char>((i * 31 + (i >> 8)) & 0xFF);
            }
            fwrite(buf.data(), 1, buf.size(), f);
            fclose(f);
        }
    }

    // JSON 文件：演示 Res::json_file + config::from_file
    {
        std::ofstream f("public/data/data.json", std::ios::binary | std::ios::trunc);
        f << R"({"ok":true,"service":"mws"})";
    }

    // 子目录里的文件（演示目录列表的嵌套）
    {
        FILE* f = nullptr;
        if (fopen_s(&f, "public/sub/readme.txt", "wb") == 0 && f) {
            const char* txt = "nested file for directory listing demo\n";
            fwrite(txt, 1, strlen(txt), f);
            fclose(f);
        }
    }
}

// ===========================================================================
// 演示用的大文本（压缩 / Content Provider）
// ===========================================================================
static std::string make_big_text(size_t repeats = 400) {
    std::string s;
    s.reserve(repeats * 45);
    for (size_t i = 0; i < repeats; ++i) {
        s += "The quick brown fox jumps over the lazy dog. ";
    }
    return s;
}

int main() {
    prepare_demo_files();

    mws::Server srv;

    // ------------------------------------------------------------------
    // 10. 自定义线程池注入
    //
    // 默认线程池大小 = 硬件并发数。这里显式给一个固定大小，
    // 方便观察行为 / 在测试里让行为可复现。
    // ------------------------------------------------------------------
    {
        mws::ThreadPool pool(4);
        srv.thread_pool(std::move(pool));
    }

    // ------------------------------------------------------------------
    // 8. Accept 拦截器（IP 黑名单 + X-Forwarded-For 支持）
    //
    // 演示逻辑：
    //   * 直连时黑名单掉 10.0.0.5
    //   * 走反向代理时（带 X-Forwarded-For）黑名单掉 192.168.1.100
    //
    // 生产环境注意：X-Forwarded-For 是客户端可伪造的头，
    // 只有确认请求来自可信代理时才应该采信它。
    // ------------------------------------------------------------------
    srv.accept_filter(
        [](std::string_view ip, std::string_view xff) {
            // xff 形如 "203.0.113.7, 10.0.0.1"，取第一个
            std::string_view client = xff;
            size_t comma = xff.find(',');
            if (comma != std::string_view::npos) client = xff.substr(0, comma);
            while (!client.empty() && client.front() == ' ') client.remove_prefix(1);

            if (client == "192.168.1.100") return false;   // 黑名单（代理看到的真实 IP）
            if (xff.empty() && ip == "10.0.0.5") return false;  // 黑名单（直连）
            return true;
        },
        /*use_xff=*/true);
    srv.reject_status(mws::status::FORBIDDEN);

    // ------------------------------------------------------------------
    // AOP 1：全局切面（最高优先级 —— 请求 ID 注入）
    // ------------------------------------------------------------------
    srv.use(
        [](const mws::Req& req, mws::Res&, const mws::Next& next) {
            req.set("trace_id", "trace-" + std::to_string(req.header("x-req-id").size()));
            next();
        },
        mws::order::HIGHEST);

    // ------------------------------------------------------------------
    // AOP 2：访问日志（最低优先级 —— 能拿到最终状态码）
    //
    // 第三个参数是采样率：1 = 全记，10 = 每 10 个记 1 个。
    // 高 QPS 服务建议采样（全量日志本身就会成为瓶颈）。
    // ------------------------------------------------------------------
    mws::mw::access_log(srv, {}, 1);

    // ------------------------------------------------------------------
    // AOP 3：per-route 切面（只作用于这一个路由）
    // ------------------------------------------------------------------
    srv.get("/api/profile",
            [](const mws::Req& req, mws::Res& res) {
                auto* id = req.get<Identity>("identity");
                if (!id) {
                    res.fail(mws::status::INTERNAL_SERVER_ERROR, "no identity");
                    return;
                }
                res.json(User{id->user_id, id->role, {"admin", "dev"}});
            },
            AuthAspect{}, TimingAspect{});

    // ------------------------------------------------------------------
    // AOP 4：切面 + 带 body 的 handler
    // ------------------------------------------------------------------
    srv.post("/api/admin",
             [](const mws::Req& req, mws::Res& res, std::string body) {
                 res.json(std::map<std::string, std::string>{
                     {"body", body},
                     {"trace_id", req.get_or<std::string>("trace_id", "")},
                 });
             },
             AuthAspect{});

    // ------------------------------------------------------------------
    // AOP 5：优先级顺序演示
    //   期望执行顺序：HIGHEST -> NORMAL -> LOW -> LOWEST
    //   用「请求作用域数据」记录顺序（header 只能设一次，不适合累积）
    // ------------------------------------------------------------------
    srv.use(
        [](const mws::Req& req, mws::Res& res, const mws::Next& next) {
            res.header("x-trace", "on");
            req.set("chain", std::string("H"));
            next();
        },
        mws::order::HIGHEST);

    srv.use(
        [](const mws::Req& req, mws::Res&, const mws::Next& next) {
            auto* chain = req.get<std::string>("chain");
            std::string cur = chain ? *chain : "";
            cur += "N";
            req.set("chain", cur);
            next();
        },
        mws::order::NORMAL);

    srv.use(
        [](const mws::Req& req, mws::Res&, const mws::Next& next) {
            auto* chain = req.get<std::string>("chain");
            std::string cur = chain ? *chain : "";
            cur += "L";
            req.set("chain", cur);
            next();
        },
        mws::order::LOW);

    srv.get("/api/order", [](const mws::Req& req, mws::Res& res) {
        res.text(req.get_or<std::string>("chain", "none"));
    });

    // ------------------------------------------------------------------
    // AOP 6：Before 切面（只读 Req，不环绕）
    // ------------------------------------------------------------------
    srv.get("/api/limited", [](const mws::Req&, mws::Res& res) {
        res.text("not limited");
    }, RateLimitAspect{});

    // ------------------------------------------------------------------
    // CORS（预检走显式 OPTIONS 路由，实际请求走中间件）
    // ------------------------------------------------------------------
    mws::mw::cors(srv, std::vector<std::string>{"*"});

    srv.get("/api/cors", [](const mws::Req&, mws::Res& res) {
        res.json(std::map<std::string, std::string>{{"ok", "1"}});
    });

    // ------------------------------------------------------------------
    // 6. 静态文件 + 目录列表（挂到 /static）
    //
    //   /static/index.html  -> 文件（带 ETag / 304 / Range）
    //   /static/            -> 目录列表 HTML
    //   /static/sub/        -> 子目录列表
    // ------------------------------------------------------------------
    mws::staticfiles::StaticFiles files{"./public"};
    files.directory_listing(true);
    files.serve(srv, "/static");

    srv.get("/api/hello", [](const mws::Req&, mws::Res& res) {
        res.text("hello mws");
    });

    // ------------------------------------------------------------------
    // 2. 压缩中间件（自动内容协商：zstd > br > gzip > deflate）
    //
    // 只有客户端带对应的 Accept-Encoding 才会压，
    // 而且只压「够大 + 可压缩类型」的响应。
    // ------------------------------------------------------------------
    mws::compress::compress_all(srv, {.min_size = 512});

    srv.get("/api/big", [](const mws::Req&, mws::Res& res) {
        res.json(std::map<std::string, std::string>{{"data", make_big_text()}});
    });

    // ------------------------------------------------------------------
    // 健康检查（K8s 探针）
    // ------------------------------------------------------------------
    auto health = std::make_shared<mws::mw::HealthState>();
    mws::mw::health_check(srv, health);

    // ------------------------------------------------------------------
    // 限流（令牌桶：20 次/秒，突发 40）
    //
    // 只作用于 /api/limited 前缀 —— 静态文件、健康检查等不该被限流。
    // ------------------------------------------------------------------
    auto limiter = std::make_shared<mws::mw::ratelimit::TokenBucket>(20, 40);
    srv.use("/api/limited",
            mws::as_middleware(
                [limiter](const mws::Req&, mws::Res& res, const mws::Next& next) {
                    auto r = limiter->acquire("global");
                    if (!r.allowed) {
                        res.status(429);
                        res.header("retry-after", std::to_string(r.retry_after));
                        res.header("x-ratelimit-limit", "0");
                        res.header("x-ratelimit-remaining", "0");

                        // ⚠️ 统一 envelope 格式。
                        //    以前是 res.json(map<string,string>)，有两个问题：
                        //      1. 格式和框架其他错误不一致
                        //      2. map<string,string> 强制所有值都是字符串 ——
                        //         "retry_after" 变成 "3" 而不是数字 3
                        mws::ApiError e = mws::Err::make(429, "TOO_MANY_REQUESTS",
                                                         "too many requests");
                        mws::detail::JsonValue d = mws::detail::JsonValue::make_object();
                        d["retry_after"] = static_cast<double>(r.retry_after);
                        e.set_details(std::move(d));
                        res.fail(e);
                        return;
                    }
                    res.header("x-ratelimit-remaining", std::to_string(r.remaining));
                    next();
                },
                mws::order::HIGH));

    // ------------------------------------------------------------------
    // 路由分组（路径前缀）
    // ------------------------------------------------------------------
    auto api = srv.group("/api/v1");
    api.get("/ping", [](const mws::Req&, mws::Res& res) {
        res.text("pong");
    });
    api.get("/users/:id", [](const mws::Req& req, mws::Res& res) {
        res.json(User{std::stoi(std::string(req.param("id"))), "bob", {"user"}});
    });

    // 嵌套分组
    auto admin = api.group("/admin");
    admin.get("/stats", [](const mws::Req&, mws::Res& res) {
        res.json(std::map<std::string, int>{{"users", 128}, {"requests", 4096}});
    });

    // ------------------------------------------------------------------
    // 表单解析
    // ------------------------------------------------------------------
    srv.post("/api/form", [](const mws::Req& req, mws::Res& res, std::string body) {
        auto fields = mws::mw::FormParser::parse_urlencoded(body);
        std::map<std::string, std::string> out(fields.begin(), fields.end());
        res.json(out);
    });

    // ------------------------------------------------------------------
    // 重定向
    // ------------------------------------------------------------------
    srv.get("/api/old", [](const mws::Req&, mws::Res& res) {
        res.redirect("/api/v1/ping");
    });

    // ------------------------------------------------------------------
    // Cookie
    // ------------------------------------------------------------------
    srv.get("/api/cookie", [](const mws::Req& req, mws::Res& res) {
        res.json(std::map<std::string, std::string>{
            {"session", std::string(req.cookie("session"))},
        });
    });
    srv.get("/api/setcookie", [](const mws::Req&, mws::Res& res) {
        res.cookie("session", "abc123", {{"Path", "/"}, {"HttpOnly", ""}});
        res.text("cookie set");
    });

    // ------------------------------------------------------------------
    // URL 编解码
    // ------------------------------------------------------------------
    srv.get("/api/url", [](const mws::Req& req, mws::Res& res) {
        res.json(std::map<std::string, std::string>{
            {"encoded", mws::url::encode(std::string(req.query("q")))},
            {"decoded", std::string(req.query("q"))},
        });
    });

    // ------------------------------------------------------------------
    // 3. SSE（Server-Sent Events）
    //
    // 服务器主动推送。客户端用 EventSource 连接：
    //   new EventSource("http://127.0.0.1:38082/events")
    //
    // 每 1 秒推一条，共推 10 条后结束。
    // ------------------------------------------------------------------
    srv.get("/events", [](const mws::Req&, mws::Res& res) {
        auto sse = res.sse(std::chrono::milliseconds(3000));
        if (!sse) return;

        // 立刻推一条，客户端能马上看到
        sse->send_event("hello", "connected to mws SSE");
        sse->retry(std::chrono::milliseconds(3000));

        // 把推送任务搬到后台线程。
        //
        // 关键点（uWS Corking Rules）：
        //   res.sse() 之后 socket 已经被 "cork"（挂起），
        //   必须在**同一个事件循环迭代内** uncork（写数据或 end）。
        //   所以后台线程里绝不能同步 sleep —— 那会把事件循环卡住，
        //   导致 "Cork buffer must not be held across event loop iterations" 崩溃。
        //
        // 正确做法：用 res.async() 把任务交给线程池，
        // 线程池里的任务只做「等一会儿 -> 写」，不阻塞事件循环。
        std::thread([sse = std::move(sse)]() mutable {
            for (int i = 1; i <= 10; ++i) {
                if (sse->closed()) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(1000));
                if (sse->closed()) break;
                sse->send_event("tick", "n=" + std::to_string(i));
            }
            sse->done();  // 结束 chunked 响应
        }).detach();
    });

    // ------------------------------------------------------------------
    // 4. Content Provider（内容提供者）
    //
    // 不把整个响应拼到内存里，而是「要多少给多少」。
    // uWS 会按需多次回调 provider，把数据写进 socket。
    //
    // 这里模拟一个 1MB 的日志文件被分块读取。
    // 支持 Range 请求（自动 206 + Content-Range）。
    // ------------------------------------------------------------------
    srv.get("/stream", [](const mws::Req&, mws::Res& res) {
        const size_t total = 64 * 1024;  // 64KB
        const std::string chunk = "0123456789abcdefghijklmnopqrstuvwxyz";

        (void)res.content_provider(
            total,
            [chunk](size_t offset, size_t len, auto& sink) {
                // 契约：给我 [offset, offset+len) 这一段，你把能给的都写进 sink
                size_t remaining = len;
                size_t pos = offset;
                while (remaining > 0) {
                    size_t in_chunk = pos % chunk.size();
                    size_t take = std::min(remaining, chunk.size() - in_chunk);
                    sink.write(chunk.data() + in_chunk, take);
                    pos += take;
                    remaining -= take;
                    if (sink.closed()) break;   // 客户端断了就别写了
                }
            },
            "text/plain; charset=utf-8");
    });

    // ------------------------------------------------------------------
    // 5. 文件流式传输 + HTTP Range
    //
    //   res.file() 内部处理：
    //     * Range: bytes=0-99      -> 206 + Content-Range
    //     * Range: bytes=-100       -> 206（后缀范围）
    //     * Range: bytes=100-       -> 206（开放结尾）
    //     * Range 不可满足           -> 416 + Content-Range: bytes */total
    //     * If-None-Match 命中      -> 304
    // ------------------------------------------------------------------
    srv.get("/download/file.bin", [](const mws::Req&, mws::Res& res) {
        std::filesystem::path p = "./public/data/file.bin";
        std::error_code ec;
        if (!std::filesystem::is_regular_file(p, ec)) {
            res.fail(mws::status::NOT_FOUND, "file not found");
            return;
        }
        res.type("application/octet-stream");
        res.header("Content-Disposition", "attachment; filename=\"file.bin\"");
        (void)res.file(p);
    });

    // 6. JSON 文件响应 + 配置统一入口
    // ------------------------------------------------------------------
    srv.get("/api/json-file", [](const mws::Req&, mws::Res& res) {
        (void)res.json_file("./public/data/data.json");
    });

    // ------------------------------------------------------------------
    // 7. 自定义 HTTP 方法
    //
    // uWS 只认识标准方法，所以这里用 catch-all 路由 + 方法名匹配。
    // ------------------------------------------------------------------
    srv.method("PURGE", "/cache/warm", [](const mws::Req&, mws::Res& res) {
        res.json(std::map<std::string, std::string>{
            {"action", "purge"},
            {"status", "done"},
        });
    });

    srv.method("PROPFIND", "/dav/", [](const mws::Req&, mws::Res& res) {
        res.text("PROPFIND: collection listing");
    });

    srv.method("REPORT", "/report", [](const mws::Req&, mws::Res& res,
                                       std::string body) {
        res.json(std::map<std::string, std::string>{
            {"received", std::to_string(body.size())},
        });
    });

    // ------------------------------------------------------------------
    // 9. Expect: 100-continue
    //
    // 默认 uWS 会自动回 100 Continue。
    // 关掉自动应答后，可以在真正收 body 之前先校验
    // （比如配额满了就别浪费带宽上传）。
    //
    // 客户端要显式带 Expect: 100-continue 才会触发。
    // ------------------------------------------------------------------
    srv.auto_expect_continue(false);
    srv.expect_handler([](const mws::Req& req, mws::Res& res) {
        // 这里可以检查 Content-Length / 配额 / 权限
        auto len = req.header("content-length");
        if (len == "999999999") {
            res.reject_expect();  // 417 Expectation Failed -> 客户端不发 body
            return false;
        }
        res.continue_();     // 手动回 100 Continue -> 客户端开始发 body
        return true;
    });

    // ------------------------------------------------------------------
    // 13. WebSocket（带类型化的每连接状态 + 主题广播）
    // ------------------------------------------------------------------
    mws::ws::WsServer<WsState> ws(srv);
    ws.route("/ws", {
          .on_open = [](mws::ws::WsServer<WsState>::Conn& c) {
              auto* st = c.user_data();
              if (!st) return;   // 连接已断开，user_data 拿不到
              st->room = "lobby";
              if (!c.subscribe("lobby")) {
                  (void)c.send_text("subscribe failed");
                  return;
              }
              (void)c.send_text("welcome to mws websocket");
          },
        .on_message = [](mws::ws::WsServer<WsState>::Conn& c, std::string_view msg,
                         bool is_text) {
            if (is_text) {
                // 广播给房间里的所有人（不含自己）
                (void)c.publish("lobby", std::string("broadcast:") + std::string(msg));
            } else {
                (void)c.send_binary(msg);
            }
        },
        .on_close = [](mws::ws::WsServer<WsState>::Conn& c, const mws::ws::CloseInfo& info) {
            std::println("[ws] closed code={} reason={}", info.code, info.reason);
            std::fflush(stdout);
        },
    });

    // ------------------------------------------------------------------
    // 15. 优雅退出（Ctrl+C）
    // ------------------------------------------------------------------
    (void)mws::signal::on_shutdown([&srv] {
        std::puts("[mws] shutting down...");
        srv.stop();
    });

    // ------------------------------------------------------------------
    // 11. 多地址绑定（IPv4 + IPv6 双栈）
    //
    // 共享同一套路由和线程池，只是多开几个 listen socket。
    // 任何一个绑定失败都不影响其它地址。
    // ------------------------------------------------------------------
    srv.run_multi({
        {"127.0.0.1", 38082},
        {"127.0.0.1", 38083},
    });

    return 0;
}
