#pragma once

#ifndef MWS_MOD_STR
#define MWS_MOD_STR

// ===========================================================================
// mws_str.hpp -- SDK 内部共用的字符串工具
//
//   #include "mws.hpp"     // 已经自动包含本文件
//
// 独立头（不依赖 mws.hpp）共用这批小工具，放在这里避免各写一份。
// 所有函数都不分配堆内存（返回 string_view 或写入调用方给的缓冲区），
// 只依赖标准库。
// ===========================================================================


#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <concepts>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>

namespace mws {

// ===========================================================================
// 状态码
// ===========================================================================
//
// 定义在 mws_str.hpp（不是 mws.hpp）：mws_result.hpp（ApiError / Err 工厂）
// 也要用它们，而 mws_result.hpp 是更低层的独立头（只依赖 mws_json.hpp）。
namespace status {
// 按数值升序排列，便于查阅。
inline constexpr int OK = 200;
inline constexpr int CREATED = 201;
inline constexpr int ACCEPTED = 202;
inline constexpr int NON_AUTHORITATIVE_INFORMATION = 203;
inline constexpr int NO_CONTENT = 204;
inline constexpr int RESET_CONTENT = 205;
inline constexpr int PARTIAL_CONTENT = 206;
inline constexpr int MULTI_STATUS = 207;
inline constexpr int ALREADY_REPORTED = 208;
inline constexpr int IM_USED = 226;

inline constexpr int MOVED_PERMANENTLY = 301;
inline constexpr int FOUND = 302;
inline constexpr int NOT_MODIFIED = 304;
inline constexpr int TEMPORARY_REDIRECT = 307;
inline constexpr int PERMANENT_REDIRECT = 308;

inline constexpr int BAD_REQUEST = 400;
inline constexpr int UNAUTHORIZED = 401;
inline constexpr int FORBIDDEN = 403;
inline constexpr int NOT_FOUND = 404;
inline constexpr int METHOD_NOT_ALLOWED = 405;
inline constexpr int NOT_ACCEPTABLE = 406;
inline constexpr int REQUEST_TIMEOUT = 408;
inline constexpr int CONFLICT = 409;
inline constexpr int GONE = 410;
inline constexpr int PAYLOAD_TOO_LARGE = 413;
inline constexpr int URI_TOO_LONG = 414;
inline constexpr int UNSUPPORTED_MEDIA_TYPE = 415;
inline constexpr int RANGE_NOT_SATISFIABLE = 416;
inline constexpr int EXPECTATION_FAILED = 417;
inline constexpr int UNPROCESSABLE_ENTITY = 422;
inline constexpr int LOCKED = 423;
inline constexpr int FAILED_DEPENDENCY = 424;
inline constexpr int TOO_EARLY = 425;
inline constexpr int UPGRADE_REQUIRED = 426;
inline constexpr int PRECONDITION_REQUIRED = 428;
inline constexpr int TOO_MANY_REQUESTS = 429;
inline constexpr int REQUEST_HEADER_FIELDS_TOO_LARGE = 431;

inline constexpr int INTERNAL_SERVER_ERROR = 500;
inline constexpr int NOT_IMPLEMENTED = 501;
inline constexpr int BAD_GATEWAY = 502;
inline constexpr int SERVICE_UNAVAILABLE = 503;
inline constexpr int GATEWAY_TIMEOUT = 504;
inline constexpr int HTTP_VERSION_NOT_SUPPORTED = 505;
inline constexpr int INSUFFICIENT_STORAGE = 507;
}  // namespace status

// ===========================================================================
// MIME
// ===========================================================================
//
// 同样定义在 mws_str.hpp（理由同上：低层头也要用）。
namespace mime {
inline constexpr std::string_view JSON = "application/json; charset=utf-8";
inline constexpr std::string_view HTML = "text/html; charset=utf-8";
inline constexpr std::string_view TEXT = "text/plain; charset=utf-8";
inline constexpr std::string_view XML = "application/xml; charset=utf-8";
inline constexpr std::string_view CSV = "text/csv; charset=utf-8";
inline constexpr std::string_view OCTET = "application/octet-stream";
inline constexpr std::string_view FORM = "application/x-www-form-urlencoded";
inline constexpr std::string_view MULTIPART = "multipart/form-data";
inline constexpr std::string_view JAVASCRIPT = "text/javascript; charset=utf-8";
inline constexpr std::string_view EVENT_STREAM = "text/event-stream; charset=utf-8";
}  // namespace mime

namespace detail {

// Transparent hash for heterogeneous lookup: find(string_view) without a temporary std::string.
struct TransparentStringHash {
    using is_transparent = void;
    size_t operator()(std::string_view s) const noexcept { return std::hash<std::string_view>{}(s); }
};

// ===========================================================================
// 安全的 double -> long long 转换
//
// `static_cast<long long>(d)` 在 d 超出 long long 范围时是 UB
// （[conv.fpint]/1），典型触发值：1e300、inf、NaN。
//
// 反模式：`if (d == static_cast<long long>(d))` —— 转换本身已经是 UB。
// 必须先判范围，再转换。
//
//   long long n;
//   if (detail::double_to_ll(d, n)) { /* n 是可信的整数 */ }
// ===========================================================================
[[nodiscard]] inline bool double_to_ll(double v, long long& out) noexcept {
    // NaN / inf 直接排除
    if (!std::isfinite(v)) return false;

    // long long 的范围。kMax = 2^63（不是 LLONG_MAX，但 double 只能近似到 2^63），
    // 因此上界必须开区间：v == kMax 时 static_cast 是 UB。
    constexpr double kMin = -9223372036854775808.0;  // LLONG_MIN，精确
    constexpr double kMax =  9223372036854775808.0;  // 2^63，开区间上界
    if (v < kMin || v >= kMax) return false;

    out = static_cast<long long>(v);
    return true;
}

// 便捷版：能安全转换就返回 optional，不能就返回 nullopt。
[[nodiscard]] inline std::optional<long long> double_to_ll(double v) noexcept {
    long long out = 0;
    if (!double_to_ll(v, out)) return std::nullopt;
    return out;
}

// ===========================================================================
// 饱和转换：double -> long long（越界钳到边界）
//
// 和 double_to_ll() 的区别：后者越界时拒绝，这里钳到边界。
// 限流器的 Retry-After 需要「永远有个合理值」，钳位比拒绝更简单。
//
// NaN / inf 也钳位：inf -> LLONG_MAX，-inf -> LLONG_MIN，NaN -> 0。
// ===========================================================================
[[nodiscard]] inline long long double_to_ll_sat(double v) noexcept {
    if (std::isnan(v)) return 0;
    if (v >= 9223372036854775808.0) return LLONG_MAX;   // 2^63
    if (v <= -9223372036854775808.0) return LLONG_MIN;  // LLONG_MIN
    return static_cast<long long>(v);
}

// ===========================================================================
// 安全的 double -> 任意算术类型 转换
//
// `static_cast<int>(d)` 在越界时是 UB（JSON 里的 1e300 直接转就是 UB）。
//
// 做法：先用 double_to_ll() 判 long long 范围，再用目标类型的上下界
// 做二次检查，都通过才转换。越界返回 false（调用方决定 fallback）。
// ===========================================================================
template <typename T>
[[nodiscard]] inline bool double_to_arith(double v, T& out) noexcept {
    static_assert(std::is_arithmetic_v<T>, "T 必须是算术类型");

    // bool / 浮点目标：直接转是安全的（double -> bool 饱和，double -> float
    // 可能溢出成 inf，但那是 IEEE 定义的，不是 UB）
    if constexpr (std::same_as<T, bool>) {
        out = (v != 0.0);
        return true;
    } else if constexpr (std::is_floating_point_v<T>) {
        out = static_cast<T>(v);
        return true;
    } else {
        // 整数目标：先过 long long 这一关
        long long ll = 0;
        if (!double_to_ll(v, ll)) return false;

        // 再过目标类型这一关（注意 long long -> int 是实现定义的，
        // 但有了范围检查就变成确定行为）
        constexpr long long kMin =
            static_cast<long long>(std::numeric_limits<T>::min());
        constexpr long long kMax =
            static_cast<long long>(std::numeric_limits<T>::max());
        if (ll < kMin || ll > kMax) return false;

        out = static_cast<T>(ll);
        return true;
    }
}

// ===========================================================================
// 自适应退避（等待网络事件时用）
//
// 固定 1ms sleep 的两个毛病：延迟高（平均多等 0.5ms），
// 且每次醒来都是一次系统调用。
//
// 做法：先快后慢 --
//   * 前 N 轮纯自旋（本机/内网响应通常是微秒级）
//   * 之后逐步加大 sleep：50us -> 100 -> 200 -> 400 -> 800 -> 1ms（封顶）
// ===========================================================================
class AdaptiveBackoff {
public:
    // 每轮调用一次：决定这一轮要不要 sleep（返回 true 表示调用方应 sleep）。
    [[nodiscard]] bool should_sleep() {
        if (spin_ < kSpinRounds) {
            ++spin_;
            return false;   // 纯自旋
        }
        if (backoff_us_ == 0) {
            backoff_us_ = kFirstBackoffUs;
        } else if (backoff_us_ < kMaxBackoffUs) {
            backoff_us_ = std::min(backoff_us_ * 2, kMaxBackoffUs);
        }
        return true;
    }

