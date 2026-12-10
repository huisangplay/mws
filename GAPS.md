# mws 功能缺口分析（对比同类库）

> 对比基准：`cpp-httplib`（单文件 C++）、`Crow`（C++ 异步）、`Drogon`（C++ 全栈）、
> `asio-beast`（C++ 底层库）、`uWebSockets`（C++ 底层库）、`axum`/`actix-web`（Rust，API 设计参考）
> 对比对象：本项目 `mws`
> 时间：M7 完成后（协议层缺口全部补齐，**468 断言全过**）

---

## 一、总览：按「值不值得做」排序

| 优先级 | 缺口 | 状态 | 影响面 | 难度 |
|---|---|---|---|---|
| ~~**P0**~~ | 服务端 multipart/form-data 解析 | ✅ **已完成** | 文件上传、表单 | 中 |
| ~~**P0**~~ | 客户端重试 / 退避 | ✅ **已完成** | 幂等接口、上下游抖动 | 低 |
| ~~**P0**~~ | 客户端代理（HTTP CONNECT） | ✅ **已完成** | 内网穿透、跨网段访问 | 中 |
| ~~**P1**~~ | 客户端 Unix domain socket | ✅ **已完成** | 连接本机守护进程（PG、DNS） | 低 |
| ~~**P1**~~ | 服务端请求体流式落盘 | ✅ **已完成** | 大文件上传不占内存 | 中 |
| ~~**P1**~~ | WS 客户端 permessage-deflate 压缩 | ✅ **已完成** | 大 payload 传输 | 中 |
| ~~**P1**~~ | WS 子协议协商（`Sec-WebSocket-Protocol`） | ✅ **已完成** | graphql-ws / json-rpc 生态 | 低 |
| **P2** | 内建指标（Prometheus `/metrics`） | ⏳ 待做 | 生产可观测性 | 中 |
| ~~**P2**~~ | 客户端 TCP_NODELAY / socket 选项 | ✅ **已完成** | 延迟敏感 | 低 |
| ~~**P2**~~ | 客户端 `Retry-After` 感知 + 429/503 语义 | ✅ **已完成** | 限流友好 | 低 |
| ~~**P2**~~ | 客户端 cookie jar（自动存/发 cookie） | ✅ **已完成** | 登录后抓取 | 低 |
| **P3** | 服务端响应缓存（Cache-Control 协商） | ❌ 不建议做 | 静态资源加速 | 中 |
| **P3** | WebDAV / PROPFIND | ❌ 不建议做 | 文件同步 | 中 |
| **P3** | 客户端 HTTP/2（需 TLS） | ❌ 不做 | — | 高，且被 HTTPS 排除 |

---

## 二、已完成的能力（M7 新增）

### 2.A 服务端 multipart/form-data 解析 ✅

**位置**：`mws_multipart.hpp`（新增文件）

**设计**：
- 自研增量式 boundary 状态机（`kSeekBoundary` / `kBoundaryEnd` / `kDone`），
  **不依赖 uWS 的 `uWS::MultipartParser`** —— 因为需要「边收边落盘」的语义。
- 大文件只占常数内存（分块解析 + 直接写盘）。

**用法**：
```cpp
// 流式路由（body 不整体进内存）
srv.stream_post("/upload", [](const Req& req, Res& res) {
    req.multipart([](MultipartPart& part) {
        if (!part.filename().empty()) {
            part.stream_to_file("uploads/" + std::string(part.filename()));
        } else {
            std::string v = part.content();
        }
        return true;   // 返回 false 中止
    });
    // 响应要等流结束
    req.on_stream_end([](const Req&, Res& r) { r.text("done"); });
});
```

**关键 API**：
| API | 说明 |
|---|---|
| `srv.stream_post / stream_put / stream_patch / stream_delete` | 注册流式路由 |
| `req.body_stream()` | 原始 body 分块流（`on_data` 回调） |
| `req.multipart(cb)` | multipart 解析回调 |
| `req.multipart_parts()` | 全部 part（已缓冲的） |
| `req.multipart_field(name)` | 取某个字段 |
| `req.multipart_file(name)` | 取某个文件 part |
| `req.on_stream_end(cb)` | 流结束回调（在这里发响应） |
| `part.stream_to_file(path)` | **边收边写盘**（常量内存） |
| `part.write_to(fd)` | 写到文件描述符 |
| `part.content()` | 已缓冲的内容（小文件用） |

**注意**：流式路由的 handler 在 body 收集**之前**就跑，所以响应必须延迟到
`on_stream_end()`（否则 uWS 会提前关闭接收 socket）。

---

### 2.B 客户端重试 + 指数退避 + Retry-After ✅

**位置**：`mws_client.hpp`

**设计**：
- `cli.retry(max_attempts, base_delay, max_delay)`
- 指数退避 + **±25% jitter**（xorshift）—— 防止服务恢复时的「惊群」
- **幂等性自动判断**：只重试 `GET` / `HEAD` / `OPTIONS` / `PUT` / `DELETE`，
  以及传输层错误（连接失败、超时）；`POST` / `PATCH` 默认不重试
- 触发重试的状态码：`429` / `502` / `503` / `504`
- **尊重 `Retry-After`**：支持「秒数」和「HTTP-date」两种格式，
  取 `max(退避计算值, Retry-After)`

**用法**：
```cpp
Client cli("http://api.internal");
cli.retry(3, std::chrono::milliseconds(100));   // 3 次，100ms 起指数退避

// 或者按方法/状态码精细控制
cli.retry_policy([](const std::string& method, int status) {
    return (method == "GET" || status == 503) ? 2 : 0;
});
```

---

### 2.C 客户端 HTTP 代理（CONNECT 隧道）✅

**位置**：`mws_client.hpp`

**用法**：
```cpp
cli.proxy("http://127.0.0.1:8080");
```

**实现**：
1. 连到代理（host/port）
2. 发 `CONNECT target:port HTTP/1.1\r\n\r\n`
3. 检查 `200 Connection established`
4. 该 socket 转入隧道模式，后续跑标准 HTTP/1.1（`Host:` 头仍是**目标主机**）

---

### 2.D 客户端 Unix domain socket ✅

**位置**：`mws_client.hpp`

**用法**：
```cpp
cli.unix_socket("/var/run/postgresql/.s.PGSQL.5432");
```

用 uSockets 的 `us_socket_context_connect_unix` 实现。

---

### 2.E 客户端 Cookie Jar ✅

**位置**：`mws_client.hpp`

**设计**：内存 `CookieEntry` 表（name → value + path + domain），
自动解析响应里的 `Set-Cookie` 并在后续请求注入匹配的 `Cookie:` 头。

**用法**：
```cpp
cli.cookie_jar(true);        // 开启自动存取
// 之后请求会自动带上匹配的 cookie，响应里的 Set-Cookie 会被存下来
cli.clear_cookies();        // 清空
```

---

### 2.F WS 子协议协商 ✅

**位置**：`mws_ws.hpp`（服务端）、`mws_ws_client.hpp`（客户端）

**服务端用法**：
```cpp
// 方式 1：固定偏好顺序（服务端优先）
ws.route("/graphql", {
    .subprotocols = {"graphql-transport-ws", "graphql-ws"},
    .on_message = [](auto& c, std::string_view msg, bool) { /* ... */ },
});

// 方式 2：自定义选择逻辑（动态协商）
ws.route("/custom", {
    .on_negotiate = [](std::string_view offered, std::string& selected) {
        if (std::string(offered).find("json-rpc") != std::string::npos) {
            selected = "json-rpc";
            return true;
        }
        return false;   // 拒绝握手
    },
});
```

**协商规则**（严格按 RFC 6455 §4.1）：
- 服务端必须**从客户端候选列表里选一个**回写
- 配了 `subprotocols` 但一个都不匹配 → **拒绝握手**（HTTP 400）
- 自定义逻辑选了客户端没提过的协议 → **拒绝握手**
- 都没配 → 不做协商（响应里不带该头）

**服务端读取**：`c.subprotocol()`（协商结果）、`c.offered_protocols()`（客户端原始候选）

**客户端用法**：
```cpp
WsClient cli("ws://host/ws");
cli.subprotocols({"graphql-transport-ws", "graphql-ws"});
cli.connect();
cli.subprotocol();     // 协商结果
```

**客户端校验**：服务端返回的协议必须在自己的候选列表里，否则握手失败
（防止中间人塞一个奇怪协议进来）。

---

### 2.G WS 客户端 permessage-deflate 压缩 ✅

**位置**：`mws_ws_client.hpp`

**用法**：
```cpp
WsClient cli("ws://host/ws");
cli.deflate(true);        // 握手时请求 permessage-deflate
cli.connect();
cli.deflate_active();     // 服务端是否同意
```

**实现要点**（踩过的坑都写在注释里了）：
- raw deflate（`windowBits = -15`），不是 zlib/gzip 容器
- 每条**消息**压缩（不是每帧），用 `Z_SYNC_FLUSH`
- **发送端要截掉尾部的 `00 00 FF FF`**，**接收端要补回去**
  —— 这是 RFC 7692 §7.2.1/§7.2.2 的要求，zlib 需要它才知道「消息结束」
- **context takeover**：压缩流跨消息连续。所以要正确处理
  `server_no_context_takeover` / `client_no_context_takeover` 两个协商参数：
  - `server_no_context_takeover` → 接收方向的 inflate 流每条消息重置
  - `client_no_context_takeover` → 发送方向的 deflate 流每条消息重置
- 空消息不压缩（zlib 对 `avail_in == 0` 会返回 `Z_BUF_ERROR` 并弄坏状态）

**服务端要求**：`ws.compression(...)` 必须在 `ws.route(...)` **之前**调用
（`route()` 会把当前配置固化进行为对象）。

**不压缩发送**：`send_text_uncompressed()` / `send_binary_uncompressed()`

---

## 三、仍然待做的

### 3.1 P2 — 内建指标（Prometheus） ⏳

**现状**：有访问日志（带采样），但**没有指标端点**。

**同类库**：
| 库 | 内建指标 |
|---|---|
| httplib | ❌ |
| Crow | ❌ |
| Drogon | ✅ Prometheus 插件 |
| Go `gin` + `promhttp` | ✅ 生态 |
| Rust `axum` + `tower-http` | ✅ 生态 |
| **mws** | ❌ **无** |

**为什么要做**：生产环境必须有指标才能做告警和扩缩容。
自己写 `/metrics` 端点不难，但**埋点**（请求数、延迟分布、状态码分布、
in-flight 数）需要框架配合 —— 尤其延迟直方图要在 After 切面里埋。

**建议设计**：
```cpp
mws::mw::prometheus(srv);   // 自动注册 /metrics 端点 + 埋点
```
自动收集：请求总数、按状态码分布、延迟 P50/P95/P99、in-flight、字节数。

**工作量**：中。
**建议**：做。但这是「运维层」，优先级低于协议层能力。

---

### 3.2 P2 — 客户端 socket 选项（TCP_NODELAY 等） ⏳

**现状**：uSockets 默认开 TCP_NODELAY（uWS 惯例），但**没有暴露接口**，
也无法关掉。

**同类库**：
| 库 | socket 选项 |
|---|---|
| httplib | ✅ `set_socket_option` |
| Drogon | ✅ |
| **mws** | ❌ |

**为什么要做**：偶尔需要调 `SO_KEEPALIVE`、`TCP_USER_TIMEOUT`、
`SO_SNDBUF`（大 body 上传调大发送缓冲）。

**建议设计**：
```cpp
cli.socket_option([](int fd) {
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, ...);
});
```
uSockets 提供了 `us_socket_t::get_fd()`。

**工作量**：小。
**建议**：做，低优先级。

---

### 3.3 P3 — 服务端响应缓存 ❌ 不建议做

