#pragma once

#ifndef MWS_MOD_RESULT
#define MWS_MOD_RESULT

// ===========================================================================
// mws_result.hpp —— 统一响应模型：ApiError / Result<T>
//
//   #include "mws_result.hpp"     // 独立可用，不依赖 mws.hpp
//
// 为什么需要这个文件：
//   服务端代码里，「业务失败」和「技术错误」经常混在一起处理：
//
//     srv.get("/users/:id", [](const Req& req, Res& res) {
//         auto id = req.param("id");
//         if (!id) { res.not_found(); return; }              // 手写 1
//         auto u = db.find(*id);
//         if (!u) { res.not_found("用户不存在"); return; }   // 手写 2
//         res.json(to_json(u));                              // 手写 3
//     });
//
//   三个问题：
//     1. **每个分支都要写一遍响应代码**，业务逻辑被淹没
//     2. **错误信息只能是人读的字符串** —— 客户端没法按错误码分支处理
//     3. **没法用 ? 表达式 / 早返回**，控制流被 if 撑爆
//
// 本文件提供：
//   * `ApiError` —— 结构化错误（状态码 + 错误码 + 消息 + 细节）
//   * `Result<T>` —— 「成功带值」或「失败带错误」
//   * `Err::` 工厂 —— 常见错误的便捷构造
//
// ---------------------------------------------------------------------------
// 用法一：handler 返回 Result<T>
//
//   srv.get("/users/:id", [](const Req& req) -> Result<User> {
//       auto id = req.param("id");
//       if (!id) return Err::not_found("USER_ID_REQUIRED", "缺少 id");
//       auto u = db.find(*id);
//       if (!u)  return Err::not_found("USER_NOT_FOUND", "用户不存在");
//       return u;                       // 隐式转成 Result<User>
//   });
//
//   框架自动把失败转成统一错误响应，把成功值转成 JSON。
//
// ---------------------------------------------------------------------------
// 用法二：中间件 / 切面返回 Result<void>
//
//   srv.use([](const Req& req, Res& res, const Next& next) -> Result<void> {
//       if (!auth(req)) return Err::unauthorized("AUTH_REQUIRED", "需要登录");
//       next();
//       return {};
//   });
//
// ---------------------------------------------------------------------------
// 用法三：手动取值
//
//   Result<int> r = compute();
//   if (!r) { res.fail(r.error()); return; }
//   use(r.value());
//
// ===========================================================================

#include <cassert>
#include <concepts>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "mws_json.hpp"
// status:: 常量（400 / 404 / ...）定义在 mws_str.hpp
#include "mws_str.hpp"

namespace mws {

// ===========================================================================
// ApiError —— 结构化错误
//
// 序列化后的形状：
//
//   {
//     "code": "USER_NOT_FOUND",       // 机器可读的错误码
//     "message": "用户不存在",          // 人读的消息
//     "status": 404,                   // HTTP 状态码
//     "details": [...]                 // 可选：字段级细节
//   }
// ===========================================================================

class ApiError {
public:
    ApiError() = default;

    // 完整构造
    ApiError(int status, std::string code, std::string message)
        : status_(status), code_(std::move(code)), message_(std::move(message)) {}

    // ⚠️ 拷贝构造：必须**深拷贝** details
    //
    // 为什么需要显式写：
    //   details_ 内部是 unique_ptr -> 默认的拷贝构造会被删掉，
    //   ApiError 变成 move-only。
    //   但 Result<T>::transform() / and_then() 是 **const 成员函数**，
    //   它们在失败分支要 `Result<U>(error_)` —— 那是**拷贝**。
    //
    //   这两个 API 是 const 的（不修改自身），语义上必须保持可拷贝。
    //   所以这里深拷贝 details，让 ApiError 保持「可拷贝 + 可移动」。
    //
    //   代价：拷贝 ApiError 会多一次堆分配 ——
    //   但这只发生在**错误路径**上（正常路径没有 details_），
    //   而且错误路径本来就不是性能关键。
    ApiError(const ApiError& other)
        : status_(other.status_),
          code_(other.code_),
          message_(other.message_) {
        if (other.details_) {
            details_ = std::make_unique<detail::JsonValue>(**other.details_);
        }
    }

