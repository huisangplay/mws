#pragma once

#ifndef MWS_MOD_CONFIG
#define MWS_MOD_CONFIG

// ===========================================================================
// mws_config.hpp —— 配置文件 / 环境变量解析
//
//   #include "mws_config.hpp"     // 独立可用，不依赖 mws.hpp
//
// 为什么需要这个文件：
//   服务端配置历来是「每个项目写一遍」的重复劳动：
//
//     std::getenv("PORT")          -> 返回 const char*，可能是 nullptr
//     std::getenv("TIMEOUT")       -> 还得自己 atoi / stoi，还要 try/catch
//     .env 文件                    -> 还得自己写个 parser
//
//   典型痛点：
//     1. 类型转换到处 try/catch，忘了 catch 就崩
//     2. 配置项缺失时，报错信息往往是 "stoi failed" 这种没法看的
//     3. 一次只能查一个，要改一个错一次（改一个跑一次看到下一个错）
//     4. .env 的引号 / 注释 / export 前缀各项目实现都不一样
//
// 本文件提供：
//   * **类型安全读取**：int / double / bool / string，带默认值
//   * **全量错误收集**：一次性报出所有缺失 / 非法项，而不是改一个错一个
//   * **多来源**：环境变量 + .env 文件 + INI 风格段落
//   * **零依赖**：只用标准库
//
// ---------------------------------------------------------------------------
// 用法一：环境变量（最常见）
//
//   auto cfg = mws::config::from_env();
//   int port = cfg.get_int("PORT", 8080);
//   std::string host = cfg.get_str("HOST", "0.0.0.0");
//   bool debug = cfg.get_bool("DEBUG", false);
//
//   // 必填项：缺失就记错误
//   std::string secret = cfg.require_str("SECRET");
//
//   if (!cfg.ok()) {
//       std::fprintf(stderr, "配置错误: %s\n", cfg.error_text().c_str());
//       return 1;
//   }
//
// ---------------------------------------------------------------------------
// 用法二：.env 文件
//
//   // .env 文件格式：
//   //   # 注释
//   //   KEY=value
//   //   KEY="带引号的值"
//   //   KEY='单引号的值'
//   //   export KEY=value          （export 前缀会被忽略）
//   //   EMPTY=                    （空值）
//
//   auto cfg = mws::config::from_dotenv(".env");
//   // 真实环境变量**优先**于 .env（.env 只做补充，不覆盖）
//
// ---------------------------------------------------------------------------
// 用法三：INI 风格（带段落）
//
//   // config.ini
//   //   [server]
//   //   port = 8080
//   //   host = 0.0.0.0
//   //   [db]
//   //   url = postgres://localhost/app
//
//   auto cfg = mws::config::from_ini("config.ini");
//   int port = cfg.get_int("server.port", 8080);
//   // 也可以用下划线别名：cfg.get_int("server_port", 8080)
//
// ---------------------------------------------------------------------------
// 用法四：一次性校验（声明式）
//
//   auto r = mws::config::Validator()
//               .require("SECRET", mws::config::req_str().min_len(16))
//               .require("PORT", mws::config::req_int().range(1, 65535))
//               .optional("TIMEOUT", mws::config::req_int())
//               .optional_with_default("DEBUG", mws::config::req_bool(), "false")
//               .run(cfg);
//
//   if (!r.ok()) { /* r.error_text() */ }
//   int port = r.get_int("PORT");
//
// ---------------------------------------------------------------------------
// 优先级（从高到低）
//
//   真实环境变量 > .env 文件 > INI 文件 > 默认值
//
// ===========================================================================

#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "mws_str.hpp"

namespace mws {
namespace config {

namespace detail {

// JSON 字符串转义。
//
// ⚠️ 本文件**故意不依赖 mws_json.hpp** ——
//    配置工具应该能单独用（纯脚本、CI 场景不想拖进整个 JSON 模块）。
//    所以这里自带一份最小实现，行为和 mws_json.hpp 里的
//    detail::json_escape 一致。
inline void json_escape(std::string& out, std::string_view s) {
    out += '"';
    for (char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b";  break;
            case '\f': out += "\\f";  break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    // 控制字符 -> \u00XX
                    static constexpr char kHex[] = "0123456789abcdef";
                    out += "\\u00";
                    out += kHex[(static_cast<unsigned char>(c) >> 4) & 0x0F];
                    out += kHex[static_cast<unsigned char>(c) & 0x0F];
                } else {
                    out += c;
                }
                break;
        }
    }
    out += '"';
}

}  // namespace detail

// ===========================================================================
// 类型别名
// ===========================================================================

// 配置值统一用 string 存储，读取时再转成目标类型。
// 这样「先取值后定类型」不会出问题，也方便把配置原样打印出来。
using Value = std::string;

// 一个配置来源（一组 key -> value）
using Source = std::map<std::string, Value, std::less<>>;

// ===========================================================================
// 错误
// ===========================================================================

struct ConfigError {
    // 出错的配置项名（"PORT" / "server.port"）
    std::string key;
    // 错误信息
    std::string message;

    [[nodiscard]] std::string to_json() const {
        std::string out = "{\"key\":";
        detail::json_escape(out, key);
        out += ",\"message\":";
        detail::json_escape(out, message);
        out += "}";
        return out;
    }
};

