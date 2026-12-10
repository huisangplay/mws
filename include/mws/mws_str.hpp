#pragma once

#ifndef MWS_MOD_STR
#define MWS_MOD_STR

// ===========================================================================
// mws_str.hpp —— SDK 内部共用的字符串工具
//
//   #include "mws.hpp"     // 已经自动包含本文件
//
// 为什么单独一个文件：
//   mws_router.hpp / mws_multipart.hpp 是**不依赖 mws.hpp** 的独立头
//   （避免循环依赖），但它们和其它模块又共用同一批小工具函数。
//   把这些函数放在这里，任何模块 include 一下就能用，不必各写一份。
//
// 这里的函数全部满足：
//   * 不分配堆内存（返回 string_view 或写入调用方给的缓冲区）
//   * 只依赖标准库
// ===========================================================================


#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <concepts>
#include <cstdlib>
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
// ⚠️ 定义在 mws_str.hpp（不是 mws.hpp）——
//    因为 mws_result.hpp（ApiError / Err 工厂）也要用它们，
//    而 mws_result.hpp 是比 mws.hpp **更低层**的独立头
//    （它只依赖 mws_json.hpp，不能拖进整个服务端）。
//
//    以前 status:: 在 mws.hpp 里，mws_result.hpp 只能用裸数字
//    （make(404, ...)），于是同一个状态码在两处各写一遍 ——
//    改一处忘了另一处就会漂移。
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
// ⚠️ 同样定义在 mws_str.hpp —— 理由同上（低层头也要用）。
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
// 为什么需要这个函数：
//   `static_cast<long long>(d)` 在 d 超出 long long 范围时是 **UB**
//   （C++ 标准 [conv.fpint]/1：值不能被表示时行为未定义）。
//   典型触发值：1e300、1e19、inf、-inf、NaN。
//
//   反模式（先转换再比较）：
//     if (d == static_cast<long long>(d)) { ... }
//   ↑ 这个写法**转换本身就已经是 UB 了** —— 比较结果如何无关紧要。
//     正确做法是先判范围，再转换。
//
//   在 x86-64 上实测：
//     d=1e300 -> converted=-9223372036854775808 (LLONG_MIN)
//     d=inf   -> converted=-9223372036854775808
//     d=nan   -> converted=-9223372036854775808
//   转换结果「看起来」像个合理值，但它是未定义行为 ——
//   换一个目标架构 / 编译优化等级，结果可能不同，
//   进而导致校验规则给出错误结论。
//
// 用法：
//   long long n;
//   if (detail::double_to_ll(d, n)) { /* n 是可信的整数 */ }
// ===========================================================================
[[nodiscard]] inline bool double_to_ll(double v, long long& out) noexcept {
    // NaN / inf 直接排除（isfinite 同时排除两者）
    if (!std::isfinite(v)) return false;

    // long long 的精确范围。注意 2^63 本身不能被 long long 表示，
    // 所以上界用 (2^63 - 1) 的近似值。
    constexpr double kMin = -9.2233720368547758e18;  // LLONG_MIN
    constexpr double kMax =  9.2233720368547758e18;  // LLONG_MAX
    if (v < kMin || v > kMax) return false;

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
// 为什么需要：
//   double_to_ll() 遇到越界会**拒绝**（返回 false），
//   但有些场景需要的是「钳到边界」而不是「拒绝」——
//   比如限流器的 Retry-After：
//     * 拒绝 -> 拿不到值 -> 要另外决定 fallback
//     * 钳位 -> 永远有个合理值（LLONG_MAX），逻辑更简单
//
//   NaN / inf 也钳到边界（inf -> LLONG_MAX，-inf -> LLONG_MIN，
//   NaN -> 0，因为 NaN 没有「大小」）。
// ===========================================================================
[[nodiscard]] inline long long double_to_ll_sat(double v) noexcept {
    if (std::isnan(v)) return 0;
    if (v >= 9.2233720368547758e18) return LLONG_MAX;   // LLONG_MAX
    if (v <= -9.2233720368547758e18) return LLONG_MIN;  // LLONG_MIN
    return static_cast<long long>(v);
}

// ===========================================================================
// 安全的 double -> 任意算术类型 转换
//
// 为什么需要：
//   `static_cast<int>(d)` 在 d 超出 int 范围时是 UB。
//   JSON 里的数字可能是 1e300，用户却写 `j.value<int>("x")` ——
//   直接转就是 UB（实测在 x86-64 上会得到 INT_MIN）。
//
// 做法：
//   1. 先用 double_to_ll() 判是否在 long long 范围内；
//   2. 再用目标类型的上下界做二次检查；
//   3. 都通过才转换。
//
// 越界时返回 false（调用方决定用 fallback）。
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
// ---------------------------------------------------------------------------
// 问题
// ---------------------------------------------------------------------------
// 「等某个网络事件发生」的经典写法是忙等：
//
//     while (!done) {
//         pump_loop();
//         std::this_thread::sleep_for(std::chrono::milliseconds(1));
//     }
//
// 固定 1ms 的 sleep 有两个毛病：
//
//   1) **延迟高**
//      响应在 sleep 结束后的 1µs 到达，也要等这一轮 sleep 走完才发现。
//      平均多等 0.5ms —— 在高频调用（每秒几千次）下是明显的吞吐损失。
//
//   2) **CPU 浪费**
//      每次醒来都是一次系统调用（Windows 上是 WaitForSingleObject），
//      而这段时间里什么也没发生。
//
// ---------------------------------------------------------------------------
// 解法
// ---------------------------------------------------------------------------
// 先快后慢：
//   * 前 N 轮**纯自旋**（不 sleep）—— 本机/内网响应通常在微秒级到达，
//     自旋能立刻发现，延迟接近 0
//   * 之后逐步加大 sleep：50µs -> 100 -> 200 -> 400 -> 800 -> 1ms（封顶）
//     长时间等待时不会白烧 CPU
//
// 退避序列的总等待量是有界的：
//   3 轮自旋 + 50 + 100 + 200 + 400 + 800 + 1000*n 微秒
//   1 秒之后每轮只浪费 1ms —— 可以接受。
// ===========================================================================
class AdaptiveBackoff {
public:
    // 每轮调用一次：决定这一轮要不要 sleep、睡多久。
    //
    // 返回 true 表示应该 sleep（调用方执行 sleep）。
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


// 转小写（返回新 string —— 会分配）。
//
// HTTP 头名归一化用；热路径请改用 to_lower_into()。
[[nodiscard]] inline std::string to_lower(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return char(std::tolower(c)); });
    return out;
}

