// ===========================================================================
// 压缩测试：gzip / deflate / br / zstd 协商与往返
// ===========================================================================
#include "mws.hpp"
#include "mws_compress.hpp"
#include "mws_middleware.hpp"
#include "mws_client.hpp"

#include <cmath>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

using namespace mws;

static int g_pass = 0, g_fail = 0;

static void check(bool cond, const char* name, std::string_view detail = "") {
    if (cond) {
        ++g_pass;
        std::printf("  [PASS] %s\n", name);
    } else {
        ++g_fail;
        std::printf("  [FAIL] %s  %.*s\n", name, static_cast<int>(detail.size()), detail.data());
    }
    std::fflush(stdout);
}

static const uint16_t PORT = 38190;

// 一段有压缩价值的内容
static std::string make_body() {
    std::string s;
    for (int i = 0; i < 200; ++i) {
        s += "The quick brown fox jumps over the lazy dog. ";
    }
    return s;
}

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    // ---- 纯函数级测试（不需要服务器）----
    std::printf("== 编码协商 ==\n");
    {
        // 基础识别
        check(compress::accepts("gzip", "gzip"), "accepts gzip");
        check(compress::accepts("gzip, deflate, br", "br"), "accepts br");
        check(!compress::accepts("gzip", "br"), "rejects br");
        check(!compress::accepts("gzip;q=0", "gzip"), "q=0 disables gzip");
        check(compress::accepts("gzip;q=0.5", "gzip"), "q=0.5 allows gzip");

        // 协商
        auto e1 = compress::negotiate("gzip, deflate, br, zstd");
        check(e1 != compress::Encoding::none, "negotiate picks one",
              std::string(to_string(e1)));
        check(compress::to_string(e1) == "br" ||
                  compress::to_string(e1) == "zstd",
              "negotiate prefers br/zstd over gzip",
              std::string(to_string(e1)));

        // 只有 gzip -> gzip
        check(compress::negotiate("gzip") == compress::Encoding::gzip,
              "negotiate gzip only");
        // 空 -> none
        check(compress::negotiate("") == compress::Encoding::none,
              "empty accept-encoding -> none");
        // identity -> none
        check(compress::negotiate("identity") == compress::Encoding::none,
              "identity only -> none");
        // q 值高的优先
        auto e2 = compress::negotiate("gzip;q=0.1, br;q=0.9");
        check(compress::to_string(e2) == "br", "higher q wins",
              std::string(to_string(e2)));
        // 通配符
        auto e3 = compress::negotiate("*");
        check(e3 != compress::Encoding::none, "wildcard accepted",
              std::string(to_string(e3)));
        // allowed 限制
        auto e4 = compress::negotiate("gzip, br, zstd",
                                      {compress::Encoding::gzip});
        check(e4 == compress::Encoding::gzip, "allowed filter works");
    }

    std::printf("== q 值解析的严格性 ==\n");
    //
    // 曾经的 bug：
    //   q 值用 std::stod 解析 —— 它接受 "inf" / "nan"，
    //   得到 NaN。NaN 参与比较永远是 false，
    //   会让整个协商逻辑诡异地失效（所有编码都不被选中，
    //   静默退化成「不压缩」，还看不出原因）。
    //
    //   RFC 9110 §12.4.2 规定 qvalue 是 0~1 的小数，最多 3 位。
    //   非法值一律当 0（= 不接受）。
    {
        // 合法值
        //
        // 注意：q 值是小数累加出来的（0.001 = 0*1 + 0*0.1 + 1*0.01 + 1*0.001），
        // 和字面量 0.001 可能有最后一位的误差 ->
        // 用容差比较，不要用 ==。
        //
        // （名字不叫 near —— Windows 头文件里有个 near 宏，会撞车。）
        auto q_near = [](double a, double b) { return std::abs(a - b) < 1e-9; };

        check(q_near(compress::parse_q_value("0"), 0.0), "q=0");
        check(q_near(compress::parse_q_value("1"), 1.0), "q=1");
        check(q_near(compress::parse_q_value("0.5"), 0.5), "q=0.5");
        check(q_near(compress::parse_q_value("0.001"), 0.001), "q=0.001");
        check(q_near(compress::parse_q_value("1.000"), 1.0), "q=1.000");
        check(q_near(compress::parse_q_value(" 0.8 "), 0.8), "q 带空格");

        // 非法值 -> 0（= 不接受）
        check(q_near(compress::parse_q_value("nan"), 0.0), "q=nan -> 0（不是 NaN）");
        check(q_near(compress::parse_q_value("inf"), 0.0), "q=inf -> 0（不是 inf）");
        check(q_near(compress::parse_q_value("-1"), 0.0), "q=-1 -> 0");
        check(q_near(compress::parse_q_value("2"), 0.0), "q=2 -> 0");
        check(q_near(compress::parse_q_value("0.5abc"), 0.0), "q=0.5abc -> 0");
        check(q_near(compress::parse_q_value("abc"), 0.0), "q=abc -> 0");
        check(q_near(compress::parse_q_value(""), 0.0), "q=（空）-> 0");

        // 端到端：非法 q 值不能让协商崩掉
        auto bad = compress::negotiate("gzip;q=nan, br;q=inf");
        check(bad == compress::Encoding::none,
              "非法 q 值 -> 不选任何编码（而不是 NaN 静默失效）");

        // 显式 q=0 的编码要被排除
        auto zero = compress::negotiate("gzip;q=0, br;q=0.5");
        check(compress::to_string(zero) == "br",
              "q=0 的编码被排除");
    }

    std::printf("== 压缩往返 ==\n");
    {
        std::string body = make_body();
        for (auto enc : compress::available()) {
            auto packed = compress::encode(body, enc);
            check(!packed.empty(), "encode non-empty",
                  std::string(to_string(enc)));
            check(packed.size() < body.size(), "compressed smaller",
                  std::string(to_string(enc)) + " " +
                      std::to_string(packed.size()) + " vs " +
                      std::to_string(body.size()));
            auto back = compress::decode(packed, enc);
            check(back == body, "round-trip identical",
                  std::string(to_string(enc)));
        }
    }

    std::printf("== 可压缩类型 ==\n");
    {
        check(compress::compressible_type("text/html"), "text/html");
        check(compress::compressible_type("application/json"), "application/json");
        check(compress::compressible_type("text/html; charset=utf-8"),
              "with charset");
        check(!compress::compressible_type("image/png"), "image/png not");
        check(!compress::compressible_type("video/mp4"), "video/mp4 not");
        check(!compress::compressible_type("application/octet-stream"),
              "octet-stream not");
    }

    // ---- 带等级的 encode 重载 ----
    //
    // 这个重载是抽掉 compress_all / fixed_encoding 里重复的
    // switch 之后加的。顺带修了 fixed_encoding **忽略 opts.level** 的 bug。
    std::printf("== encode 带等级重载 ==\n");
    {
        const std::string body = make_body();

        for (auto enc : compress::available()) {
            // level = -1 = 用各编码默认等级
            auto def = compress::encode(body, enc, -1);
            check(!def.empty(), "encode(enc, -1) non-empty",
                  std::string(to_string(enc)));
            check(compress::decode(def, enc) == body,
                  "encode(enc, -1) 往返一致",
                  std::string(to_string(enc)));

            // 显式等级也要能往返
            auto lvl = compress::encode(body, enc, 1);
            check(!lvl.empty(), "encode(enc, 1) non-empty",
                  std::string(to_string(enc)));
            check(compress::decode(lvl, enc) == body,
                  "encode(enc, 1) 往返一致",
                  std::string(to_string(enc)));
        }

        // gzip 和 deflate 必须走**不同的**实现 ——
        // gzip 是 zlib 包装（deflateInit2 + gzip 头），
        // deflate 是裸 zlib 流（deflateInit）。
        // 之前 compress_all 的 inline switch 把两个都塞给 gzip_compress。
        auto gz = compress::encode(body, compress::Encoding::gzip, -1);
        auto df = compress::encode(body, compress::Encoding::deflate, -1);
        check(!gz.empty() && !df.empty(), "gzip/deflate 都压成功");
        check(gz != df, "gzip 和 deflate 的输出不同（没被当成同一个）");
        // gzip 流的第 3 字节是压缩方法（0x08），第 10 字节是 FLG
        check(static_cast<unsigned char>(gz[0]) == 0x1f && static_cast<unsigned char>(gz[1]) == 0x8b,
              "gzip 有正确的魔数");
    }

    // ---- 字符串重载的 encode / decode 对称性 ----
    //
    // 之前只有 encode 有字符串重载，decode 没有 —— 用起来不对称。
    std::printf("== encode/decode 字符串重载 ==\n");
    {
        const std::string body = make_body();

        auto gz = compress::encode(body, "gzip");
        check(!gz.empty(), "encode(data, \"gzip\")");
        check(compress::decode(gz, "gzip") == body, "decode(data, \"gzip\")");

        auto df = compress::encode(body, "deflate");
        check(!df.empty(), "encode(data, \"deflate\")");
        check(compress::decode(df, "deflate") == body,
              "decode(data, \"deflate\")");

#ifdef MWS_WITH_BROTLI
        auto br = compress::encode(body, "br");
        check(!br.empty(), "encode(data, \"br\")");
        check(compress::decode(br, "br") == body, "decode(data, \"br\")");
#endif
#ifdef MWS_WITH_ZSTD
        auto zs = compress::encode(body, "zstd");
        check(!zs.empty(), "encode(data, \"zstd\")");
        check(compress::decode(zs, "zstd") == body, "decode(data, \"zstd\")");
#endif

        check(compress::decode(body, "unknown-codec").empty(),
              "未知编码返回空");
    }

    // ---- 裸 deflate（RFC 1951，无 zlib 头）也能解 ----
    //
    // "Content-Encoding: deflate" 实际有两种包装：
    //   zlib 包装（RFC 1950）—— 主流
    //   裸 deflate（RFC 1951）—— 老服务器
    // 之前只支持前者。
    std::printf("== 裸 deflate 解压 ==\n");
    {
        const std::string body = make_body();

        // 手工造一个裸 deflate 块
        z_stream zs{};
        check(deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -15, 8,
                           Z_DEFAULT_STRATEGY) == Z_OK,
              "raw deflate init");
        zs.next_in = reinterpret_cast<Bytef*>(
            const_cast<char*>(body.data()));
        zs.avail_in = static_cast<uInt>(body.size());
        std::string raw;
        char buf[16384];
        int ret;
        do {
            zs.next_out = reinterpret_cast<Bytef*>(buf);
            zs.avail_out = sizeof(buf);
            ret = deflate(&zs, Z_FINISH);
            raw.append(buf, sizeof(buf) - zs.avail_out);
        } while (ret == Z_OK);
        deflateEnd(&zs);

        check(!raw.empty(), "raw deflate produced data");
        check(compress::decode(raw, "deflate") == body,
              "裸 deflate 解压正确");

        // zlib 包装也要能解（回归）
        auto zl = compress::encode(body, "deflate");
        check(compress::decode(zl, "deflate") == body,
              "zlib 包装 deflate 解压正确");
    }

    // ---- HTTP 级测试 ----
    std::printf("== HTTP 压缩响应 ==\n");
    {
        Server srv;
        compress::compress_all(srv, {.min_size = 100});

        srv.get("/big", [](const Req&, Res& res) {
            res.json(std::map<std::string, std::string>{{"data", make_body()}});
        });
        srv.get("/small", [](const Req&, Res& res) {
            res.text("tiny");
        });

        std::thread th([&] { srv.run("127.0.0.1", PORT); });
        std::this_thread::sleep_for(std::chrono::milliseconds(400));

        Client cli("http://127.0.0.1:" + std::to_string(PORT));
        // raw：关掉自动解压，才能看到原始压缩体和 content-encoding 头
        Client raw("http://127.0.0.1:" + std::to_string(PORT));
        raw.accept_compressed(false);

        // gzip
        {
            auto r = raw.get("/big", {{"Accept-Encoding", "gzip"}});
            check(r && r->status == 200, "gzip status 200");
            if (r) {
                check(r->header("content-encoding") == "gzip",
                      "gzip content-encoding header",
                      r->header("content-encoding"));
                check(r->body.size() < make_body().size(), "gzip body smaller",
                      std::to_string(r->body.size()));
                auto dec = compress::decode(r->body, compress::Encoding::gzip);
                check(dec.find("quick brown fox") != std::string::npos,
                      "gzip decodes correctly");
            }
        }

        // br
        {
            auto r = raw.get("/big", {{"Accept-Encoding", "br"}});
            check(r && r->status == 200, "br status 200");
            if (r) {
                check(r->header("content-encoding") == "br",
                      "br content-encoding header",
                      r->header("content-encoding"));
                auto dec = compress::decode(r->body, compress::Encoding::br);
                check(dec.find("quick brown fox") != std::string::npos,
                      "br decodes correctly");
            }
        }

        // zstd
        {
            auto r = raw.get("/big", {{"Accept-Encoding", "zstd"}});
            check(r && r->status == 200, "zstd status 200");
            if (r) {
                check(r->header("content-encoding") == "zstd",
                      "zstd content-encoding header",
                      r->header("content-encoding"));
                auto dec = compress::decode(r->body, compress::Encoding::zstd);
                check(dec.find("quick brown fox") != std::string::npos,
                      "zstd decodes correctly");
            }
        }

        // 客户端自动解压路径
        {
            auto r = cli.get("/big", {{"Accept-Encoding", "gzip"}});
            check(r && r->status == 200, "auto-decompress status 200");
            if (r) {
                check(r->body.find("quick brown fox") != std::string::npos,
                      "auto-decompress gzip body readable");
            }
        }
        {
            auto r = cli.get("/big", {{"Accept-Encoding", "br"}});
            check(r && r->status == 200, "auto-decompress br status 200");
            if (r) {
                check(r->body.find("quick brown fox") != std::string::npos,
                      "auto-decompress br body readable");
            }
        }
        {
            auto r = cli.get("/big", {{"Accept-Encoding", "zstd"}});
            check(r && r->status == 200, "auto-decompress zstd status 200");
            if (r) {
                check(r->body.find("quick brown fox") != std::string::npos,
                      "auto-decompress zstd body readable");
            }
        }

        // 不支持的编码 -> 不压缩
        {
            auto r = raw.get("/big", {{"Accept-Encoding", "exotic-codec"}});
            check(r && r->status == 200, "unknown encoding status 200");
            if (r) {
                check(r->header("content-encoding").empty(),
                      "unknown encoding -> no compression",
                      r->header("content-encoding"));
            }
        }

        // 不接受任何压缩
        {
            auto r = raw.get("/big", {{"Accept-Encoding", "identity"}});
            check(r && r->status == 200, "identity status 200");
            if (r) {
                check(r->header("content-encoding").empty(),
                      "identity -> no compression");
            }
        }

        // 小响应不压缩
        {
            auto r = raw.get("/small", {{"Accept-Encoding", "gzip"}});
            check(r && r->status == 200, "small status 200");
            if (r) {
                check(r->header("content-encoding").empty(),
                      "small response not compressed");
                check(r->body == "tiny", "small body intact");
            }
        }

        // Vary 头
        //
        // 注意：Vary 的字段名是**大小写不敏感**的
        // （RFC 9110 §8.8.3）——
        // 所以这里做大小写不敏感的匹配，
        // 而不是死磕 "accept-encoding" 这个小写形式。
        {
            auto r = raw.get("/big", {{"Accept-Encoding", "gzip"}});
            std::string vary(r ? r->header("vary") : std::string_view());
            std::string vary_lower = vary;
            for (auto& c : vary_lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            check(!vary_lower.empty() &&
                      vary_lower.find("accept-encoding") != std::string::npos,
                  "vary: accept-encoding present", vary);
            check(r && !r->header("x-original-content-length").empty(),
                  "x-original-content-length present");
        }

        srv.stop();
        th.join();
    }

    // =====================================================================
    std::printf("== Vary 头累加（CORS + 压缩）==\n");
    //
    // 回归：Vary 是**可以累加**的头（RFC 9110 §8.8.3）。
    //
    // CORS 中间件要设 "Vary: Origin"，
    // 压缩中间件要设 "Vary: Accept-Encoding"。
    // 之前两边都用 res.header("vary", ...)（覆盖语义），
    // 后执行的会把先执行的**冲掉** ——
    //
    //   只有 "Vary: Accept-Encoding"（Origin 丢了）
    //   或者只有 "Vary: Origin"（Accept-Encoding 丢了）
    //
    // 后果：CDN / 浏览器缓存**分不清**响应变体 ——
    // 一个带 Origin 的响应被当成通用响应缓存，
    // 另一个 Origin 的用户拿到了错的 CORS 头。
    {
        Server srv;
        compress::compress_all(srv, {.min_size = 100});
        mw::cors(srv, {.allow_origins = {"http://example.com"}});

        srv.get("/big", [](const Req&, Res& res) {
            res.json(std::map<std::string, std::string>{{"data", make_body()}});
        });

        std::thread th([&] { srv.run("127.0.0.1", PORT + 1); });
        std::this_thread::sleep_for(std::chrono::milliseconds(400));

        Client raw("http://127.0.0.1:" + std::to_string(PORT + 1));
        raw.accept_compressed(false);

        auto r = raw.get("/big", {{"Accept-Encoding", "gzip"},
                                  {"Origin", "http://example.com"}});
        check(r && r->status == 200, "vary: 请求成功");

        if (r) {
            std::string vary(r->header("vary"));
            std::string lower = vary;
            for (auto& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

            check(lower.find("origin") != std::string::npos,
                  "回归: Vary 里有 Origin", vary);
            check(lower.find("accept-encoding") != std::string::npos,
                  "回归: Vary 里有 Accept-Encoding", vary);
            check(!r->header("access-control-allow-origin").empty(),
                  "vary: CORS 头也在");
        }

        srv.stop();
        th.join();
    }

    std::printf("\n结果: %d 通过, %d 失败\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
