// ===========================================================================
// mws_router.hpp —— 路由约束（Route Constraints）
//
//   #include "mws.hpp"     // 已经自动包含本文件
//
// 路由约束让「参数类型」成为路由的一部分：
//
//   srv.get("/users/:id<int>", [](const mws::Req& req, mws::Res& res) {
//       // req.param_int("id") 保证是整数
//       int id = req.param_int("id").value_or(0);
//       res.text("user " + std::to_string(id));
//   });
//
// 支持的约束类型：
//   <int>     整数（可负）
//   <uint>    无符号整数
//   <float>   浮点数
//   <bool>    true / false / 0 / 1
//   <uuid>    UUID 格式（8-4-4-4-12）
//   <hex>     十六进制字符串
//   <slug>    小写字母数字加连字符
//   <alnum>   字母数字
//   <len=N>   长度正好 N
//   <min=N>   长度至少 N
//   <max=N>   长度最多 N
//   <min=1,max=10> 组合（用逗号分隔）
//
// 约束不满足时，请求不会进入 handler，而是返回 400。
// **不同约束的同名参数是不同的路由**，所以下面两条可以共存：
//   srv.get("/items/:id<int>",  ...);
//   srv.get("/items/:code<slug>", ...);
//
// ===========================================================================
#pragma once

#ifndef MWS_MOD_ROUTER
#define MWS_MOD_ROUTER

