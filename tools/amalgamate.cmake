# ===========================================================================
# tools/amalgamate.cmake —— 把 include/mws/*.hpp 合并成发布用的单头文件
#
# 由 tools/release.cmake 驱动（cmake --build build --target release）。
#
# 做法：
#   1. 按**依赖顺序**（拓扑序）读取源头文件
#   2. 去掉本地 #include "mws_*.hpp"（内容已经内联进来）
#   3. 保留外部 #include <...>（标准库 / uWebSockets / zlib ...）
#   4. 加上统一的 #pragma once + 文件头注释
#
# 关键约束：
#   * 所有被合并的头文件都必须用 #pragma once（不能用 #ifndef 头文件宏），
#     否则合并后会重复定义。这里会强制检查。
#   * 合并顺序必须是拓扑序，否则会用到还没声明的类型。
# ===========================================================================

# ---------------------------------------------------------------------------
# _mws_read_header(<out_var> <file>)
#   读一个头文件，去掉本地 include 和 #pragma once
# ---------------------------------------------------------------------------
function(_mws_read_header out_var file)
  file(READ "${file}" _content)

  # ---- 去掉 UTF-8 BOM ----
  #
  # 源文件都带 BOM（编辑器习惯），单独编译时 BOM 在文件开头是合法的。
  # 但合并之后 BOM 会出现在**文件中间**（每个源文件的起始处），
  # 那里 BOM 会被当成一个非法字符，导致：
  #     error: '\U0000feff' does not name a type
  # 所以合并时必须把所有 BOM 都清掉。
  #
  # 注意：CMake 的正则**不支持 \x 转义**，所以用 string(ASCII) 拼出
  # UTF-8 的三个字节（EF BB BF），再放进正则里。
  string(ASCII 239 _b0)
  string(ASCII 187 _b1)
  string(ASCII 191 _b2)
  set(_bom "${_b0}${_b1}${_b2}")
  string(REGEX REPLACE "${_bom}" "" _content "${_content}")

  # 去掉 #pragma once
  string(REGEX REPLACE "[\r\n][ \t]*#pragma once[\r\n]+" "\n" _content "${_content}")

  # ---- 去掉源码自带的 #ifndef MWS_MOD_XXX guard ----
  #
  # 源码树的每个头文件都带自己的宏 guard（tools/add_guards.ps1 加的），
  # 这样源码树和发布版可以同时 include。
  #
  # 合并时要把**内层** guard 去掉，只保留**外层**那一份 ——
  # 否则会出现两层嵌套的同名 guard（虽然能编过，但很难维护）。
  #
  # 去掉的是：
  #   #ifndef MWS_MOD_XXX
  #   #define MWS_MOD_XXX
  #   ...
  #   #endif // MWS_MOD_XXX
  string(REGEX REPLACE
    "[ \t]*#ifndef MWS_MOD_[A-Z_]+\r?\n[ \t]*#define MWS_MOD_[A-Z_]+\r?\n"
    "\n" _content "${_content}")
  string(REGEX REPLACE
    "\r?\n[ \t]*#endif[ \t]*//[ \t]*MWS_MOD_[A-Z_]+[ \t]*\r?\n"
    "\n" _content "${_content}")

  # 去掉本地 include（#include "mws_xxx.hpp"）—— 内容已经内联进来
  #
  # 注意 1：include 后面可能跟行尾注释（例如
  #   #include "mws_json.hpp"   // detail::json_escape（openapi_json 用）
  #），所以正则要允许「引号后面还有别的东西」，并且吃掉**整行**。
  #
  # 注意 2：CMake 的正则里 **不能直接写 \"** —— 在方括号引用参数中
  #   反斜杠不是转义符，会导致 [^"] 里的引号提前结束参数。
  #   所以引号要通过变量拼进去。
  set(_q "\"")
  set(_re_local "[ \t]*#[ \t]*include[ \t]*${_q}mws_[^${_q}]+\.hpp${_q}[^\r\n]*\n")
  string(REGEX REPLACE "${_re_local}" "\n" _content "${_content}")

  # logger.hpp 也是被合并进来的（mws_logging.hpp 依赖它），
  # 所以它的 include 同样要去掉。
  set(_re_logger "[ \t]*#[ \t]*include[ \t]*${_q}logger\.hpp${_q}[^\r\n]*\n")
  string(REGEX REPLACE "${_re_logger}" "\n" _content "${_content}")

  # ---- 去掉指向**第三方**的 include ----
  #
  # 第三方头文件（uWebSockets / uSockets / zlib / brotli / zstd）的
  # 内容已经被内联进发布版单头文件了，所以这些 include 必须去掉 ——
  # 否则用户的编译器会去找 uWebSockets/App.h，而发布包里**没有**这个文件。
  #
  # 这里是「按已知第三方文件名精确匹配」，不误伤标准库 / 系统头
  # （<winsock2.h> <stddef.h> <limits.h> ... 都要保留）。
  set(_tp_names
      App.h AsyncSocket.h AsyncSocketData.h BloomFilter.h ChunkedEncoding.h
      HttpContext.h HttpContextData.h HttpErrors.h HttpParser.h HttpResponse.h
      HttpResponseData.h HttpRouter.h HttpCache.h LocalCluster.h Loop.h
      LoopData.h MessageParser.h MoveOnlyFunction.h Multipart.h
      PerMessageDeflate.h ProxyParser.h QueryParser.h TopicTree.h Utilities.h
      WebSocket.h WebSocketContext.h WebSocketContextData.h WebSocketData.h
      WebSocketExtensions.h WebSocketHandshake.h WebSocketProtocol.h
      libusockets.h zlib.h zconf.h encode.h decode.h port.h shared_dictionary.h
      types.h zstd.h zstd_errors.h)
  foreach(_n IN LISTS _tp_names)
    # 前缀可有可无 —— uWS 的头之间是裸名字互引（#include "HttpCache.h"），
    # 而外部引用带目录前缀（#include <uWebSockets/App.h>）。
    set(_re_n
        "[ \t]*#[ \t]*include[ \t]*[<${_q}]([A-Za-z0-9_]+/)?${_n}[>${_q}][^\r\n]*\n")
    string(REGEX REPLACE "${_re_n}" "\n" _content "${_content}")
  endforeach()

  set(${out_var} "${_content}" PARENT_SCOPE)