    ApiError& operator=(const ApiError& other) {
        if (this != &other) {
            status_ = other.status_;
            code_ = other.code_;
            message_ = other.message_;
            if (other.details_) {
                details_ = std::make_unique<detail::JsonValue>(**other.details_);
            } else {
                details_.reset();
            }
        }
        return *this;
    }

    ApiError(ApiError&&) noexcept = default;
    ApiError& operator=(ApiError&&) noexcept = default;
    ~ApiError() = default;

    // HTTP 状态码
    [[nodiscard]] int status() const noexcept { return status_; }
    void set_status(int s) noexcept { status_ = s; }

    // 机器可读错误码（"USER_NOT_FOUND"）
    [[nodiscard]] const std::string& code() const noexcept { return code_; }
    void set_code(std::string c) { code_ = std::move(c); }

    // 人读消息
    [[nodiscard]] const std::string& message() const noexcept { return message_; }
    void set_message(std::string m) { message_ = std::move(m); }

    // 细节（可选）
    //
    // 典型用途：字段级校验错误
    //   details = {{"field", "query.page"}, {"message", "必须 >= 1"}}
    //
    // ⚠️ 存储用 optional<unique_ptr<JsonValue>> 而不是内嵌 JsonValue：
    //    JsonValue 有 160 字节（内含 string + 2 个 vector），
    //    内嵌会让 ApiError 变成 240 字节 ——
    //    而 ApiError 是 Result<T> 的一部分，
    //    Result<T> 又是**每个 handler 的返回值**。
    //    改成指针后 ApiError 只有 96 字节（-60%），
    //    而且**没有 details 时不分配堆内存**。
    //
    //    为什么不是 optional<JsonValue>（不加指针）？
    //    因为 optional 要额外存一个 bool + 对齐 padding ——
    //    sizeof(optional<JsonValue>) = 168，**比直接存还大**。
    //    而 optional<unique_ptr<JsonValue>> 只有 16 字节。
    [[nodiscard]] bool has_details() const noexcept {
        return details_.has_value();
    }

    // 取 details（没有时返回**静态的空 JsonValue**）
    //
    // ⚠️ 返回静态对象而不是引用成员 ——
    //    保证「调用方拿到引用后不会意外改到 ApiError 的内部状态」，
    //    也避免「没有 details 时返回悬垂引用」。
    [[nodiscard]] const detail::JsonValue& details() const noexcept {
        if (details_) return **details_;
        return empty_details();
    }

    void set_details(detail::JsonValue d) {
        details_ = std::make_unique<detail::JsonValue>(std::move(d));
    }

    // 追加一条细节
    void add_detail(std::string field, std::string message) {
        if (!details_) {
            details_ = std::make_unique<detail::JsonValue>(
                detail::JsonValue::make_array());
        }
        detail::JsonValue entry = detail::JsonValue::make_object();
        // ⚠️ 用 string_view 而不是 string：
        //    JsonValue 的 operator=(std::string) 是**歧义**的
        //    （既匹配 operator=(string_view)，又匹配隐式构造函数 JsonValue(string)）。
        //    显式转成 string_view 可以精确命中 operator=(string_view)。
        entry["field"] = std::string_view(field);
        entry["message"] = std::string_view(message);
        (*details_)->array.push_back(std::move(entry));
    }

    // 序列化成错误对象（不含外层 envelope）
    [[nodiscard]] detail::JsonValue to_json() const {
        detail::JsonValue o = detail::JsonValue::make_object();
        o["code"] = std::string_view(code_);
        o["message"] = std::string_view(message_);
        o["status"] = status_;
        if (details_) o["details"] = **details_;
        return o;
    }

private:
    // 没有 details 时返回的空对象（进程内唯一）
    static const detail::JsonValue& empty_details() noexcept {
        static const detail::JsonValue kEmpty =
            detail::JsonValue::make_object();
        return kEmpty;
    }