    // 这一轮应该睡多久（只在 should_sleep() 返回 true 时有意义）
    [[nodiscard]] std::chrono::microseconds delay() const {
        return std::chrono::microseconds(backoff_us_);
    }
    // 重置（请求结束后复用同一个对象时用）
    void reset() {
        spin_ = 0;
        backoff_us_ = 0;
    }

private:
    // 前 3 轮纯自旋
    static constexpr int kSpinRounds = 3;
    // 首次退避 50µs，封顶 1ms
    static constexpr int kFirstBackoffUs = 50;
    static constexpr int kMaxBackoffUs = 1000;

    int spin_ = 0;
    int backoff_us_ = 0;
};


// 转小写（返回新 string，会分配）。
// HTTP 头名归一化用；热路径请用 lower_inplace() / to_lower_into()。
[[nodiscard]] inline std::string to_lower(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return char(std::tolower(c)); });
    return out;
}

// 就地转小写（已持有 std::string 时用，不产生第二份拷贝）。
inline void lower_inplace(std::string& s) noexcept {
    for (auto& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
}

// 零分配整数追加（栈缓冲 + append，替代 append(std::to_string(v))）。
template <typename I>
    requires std::is_integral_v<I>
inline void append_int(std::string& out, I v) {
    char buf[32];
    auto [p, ec] = std::to_chars(buf, buf + sizeof(buf), v);
    out.append(buf, p);
}

// 浮点最短往返追加（0.5 -> "0.5"，不是 std::to_string 的 "0.500000"）。
inline void append_double(std::string& out, double v) {
    char buf[48];
    auto [p, ec] = std::to_chars(buf, buf + sizeof(buf), v);
    if (ec == std::errc{}) {
        out.append(buf, p);
    } else {
        out.append(std::to_string(v));
    }
}

// 大小写不敏感比较（ASCII），不分配。
[[nodiscard]] inline bool iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

// 大小写不敏感前缀比较（ASCII），不分配。
[[nodiscard]] inline bool istarts_with(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && iequals(s.substr(0, prefix.size()), prefix);
}

// 把 s 转成小写写进 buf（至少 s.size() + 1 字节），返回 buf 的 view，不分配。
[[nodiscard]] inline std::string_view to_lower_into(std::string_view s, char* buf) {
    for (size_t i = 0; i < s.size(); ++i) {
        buf[i] = char(std::tolower(static_cast<unsigned char>(s[i])));
    }
    buf[s.size()] = '\0';
    return std::string_view(buf, s.size());
}

// 头名小写键：短名走栈上缓冲 + SSO，避免堆分配（头名查找热路径用）。
[[nodiscard]] inline std::string lower_key(std::string_view key) {
    char buf[64];
    if (key.size() < sizeof(buf)) return std::string(to_lower_into(key, buf));
    return to_lower(key);
}

// 从已小写化的头名 map 中按大小写不敏感方式擦除一个键（零分配短路径）。
// 要求 map 的比较器支持 std::string_view 查找（std::less<>）。
template <typename Map>
inline void erase_lower_key(Map& m, std::string_view key) {
    char buf[64];
    if (key.size() < sizeof(buf)) m.erase(to_lower_into(key, buf));
    else m.erase(lower_key(key));
}

// JSON 字符串转义：往 out 追加一个带引号的 JSON 字符串字面量。
// 全库唯一实现（mws_json / mws_config / mws_validate / mws_result 共用）。
inline void json_escape(std::string& out, std::string_view s) {
    out += '"';
    size_t i = 0;
    while (i < s.size()) {
        size_t run = i;
        while (run < s.size()) {
            const auto c = static_cast<unsigned char>(s[run]);
            if (c == '"' || c == '\\' || c < 0x20) break;
            ++run;
        }
        if (run > i) { out.append(s.data() + i, run - i); i = run; }
        if (i >= s.size()) break;
        const auto c = static_cast<unsigned char>(s[i++]);
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default: {  // c < 0x20
                static constexpr char kHex[] = "0123456789abcdef";
                char buf[7] = {'\\', 'u', '0', '0',
                               kHex[(c >> 4) & 0xF], kHex[c & 0xF], '\0'};
                out.append(buf, 6);
            }
        }
    }
    out += '"';
}