endfunction()

# ---------------------------------------------------------------------------
# _mws_guard_open(<guard_macro>)
#   生成一个模块级 include guard 的开头
#
#   为什么需要它？
#     每个模块的代码都要包在自己的 guard 里。
#     虽然现在只发布**一个**头文件，但保留 guard 仍然有价值：
#       * 以后拆分成多个发布头文件时不用改源码
#       * 用户可能同时 include 源码树里的 mws_client.hpp 和发布的 mws.hpp
#         （两边共享 str / url / http / json 四个模块）——
#         没有 guard 就会 "redefinition of ..."。
#
#     所以用宏而不是 #pragma once（因为跨文件 #pragma once 不管用）。
# ---------------------------------------------------------------------------
function(_mws_guard_open guard_macro)
  set(${guard_macro} "#ifndef ${ARGN}\n#define ${ARGN}\n" PARENT_SCOPE)
endfunction()

# ---------------------------------------------------------------------------
# _mws_check_pragma_once(<file>)
#   确认头文件用了 #pragma once（合并的前提）
# ---------------------------------------------------------------------------
function(_mws_check_pragma_once file)
  file(READ "${file}" _c)
  if(NOT _c MATCHES "#pragma once")
    message(FATAL_ERROR "头文件没有 #pragma once，无法安全合并：${file}")
  endif()
endfunction()

# ---------------------------------------------------------------------------
# _mws_check_pragma_once(<file>)
#   确认头文件用了 #pragma once（合并的前提）
# ---------------------------------------------------------------------------
function(_mws_check_pragma_once file)
  file(READ "${file}" _c)
  if(NOT _c MATCHES "#pragma once")
    message(FATAL_ERROR "头文件没有 #pragma once，无法安全合并：${file}")
  endif()
endfunction()

# ---------------------------------------------------------------------------
# 公共前缀：发布头文件的 banner
#
# 注意：desc / extra 可能是**多行**文本 —— 每一行都要加 "// " 前缀，
# 否则第二行会被当成 C++ 代码（报 "does not name a type"）。
# ---------------------------------------------------------------------------
function(_mws_banner out_var product desc extra)
  # 给多行文本的每一行加上 "// " 前缀
  string(REPLACE "\n" "\n// " _desc "${desc}")
  string(REPLACE "\n" "\n// " _extra "${extra}")

  set(${out_var}
"// ===========================================================================
// ${product} —— ${_desc}
//
// ${_extra}
//
// ---------------------------------------------------------------------------
// 这是**自动生成的单头文件**（amalgamation），请勿手工修改。
//
//   重新生成： cmake --build build --target release
//   源文件：   include/mws/*.hpp
//
// ---------------------------------------------------------------------------
// **你只需要两个文件**：
//
//     mws.hpp        本文件
//     libmws.a       静态库
//
// 第三方（uWebSockets / uSockets / zlib-ng / brotli / zstd）的**头文件内容
// 已经全部内联进本文件**，它们的**实现**全部在 libmws.a 里。
// 所以不需要任何额外的头文件目录，不需要 include 路径配置。
//
// 用法：
//
//     #include <mws.hpp>
//
//     g++ -std=c++26 main.cpp libmws.a -o app
//         -lws2_32 -liphlpapi -ladvapi32 -luserenv -lpsapi
//         -ldbghelp -lshell32 -lole32 -luser32
//
// 服务端 + 客户端都在这一个文件里。
//   * 服务端：mws::Server
//   * 客户端：mws::Client
//   * 纯客户端场景（爬虫 / CI 脚本）如果不想拖进 uWebSockets，
//     源码树里的 include/mws/mws_client.hpp 仍然可以单独用。
// ===========================================================================
#pragma once

")
  set(${out_var} "${${out_var}}" PARENT_SCOPE)
endfunction()