    int status_ = 500;
    std::string code_ = "INTERNAL_ERROR";
    std::string message_ = "internal server error";
    // ⚠️ 用 unique_ptr 而不是直接内嵌 JsonValue：
    //    见上面「细节（可选）」的说明 —— 省 144 字节。
    std::optional<std::unique_ptr<detail::JsonValue>> details_;
};

// ===========================================================================
// Err —— 常见错误的便捷工厂
//
//   Err::not_found("USER_NOT_FOUND", "用户不存在")
//   Err::bad_request("INVALID_ARG", "参数不合法")
//   Err::unauthorized("AUTH_REQUIRED", "需要登录")
//
// 没给 code 时，用 HTTP 状态码派生一个默认 code
// （"NOT_FOUND" / "BAD_REQUEST" / ...）。
// ===========================================================================
namespace Err {

namespace detail {

// 从状态码派生默认错误码
//
// ⚠️ 用 status:: 常量做 case 标签（不是裸数字）——
//    这样「状态码改了」和「错误码字符串改了」能一起看到，
//    不会出现 400 和 BAD_REQUEST 对不上的情况。
inline std::string default_code(int status) {
    switch (status) {
        case status::BAD_REQUEST: return "BAD_REQUEST";
        case status::UNAUTHORIZED: return "UNAUTHORIZED";
        case status::FORBIDDEN: return "FORBIDDEN";
        case status::NOT_FOUND: return "NOT_FOUND";
        case status::METHOD_NOT_ALLOWED: return "METHOD_NOT_ALLOWED";
        case status::NOT_ACCEPTABLE: return "NOT_ACCEPTABLE";
        case status::REQUEST_TIMEOUT: return "REQUEST_TIMEOUT";
        case status::CONFLICT: return "CONFLICT";
        case status::GONE: return "GONE";
        case status::PAYLOAD_TOO_LARGE: return "PAYLOAD_TOO_LARGE";
        case status::URI_TOO_LONG: return "URI_TOO_LONG";
        case status::UNSUPPORTED_MEDIA_TYPE: return "UNSUPPORTED_MEDIA_TYPE";
        case status::RANGE_NOT_SATISFIABLE: return "RANGE_NOT_SATISFIABLE";
        case status::EXPECTATION_FAILED: return "EXPECTATION_FAILED";
        case status::UNPROCESSABLE_ENTITY: return "UNPROCESSABLE_ENTITY";
        case status::TOO_MANY_REQUESTS: return "TOO_MANY_REQUESTS";
        case status::REQUEST_HEADER_FIELDS_TOO_LARGE:
            return "REQUEST_HEADER_FIELDS_TOO_LARGE";
        case status::INTERNAL_SERVER_ERROR: return "INTERNAL_ERROR";
        case status::NOT_IMPLEMENTED: return "NOT_IMPLEMENTED";
        case status::SERVICE_UNAVAILABLE: return "SERVICE_UNAVAILABLE";
        default:  return "ERROR";
    }
}

}  // namespace detail

// 带错误码
inline ApiError make(int status, std::string code, std::string message) {
    return ApiError(status, std::move(code), std::move(message));
}

// 只给消息（code 自动派生）
inline ApiError make(int status, std::string message) {
    return ApiError(status, detail::default_code(status), std::move(message));
}

// ---- 常用状态码 ----

inline ApiError bad_request(std::string code, std::string message) {
    return make(status::BAD_REQUEST, std::move(code), std::move(message));
}
inline ApiError bad_request(std::string message) {
    return make(status::BAD_REQUEST, std::move(message));
}

inline ApiError unauthorized(std::string code, std::string message) {
    return make(status::UNAUTHORIZED, std::move(code), std::move(message));
}
inline ApiError unauthorized(std::string message) {
    return make(status::UNAUTHORIZED, std::move(message));
}

inline ApiError forbidden(std::string code, std::string message) {
    return make(status::FORBIDDEN, std::move(code), std::move(message));
}
inline ApiError forbidden(std::string message) {
    return make(status::FORBIDDEN, std::move(message));
}

inline ApiError not_found(std::string code, std::string message) {
    return make(status::NOT_FOUND, std::move(code), std::move(message));
}
inline ApiError not_found(std::string message) {
    return make(status::NOT_FOUND, std::move(message));
}

inline ApiError method_not_allowed(std::string code, std::string message) {
    return make(status::METHOD_NOT_ALLOWED, std::move(code), std::move(message));
}
inline ApiError method_not_allowed(std::string message) {
    return make(status::METHOD_NOT_ALLOWED, std::move(message));
}

inline ApiError not_acceptable(std::string code, std::string message) {
    return make(status::NOT_ACCEPTABLE, std::move(code), std::move(message));
}
inline ApiError not_acceptable(std::string message) {
    return make(status::NOT_ACCEPTABLE, std::move(message));
}

inline ApiError request_timeout(std::string code, std::string message) {
    return make(status::REQUEST_TIMEOUT, std::move(code), std::move(message));
}
inline ApiError request_timeout(std::string message) {
    return make(status::REQUEST_TIMEOUT, std::move(message));
}

inline ApiError conflict(std::string code, std::string message) {
    return make(status::CONFLICT, std::move(code), std::move(message));
}
inline ApiError conflict(std::string message) {
    return make(status::CONFLICT, std::move(message));
}

inline ApiError gone(std::string code, std::string message) {
    return make(status::GONE, std::move(code), std::move(message));
}
inline ApiError gone(std::string message) {
    return make(status::GONE, std::move(message));
}

inline ApiError payload_too_large(std::string code, std::string message) {
    return make(status::PAYLOAD_TOO_LARGE, std::move(code), std::move(message));
}
inline ApiError payload_too_large(std::string message) {
    return make(status::PAYLOAD_TOO_LARGE, std::move(message));
}

inline ApiError uri_too_long(std::string code, std::string message) {
    return make(status::URI_TOO_LONG, std::move(code), std::move(message));
}
inline ApiError uri_too_long(std::string message) {
    return make(status::URI_TOO_LONG, std::move(message));
}

inline ApiError unsupported_media_type(std::string code, std::string message) {
    return make(status::UNSUPPORTED_MEDIA_TYPE, std::move(code), std::move(message));
}
inline ApiError unsupported_media_type(std::string message) {
    return make(status::UNSUPPORTED_MEDIA_TYPE, std::move(message));
}

inline ApiError range_not_satisfiable(std::string code, std::string message) {
    return make(status::RANGE_NOT_SATISFIABLE, std::move(code), std::move(message));
}
inline ApiError range_not_satisfiable(std::string message) {
    return make(status::RANGE_NOT_SATISFIABLE, std::move(message));
}

inline ApiError expectation_failed(std::string code, std::string message) {
    return make(status::EXPECTATION_FAILED, std::move(code), std::move(message));
}
inline ApiError expectation_failed(std::string message) {
    return make(status::EXPECTATION_FAILED, std::move(message));
}

// ⚠️ 名字和 Res::unprocessable_entity 对齐（HTTP 规范里的正式叫法）。
inline ApiError unprocessable_entity(std::string code, std::string message) {
    return make(status::UNPROCESSABLE_ENTITY, std::move(code), std::move(message));
}
inline ApiError unprocessable_entity(std::string message) {
    return make(status::UNPROCESSABLE_ENTITY, std::move(message));
}

// 校验失败（422 + VALIDATION_FAILED）
//
// ⚠️ 专用工厂 —— 校验错误的语义很常见（字段级 details），
//    用统一的错误码方便客户端识别。
inline ApiError validation_failed(std::string message = "参数校验失败") {
    return make(status::UNPROCESSABLE_ENTITY, "VALIDATION_FAILED", std::move(message));
}

inline ApiError too_many_requests(std::string code, std::string message) {
    return make(status::TOO_MANY_REQUESTS, std::move(code), std::move(message));
}
inline ApiError too_many_requests(std::string message) {
    return make(status::TOO_MANY_REQUESTS, std::move(message));
}

inline ApiError header_fields_too_large(std::string code, std::string message) {
    return make(status::REQUEST_HEADER_FIELDS_TOO_LARGE, std::move(code), std::move(message));
}
inline ApiError header_fields_too_large(std::string message) {
    return make(status::REQUEST_HEADER_FIELDS_TOO_LARGE, std::move(message));
}

// ⚠️ 名字和 Res::internal_error 对齐。
inline ApiError internal_error(std::string code, std::string message) {
    return make(status::INTERNAL_SERVER_ERROR, std::move(code), std::move(message));
}
inline ApiError internal_error(std::string message) {
    return make(status::INTERNAL_SERVER_ERROR, std::move(message));
}

inline ApiError not_implemented(std::string code, std::string message) {
    return make(status::NOT_IMPLEMENTED, std::move(code), std::move(message));
}
inline ApiError not_implemented(std::string message) {
    return make(status::NOT_IMPLEMENTED, std::move(message));
}

inline ApiError service_unavailable(std::string code, std::string message) {
    return make(status::SERVICE_UNAVAILABLE, std::move(code), std::move(message));
}
inline ApiError service_unavailable(std::string message) {
    return make(status::SERVICE_UNAVAILABLE, std::move(message));
}

}  // namespace Err

// ===========================================================================
// Envelope 构造（统一响应外壳）
//
// 成功: {"ok":true,"data":<业务数据>}
// 失败: {"ok":false,"error":{"code":...,"message":...,"status":...}}
//
// ⚠️ 为什么用**手写字符串拼接**而不是 JsonValue？
//   1. 热路径 —— 每个响应都要序列化，JsonValue 要分配 vector<pair<string,JsonValue>>
//      再序列化，慢好几倍
//   2. data 部分可以**直接用 to_json(obj)** —— 不需要先转成 DOM 再 dump
//      （中间多一次转换）
//   3. 手写拼接能精确控制输出格式（key 顺序、大小写）
//
// 所以这里是「手写外壳 + 复用 to_json 序列化 data」。
// ===========================================================================
namespace detail {

// 错误 envelope
inline std::string build_error_envelope(const ApiError& e) {
    std::string out;
    out.reserve(128 + e.code().size() + e.message().size());
    out += "{\"ok\":false,\"error\":{\"code\":";
    json_escape(out, e.code());
    out += ",\"message\":";
    json_escape(out, e.message());
    out += ",\"status\":";
    out += std::to_string(e.status());
    if (e.has_details()) {
        out += ",\"details\":";
        out += e.details().dump();
    }
    out += "}}";
    return out;
}

// 成功 envelope
template <typename T>
inline std::string build_ok_envelope(const T& obj) {
    std::string out;
    out.reserve(32);
    out += "{\"ok\":true,\"data\":";
    out += json::to_json(obj);
    out += "}";
    return out;
}

// 成功 envelope（无 data 字段）—— 用于 204 之类
inline std::string build_ok_envelope() {
    return "{\"ok\":true}";
}

}  // namespace detail

// ===========================================================================
// Result<T> —— 成功带值 / 失败带错误
//
// T = void 时表示「只有成功失败，没有值」（中间件场景）。
// ===========================================================================

template <typename T = void>
class Result {
public:
    // ---- 构造 ----

