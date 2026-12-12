# mws 库全面优化清单（第三轮：深挖审计）

> **⚠️ 历史文档说明**：本文是第三轮审计记录。其中 E7（客户端重试固定 1ms）、
> 表格里的 A2（`auto_expect_continue` 死配置）等条目**已在后续提交中修复**，
> 正文保留原样作为改进记录。

> 审计方式：对 17 个头文件做**模式扫描**（UB / 竞态 / 越界 / 分配 / 复杂度），
> 逐个深入验证，不只看表层。
> 覆盖：`mws.hpp`(4844行) `mws_client.hpp`(3187行) `mws_json.hpp`(1984行)
> `mws_ws_client.hpp`(1449行) `mws_middleware.hpp`(1213行) `mws_validate.hpp`(948行)
> `mws_compress.hpp` `mws_multipart.hpp` `mws_sse.hpp` `mws_ws.hpp` `mws_http.hpp`
> `mws_router.hpp` `mws_str.hpp` `mws_stream.hpp` `mws_url.hpp` `mws_signal.hpp` `mws_logging.hpp`

前两轮已完成：A0（stop() 失效）· 压缩上下文池化 · Accept-Encoding 快速解析 · JSON `from_chars` ·
路由段提升 · 解压炸弹防护 · AbortState 原子化 · SSE Hub 原子性 · 客户端双超时架构。

---

## 🔴 P0 — 本轮新发现

### E1. `mws_validate.hpp:418` `format_bound()` —— 未检查的 `double` → `long long` 转换 = UB ⚠️
```cpp
static std::string format_bound(double v) {
    if (v == static_cast<long long>(v)) {        // ← 转换先执行！
        return std::to_string(static_cast<long long>(v));
    }
    return std::to_string(v);
}
```
**问题**：`v == static_cast<long long>(v)` 会**先执行转换**。如果 `v` 是 `inf` / `1e300` /
超出 `long long` 范围，这个转换本身就是 **undefined behavior**（C++ 标准 [conv.fpint]/1）。

**对比**：上一轮的修复在 `mws_json.hpp:959` 正确地加了守卫：
```cpp
constexpr double kMin = -9.2233720368547758e18;
constexpr double kMax =  9.2233720368547758e18;
if (std::isfinite(v->number) && v->number >= kMin && v->number <= kMax && ...)
```
但 `mws_validate.hpp` 和 `mws_json.hpp:1004` **漏掉了**。

**触发路径**：`format_bound()` 被数字类型的校验规则调用，用户写 `rule.number(1e300, 1e301)`
或用 `inf` 做边界 → 校验时 UB（可能在 x86 上表现为 INT64_MIN 之类的垃圾值，触发错误的校验结果）。

**方案**：抽一个公共 helper，三处共用：
```cpp
// mws_json.hpp
inline bool double_to_ll(double v, long long& out) noexcept {
    if (!std::isfinite(v)) return false;
    constexpr double kMin = -9.2233720368547758e18;
    constexpr double kMax =  9.2233720368547758e18;
    if (v < kMin || v > kMax) return false;
    out = static_cast<long long>(v);
    return true;
}
```

**涉及位置**：
- `mws_validate.hpp:418` `format_bound()` —— ❌ 无守卫
- `mws_json.hpp:1004` `to_result<R>(std::string)` 的 Number 分支 —— ❌ 无守卫
- `mws_json.hpp:963` —— ✅ 已有守卫
- `mws_json.hpp:1126` —— ✅ 已有守卫

---

### E2. `mws_client.hpp:2554` `ConnState` 在异常路径泄漏
```cpp
ConnState* st = new ConnState();      // ← 裸 new
st->body_limit = body_limit_;
st->request = std::move(req);         // ← std::string 移动，理论上不抛
...
slot->st = st;
...
// 中间有 us_socket_write / std::string 拼接 等可能抛异常的操作
...
delete st;                            // ← 唯一释放点
```
**问题**：从 `new` 到 `delete` 之间有 **200+ 行**代码，包含 `std::string` 拼接、`std::map` 插入、
`std::function` 拷贝等**可能抛 `std::bad_alloc` / `std::length_error`** 的操作。
任何一处抛出 → `st` 泄漏（同时 socket 也泄漏，因为 `slot->st` 还没被接管）。