**现状**：只有 `ETag` / `304` 的条件请求支持，**没有缓存协商**。

**注意**：C++ 服务端框架很少做**响应缓存**（那是 nginx/CDN 的活）。
这一项**优先级最低**，建议**不做** —— 加了反而会和 CDN 的缓存语义打架。

---

### 3.4 P3 — WebDAV / PROPFIND ❌ 不建议做

**现状**：有 `srv.custom_method(...)`，能注册任意方法，但没有 WebDAV 的
PROPFIND / PROPPATCH / MKCOL 等语义实现。

**同类库**：几乎所有 C++ Web 库都没有 WebDAV（生态里是独立项目）。

**建议**：**不做**。属于应用层，且需求极小。

---

### 3.5 P3 — 客户端 HTTP/2 ❌ 不做

**现状**：无（且 HTTPS 明确不做）。

**同类库**：httplib（✅ 随 SSLServer）、Drogon（✅ h2c + h2）、axum（✅）。

**建议**：**不做**。依赖 HTTPS，已被需求排除。

---

## 四、已覆盖的能力（不需要补）

对照下来，这些 mws **已经有了**，不用担心被比下去：

| 能力 | 位置 |
|---|---|
| 路由约束（int/uuid/hex/slug/min-max） | `mws.hpp` `RouteMatcher` |
| 声明式校验 DSL（全量错误收集） | `mws_validate.hpp` |
| AOP：Around/Before + **After** 后置切面 | `mws.hpp` `srv.use` / `srv.after` |
| OpenAPI JSON 生成 | `mws.hpp` `srv.openapi_json()` |
| SSE Hub + Last-Event-ID 断线重连 | `mws_sse.hpp` |
| 客户端连接池 / Keep-Alive 复用 | `mws_client.hpp` `ConnectionPool` |
| 客户端流式响应 + SSE 解析 | `mws_client.hpp` `stream` / `stream_sse` |
| 客户端 WebSocket（完整 RFC 6455） | `mws_ws_client.hpp` |
| WS 主题 pub/sub + 类型化连接状态 | `mws_ws.hpp` |
| **WS 子协议协商（服务端 + 客户端）** | `mws_ws.hpp` / `mws_ws_client.hpp` |
| **WS permessage-deflate（服务端 + 客户端）** | `mws_ws.hpp` / `mws_ws_client.hpp` |
| **服务端 multipart 解析（流式落盘）** | `mws_multipart.hpp` |
| **服务端流式请求体** | `mws.hpp` `req.body_stream()` |
| **客户端重试 + 指数退避 + Retry-After** | `mws_client.hpp` |
| **客户端 HTTP 代理（CONNECT 隧道）** | `mws_client.hpp` |
| **客户端 Unix domain socket** | `mws_client.hpp` |
| **客户端 Cookie jar** | `mws_client.hpp` |
| 三段式压缩协商（zstd/br/gzip） | `mws_compress.hpp` |
| 限流（令牌桶/固定窗口/滑动窗口） | `mws_middleware.hpp` |
| 健康检查 + draining 开关 | `mws_middleware.hpp` |
| 优雅退出（SIGINT/SIGTERM） | `mws_signal.hpp` |
| C++26 反射 JSON | `mws.hpp` |
| Range / ETag / 304 / 416 | `mws.hpp` `res.file` / `res.content_provider` |
| Expect: 100-continue | `mws.hpp` `srv.expect_handler` |
| 访问日志 + 采样 | `mws_middleware.hpp` |
| Accept 拦截器（IP 白/黑名单 + XFF） | `mws_middleware.hpp` |
| 多地址绑定 / 自定义线程池 / 自定义方法 | `mws.hpp` |
| 静态文件 + 目录列表 | `mws_stream.hpp` |

**结论**：mws 在「API 表达能力」和**协议覆盖完整度**上都已经**明显超过 httplib**，
和 Rust 系（axum / actix）比也不落下风。剩下的缺口集中在**运维层**（指标）。

---

## 四·五、SDK 易用性 / Bug 修复专项 ✅

这一轮专门审了所有头文件（`mws.hpp` / `mws_client.hpp` / `mws_multipart.hpp` /
`mws_ws.hpp` / `mws_ws_client.hpp` / `mws_validate.hpp` / ...），
修了 12 个真实 bug，并统一 / 补齐了易用性 API。

### 修掉的 Bug

| # | 问题 | 影响 | 位置 |
|---|---|---|---|
| 1 | `status_line()` 对未知状态码返回 `"200 OK"` | **状态码被吞掉** —— `res.status(307)` 真的发出 200，客户端根本不重定向；418/451/502 全都变 200 | `mws.hpp` `detail::status_line` |
| 2 | Cookie 属性解析用 `a == "path="` 比较 | 永远匹配不上 → **所有 cookie 的 Path 都退化成 `/`** → `/foo` 设的 cookie 会发到 `/foobar` | `mws_client.hpp` `store_cookies` |
| 3 | Cookie 路径匹配用简单字符串前缀 | `/foo` 的 cookie 发到 `/foobar` —— **信息泄漏** | `mws_client.hpp` `build_cookie_header` |
| 4 | `Content-Disposition` 里 `find("name=")` | 命中 `filename=` 里的 `name=` → **字段名被搞错**（还可能路径穿越） | `mws_multipart.hpp` `extract_param` |
| 5 | 跨域重定向不剥 `Authorization` | **token 泄漏**给第三方 | `mws_client.hpp` `request_with_redirects` |
| 6 | 跨域重定向**根本没换连接目标** | 重定向到别的 host，请求仍然打到**原主机** | `mws_client.hpp` `do_request` |
| 7 | `Res::cookie()` 用 `header()`（覆盖语义） | 设多个 cookie 时**前一个被冲掉** | `mws.hpp` `Res::cookie` |
| 8 | 客户端响应头 `header(key)` 不归一化大小写 | `resp.header("Content-Type")` 返回**空** | `mws_client.hpp` `ClientResponse` |
| 9 | 客户端请求头 key 不归一化 | 传 `"Content-Type"` 时框架查 `"content-type"` 查不到 → **两个头同时发** | `mws_client.hpp` `do_request` |
| 10 | `Req::has_cookie()` 用 `find(name)` 模糊匹配 | `has_cookie("sess")` 匹配到 `session=abc` | `mws.hpp` `Req::has_cookie` |
| 11 | `ConnectionPool` 的 `thread_local` 缓存按 **URL** 分组 | 同 URL 的第二个池复用旧 client，但没登记 → `stats()` 永远返回 0，且 **Client 泄漏**到线程结束 | `mws_client.hpp` `ConnectionPool` |
| 12 | `Validator::get_double` 用 `std::from_chars` 解析浮点 | libstdc++ **不支持**浮点 from_chars → 永远返回 `nullopt` | `mws_validate.hpp` |

### 易用性改进

| 改进 | 说明 |
|---|---|
| `Res` 链式 API 统一 | `text()` / `html()` / `json()` / `json_raw()` / `bytes()` / `send()` / `error()` 全部返回 `Res&`，可以直接 `.status().header().json()` |
| `Res::add_header()` | 新增「同名追加」语义 —— `Set-Cookie` / `Link` / `Warning` 这类**必须重复**的头用它（`header()` 仍是覆盖语义） |
| 响应头大小写不敏感 | 服务端 `req.header()` / `res.header()`、客户端 `resp.header()` 全部大小写无关 |
| `ClientResponse` 快捷方法 | `content_type()` / `content_length()` / `etag()` / `location()` / `is_redirect()` / `is_json()` / `text()` / `json<T>()`（失败返回 `nullopt`） |
| `Client::H(...)` 速写 | `cli.get("/x", Client::H("Authorization", "Bearer " + tok))`，key 自动转小写 |
| `Client::headers()` / `remove_header()` | 批量设置 / 移除默认请求头 |
| `ConnectionPool` 转发更多配置 | `follow_redirects()` / `retry()` / `proxy()` / `unix_socket()` / `cookie_jar()` / `max_body_size()` |
| `MultipartPart::safe_filename()` | **防路径穿越** —— 去掉所有路径分隔符、`..`、控制字符、Windows 保留字符 |
| `detail::to_lower()` 统一 | 头名归一化只有一个实现（`Req` / `Res` / 客户端共用） |
| 完整状态码表 | `status_line()` 覆盖 60+ 个标准状态码（原来只有 20 个） |
| `Res::content_type()` | 服务端也能直接读 Content-Type（原来只有客户端有这个快捷方式） |

回归测试：`tests/sdk_fixes_test.cpp`（**66 个断言**）。

---

## 四·六、老代码清理 + 生命周期安全专项 ✅

这一轮做了两件事：**删掉冗余的老 API**，以及**修掉几个「对象生命周期」级别的 bug**
（这类 bug 最隐蔽 —— 代码能跑、能测过，但在多线程 / 高并发下会随机崩）。

### 删掉的老代码

| 删除项 | 说明 |
|---|---|
| `Res::text_()` / `json_()` / `html_()` / `bytes_()` / `send_()` / `error_()` / `json_raw_()` | 早期为了「链式写法」加的**下划线别名**。现在 `text()` / `json()` ... 本身就返回 `Res&`，别名彻底冗余 —— 删掉后 API 只剩一套 |
| `ConnectionPool` 里 `unique_ptr` + 裸指针 `Client*` 的缓存 | 换成 `shared_ptr`（见下面 bug 3） |
| `SseHub` 的 `unique_ptr<SseTopic>` + 裸指针快照 | 换成 `shared_ptr`（见下面 bug 2） |
| `WsServer` 的 `pending_path_` / `pending_query_` / `pending_protocol_` / `pending_offered_` | 四个「服务器级」临时变量（见下面 bug 4） |
| 构建目录里 35 个历史调试产物 | `bisect_*.exe` / `client_iso*.exe` / `probe.exe` / `tmp_*.exe` 等（源码早没了，二进制还在） |

### 修掉的 Bug（生命周期类）

| # | 问题 | 影响 | 位置 |
|---|---|---|---|
| 13 | `Res` 的**移动构造**拷贝了 `mime_`（一个 `string_view`）却**没移动** `owned_mime_` | 移动后的 `Res` 的 `Content-Type` 指向**已销毁的缓冲区** —— 内容变乱码 / 崩溃 | `mws.hpp` `Res::Res(Res&&)` |
| 14 | `Res` 的移动构造 / 移动赋值**不搬运** `deferred_` / `deferred_body_` / `deferred_sent_` | 移动后「延迟响应」状态丢失 → 响应**发不出去**（连接挂死） | `mws.hpp` `Res` 移动语义 |
| 15 | `SseHub::snapshot_topics()` 返回**裸指针** | 广播释放锁后才逐个发送；这期间另一个线程 `remove_topic()` → topic 被析构 → **use-after-free** | `mws_sse.hpp` `SseHub` |
| 16 | `ConnectionPool` 只存 `Client*` 裸指针 | worker 线程退出 → `thread_local` 缓存销毁 → `Client` 被释放 → 池里的裸指针悬垂 → `stats()` 读到**已释放内存**（实测拿到 `-1777923212`） | `mws_client.hpp` `ConnectionPool` |
| 17 | `WsServer` 把 path/query/subprotocol 存在**服务器级**变量里 | uWS 的 `upgrade` 和 `open` 是两个独立回调，中间可能插入**别的连接的 upgrade** → **A 连接的消息带上 B 连接的路径** | `mws_ws.hpp` `WsServer` |

### 修法要点

- **SSE 主题**：`topics_` 从 `unique_ptr` 改成 `shared_ptr`，快照也存 `shared_ptr`
  → 快照期间主题至少活到用完为止。另加 `find_topic_shared()` 给需要长期持有的场景。