    Result() = default;

    // 成功（带值）
    //
    // ⚠️ 约束必须是「U 能**转换**成 T」，而不是「U 不是 void」：
    //
    //   以前写的是 `requires(!std::is_void_v<U>)` —— 那等于**不约束**，
    //   于是这个模板构造能接受任何类型：
    //     * Result<ApiError> 可以构造（ApiError 被当成「成功的值」）
    //     * Result<Result<int>> 可以构造（套娃）
    //     * Result<std::string>(some_api_error) 会选它而不是错误构造，
    //       然后在 optional<T> 构造时报一堆看不懂的错误
    //
    //   现在要求 U **可转换到 T**，并且**排除 ApiError**：
    //     * 正常值（User / string / int ...）-> 走成功构造
    //     * ApiError -> 只能走下面的错误构造
    //     * 套娃 / 不相关类型 -> 编译错误
    template <typename U>
    requires(!std::is_void_v<T> && !std::is_void_v<U> &&
             !std::same_as<std::remove_cvref_t<U>, ApiError> &&
             !std::same_as<std::remove_cvref_t<U>, Result> &&
             std::is_convertible_v<U&&, T>)
    Result(U&& v) : value_(std::forward<U>(v)), has_value_(true) {}

    // 失败
    Result(ApiError e) : error_(std::move(e)), has_value_(false) {}

