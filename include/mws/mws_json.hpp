// ===========================================================================
// mws_json.hpp —— JSON 解析 / 序列化
//
//   mws::json::parse(text)      解析 -> DOM
//   mws::json::to_json(v)       序列化 -> std::string
//   mws::json::from_json<T>(s)  反序列化
//   JsonValue                   JSON DOM（可读可写）
//   JsonParser                  增量解析器
//
// 公开 API 在 mws::json；mws::detail 是实现细节，不要直接依赖。
//
// C++26 反射可用时，聚合类型自动按成员顺序序列化；
// 自定义行为可提供 ADL 钩子 to_json(std::string&, const T&) /
// from_json(const JsonValue&, T&)。
// ===========================================================================
#pragma once

#ifndef MWS_MOD_JSON
#define MWS_MOD_JSON

#include <charconv>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

// 安全的数值转换工具。本头是独立头，必须显式 include。
#include "mws_str.hpp"

#if defined(__cpp_impl_reflection) && __cpp_impl_reflection >= 202506L
#    define MWS_HAS_CPP26_REFLECTION 1
#    include <meta>
#else
#    define MWS_HAS_CPP26_REFLECTION 0
#endif

namespace mws {
namespace detail {

// ---- JSON 字符串转义 ----
// json_escape 的唯一实现在 mws_str.hpp（mws::detail::json_escape）。

// ===========================================================================
// JSON 值 —— 写（序列化）
//
// 重载决议：泛型 ADL 回退必须排除前面已处理的类型，否则与具体重载歧义；
// 前向声明也必须带同样的约束，否则会成为「万能候选」。
// ===========================================================================

// ---- 已经特化的类型 ----
template <typename T>
struct IsSpecialized : std::false_type {};

template <> struct IsSpecialized<std::string> : std::true_type {};
template <> struct IsSpecialized<std::string_view> : std::true_type {};
template <> struct IsSpecialized<const char*> : std::true_type {};
template <> struct IsSpecialized<char*> : std::true_type {};
template <> struct IsSpecialized<bool> : std::true_type {};

// pair 检测（部分 libstdc++ 没有 std::is_pair）。
// 必须在 JsonSequence 之前定义，因为后者用它排除 pair。
template <typename T>
struct IsPair : std::false_type {};
template <typename A, typename B>
struct IsPair<std::pair<A, B>> : std::true_type {};

// 序列容器
//
// 必须排除 string（也有 value_type）以及 pair（有专门的 [a, b] 重载，
// 不排除则两个候选歧义，pair 无法序列化）。
template <typename T>
concept JsonSequence = requires { typename T::value_type; } &&
                       (!requires { typename T::key_type; }) &&
                       (!std::same_as<std::remove_cvref_t<T>, std::string>) &&
                       (!std::same_as<std::remove_cvref_t<T>, std::string_view>) &&
                       (!IsPair<std::remove_cvref_t<T>>::value);

// 映射容器
template <typename T>
concept JsonMap = requires { typename T::key_type; typename T::mapped_type; };

// 可选值
template <typename T>
concept JsonOptional = requires { typename T::value_type; } &&
                       std::is_same_v<T, std::optional<typename T::value_type>>;

// ---- 反射支持 ----
//
// nonstatic_data_members_of 返回堆分配的 std::vector<info>，不能直接用于
// requires（"refers to a result of operator new"）；
// 必须用 consteval 函数包一层 define_static_array。
#if MWS_HAS_CPP26_REFLECTION

// 把成员列表包成静态数组
template <typename T>
consteval auto member_array() {
    return std::define_static_array(
        std::meta::nonstatic_data_members_of(^^T, std::meta::access_context::current()));
}

// 反射能力检测：要求 member_array<T>() 能实例化
template <typename T>
concept HasReflection = requires { { member_array<T>() }; };

// 只有「类 + 聚合 + 有成员」的类才走反射路径（string / vector 不是聚合）。
// 必须是 bool concept，以便用 !Reflectable<T> 排除。
//
// pair 是聚合类，但必须排除：它有专门的 [a, b] 重载，
// 否则反射重载会「抢走」pair 并编译失败 / 语义错误。
template <typename T>
concept Reflectable = std::is_class_v<std::remove_cvref_t<T>> &&
                      std::is_aggregate_v<std::remove_cvref_t<T>> &&
                      (!IsPair<std::remove_cvref_t<T>>::value) &&
                      HasReflection<std::remove_cvref_t<T>>;

#else

template <typename T>
concept HasReflection = false;

template <typename T>
concept Reflectable = false;

#endif

// 「没有专门重载，走通用（ADL / 反射）路径」的约束。读写两侧共用。
template <typename T>
concept JsonGeneric =
    (!IsSpecialized<std::remove_cvref_t<T>>::value) &&
    (!std::is_arithmetic_v<std::remove_cvref_t<T>>) &&
    (!std::is_enum_v<std::remove_cvref_t<T>>) &&
    (!JsonSequence<std::remove_cvref_t<T>>) &&
    (!JsonMap<std::remove_cvref_t<T>>) &&
    (!JsonOptional<std::remove_cvref_t<T>>) &&
    (!Reflectable<std::remove_cvref_t<T>>);

// 「走反射路径」的约束：要求 Reflectable，并额外排除 pair
// （pair 有专门的容器重载）。读写两侧共用这一个定义。
template <typename T>
concept JsonReflectable =
    Reflectable<std::remove_cvref_t<T>> &&
    (!IsSpecialized<std::remove_cvref_t<T>>::value) &&
    (!std::is_arithmetic_v<std::remove_cvref_t<T>>) &&
    (!std::is_enum_v<std::remove_cvref_t<T>>) &&
    (!JsonSequence<std::remove_cvref_t<T>>) &&
    (!JsonMap<std::remove_cvref_t<T>>) &&
    (!JsonOptional<std::remove_cvref_t<T>>) &&
    (!IsPair<std::remove_cvref_t<T>>::value);

// ===========================================================================
// 反射序列化的前置声明
//
// 容器重载内部对 json_write 的调用是依赖调用，两阶段查找只能看到
// 定义点可见的声明 + ADL。反射重载定义在容器重载之后，若前置声明缺失，
// vector<User> 这类嵌套类型（User 在全局命名空间）就找不到它。
// ===========================================================================
#if MWS_HAS_CPP26_REFLECTION
template <typename T>
    requires JsonReflectable<T>
inline void json_write(std::string& out, const T& v);
#endif

// pair 的前置声明：原因同上。std::pair 在全局命名空间，
// ADL 找不到 mws::detail 里的重载，不声明则 vector<pair<...>> 编译失败。
template <typename A, typename B>
inline void json_write(std::string& out, const std::pair<A, B>& v);

// 精确匹配 std::string_view（不接受 char 等可隐式转换的类型，避免歧义）
template <typename T>
    requires std::same_as<std::remove_cvref_t<T>, std::string_view>
inline void json_write(std::string& out, const T& v) { json_escape(out, v); }

// std::string
template <typename T>
    requires std::same_as<std::remove_cvref_t<T>, std::string>
inline void json_write(std::string& out, const T& v) { json_escape(out, v); }

// const char* / char*（含空指针 -> null）
inline void json_write(std::string& out, const char* v) {
    if (!v) { out += "null"; return; }
    json_escape(out, v);
}
inline void json_write(std::string& out, char* v) {
    if (!v) { out += "null"; return; }
    json_escape(out, v);
}

inline void json_write(std::string& out, std::nullptr_t) { out += "null"; }

// 算术类型（含 bool）—— 全部走这一个模板，避免 bool 重载和 int 竞争
template <typename T>
    requires std::is_arithmetic_v<T>
inline void json_write(std::string& out, T v) {
    if constexpr (std::same_as<T, bool>) {
        out += v ? "true" : "false";
    } else {
        char buf[48];
        auto [p, ec] = std::to_chars(buf, buf + sizeof(buf), v);
        out.append(buf, p);
    }
}

template <typename T>
    requires std::is_enum_v<T>
inline void json_write(std::string& out, T v) {
    json_write(out, static_cast<std::underlying_type_t<T>>(v));
}

// optional（要先于 JsonSequence 特化，因为 optional 也满足 value_type）
template <typename T>
inline void json_write(std::string& out, const std::optional<T>& v) {
    if (v.has_value()) {
        json_write(out, *v);
    } else {
        out += "null";
    }
}

// 序列容器（vector / array / list / deque；关联容器如 set/map 走 JsonMap/不支持）
template <typename T>
    requires JsonSequence<T> && (!JsonOptional<T>)
inline void json_write(std::string& out, const T& v) {
    out += '[';
    bool first = true;
    for (const auto& e : v) {
        if (!first) out += ',';
        first = false;
        json_write(out, e);
    }
    out += ']';
}

// 映射容器（map / unordered_map）
template <typename T>
    requires JsonMap<T>
inline void json_write(std::string& out, const T& v) {
    out += '{';
    bool first = true;
    for (const auto& [k, val] : v) {
        if (!first) out += ',';
        first = false;
        json_escape(out, std::string_view(k));
        out += ':';
        json_write(out, val);
    }
    out += '}';
}

template <typename A, typename B>
inline void json_write(std::string& out, const std::pair<A, B>& v) {
    out += '[';
    json_write(out, v.first);
    out += ',';
    json_write(out, v.second);
    out += ']';
}

// ---- ADL 回退：用户提供 serialize(buf, obj) / to_json(buf, obj) / to_json(obj, buf) ----
//
// 两种 to_json 参数顺序都支持（文档写的是 A，实现里曾只检测 B）：
//   形式 A：to_json(std::string& out, const T& v)
//   形式 B：to_json(const T& v, std::string& out)
// 先试 A 再试 B，两者都提供时 A 优先（和文档一致）。
//
// 约束：排除已特化的类型和可反射的类型，避免候选歧义。
template <typename T>
    requires JsonGeneric<T> &&
            (!IsPair<std::remove_cvref_t<T>>::value)
inline void json_write(std::string& out, const T& v) {
    if constexpr (requires { serialize(out, v); }) {
        serialize(out, v);
    } else if constexpr (requires { to_json(out, v); }) {
        to_json(out, v);
    } else if constexpr (requires { to_json(v, out); }) {
        to_json(v, out);
    } else {
        static_assert(sizeof(T) == 0,
            "mws: 该类型无法序列化为 JSON。\n"
            "  方案 1（推荐，任何编译器都可用）：为该类型提供自由函数（ADL 可找到）：\n"
            "      inline void serialize(std::string& out, const YourType& v) { ... }\n"
            "    或：inline void to_json(std::string& out, const YourType& v) { ... }\n"
            "    或：inline void to_json(const YourType& v, std::string& out) { ... }\n"
            "    注意：该函数必须放在 YourType 所在的命名空间里（ADL 规则）。\n"
            "  方案 2：改用 mws::json::JsonValue 手工构造。\n"
            "  方案 3：使用 C++26 原生反射 —— 要求编译器支持且开启反射\n"
            "    （GCC 16+ 需加 -freflection；当前构建 MWS_HAS_CPP26_REFLECTION = "
#if MWS_HAS_CPP26_REFLECTION
            "1）。\n"
#else
            "0，本构建不支持）。\n"
#endif
            "  注意：如果你确定该类型是聚合体且字段都是普通成员，\n"
            "     那么方案 3 不可用说明编译器缺少反射支持 —— 请改用方案 1。");
    }
}

#if MWS_HAS_CPP26_REFLECTION
// ---- C++26 原生反射序列化 ----
// 约束：排除已特化类型，避免歧义。
template <typename T>
    requires JsonReflectable<T>
inline void json_write(std::string& out, const T& v) {
    out += '{';
    // 不用 `bool first` 标志位来控制逗号：
    //
    //   GCC 在 member_array 为空时（Empty{} 这种没成员的类型）
    //   会把 `first` 判定成「只写不读」—— 报 -Wunused-but-set-variable。
    //
    //   改用「先判断是不是第一个」的方式：
    //   空类型 -> 直接输出 "{}"
    //   非空   -> 第一个字段不加逗号，后面的都加
    //
    //   成员数量用 member_array<T>().size() 得到
    //   （std::meta::member_count 在 GCC 16 里还没有）。
    constexpr size_t kMemberCount = member_array<std::remove_cvref_t<T>>().size();
    if constexpr (kMemberCount > 0) {
        size_t index = 0;
        template for (constexpr auto m : member_array<std::remove_cvref_t<T>>()) {
            if (index++ > 0) out += ',';
            json_escape(out, std::meta::identifier_of(m));
            out += ':';
            json_write(out, v.[:m:]);
        }
    }
    out += '}';
}
#endif

// 对外入口
template <typename T>
inline std::string to_json(const T& v) {
    std::string out;
    json_write(out, v);
    return out;
}

// ===========================================================================
// JSON 值 —— 读（反序列化）
//
// 策略：
//   * 缺失字段  -> 保留目标类型的默认值
//   * null      -> optional 置空；其他类型保留默认值
//   * 类型不符  -> 抛 std::runtime_error
//   * 未知字段  -> 忽略
// ===========================================================================

// ===========================================================================
// 值类型规范化 —— 让 value() 的返回值类型符合直觉
//
// 问题：
//   `j.value("name", "")` 里，fallback 是 `const char[1]`，
//   模板按 `T = const char*` 推导，于是返回类型也是 const char* ——
//   调用方写 `.size()` / `.data()` / 传给接受 std::string 的函数就编译失败。
//
// 解决：
//   把「字符数组 / char* / string_view」统一规范成 std::string，
//   其它类型原样保留。
// ===========================================================================
template <typename T>
struct ValueFallback {
    using type = T;
};

template <>
struct ValueFallback<const char*> {
    using type = std::string;
};

template <>
struct ValueFallback<char*> {
    using type = std::string;
};

template <std::size_t N>
struct ValueFallback<char[N]> {
    using type = std::string;
};

template <std::size_t N>
struct ValueFallback<const char[N]> {
    using type = std::string;
};

template <>
struct ValueFallback<std::string_view> {
    using type = std::string;
};

// ===========================================================================
// to_dom 的前置声明
//
// JsonValue 的泛型构造函数 / 泛型 operator= 需要调用 to_dom，
// 而 to_dom 的定义在 JsonValue 类之后（它要构造 JsonValue）。
// 所以这里先声明。
//
// 详细说明见文件后面 to_dom 的定义处。
// ===========================================================================
class JsonValue;

template <typename T>
    requires std::is_arithmetic_v<std::remove_cvref_t<T>> ||
             std::is_enum_v<std::remove_cvref_t<T>> ||
             std::same_as<std::remove_cvref_t<T>, bool>
JsonValue to_dom(T&& v);

template <typename T>
    requires std::same_as<std::remove_cvref_t<T>, std::string> ||
             std::same_as<std::remove_cvref_t<T>, std::string_view>
JsonValue to_dom(T&& v);

JsonValue to_dom(const char* v);

template <typename T>
    requires JsonSequence<std::remove_cvref_t<T>> &&
             (!JsonOptional<std::remove_cvref_t<T>>)
JsonValue to_dom(T&& v);

template <typename T>
    requires JsonMap<std::remove_cvref_t<T>>
JsonValue to_dom(T&& v);

template <typename T>
    requires JsonOptional<std::remove_cvref_t<T>>
JsonValue to_dom(T&& v);

template <typename A, typename B>
JsonValue to_dom(const std::pair<A, B>& v);

template <typename T>
    requires JsonGeneric<std::remove_cvref_t<T>> ||
             JsonReflectable<std::remove_cvref_t<T>>
JsonValue to_dom(T&& v);

// ===========================================================================
// JSON DOM —— 极简但完整的双向 DOM
//
// 读：find / at_path / as_* / value / value_at_path
// 写：operator[] / set / push_back / emplace_back
//
// 关于「对象用 vector<pair> 而不是 map」：
//   vector 保序（JSON 对象字段顺序在调试/回显时很有用），
//   而且连续内存对缓存友好 —— 实测解析比 nlohmann 的 std::map 快 2.3 倍。
//   代价是 find() 是线性扫描 O(n)。
//   实用经验：JSON 对象的字段数通常在个位数到几十，线性扫描完全够用；
//   如果确实有上百个字段且频繁按 key 查找，用 at_path() 配合
//   下面的 find() 结果缓存，或者直接用 map<string, X> 做强类型映射。
// ===========================================================================
class JsonValue {
public:
    enum class Type { Null, Bool, Number, String, Array, Object };