// 一次读完已打开的文件流（替代 istreambuf_iterator 逐字符读）。
inline std::string read_file_text(std::ifstream& f) {
    std::string text;
    f.seekg(0, std::ios::end);
    if (f) {
        auto size = f.tellg();
        if (size > 0) {
            text.resize(static_cast<size_t>(size));
            f.seekg(0, std::ios::beg);
            f.read(text.data(), static_cast<std::streamsize>(text.size()));
            text.resize(static_cast<size_t>(f.gcount()));
            return text;
        }
        f.clear();
        f.seekg(0, std::ios::beg);
    }
    char buf[8192];
    while (f) {
        f.read(buf, sizeof(buf));
        if (auto n = f.gcount(); n > 0) text.append(buf, static_cast<size_t>(n));
    }
    return text;
}

// 把 time_t 转成本地时间 tm（封装 Windows localtime_s / POSIX localtime_r）。
// logger 的高频路径有自己的按秒缓存，这里只给低频调用点（目录列表等）用。
[[nodiscard]] inline std::tm localtime_of(std::time_t tt) noexcept {
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &tt);
#else
    localtime_r(&tt, &tm);
#endif
    return tm;
}

// 去掉首尾空白（空格 / 制表符），返回 view，不分配。
[[nodiscard]] inline std::string_view trim(std::string_view s) {
    auto is_space = [](char c) { return c == ' ' || c == '\t'; };
    while (!s.empty() && is_space(s.front())) s.remove_prefix(1);
    while (!s.empty() && is_space(s.back())) s.remove_suffix(1);
    return s;
}