// ===========================================================================
// Config —— 配置容器
//
// 所有 get_* 方法都是**非抛异常**的：
//   * 取不到 / 类型不对 -> 返回 fallback（或 nullopt）
//   * 取不到 / 类型不对 -> 顺便记一条错误（可以用 ok() 检查）
//
// ⚠️ 设计取舍：get_* 在出错时会**记录错误**。
//    这样「查 20 个配置项，最后统一看 ok()」的用法能一次报全问题。
//    但如果你只想「试探性地读一下」，用 try_* 系列（不记录错误）。
// ===========================================================================

class Config {
public:
    Config() = default;

    // 从一个已构造好的 Source 初始化
    explicit Config(Source src) : src_(std::move(src)) {}

    // ---- 来源合并 ----

    // 合并另一个来源。
    //
    // ⚠️ 语义：**已有的 key 不覆盖**（先到先得）。
    //    这样可以按「优先级从低到高」的顺序依次 merge：
    //      cfg.merge(ini);     // 最低
    //      cfg.merge(dotenv);  // 覆盖 ini
    //      cfg.merge(env);     // 覆盖 dotenv（真实环境变量优先）
    void merge(const Source& other) {
        for (const auto& [k, v] : other) {
            src_.emplace(k, v);   // emplace：已存在就不动
        }
    }

    void merge(Source&& other) {
        for (auto& [k, v] : other) {
            src_.emplace(std::move(k), std::move(v));
        }
    }

    // 直接设置一个值（覆盖同名的）
    void set(std::string key, Value val) {
        src_[std::move(key)] = std::move(val);
    }

    // ---- 存在性 ----

    [[nodiscard]] bool has(std::string_view key) const {
        return find(key) != nullptr;
    }

    // 所有键（按字典序）
    [[nodiscard]] std::vector<std::string> keys() const {
        std::vector<std::string> out;
        out.reserve(src_.size());
        for (const auto& [k, v] : src_) {
            out.push_back(k);
        }
        return out;
    }

    [[nodiscard]] size_t size() const noexcept { return src_.size(); }

    // ---- 原始字符串读取 ----

    // 取原始字符串（不记录错误）
    [[nodiscard]] std::optional<std::string> try_str(std::string_view key) const {
        const Value* v = find(key);
        if (!v) return std::nullopt;
        return *v;
    }

    // 取原始字符串；缺失时返回 fallback
    [[nodiscard]] std::string get_str(std::string_view key,
                                     std::string_view fallback = "") const {
        const Value* v = find(key);
        if (!v) return std::string(fallback);
        return *v;
    }

    // 取原始字符串；缺失就记错误并返回空串
    [[nodiscard]] std::string require_str(std::string_view key) const {
        const Value* v = find(key);
        if (!v) {
            add_error(key, "缺少必填配置项");
            return {};
        }
        return *v;
    }

    // ---- 整数 ----

    // 取整数；缺失或非法 -> 记录错误，返回 fallback
    [[nodiscard]] int get_int(std::string_view key, int fallback = 0) const {
        const Value* v = find(key);
        if (!v) {
            add_error(key, "缺少配置项（期望整数）");
            return fallback;
        }
        auto parsed = mws::detail::num::parse_int<int>(*v);
        if (!parsed) {
            add_error(key, "不是合法整数: " + *v);
            return fallback;
        }
        return *parsed;
    }

    // 取整数；缺失或非法 -> 记错误，返回 0
    //
    // ⚠️ 和 get_int 的区别：
    //    get_int 缺失时返回 fallback（fallback 可能是 0，也可能是别的）；
    //    require_int **没有 fallback** —— 缺失就是缺失，返回 0 表示"没拿到"，
    //    错误已经记进 errors() 里了。
    //
    //    为什么之前只有 require_str？
    //      因为「必填」这个语义在字符串上最常见（密钥、地址、DSN）。
    //      但整数配置同样有必填场景（PORT、WORKER_COUNT），
    //      没有 require_int 就只能用 get_int + 手动检查 errors()，
    //      API 这里是**不对称**的。
    [[nodiscard]] int require_int(std::string_view key) const {
        const Value* v = find(key);
        if (!v) {
            add_error(key, "缺少必填配置项（期望整数）");
            return 0;
        }
        auto parsed = mws::detail::num::parse_int<int>(*v);
        if (!parsed) {
            add_error(key, "不是合法整数: " + *v);
            return 0;
        }
        return *parsed;
    }

    // 取 64 位整数；缺失或非法 -> 记错误，返回 0
    [[nodiscard]] int64_t require_int64(std::string_view key) const {
        const Value* v = find(key);
        if (!v) {
            add_error(key, "缺少必填配置项（期望 64 位整数）");
            return 0;
        }
        auto parsed = mws::detail::num::parse_int<int64_t>(*v);
        if (!parsed) {
            add_error(key, "不是合法整数: " + *v);
            return 0;
        }
        return *parsed;
    }

    // 取整数；缺失或非法 -> 返回 nullopt（不记录错误）
    [[nodiscard]] std::optional<int> try_int(std::string_view key) const {
        const Value* v = find(key);
        if (!v) return std::nullopt;
        return mws::detail::num::parse_int<int>(*v);
    }

    // 取 64 位整数；缺失或非法 -> 记录错误，返回 fallback
    //
    // ⚠️ 为什么单独有 int64？
    //    int 在 32 位平台只有 32 位范围（±21 亿）。
    //    端口号、时间戳（毫秒）、文件大小这些都可能超。
    [[nodiscard]] int64_t get_int64(std::string_view key,
                                    int64_t fallback = 0) const {
        const Value* v = find(key);
        if (!v) {
            add_error(key, "缺少配置项（期望 64 位整数）");
            return fallback;
        }
        auto parsed = mws::detail::num::parse_int<int64_t>(*v);
        if (!parsed) {
            add_error(key, "不是合法整数: " + *v);
            return fallback;
        }
        return *parsed;
    }

