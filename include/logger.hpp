#pragma once

#ifndef MWS_MOD_LOGGER
#define MWS_MOD_LOGGER
// ===========================================================================
// logger.hpp —— header-only C++20 日志库（基于 std::format）
//
//   lg::init("logs/app.log");   // 控制台 + 文件（默认 5MB x 3 滚动）
//   LOG_INFO("hello {}", "world");
//
// 等级 trace/debug/info/warn/error/critical/off；sink 支持控制台（彩色）、
// stderr、文件（按大小/按天/按小时滚动），每个 sink 可单独过滤等级；
// pattern 可配置；宏自动带上 __FILE__ / __LINE__ / __func__。
// ===========================================================================

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <source_location>
#include <string>
#include <string_view>
#include <stop_token>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
// 只在需要时引入 windows.h，并且尽量减少它对用户命名空间的污染。
//   WIN32_LEAN_AND_MEAN  去掉一堆不需要的子系统（WinSock、RPC 等）
//   NOMINMAX             不要 min/max 宏（否则 std::min/std::max 会挂掉）
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <io.h>
#else
#  include <unistd.h>
#endif

namespace lg {

// ---------------------------------------------------------------------------
// 日志等级
// ---------------------------------------------------------------------------
enum class level : int { trace = 0, debug, info, warn, error, critical, off };

namespace detail {
inline constexpr std::string_view level_names[] = {
    "trace", "debug", "info", "warn", "error", "critical", "off"};
inline constexpr std::string_view level_short_names[] = {"T", "D", "I", "W", "E", "C", "O"};
}  // namespace detail

inline std::string_view to_string(level lv) noexcept {
    // to_underlying 保留 level 的精确底层类型，再转 size_t 作下标。
    auto i = static_cast<std::size_t>(std::to_underlying(lv));
    return i < 7 ? detail::level_names[i] : std::string_view{"?"};
}

inline std::string_view to_short_string(level lv) noexcept {
    auto i = static_cast<std::size_t>(std::to_underlying(lv));
    return i < 7 ? detail::level_short_names[i] : std::string_view{"?"};
}

// 解析等级名（不区分大小写，接受全名或首字母）；失败返回 nullopt
inline std::optional<level> try_level_from_string(std::string_view s) {
    if (s.empty()) return std::nullopt;
    std::string lower;
    lower.reserve(s.size());
    for (char c : s) lower += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

    for (int i = 0; i < 7; ++i) {
        if (lower == detail::level_names[i]) return static_cast<level>(i);
    }
    for (int i = 0; i < 7; ++i) {
        if (lower.size() == 1 && lower[0] == std::tolower(static_cast<unsigned char>(
                                    detail::level_short_names[i][0])))
            return static_cast<level>(i);
    }
    return std::nullopt;
}

inline level level_from_string(std::string_view s, level fallback = level::info) {
    auto v = try_level_from_string(s);
    return v ? *v : fallback;
}

// ---------------------------------------------------------------------------
// 源码位置（宏会自动填充）
// ---------------------------------------------------------------------------

// 不拥有内存的视图：异步模式下消息会排队，loc 引用的内存必须活到队列排空。
// LOG_* 宏用静态存储期的 __FILE__ / __func__ 填充，永远安全。
using source_loc = std::source_location;

// 取短函数名：function_name() 返回完整签名，日志只要 "f" / "Foo::bar" /
// "f<int>"，截到第一个 '(' 之前。
[[nodiscard]] inline std::string_view short_function_name(std::string_view full) noexcept {
    auto paren = full.find('(');
    if (paren == std::string_view::npos) return full;
    // 回退到 "void " 之前（去掉返回类型）
    auto sp = full.rfind(' ', paren);
    if (sp == std::string_view::npos || sp + 1 >= paren) return full.substr(0, paren);
    return full.substr(sp + 1, paren - sp - 1);
}

// 默认输出格式：时间 [等级] [logger 名] 消息
inline constexpr std::string_view default_pattern =
    "[%Y-%m-%d %H:%M:%S.%e] [%^%-5l%$] [%n] %v";

// 文件轮转策略
enum class rotate_policy {
    size,    // 按大小滚动：a.log / a.log.1 / a.log.2
    daily,   // 按天滚动：a.log / a.log.2026-10-27
    hourly,  // 按小时滚动：a.log / a.log.2026-10-27.14
};

// ---------------------------------------------------------------------------
// detail：时间、pattern 解析与格式化等内部工具
// ---------------------------------------------------------------------------
namespace detail {

struct time_fields {
    int year, mon, day, hour, min, sec, ms;
};

// 时间戳是否有效：year == 0 是"无效"哨兵（合法年份不会是 0），
// 比额外的 bool 字段更省空间。
inline bool time_valid(const time_fields& t) noexcept { return t.year != 0; }

// localtime 不便宜（读时区、夏令时），而高频日志大量落在同一秒内，
// 所以按秒缓存结果。
//
// 缓存必须是命名空间作用域的 inline thread_local：函数内的
// static thread_local 每次调用都要过一遍初始化守卫，反而更慢。
struct time_cache {
    // -1 哨兵：合法时间戳不会是 -1
    std::time_t sec = static_cast<std::time_t>(-1);
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
};
inline thread_local time_cache g_time_cache;

inline time_fields now_fields() {
    using namespace std::chrono;
    auto tp = system_clock::now();
    auto tt = system_clock::to_time_t(tp);
    auto ms = duration_cast<milliseconds>(tp.time_since_epoch()).count() % 1000;

    time_cache& c = g_time_cache;
    if (tt != c.sec) {
        std::tm tm{};
#ifdef _WIN32
        localtime_s(&tm, &tt);
#else
        localtime_r(&tt, &tm);
#endif
        c.y = tm.tm_year + 1900;
        c.mo = tm.tm_mon + 1;
        c.d = tm.tm_mday;
        c.h = tm.tm_hour;
        c.mi = tm.tm_min;
        c.s = tm.tm_sec;
        c.sec = tt;
    }
    return {c.y, c.mo, c.d, c.h, c.mi, c.s, static_cast<int>(ms)};
}

inline std::string_view basename(std::string_view path) {
    auto pos = path.find_last_of("/\\");
    return pos == std::string_view::npos ? path : path.substr(pos + 1);
}

// Windows MAX_PATH = 260：超长路径要加 "\\?\" 前缀才能被 Win32 API 接受
// （必须是绝对路径、不含 ".."）。只在确实超长时才加，避免改变路径语义。
inline std::string apply_long_path_prefix(std::string_view path) {
#ifdef _WIN32
    constexpr std::size_t kMaxPath = 260;
    if (path.size() < kMaxPath) return std::string(path);
    if (path.rfind("\\\\?\\", 0) == 0) return std::string(path);   // 已经加过了

    std::error_code ec;
    auto abs = std::filesystem::absolute(std::filesystem::path(path), ec);
    if (ec) return std::string(path);
    std::string s = abs.string();
    if (s.rfind("\\\\?\\", 0) == 0) return s;
    // "\\?\C:\..." —— 去掉路径分隔符的归一化由 absolute 完成
    return "\\\\?\\" + s;
#else
    (void)path;
    return std::string(path);
#endif
}

inline void ensure_parent_dir(std::string_view path) {
    std::filesystem::path p(path);
    if (!p.has_parent_path()) return;
    std::error_code ec;
    // 超长路径同样需要 "\\?\" 前缀，否则 create_directories 也会失败
    std::filesystem::create_directories(
        std::filesystem::path(apply_long_path_prefix(p.parent_path().string())), ec);
}

// 生成不与已有文件冲突的归档名（a.log.TAG -> a.log.TAG.1 -> ...）：
// 进程重启跨越同一周期时，直接 rename 会覆盖旧归档丢掉数据。
inline std::string unique_archive_name(std::string_view path, std::string_view tag) {
    std::string candidate = std::string(path) + "." + std::string(tag);
    // 存在性检查也要用长路径形式，否则超长路径下永远认为"不存在"
    if (!std::filesystem::exists(
            std::filesystem::path(apply_long_path_prefix(candidate))))
        return candidate;
    for (int i = 1; i <= 1000; ++i) {
        candidate = std::string(path) + "." + std::string(tag) + "." + std::to_string(i);
        if (!std::filesystem::exists(
                std::filesystem::path(apply_long_path_prefix(candidate))))
            return candidate;
    }
    return candidate;  // 兜底：极端情况下返回带序号的最后一个
}

inline bool stdout_is_tty() noexcept {
#ifdef _WIN32
    return ::_isatty(::_fileno(stdout)) != 0;
#else
    return ::isatty(::fileno(stdout)) != 0;
#endif
}

inline bool stderr_is_tty() noexcept {
#ifdef _WIN32
    return ::_isatty(::_fileno(stderr)) != 0;
#else
    return ::isatty(::fileno(stderr)) != 0;
#endif
}

// 当前系统错误码。
//
// 必须在失败的那一行之后立刻调用：GetLastError()/errno 是「最后一次失败」
// 的残留值，中间任何系统调用（fprintf、分配、文件操作）都可能覆盖它。
inline unsigned long last_os_error() noexcept {
#ifdef _WIN32
    return ::GetLastError();
#else
    return static_cast<unsigned long>(errno);
#endif
}

inline const char* ansi_color(level lv) noexcept {
    switch (lv) {
        case level::trace:    return "\x1b[90m";    // 灰
        case level::debug:    return "\x1b[36m";    // 青
        case level::info:     return "\x1b[32m";    // 绿
        case level::warn:     return "\x1b[33m";    // 黄
        case level::error:    return "\x1b[31m";    // 红
        case level::critical: return "\x1b[1;31m";  // 粗红
        default:              return "";
    }
}

// 把整行（含换行）拼好后一次 fwrite 写出：FILE* 的内部锁只保护单次调用，
// 分两次写会让并发输出交错。常见行（< 512 字节）走栈上缓冲，零堆分配。
inline void write_line(std::FILE* f, std::string_view msg) {
    constexpr std::size_t kStackBuf = 512;

    if (msg.size() < kStackBuf) {
        // 快路径：栈上拼好，一次 fwrite
        char buf[kStackBuf];
        std::memcpy(buf, msg.data(), msg.size());
        buf[msg.size()] = '\n';
        const std::size_t total = msg.size() + 1;
        std::size_t off = 0;
        while (off < total) {
            std::size_t n = std::fwrite(buf + off, 1, total - off, f);
            if (n == 0) break;   // 写不动了，放弃剩下的
            off += n;
        }
        return;
    }

    // 慢路径：超长行拼到堆上，同样一次写出
    std::string line;
    line.reserve(msg.size() + 1);
    line += msg;
    line += '\n';
    std::size_t off = 0;
    while (off < line.size()) {
        std::size_t n = std::fwrite(line.data() + off, 1, line.size() - off, f);
        if (n == 0) break;
        off += n;
    }
}

#ifdef _WIN32
// 开启 Windows 控制台的虚拟终端序列支持，才能显示 ANSI 颜色
inline void enable_vt(DWORD handle_id) noexcept {
    HANDLE h = GetStdHandle(handle_id);
    DWORD mode = 0;
    if (GetConsoleMode(h, &mode))
        SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
}
#endif

// pattern 中一个片段
enum class tok : unsigned char {
    text, year, month, day, hour, minute, second, msec, time_full,
    lvl_name, lvl_short, name, msg, file, line, func, thread,
    color_begin, color_end
};

struct segment {
    tok kind;
    std::string text;   // 仅 text 使用
    bool left_pad = false;
    int width = 0;
};

// 支持的占位符：
//   %Y %m %d %H %M %S %e(毫秒) %T(HH:MM:SS)  时间
//   %l 等级名  %L 等级首字母
//   %n logger 名  %v 消息
//   %s 源文件名  %! 行号  %f 函数名  %t 线程 id
//   %^ ... %$ 彩色区间   %% 百分号
//   额外支持宽度/左对齐，例如 %-5l、%10v
inline std::vector<segment> parse_pattern(std::string_view p) {
    std::vector<segment> out;
    std::string lit;

    auto flush_lit = [&] {
        if (!lit.empty()) {
            out.push_back({tok::text, std::move(lit), false, 0});
            lit.clear();
        }
    };

    for (std::size_t i = 0; i < p.size(); ++i) {
        if (p[i] != '%') {
            lit += p[i];
            continue;
        }
        if (++i >= p.size()) {  // 结尾孤立的 %
            lit += '%';
            break;
        }
        bool left = false;
        int width = 0;
        std::size_t width_begin = i;  // 宽度文本（含可选的 -）的起始位置
        if (p[i] == '-') {
            left = true;
            if (++i >= p.size()) {
                // 结尾孤立的 "%-"：保留为字面量，与孤立 "%" 的行为一致。
                lit += "%-";
                break;
            }
        }
        // 宽度封顶 kMaxWidth：防止有符号溢出（UB）和巨额分配，
        // 超出部分直接忽略，不报错。
        constexpr int kMaxWidth = 4096;
        while (i < p.size() && p[i] >= '0' && p[i] <= '9') {
            if (width <= kMaxWidth) width = width * 10 + (p[i] - '0');
            ++i;
        }
        if (width > kMaxWidth) width = kMaxWidth;
        if (i >= p.size()) {
            // "abc%5"：宽度修饰吞到结尾，同样保留为字面量。
            lit += '%';
            lit.append(p.substr(width_begin, i - width_begin));
            break;
        }

        tok k;
        switch (p[i]) {
            case 'Y': k = tok::year;       break;
            case 'm': k = tok::month;      break;
            case 'd': k = tok::day;        break;
            case 'H': k = tok::hour;       break;
            case 'M': k = tok::minute;     break;
            case 'S': k = tok::second;     break;
            case 'e': k = tok::msec;       break;
            case 'T': k = tok::time_full;  break;
            case 'l': k = tok::lvl_name;   break;
            case 'L': k = tok::lvl_short;  break;
            case 'n': k = tok::name;       break;
            case 'v': k = tok::msg;        break;
            case 's': k = tok::file;       break;
            case '!': k = tok::line;       break;
            case 'f': k = tok::func;       break;
            case 't': k = tok::thread;     break;
            case '^': k = tok::color_begin; break;
            case '$': k = tok::color_end;  break;
            case '%': lit += '%'; continue;
            default:
                // 未知占位符原样保留（含宽度修饰）："%5Q" 输出 "%5Q"，
                // 静默丢失比明显错误更难排查。
                lit += '%';
                lit.append(p.substr(width_begin, i - width_begin));
                lit += p[i];
                continue;
        }
        flush_lit();
        out.push_back({k, {}, left, width});
    }
    flush_lit();
    return out;
}

inline void append_padded(std::string& out, std::string_view s, bool left, int width) {
    if (width <= 0 || static_cast<int>(s.size()) >= width) {
        out += s;
        return;
    }
    auto pad = static_cast<std::size_t>(width) - s.size();
    if (left) {
        out += s;
        out.append(pad, ' ');
    } else {
        out.append(pad, ' ');
        out += s;
    }
}

// 定长整数写入（不依赖 locale / snprintf）
inline void append_number(std::string& out, long long v, int min_width, char fill = '0') {
    char buf[24];
    int n = 0;
    bool neg = v < 0;
    unsigned long long uv = neg ? 0ull - static_cast<unsigned long long>(v)
                                : static_cast<unsigned long long>(v);
    do {
        buf[n++] = static_cast<char>('0' + uv % 10);
        uv /= 10;
    } while (uv != 0);
    int total = n + (neg ? 1 : 0);
    if (total < min_width) out.append(static_cast<std::size_t>(min_width - total), fill);
    if (neg) out += '-';
    while (n > 0) out += buf[--n];
}

inline void append_two(std::string& out, int v) { append_number(out, v, 2); }

// 线程编号：每线程一个递增的小整数（1, 2, 3...），比 hash<thread::id>
// 更短且恒为正。仅在同一进程内稳定。
inline unsigned long thread_number() {
    thread_local unsigned long n = 0;
    static std::atomic<unsigned long> counter{0};
    if (n == 0) n = counter.fetch_add(1, std::memory_order_relaxed) + 1;
    return n;
}

// 把 pattern 渲染结果写入 out（先 clear()，只当 scratch 用）。
// 用调用方复用的缓冲而不是返回新 string，是为了在热路径上避免堆分配。
inline void format_pattern_into(std::string& out, const std::vector<segment>& segs,
                                const time_fields& t, level lv,
                                std::string_view name, std::string_view file,
                                int line, std::string_view func,
                                std::string_view msg, bool color) {
    out.clear();
    // 只按需预留：reserve 太多会把本可走 SSO 的短消息变成一次堆分配。
    const std::size_t want = msg.size() + 64;
    if (out.capacity() < want) out.reserve(want);

    // 总长度上限：多个宽占位符叠加仍可能拼出巨大字符串，截断好过吃光内存。
    constexpr std::size_t kMaxLine = 1u << 20;  // 1MB
    auto full = [&] { return out.size() >= kMaxLine; };

    for (const auto& s : segs) {
        if (full()) break;
        switch (s.kind) {
            case tok::text: out += s.text; break;
            case tok::year:   append_number(out, t.year, 4); break;
            case tok::month:  append_two(out, t.mon); break;
            case tok::day:    append_two(out, t.day); break;
            case tok::hour:   append_two(out, t.hour); break;
            case tok::minute: append_two(out, t.min); break;
            case tok::second: append_two(out, t.sec); break;
            case tok::msec:   append_number(out, t.ms, 3); break;
            case tok::time_full:
                append_two(out, t.hour);
                out += ':';
                append_two(out, t.min);
                out += ':';
                append_two(out, t.sec);
                break;
            case tok::lvl_name:  append_padded(out, to_string(lv), s.left_pad, s.width); break;
            case tok::lvl_short: append_padded(out, to_short_string(lv), s.left_pad, s.width); break;
            case tok::name:      append_padded(out, name, s.left_pad, s.width); break;
            case tok::msg:       append_padded(out, msg, s.left_pad, s.width); break;
            case tok::file:      append_padded(out, file, s.left_pad, s.width); break;
            // 行号 <= 0 表示没有源码位置：用 "-" 占位（与 file 的占位一致），
            // 宽度语义与其他占位符相同。
            case tok::line:
                if (line <= 0) {
                    append_padded(out, "-", s.left_pad, s.width);
                } else if (s.width > 0) {
                    std::string num;
                    append_number(num, line, 0);
                    append_padded(out, num, s.left_pad, s.width);
                } else {
                    append_number(out, line, 0);
                }
                break;
            case tok::func:      append_padded(out, func, s.left_pad, s.width); break;
            case tok::thread:
                append_number(out, static_cast<long long>(thread_number()), 0);
                break;
            case tok::color_begin: if (color) out += ansi_color(lv); break;
            case tok::color_end:   if (color) out += "\x1b[0m"; break;
        }
    }
}

// 便利包装：返回一个新字符串。
// 热路径请用 format_pattern_into() 往复用的缓冲里写。
inline std::string format_pattern(const std::vector<segment>& segs,
                                  const time_fields& t, level lv,
                                  std::string_view name, std::string_view file,
                                  int line, std::string_view func,
                                  std::string_view msg, bool color) {
    std::string out;
    format_pattern_into(out, segs, t, lv, name, file, line, func, msg, color);
    return out;
}

// 全局只读字符串，避免每条日志重复构造
inline const std::string& dash() {
    static const std::string s = "-";
    return s;
}

}  // namespace detail

// 公开接口：把可能超长的路径转成 Windows 可用的形式。
//
// 用户自己用 std::filesystem 检查超长路径下的文件时也会遇到同样的限制
// （Windows 的 MAX_PATH = 260），所以这个函数是公开的：
//
//   std::ifstream in(lg::long_path("C:/very/long/.../app.log"), std::ios::binary);
//   bool ok = std::filesystem::exists(std::filesystem::path(lg::long_path(p)));
//
// 非 Windows 平台原样返回。
inline std::string long_path(std::string_view path) {
    return detail::apply_long_path_prefix(path);
}

// ---------------------------------------------------------------------------
// pattern 格式化器
// ---------------------------------------------------------------------------
class pattern_formatter {
public:
    explicit pattern_formatter(std::string_view pattern)
        : pattern_(pattern), segs_(detail::parse_pattern(pattern)) {
        // 统计一次 pattern 里有没有时间占位符，之后每条日志都能省掉
        // now_fields() 的时钟读取 + 时区换算。
        for (const auto& s : segs_) {
            switch (s.kind) {
                case detail::tok::year:
                case detail::tok::month:
                case detail::tok::day:
                case detail::tok::hour:
                case detail::tok::minute:
                case detail::tok::second:
                case detail::tok::msec:
                case detail::tok::time_full:
                    needs_time_ = true;
                    break;
                default:
                    break;
            }
            if (needs_time_) break;
        }
    }