// 去掉首尾空白（含 \r \n），用于 HTTP 头部值这类可能带 CRLF 的场景。
[[nodiscard]] inline std::string_view trim_crlf(std::string_view s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string_view::npos) return {};
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

// ===========================================================================
// HTTP 头部块迭代器
// ===========================================================================
//
// 把一整块 HTTP 响应头（"HTTP/1.1 200 OK\r\nA: 1\r\nB: 2\r\n\r\n"）
// 拆成一个个 (名字, 值) 对。HTTP 客户端和 WS 客户端共用这一份。
//
// 语义（RFC 9110 §5）：
//   * 第一行是状态行 / 请求行 -- 跳过
//   * 每行是 "名字: 值"，冒号后可以有 OWS
//   * 名字保持原样（不转小写），比较时用 iequals()
//   * 值去掉首尾空白
//   * 没有冒号的行跳过
//   * 折行（obs-fold）不展开 -- RFC 9112 已废弃
//
//   for (auto& h : mws::detail::HeaderBlock(resp_head)) {
//       if (mws::detail::iequals(h.name, "content-length")) { ... }
//   }
//
struct HeaderField {
    std::string_view name;   // 原样（未转小写）
    std::string_view value;  // 已去首尾空白
};

// 头部块迭代器。
// 只处理已经切好的头部块（不含结尾的空行，由调用方决定）。
class HeaderBlock {
public:
    explicit HeaderBlock(std::string_view block) {
        // 跳过第一行（状态行 / 请求行）
        size_t eol = block.find('\n');
        if (eol == std::string_view::npos) {
            rest_ = {};
        } else {
            rest_ = block.substr(eol + 1);
        }
    }

    class iterator {
    public:
        explicit iterator(std::string_view r) : rest_(r) {}
        iterator() = default;

        bool operator!=(const iterator& o) const noexcept {
            // 只比较 finished_：解析完最后一行时 rest_ 变空，但迭代还没结束
            // （当前这个头仍要产出给调用方）。
            return finished_ != o.finished_;
        }

        void operator++() {
            if (finished_) return;
            advance();
        }

        const HeaderField& operator*() const noexcept { return cur_; }

        // 定位到下一个有效字段（跳过没有冒号的畸形行）。
        // 契约：迭代器只产出合法头（名字非空）。
        void advance() {
            while (!finished_) {
                if (rest_.empty()) {
                    finished_ = true;
                    break;
                }

                // parse() 解析当前行并把 rest_ 推进到下一行；
                // 返回 false 表示畸形行（没有冒号），继续试下一行。
                if (parse()) return;

                // rest_ 空了 = 没有更多行了
                if (rest_.empty()) {
                    finished_ = true;
                    break;
                }
            }
            cur_ = HeaderField{};
        }

        // 解析当前位置的字段并把 rest_ 推进到下一行。
        // 返回 false 表示这一行畸形（没有冒号），调用方应跳过。
        bool parse() {
            cur_ = HeaderField{};
            if (rest_.empty()) return false;

            // 找这一行的结尾
            size_t eol = rest_.find('\n');
            std::string_view line = (eol == std::string_view::npos)
                                        ? rest_
                                        : rest_.substr(0, eol);
            // 去掉行尾的 \r
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);

            size_t colon = line.find(':');
            // 不管这一行是不是畸形，都要推进 rest_
            if (eol == std::string_view::npos) {
                rest_ = {};
            } else {
                rest_.remove_prefix(eol + 1);
            }

            if (colon == std::string_view::npos) return false;   // 畸形行

            cur_.name = trim(line.substr(0, colon));
            cur_.value = trim(line.substr(colon + 1));
            // 头名不能为空（": value" 是畸形行）
            return !cur_.name.empty();
        }

    private:
        friend class HeaderBlock;
        std::string_view rest_;
        HeaderField cur_{};
        bool finished_ = false;
    };

    iterator begin() {
        iterator it(rest_);
        it.advance();
        return it;
    }
    iterator end() {
        iterator it;
        it.finished_ = true;
        return it;
    }