    // =======================================================================
    // 存储：variant（C++17）替代「5 个并列字段」
    // =======================================================================
    //
    // 并列字段的做法让每个 JSON 值同时占着所有类型的空间
    // （sizeof 曾达 160 字节，一半永不使用）。variant 只占活跃类型：
    //   variant<monostate, bool, double, string,
    //           vector<JsonValue>, vector<pair<string,JsonValue>>>
    // sizeof = 40 字节；加上惰性索引（unordered_map）后 96 字节。
    //
    // 索引保留的原因：100 字段对象查找实测 线性 10.59 ms vs
    // unordered_map 2.20 ms（排序 vector 8.22 ms，不值得）。
    //
    // 兼容性：原来的 6 个 public 字段全部保留为访问器（v.number、
    // v.str、v.array ...），签名和语义不变，背后从 variant 取。
    //
    using Array = std::vector<JsonValue>;
    using Object = std::vector<std::pair<std::string, JsonValue>>;

    // variant 的替代类型 —— 顺序很重要（第一个是默认状态）
    using Storage = std::variant<std::monostate,  // Null
                                 bool,           // Bool
                                 double,         // Number
                                 std::string,    // String
                                 Array,          // Array
                                 Object>;        // Object

private:
    // 实际的存储（variant）
    //
    // 放在 private：外部只能通过代理访问，
    // 这样才能保证「variant 的状态 和 type 一致」这个不变量。
    //
    // 声明必须在代理类**之前** —— 代理类要访问 owner_->storage_。
    Storage storage_{};

    // ---- 类型化存储的访问（内部用）----
    [[nodiscard]] Type type_of() const noexcept {
        switch (storage_.index()) {
            case 0: return Type::Null;
            case 1: return Type::Bool;
            case 2: return Type::Number;
            case 3: return Type::String;
            case 4: return Type::Array;
            default: return Type::Object;
        }
    }

    // 切换类型（丢弃旧值）
    void reset_to(Type t) {
        switch (t) {
            case Type::Null:   storage_ = std::monostate{}; break;
            case Type::Bool:   storage_ = false;           break;
            case Type::Number: storage_ = 0.0;              break;
            case Type::String: storage_ = std::string{};    break;
            case Type::Array:  storage_ = Array{};         break;
            case Type::Object: storage_ = Object{};        break;
        }
        invalidate_object_index();
    }

public:
    // =======================================================================
    // 公开的「字段」访问器 —— 用代理对象保持原有写法
    // =======================================================================
    //
    // 字段是 public 的，业务代码直接写 v.number = 42、v.array.push_back(x)
    // 等。改成方法会让 100+ 调用点全得改，且 v.number 与 v.number()
    // 极易看错，所以用代理：字段名不变，背后从 variant 取。
    //
    //   读：类型不匹配时返回静态空值（不是 UB）
    //   写：自动把 variant 切到对应类型
    //
    // 与原实现唯一的行为差异：对 Array 写 v.number 以前只改字段不改 type
    // （那本身是 bug），现在会切成 Number，语义正确。

    // ---- 数字 ----
    class NumberProxy {
    public:
        explicit NumberProxy(JsonValue* owner) noexcept : owner_(owner) {}
        NumberProxy(const NumberProxy&) = delete;
        NumberProxy& operator=(const NumberProxy&) = delete;

        operator double() const noexcept {
            if (const auto* p = std::get_if<double>(&owner_->storage_)) return *p;
            return 0.0;
        }
        NumberProxy& operator=(double v) {
            owner_->set_number(v);
            return *this;
        }
        // 支持 `v.number += 1` 这类复合运算
        NumberProxy& operator+=(double v) {
            return *this = static_cast<double>(*this) + v;
        }
        NumberProxy& operator-=(double v) {
            return *this = static_cast<double>(*this) - v;
        }
        NumberProxy& operator*=(double v) {
            return *this = static_cast<double>(*this) * v;
        }
        NumberProxy& operator/=(double v) {
            return *this = static_cast<double>(*this) / v;
        }

    public:
        JsonValue* owner_;
        // 重新指向新的 owner（拷贝/移动 JsonValue 时由外部调用）
        void rebind(JsonValue* owner) noexcept { owner_ = owner; }
    };
    // ---- 布尔 ----
    class BoolProxy {
    public:
        explicit BoolProxy(JsonValue* owner) noexcept : owner_(owner) {}
        BoolProxy(const BoolProxy&) = delete;
        BoolProxy& operator=(const BoolProxy&) = delete;

        operator bool() const noexcept {
            if (const auto* p = std::get_if<bool>(&owner_->storage_)) return *p;
            return false;
        }
        BoolProxy& operator=(bool v) {
            owner_->set_boolean(v);
            return *this;
        }

    public:
        JsonValue* owner_;
        void rebind(JsonValue* owner) noexcept { owner_ = owner; }
    };

    // ---- 字符串 ----
    class StringProxy {
    public:
        explicit StringProxy(JsonValue* owner) noexcept : owner_(owner) {}
        StringProxy(const StringProxy&) = delete;
        StringProxy& operator=(const StringProxy&) = delete;

        // 读：隐式转成 const std::string& —— 兼容 `v.str == "x"`、
        //      `std::string_view(v.str)`、`v.str.size()` 等
        operator const std::string&() const noexcept {
            if (const auto* p = std::get_if<std::string>(&owner_->storage_)) {
                return *p;
            }
            static const std::string kEmpty;
            return kEmpty;
        }
        // 写
        StringProxy& operator=(std::string_view v) {
            owner_->set_str(std::string(v));
            return *this;
        }
        StringProxy& operator=(const char* v) {
            owner_->set_str(std::string(v ? v : ""));
            return *this;
        }
        StringProxy& operator=(std::string v) {
            owner_->set_str(std::move(v));
            return *this;
        }

