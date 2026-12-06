# C++26 现代化设计 —— 第二轮扫描（除 jthread/to_underlying/println 之外）

> 扫描时间：2026-12-06（第一轮改造完成之后）
> 方法：不看「用了哪些特性」，而是**逐个找「手写了标准库已有的东西」**。
> 每条结论都有实测数据支撑。

---

## 零、总体判断

这个库的 C++ 现代化程度已经**相当高**：

| 指标 | 数值 |
|---|---|
| `std::string_view` | 826 处 |
| `[[nodiscard]]` | 464 处 |
| `noexcept` | 162 处 |
| `constexpr` | 173 处 |
| `std::optional` | 102 处 |
| `std::format` | 17 处 |
| `std::source_location` | 9 处 |
| `std::span` | 8 处 |

`std::function` 只在**框架内部钩子**（`defer_hook` / `on_abort` /
`run_on_loop` 等）用，**用户可见的 handler 类型全是 `MoveOnlyFn`
（自研的 move-only 类型擦除）** —— 这已经比 `std::function` 优化过了。

**所以「现代化」的可挖掘空间已经不大，剩下的都是有明确取舍的决策。**

---

## 一、值得做（低成本、纯收益）

### 1.1 `std::erase_if`（C++20）✅ **建议做**

**现状**：手写 `erase(remove_if(begin, end, pred), end)` —— 两处。

```cpp
// include/mws/mws.hpp:6079  —— SSE 探针清理
sse_probes_.erase(
    std::remove_if(sse_probes_.begin(), sse_probes_.end(),
                   [](const std::weak_ptr<SseProbeEntry>& w) {
                       return w.expired();
                   }),
    sse_probes_.end());

// include/mws/mws_middleware.hpp:596  —— 线程缓冲清理
registered_.erase(
    std::remove_if(registered_.begin(), registered_.end(),
                   [&](const std::weak_ptr<ThreadBuf>& w) { ... }),
    registered_.end());
```

**C++20 的 `std::erase_if` 就是为这个加的**：

```cpp
// 改造后
std::erase_if(sse_probes_,
              [](const std::weak_ptr<SseProbeEntry>& w) { return w.expired(); });
```

**收益**：
- 少一个「`erase` 和 `remove_if` 参数必须配对」的**易错点**
  （写错了编译不过，但读起来容易看漏 `remove_if` 和 `erase` 是两件事）
- 更短、更直观

**验证**：`std::erase_if` 在 GCC 16 / C++26 下可用（已实测）。

**代价**：零。

### 1.2 `std::string_view::starts_with` / `ends_with`（C++20）✅ **建议做**

**现状**：手写 `compare(0, N, lit) == 0` —— 三处。

```cpp
// include/mws/mws.hpp:7348
expect_hdr.compare(0, 15, "100-continue") == 0;

// include/mws/mws_client.hpp:1488
if (head.compare(0, 5, "HTTP/") != 0) return -1;

// include/mws/mws_client.hpp:2683
v.compare(0, 15, "100-continue") == 0) {
```

**改造后**：

```cpp
expect_hdr.starts_with("100-continue");
if (!head.starts_with("HTTP/")) return -1;
```

**收益**：
- `compare(0, 15, "100-continue")` 里那个 **`15` 是手数的**，
  改字面量长度就会漏改 —— 这是**典型的 bug 温床**
- `starts_with` 没有长度参数，**根本不可能写错**

这条是**纯正确性收益**，不只是美观。

### 1.3 `std::to_underlying`（C++23）✅ 已做（第一轮）

`logger.hpp` 的 `level` 枚举全部转换。

**复查结论**：`mws` 库里的其它枚举（`MsgType` / `SendResult` /
`RuleKind` / `Encoding` / `AuthType` / `Kind` / `Source`）都是
**用 `switch` / 比较**的，**没有数值转换** —— 所以**不需要改**。

---

## 二、有价值但需要设计（值得讨论）

### 2.2 `ApiError` 瘦身：details 改成 `optional<unique_ptr<JsonValue>>` 🔴 **建议做**

**这是本轮扫描发现的最划算的一处改动** —— 工程量小、收益大。

#### 现状

```cpp
// include/mws/mws_result.hpp:151
detail::JsonValue details_;      // 160 字节，内嵌
bool has_details_ = false;
```

`JsonValue` 有 160 字节（见 2.1），**内嵌在 `ApiError` 里**：

```
sizeof(ApiError)  = 240 字节   ← 其中 160 是 details_
sizeof(Result<int>) = 256 字节 ← 几乎全是 ApiError
```