private:
    std::string_view rest_;
};
// 在逗号分隔的列表里找某个 token（大小写不敏感）。
//
// 不能直接 find("close")：大小写不对，且会误匹配子串（"xclose"）。
//   has_token("keep-alive, Close", "close")   -> true
//   has_token("xclose", "close")               -> false
[[nodiscard]] inline bool has_token(std::string_view list, std::string_view token) {
    if (token.empty()) return false;
    size_t pos = 0;
    while (pos <= list.size()) {
        size_t comma = list.find(',', pos);
        std::string_view item = list.substr(
            pos, comma == std::string_view::npos ? std::string_view::npos
                                                : comma - pos);
        if (iequals(trim(item), token)) return true;
        if (comma == std::string_view::npos) break;
        pos = comma + 1;
    }
    return false;
}

// Base64 编码（RFC 4648 标准字母表 + '=' 补位）。
// 用途：HTTP Basic 认证、WS 握手 key、SHA-1 摘要。
//
// 用 std::span<const unsigned char> 而不是 (ptr, len)：
// 长度和指针绑在一起，不会「传了 ptr 忘了 len」；调用点也更短。
[[nodiscard]] inline std::string base64_encode(std::span<const unsigned char> data) {
    static const char* table =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    const size_t len = data.size();
    // ((len + 2) / 3) * 4 在 len 接近 SIZE_MAX 时溢出；
    // 先算不溢出的除法，再加余数。
    size_t groups = len / 3;
    size_t rem = len % 3;
    size_t need = groups * 4 + (rem ? rem + 1 : 0);
    // groups * 4 本身也可能溢出（那种输入实际上不可能存在），
    // 但至少不要绕回成小数。
    if (need < groups) need = SIZE_MAX;   // 溢出保护
    out.reserve(need);
    size_t i = 0;
    while (i + 2 < len) {
        const auto b0 = static_cast<unsigned char>(data[i]);
        const auto b1 = static_cast<unsigned char>(data[i + 1]);
        const auto b2 = static_cast<unsigned char>(data[i + 2]);
        const unsigned v = (static_cast<unsigned>(b0) << 16) |
                           (static_cast<unsigned>(b1) << 8) |
                           static_cast<unsigned>(b2);
        out += table[(v >> 18) & 63];
        out += table[(v >> 12) & 63];
        out += table[(v >> 6) & 63];
        out += table[v & 63];
        i += 3;
    }
    if (i + 1 == len) {
        const unsigned v = static_cast<unsigned>(static_cast<unsigned char>(data[i])) << 16;
        out += table[(v >> 18) & 63];
        out += table[(v >> 12) & 63];
        out += "==";
    } else if (i + 2 == len) {
        const auto b0 = static_cast<unsigned char>(data[i]);
        const auto b1 = static_cast<unsigned char>(data[i + 1]);
        const unsigned v = (static_cast<unsigned>(b0) << 16) |
                           (static_cast<unsigned>(b1) << 8);
        out += table[(v >> 18) & 63];
        out += table[(v >> 12) & 63];
        out += table[(v >> 6) & 63];
        out += '=';
    }
    return out;
}

// char 缓冲区 -> span 的安全转换。
[[nodiscard]] inline std::span<const unsigned char> as_bytes(std::string_view s) noexcept {
    // 标准库没有 string_view -> span<unsigned char> 的直接转换，
    // 这里必须做一次 reinterpret_cast；span 只是视图，不拥有数据。
    return {reinterpret_cast<const unsigned char*>(s.data()), s.size()};
}

[[nodiscard]] inline std::string base64_encode(std::string_view s) {
    return base64_encode(as_bytes(s));
}

// ===========================================================================
// Cookie 值编码（RFC 6265 §4.1.1）
//
// cookie-octet 不允许控制字符、空格、双引号、逗号、分号、反斜杠、DEL。
// 不编码的话，值里的 ';' 会截断 cookie，而 CR / LF 会造成
// HTTP 响应头注入（res.cookie("a", "b\r\nX-Injected: evil")）。
//
// 编码方式：非 cookie-octet 的字节 -> %XX（两位大写十六进制）。
// ===========================================================================
inline void cookie_encode_into(std::string& out, std::string_view s) {
    static const char* kHex = "0123456789ABCDEF";
    // 按字节判断：char 是 signed 的，高位字节要转成 unsigned 才能和边界比较。
    for (char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        bool ok = (c == 0x21) ||                     // !
                  (c >= 0x23 && c <= 0x2B) ||        // # $ % & ' ( ) * +
                  (c >= 0x2D && c <= 0x3A) ||        // - . / 0-9 :
                  (c >= 0x3C && c <= 0x5B) ||        // < = > ? @ A-Z [
                  (c >= 0x5D && c <= 0x7E);           // ] ^ _ ` a-z { | } ~
        if (ok) {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += kHex[c >> 4];
            out += kHex[c & 0x0F];
        }
    }
}

