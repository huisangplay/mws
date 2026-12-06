# C++26 现代化设计 —— 完整分析

> 前提：项目用 **C++26**（GCC 16.2 / MinGW-w64）。
> 本文回答「要不要用标准库现成的东西代替自研」，
> 并且明确区分**哪些是真优化**、**哪些是换汤不换药**。

---

## 零、先纠正一个前提

> 「用了 C++26，就可以用关键字实现，不需要重新实现」

这个前提**不完全成立**。标准库提供的是**词汇**（vocabulary），
不是**领域模型**（domain model）。两者不是一回事：

| 层次 | 标准库给什么 | 例子 |
|---|---|---|
| 词汇层 | 泛型容器 / 错误处理机制 | `std::expected`、`std::jthread` |
| 领域层 | **标准库不提供**，必须自己写 | HTTP 错误语义、路由匹配、JSON DOM |

`std::expected` 是词汇层，`ApiError`（HTTP 状态码 + 业务错误码 +
可读消息 + 字段级明细）是**领域层**。标准库不可能提供后者。

所以真正的问题是：**领域层能不能建立在词汇层之上，而不是重复造词汇层？**

---

## 一、`Result<T>` vs `std::expected` —— 完整对比

### 1.1 事实核查

先纠正我上一轮的一个**错误论据**：

> ❌ 我上轮说「`expected` 要求错误类型可拷贝 → 每次错误路径多拷 240 字节」

实测**不成立**：

```
sizeof(mws::ApiError)                    = 240
sizeof(mws::Result<int>)                 = 256
sizeof(mws::Result<void>)                = 248
sizeof(std::expected<int, ApiError>)     = 248   <- 反而更小
sizeof(std::expected<void, ApiError>)    = 248
```

而且错误路径**根本不是拷贝，是移动**：

```
Err::make(...)  →  返回 ApiError（值）
  →  Result(ApiError e) : error_(std::move(e))     ← 移动
  →  res.fail(r.error()) : const ApiError&         ← 引用
  →  build_error_envelope(const ApiError&)          ← 引用
```

**唯一真实的拷贝点**是 `transform()` / `and_then()` 的失败分支
（`Result<U>(error_)` 从 `const ApiError&` 拷贝）——
但那是**错误路径**，不是热路径，拷贝一次 240 字节无所谓。

**所以「拷贝成本」不是反对 expected 的理由。** 真正的理由在下面。

### 1.2 真正的理由：expected 满足不了 ApiError 的语义

`std::expected<T, E>` 的接口是：

```cpp
bool has_value()  const;
T&  value()      &;      // 失败时 UB
E&  error()      &;      // 成功时 UB
T   value_or(T)  const;
```

而 `ApiError` 需要的是：

```cpp
int  status()  const noexcept;   // HTTP 状态码
const std::string& code()    const noexcept;   // 业务错误码 "USER_NOT_FOUND"
const std::string& message() const noexcept;   // 可读消息
bool has_details() const noexcept;
const JsonValue& details() const noexcept;
```

**`expected` 一个都没有。**

那么换过去之后会怎样？

```cpp
// 换成 expected 之后，handler 里的代码变成：
std::expected<User, ApiError> r = find_user(id);
if (!r) {
    // r.error()  ->  ApiError
    // 但是要拿 status 要写 r.error().status()  —— 可以接受
    // 要拿 code    要写 r.error().code()    —— 可以接受
}
```

看起来能接受，但是：

**问题 1：`expected` 的错误类型必须「固定」**

`std::expected<T, E>` 的 `E` 是类型的一部分。
框架支持**不同的错误类型**吗？看 `Err::` 工厂：

```cpp
Err::bad_request / Err::unauthorized / Err::forbidden / Err::not_found
Err::conflict / Err::unprocessable_entity / Err::internal_error
```

它们**全部返回 `ApiError`**（统一错误类型）—— 这正是 `Result<T>` 设计成立的前提。
换 `expected` 之后类型还是 `expected<T, ApiError>`，**没有任何收益**。

**问题 2：错误路径的类型擦除**

`std::expected` 要求 `E` 完整类型。
框架的错误响应需要 `ApiError` 的**完整语义**（status/code/message/details），
这没问题。但 `expected` 的 `value()` 失败时是 **UB**，
而 `Result::value()` 有 `assert` 保护：

```cpp
// mws_result.hpp
void assert_ok() const {
    assert(has_value_ && "Result 失败时取值");
}
```