`Result<T>` 是**每个 handler 的返回值**，也是 `and_then` / `transform`
链式调用时的传递对象 —— 这个尺寸直接摊在业务代码的每个返回值上。

#### 实测：三种方案的尺寸

```
sizeof(JsonValue)                      = 160
sizeof(optional<JsonValue>)            = 168   ← 反而更大（optional 要存 bool + padding）
sizeof(unique_ptr<JsonValue>)           =   8
sizeof(optional<unique_ptr<JsonValue>>)=  16   ← ✅ 最优
```

**改造后**：

```
ApiError: 240  →  96 字节      省下 144 字节（-60%）
```

#### 为什么用 `optional<unique_ptr>` 而不是 `optional<JsonValue>`

`optional<JsonValue>` 是 **168 字节** —— `optional` 为了表示
「有值 / 无值」需要额外存一个 bool + 对齐 padding，**比直接存还大**。

`unique_ptr` 是 8 字节指针，`optional<unique_ptr>` 是 16 字节
（指针 + bool + padding），**且只在真的有 details 时才分配堆内存**。

#### 改造安全性：**高**

`details_` / `has_details_` 的**全部**使用点都在 `mws_result.hpp` 内部
（6 处），**没有任何外部代码直接触碰字段**：

```cpp
has_details()      -> bool
details()          -> const JsonValue&     // 公开 API 保持不变
add_detail(...)    -> 内部 push_back
to_json()          -> 内部 if (has_details_) o["details"] = details_;
```

公开 API（`has_details()` / `details()`）**签名完全不变**，
只是内部存储换了 —— **对外零影响**。

#### 需要处理的细节

1. `details()` 在**没有 details 时**返回什么？
   现在返回的是「空的 JsonValue」。改成指针后需要返回一个
   **静态的空 JsonValue**（`static const`）—— 保持行为一致。

2. `add_detail()` 的 `details_.array.push_back(...)` 需要改成
   `(*details_).array.push_back(...)`。

3. `ApiError` 要保证**可移动**（现在就是）——
   `unique_ptr` 天然不可拷贝，但 `ApiError` 本来就该是 move-only 的
   （含 `JsonValue` 时也是 move-only）。需要确认没有地方在拷贝 `ApiError`。

4. `ApiError` 有**默认构造**要求吗？`unique_ptr` 可以是 nullptr，
   但 `optional<unique_ptr>` 的默认构造是「空」而不是「有 nullptr」——
   要确认 `has_details_` 语义能对上。

**建议**：这个改动**先做**，因为它小、收益大、风险低。
做完之后 `Result<T>` 从 256 → 112 字节。

### 2.3 `JsonValue` 整体改成 `std::variant` 🟡 **值得做，但工程量大**

**这是本轮扫描发现的最大的一处内存浪费。**

#### 现状

```cpp
class JsonValue {
public:
    enum class Type { Null, Bool, Number, String, Array, Object };

    Type type = Type::Null;
    bool boolean = false;
    double number = 0;
    std::string str;
    std::vector<JsonValue> array;
    std::vector<std::pair<std::string, JsonValue>> object;
    ...
};
```

这是「**标签 + 全量字段**」设计 —— 每个 `JsonValue` 都背着
**所有**可能的负载。

#### 实测尺寸

```
sizeof(json::JsonValue)                 = 160 字节
std::variant<...> 同构类型理论下限       =  40 字节
sizeof(std::string)                     =  32 字节
sizeof(std::vector<JsonValue>)          =  24 字节
```

**160 → 40，4 倍差距。**

为什么这么大？`std::string`（32）+ `std::vector`×2（48）+ `double`（8）
+ `bool` + tag + padding ≈ 160。

#### 影响面

| 位置 | 影响 |
|---|---|
| `std::vector<JsonValue> array` | 解析大 JSON 时，**每个元素 160 字节**。一个 1000 元素的数组 = 160 KB vs 40 KB |
| `ApiError::details_` | `ApiError` 现在 **240 字节**，其中 160 是 `JsonValue` |
| `Result<T>` | `sizeof(Result<int>) = 256`，**大部分是 `ApiError`** |

**JSON 解析是 Web 服务器的核心热路径** —— 这个 4 倍差距值得认真对待。

#### 改造可行性：**很高**

检查了所有字段访问点 —— **全部在 `mws_json.hpp` 内部**
（`mws_validate.hpp` / `mws_result.hpp` 各有 1-2 处，也都是内部代码）。
**公开 API 完全干净**：

```cpp
is_null() / is_bool() / is_number() / is_string() / is_array() / is_object()
as_bool() / as_number() / as_string() / as_array() / as_object()
as_bool(fb) / as_number(fb) / as_string(fb)
try_array() / try_object()
```