// ===========================================================================
// Cookie 查找
// ===========================================================================
//
// 在 Cookie 请求头里找某个 cookie 的值。
//
//   Cookie: session=abc; theme=dark
//   find_cookie(header, "session", val)  ->  true, val == "abc"
//
// 必须按「name=value」整段匹配，不能简单 find(name) --
// 否则 find_cookie(header, "sess") 会匹配到 "session=abc"。
//
// 单独抽成函数：Req::cookie() 和 Req::has_cookie() 需要完全相同的匹配
// 规则，否则两者答案会不一致。
//
// 返回 true = 找到了（val 被填上）；false = 没找到（val 不动）。
// ===========================================================================
inline bool find_cookie(std::string_view cookie_header,
                        std::string_view name,
                        std::string_view& out_value) {
    size_t pos = 0;
    while (pos < cookie_header.size()) {
        // 找到下一个 ';' 的位置
        size_t semi = cookie_header.find(';', pos);
        if (semi == std::string_view::npos) semi = cookie_header.size();

        // 这一段是 "name=value"
        std::string_view pair = cookie_header.substr(pos, semi - pos);

        size_t eq = pair.find('=');
        if (eq != std::string_view::npos) {
            std::string_view key = trim(pair.substr(0, eq));
            if (key == name) {
                out_value = trim(pair.substr(eq + 1));
                return true;
            }
        }

        pos = semi + 1;
    }
    return false;
}

// 没有 cookie_encode / cookie_encode_name：它们只是 cookie_encode_into 的
// 包装（其中一个还只是纯别名），且全仓库无人调用。
// 需要编码时直接用 cookie_encode_into(out, s)。

// HTML 转义（防 XSS）写进 out：& < > " ' 分别转成实体。
inline void html_escape(std::string& out, std::string_view s) {
    for (char c : s) {
        switch (c) {
            case '&':  out += "&amp;";  break;
            case '<':  out += "&lt;";   break;
            case '>':  out += "&gt;";   break;
            case '"':  out += "&quot;"; break;
            case '\'': out += "&#39;";  break;
            default:   out += c;        break;
        }
    }
}

// HTML 转义（返回新字符串）
[[nodiscard]] inline std::string html_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 16);
    html_escape(out, s);
    return out;
}

// 解析布尔字面量（大小写不敏感）：true/false/1/0/yes/no/on/off，
// 无法解析返回 nullopt。
//
// 全 SDK 唯一的布尔字面量表（query 参数、路由参数、校验规则、env 都走这里）。
[[nodiscard]] inline std::optional<bool> parse_bool(std::string_view s) {
    if (s.empty()) return std::nullopt;
    // 布尔字面量最长 5 个字符（"false"），超长的直接不是布尔值
    char buf[8];
    if (s.size() >= sizeof(buf)) return std::nullopt;
    std::string_view lower = to_lower_into(s, buf);
    if (lower == "true" || lower == "1" || lower == "yes" || lower == "on")
        return true;
    if (lower == "false" || lower == "0" || lower == "no" || lower == "off")
        return false;
    return std::nullopt;
}

// ===========================================================================
// 数值解析
//
// 全 SDK 唯一的数值解析实现（query 参数、路由参数、校验规则、env 都走这里）。
//
// 关键约定：必须消费完整个字符串。
//   "12" -> 12；"12abc" / "" / " 12" -> 失败
// 否则拼错的参数会被静默解析成看似合理的结果，很难排查。
// ===========================================================================
namespace num {

// 整数解析（模板化，覆盖 int / long long / unsigned 等）。
//
//   parse_int<int>("42")     -> 42
//   parse_int<int>("42abc")  -> nullopt
//   parse_int<int>("-1")     -> -1（无符号类型会溢出，返回 nullopt）
template <typename T>
[[nodiscard]] inline std::optional<T> parse_int(std::string_view s) {
    if (s.empty()) return std::nullopt;
    T out{};
    auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
    // ec != {} 表示格式错误或溢出
    // ptr != end 表示有没消费完的尾巴
    if (ec != std::errc{} || ptr != s.data() + s.size()) return std::nullopt;
    return out;
}

// 浮点解析。
//
// 不用 std::from_chars：不少标准库实现不支持浮点的 from_chars。
// 改用 strtod + 严格检查。
[[nodiscard]] inline std::optional<double> parse_double(std::string_view s) {
    if (s.empty()) return std::nullopt;

    // strtod 会跳过前导空白，但 parse_int 用 from_chars（前导空白非法）--
    // 两边行为必须一致，这里先挡掉空白。
    if (std::isspace(static_cast<unsigned char>(s.front()))) return std::nullopt;

    // strtod 需要 '\0' 结尾，string_view 不保证，复制一份（数字串都很短）。
    std::string buf(s);
    errno = 0;
    char* end = nullptr;
    double d = std::strtod(buf.c_str(), &end);
    // 必须消费完整个字符串
    if (end != buf.c_str() + buf.size()) return std::nullopt;
    // 溢出（ERANGE）
    if (errno == ERANGE) return std::nullopt;
    // NaN / Inf 不算合法的参数值
    if (!std::isfinite(d)) return std::nullopt;
    return d;
}

// 解析端口号（1~65535），返回 nullopt 表示非法。
//
// 不用 atoi：atoi 溢出是 UB（[c.atol]/4），而端口来自用户提供的 URL，
// "http://host:99999999999999999999" 就能触发。
[[nodiscard]] inline std::optional<int> parse_port(std::string_view s) {
    if (s.empty()) return std::nullopt;
    // 不允许符号（+/-）：from_chars 对 unsigned 不接受 '-'，这里显式拒绝 '+'。
    if (s.front() == '+' || s.front() == '-') return std::nullopt;
    int v = 0;
    auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || ptr != s.data() + s.size()) return std::nullopt;
    if (v < 1 || v > 65535) return std::nullopt;
    return v;
}

}  // namespace num


}  // namespace detail


