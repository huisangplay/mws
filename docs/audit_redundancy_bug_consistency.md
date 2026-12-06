# 冗余 / Bug / 不一致项 审计报告

> 日期：2026-12-06
> 范围：`include/mws/*.hpp` + `include/logger.hpp`
> 方法：工具化扫描（重复块检测、重载歧义检测、内存安全模式扫描）
>       + 人工逐项复核

---

## 一、Bug（已修复）

### 1. JsonValue 代理会静默销毁数据 —— 严重

**位置**：`include/mws/mws_json.hpp`（`ArrayProxy` / `ObjectProxy` / `StringProxy`）

`JsonValue` 从「普通字段」改成「variant + 代理」后，代理的可变转换运算符
无条件切换节点类型：

```cpp
JsonValue v("hello");
v.array.clear();
// -> type 从 String 变成 Array
// -> str 被销毁（v.str == ""）
```

**为什么这是 bug**：

改造前 `array` 是普通字段 `std::vector<JsonValue> array;`。
对它调 `v.array.clear()` 只是清空一个**空的** vector ——
`type` 仍然是 `String`，`str` 仍然完好。

改成代理后，同样的代码变成了**静默丢数据**。
这是「抽象泄漏」造成的典型退化：代理的写接口比原字段的写接口语义更强，
却没有任何提示。

**修复**：只有 `Null` 节点允许「惰性初始化」成数组/对象/字符串；
其它类型返回**静态空容器**（操作是 no-op，不动原数据）。

```cpp
[[nodiscard]] Array& array_mut_for_proxy() {
    if (std::holds_alternative<Array>(storage_)) return std::get<Array>(storage_);
    if (type_of() == Type::Null) {
        reset_to(Type::Array);
        return std::get<Array>(storage_);
    }
    static thread_local Array kEmpty;   // 类型不对 -> no-op
    return kEmpty;
}
```

**验证**：

```
array.clear on String: type=3 str='hello'      <- 修复前：type=4 str=''
str.clear on Number:  type=2 num=42.000000     <- 修复前：type=3 str=''
Null -> array:       type=4 size=1             <- 惰性初始化保持不变
```

---

### 2. `on_abort` 回调异常逃逸 -> `std::terminate()` —— 严重

**位置**：`include/mws/mws.hpp`（`Req` 的 `onAborted` 回调 vs `Res` 的 SSE 探测回调）

「客户端断开」有两条触发路径，两边各写了一遍「CAS + 搬空 + 执行」，
而且**写错了**：

| 路径 | 回调执行方式 | 后果 |
|------|--------------|------|
| `Req::onAborted` | `if (cb) cb();` | **异常逃逸** |
| `Res` SSE 探测 | `try { cb(); } catch (...)` | 异常被吞 |

`Req` 那条路径的异常会一路逃进 uWS 的 `onAborted` 回调上下文
（uWS 那边是 `noexcept`）—— 也就是 `std::terminate()`，
**整个服务直接挂掉**，而且只在「用户回调抛异常 + 客户端断开」同时发生时才触发，
极难复现。

**修复**：抽出命名空间级的 `AbortState::drain_callbacks()`，
两条路径共用同一份实现（CAS + 搬空 + 执行 + 吞异常）。

```cpp
void drain_callbacks() noexcept {
    std::vector<std::function<void()>> cbs;
    {
        std::lock_guard<std::mutex> lk(cb_mtx);
        bool expected = false;
        if (!aborted.compare_exchange_strong(expected, true,
                                              std::memory_order_acq_rel)) {
            return;                    // 另一条路径已经触发过了
        }
        cbs = std::move(callbacks);    // 在锁内搬空 -> 独占快照
        callbacks.clear();
    }
    for (auto& cb : cbs) {             // 在锁外执行
        if (!cb) continue;
        try { cb(); }
        catch (...) { std::fprintf(stderr, "[mws] on_abort 回调抛出异常（已忽略）\n"); }
    }
}
```

> ⚠️ 「CAS 必须在锁内」这条不变式现在只存在于**一处**了 ——
> 以前两处各写一遍，改一处忘了另一处就会导致回调执行两次。

---

### 3. `Rule::min/max` 重载歧义 —— `r.min(10L)` 编译不过

**位置**：`include/mws/mws_validate.hpp`

