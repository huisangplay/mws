# mws 现代化设计复核（第四轮 · 修订版）

> 目标：从「现代 C++ 设计」角度做一次全面复核，**不过度优化** ——
> 只改真正有问题的地方，不做为了用新特性而用新特性。
>
> 日期：2026-12-06（第二轮修订 —— 复核了第一轮「不改」的结论）

---

## 一、结论速览（修订后）

第一轮我把几个现代化项判为「不改」，复核后发现**其中两项判断偏保守**，
另有**三项真问题**此前没看出来。修订如下：

| 项目 | 第一轮结论 | 修订后 | 依据 |
|------|-----------|--------|------|
| `Result<T>` → `std::expected` | ❌ 不改 | ❌ **仍不改** | 理由成立（见第三节），但**顺带修掉了 3 个 Result 自身的缺陷** |
| `Result<T>::map()` | 没注意到 | 🔴 **已删** | 它是**永远调不到的死代码**（见第二节） |
| `Result<T>` 的值构造函数 | 没注意到 | 🔴 **已修** | 约束太松，能接受任何类型（见第二节） |
| `Result<void>` 默认态 | 没注意到 | 🟡 **已加注释** | 和 `Result<T>` 故意相反，但没解释（见第二节） |
| `std::span` | ❌ 不加 | ✅ **部分加了** | `base64_encode` / `sha1` 确实受益（见第四节） |
| `std::ranges` / views | ❌ 不加 | ❌ **仍不加** | 内部都是单次遍历，view 只会更难读 |
| `std::source_location` | 没注意到 | ✅ **已换** | logger 自造了个一模一样的结构体（见第五节） |
| JSON `as_array()` 语义 | 没注意到 | ✅ **已补 try_** | 「不是数组」和「空数组」分不清（见第六节） |
| 兜底路由顶掉 HEAD 路由 | 第一轮已修 | ✅ 已修 | 见上一轮文档 |
| `const std::string&` → `string_view` | ❌ 不改 | ❌ **仍不改** | 已是 593 : 93；剩下的多是内部存储场景 |
| `std::function` → `MoveOnlyFn` | 已做 | ✅ **现状正确** | 剩下的都在「注册一次」路径，不是热路径 |

---

## 二、`Result<T>` 的三个真问题（已修）

### 2.1 `map()` 是永远调不到的死代码

```cpp
template <typename U>
requires(std::is_void_v<T> && !std::is_void_v<U>)
Result<U> map() const {
    if (!has_value_) return Result<U>{error_};
    return Result<U>{};        // <- 成功分支还丢弃了原值
}
```

**为什么调不到**：

- `requires` 要求 `T` 是 `void`
- 但 `Result<void>` 是**独立的 class 特化体**，里面**没有** `map` 成员
- 所以 `Result<T>`（`T != void`）上 `map` 不存在，`Result<void>` 上也不存在
- 全库 0 处调用点

**已替换为语义正确的组合子**：

```cpp
template <typename F>
[[nodiscard]] auto transform(F&& f) const
    -> Result<std::invoke_result_t<F, const T&>>;   // 转换值

template <typename F>
[[nodiscard]] auto and_then(F&& f) const
    -> std::invoke_result_t<F, const T&>;           // 链式处理
```

失败时**错误原样透传**，且**不调用** lambda（短路）。

### 2.2 值构造函数的约束太松（真 bug）

```cpp
// 改之前
template <typename U = T>
requires(!std::is_void_v<U>)       // <- 等于「不约束」
Result(U v) : value_(std::move(v)), has_value_(true) {}
```

`requires(!std::is_void_v<U>)` 排除了 void，但**没排除其他任何东西**，于是：

| 写法 | 改之前 | 应该 |
|---|---|---|
| `Result<ApiError> r{err};` | **编译通过**（err 被当成「成功的值」） | 编译错误 |
| `Result<Result<int>> r{x};` | **编译通过**（套娃） | 编译错误 |
| `Result<std::string>(api_error)` | 选错重载 → 一堆看不懂的 optional 报错 | 选错误构造 |

**已改为**：

