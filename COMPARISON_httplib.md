# mws vs cpp-httplib 功能对比

> 对比基准：`cpp-httplib` v0.x（master 分支，2026 年状态）
> 对比对象：本项目 `mws`（M6 完成版 —— 除 HTTPS 外全部补齐）
> 范围：**服务端 + 客户端**（httplib::Client 对应 mws::Client）
> **更全面的横向对比（含 Crow / Drogon / Rust 系）与缺口清单 → 见 `GAPS.md`**

---

## 一、总结

| 维度 | httplib | mws | 说明 |
|---|---|---|---|
| 性能 | 中 | **高** | httplib 是「一请求一线程」；mws 是事件驱动（libuv/epoll），实测 3 万 req/s（裸）/ 9.5 千 req/s（全量访问日志） |
| 线程模型 | 每连接一线程 | **单线程事件循环 + 线程池** | httplib 高并发时线程数爆炸 |
| AOP / 切面 | 无 | **有** | Around/Before 切面、优先级、请求作用域数据注入、**后置切面（After）** |
| 静态反射 JSON | 无 | **有** | C++26 `std::meta` 自动序列化/反序列化 |
| WebSocket | 有（仅服务端） | **有（服务端 + 客户端）** | mws 额外提供主题 pub/sub、连接状态模板、**完整 WS 客户端** |
| 请求校验 | 需手写 | **声明式 DSL** | `validate(req).query(...).body(...)`，全量错误收集 |
| 路由约束 | 需手写 | **声明式** | `/users/:id<int>`、`:x<uuid>`、`:x<min=0,max=100>` |
| SSE | 仅服务端 | **服务端 + Hub** | 主题广播 + **Last-Event-ID 断线重连补发** |
| HTTP 客户端 | ✅ 成熟 | ✅ 完整 | 自动解压、重定向跟随、multipart、Basic/Bearer、**连接池**、**流式响应** |
| 功能完整度 | **高** | **高** | 除 HTTPS / HTTP/2 外基本对齐 |

**结论**：mws 在**性能、架构和 AOP 能力**上明显更强；功能广度上除 TLS 生态外已基本追平 cpp-httplib。

---

## 二、httplib 有、mws 缺的

| 功能 | httplib 怎么用 | mws 现状 | 说明 |
|---|---|---|---|
| **HTTPS / TLS** | `httplib::SSLServer` | ❌ 无（`LIBUS_NO_SSL`） | **按需求明确不做**。需要的话用 nginx/Caddy 反代终止 TLS |
| **HTTP/2** | 随 SSLServer 支持 | ❌ 无 | 依赖 HTTPS，同上 |
| **Keep-Alive 细粒度配置** | `set_keep_alive_max_count` / `set_keep_alive_timeout` | ⚠️ 部分 | `srv.keep_alive_timeout()`；uWS 内部管理 max_count |
| **Named socket option** | `set_socket_option` | ❌ 无 | 调整 TCP 参数（如 TCP_NODELAY）—— 需要时可加 |
| **预压缩静态文件** | 直接发 `.gz`/`.br` 并带正确 header | ❌ 无 | 可用 `res.file()` + 预压缩文件手动实现 |
| **OpenAPI / Swagger** | 生态有现成方案 | ❌ 无 | 属生态而非框架能力 |
| **Serverless 适配** | 某些 fork 提供 | ❌ 无 | |
| **响应 user data** | `res.set_user_data` / `get_user_data` | ❌ 无 | 少见 |
| **超时控制** | `set_read_timeout` / `set_write_timeout` / `set_idle_interval` 等多项 | ⚠️ 仅 keep-alive | 事件循环模型下 idle 超时由 uWS 管 |

---

## 三、mws 有、httplib 没有的