原来的三个重载：

```cpp
Rule& min(double v);
Rule& min(long long v);
Rule& min(int v);
```

`long` 字面量会触发**歧义**：

```
error: call of overloaded 'min(long int)' is ambiguous
  candidate 1: 'Rule& Rule::min(double)'
  candidate 2: 'Rule& Rule::min(long long int)'
  candidate 3: 'Rule& Rule::min(int)'
```

原因：`long -> long long` 是**整型提升**（standard conversion），
`long -> double` 是**浮点转换**（floating-integral conversion），
两者的转换序列**同级**，重载决议无法区分。

`r.min(5)` 没问题（`int -> int` 是精确匹配），
但 `r.min(10L)` / `r.min(1L)` 直接编译失败。

**修复**：改成 `requires std::is_arithmetic_v<T>` 的模板，
对任何算术类型唯一确定。

---

## 二、冗余（已消除）

### 1. 错误列表实现重复 3 份

`config::Config` / `config::Result` / `validate::Validator` 各写了一遍
几乎一样的 `ok()` / `error_count()` / `errors()` / `error_json()` / `error_text()`。

> 风险：改一处忘了改另一处 -> 行为不一致（比如 `Config` 忘了加新字段，
> `Result` 加了）。

**修复**：抽成 `mws::detail::ErrorList<E>` 模板（放在 `mws_str.hpp`）。

`ValidationError` 的位置字段叫 `field`（`ConfigError` 叫 `key`），
用 `ErrorTraits<E>` 处理这个差异。

> ⚠️ `validate::Validator` 是**懒执行**的（读之前要先 `ensure_run()`），
> 所以它**必须覆盖**基类的 `ok()` / `errors()` / `error_count()` /
> `error_json()` / `error_text()` —— 漏了就会「校验静默失效」。

---

### 2. `status::` / `mime::` 常量在两处各定义一遍

`status::` 原来在 `mws.hpp` 里，但 `mws_result.hpp`（`ApiError` / `Err` 工厂）
是比 `mws.hpp` **更低层**的独立头，用不了 —— 于是 `Err::` 的 21 个工厂
只能写裸数字：

```cpp
inline ApiError not_found(std::string message) {
    return make(404, std::move(message));     // 裸数字
}
```

**同一个状态码在两个文件里各写一遍** —— 改一处忘了另一处就会漂移。

**修复**：把 `status::` / `mime::` 移到 `mws_str.hpp`（所有模块共用的低层头），
然后：

- `Err::` 工厂：41 处裸数字 -> `status::BAD_REQUEST` 等
- `default_code()` 的 switch：-> `case status::BAD_REQUEST:`
- `status_line()` 的 switch：31 处 -> `case status::OK:`

---

### 3. `dispatch()` / `dispatch_streaming()` 的 Res 钩子注入重复

两条分发路径各写了一遍「注入线程池 / 延迟执行钩子 / SSE 探测钩子 /
keep-alive 超时」。

> ⚠️ 危险在于**改一处漏另一处**：
> 比如流式路径漏注入 keep-alive 超时 -> uWS 把 socket 超时设成 0
> -> 留下 Slowloris 攻击面，而且**很难发现**。

原代码里的注释已经暴露了这个维护隐患：
`// 「事件循环延迟执行」钩子（和普通分发路径保持一致）` ——
「保持一致」靠的是人工自觉。

**修复**：抽成 `inject_res_hooks(Res&)`，两条路径共用。

---

### 4. 416 Range Not Satisfiable 两条发送路径各写一遍

`content_provider` 和 `send_file` 各写了一遍，而且**不一样**：

- 一处用 `status::RANGE_NOT_SATISFIABLE`，另一处用裸数字 `416`
- `Content-Range` 头可能只在一处加了

**修复**：抽成 `detail::write_range_not_satisfiable(res, total_size)`。

### 5. `Req::cookie()` / `Req::has_cookie()` 解析逻辑重复

两个方法各写了一遍完整的 Cookie 解析循环。

> ⚠️ 风险：两个方法必须用**完全相同**的匹配规则 ——
> 否则 `cookie("sess")` 找不到，但 `has_cookie("sess")` 说找到了。

**修复**：抽成 `detail::find_cookie(header, name, out_value)`
（放在 `mws_str.hpp`，和 `cookie_encode_into` 作伴）。

