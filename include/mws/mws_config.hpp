#pragma once

#ifndef MWS_MOD_CONFIG
#define MWS_MOD_CONFIG

// ===========================================================================
// mws_config.hpp -- 配置解析（环境变量 / .env / INI + 声明式校验）
//
//   #include "mws_config.hpp"     // 独立可用，不依赖 mws.hpp
//
//   auto cfg = mws::config::from_env();
//   int port = cfg.get_int("PORT", 8080);
//   std::string secret = cfg.require_str("SECRET");
//   if (!cfg.ok()) std::fprintf(stderr, "%s\n", cfg.error_text().c_str());
//
//   auto r = mws::config::Validator()
//               .require("SECRET", mws::config::req_str().min_len(16))
//               .require("PORT", mws::config::req_int().range(1, 65535))
//               .optional_with_default("DEBUG", mws::config::req_bool(), "false")
//               .run(cfg);
//   int port = r.get_int("PORT");
//
// .env 支持 # 注释、单/双引号、export 前缀；INI 支持 [section]，
// 段内键同时注册为 "section.key" 和 "section_key"。
//
// 来源优先级（高到低）：真实环境变量 > .env > INI > 默认值。
// ===========================================================================

#include <filesystem>
#include <fstream>
#include <functional>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "mws_json.hpp"
#include "mws_static_bridge.hpp"
#include "mws_str.hpp"

namespace mws {
namespace config {

namespace detail {


}  // namespace detail


// ===========================================================================
// 类型别名
// ===========================================================================

// 配置值统一用 string 存储，读取时再转成目标类型。
using Value = std::string;

// 一个配置来源（一组 key -> value）
using Source = std::map<std::string, Value, std::less<>>;

// ===========================================================================
// 错误
// ===========================================================================

struct ConfigError {
    // 出错的配置项名（"PORT" / "server.port"）
    std::string key;
    std::string message;

    [[nodiscard]] std::string to_json() const {
        std::string out = "{\"key\":";
        mws::detail::json_escape(out, key);
        out += ",\"message\":";
        mws::detail::json_escape(out, message);
        out += "}";
        return out;
    }
};

// ===========================================================================
// Config -- 配置容器
//
// 所有 get_* 都是非抛异常的：取不到 / 类型不对 -> 返回 fallback（或 nullopt），
// 同时记一条错误（用 ok() 检查）。只想试探性读取时用 try_*（不记错误）。
// ===========================================================================

class Config : public mws::detail::ErrorList<ConfigError> {
public:
    Config() = default;

    // 从一个已构造好的 Source 初始化
    explicit Config(Source src) : src_(std::move(src)) {}

    // ---- 来源合并 ----