- **连接池**：`thread_local` 缓存和池的 `clients_` 都存 `shared_ptr<Client>`
  → 线程退出只是把它移出线程缓存，池的 `stats()` 依然有效。
- **WebSocket**：把「连接元信息」和「用户的 UserData」打包成 `WsUserData<UserData>`，
  交给 uWS 的 `UserData` 机制 —— **数据跟着 socket 走**，天然不会串号。
  用户侧 API 不变（`c.user_data()` 仍然返回用户的类型）。

### 易用性补充

| 改进 | 说明 |
|---|---|
| `Res::content_type()` | 服务端也能直接读 Content-Type |
| `SseHub::find_topic_shared()` | 安全版的主题查找（`shared_ptr`，不会悬垂） |
| `run_tests.ps1` | 一键跑全部测试（带超时、自动识别「服务器型」测试、汇总断言数） |

回归测试新增：`sdk_fixes_test`（+4 断言）、`sse_hub_test`（+6）、
`ws_proto_test`（+6）—— 合计 **528 个断言全部通过**（17 个测试二进制）。

---

## 四·七、头文件命名整理 ✅

`mws_extra.hpp` / `mws_extra2.hpp` 这套命名有三个问题：

1. **`extra2` 完全不描述内容** —— 看名字根本不知道里面是什么
2. **内容不对应** —— `mws_extra.hpp` 的头注释写「静态文件服务」，
   但静态文件实际在 `mws_stream.hpp` 里（注释是错的）
3. **职责重叠** —— `mws_extra2.hpp` 里的 gzip 实现是 `mws_compress.hpp` 的
   **功能更少的旧版**（只有 gzip，没有 br/zstd，没有完整的 q 值协商）

### 改法

| 之前 | 之后 | 说明 |
|---|---|---|
| `mws_extra.hpp` | `mws_middleware.hpp` | 与 `mws_extra2.hpp` 合并 |
| `mws_extra2.hpp` | ↑ 合并进 `mws_middleware.hpp` | 只保留 CORS / 访问日志 / 表单解析 / 限流 / 健康检查 |
| `mws_extra2.hpp` 里的 gzip | `mws_compress.hpp` | 删除旧实现，改用 `mws::compress::compress_all()` |
| `mws_extra.hpp` 里的 `mime_of()` | `mws.hpp` 的 `detail::mime_of()` | 删除死代码（重复实现且无人调用） |

`mws_middleware.hpp` 现在装着 5 类互不相关的中间件，但至少**名字说清楚了**，
而且每个小节都有编号和独立注释 —— 想拆成更细的文件随时可以。

> 不留兼容 shim —— 项目还在开发期，直接改名，代码库保持干净。

### 顺带修掉的两个 bug

- `AccessLogWriter` 的 `last_flush` 原本是 `time_point`，却被当成 `bool` 用
  （`if (tb.last_flush && ...)`）—— **编译不过**，说明这段代码从没被真正启用过
- `flush_all_registered()` 遍历的 `registered_` 列表**从来没被填充过**
  —— 进程退出时其他线程的日志会丢。现在改成 writer 自己持有
  `thread_id -> shared_ptr<ThreadBuf>` 映射，flush 能覆盖到所有线程

---

## 五、横向对比速查（服务端）

| 能力 | httplib | Crow | Drogon | **mws** |
|---|---|---|---|---|
| 路由约束 / 类型化参数 | ❌ | ❌ | ✅ | ✅ |
| 声明式校验 | ❌ | ❌ | ⚠️ 靠第三方 | ✅ 内建 DSL |
| AOP（Around/Before/After） | ❌ | ⚠️ 单一中间件 | ⚠️ 过滤器 | ✅ 三种都有 + 优先级 |
| OpenAPI 生成 | ❌ | ❌ | ⚠️ | ✅ |
| SSE | ✅ | ✅ | ✅ | ✅ + Hub + 断线重连 |
| WebSocket 服务端 | ✅ | ✅ | ✅ | ✅ + 主题 pub/sub |
| WebSocket 客户端 | ❌ | ❌ | ❌ | ✅ |
| WS 子协议协商 | ✅ | ✅ | ✅ | ✅ 服务端 + 客户端 |
| WS permessage-deflate | ⚠️ | ✅ | ✅ | ✅ 服务端 + 客户端 |
| multipart 解析 | ✅ | ✅ 流式 | ✅ | ✅ 流式 + 落盘 |
| 流式 body | ⚠️ | ✅ | ✅ | ✅ |
| 压缩（zstd/br/gzip） | ⚠️ gzip/deflate | ✅ | ✅ | ✅ |
| 静态文件 + Range | ✅ | ✅ | ✅ | ✅ |
| 限流 | ❌ | ⚠️ | ⚠️ | ✅ 内建多种算法 |
| 指标（Prometheus） | ❌ | ❌ | ✅ 插件 | ❌ **← 唯一缺口** |
| HTTPS | ✅ | ✅ | ✅ | ❌ 明确不做 |
| HTTP/2 | ✅ | ❌ | ✅ | ❌ 依赖 HTTPS |
| 线程模型 | 线程/连接 | 单线程事件 | 多线程 | 单线程事件 + 线程池 |

## 六、横向对比速查（客户端）

| 能力 | httplib | Rust `reqwest` | Go `net/http` | **mws** |
|---|---|---|---|---|
| 同步阻塞 API | ✅ | ❌（async） | ✅ | ✅ |
| 连接池 / Keep-Alive | ✅ | ✅ | ✅ | ✅ |
| 超时（连接 / 读 / 写） | ✅ | ✅ | ✅ | ✅ |
| 重定向跟随 | ✅ | ✅ | ✅ | ✅ |
| 重试 + 指数退避 + jitter | ❌ | ✅ | ⚠️ 手动 | ✅ |
| `Retry-After` 感知 | ❌ | ❌ | ✅ | ✅ |
| HTTP 代理（CONNECT） | ✅ | ✅ | ✅ | ✅ |
| Unix domain socket | ⚠️ 注入工厂 | ❌ | ❌ | ✅ |
| Cookie jar（自动存/发） | ❌ | ✅ | ✅ | ✅ |
| 流式响应体 | ✅ | ✅ | ✅ | ✅ + SSE 解析 |
| WebSocket 客户端 | ❌ | ❌ | ⚠️ 需第三方 | ✅ |
| WS 子协议协商 | ❌ | ⚠️ 需第三方 | ⚠️ 需第三方 | ✅ |
| WS permessage-deflate | ❌ | ⚠️ 需第三方 | ⚠️ 需第三方 | ✅ |
| multipart 发送 | ✅ | ✅ | ✅ | ✅ |
| gzip / br / zstd 解码 | ⚠️ gzip | ✅ | ⚠️ gzip | ✅ 三种 |

---

## 四·八、头文件分层与目录整理 ✅

上一轮把 `mws_extra.hpp` / `mws_extra2.hpp` 合并成了语义化的名字，
但还有三个结构性问题没解决：

1. **`mws_client.hpp` 被迫依赖 uWS** —— 它其实一行 uWS 代码都没用
   （`uWS::` 引用 0 处），却因为 `#include "mws.hpp"` 而把整个服务端
   和 uWebSockets 拖进来。写爬虫 / 调 API 的用户被迫吃下服务端依赖。
2. **`mws.hpp` 太大（5315 行）** —— JSON 解析 / 序列化占了 720 行，
   但它其实是纯数据处理，和服务端一点关系都没有。
3. **`mws_middleware.hpp` 硬绑 `logger.hpp`** —— 框架替用户选了日志方案，
   靠 `MWS_WITH_LOGGING` 宏切换（还有 ODR 风险）。

### 改法

| 之前 | 之后 |
|---|---|
| 头文件散落在项目根目录 | 全部移到 `include/mws/`（`#include "mws/mws.hpp"`） |
| `logger.hpp` 在根目录 | 移到 `third_party/logger.hpp` |
| `mws.hpp` 内含 JSON（720 行） | 拆出 `mws_json.hpp` |
| `mws.hpp` 内含 URL 编解码 | 拆出 `mws_url.hpp` |
| `mws_client.hpp` → `mws.hpp` | → `mws_json.hpp` + `mws_str.hpp` + `mws_url.hpp`（**不再依赖 uWS**） |
| `mws_middleware.hpp` include `logger.hpp`（宏开关） | 只定义 `AccessLogRecord` 抽象；适配器移到可选的 `mws_logging.hpp` |

新的依赖分层：

```
mws_str.hpp ──┐
mws_url.hpp  ──┼──> mws_json.hpp ──┐
               │                    │
               └────────────────────┼──> mws_client.hpp  ← 不依赖 uWS！
                                    │    mws_ws_client.hpp
                    mws_router.hpp ─┤
                    mws_multipart.hpp
                                    │
                                    └──> mws.hpp ──> 服务端全部功能
```

### 效果

| 指标 | 之前 | 之后 |
|---|---|---|
| 纯客户端编译时间 | 3082 ms | **1812 ms**（-41%） |
| 纯客户端是否需要 uWebSockets | 需要 | **不需要** |
| `mws.hpp` 行数 | 5315 | 4448 |
| 公开头文件位置 | 根目录 14 个 | `include/mws/` 16 个 |
| 框架是否绑定日志库 | 是（宏开关） | **否**（回调抽象） |

### 验证

- 16 个公开头文件**单独 include** 全部编译通过
- 24 个测试二进制全部通过（0 失败）
- demo 自检 28/28 通过
- `-H` 确认 `mws_client.hpp` 的 include 树里**没有** `uWebSockets/*.h`

---

## 四·九、include 路径简化 + 目录归位 ✅

上一轮把头文件移进了 `include/mws/`，但 include 路径给的是 `include/`，
于是用户要写 `#include "mws/mws.hpp"` —— 那个 `mws/` 目录层有点多余。

### 改动

| 之前 | 之后 |
|---|---|
| include 路径 = `include/` | include 路径 = `include/mws/` |
| 用户写 `#include "mws/mws.hpp"` | 用户写 **`#include "mws.hpp"`** |
| 内部引用 `"mws/mws_str.hpp"` | 内部引用 `"mws_str.hpp"`（同目录相对） |
| `src/` 混放 27 个文件（测试 + 演示） | 拆成 `tests/`（24 个）+ `examples/`（3 个） |
| `bench.js` / `ws_client.js` 散在根目录 | 移到 `tools/` |
| `patch1.py` 散在根目录 | **删除**（一次性脚本，对应的 bug 早已修复） |
| CMake 里 24 段重复的 `add_executable` | `mws_add_exe()` 辅助函数 |
| `run_tests.ps1` 的 skip 列表含 4 个不存在的目标 | 修正为实际的 2 个 |

### 又拆出 `mws_http.hpp`

审计 `mws.hpp` 时发现 `ByteRange` / `parse_range` / `make_content_range` /
`normalize_etag` / `if_none_match` / `if_range_ok` / `file_etag` 这一组是
**纯 HTTP 协议规则**（RFC 9110 / RFC 7233），一个 uWS 类型都没用到。

拆出来之后：
- 协议逻辑集中一处，不会出现服务端/客户端两份实现漂移
- 客户端将来要做条件请求（If-None-Match）可以直接复用
- 单元测试不需要起服务器

### 最终目录

```
cpp_web_demo/
├── include/mws/      ← 18 个公开头文件
├── include/logger.hpp ← 自研日志库
├── vendor/           ← 本地化依赖（头文件 + 预编译静态库）—— 离线构建
├── tests/            ← 26 个测试程序
├── examples/         ← 3 个演示程序
├── tools/            ← bench.js / ws_client.js / build_vendor.ps1
├── public/           ← 静态资源
├── CMakeLists.txt
├── README.md / GAPS.md / COMPARISON_httplib.md
└── run_tests.ps1
```

### 最终数据