| 能力 | 说明 |
|---|---|
| **AOP 切面** | Around/Before、优先级排序（`order::HIGHEST` ~ `LOWEST`）、per-route 切面 |
| **后置切面（After）** | `srv.after(...)` —— handler 跑完、响应写出**之前**执行。适合访问日志、耗时统计、响应头改写。404 也触发（配合 `fallback`） |
| **请求作用域数据注入** | `req.set<T>(key, val)` / `req.get<T>(key)`，切面之间传解析结果，零拷贝 |
| **C++26 静态反射 JSON** | `res.json(obj)` / `detail::from_json<T>(body)` 自动序列化 |
| **事件驱动 + 线程池** | 单线程跑事件循环，重活丢线程池异步回调（`res.async()`） |
| **WebSocket 主题 pub/sub** | MQTT 风格的 subscribe / publish，httplib 的 WS 只有广播 |
| **WS 类型化连接状态** | `WsServer<MyState>`，每连接独立状态 |
| **客户端 WebSocket** | `mws::ws::WsClient` —— RFC 6455 握手 + 帧编解码 + 掩码 + 自动 pong，httplib **没有客户端 WS** |
| **路由约束** | `/users/:id<int>`、`:name<slug>`、`:x<uuid>`、`:x<hex>`、`:x<min=0,max=100>` —— 约束不满足自动 400。httplib 只能手写校验 |
| **路由元数据 + OpenAPI** | `RouteBuilder(...).tag().summary()` + `srv.openapi_json()` 生成 OpenAPI 3.1 |
| **声明式请求校验 DSL** | `validate(req).query("page", req_i().min(1)).body("email", req_s().email())` —— 全量错误收集、类型安全取值 |
| **SSE Hub（多订阅者广播）** | `SseHub` —— 主题管理、多订阅者广播、**Last-Event-ID 断线重连补发**（有界环形缓冲）。httplib 只能自己维护订阅表 |
| **客户端连接池 / Keep-Alive 复用** | `ConnectionPool` —— 多线程安全、连接复用统计。httplib 的 Client 是单连接 keep-alive，没有池 |
| **客户端流式响应** | `cli.stream(path, cb)` 逐块交付不缓冲整个 body + `cli.stream_sse()` 自动解析 SSE 事件。httplib 只能整体收完 |
| **路由分组** | `srv.group("/api/v1")`，支持嵌套 |
| **延迟响应机制** | `enable_deferred()` 让 Around 切面在 `next()` 后还能改响应头 |
| **访问日志内建 + 采样** | 高 QPS 下日志本身成为瓶颈，mws 支持 1/N 采样 |
| **多地址绑定** | `srv.run_multi({{"0.0.0.0",8080},{"::",8080}})` 共享路由与线程池 |
| **Accept 拦截器** | `srv.accept_filter()` IP 黑/白名单，支持 X-Forwarded-For |
| **Expect: 100-continue** | 可在收 body 前先校验（配额），或回 417 拒绝 |
| **自定义 HTTP 方法** | `srv.method("PURGE", "/cache", handler)` |
| **自定义线程池注入** | `srv.thread_pool(std::move(pool))` 精确控制 worker 数 |
| **三段式压缩协商** | zstd / br / gzip / deflate 自动内容协商 |
| **单头文件 + 零构建** | 拷几个 `.hpp` 就能用 |

---

## 四、逐项对照表

### 服务端核心

| 能力 | httplib | mws |
|---|---|---|
| GET/POST/PUT/PATCH/DELETE/HEAD/OPTIONS | ✅ | ✅ |
| 自定义 HTTP 方法 | ✅ | ✅ `srv.method("PURGE", ...)` |
| 路由参数（`:id`） | ✅ | ✅ |
| 通配路由（`*`） | ✅ | ✅ |
| 中间件 / 切面 | ❌ | ✅ |
| 静态文件服务 | ✅ 内置 | ✅ `staticfiles::StaticFiles` |
| 目录列表 | ✅ | ✅ `DirectoryListing`（HTML 索引页） |
| 重定向 | ✅ | ✅ `res.redirect()` |
| Cookie 读 / 写 | ✅ | ✅ |
| 表单 urlencoded | ✅ | ✅ |
| 表单 multipart | ✅ | ✅（复用 uWS `MultipartParser`） |
| 文件上传 | ✅ | ⚠️ 能解析，未做流式落盘 |
| Range 请求 | ✅ | ✅ 206 / 416 / `Content-Range` |
| 条件请求（ETag / 304） | ✅ | ✅ `If-None-Match` → 304 |
| Content Provider 抽象 | ✅ | ✅ `res.content_provider()` |
| 文件直传 | ✅ | ✅ `res.file()`（零拷贝 + Range） |
| gzip 压缩 | ✅ | ✅ |
| brotli 压缩 | ✅ | ✅ `mws_compress.hpp`（可选依赖） |
| zstd 压缩 | ✅ | ✅ `mws_compress.hpp`（可选依赖） |
| deflate 压缩 | ✅ | ✅ |
| 压缩内容协商 | ✅ | ✅ **自动**（按 q 值 + 服务器偏好） |
| SSE | ✅ | ✅ `res.sse()` |
| WebSocket | ✅ | ✅ |
| HTTPS | ✅ | ❌ **（明确不做）** |
| HTTP/2 | ✅ | ❌ **（依赖 HTTPS）** |
| 请求体大小限制 | ✅ | ✅ `max_body_size()`（超限 413） |
| 优雅退出 | ✅ | ✅ `mws_signal.hpp` |
| 健康检查 | ❌ 需手写 | ✅ `mw::health_check`（含 draining 开关） |
| 限流 | ❌ 需手写 | ✅ 令牌桶 / 固定窗口 / 滑动窗口 |
| 客户端 IP 限流 | ❌ | ✅ |
| URL 编解码 | ✅ | ✅ `mws::url::encode/decode` |
| 访问日志采样 | ❌ | ✅ `access_log(srv, {}, 10)` |
| Accept 拦截器（IP 黑名单） | ✅ `set_accept_handler` | ✅ `srv.accept_filter()` + XFF 支持 |
| Expect: 100-continue | ✅ | ✅ `srv.expect_handler()` |
| 自定义线程池 | ✅ `new_task_queue` | ✅ `srv.thread_pool()` |
| 多地址绑定 | ✅ `bind_to_port` | ✅ `srv.run_multi()` |
| 错误 / 异常 handler | ✅ | ✅ `srv.on_error()` |

