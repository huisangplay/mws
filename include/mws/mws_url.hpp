// ===========================================================================
// mws_url.hpp —— URL 编解码
//
//   #include "mws.hpp"     // 已经自动包含本文件
//
// 独立的纯字符串模块（不依赖 uWS / 服务端），客户端可直接使用。
//
// URL 中 ? & # % + 等保留字符会破坏语义，所以拼接 URL 必须编码、
// 解析 URL 必须解码。
// ===========================================================================
#pragma once

#ifndef MWS_MOD_URL
#define MWS_MOD_URL

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mws {

// ===========================================================================
// URL 编解码
//
// 空格有两种表示，且不互逆：
//   %20 通用百分号编码（RFC 3986），任何地方都合法
//   +   仅 application/x-www-form-urlencoded 中表示空格
//
// 约定：
//   * encode() 总是输出 %20，不编码 '+'
//   * decode() / parse_query() 用 plus_as_space 控制是否把 '+' 当空格
//
// plus_as_space 取值：
//   * false（默认）—— query / path，'+' 是字面加号
//   * true          —— form-urlencoded body（浏览器原生 <form> 提交）
//
// %20 两种模式都解码成空格；该参数只影响 '+'。
// ===========================================================================
namespace url {

// 百分号编码：把不安全的字节变成 %XX。
//
// 不编码 unreserved 以及 ! * ' ( )：RFC 3986 归为 sub-delims，
// 但浏览器和 curl 都原样发送，保留它们兼容性更好。
[[nodiscard]] inline bool is_unreserved(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
           c == '~' || c == '!' || c == '*' || c == '\'' || c == '(' || c == ')';
}

[[nodiscard]] inline const char* hex_digits() { return "0123456789ABCDEF"; }

// 编码（encode_slash=false 时保留 '/'，用于已编码好的路径）
inline void encode_into(std::string& out, std::string_view s, bool encode_slash = true) {
    out.reserve(out.size() + s.size());
    // char 可能是 signed，按字节比较前先转 unsigned。
    for (char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        if (is_unreserved(c) || (!encode_slash && c == '/')) {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += hex_digits()[c >> 4];
            out += hex_digits()[c & 0x0F];
        }
    }
}

[[nodiscard]] inline std::string encode(std::string_view s, bool encode_slash = true) {
    std::string out;
    encode_into(out, s, encode_slash);
    return out;
}

// 百分号解码。
//
// plus_as_space：路径 / query 里 '+' 是字面加号，传 false；
// form-urlencoded 正文传 true。
[[nodiscard]] inline std::string decode(std::string_view s, bool plus_as_space = false) {
    std::string out;
    out.reserve(s.size());

    auto hex_val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };

    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (c == '%' && i + 2 < s.size()) {
            int hi = hex_val(s[i + 1]);
            int lo = hex_val(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out += static_cast<char>((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        if (c == '+' && plus_as_space) {
            out += ' ';
            continue;
        }
        out += c;
    }
    return out;
}

// 拼 query string
//
//   make_query({{"a","1"},{"b","hello world"}})  ->  "a=1&b=hello%20world"
//
// 顺序按传入顺序。
[[nodiscard]] inline std::string make_query(
    const std::vector<std::pair<std::string, std::string>>& params) {
    std::string out;
    for (const auto& [k, v] : params) {
        if (!out.empty()) out += '&';
        out += encode(k);
        out += '=';
        out += encode(v);
    }
    return out;
}

// 解析 query string / form-urlencoded body，返回有序的键值对。
//
//   parse_query("a=1&b=hello%20world")  ->  [("a","1"), ("b","hello world")]
//
// plus_as_space 的含义见文件头。%20 两种模式都解码成空格。
//
// 没有 '=' 的片段当成空值（a -> ("a","")）。
// 空片段（"a=1&&b=2" 中间那个）直接跳过。
[[nodiscard]] inline std::vector<std::pair<std::string, std::string>> parse_query(
    std::string_view raw, bool plus_as_space = false) {
    std::vector<std::pair<std::string, std::string>> out;
    if (!raw.empty()) {
        size_t est = 0;
        for (char c : raw) if (c == '&') ++est;
        out.reserve(std::min<size_t>(est + 1, 1024));
    }
    size_t pos = 0;
    while (pos <= raw.size()) {
        size_t amp = raw.find('&', pos);
        if (amp == std::string_view::npos) amp = raw.size();

        std::string_view pair = raw.substr(pos, amp - pos);
        if (!pair.empty()) {
            size_t eq = pair.find('=');
            if (eq == std::string_view::npos) {
                out.emplace_back(decode(pair, plus_as_space), "");
            } else {
                out.emplace_back(decode(pair.substr(0, eq), plus_as_space),
                                 decode(pair.substr(eq + 1), plus_as_space));
            }
        }

        if (amp == raw.size()) break;
        pos = amp + 1;
    }
    return out;
}

}  // namespace url

}  // namespace mws

#endif // MWS_MOD_URL