**方案**：改用 `std::unique_ptr<ConnState>` 持有，直到成功交给 socket：
```cpp
auto st = std::make_unique<ConnState>();
...
slot->st = st.release();   // 交给 socket 接管
```
（异常时 unique_ptr 自动释放，socket 由 uSockets 的 close 回调清理。）

---

### E3. WS 客户端状态标志数据竞争（第一轮 B1，本轮再次确认）
`mws_ws_client.hpp:1402-1405` 的 `bool connected_ / handshake_done_ / closed_ / failed_`
被两个线程并发读写 —— **undefined behavior**。

| 线程 | 位置 |
|---|---|
| uWS 网络线程 | `:1121` `c->connected_ = true`、`:1191` `c->handshake_done_ = true`、`:1341`/`:1368` `closed_ = true` |
| 用户线程 | `:439` `while (!connected_ && !failed_)`、`:457`、`:552`、`:599-602` `connected()/closed()/failed()`、`:941` |

**实际危害**：编译器允许把普通 `bool` 缓存在寄存器里（没有 atomic 的 acquire/release 语义）。
用户线程可能**永远看不到**网络线程的更新 → `connect()` 握手死等（直到超时）或 `connected()` 永远返回 false。

**方案**：`std::atomic<bool>` + release/acquire 配对。

---

## 🟡 P1 — 性能（新发现）

### E4. 限流器热路径：全局 mutex + 每请求堆分配 ⚠️
`mws_middleware.hpp` 三个限流器都是同样的模式：
```cpp
// :784 (TokenBucket)   :874 (FixedWindow)   :951 (SlidingWindow)
auto& b = counters_[std::string(key)];   // ← 每请求构造一个临时 std::string
```
外加 `std::lock_guard<std::mutex> lk(mtx_)` 保护**单个全局 map**。

**问题**：
1. `std::string(key)` —— 每请求一次堆分配（key 来自 IP，SSO 场景下 key 可能很长）。
2. 全局 mutex —— 高并发下所有请求**串行化**。1000 QPS 就成了瓶颈。
3. `unordered_map` 在锁内做哈希 + 可能的 rehash。

**方案**（分两步，风险递增）：
- **低风险**：把 `std::string(key)` 换成 `std::string` 复用（`try_emplace` + 传 `std::string_view`，
  C++17 的 `unordered_map` 不支持 heterogeneous lookup 除非用透明哈希；
  简单做法是 `auto it = map.find(key); if (it == end) it = map.try_emplace(std::string(key)).first;`）
  —— 命中时不分配。
- **高收益**：改 `std::sharded_map` 风格 —— 按 key 哈希分 N 个 shard（N = 16），
  每 shard 一把锁 → 并行度提升 16x。
- **更高收益**：加「每 IP 计数器」用 `std::atomic` 数组（token bucket 的经典做法），
  完全无锁。

**收益**：限流场景下吞吐可能提升 5-15x。

---

### E5. `Res::header()` setter O(n) 线性扫描（第一轮 B2）
```cpp
// mws.hpp:1530
for (size_t i = 0; i < headers_.size(); ++i) {
    if (detail::iequals(headers_[i].first, key)) { ... }
}
```
每个响应头都要扫一遍已有头 + 大小写不敏感比较。典型响应 12-15 个头 → O(n²) 总代价。

**方案**：加 `std::unordered_map<std::string, size_t>` 索引（小写 key → `owned_headers_` 下标）。
`header()` 走索引 O(1)，`add_header()` 保持线性扫描（它允许重复）。
`reindex_headers()`（移动后）需要同步重建索引。

---

### E6. `JsonValue::find()` O(n) 线性扫描（第一轮 B3）
`mws_json.hpp:697` —— `object` 是保序 vector（设计正确），但查找是线性的。
大 JSON（100+ key）每次查找 O(n) 次字符串比较。

**方案**：保序 + **惰性自适应索引**：`object.size() > 16` 时首次 `find()` 构建
`unordered_map<string_view, size_t>`，插入/删除时失效重建。

---