    std::string format(const detail::time_fields& t, level lv, std::string_view name,
                       std::string_view file, int line, std::string_view func,
                       std::string_view msg, bool color) const {
        return detail::format_pattern(segs_, t, lv, name, file, line, func, msg, color);
    }

    // 渲染到调用方提供的缓冲（热路径用，避免每次新建 string）。
    // out 会被 clear() 后重新填充。
    void format_into(std::string& out, const detail::time_fields& t, level lv,
                     std::string_view name, std::string_view file, int line,
                     std::string_view func, std::string_view msg, bool color) const {
        detail::format_pattern_into(out, segs_, t, lv, name, file, line, func, msg, color);
    }

    // pattern 是否包含时间占位符（决定要不要采集时间戳）
    bool needs_time() const noexcept { return needs_time_; }

    // 原始 pattern 字符串（用于诊断输出）
    const std::string& pattern() const noexcept { return pattern_; }

private:
    std::string pattern_;
    std::vector<detail::segment> segs_;
    bool needs_time_ = false;
};

// ---------------------------------------------------------------------------
// sink：日志落地目标
// ---------------------------------------------------------------------------
class sink {
public:
    virtual ~sink() = default;

    // 该 sink 的等级过滤（低于此等级不写入）；默认全部接收。
    // 用 to_underlying 而非 static_cast<int>：底层类型变化时不会静默截断。
    void set_level(level lv) noexcept {
        store_level_(std::to_underlying(lv));
    }
    level get_level() const noexcept {
        return static_cast<level>(load_level_());
    }
    bool should_log(level lv) const noexcept {
        auto cur = load_level_();
        return cur != std::to_underlying(level::off) &&
               std::to_underlying(lv) >= cur;
    }

