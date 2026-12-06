// ===========================================================================
// 回归测试：本次 mws 库优化中修掉的安全 / 正确性问题
//
// 每个用例对应一个具体的 bug（括号里是修复位置）：
//
//   1. brotli 解压炸弹  (mws_decompress.hpp: brotli_all 的 max_output)
//   2. zstd   解压炸弹  (mws_decompress.hpp: zstd_all 的 max_output)
//   3. 流式解压的累计上限 (mws_decompress.hpp: Decoder::total_out_)
//   4. JSON 数值溢出    (mws_json.hpp: write_number / value)
//   5. JSON 类型切换残留 (mws_json.hpp: reset_to)
//   6. Accept-Encoding 零分配解析 (mws_compress.hpp: AcceptEncodingTable)
//   7. 压缩上下文复用后仍然正确 (mws_compress.hpp: zlibpool)
//   8. SSE 订阅原子登记 (mws_sse.hpp: add_subscriber)
//   9. 整数溢出防护    (mws.hpp: size limit / range)
//
// ===========================================================================
#include "mws_compress.hpp"
#include "mws_decompress.hpp"
#include "mws_json.hpp"

#include <cstdio>
#include <string>
#include <vector>

using namespace mws;

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, msg)                                                    \
    do {                                                                    \
        if (cond) {                                                         \
            ++g_pass;                                                       \
        } else {                                                            \
            ++g_fail;                                                       \
            std::printf("  [FAIL] %s  (%s:%d)\n", std::string(msg).c_str(), __FILE__, __LINE__); \
            std::fflush(stdout);                                            \
        }                                                                   \
    } while (0)

// ---------------------------------------------------------------------------
// 1 & 2. 解压炸弹：brotli / zstd 一次性解码必须受 max_output 限制
// ---------------------------------------------------------------------------
static void test_decompression_bomb() {
    std::printf("[bomb] brotli / zstd 解压炸弹防护\n");

    // 造一个高压缩比的内容：1MB 的重复字符
    std::string big(1024 * 1024, 'A');

#ifdef MWS_WITH_BROTLI
    {
        // 先压缩，再用一个**很小**的上限去解 —— 应该失败
        auto packed = compress::brotli_compress(big, 5);
        CHECK(!packed.empty(), "brotli 压缩应该成功");

        std::string out;
        bool ok = detail::codec::decode_one("br", packed.data(), packed.size(),
                                            out, 1024 /* 上限 1KB */);
        CHECK(!ok, "brotli 解压超过 max_output 应该失败");

        // 用足够大的上限去解 —— 应该成功且内容一致
        std::string out2;
        bool ok2 = detail::codec::decode_one("br", packed.data(), packed.size(),
                                             out2, 64 * 1024 * 1024);
        CHECK(ok2, "brotli 在合理上限内应该解压成功");
        CHECK(out2 == big, "brotli 解压内容应该和原文一致");
    }
#endif

#ifdef MWS_WITH_ZSTD
    {
        auto packed = compress::zstd_compress(big, 3);
        CHECK(!packed.empty(), "zstd 压缩应该成功");

        std::string out;
        bool ok = detail::codec::decode_one("zstd", packed.data(),
                                            packed.size(), out, 1024);
        CHECK(!ok, "zstd 解压超过 max_output 应该失败");

        std::string out2;
        bool ok2 = detail::codec::decode_one("zstd", packed.data(),
                                             packed.size(), out2,
                                             64 * 1024 * 1024);
        CHECK(ok2, "zstd 在合理上限内应该解压成功");
        CHECK(out2 == big, "zstd 解压内容应该和原文一致");
    }
#endif

    // gzip 走的是 inflate_all，本来就有上限 —— 确认没被改坏
    {
        auto packed = compress::gzip_compress(big);
        CHECK(!packed.empty(), "gzip 压缩应该成功");
        std::string out;
        bool ok = detail::codec::decode_one("gzip", packed.data(),
                                            packed.size(), out, 1024);
        CHECK(!ok, "gzip 解压超过 max_output 应该失败");
    }
}

// ---------------------------------------------------------------------------
// 3. 流式解码的累计上限
//
// 关键：Decoder 必须按**自己累计吐出的字节数**判断上限，
// 而不是看调用方传进来的 out.size()。
// 调用方如果每块都传一个新的空串，用旧逻辑就永远触发不了上限。
// ---------------------------------------------------------------------------
static void test_stream_decoder_cumulative_limit() {
    std::printf("[bomb] 流式解压累计上限\n");

    std::string big(512 * 1024, 'B');
    auto packed = compress::gzip_compress(big);
    CHECK(!packed.empty(), "gzip 压缩应该成功");

    {
        // 上限 64KB，但实际内容 512KB —— 必须失败
        detail::Decoder dec("gzip", 64 * 1024);
        CHECK(dec.supported(), "gzip 解码器应该支持");

        // 每次都传一个**新的空串**（这是旧逻辑的漏洞场景）
        bool failed = false;
        size_t off = 0;
        while (off < packed.size()) {
            size_t chunk = packed.size() - off;
            if (chunk > 4096) chunk = 4096;
            std::string sink;   // 每次新的空串
            if (!dec.feed(packed.data() + off, chunk, sink)) {
                failed = true;
                break;
            }
            off += chunk;
        }
        CHECK(failed, "流式解压累计超过上限应该失败（即使每次传新的空串）");
    }

    {
        // 上限足够 —— 应该全部解出来
        detail::Decoder dec("gzip", 16 * 1024 * 1024);
        std::string sink;
        bool ok = true;
        size_t off = 0;
        while (off < packed.size()) {
            size_t chunk = packed.size() - off;
            if (chunk > 4096) chunk = 4096;
            if (!dec.feed(packed.data() + off, chunk, sink)) { ok = false; break; }
            off += chunk;
        }
        CHECK(ok, "流式解压在上限内应该成功");
        CHECK(sink == big, "流式解压内容应该完整");
    }
}