**这是 `Result` 比 `expected` 好的地方** —— 开发期能抓到 bug，
`expected` 只能 UB（release 下静默返回垃圾值）。
一个 Web 框架，handler 里误读 `value()` 会导致**类型混淆漏洞**（CWE-843）。
`assert` 至少在 debug 构建里能挡住。

**问题 3：`Result<void>` 的手写特化**

`std::expected<void, E>` 的语义和 `Result<void>` 不同：
- `expected<void, E>` 仍然有 `value()`（返回 void）
- `Result<void>` **没有** `value()`，也不需要
- `expected<void,E>` 的 `error()` 在成功时是 UB

框架里 `Result<void>` 用于中间件（`srv.use(...)`），
需要「返回 `Err::` 就拦截，不返回就放行」的语义 —— `expected` 能表达，
但要多写 `value_or` 之类没用上的东西。

### 1.3 尺寸和布局对比（实测）

| 类型 | 大小 |
|---|---|
| `Result<int>` | 256 |
| `Result<void>` | 248 |
| `expected<int, ApiError>` | 248 |
| `expected<void, ApiError>` | 248 |

`expected` 用 union 存储，`Result` 用 `optional<T> + ApiError + bool`。
**差距只有 8 字节**，因为 `ApiError`（240 字节） dominates。

### 1.4 结论

| 判据 | 结果 |
|---|---|
| `expected` 独有的能力（`and_then`/`transform`/`or_else`） | 全库 0 处使用 → **自己实现了** `transform`/`and_then`，反而更贴合 |
| `expected` 缺少的能力（`ok()`/`status()`/`code()`/`message()`） | `Result` 有，**68 处**在用 |
| 错误类型必须固定 | `Err::` 工厂本来就统一返回 `ApiError` → **无收益** |
| 失败时取值的保护 | `Result` 有 `assert`，`expected` 是 UB → **`Result` 更安全** |
| 内存占用 | 差 8 字节 → **无意义** |
| 探测逻辑 | `is_result_type_v` 要改 → **有成本无收益** |

### 1.5 最终建议：**保留 `Result<T>`**

> **原则：领域类型不该被通用类型替换。**
>
> `std::expected<T, E>` 是「T 或 E」的通用词汇。
> `Result<T>` 是「成功值或 **HTTP 错误**」的领域类型。
> 用 `expected` 换 `Result`，等于用「int」换「HTTP 状态码」——
> 表面上更标准，实际上丢失了领域语义。

**但 `Result` 应该被当成「建立在 `expected` 之上」会更好吗？**

我考虑过这个混合方案：

```cpp
// 混合方案
template <typename T>
class Result : public std::expected<T, ApiError> { ... };
```

**不推荐**，因为：
1. `expected` 的 `value()` 是 UB，继承它不能加 `assert`（除非覆盖，但那就是重写）
2. `expected` 没有 `status()`/`code()`/`message()`，还是得自己加 → 加回来就等于重写
3. 继承 `expected` 会把它的所有接口（包括 `and_then`/`transform`/`or_else`）暴露出去，
   和现有的 `transform`/`and_then` **签名冲突**
4. 多一层继承 = 多一层间接 = 收益 8 字节，代价是复杂度

**结论：保留独立的 `Result<T>`。**

---

## 二、其他现代化项 —— 逐项分析

### 2.1 `std::expected` ❌ 不换
见第一节。

### 2.2 `std::jthread` + `std::stop_token` ✅ **值得做**

现状：

```cpp
// mws.hpp ThreadPool
std::vector<std::thread> workers_;
bool stopping = false;                          // 手工标志
st->cv.wait(lk, [&st] { return st->stopping || !st->tasks.empty(); });
...
for (auto& t : workers_) if (t.joinable()) t.join();
```

```cpp
// logger.hpp async_writer
std::thread worker_;
bool stopping_ = false;
cv_work_.wait(lk, [this] { return !q_.empty() || stopping_; });
if (worker_.joinable()) worker_.join();
```

问题：
1. **手工标志 + 手工 join 容易漏** —— 异常路径上 `join()` 可能被跳过
2. **不能协作式取消** —— 正在执行的任务无法被要求停止
3. `std::thread` 析构时若 `joinable()` 会 **`std::terminate`** ——
   `jthread` 自动 join，消除这个雷

改造：

```cpp
// ThreadPool
std::vector<std::jthread> workers_;
std::stop_source stop_src_;                    // 一个源，多个 token

// worker
void worker_loop(std::shared_ptr<State> st, std::stop_token tok) {
    for (;;) {
        MoveOnlyFn<void()> task;
        {
            std::unique_lock<std::mutex> lk(st->mtx);
            // ⭐ wait_for + stop_token：被取消时立刻醒
            st->cv.wait_for(lk, std::chrono::milliseconds(50), [&] {
                return st->stopping || !st->tasks.empty() || tok.stop_requested();
            });
            if (st->stopping && st->tasks.empty()) return;
            ...
        }
        if (task) task();
        // ⭐ 任务内部可以检查 tok.stop_requested() 提前退出
    }
}
```