    // 写入一行（不含换行符），msg 已经过 pattern 格式化
    virtual void log(level lv, std::string_view msg) = 0;
    virtual void flush() {}
    // 是否需要 ANSI 颜色（文件 sink 返回 false，避免把转义码写进文件）
    virtual bool wants_color() const { return false; }
    // sink 名称，便于排查
    virtual std::string_view name() const { return "sink"; }

protected:
    // 子类构造时直接给出等级。
    //
    // 不要在外部通过基类指针调用 set_level()：GCC 16.x 在 -O2/-O3 下会
    // 误报 -Wstringop-overflow（atomic store 目标被推断为地址 0）。
    explicit sink(level lv = level::trace) noexcept
        : level_(std::to_underlying(lv)) {}

    // 写锁：同一个 sink 可能被多个 logger 共享，各自的锁互不相关，
    // 所以 sink 内部必须自己加锁保护文件句柄、字节计数等状态。
    // 用递归锁以容忍写入过程中回调 flush 之类的嵌套调用。
    mutable std::recursive_mutex write_mtx_;

private:
    void store_level_(int v) noexcept {
        level_.store(v, std::memory_order_relaxed);
    }
    int load_level_() const noexcept {
        return level_.load(std::memory_order_relaxed);
    }

    // 用 atomic<int> 而不是 atomic<level>：
    // std::atomic<enum class> 在部分 GCC 版本上也有类似的误报。
    std::atomic<int> level_;
};

// 控制台（stdout）
class console_sink final : public sink {
public:
    explicit console_sink(bool color = true, level lv = level::trace)
        : sink(lv),
          color_(color && detail::stdout_is_tty()) {
#ifdef _WIN32
        if (color_) detail::enable_vt(STD_OUTPUT_HANDLE);
#endif
    }

    bool wants_color() const override { return color_; }
    std::string_view name() const override { return "console"; }

    void log(level, std::string_view msg) override {
        // stdout 是进程级共享的 FILE*：内部锁只保证单次 fwrite 不撕裂，
        // 不保证不同 logger 的写入不穿插，所以整行写入要包在 write_mtx_ 里。
        std::lock_guard<std::recursive_mutex> lk(write_mtx_);
        detail::write_line(stdout, msg);
    }

    void flush() override {
        std::lock_guard<std::recursive_mutex> lk(write_mtx_);
        std::fflush(stdout);
    }

private:
    bool color_;
};

// 控制台（stderr）—— 适合只把错误输出到终端
class stderr_sink final : public sink {
public:
    explicit stderr_sink(bool color = true, level lv = level::trace)
        : sink(lv),
          color_(color && detail::stderr_is_tty()) {
#ifdef _WIN32
        if (color_) detail::enable_vt(STD_ERROR_HANDLE);
#endif
    }

    bool wants_color() const override { return color_; }
    std::string_view name() const override { return "stderr"; }

    void log(level, std::string_view msg) override {
        // 同 console_sink：stderr 也是进程级共享的 FILE*。
        std::lock_guard<std::recursive_mutex> lk(write_mtx_);
        detail::write_line(stderr, msg);
    }

    void flush() override {
        std::lock_guard<std::recursive_mutex> lk(write_mtx_);
        std::fflush(stderr);
    }

private:
    bool color_;
};

// 文件（追加写）
class file_sink : public sink {
public:
    explicit file_sink(std::string path, level lv = level::trace)
        : sink(lv), path_(std::move(path)) {
        open_(false);
    }

    std::string_view name() const override { return "file"; }

    void log(level, std::string_view msg) override {
        // 锁住整个"写 + 计数 + 滚动"过程，防止共享 sink 的并发写交错。
        std::lock_guard<std::recursive_mutex> lk(write_mtx_);
        if (!file_.is_open()) {
            // 文件没打开（打开失败或滚动后未能重开）。这里抓到的错误码
            // 已不可靠，但 open_warned_ 保证只报一次；真正有用的错误码
            // 在 open_() 失败时已经报过。
            report_open_failure_(detail::last_os_error());
            return;
        }
        file_.write(msg.data(), static_cast<std::streamsize>(msg.size()));
        file_.put('\n');
        if (!file_) {  // 磁盘满 / 句柄失效等
            // 先抓错误码再做别的：后续操作可能覆盖它。
            const unsigned long os_error = detail::last_os_error();
            file_.clear();
            report_write_failure_(os_error);
            return;
        }
        size_ += msg.size() + 1;
        on_write_();
    }

    void flush() override {
        std::lock_guard<std::recursive_mutex> lk(write_mtx_);
        if (file_.is_open()) file_.flush();
    }

    const std::string& path() const noexcept { return path_; }

protected:
    // 打开文件；truncate=true 时清空，否则追加（并从磁盘同步 size_）
    void open_(bool truncate) {
        detail::ensure_parent_dir(path_);
        // 超长路径在 Windows 上需要 "\\?\" 前缀才能打开
        const std::string open_path = detail::apply_long_path_prefix(path_);
        file_.open(open_path, std::ios::out | (truncate ? std::ios::trunc : std::ios::app) |
                              std::ios::binary);
        size_ = 0;
        if (truncate || !file_.is_open()) {
            if (!file_.is_open()) {
                // 必须在失败现场立刻抓错误码：report_open_failure_ 内部的
                // fprintf 会覆盖 GetLastError()/errno。
                report_open_failure_(detail::last_os_error());
            }
            return;
        }
        // 追加模式：size_ 必须反映已有文件大小，否则滚动阈值会算错
        // （用长路径形式，否则超长路径下 file_size 会失败）
        std::error_code ec;
        auto sz = std::filesystem::file_size(open_path, ec);
        if (!ec) size_ = static_cast<std::size_t>(sz);
    }

    // 供子类实现滚动策略
    virtual void on_write_() {}

    std::ofstream file_;
    std::string path_;
    std::size_t size_ = 0;  // 当前文件已写字节数

private:
    // 报告打开失败。
    //
    // os_error 必须由调用方在失败现场抓取（这里的 fprintf 会覆盖
    // GetLastError()/errno）。
    void report_open_failure_(unsigned long os_error) {
        if (open_warned_) return;
        open_warned_ = true;
        // 常见错误码：2 文件不存在 / 3 路径未找到 / 5 拒绝访问 /
        //             39 不是目录 / 206 路径过长
        std::fprintf(stderr, "[logger] cannot open log file: %s", path_.c_str());
        std::fprintf(stderr, " (error=%lu)", os_error);
        std::fprintf(stderr, "\n");
    }

    void report_write_failure_(unsigned long os_error) {
        if (write_warned_) return;
        write_warned_ = true;
        std::fprintf(stderr, "[logger] write failed: %s", path_.c_str());
        std::fprintf(stderr, " (error=%lu)", os_error);
        std::fprintf(stderr, "\n");
    }