| 指标 | 起点 | 现在 |
|---|---|---|
| `mws.hpp` 行数 | 5315 | **4308** |
| 公开头文件数 | 14 | 18（但都更小、更专一） |
| 纯客户端编译时间 | 3082 ms | **1686 ms**（-45%） |
| 纯客户端是否需要 uWebSockets | 需要 | **不需要** |
| 客户端的 include 树 | 1 个巨型头 | 3 个小头（json/str/url） |
| 构建是否需要联网 | 需要（FetchContent） | **不需要**（vendor/ 本地化） |

### 验证

- 干净重建 0 error
- **18 个头文件单独 include 全部编译通过**
- **26 个测试二进制全部通过**（0 失败）
- demo 自检 28/28 通过
- `-H` 确认客户端 include 树里没有 `uWebSockets/*.h`
- **离线构建验证**：`cmake -S . -B build_offline` 全新目录配置 + 全量编译通过（0 联网）

---

## 四·十、代码本身的收敛：一份实现，全 SDK 行为一致 ✅

前面几轮改的是**结构**（目录、include 路径、模块边界）。
这一轮改的是**代码本身** —— 找出散落在各处的重复实现，让同一件事只有一份代码。

### 1. 数值 / 布尔解析：三份实现 -> 一份

之前有**三套**几乎一样的解析逻辑：

| 位置 | 行为差异 |
|---|---|
| `Req::param_int/ll/uint/double/bool` | `"12abc"` -> 12（不检查是否消费完整） |
| `Validator::get_int/ll/double/bool` | `"12abc"` -> 12（同上） |
| `Rule` 校验内部 | `"12abc"` -> 失败（检查了） |

同一个 SDK 里，**query 参数、路由参数、校验规则对同一个输入给出不同结果** ——
这种不一致比 bug 更难查。

现在统一到 `mws_str.hpp` 的 `detail::num::parse_int` / `parse_double`：

```cpp
namespace mws::detail::num {
template <typename T> std::optional<T> parse_int(std::string_view s);
std::optional<double> parse_double(std::string_view s);
}
```

**关键约定：必须消费完整个字符串。**
`"12abc"` 失败（不是 12）、`" 12"` 失败、`""` 失败。

> 附带修掉一个**移植性 bug**：`Rule` 的浮点校验用的是
> `std::from_chars(double)` —— libstdc++ 长期不支持浮点的 `from_chars`，
> 老工具链上**所有浮点校验都会失败**。现在改用 `strtod` + 严格检查。

### 2. Content-Type 解析：两份实现 -> 一份

`Req::extract_boundary`（`std::string`）和
`FormParser::extract_boundary`（`std::string_view`）是同一个逻辑的两份拷贝，
而且**行为不一致**（后者处理 `\r\n`，前者不处理）。

统一到 `mws_http.hpp`，并且不只做 boundary —— 做了通用的参数解析：

```cpp
detail::content_type_media(ct);      // "text/plain; charset=utf-8" -> "text/plain"
detail::content_type_param(ct, "charset");
detail::content_type_boundary(ct);
detail::content_type_charset(ct);
```

正确实现了 RFC 9110 §8.3：
- 参数名**大小写不敏感**
- `quoted-string` 里的 `;` **不是分隔符**（`boundary="a;b"` 要正确取出 `a;b`）
- 支持 `\"` 转义

### 3. 类型判断：修掉两个误判

```cpp
// 之前：starts_with("application/json") —— "application/jsonx" 也会被当成 JSON
// 之后：精确比较 media type + 显式列出 +json 后缀
compressible_type()
ClientResponse::is_json()
```

### 4. 状态码：12 处硬编码 -> 统一走 `detail::status_line()`

```cpp
writeStatus("416 Range Not Satisfiable")   // 之前
writeStatus(detail::status_line(416))      // 现在
```

顺带补上 `status_line(499)`（nginx 约定的「客户端关闭请求」）。

### 5. 零散的冗余清理

| 之前 | 现在 |
|---|---|
| `Req::extract_boundary` 复制粘贴的 Content-Type 解析 | 调用 `detail::content_type_boundary` |
| `content_provider` 里手工拼 `Content-Range` | 调用 `detail::make_content_range` |
| 3 个 `static trim()` 转发函数 | 直接用 `detail::trim` |
| `mws_ws.hpp` 里一个没人用的 `trim()` | 删除 |
| 硬编码的 `"application/json"` / `"text/plain; charset=utf-8"` | 用 `mime::JSON` / `mime::TEXT` |
| SSE 的 `"text/event-stream; charset=utf-8"` | 新增 `mime::EVENT_STREAM` |

### 6. 开发体验：query / header 的类型化取值

之前只有**路由参数**有类型化取值：

```cpp
req.param_int("id");        // 有
req.query_int("page");      // 没有 —— 但 query 才是最常见的用户输入来源
req.header_int("x-limit");  // 没有
```

现在补齐了：

```cpp
req.query_int("page")        req.query_int("page", 1)      // 带默认值
req.query_ll / query_uint / query_double / query_bool
req.header_int / header_ll / header_uint / header_double / header_bool
resp.header_int("x-ratelimit-remaining")   // 客户端响应同理
```

全部共用同一份严格解析实现，行为完全一致。

### 新增测试

| 测试 | 覆盖 |
|---|---|
| `tests/http_test.cpp`（85 断言） | Content-Type 参数解析 / Range / ETag / 数值 / 布尔 / 字符串工具 |
| `tests/typed_test.cpp`（28 断言） | query / header / param 的类型化取值（含严格解析） |

### 最终数据

| 指标 | 本轮起点 | 现在 |
|---|---|---|
| 数值解析实现 | 3 份 | **1 份** |
| Content-Type 解析实现 | 2 份 | **1 份** |
| 硬编码状态码字符串 | 12 处 | **0 处** |
| 类型化取值接口 | 只覆盖 param | **param / query / header / 响应头** |
| 测试二进制 | 26 | **28** |

### 验证

- 干净重建 0 error
- **17 个头文件单独 include 全部编译通过**
- **28 个测试二进制全部通过**（0 失败）
- demo 自检 28/28 通过

### 顺带发现：C++26 的 `std::to_string(double)` 变了

写测试时踩到：`std::to_string(3.5)` 在 **C++20/23** 下是 `"3.500000"`，
在 **C++26** 下是 `"3.5"`（改成了最短可往返表示）。

mws 用 C++26 编译，所以浮点转字符串的输出格式和老的 C++20 代码不一样。
不影响功能，但如果你的代码依赖了具体格式（比如写进数据库做字符串比较），
需要注意这个差异。

---

## 四·十、离线化 + 深层 bug 修复 ✅

这一轮做了两件事：**把依赖全部本地化**（离线可构建），
以及在审计过程中**挖出并修掉了一批隐藏较深的 bug**。

### 1. 依赖本地化（离线构建）

**之前**：`cmake` 要联网用 `FetchContent` 拉 6 个依赖（zlib / brotli / zstd /
libuv / uSockets / uWebSockets）—— 换台机器、网断、CI 限速都编不了。

**现在**：依赖全部落到 `vendor/`：

```
vendor/include/    uWebSockets/ uSockets/ zlib/ libuv/ brotli/ zstd/
vendor/lib/        *.a（预编译静态库，约 2.8 MB）
```

CMake 默认走 `MWS_VENDORED_DEPS=ON`，**完全不联网**。
想切回联网构建：`-DMWS_VENDORED_DEPS=OFF`。

配套：`tools/build_vendor.ps1` —— 换编译器 / 升级依赖时重新生成 `vendor/`。

> 静态库和编译器 ABI 绑定（当前 MinGW GCC x86-64 / Release）。
> 换编译器需要重跑那个脚本。

### 2. 挖出的 bug

| # | 位置 | 问题 | 后果 |
|---|---|---|---|
| 1 | 客户端解压 | `Content-Encoding` 可能是**列表**（`"gzip, br"`），代码直接比字符串 | 列表编码一律解不开，静默返回压缩字节 |
| 2 | 客户端解压 | 损坏数据时 inflate 返回 `Z_DATA_ERROR` 但 `avail_in` 不变 | **死循环 / 请求卡死** |
| 3 | 客户端流式解压 | `br` / `zstd` 没实现，静默 `out.assign(data)` | 把**压缩字节当成明文**交给回调 |
| 4 | 客户端解压 | `deflate` 用 `16+MAX_WBITS`（gzip 专用）解 zlib 包装 | 解不开主流服务器的 deflate |
| 5 | JSON 解析 | 递归下降**没有深度限制** | 10 万层嵌套 -> **栈溢出崩溃**（小体积 DoS） |
| 6 | JSON 解析 | UTF-16 代理对没处理 | emoji 解成**非法 UTF-8**（CESU-8） |
| 7 | 限流器 | `TokenBucket(rate=0)` | `retry_after` **除零崩溃** |
| 8 | 限流器 | `FixedWindow(window=0)` | **除零崩溃** |
| 9 | 客户端连接池 | `Connection: close` 判断大小写敏感 | `"Close"` / `"CLOSE"` 被漏判，连接被错误复用 |
| 10 | 客户端 | `Transfer-Encoding: chunked` 大小写敏感 | `"Chunked"` 不生效 |
| 11 | 路由元数据 | 自己写了一份 `escape_json` | 和 `json_escape` 重复，控制字符处理不一致 -> 可能写出非法 JSON |
| 12 | 静态文件 | 路径穿越检查**重复两份** | 两边漂移的风险 |
| 13 | **服务端响应收尾** | `flush_deferred()` 无条件 `r_->end()` | **注册了中间件 / 切面 / 后置切面时，SSE 和流式响应全部当场被关掉** —— 客户端收到响应头后立刻收到 `0\r\n\r\n`（流结束），一个字节的推送都收不到 |
| 14 | **SSE Hub** | `prune_empty_topics()` 持有 Hub 锁时调 `t->subscriber_count()`（要拿 topic 锁） | **锁顺序反转** -> 和 `SseTopic::broadcast()` 撞车时死锁 |
| 15 | **SSE Hub** | `topic()` 返回 `SseTopic&`（引用） | `prune_empty_topics()` 删掉空主题后，调用方手里的引用**悬垂** -> use-after-free |
| 16 | **SSE 响应头** | `res.header()` 设的头在 SSE 里被**丢掉**（SSE 直接写 socket，不走 `Res::headers_`） | 自定义头（CORS、鉴权信息、trace id）全部丢失 |
| 17 | **SSE 响应头** | 用户设了 `Content-Type` 时，SSE 仍写默认值 | 发出**两个** `Content-Type`（无效 HTTP） |
| 18 | 客户端响应头 | 重复的头被**静默覆盖**（只 `set-cookie` 例外） | 服务端写重复头时客户端看不出来，问题难查 |

### 3. 新增 / 重构

| 之前 | 之后 |
|---|---|
| 客户端内嵌 4 份几乎一样的 inflate 循环 | 抽到 `mws_decompress.hpp`（`decode_body` + 流式 `Decoder`） |
| `mws_str.hpp` 无 token 匹配 | 新增 `has_token()`（逗号分隔列表，大小写不敏感） |
| `mws_http.hpp` 无 Content-Encoding 语义 | 新增 `parse_content_encoding()` + `ContentEncodings` |
| 静态文件两处重复的路径检查 | 抽到 `mws_stream.hpp` 的 `path_guard` 命名空间 |
| `mws_router.hpp` 自己实现 `escape_json` | 复用 `mws_json.hpp` 的 `json_escape` |
| SSE 没有「连接就绪」信号 | `stream_sse` / `stream` 新增 `on_open` 回调（响应头到达时触发一次） |
| SSE 自定义头无处安放 | `SseSession` 接受用户头列表；同名头**跳过默认值**（避免重复头） |
| 客户端重复头被覆盖 | 统一用 `\n` 拼接（和 `set-cookie` 一致），重复头不再隐形 |

