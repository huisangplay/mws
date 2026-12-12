#pragma once

#ifndef MWS_MOD_LOGGER
#define MWS_MOD_LOGGER
// ===========================================================================
// logger.hpp —— 一个参考 spdlog 的极简单文件 C++20 日志库
//
// 设计目标：
//   * 单文件 header-only，只依赖 C++20 标准库（std::format）
//   * 用法尽量短：lg::init("app.log"); LOG_INFO("x={}", x);
//   * 不追求高性能，全程加锁，简单可读
//
// 功能：
//   * 日志等级：trace / debug / info / warn / error / critical / off
//   * sink：控制台（彩色）/ stderr / 文件（追加）/ 按大小滚动 / 按天 / 按小时
//   * 每个 sink 可单独设置等级过滤
//   * 可配置 pattern（时间 / 等级 / logger 名 / 源码位置 / 线程 / 消息）
//   * 多个具名 logger + 一个默认 logger
//   * 线程安全；宏会自动带上 __FILE__ / __LINE__ / __func__
//   * 格式化失败不会让业务崩溃
//
// 快速上手：
//   #include "logger.hpp"
//
//   int main() {
//       lg::init("logs/app.log");          // 控制台 + 文件（默认 5MB x 3 滚动）
//       LOG_INFO("hello {}", "world");
//       LOG_ERROR("open {} failed", "a.conf");
//       lg::flush();
//   }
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
    // ⭐ std::to_underlying 给出**精确的**底层类型（level : int -> int），
    //    再隐式转成 size_t 做下标。
    //    原来写 static_cast<std::size_t>(lv) 把「下标类型」硬编码进转换里，
    //    读起来像是「level 本来就是 size_t」，容易误解。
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
//
// 生命期约定：source_loc 存的是 string_view，不拥有内存。
// 同步模式下写完即返回，怎么传都安全；
// **异步模式下消息会先在队列里排队**，loc 引用的内存必须活到队列排空。
// LOG_* 系列宏用 __FILE__ / __func__（静态存储期）填充，永远安全；
// 只有手写 source_loc 且引用了局部变量 + 开了异步，才需要自己保证生命期.
//
// ⚠️ 为什么用 std::source_location 而不是自己写结构体：
//
//    C++20 的 std::source_location 就是干这个的（file_name / line /
//    function_name），而且是**标准**类型 ——
//    用户可以传它、可以从自己的库里拿它、可以和别的框架互通。
//
//    以前这里自己写了一个一模一样的 struct，
//    等于在标准库之外又造了一个轮子：
//      * function_name() 返回的是**完整签名**（"void f()"），
//        而 __func__ 返回的是**短名**（"f"）—— 两者输出不一样。
//        这里保留短名（和旧行为一致），见 function_name()。
//
//    现在 source_loc 直接就是 std::source_location 的别名，
//    生命期语义（指向静态存储期）也完全一致 —— 都是不拥有内存的视图。
// ---------------------------------------------------------------------------

// 源码位置 —— 直接用标准类型。
//
// ⚠️ 生命期：std::source_location 持有的是**静态存储期**的字符串
//    （编译器生成的 __FILE__ 常量等），所以它和旧版一样是「不拥有内存」的视图，
//    可以安全地跨线程传递、放进队列。
using source_loc = std::source_location;

// 取「短函数名」（"f" 而不是 "void f()"）。
//
// std::source_location::function_name() 返回完整签名，
// 但日志里通常只想要函数名 —— 所以这里截取到第一个 '(' 之前。
//
// 顶层函数 "main" -> "main"
// 成员函数 "Foo::bar" -> "Foo::bar"
// 模板 "void f<int>(int)" -> "f<int>"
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

// 时间戳是否有效。
//
// 用 year == 0 作为"无效"哨兵，而不是加一个 bool 字段。
// 原因：time_fields 会被整体拷贝（同步路径传参、异步路径塞进 log_msg），
// 多一个 bool 会把结构体从 28 字节撑到 32 字节，热路径上实测差 ~19ns。
// 而合法年份永远不是 0，用它当哨兵既省字节又不会误判。
inline bool time_valid(const time_fields& t) noexcept { return t.year != 0; }