### 6. `.env` / INI 解析器的 key=value 解析重复

两个解析器都要做同一套事：找 `'='` -> 切分 -> trim -> 检查空键 -> 处理值。
只有「要不要去行尾 `#` 注释」不同。

> ⚠️ 风险：改一处忘了另一处 ->
> 同一个 `KEY=value` 在 .env 和 INI 里解析出不同结果。

**修复**：抽成 `detail::parse_config_kv(line, line_no, strip_comment, ...)`，
差异用 `strip_comment` 参数表达。

---

## 三、不一致（已修正）

### 1. `Client` 的请求方法没有 `[[nodiscard]]`

同一文件里 40 处标了 `[[nodiscard]]`，但 **20+ 个请求方法**
（`get` / `post` / `put` / `stream` / `stream_sse` / ... 以及
`ConnectionPool` 的代理类）**一个都没标**。

这些方法返回 `std::optional<ClientResponse>` ——
忽略返回值等于**默默丢掉整个响应**（连失败都不知道）：

```cpp
client.get("/x");   // 看起来像「发了请求」，实际上响应被丢掉了
```

**修复**：给所有公开的请求方法补上 `[[nodiscard]]`
（内部实现方法 `request_impl` / `do_request` 等不加）。

> 💡 **加 `[[nodiscard]]` 立刻暴露了 30+ 处真实的「忽略返回值」**。
> 编译器的 `-Wunused-result` 警告把这些位置全找出来了 ——
> 里面有测试里的「故意 fire-and-forget」，也有**库代码里的真问题**：
>
> `staticfiles` 处理器（`mws_stream.hpp`）原来直接 `res.file(path);`
> 忽略返回值 —— 文件发不出去时（比如客户端已断开）没有任何处理。
> 现在改成显式检查并安静返回（这时不能再发错误响应，
> 因为响应通道已经关了）。
>
> 这是「加 `[[nodiscard]]`」的典型收益：**它不只是文档，
> 而是会立刻把被忽略的错误暴露出来。**

### 2. `Res::file()` / `SseSession::heartbeat()` 返回 bool 但没标 `[[nodiscard]]`

返回 `false` 表示「没发出去」（文件不存在 / 客户端已断开 / 已被发送过）。
忽略返回值的话，调用方会以为文件已经发出去了。

### 3. `logger::remove_sink()` 手写 `erase(remove(...))` 且**零测试覆盖**

**位置**：`include/logger.hpp`

现代化扫描第一轮只看了 `include/mws/*.hpp`，**漏了独立的
`include/logger.hpp`** —— 那里还藏着一处手写的 Erase-Remove 惯用法：

```cpp
next->erase(std::remove(next->begin(), next->end(), s), next->end());
```

手写版一旦写错迭代器范围就是 **UB**，而 `std::erase_if` 没有这种失配空间。

**更关键的是：这个函数从来没有测试覆盖过。**
「`erase` 和 `remove` 必须配对」这种约定，靠编译器只能挡住**类型**不匹配，
挡不住**范围**写错（比如 `remove` 用了一个容器的区间，`erase` 用了另一个）。

**修复**：

```cpp
std::erase_if(*next, [&](const std::shared_ptr<sink>& item) { return item == s; });
```

**补测试**：新增 `tests/logger_sink_test.cpp`（33 条断言），覆盖：

- `add_sink` / `sinks()` 的基本行为与顺序
- `remove_sink` 删中间 / 删头部 / 删尾部
- **删不存在的 sink 是无操作**（列表不变，其它 sink 不受影响）
- 空列表上 `remove_sink`
- 重复删除同一个 sink
- **同一个 sink 加两次 -> remove 删掉全部匹配项**
- 写时复制（copy-on-write）：`remove` 后**旧快照仍然有效**
- `clear_sinks` 后仍可继续 `add_sink`
- 端到端：被移除的 sink 不再收到日志

> 💡 **变异测试验证**：把 `std::erase_if` 改成「只删第一个匹配项」
> 后重新跑，新测试**确实失败**（1 条断言挂掉）——
> 证明它能真正捕获「删少了」这类回归，不是空跑测试。

---

## 四、确认无问题（已复核）