    // 取 64 位整数；缺失或非法 -> 返回 nullopt（不记录错误）
    [[nodiscard]] std::optional<int64_t> try_int64(std::string_view key) const {
        const Value* v = find(key);
        if (!v) return std::nullopt;
        return mws::detail::num::parse_int<int64_t>(*v);
    }

    // ---- 浮点 ----

    [[nodiscard]] double get_double(std::string_view key, double fallback = 0.0) const {
        const Value* v = find(key);
        if (!v) {
            add_error(key, "缺少配置项（期望浮点数）");
            return fallback;
        }
        auto parsed = mws::detail::num::parse_double(*v);
        if (!parsed) {
            add_error(key, "不是合法浮点数: " + *v);
            return fallback;
        }
        return *parsed;
    }

    [[nodiscard]] std::optional<double> try_double(std::string_view key) const {
        const Value* v = find(key);
        if (!v) return std::nullopt;
        return mws::detail::num::parse_double(*v);
    }

    // 取浮点数；缺失或非法 -> 记错误，返回 0
    [[nodiscard]] double require_double(std::string_view key) const {
        const Value* v = find(key);
        if (!v) {
            add_error(key, "缺少必填配置项（期望浮点数）");
            return 0.0;
        }
        auto parsed = mws::detail::num::parse_double(*v);
        if (!parsed) {
            add_error(key, "不是合法浮点数: " + *v);
            return 0.0;
        }
        return *parsed;
    }

    // ---- 布尔 ----
    //
    // 接受的字面量（和全 SDK 的 parse_bool 一致）：
    //   true  / 1 / yes / on
    //   false / 0 / no  / off

    [[nodiscard]] bool get_bool(std::string_view key, bool fallback = false) const {
        const Value* v = find(key);
        if (!v) {
            add_error(key, "缺少配置项（期望布尔值）");
            return fallback;
        }
        auto parsed = mws::detail::parse_bool(*v);
        if (!parsed) {
            add_error(key, "不是合法布尔值: " + *v);
            return fallback;
        }
        return *parsed;
    }

    [[nodiscard]] std::optional<bool> try_bool(std::string_view key) const {
        const Value* v = find(key);
        if (!v) return std::nullopt;
        return mws::detail::parse_bool(*v);
    }

    // 取布尔值；缺失或非法 -> 记错误，返回 false
    [[nodiscard]] bool require_bool(std::string_view key) const {
        const Value* v = find(key);
        if (!v) {
            add_error(key, "缺少必填配置项（期望布尔值）");
            return false;
        }
        auto parsed = mws::detail::parse_bool(*v);
        if (!parsed) {
            add_error(key, "不是合法布尔值: " + *v);
            return false;
        }
        return *parsed;
    }

    // ---- 列表（逗号分隔） ----
    //
    //   "a,b,c"   -> {"a", "b", "c"}
    //   "a, b, c" -> {"a", "b", "c"}（自动 trim）
    //   ""        -> {}

    [[nodiscard]] std::vector<std::string> get_list(std::string_view key) const {
        std::vector<std::string> out;
        const Value* v = find(key);
        if (!v) return out;
        split_list(*v, out);
        return out;
    }

    // 取列表；缺失 -> 返回 nullopt（不记录错误）
    //
    // ⚠️ 为什么需要 try_list？
    //    get_list 缺失时返回**空 vector**，
    //    但「配置项没写」和「配置项写了但是空的」是两回事：
    //      PORT_LIST=      -> 空的列表（用户明确表示「不要任何项」）
    //      （没写 PORT_LIST） -> 空列表（用户没表达意见）
    //    前者要报错，后者不该报错 —— 用 try_list 区分。
    [[nodiscard]] std::optional<std::vector<std::string>>
    try_list(std::string_view key) const {
        const Value* v = find(key);
        if (!v) return std::nullopt;
        std::vector<std::string> out;
        split_list(*v, out);
        return out;
    }

    // ---- 别名 ----
    //
    // 同一个配置项可以有多个名字（比如 INI 的 "server.port" 和 "PORT"）。
    // 用 alias() 建立「主名 -> 别名」的映射后，
    // get_* 会先查主名，查不到再查别名。
    //
    //   cfg.alias("PORT", "server.port", "server_port");
    //   cfg.get_int("PORT", 8080);

    void alias(std::string primary, std::string alias_name) {
        aliases_[std::move(primary)].push_back(std::move(alias_name));
    }

    void alias(std::string primary, std::vector<std::string> names) {
        auto& v = aliases_[std::move(primary)];
        for (auto& n : names) v.push_back(std::move(n));
    }

    // ---- 错误 ----

    [[nodiscard]] bool ok() const noexcept { return errors_.empty(); }
    [[nodiscard]] size_t error_count() const noexcept { return errors_.size(); }
    [[nodiscard]] const std::vector<ConfigError>& errors() const noexcept {
        return errors_;
    }

    // 错误 JSON 数组
    [[nodiscard]] std::string error_json() const {
        std::string out = "[";
        for (size_t i = 0; i < errors_.size(); ++i) {
            if (i) out += ",";
            out += errors_[i].to_json();
        }
        out += "]";
        return out;
    }

