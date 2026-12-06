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
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mws_json.hpp"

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
    [[nodiscard]] bool has_details() const noexcept { return has_details_; }
    [[nodiscard]] const detail::JsonValue& details() const noexcept { return details_; }
    void set_details(detail::JsonValue d) {
        details_ = std::move(d);
        has_details_ = true;
    }

    // 追加一条细节
    void add_detail(std::string field, std::string message) {
        if (!has_details_) {
            details_ = detail::JsonValue::make_array();
            has_details_ = true;
        }
        detail::JsonValue entry = detail::JsonValue::make_object();
        // ⚠️ 用 string_view 而不是 string：
        //    JsonValue 的 operator=(std::string) 是**歧义**的
        //    （既匹配 operator=(string_view)，又匹配隐式构造函数 JsonValue(string)）。
        //    显式转成 string_view 可以精确命中 operator=(string_view)。
        entry["field"] = std::string_view(field);
        entry["message"] = std::string_view(message);
        details_.array.push_back(std::move(entry));
    }

    // 序列化成错误对象（不含外层 envelope）
    [[nodiscard]] detail::JsonValue to_json() const {
        detail::JsonValue o = detail::JsonValue::make_object();
        o["code"] = std::string_view(code_);
        o["message"] = std::string_view(message_);
        o["status"] = status_;
        if (has_details_) o["details"] = details_;
        return o;
    }