| 检查项 | 结论 |
|--------|------|
| `Ctx` 循环引用 | 无 —— `Ctx` 持 `RouteEntry*`（裸指针）和中间件链的 `shared_ptr`，不持自己 |
| `mws_tls.hpp` 的裸 `new`/`delete` | 有意为之（Windows 上 TLS 析构限制），已详细注释 |
| `multipart` 的 `extract_param` | 正确处理了 `filename=` 里的 `name=` 误匹配（路径穿越风险已防） |
| `Accept-Encoding` 解析 | 统一走 `for_each_encoding()`，两个解析器不会分叉 |
| `json_escape` 两份实现 | 行为完全一致（已写测试对比 9 种输入，0 差异）—— 有意重复，因为 `mws_config.hpp` 要能独立使用 |
| `localtime` 线程安全 | logger 用 `localtime_s` / `localtime_r`（线程安全版本） |
| `Req` 的 `shared_ptr<Req>` 生命周期 | 已修复（`req_` 只是构造期借用，不长期持有） |
| 状态码常量使用 | 全部统一到 `status::` |
| `Res` / `Err` 工厂方法命名 | 一致（都是 `bad_request` / `not_found` / ...） |

---

## 五、内存布局变化

| 类型 | 之前 | 之后 | 变化 |
|------|------|------|------|
| `JsonValue` | 320 字节 | **88 字节** | **-72%** |
| `ApiError` | 240 字节 | **88 字节** | **-63%** |
| `Result<int>` | 256 字节 | **104 字节** | **-59%** |

- `JsonValue` 变小是因为内部改用 `std::variant`（而不是到处放 `std::vector` / `std::map`）。
- `ApiError` 变小是因为 `details_` 改成 `std::optional<std::unique_ptr<JsonValue>>`
  （16 字节）—— 而不是内联整个 `JsonValue`。

实测（`sizeof` 输出）：

```
sizeof(JsonValue)   = 88
sizeof(ApiError)    = 88
sizeof(Result<int>) = 104
```

---

## 五点五、第四轮扫描（继续找「手写了标准库已有的东西」）

> 这一轮的扫描重点：**前几轮漏掉的地方**。
> 之前的扫描主要盯着 `include/mws/*.hpp`，
> 这次把 `include/logger.hpp`、`include/mws/mws_signal.hpp`、
> `include/mws/mws_time.hpp` 也纳入了。

### 1. `mws_signal.hpp` 的平台信号注册**重复了两份** 🔴

**位置**：`include/mws/mws_signal.hpp`

`ShutdownGuard::set()` 和 `on_shutdown()` 都需要**完全一样**的
平台信号注册动作，但两边各写了一遍：

```cpp
#if defined(_WIN32)
    ::SetConsoleCtrlHandler(&detail::ctrl_handler, TRUE);
#else
    struct sigaction sa;
    sa.sa_handler = &detail::handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    ::sigaction(SIGINT, &sa, nullptr);
    ::sigaction(SIGTERM, &sa, nullptr);
    ::sigaction(SIGHUP, &sa, nullptr);
#endif
```

> ⚠️ 风险：改一处（比如加一个信号 `SIGQUIT`）忘了另一处 ->
>   `on_shutdown()` 注册的回调收不到 `SIGQUIT`，
>   而 `ShutdownGuard::set()` 注册的能收到 —— **静默分叉**。
>   而且这个分叉只在「两种注册方式混用」时才显形，极难发现。

**修复**：抽成 `detail::install_signal_handlers()`，两边共用。

```cpp
inline void install_signal_handlers() {
#if defined(_WIN32)
    ::SetConsoleCtrlHandler(&ctrl_handler, TRUE);
#else
    struct sigaction sa;
    sa.sa_handler = &handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    ::sigaction(SIGINT, &sa, nullptr);
    ::sigaction(SIGTERM, &sa, nullptr);
    ::sigaction(SIGHUP, &sa, nullptr);
#endif
}
```

### 2. `mws_time.hpp` 的 `add()` 把亚秒偏移**截断**掉了 🟡

**位置**：`include/mws/mws_time.hpp`

```cpp
[[nodiscard]] inline sys_time add(sys_time t, Duration d) noexcept {
    return t + std::chrono::duration_cast<seconds>(d);   // <- 向零截断
}
```

