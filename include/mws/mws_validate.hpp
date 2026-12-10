// ===========================================================================
// mws_validate.hpp —— 请求校验 DSL
//
// 手写校验的痛点：
//
//   srv.post("/users/:id", [](const Req& req, Res& res, std::string body) {
//       auto page = req.query("page");
//       if (page.empty()) { res.bad_request("page 必填"); return; }
//       int p = 0;
//       try { p = std::stoi(std::string(page)); }
//       catch (...) { res.bad_request("page 必须是数字"); return; }
//       if (p < 1) { res.bad_request("page >= 1"); return; }
//       ...
//   });
//
// 一屏下来一半是校验代码，真正干活的没几行。
//
// 校验 DSL 把这些收敛成声明式：
//
//   auto v = validate(req, body)
//              .query("page", req_i().min(1).max(100))
//              .query("keyword", req_s().required().len(1, 64))
//              .param("id", req_i().min(1))
//              .body("name", req_s().required().len(1, 32))
//              .body("email", req_s().required().email());
//
//   if (!v.ok()) {
//       res.bad_request(v.error_json());
//       return;
//   }
//   auto page = v.get_int("page");   // 校验通过，拿到的就是对的类型
//
// 特点：
//   * 声明式：读起来就是「这个字段要什么」
//   * 类型安全：校验通过后直接拿到 int / double / bool / string
//   * 全量收集：一次性报出所有错误，而不是改一个错一次
//   * 零依赖：只用标准库
//
// ---------------------------------------------------------------------------
// 校验规则的种类
//
//   req_i()     整数      req_d()  浮点      req_b()  布尔
//   req_s()     字符串    req_any() 任意（只校验存在性）
//
// 枚举值用 .one_of(a, b, c) 约束（没有单独的 req_e()）。
//
// 每个规则可以链这些约束：
//
//   .required()      必填（默认就是必填，除非 .optional()）
//   .optional()      可选（缺失时不报错）
//   .min(n) / .max(n) 数值范围 / 字符串长度
//   .len(n)          字符串精确长度
//   .len(min, max)   字符串长度范围
//   .regex(re)       正则匹配
//   .email()         邮箱格式
//   .uuid()          UUID 格式
//   .one_of(a,b,c)   枚举值
//   .trim()          取值前先 trim
//   .default(v)      缺失时用默认值
//   .message("...")  自定义错误信息
//
// ---------------------------------------------------------------------------
// 用在路由上（更省事）
//
//   RouteValidation spec;
//   spec.param("id", req_i().min(1))
//        .query("verbose", req_b())
//        .body("email", req_s().required().email());
//
//   srv.post("/users/:id", [](const Req& req, Res& res, std::string body) {
//       auto v = vrun(req, body, spec);
//       if (!v.ok()) { res.bad_request(v.error_json()); return; }
//       // 到这里说明全部校验通过
//   });
//
// ===========================================================================
#pragma once

#ifndef MWS_MOD_VALIDATE
    #define MWS_MOD_VALIDATE

// ⚠️ 默认**需要** mws.hpp（因为 Validator::for_request 收 const Req&）。
//
//    但如果只想用「纯规则」部分（Rule / 校验逻辑 / 错误格式化），
//    不需要整个 HTTP 服务器 —— 可以定义 MWS_VALIDATE_STANDALONE，
//    这时只依赖 mws_str.hpp + 一个最小的 Req 声明。
//
//    为什么加这个开关：
//      1) Rule 的校验逻辑是**纯逻辑**（不碰 socket），
//         却被迫依赖 uWebSockets + zlib —— 编译慢、依赖重。
//      2) 想在**没有** HTTP 服务器的场景复用这些规则（比如 CLI 工具、
//         另一个库、单元测试）时，现在做不到。
//      3) 让 sanitizer / 静态分析工具能**独立**分析这块逻辑
//         （不引入 uWS 头文件，就不会和 MSVC/MinGW 头文件混用打架）。
//
//    用法：
//        #define MWS_VALIDATE_STANDALONE
//        #include "mws_validate.hpp"
//
//        // 此时 Validator 的「请求绑定」构造函数不可用，
//        // 但 Rule / req_s() / req_i() / 错误格式化 全部可用。
#ifdef MWS_VALIDATE_STANDALONE
    #include "mws_result.hpp"
    #include "mws_str.hpp"

    #include <algorithm>
    #include <cctype>
    #include <cerrno>
    #include <charconv>
    #include <cmath>
    #include <cstdlib>
    #include <functional>
    #include <mutex>
    #include <optional>
    #include <regex>
    #include <string>
    #include <string_view>
    #include <unordered_map>
    #include <vector>

namespace mws {

// 最小 Req 声明（只有 Validator::for_request 需要的那几个方法）。
// 真实实现由 mws.hpp 提供；standalone 模式下用户可以自己实现一个。
class Req;

}  // namespace mws
#else
    #include "mws.hpp"

    #include <algorithm>
    #include <cctype>
    #include <cerrno>
    #include <charconv>
    #include <cmath>
    #include <cstdlib>
    #include <functional>
    #include <mutex>
    #include <optional>
    #include <regex>
    #include <string>
    #include <string_view>
    #include <unordered_map>
    #include <vector>

    // 安全的数值转换（detail::double_to_ll）
    #include "mws_str.hpp"
#endif