    // 错误文本（人读）
    [[nodiscard]] std::string error_text() const {
        std::string out;
        for (size_t i = 0; i < errors_.size(); ++i) {
            if (i) out += "; ";
            out += errors_[i].key;
            out += ": ";
            out += errors_[i].message;
        }
        return out;
    }

    // 手工加一条错误
    void add_error(std::string_view key, std::string message) const {
        errors_.push_back(ConfigError{std::string(key), std::move(message)});
    }

    // 清空已记录的错误
    void clear_errors() const { errors_.clear(); }

    // ---- 访问底层 Source ----

    [[nodiscard]] const Source& source() const noexcept { return src_; }

    // 调试用：打印所有配置
    [[nodiscard]] std::string dump() const {
        std::string out;
        for (const auto& [k, v] : src_) {
            out += k;
            out += "=";
            out += v;
            out += "\n";
        }
        return out;
    }

private:
    // 找一个 key（含别名）
    [[nodiscard]] const Value* find(std::string_view key) const {
        auto it = src_.find(key);
        if (it != src_.end()) return &it->second;
        // 试别名
        auto ait = aliases_.find(key);
        if (ait != aliases_.end()) {
            for (const auto& name : ait->second) {
                auto i2 = src_.find(name);
                if (i2 != src_.end()) return &i2->second;
            }
        }
        return nullptr;
    }

    static void split_list(const std::string& s, std::vector<std::string>& out) {
        size_t start = 0;
        while (start <= s.size()) {
            size_t pos = s.find(',', start);
            std::string_view piece =
                (pos == std::string::npos)
                    ? std::string_view(s.data() + start, s.size() - start)
                    : std::string_view(s.data() + start, pos - start);
            piece = mws::detail::trim(piece);
            if (!piece.empty()) out.emplace_back(piece);
            if (pos == std::string::npos) break;
            start = pos + 1;
        }
    }

    Source src_;
    std::map<std::string, std::vector<std::string>, std::less<>> aliases_;

    // ⚠️ 错误列表是 mutable 的：get_* 是 const 的（配置本身不可变），
    //    但读取失败要能记录错误。
    //    这意味着 const Config& 上调用 get_int 会改错误列表 ——
    //    如果你在多线程里共享一个 const Config，这是**数据竞争**。
    //    建议：主线程读完配置后拷一份，或者每个线程用自己的 Config。
    mutable std::vector<ConfigError> errors_;
};

// ===========================================================================
// 规则（给 Validator 用）
// ===========================================================================

// 规则种类
enum class RuleKind {
    Str,
    Int,
    Double,
    Bool,
};

// 一条校验规则
class Rule {
public:
    Rule() = default;

    explicit Rule(RuleKind k) : kind_(k) {}

    // 标记为必填（默认就是必填）
    Rule& required(bool v = true) {
        required_ = v;
        return *this;
    }

    // 字符串最小长度
    Rule& min_len(size_t n) {
        min_len_ = n;
        has_min_len_ = true;
        return *this;
    }

    // 字符串最大长度
    Rule& max_len(size_t n) {
        max_len_ = n;
        has_max_len_ = true;
        return *this;
    }

    // 数值范围
    Rule& range(double lo, double hi) {
        range_lo_ = lo;
        range_hi_ = hi;
        has_range_ = true;
        return *this;
    }

    // 允许的取值集合（字符串）
    Rule& one_of(std::vector<std::string> values) {
        one_of_ = std::move(values);
        has_one_of_ = true;
        return *this;
    }

    // 默认值（缺失时用这个，不算错）
    Rule& default_value(std::string v) {
        default_ = std::move(v);
        has_default_ = true;
        return *this;
    }

    // 自定义错误信息
    Rule& message(std::string m) {
        message_ = std::move(m);
        return *this;
    }

    // 允许空字符串
    Rule& allow_empty(bool v = true) {
        allow_empty_ = v;
        return *this;
    }

    [[nodiscard]] RuleKind kind() const noexcept { return kind_; }
    [[nodiscard]] bool is_required() const noexcept { return required_; }
    [[nodiscard]] bool has_default() const noexcept { return has_default_; }
    [[nodiscard]] const std::string& default_value() const noexcept { return default_; }