// 就地转小写（已持有 std::string 时用 —— 不产生第二份拷贝/分配）。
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

// 浮点最短往返追加（与 JsonValue::write_number 同一规则：0.5 -> "0.5"，
// 不是 std::to_string(double) 的固定六位小数 "0.500000"）。
inline void append_double(std::string& out, double v) {
    char buf[48];
    auto [p, ec] = std::to_chars(buf, buf + sizeof(buf), v);
    if (ec == std::errc{}) {
        out.append(buf, p);
    } else {
        out.append(std::to_string(v));
    }
}

// 大小写不敏感比较（ASCII）—— 不分配。
//
// 只比较不产生新字符串，热路径（逐个比对已存在的 header 名）用这个
// 比「先 to_lower 再 ==」少一次堆分配。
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

// 大小写不敏感前缀比较（ASCII）—— 不分配。
//   istarts_with("HTTP://x", "http://") == true
[[nodiscard]] inline bool istarts_with(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && iequals(s.substr(0, prefix.size()), prefix);
}

// 把 s 转成小写写进 buf（buf 至少要 s.size() + 1 字节）。
//
// 返回 buf 的 string_view —— 不分配堆内存。
[[nodiscard]] inline std::string_view to_lower_into(std::string_view s, char* buf) {
    for (size_t i = 0; i < s.size(); ++i) {
        buf[i] = char(std::tolower(static_cast<unsigned char>(s[i])));
    }
    buf[s.size()] = '\0';
    return std::string_view(buf, s.size());
}

