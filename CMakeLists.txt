cmake_minimum_required(VERSION 3.20)
project(cpp_web_demo LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

# ---------------------------------------------------------------------------
# C++26 静态反射需要 GCC 16 的 -freflection 开关
#   注意：只对 C++ 生效（C 编译器会警告该选项无效）
# ---------------------------------------------------------------------------
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  include(CheckCXXCompilerFlag)
  check_cxx_compiler_flag("-freflection" MWS_HAS_FREFLECTION)
  if(MWS_HAS_FREFLECTION)
    add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-freflection>)
    message(STATUS "C++26 reflection: ENABLED (-freflection)")
  else()
    message(STATUS "C++26 reflection: NOT available, falling back to ADL")
  endif()
endif()

# ===========================================================================
# 依赖：全部本地化（vendor/），**完全离线**
#
#   vendor/include/   头文件
#   vendor/lib/       预编译静态库（.a）
#
# 需要的依赖：
#   zlib        gzip / deflate
#   uSockets    C 事件循环库
#   uWebSockets C++ HTTP / WebSocket（header-only）
#   libuv       Windows 上 uSockets 的 poll 后端
#   brotli      可选，Content-Encoding: br
#   zstd        可选，Content-Encoding: zstd
#
# 这些是用同一套工具链（MinGW GCC 16 / Release）预编译好的静态库。
# 换编译器或换 ABI 的话需要重新编译 —— 见 tools/build_vendor.ps1。
#
# 想联网拉源码构建的话，把下面这行改成 OFF：
# ===========================================================================
option(MWS_VENDORED_DEPS "使用 vendor/ 里的本地依赖（离线构建）" ON)

set(VENDOR_DIR "${CMAKE_CURRENT_SOURCE_DIR}/vendor")
set(VENDOR_INC "${VENDOR_DIR}/include")
set(VENDOR_LIB "${VENDOR_DIR}/lib")

if(MWS_VENDORED_DEPS)
  # ---- 校验 vendor/ 完整性 ----
  #
  # 注意路径是相对 vendor/include/ 的：
  #   uWebSockets/App.h   <- uWebSockets 的头
  #   uSockets/libusockets.h
  #   zlib/zlib.h
  #   libuv/uv.h
  #   zstd/zstd.h
  #   brotli/decode.h
  set(_missing "")
  foreach(_f uSockets/libusockets.h uWebSockets/App.h zlib/zlib.h
              libuv/uv.h zstd/zstd.h brotli/decode.h)
    if(NOT EXISTS "${VENDOR_INC}/${_f}")
      list(APPEND _missing "include/${_f}")
    endif()
  endforeach()
  foreach(_l libuSockets.a libuv.a libzlibstatic.a)
    if(NOT EXISTS "${VENDOR_LIB}/${_l}")
      list(APPEND _missing "lib/${_l}")
    endif()
  endforeach()
  if(_missing)
    message(FATAL_ERROR
      "vendor/ 不完整，缺少：\n  ${_missing}\n"
      "请运行 tools/build_vendor.ps1 重新生成 vendor/。")
  endif()
  message(STATUS "依赖 -> vendor/（离线）")