    bool open_warned_ = false;
    bool write_warned_ = false;
};

// 按大小滚动的文件：a.log / a.log.1 / a.log.2 ...（最多 max_files 个文件，含当前文件）
class rotating_file_sink final : public file_sink {
public:
    rotating_file_sink(std::string path, std::size_t max_size, std::size_t max_files,
                       level lv = level::trace)
        : file_sink(std::move(path), lv),
          max_size_(max_size ? max_size : 1),
          max_files_(max_files ? max_files : 1) {}

    std::string_view name() const override { return "rotating_file"; }

protected:
    void on_write_() override {
        if (size_ < max_size_) return;
        rotate_();
    }

private:
    void rotate_() {
        namespace fs = std::filesystem;
        file_.close();

        if (max_files_ == 1) {  // 不保留历史，直接清空
            open_(true);
            return;
        }

        // 从最旧的开始腾位置，最后 a.log -> a.log.1。
        //
        // Windows 的 rename 不会覆盖已存在的目标（POSIX 会），
        // 所以每次后移前必须先删除目标，否则归档顺序会错乱。
        // 所有路径操作都用长路径形式。
        auto lp = [](const std::string& p) { return detail::apply_long_path_prefix(p); };

        std::error_code ec;
        fs::remove(lp(path_ + "." + std::to_string(max_files_ - 1)), ec);

        bool ok = true;
        for (std::size_t i = max_files_ - 1; i > 1; --i) {
            const std::string from = lp(path_ + "." + std::to_string(i - 1));
            const std::string to = lp(path_ + "." + std::to_string(i));
            std::error_code e;
            // 先删目标，保证 rename 能成功（Windows 语义）
            fs::remove(to, e);
            e.clear();
            fs::rename(from, to, e);
            if (e) ok = false;
        }
        {
            const std::string to = lp(path_ + ".1");
            std::error_code e;
            fs::remove(to, e);
            e.clear();
            fs::rename(lp(path_), to, e);
            if (e) ok = false;
        }

        if (ok) {
            open_(true);  // 原文件已移走，新建空文件
        } else {
            // 滚动失败（文件被占用等）：绝不能截断原文件，继续追加
            open_(false);
        }
    }

    std::size_t max_size_;
    std::size_t max_files_;
};

// 按时间滚动的文件：当前写 a.log，跨天/跨小时后归档为 a.log.2026-10-27[.14]
class timed_file_sink final : public file_sink {
public:
    timed_file_sink(std::string path, bool hourly = false, level lv = level::trace)
        : file_sink(std::move(path), lv), hourly_(hourly) {
        tag_ = make_tag_();
    }

    std::string_view name() const override { return "timed_file"; }

protected:
    void on_write_() override {
        // 按固定间隔（1 分钟）检查是否跨周期，避免每条日志都算时间戳。
        // 间隔必须小于最小周期（1 小时）。
        using namespace std::chrono;
        auto now = steady_clock::now();
        if (now - last_check_ < std::chrono::seconds(60)) return;
        last_check_ = now;

        auto tag = make_tag_();
        if (tag == tag_) return;

        // 跨周期：把当前文件归档为带时间戳的名字，再开一个新的
        file_.close();
        std::error_code ec;

        // 目标名已存在时追加序号，不能覆盖上一轮归档
        std::string archive = detail::unique_archive_name(path_, tag);

        std::filesystem::rename(detail::apply_long_path_prefix(path_),
                                detail::apply_long_path_prefix(archive), ec);
        // 归档失败（例如文件被占用）时退回追加写当前文件，不丢数据
        open_(false);
        tag_ = std::move(tag);
    }

private:
    std::string make_tag_() const {
        auto t = detail::now_fields();
        char buf[32];
        std::snprintf(buf, sizeof buf, "%04d-%02d-%02d", t.year, t.mon, t.day);
        std::string tag(buf);
        if (hourly_) {
            char hb[8];
            std::snprintf(hb, sizeof hb, ".%02d", t.hour);
            tag += hb;
        }
        return tag;
    }

    bool hourly_;
    std::string tag_;
    // 上次检查周期的时间（用于摊薄 localtime_s 的系统调用开销）
    std::chrono::steady_clock::time_point last_check_{};
};

// ---------------------------------------------------------------------------
// 异步写入器：后台线程消费队列，业务线程只负责入队
// ---------------------------------------------------------------------------
namespace detail {

// 当前线程是不是某个 logger 的后台写线程。
inline bool& in_worker_thread() {
    thread_local bool flag = false;
    return flag;
}

// 一条待写的日志
struct log_msg {
    level lv;
    source_loc loc;
    std::string text;
    // 时间戳在入队时（调用 LOG_* 的时刻）采集：若等后台线程写盘时才取，
    // 队列积压会让日志时序失真。
    time_fields time;
};

// 队列满时的处理策略
enum class overflow_policy {
    block,   // 阻塞等待空位：保证不丢日志（默认）
    drop,    // 丢弃新消息并计数：不阻塞业务线程，但可能丢日志
    drop_oldest,  // 丢弃最旧的消息，保留最新的
};

// 异步写入器：业务线程 push() 进有界队列，后台线程取出写进 sink。
// 队列满时按 overflow_policy 处理（默认 block，不丢日志）；
// 析构 / drain() 会等待队列排空。
class async_writer {
public:
    // sink 列表由调用方（logger）负责同步，writer 只借用
    explicit async_writer(std::size_t queue_size = 8192,
                          overflow_policy policy = overflow_policy::block)
        : capacity_(queue_size ? queue_size : 1024),
          policy_(policy) {
        // jthread 析构时自动 join，漏 join 也不会 std::terminate()
        worker_ = std::jthread([this, tok = stop_source_.get_token()] { run_(tok); });
    }

    ~async_writer() { stop_(); }

    async_writer(const async_writer&) = delete;
    async_writer& operator=(const async_writer&) = delete;

    enum class push_result { queued, dropped, closed };

    // 入队一条消息。只有 queued 时才会移走 m 的内容。
    // closed 表示写入器正在停止，调用方应自行同步写出，避免丢消息。
    push_result push(log_msg& m) {
        bool notify = false;
        {
            std::unique_lock<std::mutex> lk(mtx_);
            if (stopping_) return push_result::closed;

            switch (policy_) {
                case overflow_policy::block:
                    // 等待空位，保证不丢日志。
                    // 谓词必须同时看 stop_requested()：两个标志不同步的窗口里
                    // 只看 stopping_ 会让生产者永远等下去（死锁）。
                    cv_space_.wait(lk, [this] {
                        return stopping_ || stop_source_.stop_requested() ||
                               buffered_() < capacity_;
                    });
                    if (stopping_ || stop_source_.stop_requested()) {
                        return push_result::closed;
                    }
                    break;

                case overflow_policy::drop:
                    if (buffered_() >= capacity_) {
                        ++dropped_;
                        return push_result::dropped;
                    }
                    break;

                case overflow_policy::drop_oldest:
                    // 只能丢还在队列里的消息（消费者已取走的正在写），所以只看 q_。
                    if (q_.size() >= capacity_) {
                        q_.pop_front();
                        ++dropped_;
                    }
                    break;
            }
            q_.push_back(std::move(m));
            // 只在消费者正在等待时通知：每次 push 都 notify_one()
            // 会让入队吞吐显著下降。
            notify = waiting_;
        }
        if (notify) cv_work_.notify_one();
        return push_result::queued;
    }

    // 等待队列排空且当前消息写完（不停止线程）
    void drain() {
        std::unique_lock<std::mutex> lk(mtx_);
        // 光看 q_.empty() 不够：消息可能已被取走但仍在写入，须等 in_flight_ 归零。
        cv_drain_.wait(lk, [this] { return (q_.empty() && in_flight_ == 0) || stopping_; });
    }

    // 排空并停止后台线程
    void stop_() {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (stopping_) return;
            // 先把 stopping_ 置真，再 request_stop()，保证状态标志先落地
            stopping_ = true;
        }
        // 协作式取消：让消费者立刻从 cv_work_ 醒来
        stop_source_.request_stop();
        cv_work_.notify_all();
        cv_drain_.notify_all();
        cv_space_.notify_all();
        // 赋值空 jthread 触发旧 jthread 析构 -> join
        worker_ = std::jthread{};
    }

    std::size_t dropped() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return dropped_;
    }

    std::size_t pending() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return buffered_();
    }

private:
    // 已缓存但还没写完的消息数：还在队列里的 + 已被取走正在写的。
    // 整队 swap 后 q_ 会瞬间变空但占用没减少，必须两部分都算，否则上限形同虚设。
    std::size_t buffered_() const {
        return q_.size() + in_flight_;
    }
    // 由外部注入的写回调
    std::function<void(const log_msg&)> handler_;

public:
    void set_handler(std::function<void(const log_msg&)> h) {
        std::lock_guard<std::mutex> lk(mtx_);
        handler_ = std::move(h);
    }

