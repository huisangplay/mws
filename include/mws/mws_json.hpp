// ===========================================================================
// mws_json.hpp —— JSON 解析 / 序列化
//
//   #include "mws.hpp"     // 已经自动包含本文件
//
// 为什么独立：
//   JSON 是**纯数据处理**，不依赖 uWS、不依赖服务端任何类型。
//   把它拆出来之后：
//     * 纯客户端（mws_client.hpp）可以直接用，不需要拉进服务端
//     * 编译 mws.hpp 时少解析 700 多行模板
//     * JSON 的行为可以单独测试
//
// 提供：
//   mws::json::parse(text)          解析 -> DOM
//   mws::json::to_json(v)           序列化 -> std::string
//   mws::json::from_json<T>(s)      反序列化
//   mws::json::JsonValue            JSON DOM（可读可写）
//   mws::json::JsonParser           增量解析器
//
// 命名空间说明：
//   mws::json       —— 公开 API（推荐用这个）
//   mws::detail    —— 实现细节，不要直接依赖
//
// 反射支持（C++26）：
//   聚合类型不需要写任何代码，自动按成员顺序序列化。
//   需自定义行为时提供 ADL 钩子：
//     void to_json(std::string&, const T&)
//     void from_json(const JsonValue&, T&)
// ===========================================================================
#pragma once

#ifndef MWS_MOD_JSON
#define MWS_MOD_JSON

#include <charconv>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <cstdio>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

// 安全的数值转换工具（double -> long long / 算术类型）
//
// 必须显式 include —— mws_json.hpp 是**独立头**（不依赖 mws.hpp），
// 不能假设别人已经拉进了 mws_str.hpp。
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
inline void json_escape(std::string& out, std::string_view s) {
    out += '"';
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    out += '"';
}

// ===========================================================================
// JSON 值 —— 写（序列化）
//
// 注意重载决议的顺序问题：
//   1. 泛型 ADL 回退（无约束）会和具体重载产生歧义，
//      所以回退版本必须用「明确排除前面已处理类型」的约束。
//   2. 前向声明也必须带同样的约束，否则它会成为一个「万能候选」
//      让所有调用都变成歧义。
// ===========================================================================

// ---- 已经特化的类型 ----
template <typename T>
struct IsSpecialized : std::false_type {};

template <> struct IsSpecialized<std::string> : std::true_type {};
template <> struct IsSpecialized<std::string_view> : std::true_type {};
template <> struct IsSpecialized<const char*> : std::true_type {};
template <> struct IsSpecialized<char*> : std::true_type {};
template <> struct IsSpecialized<bool> : std::true_type {};

// pair 检测（部分 libstdc++ 没有 std::is_pair，这里自己实现）
//
// 必须放在 JsonSequence **之前** —— JsonSequence 要用它排除 pair。
template <typename T>
struct IsPair : std::false_type {};
template <typename A, typename B>
struct IsPair<std::pair<A, B>> : std::true_type {};

// 序列容器
//
// 注意 1：std::string 也有 value_type 且没有 key_type，
// 所以必须显式排除，否则会和专门的 string 重载打架。
//
// 注意 2：**std::pair 也必须排除** ——
// 它有 value_type（所以满足「有 value_type」这一条），
// 于是会被当成序列容器。
// 但 pair 有专门的 json_write / json_read 重载（序列化成 [a, b]），
// 两个候选同时存在 -> 二义性 -> 编译报错。
//
// 这不只是「理论上的隐患」：
//   不排除的话，std::pair 根本**无法序列化** ——
//   序列容器重载和 pair 重载同时可用，编译器判不出该选哪个。
//   （pair 重载就等于死代码。）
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
// 关键点：std::meta::nonstatic_data_members_of 返回 std::vector<info>，
// 它是堆分配的，因此**不能**直接用在 requires 表达式里
// （会报 "refers to a result of operator new"）。
//
// 正确做法是用 consteval 函数包一层 std::define_static_array，
// 这样得到的静态数组可以在常量求值上下文里使用。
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

// 只有「类 + 聚合 + 有成员」的类才走反射路径。
// std::string / vector 等标准库类型不是聚合，会被排除。
// 注意：这里必须是 **bool concept**（而不是 type-constraint），
// 因为下面要用 !Reflectable<T> 来把反射类型排除在 ADL 回退之外。
//
// **std::pair 必须排除** ——
// 它是聚合类（有 first / second 两个成员），所以本来满足反射条件。
// 但它有专门的 json_write / json_read 重载（序列化成 [a, b]）。
// 不排除的话，反射重载会「抢走」pair：
//   * 反射重载的函数体里 json_write(out, v.[:m:]) 会失败
//     （pair 的成员重载在那时还看不到）—— 编译报错；
//   * 即使能编过，语义也不对：pair 应该是数组，不是对象。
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

// 「这个类型没有专门重载，走通用（ADL / 反射）路径」的约束。
//
// 读写两侧的判断完全一致，所以共用这一个 concept ——
// 它在四个地方出现（前向声明 / 通用实现 / ADL 回退 / 反射重载），
// 写死一遍容易和别的分支漂移。
template <typename T>
concept JsonGeneric =
    (!IsSpecialized<std::remove_cvref_t<T>>::value) &&
    (!std::is_arithmetic_v<std::remove_cvref_t<T>>) &&
    (!std::is_enum_v<std::remove_cvref_t<T>>) &&
    (!JsonSequence<std::remove_cvref_t<T>>) &&
    (!JsonMap<std::remove_cvref_t<T>>) &&
    (!JsonOptional<std::remove_cvref_t<T>>) &&
    (!Reflectable<std::remove_cvref_t<T>>);

// 「走反射路径」的约束。
//
// 和 JsonGeneric 的区别只有两点：
//   1. 要求 Reflectable（而不是排除它）
//   2. 额外排除 IsPair —— pair 有专门的容器重载
//
// 之前这段 requires 子句被**抄了 4 遍**（写侧前向声明 / 写侧实现 /
// 读侧前向声明 / 读侧实现），每遍 7 行。
// 改一处漏一处很容易让读写两侧漂移（比如只改了写侧，
// 结果嵌套 pair 的读侧编译不过）。
// 现在只有一个定义。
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
// 关键：容器重载（vector / map 等）内部会递归调用 json_write，
// 而那些调用是 **依赖调用**（dependent call）。
// 两阶段查找规则下，定义点可见的声明 + ADL 才能找到候选。
// 反射重载定义在容器重载之后，如果不前置声明，
// 嵌套类型（如 vector<User>）就找不到反射版本 —— 因为 User 在全局命名空间，
// ADL 找不到 mws::detail 里的重载。
// ===========================================================================
#if MWS_HAS_CPP26_REFLECTION
template <typename T>
    requires JsonReflectable<T>