else()
  include(FetchContent)
  # -------------------------------------------------------------------------
  # 联网构建路径（备用）。用 FetchContent 拉源码自己编。
  # -------------------------------------------------------------------------
  set(FETCHCONTENT_SOURCE_DIR_USOCKETS    "${CMAKE_BINARY_DIR}/_deps/usockets-src")
  set(FETCHCONTENT_SOURCE_DIR_UWEBSOCKETS "${CMAKE_BINARY_DIR}/_deps/uwebsockets-src")
  set(FETCHCONTENT_SOURCE_DIR_ZLIB        "${CMAKE_BINARY_DIR}/_deps/zlib-src")

  FetchContent_Declare(zlib    GIT_REPOSITORY https://github.com/madler/zlib.git      GIT_TAG v1.3.1  GIT_SHALLOW TRUE)
  FetchContent_Declare(brotli  GIT_REPOSITORY https://github.com/google/brotli.git   GIT_TAG v1.1.0  GIT_SHALLOW TRUE)
  FetchContent_Declare(zstd    GIT_REPOSITORY https://github.com/facebook/zstd.git   GIT_TAG v1.5.7  GIT_SHALLOW TRUE)
  FetchContent_Declare(libuv   GIT_REPOSITORY https://github.com/libuv/libuv.git     GIT_TAG v1.51.0 GIT_SHALLOW TRUE)
  FetchContent_Declare(uSockets    GIT_REPOSITORY https://github.com/uNetworking/uSockets.git    GIT_TAG v0.8.8    GIT_SHALLOW TRUE GIT_SUBMODULES "")
  FetchContent_Declare(uWebSockets GIT_REPOSITORY https://github.com/uNetworking/uWebSockets.git GIT_TAG v20.81.0 GIT_SHALLOW TRUE GIT_SUBMODULES "")

  FetchContent_MakeAvailable(zlib libuv)

  set(BROTLI_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
  set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(brotli)

  set(ZSTD_BUILD_SHARED OFF CACHE BOOL "" FORCE)
  set(ZSTD_BUILD_STATIC ON CACHE BOOL "" FORCE)
  set(ZSTD_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
  set(ZSTD_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(ZSTD_BUILD_CONTRIB OFF CACHE BOOL "" FORCE)
  FetchContent_GetProperties(zstd)
  if(NOT zstd_POPULATED)
    FetchContent_Populate(zstd)
  endif()
  if(EXISTS "${zstd_SOURCE_DIR}/build/cmake/CMakeLists.txt")
    add_subdirectory("${zstd_SOURCE_DIR}/build/cmake"
                     "${CMAKE_BINARY_DIR}/_deps/zstd-build" EXCLUDE_FROM_ALL)
  endif()
endif()

# ===========================================================================
# uSockets 静态库
#
# 两种来源：
#   vendor/  -> 直接用预编译的 libuSockets.a
#   FetchContent -> 从源码编（见上面的备用分支）
# ===========================================================================
if(MWS_VENDORED_DEPS)
  add_library(uSockets STATIC IMPORTED GLOBAL)
  set_target_properties(uSockets PROPERTIES
    IMPORTED_LOCATION "${VENDOR_LIB}/libuSockets.a"
    INTERFACE_INCLUDE_DIRECTORIES "${VENDOR_INC}/uSockets")

  # libuv（Windows 上 uSockets 的 poll 后端）
  #
  # 顺序很关键：libuSockets.a 里用了 uv_* 符号，
  # 所以 libuv.a 必须在**它后面**才链接得上
  # （GNU ld 是单遍扫描，左到右解析未定义符号）。
  #
  # 注意：**不要**把 libuv 的头文件路径传播给使用者。
  #
  #   libuv.h 里有 `#define EAFNOSUPPORT ...` 这种宏，
  #   和 <cerrno> 里的枚举同名 —— 一起 include 就冲突：
  #     error: 'EAFNOSUPPORT' was not declared in this scope;
  #             did you mean 'WSAEAFNOSUPPORT'?
  #
  # 我们用的是**预编译**的 libuSockets.a，编译期根本不需要 libuv 的头，
  # 所以这个路径只用来链接，不对外暴露。
  add_library(uv_a STATIC IMPORTED GLOBAL)
  set_target_properties(uv_a PROPERTIES
    IMPORTED_LOCATION "${VENDOR_LIB}/libuv.a"
    INTERFACE_INCLUDE_DIRECTORIES "")

  target_compile_definitions(uSockets INTERFACE LIBUS_USE_LIBUV LIBUS_NO_SSL)
  target_link_libraries(uSockets INTERFACE uv_a)
  if(WIN32)
    # Windows 系统库
    #
    # 这份列表和原来「从源码构建 libuv」时 CMake 自动带出来的完全一致
    # （可以对比 build.ninja 里的 LINK_LIBRARIES）：
    #
    #   ws2_32 / iphlpapi —— socket
    #   advapi32         —— 注册表 / 进程信息
    #   userenv          —— 用户环境变量
    #   psapi            —— 进程枚举
    #   dbghelp          —— MiniDumpWriteDump / SymGetOptions（libuv 的 dump 功能）
    #   shell32 / ole32  —— 路径 / COM
    #   user32           —— libuv 的一些辅助调用
    target_link_libraries(uSockets INTERFACE
      ws2_32 iphlpapi advapi32 userenv psapi dbghelp shell32 ole32 user32)
  else()
    target_link_libraries(uSockets INTERFACE pthread)
  endif()

  # zlib
  add_library(zlibstatic STATIC IMPORTED GLOBAL)
  set_target_properties(zlibstatic PROPERTIES
    IMPORTED_LOCATION "${VENDOR_LIB}/libzlibstatic.a"
    INTERFACE_INCLUDE_DIRECTORIES "${VENDOR_INC}/zlib")

  # uWebSockets（纯头文件）
  add_library(uWebSockets INTERFACE)
  target_include_directories(uWebSockets INTERFACE "${VENDOR_INC}")

  # ---- brotli / zstd（可选压缩）----
  if(EXISTS "${VENDOR_LIB}/libbrotlienc.a")
    foreach(_b brotlienc brotlidec brotlicommon)
      add_library(${_b} STATIC IMPORTED GLOBAL)
      set_target_properties(${_b} PROPERTIES
        IMPORTED_LOCATION "${VENDOR_LIB}/lib${_b}.a"
        INTERFACE_INCLUDE_DIRECTORIES "${VENDOR_INC}/brotli")
    endforeach()
    set(MWS_HAS_BROTLI 1)
    message(STATUS "Brotli -> ENABLED (vendor)")
  else()
    set(MWS_HAS_BROTLI 0)
    message(STATUS "Brotli -> NOT available")
  endif()

  if(EXISTS "${VENDOR_LIB}/libzstd.a")
    add_library(libzstd_static STATIC IMPORTED GLOBAL)
    set_target_properties(libzstd_static PROPERTIES
      IMPORTED_LOCATION "${VENDOR_LIB}/libzstd.a"
      INTERFACE_INCLUDE_DIRECTORIES "${VENDOR_INC}/zstd")
    set(MWS_HAS_ZSTD 1)
    message(STATUS "Zstd -> ENABLED (vendor)")
  else()
    set(MWS_HAS_ZSTD 0)
    message(STATUS "Zstd -> NOT available")
  endif()
else()
  # ---- FetchContent 分支：自己编 uSockets ----
  set(UWSOCKETS_SRC_DIR "${FETCHCONTENT_SOURCE_DIR_USOCKETS}")
  set(UWEBSOCKETS_SRC_DIR "${FETCHCONTENT_SOURCE_DIR_UWEBSOCKETS}")

  if(NOT EXISTS "${UWSOCKETS_SRC_DIR}/src/libusockets.h")
    message(FATAL_ERROR "uSockets 源码未就位: '${UWSOCKETS_SRC_DIR}'")
  endif()
  if(NOT EXISTS "${UWEBSOCKETS_SRC_DIR}/src/App.h")
    message(FATAL_ERROR "uWebSockets 源码未就位: '${UWEBSOCKETS_SRC_DIR}'")
  endif()

  message(STATUS "uSockets    -> ${UWSOCKETS_SRC_DIR}")
  message(STATUS "uWebSockets -> ${UWEBSOCKETS_SRC_DIR}")

  file(GLOB USOCKETS_SRC
    "${UWSOCKETS_SRC_DIR}/src/*.c"
    "${UWSOCKETS_SRC_DIR}/src/eventing/*.c"
    "${UWSOCKETS_SRC_DIR}/src/crypto/*.c"
  )
  if(NOT WIN32)
    file(GLOB USOCKETS_IOURING_SRC "${UWSOCKETS_SRC_DIR}/src/io_uring/*.c")
    list(APPEND USOCKETS_SRC ${USOCKETS_IOURING_SRC})
  endif()

  add_library(uSockets STATIC ${USOCKETS_SRC})
  target_include_directories(uSockets PUBLIC "${UWSOCKETS_SRC_DIR}/src")
  set_target_properties(uSockets PROPERTIES C_STANDARD 11 POSITION_INDEPENDENT_CODE ON)

  if(WIN32)
    target_compile_definitions(uSockets PUBLIC LIBUS_USE_LIBUV)
    target_link_libraries(uSockets PUBLIC uv_a)
  elseif(APPLE)
    target_compile_definitions(uSockets PUBLIC LIBUS_USE_KQUEUE)
  else()
    target_compile_definitions(uSockets PUBLIC LIBUS_USE_EPOLL)
  endif()
  target_compile_definitions(uSockets PUBLIC LIBUS_NO_SSL)

  if(WIN32)
    target_link_libraries(uSockets PUBLIC ws2_32 iphlpapi)
  else()
    target_link_libraries(uSockets PUBLIC pthread)
  endif()

  add_library(uWebSockets INTERFACE)
  set(UWS_ALIAS_DIR "${CMAKE_BINARY_DIR}/uws_include")
  file(MAKE_DIRECTORY "${UWS_ALIAS_DIR}")
  if(NOT EXISTS "${UWS_ALIAS_DIR}/uWebSockets")
    file(CREATE_LINK "${UWEBSOCKETS_SRC_DIR}/src" "${UWS_ALIAS_DIR}/uWebSockets" SYMBOLIC)
  endif()
  target_include_directories(uWebSockets INTERFACE "${UWS_ALIAS_DIR}")

  if(TARGET brotlienc AND TARGET brotlidec)
    set(MWS_HAS_BROTLI 1)
    message(STATUS "Brotli -> ENABLED")
  else()
    set(MWS_HAS_BROTLI 0)
  endif()
  if(TARGET libzstd_static)
    set(MWS_HAS_ZSTD 1)
    message(STATUS "Zstd -> ENABLED")
  else()
    set(MWS_HAS_ZSTD 0)
  endif()
endif()

# ---------------------------------------------------------------------------
# mws —— 我们的封装层（header-only，INTERFACE 库）
#
# 公开头文件在 include/mws/ 下：
#   #include "mws.hpp"          服务端
#   #include "mws_client.hpp"   客户端（不依赖 uWS）
#
# include/ 也加进 include 路径 —— 这样 #include "logger.hpp" 能用。
# ---------------------------------------------------------------------------
add_library(mws INTERFACE)
target_include_directories(mws INTERFACE
  ${CMAKE_CURRENT_SOURCE_DIR}/include/mws
  ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(mws INTERFACE uSockets uWebSockets zlibstatic)
target_compile_features(mws INTERFACE cxx_std_26)

# 压缩库（可选）：brotli / zstd
if(MWS_HAS_BROTLI)
  target_link_libraries(mws INTERFACE brotlienc brotlidec brotlicommon)
  target_compile_definitions(mws INTERFACE MWS_WITH_BROTLI=1)
endif()
if(MWS_HAS_ZSTD)
  target_link_libraries(mws INTERFACE libzstd_static)
  target_compile_definitions(mws INTERFACE MWS_WITH_ZSTD=1)
endif()
# ---------------------------------------------------------------------------
# 可执行程序
#
# 用一个辅助函数代替 24 段一模一样的 add_executable + target_link_libraries：
#   mws_add_exe(<名字> <源文件> [说明])
# ---------------------------------------------------------------------------
function(mws_add_exe name source)
  add_executable(${name} ${source})
  target_link_libraries(${name} PRIVATE mws)
endfunction()

# ---- 演示程序（examples/）----
# 全功能演示（服务端 + 客户端 + WS + SSE + 校验 + 路由约束 + AOP）
mws_add_exe(mws_demo examples/demo.cpp)
# 功能总览演示（15 个场景逐个演示）
mws_add_exe(demo examples/main.cpp)
# 基准测试专用：最小化 server，测 uWS 裸性能
mws_add_exe(bench_test examples/bench_test.cpp)

# ---- 测试程序（tests/）----
# 全面自检
mws_add_exe(audit_test tests/audit_test.cpp)
# 新增功能测试
mws_add_exe(feature_test tests/feature_test.cpp)
# 服务器端增强功能测试（拦截器 / 自定义方法 / Expect / 线程池 / 多绑定）
mws_add_exe(feature2_test tests/feature2_test.cpp)
# M5 功能测试
mws_add_exe(m5_test tests/m5_test.cpp)
# 优雅退出测试
mws_add_exe(shutdown_test tests/shutdown_test.cpp)
# 限流专项测试
mws_add_exe(ratelimit_test tests/ratelimit_test.cpp)
# 访问日志接入 logger.hpp 的验证（mws_logging.hpp 可选胶水）
mws_add_exe(logging_test tests/logging_test.cpp)
# HTTP 客户端测试
mws_add_exe(client_test tests/client_test.cpp)
# 客户端增强测试（重试 / Retry-After / Cookie jar）
mws_add_exe(client_enhanced_test tests/client_enhanced_test.cpp)
# 客户端流式响应测试（chunked / Content-Length / SSE / 中止）
mws_add_exe(stream_client_test tests/stream_client_test.cpp)
# 流式响应测试（SSE / Content Provider / Range / 目录列表）
mws_add_exe(stream_test tests/stream_test.cpp)
# WebSocket 测试
mws_add_exe(ws_test tests/ws_test.cpp)
# WebSocket 客户端测试
mws_add_exe(ws_client_test tests/ws_client_test.cpp)
# WS 子协议协商 + permessage-deflate 测试
mws_add_exe(ws_proto_test tests/ws_proto_test.cpp)
# SSE Hub 测试（多订阅者广播 / Last-Event-ID 断线重连）
mws_add_exe(sse_hub_test tests/sse_hub_test.cpp)
# SSE 生命周期回归测试（write_mtx_ 悬垂 / socket 指针悬垂 / 断开回调泄漏）
mws_add_exe(sse_lifecycle_test tests/sse_lifecycle_test.cpp)
# Res 断开回调回归测试（onAborted 单槽覆盖导致 on_abort 永不触发）
mws_add_exe(res_abort_test tests/res_abort_test.cpp)
# 压缩测试（gzip / deflate / br / zstd）
mws_add_exe(compress_test tests/compress_test.cpp)
# 请求元数据快照回归测试（POST/PUT 的 method/path 曾经是空的）
mws_add_exe(snapshot_test tests/snapshot_test.cpp)
# 连接池 / Keep-Alive 复用测试
mws_add_exe(pool_test tests/pool_test.cpp)
# 代理测试（HTTP CONNECT 隧道）
mws_add_exe(proxy_test tests/proxy_test.cpp)
# 请求校验 DSL 测试
mws_add_exe(validate_test tests/validate_test.cpp)
# 服务端 multipart 解析 + 流式请求体测试
mws_add_exe(multipart_test tests/multipart_test.cpp)
# multipart 解析器单元测试（畸形边界死循环 / LF-only 分隔符回归）
mws_add_exe(multipart_parser_test tests/multipart_parser_test.cpp)
# 退出信号测试（shutdown 回调只跑一次 / 不并发执行）
mws_add_exe(signal_test tests/signal_test.cpp)
# 后置切面（After）+ Res 链式/快捷方式测试
mws_add_exe(aspect_test tests/aspect_test.cpp)
# 路由约束 + 路由元数据测试
mws_add_exe(router_test tests/router_test.cpp)
# 中间件链回归测试（全局中间件在慢路径下不能被跳过 + 执行顺序）
mws_add_exe(middleware_chain_test tests/middleware_chain_test.cpp)
# Next 的构造 / 拷贝 / 移动路径回归测试（ctx_ 悬垂 + 空指针解引用）
mws_add_exe(next_test tests/next_test.cpp)
# 延迟响应模式回归测试（Around 切面在 next() 之后改 header 必须生效）
mws_add_exe(deferred_test tests/deferred_test.cpp)
# 静态文件挂载优先级回归测试（通配路由不能顶掉兜底路由）
mws_add_exe(static_files_test tests/static_files_test.cpp)
# HTTP 协议工具测试（Content-Type / Range / ETag / 数值解析）
mws_add_exe(http_test tests/http_test.cpp)
# 带类型取值测试（query_int / header_int / param_int ...）
mws_add_exe(typed_test tests/typed_test.cpp)
# 统一响应格式 + Result<T> 测试（envelope / Result / 校验 details）
mws_add_exe(result_test tests/result_test.cpp)
# CORS 中间件测试
mws_add_exe(cors_test tests/cors_test.cpp)
# 限流器 GC 测试（内存泄漏防护）
mws_add_exe(ratelimit_gc_test tests/ratelimit_gc_test.cpp)
# 按 IP 限流中间件回归测试（429 是否真的生效）
mws_add_exe(ratelimit_ip_test tests/ratelimit_ip_test.cpp)
# 客户端重定向 URL 解析测试
mws_add_exe(redirect_test tests/redirect_test.cpp)
# HTTP 协议辅助函数测试（cookie 匹配 / URL 解析 / Range / Content-Type）
mws_add_exe(http_proto_test tests/http_proto_test.cpp)
# WS 客户端协议健壮性测试
mws_add_exe(ws_robust_test tests/ws_robust_test.cpp)
# 内容解码（Content-Encoding）测试
mws_add_exe(decompress_test tests/decompress_test.cpp)
# JSON 解析健壮性测试（深度保护 / 畸形输入 / 往返）
mws_add_exe(json_robust_test tests/json_robust_test.cpp)
# JSON DOM 写侧测试（operator[] / set / push_back / dump / value）
mws_add_exe(json_dom_test tests/json_dom_test.cpp)
# JSON nlohmann 兼容性测试（迁移现有项目时用得上哪些 API）
mws_add_exe(json_compat_test tests/json_compat_test.cpp)
# C++26 原生反射序列化测试（反射不可用时自动跳过）
mws_add_exe(json_reflect_test tests/json_reflect_test.cpp)
# 优化回归测试：解压炸弹 / JSON 数值溢出 / 类型切换 / Accept-Encoding / 压缩上下文复用
mws_add_exe(optimization_test tests/optimization_test.cpp)
# SDK 易用性 / Bug 修复回归测试
mws_add_exe(sdk_fixes_test tests/sdk_fixes_test.cpp)
# 负载测试（多线程并发压测 —— 评估生产可用性）
#   注意：这个会监听 18099 端口，跑的时候别和别的测试冲突
mws_add_exe(load_test tests/load_test.cpp)
# 最小服务端（压测/手工验证用）
mws_add_exe(min_srv tests/min_srv.cpp)
# SSE 压力测试（并发订阅 + 广播 + 断开）
mws_add_exe(sse_load_test tests/sse_load_test.cpp)
# 临时：验证 Server::stop() 是否能终止 run()
# 日期 / 时间工具测试（HTTP 日期 / ISO 8601 / 时长 / 闰年）
mws_add_exe(time_test tests/time_test.cpp)
# 配置文件 / 环境变量解析测试（类型安全 / 错误收集 / .env / INI）
mws_add_exe(config_test tests/config_test.cpp)


# 调试构建（-O0 + 符号，用于 gdb）
add_executable(client_test_dbg tests/client_test.cpp)
target_link_libraries(client_test_dbg PRIVATE mws)
target_compile_options(client_test_dbg PRIVATE -g -O0)

# ===========================================================================
# 发布产物（single-header + single static lib）
#
#   cmake --build build --target release
#
# 产出（build/release/）：
#   include/mws.hpp          单头文件（服务端 + 客户端 + 第三方内容全内联）
#   lib/libmws.a             含全部依赖实现的单静态库
#   README.md                发布说明
#
# **发布包只有那两个文件** —— 别人拷贝 mws.hpp + libmws.a 就能直接用，
# 不需要 uWebSockets / uSockets / zlib / brotli / zstd 的任何头文件。
#
# 实现细节见 tools/release.cmake / tools/amalgamate.cmake / tools/thirdparty.cmake。
# ===========================================================================
add_custom_target(release
  COMMAND ${CMAKE_COMMAND}
          -DMWS_SRC_DIR=${CMAKE_CURRENT_SOURCE_DIR}/include/mws
          -DMWS_VENDOR_INC=${VENDOR_INC}
          -DMWS_VENDOR_LIB=${VENDOR_LIB}
          -DMWS_HAS_BROTLI=${MWS_HAS_BROTLI}
          -DMWS_HAS_ZSTD=${MWS_HAS_ZSTD}
          -DMWS_HAS_FREFLECTION=${MWS_HAS_FREFLECTION}
          -DMWS_SKIP_TEST=0
          -P ${CMAKE_CURRENT_SOURCE_DIR}/tools/release.cmake
  DEPENDS mws
  COMMENT "生成发布产物（单头文件 + 单静态库）"
  VERBATIM
)

# ---- 不跑冒烟测试的版本（调试生成流程时用）----
add_custom_target(release_fast
  COMMAND ${CMAKE_COMMAND}
          -DMWS_SRC_DIR=${CMAKE_CURRENT_SOURCE_DIR}/include/mws
          -DMWS_VENDOR_INC=${VENDOR_INC}
          -DMWS_VENDOR_LIB=${VENDOR_LIB}
          -DMWS_HAS_BROTLI=${MWS_HAS_BROTLI}
          -DMWS_HAS_ZSTD=${MWS_HAS_ZSTD}
          -DMWS_HAS_FREFLECTION=${MWS_HAS_FREFLECTION}
          -DMWS_SKIP_TEST=1
          -P ${CMAKE_CURRENT_SOURCE_DIR}/tools/release.cmake
  DEPENDS mws
  COMMENT "生成发布产物（跳过冒烟测试）"
  VERBATIM
)
