// ===========================================================================
// mws_http.hpp -- HTTP 协议头语义（Range / ETag / 条件请求）
//
//   #include "mws.hpp"     // 已经自动包含本文件
//
// 纯 HTTP 协议规则（RFC 9110 / RFC 7233），不依赖 uWS 或服务端类型，
// 客户端和单元测试都可以直接复用。
//
// 提供（均在 mws::detail）：
//   ByteRange / parse_range() / make_content_range()
//   normalize_etag() / if_none_match() / if_range_ok() / file_etag()
//   content_type_param() / content_type_boundary()
// ===========================================================================
#pragma once

#ifndef MWS_MOD_HTTP
#define MWS_MOD_HTTP

#include "mws_str.hpp"

#include <charconv>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mws {
namespace detail {

// ===========================================================================
// Range 解析（RFC 7233）
//
// 支持：
//   Range: bytes=0-499     前 500 字节
//   Range: bytes=500-999   第 500 到 999 字节
//   Range: bytes=-500      最后 500 字节（后缀范围）
//   Range: bytes=500-      从 500 字节到结尾（开区间）
//
// 多范围（multipart/byteranges）不支持 —— 返回 invalid，
// 由调用方决定是回 200（忽略 Range）还是回 416。
// ===========================================================================
struct ByteRange {
    size_t offset = 0;    // 起始偏移
    size_t length = 0;    // 长度
    bool valid = false;   // 是否是可满足的范围
};

// 把 unsigned long long 收窄成 size_t。
//
// 64 位下两者同宽，static_cast 是恒等转换（GCC 会报 -Wuseless-cast）；
// 32 位下才是真实收窄。if constexpr 让编译器只看到当前平台需要的分支。
[[nodiscard]] constexpr size_t narrow_size(unsigned long long v) noexcept {
    if constexpr (sizeof(size_t) < sizeof(unsigned long long)) {
        return static_cast<size_t>(v);
    } else {
        return v;
    }
}

[[nodiscard]] inline ByteRange parse_range(std::string_view header, size_t total_size) {
    ByteRange out;
    if (header.empty()) return out;

    constexpr std::string_view kBytes = "bytes=";

    // 忽略前导空格
    size_t i = 0;
    while (i < header.size() && (header[i] == ' ' || header[i] == '\t')) ++i;
    if (header.substr(i, kBytes.size()) != kBytes) return out;
    i += kBytes.size();

    std::string_view spec = header.substr(i);
    // 多范围：只取第一个
    if (auto comma = spec.find(','); comma != std::string_view::npos) {
        spec = spec.substr(0, comma);
    }

    size_t dash = spec.find('-');
    if (dash == std::string_view::npos) return out;

    std::string_view first = spec.substr(0, dash);
    std::string_view last = spec.substr(dash + 1);

    auto all_digits = [](std::string_view s) {
        if (s.empty()) return false;
        for (char c : s) {
            if (c < '0' || c > '9') return false;
        }
        return true;
    };

    // 把「纯数字」的 string_view 解析成 unsigned long long。
    //
    // 用 from_chars（不构造临时 string；溢出可与真实值区分）。
    // 返回值：ok 表示解析成功；overflow 表示数字太大（当成 ULLONG_MAX）。
    // 调用方已用 all_digits 校验过，不会有 invalid_argument。
    enum class NumParse { ok, overflow };
    auto parse_u64 = [](std::string_view s) -> std::pair<NumParse, unsigned long long> {
        unsigned long long v = 0;
        auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
        if (ec == std::errc::result_out_of_range) return {NumParse::overflow, 0};
        if (ec != std::errc{}) return {NumParse::overflow, 0};
        if (ptr != s.data() + s.size()) return {NumParse::overflow, 0};
        return {NumParse::ok, v};
    };

    if (first.empty() && last.empty()) return out;

    if (first.empty()) {
        // 后缀范围：bytes=-N -> 最后 N 字节
        if (!all_digits(last)) return out;
        auto [ns, n_raw] = parse_u64(last);
        if (ns == NumParse::ok && n_raw == 0) return out;   // "-0" 不可满足
        // 溢出的 N 语义上「大于文件大小」-> 取整个文件，
        // 所以用 total_size 作为上界就够了（下面会夹紧）。
        unsigned long long n = (ns == NumParse::overflow) ? ~0ULL : n_raw;
        // 文件是空的 -> 不可满足
        //
        // n 会被夹到 total_size；若 total_size == 0，n 变成 0，
        // 此时返回 valid 会让上层发出非法的 Content-Range: bytes 0--1/0。
        if (total_size == 0) return out;
        if (n > total_size) n = total_size;
        out.offset = total_size - static_cast<size_t>(n);
        out.length = static_cast<size_t>(n);
        out.valid = true;
        return out;
    }

    if (!all_digits(first)) return out;
    auto [ss, start_raw] = parse_u64(first);
    // 起点溢出了 -> 必然 >= total_size -> 不可满足
    if (ss == NumParse::overflow) return out;
    unsigned long long start = start_raw;
    if (start >= total_size) return out;  // 不可满足

    unsigned long long end;
    if (last.empty()) {
        end = total_size - 1;   // 开区间
    } else {
        if (!all_digits(last)) return out;
        auto [es, end_raw] = parse_u64(last);
        // 终点溢出了 -> 按「一直到文件末尾」处理（RFC 9110 §14.1.1：
        // 最后一字节位置之后的范围是无界的，等价于 open-ended）。
        end = (es == NumParse::overflow) ? ~0ULL : end_raw;
        if (end < start) return out;
        if (end >= total_size) end = total_size - 1;
    }

    out.offset = static_cast<size_t>(start);
    // end - start + 1 是 unsigned long long：64 位下用 narrow_size 走恒等赋值
    // （避免 -Wuseless-cast），32 位下才真实收窄。
    out.length = narrow_size(end - start + 1);
    out.valid = true;
    return out;
}

// 生成 Content-Range 的值：bytes START-END/TOTAL
[[nodiscard]] inline std::string make_content_range(const ByteRange& r, size_t total_size) {
    // 零长度范围不可满足（RFC 9110 §14.4），上层应回 416；
    // 这里防御性地输出 "bytes */TOTAL"。
    std::string out = "bytes ";
    if (r.length == 0) {
        out += "*/";
        append_int(out, total_size);
        return out;
    }
    append_int(out, r.offset);
    out += '-';
    append_int(out, r.offset + r.length - 1);
    out += '/';
    append_int(out, total_size);
    return out;
}

// 归一化 ETag：去 W/ 前缀、去两端双引号
[[nodiscard]] inline std::string normalize_etag(std::string_view v) {
    while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.remove_prefix(1);
    while (!v.empty() && (v.back() == ' ' || v.back() == '\t')) v.remove_suffix(1);
    if (v.size() >= 2 && (v[0] == 'W' || v[0] == 'w') && v[1] == '/') {
        v.remove_prefix(2);
    }
    if (v.size() >= 2 && v.front() == '"' && v.back() == '"') {
        v.remove_prefix(1);
        v.remove_suffix(1);
    }
    return std::string(v);
}

// If-None-Match 匹配（支持 * 和逗号分隔的列表）
[[nodiscard]] inline bool if_none_match(std::string_view header, std::string_view etag) {
    if (header.empty()) return false;
    if (header == "*") return true;
    std::string needle = normalize_etag(etag);
    while (!header.empty()) {
        auto comma = header.find(',');
        auto item = header.substr(0, comma);
        if (normalize_etag(item) == needle) return true;
        if (comma == std::string_view::npos) break;
        header.remove_prefix(comma + 1);
    }
    return false;
}

// If-Range 匹配（只有强 ETag 精确匹配时才按 Range 处理）
[[nodiscard]] inline bool if_range_ok(std::string_view header, std::string_view etag) {
    if (header.empty()) return true;
    // If-Range 必须是强 ETag（不能是 W/ 前缀）
    if (header.size() >= 2 && (header[0] == 'W' || header[0] == 'w')) return false;
    return normalize_etag(header) == normalize_etag(etag);
}

// 计算文件的 ETag（size + mtime）
[[nodiscard]] inline std::string file_etag(const std::filesystem::path& p,
                              uintmax_t& size_out) {
    std::error_code ec;
    size_out = std::filesystem::file_size(p, ec);
    if (ec) return {};
    auto mt = std::filesystem::last_write_time(p, ec);
    if (ec) return {};
    auto stamp = std::chrono::duration_cast<std::chrono::seconds>(
                     mt.time_since_epoch()).count();
    std::string out = "\"";
    append_int(out, size_out);
    out += '-';
    append_int(out, stamp);
    out += '"';
    return out;
}

// ===========================================================================
// Content-Type 参数解析
//
// Content-Type 的结构（RFC 9110 §8.3）：
//   type "/" subtype *( OWS ";" OWS parameter )
//   parameter = token "=" ( token / quoted-string )
//
// 例如：
//   multipart/form-data; boundary=----WebKitFormBoundaryXYZ
//   text/plain; charset="utf-8"
//
// quoted-string 里的 ";" 不算分隔符，不能简单按 ';' 切。
// ===========================================================================

// 取 Content-Type 的 media type（去掉所有参数）。
//
//   "text/plain; charset=utf-8"  ->  "text/plain"
//
// media type 大小写不敏感，需要比较时请用 iequals()。
[[nodiscard]] inline std::string_view content_type_media(std::string_view ct) {
    size_t semi = ct.find(';');
    if (semi == std::string_view::npos) return ct;
    return ct.substr(0, semi);
}

// Media type 大小写不敏感比较（自动去掉参数）—— 不分配、不拷贝。
//   content_type_is("Application/JSON; charset=utf-8", "application/json") == true
[[nodiscard]] inline bool content_type_is(std::string_view ct, std::string_view token) {
    return iequals(content_type_media(ct), token);
}

// Expect: 100-continue 的值判断（大小写不敏感）。
[[nodiscard]] inline bool expect_continue_value(std::string_view v) {
    return istarts_with(v, "100-continue");
}

// 是否 JSON 媒体类型：application/json | text/json | *+json（RFC 9110 §8.5.2）。
[[nodiscard]] inline bool content_type_is_json(std::string_view ct) {
    std::string_view mt = content_type_media(ct);
    if (mt.size() < 5) return false;
    if (iequals(mt, "application/json") || iequals(mt, "text/json")) return true;
    return mt.size() > 5 && iequals(mt.substr(mt.size() - 5), "+json");
}

// 取 Content-Type 的某个参数值（参数名大小写不敏感）。
//
//   content_type_param("text/plain; charset=utf-8", "charset")  ->  "utf-8"
//   content_type_param("multipart/form-data; boundary=\"a;b\"", "boundary")
//                                                              ->  "a;b"
//
// 找不到返回空字符串。
//
// 返回 std::string 而不是 string_view：quoted-string 去转义需要分配，
// 返回 view 会指向局部 string（悬垂）。
// 不含转义符时 std::string 走 SSO，无堆分配。
// quoted-string 去转义：无反斜杠时零额外分配（SSO），有则分配新串。
[[nodiscard]] inline std::string unescape_quoted_value(std::string_view value) {
    if (value.find('\\') == std::string_view::npos) return std::string(value);
    std::string out;
    out.reserve(value.size());
    for (size_t k = 0; k < value.size(); ++k) {
        if (value[k] == '\\' && k + 1 < value.size()) ++k;
        out += value[k];
    }
    return out;
}

[[nodiscard]] inline std::string content_type_param(std::string_view ct,
                                           std::string_view name) {
    // 跳过 media type 和它后面的 ';'（如果第一个 ';' 之前就是 name，不匹配）
    size_t i = ct.find(';');
    if (i == std::string_view::npos) return {};

    while (i != std::string_view::npos) {
        ++i;  // 跳过 ';'
        // 跳过 OWS（可选空白）
        while (i < ct.size() && (ct[i] == ' ' || ct[i] == '\t')) ++i;

        // 读参数名
        size_t name_start = i;
        while (i < ct.size() && ct[i] != '=' && ct[i] != ';' &&
               ct[i] != ' ' && ct[i] != '\t') {
            ++i;
        }
        std::string_view key = ct.substr(name_start, i - name_start);

        // 跳过 OWS
        while (i < ct.size() && (ct[i] == ' ' || ct[i] == '\t')) ++i;

        if (i >= ct.size() || ct[i] != '=') {
            // 没有 '=' —— 这是个畸形参数，跳到下一个 ';'
            size_t next = ct.find(';', i);
            if (next == std::string_view::npos) break;
            i = next;
            continue;
        }
        ++i;  // 跳过 '='
        while (i < ct.size() && (ct[i] == ' ' || ct[i] == '\t')) ++i;

        // 读值
        std::string_view value;
        if (i < ct.size() && ct[i] == '"') {
            // quoted-string：找到结尾的 '"'（中间的 ';' 不算分隔符）
            ++i;
            size_t val_start = i;
            while (i < ct.size() && ct[i] != '"') {
                // 反斜杠转义：\" 表示字面的引号
                if (ct[i] == '\\' && i + 1 < ct.size()) ++i;
                ++i;
            }
            value = ct.substr(val_start, i - val_start);
            if (i < ct.size()) ++i;  // 跳过结尾的 '"'
        } else {
            size_t val_start = i;
            while (i < ct.size() && ct[i] != ';' && ct[i] != ' ' &&
                   ct[i] != '\t' && ct[i] != '\r' && ct[i] != '\n') {
                ++i;
            }
            value = ct.substr(val_start, i - val_start);
        }

        if (key.size() == name.size() && iequals(key, name)) {
            // quoted-string 要去掉转义（RFC 9110 §8.3.1）：
            //   quoted-pair = "\" ( HTAB / SP / VCHAR / obs-text )
            // boundary="a\"b" 应返回 a"b，而不是 a\"b。
            return unescape_quoted_value(value);
        }

        // 找下一个 ';'
        size_t next = ct.find(';', i);
        if (next == std::string_view::npos) break;
        i = next;
    }
    return {};
}

// 取 multipart/form-data 的 boundary。
//
//   content_type_boundary("multipart/form-data; boundary=XYZ")  ->  "XYZ"
//
// 找不到 / 没给 boundary 时返回空字符串。
// 返回 std::string 的原因见 content_type_param()。
[[nodiscard]] inline std::string header_param_value(std::string_view header,
                                                    std::string_view param) {
    // 参数名大小写不敏感，且允许 `name = value`（'=' 两侧带 OWS）的写法。
    size_t search_from = 0;
    while (true) {
        size_t pos = std::string_view::npos;
        for (size_t i = search_from; i + param.size() <= header.size(); ++i) {
            if (iequals(header.substr(i, param.size()), param)) { pos = i; break; }
        }
        if (pos == std::string_view::npos) return {};
        bool at_boundary = (pos == 0);
        if (!at_boundary) {
            char prev = header[pos - 1];
            bool ident = (prev == '-' || prev == '_' || prev == '.' ||
                          (prev >= '0' && prev <= '9') ||
                          (prev >= 'a' && prev <= 'z') ||
                          (prev >= 'A' && prev <= 'Z'));
            at_boundary = !ident;
        }
        if (!at_boundary) { search_from = pos + 1; continue; }
        pos += param.size();
        while (pos < header.size() && (header[pos] == ' ' || header[pos] == '\t')) ++pos;
        if (pos >= header.size() || header[pos] != '=') {
            search_from = pos;
            continue;
        }
        ++pos;  // 跳过 '='
        while (pos < header.size() && (header[pos] == ' ' || header[pos] == '\t')) ++pos;
        if (pos >= header.size()) return {};
        if (header[pos] == '"') {
            ++pos;
            size_t val_start = pos;
            size_t end = std::string_view::npos;
            while (pos < header.size()) {
                if (header[pos] == '\\' && pos + 1 < header.size()) { pos += 2; continue; }
                if (header[pos] == '"') { end = pos; break; }
                ++pos;
            }
            if (end == std::string_view::npos) return {};
            return unescape_quoted_value(header.substr(val_start, end - val_start));
        }
        size_t end = header.find(';', pos);
        if (end == std::string_view::npos) end = header.size();
        return std::string(trim(header.substr(pos, end - pos)));
    }
}
[[nodiscard]] inline bool is_redirect_status(int status) noexcept {
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

[[nodiscard]] inline std::string content_type_boundary(std::string_view ct) {
    return content_type_param(ct, "boundary");
}

// 取 Content-Type 的 charset（大小写不敏感）。
//
//   content_type_charset("text/plain; charset=UTF-8")  ->  "UTF-8"
//
// 返回 std::string 的原因见 content_type_param()。
[[nodiscard]] inline std::string content_type_charset(std::string_view ct) {
    return content_type_param(ct, "charset");
}

// ===========================================================================
// Content-Encoding（RFC 9110 §8.4）
// ===========================================================================

// Content-Encoding 可以是编码列表（从外到内）：
//
//   Content-Encoding: gzip
//   Content-Encoding: gzip, br      <- 先 gzip 再 br
//
// 解压顺序是逆序：先解 br，再解 gzip。
struct ContentEncodings {
    // 从外到内（比如 {"gzip", "br"} 表示先 gzip 后 br）
    std::vector<std::string_view> codings;

    [[nodiscard]] bool empty() const { return codings.empty(); }
    [[nodiscard]] bool is_identity() const {
        return codings.empty() ||
               (codings.size() == 1 && iequals(codings[0], "identity"));
    }
    // 解压顺序（从内到外）：先解最内层
    [[nodiscard]] std::vector<std::string_view> decode_order() const {
        std::vector<std::string_view> v(codings.rbegin(), codings.rend());
        return v;
    }
};

// 解析 Content-Encoding 头（逗号分隔，每项前后可有 OWS）。
//
//   parse_content_encoding("gzip, br")  ->  {"gzip", "br"}
//   parse_content_encoding("GZIP")      ->  {"GZIP"}（保留原大小写）
//   parse_content_encoding("identity")  ->  {"identity"}
//   parse_content_encoding("")          ->  {}
//
// 重复的编码项保留（"gzip, gzip" 是合法的两层）。
[[nodiscard]] inline ContentEncodings parse_content_encoding(std::string_view ce) {
    ContentEncodings out;
    size_t i = 0;
    while (i < ce.size()) {
        size_t comma = ce.find(',', i);
        std::string_view item = ce.substr(
            i, comma == std::string_view::npos ? std::string_view::npos
                                                : comma - i);
        item = trim(item);
        if (!item.empty()) {
            out.codings.push_back(item);
        }
        if (comma == std::string_view::npos) break;
        i = comma + 1;
    }
    return out;
}

}  // namespace detail
}  // namespace mws

#endif // MWS_MOD_HTTP