    // 合并另一个来源。
    //
    // 语义：已有的 key 不覆盖（先到先得）——
    // 按「优先级从低到高」依次 merge 即可：
    //   cfg.merge(ini); cfg.merge(dotenv); cfg.merge(env);
    void merge(const Source& other) {
        for (const auto& [k, v] : other) {
            src_.emplace(k, v);   // 已存在就不动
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

    // 取必填整数；缺失或非法 -> 记错误，返回 0（无 fallback，用 ok() 判断）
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
    // int64 用于时间戳（毫秒）、文件大小等超出 32 位 int 范围的值。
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
    //   true / 1 / yes / on   false / 0 / no / off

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
    // 和 get_list 的区别：get_list 缺失和「显式空值」都返回空 vector，
    // try_list 能区分「没写这个配置项」和「写了但是空的」。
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
    // get_* 先查主名，查不到再查别名：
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
    //
    // 错误列表由基类 detail::ErrorList<ConfigError> 提供：
    // ok() / error_count() / errors() / error_json() / error_text()

    // 手工加一条错误
    void add_error(std::string_view key, std::string message) const {
        errors_.push_back(ConfigError{std::string(key), std::move(message)});
    }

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

    static void split_list(std::string_view s, std::vector<std::string>& out) {
        size_t start = 0;
        while (start <= s.size()) {
            size_t pos = s.find(',', start);
            std::string_view piece = (pos == std::string_view::npos)
                    ? s.substr(start)
                    : s.substr(start, pos - start);
            piece = mws::detail::trim(piece);
            if (!piece.empty()) out.emplace_back(piece);
            if (pos == std::string_view::npos) break;
            start = pos + 1;
        }
    }

    Source src_;
    std::map<std::string, std::vector<std::string>, std::less<>> aliases_;

    // 错误列表在基类 ErrorList 里（errors_ 是 mutable：
    // get_* 是 const 的，但要能记录错误）。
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
                std::string m = "长度不足 ";
                mws::detail::append_int(m, min_len_);
                m += "（当前 ";
                mws::detail::append_int(m, value.size());
                m += "）";
                return custom_or(std::move(m));
            }
            if (has_max_len_ && value.size() > max_len_) {
                std::string m = "长度超过 ";
                mws::detail::append_int(m, max_len_);
                return custom_or(std::move(m));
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
                std::string m = "超出范围 [";
                mws::detail::append_double(m, range_lo_);
                m += ", ";
                mws::detail::append_double(m, range_hi_);
                m += ']';
                return custom_or(std::move(m));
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
// Result -- 校验结果
//
// 和 Config 的区别：Config 的错误是读取时顺带记录的，
// Result 的错误是按声明的规则集中校验出来的。
// 校验通过后 get_* 拿到的是确定类型的值。
// ===========================================================================

class Result : public mws::detail::ErrorList<ConfigError> {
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

    // int64 也存在：RuleKind::Int 校验用的是 parse_int<int64_t>，
    // 校验通过的值可能超出 32 位 int（时间戳、大端口），
    // 只给 get_int 会静默截断。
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
    //
    // 错误列表由基类 detail::ErrorList<ConfigError> 提供。

private:
    friend class Validator;

    std::map<std::string, Value, std::less<>> values_;
};

// ===========================================================================
// Validator -- 声明式校验器
//
//   auto r = mws::config::Validator()
//               .require("SECRET", mws::config::req_str().min_len(16))
//               .require("PORT", mws::config::req_int().range(1, 65535))
//               .optional_with_default("DEBUG", mws::config::req_bool(), "false")
//               .run(cfg);
//
// 声明完规则必须调 run() 才会得到结果；Validator 本身无状态，可并发使用。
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
// MinGW / 新 MSVC CRT 提供 __p__environ()，旧 MSVC 提供 _environ。
// 必须是 C 链接，且不能放在函数体里。
#if defined(_WIN32)
extern "C" char*** __p__environ(void);
#endif

}  // namespace detail

// ===========================================================================
// 配置文本解析的公共零件
//
// .env 和 INI 的行级处理相同（按行切分 -> 去 \r -> trim -> 找 '=' -> 拆键值 ->
// 去引号），各自的语义差异只有：
//   * .env：export 前缀、行尾 # 注释
//   * INI： [section] 段落
// ===========================================================================
namespace detail {


// 把一行的值部分规范化：去掉成对的单/双引号；
// strip_comment 为 true 时再去掉引号外的行尾注释。
//
// 注释只在「# 前面是空白或行首」时才算 —— "KEY=a#b" 里的 '#' 是值的一部分。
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
//   * line 已去掉 \r 并 trim
//   * 返回 false 表示停止迭代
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
    std::string msg = "第 ";
    mws::detail::append_int(msg, line_no);
    msg += " 行";
    msg.append(what);
    msg += ": ";
    msg.append(line);
    errors_out->push_back(ConfigError{"", std::move(msg)});
}

// 记录一条「键名为空」的错误。
inline void add_empty_key_error(std::vector<ConfigError>* errors_out,
                                int line_no) {
    if (!errors_out) return;
    std::string msg = "第 ";
    mws::detail::append_int(msg, line_no);
    msg += " 行键名为空";
    errors_out->push_back(ConfigError{"", std::move(msg)});
}

// 解析一行 "key=value"：找 '='，切分并 trim，键名为空或缺少 '=' 时记错误。
//
// 返回 true = 解析成功（key / value 被填上）；
// 返回 false = 这一行无效（错误已记录到 errors_out）。
//
// strip_comment：是否去掉行尾 '#' 注释（.env 为 true，INI 为 false）。
inline bool parse_config_kv(std::string_view line, int line_no,
                             bool strip_comment,
                             std::vector<ConfigError>* errors_out,
                             std::string_view& out_key,
                             std::string_view& out_value) {
    size_t eq = line.find('=');
    if (eq == std::string_view::npos) {
        add_missing_eq_error(errors_out, line_no, line, "缺少 '='");
        return false;
    }

    std::string_view key = mws::detail::trim(line.substr(0, eq));
    std::string_view val = mws::detail::trim(line.substr(eq + 1));

    if (key.empty()) {
        add_empty_key_error(errors_out, line_no);
        return false;
    }

    out_key = key;
    out_value = normalize_config_value(val, strip_comment);
    return true;
}

}  // namespace detail

// 从环境变量构造。
//
// Windows 上环境变量名大小写不敏感，Linux 上敏感；
// 这里原样保留键名，需要时用 alias() 做兼容。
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
//   KEY="双引号" / KEY='单引号'   （去掉引号）
//   export KEY=value              （忽略 export 前缀）
//   KEY=                          （空值）
//   KEY=value # 注释              （行尾注释，仅对无引号的值生效）
//
// 非法行会被跳过，同时记录在 errors_out 里（如果传了的话）。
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