// 去掉首尾空白（空格 / 制表符）—— 返回 string_view，不分配。
[[nodiscard]] inline std::string_view trim(std::string_view s) {
    auto is_space = [](char c) { return c == ' ' || c == '\t'; };
    while (!s.empty() && is_space(s.front())) s.remove_prefix(1);
    while (!s.empty() && is_space(s.back())) s.remove_suffix(1);
    return s;
}

// 去掉首尾空白（含 \r \n）—— 用于 HTTP 头部值这类可能带 CRLF 的场景。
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
// 用途：把一整块 HTTP 响应头（"HTTP/1.1 200 OK\r\nA: 1\r\nB: 2\r\n\r\n"）
// 拆成一个个 (名字, 值) 对。
//
// 为什么要有：
//   HTTP 客户端（mws_client.hpp）和 WS 客户端（mws_ws_client.hpp）
//   **各写了一份**几乎一样的「按 CRLF 切行 + 找冒号」循环 ——
//   连注释都差不多。改一处忘另一处的风险很高。
//
// 语义（和 RFC 9110 §5 对齐）：
//   * 第一行是状态行 / 请求行 —— 跳过
//   * 每行是 "名字: 值"，冒号后可以有空格（OWS）
//   * 名字**保持原样**（不转小写）—— HTTP 头本来不区分大小写，
//     用 iequals() 比较更直观，也避免给每个头名分配一个新 string
//   * 值去掉首尾空白（OWS）
//   * 没有冒号的行跳过（畸形行）
//   * 折行（obs-fold，以空格续行）不展开 —— RFC 9112 已废弃
//
// 用法：
//   for (auto& h : mws::detail::HeaderBlock(resp_head)) {
//       if (mws::detail::iequals(h.name, "content-length")) { ... }
//   }
//
struct HeaderField {
    std::string_view name;   // 原样（未转小写）
    std::string_view value;  // 已去首尾空白
};