private:
    int status_ = 500;
    std::string code_ = "INTERNAL_ERROR";
    std::string message_ = "internal server error";
    detail::JsonValue details_;
    bool has_details_ = false;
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
inline std::string default_code(int status) {
    switch (status) {
        case 400: return "BAD_REQUEST";
        case 401: return "UNAUTHORIZED";
        case 403: return "FORBIDDEN";
        case 404: return "NOT_FOUND";
        case 405: return "METHOD_NOT_ALLOWED";
        case 406: return "NOT_ACCEPTABLE";
        case 408: return "REQUEST_TIMEOUT";
        case 409: return "CONFLICT";
        case 410: return "GONE";
        case 413: return "PAYLOAD_TOO_LARGE";
        case 414: return "URI_TOO_LONG";
        case 415: return "UNSUPPORTED_MEDIA_TYPE";
        case 416: return "RANGE_NOT_SATISFIABLE";
        case 417: return "EXPECTATION_FAILED";
        case 422: return "UNPROCESSABLE_ENTITY";
        case 429: return "TOO_MANY_REQUESTS";
        case 431: return "REQUEST_HEADER_FIELDS_TOO_LARGE";
        case 500: return "INTERNAL_ERROR";
        case 501: return "NOT_IMPLEMENTED";
        case 503: return "SERVICE_UNAVAILABLE";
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
    return make(400, std::move(code), std::move(message));
}
inline ApiError bad_request(std::string message) {
    return make(400, std::move(message));
}

inline ApiError unauthorized(std::string code, std::string message) {
    return make(401, std::move(code), std::move(message));
}
inline ApiError unauthorized(std::string message) {
    return make(401, std::move(message));
}

inline ApiError forbidden(std::string code, std::string message) {
    return make(403, std::move(code), std::move(message));
}
inline ApiError forbidden(std::string message) {
    return make(403, std::move(message));
}

inline ApiError not_found(std::string code, std::string message) {
    return make(404, std::move(code), std::move(message));
}
inline ApiError not_found(std::string message) {
    return make(404, std::move(message));
}

inline ApiError method_not_allowed(std::string code, std::string message) {
    return make(405, std::move(code), std::move(message));
}
inline ApiError method_not_allowed(std::string message) {
    return make(405, std::move(message));
}

inline ApiError not_acceptable(std::string code, std::string message) {
    return make(406, std::move(code), std::move(message));
}
inline ApiError not_acceptable(std::string message) {
    return make(406, std::move(message));
}

inline ApiError request_timeout(std::string code, std::string message) {
    return make(408, std::move(code), std::move(message));
}
inline ApiError request_timeout(std::string message) {
    return make(408, std::move(message));
}

inline ApiError conflict(std::string code, std::string message) {
    return make(409, std::move(code), std::move(message));
}
inline ApiError conflict(std::string message) {
    return make(409, std::move(message));
}

inline ApiError gone(std::string code, std::string message) {
    return make(410, std::move(code), std::move(message));
}
inline ApiError gone(std::string message) {
    return make(410, std::move(message));
}

inline ApiError payload_too_large(std::string code, std::string message) {
    return make(413, std::move(code), std::move(message));
}
inline ApiError payload_too_large(std::string message) {
    return make(413, std::move(message));
}

inline ApiError uri_too_long(std::string code, std::string message) {
    return make(414, std::move(code), std::move(message));
}
inline ApiError uri_too_long(std::string message) {
    return make(414, std::move(message));
}

inline ApiError unsupported_media_type(std::string code, std::string message) {
    return make(415, std::move(code), std::move(message));
}
inline ApiError unsupported_media_type(std::string message) {
    return make(415, std::move(message));
}

inline ApiError range_not_satisfiable(std::string code, std::string message) {
    return make(416, std::move(code), std::move(message));
}
inline ApiError range_not_satisfiable(std::string message) {
    return make(416, std::move(message));
}

inline ApiError expectation_failed(std::string code, std::string message) {
    return make(417, std::move(code), std::move(message));
}
inline ApiError expectation_failed(std::string message) {
    return make(417, std::move(message));
}

// ⚠️ 名字和 Res::unprocessable_entity 对齐（HTTP 规范里的正式叫法）。
//    旧名 Err::unprocessable 保留为别名 —— 见下方（已废弃）。
inline ApiError unprocessable_entity(std::string code, std::string message) {
    return make(422, std::move(code), std::move(message));
}
inline ApiError unprocessable_entity(std::string message) {
    return make(422, std::move(message));
}

// 旧名（别名）—— 保留兼容性
//
// ⚠️ 已废弃 —— 请用 unprocessable_entity()。
//    用 [[deprecated]] 是为了让编译器主动提醒，
//    而不是让新代码继续用旧名字 —— 那样「旧名」就永远删不掉。
[[deprecated("use unprocessable_entity() instead")]]
inline ApiError unprocessable(std::string code, std::string message) {
    return unprocessable_entity(std::move(code), std::move(message));
}
[[deprecated("use unprocessable_entity() instead")]]
inline ApiError unprocessable(std::string message) {
    return unprocessable_entity(std::move(message));
}

// 校验失败（422 + VALIDATION_FAILED）
//
// ⚠️ 专用工厂 —— 校验错误的语义很常见（字段级 details），
//    用统一的错误码方便客户端识别。
inline ApiError validation_failed(std::string message = "参数校验失败") {
    return make(422, "VALIDATION_FAILED", std::move(message));
}

inline ApiError too_many_requests(std::string code, std::string message) {
    return make(429, std::move(code), std::move(message));
}
inline ApiError too_many_requests(std::string message) {
    return make(429, std::move(message));
}

inline ApiError header_fields_too_large(std::string code, std::string message) {
    return make(431, std::move(code), std::move(message));
}
inline ApiError header_fields_too_large(std::string message) {
    return make(431, std::move(message));
}

// ⚠️ 名字和 Res::internal_error 对齐。
//    旧名 Err::internal 保留为别名 —— 见下方（已废弃）。
inline ApiError internal_error(std::string code, std::string message) {
    return make(500, std::move(code), std::move(message));
}
inline ApiError internal_error(std::string message) {
    return make(500, std::move(message));
}

// 旧名（别名）—— 保留兼容性
//
// ⚠️ 已废弃 —— 请用 internal_error()。
[[deprecated("use internal_error() instead")]]
inline ApiError internal(std::string code, std::string message) {
    return internal_error(std::move(code), std::move(message));
}
[[deprecated("use internal_error() instead")]]
inline ApiError internal(std::string message) {
    return internal_error(std::move(message));
}

inline ApiError not_implemented(std::string code, std::string message) {
    return make(501, std::move(code), std::move(message));
}
inline ApiError not_implemented(std::string message) {
    return make(501, std::move(message));
}

inline ApiError service_unavailable(std::string code, std::string message) {
    return make(503, std::move(code), std::move(message));
}
inline ApiError service_unavailable(std::string message) {
    return make(503, std::move(message));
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
    template <typename U = T>
    requires(!std::is_void_v<U>)
    Result(U v) : value_(std::move(v)), has_value_(true) {}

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

    // 转换成另一个 T（比如 Result<Derived> -> Result<Base>）
    template <typename U>
    requires(std::is_void_v<T> && !std::is_void_v<U>)
    [[nodiscard]] Result<U> map() const {
        if (!has_value_) return Result<U>{error_};
        return Result<U>{};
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
    Result() = default;
    Result(ApiError e) : error_(std::move(e)), has_value_(false) {}

    [[nodiscard]] bool ok() const noexcept { return has_value_; }
    explicit operator bool() const noexcept { return has_value_; }

    [[nodiscard]] const ApiError& error() const noexcept { return error_; }
    [[nodiscard]] int status() const noexcept { return error_.status(); }
    [[nodiscard]] const std::string& code() const noexcept { return error_.code(); }
    [[nodiscard]] const std::string& message() const noexcept { return error_.message(); }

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
