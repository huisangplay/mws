# mws 现代化设计复核（第四轮）

> 目标：从「现代 C++ 设计」角度做一次全面复核，**不过度优化** ——
> 只改真正有问题的地方，不做为了用新特性而用新特性。
>
> 日期：2026-12-06

---

## 一、结论速览

| 项目 | 结论 | 理由 |
|------|------|------|
| `Result<T>` → `std::expected` | ❌ **不改** | 领域 API 有价值、`ApiError` 240 字节拷贝成本高、92 处依赖探测 |
| `const std::string&` → `string_view` | ❌ **不改** | 593 处已是 `string_view`；剩下的多是内部存储场景，改了增加生命周期风险 |
| `std::span` | ❌ **不加** | 没有「连续字节序列 + 长度」且不想暴露内部缓冲的公开 API |
| `std::ranges` / views | ❌ **不加** | 内部代码是「一次性遍历」，链式 view 只增加阅读负担 |
| `std::function` → `MoveOnlyFn` | ✅ **已做** | 项目自定义了 `MoveOnlyFn`（48 字节内联、支持 move-only 捕获） |
| `thread_local` 析构陷阱 | ✅ **已做** | `mws_tls.hpp` 的「泄漏单例」模式，规避 MinGW-w64 的 `0xC0000374` |
| 裸 `new` / `delete` | ✅ **合理** | `mws_tls.hpp` 的 `new` 是**故意**的（避免线程退出时析构二次释放） |
| `std::endl` / `std::flush` | ✅ **无** | 全库没有 |
| `typedef` | ✅ **无** | 全库统一 `using` |
| TODO / FIXME / HACK | ✅ **无** | 无技术债残留 |
| **兜底路由顶掉 HEAD 路由** | 🔴 **已修** | 真 bug，见第二节 |

**整体判断**：代码库的现代化程度已经相当高（C++26、`string_view` 主导、
自定义 `MoveOnlyFn`、`concept`/`requires` 约束、`[[nodiscard]]` 456 处）。
本轮**不应该**再做大范围改造 —— 继续改的边际收益已经很低，风险却在上升。

---

## 二、本轮修掉的真 bug：兜底路由顶掉 HEAD 路由

### 症状

静态文件服务里：

```cpp
srv.get("/*", handler);     // GET 正常
srv.head("/*", handler);    // HEAD 返回 404 !!
srv.fallback(...);          // 兜底
```

GET 一切正常，HEAD 一律 404。

### 根因

`setup_app()` 里，兜底路由会注册一个 HEAD 入口：

```cpp
app_->head("/*", [catch_all](...) { catch_all(res, req, /*is_head=*/true); });
```

而 uWS 的 `HttpRouter::add()` 开头是：

```cpp
bool add(std::vector<std::string> methods, std::string pattern, ...) {
    remove(methods[0], pattern, priority);   // ← 先删掉同 pattern 的旧 handler
    ...
}
```

**先删后加**。所以兜底注册的 `head("/*")` 会把用户注册的 `head("/*")` **删掉**，
HEAD 请求全部落到兜底 -> 404。

（GET 不受影响：GET 路由虽然也会注册 `head(pattern)`，但 pattern 不同，
不会互相 `remove`。）

### 修复

`Server::register_route()` 记录 `has_user_head_route_`；
`setup_app()` 只在**用户没注册过 HEAD 路由**时才装兜底的 `head("/*")`。

```cpp
// mws.hpp
if (routes_.back().method == "HEAD") {
    has_user_head_route_ = true;
}
```

```cpp
// setup_app()
if (!has_user_head_route_) {
    app_->head("/*", [catch_all](...) { catch_all(res, req, true); });
}
```

### 行为矩阵（回归测试 `tests/fallback_head_test.cpp` 覆盖）

| 用户注册 | 兜底 | GET | HEAD |
|---------|------|-----|------|
| `get("/*")` + `head("/*")` | 有 | 用户的 GET | **用户的 HEAD** ✅ |
| `get("/*")`（无 head） | 有 | 用户的 GET | 兜底 404 ✅ |
| `get("/exact")` + `head("/exact")` | 有 | 精确路由 | 精确路由 ✅ / 其余走兜底 ✅ |