    // ---- 状态 ----

    [[nodiscard]] bool ok() const noexcept { return has_value_; }
    explicit operator bool() const noexcept { return has_value_; }

    // ---- 取值 ----

    // 成功时的值。失败时行为未定义（调用方应该先判 ok()）。
    [[nodiscard]] T& value() & {
        assert_ok();
        return *value_;
    }
    [[nodiscard]] const T& value() const& {
        assert_ok();
        return *value_;
    }
    [[nodiscard]] T&& value() && {
        assert_ok();
        return std::move(*value_);
    }
    [[nodiscard]] T value_or(T fallback) const {
        return has_value_ ? *value_ : std::move(fallback);
    }

    // 失败时的错误。成功时返回默认错误。
    [[nodiscard]] const ApiError& error() const noexcept { return error_; }
    [[nodiscard]] int status() const noexcept { return error_.status(); }
    [[nodiscard]] const std::string& code() const noexcept { return error_.code(); }
    [[nodiscard]] const std::string& message() const noexcept { return error_.message(); }

    // 转换成功值（失败时保持失败，错误原样透传）。
    //
    //   Result<User> r = ...;
    //   auto s = r.transform([](const User& u) { return u.name; });
    //   // s : Result<std::string>
    //
    // ⚠️ 以前这里有个 map()：
    //
    //     template <typename U>
    //     requires(std::is_void_v<T> && !std::is_void_v<U>)
    //     Result<U> map() const { ... }
    //
    //    它是**永远调不到的死代码**：
    //      * requires 要求 T 是 void
    //      * 但 Result<void> 是独立的 class 特化体，里面没有 map 成员
    //      * 所以 Result<T>(T!=void) 上 map 不存在，
    //        Result<void> 上 map 也不存在
    //    全库 0 处调用点。
    //
    //    现在换成语义正确的 transform()：约束放宽到所有 T，
    //    并且**真正转换值**（不是丢弃）。
    template <typename F>
    [[nodiscard]] auto transform(F&& f) const
        -> Result<std::invoke_result_t<F, const T&>> {
        using U = std::invoke_result_t<F, const T&>;
        if (!has_value_) {
            // ⚠️ 必须用**函数式**构造（括号），不能用大括号：
            //   大括号会优先选 `Result(U v)` 那个模板构造
            //   （U 由模板参数推导，约束只排除 void），
            //   于是 error_（ApiError）被当成「值」传给 optional<T> ->
            //   编译错误。
            //   括号形式才会选 `Result(ApiError e)` 那个非模板重载。
            return Result<U>(error_);
        }
        return Result<U>(std::invoke(std::forward<F>(f), *value_));
    }

