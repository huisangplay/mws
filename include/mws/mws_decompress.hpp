// ===========================================================================
// mws_decompress.hpp —— 内容解码（Content-Encoding 解压）
//
// 用途：
//   * HTTP 客户端收到压缩响应时自动解压
//   * 任何需要「按 Content-Encoding 解压字节流」的地方
//
// 支持的编码：
//   gzip / x-gzip  —— zlib
//   deflate         —— zlib（raw / zlib 包装都试）
//   br              —— Brotli（需要 MWS_WITH_BROTLI）
//   zstd            —— Zstd（需要 MWS_WITH_ZSTD）
//   identity        —— 不处理
//
// 两个入口：
//   decode_body()     —— 一次性解压完整 body
//   Decoder           —— 流式增量解码器（chunked / SSE 场景）
//
// 为什么单独一个文件？
//   * zlib / brotli / zstd 的调用样板代码很长（inflate 循环、缓冲区、错误处理），
//     内联在 mws_client.hpp 里既占地方又容易写错。
//   * 服务端和客户端都可能要用 —— 放在独立头文件里两边都能 include，
//     不会让客户端头文件平白多出 brotli / zstd 的编译开销。
// ===========================================================================
#pragma once

#ifndef MWS_MOD_DECOMPRESS
#define MWS_MOD_DECOMPRESS

#include "mws_http.hpp"
#include "mws_str.hpp"
// TLS 安全封装（MinGW 上 thread_local + 非平凡析构会崩，见 mws_tls.hpp）
#include "mws_tls.hpp"

#include <zlib.h>