private:
    // 一次最多取多少条消息（批量处理，摊薄锁开销）
    static constexpr std::size_t kBatch = 64;

    void run_(std::stop_token tok) {
        for (;;) {
            // handler 在持锁取消息时顺手复制，解锁后再调用，避免持锁做 IO。
            std::function<void(const log_msg&)> h;

            // 一次最多取 kBatch 条，摊薄锁和唤醒开销
            {
                std::unique_lock<std::mutex> lk(mtx_);
                waiting_ = true;
                // cv_work_ 是 condition_variable_any，可被 request_stop() 打断。
                //
                // wait 返回后必须检查 tok.stop_requested() 并退出，
                // 否则 token 已停时 wait 立刻返回会变成忙等死循环。
                cv_work_.wait(lk, tok, [this] { return !q_.empty() || stopping_; });
                waiting_ = false;
                if (q_.empty()) {
                    if (stopping_ || tok.stop_requested()) break;
                    continue;
                }

                // 整队 swap 到 spare_（O(1)），锁持有时间最短。
                // drop_oldest 要丢的是队头最旧的消息，所以退回逐条取。
                if (policy_ == overflow_policy::drop_oldest) {
                    const std::size_t n = std::min(q_.size(), std::size_t(kBatch));
                    spare_.clear();
                    for (std::size_t i = 0; i < n; ++i) {
                        spare_.push_back(std::move(q_.front()));
                        q_.pop_front();
                    }
                } else {
                    q_.swap(spare_);
                }
                in_flight_ += spare_.size();
                h = handler_;
            }
            // 这里不能通知 cv_space_：swap 后只是 q_ 空了、in_flight_ 变大，
            // buffered_ 总数没变。真正腾出位置是在这批写完之后。

            if (h) {
                for (const auto& m : spare_) {
                    try {
                        h(m);
                    } catch (...) {
                        // 写失败不能弄死后台线程
                    }
                }
            }
            {
                // 本批已写完，通知可能在等待排空的人
                std::lock_guard<std::mutex> lk(mtx_);
                in_flight_ -= spare_.size();
                // deque::clear() 不释放内部块，下一轮 swap 可直接复用内存
                spare_.clear();
            }
            // 现在真正腾出了位置（in_flight_ 减少了），唤醒等待空位的生产者
            cv_space_.notify_all();
            cv_drain_.notify_all();
        }
        cv_drain_.notify_all();
    }

    mutable std::mutex mtx_;
    // cv_work_ 用 condition_variable_any：只有它支持 wait(lock, stop_token, pred)，
    // 能被 request_stop() 打断。其余两个只需普通 condition_variable。
    std::condition_variable_any cv_work_;   // 有新消息 / 停止信号
    std::condition_variable cv_drain_;  // 队列排空 / 停止信号
    std::condition_variable cv_space_;  // 队列有空位（block 策略用）
    std::deque<log_msg> q_;
    // 消费者的工作区：整队 swap 出来后在锁外慢慢写。
    std::deque<log_msg> spare_;
    std::size_t capacity_;
    std::size_t dropped_ = 0;
    std::size_t in_flight_ = 0;   // 已出队但尚未写完的消息数
    bool stopping_ = false;
    bool waiting_ = false;        // 消费者是否正阻塞在 cv_work_ 上
    overflow_policy policy_ = overflow_policy::block;
    std::jthread worker_;         // 析构自动 join
    std::stop_source stop_source_;  // 协作式取消
};

}  // namespace detail

// ---------------------------------------------------------------------------
// logger
// ---------------------------------------------------------------------------
class logger {
public:
    explicit logger(std::string name = "default", level lv = level::info)
        : name_(std::move(name)),
          level_(std::to_underlying(lv)),
          formatter_(std::make_shared<const pattern_formatter>(default_pattern)) {
        needs_time_hint_.store(formatter_->needs_time(), std::memory_order_release);
    }

    logger(const logger&) = delete;
    logger& operator=(const logger&) = delete;

    ~logger() {
        // 先停后台线程，否则它会访问已析构的 this
        async_on_.store(false, std::memory_order_release);
        // 只有在后台线程里析构（sink 回调释放了最后一个引用）时才"缴械"：
        // 剩下的消息不能再碰即将销毁的成员，只能丢弃。
        const bool suicide = detail::in_worker_thread();
        if (suicide) disarmed_.store(true, std::memory_order_release);
        auto aw = async_.exchange(nullptr, std::memory_order_acq_rel);
        if (!aw) return;
        dropped_total_.fetch_add(aw->dropped(), std::memory_order_relaxed);
        // 后台线程不能 drain/stop 自己（会死锁），交给临时回收线程。
        if (suicide) {
            // 必须先清空 handler：它捕获了 this，回收线程 drain 剩余消息时
            // 会解引用已销毁的对象（UAF）。
            aw->set_handler({});
            std::thread([w = std::move(aw)]() mutable {
                w->drain();
                w->stop_();
            }).detach();
            return;
        }
        aw->drain();
        aw->stop_();
    }

    const std::string& name() const noexcept { return name_; }

    void set_level(level lv) noexcept {
        store_level_(std::to_underlying(lv));
    }
    level get_level() const noexcept {
        return static_cast<level>(load_level_());
    }

    // 单独设置 pattern，例如 "[%H:%M:%S.%e] [%l] [%s:%!] %v"
    void set_pattern(std::string_view pattern) {
        auto f = std::make_shared<const pattern_formatter>(pattern);
        std::lock_guard<std::recursive_mutex> lk(mtx_);
        formatter_ = std::move(f);
        // 提示位必须在锁内更新并用 release 语义，锁外读到的值才与
        // 已发布的 formatter_ 对应。
        needs_time_hint_.store(formatter_->needs_time(), std::memory_order_release);
    }

    void add_sink(std::shared_ptr<sink> s) {
        if (!s) return;
        std::lock_guard<std::recursive_mutex> lk(mtx_);
        auto next = std::make_shared<sink_list>(*sinks_);
        next->push_back(std::move(s));
        sinks_ = std::move(next);
    }

    void remove_sink(const std::shared_ptr<sink>& s) {
        std::lock_guard<std::recursive_mutex> lk(mtx_);
        auto next = std::make_shared<sink_list>(*sinks_);
        // 用 std::erase_if 而不是手写 erase(remove(...))，避免迭代器失配
        std::erase_if(*next, [&](const std::shared_ptr<sink>& item) { return item == s; });
        sinks_ = std::move(next);
    }

    void clear_sinks() {
        std::lock_guard<std::recursive_mutex> lk(mtx_);
        sinks_ = std::make_shared<const sink_list>();
    }

    // 访问 sink（例如给某个 sink 单独设置等级）
    std::vector<std::shared_ptr<sink>> sinks() const {
        std::lock_guard<std::recursive_mutex> lk(mtx_);
        return *sinks_;
    }

    // 当前生效的配置摘要，排查"日志为什么没输出"时很有用
    std::string describe() const {
        std::lock_guard<std::recursive_mutex> lk(mtx_);
        std::string out;
        out += "logger: " + name_ + "\n";
        out += "  level: " + std::string(to_string(get_level())) +
               "  flush_level: " + std::string(to_string(flush_level())) +
               "  async: " + (is_async() ? "on" : "off") + "\n";
        if (formatter_) out += "  pattern: " + formatter_->pattern() + "\n";
        out += "  sinks: " + std::to_string(sinks_->size()) + "\n";
        for (const auto& s : *sinks_) {
            out += "    - " + std::string(s->name()) +
                   "  level=" + std::string(to_string(s->get_level())) +
                   "  color=" + (s->wants_color() ? "yes" : "no") + "\n";
        }
        return out;
    }
    void flush() {
        // 后台线程里调 flush() 会死锁自己（drain 等自己写完）
        if (detail::in_worker_thread()) return;
        // 异步模式：先等队列排空，再刷 sink
        if (auto aw = async_.load(std::memory_order_acquire)) aw->drain();
        std::lock_guard<std::recursive_mutex> lk(mtx_);
        // 遍历快照：自定义 sink 的 flush() 可能回调 logger 改 sinks_。
        const auto snapshot = sinks_;
        for (auto& s : *snapshot) {
            try {
                s->flush();
            } catch (...) {
                // 自定义 sink 的 flush 抛异常不应影响调用方
            }
        }
    }

    bool should_log(level lv) const noexcept {
        auto cur = load_level_();
        return cur != std::to_underlying(level::off) &&
               std::to_underlying(lv) >= cur;
    }

    // 达到该等级即自动 flush（默认 error）
    void set_flush_level(level lv) noexcept {
        store_flush_level_(std::to_underlying(lv));
    }
    level flush_level() const noexcept {
        return static_cast<level>(load_flush_level_());
    }

    // ---- 核心：格式化 + 分发到各 sink ----
    template <typename... Args>
    void log(level lv, const source_loc& loc, std::format_string<Args...> fmt, Args&&... args) {
        if (!should_log(lv)) return;  // 先判等级，未开启时不付格式化成本
        std::string msg;
        try {
            msg = std::format(fmt, std::forward<Args>(args)...);
        } catch (const std::exception& e) {
            // 格式化失败绝不能让业务崩溃，退化成一条错误消息继续写
            msg = "[format error] ";
            msg += e.what();
        } catch (...) {
            msg = "[format error] unknown";
        }
        write(lv, loc, std::move(msg));
    }

    template <typename... Args>
    void log(level lv, std::format_string<Args...> fmt, Args&&... args) {
        log(lv, source_loc{}, fmt, std::forward<Args>(args)...);
    }

    // ---- 原样输出：不做任何格式替换，消息里的 {} 会被原样打印 ----
    // 适合打印 JSON、模板、配置片段这类本身就含花括号的文本。
    void raw(level lv, const source_loc& loc, std::string_view msg) {
        if (!should_log(lv)) return;
        write(lv, loc, std::string(msg));
    }

    // 不带源码位置的版本（与 log() 的两个重载保持一致）
    void raw(level lv, std::string_view msg) {
        raw(lv, source_loc{}, msg);
    }

    // ---- 异步模式 ----
    // 开启后业务线程只入队，写盘由后台线程完成。
    // overflow：block（默认，不丢但会阻塞）/ drop（丢新消息）/ drop_oldest。
    void set_async(bool on, std::size_t queue_size = 8192,
                   detail::overflow_policy overflow = detail::overflow_policy::block) {
        // 不能持有 mtx_：后台线程写日志需要 mtx_，持锁等 drain() 会死锁。
        // 后台线程里调用直接返回（否则会等自己而挂死）。
        if (detail::in_worker_thread()) return;
        if (on) {
            if (async_on_.load(std::memory_order_acquire)) return;
            auto w = std::make_shared<detail::async_writer>(queue_size, overflow);
            w->set_handler([this](const detail::log_msg& m) { write_now_(m); });
            // 先发布 writer 再置 async_on_，否则热路径可能看到
            // async_on_ == true 但 writer 尚未就绪。
            async_.store(w, std::memory_order_release);
            async_on_.store(true, std::memory_order_release);
        } else {
            // 先让新日志走同步路径，再在锁外排空并停止 writer。
            auto aw = async_.exchange(nullptr, std::memory_order_acq_rel);
            async_on_.store(false, std::memory_order_release);
            if (!aw) return;
            // 留下丢弃计数：writer 销毁后就查不到了
            dropped_total_ += aw->dropped();
            aw->drain();
            aw->stop_();
        }
    }