### E7. 客户端重试固定 `sleep_for(1ms)` 轮询（第一轮 B4）
`mws_client.hpp:2672` —— 固定 1ms 粒度，高并发下空转，且高延迟网络下退避不足。

**方案**：指数退避（1→2→4→...→50ms 上限）+ 抖动。

---

### E8. `Server::dispatch` 每请求 `make_shared<Ctx>` + `Ctx` 体积
`mws.hpp:4131` —— 每个请求一次 `make_shared<Ctx>`（含 `Req` + `Res` 两个大对象）。
`Res` 里有 `headers_` / `owned_headers_` 两个 vector + 若干 string → `Ctx` 可能有几百字节。

**方案**：
- `Ctx` 本身已经在 `shared_ptr` 里，`Res`/`Req` 是**值成员** → 一次分配装下所有。
- 可以改成 **线程池 + 对象池**：用 `std::pmr::monotonic_buffer_resource` 或固定大小的
  freelist 复用 `Ctx`。
- 收益中等，但这是**每个请求**都走的路径。

---

## 🟢 P2 — API / 质量（新发现）

### E9. `Res::header()` getter/setter 重载歧义（第一轮 C1）
`Res` 同时有 `string_view header(string_view) const`（getter）和 `Res& header(string_view, string_view)`（setter）。
靠参数个数区分 —— 能用但容易误读。

**方案**：setter 改名 `set_header()`，保留 `header()` 作为兼容别名（可标 `[[deprecated]]`）。

### E10. 热路径函数缺 `[[nodiscard]]` / `noexcept`
返回 `bool` / 指针 / `optional` 的函数没有标注，忽略返回值不会报警。
- `Res::has_header()`、`JsonValue::find()`、`RouteMatcher::match()`、
  `detail::lower_key()`、`mws::client::Client::get()` 等。

**方案**：批量加 `[[nodiscard]]`（错误码/指针/可选值返回），纯查询加 `noexcept`。

### E11. `mws.hpp` 单文件 4844 行 / 193KB，头文件解析慢
**方案**：拆成 `mws_core.hpp` / `mws_route.hpp` / `mws_middleware.hpp` + umbrella `mws.hpp`，
或提供 PCH 目标。收益在**下游用户的编译时间**。

---

## 🔵 P3 — 架构（新发现）

### E12. `std::function` handler 链 —— 已有 `MoveOnlyFn` 却没用
`MoveOnlyFn`（mws.hpp:85）已经实现好并被 `ThreadPool` 使用，
但路由 handler 和中间件链仍是 `std::function` → 每次请求一次类型擦除间接调用
+ 小对象可能堆分配。

**方案**：换 `MoveOnlyFn` + 编译期把中间件链拍平成嵌套 lambda。

### E13. `Res` 跨线程访问无保护
`Res::async()` 把响应交给线程池，但 `Res` 的 body / status / headers 字段没有 mutex/atomic。
如果 handler 线程和 pool 线程同时调 `res.text()` → 竞态。
（`aborted` 用了 atomic，但数据本身没有。）

**方案**：`Res` 加 `std::mutex`，或明确文档化「detach 后只能由一个线程写」+ 加断言。

---

## 实施建议顺序

| 顺序 | 项 | 类型 | 收益/风险 |
|---|---|---|---|
| 1 | **E1** `double`→`long long` UB | 正确性 | 3 处改动，必做 |
| 2 | **E3** WS 客户端 atomic | 正确性 | 4 个字段，必做 |
| 3 | **E2** ConnState 泄漏 | 正确性 | unique_ptr，低风险 |
| 4 | **A1** keep-alive 超时 | 安全 | 真实 Slowloris |
| 5 | **A2** auto_expect_continue | 死配置 | 功能名不副实 |
| 6 | **A3** apply_meta 死守卫 | 死代码 | 一行 |
| 7 | **E5** Res::header 索引 | 性能 | 中等 |
| 8 | **E6** JSON find 索引 | 性能 | 中等 |
| 9 | **E4** 限流器分片 | 性能 | 高（限流场景 5-15x） |
| 10 | **E7** 客户端退避 | 性能 | 小 |
| 11 | **E9/E10/E11** | 质量 | 低风险 |
| 12 | **E12/E13/E8** | 架构 | 收益大，风险高 |