#ifdef MWS_WITH_BROTLI
#include <brotli/decode.h>
#endif
#ifdef MWS_WITH_ZSTD
#include <zstd.h>
#endif

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace mws {
namespace detail {

// ---------------------------------------------------------------------------
// 单编码解码 —— 内部用
//
// 返回 false 表示这个编码不认识，或者数据解不开。
// ---------------------------------------------------------------------------
namespace codec {

// ---------------------------------------------------------------------------
// zlib 的 const 边界
//
// zlib 的 z_stream.next_in 是 **Bytef\***（unsigned char\*，非 const），
// 但 inflate() **从不修改**输入缓冲区 —— 它只读。
//
// 于是这里就有个类型上的「窟窿」：要填 next_in 就得把 const char\*
// 转成 Bytef\*，也就是**丢掉 const**。
//
// ⚠️ 直接 `(Bytef*)data` 有两个问题：
//   1) 丢掉 const 本身在 C++ 里是**可以**的（reinterpret_cast 允许），
//      但如果 zlib 真写了输入缓冲区，就是 UB ——
//      编译器可能据此优化（比如把 data 当作只读，缓存到寄存器里）。
//   2) 裸的 C 风格转换在 -Wcast-qual 下会报警告，
//      让人以为这里有真问题（其实没有）。
//
// 正确做法：把转换**封装成一个具名函数**，并写清楚「为什么安全」：
//   * 转换只在这一处发生，读者一眼能看到；
//   * 注释说明 zlib 只读不改；
//   * 避免 4 处散落的裸转换。
//
// 另外用 const_cast 而不是 reinterpret_cast ——
// 前者表达的是「我确信这里不会写」，语义更准确；
// 而且 const_cast 保留了对**原始指针类型**的追踪，
// 比 reinterpret_cast 更不容易被误用到别的地方。
// ---------------------------------------------------------------------------
[[nodiscard]] inline Bytef* zlib_in(const char* data) noexcept {
    // zlib 只读输入缓冲区（inflate/deflate 都不会写 next_in 指向的内存）。
    // 这里丢掉 const 只是为了满足 zlib 那边的历史遗留签名。
    return const_cast<Bytef*>(reinterpret_cast<const Bytef*>(data));
}

// zlib 通用 inflate 循环。
//
// window_bits 的含义（zlib 文档）：
//   MAX_WBITS      -> 只接受 zlib 包装（RFC 1950）
//   16 + MAX_WBITS -> 只接受 gzip 包装（RFC 1952）
//   32 + MAX_WBITS -> 自动识别 gzip / zlib
//
// 注意：**没有**「自动识别 zlib 和裸 deflate」的档位，
// 裸 deflate（RFC 1951）要用 -MAX_WBITS。
[[nodiscard]] inline bool inflate_all(const char* data, size_t size, int window_bits,
                         std::string& out, size_t max_output = 0) {
    z_stream zs{};
    if (inflateInit2(&zs, window_bits) != Z_OK) return false;

    // zlib 的 avail_in 是 uInt（32 位）。直接 (uInt)size 会在
    // size > 4GB 时**静默截断**，只解出低 32 位的数据，
    // 却可能返回 Z_STREAM_END（看起来成功了，内容却是坏的）。
    // 所以这里分块喂进去：每块最多 1GB，绝不溢出 uInt。
    constexpr size_t kChunk = size_t(1) << 30;

    zs.next_in = zlib_in(data);

    out.clear();
    // reserve 的容量估算不能溢出：size * 2 在 size > SIZE_MAX/2 时会绕回
    // 一个比 size 还小的值，导致 reserve 反而少分配。
    out.reserve(size > (SIZE_MAX / 2) ? size : size * 2);

    char buf[16384];
    int ret = Z_OK;
    size_t fed = 0;
    do {
        zs.avail_in = static_cast<uInt>(
            (size - fed) < kChunk ? (size - fed) : kChunk);
        zs.next_in = zlib_in(data + fed);
        fed += zs.avail_in;

        do {
            zs.next_out = reinterpret_cast<Bytef*>(buf);
            zs.avail_out = sizeof(buf);
            ret = inflate(&zs, Z_NO_FLUSH);
            if (ret != Z_OK && ret != Z_STREAM_END && ret != Z_BUF_ERROR) {
                inflateEnd(&zs);
                return false;
            }
            out.append(buf, sizeof(buf) - zs.avail_out);
            // 解压炸弹防护：输出超过上限就停
            //
            // gzip 的压缩比可以到 1000:1，
            // 1MB 的响应能解压出 1GB —— 不限制就是内存炸弹。
            if (max_output > 0 && out.size() > max_output) {
                inflateEnd(&zs);
                return false;
            }
            // Z_BUF_ERROR 且没有进展 -> 不会再有输出了，退出
            //
            // 不检查这个的话，遇到数据损坏时会**死循环**：
            // inflate 返回 Z_DATA_ERROR 时 avail_in 不变，
            // 循环条件 `avail_in > 0` 永远成立。
        } while (ret != Z_STREAM_END && zs.avail_in > 0 && ret != Z_BUF_ERROR);

        // 本块喂完了但流还没结束 -> 继续喂下一块
        if (ret != Z_STREAM_END && fed < size) continue;
        break;
    } while (ret != Z_STREAM_END && ret != Z_BUF_ERROR);

    inflateEnd(&zs);
    // Z_STREAM_END 才是「完整解压完」。中途断了就是数据被截断。
    return ret == Z_STREAM_END;
}

#ifdef MWS_WITH_BROTLI
[[nodiscard]] inline bool brotli_all(const char* data, size_t size, std::string& out,
                       size_t max_output = 0) {
    BrotliDecoderState* dec =
        BrotliDecoderCreateInstance(nullptr, nullptr, nullptr);
    if (!dec) return false;

    const uint8_t* next_in = reinterpret_cast<const uint8_t*>(data);
    size_t avail_in = size;
    out.clear();

    char buf[16384];
    while (true) {
        uint8_t* next_out = reinterpret_cast<uint8_t*>(buf);
        size_t avail_out = sizeof(buf);
        BrotliDecoderResult r = BrotliDecoderDecompressStream(
            dec, &avail_in, &next_in, &avail_out, &next_out, nullptr);
        out.append(buf, sizeof(buf) - avail_out);
        if (r == BROTLI_DECODER_RESULT_SUCCESS) break;
        if (r == BROTLI_DECODER_RESULT_ERROR) {
            BrotliDecoderDestroyInstance(dec);
            return false;
        }
        if (r == BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT) {
            // 解压炸弹防护：输出超过上限就停
            // （brotli 的压缩比可以到 1000:1，不限制就是内存炸弹）
            if (max_output > 0 && out.size() > max_output) {
                BrotliDecoderDestroyInstance(dec);
                return false;
            }
            continue;
        }
        // NEEDS_MORE_INPUT：输入用完了但流没结束 -> 数据被截断
        BrotliDecoderDestroyInstance(dec);
        return false;
    }
    BrotliDecoderDestroyInstance(dec);
    return true;
}
#endif

#ifdef MWS_WITH_ZSTD

namespace zstd_detail {

// 每线程的 ZSTD 解压上下文持有者
//
// ⚠️ 存在的唯一理由：**在线程退出时释放 ZSTD_DCtx**。
//    ZSTD_DCtx 里有几 MB 的工作区，
//    短命线程不释放的话会一直漏内存。
struct ZstdDCtxHolder {
    ZSTD_DCtx* ctx = nullptr;

    ~ZstdDCtxHolder() {
        if (ctx) {
            ZSTD_freeDCtx(ctx);
            ctx = nullptr;
        }
    }

    ZstdDCtxHolder() = default;
    ZstdDCtxHolder(const ZstdDCtxHolder&) = delete;
    ZstdDCtxHolder& operator=(const ZstdDCtxHolder&) = delete;
};

}  // namespace zstd_detail

[[nodiscard]] inline bool zstd_all(const char* data, size_t size, std::string& out,
                     size_t max_output = 0) {
    // 复用线程本地的 ZSTD 解压上下文。
    //
    // ZSTD_createDStream() 每次都会新建一个上下文（几 MB 的工作区），
    // 用完 ZSTD_freeDStream() 释放 —— 每解一个 zstd 响应就 malloc+free 一次。
    // ZSTD_DCtx_reset() 可以复用已分配的内存。
    // ⚠️ 用 mws::tls::ctx 而不是 `thread_local ZSTD_DCtx*`：
    //   裸指针版在**线程退出时不会释放** ZSTD_DCtx
    //   （几 MB 工作区）-> 短命线程会一直漏内存。
    //   ctx 版在线程退出时自动 ZSTD_freeDCtx ✓
    auto& ds = mws::tls::ctx<zstd_detail::ZstdDCtxHolder>();
    if (!ds.ctx) {
        ds.ctx = ZSTD_createDCtx();
        if (!ds.ctx) return false;
    }
    // reset_session_only：只重置会话状态，保留已分配的内存。
    if (ZSTD_isError(ZSTD_DCtx_reset(ds.ctx, ZSTD_reset_session_only))) {
        return false;
    }
    if (ZSTD_isError(ZSTD_initDStream(ds.ctx))) {
        return false;
    }

    const uint8_t* next_in = reinterpret_cast<const uint8_t*>(data);
    size_t avail_in = size;
    out.clear();

    char buf[16384];
    size_t last_ret = 1;
    while (avail_in > 0) {
        ZSTD_inBuffer in{next_in, avail_in, 0};
        ZSTD_outBuffer ob{buf, sizeof(buf), 0};
        size_t ret = ZSTD_decompressStream(ds.ctx, &ob, &in);
        if (ZSTD_isError(ret)) {
            // 注意：**不**释放 ds —— 它是 thread_local 复用的上下文
            return false;
        }
        last_ret = ret;
        out.append(buf, ob.pos);
        next_in += in.pos;
        avail_in -= in.pos;
        // 解压炸弹防护：输出超过上限就停
        if (max_output > 0 && out.size() > max_output) {
            return false;
        }
        // ret == 0 表示当前帧完整结束（多帧时还有 avail_in 会继续下一轮）
        if (ret == 0 && avail_in == 0) break;
        if (in.pos == 0 && ob.pos < sizeof(buf)) break;   // 没进展了
    }
    // 帧未结束（输入被截断）不能当成功 —— 否则半截 body 会被当作完整响应。
    return last_ret == 0;
}
#endif

// 按单个编码解码（不认识返回 false）。
[[nodiscard]] inline bool decode_one(std::string_view encoding, const char* data,
                       size_t size, std::string& out, size_t max_output = 0) {
    if (iequals(encoding, "gzip") || iequals(encoding, "x-gzip")) {
        // gzip 包装（RFC 1952）
        return inflate_all(data, size, 16 + MAX_WBITS, out, max_output);
    }
    if (iequals(encoding, "deflate")) {
        // deflate 有两种包装（RFC 9110 §8.4.1）：
        //   "zlib" 包装（RFC 1950）—— 主流
        //   裸 deflate（RFC 1951）—— 老服务器
        //
        // 先试 zlib 包装，失败再试裸的。
        //
        // 注意：两种的 window_bits 不同 ——
        //   zlib 包装 -> MAX_WBITS
        //   裸 deflate -> -MAX_WBITS
        // 用 16+MAX_WBITS（gzip 专用）会直接报 Z_DATA_ERROR。
        if (inflate_all(data, size, MAX_WBITS, out, max_output)) return true;
        return inflate_all(data, size, -MAX_WBITS, out, max_output);
    }
#ifdef MWS_WITH_BROTLI
    if (iequals(encoding, "br")) {
        return brotli_all(data, size, out, max_output);
    }
#endif
#ifdef MWS_WITH_ZSTD
    if (iequals(encoding, "zstd")) {
        return zstd_all(data, size, out, max_output);
    }
#endif
    return false;
}

}  // namespace codec

// ---------------------------------------------------------------------------
// decode_body —— 一次性解压整个 body
//
// encoding 是 Content-Encoding 头的内容，**可以是列表**：
//
//   decode_body(data, "gzip", out)        单层
//   decode_body(data, "gzip, br", out)    两层
//
// 解压顺序是逆序（先解最内层），符合 RFC 9110 §8.4。
//
// 成功返回 true；失败返回 false（out 可能是半成品，调用方要丢弃）。
//
// max_output 是**解压后**的大小上限（0 = 不限）。
// 用来防「解压炸弹」—— 压缩比可以到 1000:1，
// 1MB 的响应能膨胀成 1GB。
// ---------------------------------------------------------------------------
[[nodiscard]] inline bool decode_body(const char* data, size_t size,
                        std::string_view encoding, std::string& out,
                        size_t max_output = 0) {
    ContentEncodings enc = parse_content_encoding(encoding);
    if (enc.is_identity()) {
        out.assign(data, size);
        return true;
    }
    if (enc.empty()) {
        out.assign(data, size);
        return true;
    }

    // 从内到外解：gzip, br  ->  先 br 再 gzip
    std::vector<std::string_view> order = enc.decode_order();

    std::string cur(data, size);
    std::string next;
    for (std::string_view coding : order) {
        if (!codec::decode_one(coding, cur.data(), cur.size(), next, max_output)) {
            return false;
        }
        cur.swap(next);
    }
    out.swap(cur);
    return true;
}

// ---------------------------------------------------------------------------
// Decoder —— 流式增量解码器
//
// 用于 chunked 响应 / SSE：数据是一块一块来的，
// 每块都要能增量解码。
//
// 用法：
//   Decoder dec("gzip");
//   std::string out;
//   dec.feed(chunk, out);   // out 是这一块解出来的内容
//
// 限制：
//   * gzip / deflate 支持真正的增量（保留 inflate 状态）
//   * br / zstd 也支持增量
//   * 多层编码（"gzip, br"）在流式下**不支持**
//     —— 因为内层的输出要喂给外层，而流式下内层还没解完。
//     多层时 feed() 返回 false。
// ---------------------------------------------------------------------------
class Decoder {
public:
    // ---- 输出上限（防止解压炸弹）----
    //
    // gzip / zstd 这类压缩格式的**解压比可以高到上千倍** ——
    // 1MB 的压缩包能解压出 1GB。
    //
    // 恶意（或被攻陷）的服务器发一个这样的响应，
    // 客户端就会无限膨胀内存 —— 这是真实存在的攻击面
    // （"zip bomb" / "decompression bomb"）。
    //
    // 默认 64MB。超过就停止解压并返回 false。
    static constexpr size_t kDefaultMaxOutput = 64u * 1024 * 1024;

    explicit Decoder(std::string_view encoding,
                     size_t max_output = kDefaultMaxOutput)
        : max_output_(max_output) {
        ContentEncodings enc = parse_content_encoding(encoding);
        if (enc.is_identity() || enc.empty()) {
            mode_ = Mode::passthrough;
            return;
        }
        if (enc.codings.size() > 1) {
            // 多层：流式下做不了
            mode_ = Mode::unsupported;
            return;
        }
        std::string_view c = enc.codings[0];
        if (iequals(c, "gzip") || iequals(c, "x-gzip")) {
            mode_ = Mode::gzip;
        } else if (iequals(c, "deflate")) {
            mode_ = Mode::deflate;
#ifdef MWS_WITH_BROTLI
        } else if (iequals(c, "br")) {
            mode_ = Mode::brotli;
#endif
#ifdef MWS_WITH_ZSTD
        } else if (iequals(c, "zstd")) {
            mode_ = Mode::zstd;
#endif
        } else {
            mode_ = Mode::unsupported;
        }
    }

    // 这个解码器能不能用
    [[nodiscard]] bool supported() const {
        return mode_ != Mode::unsupported;
    }

    // 是否原样透传（identity / 无编码）
    bool passthrough() const { return mode_ == Mode::passthrough; }

    // 喂一块数据，把解出来的内容追加到 out。
    //
    // 返回 false 表示解码失败（数据损坏 / 编码不支持）。
    [[nodiscard]] bool feed(const char* data, size_t size, std::string& out) {
        // 输出上限检查（在解压**之前**）——
        // 已经超了就直接失败，不要再往里灌数据。
        //
        // 注意：这里比的是**解码器自己的累计输出量**，不是 out.size()。
        // out 是调用方持有的缓冲区，调用方可能每块都传一个新的空串，
        // 那样的话 out.size() 永远接近 0，上限就形同虚设了。
        if (max_output_ > 0 && total_out_ >= max_output_) return false;

        size_t before = out.size();
        bool ok = feed_inner(data, size, out, before);
        if (ok) total_out_ += (out.size() - before);
        return ok;
    }

    [[nodiscard]] bool feed(std::string_view data, std::string& out) {
        return feed(data.data(), data.size(), out);
    }

private:
    bool feed_inner(const char* data, size_t size, std::string& out,
                    size_t out_base) {
        switch (mode_) {
            case Mode::passthrough:
                out.append(data, size);
                return true;
            case Mode::unsupported:
                return false;
            case Mode::gzip:
            case Mode::deflate:
                return feed_zlib(data, size, out, out_base);
#ifdef MWS_WITH_BROTLI
            case Mode::brotli:
                return feed_brotli(data, size, out, out_base);
#endif
#ifdef MWS_WITH_ZSTD
            case Mode::zstd:
                return feed_zstd(data, size, out, out_base);
#endif
        }
        return false;
    }

    enum class Mode {
        passthrough,
        unsupported,
        gzip,
        deflate,
#ifdef MWS_WITH_BROTLI
        brotli,
#endif
#ifdef MWS_WITH_ZSTD
        zstd,
#endif
    };

    // ---- zlib 增量 ----
    //
    // 关键：inflate 的状态（zs）要**跨块保留**，
    // 每次只喂新数据，不能每次重新 init。
    //
    // window_bits：
    //   gzip      -> 16 + MAX_WBITS
    //   deflate   -> MAX_WBITS（zlib 包装）
    //
    // 注意流式下没法「先试 zlib 再试裸的」——
    // 一旦开始 inflate 就不能换 window_bits 了。
    // 所以 deflate 的流式只支持 zlib 包装（绝大多数服务器都是这个）。
    bool feed_zlib(const char* data, size_t size, std::string& out,
                   size_t out_base) {
        if (!zs_ready_) {
            int wb = (mode_ == Mode::gzip) ? (16 + MAX_WBITS) : MAX_WBITS;
            if (inflateInit2(&zs_, wb) != Z_OK) return false;
            zs_ready_ = true;
        }

        zs_.next_in = codec::zlib_in(data);
        // avail_in 是 uInt（32 位）—— 超大块要分段喂
        //
        // 之前直接 (uInt)size 会**截断**：
        //   size = 0x100000000 (4GB) -> avail_in = 0
        //   -> inflate 什么都不做，还以为数据喂完了。
        size_t remaining = size;
        const char* p = data;

        char buf[16384];
        while (remaining > 0) {
            const uInt chunk = (remaining > 0xFFFFFFFFu)
                                    ? 0xFFFFFFFFu
                                    : static_cast<uInt>(remaining);
            zs_.next_in = codec::zlib_in(p);
            zs_.avail_in = chunk;

            int ret = Z_OK;
            do {
                zs_.next_out = reinterpret_cast<Bytef*>(buf);
                zs_.avail_out = sizeof(buf);
                ret = inflate(&zs_, Z_NO_FLUSH);
                if (ret != Z_OK && ret != Z_STREAM_END && ret != Z_BUF_ERROR) {
                    return false;
                }
                out.append(buf, sizeof(buf) - zs_.avail_out);
                // 解压炸弹防护：输出超过上限就停
                //
                // 用解码器自己的累计输出量来判断，
                // 不能用 out.size()（out 是调用方的缓冲区，可能被复用/重置）。
                if (max_output_ > 0 &&
                    total_out_ + (out.size() - out_base) > max_output_) {
                    return false;
                }
                // Z_BUF_ERROR 表示「暂时没有更多输出」——
                // 正常情况（等下一块）就该停。
                //
                // 不加这个判断的话，数据损坏时 inflate 返回 Z_DATA_ERROR
                // 而 avail_in 不变 -> 死循环。
            } while (ret != Z_STREAM_END && zs_.avail_in > 0 &&
                     ret != Z_BUF_ERROR);

            if (ret == Z_STREAM_END) return true;

            // 这一块喂完了，接着喂下一块
            size_t consumed = chunk - zs_.avail_in;
            p += consumed;
            remaining -= consumed;
            if (consumed == 0 && ret == Z_BUF_ERROR) break;   // 没进展
        }
        return true;
    }

#ifdef MWS_WITH_BROTLI
    bool feed_brotli(const char* data, size_t size, std::string& out,
                     size_t out_base) {
        if (!brotli_dec_) {
            brotli_dec_ =
                BrotliDecoderCreateInstance(nullptr, nullptr, nullptr);
            if (!brotli_dec_) return false;
        }
        const uint8_t* next_in = reinterpret_cast<const uint8_t*>(data);
        size_t avail_in = size;
        char buf[16384];
        while (true) {
            uint8_t* next_out = reinterpret_cast<uint8_t*>(buf);
            size_t avail_out = sizeof(buf);
            BrotliDecoderResult r = BrotliDecoderDecompressStream(
                brotli_dec_, &avail_in, &next_in, &avail_out, &next_out, nullptr);
            out.append(buf, sizeof(buf) - avail_out);
            // 解压炸弹防护
            if (max_output_ > 0 &&
                total_out_ + (out.size() - out_base) > max_output_) {
                return false;
            }
            if (r == BROTLI_DECODER_RESULT_SUCCESS) return true;
            if (r == BROTLI_DECODER_RESULT_ERROR) return false;
            if (r == BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT) continue;
            // NEEDS_MORE_INPUT：正常 —— 等下一块
            return true;
        }
    }
#endif

#ifdef MWS_WITH_ZSTD
    bool feed_zstd(const char* data, size_t size, std::string& out,
                   size_t out_base) {
        if (!zstd_ds_) {
            zstd_ds_ = ZSTD_createDStream();
            if (!zstd_ds_) return false;
            if (ZSTD_isError(ZSTD_initDStream(zstd_ds_))) return false;
        }
        const uint8_t* next_in = reinterpret_cast<const uint8_t*>(data);
        size_t avail_in = size;
        char buf[16384];
        while (avail_in > 0) {
            ZSTD_inBuffer in{next_in, avail_in, 0};
            ZSTD_outBuffer ob{buf, sizeof(buf), 0};
            size_t ret = ZSTD_decompressStream(zstd_ds_, &ob, &in);
            if (ZSTD_isError(ret)) return false;
            out.append(buf, ob.pos);
            // 解压炸弹防护
            if (max_output_ > 0 &&
                total_out_ + (out.size() - out_base) > max_output_) {
                return false;
            }
            next_in += in.pos;
            avail_in -= in.pos;
            if (in.pos == 0 && ob.pos < sizeof(buf)) break;
        }
        return true;
    }
#endif

    Mode mode_ = Mode::unsupported;
    z_stream zs_{};
    bool zs_ready_ = false;
    size_t max_output_ = kDefaultMaxOutput;
    // 解码器自己的**累计**输出量。
    //
    // 不能用 out.size() 来判断是否超过上限 —— out 是调用方的缓冲区，
    // 调用方可能每块都传一个新的空串（那样 out.size() 永远接近 0），
    // 或者往同一个 out 里塞别的内容。
    // 只有解码器自己知道它一共吐了多少字节。
    size_t total_out_ = 0;
#ifdef MWS_WITH_BROTLI
    BrotliDecoderState* brotli_dec_ = nullptr;
#endif
#ifdef MWS_WITH_ZSTD
    ZSTD_DStream* zstd_ds_ = nullptr;
#endif

public:
    ~Decoder() {
#ifdef MWS_WITH_BROTLI
        if (brotli_dec_) BrotliDecoderDestroyInstance(brotli_dec_);
#endif
#ifdef MWS_WITH_ZSTD
        if (zstd_ds_) ZSTD_freeDStream(zstd_ds_);
#endif
        if (zs_ready_) inflateEnd(&zs_);
    }

    Decoder(const Decoder&) = delete;
    Decoder& operator=(const Decoder&) = delete;
};

}  // namespace detail
}  // namespace mws

#endif // MWS_MOD_DECOMPRESS