### 客户端

| 能力 | httplib | mws |
|---|---|---|
| GET / POST / PUT / PATCH / DELETE | ✅ | ✅ |
| 自定义 HTTP 方法 | ✅ | ✅ `cli.request("PURGE", ...)` |
| 自动解压（gzip / deflate） | ✅ | ✅ + **br / zstd** |
| 压缩开关（保留原始字节） | ✅ | ✅ `cli.accept_compressed(false)` |
| 重定向跟随 | ✅ | ✅（可配最大跳数） |
| 超时（连接 / 读写） | ✅ | ✅ `timeout()` / `connect_timeout()` |
| Basic / Bearer 认证 | ✅ | ✅ `Client::basic()` / `Client::bearer()` |
| Cookie | ✅ | ✅ `cookie()` |
| 表单提交（urlencoded） | ✅ | ✅ `post_form()` |
| multipart 上传（文件） | ✅ | ✅ `FormData::add_file()` |
| JSON 序列化 / 反序列化 | ✅ 需手写 | ✅ **反射自动** |
| 自定义 Header | ✅ | ✅ `default_header()` / 每次请求传 map |
| User-Agent | ✅ | ✅ `user_agent()` |
| 响应体大小上限 | ✅ | ✅ `max_body_size()` |
| 连接失败 / 超时错误处理 | ✅ | ✅ `std::optional` 返回 |
| **连接池 / Keep-Alive 复用** | ❌ 只有单连接 keep-alive | ✅ `ConnectionPool`（多线程安全）+ 复用统计 |
| **流式响应（不缓冲整个 body）** | ❌ 只能整体收完 | ✅ `cli.stream(path, cb)` 逐块交付 |
| **SSE 客户端解析** | ❌ | ✅ `cli.stream_sse()` 自动解析 (event, data) |
| **WebSocket 客户端** | ❌ | ✅ `mws::ws::WsClient`（RFC 6455 完整实现） |
| HTTPS | ✅ | ❌ **（明确不做）** |

---

## 五、测试覆盖

| 测试套件 | 用例数 | 覆盖内容 |
|---|---|---|
| `client_test` | 28 | 客户端全功能（认证、重定向、压缩、multipart、错误处理） |
| `stream_test` | 41 | SSE / Content Provider / Range 206·416 / 文件流式 / 目录列表 / HEAD |
| `stream_client_test` | 37 | **客户端流式响应**（chunked / Content-Length / 中止 / SSE 解析 / 池共存） |
| `sse_hub_test` | 28 | **SSE Hub**（多订阅者广播 / 定向发送 / topic 隔离 / Last-Event-ID 补发 / 环形缓冲） |
| `validate_test` | 50 | **校验 DSL**（query·param·header·body / 范围 / 正则 / 邮箱 / UUID / 枚举 / 多错误收集） |
| `pool_test` | 27 | **连接池**（Keep-Alive 复用 / 多线程 / 统计 / 非池模式兼容） |
| `ws_client_test` | 33 | **客户端 WebSocket**（握手 / 掩码 / 分片 / ping-pong / close 握手） |
| `aspect_test` | 38 | **后置切面**（优先级 / 路径前缀 / 404 触发 / 响应改写） |
| `router_test` | 45 | **路由约束 + 元数据**（int·uint·float·bool·uuid·hex·slug·alnum·len·min-max / OpenAPI） |
| `compress_test` | 56 | zstd·br·gzip·deflate 协商 + 往返 + HTTP 级压缩响应 |
| `feature2_test` | 14 | Accept 拦截器 / 自定义方法 / Expect 100-continue / 线程池 / 多绑定 |
| `snapshot_test` | 32 | 请求元数据快照（POST/PUT 的 method·path 不再为空） |
| **合计** | **402** | 12 个测试二进制，全部通过 |

另有 `mws_demo --selftest`（28 项，覆盖服务端+客户端+WS+SSE+校验+约束+AOP），
以及 `audit_test` / `feature_test` / `m5_test` / `ws_test` / `logging_test` /
`ratelimit_test` / `shutdown_test` / `bench_test` 作为手工验证工具。

---

## 六、一句话总结

> **httplib 是「功能全、架构老」；mws 是「架构新、功能已追平」。**
>
> 如果你需要 TLS / HTTP/2，或者想要一个「拿来就能用、什么都不用配」的库 —— 选 httplib。
>
> 如果你要 **高并发 + AOP + 反射 JSON + 客户端 + 三段式压缩**，mws 更合适。
>
> mws 现在唯一的硬缺口是 **HTTPS**（以及依赖它的 HTTP/2）。