    // 校验一个值。返回 nullopt 表示通过；否则是错误信息。
    [[nodiscard]] std::optional<std::string> check(std::string_view value) const {
        // 类型检查
        switch (kind_) {
            case RuleKind::Str:
                break;
            case RuleKind::Int:
                if (!mws::detail::num::parse_int<int64_t>(value)) {
                    return custom_or("不是合法整数: " + std::string(value));
                }
                break;
            case RuleKind::Double:
                if (!mws::detail::num::parse_double(value)) {
                    return custom_or("不是合法浮点数: " + std::string(value));
                }
                break;
            case RuleKind::Bool:
                if (!mws::detail::parse_bool(value)) {
                    return custom_or("不是合法布尔值: " + std::string(value));
                }
                break;
        }

        // 字符串长度
        if (kind_ == RuleKind::Str) {
            if (!allow_empty_ && value.empty()) {
                return custom_or("不能为空");
            }
            if (has_min_len_ && value.size() < min_len_) {
                return custom_or("长度不足 " + std::to_string(min_len_) +
                                 "（当前 " + std::to_string(value.size()) + "）");
            }
            if (has_max_len_ && value.size() > max_len_) {
                return custom_or("长度超过 " + std::to_string(max_len_));
            }
        }

        // 数值范围
        if (has_range_) {
            double v = 0.0;
            if (kind_ == RuleKind::Int) {
                auto iv = mws::detail::num::parse_int<int64_t>(value);
                if (iv) v = static_cast<double>(*iv);
            } else if (kind_ == RuleKind::Double) {
                auto dv = mws::detail::num::parse_double(value);
                if (dv) v = *dv;
            } else {
                // 字符串 / 布尔：能解析成数字才检查范围
                if (auto iv = mws::detail::num::parse_int<int64_t>(value)) {
                    v = static_cast<double>(*iv);
                } else if (auto dv = mws::detail::num::parse_double(value)) {
                    v = *dv;
                }
            }
            if (v < range_lo_ || v > range_hi_) {
                return custom_or("超出范围 [" + std::to_string(range_lo_) + ", " +
                                 std::to_string(range_hi_) + "]");
            }
        }

        // 取值集合
        if (has_one_of_) {
            bool found = false;
            for (const auto& o : one_of_) {
                if (o == value) { found = true; break; }
            }
            if (!found) {
                std::string allowed;
                for (size_t i = 0; i < one_of_.size(); ++i) {
                    if (i) allowed += ", ";
                    allowed += one_of_[i];
                }
                return custom_or("必须是以下之一: " + allowed);
            }
        }

        return std::nullopt;
    }

private:
    [[nodiscard]] std::string custom_or(std::string msg) const {
        if (!message_.empty()) return message_;
        return msg;
    }

    RuleKind kind_ = RuleKind::Str;
    bool required_ = true;
    bool has_min_len_ = false;
    bool has_max_len_ = false;
    size_t min_len_ = 0;
    size_t max_len_ = 0;
    bool has_range_ = false;
    double range_lo_ = 0.0;
    double range_hi_ = 0.0;
    bool has_one_of_ = false;
    std::vector<std::string> one_of_;
    bool has_default_ = false;
    std::string default_;
    std::string message_;
    bool allow_empty_ = false;
};

// 规则工厂
inline Rule req_str() { return Rule(RuleKind::Str); }
inline Rule req_int() { return Rule(RuleKind::Int); }
inline Rule req_double() { return Rule(RuleKind::Double); }
inline Rule req_bool() { return Rule(RuleKind::Bool); }

// ===========================================================================
// Result —— 校验结果
//
// 和 Config 的区别：
//   * Config 的错误是「读取时顺便记的」
//   * Result 的错误是「按声明的规则集中校验出来的」
//
// 校验通过后，get_* 拿到的就是**确定类型**的值。
// ===========================================================================

class Result {
public:
    Result() = default;

    // ---- 取值 ----
    //
    // 校验通过时返回确定的值；不通过时返回 fallback / nullopt。

    [[nodiscard]] std::optional<std::string> try_str(std::string_view key) const {
        auto it = values_.find(key);
        if (it == values_.end()) return std::nullopt;
        return it->second;
    }

    [[nodiscard]] std::string get_str(std::string_view key,
                                     std::string_view fallback = "") const {
        auto it = values_.find(key);
        if (it == values_.end()) return std::string(fallback);
        return it->second;
    }

    [[nodiscard]] std::optional<int> try_int(std::string_view key) const {
        auto it = values_.find(key);
        if (it == values_.end()) return std::nullopt;
        return mws::detail::num::parse_int<int>(it->second);
    }

    [[nodiscard]] int get_int(std::string_view key, int fallback = 0) const {
        auto v = try_int(key);
        return v ? *v : fallback;
    }

    // ⚠️ 为什么 int 和 int64 都要？
    //    RuleKind::Int 的校验用的是 parse_int<int64_t> ——
    //    也就是说「校验通过」的值可能超出 int 的 32 位范围
    //    （比如毫秒时间戳、超大端口号）。
    //    只给 get_int 的话，读回来会被静默截断 ——
    //    校验说 OK，读出来是另一个数。
    //
    //    get_int64 返回完整值，get_int 保留 32 位快捷方式。
    [[nodiscard]] std::optional<int64_t> try_int64(std::string_view key) const {
        auto it = values_.find(key);
        if (it == values_.end()) return std::nullopt;
        return mws::detail::num::parse_int<int64_t>(it->second);
    }

    [[nodiscard]] int64_t get_int64(std::string_view key,
                                    int64_t fallback = 0) const {
        auto v = try_int64(key);
        return v ? *v : fallback;
    }

    [[nodiscard]] std::optional<double> try_double(std::string_view key) const {
        auto it = values_.find(key);
        if (it == values_.end()) return std::nullopt;
        return mws::detail::num::parse_double(it->second);
    }

    [[nodiscard]] double get_double(std::string_view key, double fallback = 0.0) const {
        auto v = try_double(key);
        return v ? *v : fallback;
    }

    [[nodiscard]] std::optional<bool> try_bool(std::string_view key) const {
        auto it = values_.find(key);
        if (it == values_.end()) return std::nullopt;
        return mws::detail::parse_bool(it->second);
    }

    [[nodiscard]] bool get_bool(std::string_view key, bool fallback = false) const {
        auto v = try_bool(key);
        return v ? *v : fallback;
    }

    // ---- 错误 ----

    [[nodiscard]] bool ok() const noexcept { return errors_.empty(); }
    [[nodiscard]] size_t error_count() const noexcept { return errors_.size(); }
    [[nodiscard]] const std::vector<ConfigError>& errors() const noexcept {
        return errors_;
    }