    [[nodiscard]] bool is_async() const {
        return async_on_.load(std::memory_order_acquire);
    }

    // 异步模式下因队列满被丢弃的消息数（含已关闭阶段累计的）。
    std::size_t dropped_count() const {
        auto aw = async_.load(std::memory_order_acquire);
        std::size_t n = aw ? aw->dropped() : 0;
        return n + dropped_total_.load(std::memory_order_relaxed);
    }

    // 异步模式下尚未写出的消息数
    std::size_t pending_count() const {
        auto aw = async_.load(std::memory_order_acquire);
        return aw ? aw->pending() : 0;
    }

    // ---- 便捷方法：不关心源码位置时直接调用 ----
    template <typename... Args>
    void trace(std::format_string<Args...> fmt, Args&&... args) {
        log(level::trace, source_loc{}, fmt, std::forward<Args>(args)...);
    }
    template <typename... Args>
    void debug(std::format_string<Args...> fmt, Args&&... args) {
        log(level::debug, source_loc{}, fmt, std::forward<Args>(args)...);
    }
    template <typename... Args>
    void info(std::format_string<Args...> fmt, Args&&... args) {
        log(level::info, source_loc{}, fmt, std::forward<Args>(args)...);
    }
    template <typename... Args>
    void warn(std::format_string<Args...> fmt, Args&&... args) {
        log(level::warn, source_loc{}, fmt, std::forward<Args>(args)...);
    }
    template <typename... Args>
    void error(std::format_string<Args...> fmt, Args&&... args) {
        log(level::error, source_loc{}, fmt, std::forward<Args>(args)...);
    }
    template <typename... Args>
    void critical(std::format_string<Args...> fmt, Args&&... args) {
        log(level::critical, source_loc{}, fmt, std::forward<Args>(args)...);
    }

private:
    // 写一条日志。异步模式下入队，同步模式下直接写。
    void write(level lv, const source_loc& loc, std::string msg) {
        // 时间戳在此采集（代表调用 LOG_* 的时刻），但 pattern 不需要时间
        // 占位符时跳过。
        //
        // 这里只读 needs_time_hint_（atomic<bool>），不能直接读 formatter_：
        // 它是非原子 shared_ptr，与 set_pattern() 并发访问是数据竞争（UB）。
        // 提示位可能与实际 formatter 短暂不一致，格式化阶段会补采。
        detail::time_fields tf{};
        if (needs_time_hint_.load(std::memory_order_acquire)) {
            tf = detail::now_fields();
        }

        // ---- 异步热路径 ----
        // 这里绝不能持有 mtx_：否则生产者和后台线程被串行化。
        //
        // 先用普通 atomic<bool> 挡一层：atomic<shared_ptr>::load 不是无锁的，
        // 而同步模式占绝大多数。
        //
        // 后台线程自己的日志（sink 回调里打日志）不入队，否则会等自己而死锁。
        // push() 返回 closed 时同样走同步路径，避免与 set_async(false) 竞争丢消息。
        if (async_on_.load(std::memory_order_acquire) && !detail::in_worker_thread()) {
            if (auto aw = async_.load(std::memory_order_acquire)) {
                detail::log_msg m;
                m.lv = lv;
                m.loc = loc;
                m.text = std::move(msg);
                m.time = tf;
                if (aw->push(m) != detail::async_writer::push_result::closed) return;
                msg = std::move(m.text);
            }
        }

        // ---- 同步路径 ----
        std::lock_guard<std::recursive_mutex> lk(mtx_);
        if (sinks_->empty()) return;
        write_locked_(lv, loc, tf, msg);
    }

    // 实际写入（调用方必须已持有 mtx_，或处于后台线程中）。
    //
    // 重入（sink 回调里又打日志）时递归锁允许进入，但共享渲染缓冲会被内层
    // clear() 覆盖，所以按 write_depth_ 区分：最外层复用共享缓冲，
    // 重入层用局部缓冲。
    void write_locked_(level lv, const source_loc& loc, const detail::time_fields& tf_in,
                      std::string_view msg) {
        const bool nested = (write_depth_++ > 0);
        struct DepthGuard {
            int& d;
            ~DepthGuard() { --d; }
        } guard{write_depth_};

        // 没有源码位置时（直接调 logger 方法）用 "-" 占位，避免出现 ":0"
        std::string_view raw_file = loc.file_name();
        std::string_view file = raw_file.empty() ? std::string_view(detail::dash())
                                                 : detail::basename(raw_file);

        // 时间戳兜底：提示位可能刚被 set_pattern() 换过而与之不一致，
        // 这里补采一次，保证需要时一定有值（宁可差几微秒，不出 0000-00-00）。
        // 锁内读提示位等价于读 formatter_ 的属性，但省一次 shared_ptr 解引用。
        detail::time_fields tf = tf_in;
        if (!detail::time_valid(tf) && needs_time_hint_.load(std::memory_order_relaxed)) {
            tf = detail::now_fields();
        }

        // 只格式化真正需要的彩色/纯文本版本。
        // 遍历的是调用时刻的快照：回调里 add/remove/clear 只替换 sinks_ 指针，
        // 不影响本次遍历；新增 sink 从下一条日志起生效。
        const auto snapshot = sinks_;
        bool need_color = false, need_plain = false;
        for (auto& s : *snapshot) {
            if (!s->should_log(lv)) continue;
            (s->wants_color() ? need_color : need_plain) = true;
        }
        if (!need_color && !need_plain) return;

        // 最外层复用共享缓冲（两个调用点都持 mtx_，安全）；
        // 重入时用局部缓冲，避免内层 clear() 破坏外层内容。
        std::string local_plain, local_colored;
        std::string& plain = nested ? local_plain : plain_;
        std::string& colored = nested ? local_colored : colored_;
        bool plain_done = false, color_done = false;

        // 函数名截成短名（"Foo::bar"），与 __func__ 的输出一致
        std::string_view func = short_function_name(loc.function_name());

        // line() 返回无符号 uint_least32_t，format_into 收 int；
        // 行号不可能超过 INT_MAX，显式转换避免 -Wsign-conversion 警告。
        const int line_no = static_cast<int>(loc.line());

        for (auto& s : *snapshot) {
            if (!s->should_log(lv)) continue;
            try {
                if (s->wants_color()) {
                    if (!color_done) {
                        formatter_->format_into(colored, tf, lv, name_, file, line_no,
                                                func, msg, true);
                        color_done = true;
                    }
                    s->log(lv, colored);
                } else {
                    if (!plain_done) {
                        formatter_->format_into(plain, tf, lv, name_, file, line_no,
                                                func, msg, false);
                        plain_done = true;
                    }
                    s->log(lv, plain);
                }
            } catch (...) {
                // sink 写失败不能影响调用方
            }
        }

        // error 及以上自动 flush，避免崩溃时丢日志。
        // 包 try 并遍历快照：自定义 sink 可能抛异常或在回调里改 sinks_。
        if (lv >= flush_level())
            for (auto& s : *snapshot) {
                try {
                    s->flush();
                } catch (...) {
                    // 忽略 flush 异常
                }
            }
    }

    // 后台线程回调。
    //
    // 回调期间置 thread_local 旗子：管理方法（set_async / flush / shutdown）
    // 若在后台线程里被调用会等自己而死锁，看到旗子直接返回。
    //
    // disarmed_ 由 ~logger 置位：成员即将销毁，剩下的消息直接跳过（避免 UAF）。
    void write_now_(const detail::log_msg& m) {
        if (disarmed_.load(std::memory_order_acquire)) return;
        struct WorkerFlag {
            WorkerFlag() { detail::in_worker_thread() = true; }
            ~WorkerFlag() { detail::in_worker_thread() = false; }
        } flag;
        std::lock_guard<std::recursive_mutex> lk(mtx_);
        write_locked_(m.lv, m.loc, m.time, m.text);
    }

    std::string name_;
    std::atomic<int> level_{std::to_underlying(level::info)};
    std::atomic<int> flush_level_{std::to_underlying(level::error)};
    // "缴械"标志：~logger() 置位，后台线程看到就跳过剩余消息（避免 UAF）。
    // 必须是 atomic：write_now_ 与 ~logger() 可能在不同线程并发。
    std::atomic<bool> disarmed_{false};
    // formatter 只在 mtx_ 内读写（非原子 shared_ptr，热路径不能直接读）。
    std::shared_ptr<const pattern_formatter> formatter_;
    // 热路径提示位："当前 pattern 是否需要时间戳"。
    //
    // 让热路径不必碰 formatter_：atomic<shared_ptr> 的 load 不是无锁的，
    // 而非原子 shared_ptr 并发读写是 UB。
    // release/acquire 配对；与 formatter 短暂不一致时格式化阶段会补采时间。
    std::atomic<bool> needs_time_hint_{false};
    // sink 列表用写时复制：修改时构造新列表并替换指针，
    // 正在写入的旧列表保持有效。所有读写都在 mtx_ 下进行。
    using sink_list = std::vector<std::shared_ptr<sink>>;
    std::shared_ptr<const sink_list> sinks_ = std::make_shared<const sink_list>();
    // 异步 writer（atomic<shared_ptr>：热路径无锁读取）
    std::atomic<std::shared_ptr<detail::async_writer>> async_;
    // 快速判断是否开了异步：atomic<shared_ptr> 的 load 不是无锁的，
    // 用这个 atomic<bool> 先挡一层，同步热路径不必碰 shared_ptr。
    std::atomic<bool> async_on_{false};
    // 已结束的异步阶段累计丢弃的条数（writer 销毁后仍可查询）
    std::atomic<std::size_t> dropped_total_{0};
    // 状态锁。用递归锁：自定义 sink 可能在 log() 里回调同一个 logger，
    // 普通 mutex 会死锁。重入正确性由 write_depth_ 保证。
    mutable std::recursive_mutex mtx_;