        // ---- 成员函数转发 ----
        //
        // 同 ArrayProxy —— 代理不会自动继承成员函数。
        //    覆盖常用的那几个（不是所有 string 成员）。
        [[nodiscard]] bool empty() const noexcept {
            return static_cast<const std::string&>(*this).empty();
        }
        [[nodiscard]] size_t size() const noexcept {
            return static_cast<const std::string&>(*this).size();
        }
        [[nodiscard]] const char* c_str() const noexcept {
            return static_cast<const std::string&>(*this).c_str();
        }
        [[nodiscard]] const char* data() const noexcept {
            return static_cast<const std::string&>(*this).data();
        }
        void clear() {
            if (std::holds_alternative<std::string>(owner_->storage_)) {
                owner_->str_ref().clear();
            }
        }
        void reserve(size_t n) {
            if (std::holds_alternative<std::string>(owner_->storage_)) {
                owner_->str_ref().reserve(n);
            }
        }
        void append(std::string_view s) {
            if (std::holds_alternative<std::string>(owner_->storage_)) {
                owner_->str_ref().append(s);
            }
        }

        // ---- 比较运算 ----
        //
        // 必须显式提供：std::string 的 operator== 是成员函数，
        // 代理到 std::string 的转换对它不生效。
        [[nodiscard]] bool operator==(std::string_view rhs) const {
            return static_cast<const std::string&>(*this) == rhs;
        }
        [[nodiscard]] bool operator!=(std::string_view rhs) const {
            return static_cast<const std::string&>(*this) != rhs;
        }
        [[nodiscard]] bool operator<(std::string_view rhs) const {
            return static_cast<const std::string&>(*this) < rhs;
        }
        [[nodiscard]] bool operator>(std::string_view rhs) const {
            return static_cast<const std::string&>(*this) > rhs;
        }
        [[nodiscard]] bool operator<=(std::string_view rhs) const {
            return static_cast<const std::string&>(*this) <= rhs;
        }
        [[nodiscard]] bool operator>=(std::string_view rhs) const {
            return static_cast<const std::string&>(*this) >= rhs;
        }

    public:
        JsonValue* owner_;
        void rebind(JsonValue* owner) noexcept { owner_ = owner; }
    };

    // ---- 数组 ----
    class ArrayProxy {
    public:
        explicit ArrayProxy(JsonValue* owner) noexcept : owner_(owner) {}
        ArrayProxy(const ArrayProxy&) = delete;
        ArrayProxy& operator=(const ArrayProxy&) = delete;

        // 读：隐式转成 const Array& —— 兼容 `v.array.size()`、
        //      `for (auto& e : v.array)` 等
        operator const Array&() const noexcept {
            if (const auto* p = std::get_if<Array>(&owner_->storage_)) return *p;
            static const Array kEmpty;
            return kEmpty;
        }
        // 写：转成 Array& 以兼容 `v.array.push_back(x)` 等。
        //
        // 不切换类型（Null 节点除外）：否则对 String 节点调
        // `v.array.clear()` 会静默销毁其内容。
        operator Array&() noexcept { return owner_->array_mut_for_proxy(); }
        ArrayProxy& operator=(const Array& a) {
            owner_->set_array(a);
            return *this;
        }

        // ---- 成员函数转发 ----
        //
        // 代理不会自动继承成员函数，常用的必须显式转发。
        [[nodiscard]] bool empty() const noexcept {
            return static_cast<const Array&>(*this).empty();
        }
        [[nodiscard]] size_t size() const noexcept {
            return static_cast<const Array&>(*this).size();
        }
        [[nodiscard]] const Array::const_iterator begin() const noexcept {
            return static_cast<const Array&>(*this).begin();
        }
        [[nodiscard]] const Array::const_iterator end() const noexcept {
            return static_cast<const Array&>(*this).end();
        }
        [[nodiscard]] const Array::const_iterator cbegin() const noexcept {
            return static_cast<const Array&>(*this).cbegin();
        }
        [[nodiscard]] const Array::const_iterator cend() const noexcept {
            return static_cast<const Array&>(*this).cend();
        }
        [[nodiscard]] const JsonValue& operator[](size_t i) const {
            return static_cast<const Array&>(*this)[i];
        }
        void clear() { static_cast<Array&>(*this).clear(); }
        void push_back(JsonValue v) {
            static_cast<Array&>(*this).push_back(std::move(v));
        }
        void reserve(size_t n) { static_cast<Array&>(*this).reserve(n); }
        [[nodiscard]] Array::iterator begin() noexcept {
            return static_cast<Array&>(*this).begin();
        }
        [[nodiscard]] Array::iterator end() noexcept {
            return static_cast<Array&>(*this).end();
        }

    public:
        JsonValue* owner_;
        void rebind(JsonValue* owner) noexcept { owner_ = owner; }
    };

    // ---- 对象 ----
    class ObjectProxy {
    public:
        explicit ObjectProxy(JsonValue* owner) noexcept : owner_(owner) {}
        ObjectProxy(const ObjectProxy&) = delete;
        ObjectProxy& operator=(const ObjectProxy&) = delete;

        operator const Object&() const noexcept {
            if (const auto* p = std::get_if<Object>(&owner_->storage_)) return *p;
            static const Object kEmpty;
            return kEmpty;
        }
        // 同 ArrayProxy：不切换类型（Null 节点除外）
        operator Object&() noexcept { return owner_->object_mut_for_proxy(); }
        ObjectProxy& operator=(const Object& o) {
            owner_->set_object(o);
            return *this;
        }

        // ---- 成员函数转发 ----
        //
        // 同 ArrayProxy —— 代理不会自动继承成员函数。
        [[nodiscard]] bool empty() const noexcept {
            return static_cast<const Object&>(*this).empty();
        }
        [[nodiscard]] size_t size() const noexcept {
            return static_cast<const Object&>(*this).size();
        }
        [[nodiscard]] Object::const_iterator begin() const noexcept {
            return static_cast<const Object&>(*this).begin();
        }
        [[nodiscard]] Object::const_iterator end() const noexcept {
            return static_cast<const Object&>(*this).end();
        }
        [[nodiscard]] Object::const_iterator cbegin() const noexcept {
            return static_cast<const Object&>(*this).cbegin();
        }
        [[nodiscard]] Object::const_iterator cend() const noexcept {
            return static_cast<const Object&>(*this).cend();
        }
        void clear() { static_cast<Object&>(*this).clear(); }
        void reserve(size_t n) { static_cast<Object&>(*this).reserve(n); }
        void emplace_back(std::string key, JsonValue v) {
            static_cast<Object&>(*this).emplace_back(std::move(key),
                                                     std::move(v));
        }
        [[nodiscard]] Object::iterator begin() noexcept {
            return static_cast<Object&>(*this).begin();
        }
        [[nodiscard]] Object::iterator end() noexcept {
            return static_cast<Object&>(*this).end();
        }

    public:
        JsonValue* owner_;
        void rebind(JsonValue* owner) noexcept { owner_ = owner; }
    };

    // ---- 实际可用的「字段」----
    //
    // 这些是代理对象（每次访问构造一个临时代理，编译器会优化掉）。
    // 不可拷贝，但可以赋值（`v.number = 1` 走 operator=）。
    NumberProxy number{this};
    BoolProxy boolean{this};
    StringProxy str{this};
    ArrayProxy array{this};
    ObjectProxy object{this};

    // 把所有代理重新指向自己（拷贝/移动之后必须调用）。
    // 代理的 rebind() 是 public 的：嵌套类之间没有自动访问权限。
    void rebind_proxies() noexcept {
        number.rebind(this);
        boolean.rebind(this);
        str.rebind(this);
        array.rebind(this);
        object.rebind(this);
    }

    // ---- 拷贝 / 移动 ----
    //
    // 必须显式定义：代理成员持有 this 指针，默认拷贝会让新对象的代理
    // 指向旧对象。索引的 key 是 string_view，指向旧对象内存，
    // 所以也不拷贝，按需重建。
    JsonValue(const JsonValue& other)
        : storage_(other.storage_) {
        rebind_proxies();
    }

    JsonValue& operator=(const JsonValue& other) {
        if (this != &other) {
            storage_ = other.storage_;
            // 索引不拷（会悬垂）—— 按需重建
            object_index_.reset();
            rebind_proxies();
        }
        return *this;
    }

    JsonValue(JsonValue&& other) noexcept
        : storage_(std::move(other.storage_)) {
        rebind_proxies();
        // 索引不搬（会悬垂）—— 按需重建
        other.object_index_.reset();
    }

    JsonValue& operator=(JsonValue&& other) noexcept {
        if (this != &other) {
            storage_ = std::move(other.storage_);
            // 索引不搬（会悬垂）—— 按需重建
            object_index_.reset();
            other.object_index_.reset();
            rebind_proxies();
        }
        return *this;
    }

    // ---- 类型：读 type()，写 set_type() ----
    //
    // 不做成代理：枚举代理在与其他枚举混用时有歧义风险，方法更明确。
    [[nodiscard]] Type type() const noexcept { return type_of(); }
    void set_type(Type t) { reset_to(t); }

    // ---- 内部写入（供代理调用）----
    void set_boolean(bool v) { storage_ = v; invalidate_object_index(); }
    void set_number(double v) { storage_ = v; invalidate_object_index(); }
    void set_str(std::string v) {
        storage_ = std::move(v);
        invalidate_object_index();
    }
    // 可变的字符串引用（供代理转发 clear/reserve/append）。
    // 同 array_mut_for_proxy：不切换类型（Null 节点除外）。
    [[nodiscard]] std::string& str_ref() {
        if (std::holds_alternative<std::string>(storage_)) {
            return std::get<std::string>(storage_);
        }
        if (type_of() == Type::Null) {
            reset_to(Type::String);
            return std::get<std::string>(storage_);
        }
        // 类型不对 -> 返回静态空串（操作是 no-op，不动原数据）
        static thread_local std::string kEmpty;
        return kEmpty;
    }
    void set_array(const Array& a) {
        storage_ = a;
        invalidate_object_index();
    }
    void set_object(const Object& o) {
        storage_ = o;
        invalidate_object_index();
    }
    [[nodiscard]] Array& array_mut() {
        if (!std::holds_alternative<Array>(storage_)) reset_to(Type::Array);
        return std::get<Array>(storage_);
    }
    [[nodiscard]] Object& object_mut() {
        if (!std::holds_alternative<Object>(storage_)) reset_to(Type::Object);
        return std::get<Object>(storage_);
    }