### 验证

- 干净重建 0 error
- **18 个头文件单独 include 全部编译通过**
- **离线构建**：全新 `build_offline/` 目录配置 + 全量编译 0 error（无联网）
- 新增 2 个测试二进制：
  - `decompress_test`（41 项）—— 多层编码 / 流式 / deflate 两种包装 / 损坏数据
  - `json_robust_test`（49 项）—— 深度保护 / 代理对 / 畸形输入 / 往返
- 相关测试全绿：`http_test` 98、`client_test` 28、`pool_test` 27、
  `compress_test` 56、`router_test` 45、`validate_test` 50、
  `ratelimit_gc_test` 40、`stream_test` 41、`typed_test` 28、
  `sse_hub_test` 49（含「有中间件时 SSE / 流式仍正常」的回归用例）

---

## 四·十一、深度协议审计：HTTP 规范符合性专项 ✅

这一轮专门对着 **RFC 规范**逐条核对实现（RFC 6265 cookie / RFC 9110 HTTP /
RFC 3986 URI / RFC 5321 邮箱 / RFC 8259 JSON / RFC 7233 Range），
挖出并修掉了 **18 个真实 bug**。

### 1. 安全类（最严重）

| # | 位置 | 问题 | 后果 |
|---|---|---|---|
| 1 | `mws.hpp` `Res::cookie()` | cookie 值**不做任何编码**直接拼进 `Set-Cookie` | ① 值里的 `;` **截断** cookie；② 值里的 `\r\n` 造成 **HTTP 响应头注入** —— 攻击者能往响应里插入任意头 |
| 2 | `mws_client.hpp` `store_cookies` | jar 里存**编码态**的值，发出去再编码一次 | 同一个 cookie 每次往返**双重编码**（`abc%3Ddef` → `abc%253Ddef`） |
| 3 | `mws_client.hpp` `store_cookies` | 不校验 cookie 名 / 值的字符集 | 含控制字符 / `;` `,` `=` 的畸形 cookie 被存下来，之后每次请求都带上 |
| 4 | `mws_decompress.hpp` `decode_body` / `Decoder` | 解压**没有输出上限** | **解压炸弹** —— gzip 压缩比可达 1000:1，1MB 响应膨胀成 1GB，客户端内存被撑爆 |

### 2. 协议符合性类

| # | 位置 | 问题 | 后果 |
|---|---|---|---|
| 5 | `mws_client.hpp` `path_match` | RFC 6265 §5.1.4 有**两个**匹配条件，只实现了一个 | `cookie-path="/foo/"` 匹配不上 `/foo/bar`（漏了「以 `/` 结尾」那条） |
| 6 | `mws_client.hpp` `split_url` | IPv6 判断用 `authority.find(']') == npos` | `"[::1]:8080"` 整个 authority 含 `]` → **跳过拆端口** → `host="[::1]:8080"`、`port=0` → **IPv6 地址根本连不上** |
| 7 | `mws_client.hpp` `resolve_redirect` | 不认**协议相对 URL**（`//host/path`） | `Location: //evil.com/x` 被当成**路径**发到当前主机（`GET http://myhost//evil.com/x`）—— 语义完全错 |
| 8 | `mws_compress.hpp` + `mws_middleware.hpp` | `Vary` 用 `header()`（**覆盖**语义） | CORS 设 `Vary: Origin`、压缩设 `Vary: Accept-Encoding` → **后执行的把先执行的冲掉** → CDN 分不清响应变体（缓存串味） |
| 9 | `mws_http.hpp` `content_type_param` | `quoted-string` **不去转义** | `boundary="a\"b"` 取出来是 `a\"b`（应为 `a"b`） |
| 10 | `mws_multipart.hpp` `extract_param` | 同样不去转义，而且找**未转义**的引号都做不到 | `filename="a\"b.txt"` 被截断成 `a\` —— 文件名被搞坏 |
| 11 | `mws_http.hpp` `parse_range` | 空文件的**后缀范围**被判为合法 | `bytes=-500` 配 `total_size=0` → 长度 0 的「合法范围」→ 发出 `Content-Range: bytes 0--1/0` 这种**非法头** |
| 12 | `mws_str.hpp` `parse_double` | `strtod` 会**跳过前导空白** | `parse_double(" 12")` 返回 12.0，但 `parse_int(" 12")` 返回 nullopt —— 同一个 SDK 里**行为不一致** |
| 13 | `mws_validate.hpp` `is_email` | 邮箱校验太宽松 | `a@.b` / `.a@b.c` / `a..b@c.d` / `a@b..c` 全部**通过**（RFC 5321 §4.1.2 都不合法） |
| 14 | `mws_json.hpp` `parse_number` | 数字解析贪心 + `strtod` 兜底 | 静默接受 `"1.2.3"` / `"1e"` / `"+5"` / `"007"` / `"--5"`（RFC 8259 全都不合法） |
| 15 | `mws_json.hpp` `parse_string` | 不校验**未转义的控制字符** | JSON 字符串里塞裸 `\n`（U+000A）—— RFC 8259 §7 只允许 `\"` `\\` `\/` `\b` `\f` `\n` `\r` `\t` `\uXXXX` |
| 16 | `mws_compress.hpp` `parse_accept_encoding` | q 值用 `std::stod()` 解析 | 接受 `NaN` / `Inf` / 负数 / 带垃圾后缀的值 |

### 3. 并发 / 生命周期类

| # | 位置 | 问题 | 后果 |
|---|---|---|---|
| 17 | `mws_client.hpp` `ConnectionPool::client()` | `thread_local` 缓存和池的 `clients_` **都存 `shared_ptr`** | 池销毁后 Client 仍被线程缓存吊着 → **不析构** → keep-alive 空闲 socket 不关（fd 泄漏）+ uSockets loop 不释放（内存泄漏） |
| 18 | `mws_ws.hpp` `broadcast()` / `close_all()` / `publish_topic()` | 持有 `mtx_` 时调 uWS 的 `send()` / `end()` / `publish()` | 写失败会**同步触发** `on_close` 回调 → 回调里再拿 `mtx_` → **自死锁** |

### 4. 顺带做的重构

| 改动 | 说明 |
|---|---|
| **新增 `mws::http` 命名空间** | 把 cookie 匹配 / URL 解析 / Location 解析抽成**公开、可复用、可测试**的纯函数（`cookie_path_match` / `cookie_domain_match` / `split_absolute_url` / `resolve_location` / `strip_ipv6_brackets`） |
| **新增 `Res::vary()`** | Vary 头**累加**语义（自动去重），替代到处直接 `header("vary", ...)` |
| **新增 `detail::cookie_encode()`** | RFC 6265 §4.1.1 的 cookie 值百分号编码 |
| **新增 `Decoder` 输出上限** | `Decoder(encoding, max_output)`，默认 64MB；客户端自动用 `body_limit_` 作为上限 |
| **`store_cookies` 重构** | 单条 cookie 的处理抽成 `store_one_cookie()` —— 之前用 `continue` 跳过畸形 cookie，会**跳过循环底部的 `pos` 推进** → **死循环**（本轮实际触发过一次） |
| **`is_email` 重写** | 按 RFC 5321 §4.1.2 的 dot-atom 规则重写（拆出 `is_atext` / `is_dtext`） |

### 5. 新增测试

| 测试 | 覆盖 | 断言数 |
|---|---|---|
| **`tests/http_proto_test.cpp`**（新增） | cookie 路径 / 域名匹配、绝对 URL 解析（含 IPv6）、重定向 Location（绝对 / 协议相对 / 相对）、Content-Type 参数、Range 边界、数值解析一致性 | **70** |
| `tests/decompress_test.cpp` | 追加「解压炸弹防护」一节 | 41 → **52** |
| `tests/compress_test.cpp` | 追加「Vary 头累加（CORS + 压缩）」一节 | 84 → **88** |
| `tests/pool_test.cpp` | 追加「池销毁后 Client 必须被回收」一节 | 27 → **32** |
| `tests/sdk_fixes_test.cpp` | 追加「Cookie 值必须编码（防头注入）」一节 | 66 → **71** |

### 6. 验证

- 干净重建 0 error
- 本轮涉及的 **13 个测试二进制全部通过**（696 个断言，0 失败）：
  `http_proto_test` 70、`client_test` 28、`client_enhanced_test` 26、`pool_test` 32、
  `redirect_test` 21、`sdk_fixes_test` 71、`cors_test` 36、`compress_test` 88、
  `decompress_test` 52、`http_test` 98、`validate_test` 50、
  `json_robust_test` 75、`router_test` 49

### 7. 还没做的同类问题（留待下一轮）

| 位置 | 问题 |
|---|---|
| `mws_router.hpp` | 路由匹配对 URL 编码 / 大小写 / 尾斜杠的处理是否一致 |
| `mws_ws_client.hpp` | 帧长度 / 控制帧的边界校验是否完整（RFC 6455 §5） |
| `mws_multipart.hpp` | 超大 part / 超多 part 的资源上限 |
| `mws.hpp` | `Server` 的切面链在 handler 抛异常时的清理 |


---

## 四·十二、发布形态：单头文件 + 单静态库 ✅

之前库只能「在源码树里用 CMake 引」，没法直接分发。这一轮加了一条
**纯 CMake target** 的发布流水线：

```bash
cmake --build build --target release
```

产物（`build/release/`）：

| 产物 | 大小 | 说明 |
|---|---|---|
| `include/mws.hpp` | ~778 KB | **单头文件**（服务端 + 客户端合并，19 个模块 + logger.hpp） |
| `lib/libmws.a` | ~2.8 MB | 单静态库（uSockets + libuv + zlib + brotli + zstd，130 个成员） |
| `include/uWebSockets/` 等 | — | 依赖头文件随包发布 |

### 1. 新增文件

| 文件 | 作用 |
|---|---|
| `tools/amalgamate.cmake` | 合并引擎：去 BOM / 去本地 include / 保留外部 include |
| `tools/release.cmake` | 发布驱动：合并两个头文件 + 打平静态库 + 冒烟测试 |
| `tools/release_README.md.in` | 发布说明模板 |
| `tests/release/smoke_test.cpp` | 冒烟测试（**只用产物**编译 + 链接 + 端到端） |

### 2. 合并过程中踩到的 6 个真实坑

| # | 问题 | 现象 | 修法 |
|---|---|---|---|
| 1 | **UTF-8 BOM** | 源文件都带 BOM，合并后 BOM 出现在**文件中间** | 合并时统一 `string(REGEX REPLACE)` 掉 BOM |
| 2 | **共享模块重复定义** | 发布头文件与源码树 `mws_client.hpp` 共享 `str/url/http/json`，同时 include 报 `redefinition` | 每个模块包 `#ifndef MWS_MOD_XXX` guard（跨文件的 `#pragma once` 不管用） |
| 3 | **嵌套归档** | `ar rcs out.a a.a b.a` 只是把 `.a` 当成员塞进去，GNU ld 不递归 | 解包所有成员 → 重命名防覆盖 → 重新打包 |
| 4 | **CMake 正则里 `\"` 不是转义** | `[^"]` 提前结束参数 → include 没被内联 → 编译找不到头文件 | 引号用变量拼进正则 |
| 5 | **依赖头文件布局** | uWS 写 `<zlib.h>`（平铺），我们写 `<brotli/encode.h>`（子目录） | 按各自 include 写法分别发布（zlib/zstd 平铺，其余子目录） |
| 6 | **guard 名为空** | `mws.hpp` 被正则吃成 `MWS_MOD_`（`mws_?` 把整个名字吞了） | 特判 + 自检拦截空 guard 名 |
| 7 | **banner 多行没加注释符** | 描述里的换行让第二行脱离 `//` 注释 → `does not name a type` | banner 对多行文本逐行加 `// ` 前缀 |