`Duration` 的基准单位是**毫秒**（明确支持亚秒精度），
但 `duration_cast` 是**向零截断**：

| 偏移 | 改造前 | 改造后（四舍五入） |
|---|---|---|
| `+500ms` | +0 秒 | **+1 秒** |
| `+1500ms` | +1 秒 | **+2 秒** |
| `-500ms` | 0 秒 | **-1 秒** |

> 💡 **为什么四舍五入比截断好**：
> 截断是**系统性地往零靠**，误差总是单向累积的；
> 四舍五入的误差是**双向的、有界的**（最大 0.5 秒）。

**修复**：手动四舍五入，并做**溢出防护**：

```cpp
constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
constexpr int64_t kMin = std::numeric_limits<int64_t>::min();

int64_t rounded = 0;
if (ms > kMax - 500)      rounded = ms / 1000;   // 接近上界：不加 500
else if (ms < kMin + 500) rounded = ms / 1000;   // 接近下界：不减 500
else if (ms >= 0)         rounded = (ms + 500) / 1000;
else                      rounded = (ms - 500) / 1000;
return t + seconds{rounded};
```

> ⚠️ 溢出防护不是可选项：直接写 `(ms + 500) / 1000`
> 在 `ms == INT64_MAX` 时会**有符号溢出**（UB）。
> 边界值已加进回归测试。

**回归测试**：`tests/time_test.cpp` 新增 `test_add_rounding()`（14 条断言）。

> 💡 **变异测试验证**：把实现改回原来的 `duration_cast<seconds>` 后，
> 新测试**失败 7 条** —— 证明它真的能抓住这个回归。

### 3. `mws_time.hpp` 的头注释与实际 API **不符** 🟡

文件头写着：

```cpp
//     mws::time::parse_duration("2h30m")      -> 150 分钟
//     mws::time::format_duration(std::chrono::seconds(90)) -> "1m30s"
```

两处都不对：

1. `parse_duration("2h30m")` 返回的是**毫秒**（`9000000`），不是「150 分钟」
2. `format_duration` 收的是 `Duration`（毫秒基准），
   `std::chrono::seconds(90)` **根本编译不过**（不同 duration 类型不能隐式转换）

**修复**：改成准确的说明，并明确标注 `Duration` 的单位是毫秒。

### 4. `Res::redirect()` / `SseSession::id()` / `retry()` 的**多次临时分配** 🟢

```cpp
// 改造前 —— 每次至少 2 次堆分配
send_raw(std::string("Redirecting to ") + std::string(location));  // 3 次
write("id: " + std::string(v) + "\n\n");                            // 2 次
write("retry: " + std::to_string(ms.count()) + "\n\n");            // 2 次
```

`"字面量" + std::string` 这个写法会先构造一个临时 `std::string`（拷贝字面量），
再和右边那个拼接 —— 全是多余的中间对象。

**修复**：改成「先 reserve 一次容量，再 append」——**一次分配**：

```cpp
std::string body;
body.reserve(std::string_view("Redirecting to ").size() + location.size());
body.append("Redirecting to ");
body.append(location);
send_raw(body);
```

> ⚠️ 这三个都是**线上协议字节**（响应体 / SSE 帧），
> 所以改了必须保证输出**逐字节相同**。
> 已在 `tests/stream_test.cpp` 加回归用例（`12b` / `12c`）锁死格式。

> 💡 顺带确认：`sse::format_event()` 和 JSON 的 `json_write()`
> **早就用了** `reserve` + `append` / `+=` 的写法 ——
> 说明这个优化方向在本库里是一致的，只是这三处漏了。

---

## 六、验证

```
构建：clean rebuild 通过，0 error / 0 warning
测试：51/51 通过
发布包：隔离目录冒烟测试通过（含端到端 HTTP 请求）
static_web：重新编译通过，零代码改动
```

> ⚠️ 本轮踩到的坑：`[[nodiscard]]` 加上去之后，
> `-Wunused-result` 一次性报出 30+ 处「忽略返回值」。
> 这说明**之前那些位置是完全没有编译期保护**的 ——
> 编译器不会提醒，代码 reviewer 也不一定会注意到。
> 补上 `[[nodiscard]]` 之后，这些位置全部变成显式的
> `(void)cast`（故意丢弃）或显式检查（真的要看返回值），
> **意图变得可见**。
