# mws —— 单头文件风格的 C++26 Web 框架

基于 [uWebSockets](https://github.com/uNetworking/uWebSockets) / [uSockets](https://github.com/uNetworking/uSockets)
的易用封装层。目标是「像 cpp-httplib 一样随手就能写，但性能和架构强一档」。

- **事件驱动**：单线程事件循环 + 线程池，不是「一连接一线程」
- **零拷贝路由**：uWS 原生路由，带约束的路由走内部匹配器
- **C++26 反射 JSON**：结构体自动序列化 / 反序列化（编译器不支持时可用 ADL 自由函数等效替代）
- **完整客户端**：连接池、Keep-Alive、重试退避、代理、Cookie jar、WebSocket、流式响应、SSE
- **AOP**：中间件（Around/Before）+ 后置切面（After）
- **声明式校验**：query / param / header / body 一行声明，全量错误收集
- **大文件不占内存**：服务端 multipart 流式落盘 / 流式请求体

> **HTTPS 暂不支持**（`LIBUS_NO_SSL`）。请用 nginx / Caddy 反代终止 TLS。

---

## 一、目录结构

```
cpp_web_demo/
├── include/mws/      ← 24 个公开头文件（对外 API）
├── include/logger.hpp ← 自研日志库（框架不依赖，可选）
├── vendor/           ← 本地化依赖（头文件 + 预编译静态库）—— 离线构建用
├── tests/            ← 70 个已跟踪测试源文件 + 2 个诊断辅助文件（ctest 共注册 58 项，含 1 个文档自检；另有 tests/release/ 发布冒烟测试）
│   └── release/      ← 发布产物的冒烟测试（只用 build/release/ 编译）
├── examples/         ← 4 个演示程序
├── tools/            ← 辅助脚本（压测 / WS 客户端 / vendor 重建 / 发布打包 / include guard）
├── public/           ← 演示程序运行时生成的静态文件（.gitignore 已忽略，可删除）
├── CMakeLists.txt
└── run_tests.ps1     ← 回归测试脚本
```

### 公开头文件

`include/mws/` 就是 include 路径，所以直接写 `#include "mws.hpp"`。

| 文件 | 内容 | 依赖 |
|---|---|---|
| `mws_crypto.hpp` | HMAC / PBKDF2 / 安全比较等加密工具 | 内部（`mws_middleware.hpp` 认证工具已内建） |
| `mws_static_bridge.hpp` | toml++ 静态库桥接（可选独立使用） | 内部（源码静态库已内建） |
| `mws.hpp` | 核心：`Server` / `Req` / `Res` / 路由 / 中间件 / 切面 | 服务端必需 |
| `mws_client.hpp` | HTTP 客户端：`Client` / `ConnectionPool` / 流式 / 压缩 / 重试 / 代理 | 客户端时 include |
| `mws_client.hpp` 里的 `mws::http` | HTTP 协议辅助函数（cookie 匹配 / URL 解析 / Location 解析）—— 公开可复用 | 客户端时 include |
| `mws_multipart.hpp` | multipart/form-data 增量解析器 + 流式落盘 | 用大文件上传时 include |
| `mws_result.hpp` | 统一错误类型 `ApiError` / `Result<T>`（错误工厂 `Err::*`） | 服务端必需（`mws.hpp` 已内建） |
| `mws_ws.hpp` | 服务端 WebSocket（主题 pub/sub、连接状态模板、子协议） | 用 WS 时 include |
| `mws_ws_client.hpp` | 客户端 WebSocket（RFC 6455 握手 + 帧编解码 + 压缩） | 用 WS 客户端时 include |
| `mws_sse.hpp` | SSE Hub：多订阅者广播 + Last-Event-ID 断线重连 | 用 SSE Hub 时 include |
| `mws_validate.hpp` | 请求校验 DSL | 用校验时 include |
| `mws_middleware.hpp` | CORS / 访问日志 / 表单解析 / 限流 / 健康检查 | 可选 |
| `mws_stream.hpp` | 静态文件服务 / 目录列表 | 可选 |
| `mws_compress.hpp` | gzip / br / zstd 压缩中间件 | 可选 |
| `mws_logging.hpp` | 访问日志接入 `logger.hpp` 的适配器（可选胶水） | 可选 |
| `mws_signal.hpp` | 优雅退出（SIGINT / SIGTERM） | 可选 |
| `mws_json.hpp` | JSON 解析 / 序列化（纯数据处理） | 内部（`mws.hpp` 已内建） |
| `mws_time.hpp` | 日期时间工具（HTTP 日期 / ISO 8601 / 时长解析） | 可选（独立可用，零依赖） |
| `mws_config.hpp` | 配置解析（环境变量 / `.env` / INI + 类型安全 + 错误收集） | 可选（独立可用，零依赖） |
| `mws_url.hpp` | URL 编解码（纯字符串操作） | 内部（`mws.hpp` 已内建） |
| `mws_http.hpp` | HTTP 协议头语义（Range / ETag / Content-Type / Content-Encoding 参数） | 内部（`mws.hpp` 已内建） |
| `mws_decompress.hpp` | 内容解码（gzip / deflate / br / zstd，流式 + 一次性） | 内部（客户端已内建） |
| `mws_str.hpp` | 内部共用的字符串工具（小写 / trim / base64 / 布尔解析） | 内部（`mws.hpp` 已内建） |
| `mws_router.hpp` | 路由约束 / 元数据（OpenAPI JSON） | 内部（`mws.hpp` 已内建） |
| `mws_tls.hpp` | 线程局部存储安全封装（规避 MinGW-w64 `thread_local` 析构崩溃） | 内部（`mws.hpp` 已内建） |

`include/logger.hpp` 是自研的日志库（spdlog 风格），**框架不依赖它**。

### 依赖分层（重要）

```
mws_str.hpp ──┐
mws_url.hpp  ──┼──> mws_json.hpp ──┐
               │                    │
               └────────────────────┼──> mws_client.hpp  ← 不依赖 uWS！
                                    │    mws_ws_client.hpp
mws_http.hpp ───────────────────────┤
mws_decompress.hpp ─────────────────┤   （gzip/br/zstd 解压）
mws_router.hpp ─────────────────────┤
mws_multipart.hpp ──────────────────┘
                                    │
                                    └──> mws.hpp ──> 服务端全部功能
```

**纯客户端程序**（爬虫、调用第三方 API、CI 脚本）只需要：

```cpp
#include "mws_client.hpp"     // 不拉进 uWS / 服务端
```

编译时间从 ~3.1s 降到 ~1.8s，且不需要 uWebSockets 依赖。

> **include guard 约定**：每个头文件除了 `#pragma once`，还带一个
> **同名宏 guard**（`mws_str.hpp` → `MWS_MOD_STR`）。
>
> 为什么要两级？`#pragma once` 只看**文件路径**，所以
> 「发布的合并版 mws.hpp」和「源码树的 mws_client.hpp」会各自生效，
> 两份公共代码都被编译进去 → `redefinition`。
> 用**同一个宏**就没问题：不管哪个先被 include，第二个整段跳过。
>
> 这样源码树和发布产物可以**混用**，发布脚本也是靠这个宏做自检。

---

## 二、快速开始

```cpp
#include "mws.hpp"

int main() {
    mws::Server srv;

    srv.get("/hello/:name", [](const mws::Req& req, mws::Res& res) {
        res.text("hello, " + std::string(req.param("name")));
    });

    // run() = 绑定地址 + 进入事件循环（阻塞直到 stop()）
    srv.run("0.0.0.0", 8080);
}
```

CMake：

```cmake
add_executable(app main.cpp)
target_link_libraries(app PRIVATE mws)
```

---

## 三、服务端 API

### 3.1 路由

```cpp
srv.get("/path", handler);
srv.post("/path", handler);
srv.put("/path", handler);
srv.del("/path", handler);        // DELETE 用 del（delete 是 C++ 关键字）
srv.patch("/path", handler);
srv.head("/path", handler);
srv.options("/path", handler);

// 任意方法
srv.any("/path", handler);

// 非标准 HTTP 方法（WebDAV / PURGE 等）
srv.method("PURGE", "/cache", handler);
```

Handler 有两种签名（编译期自动识别）：

```cpp
// 不需要 body
[](const Req& req, Res& res) { ... }

// 需要 body（自动延迟响应：body 收齐后才跑中间件链和 handler）
[](const Req& req, Res& res, std::string body) { ... }
```

**路由分组**：

```cpp
auto api = srv.group("/api/v1");
api.get("/ping", ...);
auto admin = api.group("/admin");
admin.get("/stats", ...);
```

### 3.1·一、Expect: 100-continue

大文件上传时，客户端可以先发送 `Expect: 100-continue`，再决定是否发送 body。
但本项目底层 uWS 会在调用 handler 前自动回 `100 Continue`，因此**不能保证等业务批准后才开始上传**；拒绝时应返回 417 并关闭连接，尽量阻止客户端继续发送。

```cpp
// 收到 Expect: 100-continue 时检查大小；底层可能已自动发送 100
srv.expect_handler([](const mws::Req& req, mws::Res& res) {
    if (req.header_int("content-length", 0) > 100'000'000) {
        res.fail(417, "EXPECTATION_FAILED", "body exceeds limit");
        return false;      // 拒绝，并关闭连接，尽量阻止继续上传
    }
    return true;           // 接受（不是“批准后才发送”的保证）
});

// 默认开启底层自动应答；关闭也不能撤回已经自动发送的 100
srv.auto_expect_continue(true);
```

### 3.1·二、连接准入控制

```cpp
// 按 IP 限流 / 黑白名单 —— 在**建连阶段**就拒绝，连 HTTP 都不用回
srv.accept_filter([](std::string_view ip) {
    return ip != "192.168.1.100";    // 返回 false = 拒绝
});

// 用 X-Forwarded-For 里的真实 IP（反代后面要用）
srv.accept_filter([](std::string_view ip, std::string_view xff) {
    std::string_view real = xff.empty() ? ip : xff;
    return real.starts_with("10.");   // 只放行内网
}, /*use_xff=*/true);

// 拒绝时返回的状态码（默认 403）
srv.reject_status(429);
```

> ⚠️ 拦截器在**每个请求**上都会跑，是热路径上的代码 ——
> 别在里面做慢操作（比如查数据库）。

### 3.1·三、延迟执行（defer）

`defer` 把任务排到事件循环线程的队列中，**不是响应完成回调**；任务通常在下一轮执行，
并与其他任务共享一个 FIFO 队列。`Req`、`Res`、`Next` 只在当前调用栈/请求生命周期内有效，
不要在后台线程保存引用或异步使用；后台任务应使用 `async`/`detach`，并复制所需数据，
需要操作事件循环对象时再通过 `defer` 投递。下面仅演示数据复制与投递：

```cpp
srv.get("/x", [&srv](const Req& req, Res& res) {
    auto value = std::string(req.header("x-value")); // 复制数据
    srv.defer([value = std::move(value)] {
        // 事件循环中的后续工作；不捕获 Req/Res/Next 引用
        // 此处执行不代表客户端已经收完响应。
    });
    res.text("ok");
});
```

普通队列有容量上限，拥塞时会丢弃最旧的可丢弃任务；`stop()` 后提交的任务也会丢弃。
`defer_critical` 与普通任务仍在同一个 FIFO 队列，容量耗尽时也存在兜底丢弃，**没有“永不丢”保证**。

### 3.1·四、路由元数据批量应用

```cpp
// 给一批路由打上同样的 tag / summary
srv.apply_meta(mws::RouteBuilder("GET", "/api/*").tag("api"));
```

### 3.1·五、路由分组后统一加元数据

```cpp
auto api = srv.group("/api/v1");
api.get("/ping", handler, mws::RouteBuilder("GET", "/api/v1/ping").tag("api"));
```

### 3.1·六、服务端配置与多地址监听

这些都是 `Server&` 链式配置（在 `run()` 之前调用）；括号里是默认值，
默认是**有界的安全值**，显式传 `0` 才会关闭对应限制（`drain_timeout` 的 `0` 表示立即停机）：

| 配置 | 默认 | 说明 |
|---|---|---|
| `max_body_size(bytes)` | 8 MB | 缓冲式 body 上限，超限回 413；流式 multipart 路径同样受此上限约束（另有解析器自身的 part 数 / 总字节限制） |
| `keep_alive_timeout(ms)` | 10 s | 两次请求间的空闲超时（另有秒重载）；uSockets 以 4 s 为粒度向上取整 |
| `max_connections(n)` | 1024 | 最大并发连接数，超限的新连接直接关掉（传 `0` 表示不限制；可用 `connection_count()` 读取当前数） |
| `header_timeout(ms)` | 10000 | 从 accept 到**首个**请求头的慢速请求头超时（防 Slowloris），超时回 408；keep-alive 后续请求不计入（那是 `keep_alive_timeout` 的职责） |
| `body_timeout(ms)` / `body_min_rate(bytes_per_second)` | 30000 / 0 | body 总时长与最小速率下限；只作用于缓冲式 `collect_body` 路径 |
| `keep_alive_requests(n)` | 1000 | 单条连接最多复用的请求数，超限响应带 `Connection: close`（传 `0` 表示不限制） |
| `drain_timeout(ms)` | 0（立即停） | `stop()` 后等在途请求排空的上限；必须从非事件循环线程调用 `stop()` 才能真正排空（可用 `in_flight_requests()` 读取在途数） |
| `exclusive_port(bool)` | false | 设为 true 后独占监听端口（第二个实例绑定失败），适合单实例守护进程 |
| `pool_threads(n)` | 硬件并发数 | 内部线程池的 worker 数（即 `res.async()` 默认用的池） |
| `thread_pool(ThreadPool)` | — | 注入自己构造的线程池（控制 worker 数 / 与应用共享池 / 测试用单线程池） |

```cpp
srv.max_body_size(32ull << 20)
   .max_connections(1024)
   .header_timeout(std::chrono::seconds(10))
   .pool_threads(8);

// 多地址绑定：每个地址一个监听 socket，共享同一套路由和线程池；
// 某个地址绑定失败只打印错误、不影响其它地址
srv.run_multi({{"0.0.0.0", 8080}, {"::", 8080}, {"127.0.0.1", 8081}});
```

### 3.2 路由约束

```cpp
srv.get("/users/:id<int>", ...);        // 必须是整数
srv.get("/users/:id<uint>", ...);
srv.get("/items/:price<float>", ...);
srv.get("/files/:hash<hex>", ...);
srv.get("/flags/:on<bool>", ...);
srv.get("/posts/:slug<slug>", ...);     // 小写字母/数字/连字符
srv.get("/codes/:code<alnum>", ...);
srv.get("/uuids/:uid<uuid>", ...);
srv.get("/names/:name<len=3,20>", ...);
srv.get("/scores/:s<min=0,max=100>", ...);
srv.get("/opts/:v<len=0>", ...);         // 允许空值（匹配 /opts/）
```

约束不满足 → **400 Bad Request**（形状不匹配才是 404）。

> **`<len=0>`（允许空值）**
>
> 路由器在切段时会跳过空段，所以默认情况下「参数值为空」是无法表达的 ——
> `/x/:id` 永远匹配不到 `/x/`。
>
> 显式写 `<len=0>`（或 `<min=0>` / `<max=0>`）即可开启空值匹配：
>
> ```cpp
> srv.get("/zerolen/:s<len=0>/end", ...);
> // GET /zerolen//end   -> 200，参数 s = ""
> // GET /zerolen/a/end  -> 400（长度 1，不满足 len=0）
> ```
>
> 只有**显式声明**允许空值的参数才参与「空段也算一段」的匹配，
> 其他路由的语义完全不变（`/a//b` 依然是 2 段）。

配合带类型的取值：

```cpp
srv.get("/users/:id<int>", [](const Req& req, Res& res) {
    int id = req.param_int("id");          // std::optional<int>
    int id2 = req.param_int("id", 0);      // 带默认值
    double p = req.param_double("price", 0);
    bool on = req.param_bool("on", false);
});
```

**query / header 也有同样的类型化取值**：

```cpp
srv.get("/search", [](const Req& req, Res& res) {
    int page  = req.query_int("page", 1);           // 默认 1
    int size  = req.query_int("size", 20);          // 默认 20
    double rt = req.query_double("rating", 0);
    bool asc  = req.query_bool("asc", true);

    int len   = req.header_int("content-length", 0);
    bool gzip = req.header_bool("accept-gzip", false);
});
```

客户端的响应头同理：

```cpp
auto resp = cli.get("/api/data");
int  remaining = resp->header_int("x-ratelimit-remaining", 0);
bool cached    = resp->header_bool("x-cache-hit", false);
```

> **严格解析**：`"42abc"` 会解析失败（返回 `nullopt`），不会静默变成 `42`。
> 全 SDK 共用同一份实现（`mws_str.hpp` 的 `detail::num::parse_int`），
> 所以 query / header / param / 校验规则的行为完全一致。

> **每个类型都有两个重载** —— `optional` 版（可能为空）
> 和「带默认值」版（失败用兜底值）。
> 覆盖 `int` / `ll` / `uint` / `double` / `bool` × `param_` / `query_` / `header_`
> × 上述两个版本，服务端共 **30 个重载**；客户端另有 5 类型 × 2 版 = 10 个
> `header_*` 重载 —— 不用再写 `.value_or(...)`。

### 3.3 路由元数据 + OpenAPI

```cpp
srv.get("/users/:id<int>",
        handler,
        mws::RouteBuilder("GET", "/users/:id<int>")
            .tag("users")
            .summary("按 ID 查用户"));

// 反射出所有路由
for (auto& r : srv.routes()) { ... }

// 生成 OpenAPI 3.1 JSON
std::string doc = srv.openapi_json();
```

### 3.4 Res 链式 / 快捷方式

```cpp
// 链式（text/json/html/bytes/error 本身就返回 Res&，可以一路串）
res.status(201).header("x-id", "42").json_raw(R"({"ok":true})");

// 内容快捷方式
res.text("plain");
res.html("<h1>hi</h1>");
res.json(my_struct);          // C++26 反射自动序列化
res.bytes(data, "application/octet-stream");

// 文件响应（失败返回 false，不会尝试发送空响应）
if (!res.download("./reports/report.pdf", "report.pdf")) return;
if (!res.json_file("./data/config.json")) return;

// ---- 统一响应格式（envelope）----
//
// 成功: {"ok":true,"data":<业务数据>}
// 失败: {"ok":false,"error":{"code":...,"message":...,"status":...}}
//
// 客户端用同一套代码处理所有响应：
//   body = JSON.parse(res.body)
//   if (!body.ok) showError(body.error.message)
//   else          render(body.data)

res.success(my_struct);        // 200 + {"ok":true,"data":{...}}
res.success();                 // 200 + {"ok":true}
res.fail(404, "USER_NOT_FOUND", "用户不存在");
res.fail(Err::not_found("USER_NOT_FOUND", "用户不存在"));
res.fail(Err::unauthorized("AUTH_REQUIRED", "需要登录"));

// 状态码快捷方式（错误类返回统一 envelope）
res.created();
res.accepted();
res.no_content();
res.bad_request("参数错误");
res.unauthorized();
res.forbidden();
res.not_found();
res.unprocessable_entity();    // 422（校验失败）
res.not_implemented();
res.internal_error();
res.fail(422, "unprocessable");   // 任意状态码
```

> **不要用 `res.ok()`** —— 已移除。
> `"ok"` 这个词和 envelope 里的 `"ok":true` 撞车，容易误解。
> 要 200 纯文本用 `res.text("...")`，要 200 envelope 用 `res.success(...)`。

> **只有一套 API** —— 现在只有 `res.fail()`，没有别名。
> 错误响应用 `res.fail(400, "参数错误")` 或 `res.fail(Err::bad_request("参数错误"))`。
>
> 错误工厂用 `Err::internal_error` / `Err::unprocessable_entity`
> 这套正式名字，没有旧别名。
>
> 响应方法也只有一套统一的链式 API（`text()` / `json()` / `html()` / `bytes()` / `send()`），
> 没有 `_` 后缀的旧版本。

**重复响应头**用 `add_header()`（`header()` 是「覆盖」语义）：

```cpp
// header()  —— 同名覆盖（Content-Type 这类只能有一个的头用它）
res.header("x-id", "42");

// add_header() —— 同名追加（Set-Cookie / Link / Warning 这类必须重复的头）
res.add_header("set-cookie", "a=1; Path=/");
res.add_header("set-cookie", "b=2; Path=/");
```

`res.cookie()` 内部已经用 `add_header()`，所以一次设多个 cookie 不会互相冲掉：

```cpp
res.cookie("session", sid);
res.cookie("theme", "dark");
```

> cookie 的**值会被百分号编码**（RFC 6265 §4.1.1）——
> 值里的 `;` 不会截断 cookie，值里的 `\r\n` 也不会造成响应头注入。

**`Vary` 头用 `vary()`**（累加语义，不是覆盖）：

```cpp
// vary() —— 累加 + 自动去重
res.vary("Origin");            // Vary: Origin
res.vary("Accept-Encoding");   // Vary: Origin, Accept-Encoding
res.vary("origin");            // 重复了，不会变成 "Origin, Accept-Encoding, origin"
```

> `Vary` 是**可以累加**的头（RFC 9110 §8.8.3）。
> 如果多个中间件各自声明「我的输出依赖这些请求头」，
> 必须全部列出来 —— 覆盖的话 CDN 会把不同变体的响应**缓存串味**。
> 框架自带的 CORS 和压缩中间件已经用 `vary()` 了。

**请求头读取大小写不敏感**（HTTP 头本来就不区分大小写）：

```cpp
req.header("X-Request-Id");   // 和 req.header("x-request-id") 等价
req.has_header("Content-Type");
```

### 3.5 中间件（Around / Before）

`Middleware` 的签名按「从宽到窄」自动匹配：

```cpp
// Around：包住后续所有处理，可以短路
srv.use([](const Req& req, Res& res, const Next& next) {
    auto start = now();
    next();                       // 继续跑后面的链
    log("%s %s %lldus", req.method().data(), req.path().data(), elapsed);
});

// Before：只做前置动作（不调 next 也行 —— 框架会自动往下走）
srv.use([](const Req& req, Res& res) {
    res.header("x-request-id", new_uuid());
});

// 只读请求
srv.use([](const Req& req) {
    metrics::increment("requests");
});
```

按路径前缀生效：

```cpp
srv.use("/api", [](const Req& req, Res& res, const Next& next) { ... });
```

优先级（数字小的先执行）：

```cpp
srv.use(mw, order::HIGH);        // order::HIGH / NORMAL / LOW
```

**per-route 切面**（只作用于一个路由，优先级高于全局中间件）：

```cpp
srv.get("/api/user", handler, aspects::AuthAspect{});
srv.post("/api/order", handler, aspects::AuthAspect{}, aspects::RateLimit{});
```

### 3.6 后置切面（After）

`after` 在 handler 跑完、响应提交前执行 —— 适合访问日志、耗时统计和尚未提交时的响应头调整；
它不是响应完成回调。流式响应一旦提交，After 不能再修改已提交的状态、响应头或内容。

```cpp
srv.after([](const Req& req, Res& res) {
    log("%s %s -> %d", req.method().data(), req.path().data(), res.status_code());
});

// 优先级（小的先执行）
srv.after(order::HIGH, handler);

// 只对某些路径前缀生效
srv.after("/api", [](const Req& req, Res& res) { ... });
```

**404 也会触发 after**（配合 `srv.fallback(...)` 使用）。

多个 after 切面按注册顺序执行（每个都会跑）。

### 3.7 兜底 / 404

```cpp
srv.fallback([](const Req& req, Res& res) {
    res.json_raw(R"({"error":"not found"})").status(404);
});
```

> **兜底路由与 HEAD 路由的关系**
>
> `srv.fallback(...)` 会额外注册一个 `HEAD /*` 兜底入口（让 HEAD 请求也能拿到 404）。
> 如果你**自己**注册过 `srv.head("/*", handler)`，框架会保留你的路由、不再装兜底入口 ——
> 否则兜底入口会把你的 HEAD 路由**顶掉**（HEAD 请求全变 404，GET 却正常）。
>
> 也就是说：静态文件服务这样写是安全的 ——
>
> ```cpp
> srv.get("/*", handler);    // 静态文件
> srv.head("/*", handler);   // HEAD 也返回文件头
> srv.fallback(...);         // 兜底 —— 不会顶掉上面两个
> ```

### 3.8 流式响应

```cpp
srv.get("/stream", [](const Req&, Res& res) {
    res.write("chunk1");
    res.write("chunk2");
    res.end_stream();
});
```

其他：
- `res.content_provider(total_size, provider, mime)` —— 虚拟文件（自动支持 Range）
- `res.file(path)` —— 真实文件（自动支持 Range / ETag / 304 / 416）
- `res.sse()` —— SSE 会话（可搬到别的线程推送）

### 3.9 SSE

```cpp
srv.get("/events", [](const Req&, Res& res) {
    auto sse = res.sse();
    if (!sse) return;
    sse->send("hello");
    sse->send_event("tick", "1");
    sse->id("42");
    sse->comment("ping");      // 心跳
    sse->done();
});
```

### 3.9·一、异步响应（`Res::async()` / `detach()`）与线程池

handler 里需要做慢操作（查数据库、调下游）时，别堵住事件循环线程。
`res.async(fn)` 把任务丢进服务器线程池，任务开始前会检查客户端是否已断开
（断开则跳过，写响应也自动忽略，不会让 uWS 的 cork 缓冲跨事件循环保留）：

```cpp
srv.get("/slow", [](const Req& req, Res& res) {
    auto id = std::string(req.query("id"));   // 先复制需要的数据，别捕获 Req/Res 引用进任务
    res.async([id](Res& r) {
        auto user = db_find(id);              // 慢操作在业务线程跑
        r.json(user);                         // 写响应是线程安全的（内部处理）
    });
});
```

需要完全自己控制生命周期时用 `res.detach()` 交出所有权（之后要自己调
`end()`/`text()`…）；没配线程池时 `async()` 退化为同步执行。
池本身是 `mws::ThreadPool`（见 3.1·六的 `pool_threads` / `thread_pool`）：

```cpp
mws::ThreadPool pool(4);                      // 0 表示 1；析构自动 shutdown()
auto fut = pool.submit([](int x) { return x * 2; }, 21);  // 返回 std::future
bool ok = fut.get() == 42;

pool.push([] { /* fire-and-forget；接受 move-only 可调用对象，异常被吞掉记 stderr */ });

// 协作式取消：任务自己周期性检查 token，shutdown() 后立刻收尾
pool.submit([tok = pool.stop_token()] {
    while (!tok.stop_requested()) { /* do_some_work(); */ }
});
pool.shutdown();                              // request_stop + 唤醒 + join
```

> `submit()` 在池关闭后抛 `std::runtime_error`；`push()` 在池关闭后丢弃任务并记日志。
> worker 是 `std::jthread`，任务里的等待可用 `stop_token` 打断（注意区分「谓词为假」
> 与「被 token 打断」，两者都可能让 `wait` 返回）。

### 3.10 Result\<T\> —— 用返回值表达成功/失败

`Result<T>` 让 handler **不用手写响应**就能表达业务错误。

```cpp
#include "mws_result.hpp"   // mws.hpp 已经自动 include

// 成功 -> {"ok":true,"data":{...}}
// 失败 -> {"ok":false,"error":{"code":...,"message":...,"status":...}}
srv.get("/users/:id", [](const Req& req) -> Result<User> {
    auto user = db.find(req.param("id"));
    if (!user) {
        return Err::not_found("USER_NOT_FOUND", "用户不存在");
    }
    return *user;                 // 隐式转成 Result<User>
});
```

`Result<void>` 只判成败，响应自己写：

```cpp
srv.post("/users", [](const Req& req, Res& res) -> Result<void> {
    if (!create(req.body())) {
        return Err::conflict("EMAIL_TAKEN", "邮箱已被占用");
    }
    res.status(201).success(new_id);
    return {};
});
```

**中间件也能返回 `Result<void>`** —— 返回错误时框架统一写错误响应：

```cpp
srv.use("/api/*", [](const Req& req, Res& res, const Next& next) -> Result<void> {
    if (!auth(req)) {
        return Err::unauthorized("AUTH_REQUIRED", "需要登录");
    }
    next();
    return {};
});
```

> 返回 `Err` 时**不要**调 `next()` —— 不调就意味着「拦截」，
> 后面的中间件和 handler 都不会执行。

**组合子** —— `transform()` 转换成功值，`and_then()` 链式处理：

```cpp
// transform：成功时转换值（失败时错误原样透传）
Result<User> r = find_user(id);
auto name = r.transform([](const User& u) { return u.name; });
//   name : Result<std::string>
//   失败时 name 仍然是失败的，status/code/message 一模一样

// and_then：链式处理（失败时短路，lambda 根本不会被调用）
auto ok = r.and_then([](const User& u) -> Result<std::string> {
    return lookup_email(u.id);      // 返回 Result<std::string>
});
```

| 方法 | 成功时 | 失败时 |
|---|---|---|
| `r.transform(f)` | `f(value)` -> `Result<U>` | 错误透传，`f` **不调用** |
| `r.and_then(f)` | `f(value)`（`f` 自己返回 `Result<U>`） | 错误透传，`f` **不调用** |

> `Result<T>` 的**默认构造是失败**（`ok() == false`）——
> 「没给值」按出错处理，避免忘记赋值时悄悄变成成功。
> `Result<void>` 的默认构造是**成功**（它没有值，默认就是「什么都不做」）。

**常用工厂**（`Err::`）：

| 工厂 | 状态码 |
|---|---|
| `Err::bad_request` | 400 |
| `Err::unauthorized` | 401 |
| `Err::forbidden` | 403 |
| `Err::not_found` | 404 |
| `Err::method_not_allowed` | 405 |
| `Err::not_acceptable` | 406 |
| `Err::request_timeout` | 408 |
| `Err::conflict` | 409 |
| `Err::gone` | 410 |
| `Err::payload_too_large` | 413 |
| `Err::uri_too_long` | 414 |
| `Err::unsupported_media_type` | 415 |
| `Err::range_not_satisfiable` | 416 |
| `Err::expectation_failed` | 417 |
| `Err::unprocessable_entity` | 422 |
| `Err::validation_failed` | 422（错误码固定 `VALIDATION_FAILED`）|
| `Err::too_many_requests` | 429 |
| `Err::header_fields_too_large` | 431 |
| `Err::internal_error` | 500 |
| `Err::not_implemented` | 501 |
| `Err::service_unavailable` | 503 |

每个都有两个重载：`Err::not_found("CODE", "message")`（自定义错误码）和
`Err::not_found("message")`（错误码自动派生）。

> 名字和 `Res::` 的快捷方法**一一对应** ——
> `Err::internal_error` ↔ `Res::internal_error`，
> `Err::unprocessable_entity` ↔ `Res::unprocessable_entity`。
> 记一个就行。

**附加细节**：

```cpp
ApiError e = Err::validation_failed();
e.add_detail("query.page", "不能小于 1");
e.add_detail("body.email", "格式错误");
res.fail(e);
// {"ok":false,"error":{...,"details":[
//   {"field":"query.page","message":"不能小于 1"},
//   {"field":"body.email","message":"格式错误"}]}}
```

> 传统写法（`void` 返回 + 自己写响应）**完全兼容**，不受影响。
> 两种风格可以在同一个项目里混用。

---

## 四、大文件上传（multipart 流式解析）

上传 1GB 文件不应该占 1GB 内存。`mws_multipart.hpp` 提供增量式
`multipart/form-data` 解析：**边收边解析**，文件 part 可以**直接写盘**。

```cpp
#include "mws_multipart.hpp"   // mws.hpp 已经自动 include

srv.stream_post("/upload", [](const Req& req, Res& res) {
    req.multipart([](MultipartPart& part) {
        if (!part.filename().empty()) {
            // 边收边写盘 —— 内存占用是常数级的
            //
            // 用 safe_filename()：filename 是**客户端给的名字**，
            // 直接拼进路径就是路径穿越漏洞
            //（"../../etc/passwd" 那种）。
            part.stream_to_file("uploads/" + part.safe_filename());
        } else {
            // 普通字段：内容在 content() 里
            std::string value = part.content();
        }
        return true;   // 返回 false 中止上传
    });

    // 响应要等整个 body 收完
    req.on_stream_end([](const Req&, Res& r) { r.text("uploaded"); });
});
```

**流式路由**（`stream_post` / `stream_put` / `stream_patch` / `stream_delete`）
的 handler 在 body 收集**之前**执行，所以：

- 响应必须延迟到 `req.on_stream_end()` 里发
  （否则 uWS 会提前关闭接收 socket）
- 不需要 body 的普通路由写法不变

流式路由**也支持尾参**（路由元数据 / 切面），和普通路由一样：

```cpp
srv.stream_post("/upload", handler,
                mws::RouteBuilder("POST", "/upload")
                    .tag("files")
                    .summary("上传文件"));
```

分组里同样能用（前缀自动拼上）：

```cpp
auto api = srv.group("/api/v1");
api.stream_post("/upload", handler);   // -> /api/v1/upload
api.stream_post("/upload", handler,
                mws::RouteBuilder("POST", "/api/v1/upload").tag("files"));
```

**只要原始字节流**（不解析 multipart）：

```cpp
srv.stream_post("/ingest", [](const Req& req, Res& res) {
    req.body_stream([](std::string_view chunk) {
        file.write(chunk.data(), chunk.size());   // 边收边处理
        return true;
    });
    req.on_stream_end([](const Req&, Res& r) { r.text("ok"); });
});
```

**不用流式时**（小文件）也可以直接拿解析结果：

```cpp
srv.post("/upload", [](const Req& req, Res& res) {
    for (const auto& p : req.multipart_parts()) {
        std::cout << p.name() << " = " << p.content().size() << " bytes\n";
    }
    std::string title = req.multipart_field("title");
    auto file = req.multipart_file("avatar");
});
```

`MultipartPart` 的常用接口：
`name()` / `filename()` / `content_type()` / `headers()` /
`content()` / `is_file()` / `spilled()` / `temp_path()` /
`bytes_received()` / `safe_filename()` /
`write_to(os)` / `stream_to_file(path)`

### 直接驱动 `MultipartParser`（底层 API）

上面 `req.multipart()` 是框架的封装。如果你要自己控制解析流程
（比如从别的地方拿到的字节流、或者要边解析边做别的校验），
直接用 `mws::multipart::MultipartParser`：

```cpp
#include "mws_multipart.hpp"

mws::multipart::MultipartParser parser(boundary);   // boundary 从 Content-Type 里取

// 普通字段
parser.on_field([](mws::multipart::MultipartPart& part) {
    std::cout << part.name() << " = " << part.content() << "\n";
});

// 文件 part
parser.on_part([](mws::multipart::MultipartPart& part) {
    if (part.is_file()) {
        part.stream_to_file("uploads/" + part.safe_filename());
    }
});

// 逐块喂进去 —— 这是「流式」的核心
parser.feed(chunk.data(), chunk.size());   // 或者 feed(std::string_view)
...
parser.finish();                          // 喂完了，触发收尾解析

if (!parser.ok()) {
    std::cerr << "parse error: " << parser.error() << "\n";
}
std::cout << "parts: " << parser.part_count()
          << ", bytes: " << parser.bytes_received() << "\n";
```

`MultipartParser` 的接口：

| 接口 | 作用 |
|---|---|
| `MultipartParser(boundary)` | 构造，boundary 不含 `boundary=` 前缀 |
| `.on_part(cb)` | 注册文件/字段 part 回调 |
| `.on_field(cb)` | 注册**普通字段**回调（比 `on_part` 更窄） |
| `.feed(data, len)` / `.feed(sv)` | 喂一段字节，**可以喂任意次** |
| `.finish()` | 告诉解析器「没有更多了」，触发收尾 |
| `.ok()` | 解析是否成功 |
| `.error()` | 失败原因 |
| `.part_count()` | 解析出多少个 part |
| `.bytes_received()` | 总共喂进去多少字节 |
| `.max_parts(n)` | 最多允许多少个 part（默认 **100**，`0` 表示不限制；超限 `feed()` 报错） |
| `.max_total_bytes(n)` | 总字节上限（默认 **8 MB**，`0` 表示不限制；超限 `feed()` 报错） |

> ⚠️ 默认上限意味着：一次上传超过 8 MB 或超过 100 个 part 会直接解析失败。
> 需要更大时，显式调用 `.max_total_bytes(n)` / `.max_parts(n)` 放宽。

> **`feed()` 可以喂任意多次** —— 这正是它能流式的原因。
> 一个 HTTP 请求体可能被 TCP 切成任意多块，解析器内部有状态机，
> 跨块边界的内容（比如 boundary 正好被切开）不会丢。

### 拿 boundary

`boundary` 在 `Content-Type` 头里，格式是 `multipart/form-data; boundary=XYZ`：

```cpp
#include "mws_http.hpp"    // mws::detail::content_type_boundary

auto boundary = mws::detail::content_type_boundary(req.content_type());
if (!boundary.empty()) {
    mws::multipart::MultipartParser parser(boundary);
    // ...
}
```

> 用 `req.multipart()` 时框架已经自动处理了 boundary，不用手动取。
> 只有自己驱动 `MultipartParser` 时才需要这一步。

> ⚠️ `MultipartParser` 收到**没有 boundary** 的 body 会报错。
> `multipart/form-data` 必须带 `boundary=` 参数 —— 这是规范要求，不是可选的。

### 安全：`safe_filename()`

客户端给的 `filename` 是**不可信输入**。直接拼进路径就是路径穿越漏洞：

```cpp
// ❌ 客户端传 filename="../../etc/passwd" 就能写到任意地方
part.stream_to_file("uploads/" + part.filename());

// ✅ safe_filename() 剥掉路径成分，只留文件名
part.stream_to_file("uploads/" + part.safe_filename());
```

`safe_filename()` 还处理了 Windows 的保留名（`CON` / `PRN` / `NUL` / `COM1`…）
和尾部的点 / 空格。

---

## 五、SSE Hub（多订阅者广播 + 断线重连）

单连接推事件用 `res.sse()` 就够了。但「一条事件推给 1000 个客户端」需要解决：
谁订阅了？断线怎么清理？重连后要不要补发？

```cpp
#include "mws_sse.hpp"

auto hub = std::make_shared<mws::SseHub>(/* buffer_size = */ 256);

srv.get("/events", [&](const Req& req, Res& res) {
    // 自动处理 Last-Event-ID 断线重连补发
    hub->attach(req, res, "room:42", user_id);
});

// 广播给该主题的所有人
hub->topic("room:42")->broadcast("chat", "hi everyone");

// 只发给一个人
hub->send_to("room:42", user_id, "private", "psst");
```

**断线重连**：SseHub 为每个 topic 维护**有界环形缓冲**（默认 256 条）。
客户端重连带上 `Last-Event-ID` 时，自动补发之后的事件。
断线太久（事件已被挤出缓冲区）时补发全部已知事件。

**线程安全**：所有公开方法都可以从任意线程调用。

---

## 六、请求校验 DSL

```cpp
#include "mws_validate.hpp"

srv.post("/users/:id", [](const Req& req, Res& res, std::string body) {
    auto v = validate(req, body)
                 .param("id",       req_i().min(1))
                 .query("page",     req_i().min(1).max(100))
                 .query("keyword", req_s().required().len(1, 64))
                 .body("name",      req_s().required().len(1, 32))
                 .body("email",     req_s().required().email())
                 .body("age",       req_i().min(0).max(150))
                 .run();

    if (!v.ok()) {
        // ⚠️ 统一 envelope：字段级错误进 details 数组
        //    {"ok":false,"error":{"code":"VALIDATION_FAILED","status":422,
        //     "details":[{"field":"query.page","message":"不能小于 1"}]}}
        res.fail(v.to_api_error());
        return;
    }

    int id = v.get_int("param.id").value_or(0);      // 校验过了，类型也对
    std::string name = v.get("body.name");
});
```

> `validate(...).run()` 是**可选**的 —— `v.ok()` 会在没跑过的时候自动跑一次。
> 忘了 `run()` 也不会让校验静默失效。

**规则种类**：`req_i()`（整数）、`req_d()`（浮点）、`req_b()`（布尔）、
`req_s()`（字符串）、`req_any()`（只查存在性）。

**约束**：
`.required()` / `.optional()` / `.min(n)` / `.max(n)` / `.len(n)` /
`.len(lo,hi)` / `.regex(pat)` / `.email()` / `.uuid()` / `.one_of(a,b,c)` /
`.trim()` / `.default_value(v)` / `.message("自定义信息")`

> `.min()` / `.max()` 对浮点规则支持**小数边界**：
> ```cpp
> req_d().min(0.5).max(1.0)     // 0.5 <= x <= 1.0
> ```

**错误输出**：
```cpp
v.to_api_error();   // ApiError —— 直接喂给 res.fail()
v.error_json();     // [{"field":"query.page","message":"不能小于 1"}]（裸数组）
v.error_text();     // query.page: 不能小于 1
v.errors();         // std::vector<ValidationError>
```

**定位第一个错**（做「只报一条」的用户提示时很方便）：

```cpp
v.first_field();    // "query.page"  —— 出错的那个字段名
v.first_error();    // "不能小于 1"   —— 对应的错误信息
```

**其它**：

```cpp
v.ran();            // 有没有真的跑过校验
v.error_count();    // 错了几个字段
v.get_ll("body.age");      // std::optional<long long>（64 位整数）
```

**直接用 `Validator`（不走 `validate()` 链式）**：

```cpp
// for_request 会从 req 里自动取 param / query / header / body
auto v = mws::valid::Validator::for_request(req, body);
v.param("id", req_i().min(1));
v.query("page", req_i().min(1).max(100));
v.body("name", req_s().required().len(1, 32));
v.run();

if (!v.ok()) { /* ... */ }
```

> `validate(req, body)` 就是 `Validator::for_request(req, body)` 的语法糖
> （`validate()` 在 `mws::valid` 命名空间里）。
> 两种写法完全等价。

> ⚠️ **别再把 `error_json()` 塞进 `res.fail()`** ——
> 那会把 JSON 数组**转义成字符串**（双重编码），客户端拿到的是
> `"[{\"field\":...}]"` 而不是数组。
> 用 `res.fail(v.to_api_error())`（推荐）或 `res.json_raw(v.error_json())`（裸数组）。

---

## 六·五、内置中间件（`mws_middleware.hpp`）

```cpp
#include "mws_middleware.hpp"
```

### CORS

```cpp
mws::mw::cors(srv, "https://example.com");        // 单个 origin
mws::mw::cors(srv, {"https://a.com", "https://b.com"});
mws::mw::cors(srv, {"*"});                        // 任意来源
mws::mw::cors(srv, {"*"}, true);                  // 允许凭据
```

预检请求（OPTIONS）直接回 204，**不进业务逻辑**。

> **不需要手动注册 OPTIONS 路由** —— `cors()` 会自动注册一个 OPTIONS catch-all。
>
> uWS 只把请求分发给「注册过的 method + pattern」，
> 如果只注册了 `srv.get("/api/data")`，OPTIONS 请求会直接 404 —— 进不了中间件，预检必然失败。
> `cors()` 自动帮你接住。

`Access-Control-Allow-Origin` 总是**回显具体的 origin**（而不是 `*`），
这样服务端可以按 origin 做差异化响应，CDN 也能用 `Vary: Origin` 正确区分缓存。

### 访问日志

```cpp
mws::mw::access_log(srv);                 // 打到 stderr（带缓冲）
mws::mw::access_log(srv, my_logger);      // 自定义回调
mws::mw::access_log(srv, {}, 10);         // 采样 1/10
```

> 默认实现是**带缓冲**的 —— 每请求一次 `write` 系统调用会把吞吐
> 从 2.7 万 req/s 打到 133 req/s。

**接任意日志系统**（框架不替用户选日志方案）：

```cpp
mws::mw::access_log_to(srv, [](const mws::mw::AccessLogRecord& r) {
    spdlog::info("{} {} {} {}us {}", r.method, r.path, r.status,
                 r.duration_us, r.ip);
});
```

接自研的 `logger.hpp`（现成适配器在 `mws_logging.hpp` 里）：

```cpp
#include "mws_middleware.hpp"
#include "mws_logging.hpp"
#include "logger.hpp"

lg::init("app.log");
mws::mw::access_log_to_logger(srv);
```

> `mws_middleware.hpp` **不 include** 任何日志库 —— 换成 spdlog / zlog
> / 自己写的都行，只要给一个回调。

### 表单解析

```cpp
// application/x-www-form-urlencoded
auto fields = mws::mw::FormParser::parse_urlencoded(body);

// multipart/form-data（整个 body 已在内存里）
auto parts = mws::mw::FormParser::parse_multipart(body, req.content_type());
```

> 大文件上传请用流式方案：`mws::multipart::MultipartParser`（逐块喂）。

### 限流

```cpp
using namespace mws::mw;

auto limiter = std::make_shared<ratelimit::TokenBucket>(10, 20);   // 10/秒，突发 20
rate_limit_by_ip(srv, limiter);                                     // 按 IP

// 自定义维度（按用户 / API key ...）
rate_limit(srv, limiter, [](const Req& r) { return r.header("x-api-key"); });
```

三种算法：`TokenBucket`（允许突发）/ `FixedWindow`（简单，有边界突刺）/
`SlidingWindow`（精确，不突刺）。

被限流时返回 429，带 `Retry-After` 和 `X-RateLimit-Remaining` 头。

> **内存自动回收**：内置的三种限流器都会为每个 key（每个 IP）留一条记录。
> `rate_limit()` 会起一个后台线程，每 60 秒清理一次闲置超过 5 分钟的条目 ——
> 不清理的话，公网服务上 IP 是无限的，内存会一直涨。
>
> 自定义限流器（比如 Redis 版）实现 `gc()` 即可接到这个清理循环里；
> 不实现的话基类默认是空操作，不会有副作用。

### 健康检查

```cpp
auto health = std::make_shared<mws::mw::HealthState>();
mws::mw::health_check(srv, health);
//   GET /healthz -> {"status":"ok"}       （存活探针）
//   GET /readyz  -> {"status":"ready"}    （就绪探针）

health->set_draining();   // 下线时 readyz 返回 503，LB 会把流量切走
```

### 静态文件 / 目录列表

```cpp
#include "mws_stream.hpp"

mws::staticfiles::StaticFiles files{"./public"};
files.index("index.html");        // 目录默认首页
files.directory_listing(false);   // 默认 false：没有首页时直接 404；改成 true 才列目录
files.precompressed(true);        // 默认 true：自动协商 .br / .gz
files.cache_control("max-age=3600");
files.serve(srv, "/static");       // /static/app.js 对应 ./public/app.js
```

`files` 必须存活到服务结束：注册的 handler 捕获它的 `this`。
`serve()` 为非根前缀注册独立路由（`prefix + "/*"`），前缀外请求由 handler
自己回 404，**多个 StaticFiles 可以共存**，各自管理自己的前缀。

### Prometheus / OpenMetrics 指标

```cpp
#include "mws_middleware.hpp"

auto metrics = mws::mw::prometheus(srv);   // 采集全部请求 + 注册 /metrics

double p99 = metrics->quantile("/api/hello", "GET", 0.99);
```

指标：`mws_http_requests_total{route,method,status}`、
`mws_http_request_duration_seconds_bucket{route,method,le}`、
`mws_http_requests_in_flight`、`mws_http_request_bytes_total`、
`mws_http_response_bytes_total`。`le` bucket 默认 5ms~5s。

默认用路由模板（如 `/users/:id`）作为 `route` label，避免把动态 path 当 label
导致时间序列爆炸。只有显式开启 `MetricsOptions::use_path_label` 才用原始 path。
`mws_http_response_bytes_total` 统计的是真实写出的响应字节（含 `res.write()`）。

### Request ID / Trace ID

```cpp
srv.use(mws::mw::request_id());
srv.get("/x", [](const mws::Req& req, mws::Res&) {
    auto id = mws::mw::request_id_of(req);   // 优先 X-Request-ID，其次 X-Trace-ID
});
```

默认把客户端传入的 ID 回写到响应 `X-Request-ID`；非法/缺失 ID 会生成 16 位 hex。
可以把 `id` 写进业务日志，作为全链路追踪的关联键。

### 认证工具包（JWT / 签名 Cookie / Basic / Role）

```cpp
#include "mws_middleware.hpp"

const std::string secret = "replace-with-at-least-32-random-bytes";

// 签名 Cookie：<payload>.<base64url(HMAC-SHA256)>
auto value = mws::mw::auth::sign_cookie("user:42", secret);
if (auto payload = mws::mw::auth::verify_cookie(value, secret)) { /* ... */ }

// JWT HS256（带 exp）
mws::json::JsonValue claims = mws::json::JsonValue::make_object();
claims["sub"] = std::string_view("alice");
claims["role"] = std::string_view("admin");
auto token = mws::mw::auth::jwt_sign(claims, secret, std::chrono::hours{1});
if (auto verified = mws::mw::auth::jwt_verify(token, secret)) { /* ... */ }

// Basic 认证 / Bearer JWT + 角色校验
srv.use("/admin", mws::mw::auth::basic_auth({{"admin", "pass"}}));
srv.use("/api", mws::mw::auth::require_roles({"admin"}, secret));
```

JWT `role` claim 支持字符串或字符串数组。`require_roles` 默认满足任一角色即可；
第三个参数传 `false` 改为「全部角色都要满足」。HMAC 校验使用常量时间比较。

---

## 六·八、优雅退出（`mws_signal.hpp`）

Ctrl+C / `kill` 之后要能**干净地**停下来 —— 关闭监听、停线程池、
把在途请求处理完。直接靠默认信号处理会被打死，连接和线程留在半截状态。

```cpp
#include "mws.hpp"
#include "mws_signal.hpp"

int main() {
    mws::Server srv;
    srv.get("/", [](const mws::Req&, mws::Res& res) { res.text("hi"); });

    // Ctrl+C / SIGTERM 时跑这个
    mws::signal::on_shutdown([&]{
        srv.stop();          // 关监听 + 停线程池
        std::puts("bye");
    });

    srv.run("0.0.0.0", 8080);   // 阻塞直到 stop()
}
```

支持：

| 平台 | 信号 |
|---|---|
| Windows | Ctrl+C（SIGINT）/ Ctrl+Break（SIGTERM）/ 关闭窗口 |
| Linux / macOS | SIGINT / SIGTERM / SIGHUP |

### 回调在哪个线程跑

**主线程**，不在信号处理函数里。

信号处理函数只能调**异步信号安全**的操作（`write` / `malloc` 之类），
在里面调 `srv.stop()` 是不行的 —— `stop()` 要加锁、要 `join` 线程，
死锁或崩溃的概率很高。

所以这里的做法是：信号处理函数只往自管道 / 自唤醒 socket 写一个字节，
让事件循环醒过来，真正的清理逻辑在主线程里跑。**这是唯一安全的做法。**

### 返回值的坑（重要）

`on_shutdown()` 返回一个 `ShutdownGuard`，**丢弃返回值和保存返回值行为不同**：

```cpp
// ✅ 丢弃返回值 —— 回调依然有效，Ctrl+C 时会跑
mws::signal::on_shutdown([]{ /* ... */ });

// ✅ 保存返回值 —— 需要显式 guard.reset() 才注销
auto guard = mws::signal::on_shutdown([]{ /* ... */ });
// ...
guard.reset();     // 主动注销（比如只想在某个作用域内有效）
```

> **曾经有个 bug**：丢弃返回值时临时 guard 立刻析构 → 析构里注销了回调
> → **Ctrl+C 时回调根本不跑**，而且没有任何编译错误。
> 现在这个坑已经堵上了（`on_shutdown()` 走的是独立注册路径，
> 返回的 guard 不持有所有权，析构时不会误注销）。
> 有回归用例守着（`signal_test.cpp`）。

> **注意**：返回值标了 `[[nodiscard]]` —— 如果你既不想保存 guard、
> 又不想看到编译警告，写 `mws::signal::on_shutdown(fn);` 即可
> （`[[nodiscard]]` 只在完全丢弃表达式结果时报错，函数调用作为语句是允许的）。

---

## 六·九、日志库（`logger.hpp`）

自研的日志库（spdlog 风格），**框架不依赖它** —— 属于可选胶水。
99 KB / 2300 行，功能完整：多等级、滚动日志、异步写入、多 logger、自定义格式。

> `mws_middleware.hpp` **不 include** 任何日志库 —— 接 spdlog / zlog /
> 自己写的都行，只要给一个回调。`mws_logging.hpp` 是「mws + logger.hpp」
> 这一组合的现成适配器。
>
> 以下独立头文件写法用于源码树（include 路径需含 `include/` 和 `include/mws/`）；
> 发布包已合并日志库及适配器，只需 `#include "mws.hpp"`。

### 快速开始

```cpp
#include "logger.hpp"

lg::init("app.log");             // 建 logger，写文件 + 控制台
LOG_INFO("server started on {}", 8080);
LOG_WARN("disk usage {:.1f}%", 87.5);
```

输出格式（默认）：

```
[2026-12-06 13:41:22.123] [I    ] [default] server started on 8080
```

### 6 个等级 + 宏

| 宏 | 等级 | 什么时候用 |
|---|---|---|
| `LOG_TRACE(...)` | trace | 极细粒度追踪（默认关） |
| `LOG_DEBUG(...)` | debug | 调试细节 |
| `LOG_INFO(...)` | info | 正常业务事件（默认门槛） |
| `LOG_WARN(...)` | warn | 异常但能继续 |
| `LOG_ERROR(...)` | error | 出错了 |
| `LOG_CRITICAL(...)` | critical | 致命错误 |

参数走 `std::format`：**`{}` 占位 + `std::format_string` 编译期格式检查**；
正文格式化仍在调用线程完成，异步模式也一样。

```cpp
LOG_INFO("user {} logged in from {}", user_id, ip);
LOG_INFO("took {}ms", 12);                    // int 也行
LOG_INFO("raw: {}", 42);                      // 自动转字符串
```

已有完整文本时可用 `LOG_RAW_*`：只接收单条文本，不做占位替换，也不拼接多个参数：

```cpp
LOG_RAW_INFO("already a string");
```

### 完整配置：`lg::cfg()`

`lg::init("app.log")` 是最简形式。链式配置器 `lg::cfg()` 能控制全部行为：

```cpp
lg::init(lg::cfg()
    .file("logs/app.log")           // 日志文件；不写 = 只输出控制台
    .level(lg::level::debug)        // 全局等级门槛
    .console_level(lg::level::info) // 控制台单独放行（控制台安静、文件详细）
    .file_level(lg::level::trace)   // 文件单独放行
    .flush_level(lg::level::warn)   // 到 warn 自动 flush
    .max_size(10ull << 20)          // 单文件上限 10 MB
    .max_files(5)                   // 保留 5 个（含当前）
    .policy(lg::rotate_policy::daily)  // 按天滚动
    .async(true, 4096)              // 后台线程写盘；异步队列容量 4096
    .color(true)                    // 控制台彩色
    .pattern("[%T] [%^%-5l%$] %v"));
```

> `lg::cfg()` 的 setter **顺序无关**，可以随便写。
> 用指定初始化器（`config{...}`）的话就必须按声明顺序，容易踩坑。

#### 全部 setter

| setter | 作用 | 默认值 |
|---|---|---|
| `.file(path)` | 日志文件路径 | 空（只控制台） |
| `.pattern(p)` | 输出格式 | `[%Y-%m-%d %H:%M:%S.%e] [%^%-5l%$] [%n] %v` |
| `.level(lv)` | 全局等级门槛 | `info` |
| `.flush_level(lv)` | 到该等级自动 flush | `error` |
| `.console(bool)` | 是否输出到 stdout | `true` |
| `.use_stderr(bool)` | 是否额外输出到 stderr | `false` |
| `.color(bool)` | 控制台彩色（非 tty 自动关） | `true` |
| `.console_level(lv)` | 控制台等级过滤 | `trace` |
| `.file_level(lv)` | 文件等级过滤 | `trace` |
| `.max_size(bytes)` | 单文件上限 | 5 MB |
| `.max_files(n)` | 保留文件数（含当前） | 3 |
| `.policy(p)` | 轮转策略 | `size` |
| `.async(bool, queue = 8192)` | 异步写入（后台线程），同时设置队列容量 | `false`，容量 8192 |
| `.overflow(p)` | 队列满时策略 | `block` |

#### 轮转策略

```cpp
lg::rotate_policy::size      // 按大小：a.log / a.log.1 / a.log.2
lg::rotate_policy::daily     // 按天：  a.log / a.log.2026-12-06
lg::rotate_policy::hourly    // 按小时：a.log / a.log.2026-12-06.13
```

#### 异步写入

`.async(true)` 将写出交给后台线程；调用线程仍完成正文格式化再入队。
队列满时默认 `block`，因此不保证立即返回：

```cpp
lg::init(lg::cfg().file("app.log").async(true));

LOG_INFO("queued message");            // 格式化后入队；队列满时默认阻塞
```

队列满时的策略：

| 策略 | 行为 |
|---|---|
| `block` | 阻塞等空位（**保证不丢日志**，默认） |
| `drop` | 丢弃新消息并计数（不阻塞业务线程，可能丢日志） |
| `drop_oldest` | 丢最旧的，保留最新的 |

想知道自己丢了多少条：

```cpp
auto lgr = lg::default_logger();
LOG_INFO("dropped: {}", lgr->dropped_count());   // 异步模式下累计丢弃数
LOG_INFO("pending: {}", lgr->pending_count());   // 队列里还没写的条数
```

### 自定义输出格式

pattern 是一串占位符：

| 占位 | 含义 | 占位 | 含义 |
|---|---|---|---|
| `%Y` | 年（4 位） | `%M` | 分 |
| `%m` | 月 | `%S` | 秒 |
| `%d` | 日 | `%e` | 毫秒 |
| `%H` | 时 | `%T` | 完整时间 `HH:MM:SS.mmm` |
| `%l` | 等级名（`info`） | `%L` | 等级缩写（`I`） |
| `%n` | logger 名 | `%v` | 消息正文 |
| `%s` | 源文件 | `%!` | 行号 |
| `%f` | 函数名 | `%t` | 线程号 |
| `%^` | 颜色开始 | `%$` | 颜色结束 |
| `%%` | 字面量 `%` | | |

```cpp
lg::set_pattern("[%H:%M:%S] %v");           // 改成只显示时分秒
lg::set_pattern("%s:%! %v");                 // 文件:行号 + 消息
lg::set_pattern("[%^%-5l%$] %v");            // 彩色等级（%-5s = 左对齐补 5 格）
```

> **源码位置**用的是 C++20 标准类型 `std::source_location`
> （`lg::source_loc` 就是它的别名）——
> 所以你也可以直接把 `std::source_location::current()` 传进来。
>
> `%f` 输出的是**限定名**（`Foo::bar`），比旧的 `__func__`（`bar`）信息更多。

### 多个 logger

默认 logger 是 `"default"`。业务上通常要按模块分开：

```cpp
auto db   = lg::create("db",   lg::level::debug);
auto http = lg::create("http", lg::level::info);
// create() 不自动添加输出目标，需显式配置 sink
db->add_sink(std::make_shared<lg::console_sink>());
http->add_sink(std::make_shared<lg::console_sink>());

LOG_TO(db.get(),   lg::level::info, "query took {}ms", 12);
LOG_TO(http.get(), lg::level::info, "GET {} -> {}", "/api/x", 200);

// 按名字取回来
auto lgr = lg::get("db");
LOG_INFO("default logger 依然独立工作");
```

管理：

```cpp
lg::get("db");            // 取（不存在返回 nullptr）
lg::drop("db");           // 删一个
lg::drop_all();           // 全删
lg::shutdown();           // 停掉所有 logger（程序退出前调）
lg::is_shutdown();        // 查状态
```

`lg::create()` 返回 `shared_ptr` —— 拿在手里就是所有者，
不拿的话由 logger 注册表用 `weak_ptr` 弱引用，不会延长生命周期。

### 运行期改配置

```cpp
lg::set_level(lg::level::debug);        // 改默认 logger 的等级
lg::set_pattern("[%T] %v");
lg::set_flush_level(lg::level::info);
lg::set_async(true);
lg::flush();                            // 手动 flush
std::puts(lg::describe().c_str());      // 打印当前配置摘要
```

### 等级字符串互转

配置里写等级名（比如从 `.env` 读）：

```cpp
auto lv = lg::try_level_from_string("DEBUG");   // optional<level>
auto lv2 = lg::level_from_string("debug", lg::level::info);  // 认不出就用 fallback
std::string_view s = lg::to_string(lg::level::warn);          // "warn"
std::string_view t = lg::to_short_string(lg::level::warn);   // "W"
```

### 接进 mws 的访问日志

现成适配器在 `mws_logging.hpp`：

```cpp
#include "mws_middleware.hpp"
#include "mws_logging.hpp"
#include "logger.hpp"

lg::init("app.log");
mws::mw::access_log_to_logger(srv);
```

默认是**批量 flush**：访问日志回调中每 100 条，或检查到距上次 flush 已过 1 秒时触发。
**不是后台定时器**；没有新请求就不会触发时间检查，空闲前的尾批可用 `lg::flush()` 手动刷出：

```cpp
// 每条都 flush —— 调试 / 小流量时用
mws::mw::access_log_to_logger(srv, /*flush_each=*/true);

// 自己定节奏
mws::mw::access_log_to_logger(srv, false, /*flush_every=*/50, /*flush_interval_ms=*/500);
```

> **为什么默认不每条 flush**：每次 flush 都是一次 `write` 系统调用，
> 高频场景下吞吐会从 **4 万 req/s 掉到 130 req/s**。
> 批量 flush 可减少高频刷盘开销；尾批是否及时可见取决于后续请求或显式 flush。

要接到别的日志系统（spdlog / zlog / 自己写的），走回调：

```cpp
mws::mw::access_log_to(srv, [](const mws::mw::AccessLogRecord& r) {
    spdlog::info("{} {} {} {}us {}", r.method, r.path, r.status,
                 r.duration_us, r.ip);
});
```

---

## 七、客户端 API

### 7.1 基本请求

```cpp
#include "mws_client.hpp"

mws::Client cli("http://api.example.com");

auto r = cli.get("/users/1");
auto r = cli.post("/users", R"({"name":"x"})", "application/json");
auto r = cli.put("/users/1", body, "application/json");
auto r = cli.del("/users/1");        // DELETE 用 del（delete 是 C++ 关键字）
auto r = cli.head("/users/1");
auto r = cli.options("/users/1");
auto r = cli.connect("10.0.0.1:443");   // CONNECT（配合 proxy() 建隧道）
auto r = cli.trace("/users/1");         // TRACE（诊断用）
auto r = cli.request("PURGE", "/cache");
```

自动处理：重定向跟随、gzip/br/zstd 解压、Basic/Bearer 认证、multipart 表单。

**响应头大小写不敏感**，取常用头有快捷方法：

```cpp
if (r) {
    r->header("Content-Type");     // 和 r->header("content-type") 等价
    r->content_type();
    r->content_length();
    r->etag();
    r->location();
    r->is_redirect();              // 301/302/303/307/308 且带 Location
    r->is_json();
    r->text();                     // body 的 string_view
    r->json<User>();               // 反序列化（失败返回 nullopt）
}
```

**请求头速写** —— `H()` 自动把 key 转小写：

```cpp
cli.get("/x", mws::Client::H("Authorization", "Bearer " + tok));
cli.get("/x", mws::Client::H("X-Id", "42", "X-Trace", "abc"));

// 或者用默认头（对所有请求生效）
cli.default_header("Authorization", "Bearer " + tok);   // 大小写随意
cli.headers({{"X-Api-Key", key}});
cli.remove_header("X-Debug");
```

### 7.1·一、认证 / 压缩 / 超时

```cpp
// ---- 认证 ----
// 两种写法：
cli.basic_auth("user", "pass");      // 设置默认头（每次请求都带）
cli.bearer_token("token");            // Authorization: Bearer ...

// 或者用 AuthInfo 显式传给某次请求
auto auth = mws::Client::basic("user", "pass");
auto auth2 = mws::Client::bearer("token");
cli.get("/x", mws::Client::H("Authorization", "Bearer " + tok));

// ---- 压缩 ----
cli.accept_compressed(true);            // 声明支持 gzip/br/zstd（默认开）

// ---- 超时 / 连接 ----
cli.timeout(std::chrono::seconds(30));       // 单个请求的总超时
cli.connect_timeout(std::chrono::seconds(5)); // 建连超时（可以比总超时短）

// ---- 其它 ----
cli.user_agent("my-app/1.0");
cli.max_body_size(10ull << 20);          // 响应 body 上限 10 MB
cli.follow_redirects(5);                 // 最多跟随 5 次 3xx（0 = 不跟随）
```

> `timeout()` / `connect_timeout()` 收的是 `std::chrono::milliseconds` ——
> 传 `std::chrono::seconds(30)` 会隐式转换成毫秒，正好是你想要的。
>
> `timeout()` 是**每次底层 HTTP 往返**的超时预算；重试、跟随重定向会重新开始预算。
> 重试退避时间另计，因此整次调用可能超过设置时长，不能将它当作跨重试/重定向的总期限。

默认 `timeout=30s`、`connect_timeout=10s`（fail-closed）。确实需要等待无限长时显式关闭：

```cpp
cli.no_timeout();                  // timeout / connect_timeout 都置 0
cli.timeout(std::chrono::seconds{30});  // 之后也可以重新打开
```

### Client 拦截器（客户端 AOP）

```cpp
cli.use([](mws::ClientRequest& r) {
    r.headers["x-trace-id"] = "trace-id";
    return true;               // false = 取消本次请求，返回 status=0
});
cli.use([](const mws::ClientRequest& r, mws::ClientResponse& res) {
    std::printf("%s -> %d\n", r.url.c_str(), res.status);
});
```

`on_request` 按注册顺序执行，可以改 `method/path/body/headers`；`on_response`
在一次真实 HTTP 往返后执行。异步调用和连接池会继承拦截器。

### 7.1·二、GET 的几个变体

```cpp
// GET + 自动解析 JSON（失败返回 nullopt）
auto user = cli.get_json<User>("/users/1");

// POST JSON + 自动解析响应（失败返回 nullopt）
auto created = cli.post_json_as<CreateUserRequest, User>("/users", {
    .name = "alice",
});

// 上传文件 / 下载文件
cli.post_file("/upload", "/path/to/file.txt");
cli.download("/report", "/path/to/report.pdf");

// 表单提交
auto r = cli.post_form("/login", {
    {"username", "alice"},
    {"password", "secret"},
});

// multipart 表单上传
auto r = cli.post_multipart("/upload", {
    {"field", "value"},
}, {"/path/to/file.txt"});
```

### 7.1·三、Cookie jar

```cpp
mws::Client cli("http://api.example.com");
cli.cookie_jar(true);              // 开启（默认关，需显式开启）
cli.set_cookie("session", "abc");   // 手动塞一个
cli.clear_cookies();                // 清空

// jar 里的 cookie 会被自动带上（按 domain/path 匹配）
auto r = cli.get("/me");

// 也可以手动取 jar 里存了什么
auto c = cli.jar_cookie("session");
```

> `origin()` 和 `host()` 是**读取**当前值的方法，不是设置器。
> 要设 `Origin` 头用 `cli.default_header("Origin", "https://example.com")`。

### 7.2 连接池 + Keep-Alive 复用

```cpp
mws::Client cli("http://api.example.com");
cli.keep_alive(8);          // 最多保留 8 条空闲连接
auto s = cli.pool_stats();  // { idle, created, reused, closed }

// 或者用多线程安全的池
mws::ConnectionPool pool("http://api.example.com", 8);
auto r = pool.get("/users/1");
auto st = pool.stats();    // { created, reused, closed }
```

`ConnectionPool` **完整转发** `Client` 的请求方法（每个线程一个 Client）：

| 类别 | 方法 |
|---|---|
| HTTP 动词 | `get` `post` `put` `patch` `del` `head` `options` `connect` `trace` |
| 任意方法 | `request(method, path, body, headers, content_type, auth)` |
| 表单 | `post_form` `post_multipart` |
| 流式 | `stream` `stream_request` `stream_sse` |

```cpp
// 任意方法的流式请求（池里也支持）
pool.stream_request("POST", "/upload", [&](std::string_view chunk, bool last) {
    ...
    return true;
});
```

> **注意**：`Client::request()` 的参数顺序是
> `method, path, body, headers, **content_type**, auth`
> —— `content_type` 在 `auth` **前面**。
> （内部实现叫 `request_impl`，参数顺序不同，但那是私有的。）

### 7.3 流式响应（不缓冲整个 body）

```cpp
// 通用：逐块回调
cli.stream("/download/big.zip", [&](std::string_view chunk, bool last) {
    file.write(chunk.data(), chunk.size());
    return true;              // 返回 false 可提前中止
});

// SSE：自动解析成 (event, data)
cli.stream_sse("/events", [&](std::string_view event, std::string_view data) {
    std::cout << "[" << event << "] " << data << "\n";
    return true;
});
```

回调约定：`(chunk, false)` 中间块、`(chunk, true)` 结束块、返回 `false` 中止。

**SSE 的「连接就绪」回调（`on_open`）**

SSE 最容易踩的坑是「什么时候连接算建立了」。
如果服务端**先发一个心跳、再发业务事件**，或者广播和订阅之间有竞态，
用「等第一个事件」来判断就绪就会误判。

`on_open` 在**响应头到达**时触发一次，可以立刻开始发第一条消息：

```cpp
std::atomic<bool> ready{false};

cli.stream_sse("/events",
    [&](std::string_view event, std::string_view data) {
        std::cout << "[" << event << "] " << data << "\n";
        return true;
    },
    {}, {},                      // headers, auth
    [&](int status, const std::map<std::string, std::string>& hdrs) {
        // 响应头已到 —— 连接确实建立了（事件可能还一个都没来）
        ready = (status == 200);
    });

// 另一个线程里等 ready 再广播
while (!ready) std::this_thread::sleep_for(std::chrono::milliseconds(10));
hub->broadcast("news", "hello");
```

`stream()`（通用流式）也支持同样的 `on_open` 参数。

### 7.4 重试 + 指数退避

```cpp
mws::Client cli("http://api.internal");
cli.retry(3, std::chrono::milliseconds(100));   // 3 次，100ms 起指数退避
```

**默认按幂等方法重试**（避免重复下单）：

| 情况 | 是否重试 |
|---|---|
| `GET` / `HEAD` / `OPTIONS` / `PUT` / `DELETE` / `TRACE` + `429` / `502` / `503` / `504` | ✅ |
| `POST` / `PATCH` 的 HTTP 状态重试 | ❌ |
| 连接失败 / 超时（传输层错误） | 幂等方法 ✅；`POST` / `PATCH` ❌（可能已送达，重试会重复写入） |

退避是 `base * 2^(n-1)`，并带 **±25% jitter**。若 `Retry-After` 是正数秒数，
直接采用该值（当前实现上限 60 秒），而不是再与退避取最大值；HTTP-date 格式目前不解析，无有效提示时才使用退避。
如果确认目标接口具备业务幂等性，可显式打开 `cli.retry_non_idempotent_on_transport_error(true)`
让 `POST` / `PATCH` 也参与传输错误重试；仍可用 `retry_policy` 完全自定义。

精细控制用 `retry_policy`：

```cpp
// 返回值 = 最多还重试几次（0 = 不重试）
//
// 参数：method（HTTP 方法）、status（状态码，传输失败时是 0）、
//       transport_error（是不是传输层失败：连不上 / 超时）
cli.retry_policy([](const std::string& method, int status, bool transport_error) {
    if (transport_error) return 2;                        // 网络问题，重试 2 次
    if (status == 429 || status == 503) return 3;         // 服务端过载/限流
    return 0;                                             // 其它不重试
});
```

> ⚠️ 设置了 `retry_policy()` 之后，`retry()` 里的次数设置会被**完全忽略** ——
> 判定逻辑整个换成了你给的这个函数。

常见组合：只对 GET 重试，POST 一律不重试：

```cpp
cli.retry(3);
cli.retry_policy([](const std::string& method, int, bool) {
    return method == "GET" ? 2 : 0;
});
```

### 7.5 HTTP 代理（CONNECT 隧道）

```cpp
mws::Client cli("http://api.example.com");
cli.proxy("http://127.0.0.1:8080");
```

内部流程：连代理 → `CONNECT target:port` → 收到 `200 Connection established`
→ 在同一条 socket 上跑标准 HTTP/1.1（`Host:` 头仍然是**目标主机**）。

### 7.6 Cookie jar（自动存 / 自动发）

```cpp
mws::Client cli("http://api.example.com");
cli.cookie_jar(true);

// 之后：
//   - 响应里的 Set-Cookie 会被自动存下来
//   - 后续请求会自动带上 path / domain 匹配的 cookie
cli.clear_cookies();     // 清空
```

内存实现（name → value + path + domain 匹配）。

> **Cookie 值会被百分号编码**（RFC 6265 §4.1.1）。
> `res.cookie("token", "a; b")` 发出去是 `token=a%3B%20b`，
> 客户端 jar 存的是**解码后的原始值** —— 往返一圈不会双重编码。
> 这样也堵住了 CRLF 造成的**响应头注入**。

### 7.6·一、HTTP 协议辅助函数（`mws::http`）

`mws_client.hpp` 里有一组**公开的纯函数**，实现的是 HTTP 规范本身。
自己写 cookie jar / 自己跟重定向 / 写代理工具时可以直接复用：

```cpp
#include "mws_client.hpp"

// Cookie 路径匹配（RFC 6265 §5.1.4）
mws::http::cookie_path_match("/foo/bar", "/foo");    // true
mws::http::cookie_path_match("/foobar",  "/foo");    // false（按路径段匹配）
mws::http::cookie_path_match("/foo/bar", "/foo/");   // true（以 '/' 结尾也匹配）

// Cookie 域名匹配（RFC 6265 §5.1.3）
mws::http::cookie_domain_match("www.example.com", "example.com");   // true
mws::http::cookie_domain_match("notexample.com",  "example.com");   // false

// 绝对 URL 解析（query 保留、fragment 去掉、IPv6 正确拆端口）
std::string host, path, scheme;
int port = 0;
mws::http::split_absolute_url("http://[::1]:8080/a?b=1", host, path, port, scheme);
//   host="[::1]"  path="/a?b=1"  port=8080  scheme="http"

// 重定向 Location 解析（绝对 / 协议相对 / 绝对路径 / 相对路径）
mws::http::resolve_location("/old/path", "//other.com/new");   // "/new"
mws::http::resolve_location("/old/path", "/new");              // "/new"
mws::http::resolve_location("/old/path", "new");               // "/old/new"

// IPv6 连 socket 前要去方括号
mws::http::strip_ipv6_brackets("[::1]");   // "::1"
```

这些函数是**纯函数**，不需要起服务器就能单元测试
（见 `tests/http_proto_test.cpp`）。

### 7.6·二、URL 编解码（`mws::url`）

`mws_url.hpp` 里的一组纯函数，**不依赖 uWS** —— 纯客户端也能直接用
（`mws_client.hpp` / `mws_ws_client.hpp` 已经包含了它）。

```cpp
#include "mws_url.hpp"

// 百分号编码
mws::url::encode("hello world");      // "hello%20world"
mws::url::encode("a/b", /*encode_slash=*/false);  // "a/b"

// 百分号解码
mws::url::decode("hello%20world");     // "hello world"
mws::url::decode("%E4%B8%AD%E6%96%87"); // "中文"

// 拼 query string
mws::url::make_query({{"a","1"},{"b","hello world"}});
//   -> "a=1&b=hello%20world"

// 解析 query string / form body
auto q = mws::url::parse_query("a=1&b=hello%20world");
//   -> [("a","1"), ("b","hello world")]
```

#### ⚠️ 「空格」的两种表示 —— 最容易踩的坑

HTTP 里空格有两种表示，而且**两个规范不一样**：

| 表示 | 适用场景 |
|---|---|
| `%20` | 通用百分号编码（RFC 3986），**所有地方都能用** |
| `+` | 只在 `application/x-www-form-urlencoded` 里表示空格（HTML `<form>` 的默认格式） |

**这两个不是互逆的**：

```cpp
mws::url::encode("a b");                    // "a%20b"  （总是用 %20）
mws::url::decode("a%20b");                  // "a b"    ✅
mws::url::decode("a+b", /*plus_as_space=*/true);   // "a b"  ✅
mws::url::decode("a+b", /*plus_as_space=*/false);  // "a+b"  ← '+' 字面
```

`plus_as_space` **只影响 `+`**；`%20` 两种模式都解码成空格。

**该怎么选**：

| 场景 | `plus_as_space` | 原因 |
|---|---|---|
| 解析 query string (`?a=b`) | `false`（默认） | query 里 `+` 是字面加号 |
| 解析 form-urlencoded body | `true` | form 约定 `+` = 空格 |
| 解析 URL path | `false`（默认） | path 里 `+` 是字面加号 |

mws 自己就是这么用的：
- 服务端解析 form body → `parse_query(body, /*plus_as_space=*/true)`
- 服务端解析 query → `parse_query(query, /*plus_as_space=*/false)`
- 客户端发 form → `encode()`（用 `%20`，两边都认）

### 7.7 Unix domain socket

```cpp
mws::Client cli("http://localhost");
cli.unix_socket("/var/run/postgresql/.s.PGSQL.5432");
```

走 uSockets 的 `us_socket_context_connect_unix`，不占端口、不走 TCP 栈。

### 7.8 客户端 WebSocket

```cpp
#include "mws_ws_client.hpp"

mws::ws::WsClient ws("ws://127.0.0.1:8080/ws");

ws.on_open([]() {
    ws.send_text("hello");
});
ws.on_text([](std::string_view msg) {
    std::cout << "recv: " << msg << "\n";
});
ws.on_binary([](std::string_view data) { /* ... */ });
ws.on_close([](int code, std::string_view reason) {
    std::cout << "closed: " << code << "\n";
});
ws.on_error([](std::string_view err) { /* ... */ });

if (!ws.connect()) {
    std::cerr << ws.last_error() << "\n";
    return 1;
}

// 方式 A：阻塞收一条（带超时）
if (auto msg = ws.recv(1000ms)) {
    std::cout << "got: " << msg->payload << "\n";
}

// 方式 B：自己 poll
while (ws.connected()) {
    if (auto msg = ws.recv(50ms)) { /* ... */ }
}

ws.close();
```

支持 text / binary / ping / pong / close 帧，自动回应 ping。收包队列有上限；
写缓冲满时会挂起剩余帧并在 socket 可写时继续发送；析构会释放 loop / context。

**子协议协商**（RFC 6455 §4.1）：

```cpp
mws::ws::WsClient ws("ws://127.0.0.1:8080/graphql");
ws.subprotocols({"graphql-transport-ws", "graphql-ws"});
ws.connect();
std::cout << ws.subprotocol() << "\n";   // 服务端选中的
```

客户端会**严格校验**服务端返回的协议 —— 返回了不在候选列表里的协议，
或者提了候选但服务端一个都没选，握手都会失败。

**permessage-deflate 压缩**（RFC 7692）：

```cpp
mws::ws::WsClient ws("ws://127.0.0.1:8080/ws");
ws.deflate(true);        // 握手时请求压缩
ws.connect();
if (ws.deflate_active()) {
    // send_text / send_binary 会自动压缩
}
ws.send_text_uncompressed("raw");   // 单独这条不压缩
ws.send_binary_uncompressed(bdata); // 同上
```

**控制帧（ping / pong / close）**：

```cpp
ws.send_ping();              // 空 payload 的 ping
ws.send_ping("keepalive");   // 带 payload

ws.send_close(1000, "bye");  // 主动关闭（1000 = normal closure）

// 握手结果（HTTP 状态码）—— 握手失败时看这个
int status = ws.handshake_status();   // 101 = 成功
```

**缓冲区限制**：

```cpp
ws.max_message_size(4 << 20);   // 单条消息上限 4 MB
ws.max_buffer_size(8 << 20);    // 接收缓冲区上限 8 MB
```

**服务端对应的配置**：

```cpp
mws::ws::SimpleWs ws(srv);
ws.compression(uWS::CompressOptions::DEDICATED_COMPRESSOR);  // ⚠️ 必须在 route() 之前
ws.route("/ws", { .on_message = ... });
```

⚠️ `ws.compression(...)` 一定要在 `ws.route(...)` **之前**调用
—— `route()` 会把当时的配置固化进行为对象里。

**服务端子协议**：

```cpp
// 方式 1：固定偏好顺序
ws.route("/graphql", {
    .subprotocols = {"graphql-transport-ws", "graphql-ws"},
    .on_message = [](auto& c, std::string_view msg, bool) { /* ... */ },
});

// 方式 2：自定义选择逻辑
ws.route("/custom", {
    .on_negotiate = [](std::string_view offered, std::string& selected) {
        if (std::string(offered).find("json-rpc") != std::string::npos) {
            selected = "json-rpc";
            return true;
        }
        return false;   // 拒绝握手（HTTP 400）
    },
});
```

handler 里可以读：
`c.subprotocol()`（协商结果）、`c.offered_protocols()`（客户端原始候选列表）。

**服务端消息类型：两种写法**

`on_message` 的第三个参数是 `bool is_text`（历史 API），
`on_message_typed` 用的是 `mws::ws::MsgType` —— 和客户端的 `WsMessage` 一致：

```cpp
ws.route("/ws", {
    // 旧写法（bool）
    .on_message = [](auto& c, std::string_view msg, bool is_text) { /* ... */ },

    // 新写法（MsgType，和客户端统一）
    .on_message_typed = [](auto& c, std::string_view msg, mws::ws::MsgType type) {
        if (type == mws::ws::MsgType::binary) {
            c.send_binary("binary payload");
        }
    },
});
```

两个可以**同时设**，都会被调用（`on_message` 先）。
新代码建议用 `on_message_typed` —— 两端词汇统一，不用记「bool 是 true 还是 false」。

### 7.8·一、服务端 WebSocket 完整 API

#### 广播给所有连接

```cpp
mws::ws::SimpleWs ws(srv);
ws.route("/ws", { .on_open = [](auto& c) { c.send_text("welcome"); } });

// 在 ws 回调里广播
ws.broadcast_text("所有人听得到");
ws.broadcast_binary(binary_data);
ws.broadcast("混合类型", mws::ws::MsgType::text);

// 多少人在线
size_t n = ws.connection_count();

// 全部踢下线（比如服务器要重启）
ws.close_all(1001, "server shutdown");
```

> ⚠️ **线程模型**（重要）：
> `broadcast()` / `close_all()` / `Conn::send()` 底层直接操作 socket 写队列，
> **不是线程安全的** —— 只能在 uWS 的事件循环线程上调用，
> 也就是**只能在 ws 回调里调**。
> 从别的线程调用 = 数据竞争 = 可能写坏帧或崩溃。

#### 主题发布 / 订阅（跨线程安全）

要「从任意线程给某类连接发消息」，用**主题**：

```cpp
// 客户端连接时订阅一个主题
ws.route("/ws", {
    .on_open = [](auto& c) {
        c.subscribe("room:42");     // 订阅
    },
    .on_close = [](auto& c, const auto&) {
        // 断开时 uWS 会自动退订
    },
});

// publish_topic 直接调用 app.publish；不要从任意线程直接调用。
// 跨线程时，把值捕获后 defer 到服务器事件循环：
srv.defer([&ws, msg = std::string("有人说话了")] {
    ws.publish_topic("room:42", msg);
});

// 二进制同样复制数据，并在事件循环中发布
srv.defer([&ws, binary = std::string(binary)] {
    ws.publish_topic("room:42", binary, mws::ws::MsgType::binary);
});

// 有多少人订阅了（仅事件循环线程读取）
size_t n = ws.topic_subscriber_count("room:42");
```

`publish_topic()` 最终直接调用 `app.publish()`；它不是跨线程安全 API，也不保证返回时已经送达。
示例中的 `srv.defer` 只是把调用串回事件循环，且通过值捕获避免异步使用失效引用。
`topic_subscriber_count()` 同样应在事件循环线程读取，并且只能作为当时的订阅者数量提示。

> 跨线程要「广播给所有连接」时，正确做法是：
> 让每个客户端订阅一个内部主题（比如 `"__broadcast__"`），
> 然后用 `publish_topic("__broadcast__", msg)`。
> 不要直接调 `broadcast()`。

#### 连接级配置

```cpp
mws::ws::SimpleWs ws(srv);
ws.max_payload(4 << 20);            // 单条消息上限 4 MB
ws.idle_timeout(60);                // 空闲多久断开（秒）
ws.max_backpressure(1 << 20);       // 单连接积压上限 1 MB
ws.close_on_backpressure(true);     // 积压超限就断开（默认 false）
ws.send_pings(true);                // 自动发 ping 保活（默认 true）
ws.max_lifetime(30);                // 连接最长存活 30 分钟（0 = 不限）
ws.compression(uWS::CompressOptions::DEDICATED_COMPRESSOR);
```

> ⚠️ 这些都**必须在 `ws.route(...)` 之前**调用 ——
> `route()` 会把当时的配置固化进行为对象里。

#### 发送结果

```cpp
auto r = c.send_text("hi");
if (r == mws::ws::SendResult::ok) { /* 成功 */ }
else if (r == mws::ws::SendResult::backpressure) { /* 对方太慢 */ }
```

`SendResult` 有 `ok` / `backpressure` / `dropped` / `closed` 四个值。

#### 连接对象（`Conn`）能读到什么

```cpp
c.subprotocol();          // 协商结果（选中的那个）
c.offered_protocols();    // 客户端原始候选列表
c.user_data();            // 你的自定义数据（State 版）
```

#### 有状态版（每连接存数据）

`SimpleWs` 是无状态版（`WsServer<EmptyState>` 的别名）。
需要「每连接存点东西」（比如登录用户）就用有状态版：

```cpp
struct MyState {
    int user_id = 0;
    std::string nickname;
};

mws::ws::WsServer<MyState> ws(srv);
ws.route("/ws", {
    .on_open = [](mws::ws::WsServer<MyState>::Conn& c) {
        c.user_data()->user_id = 42;      // 存进去（返回的是指针）
    },
    .on_message = [](auto& c, std::string_view msg, bool) {
        int id = c.user_data()->user_id;  // 取出来
        c.send_text("your id is " + std::to_string(id));
    },
});
```

> `user_data()` 返回的是**指针**（`MyState*`），不是引用 ——
> 底层存的是打包类型 `WsUserData<MyState>`，这个方法返回内层你那份。
> 连接断开后指针就失效了，别跨回调保存它。

> `Behavior` 有 9 个回调成员，所以**必须用具名初始化**
> （`.on_message = fn`），不能用 `Behavior{fn1, fn2}` 那种位置写法 ——
> 顺序写错了编译器只会给个警告，不会报错。

---

## 八、C++26 反射 JSON

### 8.0 两条路径：反射（省事） vs ADL（通用）

JSON 自定义类型有**反射与 ADL** 两条路径；反射可处理的类型优先走反射，不能用 ADL 覆盖：

| | **路径 A：C++26 反射** | **路径 B：ADL 自由函数** |
|---|---|---|
| 需要写代码吗 | ❌ 不用 | ✅ 每个类型写 1~2 个函数 |
| 编译器要求 | GCC 16+ 且 `-freflection` | **支持 C++20 concepts / requires 的编译器与标准库**（非 C++17） |
| 支持的类型 | 聚合体（public 成员） | 不走内置 / 反射重载的自定义类型（含非聚合体） |
| 字段名怎么定 | 成员名 | 你自己定 |
| 适合 | 纯数据 DTO | 有特殊逻辑 / 老编译器 / 非聚合体 |

**两条路径可以混用** —— 反射能处理的自定义类型走反射，不能处理的走 ADL。
要确保自定义逻辑被调用，可像下例 `Money` 一样使用非聚合类型。

> 单独使用 JSON 模块至少需要 C++20；完整框架仍按项目的 C++26 配置构建。
> 源码树可 `#include "mws/mws_json.hpp"`（include 路径为 `include/`），或像下文
> 配置 `include/mws/` 后引用 `"mws_json.hpp"`；发布包只需 `#include "mws.hpp"`。

#### 路径 A：反射（推荐）

```cpp
struct User {
    int id;
    std::string name;
    std::vector<std::string> tags;
};

res.json(User{1, "alice", {"admin"}});
// -> {"id":1,"name":"alice","tags":["admin"]}

// 反序列化
auto u = mws::json::from_json<User>(body);
```

反射路径的规则：
- 类型必须是**聚合体**（aggregate），成员都是 public
- 字段名 = 成员名，不能自定义
- **缺失字段**保留默认值（`T tmp{}` 后再逐个覆盖）
- **类型不匹配**抛 `std::runtime_error`
- **未知字段**忽略

> ⚠️ 反射是**可选增强**，不是必需。
> 编译期用宏 `MWS_HAS_CPP26_REFLECTION` 判断（1 = 可用，0 = 不可用）。

#### 路径 B：ADL 自由函数（不要求反射，仍需 C++20）

在**类型所在的命名空间**里提供自由函数（ADL 规则）：

```cpp
namespace app {

struct Money {
    long long cents;
    // 用户声明构造函数使其成为非聚合类型，开启反射后仍走 ADL
    explicit Money(long long value = 0) : cents(value) {}
};

// 序列化
inline void serialize(std::string& out, const Money& m) {
    out += "{\"cents\":";
    out += std::to_string(m.cents);
    out += "}";
}

// 反序列化（可选 —— 不写就只有序列化）
inline void from_json(const mws::json::JsonValue& j, Money& m) {
    if (const auto* v = j.find("cents")) {
        m.cents = static_cast<long long>(v->number);
    }
}

}  // namespace app

// 用起来和反射完全一样
std::string s = mws::json::to_json(app::Money{1999});
// -> {"cents":1999}
```

⚠️ **两个方向是独立的** —— 写了 `serialize()` 不等于自动有 `from_json()`，
需要反序列化就得自己写 `from_json()`。

也支持 `to_json(const T& v, std::string& out)` 这个签名（参数顺序相反）。

### 8.0.1 怎么知道我的编译器有没有反射？

```cpp
#if MWS_HAS_CPP26_REFLECTION
    // 反射可用
#else
    // 走 ADL
#endif
```

CMake 会自动探测（`check_cxx_compiler_flag("-freflection" ...)`），
不需要你手动配。

**GCC 16+ 必须加 `-freflection`** —— 只写 `-std=c++26` 不够。
CMake 已经处理好了；如果你手写编译命令，记得带上。

升级 GCC 后**不需要改代码**：门控是 `>= 202506L` 的下限判断，
不是精确匹配，编译器报更高的值会自动启用。

### 8.0.2 忘了写 serialize 怎么办？

会得到一个**编译错误**（不是运行时才炸），并且错误信息会告诉你有哪几个方案：

```
error: static assertion failed: mws: 该类型无法序列化为 JSON。
  方案 1（推荐，任何编译器都可用）：为该类型提供自由函数（ADL 可找到）：
      inline void serialize(std::string& out, const YourType& v) { ... }
    ...
  方案 3：使用 C++26 原生反射 —— 要求编译器支持且开启反射
    （GCC 16+ 需加 -freflection；当前构建 MWS_HAS_CPP26_REFLECTION = 0，本构建不支持）。
```

**这是设计如此** —— 宁可编译期报错，也不要静默写出错误的 JSON。

### 8.1 JSON DOM（手动解析时用）

不需要反射时，可以直接用 DOM 手动取字段。
`JsonValue` 的字段是 public 的，但**建议用类型化访问器** ——
直接读 `v.number` 的话，类型不对会**静默**读到错的值
（字符串 JSON 里塞了 `"number"`，读到的是 `0.0`，看不出来）。

```cpp
#include "mws_json.hpp"

mws::detail::JsonParser parser(body);
auto dom = parser.parse();        // 也可以 mws::detail::from_json<JsonValue>(body)

// ---- 类型判断 ----
dom.is_object();  dom.is_array();  dom.is_string();
dom.is_number();  dom.is_bool();   dom.is_null();

// JsonValue 内部用 std::variant 存储（当前活跃成员之外的成员不占空间），
// dom.type() 返回 JsonValue::Type；注意成员访问器（dom.number / dom.str 等）
// 仍是代理对象，读时不检查类型、写时自动切成对应 Type ——
// 类型不对时静默读错值，所以取值请用下面的类型化访问器：
JsonValue::Type t = dom.type();

// ---- 类型化取值（类型不对返回 nullopt）----
auto n = dom.as_number();              // std::optional<double>
auto s = dom.as_string();              // std::optional<std::string_view>
auto b = dom.as_bool();                // std::optional<bool>

// ---- 带默认值的版本（类型不对就用 fallback）----
double n2 = dom.as_number(0.0);
std::string_view s2 = dom.as_string("default");

// ---- 数组 / 对象（只读引用；类型不对返回静态空容器）----
const auto& arr = dom.as_array();
const auto& obj = dom.as_object();     // vector<pair<string, JsonValue>>

// ⚠️ as_array()/as_object() 分不清「不是数组」和「是空数组」——
//    两种情况 size() 都是 0。要区分就用 try_* 版本：
auto p = dom.try_array();              // optional<const vector<JsonValue>*>
if (!p) {
    // 不是数组
} else if ((*p)->empty()) {
    // 是数组，但是空的
}

// ---- 按 key / 按路径找 ----
const JsonValue* user = dom.find("user");
const JsonValue* name = dom.at_path("user.profile.name");   // nullptr = 找不到
```

> `at_path` 用点号分隔路径；中间任一段不是对象就返回 `nullptr`（不抛异常）。

### 8.1·一、JSON 序列化（DOM → 字符串）

```cpp
// 紧凑（无空格）
std::string s = dom.dump();

// 缩进美化（indent = 空格数）
std::string pretty = dom.dump(2);

// 直接写进已有 buffer（避免额外分配）
std::string buf;
dom.dump_to(buf);
dom.dump_to(buf, 2);        // 缩进版
```

> `dump()` 的 `indent` 默认是 `-1`，表示**紧凑输出**（无换行无空格）。
> `dump(2)` / `dump(4)` 会换行并缩进。

### 8.1·二、构建 JSON（不用解析）

```cpp
using namespace mws::json;

// 空对象 / 空数组
auto obj = JsonValue::make_object();
auto arr = JsonValue::make_array();

// 往对象里塞字段
obj.set("name", "alice");
obj.set("age", 30);

// 往数组里塞元素
arr.push_back(42);
arr.push_back(JsonValue::make_object());
arr.emplace_back(JsonValue("hello"));    // push_back 的移动版

std::string s = obj.dump();
```

> 对象用 `set(key, value)`，数组用 `push_back(value)` / `emplace_back(value)` ——
> 语义由当前类型决定。

### 8.1·三、其它常用操作

```cpp
// 判断空
bool e = dom.empty();

// 取数组 / 对象的迭代器（range-for 用）
for (const auto& [key, val] : dom.as_object()) {
    std::cout << key << " = " << val.dump() << "\n";
}
for (const auto& item : dom.as_array()) {
    // ...
}

// 用路径直接取值（带 fallback）
auto v = dom.value_at_path("user.profile.name", "unknown");

// 对象里有没有这个 key
bool has = dom.contains("user");

// 清空 / 重置
dom.set_type(JsonValue::Type::Object);   // 重置成空对象
dom.set_type(JsonValue::Type::Array);    // 重置成空数组

// 数组 / 对象访问器只提供只读视图；修改请用 set/push_back 等
const auto& a = dom.as_array();
const auto& o = dom.as_object();
```

### 8.1·四、解析器的其它用法

```cpp
// 简单的解析入口
auto dom = mws::json::parse(body);       // 解析失败抛 std::runtime_error

// JsonParser 可以限制嵌套深度（防栈溢出）
mws::detail::JsonParser parser(body);
parser.max_depth(32);      // 超过就报错
auto dom = parser.parse();
```

处理不可信输入，优先用 `mws::json::try_parse()`：解析失败返回 `std::nullopt`，
可通过 `std::string* error` 取得错误信息（成功时不会清空它）：

```cpp
std::string error;
auto dom = mws::json::try_parse(req.body(), &error);
if (!dom) {
    res.fail(400, "BAD_JSON", error);
    return;
}
// 使用 *dom；不需要错误详情时可只传 body

// 文件入口（BOM 自动处理，失败返回 nullopt / false）
auto file_dom = mws::json::parse_file("config.json", &error);
auto cfg_obj = mws::json::from_file<AppConfig>("config.json", &error);
mws::json::to_file("config.json", cfg_obj, 2, &error);
```

> `parse()` / `from_json<T>()` 的解析或类型错误仍抛 `std::runtime_error`，
> 服务端调用时应捕获异常，避免逃出请求回调；`try_parse()` 只解析 DOM，
> `Req::json<T>()` / `ClientResponse::json<T>()` / `json::from_file<T>()`
> 才会同时捕获后续类型转换异常。
> 客户端的 `ClientResponse::json<T>()` 则在失败时返回 `std::nullopt`。

---

## 八·五、日期时间工具（`mws_time.hpp`）

独立头文件，**零依赖**（只用 `std::chrono`），不拖进 uWebSockets：

```cpp
#include "mws_time.hpp"
```

### HTTP 日期（RFC 7231 的 IMF-fixdate）

HTTP 里所有日期头都是这个固定格式 —— 手写每次都要处理闰年、月份天数、
GMT 拼写，这里一次做对：

```cpp
using namespace mws::time;

// 格式化
auto now = time::now();
std::string s = time::format_http(now);
// "Sat, 05 Dec 2026 20:36:00 GMT"

// 解析（支持 RFC 7231 要求接收方必须支持的两种格式 + asctime）
auto t = time::parse_http("Sun, 06 Nov 1994 08:49:37 GMT");   // optional<sys_time>
auto t2 = time::parse_http("Sunday, 06-Nov-94 08:49:37 GMT");  // RFC 850
auto t3 = time::parse_http("Sun Nov  6 08:49:37 1994");         // asctime
```

> 解析失败返回 `std::nullopt`（不抛异常）。
> 非法日期（如 `31 Feb`、非闰年的 `29 Feb`）会被拒绝。

### ISO 8601 / RFC 3339

```cpp
std::string iso = time::format_iso8601(now);        // "2026-12-05T20:36:00Z"
std::string iso2 = time::format_iso8601_ms(now);     // "2026-12-05T20:36:00.123Z"

auto t = time::parse_iso8601("2026-12-05T20:36:00+08:00");   // 自动换算成 UTC
auto t2 = time::parse_iso8601("2026-12-05");                  // 只有日期
```

### 时长解析 / 格式化

```cpp
auto d = time::parse_duration("2h30m");     // 9000000 毫秒
auto d2 = time::parse_duration("500ms");
auto d3 = time::parse_duration("1.5h");
auto d4 = time::parse_duration("90");       // 无单位 -> 秒

std::string s = time::format_duration(d);   // "2h 30m"
std::string s2 = time::format_duration(d2);  // "500ms"
```

支持单位：`ms` / `s` / `m` / `h` / `d` / `w`（大小写不敏感，支持小数）。
格式不对返回 `std::nullopt`。

### 其它

```cpp
int64_t ts = time::unix_seconds(now);       // Unix 时间戳
int64_t ms = time::unix_millis(now);        // 毫秒时间戳
auto t = time::from_unix_seconds(1764956160);
auto t2 = time::from_unix_seconds(1764956160000ull / 1000);
std::string_view wd = time::weekday_name(now);   // "Saturday"
int doy = time::day_of_year(now);                // 一年中的第几天（1..366）
```

### 时间加减

```cpp
using namespace mws::time;

auto now = time::now();

// 加一个时长
auto later = time::add(now, std::chrono::minutes(30));

// 「现在 + 30 分钟」
auto in30 = time::now_plus(std::chrono::minutes(30));
```

> `add()` 是纯函数（给一个时间点加时长），`now_plus()` 是「取当前时间再加」。

### 时间戳 <-> 日历时间

```cpp
using namespace mws::time;

// 日历时间 -> 时间点
auto t = time::from_civil(2026, 12, 5, 20, 36, 0);

// 时间点 -> 日历时间
auto c = time::to_civil(t);
int year = c.year;                 // int
unsigned month = c.month;           // 1..12
unsigned day = c.day;               // 1..31
unsigned hour = c.hour, minute = c.minute, second = c.second;
```

> `Civil` 里除了「年」都是 `unsigned` —— 月份是 **1..12**，
> 日是 **1..31**（和人类习惯一致，不是 C 的 0-based）。

### 间隔常量

```cpp
using namespace mws::time;

// 常用间隔（是常量，不是函数）
std::chrono::seconds  s  = time::interval::sec;
std::chrono::minutes  m  = time::interval::min;
std::chrono::hours    h  = time::interval::hour;
std::chrono::hours    d  = time::interval::day;    // 24 小时
std::chrono::hours    w  = time::interval::week;   // 168 小时

auto later = time::now() + time::interval::day;
```

> **只处理 UTC**。HTTP 头里的日期一律是 GMT，零依赖做不到本地时区。
> 需要本地时间请自己用 `std::chrono::localtime`
> （⚠️ MinGW / MSVC 上它**不是线程安全的**）。

---

## 八·六、配置解析（`mws_config.hpp`）

独立头文件，**零依赖**，不拖进 uWebSockets：

```cpp
#include "mws_config.hpp"
```

### 环境变量：类型安全 + 全量错误收集

```cpp
using namespace mws::config;

auto cfg = config::from_env();

int         port   = cfg.get_int("PORT", 8080);
std::string host   = cfg.get_str("HOST", "0.0.0.0");
bool        debug  = cfg.get_bool("DEBUG", false);
double      ratio  = cfg.get_double("RATIO", 1.0);
std::vector<std::string> allow = cfg.get_list("ALLOW_HOSTS");  // "a,b,c"

// 必填项：缺失就记错误
std::string secret = cfg.require_str("SECRET");

// 一次性看到所有问题
if (!cfg.ok()) {
    std::fprintf(stderr, "配置错误: %s\n", cfg.error_text().c_str());
    // 配置错误: PORT: 不是合法整数: abc; SECRET: 缺少必填配置项
    return 1;
}
```

> **设计要点**：`get_*` 在出错时会**记录错误**而不是静默返回默认值 ——
> 这样「查 20 项，最后统一看 `ok()`」能一次报全所有问题，
> 而不是改一个错一次。
> 只想「试探性读一下」就用 `try_int()` / `try_str()` 等（不记录错误）。

### 三种读取方式：`try_*` / `get_*` / `require_*`

同一个键，三种读法，语义完全不同。**这是最容易用错的地方**：

| 方式 | 缺失 | 类型不对 | 记错误 |
|---|---|---|---|
| `try_*()` | 返回 `std::nullopt` | 返回 `std::nullopt` | ❌ 不记 |
| `get_*(key, fallback)` | 返回 fallback | 返回 fallback | ✅ 记 |
| `require_*(key)` | 返回零值 | 返回零值 | ✅ 记 |

```cpp
using namespace mws::config;

auto cfg = config::from_env();

// ---- try_*：不确定在不在，用 optional 判断 ----
if (auto p = cfg.try_int("PORT")) {
    std::printf("PORT = %d\n", *p);
}

// ---- get_*：有 fallback，缺失/非法都用它 ----
int port = cfg.get_int("PORT", 8080);

// ---- require_*：必填项，缺失或非法都记错误 ----
std::string secret = cfg.require_str("SECRET");
int64_t ts = cfg.require_int64("TIMESTAMP");

// bool / double 同理
bool        dbg    = cfg.get_bool("DEBUG", false);
double      ratio  = cfg.get_double("RATIO", 1.0);
bool        must   = cfg.require_bool("ENABLED");
double      mustd  = cfg.require_double("THRESHOLD");

// 列表
std::vector<std::string> hosts = cfg.get_list("ALLOW_HOSTS");
```

> **`try_*` 和 `get_*` 的区别就是「记不记错」**：
> `try_*` 用来「探一下有没有」，不会污染 `cfg.ok()`；
> `get_*` / `require_*` 用来「这值必须对」，错了要报出来。

### 别名：同一个配置项多个名字

现实里同一个配置项经常有几种叫法 —— 环境变量 `PORT`、
INI 里的 `server.port`、老配置里的 `server_port`。

```cpp
auto cfg = config::from_all(".env", "config.ini");

// 主名 -> 别名列表
cfg.alias("PORT", "server.port");
cfg.alias("PORT", {"server_port", "http.port"});   // 一次多个

// 读的时候只用主名：先查 PORT，查不到再依次查别名
int port = cfg.get_int("PORT", 8080);
```

查找顺序：**主名优先**，主名不存在才依次查别名。

> `from_ini()` 已经自动建立了 `"server.port"` ↔ `"server_port"` 的别名，
> 所以 INI 段落里的键两种写法都能读到，不用手动 `alias()`。

### 查看和导出

```cpp
cfg.has("PORT");              // 有没有
cfg.keys();                  // 所有键名
cfg.size();                  // 有多少个
cfg.source();                // 底层 Source（只读）

std::printf("%s\n", cfg.dump().c_str());     // 全部键值（调试用）
std::printf("%s\n", cfg.error_text().c_str()); // 所有错误，一行一个
std::printf("%s\n", cfg.error_json().c_str()); // 所有错误，JSON 数组
cfg.error_count();            // 错误条数
cfg.errors();                 // std::vector<ConfigError>
```

### 手动设置

```cpp
Config cfg;
cfg.set("PORT", "8080");     // 直接塞一个值
```

### 手动加错误 / 清错误

```cpp
cfg.add_error("PORT", "必须在 1024 以下");   // 业务逻辑的校验错误也往里塞
if (!cfg.ok()) { /* ... */ }
cfg.clear_errors();                        // 清空重来
```

### 配置文件统一入口

```cpp
#include "mws_config.hpp"

auto cfg = config::from_file("config.toml");   // .toml / .ini / .env / .json
std::vector<ConfigError> errors;
auto cfg_checked = config::from_file("config.json", &errors);
if (!cfg_checked) {
    for (const auto& e : errors) std::fprintf(stderr, "%s\n", e.message.c_str());
}
```

`from_file()` 按扩展名分派，返回 `std::optional<Config>`；
`from_json_file()` 单独解析 JSON 配置。JSON 文件支持 UTF-8 BOM。

### `.env` 文件

```cpp
auto cfg = config::from_file(".env");
```

支持的格式：

```ini
# 注释
KEY=value
KEY="双引号的值"        # 引号会被去掉
KEY='单引号的值'        # 引号会被去掉
export KEY=value        # export 前缀会被忽略
EMPTY=                  # 空值
KEY=value # 行尾注释    # 引号外的 # 是注释
```

### INI 风格（带段落）

```cpp
auto cfg = config::from_file("config.ini");
```

```ini
[server]
port = 8080
host = 0.0.0.0

[db]
url = postgres://localhost/app
```

段落内的键有两种取法：`"server.port"` 和 `"server_port"`（下划线别名）。

### 多来源合并（优先级）

```cpp
// 当前 from_all() 的实际优先级：INI > .env > 环境变量
// merge() 先到先得，不覆盖已有键。
auto cfg = config::from_all(".env", "config.ini");

// 若部署时要求环境变量 > .env > INI，应从高优先级开始合并：
Config deployment_cfg;
deployment_cfg.merge(config::env_source());
deployment_cfg.merge(config::dotenv_source(".env"));
deployment_cfg.merge(config::ini_source("config.ini"));
```

当前 `from_env_with_dotenv()` 同样是 `.env` 优先于环境变量。
这些工厂函数尚不提供通常期望的“环境变量覆盖文件”语义；需要这种行为时，
使用上面的手动合并顺序。单个键需要显式覆盖时使用 `set()`。

### 声明式校验

```cpp
auto r = config::Validator()
            .require("SECRET", config::req_str().min_len(16))
            .require("PORT",   config::req_int().range(1, 65535))
            .require("MODE",   config::req_str().one_of({"fast", "slow"}))
            .optional("TIMEOUT", config::req_int())
            .optional_with_default("DEBUG", config::req_bool(), "false")
            .run(cfg);

if (!r.ok()) {
    std::fprintf(stderr, "%s\n", r.error_text().c_str());
    return 1;
}
int port = r.get_int("PORT");   // 校验通过，类型确定
```

可用的约束：`.min_len(n)` / `.max_len(n)` / `.range(lo, hi)` /
`.one_of({...})` / `.default_value(v)` / `.message("...")` / `.allow_empty()`。

### 简版入口：`mws::env`

只需要读一两个环境变量时用这个（不记录错误，类型不对就返回 fallback）：

```cpp
#include "mws.hpp"   // mws::env 已经内建

int port = mws::env::get_int("PORT", 8080);
bool dbg = mws::env::get_bool("DEBUG", false);
```

---

## 八·六·一、配置热更新（`watch_file`）

```cpp
#include "mws_config.hpp"

auto watcher = mws::config::watch_file("app.toml", [](const mws::config::Config& cfg) {
    // 更新运行期状态（回调在调用 poll() 的线程执行）
});
watcher->start();                      // 后台线程自动轮询
// 或主线程定期调用 watcher->poll();   // 不需要额外线程

auto cfg = watcher->current();         // 线程安全读取最新配置
auto gen = watcher->generation();      // 每次成功 reload +1
```

文件变化后经过 100ms debounce 才读取，避免读到写入中的半截文件；
解析失败时保留旧配置并触发 `on_error` 回调。`interval` / `debounce` 可自定义。

## 九、构建

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

**依赖已全部本地化，默认离线构建，不需要联网。**

### 构建目标

| 目标 | 作用 |
|---|---|
| （默认） | 编译库 + 全部测试 + 演示程序 |
| `bench` | 只跑压测（`load_test` / `sse_load_test`） |
| `release` | 生成发布产物（单头文件 + 单静态库），并跑冒烟测试 |
| `release_fast` | 同上，但跳过冒烟测试（调试生成流程时用） |
| `docs_check` | 校验 README 里的代码示例真的能编译 |

测试怎么跑见 [十、测试](#十测试)。

`vendor/` 里放着头文件 + 预编译静态库：

| 目录 | 内容 |
|------|------|
| `vendor/include/uWebSockets/` | uWebSockets 头文件（HTTP / WebSocket） |
| `vendor/include/uSockets/` | uSockets 头文件（事件循环） |
| `vendor/include/zlib/` / `zlib-ng/` | zlib / zlib-ng 头文件 |
| `vendor/include/curl/` | libcurl 头文件（HTTP 客户端） |
| `vendor/include/toml++/` | toml++ 单头文件（TOML 配置） |
| `vendor/include/libuv/` | libuv 头文件（Windows poll 后端） |
| `vendor/include/brotli/` | brotli 头文件（`Content-Encoding: br`） |
| `vendor/include/zstd/` | zstd 头文件（`Content-Encoding: zstd`） |
| `vendor/lib/*.a` | 上面这些库的预编译静态库（已加入版本控制） |

依赖版本：

| 依赖 | 版本 |
|------|------|
| uSockets | v0.8.8 |
| uWebSockets | v20.81.0 |
| zlib-ng | 2.3.3 |
| curl | 8.24.0 |
| toml++ | 3.5.1 |
| zlib | v1.3.1 |
| libuv | v1.51.0 |
| brotli | v1.1.0 |
| zstd | v1.5.7 |

> **注意**：静态库和编译器的 ABI 绑定（当前是 MinGW GCC x86-64 / Release）。
> 换编译器（MSVC / Clang）或者换架构，需要重新生成 `vendor/`：
>
> ```bash
> powershell -ExecutionPolicy Bypass -File tools/build_vendor.ps1
> ```
>
> 该脚本会联网拉源码、编译出静态库并刷新 `vendor/`。
> 平时不用跑 —— 仓库里已经有现成的 `vendor/`。

**Windows 说明**：uSockets 在 Windows 上没有内置 poll 后端，CMake 已配置走 libuv。

<details>
<summary>想改回「联网自动拉源码编译」？</summary>

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release -DMWS_VENDORED_DEPS=OFF
```

这时 CMake 会用 `FetchContent` 拉源码自己编（首次需联网）。
</details>

---

## 九·五、发布（单头文件 + 单静态库）

发布版把服务端、客户端、JSON、Logger 和访问日志适配器**合并成一个**
`mws.hpp`。只需这个头文件和 `libmws.a`，无需另带 `logger.hpp`、JSON 库
或第三方头文件目录。

注意源码版与发布版的区别：源码树中的 `include/mws/mws.hpp` 是服务端核心，
扩展模块按需包含；发布版同名头文件是完整合并版。不要按文件名相同就将二者互换。
JSON 和 Logger 的 inline / 模板实现位于头文件，底层依赖实现位于静态库。

```bash
cmake --build build --target release
```

产物在 `build/release/`：

```
build/release/
├── include/
│   └── mws.hpp          单头文件（含服务端 / 客户端 / JSON / Logger / 扩展）
├── lib/
│   └── libmws.a         单静态库（含 uSockets / libuv / zlib / brotli / zstd）
├── examples/            可独立构建的发布包样例（附 CMakeLists.txt）
├── README.md            完整参考文档（本文件）
├── QUICKSTART.md        发布包快速说明与样例编译命令
├── LICENSE
└── THIRD_PARTY_LICENSES.md
```

用法：

```cmake
add_executable(myapp main.cpp)
target_compile_features(myapp PRIVATE cxx_std_26)
# 使用反射序列化时，另需支持 C++26 反射的编译器；GCC 16 还需加 -freflection。
target_include_directories(myapp PRIVATE mws_release/include)
target_link_directories(myapp PRIVATE mws_release/lib)
target_link_libraries(myapp PRIVATE mws
    ws2_32 iphlpapi advapi32 userenv psapi dbghelp shell32 ole32 user32 crypt32 bcrypt)
```

```cpp
#include "mws.hpp"   // 一个头文件，服务端 + 客户端都有
```

```cpp
// 服务端
mws::Server srv;
srv.get("/ping", [](const mws::Req&, mws::Res& res) {
    res.json(std::map<std::string, int>{{"pong", 1}});
});
srv.run("127.0.0.1", 8080);

// 客户端（在另一个程序或线程中运行）
mws::Client cli("http://127.0.0.1:8080");
auto resp = cli.get("/ping");
```

### 发布包：同时使用 JSON 与 Logger

下面是独立的完整程序，只包含发布的 `mws.hpp`，无需初始化服务器。

```cpp
// doccheck: release-header
#include "mws.hpp"

int main() {
    lg::init(lg::cfg().file("app.log").async(true, 4096));

    auto user = mws::json::JsonValue::make_object();
    user.set("name", "alice");
    user.set("age", 30);
    const auto text = user.dump();
    LOG_INFO("JSON: {}", text);

    std::string error;
    if (auto parsed = mws::json::try_parse(text, &error)) {
        if (const auto* name = parsed->find("name")) {
            LOG_INFO("name={}", name->as_string("unknown"));
        }
    } else {
        LOG_ERROR("invalid JSON: {}", error);
    }

    lg::shutdown(); // 正常退出前排空异步日志
}
```

JSON 的 DOM、ADL 与反射用法见第八节，日志等级、sink、滚动与异步配置见六·九节。

> **纯客户端场景**（爬虫 / 调用第三方 API / CI 脚本）如果不想拖进
> uWebSockets，源码树里的 `include/mws/mws_client.hpp` 仍然可以单独用。
> 发布包里为了「一个文件」的简洁性，把客户端也合并进来了。

**实现要点**（`tools/release.cmake` + `tools/amalgamate.cmake`）：

- 按**拓扑序**合并 `include/mws/*.hpp` 和 `include/logger.hpp`，
  同时内联所需第三方头文件；保留标准库与系统头文件依赖。
- 每个模块包在自己的 `#ifndef MWS_MOD_XXX` guard 里 ——
  这样用户即使同时 include 发布的 `mws.hpp` 和源码树的 `mws_client.hpp`
  （两边共享 `str / url / http / json`），也不会重复定义。
- 合并时清掉 UTF-8 BOM（源文件带 BOM，合并后会出现在文件中间导致编译失败）。
- `libmws.a` 是**打平**的：先解包所有 `.a` 的成员再重新打包 ——
  直接 `ar rcs out.a a.a b.a` 会得到嵌套归档，GNU ld 找不到里面的符号。
- 生成后**自动跑冒烟测试**（`tests/release/smoke_test.cpp`）：
  只用产物编译 + 链接 + 跑端到端请求，产物不可用则构建失败。

---

## 十、测试

### 10.1 一键跑全部（推荐）

```bash
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

**共 58 项（含 1 个文档自检 `docs_check_test`）**，耗时因机器与构建类型而异（Windows / MinGW GCC 16 上约数十秒）。

`ctest` 会自动处理三类程序，**不用手工维护名单**：

| 类别 | 怎么处理 | 例子 |
|---|---|---|
| 单元测试 | 自动注册，跑 | `client_test` / `result_test` / … |
| 手动服务器 | **自动跳过** | `audit_test` / `ws_test` / … |
| 压测 | **不注册** | `load_test` / `sse_load_test` |

> **手动服务器**的判定是**扫描源码**：有 `run("127.0.0.1", ...)` 调用
> **且**没有 `std::thread`（= 会一直挂着），就跳过。
> 新增测试不用改 CMakeLists。
>
> **压测**不进 ctest —— `load_test` 一次打 20000 个请求，要跑几十秒，
> 而且结果受机器负载影响，不该当 CI 门禁。要跑用：
>
> ```bash
> cmake --build build --target bench
> ```

### 10.1.1 文档自检（README 示例能编译）

```powershell
cmake --build build --target docs_check
# 或
powershell -ExecutionPolicy Bypass -File tools/check_docs.ps1
```

README 是这个项目**唯一的门面文档**，用户第一件事就是复制「快速开始」去编译。
所以这个检查会：

1. 提取 README 里所有 ` ```cpp ` 代码块；
2. 含 `int main` 的**完整程序** → 逐个丢给编译器，必须编译通过；
3. **片段**（没有 `int main` 的示意代码）→ 把里面的 `srv.xxx(` / `res.xxx(` 等
   方法名和框架的公开 API 名单比对，引用了不存在的方法就报错。

> 这两条合起来能抓住「文档写了不存在的 API」这类问题。
> 之前 README 的快速开始里就写着 `srv.listen(...)` —— `Server` 根本没有这个方法，
> 用户第一分钟就撞上编译错误。现在这种问题会在 `ctest` 里直接挂掉。

它同时注册成 ctest 用例（`docs_check_test`），所以 `ctest` 会自动守住这条线。

### 10.2 Windows 批量跑（带摘要）

```powershell
powershell -ExecutionPolicy Bypass -File .\run_tests.ps1
```

输出每个测试的断言数汇总（比 ctest 详细）。

### 10.3 手动跑单个测试

```bash
cd build
./client_test          # HTTP 客户端             
./stream_test          # 服务端流式 / SSE / Range 
./stream_client_test   # 客户端流式响应           
./sse_hub_test         # SSE Hub / Last-Event-ID 
./validate_test        # 校验 DSL                
./pool_test            # 连接池                  
./ws_client_test       # 客户端 WebSocket        
./ws_proto_test        # WS 子协议 + 压缩        
./aspect_test          # 后置切面                
./router_test          # 路由约束                
./compress_test        # 压缩 + Vary 累加       
./feature2_test        # 拦截器 / 自定义方法      
./snapshot_test        # 请求元数据快照           
./multipart_test       # multipart 流式解析       
./multipart_parser_test # multipart 解析器单元测试 
./client_enhanced_test # 重试 / Cookie jar        
./proxy_test           # HTTP CONNECT 代理        
./sdk_fixes_test       # SDK 易用性 / Bug 修复    
./http_test            # HTTP 语义 / 字符串工具 
./http_proto_test      # 协议辅助函数（纯函数）   
./typed_test           # 带类型取值              
./cors_test            # CORS 中间件             
./ratelimit_gc_test    # 限流器 GC（内存泄漏防护）
./ratelimit_ip_test    # 按 IP 限流（429 真的生效）14
./json_robust_test     # JSON 健壮性             
./decompress_test      # 内容解码 / 解压炸弹防护  
./redirect_test        # 客户端重定向 URL 解析    
./ws_robust_test       # WS 客户端协议健壮性     
./signal_test          # 退出信号（只跑一次）     
./result_test          # 统一响应格式 / Result<T> 
./time_test            # 日期时间工具            
./config_test          # 配置解析                 
```

### 10.4 手动演示服务器

这些**启动后阻塞**（Ctrl+C 退出），ctest 会自动跳过：

`demo` / `feature_test` / `audit_test` / `m5_test` / `ws_test` /
`ratelimit_test` / `logging_test` / `bench_test` / `min_srv`

一键全功能演示 + 自检：

```bash
./build/mws_demo.exe --selftest    # Windows（31 项自检，覆盖服务端/客户端/WS/SSE/校验/约束/AOP）
./build/mws_demo --selftest        # Linux / macOS
./build/mws_demo                   # 交互式启动（Ctrl+C 退出）
```

---

---

## 十一、已知限制

| 限制 | 说明 |
|---|---|
| 无 HTTPS / HTTP/2 | 按需求明确不做，请用反代 |
| Cookie 签名 / Session | 已内建 `auth::sign_cookie` / `verify_cookie` + JWT HS256 工具；完整 Session 存储仍需应用层实现 |
| 无数据库层 | 按需求明确不做 |
| 无模板引擎 | 应用层自行选择 |
| Prometheus 指标 | 已内建 `mw::prometheus(srv)`，支持 counter/gauge/histogram 与 P50/P90/P99 分位数 |
| `Res::sse()` 的 session 不能活得比 socket 久 | 客户端断开后会自动置位，务必检查 `closed()` |
| C++26 反射**不是必需的** | 编译器不支持反射（或没加 `-freflection`）时，用 ADL 自由函数 `serialize()` / `from_json()` 即可 —— 功能完全等价，见 [八、C++26 反射 JSON](#八c26-反射-json)。JSON 的其他能力（DOM、解析、压缩）**不受影响** |
| `std::println` 在 MinGW 上要额外链接 `libstdc++exp` | CMake 已自动检测并链接。但如果你的项目**不用** CMake，需要手动加 `-lstdc++exp`。GCC/Linux 不需要。框架**内部**不使用 `std::println`（logger 用零分配的 `std::format` / 手写实现），只有示例程序用 |

---

## 十二、与 cpp-httplib 的对比

见 [COMPARISON_httplib.md](COMPARISON_httplib.md)。

---

## 十三、许可证

本项目采用 **MIT** 许可证，见 [`LICENSE`](LICENSE)。

仓库里的 `vendor/` 包含预编译的第三方静态库
（uWebSockets / uSockets / libuv / zlib / Brotli / Zstandard），
各自许可证与再分发要求见
[`THIRD_PARTY_LICENSES.md`](THIRD_PARTY_LICENSES.md)。

> ⚠️ 其中 **uWebSockets 和 uSockets 是 Apache-2.0**，
> 再分发时必须保留其版权声明与许可声明全文。

---

## 十四、版本

当前版本：**v0.1.0**（预发布）

```cpp
#include "mws.hpp"

MWS_VERSION           // "0.1.0"
MWS_VERSION_MAJOR     // 0
MWS_VERSION_MINOR     // 1
MWS_VERSION_PATCH     // 0
MWS_VERSION_HEX       // 0x00000100  （major<<16 | minor<<8 | patch）
```

版本号遵循 [Semantic Versioning](https://semver.org/lang/zh-CN/)：

| 位 | 变更含义 | 例子 |
|---|---|---|
| MAJOR | 不兼容的 API 变更 | `0.1.0` → `1.0.0` |
| MINOR | 向后兼容的新功能 | `0.1.0` → `0.2.0` |
| PATCH | 向后兼容的 bug 修复 | `0.1.0` → `0.1.1` |

判断「某个 API 是不是我用的版本才有的」：

```cpp
#if MWS_VERSION_HEX >= 0x00010000
    // 1.0.0 才有的 API
#endif
```

> 这些宏是**编译期常量**，跟着头文件走 ——
> 升级库文件即可生效，不需要动业务代码里的版本判断。
