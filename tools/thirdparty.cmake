# ===========================================================================
# tools/thirdparty.cmake —— 把第三方头文件内联进发布版单头文件
#
# 目标：发布产物只有 **两个文件**
#     include/mws.hpp     （单头文件，第三方内容已内联）
#     lib/libmws.a        （单静态库，含第三方实现）
#
# 别人拿到这个库，只需要拷贝这两个文件就能用，
# 不需要 uWebSockets / uSockets / zlib / brotli / zstd 的任何头文件。
#
# ---------------------------------------------------------------------------
# 内联策略（按第三方库分别处理）
#
#   1. uWebSockets —— 纯模板头文件，**实现**必须在用户的 TU 里实例化，
#      所以必须把 .h 的内容原样内联。
#      排除用不到的：Http3*.h（需要 quic.h，HTTP/3 不支持）、
#                    ClientApp.h（mws 不用）。
#
#   2. uSockets —— libusockets.h 是自包含的 C 头（只依赖系统 winsock2.h），
#      直接内联即可。实现（.c）在 libmws.a 里。
#
#   3. zlib —— zlib.h 依赖 zconf.h（纯配置宏，无 include）。
#      两个都要内联。实现（.c）在 libmws.a 里。
#
#   4. brotli —— encode.h / decode.h 依赖 port.h / types.h / shared_dictionary.h。
#      全部内联（带 include guard，不会重复定义）。
#
#   5. zstd —— zstd.h 依赖 zstd_errors.h。两个都内联。
#
# ---------------------------------------------------------------------------
# 为什么**内联**而不是**只留声明**？
#
#   因为第三方头文件里的**模板 / inline 函数**必须跟着头文件走
#   （uWebSockets 整个就是模板库）。而 C 库（zlib/brotli/zstd/uSockets）
#   的头文件虽然只有声明，但用户代码会直接调用它们的类型和宏
#   （比如 zlib 的 Bytef / uLong，zstd 的 ZSTD_CCtx）。
#
#   所以统一策略：**头文件内容全部内联**，实现全在 libmws.a。
#   两边对得上 —— 声明来自头文件，符号来自静态库。
#
# ---------------------------------------------------------------------------
# 关键技术点：**每个第三方头包在自己的唯一 guard 里**
#
#   不能依赖「拓扑序」来拼接 uWebSockets 的头，因为它们之间存在
#   **循环依赖**：
#
#       App.h      -> HttpCache.h
#       HttpCache.h -> App.h
#
#   （它们靠 #pragma once 才能共存。）
#
#   方案：给每个内联的第三方头生成一个唯一宏 guard，例如
#
#       #ifndef MWS_TP_UWS_APP_H
#       #define MWS_TP_UWS_APP_H
#       ... 内容 ...
#       #endif
#
#   这样**拼接顺序无关紧要** —— 头 A 引用头 B 时，
#   B 的类型在「B 的内容块」里，无论 B 在 A 前面还是后面，
#   C++ 的两阶段名字查找都能找到（模板里的非依赖名字在实例化时查找，
#   而类型别名 / 模板特化是延迟解析的）。
#
#   实际上 uWebSockets 的头之间是**互相引用模板**，
#   所以只要声明可见，顺序不重要 —— 这也是为什么原始的
#   「一堆 #pragma once 头文件」能在任意顺序下工作。
# ===========================================================================

# ---------------------------------------------------------------------------
# _mws_tp_guard(<out_var> <prefix> <name>)
#   生成一个唯一 guard 宏名
#   mws_tp_guard(g App.h) -> MWS_TP_UWS_APP_H
# ---------------------------------------------------------------------------
function(_mws_tp_guard out_var prefix name)
  string(TOUPPER "${prefix}_${name}" _g)
  # 非字母数字 -> 下划线
  string(REGEX REPLACE "[^A-Z0-9_]" "_" _g "${_g}")
  set(${out_var} "MWS_TP_${_g}" PARENT_SCOPE)
endfunction()