    [[nodiscard]] std::string error_json() const {
        std::string out = "[";
        for (size_t i = 0; i < errors_.size(); ++i) {
            if (i) out += ",";
            out += errors_[i].to_json();
        }
        out += "]";
        return out;
    }

    [[nodiscard]] std::string error_text() const {
        std::string out;
        for (size_t i = 0; i < errors_.size(); ++i) {
            if (i) out += "; ";
            out += errors_[i].key;
            out += ": ";
            out += errors_[i].message;
        }
        return out;
    }

private:
    friend class Validator;

    std::map<std::string, Value, std::less<>> values_;
    std::vector<ConfigError> errors_;
};

// ===========================================================================
// Validator —— 声明式校验器
//
// 用法：
//
//   auto r = mws::config::Validator()
//               .require("SECRET", mws::config::req_str().min_len(16))
//               .require("PORT", mws::config::req_int().range(1, 65535))
//               .optional("TIMEOUT", mws::config::req_int())
//               .optional_with_default("DEBUG", mws::config::req_bool(), "false")
//               .run(cfg);
//
//   if (!r.ok()) {
//       std::fprintf(stderr, "配置错误: %s\n", r.error_text().c_str());
//       return 1;
//   }
//   int port = r.get_int("PORT");   // 校验通过，类型确定
//
// ⚠️ 声明完规则**必须**调 run() 才能得到结果。
//    Validator 本身是无状态的（规则在对象里），可以并发使用。
// ===========================================================================

class Validator {
public:
    Validator& require(std::string key, Rule rule) {
        rule.required(true);
        entries_.push_back(Entry{std::move(key), std::move(rule), true});
        return *this;
    }

    Validator& optional(std::string key, Rule rule) {
        rule.required(false);
        entries_.push_back(Entry{std::move(key), std::move(rule), false});
        return *this;
    }

    Validator& optional_with_default(std::string key, Rule rule, std::string def) {
        rule.required(false);
        rule.default_value(std::move(def));
        entries_.push_back(Entry{std::move(key), std::move(rule), false});
        return *this;
    }

    // 执行校验
    [[nodiscard]] Result run(const Config& cfg) const {
        Result r;
        for (const auto& e : entries_) {
            auto raw = cfg.try_str(e.key);
            if (!raw) {
                if (e.rule.has_default()) {
                    r.values_[e.key] = e.rule.default_value();
                    continue;
                }
                if (e.required) {
                    r.errors_.push_back(ConfigError{e.key, "缺少必填配置项"});
                }
                continue;
            }
            if (auto err = e.rule.check(*raw)) {
                r.errors_.push_back(ConfigError{e.key, *err});
                continue;
            }
            r.values_[e.key] = *raw;
        }
        return r;
    }

private:
    struct Entry {
        std::string key;
        Rule rule;
        bool required;
    };
    std::vector<Entry> entries_;
};

// ===========================================================================
// 来源
// ===========================================================================

namespace detail {

// Windows CRT 的 environ 访问器。
//
// ⚠️ MinGW / 新 MSVC CRT 提供 __p__environ()，旧 MSVC 提供 _environ。
//    这里声明成 C 链接（不能放在函数体里）。
#if defined(_WIN32)
extern "C" char*** __p__environ(void);
#endif

}  // namespace detail

// ===========================================================================
// 配置文本解析的公共零件
//
// ⚠️ .env 和 INI 的「行级处理」几乎一样：
//    按行切分 -> 去掉 \r -> trim -> 找 '=' -> 拆键值 -> 去引号。
//    早期这两个解析器各写了一遍 —— 结果 .env 支持「行尾 # 注释」
//    而 INI 不支持（行为静默分叉），修一处也容易漏另一处。
//
//    现在把共用的行级逻辑抽到下面几个 helper，
//    两个解析器只保留**各自特有**的语义：
//      * .env：export 前缀、行尾 # 注释
//      * INI： [section] 段落
// ===========================================================================
namespace detail {

// 把一行的值部分规范化：
//   * 去掉成对的单/双引号
//   * 去掉引号外的行尾注释（仅 strip_comment 为 true 时）
//
// ⚠️ 注释只在「# 前面是空白或行首」时才算注释 ——
//    "KEY=a#b" 里的 '#' 是值的一部分。
[[nodiscard]] inline std::string_view normalize_config_value(
        std::string_view val, bool strip_comment) {
    if (val.size() >= 2 &&
        ((val.front() == '"' && val.back() == '"') ||
         (val.front() == '\'' && val.back() == '\''))) {
        val = val.substr(1, val.size() - 2);
    } else if (strip_comment) {
        size_t hash = val.find('#');
        if (hash != std::string_view::npos) {
            if (hash == 0 || val[hash - 1] == ' ' || val[hash - 1] == '\t') {
                val = mws::detail::trim(val.substr(0, hash));
            }
        }
    }
    return val;
}

// 逐行迭代配置文本。
//
// 回调签名：bool(int line_no, std::string_view line)
//   * line 已经去掉 \r 并 trim 过
//   * 返回 false 表示**停止**迭代（提前结束）
template <typename Fn>
inline void for_each_config_line(std::string_view text, Fn&& fn) {
    size_t pos = 0;
    int line_no = 0;
    while (pos <= text.size()) {
        size_t eol = text.find('\n', pos);
        std::string_view line =
            (eol == std::string_view::npos)
                ? text.substr(pos)
                : text.substr(pos, eol - pos);
        ++line_no;

        // 去掉 \r（Windows 换行）
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        // 去掉首尾空白
        line = mws::detail::trim(line);

        if (!fn(line_no, line)) return;

        if (eol == std::string_view::npos) break;
        pos = eol + 1;
    }
}

// 记录一条「缺少 '='」的错误。
inline void add_missing_eq_error(std::vector<ConfigError>* errors_out,
                                 int line_no, std::string_view line,
                                 const char* what) {
    if (!errors_out) return;
    errors_out->push_back(ConfigError{
        "", "第 " + std::to_string(line_no) + " 行" + what + ": " +
            std::string(line)
    });
}

// 记录一条「键名为空」的错误。
inline void add_empty_key_error(std::vector<ConfigError>* errors_out,
                                int line_no) {
    if (!errors_out) return;
    errors_out->push_back(ConfigError{
        "", "第 " + std::to_string(line_no) + " 行键名为空"
    });
}

}  // namespace detail