```cpp
template <typename U>
requires(!std::is_void_v<T> && !std::is_void_v<U> &&
         !std::same_as<std::remove_cvref_t<U>, ApiError> &&
         !std::same_as<std::remove_cvref_t<U>, Result> &&
         std::is_convertible_v<U&&, T>)
Result(U&& v) : value_(std::forward<U>(v)), has_value_(true) {}
```

要求 `U` **可转换到 `T`**，并显式排除 `ApiError` 和 `Result`（防套娃）。

> 实际影响：`Result<U>{error_}` 这种写法以前会选错重载，
> 改成 `Result<U>(error_)`（括号）就对了 —— 但根本原因是约束太松，已从根上修。

### 2.3 `Result<T>` 与 `Result<void>` 的默认态相反（已加注释）

```cpp
Result<int>  a;   // ok() == false  <- 失败
Result<void> b;   // ok() == true   <- 成功
```

这是**故意**的，但原来没解释：

- `Result<T>` 默认失败 —— 「没给值」按出错处理，避免忘记赋值时悄悄变成功
- `Result<void>` 默认成功 —— 它没有值，默认就是「什么都不做」（中间件放行的常见情况）

已在代码里写明。

### 2.4 仍然不用 `std::expected`

复核后**维持原判**：

| 维度 | 结论 |
|---|---|
| `expected` 独有的 `and_then`/`transform`/`or_else` | 全库 **0 处**使用 —— 现在**自己实现了** `transform`/`and_then`，反而更贴合 |
| `Result` 独有的 `ok()`/`status()`/`code()`/`message()` | 共 **68 处**使用，`expected` 全都没有 |
| `ApiError` 大小 | **240 字节**（含 `JsonValue details`）—— `expected` 要求错误类型可拷贝，每次错误路径多拷 240 字节 |
| `Result<void>` | 手写特化，`expected<void, E>` 语义不同（没有 `value()`/`value_or()`） |
| 框架探测 | 92 处 `Result<` 依赖 `is_result_type_v` |
| 默认态 | `expected` 默认是**有值** `T{}`，`Result<T>` 默认是**失败** —— 后者更安全 |

**结论**：`Result<T>` 是**领域类型**（HTTP 状态码 + 错误码 + 可读消息 + 字段级明细），
不是通用的 `expected` 别名。保留。

---

## 三、`std::span` —— 复核后**部分采纳**

第一轮说「不加」，复核后发现**有一处确实受益**：

### `base64_encode` 的类型不匹配

```cpp
// 改之前
[[nodiscard]] inline std::string base64_encode(const unsigned char* data, size_t len);
// 调用点（char 缓冲区）必须 cast：
base64_encode(reinterpret_cast<const unsigned char*>(s.data()), s.size());
```

问题：

1. `char*` 和 `unsigned char*` 不兼容 —— 每个调用点都要 `reinterpret_cast`
2. 指针和长度**分开传** —— 可能漏传长度
3. `reinterpret_cast` 在严格别名规则下是 **UB**（`std::as_bytes` 才是标准做法）

**改为**：

```cpp
[[nodiscard]] inline std::string base64_encode(std::span<const unsigned char> data);

// char 缓冲区 -> span 的安全转换
[[nodiscard]] inline std::span<const unsigned char> as_bytes(std::string_view s) noexcept {
    return {reinterpret_cast<const unsigned char*>(s.data()), s.size()};
}
```

调用点变成 `base64_encode(buf)`，长度和指针绑在一起。

同样的处理用在 `mws_ws_client.hpp` 的 `sha1()`：

```cpp
// 改之前
inline void sha1(const char* data, size_t len, unsigned char out[20]);
// 改之后
inline void sha1(std::span<const char> data, std::span<unsigned char, 20> out);
```

### 仍然不加的地方

| 位置 | 原因 |
|---|---|
| `DataSink::write(const char*, size_t)` | 已经有 `string_view` 重载，公开 API 够用 |
| `MultipartParser::feed(const char*, size_t)` | 同上 |
| `mws_decompress.hpp` 的 `inflate_all` 等 | 内部实现，用户看不到 |
| 全部 `std::ranges` / views | 内部都是单次遍历，`views::filter` 只会更难读、性能无差别 |