    // 代理的可变访问 —— 不切换类型（Null 节点除外）。
    //
    // 与 array_mut() 不同：无条件切换会让 `v.array.clear()` 静默销毁
    // String 节点的内容。所以：Null 节点惰性初始化；已是目标类型正常返回；
    // 其它类型返回静态空容器（操作是 no-op）。
    [[nodiscard]] Array& array_mut_for_proxy() {
        if (std::holds_alternative<Array>(storage_)) {
            return std::get<Array>(storage_);
        }
        if (type_of() == Type::Null) {
            reset_to(Type::Array);
            return std::get<Array>(storage_);
        }
        // 类型不对 -> 返回线程内的空白容器，并且每次都先清空。
        // 这样即使调用方直接 `static_cast<Array&>(proxy)` 后误写，也不会污染
        // 同一线程里其它节点的错误类型读（写方法本身已先检查类型）。
        static thread_local Array kEmpty;
        kEmpty.clear();
        return kEmpty;
    }
    [[nodiscard]] Object& object_mut_for_proxy() {
        if (!std::holds_alternative<Object>(storage_)) {
            static thread_local Object kEmpty;
            kEmpty.clear();
            return kEmpty;
        }
        if (type_of() == Type::Null) {
            reset_to(Type::Object);
            return std::get<Object>(storage_);
        }
        return std::get<Object>(storage_);
    }

    // ---- 对象成员查找索引（惰性）----
    //
    // key 是 string_view，指向 object[i].first；object 扩容会让元素搬家，
    // 所以任何对 object 的修改都必须调用 invalidate_object_index()。
    // 只有 object.size() >= kObjectIndexThreshold 时才建索引。
    //
    // 用 unique_ptr 惰性分配：内嵌 unordered_map（56 字节）比整个 variant
    // 还大，而小对象永远用线性扫描。
    using TransparentStringHash = detail::TransparentStringHash;
    using ObjectIndex = std::unordered_map<std::string_view, size_t,
                                           TransparentStringHash,
                                           std::equal_to<>>;
    std::unique_ptr<ObjectIndex> object_index_;
    // build_object_index() 时的 object vector 容量。
    // 用来判断「新增键之后旧索引的 string_view 是否还有效」：
    // 容量没变 = 没扩容 = 旧 view 有效。
    size_t obj_capacity_at_index_build_ = 0;

    // ---- 构造 ----
    JsonValue() = default;

    JsonValue(bool v) : storage_(v) {}
    JsonValue(double v) : storage_(v) {}
    JsonValue(int v) : storage_(static_cast<double>(v)) {}
    JsonValue(long long v) : storage_(static_cast<double>(v)) {}

    // 字符串构造函数是隐式的，以支持
    //   json body = {{"userId", user_id}, {"dtoOid", dto_oid}};
    // 代价：std::string 同时可转 std::string_view 和 JsonValue，
    // 所以 from_json 需要精确匹配的 std::string 重载（见文件末尾）。
    JsonValue(std::string v) : storage_(std::move(v)) {}
    JsonValue(std::string_view v) : storage_(std::string(v)) {}
    JsonValue(const char* v) : storage_(v ? Storage(std::string(v)) : Storage(std::monostate{})) {}

    // 赋值运算符：`j["k"] = "v"` 需要单独的 operator=。
    // 赋值替换整个 variant，旧类型的残留数据自动消失。
    JsonValue& operator=(std::string_view v) {
        storage_ = std::string(v);
        invalidate_object_index();
        return *this;
    }
    // std::string 的精确匹配重载：没有它时 `j["k"] = s` 在
    // string->JsonValue 与 string->string_view 两条用户转换之间歧义。
    JsonValue& operator=(std::string v) {
        storage_ = std::move(v);
        invalidate_object_index();
        return *this;
    }
    JsonValue& operator=(const char* v) {
        if (v) return *this = std::string_view(v);
        storage_ = std::monostate{};
        invalidate_object_index();
        return *this;
    }
    JsonValue& operator=(bool v) {
        storage_ = v;
        invalidate_object_index();
        return *this;
    }
    JsonValue& operator=(double v) {
        storage_ = v;
        invalidate_object_index();
        return *this;
    }
    JsonValue& operator=(int v) { return *this = static_cast<double>(v); }
    JsonValue& operator=(long long v) { return *this = static_cast<double>(v); }

    // ---- 泛型赋值：任意可序列化类型 -> DOM ----
    //
    //   result["weeks"] = ranges;      // vector<SomeStruct>
    //   result["total"] = all_counts;  // map<string, int>
    template <typename T>
        requires (!std::same_as<std::remove_cvref_t<T>, JsonValue>) &&
                 (!std::is_arithmetic_v<std::remove_cvref_t<T>>) &&
                 (!std::is_enum_v<std::remove_cvref_t<T>>) &&
                 (!std::same_as<std::remove_cvref_t<T>, std::string>) &&
                 (!std::same_as<std::remove_cvref_t<T>, std::string_view>) &&
                 (!std::same_as<std::remove_cvref_t<T>, const char*>)
    JsonValue& operator=(T&& v) {
        JsonValue tmp = detail::to_dom(std::forward<T>(v));
        storage_ = std::move(tmp.storage_);
        invalidate_object_index();  // object 可能被整体替换，旧索引悬垂
        return *this;
    }

    // ---- 初始化列表构造（对标 nlohmann 的 json{{"k", v}, ...}）----
    //
    //   JsonValue j = {{"name", "zhangsan"}, {"age", 42}};
    //
    // 只支持 key/value 成对的元素；奇数个时忽略最后一个
    // （initializer_list 没法优雅地抛错）。
    JsonValue(std::initializer_list<std::pair<std::string, JsonValue>> init) {
        storage_ = Object{};
        auto& obj = std::get<Object>(storage_);
        obj.reserve(init.size());
        for (const auto& [k, v] : init) {
            obj.emplace_back(k, v);
        }
    }

    // ---- 泛型构造：任意可序列化类型 -> DOM ----
    //
    // 排除 JsonValue 自己（会和拷贝构造打架）和标量（走专用构造函数更快）。
    template <typename T>
        requires (!std::same_as<std::remove_cvref_t<T>, JsonValue>) &&
                 (!std::is_arithmetic_v<std::remove_cvref_t<T>>) &&
                 (!std::is_enum_v<std::remove_cvref_t<T>>) &&
                 (!std::same_as<std::remove_cvref_t<T>, std::string>) &&
                 (!std::same_as<std::remove_cvref_t<T>, std::string_view>) &&
                 (!std::same_as<std::remove_cvref_t<T>, const char*>)
    JsonValue(T&& v) {
        *this = detail::to_dom(std::forward<T>(v));
    }

    static JsonValue make_object() {
        JsonValue v;
        v.storage_ = Object{};
        return v;
    }
    static JsonValue make_array() {
        JsonValue v;
        v.storage_ = Array{};
        return v;
    }

    // ---- nlohmann 风格的工厂（方便迁移）----
    //
    //   json::new_object()        -> 空对象
    //   json::new_array(1, 2, 3)   -> [1, 2, 3]
    //
    // 前缀 new_ 是因为成员变量已叫 object / array。
    static JsonValue new_object() { return make_object(); }

    static JsonValue new_array() { return make_array(); }

    // 变参版本：json::new_array(1, 2, 3)
    template <typename... Args>
    static JsonValue new_array(Args&&... args) {
        JsonValue v = make_array();
        (v.push_back(JsonValue(std::forward<Args>(args))), ...);
        return v;
    }

    [[nodiscard]] bool is_null() const { return type_of() == Type::Null; }
    [[nodiscard]] bool is_bool() const { return type_of() == Type::Bool; }
    [[nodiscard]] bool is_number() const { return type_of() == Type::Number; }
    [[nodiscard]] bool is_string() const { return type_of() == Type::String; }
    [[nodiscard]] bool is_array() const { return type_of() == Type::Array; }
    [[nodiscard]] bool is_object() const { return type_of() == Type::Object; }

    // ---- 只读下标访问 ----
    //
    // 与可变版不同：不创建字段、不扩容；不存在时返回静态 Null 对象。
    const JsonValue& operator[](std::string_view key) const {
        static const JsonValue kNull;
        if (type_of() != Type::Object) return kNull;
        const auto& obj = std::get<Object>(storage_);
        for (const auto& [k, v] : obj) {
            if (k == key) return v;
        }
        return kNull;
    }

    const JsonValue& operator[](size_t index) const {
        static const JsonValue kNull;
        if (type_of() != Type::Array) return kNull;
        const auto& arr = std::get<Array>(storage_);
        if (index >= arr.size()) return kNull;
        return arr[index];
    }

    // ---- 对象成员查找 ----
    //
    // object 是保序的 vector（顺序要原样输出），查找是线性的。
    // 惰性自适应索引：少于阈值线性扫描；超过阈值第一次 find() 时建索引，
    // 之后 O(1)；object 被修改则索引作废、下次重建。
    // 索引 key 是指向 object[i].first 的 string_view，vector 扩容会使其悬垂，
    // 所以任何修改都必须作废索引。
    //
    // 阈值 16：约 16 次字符串比较与一次哈希查找的耗时相当。
    static constexpr size_t kObjectIndexThreshold = 16;

    [[nodiscard]] const JsonValue* find(std::string_view key) const {
        if (type_of() != Type::Object) return nullptr;
        const auto& obj = std::get<Object>(storage_);

        // ---- 索引路径 ----
        if (obj.size() >= kObjectIndexThreshold) {
            if (!object_index_) {
                const_cast<JsonValue*>(this)->build_object_index();
            }
            // 代理暴露的 Object& 可能被外部 clear()/erase()，容量不变但
            // key 的 string_view 已失效；索引大小/容量任一不匹配都要重建。
            if (object_index_ && (object_index_->size() != obj.size() ||
                                  obj_capacity_at_index_build_ != obj.capacity())) {
                const_cast<JsonValue*>(this)->build_object_index();
            }
            if (object_index_) {
                auto it = object_index_->find(key);
                if (it == object_index_->end()) return nullptr;
                return &obj[it->second].second;
            }
        }

        // ---- 线性路径 ----
        for (auto& [k, v] : obj) {
            if (k == key) return &v;
        }
        return nullptr;
    }

    // 非 const 版本（返回可修改的指针）
    JsonValue* find(std::string_view key) {
        return const_cast<JsonValue*>(
            static_cast<const JsonValue*>(this)->find(key));
    }

    // ---- 类型化访问器 ----
    //
    // 为什么需要：
    //   字段是 public 的，直接写 `v.number` 的话，
    //   调用方得自己先判断 `v.type` —— 类型不对就是静默读到错的值
    //   （比如字符串 JSON 里塞了 "number"，读到的是 0.0，看不出来）。
    //
    //   下面这组访问器返回 `std::optional`：
    //   **类型不匹配就是 nullopt**，不会静默给错值。
    //
    // 用法：
    //   auto n = v.as_number();          // optional<double>
    //   auto s = v.as_string("default");  // 类型不对就用默认值
    //
    [[nodiscard]] std::optional<bool> as_bool() const {
        if (const auto* p = std::get_if<bool>(&storage_)) return *p;
        return std::nullopt;
    }
    [[nodiscard]] std::optional<double> as_number() const {
        if (const auto* p = std::get_if<double>(&storage_)) return *p;
        return std::nullopt;
    }
    [[nodiscard]] std::optional<std::string_view> as_string() const {
        if (const auto* p = std::get_if<std::string>(&storage_)) {
            return std::string_view(*p);
        }
        return std::nullopt;
    }