namespace mws {
namespace valid {

// ===========================================================================
// ValidationError —— 一条错误
// ===========================================================================
struct ValidationError {
    // 字段位置："query.page" / "param.id" / "body.email"
    std::string field;
    // 错误信息
    std::string message;

    [[nodiscard]] std::string to_json() const {
        std::string out = "{\"field\":";
        detail::json_escape(out, field);
        out += ",\"message\":";
        detail::json_escape(out, message);
        out += "}";
        return out;
    }
};

// ===========================================================================
// Rule —— 一条字段的校验规则
//
// 用「链式构建」的方式构造，运行时靠 `check` 回调执行。
// 规则本身是类型擦除的（std::function），这样各种类型能放进同一个 vector。
// ===========================================================================
class Rule {
public:
    // ---- 规则类型 ----
    enum class Kind {
        Any,      // 只看存不存在
        Int,      // 整数
        Double,   // 浮点
        Bool,     // 布尔
        String,   // 字符串
    };

    // ---- 构造 ----
    explicit Rule(Kind k) : kind_(k) {}

    [[nodiscard]] static Rule any() { return Rule(Kind::Any); }
    [[nodiscard]] static Rule integer() { return Rule(Kind::Int); }
    [[nodiscard]] static Rule number() { return Rule(Kind::Double); }
    [[nodiscard]] static Rule boolean() { return Rule(Kind::Bool); }
    [[nodiscard]] static Rule text() { return Rule(Kind::String); }

    // ---- 通用约束 ----

    // 可选（缺失时不报错）
    Rule& optional() {
        required_ = false;
        return *this;
    }

    // 必填（默认就是必填）
    Rule& required() {
        required_ = true;
        return *this;
    }

    // 自定义错误信息
    Rule& message(std::string_view msg) {
        custom_message_ = std::string(msg);
        has_custom_message_ = true;
        return *this;
    }

    // 取值前 trim
    Rule& trim() {
        trim_ = true;
        return *this;
    }

    // ---- 数值约束 ----
    //
    // min / max 用 double 存 —— 这样 req_d() 才能表达小数边界
    // （比如 .min(0.5).max(1.0)）。
    // 整数规则传整数进来，内部转成 double，语义完全一样。
    //
    // ⚠️ 用**模板**而不是三个重载（double / long long / int）——
    //
    //   重载版本有个真实的编译错误：
    //
    //       Rule& min(double);
    //       Rule& min(long long);
    //       Rule& min(int);
    //
    //       r.min(10L);      // <- 歧义！编译不过
    //
    //   原因：long -> long long 是**整型提升**（standard conversion），
    //   long -> double 是**浮点转换**（floating-integral conversion），
    //   两者的转换序列**同级**，重载决议无法区分 -> 歧义。
    //
    //   （r.min(5) 没问题，因为 int -> int 是精确匹配。）
    //
    // 模板版本对任何算术类型都唯一确定，不会有歧义。
    template <typename T>
        requires std::is_arithmetic_v<T>
    Rule& min(T v) {
        has_min_ = true;
        min_ = static_cast<double>(v);
        return *this;
    }

    template <typename T>
        requires std::is_arithmetic_v<T>
    Rule& max(T v) {
        has_max_ = true;
        max_ = static_cast<double>(v);
        return *this;
    }

    // ---- 字符串约束 ----

    // 长度范围
    Rule& len(size_t lo, size_t hi) {
        has_len_ = true;
        len_min_ = lo;
        len_max_ = hi;
        return *this;
    }

    // 精确长度
    Rule& len(size_t n) { return len(n, n); }

    // 正则
    Rule& regex(std::string_view pattern) {
        regex_ = pattern;
        has_regex_ = true;
        return *this;
    }

    // 邮箱
    Rule& email() {
        email_ = true;
        return *this;
    }

    // UUID
    Rule& uuid() {
        uuid_ = true;
        return *this;
    }

    // 枚举值
    template <typename... Ts>
    Rule& one_of(Ts... vals) {
        std::vector<std::string> v;
        (v.push_back(std::string(vals)), ...);
        one_of_ = std::move(v);
        has_one_of_ = true;
        return *this;
    }

    // ---- 默认值（缺失时用）----
    Rule& default_value(std::string v) {
        default_value_ = std::move(v);
        has_default_ = true;
        return *this;
    }

    // ---- 内部 ----
    Kind kind() const { return kind_; }
    [[nodiscard]] bool is_required() const { return required_; }
    [[nodiscard]] bool has_default() const { return has_default_; }
    const std::string& default_value() const { return default_value_; }

