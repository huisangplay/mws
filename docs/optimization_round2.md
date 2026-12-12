# mws 库全面优化清单（第二轮审计）

> **⚠️ 历史文档说明**：本文记录的是第二轮审计时的**当时状态**。
> 其中 A1（`keep_alive_timeout` 死配置）、A2（`auto_expect_continue` 死配置）、
> B4（客户端重试固定 1ms）等条目**已在后续提交中修复**（`322d02e` 等），
> 正文保留原样作为改进记录；文末「31 个自动化测试」也是当时的数量，
> 当前测试集已扩到 58 项。

> 审计范围：`include/mws/*.hpp`（17 个头文件，共 ~700KB / 18k 行）、`vendor/uWebSockets`、`vendor/uSockets`
> 已完成：P0（安全/正确性）、P1 主要性能项（压缩上下文池化、Accept-Encoding 快速解析、JSON `from_chars`、路由段提升）
> 本轮列出**剩余**可优化项，按优先级排序。

---

## P0 — 安全 / 正确性（建议必做）

### A0. `Server::stop()` 无法终止 `run()` —— 优雅停机完全失效 ⚠️⚠️ **已修复**
**严重性**：最高。这是**功能性 bug**，不是优化项 —— 任何用户写 `srv.stop(); th.join();` 都会永久挂死。

**根因**
- `Server::run()` 调 `app_->run()` → `uWS::Loop::run()` → `us_loop_run()`。
- 在 **Windows（libuv 后端）**，`us_loop_run` 的实现是：
  ```c
  void us_loop_run(struct us_loop_t *loop) {
      us_loop_integrate(loop);
      uv_run(loop->uv_loop, UV_RUN_DEFAULT);   // ← 永不返回
  }
  ```
- `uv_run(UV_RUN_DEFAULT)` 只在收到 `uv_stop()` 或**所有被引用的 handle 全部关闭**时才退出。
  uSockets 的 libuv 后端只 `uv_unref` 了 `sweep_timer` / `wakeup_async`；监听 socket 的 `uv_poll_t` 是**被引用**的。
- `Server::stop()` 调 `app_->close()` → `us_socket_context_close()` → 关掉所有 socket（含 listen socket），
  但 **libuv 的 `uv_close()` 是延迟的**，且没有任何地方调 `uv_stop()` —— 于是 `uv_run` 一直等下去。

**对比**：epoll/kqueue 后端（Linux/macOS）的 `us_loop_run` 有 `while (loop->num_polls)` 判断，
所有 poll 关掉就正常退出。所以**这个 bug 只在 Windows 上暴露**。

**影响**
- `srv.stop(); th.join();` → 永久挂死（实测 `router_test` 就是这么挂的）。
- `mws_signal.hpp` 文档里写的「Ctrl+C 走 `on_shutdown` → `srv.stop()`」→ 进程退不出去。
- `mws::signal` 模块的所有优雅退出用法都失效。

**修复**（已实施）
- `Server::run()` / `run_multi()` 改用 `run_loop()`：不再调 `app_->run()`，
  改成自己 pump 事件循环：
  ```cpp
  while (!stop_requested_.load(std::memory_order_acquire)) {
      us_loop_pump(raw);                       // uv_run(UV_RUN_NOWAIT)，跑一轮就返回
      std::this_thread::sleep_for(1ms);        // 防止空转烧 CPU
  }
  ```
- `Server::stop()`：先 `stop_requested_.store(true)`，再关 app + `us_wakeup_loop()` 唤醒。
- `us_loop_pump` 在静态库里存在但公开头文件没声明 → 在 `mws.hpp` 补了 `extern "C"` 声明。

**代价**：每轮多一次原子读 + 一次 `uv_run(NOWAIT)`（一次 select）。
唤醒延迟从「poll 返回即处理」变成「最多 1ms」。对 HTTP 服务器完全够用。

**回归测试**：`tests/shutdown_test.cpp`（6 项断言，覆盖 stop 后 run 返回 / 跨线程 stop / 幂等 / 端口释放）。

---

### A1. `keep_alive_timeout` 是死配置：服务端实际不限制 keep-alive 空闲时间 ⚠️
**现状**
- `Server::keep_alive_timeout(int seconds)`（mws.hpp:3083）只是赋值给 `keep_alive_timeout_`（mws.hpp:4577），**全库无任何读取点**。
- 根因在 vendor：uWS 的 `HttpContext.h:160` 在每个请求解析完后调用 `us_socket_timeout(SSL, s, 0)`，即**完全关闭**该 socket 的空闲超时，然后无限期等下一个请求。
- `HTTP_IDLE_TIMEOUT_S = 10` 只作用于「刚连接还没发请求」和「正在收 body」两个阶段。