#include "mws_json.hpp"   // detail::json_escape（openapi_json 用）
#include "mws_str.hpp"    // detail::to_lower / trim / iequals

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace mws {

// ===========================================================================
// ParamConstraint —— 单个路由参数的约束
// ===========================================================================
struct ParamConstraint {
    // 约束类型
    enum class Kind {
        any,      // 无约束
        integer,  // int
        uinteger, // uint
        real,     // float
        boolean,  // bool
        uuid,     // uuid
        hex,      // hex
        slug,     // slug
        alnum,    // alnum
        length,   // 长度约束（len/min/max）
    };

    std::string name;              // 参数名（不含 : 和 <>）
    Kind kind = Kind::any;
    size_t min_len = 0;
    size_t max_len = 0;
    bool has_len = false;
    // max_len 是否已显式设置。
    //
    // 为什么需要这个标志？
    //   之前用「max_len == 0 表示不限」来区分，但这样一来
    //   "<len=0>"（长度正好 0）就变成了「长度不限」——
    //   结果 ":id<len=0>" 会匹配**任意长度**，完全失效。
    //
    // 现在「是否设置」和「设成什么值」是两件事：
    //   has_max_len == false -> 不限
    //   has_max_len == true  -> 严格不超过 max_len（包括 max_len == 0）
    bool has_max_len = false;
    // 这个参数**允许**取空值（长度为 0）。
    //
    // 为什么要单独一个标志？
    //   路由器在切段时会**跳过空段**（"/a//b" -> 2 段 "/a" "/b"）。
    //   这意味着「参数值为空」这件事在普通路由里**根本无法表达** ——
    //   "/x/:id" 永远匹配不到 "/x/"。
    //
    //   于是 "<len=0>" 这个约束就变成了**永远匹配不上**的死约束：
    //   用户写了 "/x/:id<len=0>"，以为能匹配空串，实际上 100% 404。
    //
    // 现在：只有显式允许空值的参数（min_len == 0 且设了长度约束）
    // 才参与「空段也算一段」的匹配逻辑，其他参数保持原有语义不变。
    bool may_be_empty = false;
    std::string pattern;           // 原始约束串（用于文档）
    // 约束串里出现了**不认识**的类型名时，记下来。
    //
    // 为什么要记？
    //   之前未知类型名（比如 ":id<bogus>"）会被**完全静默忽略** ——
    //   约束失效，路由照样匹配，"看起来生效了"其实是没生效。
    //   这种"打错字 = 约束消失"的行为在生产里非常危险。
    //
    // 现在保留下来，由 Server 在注册路由时告警（见 register_route_meta）。
    std::string unknown_type;      // 空 = 没有未知类型名

    // 校验一个值是否满足约束
    //
    // 结构：**类型检查 + 长度检查**（两者都要过）。
    //
    // 为什么不是二选一？
    //   约束串可以同时带类型和长度：":id<int,min=1,max=10>"。
    //   之前类型检查是直接 `return` 的 —— 长度限制被跳过。
    //   现在拆成两个独立步骤：
    //     1. 类型不匹配 -> false
    //     2. 长度不满足 -> false
    //   都没问题才 true。
    [[nodiscard]] bool matches(std::string_view v) const {
        if (!matches_type(v)) return false;

        // 长度约束（min / max / len）
        if (has_len) {
            if (v.size() < min_len) return false;
            if (has_max_len && v.size() > max_len) return false;
        }
        return true;
    }

private:
    // 只做类型检查（不含长度）
    [[nodiscard]] bool matches_type(std::string_view v) const {
        switch (kind) {
            case Kind::any:
                break;

            case Kind::integer: {
                if (v.empty()) return false;
                // 只允许可选的 - 和数字
                size_t i = (v[0] == '-') ? 1 : 0;
                if (i >= v.size()) return false;
                for (size_t j = i; j < v.size(); ++j) {
                    if (v[j] < '0' || v[j] > '9') return false;
                }
                return true;
            }
            case Kind::uinteger: {
                if (v.empty()) return false;
                for (char c : v) {
                    if (c < '0' || c > '9') return false;
                }
                return true;
            }
            case Kind::real: {
                if (v.empty()) return false;
                bool has_digit = false, has_dot = false;
                for (size_t i = 0; i < v.size(); ++i) {
                    char c = v[i];
                    if (c == '-' || c == '+') {
                        if (i != 0) return false;
                        continue;
                    }
                    if (c == '.') {
                        if (has_dot) return false;
                        has_dot = true;
                        continue;
                    }
                    if (c < '0' || c > '9') return false;
                    has_digit = true;
                }
                return has_digit;
            }
            case Kind::boolean: {
                return v == "true" || v == "false" || v == "0" || v == "1" ||
                       v == "True" || v == "False";
            }
            case Kind::uuid: {
                // 8-4-4-4-12
                static const size_t groups[] = {8, 4, 4, 4, 12};
                size_t pos = 0;
                for (int g = 0; g < 5; ++g) {
                    if (g > 0) {
                        if (pos >= v.size() || v[pos] != '-') return false;
                        ++pos;
                    }
                    for (size_t k = 0; k < groups[g]; ++k) {
                        if (pos >= v.size()) return false;
                        char c = v[pos++];
                        bool hex = (c >= '0' && c <= '9') ||
                                   (c >= 'a' && c <= 'f') ||
                                   (c >= 'A' && c <= 'F');
                        if (!hex) return false;
                    }
                }
                return pos == v.size();
            }
            case Kind::hex: {
                if (v.empty()) return false;
                for (char c : v) {
                    bool hex = (c >= '0' && c <= '9') ||
                               (c >= 'a' && c <= 'f') ||
                               (c >= 'A' && c <= 'F');
                    if (!hex) return false;
                }
                return true;
            }
            case Kind::slug: {
                if (v.empty()) return false;
                for (size_t i = 0; i < v.size(); ++i) {
                    char c = v[i];
                    bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                              c == '-';
                    if (!ok) return false;
                }
                return true;
            }
            case Kind::alnum: {
                if (v.empty()) return false;
                for (char c : v) {
                    bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                              (c >= '0' && c <= '9');
                    if (!ok) return false;
                }
                return true;
            }
            case Kind::length:
                break;
        }
        return true;
    }

public:
    // 类型名（文档用）
    [[nodiscard]] std::string type_name() const {
        switch (kind) {
            case Kind::any:      return "string";
            case Kind::integer:  return "integer";
            case Kind::uinteger: return "integer";
            case Kind::real:     return "number";
            case Kind::boolean:  return "boolean";
            case Kind::uuid:     return "uuid";
            case Kind::hex:      return "hex";
            case Kind::slug:     return "slug";
            case Kind::alnum:    return "alnum";
            case Kind::length:   return "string";
        }
        return "string";
    }
};

// ===========================================================================
// RouteMeta —— 路由元数据
// ===========================================================================
struct RouteMeta {
    std::string method;          // "GET" / "POST" / ...
    std::string path;            // 原始路径（含约束语法）
    std::string tag;             // 标签分组（默认 ""）
    std::string summary;         // 一句话说明
    std::string description;     // 详细说明
    std::string version;         // 版本号（默认 ""）
    bool deprecated = false;
    std::vector<std::string> params;   // 参数名列表（按出现顺序）
    std::vector<ParamConstraint> constraints;

    // 该路由的参数约束（按名字索引）
    [[nodiscard]] const ParamConstraint* constraint(std::string_view name) const {
        for (auto& c : constraints) {
            if (c.name == name) return &c;
        }
        return nullptr;
    }
};

// ===========================================================================
// 约束解析
// ===========================================================================
namespace detail_route {

// 解析 "int" / "uint" / "len=3" / "min=2,max=8" 这类约束串
//
// 语法：<类型名> [, <key>=<数字> ...]
//   类型名（可选，可识别）：int / uint / float|double|number / bool|boolean
//                          / uuid / hex / slug / alnum
//   key=value（可选）：len=N（精确长度）/ min=N（最小长度）/ max=N（最大长度）
//
// 注意：没写类型名时，len/min/max 会自动把类型设成 length。
inline bool parse_constraint_spec(std::string_view spec,
                                  ParamConstraint& out) {
    if (spec.empty()) return true;

    // 先按逗号拆开：类型名 + 若干 key=value
    size_t start = 0;
    bool first = true;
    //
    // 记住「有没有显式指定类型名」。
    //
    // 为什么需要这个标记？
    //   约束串可以是 "<int,min=1>" —— 既有类型又有长度限制。
    //   如果 len/min/max 的处理里无条件把 kind 设成 length，
    //   就会把 int 的类型检查**覆盖掉**：
    //     ":id<int,min=1>" -> 变成纯长度约束 -> "abc" 也能通过！
    //
    // 所以：只有「没写类型名」时，len/min/max 才把类型设成 length。
    bool has_explicit_kind = false;
    while (start <= spec.size()) {
        size_t comma = spec.find(',', start);
        std::string_view part = (comma == std::string_view::npos)
                                    ? spec.substr(start)
                                    : spec.substr(start, comma - start);

        if (!part.empty()) {
            if (first) {
                first = false;
                // 第一个字段可能是类型名，也可能是 "len=5" 这种 kv。
                // 是 kv 就落到下面的统一处理逻辑。
                auto apply_type = [&](std::string_view name) {
                    if (name == "int") out.kind = ParamConstraint::Kind::integer;
                    else if (name == "uint") out.kind = ParamConstraint::Kind::uinteger;
                    else if (name == "float" || name == "double" || name == "number")
                        out.kind = ParamConstraint::Kind::real;
                    else if (name == "bool" || name == "boolean")
                        out.kind = ParamConstraint::Kind::boolean;
                    else if (name == "uuid") out.kind = ParamConstraint::Kind::uuid;
                    else if (name == "hex") out.kind = ParamConstraint::Kind::hex;
                    else if (name == "slug") out.kind = ParamConstraint::Kind::slug;
                    else if (name == "alnum") out.kind = ParamConstraint::Kind::alnum;
                    else return false;  // 不是已知类型名
                    has_explicit_kind = true;
                    return true;
                };

                // 没有 '=' 的字段才可能是类型名
                //
                // ⚠️ 未知类型名不能静默忽略：
                //    ":id<bogus>" 如果被忽略，约束就消失了，
                //    路由会匹配任何值 —— 打错一个字的代价是整条路由失去防护。
                //    所以这里记下来，交给 Server 注册时告警。
                if (part.find('=') == std::string_view::npos) {
                    if (apply_type(part)) {
                        if (comma == std::string_view::npos) break;
                        start = comma + 1;
                        continue;
                    }
                    // 不是已知类型名 —— 记下来（第一个未知名就够了）
                    if (out.unknown_type.empty()) {
                        out.unknown_type = std::string(part);
                    }
                    if (comma == std::string_view::npos) break;
                    start = comma + 1;
                    continue;
                }
            }

            // ---- key=value 规格 ----
            size_t eq = part.find('=');
            if (eq != std::string_view::npos) {
                std::string_view key = part.substr(0, eq);
                std::string_view val = part.substr(eq + 1);
                long long n = 0;
                auto [ptr, ec] = std::from_chars(val.data(),
                                                val.data() + val.size(), n);
                // ⚠️ 必须检查 n >= 0：
                //    (size_t)(-5) 是个巨大的数（1.8e19），
                //    min_len 变成它之后 `v.size() < min_len` 永远成立
                //    -> 路由**永远匹配不上**（静默失效，很难查）。
                //    负数长度约束直接当无效规格忽略。
                if (ec == std::errc{} && n >= 0) {
                    // 注意：**不覆盖**已显式指定的类型
                    // （"<int,min=1>" 里的 int 要保留 ——
                    //   否则类型检查会被长度检查顶掉，
                    //   "abc" 就能通过 :id<int,min=1>）
                    auto set_kind_length = [&]() {
                        if (!has_explicit_kind) {
                            out.kind = ParamConstraint::Kind::length;
                        }
                    };

                    if (key == "len") {
                        set_kind_length();
                        out.has_len = true;
                        out.min_len = static_cast<size_t>(n);
                        out.max_len = static_cast<size_t>(n);
                        out.has_max_len = true;
                        // len=0 表示「长度正好 0」——
                        // 也就是这个参数**允许取空值**。
                        // 不标记的话路由器会跳过空段，这条路由永远匹配不上。
                        out.may_be_empty = (n == 0);
                    } else if (key == "min") {
                        set_kind_length();
                        out.has_len = true;
                        out.min_len = static_cast<size_t>(n);
                        // min=0 同样允许空值（长度下界是 0）。
                        if (n == 0) out.may_be_empty = true;
                    } else if (key == "max") {
                        set_kind_length();
                        out.has_len = true;
                        out.max_len = static_cast<size_t>(n);
                        out.has_max_len = true;
                        // max=0 只允许长度 0 —— 也是允许空值。
                        if (n == 0) out.may_be_empty = true;
                    }
                }
            }
        }
        if (comma == std::string_view::npos) break;
        start = comma + 1;
    }
    return true;
}

// 解析路径 "/users/:id<int>/posts/:pid" -> 段列表
struct PathSegment {
    bool is_param = false;
    std::string literal;     // 非参数段
    std::string param_name;  // 参数名
    ParamConstraint constraint;
};

inline std::vector<PathSegment> parse_path(std::string_view path) {
    std::vector<PathSegment> segs;
    size_t i = 0;
    while (i <= path.size()) {
        size_t slash = path.find('/', i);
        std::string_view part = (slash == std::string_view::npos)
                                    ? path.substr(i)
                                    : path.substr(i, slash - i);
        if (!part.empty()) {
            if (part[0] == ':') {
                PathSegment s;
                s.is_param = true;
                // :name<spec>
                size_t lt = part.find('<');
                if (lt != std::string_view::npos) {
                    size_t gt = part.rfind('>');
                    s.param_name = std::string(part.substr(1, lt - 1));
                    if (gt != std::string_view::npos && gt > lt) {
                        s.constraint.pattern = std::string(
                            part.substr(lt + 1, gt - lt - 1));
                        parse_constraint_spec(s.constraint.pattern,
                                              s.constraint);
                    }
                } else {
                    s.param_name = std::string(part.substr(1));
                }
                s.constraint.name = s.param_name;
                segs.push_back(std::move(s));
            } else {
                PathSegment s;
                s.literal = std::string(part);
                segs.push_back(std::move(s));
            }
        }
        if (slash == std::string_view::npos) break;
        i = slash + 1;
    }
    return segs;
}

// 生成「给 uWS 用的」路径（去掉约束语法，uWS 只认 :name）
//
// 注意：uWS 的路由是按「段的个数 + 字面量」匹配的，
// 所有的 ":xxx" 参数段都被当成同一个东西（uWS 内部把参数名抹成 ":"）。
// 所以 "/users/:id<int>" 和 "/users/:name<slug>" 在 uWS 看来是**同一条路由**。
//
// 解决：带约束的路由**不走 uWS 的路由表**，而是由 mws 自己的约束路由器
//       处理（见 Server::dispatch_constraint_routes）。
//       只有**没有约束**的路由才注册到 uWS。
inline std::string uws_pattern(std::string_view path) {
    std::string out;
    out.reserve(path.size());
    size_t i = 0;
    while (i < path.size()) {
        if (path[i] == ':') {
            size_t lt = path.find('<', i);
            size_t seg_end = path.find('/', i);
            size_t name_end = (lt != std::string_view::npos &&
                               (seg_end == std::string_view::npos || lt < seg_end))
                                  ? lt : seg_end;
            out += path.substr(i, name_end - i);
            // 跳过 <...>
            if (lt != std::string_view::npos &&
                (seg_end == std::string_view::npos || lt < seg_end)) {
                size_t gt = path.find('>', lt);
                if (gt != std::string_view::npos) {
                    i = gt + 1;
                    continue;
                }
            }
            i = (name_end == std::string_view::npos) ? path.size() : name_end;
            continue;
        }
        out += path[i];
        ++i;
    }
    return out;
}

}  // namespace detail_route

// ===========================================================================
// RouteBuilder —— 链式设置路由元数据
//
// 用法：
//   srv.get("/users/:id<int>", handler,
//           .tag("users")
//           .summary("查用户"));
//
// 这个类型由 Server::get() 等函数的返回类型提供。
// ===========================================================================
class RouteBuilder {
public:
    RouteBuilder(std::string method, std::string path)
        : method_(std::move(method)), path_(std::move(path)) {}

    RouteBuilder& tag(std::string t) {
        meta_.tag = std::move(t);
        return *this;
    }

    RouteBuilder& summary(std::string s) {
        meta_.summary = std::move(s);
        return *this;
    }

    RouteBuilder& description(std::string d) {
        meta_.description = std::move(d);
        return *this;
    }

    RouteBuilder& version(std::string v) {
        meta_.version = std::move(v);
        return *this;
    }

    RouteBuilder& deprecated(bool v = true) {
        meta_.deprecated = v;
        return *this;
    }

    // ---- 访问内部（Server 用）----
    const std::string& method() const { return method_; }
    const std::string& path() const { return path_; }
    RouteMeta& meta() { return meta_; }
    const RouteMeta& meta() const { return meta_; }

private:
    std::string method_;
    std::string path_;
    RouteMeta meta_;
};

// ===========================================================================
// RouteSupport —— 路由元数据（反射 / 文档生成）
//
// Server 继承它，从而获得 routes() / openapi_json() 等能力。
// ===========================================================================
class RouteSupport {
public:
    // ---- 读取路由表 ----
    const std::vector<RouteMeta>& routes() const { return route_meta_; }

    // 按标签筛选路由
    [[nodiscard]] std::vector<RouteMeta> routes_by_tag(std::string_view tag) const {
        std::vector<RouteMeta> out;
        for (auto& m : route_meta_) {
            if (m.tag == tag) out.push_back(m);
        }
        return out;
    }

    // 按方法筛选
    [[nodiscard]] std::vector<RouteMeta> routes_by_method(std::string_view method) const {
        std::vector<RouteMeta> out;
        for (auto& m : route_meta_) {
            if (m.method == method) out.push_back(m);
        }
        return out;
    }

    // ---- OpenAPI 风格的文档 ----
    //
    // 生成一个简单的 JSON（不是完整 OpenAPI，但足够做接口列表 / 调试用）。
    [[nodiscard]] std::string openapi_json() const {
        // 用 mws_json.hpp 的转义，不自己拼字符串 ——
        // 之前这里有一份自己的 escape_json，和 json_escape 重复，
        // 而且两边对控制字符的处理不完全一致，容易写出非法 JSON。
        std::string out;
        out.reserve(256 + route_meta_.size() * 256);
        out += "{\n  \"routes\": [\n";
        bool first = true;
        for (auto& m : route_meta_) {
            if (!first) out += ",\n";
            first = false;
            out += "    {\n";
            out += "      \"method\": ";   detail::json_escape(out, m.method);   out += ",\n";
            out += "      \"path\": ";     detail::json_escape(out, m.path);     out += ",\n";
            out += "      \"tag\": ";      detail::json_escape(out, m.tag);      out += ",\n";
            out += "      \"summary\": ";  detail::json_escape(out, m.summary);  out += ",\n";
            out += "      \"description\": ";
            detail::json_escape(out, m.description);
            out += ",\n";
            out += "      \"version\": ";  detail::json_escape(out, m.version);  out += ",\n";
            out += "      \"deprecated\": ";
            out += m.deprecated ? "true" : "false";
            out += ",\n";
            out += "      \"params\": [";
            bool pfirst = true;
            for (auto& c : m.constraints) {
                if (!pfirst) out += ", ";
                pfirst = false;
                out += "{\"name\": ";
                detail::json_escape(out, c.name);
                out += ", \"type\": ";
                detail::json_escape(out, c.type_name());
                out += ", \"constraint\": ";
                detail::json_escape(out, c.pattern);
                out += "}";
            }
            out += "]\n    }";
        }
        out += "\n  ]\n}";
        return out;
    }

protected:
    void add_route_meta(RouteMeta meta) {
        route_meta_.push_back(std::move(meta));
    }

    std::vector<RouteMeta> route_meta_;
};

}  // namespace mws

#endif // MWS_MOD_ROUTER