---

## 四、`std::source_location` —— logger 自造轮子（已换）

`logger.hpp` 原来自己定义了一个和标准库**一模一样**的结构体：

```cpp
struct source_loc {
    std::string_view file;
    int line = 0;
    std::string_view func;
};
```

C++20 的 `std::source_location` 就是干这个的，而且：

- 是**标准类型** —— 用户可以传它、从自己的库拿它、和别的框架互通
- 生命期语义一致（指向静态存储期，不拥有内存）
- `function_name()` 给的是**完整签名**（`"void f()"`），
  旧版 `__func__` 给的是**短名**（`"f"`）

**已换**：

```cpp
using source_loc = std::source_location;

#define LG_LOC ::std::source_location::current()
```

为了保持 `%f` 的输出风格（短名），加了一个小工具：

```cpp
[[nodiscard]] inline std::string_view short_function_name(std::string_view full) noexcept {
    auto paren = full.find('(');
    if (paren == std::string_view::npos) return full;
    auto sp = full.rfind(' ', paren);
    if (sp == std::string_view::npos || sp + 1 >= paren) return full.substr(0, paren);
    return full.substr(sp + 1, paren - sp - 1);
}
```

> `%f` 现在的输出是**限定名**（`ns::S::method`），
> 比旧的 `__func__`（`method`）信息更多 —— 是改进，但确实是行为变化。

---

## 五、JSON 的 `as_array()` 语义不一致（已补 `try_*`）

`JsonValue` 的取值 API 存在不一致：

| 方法 | 类型不对时 |
|---|---|
| `as_bool()` / `as_number()` / `as_string()` | `nullopt`（**能区分**） |
| `as_array()` / `as_object()` | 返回**静态空容器**（**分不清**） |

`as_array()` 返回的是**内部 vector 的引用**（零拷贝），
`optional<引用>` 是不允许的（optional 要求对象类型），
所以不能直接改成 optional。

**已补**能区分的版本：

```cpp
[[nodiscard]] std::optional<const std::vector<JsonValue>*> try_array() const;
[[nodiscard]] std::optional<const std::vector<std::pair<std::string, JsonValue>>*> try_object() const;
```

```cpp
auto p = dom.try_array();
if (!p) {
    // 不是数组
} else if (p->empty()) {
    // 是数组，但是空的
}
```

---

## 六、复核后**维持不改**的项目

| 项目 | 复核结论 |
|---|---|
| `Result<T>` → `std::expected` | ❌ 不改（见第二节 2.4） |
| `const std::string&` → `string_view` | ❌ 不改 —— 已是 593 : 93，剩下的多是内部存储场景，改了增加生命周期风险 |
| `std::ranges` / views | ❌ 不加 —— 内部都是单次遍历 |
| `std::function` → `MoveOnlyFn` | ✅ **现状正确** —— 框架热路径（Handler / Next / Middleware）已经用 `MoveOnlyFn`；剩下的 `std::function` 全在「注册一次」的路径（`AcceptFilter` / `ExpectHandler` / `on_abort`），SBO 够用 |
| `Client` 的 `std::function` 回调 | ✅ **保留** —— 公开 API，用户可能想拷贝；且 `Client` 本来就不可拷贝/移动（持有 3 个 mutex） |
| `Ctx` 对象池（`optimization_round3.md` E8） | ⏸ **继续推迟** —— 收益中等但复杂度高、风险大，属于「过度优化」 |

---

## 七、回归保障

| 测试 | 覆盖 |
|---|---|
| `tests/result_combinator_test.cpp`（新增，20 条断言） | `transform` / `and_then` 的成功、失败、短路、类型变换；两个特化的默认态 |
| `tests/fallback_head_test.cpp`（上一轮，7 条断言） | 兜底路由与 HEAD 路由的三种组合 |
| 全量 `ctest` | 当时 46/46 通过（当前 58/58） |
| `tools/check_docs.ps1` | README 150 个代码块全部通过（当时；当前数量见 README 顶部声明） |