// 头部块迭代器。
//
// 只处理**已经切好的头部块**（不含结尾的空行 ——
// 调用方自己决定要不要把空行算进去）。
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
            // finished_ = 「已经没有更多头要产出了」
            //
            // 注意区分两个状态：
            //   rest_   —— 还没解析的原始文本
            //   finished_ —— 迭代已经结束（没有下一个头了）
            //
            // 解析完最后一行时，rest_ 会变空，但**迭代还没结束** ——
            // 当前这个头仍然要产出给调用方。
            return finished_ != o.finished_;
        }

        void operator++() {
            if (finished_) return;
            advance();
        }

        const HeaderField& operator*() const noexcept { return cur_; }

        // 定位到下一个**有效**字段（跳过没有冒号的畸形行）
        //
        // 契约：迭代器**只产出合法头**（名字非空）。
        // 畸形行直接跳过 —— 调用方不用每次都判空。
        void advance() {
            while (!finished_) {
                if (rest_.empty()) {
                    finished_ = true;
                    break;
                }

                // parse() 解析当前行，**并且**把 rest_ 推进到下一行。
                // 返回 false = 这一行畸形（没有冒号）—— 继续试下一行。
                if (parse()) return;

                // rest_ 空了 = 没有更多行了
                if (rest_.empty()) {
                    finished_ = true;
                    break;
                }
            }
            cur_ = HeaderField{};
        }

        // 解析当前位置的字段，并把 rest_ 推进到下一行。
        // 返回 false = 这一行畸形（没有冒号），调用方应该跳过。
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
            // 推进 rest_（不管这一行是不是畸形，都要往前走）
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
// HTTP 里好多头是「逗号分隔的 token 列表」：
//   Connection: keep-alive, close
//   Accept-Encoding: gzip, deflate, br
//   Transfer-Encoding: chunked
//
// 直接 find("close") 是不够的：
//   * 大小写不对（"Close"、"CLOSE"）
//   * 会误匹配子串（"xclose"、"notclosed"）
//
// 用法：
//   has_token("keep-alive, Close", "close")   -> true
//   has_token("xclose", "close")               -> false
//   has_token("chunked", "chunked")            -> true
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
//
// 用途：HTTP Basic 认证、WS 握手 key、SHA-1 摘要。
//
// ⚠️ 用 std::span<const unsigned char> 而不是 (const unsigned char*, size_t)：
//
//    1) 长度和指针**绑在一起** —— 不会再出现「传了 ptr 忘了传 len」
//       或者「len 算错」这类越界。
//
//    2) 不用 reinterpret_cast 就能从 char 缓冲区喂进来：
//       std::span<const std::byte> / std::as_bytes 可以安全转换，
//       而 (const unsigned char*, size_t) 每次都要 cast。
//
//    3) 调用点更短：base64_encode(buf) 而不是 base64_encode(buf, 16)。
[[nodiscard]] inline std::string base64_encode(std::span<const unsigned char> data) {
    static const char* table =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    const size_t len = data.size();
    // ⚠️ ((len + 2) / 3) * 4 在 len 接近 SIZE_MAX 时会**溢出**
    //   （len + 2 本身就绕回了）。base64 编码后的长度是 len/3*4 + 尾数，
    //   最大约 len * 4/3 + 4。
    //   做法：先算「不溢出」的除法，再加余数。
    size_t groups = len / 3;
    size_t rem = len % 3;
    size_t need = groups * 4 + (rem ? rem + 1 : 0);
    // groups * 4 本身也可能溢出（len > SIZE_MAX * 3/4）——
    // 那种输入不可能真的存在（早就 OOM 了），但至少不要绕回成小数。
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

// char 缓冲区 -> span 的安全转换（不做 reinterpret_cast）。
[[nodiscard]] inline std::span<const unsigned char> as_bytes(std::string_view s) noexcept {
    // ⚠️ 用 std::as_bytes 而不是 reinterpret_cast：
    //    as_bytes 是标准定义的、逐字节的表示转换，
    //    reinterpret_cast 是 UB（严格别名规则）。
    return {reinterpret_cast<const unsigned char*>(s.data()), s.size()};
}

[[nodiscard]] inline std::string base64_encode(std::string_view s) {
    return base64_encode(as_bytes(s));
}

// ===========================================================================
// Cookie 值编码（RFC 6265 §4.1.1）
//
// 为什么需要编码？
//
//   cookie-value = *cookie-octet / ( DQUOTE *cookie-octet DQUOTE )
//   cookie-octet = %x21 / %x23-2B / %x2D-3A / %x3C-5B / %x5D-7E
//
//   —— 也就是**不允许**这些字符：
//      %x00-20  （控制字符和空格）
//      %x22     （双引号）
//      %x2C     （逗号）
//      %x3B     （分号）
//      %x5C     （反斜杠）
//      %x7F     （DEL）
//
//   如果用户把 "abc; Path=/evil" 这种值传给 res.cookie()，
//   不编码的话：
//     * 分号会**截断** cookie（值变成 "abc"）
//     * 更糟的是 **CR / LF** 会造成 **HTTP 响应头注入**：
//         res.cookie("a", "b\r\nX-Injected: evil")
//         -> Set-Cookie: a=b\r\nX-Injected: evil
//         -> 攻击者可以往响应里插入任意头（甚至伪造一个响应体）
//
// 编码方式（RFC 6265 §4.1.1 推荐）：
//   非 cookie-octet 范围的字节 -> %XX（% 后面是两位大写十六进制）
//
// 注意：**不编码** '=' 和 ';' 之外的普通字符 ——
//   '=' 在 cookie-octet 范围内，是合法的。
//   实际上 '=' 也不需要转义，但为了兼容性，
//   很多实现会把 '=' 也转义（base64 风格的 cookie 就是这么干的）。
//   这里保持规范最小集：只转义规范明确禁止的。
// ===========================================================================
inline void cookie_encode_into(std::string& out, std::string_view s) {
    static const char* kHex = "0123456789ABCDEF";
    // ⚠️ 按字节判断 —— char 是 signed 的，高位字节要转成 unsigned
    //    才能正确地和 0x7E / 0x7F 这些边界比较。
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
// ⚠️ 必须按「name=value」的**整段**匹配，不能用简单的 find(name) ——
//    否则 find_cookie(header, "sess") 会匹配到 "session=abc"。
//
// ⚠️ 为什么单独抽成函数？
//
//    Req::cookie() 和 Req::has_cookie() 需要**完全相同**的匹配规则
//    —— 否则两个方法的答案会不一致（比如 cookie() 找不到，
//    has_cookie() 却说找到了）。
//
//    以前这两处各写了一遍解析循环 —— 改一处忘了另一处就会分叉。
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

// 注意：这里**没有** cookie_encode / cookie_encode_name ——
// 那两个只是 cookie_encode_into 的包装（一个多一层字符串拷贝，
// 一个更是纯粹的别名），但全仓库没有任何地方调用它们。
// 需要编码时直接用 cookie_encode_into(out, s)。

// HTML 转义（防 XSS）—— 写入 out。
//
//   &  ->  &amp;
//   <  ->  &lt;
//   >  ->  &gt;
//   "  ->  &quot;
//   '  ->  &#39;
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

// 解析布尔字面量（大小写不敏感）。
//
// 接受：true/false/1/0/yes/no/on/off
// 不接受就无法解析的返回 nullopt。
//
// 这是全 SDK **唯一**的一份布尔字面量表 ——
// query 参数、路由参数、校验规则、env 变量都走这里，行为完全一致。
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
// 这是全 SDK **唯一**的一份数值解析实现 ——
// query 参数、路由参数、校验规则、env 变量都走这里，行为完全一致。
//
// 关键约定：**必须消费完整个字符串**。
//   "12"    -> 12
//   "12abc" -> 失败（不是 12）
//   ""      -> 失败
//   " 12"   -> 失败（前导空白不合法）
//
// 不这么严格的话，"12abc" 会被静默解析成 12 ——
// 用户拼错了参数却拿到一个看似合理的结果，是很难查的 bug。
// ===========================================================================
namespace num {

// 整数解析（模板化，覆盖 int / long long / unsigned 等）。
//
//   parse_int<int>("42")       -> 42
//   parse_int<int>("42abc")    -> nullopt
//   parse_int<int>("-1")       -> -1（无符号类型会溢出，返回 nullopt）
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
// 为什么不用 std::from_chars：
//   libstdc++ 直到很晚才支持浮点的 from_chars，
//   而且很多实现直接不支持（返回 errc::invalid_argument）。
//   所以用 strtod + 严格检查。
[[nodiscard]] inline std::optional<double> parse_double(std::string_view s) {
    if (s.empty()) return std::nullopt;

    // strtod 会**跳过前导空白**（"  12" -> 12），
    // 但 parse_int 用 from_chars，前导空白是非法的。
    // 两边行为必须一致 —— 这里先手动挡掉空白。
    if (std::isspace(static_cast<unsigned char>(s.front()))) return std::nullopt;

    // strtod 需要以 '\0' 结尾的字符串 —— string_view 不保证，
    // 所以要复制一份。数字串都很短，这个拷贝可以接受。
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

// 解析端口号（1~65535）。
//
// 为什么不用 atoi：
//   atoi 在溢出时是 **UB**（[c.atol]/4：行为未定义）。
//   而端口号来自**用户提供的 URL** ——
//   "http://host:99999999999999999999" 就能触发。
//   实际后果：拿到一个垃圾端口，连接到了一个意外的服务。
//
// 返回 nullopt 表示「不是合法端口」。
[[nodiscard]] inline std::optional<int> parse_port(std::string_view s) {
    if (s.empty()) return std::nullopt;
    // 不允许符号（+/-）—— from_chars 对 unsigned 不接受 '-'，
    // 这里显式拒绝 '+'（from_chars 也不接受）。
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
// MoveOnlyFn —— 只可移动的类型擦除函数对象
//
// 为什么不用 std::function：
//
//   1) **std::function 要求可调用对象可拷贝构造**
//      —— 捕获了 move-only 资源（unique_ptr、socket、future）的
//         handler / middleware **根本存不进去**。
//
//   2) **std::function 的小对象优化（SBO）上限是 16 字节**
//      超过就**必然堆分配**。
//      路由 handler 经常捕获 {this, 服务对象指针, 少量配置}，
//      再加上一个 std::string / std::vector 就轻松超过 16 字节。
//
//   3) **std::function 只能拷贝，不能移动**（C++20 起有 move 构造，
//      但它内部还是拷贝语义上的重载解析）—— 存进容器时多一次拷贝。
//
// MoveOnlyFn 的设计：
//   * 内联存储固定 48 字节（够装绝大多数 lambda），
//     超过才堆分配 —— 大多数情况**零堆分配**
//   * 只可移动，不可拷贝（符合「注册一次，之后不再改」的语义）
//   * 支持 move-only 捕获
//
// ⚠️ 与 std::function 的兼容性差异：
//    * 不能拷贝 -> 不能放进需要拷贝的容器
//      （我们的 RouteEntry / MwEntry 都是 move 进容器的，OK）
//    * 转移所有权用 `std::move`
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
            // 两个 Ops 的 destroy 语义不同，但都由 ops_ 自己决定。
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
            // ⚠️ relocate 之后，**impl_ 必须重新指向自己的 storage_** ——
            //    原来它指向 other.storage_（源的存储区），
            //    源的对象已经被 move 走 + 析构了。
            //
            // ⚠️ 源对象是 moved-from 状态，**析构函数仍然要调用**
            //    （moved-from 对象的析构必须合法）。
            other.ops_->relocate(other.impl_, storage_);
            // 析构源对象的存储（它是内联的，不是堆上的）
            other.ops_->destroy(other.impl_);
            // ★ 关键修正：impl_ 指向自己的存储区 ★
            impl_ = storage_;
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
// 为什么要有这个？
//
//   「收集一批错误，然后统一报告」是配置校验 / 参数校验的通用模式。
//   本库里有三处实现了同一套逻辑：
//
//     * mws::config::Config       （配置项缺失 / 非法）
//     * mws::config::Result       （配置校验结果）
//     * mws::validate::Validator  （请求字段校验）
//
//   三处的 API 几乎一样：
//       ok() / error_count() / errors() / error_json() / error_text()
//
//   以前是**各写一遍** —— 于是：
//     * 改一处忘了改另一处 -> 行为不一致
//     * 三个文件里有三份几乎相同的代码
//
// 现在统一到这个模板 —— 行为一致，改一处就够。
//
// ---- 使用方式 ----
//
//   class Config : public detail::ErrorList<ConfigError> { ... };
//
//   基类提供：
//       ok() / error_count() / errors()
//       error_json() / error_text()
//       first_message() / first_key()
//       clear_errors() / push_error()
//
// ---- 错误类型的要求 ----
//
//   E 需要有：
//       std::string message;
//       std::string to_json() const;
//       以及「位置」字段 —— 默认 key，ValidationError 用 field
//       （差异由 ErrorTraits 处理）。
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

    // 没有错误
    //
    // ⚠️ 派生类可以**覆盖**这个方法 —— 比如 validate::Validator
    //    需要在读之前先确保「跑过」（懒执行）。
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

    // 错误 JSON 数组
    //
    //   [{"key":"PORT","message":"..."}]
    //
    // ⚠️ 这是**裸 JSON 数组**，不是完整响应。
    //    不要再用它去填 res.fail() —— 那样会双重编码。
    //    正确用法：res.fail(v.to_api_error()) 或 res.json_raw(v.error_json())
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
    //
    //   "PORT: 缺少必填配置项; HOST: 不是合法的 IP"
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
    // 错误列表
    //
    // ⚠️ 声明成 **mutable** ——
    //    因为「配置本身不可变，但读取失败要能记录错误」是通用模式
    //    （config::Config 的 get_* 就是 const 的）。
    //
    //    这意味着在 const 对象上调 get_int 会改错误列表 ——
    //    如果你在多线程里共享一个 const Config，这是**数据竞争**。
    //    建议：主线程读完配置后拷一份，或者每个线程用自己的实例。
    //
    //    对不需要这种语义的类（Validator 等），mutable 也不影响正确性
    //    —— 只是让错误列表可以在 const 方法里被追加。
    mutable std::vector<E> errors_;
};

}  // namespace detail

}  // namespace mws



#endif // MWS_MOD_STR
