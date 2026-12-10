// ===========================================================================
// mws_compress.hpp —— 统一的 HTTP 响应压缩中间件
//
// 支持四种编码（按客户端 Accept-Encoding 内容协商自动选择）：
//
//   br      Brotli   —— 压缩率最高（同质量下比 gzip 小 15~25%），浏览器全支持
//   zstd    Zstd     —— 压缩速度最快（比 gzip 快 3~5 倍），压缩率接近 brotli
//   gzip    gzip     —— 兼容性最好，标准
//   deflate deflate  —— 裸 zlib 流（部分老客户端用）
//
// 依赖是可选的：
//   * zlib   —— 必选（MWS 已经链接），提供 gzip / deflate
//   * brotli —— 可选，定义 MWS_WITH_BROTLI 时启用
//   * zstd   —— 可选，定义 MWS_WITH_ZSTD 时启用
//
// 没装的库会自动降级：客户端只接受 br 而服务器没有 br，就退而选 gzip。
//
// ---------------------------------------------------------------------------
// 用法
// ---------------------------------------------------------------------------
//   #include "mws_compress.hpp"
//
//   mws::compress::compress_all(srv);                       // 自动协商
//   mws::compress::compress_all(srv, {.min_size = 512});    // 阈值 512 字节
//
//   // 只允许某几种编码（严格模式）
//   mws::compress::compress_all(srv, {.allowed = {"gzip"}});
//
//   // 手动压缩某段数据（比如给 WebSocket / 代理用）
//   auto packed = mws::compress::encode("hello", "br");
//
// ---------------------------------------------------------------------------
// 性能提示
// ---------------------------------------------------------------------------
// 压缩是 **CPU 密集** 的，而且在响应写出前同步执行。
//   * 只对「大响应」开启（min_size 默认 1024）
//   * 只对「可压缩类型」开启（text/*、json、js、xml、svg...）
//   * 高 QPS 场景建议按 Accept-Encoding 分流到不同实例，或者用
//     mws::Res::async() 放到线程池里异步压。
// ===========================================================================
#pragma once

#ifndef MWS_MOD_COMPRESS
#define MWS_MOD_COMPRESS

#include "mws.hpp"
#include "mws_decompress.hpp"

#include <zlib.h>

// 注意：这里**只**引 brotli / zstd 的**编码**头。
// 解码头（brotli/decode.h）在 mws_decompress.hpp 里 ——
// 因为解压实现已经统一挪到那边了，这里只是薄封装。
#ifdef MWS_WITH_BROTLI
#include <brotli/encode.h>
#endif