    // 执行校验
    //
    // raw   —— 原始字符串（可能为空，表示字段缺失）
    // present —— 字段是否存在
    // out   —— 校验通过后的值（按 kind 解析）
    //
    // 返回 false 表示校验失败，err 里是错误信息。
    //
    // ⚠️ [[nodiscard]]：忽略返回值 = 把校验失败的字段也当成合法的，
    //    校验就形同虚设。
    [[nodiscard]] bool check(std::string_view raw, bool present, std::string& out,
                             std::string& err) const {
        std::string v;
        if (present) {
            v.assign(raw);
            if (trim_) {
                size_t b = 0, e = v.size();
                while (b < e && std::isspace(static_cast<unsigned char>(v[b]))) ++b;
                while (e > b && std::isspace(static_cast<unsigned char>(v[e - 1]))) --e;
                v = v.substr(b, e - b);
            }
        }

        if (!present || v.empty()) {
            if (has_default_) {
                out = default_value_;
                return true;
            }
            if (!required_) {
                // 可选字段缺失 -> 通过（值为空）
                out.clear();
                return true;
            }
            err = fail("缺少必填字段");
            return false;
        }

        // ---- 类型检查 ----
        //
        // 注意：out 最后统一赋值（out = std::move(v)），
        // 所以这里**不要**重复给 out 赋值 ——
        // 唯一例外是 Bool，它要把 "1"/"yes" 规范化成 "true"。
        switch (kind_) {
            case Kind::Any:
                break;

            case Kind::Int: {
                auto n = detail::num::parse_int<long long>(v);
                if (!n) {
                    err = fail("必须是整数");
                    return false;
                }
                // min_/max_ 存的是 double（这样 req_d() 能用小数边界），
                // 这里转回 long long 比较 —— 整数规则的边界本来就该是整数。
                if (has_min_ && static_cast<double>(*n) < min_) {
                    err = fail("不能小于 " + format_bound(min_));
                    return false;
                }
                if (has_max_ && static_cast<double>(*n) > max_) {
                    err = fail("不能大于 " + format_bound(max_));
                    return false;
                }
                break;
            }

            case Kind::Double: {
                auto d = detail::num::parse_double(v);
                if (!d) {
                    err = fail("必须是数字");
                    return false;
                }
                if (has_min_ && *d < min_) {
                    err = fail("不能小于 " + format_bound(min_));
                    return false;
                }
                if (has_max_ && *d > max_) {
                    err = fail("不能大于 " + format_bound(max_));
                    return false;
                }
                break;
            }

            case Kind::Bool: {
                auto b = detail::parse_bool(v);
                if (!b) {
                    err = fail("必须是布尔值 (true/false)");
                    return false;
                }
                // 规范化：parse_bool 认 "1"/"yes"/"on"，
                // 统一成 "true"/"false" 输出，
                // 这样调用方 get_bool() 拿到的一定是规范形式。
                v = *b ? "true" : "false";
                break;
            }

            case Kind::String:
                break;
        }

        // ---- 字符串约束（Int/Double/Bool 也按字符串长度算）----
        if (has_len_) {
            size_t n = v.size();
            if (n < len_min_ || n > len_max_) {
                std::string msg;
                if (len_min_ == len_max_) {
                    msg = "长度必须是 ";
                    detail::append_int(msg, len_min_);
                } else {
                    msg = "长度必须在 ";
                    detail::append_int(msg, len_min_);
                    msg += '-';
                    detail::append_int(msg, len_max_);
                    msg += " 之间";
                }
                err = fail(std::move(msg));
                return false;
            }
        }

        if (has_regex_ && !regex_match(regex_, v)) {
            err = fail("格式不正确");
            return false;
        }

        if (email_ && !is_email(v)) {
            err = fail("邮箱格式不正确");
            return false;
        }

        if (uuid_ && !is_uuid(v)) {
            err = fail("UUID 格式不正确");
            return false;
        }

        if (has_one_of_) {
            bool found = false;
            for (auto& o : one_of_) {
                if (o == v) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                std::string list;
                for (size_t i = 0; i < one_of_.size(); ++i) {
                    if (i) list += ", ";
                    list += one_of_[i];
                }
                err = fail("必须是其中之一: " + list);
                return false;
            }
        }

        out = std::move(v);
        return true;
    }

private:
    // 生成错误信息：自定义消息优先，没有就用默认的。
    //
    // 校验失败的地方有十几处，每处都写一遍
    // `has_custom_message_ ? custom_message_ : "..."` 太啰嗦，
    // 而且容易漏改 —— 统一走这里。
    [[nodiscard]] std::string fail(std::string_view fallback) const {
        return has_custom_message_ ? custom_message_ : std::string(fallback);
    }

    // 格式化数值边界（min / max）。
    //
    // 边界存的是 double，但整数规则下用户传的是整数 ——
    // 这时不该显示成 "1.000000"，而应该显示 "1"。
    //
    // 用最短往返表示（C++26 的 std::to_string(double) 行为）：
    //   1.0   -> "1"
    //   0.5   -> "0.5"
    //
    // ⚠️ 注意：必须用 detail::double_to_ll()，不能写成
    //      `v == static_cast<long long>(v)` ——
    //      那样会**先执行转换**，而 v 超出 long long 范围时转换本身是 UB
    //      （用户写 .min(1e300) 就能触发）。
    static std::string format_bound(double v) {
        long long n = 0;
        if (detail::double_to_ll(v, n) && static_cast<double>(n) == v) {
            std::string s; s.reserve(24); detail::append_int(s, n);
            return s;
        }
        std::string s; s.reserve(24); detail::append_double(s, v);
        return s;
    }

    // 正则匹配（带缓存，避免每次重新编译）
    //
    // ⚠️ 缓存必须有上限：
    //   缓存的 key 是**规则里的 pattern**（开发者写的，不是用户输入），
    //   所以正常情况下条目数是固定的、很小的。
    //   但「正常情况下」不等于「保证」——
    //   如果规则是动态生成的（比如从配置文件读、或者按租户定制），
    //   条目数可以无限增长 -> 内存泄漏。
    //
    //   所以：超过上限就**清空**缓存（简单的「清空式」淘汰策略）。
    //   命中率会有点损失，但内存有界。
    static constexpr size_t kRegexCacheMax = 64;