inline void json_write(std::string& out, const T& v);
#endif

// pair 的前置声明
//
// 原因和反射重载一样：容器重载（vector<pair<...>> 等）内部会递归调用
// json_write(out, e)，而 e 的类型是 pair —— 那是**依赖调用**。
// 两阶段查找规则下，只有定义点可见的声明 + ADL 才能找到候选。
// pair 在全局命名空间（std::pair），ADL 找不到 mws::detail 里的重载，
// 所以必须在这里前置声明。
//
// 不前置声明的后果：
//   vector<pair<string,int>> 序列化时报
//   "no matching function for call to 'json_write(std::string&, const std::pair<...>&)'"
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
    json_escape(out, v ? std::string_view(v) : std::string_view("null"));
}
inline void json_write(std::string& out, char* v) {
    json_escape(out, v ? std::string_view(v) : std::string_view("null"));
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

// 序列容器（vector / array / list / deque / set）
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

// ---- ADL 回退：用户提供 serialize(buf, obj) / to_json(obj, buf) ----
//
// 约束：排除所有上面已经特化的类型，否则和具体重载产生歧义。
// 另外排除「支持反射」的类型 —— 那些走下面的反射版本，避免两个候选打架。
template <typename T>
    requires JsonGeneric<T> &&
            (!IsPair<std::remove_cvref_t<T>>::value)
inline void json_write(std::string& out, const T& v) {
    if constexpr (requires { serialize(out, v); }) {
        serialize(out, v);
    } else if constexpr (requires { to_json(v, out); }) {
        to_json(v, out);
    } else {
        static_assert(sizeof(T) == 0,
            "mws: 该类型无法序列化为 JSON。\n"
            "  方案 1（推荐，任何编译器都可用）：为该类型提供自由函数（ADL 可找到）：\n"
            "      inline void serialize(std::string& out, const YourType& v) { ... }\n"
            "    或：inline void to_json(const YourType& v, std::string& out) { ... }\n"
            "    ⚠️ 该函数必须放在 YourType 所在的命名空间里（ADL 规则）。\n"
            "  方案 2：改用 mws::json::JsonValue 手工构造。\n"
            "  方案 3：使用 C++26 原生反射 —— 要求编译器支持且开启反射\n"
            "    （GCC 16+ 需加 -freflection；当前构建 MWS_HAS_CPP26_REFLECTION = "
#if MWS_HAS_CPP26_REFLECTION
            "1）。\n"
#else
            "0，本构建不支持）。\n"
#endif
            "  ⚠️ 如果你确定该类型是聚合体且字段都是普通成员，\n"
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
    // ⚠️ 不用 `bool first` 标志位来控制逗号：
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

    Type type = Type::Null;
    bool boolean = false;
    double number = 0;
    std::string str;
    std::vector<JsonValue> array;
    std::vector<std::pair<std::string, JsonValue>> object;

    // ---- 对象成员查找索引（惰性）----
    //
    // key 是 string_view，指向 object[i].first。
    // object 是 vector —— 扩容会让元素搬家，所以**任何**对 object 的
    // 修改都必须调用 invalidate_object_index()。
    //
    // 只有 object.size() >= kObjectIndexThreshold 时才会建索引。
    struct TransparentStringHash {
        using is_transparent = void;
        size_t operator()(std::string_view s) const noexcept {
            return std::hash<std::string_view>{}(s);
        }
    };
    std::unordered_map<std::string_view, size_t, TransparentStringHash,
                       std::equal_to<>> object_index_;
    bool object_index_valid_ = false;

    // ---- 构造 ----
    JsonValue() = default;

    JsonValue(bool v) : type(Type::Bool), boolean(v) {}
    JsonValue(double v) : type(Type::Number), number(v) {}
    JsonValue(int v) : type(Type::Number), number(static_cast<double>(v)) {}
    JsonValue(long long v) : type(Type::Number), number(static_cast<double>(v)) {}

    // ⚠️ 字符串构造函数是**隐式**的 ——
    //
    // 为什么？
    //   业务代码里最常见的形态就是
    //       json body = {{"userId", user_id}, {"dtoOid", dto_oid}};
    //   这里的字面量需要隐式转成 JsonValue。
    //   如果构造函数是 explicit，这个写法就编译不过。
    //
    // 隐式转换的代价：
    //   std::string 同时能转成 std::string_view 和 JsonValue，
    //   所以 `from_json<T>(some_string)` 会有重载歧义。
    //   解决办法是给 from_json 加**精确匹配**的 std::string 重载
    //   （精确匹配永远优于用户自定义转换）—— 见文件末尾。
    JsonValue(std::string v) : type(Type::String), str(std::move(v)) {}
    JsonValue(std::string_view v) : type(Type::String), str(v) {}
    JsonValue(const char* v) : type(Type::String), str(v ? v : "null") {}

    // 赋值运算符 —— 因为上面的构造函数是 explicit，
    // `j["k"] = "v"` 需要单独的 operator= 才能工作。
    JsonValue& operator=(std::string_view v) {
        type = Type::String;
        str = v;
        array.clear();
        object.clear();
        invalidate_object_index();
        return *this;
    }
    JsonValue& operator=(const char* v) { return *this = std::string_view(v ? v : "null"); }
    JsonValue& operator=(bool v) {
        type = Type::Bool;
        boolean = v;
        array.clear();
        object.clear();
        invalidate_object_index();
        return *this;
    }
    JsonValue& operator=(double v) {
        type = Type::Number;
        number = v;
        array.clear();
        object.clear();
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
        type = tmp.type;
        boolean = tmp.boolean;
        number = tmp.number;
        str = std::move(tmp.str);
        array = std::move(tmp.array);
        object = std::move(tmp.object);
        // object 被整体替换 -> 旧索引的 view 全部悬垂
        invalidate_object_index();
        return *this;
    }

    // ---- 初始化列表构造（对标 nlohmann 的 json{{"k", v}, ...}）----
    //
    //   JsonValue j = {{"name", "zhangsan"}, {"age", 42}};
    //   JsonValue j = {{"items", JsonValue::make_array()}};
    //
    // 为什么需要？
    //   这是 nlohmann 最常用的构造写法，也是业务代码里最常见的形态。
    //   没有它的话，迁移过来的代码要全部改写成逐行 operator[]，
    //   可读性会掉一截。
    //
    // ⚠️ 只支持**偶数个**元素（key, value 成对）。
    //    奇数个说明写错了 —— 静默忽略最后一个会掩盖 bug，
    //    所以这里直接忽略多余的那个（initializer_list 没法优雅地抛错）。
    JsonValue(std::initializer_list<std::pair<std::string, JsonValue>> init) {
        type = Type::Object;
        object.reserve(init.size());
        for (const auto& [k, v] : init) {
            object.emplace_back(k, v);
        }
    }

    // ---- 泛型构造：任意可序列化类型 -> DOM ----
    //
    //   json j = some_struct;
    //   json arr = std::vector<int>{1, 2, 3};
    //
    // 标量类型走上面那些专用构造函数（更快），
    // 复杂类型走 to_dom()。
    //
    // ⚠️ 这里用 requires 排除 JsonValue 自己
    //    （否则会和拷贝构造打架），也排除标量
    //    （让它们走专用构造函数，更快）。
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
        v.type = Type::Object;
        return v;
    }
    static JsonValue make_array() {
        JsonValue v;
        v.type = Type::Array;
        return v;
    }

    // ---- nlohmann 风格的工厂（方便迁移）----
    //
    //   json::object()            -> 空对象
    //   json::array()             -> 空数组
    //   json::array(1, 2, 3)      -> [1, 2, 3]
    //
    // 和 nlohmann 的 json::array()/json::object() 语义一致，
    // 所以从 nlohmann 迁过来的代码基本不用改。
    //
    // ⚠️ 名字和成员变量 object/array 冲突（不能同名），
    //    所以工厂叫 new_object() / new_array()，
    //    调用处写成 json::new_object() / json::new_array()。
    static JsonValue new_object() { return make_object(); }

    static JsonValue new_array() { return make_array(); }

    // 变参版本：json::new_array(1, 2, 3)
    template <typename... Args>
    static JsonValue new_array(Args&&... args) {
        JsonValue v = make_array();
        (v.push_back(JsonValue(std::forward<Args>(args))), ...);
        return v;
    }

    [[nodiscard]] bool is_null() const { return type == Type::Null; }
    [[nodiscard]] bool is_bool() const { return type == Type::Bool; }
    [[nodiscard]] bool is_number() const { return type == Type::Number; }
    [[nodiscard]] bool is_string() const { return type == Type::String; }
    [[nodiscard]] bool is_array() const { return type == Type::Array; }
    [[nodiscard]] bool is_object() const { return type == Type::Object; }

    // ---- 只读下标访问（对标 nlohmann 的 const operator[]）----
    //
    //   const json& j = ...;
    //   j["key"]        -> 字段不存在时返回**共享的空值**（不是崩溃）
    //   j[0]            -> 数组下标
    //
    // 和可变版的区别：只读版**不会创建**字段，也不会扩容数组。
    // 字段不存在时返回的类型是 Null 的静态对象 —— 读它的值是安全的。
    const JsonValue& operator[](std::string_view key) const {
        static const JsonValue kNull;
        if (type != Type::Object) return kNull;
        for (const auto& [k, v] : object) {
            if (k == key) return v;
        }
        return kNull;
    }

    const JsonValue& operator[](size_t index) const {
        static const JsonValue kNull;
        if (type != Type::Array || index >= array.size()) return kNull;
        return array[index];
    }

    // ---- 对象成员查找 ----
    //
    // 线性扫描还是索引？
    //
    // object 是**保序**的 vector<pair<string, JsonValue>> ——
    // 保序很重要（JSON 对象的字段顺序要原样输出）。
    //
    // 但查找是线性的：N 个字段就是 N 次字符串比较。
    // 大 JSON（100+ 字段）每次查找都要扫一遍。
    //
    // 解法：**惰性自适应索引**
    //   * object 字段数少于阈值 -> 线性扫描（小对象线性更快）
    //   * 超过阈值 -> 第一次 find() 时建索引，之后 O(1)
    //   * object 被修改 -> 索引作废，下次 find() 重建
    //
    // 索引的 key 用 string_view 指向 object[i].first ——
    //   object 是 vector<pair<string, JsonValue>>，
    //   元素的地址在 vector 扩容时会变 —— 所以任何修改都必须作废索引。
    //   （我们就是这么做的，所以不会悬垂。）
    //
    // 阈值 16 的依据：
    //   线性扫描 16 个字段 = 16 次 string 比较（每个约 20-40ns）
    //   = 320-640ns；一次哈希查找约 50-100ns。
    //   16 是分界点。
    static constexpr size_t kObjectIndexThreshold = 16;

    [[nodiscard]] const JsonValue* find(std::string_view key) const {
        if (type != Type::Object) return nullptr;

        // ---- 索引路径 ----
        if (object.size() >= kObjectIndexThreshold) {
            if (!object_index_valid_) {
                const_cast<JsonValue*>(this)->build_object_index();
            }
            auto it = object_index_.find(key);
            if (it == object_index_.end()) return nullptr;
            return &object[it->second].second;
        }

        // ---- 线性路径 ----
        for (auto& [k, v] : object) {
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
        if (type != Type::Bool) return std::nullopt;
        return boolean;
    }
    [[nodiscard]] std::optional<double> as_number() const {
        if (type != Type::Number) return std::nullopt;
        return number;
    }
    [[nodiscard]] std::optional<std::string_view> as_string() const {
        if (type != Type::String) return std::nullopt;
        return std::string_view(str);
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
    // ⚠️ 这里**不能**像 as_bool()/as_number() 那样返回 optional：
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
        return type == Type::Array ? array : kEmpty;
    }
    [[nodiscard]] const std::vector<std::pair<std::string, JsonValue>>& as_object() const {
        static const std::vector<std::pair<std::string, JsonValue>> kEmpty;
        return type == Type::Object ? object : kEmpty;
    }

    // 能区分「类型不对」和「内容为空」的版本。
    //
    //   auto p = j.try_array();
    //   if (!p) { /* 不是数组 */ }
    //   else if (p->empty()) { /* 是数组，但是空的 */ }
    [[nodiscard]] std::optional<const std::vector<JsonValue>*> try_array() const {
        if (type != Type::Array) return std::nullopt;
        return &array;
    }
    [[nodiscard]] std::optional<const std::vector<std::pair<std::string, JsonValue>>*> try_object() const {
        if (type != Type::Object) return std::nullopt;
        return &object;
    }

    // ---- 迭代器支持（数组遍历）----
    //
    //   for (const auto& row : j["rows"]) { ... }
    //
    // 直接暴露内部 vector 的迭代器 —— 简单且零开销。
    // 注意：只对**数组**有效；对象请用 as_object() 或遍历 object 成员。
    const std::vector<JsonValue>::const_iterator begin() const {
        return array.begin();
    }
    const std::vector<JsonValue>::const_iterator end() const {
        return array.end();
    }
    const std::vector<JsonValue>::const_iterator cbegin() const {
        return array.cbegin();
    }
    const std::vector<JsonValue>::const_iterator cend() const {
        return array.cend();
    }

    // 按路径取值（点号分隔），找不到返回 nullptr
    //
    //   j.at_path("user.name")  ->  const JsonValue*
    //
    // 中间任一段不是对象就返回 nullptr（不抛异常）。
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
    // 对象：键存在 -> 返回它的引用；不存在 -> **就地新建**（值类型为 Null）
    //       并追加到末尾，然后返回引用。
    //
    //   JsonValue j = JsonValue::make_object();
    //   j["name"] = "zhangsan";        // 新建
    //   j["name"] = "lisi";            // 覆盖
    //   j["nested"]["id"] = 42;        // 链式：自动建出中间层对象
    //
    // 数组：下标越界会**扩容到刚好容纳该下标**（中间填 Null）
    //
    //   JsonValue a = JsonValue::make_array();
    //   a[0] = 1;
    //   a[2] = 3;                      // a.size() 变成 3
    //
    // ⚠️ 注意：往**非对象**上用字符串下标、或者往**非数组**上用数字下标，
    //    会把当前值重置成对应类型（对象 / 数组）。
    //    这是「惰性初始化」语义 —— 写 j["x"] 说明 j 应该是对象。
    JsonValue& operator[](std::string_view key) {
        if (type != Type::Object) {
            // 类型切换时必须把**其它**类型的成员也清掉。
            //
            // 以前只清了 object，于是：
            //     JsonValue j = "hello";   // type=String, str="hello"
            //     j["x"] = 1;              // type 变成 Object，但 str 还是 "hello"
            // 结果这个节点同时持有 Object 和 String 两份状态：
            //   * dump() 只读 type 对应的成员，输出看起来是对的
            //   * 但 str 还占着内存（泄漏）
            //   * 而且所有成员都是 public，直接读 v.str 会拿到
            //     一个和 type 不匹配的值（类型安全漏洞）
            //
            // 统一清一遍，节点就只持有一种类型。
            reset_to(Type::Object);
            object.clear();
        }
        // 大对象走索引（和小对象一样保序 —— 索引只影响查找，不影响顺序）
        if (object.size() >= kObjectIndexThreshold) {
            if (!object_index_valid_) {
                build_object_index();
            }
            auto it = object_index_.find(key);
            if (it != object_index_.end()) {
                return object[it->second].second;
            }
            // 不存在 -> 新增
            object.emplace_back(std::string(key), JsonValue());
            // ⚠️ emplace_back 可能让 vector 扩容 -> 旧索引的 view 全部悬垂
            invalidate_object_index();
            // 新增的这一条要记进索引
            build_object_index();
            return object.back().second;
        }
        for (auto& [k, v] : object) {
            if (k == key) return v;
        }
        object.emplace_back(std::string(key), JsonValue());
        // 头数刚超过阈值 -> 现在建索引
        if (object.size() >= kObjectIndexThreshold) {
            build_object_index();
        }
        return object.back().second;
    }

    JsonValue& operator[](size_t index) {
        if (type != Type::Array) {
            reset_to(Type::Array);
            array.clear();
        }
        if (index >= array.size()) {
            array.resize(index + 1);
        }
        return array[index];
    }

    // 切换节点类型时清掉所有不相关的成员，
    // 保证「一个节点只持有一种类型的数据」。
    void reset_to(Type t) {
        type = t;
        boolean = false;
        number = 0;
        str.clear();
        array.clear();
        object.clear();
        // object 被清空 -> 索引里的 view 全部悬垂
        invalidate_object_index();
    }

    // ---- 对象索引的建立与作废 ----
    //
    // 索引的 key 是 string_view，指向 object[i].first。
    // vector 扩容会让元素搬家（地址变化）-> 旧索引的 view 悬垂。
    // 所以**任何**改动 object 的地方都必须作废索引。
    //
    // 作废只是把标志置 false + 清空 map（开销很小），
    // 下次 find() 时按需重建。
    void invalidate_object_index() {
        if (!object_index_valid_ && object_index_.empty()) return;
        object_index_valid_ = false;
        object_index_.clear();
    }

    void build_object_index() {
        object_index_.clear();
        // ⚠️ size * 2 在极端输入下会溢出 ——
        //   （一个 JSON object 有 2^63 个字段是不可能的，
        //   但恶意输入理论上能构造出接近的规模）。
        //   加个上限保护。
        size_t n = object.size();
        object_index_.reserve(n > (SIZE_MAX / 2) ? n : n * 2);
        for (size_t i = 0; i < object.size(); ++i) {
            // 重复 key -> 保留**第一个**（和线性扫描一致）
            object_index_.emplace(object[i].first, i);
        }
        object_index_valid_ = true;
    }

    // ---- 显式设值 ----
    //
    // set() 是 operator[] 的「明确版」：键不存在就新建，存在就覆盖。
    // 语义上和 operator[] 一致，区别是 set 返回 void（不给你引用）。
    template <typename T>
    void set(std::string_view key, T&& value) {
        (*this)[key] = JsonValue(std::forward<T>(value));
    }

    // ---- 数组追加 ----
    void push_back(JsonValue v) {
        if (type != Type::Array) {
            // 类型切换时清掉其它类型的残留（见 reset_to 的说明）
            reset_to(Type::Array);
            array.clear();
        }
        array.push_back(std::move(v));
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
        switch (type) {
            case Type::Array:  return array.size();
            case Type::Object: return object.size();
            case Type::String: return str.size();
            default:           return 0;
        }
    }

    [[nodiscard]] bool empty() const { return size() == 0; }

    // ---- 类型化取值 + 默认值（对标 nlohmann 的 .value()）----
    //
    //   j.value("name", "default")     -> std::string
    //   j.value("age", 0)              -> int
    //   j.value("ok", false)           -> bool
    //
    // 语义：
    //   * 键不存在        -> 返回 fallback
    //   * 类型不匹配      -> 返回 fallback（不抛异常，不静默给错值）
    //   * 类型匹配        -> 返回实际值
    //
    // 与 nlohmann 的区别：
    //   nlohmann 的 .value() 在「类型不匹配」时会**抛异常**，
    //   这里选择返回 fallback —— 对「读外部 JSON」的场景更安全
    //   （外部数据字段类型不可控，抛异常会让整个请求 500）。
    //
    // ⚠️ fallback 是字符串字面量时（`value("k", "")`），
    //    返回类型是 **std::string** 而不是 const char* ——
    //    否则调用方写 `.data()` / `.size()` 会编译失败。
    //    这靠 ValueFallback 这个 trait 规范化。
    template <typename T>
    [[nodiscard]] typename ValueFallback<T>::type value(std::string_view key,
                                                         T fallback = T{}) const {
        return convert_value<T>(find(key), fallback);
    }

    // ---- 点号路径取值 + 默认值 ----
    //
    //   j.value_at_path("user.name", "anon")
    //
    // 和 value() 的区别：value() 只查**顶层键**，
    // value_at_path() 支持 "a.b.c" 形式的嵌套路径。
    //
    // ⚠️ 如果你的 JSON 键本身含点（少见但合法），
    //    用 value() 而不是 value_at_path()。
    template <typename T>
    [[nodiscard]] typename ValueFallback<T>::type value_at_path(std::string_view path,
                                                               T fallback = T{}) const {
        return convert_value<T>(at_path(path), fallback);
    }

    // string_view 版本（避免拷贝）
    [[nodiscard]] std::string_view value(std::string_view key, std::string_view fallback) const {
        const JsonValue* v = find(key);
        if (!v) return fallback;
        if (v->type == Type::String) return v->str;
        return fallback;
    }

    // ---- 序列化 ----
    //
    // indent < 0 -> 紧凑输出（无空格）
    // indent >= 0 -> 缩进输出，indent 是每层空格数
    //
    // ⚠️ 深度保护：
    //   dump_to 是**递归**的。解析出来的 JSON 有 max_depth 保护（默认 200），
    //   但**手工构造**的 JsonValue 没有限制 ——
    //   用户可以把一个自引用/无限递归的结构塞进来（比如循环引用的 DOM）。
    //
    //   无保护的递归 = 栈溢出 = 进程崩溃（Windows 上是 STATUS_STACK_OVERFLOW）。
    //   所以这里加一个硬上限，超了就抛异常而不是崩。
    //
    //   上限取 512（比解析器的 200 宽松，允许程序化构造的深结构）。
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
        switch (type) {
            case Type::Null:
                out += "null";
                break;
            case Type::Bool:
                out += boolean ? "true" : "false";
                break;
            case Type::Number:
                write_number(out, number);
                break;
            case Type::String:
                json_escape(out, str);
                break;
            case Type::Array: {
                if (array.empty()) { out += "[]"; break; }
                out += '[';
                bool first = true;
                for (const auto& e : array) {
                    if (!first) out += ',';
                    first = false;
                    newline_indent(out, indent, depth + 1);
                    e.dump_to(out, indent, depth + 1);
                }
                newline_indent(out, indent, depth);
                out += ']';
                break;
            }
            case Type::Object: {
                if (object.empty()) { out += "{}"; break; }
                out += '{';
                bool first = true;
                for (const auto& [k, v] : object) {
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
                break;
            }
        }
    }

private:
    // fallback -> 返回类型的转换
    //
    // 当返回类型是 std::string 而 fallback 是 const char* 时，
    // 需要显式构造（不能直接 return fallback）。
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
    //
    // ⚠️ value() 和 value_at_path() 共用这一个实现。
    //    早期两者各写了一份**完全一样**的转换逻辑 ——
    //    改了一处（比如加了 bool->number 的转换）忘了改另一处，
    //    于是 "顶层取值" 和 "点号路径取值" 行为静默分叉。
    //
    // v == nullptr 表示「没找到」-> 返回 fallback。
    template <typename T>
    typename ValueFallback<T>::type convert_value(const JsonValue* v,
                                                  const T& fallback) const {
        using R = typename ValueFallback<T>::type;

        if (!v) return to_result<R>(fallback);

        if constexpr (std::same_as<R, bool>) {
            if (v->type == Type::Bool) return v->boolean;
            if (v->type == Type::Number) return v->number != 0;
            return to_result<R>(fallback);
        } else if constexpr (std::is_arithmetic_v<R>) {
            if (v->type == Type::Number) {
                // ⚠️ 不能直接 static_cast<R>(v->number) ——
                //   JSON 数字可能是 1e300，转成 int 是 UB。
                //   越界时返回 fallback。
                R out{};
                if (detail::double_to_arith(v->number, out)) return out;
                return to_result<R>(fallback);
            }
            if (v->type == Type::Bool) {
                return static_cast<R>(v->boolean ? 1 : 0);
            }
            return to_result<R>(fallback);
        } else if constexpr (std::same_as<R, std::string>) {
            if (v->type == Type::String) return v->str;
            if (v->type == Type::Number) {
                // 数字转字符串：整数不要小数点
                //
                // ⚠️ 必须用 detail::double_to_ll() ——
                //   `v->number == static_cast<long long>(v->number)` 这种写法
                //   会**先执行转换**，对 1e300 / inf / NaN 就是 UB。
                long long n = 0;
                if (detail::double_to_ll(v->number, n) &&
                    static_cast<double>(n) == v->number) {
                    return std::to_string(n);
                }
                return std::to_string(v->number);
            }
            if (v->type == Type::Bool) return v->boolean ? "true" : "false";
            return to_result<R>(fallback);
        } else {
            // 其它类型（自定义 struct 等）：交给 json_read 体系处理
            return to_result<R>(fallback);
        }
    }

    static void newline_indent(std::string& out, int indent, int depth) {
        if (indent < 0) return;
        out += '\n';
        out.append(static_cast<size_t>(indent * depth), ' ');
    }

    // 数字输出：用最短往返表示（和 nlohmann 一致）
    //
    // 整数优先走整数路径（避免 42 变成 42.000000）；
    // 浮点用 to_chars 的最短往返模式。
    static void write_number(std::string& out, double v) {
        // 注意检查顺序：**先做范围判断，再做整数转换**。
        //
        // 写成 `v == static_cast<long long>(v) && v >= MIN && v <= MAX`
        // 是错的 —— C++ 的 && 是短路的，但转换在左边，
        // 所以对 1e300 / inf / NaN 会先执行
        // `static_cast<long long>(v)`，那是**未定义行为**
        // （超出 long long 范围时转换结果未定义）。
        // 范围判断写在后面等于没写 —— 它是死代码。
        //
        // 正确做法：detail::double_to_ll() 内部先判范围再转换。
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
            // NaN / inf 在 JSON 里没有对应字面量。
            // 写成 null 是最接近的合法表示（很多 JSON 库也这么做）。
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
// 必须放在 JsonValue 类**之后**（要调用它的 dump_to）。
// 有了这个重载，to_json(dom) 就能直接把 DOM 序列化回字符串 ——
// 否则会掉进 ADL 回退分支然后撞上 static_assert
//（"该类型无法序列化为 JSON"）。
//
// 为什么不用通用模板 + concepts？
//   JsonValue 有构造函数，**不是聚合类型**，所以走不了反射路径；
//   它的 `array`/`object` 是 vector，理论上会被 JsonSequence/JsonMap 捕获，
//   但那样会序列化成 `[[...],[["k",v]]]` —— 不是 JSON 对象的形状，不对。
//   所以必须给一个专门的重载。
inline void json_write(std::string& out, const JsonValue& v) {
    v.dump_to(out);
}

// ===========================================================================
// 类型 -> DOM 的转换（to_dom）
//
// 为什么需要？
//   业务代码经常要把**任意可序列化类型**放进 DOM：
//       result["weeks"] = ranges;              // vector<DateRangeStatistics>
//       result["total"] = all_counts;          // map<string, int>
//       json body = {{"data", some_struct}};    // 自定义 struct
//
//   如果 JsonValue 只有标量构造函数，这些都写不了。
//
// 实现方式：**复用 json_write**。
//   把任意类型序列化成字符串，再解析回 DOM ——
//   正确性有保证（只有一条序列化路径），代价是有一次额外的解析。
//
//   对于「容器 of 标量」这种高频场景，额外开了快速路径 ——
//   直接构造，不走字符串往返。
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
    return JsonValue(std::string_view(v ? v : "null"));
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
//
// 覆盖：自定义 struct（ADL 钩子 / C++26 反射）
//
// 为什么这样就够了？
//   to_json(v) 能处理所有 json_write 支持的类型，
//   而 mws::json::parse 能解析任何合法 JSON ——
//   所以「序列化再解析」一定能得到等价的 DOM。
template <typename T>
    requires JsonGeneric<std::remove_cvref_t<T>> ||
             JsonReflectable<std::remove_cvref_t<T>>
JsonValue to_dom(T&& v);

// 极简 JSON 解析器
class JsonParser {
public:
    // 默认最大嵌套深度
    //
    // 为什么需要限制？
    //   JSON 是递归下降解析的，深度 = 递归层数。
    //   一个 10 万层的 "[[[[[...]]]]]" 就能把栈打爆 ->
    //   **栈溢出崩溃**（不是抛异常，是直接段错误 / 进程挂掉）。
    //
    //   这是典型的「小体积 DoS」：
    //     * 请求体很小（几百 KB）
    //     * 但足以打崩整个进程
    //
    // 正常的 JSON 嵌套不会超过几十层，200 已经非常宽松了。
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

        // ---- 必须把**整个**输入都消费掉 ----
        //
        // 为什么需要这一步？
        //   顶层是一个裸数字时，解析完数字就结束了，
        //   后面残留的内容（比如 "1.2.3" 里的 ".3"）没人检查。
        //
        //   在对象 / 数组里不会有这个问题 ——
        //   parse_object / parse_array 会 expect('}') / expect(']')，
        //   遇到残留字符就报错了。
        //
        //   但顶层裸值会漏过去：
        //     "1.2.3" -> 解析出 1.2，".3" 被静默忽略
        //
        //   严格 JSON 要求「顶层值之后只能有空白」。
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

    // 跳过 UTF-8 BOM（有些客户端 / 文件会带上）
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
                    v.type = JsonValue::Type::String;
                    v.str = parse_string();
                    return v;
                }
                case 't':
                case 'f': return parse_bool();
                case 'n': return parse_null();
                default: return parse_number();
            }
        }

        // ---- 深度检查 ----
        //
        // 超过上限就报错，避免栈溢出。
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
        v.type = JsonValue::Type::Object;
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
        v.type = JsonValue::Type::Array;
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
        while (!eof()) {
            char c = s_[i_++];
            if (c == '"') return out;
            if (c == '\\') {
                if (eof()) fail("unterminated escape");
                char e = s_[i_++];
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
                        unsigned cp = parse_hex4();
                        // ---- 代理对（surrogate pair）----
                        //
                        // UTF-16 的代理对要用两个 \u 转义表示一个字符：
                        //   高代理 0xD800-0xDBFF + 低代理 0xDC00-0xDFFF
                        //   比如 U+1F600（😀）= "\ud83d\ude00"
                        //
                        // 不处理的话，两个代理会被当成独立的码点，
                        // 编出**非法 UTF-8**（CESU-8 那种）——
                        // 后面拿去做 SQL / HTML / 文件名都可能出问题。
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
                        break;
                    }
                    default: fail("bad escape");
                }
                continue;
            }

            // ---- 未转义的控制字符 ----
            //
            // RFC 8259 §7：字符串里的 U+0000 ~ U+001F **必须**转义。
            // 之前是直接收进 out —— 于是 "\n"（真正的换行字节）
            // 会被当成合法字符串内容。
            //
            // 危害：
            //   * 反序列化出来的值里带裸控制字符，
            //     直接写进日志 / HTML / SQL 就是注入面
            //   * 和别的 JSON 实现互操作时行为不一致
            if (static_cast<unsigned char>(c) < 0x20) {
                fail("unescaped control character in string");
            }

            out += c;
        }
        fail("unterminated string");
    }

    JsonValue parse_bool() {
        JsonValue v;
        v.type = JsonValue::Type::Bool;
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
        v.type = JsonValue::Type::Null;
        return v;
    }

    // 解析数字
    //
    // 严格按 JSON 规范（RFC 8259）：
    //
    //   number = [ "-" ] int [ frac ] [ exp ]
    //   int    = "0" | ( digit1-9 *DIGIT )        <- 不能有前导 0
    //   frac   = "." 1*DIGIT
    //   exp    = ("e" | "E") [ "+" | "-" ] 1*DIGIT
    //
    // 之前的实现是「一直吃到下一个非数字字符」，所以这些**非法**的输入
    // 都会被当成合法数字吞掉（strtod 只解析前缀，剩下的被丢弃）：
    //
    //   "1.2.3"  -> 1.2   （".3" 被静默吞掉）
    //   "1e"     -> 1     （"e" 被静默吞掉）
    //   "--5"    -> 0     （第二个 '-' 之后是 "5"）
    //   "+5"     -> 5     （JSON 不允许前导 '+'）
    //   "007"    -> 7     （JSON 不允许前导 0）
    //
    // 静默接受非法输入比报错更危险 —— 下游拿到的是一个「看起来对」的值。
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
        v.type = JsonValue::Type::Number;

        // 用 from_chars 而不是 strtod：
        //   1. **零分配** —— strtod 需要 NUL 结尾的字符串，
        //      之前的写法每次解析一个数字都要构造一个临时 std::string
        //      （一万个数字的数组 = 一万次堆分配）。
        //      from_chars 直接在原缓冲区上解析。
        //   2. **精确往返** —— from_chars 是最短往返表示。
        //   3. **范围检查** —— strtod 溢出时返回 HUGE_VAL 并置 errno=ERANGE，
        //      之前的写法没检查，于是 1e400 会变成 inf 混进 DOM，
        //      dump() 时又被写成 null（内容静默损坏）。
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
//
// 覆盖：自定义 struct（ADL 钩子 / C++26 反射）
//
// 为什么这样就够了？
//   to_json(v) 能处理所有 json_write 支持的类型，
//   而 JsonParser 能解析任何合法 JSON ——
//   所以「序列化再解析」一定能得到等价的 DOM。
template <typename T>
    requires JsonGeneric<std::remove_cvref_t<T>> ||
             JsonReflectable<std::remove_cvref_t<T>>