# ---------------------------------------------------------------------------
# _mws_tp_read(<out_var> <file>)
#   读第三方头文件，做最小化的清理
#
# 清理内容：
#   * UTF-8 BOM（合并后 BOM 出现在文件中间会报错）
#   * 自己的 #pragma once
#   * 指向其它第三方文件的 #include（内联后由脚本统一去掉）
#   * 指向系统头的 #include —— **保留**（<winsock2.h> <stddef.h> 等）
# ---------------------------------------------------------------------------
function(_mws_tp_read out_var file)
  file(READ "${file}" _content)

  # ---- 去掉 UTF-8 BOM ----
  #
  # CMake 的正则不支持 \x 转义，用 string(ASCII) 拼出 EF BB BF。
  string(ASCII 239 _b0)
  string(ASCII 187 _b1)
  string(ASCII 191 _b2)
  set(_bom "${_b0}${_b1}${_b2}")
  string(REGEX REPLACE "${_bom}" "" _content "${_content}")

  # 去掉 #pragma once
  string(REGEX REPLACE "[\r\n][ \t]*#pragma once[\r\n]+" "\n" _content "${_content}")

  # ---- 去掉指向**其它第三方文件**的 include ----
  #
  # 这些内容会被内联进来，所以原 include 必须去掉，
  # 否则用户的编译器会去找 uWebSockets/App.h —— 找不到就编译失败。
  #
  # 要去掉的：
  #   #include <uWebSockets/Xxx.h>   #include "uWebSockets/Xxx.h"
  #   #include <uSockets/libusockets.h>  #include "libusockets.h"
  #   #include <zlib.h>  #include "zconf.h"
  #   #include <brotli/xxx.h>
  #   #include <zstd.h>  #include <zstd_errors.h>
  #
  # 要**保留**的（系统头 / 标准库）：
  #   #include <winsock2.h> <stddef.h> <stdint.h> <limits.h> ...
  #
  # 做法：**按已知第三方文件名精确匹配**，不误伤标准库 / 系统头。
  # 前缀可有可无 —— uWS 的头之间是裸名字互引（#include "HttpCache.h"）。
  set(_q "\"")
  set(_tp_names
      App.h AsyncSocket.h AsyncSocketData.h BloomFilter.h ChunkedEncoding.h
      HttpContext.h HttpContextData.h HttpErrors.h HttpParser.h HttpResponse.h
      HttpResponseData.h HttpRouter.h HttpCache.h LocalCluster.h Loop.h
      LoopData.h MessageParser.h MoveOnlyFunction.h Multipart.h
      PerMessageDeflate.h ProxyParser.h QueryParser.h TopicTree.h Utilities.h
      WebSocket.h WebSocketContext.h WebSocketContextData.h WebSocketData.h
      WebSocketExtensions.h WebSocketHandshake.h WebSocketProtocol.h
      libusockets.h zlib.h zconf.h zlib_name_mangling.h encode.h decode.h
      port.h shared_dictionary.h types.h zstd.h zstd_errors.h)
  foreach(_n IN LISTS _tp_names)
    set(_re_n
        "[ \t]*#[ \t]*include[ \t]*[<${_q}]([A-Za-z0-9_]+/)?${_n}[>${_q}][^\r\n]*\n")
    string(REGEX REPLACE "${_re_n}" "\n" _content "${_content}")
  endforeach()

  set(${out_var} "${_content}" PARENT_SCOPE)
endfunction()