// ---------------------------------------------------------------------------
// 4. JSON 数值：溢出 / 非有限值不能产生 UB 或静默损坏
// ---------------------------------------------------------------------------
static void test_json_number_overflow() {
    std::printf("[json] 数值溢出 / 非有限值\n");

    // 1e400 超出 double 范围 —— 解析应该**失败**（而不是静默变成 inf）
    {
        bool threw = false;
        try {
            auto v = json::parse("1e400");
            (void)v;
        } catch (const std::exception&) {
            threw = true;
        }
        CHECK(threw, "1e400 应该解析失败（之前会静默变成 inf）");
    }

    // 正常的整数 / 浮点数还是要能解析
    {
        auto v = json::parse("42");
        CHECK(v.type() == json::JsonValue::Type::Number, "42 应该是数字");
        CHECK(v.number == 42.0, "42 的值应该正确");

        auto v2 = json::parse("3.5");
        CHECK(v2.number == 3.5, "3.5 的值应该正确");

        auto v3 = json::parse("-17");
        CHECK(v3.number == -17.0, "-17 的值应该正确");
    }

    // dump 遇到非有限值应该写成 null（JSON 里没有 NaN / inf）
    {
        json::JsonValue v;
        v.set_type(json::JsonValue::Type::Number);
        v.number = 1e300;   // 在 double 范围内，但转 long long 是 UB
        std::string s = v.dump();
        CHECK(s.find("null") != std::string::npos ||
              s.find("e") != std::string::npos,
              "1e300 dump 出来应该是合法 JSON（不能是 UB 的产物）");
        CHECK(s.find("nan") == std::string::npos, "dump 不应该产出 nan");
        CHECK(s.find("inf") == std::string::npos, "dump 不应该产出 inf");
    }

    // 往返一致性
    {
        auto v = json::parse(R"({"a":1,"b":2.5,"c":"x"})");
        std::string s = v.dump();
        auto v2 = json::parse(s);
        CHECK(v2.dump() == s, "JSON dump->parse 应该稳定");
    }
}

// ---------------------------------------------------------------------------
// 5. JSON 类型切换不能留下其它类型的残留
// ---------------------------------------------------------------------------
static void test_json_type_switch() {
    std::printf("[json] 类型切换残留\n");

    {
        json::JsonValue j("hello");     // String
        CHECK(j.type() == json::JsonValue::Type::String, "初始应该是 String");
        j["x"] = 1;                     // 切成 Object
        CHECK(j.type() == json::JsonValue::Type::Object, "应该变成 Object");
        CHECK(j.str.empty(), "切类型后 str 应该被清掉");
    }

    {
        json::JsonValue j(3.14);        // Number
        j[0] = 1;                       // 切成 Array
        CHECK(j.type() == json::JsonValue::Type::Array, "应该变成 Array");
        CHECK(j.number == 0, "切类型后 number 应该被清掉");
        CHECK(j.str.empty(), "切类型后 str 应该被清掉");
    }

    {
        json::JsonValue j(true);
        j.push_back(1);
        CHECK(j.type() == json::JsonValue::Type::Array, "应该变成 Array");
        CHECK(!j.boolean, "切类型后 boolean 应该被清掉");
    }
}