    // 缓存的 key 是 pattern 字符串（开发者写的，不是用户输入）。
    //
    // 用 transparent hash + string_view 的 key：
    //   * 查找时**不需要**构造临时 std::string（省一次堆分配）
    //   * map 的 key 仍然是 std::string（存副本），
    //     所以 pattern 的生命周期不受调用方影响
    using PatternHash = detail::TransparentStringHash;

    static bool regex_match(std::string_view pattern, const std::string& value) {
        static std::mutex mtx;
        static std::unordered_map<std::string, std::regex, PatternHash,
                                  std::equal_to<>> cache;
        {
            std::lock_guard<std::mutex> lk(mtx);
            // 用 string_view 直接查找（transparent hash）——
            // 不用先构造 std::string key，避免每次调用都分配一次。
            auto it = cache.find(pattern);
            if (it != cache.end()) {
                return std::regex_search(value, it->second);
            }
        }
        std::regex re;
        try {
            re = std::regex(std::string(pattern), std::regex::ECMAScript);
        } catch (const std::regex_error&) {
            // 规则本身写错了 —— 当成不匹配
            return false;
        }
        bool ok = std::regex_search(value, re);
        {
            std::lock_guard<std::mutex> lk(mtx);
            if (cache.size() >= kRegexCacheMax) {
                // 超上限 -> 清空重来（保证内存有界）
                cache.clear();
            }
            cache.emplace(std::string(pattern), std::move(re));
        }
        return ok;
    }

    static bool is_email(std::string_view s) {
        // 按 RFC 5321 §4.1.2（Internet 邮件地址的实际约束）校验：
        //
        //   addr-spec = local-part "@" domain
        //   local-part = dot-atom-text
        //   dot-atom-text = 1*atext *("." 1*atext)
        //   domain = label *("." label)  /  address-literal
        //
        // 关键约束（之前漏掉的）：
        //   * local-part 里不能有**连续的点**，也不能以点开头/结尾
        //   * domain 里不能有**空标签**（"a..b.com" 非法）
        //   * domain 的最后一个标签不能是纯数字（那是 IPv4 字面量）
        //
        // 之前的实现太宽松：
        //   "a@.b"      -> 通过（域名以点开头，非法）
        //   ".a@b.c"    -> 通过（local-part 以点开头，非法）
        //   "a..b@c.d"  -> 通过（连续点，非法）
        //   "a@b..c"    -> 通过（空标签，非法）
        if (s.empty() || s.size() > 254) return false;

        size_t at = s.find('@');
        if (at == std::string::npos || at == 0) return false;
        if (at + 1 >= s.size()) return false;
        // 只能有一个 '@'
        if (s.find('@', at + 1) != std::string_view::npos) return false;

        std::string_view local = s.substr(0, at);
        std::string_view domain = s.substr(at + 1);

        // 不能有空白
        for (char c : s) {
            if (std::isspace(static_cast<unsigned char>(c))) return false;
        }

        // ---- local-part：dot-atom ----
        if (local.front() == '.' || local.back() == '.') return false;
        {
            size_t dot = local.find('.');
            while (dot != std::string_view::npos) {
                if (dot + 1 < local.size() && local[dot + 1] == '.') return false;
                dot = local.find('.', dot + 1);
            }
        }
        for (char c : local) {
            if (!is_atext(c)) return false;
        }

        // ---- domain：label 序列 ----
        if (domain.front() == '.' || domain.back() == '.') return false;
        {
            size_t start = 0;
            while (true) {
                size_t dot = domain.find('.', start);
                std::string_view label =
                    (dot == std::string_view::npos) ? domain.substr(start)
                                                    : domain.substr(start, dot - start);
                if (label.empty()) return false;          // 空标签 "a..b"
                if (label.size() > 63) return false;      // RFC 1035 限制
                for (char c : label) {
                    if (!is_dtext(c)) return false;
                }
                // 最后一个标签不能是纯数字（那是 IPv4，不是域名）
                if (dot == std::string_view::npos && !label.empty()) {
                    bool all_digit = true;
                    for (char c : label) {
                        if (c < '0' || c > '9') { all_digit = false; break; }
                    }
                    if (all_digit) return false;
                }
                if (dot == std::string_view::npos) break;
                start = dot + 1;
            }
        }
        return true;
    }

    // atext（RFC 5322 §3.2.3）—— local-part 里允许的字符
    static bool is_atext(char c) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9')) {
            return true;
        }
        switch (c) {
            case '!': case '#': case '$': case '%': case '&': case '\'':
            case '*': case '+': case '-': case '/': case '=': case '?':
            case '^': case '_': case '`': case '{': case '|': case '}':
            case '~': case '.': case '@':
                return true;
            default:
                return false;
        }
    }

    // dtext（RFC 5322 §3.4.1）—— 域名标签里允许的字符
    static bool is_dtext(char c) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9')) {
            return true;
        }
        return c == '-' || c == '_';
    }

    static bool is_uuid(std::string_view s) {
        if (s.size() != 36) return false;
        for (size_t i = 0; i < 36; ++i) {
            if (i == 8 || i == 13 || i == 18 || i == 23) {
                if (s[i] != '-') return false;
                continue;
            }
            if (!std::isxdigit(static_cast<unsigned char>(s[i]))) return false;
        }
        return true;
    }

    Kind kind_;
    bool required_ = true;
    bool has_min_ = false;
    double min_ = 0;
    bool has_max_ = false;
    double max_ = 0;
    bool has_len_ = false;
    size_t len_min_ = 0;
    size_t len_max_ = 0;
    bool has_regex_ = false;
    std::string regex_;
    bool email_ = false;
    bool uuid_ = false;
    bool has_one_of_ = false;
    std::vector<std::string> one_of_;
    bool trim_ = false;
    bool has_default_ = false;
    std::string default_value_;
    bool has_custom_message_ = false;
    std::string custom_message_;
};