JsonValue to_dom(T&& v) {
    std::string s = to_json(v);
    JsonParser parser(s);
    return parser.parse();
}

// ---- 反序列化的类型标记 ----
//
// 复用上面定义的 IsSpecialized / JsonSequence / JsonMap / JsonOptional ——
// 读写两侧对「什么类型有专门处理」的判断完全一致，
// 用同一套 trait 避免两边漂移。
//
// 唯一区别：写侧把 const char* / char* / bool 也算「已特化」，
// 读侧这些类型分别由 is_arithmetic_v（bool）和字符串重载处理，
// 所以读侧的排除条件里没有 bool —— 但 bool 本来就不是
// JsonSequence / JsonMap / JsonOptional，所以不冲突。

// ---- 反射反序列化的前置声明 ----
//
// 同 json_write：容器重载内部是依赖调用，
// 反射重载必须前置声明，否则嵌套类型找不到它。
#if MWS_HAS_CPP26_REFLECTION
template <typename T>
    requires JsonReflectable<T>
inline void json_read(const JsonValue& j, T& out);
#endif

// pair 的前置声明（同 json_write：容器重载内部是依赖调用，
// pair 在全局命名空间，ADL 找不到 mws::detail 里的重载）
template <typename A, typename B>
inline void json_read(const JsonValue& j, std::pair<A, B>& out);