        // .env 特有：行尾 # 注释（引号外）
        // strip_comment=true
        std::string_view key, val;
        if (!detail::parse_config_kv(line, line_no, /*strip_comment=*/true,
                                     errors_out, key, val)) {
            return true;
        }
        src.emplace(std::string(key), std::string(val));
        return true;
    });

    return src;
}
// 从 .env 文件读取。
//
// 文件不存在不算错误（返回空 Source）—— .env 通常是可选的。
[[nodiscard]] inline Source dotenv_source(std::string_view path,
                            std::vector<ConfigError>* errors_out = nullptr) {
    std::ifstream f(std::string(path), std::ios::binary);
    if (!f) return {};
    std::string text = mws::detail::read_file_text(f);
    return parse_dotenv(text, errors_out);
}

// 解析 INI 格式的文本。
//
//   [section]
//   key = value
//   ; 注释
//
// 段落外的 key 用原名；段落内的 key 是 "section.key"，
// 同时注册 "section_key" 别名（不覆盖已有的精确匹配）。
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

        // INI 不做行尾 # 注释（strip_comment=false）——
        // 和 .env 的差异是**有意**的：INI 的值可能含 '#'。
        std::string_view key, val;
        if (!detail::parse_config_kv(line, line_no, /*strip_comment=*/false,
                                     errors_out, key, val)) {
            return true;
        }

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
[[nodiscard]] inline Source ini_source(std::string_view path,
                          std::vector<ConfigError>* errors_out = nullptr) {
    std::ifstream f(std::string(path), std::ios::binary);
    if (!f) return {};
    std::string text = mws::detail::read_file_text(f);
    return parse_ini(text, errors_out);
}

// 解析 TOML 文本，嵌套表展开为点号路径，标量数组展开为逗号分隔值。
[[nodiscard]] inline Source parse_toml(
        std::string_view text,
        std::vector<ConfigError>* errors_out = nullptr) {
    Source src;
    mws_toml_pair* pairs = nullptr;
    int count = 0;
    char* error = nullptr;
    if (!mws_toml_flatten(text.data(), text.size(), &pairs, &count, &error)) {
        if (errors_out) {
            errors_out->push_back(
                ConfigError{"", error ? error : "TOML 解析失败"});
        }
        mws_toml_error_free(error);
        return src;
    }
    for (int i = 0; i < count; ++i) {
        src.emplace(pairs[i].key, pairs[i].value ? pairs[i].value : "");
    }
    mws_toml_pairs_free(pairs, count);
    mws_toml_error_free(error);
    return src;
}