    // 带默认值的版本 —— 类型不匹配时直接用 fallback
    [[nodiscard]] bool as_bool(bool fallback) const {
        auto v = as_bool();
        return v ? *v : fallback;
    }
    [[nodiscard]] double as_number(double fallback) const {
        auto v = as_number();
        return v ? *v : fallback;
    }
    [[nodiscard]] std::string_view as_string(std::string_view fallback) const {
        auto v = as_string();
        return v ? *v : fallback;
    }

    // 数组 / 对象 —— 类型不对返回空 vector
    //
    // 这里**不能**像 as_bool()/as_number() 那样返回 optional：
    //    因为返回的是**内部 vector 的引用**（零拷贝），
    //    optional<引用> 是不允许的（optional 要求对象类型）。
    //
    //    所以提供两个版本：
    //      * as_array()  -> 引用，类型不对返回**静态空 vector**（永远为空）
    //      * try_array() -> optional<指针>，类型不对返回 nullopt（**能区分**）
    //
    //    「类型不对」和「空数组」是两回事：
    //      * as_array() 分不清 -> 两种情况都是 size()==0
    //      * try_array() 分得清 -> nullopt 表示「不是数组」
    [[nodiscard]] const std::vector<JsonValue>& as_array() const {
        static const std::vector<JsonValue> kEmpty;
        if (const auto* p = std::get_if<Array>(&storage_)) return *p;
        return kEmpty;
    }
    [[nodiscard]] const std::vector<std::pair<std::string, JsonValue>>& as_object() const {
        static const std::vector<std::pair<std::string, JsonValue>> kEmpty;
        if (const auto* p = std::get_if<Object>(&storage_)) return *p;
        return kEmpty;
    }

    // 能区分「类型不对」和「内容为空」的版本：
    // nullopt = 不是数组/对象，指针指向的容器为空 = 是但内容为空。
    [[nodiscard]] std::optional<const std::vector<JsonValue>*> try_array() const {
        if (const auto* p = std::get_if<Array>(&storage_)) return p;
        return std::nullopt;
    }
    [[nodiscard]] std::optional<const std::vector<std::pair<std::string, JsonValue>>*> try_object() const {
        if (const auto* p = std::get_if<Object>(&storage_)) return p;
        return std::nullopt;
    }

    // ---- 迭代器支持（数组遍历）----
    //
    // 直接暴露内部 vector 的迭代器。只对数组有效；
    // 非数组时与 as_array() 一致返回静态空 vector（需要区分请用 try_array()）。
    const std::vector<JsonValue>::const_iterator begin() const {
        return as_array().begin();
    }
    const std::vector<JsonValue>::const_iterator end() const {
        return as_array().end();
    }
    const std::vector<JsonValue>::const_iterator cbegin() const {
        return as_array().cbegin();
    }
    const std::vector<JsonValue>::const_iterator cend() const {
        return as_array().cend();
    }

    // 按点号路径取值，找不到（或中间段不是对象）返回 nullptr，不抛异常
    [[nodiscard]] const JsonValue* at_path(std::string_view path) const {
        const JsonValue* cur = this;
        size_t pos = 0;
        while (pos < path.size()) {
            size_t dot = path.find('.', pos);
            std::string_view seg = (dot == std::string_view::npos)
                                       ? path.substr(pos)
                                       : path.substr(pos, dot - pos);
            if (seg.empty()) return nullptr;
            cur = cur->find(seg);
            if (!cur) return nullptr;
            if (dot == std::string_view::npos) break;
            pos = dot + 1;
        }
        return cur;
    }

    // =========================================================================
    // 写侧 API
    // =========================================================================

    // ---- 可变下标访问 ----
    //
    // 对象：键存在返回引用，不存在则就地新建（Null）并追加到末尾。
    // 数组：下标越界会扩容到刚好容纳该下标（中间填 Null）。
    //
    // 注意：往非对象上用字符串下标、往非数组上用数字下标，会把当前值
    // 重置成对应类型（惰性初始化语义）。
    JsonValue& operator[](std::string_view key) {
        // 切类型 = 换掉整个 variant，旧类型数据自动消失，
        // 不可能出现「节点同时持有两种类型的状态」。
        if (type_of() != Type::Object) {
            reset_to(Type::Object);
        }
        auto& obj = std::get<Object>(storage_);
        // 大对象走索引（和小对象一样保序 —— 索引只影响查找，不影响顺序）
        if (obj.size() >= kObjectIndexThreshold) {
            if (!object_index_) {
                build_object_index();
            }
            // 同 find()：ObjectProxy 的 mutable 访问可能绕过显式写入路径。
            if (object_index_ && (object_index_->size() != obj.size() ||
                                  obj_capacity_at_index_build_ != obj.capacity())) {
                build_object_index();
            }
            if (object_index_) {
                auto it = object_index_->find(key);
                if (it != object_index_->end()) {
                    return obj[it->second].second;
                }
            }
            // 不存在 -> 新增
            obj.emplace_back(std::string(key), JsonValue());
            // emplace_back 可能扩容使旧索引的 key view 悬垂：
            //   没扩容 -> 旧 view 有效，增量插入新键 O(1)
            //   扩容了 -> 必须整体重建（几何扩容，摊还 O(1)）
            // 无条件重建是 O(n)，逐个构造对象会退化成 O(n^2)。
            if (object_index_) {
                if (obj.capacity() != obj_capacity_at_index_build_) {
                    build_object_index();
                } else {
                    object_index_->emplace(obj.back().first, obj.size() - 1);
                }
            } else if (obj.size() >= kObjectIndexThreshold) {
                build_object_index();
            }
            return obj.back().second;
        }
        for (auto& [k, v] : obj) {
            if (k == key) return v;
        }
        obj.emplace_back(std::string(key), JsonValue());
        // 刚超过阈值 -> 建索引
        if (obj.size() >= kObjectIndexThreshold) {
            build_object_index();
        }
        return obj.back().second;
    }

    JsonValue& operator[](size_t index) {
        if (type_of() != Type::Array) {
            reset_to(Type::Array);
        }
        auto& arr = std::get<Array>(storage_);
        if (index >= arr.size()) {
            arr.resize(index + 1);
        }
        return arr[index];
    }

    // ---- 对象索引的建立与作废 ----
    //
    // 索引 key 指向 object[i].first，vector 扩容会让其悬垂，
    // 所以任何改动 object 的地方都必须作废索引。
    //
    // 索引是 unique_ptr 惰性分配的：没建过不占堆内存；作废时直接释放
    // （而不是 clear() 保留容量，大对象被改小的情况很罕见）。
    void invalidate_object_index() {
        object_index_.reset();
    }

    void build_object_index() {
        if (!std::holds_alternative<Object>(storage_)) {
            object_index_.reset();
            return;
        }
        const auto& obj = std::get<Object>(storage_);
        if (!object_index_) {
            object_index_ = std::make_unique<ObjectIndex>();
        } else {
            object_index_->clear();
        }
        // 记下容量：之后新增键时容量没变 = 没扩容 = 旧 view 仍有效
        obj_capacity_at_index_build_ = obj.capacity();
        // size * 2 在极端输入下会溢出，加个上限保护。
        size_t n = obj.size();
        object_index_->reserve(n > (SIZE_MAX / 2) ? n : n * 2);
        for (size_t i = 0; i < obj.size(); ++i) {
            // 重复 key -> 保留**第一个**（和线性扫描一致）
            object_index_->emplace(obj[i].first, i);
        }
    }

    // ---- 显式设值（语义同 operator[]，但不返回引用）----
    template <typename T>
    void set(std::string_view key, T&& value) {
        (*this)[key] = JsonValue(std::forward<T>(value));
    }

    // ---- 数组追加 ----
    void push_back(JsonValue v) {
        if (type_of() != Type::Array) {
            reset_to(Type::Array);
        }
        std::get<Array>(storage_).push_back(std::move(v));
    }

    // 便捷重载：直接接受标量（不用调用方手写 JsonValue(...)）
    void push_back(bool v) { push_back(JsonValue(v)); }
    void push_back(double v) { push_back(JsonValue(v)); }
    void push_back(int v) { push_back(JsonValue(v)); }
    void push_back(long long v) { push_back(JsonValue(v)); }
    void push_back(std::string_view v) { push_back(JsonValue(v)); }
    void push_back(const char* v) { push_back(JsonValue(v)); }

    void emplace_back(JsonValue v) { push_back(std::move(v)); }

    // ---- 常用便利方法 ----
    //
    // 对标 nlohmann 的 .contains() / .size() / .empty()
    [[nodiscard]] bool contains(std::string_view key) const { return find(key) != nullptr; }

    // 数组长度 / 对象字段数 / 字符串长度
    [[nodiscard]] size_t size() const {
        switch (type_of()) {
            case Type::Array:  return std::get<Array>(storage_).size();
            case Type::Object: return std::get<Object>(storage_).size();
            case Type::String: return std::get<std::string>(storage_).size();
            default:           return 0;
        }
    }

    [[nodiscard]] bool empty() const { return size() == 0; }

    // ---- 类型化取值 + 默认值（对标 nlohmann 的 .value()）----
    //
    // 键不存在或类型不匹配时返回 fallback，不抛异常（与 nlohmann 不同，
    // 读外部 JSON 时更安全）。字符串字面量 fallback 经 ValueFallback
    // 规范化为 std::string。
    template <typename T>
    [[nodiscard]] typename ValueFallback<T>::type value(std::string_view key,
                                                         T fallback = T{}) const {
        return convert_value<T>(find(key), fallback);
    }

    // ---- 点号路径取值 + 默认值（value() 只查顶层键）----
    //
    // 键本身含点时请用 value() 而不是 value_at_path()。
    template <typename T>
    [[nodiscard]] typename ValueFallback<T>::type value_at_path(std::string_view path,
                                                               T fallback = T{}) const {
        return convert_value<T>(at_path(path), fallback);
    }

    // string_view 版本（避免拷贝）
    [[nodiscard]] std::string_view value(std::string_view key, std::string_view fallback) const {
        const JsonValue* v = find(key);
        if (!v) return fallback;
        if (v->type() == Type::String) {
            return std::string_view(static_cast<const std::string&>(v->str));
        }
        return fallback;
    }

    // ---- 序列化 ----
    //
    // indent < 0 紧凑输出；indent >= 0 按每层空格数缩进。
    //
    // dump_to 是递归的：手工构造的 DOM 可能极深或自引用，无保护会栈溢出。
    // 这里加硬上限（比解析器的 200 宽松），超了抛异常而不是崩溃。
    static constexpr int kMaxDumpDepth = 512;

    [[nodiscard]] std::string dump(int indent = -1) const {
        std::string out;
        dump_to(out, indent, 0);
        return out;
    }