// ===========================================================================
// MoveOnlyFn -- 只可移动的类型擦除函数对象
//
// 不用 std::function：
//   1) std::function 要求可调用对象可拷贝，捕获 move-only 资源
//      （unique_ptr、socket、future）的 handler 根本存不进去。
//   2) std::function 的 SBO 上限是 16 字节，超过必然堆分配；
//      路由 handler 常捕获 {this, 对象指针, 配置} 轻松超过。
//
// MoveOnlyFn：
//   * 内联存储 48 字节（够装绝大多数 lambda），超过才堆分配
//   * 只可移动，不可拷贝，支持 move-only 捕获
//   * 与 std::function 的差异：不能放进需要拷贝的容器，
//     转移所有权用 std::move（RouteEntry / MwEntry 都是 move 进容器的）
// ===========================================================================
template <typename Sig>
class MoveOnlyFn;

template <typename R, typename... Args>
class MoveOnlyFn<R(Args...)> {
    // 内联存储区大小：48 字节（= 6 个指针）。
    // 典型 lambda 捕获 {this, obj_ptr, str_ptr} = 24 字节 -> 内联。
    static constexpr size_t kInlineSize = 48;
    static constexpr size_t kInlineAlign = alignof(std::max_align_t);

    // 类型擦除用的操作表
    struct Ops {
        R (*invoke)(void*, Args&&...);
        void (*destroy)(void*);
        // 把 impl 指向的对象 move 构造到 dst（仅内联存储用）
        void (*relocate)(void* src, void* dst);
    };

public:
    MoveOnlyFn() noexcept = default;
    MoveOnlyFn(std::nullptr_t) noexcept {}

    // 从可调用对象构造
    template <typename F>
        requires (!std::same_as<std::remove_cvref_t<F>, MoveOnlyFn>) &&
                  std::is_invocable_r_v<R, std::remove_cvref_t<F>&, Args...>
    MoveOnlyFn(F&& f) {
        using T = std::remove_cvref_t<F>;
        if constexpr (sizeof(T) <= kInlineSize &&
                      alignof(T) <= kInlineAlign) {
            // 内联：placement new，不分配堆
            auto* slot = new (storage_) T(std::forward<F>(f));
            ops_ = &InlineOps<T>::table;
            impl_ = slot;
            inlined_ = true;
        } else {
            // 堆：move-only 资源也能安全转移
            auto* heap = new T(std::forward<F>(f));
            ops_ = &HeapOps<T>::table;
            impl_ = heap;
            inlined_ = false;
        }
    }

    MoveOnlyFn(MoveOnlyFn&& other) noexcept { move_from(other); }

    MoveOnlyFn& operator=(MoveOnlyFn&& other) noexcept {
        if (this != &other) {
            reset();
            move_from(other);
        }
        return *this;
    }

    MoveOnlyFn(const MoveOnlyFn&) = delete;
    MoveOnlyFn& operator=(const MoveOnlyFn&) = delete;

    ~MoveOnlyFn() { reset(); }

    explicit operator bool() const noexcept { return ops_ != nullptr; }

    R operator()(Args... args) const {
        if (!ops_) {
            if constexpr (std::is_void_v<R>) {
                return;
            } else {
                return R{};
            }
        }
        return ops_->invoke(impl_, std::forward<Args>(args)...);
    }

    void reset() noexcept {
        if (ops_) {
            // 内联：do_destroy 调 ~T()；堆：do_destroy 调 delete。
            // 语义由各自的 Ops 决定。
            ops_->destroy(impl_);
            ops_ = nullptr;
            impl_ = nullptr;
            inlined_ = false;
        }
    }

private:
    template <typename T>
    struct InlineOps {
        static R do_invoke(void* p, Args&&... args) {
            return std::invoke(*static_cast<T*>(p),
                               std::forward<Args>(args)...);
        }
        static void do_destroy(void* p) {
            static_cast<T*>(p)->~T();
        }
        static void do_relocate(void* src, void* dst) {
            new (dst) T(std::move(*static_cast<T*>(src)));
        }
        static constexpr Ops table{&do_invoke, &do_destroy, &do_relocate};
    };