**风险**：典型的 Slowloris / 连接耗尽攻击 —— 攻击者开一批 TCP 连接，发一个完整合法请求头，然后挂住不放，服务器会一直保留这些 socket 不回收（`max_body_` 之类的限制完全无效，因为 body 已经收完了）。

**方案**
- 在 mws 侧补一个「响应写完后重新设置 socket 超时」的钩子，而不是改 vendor：
  - 用 `uWS::App::getNativeHandle()` 拿不到 socket，需要在响应完成时拿到 `us_socket_t*`。
  - 现实可行的做法：**在 `Res::finalize()` / `send_raw()` 之后，通过 `res->getUserData()`/扩展数据把 socket 指针带出来**，再调 `us_socket_timeout(0, sock, keep_alive_timeout_)`。
  - uWS 的 `HttpResponse` 有 `getSocket()` 之类的接口吗 → 需要确认 `HttpResponse.h` 里能否拿到 `us_socket_t*`。
- 备选（更简单、侵入更小）：在 `Server::run()` 之前，用 `uWS::App` 的 `httpContext` + 自定义 `us_socket_context_on_timeout` 补一个「响应完成后重置超时」的钩子。

**验收**：开一个连接发完请求后不发第二个请求，N 秒后应被服务器断开。

---

### A2. `auto_expect_continue` 是死配置：`Expect: 100-continue` 永远被 uWS 自动应答 ⚠️
**现状**
- `Server::auto_expect_continue(bool)`（mws.hpp:3189）赋值给 `auto_expect_continue_`（mws.hpp:4593），**全库无任何读取点**。
- `inject_request_headers()`（mws.hpp:4180）只把「本次请求带没带 Expect」记到 `res.set_expect_continue(has_expect)`。
- 真正的 100-continue 应答由 uWS 内部自动完成（`HttpContext.h`），mws 无法拦截。

**风险**：文档承诺「可以在收 body 前拒绝（417）」，但**用户 handler 返回 417 时 body 已经被 uWS 应答了 100-continue**，客户端会继续上传大 body —— 正是这个功能想避免的带宽浪费。功能名不副实。

**方案**
- 方案 1（推荐）：把 `auto_expect_continue_` 的语义改为「是否**主动**发 100-continue」，由 mws 用 `res->writeContinue()`（`HttpResponse.h:407`）自己控制：
  - `auto_expect_continue(false)` → 不自动发，handler 可以先回 417。
  - `auto_expect_continue(true)`（默认）→ 在 `expect_handler_` 返回 true 后立即 `writeContinue()`。
- 需要绕开 uWS 的自动应答 → 可能要改 vendor 一行（`HttpContext.h` 里 `writeContinue` 的触发点），或用 `Expect` 头过滤。
- 方案 2（最小改动）：把该 setter 标注 `[[deprecated]]` + 在文档里写明「当前不生效」，避免误导。

**验收**：设 `auto_expect_continue(false)` + handler 回 417，客户端应收到 417 而不是 `100 Continue`。

---

### A3. `apply_meta` 的路径校验是静默失效的死代码
**现状**（mws.hpp:3469）
```cpp
void apply_meta(const RouteBuilder& meta, const std::string& path) {
    if (route_meta_.empty()) return;
    RouteMeta& m = route_meta_.back();
    if (!path.empty() && m.path != path) return;   // ← 永远不成立
```
**问题**：调用点（mws.hpp:3679）传入的就是 `route_meta_.back().path` 本身，所以 `m.path != path` **恒为 false**，这个守卫形同虚设。真正的意图是「确认 apply_meta 作用在刚登记的那条路由上」，但 `route_meta_.back()` 就是那条路由，校验没有意义。
**方案**：删掉这个恒假分支，或改成真校验（比对 `RouteEntry*` 指针）。

---

## P1 — 性能