// localtime_s/localtime_r 是纯函数：同一个 time_t 永远得到同样的 tm。
// 但它并不便宜（要读时区、处理夏令时），实测占 now_fields() 的一半耗时。
//
// 高频日志时大量消息落在同一秒内，所以把上次的结果缓存起来，
// 只有跨秒时才真正调用一次 localtime。
//
// 实现要点：**缓存必须是命名空间作用域的 inline thread_local**。
// 写成函数内的 "static thread_local" 会有一次线程安全初始化守卫检查
// （每次调用都要走一遍原子/锁），实测反而比重算还慢（51ns -> 143ns）。
// 放到命名空间作用域后没有守卫，实测 51ns -> 33ns。
struct time_cache {
    // 哨兵值 -1：合法的时间戳不会是 -1，所以绝不会误判成"命中缓存"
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

// Windows 的路径长度限制（MAX_PATH = 260）。
//
// 超过之后普通的 Win32 API 就会失败（错误码 206 = ERROR_FILENAME_EXCED_RANGE）。
// 解法是给绝对路径加上 "\\?\" 前缀，它会绕过长度检查（路径必须是绝对路径、
// 且不能含 ".." 等相对成分）。
//
// 这里只在**确实超长**时才加前缀 —— 否则会改变路径语义，
// 而且 "\\?\" 路径不能被相对路径解析。
inline std::string apply_long_path_prefix(const std::string& path) {
#ifdef _WIN32
    constexpr std::size_t kMaxPath = 260;
    if (path.size() < kMaxPath) return path;
    if (path.rfind("\\\\?\\", 0) == 0) return path;   // 已经加过了

    std::error_code ec;
    auto abs = std::filesystem::absolute(std::filesystem::path(path), ec);
    if (ec) return path;
    std::string s = abs.string();
    if (s.rfind("\\\\?\\", 0) == 0) return s;
    // "\\?\C:\..." —— 去掉路径分隔符的归一化由 absolute 完成
    return "\\\\?\\" + s;
#else
    (void)path;
    return path;
#endif
}

inline void ensure_parent_dir(const std::string& path) {
    std::filesystem::path p(path);
    if (!p.has_parent_path()) return;
    std::error_code ec;
    // 超长路径同样需要 "\\?\" 前缀，否则 create_directories 也会失败
    std::filesystem::create_directories(
        std::filesystem::path(apply_long_path_prefix(p.parent_path().string())), ec);
}

// 生成一个**不与已有文件冲突**的归档名。
//
// 场景：进程重启后跨越了同一个周期，归档名 a.log.2026-10-27 已经存在。
// 直接 rename 会覆盖旧归档（丢掉上一轮的数据），所以要追加序号：
//   a.log.2026-10-27 -> a.log.2026-10-27.1 -> a.log.2026-10-27.2 ...
inline std::string unique_archive_name(const std::string& path, const std::string& tag) {
    std::string candidate = path + "." + tag;
    // 存在性检查也要用长路径形式，否则超长路径下永远认为"不存在"
    if (!std::filesystem::exists(
            std::filesystem::path(apply_long_path_prefix(candidate))))
        return candidate;
    for (int i = 1; i <= 1000; ++i) {
        candidate = path + "." + tag + "." + std::to_string(i);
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

// 抓取当前的操作系统的错误码。
//
// **必须在失败的那一行之后立刻调用** —— GetLastError()/errno
// 是「最后一次失败的系统调用」留下的值，
// 中间任何一次系统调用（fprintf、字符串分配、文件操作……）
// 都可能把它覆盖掉。
//
// 之前 file_sink 报告打开失败时是在 fprintf 之后才取错误码，
// 拿到的经常是毫不相干的值（比如 0，或者「文件不存在」）。
inline unsigned long last_os_error() noexcept {
#ifdef _WIN32
    // GetLastError() 返回 DWORD（在 Windows 上就是 unsigned long），无需转换。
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

// 拼成一次 write 调用，减少对 FILE 内部锁的争用
//
// 关键点：整行必须**一次 fwrite 写完**。
// FILE* 的内部锁只保护单次 fwrite 调用，如果正文和换行分两次写，
// 两个线程并发写 stdout 时就会出现"消息A + 消息B + 换行A + 换行B"的交错。
//
// 常见日志行（<= 512 字节）用**栈上缓冲**拼好再一次写出，零堆分配；
// 只有超长行才落到堆上。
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

    // 慢路径：超长行，拼到堆上再一次写出（保持整行原子性）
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
                // 结尾孤立的 "%-"：当作字面量保留。
                // 注意与上面的"结尾孤立 %"保持一致（都是保留），
                // 否则用户打错一个字符，输出就悄悄少一块，很难排查。
                lit += "%-";
                break;
            }
        }
        // 宽度累加要防两件事：
        //   1. 有符号溢出（"%" + 20 位数字 + "v"）—— 那是 UB，
        //      -O2 下编译器可以基于"不会溢出"做任意假设；
        //   2. 巨额分配 —— "%2147483647v" 会让 out 预留 2GB。
        //
        // 日志的 pattern 是写死的常量，宽度超过几百毫无意义。
        // 这里把上限压到 kMaxWidth，超出的部分直接忽略（不报错、不崩溃），
        // 既消除 UB，也避免一个打错的 pattern 把进程内存吃光。
        constexpr int kMaxWidth = 4096;
        while (i < p.size() && p[i] >= '0' && p[i] <= '9') {
            if (width <= kMaxWidth) width = width * 10 + (p[i] - '0');
            ++i;
        }
        if (width > kMaxWidth) width = kMaxWidth;
        if (i >= p.size()) {
            // "%" + 宽度修饰消化到了字符串结尾（例如 "abc%5"）：
            // 同样当字面量保留，与上面的"结尾孤立 %"、"结尾孤立 %-"一致。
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
                // 未知占位符：原样保留（包括宽度修饰）。
                // 例如 "%5Q" 输出 "%5Q"，而不是静默吞掉 "%5" 只剩 "%Q"。
                // 宁可输出怪东西，也不要悄悄吃掉用户的内容 ——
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

// 线程编号：给每个线程分配一个递增的小整数（1, 2, 3...）。
//
// 比 std::hash<std::thread::id> 好在：
//   * 是正数，负的 hash 值看起来像错误码
//   * 短，日志更紧凑
//   * 同一进程内稳定（跨进程可能重复，但日志本来就只在单进程内有意义）
inline unsigned long thread_number() {
    thread_local unsigned long n = 0;
    static std::atomic<unsigned long> counter{0};
    if (n == 0) n = counter.fetch_add(1, std::memory_order_relaxed) + 1;
    return n;
}

// 把 pattern 渲染的结果**追加到 out 末尾**。
//
// 为什么是"追加"而不是"返回新字符串"：
// 热路径上每条日志都要渲染一次，如果每次都新建 std::string，
// 就要付一次堆分配（实测 ~42ns，占同步热路径 135ns 的三成）。
// 改成往调用方提供的缓冲里追加，调用方可以复用同一块内存
// （clear() 不释放已分配的容量），分配成本就摊薄到接近 0。
//
// out 会被先 clear() 再写入 —— 传入的缓冲只当 scratch 用。
inline void format_pattern_into(std::string& out, const std::vector<segment>& segs,
                                const time_fields& t, level lv,
                                std::string_view name, std::string_view file,
                                int line, std::string_view func,
                                std::string_view msg, bool color) {
    out.clear();
    // 预留一点空间，避免 append 时反复扩容。
    // 但别预留太多：短消息本来能放进 SSO（15 字节），
    // 强行 reserve 会把本来零分配的短消息变成一次堆分配。
    const std::size_t want = msg.size() + 64;
    if (out.capacity() < want) out.reserve(want);

    // 多个宽占位符会叠加（"%4096v%4096v%4096v..."），
    // 极端 pattern 仍可能拼出很大的字符串。这里设一个总长度上限，
    // 超出就停止追加 —— 日志行被截断总好过把进程内存吃光。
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
            // 行号为 0 表示"没有源码位置"（直接调 logger 方法时）：
            // 用 "-" 占位，避免出现 ":0" 这种误导性输出。
            // 注意与 write_locked_ 里 file 的 "-" 占位保持一致。
            // 宽度同样生效（例如 "%5!" 无位置时输出 "    -"），
            // 与其他占位符的宽度语义统一。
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
inline std::string long_path(const std::string& path) {
    return detail::apply_long_path_prefix(path);
}

// ---------------------------------------------------------------------------
// pattern 格式化器
// ---------------------------------------------------------------------------
class pattern_formatter {
public:
    explicit pattern_formatter(std::string_view pattern)
        : pattern_(pattern), segs_(detail::parse_pattern(pattern)) {
        // pattern 里有没有时间占位符？没有的话就不必采集时间戳。
        //
        // now_fields() 要调 system_clock::now() + 时区换算，
        // 哪怕 pattern 只有 "%v"（纯消息），这笔开销也要照付。
        // 统计一次，之后每条日志都能省掉。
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

    // 该 sink 的等级过滤（低于此等级不写入）；默认全部接收
    //
    // ⭐ 用 std::to_underlying 而不是 static_cast<int>：
    //    to_underlying 返回**精确的** underlying type（这里是 int），
    //    而 static_cast<int> 把目标类型硬编码成 int ——
    //    万一以后 level 的底层类型变了（比如改成 uint8_t 省内存），
    //    static_cast<int> 会静默截断/扩宽，to_underlying 不会。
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
    // 注意：不要在外部通过基类指针调用 set_level()——GCC 16.x 在 -O2/-O3 下
    // 会把 make_shared 出来的多态对象内联进调用点，随后错误地认为 atomic
    // store 的目标地址为 0，报 -Wstringop-overflow 误报
    // （"destination object is likely at address zero"）。
    // 在构造期设好等级即可完全避开这个问题。
    explicit sink(level lv = level::trace) noexcept
        : level_(std::to_underlying(lv)) {}

    // 写锁：保护 sink 内部的可变状态（文件句柄、字节计数等）。
    //
    // 为什么需要：logger 各自有锁，但**同一个 sink 可能被多个 logger 共享**
    // （比如给两个模块共用一个文件）。这时两个 logger 的锁互不相关，
    // 底层 ofstream 会被并发写入，导致行内容交错、甚至崩溃。
    // 所以 sink 内部必须自己再上一把锁。
    //
    // 用 std::recursive_mutex 是为了容忍"写入过程中回调 flush"之类的嵌套调用。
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
        // 必须加锁：
        //   stdout/stderr 是**进程级共享**的 FILE*。
        //   即使每个 logger 各有自己的锁，
        //   两个 logger 同时写 stdout 仍然会交错
        //   （表现为一行的前半段和另一行的前半段拼在一起）。
        //
        //   FILE* 内部的锁只保证**单次 fwrite 调用**不被撕裂，
        //   不保证「不同 logger 的两次 fwrite 之间不穿插」。
        //   所以这里用 sink 自带的 write_mtx_ 把整行写入包起来。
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
        // 同 console_sink：stderr 也是进程级共享的 FILE*，必须加锁。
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
        // 锁住整个"写 + 计数 + 滚动"过程：
        // 同一个 sink 被多个 logger 共享时，这把锁保证不会写交错。
        std::lock_guard<std::recursive_mutex> lk(write_mtx_);
        if (!file_.is_open()) {
            // 文件没打开（打开时失败，或滚动后没能重开）。
            // 错误码在**这里**抓已经晚了（open_() 里那次失败早过去了），
            // 但 open_warned_ 会保证只报一次 ——
            // 真正有用的错误码在 open_() 失败时就报掉了。
            report_open_failure_(detail::last_os_error());
            return;
        }
        file_.write(msg.data(), static_cast<std::streamsize>(msg.size()));
        file_.put('\n');
        if (!file_) {  // 磁盘满 / 句柄失效等
            // **先抓错误码，再做别的**：
            // file_.clear() 只是重置流状态，不会改错误码，
            // 但保险起见先把码抓住（fprintf 可能覆盖）。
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
                // **立刻**抓取错误码 —— 不能等到 report_open_failure_ 里再取。
                //
                // 原因：GetLastError()/errno 是「最后一次失败」的残留值，
                // 中间任何一次系统调用（甚至一次 fprintf）都会把它冲掉。
                // 这里 report_open_failure_() 内部还要先 fprintf 路径，
                // 等跑到取错误码那行时，拿到的已经是不相干的值了 ——
                // 排障时看到 "(error=0)" 或者 "(error=2)"（文件不存在）
                // 会把人带偏。
                report_open_failure_(detail::last_os_error());
            }
            return;
        }
        // 追加模式：size_ 必须反映已存在的文件大小，否则滚动阈值会算错
        // 注意：也要用长路径形式，否则超长路径下 file_size 会失败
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
    // os_error 由调用方**在失败现场**抓取 —— 不能在这里再取 GetLastError()：
    // 中间的 fprintf / 字符串操作都可能覆盖它。
    void report_open_failure_(unsigned long os_error) {
        if (open_warned_) return;
        open_warned_ = true;
        // 带上系统错误码，方便区分原因：
        //   2  = 文件不存在（父目录创建失败）
        //   5  = 拒绝访问（权限不足）
        //   3  = 路径未找到
        //   206 = 路径过长（Windows MAX_PATH）
        //   39  = 目录不是空目录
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

        // 从最旧的开始腾位置：删除 .N-1，其余依次后移，最后 a.log -> a.log.1
        //
        // 注意：Windows 的 std::filesystem::rename **不会覆盖已存在的目标**
        // （POSIX 的 rename 会）。所以每次后移前必须先删掉目标文件，
        // 否则 rename 失败会导致归档顺序错乱、日志内容颠倒。
        //
        // 所有路径操作都要用长路径形式，否则超长路径下会失败。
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
        // 不要每写一条日志就算一次时间戳 —— localtime_s 是一次系统调用，
        // 高频日志下开销明显。改成按固定间隔检查一次是否跨周期。
        //
        // 检查间隔必须 < 最小周期（1 小时），否则可能跨周期后迟迟不滚动。
        // 这里用 1 分钟，足够精确，又能把系统调用摊薄 1000 倍以上。
        using namespace std::chrono;
        auto now = steady_clock::now();
        if (now - last_check_ < std::chrono::seconds(60)) return;
        last_check_ = now;

        auto tag = make_tag_();
        if (tag == tag_) return;

        // 跨周期：把当前文件归档为带时间戳的名字，再开一个新的
        file_.close();
        std::error_code ec;

        // 目标名已存在时（进程重启跨越了同一个周期）不能覆盖，
        // 否则会丢掉上一轮归档的数据 —— 改为追加序号生成唯一名。
        std::string archive = detail::unique_archive_name(path_, tag);

        // 路径操作要用长路径形式，否则超长路径下会失败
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
//
// 用函数包一层返回 thread_local 引用 —— 命名空间作用域的
// inline thread_local 变量，每个 TU 有独立实例，header-only 下没问题
// （thread_local 的 inline 变量在所有 TU 间共享，与普通 inline 变量一致）。
inline bool& in_worker_thread() {
    thread_local bool flag = false;
    return flag;
}

// 一条待写的日志
struct log_msg {
    level lv;
    source_loc loc;
    std::string text;
    // 时间戳在**入队时**采集（也就是调用 LOG_* 的时刻）。
    // 如果等到后台线程写盘时才取时间，队列积压时日志的时序会失真，
    // 几百毫秒前的日志会显示成"现在"的时间，排障时非常误导。
    time_fields time;
};

// 队列满时的处理策略
enum class overflow_policy {
    block,   // 阻塞等待空位：保证不丢日志（默认）
    drop,    // 丢弃新消息并计数：不阻塞业务线程，但可能丢日志
    drop_oldest,  // 丢弃最旧的消息，保留最新的
};

// 异步写入器。
//
// 语义：
//   * 业务线程调用 push() 把消息放进有界队列
//   * 后台线程取出消息并真正写进 sink
//   * 队列满时按 overflow_policy 处理（默认 block，保证不丢日志）
//   * 析构 / flush() 会等待队列排空，保证最后几条不丢
class async_writer {
public:
    // sink 列表由调用方（logger）负责同步，writer 只借用
    explicit async_writer(std::size_t queue_size = 8192,
                          overflow_policy policy = overflow_policy::block)
        : capacity_(queue_size ? queue_size : 1024),
          policy_(policy) {
        // ⭐ std::jthread：析构时自动 join。
        //   改造前用 std::thread，如果 stop_() 因为异常没跑到 join，
        //   析构时 joinable() 为真 -> std::terminate() -> 整个进程挂掉。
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
                    // buffered_() 要把"已被消费者取走但还没写完"的消息也算进去，
                    // 否则整体 swap 之后队列看起来是空的，实际占用却远超上限。
                    //
                    // ⚠️ 谓词里必须同时看 stop_requested()：
                    //    消费者可能因为「取消请求」先退出（队列非空时不会，
                    //    但理论上存在 stop_source_ 与 stopping_ 不同步的窗口）。
                    //    如果只看 stopping_，生产者会永远等在这里 -> 死锁。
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
                    // 只有还在队列里的消息才能丢：消费者已经取走的那些正在写，丢不掉。
                    // 所以这里只看 q_。
                    if (q_.size() >= capacity_) {
                        q_.pop_front();
                        ++dropped_;
                    }
                    break;
            }
            q_.push_back(std::move(m));
            // 只有消费者**正在等待**时才需要通知。
            // 每次 push 都 notify_one() 会白白触发线程唤醒，
            // 实测会让入队吞吐从 ~9M/s 掉到 ~3M/s。
            notify = waiting_;
        }
        if (notify) cv_work_.notify_one();
        return push_result::queued;
    }

    // 等待队列排空且当前消息写完（不停止线程）
    void drain() {
        std::unique_lock<std::mutex> lk(mtx_);
        // 注意：光看 q_.empty() 不够 —— 消息可能已被消费者取走但仍在写入中。
        // 必须同时等 in_flight_ 归零，才能保证"已写完"。
        cv_drain_.wait(lk, [this] { return (q_.empty() && in_flight_ == 0) || stopping_; });
    }

    // 排空并停止后台线程
    void stop_() {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (stopping_) return;
            // ⚠️ 顺序很重要：**先**把 stopping_ 置真，**再** request_stop()。
            //    因为消费者的退出条件是 `stopping_ || tok.stop_requested()`，
            //    如果先 request_stop()，消费者可能先看到 token 停了、
            //    但 stopping_ 还是 false —— 虽然现在两个都检查，功能上没问题，
            //    但保持「状态标志先落地」的顺序更符合直觉，也更容易推理。
            stopping_ = true;
        }
        // ⭐ 协作式取消：让消费者立刻从 cv_work_ 醒来
        //   （不用等 notify 的调度延迟）
        stop_source_.request_stop();
        cv_work_.notify_all();
        cv_drain_.notify_all();
        cv_space_.notify_all();
        // ⭐ jthread 析构自动 join（std::thread 需要手写 joinable() 检查）
        //   注意：这里用「赋值一个空 jthread」来触发旧 jthread 的析构 -> join。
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
    // 当前已缓存但还没写完的消息数。
    //
    // 包含两部分：
    //   q_      —— 还在队列里，生产者能看见
    //   spare_  —— 已被消费者取走，正在写盘（in_flight_）
    //
    // 消费者用"整队 swap"取消息后，q_ 会瞬间变空，
    // 但实际占用并没有减少。所以算容量时必须把两部分都算上，
    // 否则队列上限就形同虚设了。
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
            // 复制 handler 后再解锁调用，避免持锁做 IO。
            // 在下面持锁取消息时顺手复制，省掉一次额外的加锁。
            std::function<void(const log_msg&)> h;

            // 批量取：一次最多取 kBatch 条，摊薄锁和唤醒开销。
            // 批处理不会丢消息，只是让后台线程少被唤醒几次。
            {
                std::unique_lock<std::mutex> lk(mtx_);
                waiting_ = true;
                // ⭐ cv_work_ 是 condition_variable_any，
                //   wait(lock, token, pred) 支持被 request_stop() 打断。
                //
                // ⚠️ 重要：wait 返回 false 只说明「谓词为假」，可能是被
                //    stop_token 打断的。此时**必须**检查 tok.stop_requested()
                //    并退出 —— 否则会变成**忙等死循环**：
                //    token 已经停了 -> wait 立刻返回 -> continue -> 再 wait
                //    -> 立刻返回 -> ... CPU 100% 占用，死循环。
                //
                //    这种情况在 stop_() 里 request_stop() 先于 stopping_=true
                //    被观察到时会发生（两个标志不是一个原子操作）。
                cv_work_.wait(lk, tok, [this] { return !q_.empty() || stopping_; });
                waiting_ = false;
                if (q_.empty()) {
                    // ⭐ 取消请求 -> 收尾退出（队列已空，没什么可写的了）
                    if (stopping_ || tok.stop_requested()) break;
                    continue;
                }

                // 把整队 swap 到 spare_（O(1)），锁内不搬任何消息。
                //
                // 锁内逐条 move 会让消费者持锁时间正比于批大小，生产者只能等。
                // 整队 swap 把锁持有时间压到最短。
                //
                // swap 出去的队列头部是最旧的消息，而 drop_oldest 要丢的正是它。
                // 所以 drop_oldest 退回到逐条取。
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
                // 顺手把 handler 也复制出来（此时已经持锁）。
                //
                // handler 与队列在同一把锁内复制，消费者每批只取一次锁。
                h = handler_;
            }
            // 注意：这里**不能**通知 cv_space_。
            //
            // 整队 swap 之后，q_ 变空了但 in_flight_ 变大了 ——
            // 实际占用的位置并没有减少（buffered_ = q_.size() + in_flight_）。
            // 现在就通知，醒来发现还是满的，又得继续等，纯属白唤醒。
            //
            // 真正腾出位置是在**这批写完**之后（in_flight_ 减少），那时候才通知。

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
                // 清空备用队列，但**保留它已分配的内存** ——
                // std::deque::clear() 不会释放内部块的内存，
                // 所以下一轮 swap 回来时可以直接复用。
                spare_.clear();
            }
            // 现在真正腾出了位置（in_flight_ 减少了），唤醒等待空位的生产者
            cv_space_.notify_all();
            cv_drain_.notify_all();
        }
        cv_drain_.notify_all();
    }

    mutable std::mutex mtx_;
    // ⭐ cv_work_ 是 condition_variable_any（不是 condition_variable）
    //   —— 只有它支持 wait(lock, stop_token, pred) 重载，
    //      能被 request_stop() 立刻打断。
    //   cv_drain_ / cv_space_ 保持 condition_variable：
    //   它们等的是「队列状态变化」，不需要 stop_token 打断
    //   （stopping_ 已经在谓词里，而且 stop_() 会 notify_all）。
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
    // ⭐ std::jthread：析构自动 join（std::thread 漏 join -> std::terminate）
    std::jthread worker_;
    // ⭐ 协作式取消源
    std::stop_source stop_source_;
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
        // 析构时必须先停掉后台线程，否则它会访问已析构的 this
        async_on_.store(false, std::memory_order_release);
        // "缴械"只在后台线程里析构时才需要：
        // 正常析构（业务线程）时成员在 drain+stop 完成前都有效，
        // 后台线程必须把队列写完，一个都不能跳过。
        //
        // 只有 sink 在 log() 回调里释放最后一个引用时，
        // ~logger() 才会在后台线程里执行。这时当前这批剩下没写的消息
        // 不能再碰成员（马上就要被销毁了），只能丢弃。
        // 详见 disarmed_ 和 write_now_ 的说明。
        const bool suicide = detail::in_worker_thread();
        if (suicide) disarmed_.store(true, std::memory_order_release);
        auto aw = async_.exchange(nullptr, std::memory_order_acq_rel);
        if (!aw) return;
        dropped_total_.fetch_add(aw->dropped(), std::memory_order_relaxed);
        // 后台线程里不能 drain/stop 自己（死锁自己）。
        // writer 移交给一个临时的回收线程去排空和停止。
        // 剩余没写的消息会被 disarmed_ 跳过（不再碰 this），数据上
        // 会丢掉当前批剩下的几条 —— 但这是"回调里销毁 logger"这种
        // 极端用法的代价，总比挂死进程或 UAF 好。
        if (suicide) {
            // ⚠️ 必须先清空 handler，再移交。
            //   handler 捕获的是 `this`；~logger() 返回后对象就没了，
            //   回收线程 drain() 队列里剩余消息时若有 handler，
            //   write_now_ 会解引用已销毁的 this（UAF）。
            //   后台线程里不会并发复制 handler（只有当前这条 drain 线程在跑），
            //   所以这里清掉就是彻底的 —— 后续消息直接丢弃。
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
        // 同步更新热路径用的提示位。
        // 注意：提示位必须**在锁内**更新，且用 release 语义 ——
        // 这样锁外读到的 needs_time_hint_ 一定对应某个已发布的 formatter_，
        // 不会出现"提示位说有时间，但实际用的 formatter 没有"的情况。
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
        // ⭐ 用 std::erase_if（C++20）而不是手写 erase(remove(...)) ——
        //    手写版一旦写错迭代器范围就是 UB，std::erase_if 没有这种失配空间。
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

    // 当前生效的配置摘要 —— 排查"日志为什么没输出"时很有用。
    //
    //   logger: default
    //   level: info   flush_level: error   async: off
    //   pattern: [%Y-%m-%d %H:%M:%S.%e] [%^%-5l%$] [%n] %v
    //   sinks:
    //     - console  level=info   color=yes
    //     - file     level=trace  color=no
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
        // 后台线程里调 flush() 会死锁自己（drain 等自己写完，
        // 但自己卡在这里）。检测到就直接返回，见 write_now_ 的说明。
        if (detail::in_worker_thread()) return;
        // 异步模式：先等队列排空，再刷 sink
        // 注意：async_ 的读取也要加锁，否则和 set_async() 竞争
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
    // 开启后，业务线程只把消息入队，实际写盘由后台线程完成。
    //
    // overflow 决定队列满时的行为：
    //   block（默认）    等待空位，保证不丢日志，但会阻塞业务线程
    //   drop             丢弃新消息并计数，不阻塞业务线程
    //   drop_oldest      丢弃最旧的消息，保留最新的
    void set_async(bool on, std::size_t queue_size = 8192,
                   detail::overflow_policy overflow = detail::overflow_policy::block) {
        // 注意：启停异步 writer 时**不能持有 mtx_**。
        // 后台线程写日志需要 mtx_，如果这里持锁等 drain()，就会死锁。
        //
        // 后台线程里调 set_async(false) 会死锁自己（drain 等自己写完当前批，
        // 但自己卡在这里永远写不完）。检测到就直接返回 ——
        // 在写线程里改开关是无操作，总比挂死进程好。
        if (detail::in_worker_thread()) return;
        if (on) {
            if (async_on_.load(std::memory_order_acquire)) return;
            auto w = std::make_shared<detail::async_writer>(queue_size, overflow);
            w->set_handler([this](const detail::log_msg& m) { write_now_(m); });
            // 顺序很重要：先发布 writer，再置 async_on_。
            // 反过来的话，热路径会看到 async_on_ == true 但 writer 还没就绪，
            // 那条日志就会掉进同步路径（不丢，但失去了异步的意义）。
            async_.store(w, std::memory_order_release);
            async_on_.store(true, std::memory_order_release);
        } else {
            // 先把 writer 取出来（换出 nullptr，让新日志走同步路径），
            // 然后在锁外排空并停止。
            //
            // 顺序：先清 async_on_（让新日志走同步路径），再换出 writer。
            auto aw = async_.exchange(nullptr, std::memory_order_acq_rel);
            async_on_.store(false, std::memory_order_release);
            if (!aw) return;
            // 把丢弃计数留下来 —— writer 一销毁就查不到了，
            // 而用户往往正是在关掉异步之后才想看"这一轮丢了多少条"。
            dropped_total_ += aw->dropped();
            aw->drain();
            aw->stop_();
        }
    }

    bool is_async() const {
        return async_on_.load(std::memory_order_acquire);
    }

    // 异步模式下被丢弃的消息数（队列满导致）。
    //
    // 包含**已经关闭的**异步阶段累计的丢弃数 ——
    // 用户通常正是在关掉异步之后才想看"这一轮丢了多少条"，
    // 那时 writer 已经销毁，只查它就永远得到 0。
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
        // 时间戳在这里采集：同步/异步模式下都代表"调用 LOG_* 的时刻"
        //
        // 但如果 pattern 里没有时间占位符（纯 "%v" 之类），根本用不到时间，
        // 就别白花这个钱 —— now_fields() 要做时钟读取 + 时区换算。
        //
        // 这里读的是 needs_time_hint_（一个普通的 atomic<bool>），
        // **不是** formatter_ 本身。formatter_ 是非原子的 shared_ptr，
        // 在这里读会和 set_pattern() 里的写形成数据竞争（UB），
        // 所以热路径只碰这个可以安全读的提示位。
        //
        // 提示位与真正用于格式化的 formatter 可能不一致（set_pattern
        // 恰好在两者之间执行）。所以格式化阶段会检查时间戳是否有效，
        // 无效且当前 pattern 需要时间时就地补采一次 ——
        // 这样永远不会渲染出 0000-00-00 这种垃圾时间。
        detail::time_fields tf{};
        if (needs_time_hint_.load(std::memory_order_acquire)) {
            tf = detail::now_fields();
        }

        // ---- 异步热路径 ----
        // 这里**绝不能持有 mtx_**：后台线程写日志时要拿 mtx_，
        // 如果生产者也要拿，两边就被串行化了 —— 异步反而比同步还慢。
        //
        // 先用一个普通的 atomic<bool> 判断是否开了异步：
        // std::atomic<std::shared_ptr> 的 load **不是无锁的**
        // （标准允许实现用内部锁，实测 is_lock_free() == false，
        //  单次 load 要 ~21ns），而同步模式占绝大多数情况，
        // 不该为"大概率不会发生的事"付这个钱。
        // 只有确实开了异步，才去 load 那个 shared_ptr。
        //
        // 后台线程自己产生的日志（sink 回调里打日志）不入队：
        // 队列满时 worker 会等自己腾位置，永远卡住。这类日志走同步路径。
        //
        // push() 返回 closed 表示写入器正在停止，消息没有入队，
        // 同样走同步路径写出，避免和 set_async(false) 竞争时丢消息。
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

    // 实际写入（调用方必须已持有 mtx_，或处于后台线程中）
    //
    // 重入说明：自定义 sink 完全可能在 log() 里回调同一个 logger
    // （比如"日志写失败就打个告警"）。这时 mtx_ 是递归锁，能重入进来，
    // 但共享渲染缓冲 plain_/colored_ 会被内层 clear() 掉，
    // 导致外层那条日志的内容被内层覆盖。
    //
    // 所以用 write_depth_ 记录进入深度：
    //   深度 0（最外层）-> 用共享缓冲（复用分配，热路径快）
    //   深度 >0（重入）  -> 用局部缓冲（内容独立，安全）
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

        // 时间戳兜底：热路径按提示位决定要不要采时间，但真正格式化时用的
        // formatter 可能刚被 set_pattern() 换过 —— 两者的"需不需要时间"
        // 可能不一致。这里补一次，保证 formatter 需要时间时一定有值。
        //
        // 补采会略微推迟时间戳（差几微秒），但绝不会渲染出 0000-00-00。
        //
        // 判据用 needs_time_hint_ 而不是 formatter_->needs_time()：
        // 两者在锁内是同步更新的（set_pattern 在锁内改 formatter_ 的同时
        // 改提示位），所以锁内读提示位等价于读 formatter_ 的属性，
        // 但省掉一次 shared_ptr 解引用（热路径上实测差 ~19ns）。
        detail::time_fields tf = tf_in;
        if (!detail::time_valid(tf) && needs_time_hint_.load(std::memory_order_relaxed)) {
            tf = detail::now_fields();
        }

        // 只有真的需要彩色/纯文本时才格式化对应版本
        //
        // 遍历的是调用时刻的列表快照（shared_ptr 拷贝，不分配内存）。
        // sink 在 log() 回调里可能 add/remove/clear，那只会替换 sinks_
        // 指针，不会影响本次遍历：快照在本次写入结束前一直有效。
        // 回调里新加的 sink 从**下一条**日志开始生效。
        const auto snapshot = sinks_;
        bool need_color = false, need_plain = false;
        for (auto& s : *snapshot) {
            if (!s->should_log(lv)) continue;
            (s->wants_color() ? need_color : need_plain) = true;
        }
        if (!need_color && !need_plain) return;

        // 渲染缓冲复用：最外层用 plain_/colored_ 这两个共享成员，
        // 跨调用复用已分配的容量，clear() 不会释放内存。
        //
        // 为什么安全：write_locked_ 的两个调用点（同步路径 write()、
        // 异步回调 write_now_()）都持有 mtx_，所以同一时刻只有一个线程
        // 在用这两个缓冲，不会互相踩。
        //
        // 重入时（nested）改用局部缓冲：内层 clear() 不能破坏外层
        // 正在使用的共享缓冲。
        //
        // 收益：每条日志省掉 1~2 次堆分配（实测 ~42ns）。
        std::string local_plain, local_colored;
        std::string& plain = nested ? local_plain : plain_;
        std::string& colored = nested ? local_colored : colored_;
        bool plain_done = false, color_done = false;

        // 函数名（短名）：std::source_location::function_name() 给的是完整签名，
        // 这里截成 "Foo::bar" 这样的短名 —— 和旧版 __func__ 的输出保持一致。
        std::string_view func = short_function_name(loc.function_name());

        // ⚠️ std::source_location::line() 返回 uint_least32_t（无符号），
        //    而 format_into 收的是 int（有符号）。
        //    源文件行号不可能超过 INT_MAX，所以这里转换是安全的 ——
        //    但要显式转换，否则 -Wsign-conversion 会报警。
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

        // error 及以上自动 flush，避免崩溃时丢日志
        // 注意 flush 也要包在 try 里：用户自定义的 sink 可能在 flush 时抛异常，
        // 不应该让日志调用变成崩溃点。
        //
        // 同样遍历快照：sink 可能在 log() 回调里改过 sinks_，
        // 直接遍历会有迭代器失效的风险。
        if (lv >= flush_level())
            for (auto& s : *snapshot) {
                try {
                    s->flush();
                } catch (...) {
                    // 忽略 flush 异常
                }
            }
    }

    // 后台线程回调
    //
    // 重入保护：自定义 sink 可能在 log() 里回调 logger 的管理方法
    // （set_async / flush / shutdown 等）。这些方法都要等后台线程配合
    // （drain / join），但调用者自己就是后台线程 —— 等自己干完活，
    // 永远等不到，直接死锁。
    //
    // 所以回调期间立一个 thread_local 旗子，管理方法看到旗子就直接返回
    // （不做任何事）。语义："后台线程里改异步开关是无操作"，
    // 总比把整个进程挂死好。
    //
    // disarmed_ 检查：析构时（~logger）会先置位这个标志。
    // 后台线程当前这批剩下没写的消息直接跳过，不再碰任何成员 ——
    // 因为成员马上就要被销毁了，碰就是 UAF。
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
    // "缴械"标志：~logger() 置位，后台线程看到就跳过剩余消息。
    //
    // 场景：sink 在 log() 回调里释放了最后一个 logger 引用，
    // ~logger() 在后台线程里执行。当前这批剩下没写的消息不能再碰成员
    // （马上就要被销毁了），所以直接丢弃。代价是丢几条日志，
    // 但避免了 UAF 和死锁。
    //
    // 注意：这是 atomic 而不是 bool —— write_now_ 可能和 ~logger()
    // 并发（不同线程），无锁读写 bool 是数据竞争。
    std::atomic<bool> disarmed_{false};
    // formatter 只在 mtx_ 内读写。
    // 注意它是**非原子**的 shared_ptr —— 热路径不能直接读它，
    // 否则会和 set_pattern() 形成数据竞争（UB）。
    std::shared_ptr<const pattern_formatter> formatter_;
    // 热路径用的提示位："当前 pattern 是否需要时间戳"。
    //
    // 单独用 atomic<bool> 是为了让热路径不必碰 formatter_：
    //   * atomic<shared_ptr> 的 load 不是无锁的（实测 ~21ns），
    //     而这个库刚把热路径从 212ns 优化到 139ns，不能再搭进去 21ns；
    //   * 非原子 shared_ptr 的并发读写是 UB，必须避免。
    //
    // 用 release/acquire 配对：写端在锁内更新（先发布 formatter_，
    // 再更新提示位），读端 acquire 读到提示位时，
    // 保证能看到对应的 formatter_（虽然读端并不直接用它）。
    //
    // 提示位与实际 formatter 可能短暂不一致 —— 那种情况下格式化阶段
    // 会补采一次时间戳（见 write_locked_），保证不渲染出垃圾时间。
    std::atomic<bool> needs_time_hint_{false};
    // sink 列表采用写时复制（copy-on-write）：修改时构造新列表并替换指针，
    // 旧列表若仍被某次写入持有，会保持有效直到该次写入结束。
    // 所有读写都在 mtx_ 下进行。
    using sink_list = std::vector<std::shared_ptr<sink>>;
    std::shared_ptr<const sink_list> sinks_ = std::make_shared<const sink_list>();
    // 用 atomic<shared_ptr>：异步热路径要无锁地取到 writer。
    std::atomic<std::shared_ptr<detail::async_writer>> async_;
    // 快速判断"是否开了异步"。
    //
    // atomic<shared_ptr> 的 load 不是无锁的（标准允许实现用内部锁，
    // 实测 is_lock_free() == false，单次 load ~21ns）。
    // 同步模式是绝大多数情况，用这个普通 atomic<bool> 先挡一层，
    // 让同步热路径完全不必碰那个 shared_ptr。
    std::atomic<bool> async_on_{false};
    // 已经结束的异步阶段累计丢弃的条数（writer 销毁后仍可查询）
    std::atomic<std::size_t> dropped_total_{0};
    // logger 的状态锁。
    //
    // 用 recursive_mutex 而不是 mutex：自定义 sink 完全可能在 log() 里
    // 回调同一个 logger（"写失败就打个告警"），普通 mutex 会直接死锁。
    // 递归锁允许这种重入，代价只有 ~2ns/次（实测），可以接受。
    //
    // 重入时的正确性由 write_locked_ 里的 write_depth_ 保证：
    // 内层调用改用局部缓冲，不会破坏外层正在用的共享缓冲。
    mutable std::recursive_mutex mtx_;

    // ---- 冷数据：放在对象末尾，避免挤占热路径字段的 cache line ----
    //
    // 热路径（同步 write() 和异步入队）只读 level_ / needs_time_hint_ /
    // async_on_ / async_ 这些字段。渲染缓冲和深度计数只在持锁时用，
    // 属于冷数据 —— 放在前面会把 async_ 挤到另一条 cache line，
    // 实测让异步入队慢了 ~40ns。
    //
    // 渲染缓冲：跨调用复用已分配的容量，避免每条日志都新建 string。
    //
    // 只在持有 mtx_ 时访问（见 write_locked_ 的两个调用点），
    // 所以不需要额外的同步。
    //
    // 注意：这两个缓冲的内容在日志写完之前一直有效 ——
    // sink 的 log() 是同步调用，所以不会出现"上一条日志的内容被下一条覆盖"。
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

// 注册表存 weak_ptr：
// 注册表不应该让 logger 永远存活，否则
//   * logger 里的后台线程（异步模式）永远不会退出，进程退出时挂住
//   * 文件句柄 / 内存一直被占着
// 用户自己持有的 shared_ptr 才是 logger 的真正生命周期。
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

// 用 atomic<shared_ptr> 保存默认 logger：
// 读路径不需要拿 registry 锁，避免每条日志都在全局锁上排队
inline std::atomic<std::shared_ptr<logger>>& default_logger_slot() {
    static std::atomic<std::shared_ptr<logger>> slot;
    return slot;
}

// shutdown 标记：关闭后不再自动重建默认 logger，
// 否则用户调用 shutdown() 后再打日志会莫名其妙又开始往控制台输出。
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

    // 慢路径：槽位是空的，要创建。
    //
    // 这里**必须在持锁后重新检查一次 shutdown 标志**。
    //
    // 原因：init() 的流程是"先清标志 -> 造 logger -> 最后填槽位"。
    // 在"清标志"和"填槽位"之间，槽位是空的而标志为 false，
    // 并发的 default_logger() 会走到这里，**重建一个带 console_sink 的
    // 默认 logger** 并抢先写进槽位。等 init() 填槽位时它已被换出，
    // 但它已经往控制台写过东西了 —— 用户明明 init(console=false)，
    // 控制台却冒出了日志。
    //
    // 持锁后复查标志就能堵住这个窗口：shutdown() 会先置标志再清槽位，
    // 所以只要在锁内看到标志为 true，就一定已经处于"关闭后"的状态。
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
    // 旧 logger 如果开了异步模式，它的后台线程必须停掉，
    // 否则重复 init() 会留下一堆"僵尸"线程一直跑到进程结束。
    // 注意：要在锁外做（set_async 内部会等 drain）。
    if (old && old != l) {
        old->set_async(false);
        old->flush();
    }
}

// 安装默认 logger，**同时**清除 shutdown 标志（即"恢复日志系统"）。
//
// 关键：清标志和填槽位必须在**同一把锁里**完成。
//
// 否则会留下一个窗口：标志已清（false）但槽位还是空的，
// 并发的 default_logger() 会看到"标志=false 且 槽位为空"，
// 于是**重建一个带 console_sink 的默认 logger** 并抢先写进槽位。
// 等这里填槽位时它已被换出 —— 但它已经往控制台写过东西了。
// 表现为：用户 init(console=false) 明确关了控制台输出，
// 控制台却莫名其妙冒出日志。
inline void set_default_logger_and_resume(std::shared_ptr<logger> l) {
    std::shared_ptr<logger> old;
    {
        std::lock_guard<std::mutex> lk(detail::registry_mutex());
        // 先填槽位，再清标志 —— 顺序反了又会开出同样的窗口。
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

// 关闭所有 logger：停止后台线程、刷新缓冲。
// 异步模式下建议在 main 结尾显式调用一次，确保最后几条日志落盘。
//
// 关闭后再次调用 LOG_* 不会重新创建默认 logger（否则会突然又开始往控制台刷），
// 日志会被静默丢弃。要恢复请重新调用 lg::init()。
inline void shutdown() {
    // 顺序很关键：**标志必须先置位**，再清空槽位。
    //
    // 反过来会有一个竞态窗口：槽位已清空但标志还没置位时，
    // 并发的 default_logger() 会看到 "标志=false 且 槽位为空"，
    // 于是**新建一个带 console_sink 的默认 logger** 并写回槽位。
    // 结果是 shutdown 之后控制台又开始冒日志 —— 用户明确关掉的输出自己回来了。
    //
    // 先置位标志之后，default_logger() 直接返回 nullptr，
    // 不会再重建任何 logger。代价是"标志置位"和"槽位清空"之间
    // 可能漏掉一次默认 logger 的创建（消息被静默丢弃），
    // 这个方向是安全的：宁可少建，不能多建。
    //
    // 置标志和清槽位都在 registry_mutex 下完成，
    // 与 default_logger() 的慢路径（持锁后复查标志）互斥，
    // 所以不会留下"标志为 false 但槽位为空"的中间状态。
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
    // 保留文件数（含当前）。1 表示不保留历史归档：
    // 达到 max_size 后直接清空当前文件重来（绝不清归档，因为没有归档）。
    // 注意：改成 rotating_file_sink 的 max_files=1 语义，max_size 始终生效。
    std::size_t max_files = 3;
    rotate_policy policy = rotate_policy::size;  // 文件轮转策略
    bool async = false;                     // 是否启用异步写入（后台线程）
    std::size_t queue_size = 8192;           // 异步队列容量
    detail::overflow_policy overflow = detail::overflow_policy::block;  // 队列满时策略
};

// 构建器：链式设置配置，顺序无关，避免指定初始化器必须按声明顺序的坑。
//
//   lg::init(lg::cfg()
//              .file("logs/app.log")
//              .level(lg::level::debug)
//              .max_size(1 << 20));
//
// 或者直接传给 init：
//   lg::init(lg::cfg().file("app.log").async(true));
class cfg {
public:
    // 注意：这里用 using 别名避免 "level" 既是成员函数名又是类型名。
    using lvl = lg::level;
    // config 的字段名和这里的 setter 名同名（console / color / file ...），
    // 因此通过 out() 访问，避免 c_.console 被解析成本类的成员函数。
    config& out() noexcept { return c_; }
    const config& out() const noexcept { return c_; }

    cfg& file(std::string v) { out().file = std::move(v); return *this; }
    cfg& pattern(std::string_view v) { out().pattern = std::string(v); return *this; }
    cfg& level(lvl v) { out().lv = v; return *this; }
    cfg& flush_level(lvl v) { out().flush_lv = v; return *this; }
    cfg& console(bool v = true) { out().console = v; return *this; }
    // 注意：不能叫 stderr —— Windows 的 wingdi.h 会把它定义成宏
    // （#define stderr GetStdHandle(STD_ERROR_HANDLE)）。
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
    // 注意：**不要**在这里调 set_shutdown_flag(false)。
    // 那是 init() 早期版本的写法，会和"最后才填槽位"之间开出一个窗口：
    // 标志已清但槽位为空 -> 并发的 default_logger() 重建一个带 console_sink
    // 的默认 logger 抢先写进槽位 -> 用户 init(console=false) 却仍有控制台输出。
    //
    // "恢复日志系统"（清标志）和"填槽位"改由 set_default_logger_and_resume()
    // 在同一把锁里完成，见那里的说明。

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
        // 等级在构造时给出（不要构造完再通过基类指针 set_level，
        // 否则会触发 GCC 的 -Wstringop-overflow 误报）
        //
        // 始终用 rotating_file_sink，即使 max_files <= 1。
        // max_files=1 的语义是"到上限就清空重来"，max_size 始终生效。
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
                // 理论上到不了（enum class 只有 3 个值），
                // 但 config 可能来自反序列化/外部输入，值可能非法。
                // 这里兜底成 size 策略，别让用户的文件 sink 静默消失。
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
// 注意这里用模板 + SFINAE 而不是直接写 init(const cfg&)：
// 如果是普通重载，lg::init({}) 会同时匹配 init(const config&) 和
// init(const cfg&) -> 二义性，编译不过。
//
// 改成模板后，{} 推导不出模板参数 C，这个重载会被 SFINAE 排除，
// 只剩 init(const config&) 匹配 —— lg::init({}) 就能正常编译了。
template <typename C, typename = std::enable_if_t<std::is_same_v<std::decay_t<C>, cfg>>>
inline std::shared_ptr<logger> init(C&& c) { return init(c.get()); }

// 默认 logger 的常用转发
// 注意：shutdown() 之后 default_logger() 返回 nullptr，这里统一做空指针保护。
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
// __LINE__ 本身就是 int 类型，不需要 static_cast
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
