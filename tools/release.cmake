# ===========================================================================
# tools/release.cmake —— 生成发布产物
#
#   单头文件（1 个）：
#     include/mws.hpp          服务端 + 客户端合并（core / 路由 / JSON /
#                              multipart / WS / SSE / 中间件 / 压缩 / 校验 /
#                              流式 / 信号 / 日志 / HTTP 客户端 / WS 客户端）
#
#   单静态库：
#     lib/libmws.a             含 uSockets + uWS(仅头) + zlib-ng/zlib + brotli + zstd + libcurl + toml++ + libuv
#
# 用法：
#   cmake --build build --target release
#
# 产物目录：build/release/
#   include/mws.hpp
#   include/uWebSockets/ uSockets/ brotli/ zlib.h zstd.h ...
#   lib/libmws.a
#   README.md          （发布说明）
#
# 生成后会自动跑一遍冒烟测试（tests/release/smoke_test.cpp）：
# 只用产物编译 + 链接 + 跑端到端请求，产物不可用则构建失败。
# ===========================================================================

include("${CMAKE_CURRENT_LIST_DIR}/amalgamate.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/thirdparty.cmake")

# ---------------------------------------------------------------------------
# 参数（由 CMakeLists.txt 的 add_custom_target 传入）
# ---------------------------------------------------------------------------
if(NOT DEFINED MWS_SRC_DIR)
  get_filename_component(MWS_SRC_DIR "${CMAKE_CURRENT_LIST_DIR}/../include/mws" ABSOLUTE)
endif()
if(NOT DEFINED MWS_VENDOR_INC)
  get_filename_component(MWS_VENDOR_INC "${CMAKE_CURRENT_LIST_DIR}/../vendor/include" ABSOLUTE)
endif()
if(NOT DEFINED MWS_VENDOR_LIB)
  get_filename_component(MWS_VENDOR_LIB "${CMAKE_CURRENT_LIST_DIR}/../vendor/lib" ABSOLUTE)
endif()
if(NOT DEFINED MWS_HAS_BROTLI)
  set(MWS_HAS_BROTLI 0)
endif()
if(NOT DEFINED MWS_HAS_ZSTD)
  set(MWS_HAS_ZSTD 0)
endif()
if(NOT DEFINED MWS_HAS_ZLIB_NG)
  set(MWS_HAS_ZLIB_NG 0)
endif()
if(NOT DEFINED MWS_HAS_FREFLECTION)
  set(MWS_HAS_FREFLECTION 0)
endif()
if(NOT DEFINED MWS_SKIP_TEST)
  set(MWS_SKIP_TEST 0)
endif()