    template <typename T>
    struct HeapOps {
        static R do_invoke(void* p, Args&&... args) {
            return std::invoke(*static_cast<T*>(p),
                               std::forward<Args>(args)...);
        }
        static void do_destroy(void* p) {
            delete static_cast<T*>(p);
        }
        static void do_relocate(void*, void*) {
            // 堆存储：直接转移指针，不需要 relocate
        }
        static constexpr Ops table{&do_invoke, &do_destroy, &do_relocate};
    };

    void move_from(MoveOnlyFn& other) noexcept {
        ops_ = other.ops_;
        impl_ = other.impl_;
        inlined_ = other.inlined_;
        if (ops_ && inlined_) {
            // 内联：把对象 move 构造到自己的存储区。
            //
            // relocate 之后 impl_ 必须重新指向自己的 storage_：
            // 原来它指向 other.storage_，而源对象已经被 move 走。
            // 源对象的析构仍然要调用（moved-from 对象的析构必须合法）。
            other.ops_->relocate(other.impl_, storage_);
            other.ops_->destroy(other.impl_);
            impl_ = storage_;   // 关键：指向自己的存储区
            other.ops_ = nullptr;
            other.impl_ = nullptr;
            other.inlined_ = false;
        } else if (ops_) {
            // 堆：直接转移指针
            other.ops_ = nullptr;
            other.impl_ = nullptr;
            other.inlined_ = false;
        }
    }

    // --- 存储 ---
    alignas(kInlineAlign) unsigned char storage_[kInlineSize];
    const Ops* ops_ = nullptr;
    void* impl_ = nullptr;
    bool inlined_ = false;
};

// ===========================================================================
// 错误列表的公共实现
// ===========================================================================
//
// 「收集一批错误再统一报告」是配置校验 / 参数校验的通用模式，
// config::Config、config::Result、validate::Validator 共用这一份，
// 保证 ok() / error_count() / errors() / error_json() / error_text()
// 的行为一致。
//
//   class Config : public detail::ErrorList<ConfigError> { ... };
//
// 基类提供：ok() / error_count() / errors() / error_json() / error_text() /
//           first_message() / first_key() / clear_errors() / push_error()
//
// E 需要有 message、to_json() 以及「位置」字段（默认 key，
// ValidationError 用 field，差异由 ErrorTraits 处理）。
namespace detail {

// 错误类型的 traits —— 处理 key / field 的命名差异
template <typename E>
struct ErrorTraits {
    // 取「出错位置」的字段名（默认 key，ValidationError 用 field）
    [[nodiscard]] static const std::string& key_of(const E& e) noexcept {
        if constexpr (requires { e.key; }) {
            return e.key;
        } else {
            return e.field;
        }
    }
};

// 错误列表的公共实现
template <typename E>
class ErrorList {
public:
    // ---- 状态 ----

    // 没有错误。
    //
    // 派生类可以覆盖（比如 validate::Validator 需要在读之前先确保跑过）。
    [[nodiscard]] bool ok() const noexcept { return errors_.empty(); }
    [[nodiscard]] size_t error_count() const noexcept { return errors_.size(); }
    [[nodiscard]] const std::vector<E>& errors() const noexcept {
        return errors_;
    }

    // 第一条错误的消息（没有则空串）
    [[nodiscard]] std::string first_message() const {
        if (errors_.empty()) return {};
        return errors_.front().message;
    }

    // 第一条错误的位置（没有则空串）
    [[nodiscard]] std::string first_key() const {
        if (errors_.empty()) return {};
        return ErrorTraits<E>::key_of(errors_.front());
    }

    // ---- 输出 ----

    // 错误 JSON 数组：[{"key":"PORT","message":"..."}]
    //
    // 这是裸 JSON 数组，不是完整响应 -- 不要直接拿它填 res.fail()
    // （会双重编码）。用 res.fail(v.to_api_error()) 或 res.json_raw(v.error_json())。
    [[nodiscard]] std::string error_json() const {
        std::string out = "[";
        for (size_t i = 0; i < errors_.size(); ++i) {
            if (i) out += ",";
            out += errors_[i].to_json();
        }
        out += "]";
        return out;
    }

    // 错误文本（人读）："PORT: 缺少必填配置项; HOST: 不是合法的 IP"
    [[nodiscard]] std::string error_text() const {
        std::string out;
        for (size_t i = 0; i < errors_.size(); ++i) {
            if (i) out += "; ";
            out += ErrorTraits<E>::key_of(errors_[i]);
            out += ": ";
            out += errors_[i].message;
        }
        return out;
    }

    // ---- 修改 ----

    void clear_errors() { errors_.clear(); }

    void push_error(E e) { errors_.push_back(std::move(e)); }

protected:
    // mutable：get_* 是 const 的，但读取失败要能记录错误。
    // 注意：共享一个 const 实例并跨线程读取会构成数据竞争 --
    // 建议每个线程用自己的实例。
    mutable std::vector<E> errors_;
};

}  // namespace detail

}  // namespace mws



#endif // MWS_MOD_STR