# ---------------------------------------------------------------------------
# _mws_tp_block(<out_var> <prefix> <file> <display_name>)
#   生成一个带唯一 guard 的第三方头内容块
# ---------------------------------------------------------------------------
function(_mws_tp_block out_var prefix file display)
  _mws_tp_read(_content "${file}")
  _mws_tp_guard(_guard "${prefix}" "${display}")

  set(${out_var}
"// ###########################################################################
// # ${display}
// ###########################################################################

#ifndef ${_guard}
#define ${_guard}

${_content}

#endif // ${_guard}

" PARENT_SCOPE)
endfunction()

# ---------------------------------------------------------------------------
# _mws_tp_inline_uws(<out_var> <uws_include_dir>)
#   内联 uWebSockets 的模板头
#
# 顺序**不重要** —— 每个头有自己的 guard，且它们之间是模板互引。
# 但为了可读性，还是按「依赖在前」的大致顺序排列。
#
# 排除：Http3*.h（需要 quic.h）、ClientApp.h（mws 不用）
# ---------------------------------------------------------------------------
function(_mws_tp_inline_uws out_var uws_dir)
  # ---- 顺序：被依赖者在前 ----
  #
  # 关键约束（踩过坑）：
  #
  #   HttpParser.h  定义了 HttpResponseData<false>::consumePostPadded
  #   HttpResponseData.h  include 了 HttpParser.h
  #
  #   所以 HttpParser.h **必须**排在 HttpResponseData.h 前面，
  #   否则编译报：
  #     'struct uWS::HttpResponseData<false>' has no member named 'consumePostPadded'
  #
  #   链条：
  #     HttpParser.h -> HttpResponseData.h -> HttpContext.h -> HttpResponse.h -> App.h
  #
  #   HttpCache.h <-> App.h 是**循环**（靠各自的 guard 解决，顺序无所谓）。
  set(_order
      MoveOnlyFunction.h
      HttpErrors.h
      BloomFilter.h
      ChunkedEncoding.h
      ProxyParser.h
      QueryParser.h
      MessageParser.h
      Multipart.h
      Utilities.h
      WebSocketExtensions.h
      WebSocketHandshake.h
      PerMessageDeflate.h
      AsyncSocketData.h
      TopicTree.h
      WebSocketProtocol.h
      WebSocketData.h
      WebSocketContextData.h
      LoopData.h
      AsyncSocket.h
      Loop.h
      WebSocket.h
      WebSocketContext.h
      HttpRouter.h
      HttpContextData.h
      HttpParser.h
      HttpResponseData.h
      HttpContext.h
      HttpResponse.h
      HttpCache.h
      App.h
  )

  set(_body "")
  foreach(_n IN LISTS _order)
    set(_f "${uws_dir}/${_n}")
    if(NOT EXISTS "${_f}")
      message(FATAL_ERROR "uWebSockets 头文件缺失：${_f}")
    endif()
    _mws_tp_block(_blk "UWS" "${_f}" "uWebSockets/${_n}")
    string(APPEND _body "${_blk}")
  endforeach()

  set(${out_var} "${_body}" PARENT_SCOPE)
endfunction()

# ---------------------------------------------------------------------------
# _mws_tp_inline_clibs(<out_var> <vendor_include_dir>)
#   内联 C 库的头文件：uSockets / zlib / brotli / zstd
#
# 这些库的**实现**在 libmws.a 里，头文件只提供类型 / 宏 / 声明。
# ---------------------------------------------------------------------------
function(_mws_tp_inline_clibs out_var vinc)
  set(_body "")

  # ---- uSockets ----
  _mws_tp_block(_blk "USOCKETS" "${vinc}/uSockets/libusockets.h"
                "uSockets/libusockets.h")
  string(APPEND _body "${_blk}")

  # ---- zlib 兼容层（只能选一个：zlib-ng 或原生 zlib）----
  #
  # 两套头都提供同名的 zlibVersion / deflateInit_ / inflate 声明；
  # 同时内联虽然通常能编过，但会让发布头声明与实际链接的库版本脱节。
  if(MWS_HAS_ZLIB_NG AND EXISTS "${vinc}/zlib-ng/zconf.h"
                     AND EXISTS "${vinc}/zlib-ng/zlib.h"
                     AND EXISTS "${vinc}/zlib-ng/zlib_name_mangling.h")
    _mws_tp_block(_blk "ZLIB" "${vinc}/zlib-ng/zconf.h" "zlib-ng/zconf.h")
    string(APPEND _body "${_blk}")

    _mws_tp_block(_blk "ZLIB" "${vinc}/zlib-ng/zlib_name_mangling.h" "zlib-ng/zlib_name_mangling.h")
    string(APPEND _body "${_blk}")

    _mws_tp_block(_blk "ZLIB" "${vinc}/zlib-ng/zlib.h" "zlib-ng/zlib.h")
    string(APPEND _body "${_blk}")
  else()
    _mws_tp_block(_blk "ZLIB" "${vinc}/zlib/zconf.h" "zlib/zconf.h")
    string(APPEND _body "${_blk}")

    _mws_tp_block(_blk "ZLIB" "${vinc}/zlib/zlib.h" "zlib/zlib.h")
    string(APPEND _body "${_blk}")
  endif()

  # ---- brotli ----
  foreach(_n port.h types.h shared_dictionary.h decode.h encode.h)
    _mws_tp_block(_blk "BROTLI" "${vinc}/brotli/${_n}" "brotli/${_n}")
    string(APPEND _body "${_blk}")
  endforeach()

  # ---- zstd ----
  _mws_tp_block(_blk "ZSTD" "${vinc}/zstd/zstd_errors.h" "zstd/zstd_errors.h")
  string(APPEND _body "${_blk}")

  _mws_tp_block(_blk "ZSTD" "${vinc}/zstd/zstd.h" "zstd/zstd.h")
  string(APPEND _body "${_blk}")

  set(${out_var} "${_body}" PARENT_SCOPE)
endfunction()