**没有一个公开 API 暴露内部字段** —— 意味着改造是**纯内部重构**，
对外零影响。

#### ⚠️ 与 2.2 的关系

**2.2（`ApiError` 瘦身）是 2.3 的子集** —— 如果先做了 2.2，
`ApiError` 里就只剩一个 `unique_ptr`（8 字节），
那么 `JsonValue` 本身是 160 还是 40，对 `ApiError` 的影响就只剩
「堆上分配多少字节」。

所以**两者的取舍是**：

| 路线 | `ApiError` | `Result<int>` | JSON 解析内存 | 工程量 |
|---|---|---|---|---|
| 现状 | 240 | 256 | 160/元素 | — |
| 只做 2.2 | **96** | **112** | 160/元素 | 小 |
| 只做 2.3 | 240 | 256 | **40/元素** | **大** |
| 2.2 + 2.3 | **96** | **112** | **40/元素** | 大 |

**建议：两个都做，2.2 先做。**

#### 改造方案

```cpp
class JsonValue {
public:
    enum class Type { Null, Bool, Number, String, Array, Object };

private:
    // C++26 用「基类 + 派生类」的多态 variant（不分配、可放 optional）
    // 或者简单点：C++17 的 std::variant
    using Storage = std::variant<
        std::monostate,          // Null
        bool,                    // Bool
        double,                  // Number
        std::string,             // String
        std::vector<JsonValue>,  // Array
        std::vector<std::pair<std::string, JsonValue>>  // Object
    >;
    Storage v_;
    Type type_ = Type::Null;     // 保留 tag（type() 查询会频繁用）
public:
    Type type() const noexcept { return type_; }
    ...
};
```

⚠️ **保留 `type_` 标签**的理由：`type()` 查询非常频繁，
`std::variant::index()` 要映射到 `Type` 枚举，多一次跳转。

⚠️ **注意 `object_index_`（惰性索引）**：
它是 `unordered_map<string_view, size_t>`，**自身就 56 字节**。
如果放进 variant 会让 variant 变大 —— 需要考虑把它也 `unique_ptr` 出去，
或者放进一个单独的「对象节点」里。

#### 代价与风险

| 项 | 评估 |
|---|---|
| 工程量 | **大** —— `mws_json.hpp` 2200 行，字段访问点约 25 处 |
| 风险 | **中** —— 解析器逻辑要重测；但有 `json_*_test.cpp` 4 个测试兜底 |
| 收益 | **大** —— JSON 解析内存降 4 倍；`ApiError` 从 240 → ~120 字节 |
| 性能 | **可能更好** —— 少几个字段的初始化/拷贝；variant 的 `valueless_by_exception` 需要处理 |

#### 建议

**分两步走**：
1. 先只做 `ApiError::details_`（用 `std::unique_ptr<JsonValue>` 或
   `std::optional<JsonValue>` 存），把 `ApiError` 从 240 降到 ~80
   —— 改动小、收益直接（`Result<T>` 是每个 handler 的返回值）
2. 之后再评估整体 variant 化

### 2.2 `std::span` 用于更多参数 🟡 **小改动**

目前只用了 8 处。看看还有哪些地方该用：

```cpp
// 现在：传 (指针, 长度) 两个参数
void write_all(const unsigned char* data, size_t len);
```

**候选**：
- WebSocket 的 `send_binary` / `send_text` —— 现在是 `string_view`，
  **已经够了**
- 压缩/解压的 buffer 参数
- multipart 的 chunk 回调

**收益**：消除「指针和长度不匹配」的 UB 风险。

**代价**：`span` 不能存（只能存 view），如果原来要存进容器就得改。
**需要逐个看**，不是无脑替换。

### 2.3 `std::generator` 用于 multipart / SSE 🟡 **作为新 API 试点**

前面提过，这里补充**具体落点**：

```cpp
// 现在：回调式
MultipartParser p;
p.on_part([](const Part& part){ ... });
p.feed(chunk);

// generator 式（更直观，且不用手写状态机）
for (auto&& part : parse_multipart(body)) {
    handle(part);
}
```

⚠️ **限制**：
- 协程会**显著增加编译时间和二进制大小**
- `std::generator` 目前是 C++23 的**实验性**状态，GCC 16 支持有限
- **流式响应**（`StreamHandler`）的语义会变复杂 —— 现有 API 工作良好

**建议**：作为**独立的新函数**提供，不替换现有回调式 API。

---

## 三、明确**不做**的（附理由）

### 3.1 `std::expected` 替换 `Result<T>` ❌

第一轮已经详细分析过。核心：**领域类型不该被通用类型替换**。