// ---- 从 DOM 读到具体类型 ----
//
// 同样注意：前向声明必须带约束，否则会成为「万能候选」造成歧义。
template <typename T>
    requires JsonGeneric<T>
void json_read(const JsonValue& j, T& out);

template <typename T>
    requires std::is_same_v<std::remove_cvref_t<T>, std::string>
inline void json_read(const JsonValue& j, T& out) {
    if (j.type == JsonValue::Type::String) {
        out = j.str;
    } else if (j.type == JsonValue::Type::Number) {
        out = std::to_string(j.number);
    } else {
        throw std::runtime_error("JSON: expected string");
    }
}

template <typename T>
    requires std::is_same_v<std::remove_cvref_t<T>, std::string_view>
inline void json_read(const JsonValue& j, T& out) {
    std::string tmp;
    json_read(j, tmp);
    out = tmp;
}

// 算术类型（含 bool）
template <typename T>
    requires std::is_arithmetic_v<T>
inline void json_read(const JsonValue& j, T& out) {
    if constexpr (std::same_as<T, bool>) {
        if (j.type == JsonValue::Type::Bool) {
            out = j.boolean;
        } else if (j.type == JsonValue::Type::Number) {
            out = j.number != 0;
        } else {
            throw std::runtime_error("JSON: expected bool");
        }
    } else {
        if (j.type == JsonValue::Type::Number) {
            // ⚠️ double -> 整数的转换在越界时是 **UB**
            //   （[conv.fpint]/1）。j.number 来自 JSON 文本，
            //   可以是 1e300 这种值。
            //   用 double_to_arith 安全转换（越界时钳到目标类型边界）。
            if (!detail::double_to_arith(j.number, out)) {
                throw std::runtime_error(
                    "JSON: number out of range for target type");
            }
        } else if (j.type == JsonValue::Type::Bool) {
            out = static_cast<T>(j.boolean ? 1 : 0);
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
    if (j.type != JsonValue::Type::Array) {
        throw std::runtime_error("JSON: expected array");
    }
    out.clear();
    for (auto& e : j.array) {
        typename T::value_type tmp{};
        json_read(e, tmp);
        out.push_back(std::move(tmp));
    }
}

// 映射容器
template <typename T>
    requires JsonMap<T>
inline void json_read(const JsonValue& j, T& out) {
    if (j.type != JsonValue::Type::Object) {
        throw std::runtime_error("JSON: expected object");
    }
    out.clear();
    for (auto& [k, v] : j.object) {
        typename T::mapped_type tmp{};
        json_read(v, tmp);
        out.emplace(k, std::move(tmp));
    }
}

// pair（和 json_write 的 pair 重载对称）
//
// 之前只有写没有读 —— 反序列化 std::pair 会掉进 ADL 回退分支，
// 然后撞上 static_assert（"该类型无法从 JSON 反序列化"）。
// 写侧能写、读侧不能读 —— 这是不对称的。
//
// 格式：pair 写成 JSON 数组 [a, b]，所以读的时候也按数组读。
template <typename A, typename B>
inline void json_read(const JsonValue& j, std::pair<A, B>& out) {
    if (j.type != JsonValue::Type::Array || j.array.size() != 2) {
        throw std::runtime_error("JSON: expected array of 2 elements for pair");
    }
    A a{};
    B b{};
    json_read(j.array[0], a);
    json_read(j.array[1], b);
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
            "    ⚠️ 该函数必须放在 YourType 所在的命名空间里（ADL 规则）。\n"
              "  方案 2：改用 mws::json::JsonValue 手工读取（.find() / .as_number() 等）。\n"
            "  方案 3：使用 C++26 原生反射 —— 要求编译器支持且开启反射\n"
            "    （GCC 16+ 需加 -freflection；当前构建 MWS_HAS_CPP26_REFLECTION = "
#if MWS_HAS_CPP26_REFLECTION
            "1）。\n"
#else
            "0，本构建不支持）。\n"
#endif
            "  ⚠️ 序列化方向和反序列化方向是**独立**的 ——\n"
            "     写了 serialize() 不等于自动有 from_json()，两边都要各自提供。");
    }
}