get_filename_component(MWS_ROOT "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
set(MWS_OUT_DIR "${MWS_ROOT}/build/release")
set(MWS_REL_INC "${MWS_OUT_DIR}/include")
set(MWS_REL_LIB "${MWS_OUT_DIR}/lib")

file(MAKE_DIRECTORY "${MWS_REL_INC}")
file(MAKE_DIRECTORY "${MWS_REL_LIB}")

# ---------------------------------------------------------------------------
# 依赖顺序（拓扑序）—— 合并进去的顺序必须保证类型先声明后使用
#
#   str → url → http → json → router → multipart → (server core)
#   http → decompress                      ← 必须早于 compress
#   server core → compress / middleware / sse / signal / stream / validate / ws
#   middleware → logging（依赖 logger.hpp）
#   decompress → client → ws_client
#
# 注意 logger.hpp（第三方日志库）也一起合并 ——
# mws_logging.hpp 依赖它，而 mws_logging.hpp 依赖 mws_middleware.hpp。
#
# ---- decompress 放在 compress 前面 ----
#
# mws_compress.hpp 的解压实现**复用**了 mws_decompress.hpp 的
# detail::codec（避免两份实现走偏），所以 decompress 必须先合并。
#
# ---- 客户端放在最后 ----
#
# 客户端模块（client / ws_client）只依赖 str / url / http / json / decompress，
# 这些在上面的 core 里已经有了，所以追加在末尾即可，不需要重新排。
# ---------------------------------------------------------------------------
set(MWS_CORE_ORDER
  mws_static_bridge.hpp
  mws_str.hpp
  mws_tls.hpp
  mws_url.hpp
  mws_http.hpp
  mws_json.hpp
  mws_config.hpp
  mws_time.hpp
  mws_router.hpp
  mws_multipart.hpp
  mws_crypto.hpp
)

# ---- 统一响应格式（ApiError / Result<T>）----
#
# ⚠️ 必须排在 mws.hpp（服务端核心）**之前** ——
#    mws.hpp 里的 Res::fail() / Server::use() / handler 返回值探测
#    都直接依赖 ApiError 和 Result<T>。
#
#    顺序错了的话，单头文件会报：
#      'ApiError' does not name a type
#      'build_ok_envelope' is not a member of 'mws::detail'
set(MWS_RESULT_ORDER
  mws_result.hpp
)

# ---- 内容解码（客户端和服务端共用）----
# 必须排在 mws_compress.hpp 之前 —— compress 复用它的实现。
set(MWS_DECOMPRESS_ORDER
  mws_decompress.hpp
)

set(MWS_SERVER_EXT
  mws_compress.hpp
  mws_middleware.hpp
  mws_sse.hpp
  mws_signal.hpp
  mws_stream.hpp
  mws_validate.hpp
  mws_ws.hpp
)

# ---- 第三方日志库（随包发布，合并进单头文件）----
#
# logger.hpp 在 include/ 根目录（不在 include/mws/ 下），
# 它是 mws_logging.hpp 的依赖 —— 必须排在 mws_logging.hpp 前面。
set(MWS_LOGGER_SRC "${MWS_ROOT}/include/logger.hpp")

# ---- 客户端模块（追加在服务端之后）----
set(MWS_CLIENT_EXT
  mws_client.hpp
  mws_ws_client.hpp
)

# ---------------------------------------------------------------------------
# 通用：把一批文件按顺序合并成一个单头文件
#
# 每个模块都会包在自己的 include guard 里（#ifndef MWS_MOD_XXX / #endif）。
#
# 为什么需要 guard？
#   源码树的每个头文件都带**同样的**宏 guard（tools/add_guards.ps1 加的）。
#   合并时内层的 guard 被剥掉，只保留这里加的**外层**一份。
#
#   这样做的价值：用户即使同时 include
#     * 发布的 mws.hpp（合并版）
#     * 源码树的某个 mws_xxx.hpp（拆分版）
#   也不会重复定义 —— 因为两边用的是**同一个宏**。
#
#   跨文件的 #pragma once 不管用（它只看文件路径），所以只能用宏 guard。
# ---------------------------------------------------------------------------
function(_mws_build_header out_file banner_files banner_var)
  set(_body "")

  # ---- 第三方块（可选，ARGV3）----
  #
  # 插在**最前面** —— uWebSockets 的类型必须先于我们的模块声明。
  # 整体包一个 MWS_MOD_THIRDPARTY guard。
  if(ARGC GREATER 3)
    set(_tp "${ARGV3}")
    if(NOT _tp STREQUAL "")
      string(APPEND _body
"// ###########################################################################
// # 第三方内联块（uWebSockets / uSockets / zlib / brotli / zstd）
// ###########################################################################

#ifndef MWS_MOD_THIRDPARTY
#define MWS_MOD_THIRDPARTY

${_tp}

#endif // MWS_MOD_THIRDPARTY


")
    endif()
  endif()

  foreach(_f IN LISTS banner_files)
    get_filename_component(_name "${_f}" NAME)
    _mws_check_pragma_once("${_f}")
    _mws_read_header(_chunk "${_f}")

    # guard 名字：mws_str.hpp -> MWS_MOD_STR
    #                mws.hpp    -> MWS_MOD_MWS
    #                logger.hpp -> MWS_MOD_LOGGER
    #
    # 注意正则要同时覆盖「带下划线」和「不带下划线」两种文件名：
    #   ^mws_?(.*)\.hpp$
    #
    # 但 mws.hpp 会匹配成「空组」（mws_ 把整个名字吃掉了），
    # 所以要先特判：文件名正好是 mws.hpp 时直接给 MWS_MOD_MWS。
    if(_name STREQUAL "mws.hpp")
      set(_guard "MWS_MOD_MWS")
    elseif(_name STREQUAL "mws_client.hpp")
      set(_guard "MWS_MOD_CLIENT")
    elseif(_name STREQUAL "mws_crypto.hpp")
      set(_guard "MWS_MOD_CRYPTO")
    else()
      string(REGEX REPLACE "^mws_?(.*)\\.hpp$" "MWS_MOD_\\1" _guard "${_name}")
      if(_guard STREQUAL "${_name}")
        # 没匹配上 mws_* 规则（比如 logger.hpp）—— 用通用规则
        string(REGEX REPLACE "\\.hpp$" "" _guard "${_name}")
        set(_guard "MWS_MOD_${_guard}")
      endif()
    endif()
    string(TOUPPER "${_guard}" _guard)

    string(APPEND _body
"// ###########################################################################
// # ${_name}
// ###########################################################################

#ifndef ${_guard}
#define ${_guard}

")
    string(APPEND _body "${_chunk}")
    string(APPEND _body "\n\n#endif // ${_guard}\n\n")
  endforeach()
  # 收敛连续空行
  string(REGEX REPLACE "\n{4,}" "\n\n\n" _body "${_body}")
  file(WRITE "${out_file}" "${${banner_var}}${_body}")

  # ---- 自检 1：合并后不能还残留**真正的**本地 include ----
  # 残留 = 合并失败（用户拿去编译会找不到头文件）
  #
  # 注意：源码注释里常有「//   #include "mws_ws.hpp"」这种**示例**，
  #       它不是真的 include，不能算残留。
  #       所以只匹配「行首只有空白 + #include」的情况。
  file(READ "${out_file}" _check)
  set(_q "\"")
  if(_check MATCHES "[\r\n][ \t]*#[ \t]*include[ \t]*${_q}mws_[^${_q}]+\\.hpp${_q}")
    message(FATAL_ERROR
      "合并结果里还有没被内联的本地 include：${out_file}\n"
      "请检查 tools/amalgamate.cmake 的正则。")
  endif()
  if(_check MATCHES "[\r\n][ \t]*#[ \t]*include[ \t]*${_q}logger\\.hpp${_q}")
    message(FATAL_ERROR
      "合并结果里还有没被内联的 logger.hpp：${out_file}\n"
      "请检查 tools/amalgamate.cmake 的正则。")
  endif()

  # ---- 自检 2：每个 #ifndef 都要有配对的 #endif ----
  string(REGEX MATCHALL "#ifndef MWS_MOD_[A-Z_]+" _opens "${_check}")
  string(REGEX MATCHALL "#endif // MWS_MOD_[A-Z_]+" _closes "${_check}")
  list(LENGTH _opens _n_open)
  list(LENGTH _closes _n_close)
  if(NOT _n_open EQUAL _n_close)
    message(FATAL_ERROR
      "guard 不配对：${_n_open} 个 #ifndef vs ${_n_close} 个 #endif —— ${out_file}")
  endif()

  # ---- 自检 3：guard 名字不能是空的（MWS_MOD_ 后面没东西）----
  if(_check MATCHES "#ifndef MWS_MOD_[^A-Z_]")
    message(FATAL_ERROR
      "guard 名字非法（空名字）：${out_file}\n"
      "请检查 tools/release.cmake 里的 guard 命名规则。")
  endif()

  # ---- 自检 4：不能残留指向第三方的 include ----
  #
  # 残留 = 用户拿去编译会找不到头文件。
  # 第三方内容已经内联进来了，这里必须干净。
  #
  # 只匹配「行首只有空白 + #include」—— 注释里的示例不算。
  set(_tp_leftover "")
  foreach(_pat
      "uWebSockets/[A-Za-z_]+\\.h"
      "uSockets/[A-Za-z_]+\\.h"
      "brotli/[A-Za-z_]+\\.h"
      "<zlib\\.h>"
      "<zstd\\.h>"
      "<zstd_errors\\.h>"
      "<zconf\\.h>"
      "<libusockets\\.h>"
      "${_q}libusockets\\.h${_q}"
      "${_q}zconf\\.h${_q}")
    if(_check MATCHES "[\r\n][ \t]*#[ \t]*include[ \t]*[<${_q}][^\r\n>${_q}]*${_pat}")
      list(APPEND _tp_leftover "${_pat}")
    endif()
  endforeach()
  if(_tp_leftover)
    message(FATAL_ERROR
      "合并结果里还有指向第三方的 include：${_tp_leftover}\n"
      "文件：${out_file}\n"
      "请检查 tools/amalgamate.cmake 的第三方 include 剥离逻辑。")
  endif()
endfunction()

# ---------------------------------------------------------------------------
# 1. 单头文件（服务端 + 客户端合并成一个）
#
#    合并顺序（拓扑序）：
#      str → url → http → json → router → multipart → mws(服务端核心)
#      → decompress
#      → compress / middleware / sse / signal / stream / validate / ws
#      → logger → logging
#      → client → ws_client
#
#    客户端模块只依赖 str / url / http / json（在 core 里已经有了），
#    所以接在服务端模块后面就行。
# ---------------------------------------------------------------------------
set(_all_files "")

# ---- 公共基础模块 ----
foreach(_f IN LISTS MWS_CORE_ORDER)
  list(APPEND _all_files "${MWS_SRC_DIR}/${_f}")
endforeach()

# ---- 服务端核心 ----
#
# ⚠️ mws_result.hpp 必须排在 mws.hpp **之前** ——
#    mws.hpp 直接依赖 ApiError / Result<T>（Res::fail、Server::use、
#    handler 返回值探测）。
foreach(_f IN LISTS MWS_RESULT_ORDER)
  list(APPEND _all_files "${MWS_SRC_DIR}/${_f}")
endforeach()

list(APPEND _all_files "${MWS_SRC_DIR}/mws.hpp")

# ---- 内容解码 ----
#
# 必须排在服务端扩展之前 —— mws_compress.hpp 复用它的实现。
foreach(_f IN LISTS MWS_DECOMPRESS_ORDER)
  list(APPEND _all_files "${MWS_SRC_DIR}/${_f}")
endforeach()

# ---- 服务端扩展 ----
foreach(_f IN LISTS MWS_SERVER_EXT)
  list(APPEND _all_files "${MWS_SRC_DIR}/${_f}")
endforeach()

# ---- 第三方日志库 + 访问日志适配器 ----
#
# logger.hpp 是独立文件（include/logger.hpp），它的 guard 不能用
# 「mws_*.hpp -> MWS_MOD_*」那套规则（没有 mws_ 前缀），
# 所以单独给一个 guard 名字。
if(EXISTS "${MWS_LOGGER_SRC}")
  list(APPEND _all_files "${MWS_LOGGER_SRC}")
endif()
list(APPEND _all_files "${MWS_SRC_DIR}/mws_logging.hpp")

# ---- 客户端模块 ----
foreach(_f IN LISTS MWS_CLIENT_EXT)
  list(APPEND _all_files "${MWS_SRC_DIR}/${_f}")
endforeach()

_mws_banner(_banner "mws.hpp"
  "基于 uWebSockets 的易用 Web 框架 + HTTP / WebSocket 客户端（单头文件版）"
  "服务端：路由 / JSON / multipart / WebSocket / SSE / 中间件 / 压缩 / 校验 / 流式 / 信号 / 访问日志\n客户端：HTTP 请求 / 连接池 / 流式响应 / 重试 / 代理 / Cookie jar / WebSocket 客户端")

# ---------------------------------------------------------------------------
# 2.5 第三方内容内联
#
#     这一步是「发布包只有两个文件」的关键：
#
#     uWebSockets  —— 纯模板头，**实现**必须在用户的 TU 里实例化，
#                     所以内容必须内联（按拓扑序）。
#     uSockets    —— libusockets.h 自包含，直接内联；实现在 libmws.a。
#     zlib        —— zlib.h + zconf.h；实现在 libmws.a。
#     brotli      —— encode/decode + port/types/shared_dictionary；
#                     实现在 libmws.a。
#     zstd        —— zstd.h + zstd_errors.h；实现在 libmws.a。
#
#     内联之后，源码树里那些
#         #include <uWebSockets/App.h>
#         #include <zlib.h>
#         #include "libusockets.h"
#     全部由 amalgamate.cmake 剥掉 —— 用户不需要任何第三方头文件。
#
#     顺序很重要：
#       第三方块必须在**我们的模块之前**（uWS 的类型要先声明）。
#       zconf.h 必须在 zlib.h 之前。
#       zlib.h 必须在 uWebSockets 的 PerMessageDeflate.h 之前。
# ---------------------------------------------------------------------------
set(_tp_block "")

# ---- C 库头（uSockets / zlib / brotli / zstd）----
# 放在 uWebSockets 之前 —— PerMessageDeflate.h 要用 zlib 的类型。
_mws_tp_inline_clibs(_tp_clibs "${MWS_VENDOR_INC}")
string(APPEND _tp_block "${_tp_clibs}")

# ---- uWebSockets 模板头（拓扑序）----
_mws_tp_inline_uws(_tp_uws "${MWS_VENDOR_INC}/uWebSockets")
string(APPEND _tp_block "${_tp_uws}")

# 第三方块整体包一个 guard —— 万一用户同时 include 了两份也不会重复定义
set(_tp_guard "MWS_MOD_THIRDPARTY")
_mws_build_header("${MWS_REL_INC}/mws.hpp" "${_all_files}" _banner "${_tp_block}")

message(STATUS "release: 单头文件 -> ${MWS_REL_INC}")

# ---------------------------------------------------------------------------
# 3. 单静态库 libmws.a
#
#    uWebSockets 是纯头文件（模板在用户代码里实例化），不需要编译。
#    需要打包的只有 C 库：uSockets / libuv / zlib / brotli(可选) / zstd(可选)。
#
#    ---- 关键：必须「打平」，不能嵌套 ----
#
#    `ar rcs out.a a.a b.a` 只是把 a.a / b.a 当成**成员**塞进去，
#    得到的 out.a 里装的还是归档文件。GNU ld **不会**自动递归进去找符号，
#    链接时会报一堆 undefined reference（us_socket_ext / us_loop_ext ...）。
#
#    正确做法：把所有 .a 的成员**解出来**放到同一个目录，
#              再用 `ar rcs` 把这些 .o 重新打成一个归档。
#
#    成员文件名可能重名（比如两个库都有 utils.o），
#    所以解出来时要用「库名_成员名」的方式重命名，避免互相覆盖。
#
#    链接顺序（GNU ld 单遍扫描，左到右解析未定义符号）：
#       zstd → brotli → zlib → uSockets → libuv
#    uSockets 里的 libuv.c.obj 引用了 uv_* 符号，
#    所以 libuv 必须在它**后面**。
# ---------------------------------------------------------------------------
set(_bundle "")
set(_zlib_libs libzlibstatic.a)
if(MWS_HAS_ZLIB_NG AND EXISTS "${MWS_VENDOR_LIB}/libzlibng.a")
  set(_zlib_libs libzlibng.a)
endif()
foreach(_l libzstd.a libbrotlienc.a libbrotlidec.a libbrotlicommon.a
          libtomlplusplus.a libcurl.a libmws_bridge.a ${_zlib_libs}
          libuSockets.a libuv.a)
  if(EXISTS "${MWS_VENDOR_LIB}/${_l}")
    list(APPEND _bundle "${MWS_VENDOR_LIB}/${_l}")
  endif()
endforeach()

if(NOT _bundle)
  message(FATAL_ERROR "vendor/lib 里没有找到任何静态库，请先跑 tools/build_vendor.ps1")
endif()

find_program(MWS_AR ar)
if(NOT MWS_AR)
  message(FATAL_ERROR "找不到 ar（binutils），无法合并静态库")
endif()

# ---- 3.1 解出所有成员 ----
set(_stage "${MWS_OUT_DIR}/.objstage")
file(REMOVE_RECURSE "${_stage}")
file(MAKE_DIRECTORY "${_stage}")

set(_objs "")
foreach(_lib IN LISTS _bundle)
  get_filename_component(_libname "${_lib}" NAME_WE)
  set(_dir "${_stage}/${_libname}")
  file(MAKE_DIRECTORY "${_dir}")

  execute_process(
    COMMAND "${MWS_AR}" x "${_lib}"
    WORKING_DIRECTORY "${_dir}"
    RESULT_VARIABLE _rc
    OUTPUT_QUIET
    ERROR_VARIABLE _e
  )
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "解包失败 ${_lib}：\n${_e}")
  endif()

  # 重命名成员 -> 避免不同库的同名 .obj 互相覆盖
  file(GLOB _members "${_dir}/*")
  foreach(_m IN LISTS _members)
    get_filename_component(_mn "${_m}" NAME)
    set(_new "${_stage}/${_libname}__${_mn}")
    file(RENAME "${_m}" "${_new}")
    list(APPEND _objs "${_new}")
  endforeach()
endforeach()

# ---- 3.2 重新打成一个归档 ----
# GNU ar 的命令行参数数量有限；几百个 .o 必须走 response file。
set(_ar_response "${MWS_OUT_DIR}/.ar_response.txt")
file(WRITE "${_ar_response}" "")
foreach(_obj IN LISTS _objs)
  file(APPEND "${_ar_response}" "\"${_obj}\"\n")
endforeach()

file(REMOVE "${MWS_REL_LIB}/libmws.a")
execute_process(
  COMMAND "${MWS_AR}" rcs "${MWS_REL_LIB}/libmws.a" "@${_ar_response}"
  RESULT_VARIABLE _rc
  OUTPUT_VARIABLE _o
  ERROR_VARIABLE _e
)
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR "ar 合并失败：\n${_o}\n${_e}")
endif()

file(REMOVE_RECURSE "${_stage}")
file(REMOVE "${_ar_response}")

message(STATUS "release: 单静态库 -> ${MWS_REL_LIB}/libmws.a")

# ---------------------------------------------------------------------------
# 4. 发布说明
# ---------------------------------------------------------------------------
set(BROTLI_TEXT "")
if(MWS_HAS_BROTLI)
  set(BROTLI_TEXT " / brotli")
endif()
set(ZSTD_TEXT "")
if(MWS_HAS_ZSTD)
  set(ZSTD_TEXT " / zstd")
endif()

# 完整参考文档与发布包快速说明分别保留。
configure_file("${MWS_ROOT}/README.md" "${MWS_OUT_DIR}/README.md" COPYONLY)
configure_file(
  "${CMAKE_CURRENT_LIST_DIR}/release_README.md.in"
  "${MWS_OUT_DIR}/QUICKSTART.md"
  @ONLY
)
foreach(_license LICENSE THIRD_PARTY_LICENSES.md)
  configure_file("${MWS_ROOT}/${_license}" "${MWS_OUT_DIR}/${_license}" COPYONLY)
endforeach()

# 样例使用合并头；剥掉源码版的分模块 include，确保只依赖发布内容。
file(REMOVE_RECURSE "${MWS_OUT_DIR}/examples")
file(MAKE_DIRECTORY "${MWS_OUT_DIR}/examples")
foreach(_example demo.cpp main.cpp middleware_features.cpp bench_test.cpp)
  file(READ "${MWS_ROOT}/examples/${_example}" _example_text)
  string(REGEX REPLACE "#include \"mws_[^\"]+\\.hpp\"[^\n]*\n" "" _example_text "${_example_text}")
  file(WRITE "${MWS_OUT_DIR}/examples/${_example}" "${_example_text}")
endforeach()
configure_file("${MWS_ROOT}/examples/CMakeLists.txt"
               "${MWS_OUT_DIR}/examples/CMakeLists.txt" COPYONLY)

# ---------------------------------------------------------------------------
# 5. 清理旧的第三方头文件（如果之前生成过）
#
#    现在发布包**只有两个文件**：
#       include/mws.hpp
#       lib/libmws.a
#
#    第三方头文件的内容已经全部内联进 mws.hpp 了，
#    所以旧的副本必须删掉 —— 否则用户会误以为还需要它们。
#
#    （旧版本发布过这些目录，保留会导致「明明只要两个文件却拷了一堆」的困惑。）
# ---------------------------------------------------------------------------
foreach(_stale uWebSockets uSockets brotli)
  file(REMOVE_RECURSE "${MWS_REL_INC}/${_stale}")
endforeach()
foreach(_stale zlib.h zconf.h zstd.h zstd_errors.h libusockets.h
              crc32.h deflate.h gzguts.h inffast.h inffixed.h inflate.h
              inftrees.h trees.h zconf.h zutil.h)
  file(REMOVE "${MWS_REL_INC}/${_stale}")
endforeach()

# ---- 校验：include 目录里必须只剩下 mws.hpp ----
#
# 这是「发布包只有两个文件」的硬保证。
# 有任何残留都直接失败 —— 宁可构建失败，也不能产出一个
# 「看起来能用但实际缺文件」的包。
file(GLOB _inc_left "${MWS_REL_INC}/*")
set(_unexpected "")
foreach(_f IN LISTS _inc_left)
  get_filename_component(_fn "${_f}" NAME)
  if(NOT _fn STREQUAL "mws.hpp")
    list(APPEND _unexpected "${_fn}")
  endif()
endforeach()
if(_unexpected)
  message(FATAL_ERROR
    "include 目录里有非预期的文件：${_unexpected}\n"
    "发布包必须只有 mws.hpp（第三方内容已内联）。")
endif()

# ---------------------------------------------------------------------------
# 6. 冒烟测试 —— 验证产物真的能用
#
#    这一步很关键：光「生成出来」不代表「能编译能链接能跑」。
#    这里用产物本身（不是源码树）编译一个测试程序：
#      * 只 include build/release/include/ 里的单头文件
#      * 只链接 build/release/lib/libmws.a
#      * 跑一遍服务端 + 客户端端到端
#
#    任何一步失败都直接 FATAL_ERROR —— 发布产物不能用的话，
#    不该产出一个「看起来成功」的包。
# ---------------------------------------------------------------------------
if(MWS_SKIP_TEST)
  message(STATUS "release: 跳过冒烟测试（MWS_SKIP_TEST=1）")
  message(STATUS "release: 完成 -> ${MWS_OUT_DIR}")
  return()
endif()

find_program(MWS_CXX_COMPILER NAMES g++ clang++ c++)
if(NOT MWS_CXX_COMPILER)
  message(WARNING "release: 找不到 C++ 编译器，跳过冒烟测试")
  return()
endif()

set(_smoke_src "${MWS_ROOT}/tests/release/smoke_test.cpp")
if(NOT EXISTS "${_smoke_src}")
  message(WARNING "release: 找不到 ${_smoke_src}，跳过冒烟测试")
  return()
endif()

set(_smoke_exe "${MWS_OUT_DIR}/smoke_test")
if(WIN32)
  set(_smoke_exe "${_smoke_exe}.exe")
endif()

set(_smoke_defs "-DLIBUS_USE_LIBUV -DLIBUS_NO_SSL")
if(MWS_HAS_BROTLI)
  list(APPEND _smoke_defs "-DMWS_WITH_BROTLI=1")
endif()
if(MWS_HAS_ZSTD)
  list(APPEND _smoke_defs "-DMWS_WITH_ZSTD=1")
endif()
# GCC 16 的 C++26 反射需要 -freflection（不识别这个开关的编译器会报错，
# 所以只在确认支持时才加 —— 主构建里也是这么判断的）
if(MWS_HAS_FREFLECTION)
  list(APPEND _smoke_defs "-freflection")
endif()

set(_smoke_libs "")
if(WIN32)
  list(APPEND _smoke_libs
    -lws2_32 -liphlpapi -ladvapi32 -luserenv -lpsapi
    -ldbghelp -lshell32 -lole32 -luser32 -lcrypt32 -lbcrypt)
else()
  list(APPEND _smoke_libs -lpthread)
endif()

message(STATUS "release: 编译冒烟测试（隔离目录，只拷两个文件） ...")

# ---- 隔离目录：模拟「别人拿到库」的真实场景 ----
#
#   这里只拷贝**两个文件**：
#       include/mws.hpp
#       lib/libmws.a
#
#   然后在一个完全空的环境里编译冒烟测试。
#   如果产物还依赖任何第三方头文件，编译一定失败 ——
#   这才是「发布包只有两个文件」的**真实验证**。
#
#   （旧做法是直接 -I build/release/include，
#     但那个目录以前还躺着 uWebSockets/ zlib.h 等副本，
#     就算 include 没剥干净也会编译成功 —— 验证是假的。）
set(_iso "${MWS_OUT_DIR}/.isolated")
file(REMOVE_RECURSE "${_iso}")
file(MAKE_DIRECTORY "${_iso}/include")
file(MAKE_DIRECTORY "${_iso}/lib")

file(COPY "${MWS_REL_INC}/mws.hpp" DESTINATION "${_iso}/include")
file(COPY "${MWS_REL_LIB}/libmws.a" DESTINATION "${_iso}/lib")

# 自检：隔离目录里必须只有这两个文件
file(GLOB _iso_all "${_iso}/include/*" "${_iso}/lib/*")
list(LENGTH _iso_all _iso_n)
if(NOT _iso_n EQUAL 2)
  message(FATAL_ERROR
    "隔离目录里应该有且只有 2 个文件，实际 ${_iso_n} 个：${_iso_all}")
endif()

execute_process(
  COMMAND "${MWS_CXX_COMPILER}"
          -std=c++26 -O2
          ${_smoke_defs}
          -I "${_iso}/include"
          "${_smoke_src}"
          "${_iso}/lib/libmws.a"
          -o "${_smoke_exe}"
          ${_smoke_libs}
  RESULT_VARIABLE _rc
  OUTPUT_VARIABLE _o
  ERROR_VARIABLE _e
)
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR
    "冒烟测试**编译失败** —— 发布产物不可用：\n${_o}\n${_e}")
endif()

message(STATUS "release: 运行冒烟测试 ...")
execute_process(
  COMMAND "${_smoke_exe}"
  RESULT_VARIABLE _rc
  OUTPUT_VARIABLE _o
  ERROR_VARIABLE _e
)
message(STATUS "${_o}")
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR
    "冒烟测试**运行失败** —— 发布产物不可用：\n${_o}\n${_e}")
endif()

file(REMOVE "${_smoke_exe}")
file(REMOVE_RECURSE "${_iso}")

message(STATUS "release: 完成 -> ${MWS_OUT_DIR}")
message(STATUS "release: 产物 = mws.hpp + libmws.a（只需这两个文件）")