### B1. WebSocket 客户端状态标志存在数据竞争（UB）⚠️
**现状**（`mws_ws_client.hpp:1402-1405`）
```cpp
bool connected_ = false;
bool handshake_done_ = false;
bool closed_ = false;
bool failed_ = false;
```
这些标志被**两个线程**访问：
- **uWS 网络线程**：`mws_ws_client.hpp:1121`（`c->connected_ = true`）、`:1191`（`c->handshake_done_ = true`）、`:1341`/`:1368`（`slot->cli->closed_ = true`）
- **用户线程**：`:439`（`while (!connected_ && !failed_)`）、`:457`、`:552`、`:599-602`（`connected()` / `closed()` / `failed()`）、`:941`

普通 `bool` 的并发读写是 **undefined behavior**，在 x86 上通常"看起来能工作"，但编译器可以把标志**缓存在寄存器里**（因为没有 atomic 的 acquire/release 语义），导致用户线程永远看不到网络线程的更新 → 握手死等 / `connected()` 永远返回 false。

**方案**
- 全部改成 `std::atomic<bool>`（relaxed 用于纯标志，acquire/release 用于有配对数据的场景）。
- `connected_` / `handshake_done_` 用 `store(true, release)` + `load(acquire)`，确保前面写入的数据可见。
- `closed_` / `failed_` 用 relaxed 即可（纯标志）。

**验收**：加一个多线程压测用例（用户线程 `connect()`，同时网络线程握手），开 TSAN 跑。

---

### B2. `Res::header()` setter 是 O(n) 线性扫描
**现状**（mws.hpp:1530）
```cpp
for (size_t i = 0; i < headers_.size(); ++i) {
    if (detail::iequals(headers_[i].first, key)) { ... }
}
```
每设置一个响应头都要线性扫一遍已有头 + 大小写不敏感比较。典型响应 10-15 个头 → 设置第 15 个头要比较 15 次。
**方案**
- `headers_` 的 key 已经在 `owned_headers_` 里存了**原始大小写**，比较要大小写不敏感 → 可以把 key 统一小写化后存一份，做 O(1) hash 查找。
- 或者：加一个 `std::unordered_map<std::string, size_t>`（小写 key → index）作为索引，`header()` setter 走索引，`add_header()` 才走线性扫描（因为它要允许重复）。
- 注意 `reindex_headers()`（移动后重整 view）需要同步重建索引。

**收益**：中等（响应头多的场景）。

---

### B3. `JsonValue::find()` 是 O(n) 线性扫描，大对象退化
**现状**（mws_json.hpp:697）
```cpp
const JsonValue* find(std::string_view key) const {
    if (type != Type::Object) return nullptr;
    for (auto& [k, v] : object) {
        if (k == key) return &v;
    }
    return nullptr;
}
```
`object` 是 `std::vector<std::pair<std::string, JsonValue>>`（保序设计，好）。但 100+ key 的大 JSON 对象，每次 `find()` 都是 O(n) 字符串比较。

**方案（保序 + 自适应索引）**
- 保持 `object` vector 不动（顺序语义不变）。
- 在 `JsonValue` 里加一个**惰性构建**的索引：首次 `find()` 时若 `object.size() > 16`，构建 `std::unordered_map<std::string_view, size_t>`（指向 vector 下标）。
- 索引 invalidated 的时机：任何 `operator[]` 插入 / `push_back` / `erase`。
- 因为 `JsonValue` 是可拷贝的，索引需要正确实现拷贝/移动语义 → 用 `shared_ptr` 或 `unique_ptr` 懒分配，避免拷贝开销。

**收益**：大 JSON 配置/响应的查找从 O(n) → O(1)。

---

### B4. `mws_client` 的连接重试用 `sleep_for(1ms)` 轮询
**现状**（mws_client.hpp:2672）
```cpp
std::this_thread::sleep_for(std::chrono::milliseconds(1));
```
**问题**：1ms 粒度在高并发下会浪费大量 CPU 空转，且在高延迟网络下重试退避不够。
**方案**：改成指数退避（1ms → 2ms → 4ms ... 上限 50ms）+ 抖动（jitter），避免惊群。

---

### B5. `mws_client` 客户端 socket 只有一个 uSockets 事件循环线程，但连接超时靠 `us_socket_timeout` 粗粒度
**现状**（mws_client.hpp:2600, 2801）
```cpp
us_socket_timeout(0, sock, (unsigned int)st_sec);
...
us_socket_context_on_timeout(0, loop_ctx_, on_socket_timeout);
```
uSockets 的超时粒度是 4 秒（`LIBUS_TIMEOUT_GRANULARITY`），所以 `timeout_ = 1` 秒实际会等 4 秒。
**方案**：保留 uSockets 超时做粗粒度兜底，同时用「墙钟 deadline 检查」做精确控制（上轮已经给 connect 加了 `connect_deadline`，可以推广到读超时）。