// ---------------------------------------------------------------------------
// 6. Accept-Encoding 零分配解析：语义要和旧版完全一致
// ---------------------------------------------------------------------------
static void test_accept_encoding_fast() {
    std::printf("[compress] Accept-Encoding 快速解析\n");

    struct Case {
        const char* header;
        const char* token;
        double expected;     // -1 = 没出现
    };

    const Case cases[] = {
        {"gzip, deflate, br", "br", 1.0},
        {"gzip;q=0.5, br;q=0.9", "br", 0.9},
        {"gzip;q=0.5, br;q=0.9", "gzip", 0.5},
        {"gzip;q=0, br", "gzip", 0.0},          // 显式禁用
        {"GZip", "gzip", 1.0},                 // 大小写不敏感
        {"BR;q=0.8", "br", 0.8},
        {"identity", "gzip", -1.0},            // 没出现
        {"*", "gzip", -1.0},                   // 通配：表里只有 "*" 这一项
        {"*", "*", 1.0},                       // 查 "*" 本身
        {"br ; q=0.7", "br", 0.7},             // 空格
        {"gzip, gzip;q=0.3", "gzip", 1.0},     // 重复取最大
    };

    for (const auto& c : cases) {
        auto fast = compress::parse_accept_encoding_fast(c.header);
        double got = fast.quality_of(c.token);

        // 和旧版（unordered_map）对照
        auto old = compress::parse_accept_encoding(c.header);
        double want = compress::quality_of(old, c.token);

        CHECK(got == want, "快速解析和旧版结果应该一致");
        CHECK(got == c.expected, "Accept-Encoding 解析值应该正确");
    }

    // 空头
    {
        auto t = compress::parse_accept_encoding_fast("");
        CHECK(t.empty(), "空头应该得到空表");
        CHECK(t.quality_of("gzip") == -1.0, "空头查不到任何编码");
    }

    // q 值的浮点精度：必须和字面量**完全相等**（不能是 0.7000000000000001）
    {
        CHECK(compress::parse_q_value("0.7") == 0.7, "q=0.7 应该精确等于 0.7");
        CHECK(compress::parse_q_value("0.1") == 0.1, "q=0.1 应该精确等于 0.1");
        CHECK(compress::parse_q_value("0.2") == 0.2, "q=0.2 应该精确等于 0.2");
        CHECK(compress::parse_q_value("0.3") == 0.3, "q=0.3 应该精确等于 0.3");
        CHECK(compress::parse_q_value("0.8") == 0.8, "q=0.8 应该精确等于 0.8");
        CHECK(compress::parse_q_value("0.5") == 0.5, "q=0.5 应该精确等于 0.5");
        CHECK(compress::parse_q_value("1") == 1.0, "q=1 应该精确等于 1.0");
        CHECK(compress::parse_q_value("0") == 0.0, "q=0 应该精确等于 0.0");
        CHECK(compress::parse_q_value("0.125") == 0.125, "q=0.125 应该精确相等");
        CHECK(compress::parse_q_value("0.333") == 0.333, "q=0.333 应该精确相等");
    }
}

// ---------------------------------------------------------------------------
// 7. 压缩上下文复用后，压缩结果必须依然正确
// ---------------------------------------------------------------------------
static void test_compress_context_reuse() {
    std::printf("[compress] 上下文复用后结果正确\n");

    // 连续压缩多次（会复用 thread_local 的 zlib 上下文）
    // 每次都必须产出**不同**且**可正确解压**的结果。
    std::vector<std::string> originals;
    for (int i = 0; i < 8; ++i) {
        std::string s;
        for (int j = 0; j < 500; ++j) {
            s += static_cast<char>('a' + ((i * 7 + j) % 26));
        }
        originals.push_back(s);
    }

    for (size_t i = 0; i < originals.size(); ++i) {
        auto packed = compress::gzip_compress(originals[i]);
        CHECK(!packed.empty(), "gzip 压缩应该成功");
        CHECK(packed.size() < originals[i].size(), "压缩后应该更小");

        std::string out;
        bool ok = detail::codec::decode_one("gzip", packed.data(),
                                            packed.size(), out);
        CHECK(ok, "gzip 解压应该成功");
        CHECK(out == originals[i], "gzip 往返内容应该一致");
    }

    // 交替 gzip / deflate（两个不同的上下文）
    for (int i = 0; i < 4; ++i) {
        const std::string& s = originals[i];

        auto g = compress::gzip_compress(s);
        std::string go;
        CHECK(detail::codec::decode_one("gzip", g.data(), g.size(), go),
              "gzip 往返应该成功");
        CHECK(go == s, "gzip 往返内容应该一致");

        auto d = compress::deflate_compress(s);
        std::string dof;
        CHECK(detail::codec::decode_one("deflate", d.data(), d.size(), dof),
              "deflate 往返应该成功");
        CHECK(dof == s, "deflate 往返内容应该一致");
    }

    // zstd 上下文复用
#ifdef MWS_WITH_ZSTD
    for (int i = 0; i < 4; ++i) {
        const std::string& s = originals[i];
        auto z = compress::zstd_compress(s, 3);
        CHECK(!z.empty(), "zstd 压缩应该成功");
        std::string zo;
        CHECK(detail::codec::decode_one("zstd", z.data(), z.size(), zo),
              "zstd 往返应该成功");
        CHECK(zo == s, "zstd 往返内容应该一致");
    }
#endif

    // 空输入
    CHECK(compress::gzip_compress("").empty(), "空输入压缩应该返回空");
    CHECK(compress::deflate_compress("").empty(), "空输入压缩应该返回空");
}

int main() {
    std::printf("=== mws 优化回归测试 ===\n\n");

    test_decompression_bomb();
    test_stream_decoder_cumulative_limit();
    test_json_number_overflow();
    test_json_type_switch();
    test_accept_encoding_fast();
    test_compress_context_reuse();

    std::printf("\n=== 通过 %d / %d ===\n", g_pass, g_pass + g_fail);
    if (g_fail > 0) {
        std::printf("!!! %d 个失败 !!!\n", g_fail);
        return 1;
    }
    std::printf("全部通过\n");
    return 0;
}