// ===========================================================================
// 规则构造的便捷函数
// ===========================================================================
[[nodiscard]] inline Rule req_any() { return Rule::any(); }
[[nodiscard]] inline Rule req_i() { return Rule::integer(); }
[[nodiscard]] inline Rule req_d() { return Rule::number(); }
[[nodiscard]] inline Rule req_b() { return Rule::boolean(); }
[[nodiscard]] inline Rule req_s() { return Rule::text(); }

// ===========================================================================
// Validator —— 校验结果
//
// 用法：
//
//   auto v = validate(req, body)
//              .query("page", req_i().min(1))
//              .body("name", req_s().required());
//
//   if (!v.ok()) res.bad_request(v.error_json());
//   int page = v.get_int("query.page");
//
// ===========================================================================
class Validator : public mws::detail::ErrorList<ValidationError> {
public:
    Validator() = default;

    // ---- 构造 ----
#ifndef MWS_VALIDATE_STANDALONE
    [[nodiscard]] static Validator for_request(const Req& req, std::string body = {}) {
        Validator v;
        // ⚠️ req_ 只是**构造期**的临时借用，不是长期持有的指针。
        //
        //   早期版本把它当成员长期存着，看起来没问题
        //   （Validator 一般是 handler 里的局部变量），
        //   但 Validator 是**可拷贝**的，而且会被返回值拷贝走：
        //
        //       static Validator g_v;            // 全局
        //       auto v = validate(req, body);
        //       g_v = v;                          // 现在 g_v 指向已销毁的 Req
        //       // ... handler 返回后 ...
        //       g_v.run();                        // <- 悬垂指针访问
        //
        //   Req 内部还持有 uWS 的 HttpRequest*，那个指针在 handler
        //   返回后立刻失效 —— 于是这里就是 use-after-free。
        //
        //   现在的做法：
        //     * req_ 只在「加规则」期间有效 —— 那时候请求一定还活着
        //       （用户正在 handler 里链式调用）。
        //     * 每个规则的值在**加规则的那一刻**就抓取成自有副本，
        //       存进 Entry 里。
        //     * run() 只读 Entry 里的副本，不再碰 Req。
        //
        //   于是 Validator 彻底不依赖请求的生命周期。
        v.req_ = &req;
        v.body_ = std::move(body);
        v.has_body_ = true;
        return v;
    }
#endif  // MWS_VALIDATE_STANDALONE

    // ---- 添加规则 ----
    //
    // 链式调用返回自身，方便一行写完。
    //
    // ⚠️ query / param / header 的值在这里就**当场抓取**（复制成自有副本），
    //    而不是等到 run() 再去问 Req。
    //    这样 Validator 就彻底不依赖请求的生命周期（见 for_request 的注释）。
    Validator& query(std::string_view name, Rule rule) {
        add("query." + std::string(name), Source::Query, name, std::move(rule));
        return *this;
    }

    Validator& param(std::string_view name, Rule rule) {
        add("param." + std::string(name), Source::Param, name, std::move(rule));
        return *this;
    }

    Validator& header(std::string_view name, Rule rule) {
        add("header." + std::string(name), Source::Header, name, std::move(rule));
        return *this;
    }

    Validator& body(std::string_view name, Rule rule) {
        add("body." + std::string(name), Source::Body, name, std::move(rule));
        return *this;
    }

    // ---- 结果 ----
    //
    // ⚠️ ok() 会在「还没跑过」时**自动跑一次**。
    //
    // 为什么？
    //   以前的写法要求用户显式调 run()：
    //       auto v = validate(req).query("page", req_i().min(1));
    //       v.run();                    // <- 忘了这行 = 校验完全失效
    //       if (!v.ok()) { ... }
    //
    //   忘了 run() 的话 errors_ 永远是空的 -> ok() 永远返回 true ->
    //   **校验静默失效**（这是最危险的 bug 类型：看起来在工作，
    //   实际上什么都没做）。
    //
    // 现在 ok() 会先检查「跑过没有」，没跑就跑一次。
    // 显式调 run() 仍然支持（而且是幂等的）。
    [[nodiscard]] bool ok() const {
        const_cast<Validator*>(this)->ensure_run();
        return errors_.empty();
    }

    // 跑过一次了吗
    [[nodiscard]] bool ran() const noexcept { return ran_; }

    [[nodiscard]] const std::vector<ValidationError>& errors() const {
        const_cast<Validator*>(this)->ensure_run();
        return errors_;
    }

    [[nodiscard]] size_t error_count() const {
        const_cast<Validator*>(this)->ensure_run();
        return errors_.size();
    }

    // 第一条错误信息（没有错误时返回空）
    [[nodiscard]] std::string first_error() const {
        if (errors_.empty()) return {};
        return errors_.front().message;
    }

    // 第一条错误的字段名
    [[nodiscard]] std::string first_field() const {
        if (errors_.empty()) return {};
        return errors_.front().field;
    }