    // 链式处理成功值（失败时短路，返回的类型由 lambda 决定）。
    //
    //   auto s = r.and_then([](const User& u) -> Result<std::string> {
    //       return Ok(u.name);
    //   });
    //
    // ⚠️ 失败分支必须返回**和 lambda 一样的类型**（Result<U>），
    //    不能返回 Result<T> —— 两者不是同一个类型，无法隐式转换。
    template <typename F>
    [[nodiscard]] auto and_then(F&& f) const
        -> std::invoke_result_t<F, const T&> {
        using R = std::invoke_result_t<F, const T&>;
        if (!has_value_) {
            // 把原始错误包进「和 lambda 相同形状」的类型里。
            // 约定：lambda 必须返回 Result<U>（失败分支才有意义）。
            if constexpr (requires { R{ApiError{}}; }) {
                return R(error_);
            } else {
                // lambda 返回的不是 Result —— 那失败时只能原样返回自己。
                static_assert(std::is_same_v<R, Result>,
                              "and_then 的 lambda 必须返回 Result<U>");
                return R(error_);
            }
        }
        return std::invoke(std::forward<F>(f), *value_);
    }

    // 加细节（失败时才有意义）
    Result& add_detail(std::string field, std::string message) {
        if (!has_value_) error_.add_detail(std::move(field), std::move(message));
        return *this;
    }

private:
    void assert_ok() const {
        // ⚠️ 失败时取值是**编程错误**（不是运行时错误）。
        //    这里用 assert 而不是抛异常 —— 抛异常在热路径上太贵，
        //    而且这个错误在开发期一定能发现。
        assert(has_value_ && "Result 失败时取值");
    }