### 3. 内置自检（任一不过直接 `FATAL_ERROR`）

1. 合并结果里不能残留**真正的**本地 include（注释里的示例不算）
2. `#ifndef` / `#endif` 必须配对
3. guard 名不能为空
4. `libmws.a` 的成员必须**打平**（不能是嵌套归档）

### 4. 自动冒烟测试

生成产物后**自动**用产物本身编译 + 链接 + 跑端到端 HTTP 请求：

```
-- release: 编译冒烟测试 ...
-- release: 运行冒烟测试 ...
-- PASS: 单头文件逻辑功能
status=200 body={"pong":1}
PASS: 路由约束
PASS: 端到端
发布产物冒烟测试全部通过
```

产物不可用 → 构建直接失败，不会产出一个「看起来成功」的包。

### 5. 源码头文件加宏 guard（跨「源码树 / 发布版」互操作）

源码树的每个 `mws/*.hpp` 现在都带**和发布版同名**的宏 guard
（`tools/add_guards.ps1` 加的）：

```cpp
#pragma once
#ifndef MWS_MOD_STR
#define MWS_MOD_STR
...
#endif // MWS_MOD_STR
```

**为什么需要**：发布版是一个合并的大文件，源码树是拆分的小文件，
两边共享 `str / url / http / json` 等模块。用户如果同时 include：

```cpp
#include "mws.hpp"          // 发布版（合并）
#include "mws_client.hpp"   // 源码树（拆分）
```

`#pragma once` **救不了** —— 它只看**文件路径**，两个不同的文件会各自
生效，两份代码都会被编译进去 → `redefinition of ...`。

用**同一个宏** guard 就没问题了：不管哪个先被 include，
第二个都会因为宏已定义而整段跳过。

验证：`build/mixcheck/mix.cpp`（发布头 + 源码树客户端头同时 include）
编译 + 运行通过。

### 6. 顺带修掉的测试脚本问题

`run_tests.ps1` 原来只列了 `audit_test` / `bench_test`，
但下面这些测试的 `main()` 里**直接**调用 `srv.run(...)`（不是丢进线程），
会永远挂着 —— 每个都要白等 90 秒超时：

`ws_test` / `ratelimit_test` / `m5_test` / `logging_test` / `feature_test`

已改成**自动检测**（不再手工维护名单）：

- 扫描 `tests/` 和 `examples/` 的源码
- 有 `run("127.0.0.1", ...)` 调用 **且** 没有 `std::thread` -> 判定为
  手动服务器 -> 跳过并打印 `SKIP` 原因

另外清掉了三个**源码已删除**的残留二进制（`bench_log_test` /
`bench_real_test` / `iso_test`）—— 它们是上一轮的遗留物，
源码没了但 .exe 还在，会被 `run_tests.ps1` 误当成正常测试跑。

> 另外验证了「注入失败 → 测试框架必须报错」这条链路：
> 把 `ratelimit_gc_test.cpp` 的 `removed == 100` 改成 `999`，
> 重编译后 `exit=1` + `[FAIL]` + 「通过 48, 失败 1」—— **能被抓到**。
>
> 之前的「抓不到」是注入方法的问题：PowerShell 用 `-Encoding UTF8`
> 写文件会**加 BOM**，导致编译失败、旧二进制继续跑。
> 正确做法是用 `[System.IO.File]::WriteAllText(..., UTF8Encoding($false))`。
---

## 四·十三、冗余消除 + 一致性收敛专项 ✅

前几轮改的是**结构**（目录、include 路径、发布形态）。
这一轮纯粹审**代码本身**：重复实现、API 不一致、注释与实际行为不符、
以及几个「看起来能跑但其实走不通」的死代码。

### 1. 压缩/解压：两份实现 -> 一份

`mws_compress.hpp` 和 `mws_decompress.hpp` **各有一份** gzip / deflate /
brotli / zstd 的解压实现。两边不只是抄了一遍，连**行为都不一样**：

| | `mws_compress.hpp`（旧） | `mws_decompress.hpp` |
|---|---|---|
| deflate 包装判定 | `15+32`（gzip/zlib 自动）-> `-15`（裸） | `MAX_WBITS`（zlib）-> `-MAX_WBITS`（裸） |
| 解压炸弹防护 | ❌ **没有** | ✅ 有 `max_output` 上限 |
| 失败语义 | 返回空字符串 | 返回 `bool` |

客户端走的是 `mws_decompress.hpp`（有防护），压缩侧走的是
`mws_compress.hpp`（没防护）—— 同一个 SDK 里两份解压行为不一致。

**改法**：`mws_compress.hpp` 的解压函数改成薄封装，转发给
`detail::codec::decode_one`。实现只剩一份，行为完全一致
（包括 `max_output` 限制）。

> 连带影响：合并顺序必须调整 ——
> `mws_decompress.hpp` 现在排在 `mws_compress.hpp` **之前**
> （`tools/release.cmake` 里新增了 `MWS_DECOMPRESS_ORDER`）。

### 2. `std::pair` 根本无法序列化（死代码）

`mws_json.hpp` 里有一对 pair 重载，但**从来没能被调用**：

- `json_write` 有 pair 的专门重载（序列化成 `[a, b]`）
- 但 `std::pair` 是**聚合类**，满足 `Reflectable` concept
  → 反射重载把 pair「抢走」了
- 反射重载的函数体里 `json_write(out, v.[:m:])` 找不到 pair 重载
  → **编译报错**

也就是说 `to_json(std::pair<int,int>{1,2})` 直接编译不过。
写侧的 pair 重载等于**死代码**。

而且就算能编过，反射的语义也不对：pair 应该是**数组**，不是对象。

**改法**：

1. `Reflectable` 排除 `IsPair`
2. 给 pair 重载加**前置声明**（容器重载内部是依赖调用，
   pair 在全局命名空间，ADL 找不到 `mws::detail` 里的重载）
3. **补上 `json_read` 的 pair 重载** —— 之前只有写没有读，
   能写不能读 = 不对称
4. `JsonSequence` 也排除 pair（防御性）

回归测试：`tests/json_robust_test.cpp` 新增第 12 节
（pair 往返 / `vector<pair>` 嵌套 / 元素数量不对时报错）。

### 3. 反射约束抄了 4 遍

`mws_json.hpp` 里那段 7 行的 `requires Reflectable<T> && ...`
（读写侧的前向声明 + 实现）**一字不差地出现了 4 次**。

代码里甚至已经有注释提醒过这件事：

> 读写两侧的判断完全一致，所以共用这一个 concept ——
> 它在四个地方出现，写死一遍容易和别的分支漂移。

但实际上只有 ADL 回退用了 `JsonGeneric`，反射侧还是抄了 4 遍。

**改法**：抽出 `JsonReflectable` concept，4 处引用同一个定义。

### 4. 流式分发路径漏掉 Expect 头

普通分发和流式分发都要把「请求相关的头」注入 `Res`
（Range / If-None-Match / If-Range / Expect）。

之前是**抄了两份**，结果**流式那份漏了 `Expect`** ——
`res.expect_continue()` 在流式请求里**永远返回 false**，
用户没法在流式上传接口里回 417 拒绝请求。

**改法**：抽出 `inject_request_headers()`，两条路径共用。
顺带消掉了「`has_expect` 局部变量」和「`Res` 里存的一份」的重复状态。

### 5. 客户端 Content-Length 解析抄了两份

`mws_client.hpp` 里「流式」和「缓冲」两条路径各写了一遍
「查 content-length 头 + 算 no_body」的 8 行代码。

**改法**：加到 `ConnState` 上：`parse_content_length()` +
`response_has_no_body()`，两条路径共用。

### 6. `WsClient` 错误处理抄了两份

`on_connect_error` 里手写了一遍
`error_ = ...; failed_ = true; if (on_error_) on_error_(...)`，
而 `set_error()` 做的是同样的事（只是多一步 `cleanup_socket()`）。

那个地方**不能**直接用 `set_error()`（会重复关闭 socket），
所以注释解释得很清楚 —— 但「抄一份」正是隐患。

**改法**：拆出 `mark_failed()`（只标记 + 通知，不碰 socket），
`set_error()` = `mark_failed()` + `cleanup_socket()`。

### 7. 注释和实际 API 对不上（照抄就编译不过）

`mws_validate.hpp` 顶部的用法示例写的是 `req_str()` / `req_int()`，
但**实际函数叫 `req_s()` / `req_i()`** —— 照着注释抄会编译不过。

`mws_logging.hpp` 里 `logger_access_logger()` 默认 `flush_each = true`，
`access_log_to_logger()` 默认 `flush_each = false`，
而文件头的注释说「默认每条都 flush」—— 三处对不上。

**改法**：统一成实际行为，并把注释改成和代码一致。

### 8. 6 处 UTF-8 乱码

源码里有 6 个 U+FFFD 替换字符（之前编辑时损坏的），
分布在 `mws_decompress.hpp` / `mws_http.hpp` / `mws_sse.hpp` /
`mws_ws_client.hpp` / `cors_test.cpp` / `ws_robust_test.cpp`。

全在注释里，不影响编译，但属于「代码卫生」问题。已全部修好。

### 最终数据

| 指标 | 本轮起点 | 现在 |
|---|---|---|
| gzip/br/zstd 解压实现 | **2 份**（行为还不一致） | **1 份** |
| `mws_json.hpp` 里的反射约束 | 抄 **4** 遍 | **1** 个 concept |
| 请求头注入逻辑 | 抄 **2** 遍（流式那份漏 Expect） | **1** 个函数 |
| Content-Length 解析 | 抄 **2** 遍 | **1** 对 `ConnState` 方法 |
| `WsClient` 错误标记 | 抄 **2** 遍 | `mark_failed()` / `set_error()` |
| `std::pair` 序列化 | **编译不过** | ✅ 可写可读 |
| UTF-8 乱码 | 6 处 | **0** |
| 注释与 API 不符 | 2 处 | **0** |

### 验证

- 干净重建 0 error
- **28 个测试二进制全部通过**（0 失败），共 **1140 个断言**
- 发布产物（单头文件 + 单静态库）冒烟测试全部通过
- 单头文件 18285 行 / 781 KB（消除重复实现后行数**不增反减**）

---

## 四·十四、状态机健壮性 + API 对齐专项 ✅

上一轮消除的是**重复**和**不一致**。这一轮往「能不能被恶意输入打死」和
「API 家族是否完整」两个方向审 —— 挖出 **3 个安全/正确性 bug**
和 **1 组 API 缺口**。

### 1. multipart 畸形边界 -> 死循环（远程 DoS）

`MultipartParser::consume_boundary()` 的状态机有个**能自锁的分支**：

```cpp
// kBoundaryEnd：buffer 开头就是 "--boundary"
if (buf_[after] == '\r' && ...) { ... }
else if (buf_[after] == '\n') { ... }
else {
    state_ = kSeekBoundary;   // <-- 回到寻找状态
    continue;                 // <-- 但 buf_ 开头还是 "--boundary"
}
```

回到 `kSeekBoundary` 后，`buf_.find(dash_boundary_)` 又在 **pos == 0** 找到它
→ `if (pos > 0) buf_.erase(0, pos);` 不成立 → **一个字节都没消费**
→ 状态又回到 `kBoundaryEnd` → **无限循环**。

**影响**：客户端发一个 `--BOUNDX` 开头（边界后跟非法字节）的 multipart body，
服务器线程就**永久卡死**（CPU 100%）。这是**客户端可控的远程 DoS**，
而且不需要认证。

实测复现（修复前）：`feed()` 调用后再也没返回，5 秒超时仍未退出。