    // 错误 JSON（数组）
    //
    //   [{"field":"query.page","message":"不能小于 1"}]
    //
    // ⚠️ 这是**裸 JSON 数组**，不是完整响应。
    //    不要再用它去填 res.fail() / res.bad_request() ——
    //    那样会双重编码（数组被当成字符串塞进 {"error":"..."}）。
    //
    //    正确用法：
    //      res.fail(v.to_api_error());     // <- 推荐
    //    或者如果你就是想自己拼：
    //      res.json_raw(v.error_json());   // <- 裸数组，不走 envelope
    //
    // ⚠️ 实现来自 detail::ErrorList<ValidationError> ——
    //    和 config::Config / config::Result 共用同一份代码。
    //    （ValidationError 的位置字段叫 field，ConfigError 叫 key ——
    //     这个差异由 ErrorTraits 处理。）
    //
    // ⚠️ 这里**必须覆盖**基类版本 ——
    //    因为 Validator 是懒执行的：读之前要先确保「跑过」。
    //    （漏了 ensure_run() 的话，未运行就读会拿到空错误列表 ——
    //      那样「校验静默失效」，是最危险的 bug 类型。）
    [[nodiscard]] std::string error_json() const {
        const_cast<Validator*>(this)->ensure_run();
        return mws::detail::ErrorList<ValidationError>::error_json();
    }

    // 转成结构化错误（推荐）
    //
    //   res.fail(v.to_api_error());
    //
    // 产出：
    //   {
    //     "ok": false,
    //     "error": {
    //       "code": "VALIDATION_FAILED",
    //       "message": "参数校验失败",
    //       "status": 422,
    //       "details": [
    //         {"field": "query.page", "message": "不能小于 1"},
    //         {"field": "body.email",  "message": "格式错误"}
    //       ]
    //     }
    //   }
    //
    // ⚠️ 状态码用 **422 Unprocessable Entity** 而不是 400 ——
    //    语义更准确（语法没问题，是语义不合法）。
    //    但如果你想保持 400，调用方可以改 error 的 status。
    ApiError to_api_error(int status = 422,
                          std::string_view code = "VALIDATION_FAILED",
                          std::string_view message = "参数校验失败") const {
        ApiError e(status, std::string(code), std::string(message));
        for (const auto& err : errors_) {
            e.add_detail(err.field, err.message);
        }
        return e;
    }

    // 错误文本（人读）
    //
    // ⚠️ 实现来自 detail::ErrorList<ValidationError> ——
    //    同样需要覆盖（懒执行：读之前先确保跑过）。
    [[nodiscard]] std::string error_text() const {
        const_cast<Validator*>(this)->ensure_run();
        return mws::detail::ErrorList<ValidationError>::error_text();
    }

    // ---- 取值 ----
    //
    // 校验通过后取值。key 是 "query.page" 这种全路径。
    // 取不到（没校验过 / 校验失败）返回空。
    [[nodiscard]] std::string get(std::string_view key) const {
        auto it = values_.find(key);
        if (it == values_.end()) return {};
        return it->second;
    }

    [[nodiscard]] std::optional<int> get_int(std::string_view key) const {
        return detail::num::parse_int<int>(get(key));
    }

    [[nodiscard]] std::optional<long long> get_ll(std::string_view key) const {
        return detail::num::parse_int<long long>(get(key));
    }

    [[nodiscard]] std::optional<double> get_double(std::string_view key) const {
        return detail::num::parse_double(get(key));
    }

    [[nodiscard]] std::optional<bool> get_bool(std::string_view key) const {
        return detail::parse_bool(get(key));
    }

    // 是否有这个字段（且校验通过）
    [[nodiscard]] bool has(std::string_view key) const {
        auto it = values_.find(key);
        return it != values_.end() && !it->second.empty();
    }

    // ---- 执行校验 ----
    //
    // 一次性跑完所有规则，收集所有错误。
    //
    // ⚠️ 这里**只读 Entry 里已经抓好的值副本**，不再访问请求 ——
    //    所以 run() 在请求结束之后调用也完全安全。
    const Validator& run() {
        errors_.clear();
        values_.clear();
        ran_ = true;
        // ⚠️ 跑完之后就**不再需要请求**了 —— 把借用指针清掉。
        //
        //   之后如果有人再调 .query() / .param() / .header()，
        //   会因为 req_ == nullptr 而抓到「空值」（而不是解引用野指针）。
        //
        //   这不改变正常用法（规则都是先加完再 run），
        //   但把「run() 之后还想用请求数据」这条路堵死了 ——
        //   那是唯一一个可能解引用已失效 Req 的时机。
#ifndef MWS_VALIDATE_STANDALONE
        req_ = nullptr;
#endif
        for (auto& [key, entry] : entries_) {
            std::string raw;
            bool present = false;
            switch (entry.source) {
                case Source::Query:
                case Source::Param:
                case Source::Header:
                    raw = entry.raw;
                    present = entry.present;
                    break;
                case Source::Body: {
                    const detail::JsonValue* jv = body_value(entry.name);
                    if (jv) {
                        present = true;
                        raw = json_to_string(*jv);
                    }
                    break;
                }
            }

            std::string value;
            std::string err;
            if (!entry.rule.check(raw, present, value, err)) {
                errors_.push_back({key, err});
            } else if (!value.empty()) {
                values_[key] = std::move(value);
            }
        }

        // ⚠️ body 本身不是合法 JSON —— 这是**整体**的错，
        //    不是某一个字段的错。
        //
        //    所以单独报一条错误（而不是让每个 body 字段都报「缺失」，
        //    那样用户会看到一堆没头没脑的 "body.xxx 必填"）。
        if (!body_parse_error_.empty()) {
            errors_.push_back({"body", body_parse_error_});
        }
        return *this;
    }

private:
    enum class Source { Query, Param, Header, Body };

