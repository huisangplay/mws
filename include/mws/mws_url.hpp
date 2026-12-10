// ===========================================================================
// mws_url.hpp —— URL 编解码
//
//   #include "mws.hpp"     // 已经自动包含本文件
//
// 为什么独立：
//   URL 处理是**纯字符串操作**，不依赖 uWS、不依赖服务端。
//   纯客户端（mws_client.hpp / mws_ws_client.hpp）可以直接用。
//
// HTTP 的 URL 里很多字符是「保留字符」，直接塞进去会破坏语义：
//   ?  分割 query 和 path
//   &  分割 query 参数
//   #  片段（不会发到服务器）
//   %  转义前缀
//   +  在 form-urlencoded 里表示空格
//
// 所以拼 URL 必须编码，解析 URL 必须解码。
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
// HTTP 的 URL 里很多字符是「保留字符」，直接塞进去会破坏语义：
//   ?  分割 query 和 path
//   &  分割 query 参数
//   #  片段（不会发到服务器）
//   %  转义前缀
//   +  在 form-urlencoded 里表示空格
//
// 所以拼 URL 必须编码，解析 URL 必须解码。
//
// ===========================================================================
// 「空格」到底怎么表示？—— 最容易踩的坑
// ===========================================================================
//
// HTTP 里空格有两种表示方式，而且**两个规范不一样**：
//
//   %20  —— 通用百分号编码（RFC 3986）
//           所有地方都能用，是「安全」的那个。
//
//   +    —— application/x-www-form-urlencoded 的历史约定
//           **只在这个场景**里表示空格。
//           （HTML <form> 默认提交成这种格式）
//
// 关键：**这两个不是互逆的**。
//
//   encode("a b")            ->  "a%20b"
//   decode("a%20b")          ->  "a b"          ✅
//
//   decode("a+b", plus=true) ->  "a b"          ✅
//   decode("a+b", plus=false)->  "a+b"          ← '+' 保持字面
//
// 所以：
//   * encode() **总是**用 %20（不编码 '+'，因为 '+' 在路径里是字面加号）
//   * decode() / parse_query() 用 plus_as_space 控制要不要把 '+' 当空格
//
// 什么时候用哪个？
//
//   | 场景                          | plus_as_space | 为什么 |
//   |-------------------------------|---------------|--------|
//   | 解析 query string (?a=b)      | false (默认)  | query 里 '+' 是字面加号 |
//   | 解析 form-urlencoded body     | true          | form 约定 '+' = 空格 |
//   | 解析 URL path                 | false (默认)  | path 里 '+' 是字面加号 |
//
// 客户端发 form 时用 encode() -> %20，服务端用 plus_as_space=true 解析：
//   "a%20b" -> "a b"   ✅（%20 两种模式都认）
//
// 但如果服务端收到的是**浏览器原生 <form>** 提交的 body：
//   "a+b"    -> "a b"   ✅（plus_as_space=true 才认）
//
// ===========================================================================
namespace url {

// 百分号编码：把「不安全」的字节变成 %XX
//
// 不编码的字符（unreserved + 部分 sub-delims）：
//   A-Z a-z 0-9 - _ . ~ ! * ' ( )
//
// 为什么保留 ! * ' ( )：
//   RFC 3986 说是 sub-delims，但 RFC 2396（旧规范）把它们标为 unsafe。
//   实际上浏览器和 curl 都会原样发送，保留它们兼容性更好。
[[nodiscard]] inline bool is_unreserved(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
           c == '~' || c == '!' || c == '*' || c == '\'' || c == '(' || c == ')';
}

[[nodiscard]] inline const char* hex_digits() { return "0123456789ABCDEF"; }

// 编码（可指定哪些字符「额外不编码」，比如已经编码好的路径）
inline void encode_into(std::string& out, std::string_view s, bool encode_slash = true) {
    out.reserve(out.size() + s.size());
    // ⚠️ 按字节处理 —— char 是 signed 的，要转成 unsigned 才能正确比较。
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
// 处理 '+' -> 空格：这是 application/x-www-form-urlencoded 的约定。
// 但在 **路径** 里 '+' 应该是字面加号，不是空格。
// 所以解码路径时传 plus_as_space=false。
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
// 顺序按传入顺序（用 map 的话会按 key 排序）。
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
// plus_as_space：
//   * true  —— form-urlencoded 约定，'+' 解码成空格
//   * false —— 通用 query 约定，'+' 保持字面（query 里 '+' 本就该编码成 %2B）
//
//   注意：%20 **两种模式都**解码成空格 —— 这个参数只影响 '+'。
//   （详见文件头的「空格到底怎么表示」说明）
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