    std::optional<T> value_{};
    ApiError error_;
    bool has_value_ = false;
};

// Result<void> 的特化 —— 只有成功/失败
template <>
class Result<void> {
public:
    // ⚠️ 默认构造 = **成功**（has_value_ = true）
    //
    // 和 Result<T> 的默认态（失败）**故意相反**：
    //
    //   * Result<T>  默认失败 —— 因为「没给值」应该当成出错，
    //     避免忘记赋值的 Result 悄悄变成成功。
    //
    //   * Result<void> 默认成功 —— 因为它**没有值**，
    //     「默认构造」在语义上就是「什么都不做，一切正常」。
    //     中间件返回 Result<void> 时最常见的情况就是「放行」。
    //
    // 这是两个类型语义不同导致的，不是笔误。
    Result() = default;
    Result(ApiError e) : error_(std::move(e)), has_value_(false) {}

    [[nodiscard]] bool ok() const noexcept { return has_value_; }
    explicit operator bool() const noexcept { return has_value_; }

    [[nodiscard]] const ApiError& error() const noexcept { return error_; }
    [[nodiscard]] int status() const noexcept { return error_.status(); }
    [[nodiscard]] const std::string& code() const noexcept { return error_.code(); }
    [[nodiscard]] const std::string& message() const noexcept { return error_.message(); }

    // 转换成功值（Result<void> 没有值 —— 只能转换错误侧）。
    //
    // 语义：成功就成功，失败就带着错误过去。
    // 用于把 Result<void> 变成 Result<U>（比如统一错误处理）。
    template <typename F>
    [[nodiscard]] auto transform(F&&) const -> Result<void> {
        // 没有值可转换 —— 保持原状（成功仍是成功，失败仍是失败）。
        if (!has_value_) {
            return Result<void>(error_);
        }
        return Result<void>();
    }

    Result& add_detail(std::string field, std::string message) {
        if (!has_value_) error_.add_detail(std::move(field), std::move(message));
        return *this;
    }

private:
    ApiError error_;
    bool has_value_ = true;
};

// ---- 便捷构造 ----

// 成功（带值）
template <typename T>
[[nodiscard]] Result<T> Ok(T v) {
    return Result<T>{std::move(v)};
}

// 成功（无值）
[[nodiscard]] inline Result<void> Ok() {
    return Result<void>{};
}

// 失败
template <typename T = void>
[[nodiscard]] Result<T> Fail(ApiError e) {
    return Result<T>{std::move(e)};
}

// 失败（便捷）
template <typename T = void>
[[nodiscard]] Result<T> Fail(int status, std::string code, std::string message) {
    return Result<T>{Err::make(status, std::move(code), std::move(message))};
}

// ===========================================================================
// 类型探测 —— 判断 handler 的返回值是不是 Result<T>
//
// 框架在注册路由时用它决定「返回值怎么处理」：
//   void            -> 传统模式，handler 自己写响应
//   Result<T>      -> 自动模式，失败转错误响应，成功转 JSON
//   其他类型        -> 编译错误（或者当作传统模式）
//
// 用法：
//   template <typename R>
//   constexpr bool is_result_v = is_result_type_v<R>;
// ===========================================================================

template <typename T>
struct is_result_type : std::false_type {};

template <typename T>
struct is_result_type<Result<T>> : std::true_type {};

template <typename T>
inline constexpr bool is_result_type_v = is_result_type<std::remove_cvref_t<T>>::value;

// 取出 Result<T> 里的 T（不是 Result 时返回 void）
template <typename T>
struct result_value_type {
    using type = void;
};
template <typename T>
struct result_value_type<Result<T>> {
    using type = T;
};
template <typename T>
using result_value_type_t = typename result_value_type<std::remove_cvref_t<T>>::type;

}  // namespace mws

#endif  // MWS_MOD_RESULT