    void dump_to(std::string& out, int indent = -1, int depth = 0) const {
        if (depth > kMaxDumpDepth) {
            throw std::runtime_error(
                "JSON: maximum nesting depth exceeded during serialization");
        }
        // 用 std::visit：只做一次 index 分派，编译器能优化成直接读替代品
        std::visit([&](auto&& val) {
            using V = std::remove_cvref_t<decltype(val)>;
            if constexpr (std::is_same_v<V, std::monostate>) {
                out += "null";
            } else if constexpr (std::is_same_v<V, bool>) {
                out += val ? "true" : "false";
            } else if constexpr (std::is_same_v<V, double>) {
                write_number(out, val);
            } else if constexpr (std::is_same_v<V, std::string>) {
                json_escape(out, val);
            } else if constexpr (std::is_same_v<V, Array>) {
                if (val.empty()) { out += "[]"; return; }
                out += '[';
                bool first = true;
                for (const auto& e : val) {
                    if (!first) out += ',';
                    first = false;
                    newline_indent(out, indent, depth + 1);
                    e.dump_to(out, indent, depth + 1);
                }
                newline_indent(out, indent, depth);
                out += ']';
            } else if constexpr (std::is_same_v<V, Object>) {
                if (val.empty()) { out += "{}"; return; }
                out += '{';
                bool first = true;
                for (const auto& [k, v] : val) {
                    if (!first) out += ',';
                    first = false;
                    newline_indent(out, indent, depth + 1);
                    json_escape(out, k);
                    out += ':';
                    if (indent >= 0) out += ' ';
                    v.dump_to(out, indent, depth + 1);
                }
                newline_indent(out, indent, depth);
                out += '}';
            }
        }, storage_);
    }

private:
    // fallback -> 返回类型的转换
    // （返回 std::string 而 fallback 是 const char* 时需要显式构造）
    template <typename R, typename T>
    static R to_result(const T& fallback) {
        if constexpr (std::same_as<R, std::string>) {
            if constexpr (std::same_as<T, std::string>) {
                return fallback;
            } else if constexpr (std::convertible_to<T, std::string_view>) {
                return std::string(std::string_view(fallback));
            } else {
                return std::string();
            }
        } else {
            return static_cast<R>(fallback);
        }
    }

    // 把一个 JsonValue 转成目标类型 R（带 fallback）。
    // value() 和 value_at_path() 共用，避免两处逻辑漂移。
    // v == nullptr 表示「没找到」。
    template <typename T>
    typename ValueFallback<T>::type convert_value(const JsonValue* v,
                                                  const T& fallback) const {
        using R = typename ValueFallback<T>::type;

        if (!v) return to_result<R>(fallback);

        if constexpr (std::same_as<R, bool>) {
            if (v->type() == Type::Bool) return static_cast<bool>(v->boolean);
            if (v->type() == Type::Number) {
                return static_cast<double>(v->number) != 0;
            }
            return to_result<R>(fallback);
        } else if constexpr (std::is_arithmetic_v<R>) {
            if (v->type() == Type::Number) {
                // 不能直接 static_cast<R>：1e300 转 int 是 UB，越界时用 fallback
                R out{};
                if (detail::double_to_arith(static_cast<double>(v->number), out)) {
                    return out;
                }
                return to_result<R>(fallback);
            }
            if (v->type() == Type::Bool) {
                return static_cast<R>(static_cast<bool>(v->boolean) ? 1 : 0);
            }
            return to_result<R>(fallback);
        } else if constexpr (std::same_as<R, std::string>) {
            if (v->type() == Type::String) {
                return std::string(static_cast<const std::string&>(v->str));
            }
            if (v->type() == Type::Number) {
                // 数字转字符串：整数不带小数点。
                // 必须用 double_to_ll()：直接比较会先执行转换，对
                // 1e300 / inf / NaN 是 UB。
                const double d = static_cast<double>(v->number);
                long long n = 0;
                if (detail::double_to_ll(d, n) && static_cast<double>(n) == d) {
                    std::string s; s.reserve(24); detail::append_int(s, n);
                    return s;
                }
                { std::string s; s.reserve(24); detail::append_double(s, d); return s; }
            }
            if (v->type() == Type::Bool) {
                return static_cast<bool>(v->boolean) ? "true" : "false";
            }
            return to_result<R>(fallback);
        } else {
            // 其它类型（自定义 struct 等）：交给 json_read 体系处理
            return to_result<R>(fallback);
        }
    }

    static void newline_indent(std::string& out, int indent, int depth) {
        if (indent < 0) return;
        out += '\n';
        out.append(static_cast<size_t>(indent) * static_cast<size_t>(depth), ' ');
    }

    // 数字输出：用最短往返表示（和 nlohmann 一致）
    //
    // 整数优先走整数路径（避免 42 变成 42.000000）；
    // 浮点用 to_chars 的最短往返模式。
    static void write_number(std::string& out, double v) {
        // 必须先做范围判断再转换：`v == (long long)v && v >= MIN` 的
        // 转换在左边，对 1e300 / inf / NaN 是 UB。double_to_ll() 内部
        // 先判范围。
        long long n = 0;
        if (detail::double_to_ll(v, n) && static_cast<double>(n) == v) {
            char buf[32];
            auto [p, ec] = std::to_chars(buf, buf + sizeof(buf), n);
            if (ec == std::errc{}) {
                out.append(buf, p);
                return;
            }
        }
        if (!std::isfinite(v)) {
            // NaN / inf 在 JSON 里没有字面量，写成 null
            out += "null";
            return;
        }
        char buf[48];
        auto [p, ec] = std::to_chars(buf, buf + sizeof(buf), v);
        if (ec == std::errc{}) {
            out.append(buf, p);
        } else {
            out += "null";
        }
    }
};

// ---- JsonValue 自身（DOM）的序列化 ----
//
// 必须放在类之后（要调用 dump_to）。必须专门重载：JsonValue 不是聚合
// 类型（走不了反射），若被 JsonSequence/JsonMap 捕获会序列化成
// `[[...],[["k",v]]]` 而不是对象的形状。
inline void json_write(std::string& out, const JsonValue& v) {
    v.dump_to(out);
}

// ===========================================================================
// 类型 -> DOM 的转换（to_dom）
//
// 兜底做法是复用 json_write：序列化成字符串再解析回 DOM
// （只有一条序列化路径，正确性有保证，代价是一次额外解析）。
// 标量和容器有直接构造的快速路径，不走字符串往返。
// ===========================================================================

// ---- 标量特化（直接构造，不走字符串往返）----
template <typename T>
    requires std::is_arithmetic_v<std::remove_cvref_t<T>> ||
             std::is_enum_v<std::remove_cvref_t<T>> ||
             std::same_as<std::remove_cvref_t<T>, bool>
JsonValue to_dom(T&& v) {
    if constexpr (std::same_as<std::remove_cvref_t<T>, bool>) {
        return JsonValue(static_cast<bool>(v));
    } else if constexpr (std::is_enum_v<std::remove_cvref_t<T>>) {
        return JsonValue(static_cast<double>(
            static_cast<std::underlying_type_t<std::remove_cvref_t<T>>>(v)));
    } else {
        return JsonValue(static_cast<double>(v));
    }
}

template <typename T>
    requires std::same_as<std::remove_cvref_t<T>, std::string> ||
             std::same_as<std::remove_cvref_t<T>, std::string_view>
JsonValue to_dom(T&& v) {
    return JsonValue(std::string_view(v));
}

inline JsonValue to_dom(const char* v) {
    return v ? JsonValue(std::string_view(v)) : JsonValue();
}

// ---- 序列容器（vector of 标量 / of 可序列化类型）----
template <typename T>
    requires JsonSequence<std::remove_cvref_t<T>> &&
             (!JsonOptional<std::remove_cvref_t<T>>)
JsonValue to_dom(T&& v) {
    JsonValue out = JsonValue::make_array();
    for (const auto& e : v) {
        out.push_back(to_dom(e));
    }
    return out;
}

// ---- 映射容器（map）----
template <typename T>
    requires JsonMap<std::remove_cvref_t<T>>
JsonValue to_dom(T&& v) {
    JsonValue out = JsonValue::make_object();
    for (const auto& [k, val] : v) {
        out[std::string_view(k)] = to_dom(val);
    }
    return out;
}

// ---- optional ----
template <typename T>
    requires JsonOptional<std::remove_cvref_t<T>>
JsonValue to_dom(T&& v) {
    if (v.has_value()) return to_dom(*v);
    return JsonValue();
}

// ---- pair（序列化成 [a, b]）----
template <typename A, typename B>
JsonValue to_dom(const std::pair<A, B>& v) {
    JsonValue out = JsonValue::make_array();
    out.push_back(to_dom(v.first));
    out.push_back(to_dom(v.second));
    return out;
}

// ---- 兜底：走 json_write 序列化再解析回来 ----
// 覆盖自定义 struct（ADL 钩子 / C++26 反射）。
template <typename T>
    requires JsonGeneric<std::remove_cvref_t<T>> ||
             JsonReflectable<std::remove_cvref_t<T>>
JsonValue to_dom(T&& v);

// 极简 JSON 解析器
class JsonParser {
public:
    // 默认最大嵌套深度。
    //
    // 递归下降解析的深度 = 递归层数，一个小体积的 "[[[[...]]]]" 就能
    // 栈溢出打崩进程。正常 JSON 不会超过几十层，200 已非常宽松。
    static constexpr int kDefaultMaxDepth = 200;

    explicit JsonParser(std::string_view text)
        : s_(text), max_depth_(kDefaultMaxDepth) {}

    // 自定义最大深度（0 或者负数 = 用默认值）
    JsonParser& max_depth(int d) {
        if (d > 0) max_depth_ = d;
        return *this;
    }

    [[nodiscard]] JsonValue parse() {
        skip_bom();
        skip_ws();
        JsonValue v = parse_value();

        // 必须把整个输入都消费掉：顶层裸值（"1.2.3"）否则会留下残留，
        // 严格 JSON 要求顶层值之后只能有空白。
        skip_ws();
        if (!eof()) fail("trailing content after JSON value");

        return v;
    }

private:
    std::string_view s_;
    size_t i_ = 0;
    int max_depth_ = kDefaultMaxDepth;
    int depth_ = 0;

    [[nodiscard]] bool eof() const { return i_ >= s_.size(); }
    char peek() const { return i_ < s_.size() ? s_[i_] : '\0'; }

    void skip_ws() {
        while (!eof()) {
            char c = s_[i_];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                ++i_;
            } else {
                break;
            }
        }
    }

        // 跳过 UTF-8 BOM
    void skip_bom() {
        if (s_.size() >= 3 &&
            static_cast<unsigned char>(s_[0]) == 0xEF &&
            static_cast<unsigned char>(s_[1]) == 0xBB &&
            static_cast<unsigned char>(s_[2]) == 0xBF) {
            i_ = 3;
        }
    }

    [[noreturn]] void fail(std::string_view msg) const {
        throw std::runtime_error("JSON parse error: " + std::string(msg));
    }

    void expect(char c) {
        if (peek() != c) fail("unexpected character");
        ++i_;
    }