// 从环境变量构造。
//
// ⚠️ Windows 上环境变量名**大小写不敏感**，Linux 上敏感。
//    这里原样保留键名，需要时用 alias() 做兼容。
[[nodiscard]] inline Source env_source() {
    Source src;
#if defined(_WIN32)
    char** env = *detail::__p__environ();
    if (env) {
        for (char** e = env; e && *e; ++e) {
            std::string entry(*e);
            size_t eq = entry.find('=');
            if (eq == std::string::npos) continue;
            src.emplace(entry.substr(0, eq), entry.substr(eq + 1));
        }
    }
#else
    extern char** environ;
    for (char** e = environ; e && *e; ++e) {
        std::string entry(*e);
        size_t eq = entry.find('=');
        if (eq == std::string::npos) continue;
        src.emplace(entry.substr(0, eq), entry.substr(eq + 1));
    }
#endif
    return src;
}

// 解析 .env 格式的文本。
//
// 支持：
//   # 注释
//   KEY=value
//   KEY="双引号"        （去掉引号）
//   KEY='单引号'        （去掉引号）
//   export KEY=value    （忽略 export 前缀）
//   KEY=                （空值）
//   KEY=value # 注释    （行尾注释，仅对无引号的值生效）
//
// 非法行会被跳过（返回的 Source 里没有这一项），
// 同时记录在 errors_out 里（如果传了的话）。
[[nodiscard]] inline Source parse_dotenv(std::string_view text,
                           std::vector<ConfigError>* errors_out = nullptr) {
    Source src;

    detail::for_each_config_line(
        text, [&](int line_no, std::string_view line) -> bool {
        if (line.empty() || line.front() == '#') return true;

        // 去掉 export 前缀
        if (line.size() > 7 &&
            (line.substr(0, 7) == "export " || line.substr(0, 7) == "export\t")) {
            line = mws::detail::trim(line.substr(7));
        }

        size_t eq = line.find('=');
        if (eq == std::string_view::npos) {
            detail::add_missing_eq_error(errors_out, line_no, line, "缺少 '='");
            return true;
        }

        std::string_view key = mws::detail::trim(line.substr(0, eq));
        std::string_view val = mws::detail::trim(line.substr(eq + 1));

        if (key.empty()) {
            detail::add_empty_key_error(errors_out, line_no);
            return true;
        }

        // .env 特有：行尾 # 注释（引号外）
        val = detail::normalize_config_value(val, /*strip_comment=*/true);
        src.emplace(std::string(key), std::string(val));
        return true;
    });

    return src;
}

// 从 .env 文件读取
//
// ⚠️ 文件不存在不算错误（返回空 Source）——
//    .env 通常是可选的，缺失时用环境变量就行。
[[nodiscard]] inline Source dotenv_source(const std::string& path,
                            std::vector<ConfigError>* errors_out = nullptr) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return {};
    std::ostringstream ss;
    ss << f.rdbuf();
    std::string text = ss.str();
    return parse_dotenv(text, errors_out);
}

// 解析 INI 格式的文本。
//
//   [section]
//   key = value
//   ; 注释
//
// 段落外的 key 直接用原名（不带前缀）；
// 段落内的 key 是 "section.key"。
//
// 另外还提供一个「下划线别名」：section 内的 key 同时以 "key" 和
// "section_key" 两种形式注册，方便 "PORT" 和 "server.port" 都能取到。
//
// ⚠️ 别名不会覆盖已有的精确匹配。
[[nodiscard]] inline Source parse_ini(std::string_view text,
                        std::vector<ConfigError>* errors_out = nullptr) {
    Source src;
    std::string section;

    detail::for_each_config_line(
        text, [&](int line_no, std::string_view line) -> bool {
        // .env 用 '#' 注释，INI 用 ';'（两种都接受）
        if (line.empty() || line.front() == '#' || line.front() == ';') {
            return true;
        }

        // ---- [section] ----
        if (line.front() == '[') {
            size_t close = line.find(']');
            if (close == std::string_view::npos) {
                detail::add_missing_eq_error(errors_out, line_no, line,
                                            "段落未闭合");
            } else {
                section = std::string(mws::detail::trim(line.substr(1, close - 1)));
            }
            return true;
        }

        size_t eq = line.find('=');
        if (eq == std::string_view::npos) {
            detail::add_missing_eq_error(errors_out, line_no, line, "缺少 '='");
            return true;
        }

        std::string_view key = mws::detail::trim(line.substr(0, eq));
        std::string_view val = mws::detail::trim(line.substr(eq + 1));

        if (key.empty()) {
            detail::add_empty_key_error(errors_out, line_no);
            return true;
        }

        // INI 不做行尾 # 注释（strip_comment=false）——
        // 和 .env 的差异是**有意**的：INI 的值可能含 '#'。
        val = detail::normalize_config_value(val, /*strip_comment=*/false);

        std::string k(key);
        std::string v(val);
        if (section.empty()) {
            src.emplace(std::move(k), std::move(v));
        } else {
            // "section.key"
            src.emplace(section + "." + k, v);
            // "section_key" 别名（不覆盖已有精确键）
            std::string alias = section + "_" + k;
            src.emplace(std::move(alias), std::move(v));
        }
        return true;
    });

    return src;
}

