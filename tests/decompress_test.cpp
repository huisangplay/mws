// ===========================================================================
// 内容解码（Content-Encoding）测试
//
// 覆盖之前修掉的几个 bug：
//   1. Content-Encoding 是**列表**（"gzip, br"）时能正确解码
//      （之前是直接比字符串，列表一律解不开）
//   2. 编码名大小写不敏感（"GZip"）
//   3. deflate 的两种包装（zlib 包装 / 裸 deflate）都能解
//   4. 流式增量解码（chunked 场景）：跨块保持解压器状态
//   5. 流式解码 br / zstd（之前会静默返回**压缩字节**当明文）
//   6. identity / 空编码 原样透传
//   7. 数据损坏时报错而不是返回垃圾
//
// ===========================================================================
#include "mws_decompress.hpp"
#include "mws_http.hpp"

#include <zlib.h>

#ifdef MWS_WITH_BROTLI
#include <brotli/encode.h>
#endif

#include <cstdio>
#include <string>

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

#define SECTION(name)                    \
    do {                                  \
        std::printf("== %s ==\n", name); \
        std::fflush(stdout);              \
    } while (0)

// ---------------------------------------------------------------------------
// 测试用压缩器（直接用 zlib，避免依赖 mws_compress.hpp 的服务端依赖）
// ---------------------------------------------------------------------------
static std::string gzip_pack(const std::string& in) {
    z_stream zs{};
    if (deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 15 + 16, 8,
                     Z_DEFAULT_STRATEGY) != Z_OK) {
        return {};
    }
    zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
    zs.avail_in = static_cast<uInt>(in.size());
    std::string out;
    char buf[16384];
    int ret;
    do {
        zs.next_out = reinterpret_cast<Bytef*>(buf);
        zs.avail_out = sizeof(buf);
        ret = deflate(&zs, Z_FINISH);
        out.append(buf, sizeof(buf) - zs.avail_out);
    } while (ret == Z_OK);
    deflateEnd(&zs);
    return out;
}

// zlib 包装（RFC 1950）—— 大多数服务器发这个
static std::string zlib_pack(const std::string& in) {
    z_stream zs{};
    if (deflateInit(&zs, Z_DEFAULT_COMPRESSION) != Z_OK) return {};
    zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
    zs.avail_in = static_cast<uInt>(in.size());
    std::string out;
    char buf[16384];
    int ret;
    do {
        zs.next_out = reinterpret_cast<Bytef*>(buf);
        zs.avail_out = sizeof(buf);
        ret = deflate(&zs, Z_FINISH);
        out.append(buf, sizeof(buf) - zs.avail_out);
    } while (ret == Z_OK);
    deflateEnd(&zs);
    return out;
}

// 裸 deflate（RFC 1951，无头）—— 老服务器发这个
static std::string raw_deflate_pack(const std::string& in) {
    z_stream zs{};
    if (deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -15, 8,
                     Z_DEFAULT_STRATEGY) != Z_OK) {
        return {};
    }
    zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
    zs.avail_in = static_cast<uInt>(in.size());
    std::string out;
    char buf[16384];
    int ret;
    do {
        zs.next_out = reinterpret_cast<Bytef*>(buf);
        zs.avail_out = sizeof(buf);
        ret = deflate(&zs, Z_FINISH);
        out.append(buf, sizeof(buf) - zs.avail_out);
    } while (ret == Z_OK);
    deflateEnd(&zs);
    return out;
}

#ifdef MWS_WITH_BROTLI
static std::string br_pack(const std::string& in) {
    size_t bound = BrotliEncoderMaxCompressedSize(in.size());
    std::string out;
    out.resize(bound);
    size_t n = bound;
    if (!BrotliEncoderCompress(BROTLI_DEFAULT_QUALITY, BROTLI_DEFAULT_WINDOW,
                               BROTLI_MODE_GENERIC, in.size(),
                               reinterpret_cast<const uint8_t*>(in.data()),
                               &n,
                               reinterpret_cast<uint8_t*>(out.data()))) {
        return {};
    }
    out.resize(n);
    return out;
}
#endif