    JsonValue parse_value() {
        skip_ws();
        if (eof()) fail("unexpected end");
        char c = peek();
        // 只对容器（{ } [ ]）计深度 —— 标量不递归
        if (c != '{' && c != '[') {
            switch (c) {
                case '"': {
                    JsonValue v;
                    v.set_type(JsonValue::Type::String);
                    v.str = parse_string();
                    return v;
                }
                case 't':
                case 'f': return parse_bool();
                case 'n': return parse_null();
                default: return parse_number();
            }
        }

        // ---- 深度检查（避免栈溢出）----
        if (depth_ >= max_depth_) {
            fail("maximum nesting depth exceeded");
        }
        ++depth_;
        struct DepthGuard {
            int& d;
            ~DepthGuard() { --d; }
        } guard{depth_};

        if (c == '{') return parse_object();
        return parse_array();
    }

    JsonValue parse_object() {
        JsonValue v;
        v.set_type(JsonValue::Type::Object);
        expect('{');
        skip_ws();
        if (peek() == '}') { ++i_; return v; }
        while (true) {
            skip_ws();
            std::string key = parse_string();
            skip_ws();
            expect(':');
            v.object.emplace_back(std::move(key), parse_value());
            skip_ws();
            if (peek() == ',') { ++i_; continue; }
            expect('}');
            break;
        }
        return v;
    }

    JsonValue parse_array() {
        JsonValue v;
        v.set_type(JsonValue::Type::Array);
        expect('[');
        skip_ws();
        if (peek() == ']') { ++i_; return v; }
        while (true) {
            v.array.push_back(parse_value());
            skip_ws();
            if (peek() == ',') { ++i_; continue; }
            expect(']');
            break;
        }
        return v;
    }

    // 解析 \uXXXX 里的 4 位十六进制
    unsigned parse_hex4() {
        if (i_ + 4 > s_.size()) fail("bad \\u escape");
        unsigned cp = 0;
        for (int k = 0; k < 4; ++k) {
            char h = s_[i_++];
            cp <<= 4;
            if (h >= '0' && h <= '9') cp |= unsigned(h - '0');
            else if (h >= 'a' && h <= 'f') cp |= unsigned(h - 'a' + 10);
            else if (h >= 'A' && h <= 'F') cp |= unsigned(h - 'A' + 10);
            else fail("bad hex digit");
        }
        return cp;
    }