---

## P2 — API / 质量

### C1. `Res::header()` getter/setter 重载歧义
`Res` 同时有 `std::string_view header(std::string_view) const`（mws.hpp:1856，getter）和 `Res& header(std::string_view, std::string_view)`（mws.hpp:1517，setter）。
- `res.header("x")` → getter，`res.header("x", "y")` → setter。靠参数个数区分，勉强能读懂但容易误用。
- 更危险的是 `header("x", "y")` 里的 `"y"` 是 `const char*` → 隐式转 `string_view`，**临时对象生命周期**由 `owned_headers_` 兜住了，OK。
**方案**：setter 改名 `set_header()`（保留 `header()` 作为兼容别名 + `[[deprecated]]`），或 getter 改名 `get_header()`。

---

### C2. 热路径函数缺 `[[nodiscard]]` / `noexcept`
大量返回 `bool` / 指针 / `optional` 的函数没有标 `[[nodiscard]]`，调用方忽略返回值不会报警。
- 例：`Res::has_header()`、`JsonValue::find()`、`RouteMatcher::match()`、`detail::lower_key()`。
**方案**：批量加 `[[nodiscard]]`（对返回错误码/指针的），`noexcept`（对纯查询的）。

---

### C3. `mws.hpp` 单文件 4766 行 / 193KB，头文件解析慢
**方案**（架构级）
- 拆分成 `mws/mws_core.hpp`（Req/Res/Server）、`mws/mws_route.hpp`、`mws/mws_middleware.hpp` 等，用一个 umbrella `mws.hpp` 聚合。
- 或者提供预编译头（PCH）目标。
**收益**：编译时间（对下游用户而言）。

---

## P3 — 架构

### D1. `mws` 的 `Server` 用了 `std::function` 做 handler，链式中间件每次请求有间接调用
`MoveOnlyFn` 已经存在（mws.hpp:85）且被 `ThreadPool` 用了，但路由 handler / 中间件链仍是 `std::function` → 每次请求的 handler 调用有一次 `std::function` 的类型擦除间接跳转 + 可能的小对象堆分配。
**方案**：把 `RouteEntry::handler` / `aspects` 换成 `MoveOnlyFn`，并在编译期把中间件链**拍平成一个可调用对象**（用 `std::function` 的 in-place 技巧或生成嵌套 lambda）。

### D2. `Server::run()` 是单线程事件循环，但 `Res::async()` 会把响应交给线程池
`Res` 对象（持有 `uWS::HttpResponse*`）跨线程使用，需要检查 `finalize()` 的线程安全。目前 `Res::async` 里做了 `detached_` 处理，但 `Res` 本身没有任何 mutex/atomic 保护 —— 如果用户同时在 handler 线程和 pool 线程调用 `res.text()`，会竞争。

---

## 建议实施顺序

| 顺序 | 项 | 理由 |
|---|---|---|
| ✅ **已完成** | **A0 `Server::stop()` 无法终止 `run()`** | 功能性 bug，优雅停机全失效，已修复 + 回归测试 |
| 1 | **B1** WS 客户端原子标志 | UB，风险最高，改动最小 |
| 2 | **A1** keep-alive 超时 | 真实的安全漏洞 |
| 3 | **A2** auto_expect_continue | 死配置 + 功能名不副实 |
| 4 | **A3** apply_meta 死代码 | 一行删除 |
| 5 | **B2** Res::header 索引 | 性能，改动可控 |
| 6 | **B3** JSON find 自适应索引 | 性能，改动可控 |
| 7 | **C2** `[[nodiscard]]` / `noexcept` | 质量，低风险 |
| 8 | **C1** header API 重命名 | 需要评估兼容性 |
| 9 | **B4** 客户端退避 | 小改动 |
| 10 | **C3 / D1 / D2** | 架构级，收益大但风险高 |

---

## 附：测试现状

- **31 个自动化测试全部通过**（`router_test` 之前因 A0 挂死，现已修复）。
- 8 个**手工交互式**测试（主线程直接 `run()`，需浏览器访问）：`audit_test` / `feature_test` /
  `logging_test` / `m5_test` / `ratelimit_test` / `stream_test` / `ws_test`。
- `cmake --build build --target release` 冒烟测试通过（单头文件 + 单静态库产物正常）。