**改法**：非法后缀时**消费掉这段假边界**再回到寻找状态，
保证每轮循环至少推进 1 字节。

### 2. multipart 的 LF-only 报文解析错误（行为不一致）

解析器**接受**裸 LF 的边界行（`consume_boundary()` 里有 `\n` 分支），
`parse_headers()` 也**接受**裸 LF 的头 —— 但
`consume_part_data()` **只找 `"\r\n--boundary"`**。

于是 LF-only 报文（部分客户端会这么发）**找不到分隔符**：

| | 值 |
|---|---|
| 期望的字段值 | `VALUE`（5 字节） |
| 实际拿到的字段值 | `VALUE\n--`（8 字节） |

而且缓冲区会**无限增长**（后面所有内容都被当成字段数据）。

**改法**：同时找 CRLF 和 LF 两种分隔符。
注意顺序 —— 必须先找 CRLF 版本，反过来会把 `"\r\n"` 误判成 `"\n"` 的一部分
（那就少消费了一个 `\r`）。

### 3. multipart 头部大小上限：只管「没收全」不管「收全了」

64KB 上限原来只挂在「头部还没收全」的分支上。
一个**完整的** 500KB 头部能畅通无阻 —— 上限形同虚设。

而且判断用的是 `buf_.size()`（含边界行和前置垃圾），
不是真正的头部大小 —— 短头部 + 长前缀会被误判。

**改法**：抽出 `kMaxHeaderSize` 常量，**完整和不完整两条路径都检查**，
且只算真正的头部区间。

### 4. WS 客户端：RSV2/RSV3 和 masked 帧没按 RFC 校验

对着 RFC 6455 逐条核对，发现两处漏检：

| 规范条款 | 要求 | 之前 |
|---|---|---|
| §5.2 | RSV2/RSV3 未协商扩展时**必须为 0** | ❌ 完全没检查，静默忽略 |
| §5.1 | 服务端发的帧**不能是 masked** | ❌ 照常解掩码后当成正常帧 |

RSV 静默忽略尤其危险 —— 扩展语义会被误解。
「服务端发 masked 帧」则说明中间有代理在违规操作。

**改法**：`parse_frames()` 里解码帧头时校验，违规直接断开。
顺带**删掉了掩码解码分支** —— 服务端的帧一定不是 masked 的，
那段逐字节 XOR 成了死代码（大帧解析也快一截）。

### 5. logger 的错误码报告：取到了不相干的错误

`file_sink` 报告「打不开日志文件」时，打印的 `(error=...)` 是**错的**：

```cpp
std::fprintf(stderr, "[logger] cannot open log file: %s", path_.c_str());
std::fprintf(stderr, " (error=%lu)", ::GetLastError());   // <-- 已经晚了
```

`GetLastError()` / `errno` 是「**最后一次失败**的系统调用」留下的值。
`open_()` 里 `ensure_parent_dir()`（文件系统操作）和 `file_.open()` 失败
之后，中间的 `fprintf` 又可能覆盖它 —— 拿到的是毫不相干的错误码。

实测（修复前）：路径不存在时报的可能是 `0` 或 `2`（文件不存在），
而正确答案是 `3`（`ERROR_PATH_NOT_FOUND`）。

**改法**：加 `detail::last_os_error()`，
**在失败现场立刻抓**（`open_()` 里 `open()` 失败后马上取），
再传给报告函数。

### 6. API 家族不完整：只有 `int` 有「带默认值」的重载

`Req` / `ClientResponse` 的类型化取值分两版：

```cpp
req.param_int("id");         // std::optional<int>
req.param_int("id", 0);      // int（默认值）   <-- 只有 int 有这版
req.param_double("rate");    // std::optional<double>
req.param_double("rate", 1.0);   // <-- 编译不过！
```

`param_ll` / `param_uint` / `param_double` / `param_bool`
（以及 `query_*` / `header_*`）**全部缺**带默认值的重载 ——
想用默认值必须写 `.value_or(...)`，和 `int` 不对齐。

**改法**：给 4 组（`param_*` / `query_*` / `header_*` / 客户端 `header_*`）
共 **20 个类型**补齐带默认值的重载，语义与 `int` 版完全一致。

### 7. `ShutdownGuard` 的 shutdown 回调会**并发**跑两次

退出回调必须**只跑一次** —— 跑两次意味着两次 `srv.stop()`、
两次关同一个文件（EBADF）。原来的实现做不到：

```cpp
inline std::atomic<bool> g_callback_ran;

run_callback(): if (g_callback_ran.exchange(true)) return;  // 抢执行权
set():         g_callback_ran.store(false);                 // 重置，允许再跑一次
```

竞态窗口：

| 时刻 | 线程 A | 线程 B | 线程 C |
|---|---|---|---|
| t1 | `exchange(true)` → 拿到 false，**开始跑 fn()** | | |
| t2 | | `set(new_fn)` → `store(false)` **把标记清掉了** | |
| t3 | | | `exchange(true)` → 拿到 false，**也跑 fn()** |

于是 `fn()` **并发**执行两次。

实测（并发 `set()` + `trigger()`）：`total_runs = 2`，`max_concurrent = 2`。

**改法**：用**代次号（generation）**代替布尔标记：

- 每次 `set()` / `reset()` 递增代次
- `g_running` 单独标记「现在有人正在跑」——
  用 `compare_exchange` 抢，**抢不到就直接返回**（并发保护）
- `g_ran` 标记「这一代跑过了」，且**判断和标记都在持有 `g_running` 的前提下**
  （否则两个线程可能都通过检查）

`set()` 里清 `g_ran` 前会先看 `g_running`：
如果此刻有回调正在跑，就**不清** —— 保守但安全。
最坏情况是「新注册的回调要等下一次 `set()` 才生效」，
而不会「同一个回调并发跑两次」。

### 8. 死代码清理

- `MultipartParser::boundary_pos_` —— 声明了从来没被用过

### 最终数据

| 指标 | 本轮起点 | 现在 |
|---|---|---|
| multipart 畸形边界 | **死循环（远程 DoS）** | 立即返回 |
| multipart LF-only 字段值 | `VALUE\n--`（多 3 字节） | `VALUE` |
| multipart 头部上限 | 只管没收全的 | 完整/不完整都管 |
| WS RSV2/RSV3 校验 | ❌ 无 | ✅ 断开 |
| WS 服务端 masked 帧 | ❌ 照收 | ✅ 断开 |
| logger 打开失败错误码 | 可能是 `0`/`2` | `3`（正确） |
| 带默认值的类型化取值 | 只有 `int`（1/20） | **20/20** |
| shutdown 回调并发执行 | **会（2 次）** | **不会（1 次）** |
| 死代码 | 1 处 | **0** |

### 验证

- 干净重建 **0 error / 0 warning**
- **30 个测试二进制全部通过**（0 失败）
  - 新增 `tests/multipart_parser_test.cpp`（**43 个断言**）——
    死循环 / LF-only / 分块增量 / 头部上限
  - 新增 `tests/signal_test.cpp`（**8 个断言**）——
    只跑一次 / set() 后可重跑 / 并发触发 / set()+trigger() 并发
  - `tests/ws_robust_test.cpp` 从 11 → **17 个断言**
    （新增 RSV2/RSV3、masked 帧、正常消息回归）
  - `tests/typed_test.cpp` 从 26 → **31 个断言**（新增 fallback 重载矩阵）
- 发布产物（单头文件 + 单静态库）冒烟测试全部通过
  - 单头文件 18541 行 / 794 KB
  - 单静态库 2870 KB
---

## 四·十五、冗余代码普查 + 过度设计审查 ✅

前几轮是**按模块**审（看到问题就改）。这一轮反过来 ——
先**用工具把整个仓库扫一遍**，找出「机器能发现、人容易漏」的问题：

- 跨文件重复代码块（滑窗 hash）
- 声明了但从未使用的成员 / 函数
- 纯别名 / 薄包装函数

同时反向审了一遍：**哪些地方是过度优化**（抽象层比它替代的东西还贵）。

### 1. HTTP 头部解析抄了两份

`mws_client.hpp`（HTTP 客户端）和 `mws_ws_client.hpp`（WS 客户端）
**各写了一份**几乎一模一样的「按 CRLF 切行 + 找冒号」循环 —— 连注释都差不多。

全仓库 6 行粒度的跨文件重复**只有这一处**（其余都是模板/宏的正常重复）。

**改法**：抽到 `mws_str.hpp`，做成共享的 `detail::HeaderBlock` 迭代器：

```cpp
for (const auto& hf : detail::HeaderBlock(head)) {
    std::string key = detail::to_lower(hf.name);
    ...
}
```

顺带把两边**行为不一致**的地方也统一了：

| | HTTP 客户端（改前） | WS 客户端（改前） |
|---|---|---|
| 头名 | 转小写 | 原样 + 后面自己转 |
| 头值去空白 | `trim_crlf`（去 CR/LF） | `trim_crlf`（去 CR/LF） |
| `Upgrade` 比较 | —— | `to_lower(v) == "websocket"` |

现在两边都是：**头名原样返回**（用 `iequals()` 比），
要转小写的地方自己转 —— 少一次分配，也不再有「两边规则不一样」的坑。

迭代器的契约：**只产出合法头**（名字非空、含冒号），
畸形行直接跳过 —— 调用方不用每次判空。

### 2. 迭代器的三个 bug（自己写的，自己测出来了）

写完第一版 `HeaderBlock` 后补了 15 个断言的回归测试，
**当场测出 3 个 bug**（都是「结束条件」相关，最容易写错的地方）：

1. **空 `string_view` 当结束标志** —— 「刚好读完」和「本来就是空的」
   是两个不同状态，视图却可能长得一样 → 迭代器**一个头都不产出**。
   改成显式的 `finished_` 标志。
2. **`parse()` 和 `advance()` 都推进指针** —— 畸形行被**跳过两行**，
   导致下一个正常头被吞掉。
3. **「解析到最后一行」被当成「迭代结束」** —— 最后一个头**永远产不出来**。

现在这三种边界都进了回归测试。

### 3. 三处死代码

| 位置 | 问题 |
|---|---|
| `mws.hpp` `Req::decoded_query_` | 声明了，从来没赋值也没读过 |
| `mws_sse.hpp` `SseSubscription::last_sent_id_` | 同上（注释说「避免重复补发」，但补发实际是 topic 侧环形缓冲做的，这个成员没参与） |
| `mws_str.hpp` `cookie_encode()` / `cookie_encode_name()` | `cookie_encode_name` 是 `cookie_encode` 的**纯别名**，而 `cookie_encode` **全仓库没人调用**（实际用的是 `cookie_encode_into`） |

死代码比「重复代码」更危险 —— 它会让人误以为某处逻辑存在。

### 4. MsgType -> OpCode 转换抄了 5 遍

`mws_ws.hpp` 里 `type == MsgType::text ? uWS::OpCode::TEXT : uWS::OpCode::BINARY`
手写了 **5 次**（send / send_compressed / publish / broadcast / publish_topic）。

同时，反向的 `to_msg_type()` **从来没被调用过**。

**改法**：两个方向都收敛成函数：

```cpp
inline uWS::OpCode to_opcode(MsgType type) noexcept;
inline MsgType to_msg_type(uWS::OpCode op) noexcept;
```

加一种消息类型以后只需要改一处。

### 5. 目录列表页标题转义算了 2 遍

`mws_stream.hpp` 的目录列表 HTML 里，`<title>` 和 `<h1>` 各算了一次
`html_escape(title_)` —— 每次都要新建一个 `std::string`。
提到循环外面算一次。

### 6. 压缩中间件的收尾逻辑抄了 2 遍，还带一个 bug