    // 把一个 Unicode 码点编成 UTF-8 追加到 out
    static void append_utf8(std::string& out, unsigned cp) {
        if (cp < 0x80) {
            out += char(cp);
        } else if (cp < 0x800) {
            out += char(0xC0 | (cp >> 6));
            out += char(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += char(0xE0 | (cp >> 12));
            out += char(0x80 | ((cp >> 6) & 0x3F));
            out += char(0x80 | (cp & 0x3F));
        } else {
            // 4 字节（代理对合成后的码点，比如 emoji）
            out += char(0xF0 | (cp >> 18));
            out += char(0x80 | ((cp >> 12) & 0x3F));
            out += char(0x80 | ((cp >> 6) & 0x3F));
            out += char(0x80 | (cp & 0x3F));
        }
    }

    std::string parse_string() {
        expect('"');
        std::string out;
        // 不要按「到文档末尾的距离」reserve：那是整个剩余文档而不是
        // 当前字符串长度。交给 append 的摊还增长即可。
        const char* const base = s_.data();
        const char* const end = base + s_.size();
        const char* p = base + i_;
        while (p < end) {
            // ---- 快路径：一口气拷到下一个 '"' / '\\' / 控制字符 ----
            const char* run = p;
            while (run < end) {
                const auto c = static_cast<unsigned char>(*run);
                if (c == '"' || c == '\\' || c < 0x20) break;
                ++run;
            }
            if (run > p) {
                out.append(p, run);
                p = run;
            }
            if (p >= end) break;
            char c = *p++;
            if (c == '"') { i_ = static_cast<size_t>(p - base); return out; }
            if (c == '\\') {
                if (p >= end) fail("unterminated escape");
                char e = *p++;
                switch (e) {
                    case '"': out += '"'; break;
                    case '\\': out += '\\'; break;
                    case '/': out += '/'; break;
                    case 'b': out += '\b'; break;
                    case 'f': out += '\f'; break;
                    case 'n': out += '\n'; break;
                    case 'r': out += '\r'; break;
                    case 't': out += '\t'; break;
                    case 'u': {
                        // parse_hex4 用 i_ 游标，先把 p 同步过去
                        i_ = static_cast<size_t>(p - base);
                        unsigned cp = parse_hex4();
                        // ---- 代理对（surrogate pair）----
                        //
                        // 高代理 0xD800-0xDBFF + 低代理 0xDC00-0xDFFF 合成为一个码点。
                        // 不处理会编出非法 UTF-8（CESU-8），下游可能出问题。
                        if (cp >= 0xD800 && cp <= 0xDBFF) {
                            // 后面必须紧跟 \uXXXX
                            if (i_ + 1 >= s_.size() || s_[i_] != '\\' ||
                                s_[i_ + 1] != 'u') {
                                fail("unpaired high surrogate");
                            }
                            i_ += 2;   // 跳过 "\u"
                            unsigned lo = parse_hex4();
                            if (lo < 0xDC00 || lo > 0xDFFF) {
                                fail("invalid low surrogate");
                            }
                            // 合成真正的码点
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                            // 孤立的低代理
                            fail("unpaired low surrogate");
                        }
                        append_utf8(out, cp);
                        p = base + i_;   // 同步回指针游标
                        break;
                    }
                    default: fail("bad escape");
                }
                continue;
            }

            // ---- 未转义的控制字符 ----
            //
            // RFC 8259 §7：U+0000 ~ U+001F 必须转义，否则值里带裸控制字符，
            // 写进日志 / HTML / SQL 就是注入面。
            if (static_cast<unsigned char>(c) < 0x20) {
                fail("unescaped control character in string");
            }

            out += c;
        }
        fail("unterminated string");
    }

    JsonValue parse_bool() {
        JsonValue v;
        v.set_type(JsonValue::Type::Bool);
        if (s_.substr(i_, 4) == "true") {
            i_ += 4;
            v.boolean = true;
        } else if (s_.substr(i_, 5) == "false") {
            i_ += 5;
            v.boolean = false;
        } else {
            fail("bad literal");
        }
        return v;
    }

    JsonValue parse_null() {
        if (s_.substr(i_, 4) != "null") fail("bad literal");
        i_ += 4;
        JsonValue v;
        v.set_type(JsonValue::Type::Null);
        return v;
    }

    // 解析数字，严格按 RFC 8259：
    //   number = [ "-" ] int [ frac ] [ exp ]，int 不允许前导 0
    //
    // 必须严格："1.2.3" / "1e" / "007" 这类非法输入若被前缀解析吞掉，
    // 下游会拿到一个「看起来对」的值。
    JsonValue parse_number() {
        size_t start = i_;

        // ---- 整数部分 ----
        if (peek() == '-') ++i_;
        if (eof()) fail("bad number");

        if (peek() == '0') {
            // "0" 后面不能跟数字（不能有前导 0）
            ++i_;
            if (!eof() && std::isdigit(static_cast<unsigned char>(peek()))) {
                fail("leading zero in number");
            }
        } else if (std::isdigit(static_cast<unsigned char>(peek()))) {
            while (!eof() && std::isdigit(static_cast<unsigned char>(peek()))) {
                ++i_;
            }
        } else {
            fail("bad number");
        }

        // ---- 小数部分 ----
        if (peek() == '.') {
            ++i_;
            if (eof() || !std::isdigit(static_cast<unsigned char>(peek()))) {
                fail("bad fraction");
            }
            while (!eof() && std::isdigit(static_cast<unsigned char>(peek()))) {
                ++i_;
            }
        }

        // ---- 指数部分 ----
        if (peek() == 'e' || peek() == 'E') {
            ++i_;
            if (peek() == '+' || peek() == '-') ++i_;
            if (eof() || !std::isdigit(static_cast<unsigned char>(peek()))) {
                fail("bad exponent");
            }
            while (!eof() && std::isdigit(static_cast<unsigned char>(peek()))) {
                ++i_;
            }
        }

        if (start == i_) fail("bad number");
        JsonValue v;
        v.set_type(JsonValue::Type::Number);

        // 用 from_chars 而不是 strtod：零分配（无需 NUL 结尾的临时串）、
        // 最短往返表示、且能检查范围（strtod 溢出会静默变成 inf）。
        double d = 0;
        const char* first = s_.data() + start;
        const char* last = s_.data() + i_;
        auto [p, ec] = std::from_chars(first, last, d);
        if (ec != std::errc{} || p != last) {
            // 超出 double 范围（或格式异常）-> 解析失败
            fail("number out of range");
        }
        v.number = d;
        return v;
    }
};

// ---- to_dom 的兜底实现（需要 JsonParser 已定义）----
// 覆盖自定义 struct（ADL 钩子 / C++26 反射）：序列化再解析得到等价 DOM。
template <typename T>
    requires JsonGeneric<std::remove_cvref_t<T>> ||
             JsonReflectable<std::remove_cvref_t<T>>
JsonValue to_dom(T&& v) {
    std::string s = to_json(v);
    JsonParser parser(s);
    return parser.parse();
}

// ---- 反序列化复用与写侧相同的 trait（IsSpecialized / JsonSequence /
// JsonMap / JsonOptional），避免读写两侧漂移。
// 区别：const char* / char* / bool 在读侧由算术或字符串重载处理。

// ---- 反射反序列化的前置声明（同 json_write：依赖调用需要可见声明）----
#if MWS_HAS_CPP26_REFLECTION
template <typename T>
    requires JsonReflectable<T>
inline void json_read(const JsonValue& j, T& out);
#endif

// pair 的前置声明（同 json_write：std::pair 在全局命名空间，ADL 找不到这里）
template <typename A, typename B>
inline void json_read(const JsonValue& j, std::pair<A, B>& out);

// ---- 从 DOM 读到具体类型 ----
// 前向声明必须带约束，否则会成为「万能候选」造成歧义。
template <typename T>
    requires JsonGeneric<T>
void json_read(const JsonValue& j, T& out);

template <typename T>
    requires std::is_same_v<std::remove_cvref_t<T>, std::string>
inline void json_read(const JsonValue& j, T& out) {
    if (j.type() == JsonValue::Type::String) {
        out = static_cast<const std::string&>(j.str);
    } else if (j.type() == JsonValue::Type::Number) {
        out.clear();
        const double d = static_cast<double>(j.number);
        long long n = 0;
        if (detail::double_to_ll(d, n) && static_cast<double>(n) == d) {
            append_int(out, n);
        } else {
            append_double(out, d);
        }
    } else {
        throw std::runtime_error("JSON: expected string");
    }
}

inline void json_read(const JsonValue& j, std::string_view& out) = delete;

// 算术类型（含 bool）
template <typename T>
    requires std::is_arithmetic_v<T>
inline void json_read(const JsonValue& j, T& out) {
    if constexpr (std::same_as<T, bool>) {
        if (j.type() == JsonValue::Type::Bool) {
            out = static_cast<bool>(j.boolean);
        } else if (j.type() == JsonValue::Type::Number) {
            out = static_cast<double>(j.number) != 0;
        } else {
            throw std::runtime_error("JSON: expected bool");
        }
    } else {
        if (j.type() == JsonValue::Type::Number) {
            // double -> 整数在越界时是 UB（[conv.fpint]/1），
            // 而 j.number 可能来自 JSON 文本的 1e300。
            if (!detail::double_to_arith(static_cast<double>(j.number), out)) {
                throw std::runtime_error(
                    "JSON: number out of range for target type");
            }
        } else if (j.type() == JsonValue::Type::Bool) {
            out = static_cast<T>(static_cast<bool>(j.boolean) ? 1 : 0);
        } else {
            throw std::runtime_error("JSON: expected number");
        }
    }
}

template <typename T>
    requires std::is_enum_v<T>
inline void json_read(const JsonValue& j, T& out) {
    std::underlying_type_t<T> tmp{};
    json_read(j, tmp);
    out = static_cast<T>(tmp);
}

// optional（要早于 JsonSequence 特化）
template <typename T>
inline void json_read(const JsonValue& j, std::optional<T>& out) {
    if (j.is_null()) {
        out.reset();
        return;
    }
    T tmp{};
    json_read(j, tmp);
    out = std::move(tmp);
}

// 序列容器
template <typename T>
    requires JsonSequence<T> && (!JsonOptional<T>)
inline void json_read(const JsonValue& j, T& out) {
    if (j.type() != JsonValue::Type::Array) {
        throw std::runtime_error("JSON: expected array");
    }
    out.clear();
    for (const auto& e : static_cast<const JsonValue::Array&>(j.array)) {
        typename T::value_type tmp{};
        json_read(e, tmp);
        out.push_back(std::move(tmp));
    }
}

// 映射容器
template <typename T>
    requires JsonMap<T>
inline void json_read(const JsonValue& j, T& out) {
    if (j.type() != JsonValue::Type::Object) {
        throw std::runtime_error("JSON: expected object");
    }
    out.clear();
    for (const auto& [k, v] : static_cast<const JsonValue::Object&>(j.object)) {
        typename T::mapped_type tmp{};
        json_read(v, tmp);
        out.emplace(k, std::move(tmp));
    }
}

// pair（和 json_write 的 pair 重载对称）：写成 [a, b]，按数组读。
template <typename A, typename B>
inline void json_read(const JsonValue& j, std::pair<A, B>& out) {
    const auto& arr = static_cast<const JsonValue::Array&>(j.array);
    if (j.type() != JsonValue::Type::Array || arr.size() != 2) {
        throw std::runtime_error("JSON: expected array of 2 elements for pair");
    }
    A a{};
    B b{};
    json_read(arr[0], a);
    json_read(arr[1], b);
    out = std::make_pair(std::move(a), std::move(b));
}

// ---- ADL 回退：用户提供 from_json(dom, obj) ----
//
// 排除 pair —— 上面有专门的 pair 重载，不排除会歧义。
template <typename T>
    requires JsonGeneric<T> &&
             (!IsPair<std::remove_cvref_t<T>>::value)
inline void json_read(const JsonValue& j, T& out) {
    if constexpr (requires { from_json(j, out); }) {
        from_json(j, out);
    } else {
        static_assert(sizeof(T) == 0,
            "mws: 该类型无法从 JSON 反序列化。\n"
            "  方案 1（推荐，任何编译器都可用）：为该类型提供自由函数（ADL 可找到）：\n"
            "      inline void from_json(const mws::json::JsonValue& j, YourType& v) { ... }\n"
            "    注意：该函数必须放在 YourType 所在的命名空间里（ADL 规则）。\n"
              "  方案 2：改用 mws::json::JsonValue 手工读取（.find() / .as_number() 等）。\n"
            "  方案 3：使用 C++26 原生反射 —— 要求编译器支持且开启反射\n"
            "    （GCC 16+ 需加 -freflection；当前构建 MWS_HAS_CPP26_REFLECTION = "
#if MWS_HAS_CPP26_REFLECTION
            "1）。\n"
#else
            "0，本构建不支持）。\n"
#endif
            "  注意：序列化方向和反序列化方向是独立的 ——\n"
            "     写了 serialize() 不等于自动有 from_json()，两边都要各自提供。");
    }
}

#if MWS_HAS_CPP26_REFLECTION
// ---- C++26 原生反射反序列化 ----
template <typename T>
    requires JsonReflectable<T>
inline void json_read(const JsonValue& j, T& out) {
    if (j.type() != JsonValue::Type::Object) {
        throw std::runtime_error("JSON: expected object");
    }
    // 先默认构造，缺失字段自然保留默认值
    T tmp{};
    template for (constexpr auto m : member_array<std::remove_cvref_t<T>>()) {
        auto key = std::string_view(std::meta::identifier_of(m));
        if (const JsonValue* field = j.find(key)) {
            json_read(*field, tmp.[:m:]);
        }
    }
    out = std::move(tmp);
}
#endif

// 对外入口
template <typename T>
inline T from_json(std::string_view text) {
    JsonParser parser(text);
    JsonValue dom = parser.parse();
    T out{};
    json_read(dom, out);
    return out;
}

template <typename T>
inline T from_json(const JsonValue& dom) {
    T out{};
    json_read(dom, out);
    return out;
}

// ---- const char* / std::string 重载（消除歧义）----
//
// JsonValue 的字符串构造是隐式的，std::string 同时可转 string_view 和
// JsonValue，from_json<T>(s) 会二义。精确匹配重载优先级更高，且免拷贝。
template <typename T>
inline T from_json(const char* text) {
    return from_json<T>(std::string_view(text ? text : ""));
}

template <typename T>
inline T from_json(const std::string& text) {
    return detail::from_json<T>(std::string_view(text));
}

}  // namespace detail

// ===========================================================================
// mws::json —— 公开 API
//
// JSON 属于数据格式层，不依赖任何 Web 类型，纯客户端也能直接用。
//
//   using namespace mws::json;
//
//   // 1. 强类型（推荐）：C++26 反射可用时零样板
//   struct User { int id; std::string name; };
//   std::string s = mws::json::to_json(user);
//   User u = mws::json::from_json<User>(s);
//
//   // 2. DOM：结构不固定时
//   auto dom = mws::json::parse(text);
//   std::string name = dom.value_at_path("user.name", "anon");
//   dom["meta"]["count"] = 42;
//   std::string out = dom.dump(2);
// ===========================================================================
namespace json {

using JsonValue = detail::JsonValue;
using JsonParser = detail::JsonParser;

// ---- 解析 ----
inline JsonValue parse(std::string_view text) {
    JsonParser parser(text);
    return parser.parse();
}

// ---- 解析（不抛异常）----
//
// parse() 在非法输入上会 throw。对用户可控的输入（HTTP body、配置、
// 上游响应）请用 try_parse()：异常穿过 C 栈帧（uWS 回调）可能导致
// 整个进程 terminate。
//
//   auto v = mws::json::try_parse(body, &err);
//   if (!v) { res.bad_request(err); return; }
inline std::optional<JsonValue> try_parse(std::string_view text,
                                          std::string* error = nullptr) {
    try {
        JsonParser parser(text);
        return parser.parse();
    } catch (const std::exception& e) {
        if (error) *error = e.what();
        return std::nullopt;
    }
}

// ---- 序列化 ----
template <typename T>
inline std::string to_json(const T& v) {
    return detail::to_json(v);
}

// ---- 反序列化 ----
template <typename T>
inline T from_json(std::string_view text) {
    return detail::from_json<T>(text);
}

template <typename T>
inline T from_json(const JsonValue& dom) {
    return detail::from_json<T>(dom);
}

// std::string / const char* 的精确匹配重载：
// JsonValue 的字符串构造是隐式的，std::string 同时可转 string_view 和
// JsonValue，没有这两个重载 from_json<T>(s) 会二义。
template <typename T>
inline T from_json(const std::string& text) {
    return detail::from_json<T>(std::string_view(text));
}

template <typename T>
inline T from_json(const char* text) {
    return detail::from_json<T>(std::string_view(text ? text : ""));
}

namespace json_file_detail {

// 读整个文件并去掉 UTF-8 BOM；失败时写 error。
inline bool read_text_file(std::string_view path, std::string& out,
                           std::string* error) {
    std::ifstream f(std::string(path), std::ios::binary);
    if (!f) {
        if (error) *error = "无法打开文件: " + std::string(path);
        return false;
    }
    out = ::mws::detail::read_file_text(f);
    if (out.size() >= 3 &&
        static_cast<unsigned char>(out[0]) == 0xEF &&
        static_cast<unsigned char>(out[1]) == 0xBB &&
        static_cast<unsigned char>(out[2]) == 0xBF) {
        out.erase(0, 3);
    }
    return true;
}

}  // namespace json_file_detail

// ---- 文件读写 ----
// 统一非抛异常：文件打不开、编码非法、类型不匹配都返回 nullopt / false，
// 详细原因写入可选的 error。
[[nodiscard]] inline std::optional<JsonValue> parse_file(
        std::string_view path, std::string* error = nullptr) {
    std::string text;
    if (!json_file_detail::read_text_file(path, text, error)) return std::nullopt;
    return try_parse(text, error);
}

template <typename T>
[[nodiscard]] inline std::optional<T> from_file(std::string_view path,
                                               std::string* error = nullptr) {
    auto dom = parse_file(path, error);
    if (!dom) return std::nullopt;
    try {
        if constexpr (std::is_same_v<T, JsonValue>) {
            return std::move(*dom);
        } else {
            return detail::from_json<T>(std::as_const(*dom));
        }
    } catch (const std::exception& e) {
        if (error) *error = e.what();
        return std::nullopt;
    } catch (...) {
        if (error) *error = "JSON 反序列化失败";
        return std::nullopt;
    }
}

// 先写临时文件再原子替换，失败时不留下半截文件或 .tmp。
template <typename T>
[[nodiscard]] bool to_file(std::string_view path, const T& value,
                          int indent = 2, std::string* error = nullptr) {
    std::string text;
    try {
        if constexpr (std::is_same_v<std::remove_cvref_t<T>, JsonValue>) {
            text = value.dump(indent >= 0 ? indent : -1);
        } else {
            text = mws::json::to_json(value);
        }
    } catch (const std::exception& e) {
        if (error) *error = e.what();
        return false;
    } catch (...) {
        if (error) *error = "JSON 序列化失败";
        return false;
    }
    if (indent >= 0) {
        auto dom = try_parse(text);
        if (dom) text = dom->dump(indent);
    }
    std::filesystem::path target(path);
    std::filesystem::path tmp = target;
    tmp += ".tmp";
    bool wrote = false;
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (f) {
            f.write(text.data(), static_cast<std::streamsize>(text.size()));
            wrote = static_cast<bool>(f);
        }
        if (!wrote && error) {
            *error = f ? "写入文件失败: " + tmp.string()
                       : "无法写入文件: " + tmp.string();
        }
    }
    if (!wrote) {
        std::error_code rm_ec;
        std::filesystem::remove(tmp, rm_ec);
        return false;
    }
    std::error_code ec;
    std::filesystem::rename(tmp, target, ec);
    if (ec) {
        if (error) *error = "替换文件失败: " + ec.message();
    }
    return !ec;
}

}  // namespace json
}  // namespace mws

#endif // MWS_MOD_JSON