---

## 三、为什么 `Result<T>` 不换成 `std::expected`

`std::expected` 在 GCC 16 / C++26 下可用，已实测验证。

### 3.1 收益有限

`std::expected` 独有的 API（`and_then` / `transform` / `or_else`）
在**全库 0 处使用**。换过去只是「多几个没人用的方法」。

### 3.2 成本明确

**（1）领域 API 会丢**

`Result<T>` 有 `ok()` / `status()` / `code()` / `message()`（共 56 + 4 + 4 + 4 处使用），
`std::expected` 全都没有 —— 只有 `has_value()` / `error()`。
要么包一层（那就不是「换用标准类型」了），要么把这 68 处全改。

**（2）`Result<void>` 是手写特化**

`std::expected<void, E>` 语义不同（没有 `value()` / `value_or()`），
不能直接对齐。

**（3）拷贝成本**

`ApiError` 有 `JsonValue details` 成员，**sizeof = 240 字节**。
`std::expected` 要求错误类型**可拷贝**，于是每次错误路径都要拷贝 240 字节；
`Result` 则是移动语义。

**（4）框架探测机制**

92 处 `Result<` 依赖 `is_result_type_v` 探测 handler 返回值。
换掉要改成探测 `std::expected`，且要处理「用户返回 `std::expected`」
与「框架自己的 `Result`」的共存问题。

### 3.3 判断

`Result<T>` 已经是**领域类型**（带 HTTP 状态码、错误码、可读消息、字段级明细），
不是通用的 `expected` 别名。它比 `std::expected` 更贴合本框架的语义。
**保持现状。**

---

## 四、静态 Web（static_web 项目）的适配

### 4.1 做了什么

把 `cpp_web_demo` 的最新 release（单头文件 + 单静态库）同步到
`Desktop/static_web/third_party/mws/`，并重建验证。

- 旧：`mws.hpp` 1,603,293 字节
- 新：`mws.hpp` 2,022,269 字节

**项目源码零改动即可编译通过** —— 说明这次更新没有破坏性变更。

### 4.2 顺带修掉的 bug

同步后实测发现 HEAD 请求全部 404 —— 正是第二节那个 bug。
修复后 static_web 的 HEAD 恢复正常：

| 路径 | GET | HEAD |
|------|-----|------|
| `/tool/index.html` | 200 | **200** ✅（修复前 404） |
| `/tool/common/formatter.html` | 200 | **200** ✅ |
| `/pages/fileDownload.html` | 200 | **200** ✅ |

### 4.3 static_web 本身不需要改框架

它用到的 API（`mws::json::JsonValue`、`res.json_raw`、`res.redirect`、
`res.bytes`、`StaticFiles::handle`）在新版里都保持不变。
被删掉的旧 API（`Res::error` / `Err::unprocessable` / `Err::internal` /
`using json = JsonValue`）**它一个都没用到**。

---

## 五、已验证的功能矩阵（static_web 实测）

| 功能 | 结果 |
|------|------|
| 首页重定向 | 302 -> `/tool/index.html` ✅ |
| API 路由 | `/welcome` / `getAllFilesByFolderName` / `personnel` 全部 200 ✅ |
| 静态文件 | 正确 `Content-Type` + `ETag` + `Accept-Ranges` ✅ |
| Range 请求 | 206 Partial Content ✅ |
| 304 协商 | `If-None-Match` -> 304 ✅ |
| HEAD 请求 | 200 + 正确响应头 ✅（修复前 404） |
| 路径穿越 | `../main.cpp` / `%2e%2e/` 全部 404 ✅ |
| 兜底 404 | 不存在的路径 -> 404 ✅ |

---

## 六、回归保障

- 新增 `tests/fallback_head_test.cpp` —— 7 条断言，覆盖上面第二节的行为矩阵
- 全量 `ctest`：**45/45 通过**（含 `docs_check_test`）
- release 打包冒烟测试：全部通过