`mws_compress.hpp` 里 `compress_all` 和 `fixed_encoding` **各写了一份**
「压完更大就别压 → `replace_body` → 三个头」的收尾逻辑
（连 `Vary` 那段长注释都抄了两遍）。

抽成 `apply_compression()` 的时候，发现了一个**顺带修掉的 bug**：

```cpp
// fixed_encoding 原来这样写：
std::string packed = encode(body, enc);   // <-- 没传 level！
```

`fixed_encoding` **完全忽略了 `opts.level`** —— 用户写
`gzip_only(srv, {.level = 9})` 拿到的是默认等级。
（`compress_all` 那份是手写 switch，把 level 传进去了，所以两条路径行为不一致。）

**改法**：加一个带等级的 `encode` 重载，两条路径共用：

```cpp
inline std::string encode(std::string_view data, Encoding enc, int level);
// level < 0 = 各编码默认等级（gzip/deflate -> Z_DEFAULT_COMPRESSION,
//                              br -> 5, zstd -> 3）
```

抽出来的过程中还差点引入一个**新 bug** —— 我第一版把
`gzip` 和 `deflate` 都映射到 `gzip_compress`：

| 编码 | 正确的实现 | 原因 |
|---|---|---|
| `gzip` | `gzip_compress` | `deflateInit2(..., 15+16, ...)` —— 带 gzip 包装 |
| `deflate` | `deflate_compress` | `deflateInit(...)` —— 裸 zlib 流 |

两者**输出格式不同**，混用会让 `Content-Encoding: deflate`
的响应实际是 gzip 格式。回归测试里加了断言钉死这一点：

```cpp
check(gz != df, "gzip 和 deflate 的输出不同（没被当成同一个）");
check((unsigned char)gz[0] == 0x1f && (unsigned char)gz[1] == 0x8b,
      "gzip 有正确的魔数");
```

### 7. 过度设计的审查结果（**这些都保留**）

审了一遍容易被误删的「看起来很重」的机制，结论是**都有正当理由**：

| 机制 | 为什么不是过度设计 |
|---|---|
| `ConnectionPool` 的 `thread_local` 缓存 | uSockets 的 loop 不是线程安全的，**每个线程必须一个 Client**。缓存存 `weak_ptr` 是为了「池销毁 = Client 析构 = fd 全部释放」，用 `shared_ptr` 会泄漏到线程结束 |
| `AccessLogWriter` 的每线程缓冲 + 弱引用索引 | 高并发下写日志会抢锁。弱引用 + `thread_local` 唯一强引用 = 线程退出即析构，**死线程条目不会涨** |
| 三个限流器实现（TokenBucket / FixedWindow / SlidingWindow） | 语义确实不同（平滑 / 固定窗口 / 精确滑动窗口），三个都在用也在测 |
| `mws_client.hpp` 的 `parse_content_length()` / `response_has_no_body()` | 上一轮刚抽出来的，流式 / 缓冲两条路径共用 |
| `reserve()` 的容量预估 | 只是「少几次 realloc」，没有引入额外的数据结构 |

**结论**：这几处「重」是真的重，不是冗余。冗余的那部分（1~6）已经清掉了。

### 最终数据

| 指标 | 本轮起点 | 现在 |
|---|---|---|
| 6 行粒度的跨文件重复块 | **1** 组（HTTP/WS 头部解析） | **0** |
| 头部解析实现 | **2** 份（规则还不一致） | **1** 份共享迭代器 |
| `MsgType -> OpCode` 转换 | 手写 **5** 遍 | **1** 个函数 |
| 压缩中间件收尾逻辑 | 抄 **2** 遍 | **1** 个 `apply_compression()` |
| `fixed_encoding` 的 `opts.level` | **被忽略** | 生效 |
| 死代码（成员 / 函数） | **5** 处 | **0** |
| 薄包装函数 | 2 个（纯别名） | **0** |
| 目录页标题转义次数 | **2** | **1** |

### 验证

- 干净重建 **0 error**
- **30 个测试二进制全部通过**（0 失败），共 **1237 个断言**
  - `tests/http_test.cpp` 从 85 → **116 个断言**
    （新增 `HeaderBlock` 回归：正常 / 大小写 / OWS / 畸形行 / 裸 LF /
      空输入 / 末尾无 CRLF / 值里带冒号）
  - `tests/compress_test.cpp` 从 88 → **107 个断言**
    （新增 `encode(enc, level)` 往返 + gzip/deflate 格式区分）
  - 其余 28 个测试二进制断言数不变，**全部回归通过**
- 发布产物（单头文件 + 单静态库）重新构建通过
  - 单头文件 18668 行 / 799 KB
  - 单静态库 2870 KB

## 四·十六、API 家族补齐 + 易用性专项 ✅

这一轮**不改运行时行为**，只补齐 API 家族、消除易踩的坑、统一两端口径。

### 1. `ConnectionPool` 补全转发方法

池里**缺**几个 `Client` 上有的方法 —— 用池的代码只能绕开池，
或者自己手写一遍转发。现在池**完整转发**：

| 方法 | 以前 | 现在 |
|---|---|---|
| `options()` | ❌ 没有 | ✅ |
| `connect()` | ❌ 没有 | ✅ |
| `trace()` | ❌ 没有 | ✅ |
| `post_form()` | ❌ 没有 | ✅ |
| `post_multipart()` | ❌ 没有 | ✅ |
| `stream_request()` | ❌ 没有（只能 GET 流式） | ✅ |

### 2. `Client::request()` 的参数顺序歧义 —— 已消除

**这是本轮最重要的 bug 修复。**

以前 `Client` 上有**两个** `request()` 重载，参数顺序**相反**：

```cpp
// 公开的那个
request(method, path, body, headers, content_type, auth);

// 内部的那个（private）
request(method, path, body, headers, auth, content_type)
```

两个只靠参数类型区分。写下面这种代码 ——

```cpp
cli.request("GET", "/x", "", {}, "application/json");
```

—— `content_type` 会被**隐式转换成 `AuthInfo`**，
**编译通过**，但语义完全错了（Content-Type 没设，认证信息错了）。

> 根因：`std::string` 和 `AuthInfo` 之间恰好存在一个**不显眼的转换**，
> 所以重载决议选中了「参数顺序相反」那个，编译器一声不吭。

现在内部那个改名成 `request_impl`（私有），**只剩一个 `request()`**：

```cpp
// 唯一公开的 request()，content_type 在 auth 前面
cli.request(method, path, body, headers, content_type, auth);
```

所有内部调用点（`get` / `post` / `put` / `patch` / `del` / `head` /
`options`）同步改成调 `request_impl`，语义不变。

### 3. 流式路由支持路由元数据 / 切面

以前 `stream_post` 等**不接受尾参** —— 加不了 `.tag()` / `.summary()`，
也不支持切面。现在和普通路由完全一致：

```cpp
srv.stream_post("/upload", handler,
                mws::RouteBuilder("POST", "/upload")
                    .tag("files")
                    .summary("上传文件"));
```

实现方式和普通路由**完全相同**（`attach_aspect` → `record_meta` →
`attach_meta` 的顺序），没有另起一套。

另外**分组里也能用**流式路由了（前缀自动拼上）：

```cpp
auto api = srv.group("/api/v1");
api.stream_post("/upload", handler);   // -> /api/v1/upload
api.stream_post("/upload", handler,
                mws::RouteBuilder("POST", "/api/v1/upload").tag("files"));
```

### 4. WebSocket 服务端支持 `MsgType`

以前服务端 `on_message` 第三个参数是 `bool is_text`，
而**客户端**用的是 `MsgType` —— 两套词汇，容易记混。
现在服务端多了一个 `on_message_typed`：

```cpp
ws.route("/ws", {
    .on_message_typed = [](auto& c, std::string_view msg, mws::ws::MsgType type) {
        if (type == mws::ws::MsgType::binary) { /* ... */ }
    },
});
```

`on_message`（bool）**保留** —— 完全向后兼容。
两个可以同时设，都会调用（`on_message` 先）。
内部直接复用上一轮抽出来的 `to_msg_type(uWS::OpCode)`。

### 5. `JsonValue` 类型化访问器

`JsonValue` 的字段是 public 的。直接读 `v.number` 的话，
类型不对会**静默**读到错的值（字符串 JSON 里塞了 `"number"`，
读到的是 `0.0`，根本看不出来）。

现在有一组类型化访问器，**类型不匹配返回 `nullopt`**：

```cpp
auto n = dom.as_number();              // optional<double>
auto s = dom.as_string();              // optional<string_view>
auto b = dom.as_bool();                // optional<bool>
double n2 = dom.as_number(0.0);        // 带默认值
std::string_view s2 = dom.as_string("default");
const auto& arr = dom.as_array();      // 类型不对 -> 空容器
const auto& obj = dom.as_object();     // 类型不对 -> 空容器
```

另外补了 `is_bool()` / `is_number()` / `is_string()` / `is_array()` /
`is_object()`（原来只有 `is_null()`），以及 `at_path("a.b.c")` ——
按点号路径取值，找不到返回 `nullptr`（不抛异常）。

### 6. `Client` 补 `connect()` / `trace()`

```cpp
cli.connect("/host:443");   // CONNECT —— 建隧道（配合 proxy()）
cli.trace("/x");            // TRACE —— 诊断用
```

池里也同步转发。

### 7. `url::` 的文档补齐（空格到底怎么表示）

`%20` 和 `+` **不是互逆的** —— 这是最容易踩的坑之一，
以前只在 `parse_query` 的注释里提了一句。

现在在 `mws_url.hpp` 文件头写清楚了：

| 场景 | `plus_as_space` | 原因 |
|---|---|---|
| 解析 query string (`?a=b`) | `false`（默认） | query 里 `+` 是字面加号 |
| 解析 form-urlencoded body | `true` | form 约定 `+` = 空格 |
| 解析 URL path | `false`（默认） | path 里 `+` 是字面加号 |

README 也补了一节 [7.6·二 URL 编解码](README.md#76二url-编解码-mwsurl) ——
以前 `mws::url` 在 README 里**完全没有出现**。

### 8. `Res::file()` —— 已存在，无需新增

评估过 C3（`Res::send_file`）—— 结论是**已经有了**，而且更完整：

- `res.file(path)` —— 完整文件
- `res.file(path, offset, length)` —— 指定区间
- 自动支持 Range（206 + Content-Range）/ 不可满足（416）/ ETag 命中（304）
- 自动按扩展名判 MIME
- HEAD 请求只发头（`Content-Length` 一致）
- 64KB 分块读，**不把整个文件读进内存**

所以 C3 **不需要动**。

### 最终数据

| 指标 | 本轮起点 | 现在 |
|---|---|---|
| `ConnectionPool` 缺失的转发方法 | **6** 个 | **0** |
| `Client::request()` 公开重载数 | **2**（顺序相反） | **1** |
| 流式路由支持元数据 / 切面 | ❌ | ✅ |
| `RouteGroup` 支持流式路由 | ❌ | ✅ |
| 服务端消息类型口径 | `bool`（和客户端不一致） | `MsgType`（统一） |
| `JsonValue` 类型化访问器 | **0** | **10** 个 + `at_path()` |
| `Client` 缺少的 HTTP 方法 | `CONNECT` / `TRACE` | 已补 |
| README 里的 `mws::url` 说明 | **完全没有** | 一整节 |
| `Res::file()` | 已实现 | 不变 |

### 验证

- 干净重建 **0 error**
- **30 个测试二进制全部通过**（0 失败），共 **1237 个断言**
  （断言数不变 —— 这一轮没加测试）
- 发布产物（单头文件 + 单静态库）重新构建通过
  - 合并后的单头文件编译冒烟测试 + 运行冒烟测试全部通过
  - 单头文件 830175 字节
  - 单静态库 2939132 字节