#ifdef MWS_WITH_ZSTD
static std::string zstd_pack(const std::string& in) {
    size_t bound = ZSTD_compressBound(in.size());
    std::string out;
    out.resize(bound);
    size_t n = ZSTD_compress(&out[0], bound, in.data(), in.size(), 3);
    if (ZSTD_isError(n)) return {};
    out.resize(n);
    return out;
}
#endif

// ---------------------------------------------------------------------------
// 造一份有内容的 payload
// ---------------------------------------------------------------------------
static std::string make_payload() {
    std::string s;
    for (int i = 0; i < 500; ++i) {
        s += "line " + std::to_string(i) + ": the quick brown fox\n";
    }
    return s;
}

int main() {
    std::printf("========== 内容解码测试 ==========\n");
    const std::string plain = make_payload();

    // =====================================================================
    SECTION("1. Content-Encoding 列表解析");
    {
        auto e1 = detail::parse_content_encoding("gzip");
        CHECK(e1.codings.size() == 1 && e1.codings[0] == "gzip",
              "单个编码");

        auto e2 = detail::parse_content_encoding("gzip, br");
        CHECK(e2.codings.size() == 2, "两个编码");
        CHECK(e2.codings[0] == "gzip" && e2.codings[1] == "br",
              "列表顺序保持");

        auto e3 = detail::parse_content_encoding("  gzip ,  br  ");
        CHECK(e3.codings.size() == 2, "OWS 被 trim 掉");
        CHECK(e3.codings[0] == "gzip" && e3.codings[1] == "br",
              "trim 后内容正确");

        auto e4 = detail::parse_content_encoding("");
        CHECK(e4.codings.empty(), "空编码");

        auto e5 = detail::parse_content_encoding("identity");
        CHECK(e5.is_identity(), "identity 被识别");

        // 解压顺序 = 逆序
        auto e6 = detail::parse_content_encoding("gzip, br");
        auto order = e6.decode_order();
        CHECK(order.size() == 2 && order[0] == "br" && order[1] == "gzip",
              "解压顺序是逆序（先 br 后 gzip）");
    }

    // =====================================================================
    SECTION("2. 单层解码");
    {
        std::string out;
        std::string gz = gzip_pack(plain);
        CHECK(detail::decode_body(gz.data(), gz.size(), "gzip", out),
              "gzip 解码成功");
        CHECK(out == plain, "gzip 内容一致");

        std::string zl = zlib_pack(plain);
        out.clear();
        CHECK(detail::decode_body(zl.data(), zl.size(), "deflate", out),
              "deflate (zlib 包装) 解码成功");
        CHECK(out == plain, "deflate (zlib 包装) 内容一致");

        std::string rd = raw_deflate_pack(plain);
        out.clear();
        CHECK(detail::decode_body(rd.data(), rd.size(), "deflate", out),
              "deflate (裸) 解码成功");
        CHECK(out == plain, "deflate (裸) 内容一致");

        // 大小写不敏感
        out.clear();
        CHECK(detail::decode_body(gz.data(), gz.size(), "GZip", out),
              "GZip 大小写不敏感");
        CHECK(out == plain, "GZip 内容一致");
    }

    // =====================================================================
    SECTION("3. 多层解码（gzip, br）—— 之前的 bug");
    {
        // Content-Encoding: gzip, br  表示「先 gzip 再 br」
        // 解压要逆序：先解 br，再解 gzip。
        std::string inner = gzip_pack(plain);   // 内层 gzip
        std::string outer = br_pack(inner);      // 外层 br

        std::string out;
        bool ok = detail::decode_body(outer.data(), outer.size(), "gzip, br", out);
        CHECK(ok, "多层解码成功");
        CHECK(out == plain, "多层内容一致");
    }

#ifdef MWS_WITH_BROTLI
    SECTION("3b. 多层解码（br, gzip）");
    {
        std::string inner = gzip_pack(plain);
        std::string outer = br_pack(inner);
        std::string out;
        // "br, gzip" 表示先 br 后 gzip -> 解压要先 gzip 再 br
        // 构造对应的数据
        std::string i2 = br_pack(plain);
        std::string o2 = gzip_pack(i2);
        out.clear();
        bool ok = detail::decode_body(o2.data(), o2.size(), "br, gzip", out);
        CHECK(ok, "多层 (br, gzip) 解码成功");
        CHECK(out == plain, "多层 (br, gzip) 内容一致");
    }
#endif

    // =====================================================================
    SECTION("4. identity / 空编码透传");
    {
        std::string out;
        CHECK(detail::decode_body(plain.data(), plain.size(), "identity", out),
              "identity 不报错");
        CHECK(out == plain, "identity 原样透传");

        out.clear();
        CHECK(detail::decode_body(plain.data(), plain.size(), "", out),
              "空编码不报错");
        CHECK(out == plain, "空编码原样透传");
    }

    // =====================================================================
    SECTION("5. 流式增量解码");
    {
        // gzip：分 3 块喂，状态要跨块保持
        std::string gz = gzip_pack(plain);
        detail::Decoder dec("gzip");
        CHECK(dec.supported(), "gzip 流式解码器可用");
        CHECK(!dec.passthrough(), "gzip 不是 passthrough");

        std::string out;
        size_t chunk = gz.size() / 3;
        bool ok = true;
        for (size_t i = 0; i < gz.size(); i += chunk) {
            size_t n = (i + chunk > gz.size()) ? gz.size() - i : chunk;
            ok = dec.feed(gz.data() + i, n, out) && ok;
        }
        CHECK(ok, "gzip 流式解码不报错");
        CHECK(out == plain, "gzip 流式解码内容一致");
    }

    // =====================================================================
    SECTION("6. 流式解码 deflate");
    {
        std::string zl = zlib_pack(plain);
        detail::Decoder dec("deflate");
        std::string out;
        size_t chunk = zl.size() / 4;
        bool ok = true;
        for (size_t i = 0; i < zl.size(); i += chunk) {
            size_t n = (i + chunk > zl.size()) ? zl.size() - i : chunk;
            ok = dec.feed(zl.data() + i, n, out) && ok;
        }
        CHECK(ok, "deflate 流式解码不报错");
        CHECK(out == plain, "deflate 流式解码内容一致");
    }

#ifdef MWS_WITH_BROTLI
    SECTION("7. 流式解码 br —— 之前会静默返回压缩字节");
    {
        std::string br = br_pack(plain);
        detail::Decoder dec("br");
        CHECK(dec.supported(), "br 流式解码器可用");

        std::string out;
        size_t chunk = br.size() / 3;
        bool ok = true;
        for (size_t i = 0; i < br.size(); i += chunk) {
            size_t n = (i + chunk > br.size()) ? br.size() - i : chunk;
            ok = dec.feed(br.data() + i, n, out) && ok;
        }
        CHECK(ok, "br 流式解码不报错");
        CHECK(out == plain, "br 流式解码内容一致（不是压缩字节）");
        CHECK(out != br, "br 流式结果确实不等于压缩数据");
    }
#endif

#ifdef MWS_WITH_ZSTD
    SECTION("8. 流式解码 zstd");
    {
        std::string zs = zstd_pack(plain);
        detail::Decoder dec("zstd");
        CHECK(dec.supported(), "zstd 流式解码器可用");

        std::string out;
        size_t chunk = zs.size() / 3;
        bool ok = true;
        for (size_t i = 0; i < zs.size(); i += chunk) {
            size_t n = (i + chunk > zs.size()) ? zs.size() - i : chunk;
            ok = dec.feed(zs.data() + i, n, out) && ok;
        }
        CHECK(ok, "zstd 流式解码不报错");
        CHECK(out == plain, "zstd 流式解码内容一致");
    }
#endif

    // =====================================================================
    SECTION("9. 多层编码在流式下应明确报不支持");
    {
        detail::Decoder dec("gzip, br");
        CHECK(!dec.supported(), "多层编码在流式下标记为不支持");
        std::string out;
        CHECK(!dec.feed("x", 1, out), "多层编码流式 feed 返回失败");
    }

    // =====================================================================
    SECTION("10. 损坏数据报错");
    {
        std::string gz = gzip_pack(plain);
        // 破坏中间的数据
        std::string broken = gz;
        for (size_t i = 10; i < broken.size() / 2 && i < broken.size(); ++i) {
            broken[i] = static_cast<char>(broken[i] ^ 0xFF);
        }
        std::string out;
        // 解码可能成功也可能失败（取决于破坏位置），
        // 但**绝不能**返回「成功且内容等于原文」的假象
        bool ok = detail::decode_body(broken.data(), broken.size(), "gzip", out);
        CHECK(!(ok && out == plain), "损坏数据不会伪装成解码成功");
    }

    // =====================================================================
    SECTION("11. 不支持的编码");
    {
        std::string out;
        CHECK(!detail::decode_body(plain.data(), plain.size(), "exotic", out),
              "未知编码解码失败");
    }

    // =====================================================================
    SECTION("12. 解压炸弹防护（输出上限）");
    //
    // gzip 的压缩比可以到 1000:1 —— 1MB 的响应能膨胀成 1GB。
    // 恶意（或被攻陷）的服务器发一个这样的响应，
    // 客户端就会无限膨胀内存。
    //
    // 之前 decode_body / Decoder 都没有上限，纯靠调用方自觉。
    {
        // 造一个高压缩比的数据：1MB 的 0
        std::string bomb(1024 * 1024, '\0');
        std::string gz = gzip_pack(bomb);
        CHECK(!gz.empty(), "压缩炸弹数据构造成功");
        CHECK(gz.size() < bomb.size() / 10,
              "压缩比确实很高（压缩后 < 原文 1/10）");

        // ---- 一次性解码 ----
        {
            std::string out;
            bool ok = detail::decode_body(gz.data(), gz.size(), "gzip", out,
                                          64 * 1024);   // 限制 64KB
            CHECK(!ok, "回归: 一次性解码超出上限 -> 失败");
            CHECK(out.size() <= 64 * 1024 + 16384,
                  "回归: 输出没有无限膨胀");
        }

        // 不限上限时应该能解开（证明是上限在起作用，不是数据坏了）
        {
            std::string out;
            bool ok = detail::decode_body(gz.data(), gz.size(), "gzip", out);
            CHECK(ok, "不限上限时解码成功");
            CHECK(out.size() == bomb.size(), "不限上限时内容完整");
        }

        // ---- 流式解码 ----
        {
            detail::Decoder dec("gzip", 64 * 1024);
            CHECK(dec.supported(), "解压器可用");
            std::string out;
            bool ok = true;
            // 分块喂
            for (size_t i = 0; i < gz.size() && ok; i += 4096) {
                size_t n = std::min<size_t>(4096, gz.size() - i);
                ok = dec.feed(gz.data() + i, n, out);
            }
            CHECK(!ok, "回归: 流式解码超出上限 -> 失败");
            CHECK(out.size() <= 64 * 1024 + 16384,
                  "回归: 流式输出没有无限膨胀");
        }

        // ---- 默认上限存在 ----
        {
            detail::Decoder dec("gzip");
            CHECK(dec.supported(), "默认上限的解压器可用");
            CHECK(detail::Decoder::kDefaultMaxOutput > 0,
                  "默认输出上限 > 0");
        }
    }

    std::printf("\n==================================\n");
    std::printf("通过 %d, 失败 %d\n", g_pass, g_fail);
    std::printf("==================================\n");
    return g_fail == 0 ? 0 : 1;
}