    struct Entry {
        Source source;
        std::string name;
        Rule rule;
        // 加规则那一刻抓下来的值副本（自有存储）。
        //
        // ⚠️ 不能留到 run() 再去问 Req —— Validator 可能活得比请求久
        //    （可拷贝 + 会被存到别处），那时候 Req 已经没了。
        std::string raw;
        bool present = false;
    };

    void add(std::string key, Source src, std::string_view name, Rule rule) {
        // ⚠️ 加了新规则 -> 之前的结果作废（需要重跑）。
        //    否则「先 ok() 再加规则」的写法会拿到过期的结果。
        ran_ = false;
        Entry e{src, std::string(name), std::move(rule), {}, false};
        // 现在就把值抓下来（请求此刻一定还活着）。
#ifndef MWS_VALIDATE_STANDALONE
        switch (src) {
            case Source::Query:
                if (req_) {
                    // 用 query_params() 判断存在性 ——
                    // req.query(name) 找不到时返回空视图，
                    // 分不清「没传」和「传了空值」。
                    e.raw = std::string(req_->query(name));
                    e.present = query_has(name);
                }
                break;
            case Source::Param:
                if (req_) {
                    e.raw = std::string(req_->param(name));
                    e.present = !e.raw.empty();
                }
                break;
            case Source::Header:
                if (req_) {
                    std::string_view h = req_->header(name);  // Req::header 已做小写归一化
                    e.raw = std::string(h);
                    e.present = !h.empty();
                }
                break;
            case Source::Body:
                // body 在 run() 里解析（要等所有规则都定下来）
                break;
        }
#else
        (void)src;
        (void)name;
#endif
        entries_.emplace_back(std::move(key), std::move(e));
    }

    // query 里有没有这个 key（区分「没传」和「传了空值」）
#ifndef MWS_VALIDATE_STANDALONE
    [[nodiscard]] bool query_has(std::string_view name) const {
        if (!req_) return false;
        for (auto& [k, v] : req_->query_params()) {
            if (k == name) return true;
        }
        return false;
    }
#endif

    // ---- body 相关 ----
    const detail::JsonValue* body_value(std::string_view name) {
        if (!parsed_body_) {
            parsed_body_ = true;
            if (has_body_ && !body_.empty()) {
                // ⚠️⚠️ 这里**必须** catch —— 否则整个服务器会被一个
                //    畸形 JSON body 直接打挂（拒绝服务）。
                //
                // 背景：
                //   JsonParser::parse() 遇到非法输入会 **throw**（fail() 抛
                //   std::runtime_error）。body 是**用户可控**的输入 ——
                //   一个 "{bad json" 就能触发。
                //
                //   之前这里**没有** try/catch，异常会一路逃出 handler，
                //   穿过 uWS 的 C 栈帧，最后触发 std::terminate ——
                //   **整个进程被杀死**（不是单个请求失败，是服务挂掉）。
                //
                //   同样的调用在 mws_client.hpp 里是有 try/catch 的
                //   （envelope_data / failed / envelope_string_field），
                //   唯独服务端这条路径漏了。
                //
                // 现在：解析失败记一条校验错误，返回 nullptr ——
                //   上层看到「body 里的字段取不到」，
                //   配合 required() 就会报 400，而不是崩服务。
                try {
                    detail::JsonParser p(body_);
                    body_dom_ = p.parse();
                } catch (const std::exception& e) {
                    body_parse_error_ = e.what();
                    body_dom_ = detail::JsonValue{};
                }
            }
        }
        if (body_dom_.type() != detail::JsonValue::Type::Object) return nullptr;
        return body_dom_.find(name);
    }

    static std::string json_to_string(const detail::JsonValue& j) {
        switch (j.type()) {
            case detail::JsonValue::Type::String:
                return static_cast<const std::string&>(j.str);
            case detail::JsonValue::Type::Number: {
                // 整数就输出整数（避免 1.0）
                //
                // ⚠️ 必须用 detail::double_to_ll() ——
                //   写成 `j.number == std::floor(j.number) && std::abs(j.number) < 9.2e18`
                //   看着没问题，但范围检查在**右边**：
                //   `floor(1e300)` 是 1e300，`==` 成立，
                //   然后才检查 `abs(1e300) < 9.2e18` -> false -> 不转换。
                //   看似安全，但这是「靠 && 短路救的」——
                //   万一有人调整条件顺序，就直接 UB 了。
                //
                // 用 double_to_ll：范围检查在转换**之前**，无死角。
                const double d = static_cast<double>(j.number);
                long long n = 0;
                if (detail::double_to_ll(d, n) && static_cast<double>(n) == d) {
                    std::string s; s.reserve(24); detail::append_int(s, n);
                    return s;
                }
                { std::string s; s.reserve(24); detail::append_double(s, d); return s; }
            }
            case detail::JsonValue::Type::Bool:
                return static_cast<bool>(j.boolean) ? "true" : "false";
            case detail::JsonValue::Type::Null:
                return "";
            case detail::JsonValue::Type::Array: {
                const auto& arr = static_cast<const detail::JsonValue::Array&>(j.array);
                std::string out = "[";
                for (size_t i = 0; i < arr.size(); ++i) {
                    if (i) out += ",";
                    out += json_to_string(arr[i]);
                }
                out += "]";
                return out;
            }
            case detail::JsonValue::Type::Object: {
                const auto& obj =
                    static_cast<const detail::JsonValue::Object&>(j.object);
                std::string out = "{";
                for (size_t i = 0; i < obj.size(); ++i) {
                    if (i) out += ",";
                    detail::json_escape(out, obj[i].first);
                    out += ":";
                    out += json_to_string(obj[i].second);
                }
                out += "}";
                return out;
            }
        }
        return "";
    }