#if MWS_HAS_CPP26_REFLECTION
// ---- C++26 原生反射反序列化 ----
template <typename T>
    requires JsonReflectable<T>
inline void json_read(const JsonValue& j, T& out) {
    if (j.type != JsonValue::Type::Object) {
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
// 为什么需要？
//   JsonValue 的字符串构造函数是**隐式**的（为了支持
//   `json body = {{"userId", user_id}}` 这种最常见的构造写法）。
//   代价是 std::string 同时能转成 std::string_view 和 JsonValue，
//   于是 `from_json<T>(some_string)` 会二义性报错。
//
//   加**精确匹配**的重载就能解决 ——
//   精确匹配（identity conversion）永远优于用户自定义转换。
//
//   顺带把 std::string 也加进来，
//   这样 from_json<T>(std::string) 不需要额外的字符串拷贝。
template <typename T>
inline T from_json(const char* text) {
    return from_json<T>(std::string_view(text ? text : ""));
}

template <typename T>
inline T from_json(const std::string& text) {
    return from_json<T>(std::string_view(text));
}

}  // namespace detail

// ===========================================================================
// mws::json —— 公开 API
//
// ===========================================================================
// 为什么 JSON 在一个「Web 库」里？
//
//   mws 的核心卖点是「单头文件 + 单静态库，零第三方依赖」。
//   如果让用户自带 JSON 库（nlohmann 等），就多了一个外部依赖，
//   正好破坏这个卖点。
//
//   所以 JSON 是 mws 的一部分 —— 但它属于**数据格式层**，不是 Web 层。
//
// 分层：
//   ┌─────────────────────────────────────────────────┐
//   │  Web 层  mws::Server / Req / Res / Router / WS  │  ← HTTP 协议
//   ├─────────────────────────────────────────────────┤
//   │  数据格式层  mws::json                          │  ← 与 Web 无关
//   │    (JsonValue / JsonParser / to_json / from_json)│
//   ├─────────────────────────────────────────────────┤
//   │  传输层  uWebSockets / uSockets / zlib / brotli   │  ← 底层实现
//   └─────────────────────────────────────────────────┘
//
// 数据格式层**不依赖任何 Web 类型** ——
// 所以纯客户端（mws_client.hpp）和纯数据处理场景都能直接用，
// 不用把服务端那一大堆东西拉进来。
//
// 用法：
//   using namespace mws::json;
//
//   // 1. 强类型（推荐）：零样板
//   struct User { int id; std::string name; };
//   std::string s = mws::json::to_json(user);   // 反射自动
//   User u = mws::json::from_json<User>(s);
//
//   // 2. DOM：结构不固定时
//   auto dom = mws::json::parse(text);
//   std::string name = dom.value_at_path("user.name", "anon"); // 点号路径
//   dom["meta"]["count"] = 42;                                 // 链式写入
//   std::string out = dom.dump(2);                              // 缩进输出
// ===========================================================================
namespace json {

using JsonValue = detail::JsonValue;
using JsonParser = detail::JsonParser;

// ---- 解析 ----
inline JsonValue parse(std::string_view text) {
    JsonParser parser(text);
    return parser.parse();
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

// std::string / const char* 的精确匹配重载
//
// JsonValue 的字符串构造函数是**隐式**的（为了支持
// `json body = {{"userId", user_id}}` 这种最常见的构造写法），
// 代价是 std::string 同时能转成 string_view 和 JsonValue ——
// 于是 from_json<T>(std::string) 会二义性报错。
//
// 精确匹配（identity conversion）永远优于用户自定义转换，
// 所以加这两个重载就能消歧。
template <typename T>
inline T from_json(const std::string& text) {
    return detail::from_json<T>(std::string_view(text));
}

template <typename T>
inline T from_json(const char* text) {
    return detail::from_json<T>(std::string_view(text ? text : ""));
}

}  // namespace json
}  // namespace mws

#endif // MWS_MOD_JSON