    // ---- 冷数据：放末尾，避免挤占热路径字段的 cache line ----
    //
    // 渲染缓冲跨调用复用容量，只在持有 mtx_ 时访问，无需额外同步。
    // sink 的 log() 是同步调用，所以缓冲内容在写完前一直有效。
    std::string plain_;
    std::string colored_;
    // write_locked_ 的进入深度。0 = 最外层，>0 = 重入。
    // 只在持有 mtx_ 时读写。
    int write_depth_ = 0;

    // 存取都走非 inline 成员函数，避免 GCC 在 -O3 下把 this 误推断为空指针
    // 而产生 -Wstringop-overflow 误报。
    void store_level_(int v) noexcept { level_.store(v, std::memory_order_relaxed); }
    int load_level_() const noexcept { return level_.load(std::memory_order_relaxed); }
    void store_flush_level_(int v) noexcept { flush_level_.store(v, std::memory_order_relaxed); }
    int load_flush_level_() const noexcept { return flush_level_.load(std::memory_order_relaxed); }
};

// ---------------------------------------------------------------------------
// 全局默认 logger + 具名 logger 注册表
// ---------------------------------------------------------------------------
namespace detail {

inline std::mutex& registry_mutex() {
    static std::mutex m;
    return m;
}

// 注册表存 weak_ptr：注册表不该让 logger 永远存活（后台线程、文件句柄
// 会一直占着）。用户持有的 shared_ptr 才是真正的生命周期。
struct registry_hash {
    using is_transparent = void;
    size_t operator()(std::string_view s) const noexcept {
        return std::hash<std::string_view>{}(s);
    }
};
inline std::unordered_map<std::string, std::weak_ptr<logger>, registry_hash,
                          std::equal_to<>>& registry() {
    static std::unordered_map<std::string, std::weak_ptr<logger>, registry_hash,
                              std::equal_to<>> r;
    return r;
}

// atomic<shared_ptr> 保存默认 logger：读路径无需 registry 锁
inline std::atomic<std::shared_ptr<logger>>& default_logger_slot() {
    static std::atomic<std::shared_ptr<logger>> slot;
    return slot;
}

// shutdown 标记：关闭后不再自动重建默认 logger。
inline std::atomic<bool>& shutdown_flag() {
    static std::atomic<bool> flag{false};
    return flag;
}
inline bool shutdown_state() noexcept {
    return shutdown_flag().load(std::memory_order_acquire);
}
inline void set_shutdown_flag(bool v) noexcept {
    shutdown_flag().store(v, std::memory_order_release);
}

}  // namespace detail

// 取默认 logger（首次调用时自动创建：控制台 + info 级）
inline std::shared_ptr<logger> default_logger() {
    // shutdown 之后不再自动重建：否则用户关了日志又会莫名其妙看到输出
    if (detail::shutdown_state()) return nullptr;

    if (auto p = detail::default_logger_slot().load(std::memory_order_acquire))
        return p;  // 快路径：无锁

    // 慢路径：槽位为空，需要创建。
    //
    // 持锁后必须复查 shutdown 标志：否则在"标志已清、槽位未填"的窗口里
    // 会重建一个带 console_sink 的默认 logger，导致 init(console=false)
    // 仍往控制台输出。
    std::lock_guard<std::mutex> lk(detail::registry_mutex());
    if (detail::shutdown_state()) return nullptr;

    auto& slot = detail::default_logger_slot();
    auto p = slot.load(std::memory_order_relaxed);
    if (!p) {
        p = std::make_shared<logger>("default", level::info);
        p->add_sink(std::make_shared<console_sink>());
        slot.store(p, std::memory_order_release);
    }
    return p;
}

inline void set_default_logger(std::shared_ptr<logger> l) {
    std::shared_ptr<logger> old;
    {
        std::lock_guard<std::mutex> lk(detail::registry_mutex());
        old = detail::default_logger_slot().exchange(l, std::memory_order_acq_rel);
    }
    // 停掉旧 logger 的后台线程（锁外做：set_async 内部会等 drain）。
    if (old && old != l) {
        old->set_async(false);
        old->flush();
    }
}

// 安装默认 logger 并清除 shutdown 标志（恢复日志系统）。
//
// 清标志和填槽位必须在同一把锁里完成，否则中间窗口里并发的
// default_logger() 会重建带 console_sink 的 logger，破坏 console=false。
inline void set_default_logger_and_resume(std::shared_ptr<logger> l) {
    std::shared_ptr<logger> old;
    {
        std::lock_guard<std::mutex> lk(detail::registry_mutex());
        // 先填槽位，再清标志（顺序反了会开出同样的窗口）
        old = detail::default_logger_slot().exchange(l, std::memory_order_acq_rel);
        detail::set_shutdown_flag(false);
    }
    if (old && old != l) {
        old->set_async(false);
        old->flush();
    }
}

// 创建并注册一个具名 logger
//
// 注意：同名重复 create() 会替换注册表里的旧 logger。
// 如果旧 logger 开了异步模式，它的后台线程会被停掉，
// 否则会留下一直跑到进程结束的"僵尸"线程。
inline std::shared_ptr<logger> create(std::string_view name, level lv = level::info) {
    auto l = std::make_shared<logger>(std::string(name), lv);
    std::shared_ptr<logger> old;
    {
        std::lock_guard<std::mutex> lk(detail::registry_mutex());
        auto& r = detail::registry();
        auto it = r.find(name);
        if (it != r.end()) {
            if (auto p = it->second.lock()) old = std::move(p);
            r.erase(it);
        }
        r[std::string(name)] = l;  // 插入路径才分配 key
    }
    // 锁外停掉旧 logger 的后台线程
    if (old && old != l) {
        old->set_async(false);
        old->flush();
    }
    return l;
}

inline std::shared_ptr<logger> get(std::string_view name) {
    std::lock_guard<std::mutex> lk(detail::registry_mutex());
    auto& r = detail::registry();
    auto it = r.find(name);
    if (it == r.end()) return nullptr;
    // registry 存的是 weak_ptr，可能已经过期
    if (auto p = it->second.lock()) return p;
    r.erase(it);
    return nullptr;
}

inline void drop(std::string_view name) {
    std::lock_guard<std::mutex> lk(detail::registry_mutex());
    detail::registry().erase(name);
}

inline void drop_all() {
    std::lock_guard<std::mutex> lk(detail::registry_mutex());
    detail::registry().clear();
}

// 关闭所有 logger：停止后台线程、刷新缓冲。异步模式下建议在 main 结尾调用。
//
// 关闭后 LOG_* 会被静默丢弃（不会重建默认 logger），要恢复请重新 init()。
inline void shutdown() {
    // 顺序很关键：先置标志再清槽位。反过来会留下"槽位已空、标志未置"
    // 的竞态窗口，并发 default_logger() 会重建控制台 logger。
    // 两者都在 registry_mutex 下完成，与 default_logger() 慢路径互斥。
    std::vector<std::shared_ptr<logger>> list;
    {
        std::lock_guard<std::mutex> lk(detail::registry_mutex());
        detail::set_shutdown_flag(true);
        for (auto& [k, w] : detail::registry())
            if (auto p = w.lock()) list.push_back(std::move(p));
        detail::registry().clear();
        // 关闭默认 logger 的后台线程
        if (auto d = detail::default_logger_slot().exchange(nullptr))
            list.push_back(std::move(d));
    }
    for (auto& l : list) {
        l->set_async(false);   // 排空队列并停止后台线程
        l->flush();
    }
}

// 是否已经调用过 shutdown()
inline bool is_shutdown() noexcept { return detail::shutdown_flag(); }

// ---------------------------------------------------------------------------
// 一键初始化
// ---------------------------------------------------------------------------
struct config {
    std::string file;                        // 日志文件路径；空 = 只输出控制台
    std::string pattern = std::string(default_pattern);
    level lv = level::info;                  // 全局等级
    level flush_lv = level::error;           // 达到该等级自动 flush
    bool console = true;                     // 是否输出到控制台(stdout)
    bool use_stderr = false;                 // 是否额外输出到 stderr
    bool color = true;                       // 控制台是否彩色（非 tty 会自动关闭）
    level console_lv = level::trace;         // 控制台等级过滤
    level file_lv = level::trace;            // 文件等级过滤
    std::size_t max_size = 5ull * 1024 * 1024;  // 单个文件上限（size 策略）
    // 保留文件数（含当前）。1 表示不留归档：到 max_size 后直接清空重来。
    std::size_t max_files = 3;
    rotate_policy policy = rotate_policy::size;  // 文件轮转策略
    bool async = false;                     // 是否启用异步写入（后台线程）
    std::size_t queue_size = 8192;           // 异步队列容量
    detail::overflow_policy overflow = detail::overflow_policy::block;  // 队列满时策略
};

// 构建器：链式设置配置，顺序无关（避免指定初始化器必须按声明顺序的限制）。
//
//   lg::init(lg::cfg().file("logs/app.log").level(lg::level::debug));
class cfg {
public:
    // level 既是类型名又是成员函数名，用别名区分
    using lvl = lg::level;
    // config 字段与 setter 同名，统一经 out() 访问避免名字冲突
    config& out() noexcept { return c_; }
    const config& out() const noexcept { return c_; }