// 从 TOML 文件读取；文件不存在不算错误（返回空 Source）。
[[nodiscard]] inline Source toml_source(
        std::string_view path,
        std::vector<ConfigError>* errors_out = nullptr) {
    std::ifstream f(std::string(path), std::ios::binary);
    if (!f) return {};
    std::string text = mws::detail::read_file_text(f);
    return parse_toml(text, errors_out);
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
// 只含 .env 的值（不含环境变量）；要「环境变量优先」用 from_env_with_dotenv()。
[[nodiscard]] inline Config from_dotenv(std::string_view path) {
    return Config(dotenv_source(path));
}

// 从 INI 文件构造 Config
[[nodiscard]] inline Config from_ini(std::string_view path) {
    return Config(ini_source(path));
}

// 从 TOML 文件构造 Config
[[nodiscard]] inline Config from_toml(std::string_view path) {
    return Config(toml_source(path));
}

// 从 JSON 文件内容构造 Config（非对象/数组会报错）。
[[nodiscard]] inline Config from_json_file(std::string_view path,
                                           std::vector<ConfigError>* errors = nullptr) {
    auto report = [&](std::string message) {
        if (errors) errors->push_back(ConfigError{"", message});
        Config cfg;
        cfg.add_error("", std::move(message));
        return cfg;
    };
    std::ifstream f(std::string(path), std::ios::binary);
    if (!f) return report("无法打开文件: " + std::string(path));
    std::string text = mws::detail::read_file_text(f);
    if (text.size() >= 3 &&
        static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB &&
        static_cast<unsigned char>(text[2]) == 0xBF) {
        text.erase(0, 3);
    }
    std::string parse_error;
    auto dom = mws::json::try_parse(text, &parse_error);
    if (!dom) return report("JSON 解析失败: " + parse_error);
    Source src;
    std::function<void(const mws::json::JsonValue&, std::string)> walk =
        [&](const mws::json::JsonValue& node, const std::string& prefix) {
            if (node.is_object()) {
                for (const auto& [k, v] : node.as_object()) {
                    std::string key = prefix.empty() ? k : prefix + "." + k;
                    walk(v, key);
                }
            } else {
                src.emplace(prefix, node.dump(-1));
            }
        };
    walk(*dom, "");
    return Config(std::move(src));
}

// 按扩展名自动选择配置格式（.env / .ini / .toml / .json）。
[[nodiscard]] inline Config from_file(std::string_view path,
                                      std::vector<ConfigError>* errors = nullptr) {
    Config cfg;
    auto dot = path.find_last_of('.');
    std::string ext = dot == std::string_view::npos
                          ? "" : mws::detail::to_lower(path.substr(dot + 1));
    if (ext == "toml") cfg = from_toml(path);
    else if (ext == "ini") cfg = from_ini(path);
    else if (ext == "env") cfg = from_dotenv(path);
    else if (ext == "json") cfg = from_json_file(path, errors);
    else {
        // 不支持的扩展名 -> 明确错误，且写入外部 errors。
        cfg = Config();
        cfg.add_error("", "不支持的配置文件格式: " + ext);
    }
    if (errors && !cfg.ok() && ext != "json") {
        for (const auto& e : cfg.errors()) errors->push_back(e);
    }
    return cfg;
}

// 环境变量 + .env（环境变量优先）。
//
// .env 只做补充：真实环境变量已有的 key 不会被 .env 覆盖。
[[nodiscard]] inline Config from_env_with_dotenv(std::string_view path) {
    Config cfg;
    cfg.merge(dotenv_source(path));   // 低的先
    cfg.merge(env_source());          // 高的后（不覆盖已有的）
    return cfg;
}

// 环境变量 + .env + INI（环境变量 > .env > INI）
[[nodiscard]] inline Config from_all(std::string_view dotenv_path,
                       std::string_view ini_path) {
    Config cfg;
    cfg.merge(ini_source(ini_path));
    cfg.merge(dotenv_source(dotenv_path));
    cfg.merge(env_source());
    return cfg;
}


// ===========================================================================
// 配置文件热更新 / watch
//
//   auto watcher = mws::config::watch_file("app.toml", [](const mws::config::Config& cfg) {
//       // 用新配置更新运行期状态；回调在调用 poll()/watcher 线程的上下文执行。
//   });
//   watcher->poll();                  // 手动检查（无需后台线程）
//   auto cfg = watcher->current();    // 线程安全读取最新配置
//
// 默认 250ms 检查 last_write_time + size；文件变化后安静 100ms 再加载，
// 避免编辑器写入过程中读到半截。加载失败保留旧配置并通过错误回调通知。
// ===========================================================================
class FileWatcher {
public:
    using ReloadFn = std::function<void(const Config&)>;
    using ErrorFn = std::function<void(const std::vector<ConfigError>&)>;

    FileWatcher(std::string path, ReloadFn on_reload,
                std::chrono::milliseconds interval = std::chrono::milliseconds{250},
                std::chrono::milliseconds debounce = std::chrono::milliseconds{100})
        : path_(std::move(path)), on_reload_(std::move(on_reload)),
          interval_(interval), debounce_(debounce) {
        Config initial = from_file(path_);
        if (initial.ok()) {
            std::lock_guard<std::mutex> lk(mu_);
            config_ = std::move(initial);
        } else {
            errors_ = initial.errors();
        }
        stamp_ = stamp();
    }

    ~FileWatcher() { stop(); }
    FileWatcher(const FileWatcher&) = delete;
    FileWatcher& operator=(const FileWatcher&) = delete;

    void on_error(ErrorFn fn) {
        std::lock_guard<std::mutex> lk(mu_);
        error_fn_ = std::move(fn);
    }

    [[nodiscard]] Config current() const {
        std::lock_guard<std::mutex> lk(mu_);
        return config_;
    }
    [[nodiscard]] uint64_t generation() const noexcept {
        return generation_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::vector<ConfigError> last_errors() const {
        std::lock_guard<std::mutex> lk(mu_);
        return errors_;
    }

    // 检查一次文件；发生变化时返回 true。可由主线程或后台线程调用。
    // mu_ 同时保护 poll 状态，避免两个线程同时 poll 造成数据竞争。
    bool poll() {
        std::unique_lock<std::mutex> lk(mu_);
        // 锁内串行化：手动 poll() 与后台 poll() 不能同时跑（消除数据竞争）。
        auto now = std::chrono::steady_clock::now();
        if (now - last_check_ < interval_) return false;
        last_check_ = now;
        auto current_stamp = stamp();
        if (current_stamp == stamp_) return false;
        // 文件可能正在被写入；安静 debounce 后再读。
        std::this_thread::sleep_for(debounce_);
        if (current_stamp != stamp()) return false;
        stamp_ = current_stamp;
        Config next = from_file(path_);
        std::vector<ConfigError> errors_snapshot;
        ErrorFn error_fn;
        ReloadFn reload_fn;
        Config new_config;
        if (!next.ok()) {
            errors_ = next.errors();
            errors_snapshot = errors_;
            error_fn = error_fn_;
            lk.unlock();
            if (error_fn) error_fn(errors_snapshot);   // 锁外回调，避免重入死锁
            return false;
        }
        config_ = std::move(next);
        errors_.clear();
        generation_.fetch_add(1, std::memory_order_acq_rel);
        new_config = config_;
        reload_fn = on_reload_;
        lk.unlock();
        if (reload_fn) reload_fn(new_config);          // 锁外回调
        return true;
    }

    void start() {
        if (running_.exchange(true)) return;
        thread_ = std::thread([this] {
            while (running_.load(std::memory_order_acquire)) {
                poll();
                std::this_thread::sleep_for(std::chrono::milliseconds{25});
            }
        });
    }

    void stop() {
        running_.store(false, std::memory_order_release);
        // 回调里调用 stop() 时不能 join 当前线程，否则会死锁/抛异常。
        if (!thread_.joinable()) return;
        if (thread_.get_id() == std::this_thread::get_id()) {
            thread_.detach();   // 自_join 保护：让线程自然退出
            return;
        }
        thread_.join();
    }

private:
    using Stamp = std::pair<std::filesystem::file_time_type, uintmax_t>;
    Stamp stamp() const {
        std::error_code ec;
        auto mtime = std::filesystem::last_write_time(path_, ec);
        auto size = std::filesystem::file_size(path_, ec);
        if (ec) return {std::filesystem::file_time_type{}, 0};
        return {mtime, size};
    }

    std::string path_;
    ReloadFn on_reload_;
    ErrorFn error_fn_;
    std::chrono::milliseconds interval_, debounce_;
    std::chrono::steady_clock::time_point last_check_{};
    Stamp stamp_{};
    Config config_;
    std::vector<ConfigError> errors_;
    std::atomic<uint64_t> generation_{0};
    std::atomic<bool> running_{false};
    mutable std::mutex mu_;
    std::thread thread_;
};

inline std::shared_ptr<FileWatcher> watch_file(
    std::string path, FileWatcher::ReloadFn on_reload,
    std::chrono::milliseconds interval = std::chrono::milliseconds{250},
    std::chrono::milliseconds debounce = std::chrono::milliseconds{100}) {
    return std::make_shared<FileWatcher>(std::move(path), std::move(on_reload),
                                         interval, debounce);
}

}  // namespace config

// ===========================================================================
// env -- 简版环境变量读取
//
// 只读一两个环境变量时用这个；需要类型安全 + 错误收集 + 多来源时用
// mws::config::Config。
//
// 这些函数不记录错误：类型不对就返回 fallback。
// ===========================================================================
namespace env {

// 取环境变量的原始值
[[nodiscard]] inline std::optional<std::string> get(std::string_view key) {
    char buf[256];
    const char* kptr = key.data();
    std::string tmp;
    if (key.size() < sizeof(buf)) {
        std::copy(key.begin(), key.end(), buf);
        buf[key.size()] = '\0';
        kptr = buf;
    } else {
        tmp.assign(key);
        kptr = tmp.c_str();
    }
    const char* v = std::getenv(kptr);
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
// get_int 返回 int，超过 INT_MAX 的值会被静默截断；这里对应 Config::get_int64。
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