**收益**：
- 析构自动 join，不会 `std::terminate`
- 任务可以**协作式取消**（长任务能提前退出）
- `stop_token` 可以传给用户提交的任务

**代价**：`cv.wait` 要改成 `wait_for` + 轮询（50ms 延迟），
或者用 C++20 的 `std::condition_variable_any::wait(lock, stop_token, pred)`。
**后者更好** —— 无延迟、无轮询：

```cpp
st->cv_any.wait(lk, tok, [&st] { return st->stopping || !st->tasks.empty(); });
```

⚠️ 注意：`condition_variable_any` 比 `condition_variable` 略慢
（需要检查 `stop_token`），但对线程池来说无所谓（不是每请求一次）。

### 2.3 `std::println` / `std::print` ✅ **值得做（部分）**

现状：logger 用 `std::snprintf` 手写时间戳格式化。

```cpp
// logger.hpp:1042
std::snprintf(buf, sizeof buf, "%04d-%02d-%02d", t.year, t.mon, t.day);
std::snprintf(hb, sizeof hb, ".%02d", t.hour);
```

`std::println` 是 C++23 的特性，但它是**给 `stdout` 用的**，
不能用来格式化到 `std::string`（`std::format` 才是那个）。

所以正确的用法是：

```cpp
// ❌ 现状
char buf[32];
std::snprintf(buf, sizeof buf, "%04d-%02d-%02d", t.year, t.mon, t.day);

// ✅ 用 std::format（已在用）
std::string out = std::format("{:04}-{:02}-{:02}", t.year, t.mon, t.day);
```

但这有个问题：**性能**。`std::format` 会分配 `std::string`，
而现在的 `snprintf` 写进栈上 `char buf[]`，零分配。

logger 的注释里提到了这个：
```
// 定长整数写入（不依赖 locale / snprintf）   <- 已经有一套手写实现
```

结论：
- **`std::format` 替代 `snprintf`**：可以，但要注意分配
- **`std::println` 替代 `printf`**：**只在示例/测试代码里用**，
  logger 内部不该用（它不能控制目标 stream、不支持颜色、不能做格式 pattern）

**实际可做**：把 logger 里零散的 `snprintf` 收敛到已有的
`append_number` / `put2` 手写实现（保证零分配），
示例代码里的 `printf` 换成 `std::println`（更现代、更安全）。

### 2.4 `std::to_underlying` ✅ **值得做（低成本）**

现状：

```cpp
static_cast<int>(kind)     // 枚举 -> 整数
static_cast<Kind>(i)       // 整数 -> 枚举
```

C++23 的 `std::to_underlying` 是**强类型**的：

```cpp
std::to_underlying(kind)   // 枚举 -> underlying_type（不是 int！）
```

**收益不只是「现代」**：
- `static_cast<int>` 硬编码了 `int`，如果枚举的 underlying type 不是 `int` 就截断
- `std::to_underlying` 返回**精确的** underlying type

适用范围：`mws_ws.hpp` 的 `MsgType`/`SendResult`、
`mws_config.hpp` 的 `RuleKind`、`mws_compress.hpp` 的 `Encoding`、
`mws_client.hpp` 的 `AuthType`。

**注意**：日志等级 `lg::level` 用的是 `static_cast<int>` 做索引，
那里**必须**是 `int`（要当数组下标），不能换成 `to_underlying`。
要区分「要当整数用」和「要当索引用」。

### 2.5 `std::inplace_vector` ✅ **值得做（要看具体位置）**

`std::inplace_vector<T, N>` = 固定容量 N 的 vector，
**不分配堆内存**，超出容量就编译期报错（或用 `inplace_vector` 的动态扩容模式）。

**候选位置**：

| 位置 | 当前 | 评估 |
|---|---|---|
| `ApiError::details_` | `JsonValue details_` | `JsonValue` 本身有 vector 成员 → inplace 没意义 |
| `Res::headers_` | `std::vector<...>` | 每个请求都可能分配 → **候选** |
| `Req::query_` | `std::vector<...>` | 同上 |
| `Ctx` 的 `std::string body` | `std::string` | body 通常小 → **候选**（但 SSO 已经很好了） |
| `RouteEntry` 的静态表 | `std::vector` | 启动时构建，不在热路径 → **不值得** |