    // 构造期借用的请求指针（**只在加规则期间有效**）。
    //
    // ⚠️ 这个指针**不能**被当成长期持有的引用：
    //    Validator 可拷贝、会被存到别处、可能活得比请求久。
    //    它只用于「加规则那一刻」把值抓成自有副本，
    //    之后 run() 完全不再碰它。
    //
    // 如果 Validator 被拷贝走了，这个指针会跟着一起拷 ——
    // 但那也只是「拷贝了一份指针」，真正被解引用的时机
    // 只在加规则时（那时候请求还活着）。
    // 为了更安全，拷贝之后不主动清空（清空会让「拷贝后再加规则」失效），
    // 而是靠「值已经抓下来了」来保证 run() 的安全性。
#ifndef MWS_VALIDATE_STANDALONE
    const Req* req_ = nullptr;
#endif
    std::string body_;
    bool has_body_ = false;
    bool parsed_body_ = false;
    detail::JsonValue body_dom_;
    // body 不是合法 JSON 时的错误信息（空 = 解析成功）
    std::string body_parse_error_;

    std::vector<std::pair<std::string, Entry>> entries_;
    // ⚠️ errors_ 在基类 detail::ErrorList<ValidationError> 里
    std::unordered_map<std::string, std::string, detail::TransparentStringHash, std::equal_to<>> values_;
    // 是否已经跑过校验（ok() 会据此决定要不要自动跑）
    bool ran_ = false;

    // 确保跑过一次（幂等）
    //
    // ⚠️ 用 const_cast 而不是把 ok() 改成非 const ——
    //    ok() 是最常被调的接口，让它非 const 会破坏现有代码
    //    （比如在 const Validator& 上调 ok()）。
    //
    //    run() 本身是幂等的（重跑会清空 errors_ 重来），
    //    所以这里直接调它没有副作用。
    void ensure_run() const {
        if (!ran_) {
            const_cast<Validator*>(this)->run();
        }
    }
};

// ===========================================================================
// 便捷入口
// ===========================================================================
#ifndef MWS_VALIDATE_STANDALONE
[[nodiscard]] inline Validator validate(const Req& req, std::string body = {}) {
    return Validator::for_request(req, std::move(body));
}
#endif

// ===========================================================================
// 路由级的校验声明
//
//   RouteValidation spec;
//   spec.param("id", req_i().min(1));
//   spec.body("email", req_s().required().email());
//
//   srv.post("/users/:id", [](const Req& req, Res& res) {
//       auto v = vrun(req, req.body(), spec);
//       if (!v.ok()) { res.bad_request(v.error_json()); return; }
//       ...
//   });
// ===========================================================================
struct RouteValidation {
    std::vector<std::pair<std::string, Rule>> params;
    std::vector<std::pair<std::string, Rule>> queries;
    std::vector<std::pair<std::string, Rule>> headers;
    std::vector<std::pair<std::string, Rule>> bodies;

    // ---- 链式声明 ----
    //
    //   RouteValidation spec;
    //   spec.param("id", req_i().min(1))
    //        .query("page", req_i().min(1))
    //        .body("email", req_s().email());
    //
    // 返回 *this —— 可以一直链下去。

    RouteValidation& param(std::string name, Rule rule) {
        params.emplace_back(std::move(name), std::move(rule));
        return *this;
    }
    RouteValidation& query(std::string name, Rule rule) {
        queries.emplace_back(std::move(name), std::move(rule));
        return *this;
    }
    RouteValidation& header(std::string name, Rule rule) {
        headers.emplace_back(std::move(name), std::move(rule));
        return *this;
    }
    RouteValidation& body(std::string name, Rule rule) {
        bodies.emplace_back(std::move(name), std::move(rule));
        return *this;
    }
};

// ===========================================================================
// 在 handler 里手动跑校验
//
//   auto v = vrun(req, body, spec);
//   if (!v.ok()) { res.bad_request(v.error_json()); return; }
// ===========================================================================
#ifndef MWS_VALIDATE_STANDALONE
inline Validator vrun(const Req& req, std::string body,
                      const RouteValidation& spec) {
    Validator v = Validator::for_request(req, std::move(body));
    for (auto& [name, rule] : spec.params) v.param(name, rule);
    for (auto& [name, rule] : spec.queries) v.query(name, rule);
    for (auto& [name, rule] : spec.headers) v.header(name, rule);
    for (auto& [name, rule] : spec.bodies) v.body(name, rule);
    v.run();
    return v;
}
#endif

}  // namespace valid

// 顶层别名（短一点）
using Validator = valid::Validator;
using ValidationError = valid::ValidationError;
using RouteValidation = valid::RouteValidation;
using valid::req_any;
using valid::req_b;
using valid::req_d;
using valid::req_i;
using valid::req_s;
#ifndef MWS_VALIDATE_STANDALONE
using valid::validate;
using valid::vrun;
#endif

}  // namespace mws

#endif // MWS_MOD_VALIDATE