### 3.2 `std::ranges` / `views` ❌

内部都是**单次遍历**。`views::filter` 会把 5 行的简单循环
变成难读的多行表达式，性能**零**差别。

### 3.3 `std::flat_map` 替换路由表 ❌

路由查找走的是**前缀树 / 分段匹配**，不是哈希查找。
`flat_map` 完全不适用。

### 3.4 `std::byteswap` ❌ **不适用**

实测 GCC 16 有这个特性。但代码里**没有手工字节序转换**
（`htonl`/`htons` 那些都在 `uSockets` / `libuv` 里，不在本库）。

### 3.5 `std::scope_exit` ❌ **不可用**

C++23 的 `std::scope_exit` 在 GCC 16 的 libstdc++ 里**还没有**
（`#include <scope>` 直接报 `No such file or directory`）。

手写的 defer 机制（`defer_hook`）目前是**框架钩子**（用户可以注册回调），
不是简单的 RAII guard —— 即使 `scope_exit` 可用也不能直接替代。

### 3.6 `std::inplace_vector` ⏸ **待测量**

前面说过了：HTTP header 数量不可控，容量设小了会在生产环境炸。
**必须先测量实际分布**。

### 3.7 C++26 反射扩展到 OpenAPI / 路由绑定 ❌ **编译器还不支持**

实测 `-freflection` 下 `std::meta::reflect` **仍不可用**（GCC 16 支持不全）。

项目现有的 `MWS_HAS_CPP26_REFLECTION` 开关设计是对的（不支持时降级到
ADL `from_json` 路径），**保持不变**。

---

## 四、优先级建议

| 优先级 | 项目 | 工程量 | 收益 | 风险 |
|---|---|---|---|---|
| 🔴 **高** | `std::erase_if`（2 处） | 极小 | 中（少一个易错点） | 零 |
| 🔴 **高** | `starts_with`（3 处） | 极小 | 中（**消掉手数字符串长度的 bug 温床**） | 零 |
| 🔴 **高** | `ApiError::details_` → `optional<unique_ptr<JsonValue>>` | 小 | **大**（`ApiError` 240 → **96**，`Result<int>` 256 → **112**） | 低 |
| 🟡 **中** | `JsonValue` 整体 variant 化 | **大** | **大**（JSON 解析内存 160 → **40** 字节/元素，4 倍） | 中 |
| 🟢 **低** | `std::span` 扩展 | 小 | 中 | 低 |
| 🟢 **低** | `std::generator` 新 API | 中 | 中 | 低 |
| ⏸ 待测量 | `std::inplace_vector` | 小 | ？ | **高**（容量设错会炸生产） |

### 4.1 三条「零成本」改动的具体清单

```cpp
// 1. include/mws/mws.hpp:6079
//    sse_probes_.erase(std::remove_if(begin, end, pred), end);
std::erase_if(sse_probes_, [](const std::weak_ptr<SseProbeEntry>& w) {
    return w.expired();
});

// 2. include/mws/mws_middleware.hpp:596
//    registered_.erase(std::remove_if(begin, end, pred), end);
std::erase_if(registered_, [&](const std::weak_ptr<ThreadBuf>& w) { ... });

// 3. include/mws/mws.hpp:7348
//    expect_hdr.compare(0, 15, "100-continue") == 0;
expect_hdr.starts_with("100-continue");

// 4. include/mws/mws_client.hpp:1488
//    if (head.compare(0, 5, "HTTP/") != 0) return -1;
if (!head.starts_with("HTTP/")) return -1;

// 5. include/mws/mws_client.hpp:2683
//    v.compare(0, 15, "100-continue") == 0
v.starts_with("100-continue")
```

⚠️ **第 3/4/5 条的 `15` 和 `5` 是手数的** ——
改字面量长度时容易漏改。`starts_with` 没有长度参数，
**从根上消除了这个错误类别**。

---

## 五、附：编译器特性实测（GCC 16.2 / MinGW-w64）

```
✓ std::erase_if        (C++20)  —— 可用
✓ std::starts_with     (C++20)  —— 可用
✓ std::to_underlying   (C++23)  —— 可用
✓ std::byteswap        (C++23)  —— 可用
✓ std::print/println   (C++23)  —— 可用（需 libstdc++exp）
✓ std::generator       (C++23)  —— 可用
✓ std::expected        (C++23)  —— 可用（但本库刻意不用）
✓ std::inplace_vector  (C++26)  —— 可用
✗ std::scope_exit      (C++23)  —— libstdc++ 尚未提供
✗ std::meta::reflect   (C++26)  —— GCC 16 支持不全
```