⚠️ **风险**：`inplace_vector` 的固定容量如果设小了，运行时行为是
「抛 `std::bad_alloc`」或「扩容到堆」（取决于实现的 growth policy）。
HTTP header 数量是不可控的 —— 设小了会在生产环境炸。

**结论**：需要**先测量** header/query 的实际分布，
再决定容量。不能拍脑袋。

### 2.6 `std::generator` ✅ **值得做（但要看场景）**

`std::generator` 是 C++23 的协程生成器。

**候选场景**：

```cpp
// multipart：边收边处理
// 现在：回调风格
MultipartParser p;
p.on_part([](const Part& part) { ... });
p.feed(chunk);

// generator 风格（更直观）：
for (auto&& part : parse_multipart(body)) {
    // 编译器负责把整个 body 切成 part 逐个 yield
}
```

```cpp
// SSE：现在
res.sse();  // 然后异步推
// generator 风格：
co_await res.sse_stream([](auto& yield) {
    while (auto msg = queue.pop()) co_yield msg;
});
```

⚠️ **重要限制**：
1. `std::generator` 需要 **`-fcoroutines`**（GCC 10+ 默认开）
2. `std::generator` 的 **`std::format` 支持**在部分实现里还没有
3. **协程会显著增加编译时间和二进制大小**
4. 协程的错误处理要靠 `co_await` 的异常传播，比回调更容易出错

**结论**：`generator` 适合**纯数据流**的 API（multipart 解析）。
但当前 multipart 的回调 API 已经工作良好，
而且 `generator` 会让**流式响应**（`StreamHandler`）的语义变复杂。

**建议**：作为**独立的新 API** 试点，不替换现有的。

### 2.7 `std::flat_map` ⚠️ **谨慎**

`std::flat_map` = 排序的 `vector<pair<K,V>>`：
- 查找 O(log n)，但**缓存局部性好**（连续内存）
- 插入慢（要移动元素），内存占用大（vector 的容量不会缩）

**候选**：路由表（`RouteEntry` 的查找）。

但路由表是**启动时构建、之后只读**的 —— 用 `flat_map` 没坏处，
但也没好处（读多写少的场景，`std::unordered_map` 也够快）。

⚠️ 更重要的是：**路由查找不是每个请求都走的**——
框架用的是**前缀树 / 分段匹配**（不是哈希查找），
所以 `flat_map` 完全不适用。

**结论：不用。**

### 2.8 `std::ranges` / views ❌ 不用

内部都是单次遍历（`for` + `continue`），
`views::filter` 会把简单循环变成难读的多行表达式，性能无差别。

### 2.9 `std::source_location` ✅ **已做**
上一轮已换。

### 2.10 C++26 反射 ⚠️ **编译器还不支持**

实测：

```
$ g++ -std=c++26 -freflection test.cpp
error: 'reflect' is not a member of 'std::meta'
```

GCC 16 的 `-freflection` 目前只支持一部分，
且 `std::meta::reflect` 的 API 还在变动。
项目的 `MWS_HAS_CPP26_REFLECTION` 宏**已经正确地**把它做成可选开关
（不支持时降级到 ADL `from_json` 路径）—— 这个设计是对的，保持。

---

## 三、优先级建议

| 优先级 | 项目 | 理由 | 状态 |
|---|---|---|---|
| 🔴 **高** | `std::jthread` + `stop_token` | 消除 `std::terminate` 雷 + 支持协作式取消 | ✅ **已实现** |
| 🟡 **中** | `std::to_underlying` | 低成本、强类型、更正确 | ✅ **已实现** |
| 🟡 **中** | `std::println`（仅示例/测试） | 现代化 + 安全性 | ✅ **已实现** |
| 🟢 **低** | `std::inplace_vector` | 需先测量分布，否则可能生产炸 | ⏸ 待测量 |
| 🟢 **低** | `std::generator` | 作为新 API 试点，不替换现有 | ⏸ 待试点 |
| ❌ **不做** | `std::expected` 替换 `Result` | 领域语义，无收益 | — |
| ❌ **不做** | `flat_map` / `ranges` | 不适用 / 无收益 | — |

### 3.1 已实现的改动清单

#### `std::jthread` + `std::stop_token`