    cfg& file(std::string v) { out().file = std::move(v); return *this; }
    cfg& pattern(std::string_view v) { out().pattern = std::string(v); return *this; }
    cfg& level(lvl v) { out().lv = v; return *this; }
    cfg& flush_level(lvl v) { out().flush_lv = v; return *this; }
    cfg& console(bool v = true) { out().console = v; return *this; }
    // 不能叫 stderr：Windows 的 wingdi.h 会把它定义成宏
    cfg& use_stderr(bool v = true) { out().use_stderr = v; return *this; }
    cfg& color(bool v = true) { out().color = v; return *this; }
    cfg& console_level(lvl v) { out().console_lv = v; return *this; }
    cfg& file_level(lvl v) { out().file_lv = v; return *this; }
    cfg& max_size(std::size_t v) { out().max_size = v; return *this; }
    cfg& max_files(std::size_t v) { out().max_files = v; return *this; }
    cfg& policy(lg::rotate_policy v) { out().policy = v; return *this; }
    cfg& async(bool v = true, std::size_t queue = 8192) {
        out().async = v;
        out().queue_size = queue;
        return *this;
    }
    cfg& overflow(lg::detail::overflow_policy v) { out().overflow = v; return *this; }

    operator config() const { return c_; }   // 隐式转成 config
    const config& get() const noexcept { return c_; }

private:
    config c_;
};

// 用法：lg::init({.file = "logs/app.log", .lv = lg::level::debug});
inline std::shared_ptr<logger> init(const config& cfg = config{}) {
    // 不要在这里清 shutdown 标志：清标志与填槽位必须原子完成，
    // 由 set_default_logger_and_resume() 在同一把锁里处理。

    auto l = std::make_shared<logger>("default", cfg.lv);
    l->set_pattern(cfg.pattern);
    l->set_flush_level(cfg.flush_lv);
    if (cfg.console) {
        l->add_sink(std::make_shared<console_sink>(cfg.color, cfg.console_lv));
    }
    if (cfg.use_stderr) {
        l->add_sink(std::make_shared<stderr_sink>(cfg.color, cfg.console_lv));
    }
    if (!cfg.file.empty()) {
        // 等级在构造时给出（构造后再 set_level 会触发 GCC 误报）。
        // 始终用 rotating_file_sink：max_files=1 即"到上限清空重来"。
        std::shared_ptr<sink> fs;
        switch (cfg.policy) {
            case rotate_policy::size:
                fs = std::make_shared<rotating_file_sink>(cfg.file, cfg.max_size,
                                                          cfg.max_files, cfg.file_lv);
                break;
            case rotate_policy::daily:
                fs = std::make_shared<timed_file_sink>(cfg.file, false, cfg.file_lv);
                break;
            case rotate_policy::hourly:
                fs = std::make_shared<timed_file_sink>(cfg.file, true, cfg.file_lv);
                break;
            default:
                // 非法值（config 可能来自外部输入）：兜底成 size 策略
                fs = std::make_shared<rotating_file_sink>(cfg.file, cfg.max_size,
                                                          cfg.max_files, cfg.file_lv);
                break;
        }
        l->add_sink(fs);
    }

    // 异步模式要在 sink 都装好之后开启
    if (cfg.async) l->set_async(true, cfg.queue_size, cfg.overflow);

    set_default_logger_and_resume(l);
    return l;
}

// 最简用法：lg::init("logs/app.log");  /  lg::init("app.log", lg::level::debug);
// 用 SFINAE 排除字符串重载，避免 lg::init({}) 出现二义性
template <typename S, typename = std::enable_if_t<
                          std::is_convertible_v<const S&, std::string>>>
inline std::shared_ptr<logger> init(S&& file, level lv = level::info) {
    config c;
    c.file = std::forward<S>(file);
    c.lv = lv;
    return init(c);
}

// 构建器用法：lg::init(lg::cfg().file("app.log").level(lg::level::debug));
//
// 用模板 + SFINAE 而非普通重载：否则 lg::init({}) 会在
// init(const config&) 与 init(const cfg&) 之间二义。
template <typename C, typename = std::enable_if_t<std::is_same_v<std::decay_t<C>, cfg>>>
inline std::shared_ptr<logger> init(C&& c) { return init(c.get()); }

// 默认 logger 的常用转发（shutdown() 后 default_logger() 为 nullptr，统一判空）
inline void set_level(level lv) { if (auto l = default_logger()) l->set_level(lv); }
inline void set_pattern(std::string_view p) { if (auto l = default_logger()) l->set_pattern(p); }
inline void set_flush_level(level lv) { if (auto l = default_logger()) l->set_flush_level(lv); }
inline void set_async(bool on, std::size_t queue_size = 8192,
                      detail::overflow_policy overflow = detail::overflow_policy::block) {
    if (auto l = default_logger()) l->set_async(on, queue_size, overflow);
}
inline void flush() { if (auto l = default_logger()) l->flush(); }
inline void add_sink(std::shared_ptr<sink> s) {
    if (auto l = default_logger()) l->add_sink(std::move(s));
}

// 打印当前配置摘要（排查"日志为什么没输出"）
inline std::string describe() {
    if (auto l = default_logger()) return l->describe();
    return "logger: (shutdown)\n";
}

// ---------------------------------------------------------------------------
// 供宏使用的转发函数
// ---------------------------------------------------------------------------
namespace detail {

template <typename... Args>
inline void log_default(level lv, const source_loc& loc, std::format_string<Args...> fmt,
                        Args&&... args) {
    auto lgr = default_logger();  // 快路径无锁
    if (!lgr) return;             // shutdown 之后静默丢弃
    if (!lgr->should_log(lv)) return;  // 未开启等级时连格式化都省掉
    lgr->log(lv, loc, fmt, std::forward<Args>(args)...);
}

template <typename... Args>
inline void log_to(logger* lgr, level lv, const source_loc& loc,
                   std::format_string<Args...> fmt, Args&&... args) {
    if (!lgr) return;
    lgr->log(lv, loc, fmt, std::forward<Args>(args)...);
}

template <typename... Args>
inline void log_to(const std::shared_ptr<logger>& lgr, level lv, const source_loc& loc,
                   std::format_string<Args...> fmt, Args&&... args) {
    if (!lgr) return;
    lgr->log(lv, loc, fmt, std::forward<Args>(args)...);
}

// 原样输出：不做格式替换
inline void raw_default(level lv, const source_loc& loc, std::string_view msg) {
    if (auto lgr = default_logger()) lgr->raw(lv, loc, msg);
}

inline void raw_to(logger* lgr, level lv, const source_loc& loc, std::string_view msg) {
    if (!lgr) return;
    lgr->raw(lv, loc, msg);
}

inline void raw_to(const std::shared_ptr<logger>& lgr, level lv, const source_loc& loc,
                   std::string_view msg) {
    if (!lgr) return;
    lgr->raw(lv, loc, msg);
}

}  // namespace detail

}  // namespace lg

// 允许把 lg::level 直接交给 std::format：LOG_INFO("lv={}", lv)
template <>
struct std::formatter<lg::level> : std::formatter<std::string_view> {
    auto format(lg::level lv, std::format_context& ctx) const {
        return std::formatter<std::string_view>::format(lg::to_string(lv), ctx);
    }
};

// ---------------------------------------------------------------------------
// 宏：用法最简，自动带上文件/行号/函数
// ---------------------------------------------------------------------------
#define LG_LOC ::std::source_location::current()

#define LOG_TRACE(...)  ::lg::detail::log_default(::lg::level::trace,    LG_LOC, __VA_ARGS__)
#define LOG_DEBUG(...)  ::lg::detail::log_default(::lg::level::debug,    LG_LOC, __VA_ARGS__)
#define LOG_INFO(...)   ::lg::detail::log_default(::lg::level::info,     LG_LOC, __VA_ARGS__)
#define LOG_WARN(...)   ::lg::detail::log_default(::lg::level::warn,     LG_LOC, __VA_ARGS__)
#define LOG_ERROR(...)  ::lg::detail::log_default(::lg::level::error,    LG_LOC, __VA_ARGS__)
#define LOG_CRITICAL(...) ::lg::detail::log_default(::lg::level::critical, LG_LOC, __VA_ARGS__)

// 指定等级：LOG(lg::level::warn, "x={}", x)
#define LOG(lvl, ...) ::lg::detail::log_default((lvl), LG_LOC, __VA_ARGS__)

// 写具名 logger：LOG_TO(net, lg::level::info, "port={}", 80)
//   net 可以是 logger* 或 shared_ptr<logger>；为空时安全跳过
#define LOG_TO(lgr, lvl, ...) ::lg::detail::log_to((lgr), (lvl), LG_LOC, __VA_ARGS__)

// 原样输出：消息里的 {} 不会被当作占位符，适合打印 JSON / 模板 / 配置片段
//   LOG_RAW_INFO("{\"key\": \"value\"}");
#define LOG_RAW_TRACE(...)  ::lg::detail::raw_default(::lg::level::trace,    LG_LOC, __VA_ARGS__)
#define LOG_RAW_DEBUG(...)  ::lg::detail::raw_default(::lg::level::debug,    LG_LOC, __VA_ARGS__)
#define LOG_RAW_INFO(...)   ::lg::detail::raw_default(::lg::level::info,     LG_LOC, __VA_ARGS__)
#define LOG_RAW_WARN(...)   ::lg::detail::raw_default(::lg::level::warn,     LG_LOC, __VA_ARGS__)
#define LOG_RAW_ERROR(...)  ::lg::detail::raw_default(::lg::level::error,    LG_LOC, __VA_ARGS__)
#define LOG_RAW_CRITICAL(...) ::lg::detail::raw_default(::lg::level::critical, LG_LOC, __VA_ARGS__)
#define LOG_RAW(lvl, ...)   ::lg::detail::raw_default((lvl), LG_LOC, __VA_ARGS__)
#define LOG_RAW_TO(lgr, lvl, ...) ::lg::detail::raw_to((lgr), (lvl), LG_LOC, __VA_ARGS__)

#endif // MWS_MOD_LOGGER