#ifdef MWS_WITH_ZSTD
#include <zstd.h>
#endif

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace mws::compress {

// ===========================================================================
// 1. 编码枚举
// ===========================================================================
enum class Encoding {
    none,
    gzip,
    deflate,
    br,
    zstd,
};

[[nodiscard]] inline std::string_view to_string(Encoding e) {
    switch (e) {
        case Encoding::gzip:   return "gzip";
        case Encoding::deflate: return "deflate";
        case Encoding::br:     return "br";
        case Encoding::zstd:   return "zstd";
        default:               return "";
    }
}

// 当前构建里可用的编码（按优先级从高到低）
[[nodiscard]] inline std::vector<Encoding> available() {
    std::vector<Encoding> v;
#ifdef MWS_WITH_BROTLI
    v.push_back(Encoding::br);
#endif
#ifdef MWS_WITH_ZSTD
    v.push_back(Encoding::zstd);
#endif
    v.push_back(Encoding::gzip);
    v.push_back(Encoding::deflate);
    return v;
}

// ===========================================================================
// 2. Accept-Encoding 解析
// ===========================================================================

// 把 Accept-Encoding 头解析成「编码名 -> q 值」的表。
//
// 只解析一次，后面所有查询都是 O(1) 查表 ——
// 比「每次问一个编码就重新扫一遍整条头」快得多
//（协商最多要查 5 个编码：br/zstd/gzip/deflate/*）。
//
// 解析 q 值（"0" ~ "1" 之间的小数）
//
// 为什么不用 std::stod？
//   * 它接受 "inf" / "nan" -> 得到 NaN。
//     NaN 参与比较永远是 false，会让整个协商逻辑诡异地失效
//     （所有编码都不被选中，静默退化成不压缩）。
//   * 它接受 "0.5abc" -> 只解析前缀，后面的被忽略。
//   * 它对溢出抛 out_of_range。
//
// 规范（RFC 9110 §12.4.2）：
//   qvalue = ( "0" [ "." 0*3DIGIT ] ) / ( "1" [ "." 0*3("0") ] )
//   也就是 0 ~ 1，最多 3 位小数。
//
// 解析失败一律当成 0（= 不接受）——
// 宁可保守（不压缩）也不要激进（用了一个非法 q 值）。
[[nodiscard]] inline double parse_q_value(std::string_view qstr) {
    if (qstr.empty()) return 0.0;

    // 只允许 "0." / "1." 开头，后面最多 3 位数字
    std::string_view s = mws::detail::trim(qstr);
    if (s.empty()) return 0.0;

    int int_part = 0;
    size_t i = 0;
    if (s[0] == '0' || s[0] == '1') {
        int_part = s[0] - '0';
        i = 1;
    } else {
        return 0.0;
    }

    // 小数部分：先把数字收成**整数**，再一次性除。
    //
    // 不要用「逐位累加 0.1 * digit」——那样 0.7 会算成
    // 0.7000000000000001，而不是 0.69999999999999996。
    // 差值虽然极小，但会导致「同一个 q 值两次比较不相等」
    // （比如和用户配置里的 0.7 字面量比较），很难查。
    //
    // 也不能用 frac_value * 0.1 这种「整数乘以小数」——
    // 因为 0.1 本身就不是精确值，7 * 0.1 != 0.7。
    //
    // 正确做法：整数除以 10 的幂。
    // 7 / 10.0 在 IEEE754 下得到的结果，和字面量 0.7 完全相同
    // （因为两者都是「正确舍入」的结果）。
    int frac_digits = 0;
    int frac_value = 0;
    if (i < s.size() && s[i] == '.') {
        ++i;
        while (i < s.size() && frac_digits < 3 &&
               s[i] >= '0' && s[i] <= '9') {
            frac_value = frac_value * 10 + (s[i] - '0');
            ++frac_digits;
            ++i;
        }
        // 后面还有东西（"0.5abc"）-> 非法
        if (i != s.size()) return 0.0;
    } else if (i != s.size()) {
        // "0abc" 之类 -> 非法
        return 0.0;
    }

    // 按实际位数缩放（frac_digits=0 时就是整数部分）
    static const int kDenom[4] = {1, 10, 100, 1000};
    double q = int_part + static_cast<double>(frac_value) / kDenom[frac_digits];
    if (q > 1.0) return 0.0;
    return q;
}

// q 值：
//   * 没出现      -> 不在表里（区分于「出现但 q=0」）
//   * "q=0"      -> 显式禁用
//   * 缺省        -> 1.0
//
// 编码名统一转小写（RFC 9110 的 token 是大小写不敏感的）。
//
// ⚠️ 解析逻辑只写一份：
//    下面 parse_accept_encoding()（返回 unordered_map，堆分配）
//    和 parse_accept_encoding_fast()（返回栈上固定表，零堆分配）
//    早期各写了一遍 —— 结果**改了一处忘了改另一处**，
//    两种解析器对同一个头的行为会静默分叉。
//    现在共用下面的 for_each_encoding()，只由「怎么存」区分。
namespace compress_detail {

// 遍历 Accept-Encoding 里的每个编码，调用 sink(name, q)。
//
// sink 必须保证：同一编码重复出现时取最大的 q
//（RFC 9110 允许这样，AcceptEncodingTable::add 和 map 版本都这么处理）。
template <typename Sink>
inline void for_each_encoding(std::string_view accept_encoding, Sink&& sink) {
    size_t pos = 0;
    while (pos <= accept_encoding.size()) {
        size_t comma = accept_encoding.find(',', pos);
        if (comma == std::string_view::npos) comma = accept_encoding.size();

        std::string_view part = accept_encoding.substr(pos, comma - pos);
        pos = (comma == accept_encoding.size()) ? accept_encoding.size() + 1
                                                : comma + 1;
        if (part.empty()) continue;

        // "br" / "br;q=0.8" / "br ; q=0.8"
        size_t semi = part.find(';');
        std::string_view name = part.substr(0, semi);

        // 去首尾空格
        name = mws::detail::trim(name);
        if (name.empty()) continue;

        double q = 1.0;
        if (semi != std::string_view::npos) {
            std::string_view params = part.substr(semi);
            size_t qp = params.find("q=");
            if (qp != std::string_view::npos) {
                std::string_view qstr = params.substr(qp + 2);
                size_t end = qstr.find_first_of(" \t;,");
                if (end != std::string_view::npos) qstr = qstr.substr(0, end);
                q = parse_q_value(qstr);
            }
        }

        sink(name, q);
    }
}

}  // namespace compress_detail

using AcceptEncodingMap = std::unordered_map<std::string, double,
                                               detail::TransparentStringHash,
                                               std::equal_to<>>;

[[nodiscard]] inline AcceptEncodingMap parse_accept_encoding(
    std::string_view accept_encoding) {
    AcceptEncodingMap q_values;
    if (accept_encoding.empty()) return q_values;

    compress_detail::for_each_encoding(
        accept_encoding, [&](std::string_view name, double q) {
        // 同一编码出现多次时取最大的 q（RFC 9110 允许这样）
        char buf[64];
        if (name.size() < sizeof(buf)) {
            std::string_view keyv = detail::to_lower_into(name, buf);
            auto it = q_values.find(keyv);
            if (it == q_values.end()) {
                q_values.emplace(std::string(keyv), q);
            } else if (q > it->second) {
                it->second = q;
            }
            return;
        }
        std::string key = detail::to_lower(name);
        auto it = q_values.find(key);
        if (it == q_values.end()) {
            q_values.emplace(std::move(key), q);
        } else if (q > it->second) {
            it->second = q;
        }
    });
    return q_values;
}

// 从已解析的表里查 q 值（大小写不敏感、异构查找免分配）。
// 没出现返回 -1；出现但被 "q=0" 禁用返回 0。
// 注意：表内 key 已是小写 normalized，token 需先小写（短 token 走栈缓冲）。
[[nodiscard]] inline double quality_of(const AcceptEncodingMap& q_values,
                                  std::string_view token) {
    char buf[64];
    if (token.size() < sizeof(buf)) {
        auto it = q_values.find(detail::to_lower_into(token, buf));
        return (it == q_values.end()) ? -1.0 : it->second;
    }
    auto it = q_values.find(detail::to_lower(token));
    return (it == q_values.end()) ? -1.0 : it->second;
}

// ===========================================================================
// 2b. 无分配的 Accept-Encoding 解析
// ===========================================================================
//
// 为什么需要这一份？
//
// 上面那个 parse_accept_encoding() 用 unordered_map<string, double>，
// 每解析一个 Accept-Encoding 头就要：
//   * 1 次 unordered_map 节点分配
//   * 每个编码名 1 次 std::string 分配（to_lower 产生新字符串）
//
// 典型的 "gzip, deflate, br" 就是 **1 + 3 = 4 次堆分配**，
// 而且 negotiate() 每次还要为每个候选编码调一次 quality_of()
// （每次又 to_lower 一次 -> 又是 4~5 次分配）。
//
// 也就是说：**每个响应要 8~9 次堆分配**，只为了读一个头。
//
// 优化：改成固定大小的表。
//   * 编码名用 string_view 指向原头缓冲区（**不拷贝**）
//   * 固定 8 个槽位，栈上分配，零堆分配
//   * 查表是线性扫描，但最多 8 项，且比较的是短字符串
//
// 8 个槽位够吗？
//   现实中的 Accept-Encoding 最多也就 4~6 个编码
//   （gzip / deflate / br / zstd / identity / compress / exi / *）。
//   超出时后面的被忽略 —— 这和原来「同一个编码取最大 q」的语义略有差别，
//   但只影响极端情况。
struct AcceptEncodingTable {
    static constexpr size_t kMaxSlots = 8;

    struct Slot {
        std::string_view name;   // 指向原始头缓冲区（不拷贝）
        double q = -1.0;         // -1 = 没出现
    };

    Slot slots[kMaxSlots];
    size_t count = 0;

    [[nodiscard]] bool empty() const { return count == 0; }

    // 记一个编码的 q 值。同一编码重复出现时取最大的（RFC 9110 允许）。
    void add(std::string_view name, double q) {
        for (size_t i = 0; i < count; ++i) {
            if (mws::detail::iequals(slots[i].name, name)) {
                if (q > slots[i].q) slots[i].q = q;
                return;
            }
        }
        if (count >= kMaxSlots) return;   // 满了就忽略
        slots[count].name = name;
        slots[count].q = q;
        ++count;
    }

    // 查 q 值。没出现返回 -1；出现但被 "q=0" 禁用返回 0。
    [[nodiscard]] double quality_of(std::string_view token) const {
        for (size_t i = 0; i < count; ++i) {
            if (mws::detail::iequals(slots[i].name, token)) return slots[i].q;
        }
        return -1.0;
    }
};

// 解析 Accept-Encoding（零堆分配）。
//
// 返回的 table 里的 name 都指向 accept_encoding 的缓冲区，
// 所以 accept_encoding 必须在 table 存活期间保持有效。
inline AcceptEncodingTable parse_accept_encoding_fast(
    std::string_view accept_encoding) {
    AcceptEncodingTable t;
    if (accept_encoding.empty()) return t;

    // ⚠️ 和 parse_accept_encoding() 共用同一份解析逻辑
    //    （detail::for_each_encoding）——
    //    只有「怎么存」不同：这里存 string_view（零拷贝）。
    compress_detail::for_each_encoding(
        accept_encoding, [&](std::string_view name, double q) {
        // name 直接指向原缓冲区（不拷贝、不转小写）——
        // 比较时用 iequals（大小写不敏感）。
        t.add(name, q);
    });
    return t;
}

// 客户端是否接受该编码（且没被 q=0 禁用）
[[nodiscard]] inline bool accepts(std::string_view accept_encoding,
                                  std::string_view token) {
    return parse_accept_encoding_fast(accept_encoding).quality_of(token) > 0.0;
}

// 内容协商：选出客户端和服务器都支持的、q 值最高的编码。
//
// 排序规则：
//   1. 客户端 q 值高的优先
//   2. q 相同时，用服务器的偏好顺序（br > zstd > gzip > deflate）
//   3. "*" 视为通配，q 取服务器侧的默认值
inline Encoding negotiate(std::string_view accept_encoding,
                          std::vector<Encoding> allowed = {}) {
    if (accept_encoding.empty()) return Encoding::none;

    // available() 只依赖编译期宏（哪些编码被编进来了），
    // 每次调用都重新构造一个 vector 是浪费 —— 缓存成 static。
    static const std::vector<Encoding> kAllAvailable = available();

    // 零分配的解析（见 AcceptEncodingTable 的说明）
    AcceptEncodingTable q_values = parse_accept_encoding_fast(accept_encoding);

    // 客户端是否给了通配符
    double wildcard = q_values.quality_of("*");

    Encoding best = Encoding::none;
    double best_q = 0.0;
    // 直接按服务器偏好顺序遍历 kAllAvailable，allowed 非空时在内层过滤，
    // 不再每请求拷贝/构造 avail vector（原实现每响应一次 vector 堆分配）。
    for (Encoding e : kAllAvailable) {
        if (!allowed.empty()) {
            bool ok = false;
            for (Encoding a : allowed) if (e == a) { ok = true; break; }
            if (!ok) continue;
        }
        std::string_view name = to_string(e);
        double q = q_values.quality_of(name);
        if (q < 0.0) {
            // 没显式提到这个编码：如果客户端给了 "*"，就按通配处理
            q = (wildcard > 0.0) ? wildcard : -1.0;
        }
        if (q <= 0.0) continue;
        // q 相同则保留先遇到的（avail 已按服务器偏好排序）
        if (q > best_q) {
            best_q = q;
            best = e;
        }
    }
    return best;
}

// ===========================================================================
// 3. 可压缩类型判断
// ===========================================================================
[[nodiscard]] inline bool compressible_type(std::string_view content_type) {
    std::string_view mt = detail::content_type_media(content_type);
    if (mt.size() >= 5 && detail::iequals(mt.substr(0, 5), "text/")) return true;
    // 精确匹配（iequals 大小写不敏感）—— 不能用 starts_with("application/json")，
    // 否则 "application/jsonx" 这种畸形类型也会被误判成可压缩。
    return detail::iequals(mt, "application/json") ||
           detail::iequals(mt, "application/javascript") ||
           detail::iequals(mt, "application/xml") ||
           detail::iequals(mt, "application/xhtml+xml") ||
           detail::iequals(mt, "application/x-javascript") ||
           detail::iequals(mt, "application/wasm") ||
           detail::iequals(mt, "application/problem+json") ||
           detail::iequals(mt, "application/ld+json") ||
           detail::iequals(mt, "application/manifest+json") ||
           detail::iequals(mt, "image/svg+xml") ||
           detail::iequals(mt, "image/x-icon");
}

// ===========================================================================
// 4. 各编码的压缩 / 解压实现
// ===========================================================================
//
// ---- Brotli 编码器复用 ----
//
// 说明：想改成「复用编码器实例」（BrotliEncoderCreateInstance +
// BrotliEncoderCompressStream），省掉每次几 MB 的工作区分配。
// 但**本项目带的 brotli 版本没有 BrotliEncoderReset()** ——
// 而没有 Reset 就无法把一个已经 FINISH 过的编码器复用到下一次压缩
// （BrotliEncoderCompressStream 会返回 false）。
//
// 所以这里保持使用一次性 API（BrotliEncoderCompress），
// 它内部会自己创建/销毁实例。
//
// 如果将来升级到带 BrotliEncoderReset 的 brotli 版本（>= 1.0.9），
// 可以把下面这段换成「thread_local 实例 + Reset」的写法，
// 省掉每响应几 MB 的 malloc/free。
//
// 参考：vendor/include/brotli/encode.h 里的函数清单。

// 注意：这里的命名空间叫 **zlibpool** 而不是 detail ——
// 因为本文件已经在 namespace mws::compress 里，
// 如果再开一个 detail，它会**遮蔽** mws::detail，
// 导致下面 detail::codec::decode_one(...) 找不到
// （那个 codec 在 mws::detail 里，不在 mws::compress::detail 里）。
namespace zlibpool {

// ---- zlib 上下文池 ----
//
// 为什么需要池？
//
//   deflateInit2() 每次都会分配 zlib 的内部状态：
//   滑动窗口（32KB）+ 哈希表（~256KB）≈ **每次约 256KB**。
//   deflateEnd() 再把它释放掉。
//
//   也就是说：每发一个压缩响应，就要 malloc + free 256KB。
//   在 1k req/s 的场景下，这是 **256MB/s 的 malloc/free 流量**，
//   而且这些块很大 —— 走的是 glibc/mingw 的 mmap 阈值，
//   每次都要向系统要内存页，是压缩路径上最大的单点开销。
//
// 解决办法：用 thread_local 缓存 z_stream，复用时只调 deflateReset2()
// （它保留已分配的窗口和哈希表，只重置状态）。
//
// 为什么是 thread_local 而不是全局池？
//   * z_stream 不是线程安全的
//   * thread_local 天然无锁，且不会跨线程争用
//   * 代价是每个线程最多多占 256KB —— 对于 Web 服务器
//     （线程数 = 核心数）完全可以接受。

// 一个线程复用的 deflate 上下文。
//
// 注意：zlib 的 deflateReset() 只重置**状态**，保留已分配的窗口和哈希表，
// 但**不改变压缩级别和 window_bits** —— 那些是在 deflateInit2() 时定下的。
//
// 所以 gzip（window_bits=15+16）和裸 deflate（window_bits=15）
// 必须是**两个独立的 z_stream**：
//   * window_bits 不同，不能共用一个
//   * 而且一旦共用，deflateEnd() 会把另一个也一起毁掉
//
// 每个实例还要记住自己的压缩级别 —— 级别变了要重建。
struct ZlibDeflator {
    z_stream gzip_zs{};      // gzip 容器用（window_bits = 15+16）
    z_stream deflate_zs{};   // 裸 zlib 流用（window_bits = 15）
    bool gzip_ready = false;
    bool deflate_ready = false;
    int gzip_level = -1;
    int deflate_level = -1;

    // 析构：释放 zlib 的窗口内存
    //
    // ⚠️ 必须有 —— zlib 的 deflate 窗口有 256KB，
    //    不释放的话短命线程会一直漏内存。
    ~ZlibDeflator() {
        if (gzip_ready) deflateEnd(&gzip_zs);
        if (deflate_ready) deflateEnd(&deflate_zs);
        gzip_ready = false;
        deflate_ready = false;
    }

    ZlibDeflator() = default;
    ZlibDeflator(const ZlibDeflator&) = delete;
    ZlibDeflator& operator=(const ZlibDeflator&) = delete;

    // 拿一个可用的上下文（按需初始化 / 重置）。
    //
    // 返回 nullptr 表示初始化失败（内存不足等）。
    //
    // 注意：返回的指针在**下一次同线程调用 acquire() 之前**有效
    // （每次调用都会重置对应的流）。
    static ZlibDeflator* acquire(bool gzip, int level) {
        // ⚠️ 用 mws::tls::ctx 而不是 thread_local ——
        //   MinGW-w64 上「thread_local + 非平凡析构」会随机崩溃
        //   （详见 mws_tls.hpp 的说明）。
        //
        //   用 ctx 的好处：线程退出时 ~ZlibDeflator 会跑，
        //   deflateEnd() 释放掉 256KB 的 zlib 窗口 ✓
        //   （用泄漏式的 tls::get 的话，这些内存要留到进程退出）
        ZlibDeflator& c = mws::tls::ctx<ZlibDeflator>();

        if (gzip) {
            if (!c.gzip_ready || c.gzip_level != level) {
                // 级别变了（或首次）-> 重建实例
                if (c.gzip_ready) deflateEnd(&c.gzip_zs);
                c.gzip_zs = z_stream{};
                if (deflateInit2(&c.gzip_zs, level, Z_DEFLATED, 15 + 16, 8,
                                 Z_DEFAULT_STRATEGY) != Z_OK) {
                    c.gzip_ready = false;
                    return nullptr;
                }
                c.gzip_ready = true;
                c.gzip_level = level;
            } else {
                // 同级别 -> 复用已分配的窗口和哈希表，只重置状态
                if (deflateReset(&c.gzip_zs) != Z_OK) return nullptr;
            }
            return &c;
        }

        if (!c.deflate_ready || c.deflate_level != level) {
            if (c.deflate_ready) deflateEnd(&c.deflate_zs);
            c.deflate_zs = z_stream{};
            if (deflateInit2(&c.deflate_zs, level, Z_DEFLATED, MAX_WBITS, 8,
                             Z_DEFAULT_STRATEGY) != Z_OK) {
                c.deflate_ready = false;
                return nullptr;
            }
            c.deflate_ready = true;
            c.deflate_level = level;
        } else {
            if (deflateReset(&c.deflate_zs) != Z_OK) return nullptr;
        }
        return &c;
    }

    // 取当前 gzip / deflate 流（acquire 之后调用）
    z_stream& stream(bool gzip) {
        return gzip ? gzip_zs : deflate_zs;
    }
};

}  // namespace zlibpool

// ---- 共享的 deflate 驱动逻辑 ----------------------------------------------
//
// ⚠️ 为什么必须分块：
//    z_stream 的 avail_in / avail_out 都是 uInt（**32 位**）。
//    直接 `static_cast<uInt>(data.size())` 在 size > 4GB 时会**静默截断**：
//    只压缩了低 32 位，却可能返回 Z_STREAM_END
//    （看起来成功，内容却是坏的 —— 静默的数据损坏）。
//
//    （解压侧的 inflate_all 早就做了这个保护，压缩侧以前漏了。）
//
// 这里统一处理：
//   * 输入分块：每块最多 1GB（远小于 uInt 上限）
//   * 输出分块：每次最多写 1GB 到 avail_out，
//     写满了就扩容缓冲继续写
namespace zlib_detail {

// 单块大小上限（1GB —— 远小于 uInt 的 4GB 上限，留足余量）
constexpr size_t kChunk = size_t(1) << 30;

// 把 avail_out 限制在 1GB 以内（uInt 安全）
inline uInt clamp_avail(size_t n) {
    return static_cast<uInt>(n < kChunk ? n : kChunk);
}

// 通用 deflate 驱动。
//
//   zs     —— 已经初始化好的 z_stream（gzip 或 raw deflate）
//   data   —— 输入
//   out    —— 输出缓冲（会被扩容）
//
// 返回 true 表示压缩成功（Z_STREAM_END）。
inline bool drive_deflate(z_stream& zs, std::string_view data, std::string& out) {
    size_t off = 0;
    int ret = Z_OK;

    // 输出缓冲初始容量：deflateBound 给个上界
    size_t cap = deflateBound(&zs, static_cast<uLong>(data.size())) + 32;
    if (cap < 1024) cap = 1024;
    out.assign(cap, '\0');

    zs.next_out = reinterpret_cast<Bytef*>(out.data());
    zs.avail_out = clamp_avail(out.size());

    while (true) {
        // ---- 喂输入 ----
        if (zs.avail_in == 0 && off < data.size()) {
            size_t n = data.size() - off;
            if (n > kChunk) n = kChunk;
            zs.next_in = reinterpret_cast<Bytef*>(
                const_cast<char*>(data.data() + off));
            zs.avail_in = static_cast<uInt>(n);
            off += n;
        }

        bool last = (off >= data.size()) && (zs.avail_in == 0);
        ret = deflate(&zs, last ? Z_FINISH : Z_NO_FLUSH);

        if (ret == Z_STREAM_END) break;
        if (ret == Z_STREAM_ERROR) return false;
        if (ret == Z_BUF_ERROR && zs.avail_out == 0) {
            // 输出满了 —— 扩容后继续
        } else if (ret == Z_BUF_ERROR) {
            // 既没输入也没输出空间 —— 死循环风险，直接失败
            return false;
        }

        // ---- 输出缓冲满了？扩容 ----
        if (zs.avail_out == 0) {
            size_t produced = out.size() - zs.avail_out;
            size_t extra = out.size() / 2 + 1024;
            out.resize(produced + extra);
            zs.next_out = reinterpret_cast<Bytef*>(out.data() + produced);
            zs.avail_out = clamp_avail(out.size() - produced);
        }
    }

    size_t produced = out.size() - zs.avail_out;
    out.resize(produced);
    return true;
}

}  // namespace zlib_detail

// ---- gzip (Content-Encoding: gzip) ---------------------------------------
// 用 deflateInit2(windowBits = 15 + 16) 生成标准 gzip 容器。
inline std::string gzip_compress(std::string_view data, int level = Z_DEFAULT_COMPRESSION) {
    if (data.empty()) return {};

    // 复用线程本地的 zlib 上下文（避免每次 malloc/free 256KB）
    zlibpool::ZlibDeflator* ctx = zlibpool::ZlibDeflator::acquire(true, level);
    if (!ctx) return {};
    z_stream& zs = ctx->stream(true);

    std::string out;
    bool ok = zlib_detail::drive_deflate(zs, data, out);
    // 注意：**不**调 deflateEnd() —— 上下文要留着给下一次用。

    if (!ok) return {};
    return out;
}

// ---- deflate (Content-Encoding: deflate) ---------------------------------
// 裸 zlib 流（windowBits = 15，不带 gzip 头）。
inline std::string deflate_compress(std::string_view data,
                                    int level = Z_DEFAULT_COMPRESSION) {
    if (data.empty()) return {};

    // 复用线程本地的 zlib 上下文（避免每次 malloc/free 256KB）
    zlibpool::ZlibDeflator* ctx = zlibpool::ZlibDeflator::acquire(false, level);
    if (!ctx) return {};
    z_stream& zs = ctx->stream(false);

    std::string out;
    bool ok = zlib_detail::drive_deflate(zs, data, out);
    // 注意：**不**调 deflateEnd() —— 上下文要留着给下一次用。

    if (!ok) return {};
    return out;
}

// ---- gzip / deflate 解压 --------------------------------------------------
//
// **实现不在这里** —— 统一放在 mws_decompress.hpp 里（detail::codec）。
//
// 为什么挪走？
//   之前压缩侧和解压侧各有一份实现（gzip/zlib/brotli/zstd），
//   同样的逻辑抄了两遍：
//     * 两边的 deflate 解压包装判定逻辑不一样（容易走偏）
//     * 压缩侧那份**没有解压炸弹防护**，客户端那份有
//     * 修一处 bug 容易漏掉另一处
//
// 现在压缩侧只做「薄封装」，把请求转给 detail::codec，
// 行为（包括 max_output 限制）完全一致。
//
// 失败返回空字符串（和压缩侧对称）。
//
// "gzip" 和 "deflate" 的包装不一样：
//   gzip    -> gzip 包装（RFC 1952）
//   deflate -> zlib 包装（RFC 1950，主流）/ 裸 deflate（RFC 1951，老服务器）
// detail::codec::decode_one 正是这么做的，这里直接复用。
inline std::string zlib_decompress(std::string_view data) {
    if (data.empty()) return {};

    std::string out;
    if (detail::codec::decode_one("gzip", data.data(), data.size(), out)) {
        return out;
    }
    if (detail::codec::decode_one("deflate", data.data(), data.size(), out)) {
        return out;
    }
    return {};
}

// ---- Brotli (Content-Encoding: br) ---------------------------------------
#ifdef MWS_WITH_BROTLI
inline std::string brotli_compress(std::string_view data, int quality = 5) {
    if (data.empty()) return {};

    size_t bound = BrotliEncoderMaxCompressedSize(data.size());
    if (bound == 0) return {};

    std::string out;
    out.resize(bound);

    size_t written = bound;
    // BROTLI_PARAM_QUALITY: 0~11，11 = 最慢最好
    //
    // 用一次性 API（BrotliEncoderCompress）—— 本项目带的 brotli 版本
    // 没有 BrotliEncoderReset()，无法复用编码器实例。
    // 详见上方 detail 命名空间里的说明。
    BROTLI_BOOL ok = BrotliEncoderCompress(
        quality,               // quality
        BROTLI_DEFAULT_WINDOW, // lgwin
        BROTLI_MODE_GENERIC,   // mode
        data.size(),
        reinterpret_cast<const uint8_t*>(data.data()),
        &written,
        reinterpret_cast<uint8_t*>(out.data()));

    if (!ok) return {};
    out.resize(written);
    return out;
}

inline std::string brotli_decompress(std::string_view data) {
    if (data.empty()) return {};

    std::string out;
    if (!detail::codec::decode_one("br", data.data(), data.size(), out)) {
        return {};
    }
    return out;
}
#endif  // MWS_WITH_BROTLI

// ---- Zstd (Content-Encoding: zstd) ---------------------------------------
#ifdef MWS_WITH_ZSTD

namespace zstd_detail {

// 每线程的 ZSTD 压缩上下文持有者
//
// ⚠️ 存在的唯一理由：**在线程退出时释放 ZSTD_CCtx**。
//    ZSTD_CCtx 里有几 MB 的工作区 + 哈希表，
//    短命线程（「每请求一个线程」的服务器）不释放的话会一直漏。
struct ZstdCCtxHolder {
    ZSTD_CCtx* ctx = nullptr;

    ~ZstdCCtxHolder() {
        if (ctx) {
            ZSTD_freeCCtx(ctx);
            ctx = nullptr;
        }
    }

    ZstdCCtxHolder() = default;
    ZstdCCtxHolder(const ZstdCCtxHolder&) = delete;
    ZstdCCtxHolder& operator=(const ZstdCCtxHolder&) = delete;
};

}  // namespace zstd_detail

inline std::string zstd_compress(std::string_view data, int level = 3) {
    if (data.empty()) return {};

    size_t bound = ZSTD_compressBound(data.size());
    std::string out;
    out.resize(bound);

    // 复用线程本地的 ZSTD 压缩上下文。
    //
    // ZSTD_compress()（一次性 API）内部会**新建一个 ZSTD_CCtx**，
    // 用完就释放。那个上下文里有工作区 + 哈希表，几 MB 级别。
    // 每发一个 zstd 响应就 malloc + free 一次 —— 压缩路径上
    // 和 brotli 一样的浪费。
    //
    // ZSTD_compressCCtx() + ZSTD_CCtx_reset() 可以复用。
    //
    // ⚠️ 用 mws::tls::ctx 而不是 `thread_local ZSTD_CCtx*`：
    //   * 裸指针版在**线程退出时不会释放** ZSTD_CCtx
    //     （ZSTD_CCtx 有几 MB 工作区）-> 短命线程会一直漏内存。
    //   * ctx 版在线程退出时自动 ZSTD_freeCCtx ✓
    //     （析构走 OS 的 TLS 机制，不触发 MinGW 的 thread_local 崩溃 bug）
    auto& cctx = mws::tls::ctx<zstd_detail::ZstdCCtxHolder>();
    if (!cctx.ctx) {
        cctx.ctx = ZSTD_createCCtx();
        if (!cctx.ctx) return {};
    }
    // 用 ZSTD_reset_session_only 而不是 ZSTD_reset_session_and_parameters：
    // 前者只重置会话状态，保留已分配的内存和参数。
    ZSTD_CCtx_reset(cctx.ctx, ZSTD_reset_session_only);

    // 注意：这个版本的 ZSTD_compressCCtx() **要自己传级别**，
    // （新版本 zstd 才改成从 context 里读）。
    size_t written = ZSTD_compressCCtx(
        cctx.ctx, reinterpret_cast<void*>(out.data()), bound,
        data.data(), data.size(), level);

    if (ZSTD_isError(written)) return {};
    out.resize(written);
    return out;
}

inline std::string zstd_decompress(std::string_view data) {
    if (data.empty()) return {};

    std::string out;
    if (!detail::codec::decode_one("zstd", data.data(), data.size(), out)) {
        return {};
    }
    return out;
}
#endif  // MWS_WITH_ZSTD

// ===========================================================================
// 5. 统一入口
// ===========================================================================

// 按编码压缩。失败返回空字符串。
[[nodiscard]] inline std::string encode(std::string_view data, Encoding enc) {
    switch (enc) {
        case Encoding::gzip:   return gzip_compress(data);
        case Encoding::deflate: return deflate_compress(data);
#ifdef MWS_WITH_BROTLI
        case Encoding::br:     return brotli_compress(data);
#endif
#ifdef MWS_WITH_ZSTD
        case Encoding::zstd:   return zstd_compress(data);
#endif
        default:               return {};
    }
}

// 按编码压缩（指定等级）。
//
// level < 0 = 用各编码自己的默认等级：
//   gzip/deflate -> Z_DEFAULT_COMPRESSION
//   br           -> 5
//   zstd         -> 3
//
// （各编码的等级语义不一样，不能用同一个数字硬套 ——
//  brotli 的 quality 和 zlib 的 level 不是一个尺度。）
[[nodiscard]] inline std::string encode(std::string_view data, Encoding enc, int level) {
    switch (enc) {
        case Encoding::gzip:
            return gzip_compress(data, level < 0 ? Z_DEFAULT_COMPRESSION : level);
        case Encoding::deflate:
            return deflate_compress(data, level < 0 ? Z_DEFAULT_COMPRESSION : level);
#ifdef MWS_WITH_BROTLI
        case Encoding::br:
            return brotli_compress(data, level < 0 ? 5 : level);
#endif
#ifdef MWS_WITH_ZSTD
        case Encoding::zstd:
            return zstd_compress(data, level < 0 ? 3 : level);
#endif
        default:
            return {};
    }
}

// 按编码解压（用于测试和客户端侧）。
[[nodiscard]] inline std::string decode(std::string_view data, Encoding enc) {
    switch (enc) {
        case Encoding::gzip:
        case Encoding::deflate: return zlib_decompress(data);
#ifdef MWS_WITH_BROTLI
        case Encoding::br:     return brotli_decompress(data);
#endif
#ifdef MWS_WITH_ZSTD
        case Encoding::zstd:   return zstd_decompress(data);
#endif
        default:               return {};
    }
}

// 按编码名（字符串）压缩，方便手写用。
[[nodiscard]] inline std::string encode(std::string_view data, std::string_view name) {
    if (name == "gzip")   return gzip_compress(data);
    if (name == "deflate") return deflate_compress(data);
#ifdef MWS_WITH_BROTLI
    if (name == "br")     return brotli_compress(data);
#endif
#ifdef MWS_WITH_ZSTD
    if (name == "zstd")   return zstd_compress(data);
#endif
    return {};
}

// 按编码名（字符串）解压。
//
// 和 encode(data, name) 对称 —— 之前只有 encode 有字符串重载，
// 用起来不对称（想解只能先查表把名字转成 Encoding）。
[[nodiscard]] inline std::string decode(std::string_view data, std::string_view name) {
    if (name == "gzip")   return zlib_decompress(data);
    if (name == "deflate") return zlib_decompress(data);
#ifdef MWS_WITH_BROTLI
    if (name == "br")     return brotli_decompress(data);
#endif
#ifdef MWS_WITH_ZSTD
    if (name == "zstd")   return zstd_decompress(data);
#endif
    return {};
}

// ===========================================================================
// 6. 压缩中间件
// ===========================================================================
struct Options {
    // 小于这个大小的响应不压缩（字节）
    size_t min_size = 1024;
    // 限制允许使用的编码（空 = 服务器支持的全部）
    std::vector<Encoding> allowed = {};
    // 压缩等级（各编码语义不同）
    //   gzip/deflate: 0~9（zlib 等级）
    //   br:           0~11（brotli 质量）
    //   zstd:         1~22（zstd 等级）
    int level = -1;   // -1 = 用各编码默认值
    // 是否也压缩「已经压缩过」的类型（图片/视频/zip 等）
    bool compress_all = false;
};

// 把 body 压缩后写回响应（如果值得压）。
//
// 这是 compress_all / fixed_encoding **共用**的实现 ——
// 之前两个函数各写了一遍「压完更大就别压 / replace_body / 三个头」，
// 改一处忘另一处很容易（Vary 的注释就写了两遍）。
//
// 返回 true = 已经压缩并替换了 body。
[[nodiscard]] inline bool apply_compression(Res& res, std::string_view body,
                               Encoding enc, const Options& opts) {
    if (body.empty() || body.size() < opts.min_size) return false;

    if (!opts.compress_all &&
        !compressible_type(res.header("content-type"))) {
        return false;
    }

    std::string packed = encode(body, enc, opts.level);
    // 压完更大就别压了
    if (packed.empty() || packed.size() >= body.size()) return false;

    res.replace_body(packed);
    res.header("content-encoding", std::string(to_string(enc)));
    // 用 vary() 而不是 header() —— Vary 是可以累加的头。
    // CORS 中间件会设 "Vary: Origin"，
    // 两者必须**合并**：
    //     Vary: Origin, Accept-Encoding
    //
    // 覆盖的话，CDN 就分不清响应变体了
    //（把带 Origin 的响应当成通用响应缓存）。
    res.vary("Accept-Encoding");
    {
        std::string orig;
        orig.reserve(24);
        detail::append_int(orig, body.size());
        res.header("x-original-content-length", std::move(orig));
    }
    return true;
}

// 装统一的压缩中间件（自动内容协商）
//
// 用法：
//   mws::compress::compress_all(srv);
//   mws::compress::compress_all(srv, {.min_size = 512});
template <typename S>
void compress_all(S& srv, Options opts = {}) {
    srv.use(
        [opts](const Req& req, Res& res, const Next& next) {
            std::string_view ae = req.header("accept-encoding");
            Encoding enc = negotiate(ae, opts.allowed);
            if (enc == Encoding::none) {
                next();
                return;
            }
            // 已经带 Content-Encoding 的不重复压
            if (!res.header("content-encoding").empty()) {
                next();
                return;
            }

            next();

            // 压不压由 apply_compression 自己判断（内容类型 / 压完更大就不压）。
            // 这里没有「失败」要处理 —— 返回 false 只是表示「没压」。
            (void)apply_compression(res, res.body_view(), enc, opts);
        },
        order::LOW);
}

// 只装某一个编码的中间件（不协商，直接压）
//
// 用法：
//   mws::compress::gzip_only(srv);
//   mws::compress::brotli_only(srv, {.level = 8});
template <typename S>
void fixed_encoding(S& srv, Encoding enc, Options opts = {}) {
    srv.use(
        [opts, enc](const Req& req, Res& res, const Next& next) {
            if (!res.header("content-encoding").empty()) {
                next();
                return;
            }
            next();

            // 同上：没压是正常结果，不是错误。
            (void)apply_compression(res, res.body_view(), enc, opts);
        },
        order::LOW);
}

}  // namespace mws::compress

#endif // MWS_MOD_COMPRESS