| 文件 | 改动 |
|---|---|
| `include/mws/mws.hpp` | `ThreadPool`：`std::vector<std::thread>` → `std::vector<std::jthread>`；新增 `std::stop_source stop_source_`；`State::cv` → `std::condition_variable_any`；`worker_loop` 接受 `std::stop_token`；新增 `stop_token()` / `stop_requested()` 公开方法；`shutdown()` 改为 `request_stop()` + 依赖 jthread 自动 join |
| `include/logger.hpp` | `async_writer`：`std::thread worker_` → `std::jthread worker_`；新增 `std::stop_source stop_source_`；`cv_work_` → `std::condition_variable_any`；`run_()` 接受 `std::stop_token`；`stop_()` 增加 `request_stop()` |

**踩到的坑**：`condition_variable_any::wait(lock, token, pred)` 返回 `false`
可能是因为「谓词为假」，也可能是「被 token 打断」。
**必须同时检查 `tok.stop_requested()`**，否则会变成忙等死循环
（token 停了 → wait 立刻返回 → continue → 再 wait → CPU 100%）。

这个坑在 `async_writer::run_()` 里真实踩到了 —— 首次实现时
`if (stopping_) break;` 没检查 token，测试直接挂死。

#### `std::to_underlying`

`include/logger.hpp` 的 `level` 枚举相关转换全部改用 `std::to_underlying`：

- `sink::set_level` / `sink::should_log` / `sink` 构造
- `logger::set_level` / `logger::should_log` / `logger` 构造
- `logger::set_flush_level`
- `to_string` / `to_short_string`（显式转 `size_t` 做下标）
- `level_` / `flush_level_` 的成员初始化

⚠️ **注意**：`mws` 库里的其它枚举（`MsgType` / `SendResult` / `RuleKind` /
`Encoding` / `AuthType` / `Kind` / `Source`）都是用 `switch` / 比较来用的，
**没有数值转换**，所以不需要改。

#### `std::println`

| 文件 | 改动 |
|---|---|
| `examples/demo.cpp` | 15 处 `printf` → `println`；顺带修掉一个 `%lld` 与 `int` 不匹配的隐患 |
| `examples/main.cpp` | 1 处 `printf` → `println` |
| `CMakeLists.txt` | 新增 `find_library(MWS_STDCXXEXP_LIBRARY NAMES stdc++exp stdcpp-exp)`，找到就自动链接 |

⚠️ **MinGW 需要 `libstdc++exp.a`**：
`std::println` → `std::vprint_unicode` → `std::__open_terminal`，
这个符号在 `libstdc++exp.a` 里（普通 `libstdc++.a` 只有 ASCII 版）。
不链接会报：
```
undefined reference to `std::__open_terminal(_iobuf*)'
undefined reference to `std::__write_to_terminal(void*, std::span<char, ...>)'
```
GCC/Linux 上这些符号在 `libstdc++.a` 里，不需要额外处理。

### 3.2 新增的测试

| 测试 | 覆盖 |
|---|---|
| `tests/threadpool_cancel_test.cpp` | jthread 析构自动 join、协作式取消、shutdown 后提交抛异常、移动语义下 stop_source 跟随 |
| `tests/logger_async_test.cpp` | async_writer 的 drain / jthread 析构 / 三种 `overflow_policy` / 并发 push 不丢消息 |
| `tests/logger_level_test.cpp` | `to_underlying` 的类型正确性 + level 语义（名字映射、字符串解析、sink/logger 过滤）没变 |

### 3.3 顺带发现的问题

1. **`tests/logging_test.cpp` 会永远挂住** ——
   它是**交互式演示**（阻塞在 `srv.run()`），不是自动化测试。
   改造过程中误把它当回归测试跑，浪费了一次排查。
   → 新增 `tests/logger_async_test.cpp` 作为真正的自动化测试。

2. **`examples/demo.cpp` 自检有 3 个 FAIL**（`缺 q -> 400` 等）——
   验证规则返回 422，但测试期望 400。**改造前就存在**，
   与本轮无关（用 `git stash` 对比确认过）。

3. **`demo.cpp` 的 `%lld` 与 `int` 不匹配** ——
   `pool.stats()` 返回 `int`，格式串写的是 `%lld`。属于变参 UB，
   `std::println` 顺手修掉了。

---

## 四、附：当前编译器的 C++26 特性实测

```
g++ (MinGW-W64 x86_64-ucrt-posix-seh) 16.2.0
__cplusplus = 202400

✓ std::expected       202211
✓ std::print/println  202406
✓ containers::to      202202
✓ std::flat_map       202511
✓ std::format         202603
✓ std::jthread        201911
✓ std::inplace_vector 202603
✓ std::generator      202207
✓ std::to_underlying  202102
✓ ranges::zip         202110
✓ std::byteswap       202110
✓ std::mdspan         202406
✓ std::stop_token     （可用，宏未定义）
✗ std::meta::reflect （-freflection 下仍不可用）
```