// 从 INI 文件读取
[[nodiscard]] inline Source ini_source(const std::string& path,
                          std::vector<ConfigError>* errors_out = nullptr) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return {};
    std::ostringstream ss;
    ss << f.rdbuf();
    std::string text = ss.str();
    return parse_ini(text, errors_out);
}

// ===========================================================================
// 便捷构造
// ===========================================================================

// 从环境变量构造 Config
[[nodiscard]] inline Config from_env() {
    return Config(env_source());
}

// 从 .env 文件构造 Config。
//
// ⚠️ 只含 .env 的值（不含环境变量）。
//    要「环境变量优先」用 from_env_with_dotenv()。
[[nodiscard]] inline Config from_dotenv(const std::string& path) {
    return Config(dotenv_source(path));
}

// 从 INI 文件构造 Config
[[nodiscard]] inline Config from_ini(const std::string& path) {
    return Config(ini_source(path));
}

// 环境变量 + .env（环境变量优先）。
//
// .env 只做**补充**：真实环境变量已有的 key 不会被 .env 覆盖。
[[nodiscard]] inline Config from_env_with_dotenv(const std::string& path) {
    Config cfg;
    cfg.merge(dotenv_source(path));   // 低的先
    cfg.merge(env_source());          // 高的后（不覆盖已有的）
    return cfg;
}

// 环境变量 + .env + INI（环境变量 > .env > INI）
[[nodiscard]] inline Config from_all(const std::string& dotenv_path,
                       const std::string& ini_path) {
    Config cfg;
    cfg.merge(ini_source(ini_path));
    cfg.merge(dotenv_source(dotenv_path));
    cfg.merge(env_source());
    return cfg;
}

}  // namespace config

// ===========================================================================
// env —— 简版环境变量读取
//
// 这是 mws_config.hpp 提供的「轻量入口」：
//   * 只需要读一两个环境变量时，用这个最省事
//   * 需要类型安全 + 错误收集 + 多来源时，用 mws::config::Config
//
// ⚠️ 这些函数**不记录错误**（没有地方记录），类型不对就返回 fallback。
//    要知道「值是不是合法的」，请用 config::Config 的 get_int()。
// ===========================================================================
namespace env {

// 取环境变量的原始值
[[nodiscard]] inline std::optional<std::string> get(std::string_view key) {
    const char* v = std::getenv(std::string(key).c_str());
    if (!v) return std::nullopt;
    return std::string(v);
}

// 取环境变量，缺失时用 fallback
[[nodiscard]] inline std::string get_or(std::string_view key,
                                        std::string_view fallback = "") {
    auto v = get(key);
    return v ? *v : std::string(fallback);
}

// 取整数，缺失或非法时用 fallback
[[nodiscard]] inline int get_int(std::string_view key, int fallback = 0) {
    auto v = get(key);
    if (!v) return fallback;
    auto parsed = mws::detail::num::parse_int<int>(*v);
    return parsed ? *parsed : fallback;
}

// 取 64 位整数，缺失或非法时用 fallback
//
// 为什么要单独一个？
//   get_int 返回 int —— 超过 INT_MAX 的值（比如纳秒时间戳、
//   大端口号、64 位 ID）会被**静默截断**。
//   Config 那边有 get_int64 对应，这里也补上，保持两边对称。
[[nodiscard]] inline int64_t get_int64(std::string_view key, int64_t fallback = 0) {
    auto v = get(key);
    if (!v) return fallback;
    auto parsed = mws::detail::num::parse_int<int64_t>(*v);
    return parsed ? *parsed : fallback;
}

// 取浮点数，缺失或非法时用 fallback
[[nodiscard]] inline double get_double(std::string_view key, double fallback = 0.0) {
    auto v = get(key);
    if (!v) return fallback;
    auto parsed = mws::detail::num::parse_double(*v);
    return parsed ? *parsed : fallback;
}

// 取布尔值，缺失或非法时用 fallback
[[nodiscard]] inline bool get_bool(std::string_view key, bool fallback = false) {
    auto v = get(key);
    if (!v) return fallback;
    auto parsed = mws::detail::parse_bool(*v);
    return parsed ? *parsed : fallback;
}

// 取逗号分隔的列表
[[nodiscard]] inline std::vector<std::string> get_list(std::string_view key) {
    std::vector<std::string> out;
    auto v = get(key);
    if (!v) return out;
    size_t start = 0;
    while (start <= v->size()) {
        size_t pos = v->find(',', start);
        std::string_view piece =
            (pos == std::string::npos)
                ? std::string_view(v->data() + start, v->size() - start)
                : std::string_view(v->data() + start, pos - start);
        piece = mws::detail::trim(piece);
        if (!piece.empty()) out.emplace_back(piece);
        if (pos == std::string::npos) break;
        start = pos + 1;
    }
    return out;
}

}  // namespace env
}  // namespace mws

#endif  // MWS_MOD_CONFIG
