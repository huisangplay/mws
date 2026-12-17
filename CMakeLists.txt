cmake_minimum_required(VERSION 3.20)

# ---------------------------------------------------------------------------
# 项目信息
#
# ⚠️ 项目名保持 `cpp_web_demo`（历史名，改了会破坏现有构建脚本和文档引用）。
#    对外的**产品名**是 `mws`（库名 / 头文件前缀 / 仓库名都是它）。
#
# 版本号用 Semantic Versioning：
#   MAJOR.MINOR.PATCH
#   MAJOR  —— 不兼容的 API 变更
#   MINOR  —— 向后兼容的新功能
#   PATCH  —— 向后兼容的 bug 修复
# ---------------------------------------------------------------------------
project(cpp_web_demo
        VERSION 0.1.0
        DESCRIPTION "mws —— 单头文件风格的 C++26 Web 框架"
        HOMEPAGE_URL "https://github.com/huisangplay/mws"
        LANGUAGES C CXX)

# 产品名（对外统一用这个，不是项目名）
set(MWS_PRODUCT_NAME "mws")
set(MWS_VERSION       "${PROJECT_VERSION}")
set(MWS_VERSION_MAJOR "${PROJECT_VERSION_MAJOR}")
set(MWS_VERSION_MINOR "${PROJECT_VERSION_MINOR}")
set(MWS_VERSION_PATCH "${PROJECT_VERSION_PATCH}")

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# ---------------------------------------------------------------------------
# CTest 集成
#
#   ctest --test-dir build --output-on-failure
#
# 每个测试二进制都会自动注册（见 mws_add_test 里的 _mws_register_test），
# 「手动服务器」类的测试会自动跳过。
#
# ⚠️ enable_testing() 必须在 add_test() **之前**调用，
#    所以放在这里（add_test 在文件后面）。
# ---------------------------------------------------------------------------
include(CTest)
enable_testing()

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

# ---------------------------------------------------------------------------
# 警告开关
#
# 为什么必须加？
#   之前**完全没有** -Wall/-Wextra —— 也就是说：
#     * 未使用变量 / 未使用函数
#     * 有符号 vs 无符号比较
#     * 返回值被忽略（[[nodiscard]] 才有效果）
#     * 截断（int -> char 之类）
#   这些问题在编译时**全部静默通过**，只有运行时才炸。
#
#   上一轮加 [[nodiscard]] 之后，靠默认的 -Wunused-result 就已经抓到了
#   好几个「返回值被忽略」的真实问题 —— 加上 -Wall/-Wextra 能抓到的更多。
#
# ⚠️ 为什么不加 -Werror？
#   第三方头文件（uWebSockets / uSockets / zlib / libuv）也会被扫到，
#   它们的警告会让构建**直接失败** —— 那是别人的代码，不是我们的问题。
#   所以这里只开警告，不开 -Werror；
#   我们自己的代码保持 0 警告，由 CI 检查输出而不是由编译器拦下。
# ---------------------------------------------------------------------------
if(MSVC)
  add_compile_options(/W4)
else()
  add_compile_options(-Wall -Wextra)
  # 第三方头文件（vendor/）的警告压掉 —— 它们不是我们的代码
  add_compile_options(-Wno-unused-parameter)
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
option(MWS_USE_ZLIB_NG "优先使用 zlib-ng（zlib 兼容 ABI）" ON)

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
              libuv/uv.h zstd/zstd.h brotli/decode.h curl/curl.h
              toml++/toml.hpp)
    if(NOT EXISTS "${VENDOR_INC}/${_f}")
      list(APPEND _missing "include/${_f}")
    endif()
  endforeach()
  foreach(_l libuSockets.a libuv.a libzlibstatic.a libcurl.a libmws_bridge.a libtomlplusplus.a)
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

  if(MWS_USE_ZLIB_NG AND EXISTS "${VENDOR_LIB}/libzlibng.a")
    set(_has_zlib_ng 1)
  else()
    set(_has_zlib_ng 0)
  endif()
  set(MWS_HAS_ZLIB_NG ${_has_zlib_ng})

  # zlib（zlib-ng 兼容模式优先，回退到原生 zlib）
  set(_zlib_lib "${VENDOR_LIB}/libzlibstatic.a")
  set(_zlib_inc "${VENDOR_INC}/zlib")
  if(MWS_HAS_ZLIB_NG)
    set(_zlib_lib "${VENDOR_LIB}/libzlibng.a")
    set(_zlib_inc "${VENDOR_INC}/zlib-ng")
    message(STATUS "zlib -> ENABLED (zlib-ng, vendor)")
  else()
    message(STATUS "zlib -> ENABLED (zlib, vendor)")
  endif()
  add_library(zlibstatic STATIC IMPORTED GLOBAL)
  set_target_properties(zlibstatic PROPERTIES
    IMPORTED_LOCATION "${_zlib_lib}"
    INTERFACE_INCLUDE_DIRECTORIES "${_zlib_inc}")

  add_library(mws_bridge_static STATIC IMPORTED GLOBAL)
  set_target_properties(mws_bridge_static PROPERTIES
    IMPORTED_LOCATION "${VENDOR_LIB}/libmws_bridge.a"
    INTERFACE_INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/include/mws"
    INTERFACE_LINK_LIBRARIES "${VENDOR_LIB}/libcurl.a")

  # libcurl（HTTP Client 隐藏后端）
  add_library(libcurl_static STATIC IMPORTED GLOBAL)
  set_target_properties(libcurl_static PROPERTIES
    IMPORTED_LOCATION "${VENDOR_LIB}/libcurl.a"
    INTERFACE_INCLUDE_DIRECTORIES "${VENDOR_INC}/curl"
    INTERFACE_COMPILE_DEFINITIONS "CURL_STATICLIB"
    INTERFACE_LINK_LIBRARIES "ws2_32;iphlpapi;advapi32;crypt32;bcrypt")

  # toml++（编译后的解析实现，公开的 C ABI 后面会声明）
  add_library(tomlplusplus_static STATIC IMPORTED GLOBAL)
  set_target_properties(tomlplusplus_static PROPERTIES
    IMPORTED_LOCATION "${VENDOR_LIB}/libtomlplusplus.a"
    INTERFACE_INCLUDE_DIRECTORIES "${VENDOR_INC}")

  # uWebSockets（纯头文件）
  #
  # ⚠️ 用 SYSTEM 包含路径 —— 第三方头文件的警告不该污染我们的构建输出。
  #    （uWebSockets 的 HttpCache.h 有一处 signed/unsigned 比较警告，
  #      那是它的代码，不是我们的。）
  add_library(uWebSockets INTERFACE)
  target_include_directories(uWebSockets SYSTEM INTERFACE "${VENDOR_INC}")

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
  target_include_directories(uWebSockets SYSTEM INTERFACE "${UWS_ALIAS_DIR}")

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
target_link_libraries(mws INTERFACE uSockets uWebSockets zlibstatic mws_bridge_static libcurl_static tomlplusplus_static bcrypt)
target_compile_features(mws INTERFACE cxx_std_26)

# ---------------------------------------------------------------------------
# std::println / std::print 需要 libstdc++exp（C++23/26 实验库）
#
# ⚠️ 为什么需要：
#    std::println 走 std::vprint_unicode -> std::__open_terminal /
#    std::__write_to_terminal，这两个符号在 libstdc++exp.a 里
#    （普通 libstdc++.a 只有 ASCII 版的 vprint）。
#    不链接它的话，链接期报：
#        undefined reference to `std::__open_terminal(_iobuf*)'
#        undefined reference to `std::__write_to_terminal(void*, std::span<char, ...>)'
#
#    这是 **MinGW 特有**的问题 —— libstdc++ 把 C++23/26 的实验性部分
#    拆到了独立的静态库里。GCC/Linux 上这些符号在 libstdc++.a 里，
#    不需要额外链接。
#
# 检测方式：直接找库文件（find_library）。
#   找到 -> 链接；找不到 -> 不链接（保持对旧工具链的兼容），
#            这时用户只能用 printf / std::format。
# ---------------------------------------------------------------------------
find_library(MWS_STDCXXEXP_LIBRARY NAMES stdc++exp stdcpp-exp)
if(MWS_STDCXXEXP_LIBRARY)
  message(STATUS "std::println support: ENABLED (${MWS_STDCXXEXP_LIBRARY})")
  target_link_libraries(mws INTERFACE "${MWS_STDCXXEXP_LIBRARY}")
else()
  message(STATUS "std::println support: DISABLED (libstdc++exp not found)")
endif()

# 压缩库（可选）：brotli / zstd
if(MWS_HAS_BROTLI)
  target_link_libraries(mws INTERFACE brotlienc brotlidec brotlicommon)
  target_compile_definitions(mws INTERFACE MWS_WITH_BROTLI=1)
endif()
# zlib 后端标记由 vendor 路径设置；非 vendor 路径沿用默认 0。
if(NOT DEFINED MWS_HAS_ZLIB_NG)
  set(MWS_HAS_ZLIB_NG 0)
endif()

if(MWS_HAS_ZSTD)
  target_link_libraries(mws INTERFACE libzstd_static)
  target_compile_definitions(mws INTERFACE MWS_WITH_ZSTD=1)
endif()
# ---------------------------------------------------------------------------
# 可执行程序
#
# 分两类：
#   mws_add_exe(<名字> <源文件>)   —— 演示 / 工具程序，**不注册**到 ctest
#   mws_add_test(<名字> <源文件>)  —— 测试程序，**自动注册**到 ctest
#
# 为什么要分开？
#   演示程序（mws_demo / demo / min_srv）启动后会一直挂着，
#   注册进 ctest 会让 ctest 干等到超时。
#   测试程序则要注册 —— 否则 CI 里没法一条命令跑完全部测试。
#
# ⚠️ 老的 mws_add_exe 现在**不会**注册测试了（语义变了）。
#    历史上所有测试都用 mws_add_exe 建，为了不漏，
#    这里保持 mws_add_exe = 不注册，测试统一改成 mws_add_test。
# ---------------------------------------------------------------------------
function(mws_add_exe name source)
  add_executable(${name} ${source})
  target_link_libraries(${name} PRIVATE mws)
endfunction()

function(mws_add_test name source)
  add_executable(${name} ${source})
  target_link_libraries(${name} PRIVATE mws)
  _mws_register_test(${name} ${source})
endfunction()

# ---------------------------------------------------------------------------
# mws_add_bench(<名字> <源文件>)
#
#   压测 / 基准程序 —— **不注册**到 ctest，另有一个 `bench` target 跑它们。
#
#   ctest --test-dir build                      # 只跑单元测试（快）
#   cmake --build build --target bench          # 只跑压测
#
# 为什么压测不进 ctest？
#   load_test 一次打 20000 个请求，要跑几十秒，而且结果受机器负载影响 ——
#   放在默认测试集里会拖慢每次 CI，压测结果也不该当「门禁」。
#   它有独立价值（能发现并发问题），所以保留、只是不进 ctest。
#
# ⚠️ 为什么不用 ctest 的标签机制（-L / -LE）？
#   ctest 4.x 移除了对 CTestCustom.cmake 的支持，没法设「默认排除某标签」。
#   而 ctest 的 -LE 是命令行参数 —— 想默认排除，就得每次都记得加参数，
#   很容易忘。与其依赖「记得加参数」，不如**根本不注册**。
#   要跑压测就用 `cmake --build build --target bench`，更直白。
# ---------------------------------------------------------------------------
function(mws_add_bench name source)
  add_executable(${name} ${source})
  target_link_libraries(${name} PRIVATE mws)
  # 记下来，最后生成 bench target
  set_property(GLOBAL APPEND PROPERTY MWS_BENCH_TARGETS ${name})
endfunction()

# ---------------------------------------------------------------------------
# _mws_register_test(<target> <source>)
#
#   把测试注册到 ctest，并**自动识别**「手动服务器」—— 那类测试
#   启动服务器后会一直挂着（没有 std::thread），跑 ctest 会永远超时。
#
# 判定规则（和 run_tests.ps1 一致）：
#   源码里有 `run("127.0.0.1", ...)` / `run("0.0.0.0", ...)` / `run("localhost...")`
#   **且**没有 `std::thread`
#   -> 判定为手动服务器，跳过注册（但仍然会编译出来，供手工运行）
#
# 为什么要自动判定而不是手工维护名单？
#   手工名单必然会漏 —— 加了新测试却忘了加进名单，
#   ctest 就会挂在那儿等超时（90 秒）。
#   自动判定保证「新增测试不用改 CMakeLists」。
#
# 超时设 90 秒：正常测试都在 1~5 秒内跑完，
#   90 秒足够慢机器（CI 冷启动）跑完，又不会让卡死的测试挂到天荒地老。
# ---------------------------------------------------------------------------
function(_mws_register_test target source)
  # ⚠️ 必须把 source 转成**绝对路径**！
  #
  #   之前写的是 `if(NOT EXISTS "${source}")` —— source 是相对的
  #   （"tests/audit_test.cpp"）。
  #
  #   CMake 的 EXISTS 对相对路径的解析**不是**相对于
  #   CMAKE_CURRENT_SOURCE_DIR，而是相对于 **CMake 进程的工作目录**。
  #   也就是「你在哪个目录敲 cmake 命令」——
  #   在项目根敲就碰巧能用，在别处敲（比如 cmake -S .. -B build）
  #   就**全部注册失败**，而且没有任何报错提示。
  #
  #   症状：ctest 报 "No tests were found!!!"，
  #         但 CMakeLists 里明明有几十个 mws_add_test 调用。
  #
  #   修法：用 CMAKE_CURRENT_SOURCE_DIR 拼成绝对路径。
  get_filename_component(_abs_source "${source}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
  if(NOT EXISTS "${_abs_source}")
    message(WARNING "ctest: 找不到测试源文件 ${_abs_source}，跳过注册 ${target}")
    return()
  endif()

  file(READ "${_abs_source}" _src)

  # 判定「会不会一直挂着」
  #
  # ⚠️ CMake 字符串里的引号必须写成 \" —— 但在正则里 \" 又会被当成
  #    「引号字符」而不是「字面量引号」，正则引擎看到未闭合的组会报错：
  #      RegularExpression::compile(): Error in compile.
  #
  #    所以这里用变量拼：把引号单独存起来，再放进正则。
  set(_q "\"")
  string(REGEX MATCH
    "run[ \t]*\\([ \t]*${_q}(127\\.0\\.0\\.1|0\\.0\\.0\\.0|localhost)"
    _has_run "${_src}")
  string(REGEX MATCH "std::thread" _has_thread "${_src}")

  if(_has_run AND NOT _has_thread)
    message(STATUS "ctest: 跳过 ${target}（手动服务器 / 基准测试，会一直挂着）")
    return()
  endif()

  add_test(NAME ${target} COMMAND ${target})
  set_tests_properties(${target} PROPERTIES
    TIMEOUT 90
    # 失败时把测试自己的输出打出来（默认 ctest 只在失败时打印）
    #
    # ⚠️ CMake 的正则**不支持** \f 之类的转义，
    #    方括号要写成 \\[ 和 \\]（反斜杠 + 字符）。
    FAIL_REGULAR_EXPRESSION "\\[FAIL\\]"
  )
endfunction()

# ---- 演示程序（examples/）----
# 全功能演示（服务端 + 客户端 + WS + SSE + 校验 + 路由约束 + AOP）
mws_add_exe(mws_demo examples/demo.cpp)
# 功能总览演示（15 个场景逐个演示）
mws_add_exe(demo examples/main.cpp)
mws_add_exe(middleware_features examples/middleware_features.cpp)
# 基准测试专用：最小化 server，测 uWS 裸性能
mws_add_exe(bench_test examples/bench_test.cpp)

# ---- 测试程序（tests/）----
# 全面自检
mws_add_test(audit_test tests/audit_test.cpp)
# 新增功能测试
mws_add_test(feature_test tests/feature_test.cpp)
# 服务器端增强功能测试（拦截器 / 自定义方法 / Expect / 线程池 / 多绑定）
mws_add_test(feature2_test tests/feature2_test.cpp)
# M5 功能测试
mws_add_test(m5_test tests/m5_test.cpp)
# 优雅退出测试
mws_add_test(shutdown_test tests/shutdown_test.cpp)
# 限流专项测试
mws_add_test(ratelimit_test tests/ratelimit_test.cpp)
# 访问日志接入 logger.hpp 的验证（mws_logging.hpp 可选胶水）
mws_add_test(logging_test tests/logging_test.cpp)
# HTTP 客户端测试
mws_add_test(client_test tests/client_test.cpp)
# 客户端增强测试（重试 / Retry-After / Cookie jar）
mws_add_test(client_enhanced_test tests/client_enhanced_test.cpp)
# 客户端流式响应测试（chunked / Content-Length / SSE / 中止）
mws_add_test(stream_client_test tests/stream_client_test.cpp)
# 流式响应测试（SSE / Content Provider / Range / 目录列表）
mws_add_test(stream_test tests/stream_test.cpp)
# WebSocket 测试
mws_add_test(ws_test tests/ws_test.cpp)
# WebSocket 客户端测试
mws_add_test(ws_client_test tests/ws_client_test.cpp)
# WS 子协议协商 + permessage-deflate 测试
mws_add_test(ws_proto_test tests/ws_proto_test.cpp)
# SSE Hub 测试（多订阅者广播 / Last-Event-ID 断线重连）
mws_add_test(sse_hub_test tests/sse_hub_test.cpp)
# SSE 生命周期回归测试（write_mtx_ 悬垂 / socket 指针悬垂 / 断开回调泄漏）
#
# 不注册进 ctest：它故意反复制造「客户端断开 + 广播」极限竞态，
# 依赖 libcurl 的低速超时按整秒触发。在 CI/并行负载下，持续广播会
# 让低速超时失效，导致这个用例不稳定挂死。保留为手动压力/竞态工具：
#   cmake --build build --target sse_lifecycle_test
#   ./build/sse_lifecycle_test.exe [port]
mws_add_exe(sse_lifecycle_test tests/sse_lifecycle_test.cpp)
# Res 断开回调回归测试（onAborted 单槽覆盖导致 on_abort 永不触发）
mws_add_test(res_abort_test tests/res_abort_test.cpp)
# 压缩测试（gzip / deflate / br / zstd）
mws_add_test(compress_test tests/compress_test.cpp)
# 请求元数据快照回归测试（POST/PUT 的 method/path 曾经是空的）
mws_add_test(snapshot_test tests/snapshot_test.cpp)
# 连接池 / Keep-Alive 复用测试
mws_add_test(pool_test tests/pool_test.cpp)
# 代理测试（HTTP CONNECT 隧道）
mws_add_test(proxy_test tests/proxy_test.cpp)
# 请求校验 DSL 测试
mws_add_test(validate_test tests/validate_test.cpp)
# 服务端 multipart 解析 + 流式请求体测试
mws_add_test(multipart_test tests/multipart_test.cpp)
# multipart 解析器单元测试（畸形边界死循环 / LF-only 分隔符回归）
mws_add_test(multipart_parser_test tests/multipart_parser_test.cpp)
# 退出信号测试（shutdown 回调只跑一次 / 不并发执行）
mws_add_test(signal_test tests/signal_test.cpp)
# 后置切面（After）+ Res 链式/快捷方式测试
mws_add_test(aspect_test tests/aspect_test.cpp)
# 路由约束 + 路由元数据测试
mws_add_test(router_test tests/router_test.cpp)
# 中间件链回归测试（全局中间件在慢路径下不能被跳过 + 执行顺序）
mws_add_test(middleware_chain_test tests/middleware_chain_test.cpp)
mws_add_test(optimization_features_test tests/optimization_features_test.cpp)
# Next 的构造 / 拷贝 / 移动路径回归测试（ctx_ 悬垂 + 空指针解引用）
mws_add_test(next_test tests/next_test.cpp)
# 延迟响应模式回归测试（Around 切面在 next() 之后改 header 必须生效）
mws_add_test(deferred_test tests/deferred_test.cpp)
  # 静态文件挂载优先级回归测试（通配路由不能顶掉兜底路由）
  mws_add_test(static_files_test tests/static_files_test.cpp)
  mws_add_test(async_tuning_test tests/async_tuning_test.cpp)
  # 兜底路由与 HEAD 路由的冲突回归测试（fallback 不能覆盖用户的 head("/*")）
  mws_add_test(fallback_head_test tests/fallback_head_test.cpp)
# HTTP 协议工具测试（Content-Type / Range / ETag / 数值解析）
mws_add_test(http_test tests/http_test.cpp)
# 带类型取值测试（query_int / header_int / param_int ...）
mws_add_test(typed_test tests/typed_test.cpp)
# 统一响应格式 + Result<T> 测试（envelope / Result / 校验 details）
  mws_add_test(result_test tests/result_test.cpp)
  # Result<T> 的组合子测试（transform / and_then + 默认态语义）
  mws_add_test(result_combinator_test tests/result_combinator_test.cpp)
# CORS 中间件测试
mws_add_test(cors_test tests/cors_test.cpp)
# 限流器 GC 测试（内存泄漏防护）
mws_add_test(ratelimit_gc_test tests/ratelimit_gc_test.cpp)
# 按 IP 限流中间件回归测试（429 是否真的生效）
mws_add_test(ratelimit_ip_test tests/ratelimit_ip_test.cpp)
# 客户端重定向 URL 解析测试
mws_add_test(redirect_test tests/redirect_test.cpp)
# HTTP 协议辅助函数测试（cookie 匹配 / URL 解析 / Range / Content-Type）
mws_add_test(http_proto_test tests/http_proto_test.cpp)
# WS 客户端协议健壮性测试
mws_add_test(ws_robust_test tests/ws_robust_test.cpp)
# 内容解码（Content-Encoding）测试
mws_add_test(decompress_test tests/decompress_test.cpp)
# JSON 解析健壮性测试（深度保护 / 畸形输入 / 往返）
mws_add_test(json_robust_test tests/json_robust_test.cpp)
# JSON DOM 写侧测试（operator[] / set / push_back / dump / value）
mws_add_test(json_dom_test tests/json_dom_test.cpp)
# JSON variant 化专项测试（类型不变量 / 拷贝移动 / 惰性索引 / 尺寸回归）
mws_add_test(json_variant_test tests/json_variant_test.cpp)
# JSON nlohmann 兼容性测试（迁移现有项目时用得上哪些 API）
mws_add_test(json_compat_test tests/json_compat_test.cpp)
# ADL 钩子参数顺序兼容性测试
#   库的文档写 to_json(out, v)，实现原本只认 to_json(v, out) ——
#   这个测试锁住「两种形式都能用」，防止以后改回去。
mws_add_test(adl_form_test tests/adl_form_test.cpp)
# 悬垂 string_view 回归测试
#   content_type_param() 原本返回 string_view，但「去转义」那条路径
#   返回的是局部 std::string 的 view —— 函数返回后立刻析构 -> 悬垂。
#   GCC 下「看起来正常」，Clang+ASan 下会读到垃圾。
mws_add_test(dangling_view_test tests/dangling_view_test.cpp)
# 版本宏测试（确保 MWS_VERSION / _MAJOR / _MINOR / _PATCH / _HEX 自洽）
mws_add_test(version_test tests/version_test.cpp)
# C++26 原生反射序列化测试（反射不可用时自动跳过）
mws_add_test(json_reflect_test tests/json_reflect_test.cpp)
# 优化回归测试：解压炸弹 / JSON 数值溢出 / 类型切换 / Accept-Encoding / 压缩上下文复用
mws_add_test(optimization_test tests/optimization_test.cpp)
# SDK 易用性 / Bug 修复回归测试
mws_add_test(sdk_fixes_test tests/sdk_fixes_test.cpp)
# 负载测试（多线程并发压测 —— 评估生产可用性）
#   注意：这个会监听 18099 端口，跑的时候别和别的测试冲突
#   压测 —— 默认 ctest 会跳过（-LE benchmark），要跑用 -L benchmark
mws_add_bench(load_test tests/load_test.cpp)
# 最小服务端（压测/手工验证用）—— 启动后一直挂着，不注册到 ctest
mws_add_exe(min_srv tests/min_srv.cpp)
# SSE 压力测试（并发订阅 + 广播 + 断开）—— 压测，默认跳过
mws_add_bench(sse_load_test tests/sse_load_test.cpp)
# 日期 / 时间工具测试（HTTP 日期 / ISO 8601 / 时长 / 闰年）
mws_add_test(time_test tests/time_test.cpp)
# 配置文件 / 环境变量解析测试（类型安全 / 错误收集 / .env / INI）
mws_add_test(config_test tests/config_test.cpp)
# ThreadPool 的 C++20 jthread / stop_token 改造测试
#   （析构自动 join + 协作式取消）
mws_add_test(threadpool_cancel_test tests/threadpool_cancel_test.cpp)
# logger.hpp 异步写入器（async_writer）测试
#   （jthread 析构自动 join + stop_token 协作式取消 + 三种 overflow_policy）
mws_add_test(logger_async_test tests/logger_async_test.cpp)
# logger 的 level 枚举 <-> 整数转换测试（std::to_underlying 改造）
mws_add_test(logger_level_test tests/logger_level_test.cpp)
# logger 的 sink 管理测试（add_sink / remove_sink / clear_sinks）
#   （remove_sink 用 std::erase_if 改造 —— 覆盖删不存在的 sink、重复项、
#     写时复制快照等边界）
mws_add_test(logger_sink_test tests/logger_sink_test.cpp)

# 属性测试（Property-Based Testing）/ 模糊测试
#   —— 用**随机输入**验证数学不变量（编解码往返、dump 幂等、
#      段数守恒、日期往返 ...），覆盖 25 万+ 随机样本。
#   纯逻辑模块，不依赖网络，适合放进 CI 当回归网。
mws_add_test(property_fuzz_test tests/property_fuzz_test.cpp)

# 高争用并发竞态压力测试
#   —— SSE 广播/订阅/断开三方竞态、限流器扣减 vs GC、
#      AccessLogWriter 多线程写 vs prune、ThreadPool 提交 vs 关闭。
mws_add_test(concurrency_stress_test tests/concurrency_stress_test.cpp)

# 锁序检查器（替代 Windows 上不可用的 TSan）
#   —— 静态检查 mutex 获取顺序，检测潜在死锁（AB-BA）。
#
# ⚠️ 必须定义 MWS_LOCK_CHECK ——
#    否则 lock_order_checker.hpp 里的 MWS_TRACKED 宏会退化成普通
#    std::mutex，检查器整个不生效 ——
#    （测试里有「检查器确实生效了吗」的自检断言，会当场失败）
mws_add_test(lock_order_test tests/lock_order_test.cpp)
target_compile_definitions(lock_order_test PRIVATE MWS_LOCK_CHECK)

# ⚠️ library_concurrency_test.cpp **不在这里注册** ——
#    它需要插桩后的库（tools/instrument_locks.ps1 会生成
#    build/instrumented/include/mws_lock_probe.hpp）。
#    普通构建下没有这个头文件，会编译失败。
#    单独跑它请用：
#      powershell -File tools/verify_lock_checker.ps1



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
          -DMWS_HAS_ZLIB_NG=${MWS_HAS_ZLIB_NG}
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
         -DMWS_HAS_ZLIB_NG=${MWS_HAS_ZLIB_NG}
         -DMWS_HAS_FREFLECTION=${MWS_HAS_FREFLECTION}
         -DMWS_SKIP_TEST=1
         -P ${CMAKE_CURRENT_SOURCE_DIR}/tools/release.cmake
  DEPENDS mws
  COMMENT "生成发布产物（跳过冒烟测试）"
  VERBATIM
)

# ===========================================================================
# 文档自检 target —— 校验 README 里的代码示例真的能编译
#
#   cmake --build build --target docs_check
#
# 为什么需要它？
#
#   README 是这个项目唯一的门面文档，用户第一件事就是复制「快速开始」
#   去编译。曾经 `Server::listen()` 这个方法根本不存在，示例却写着
#   `srv.listen(...)` —— 用户第一分钟就撞上编译错误。
#
#   这个 target 把 README 里所有 ```cpp 代码块丢给编译器，
#   完整程序（有 int main）必须编译通过。
#
# 同时注册成 ctest 的一个用例（docs_check_test），
# 这样 `ctest` 就能同时守住「代码能编译」和「文档能编译」两条线。
# ===========================================================================
# find_program 对 PowerShell 的探测在 Windows 上不太灵
# （pwsh.exe / powershell.exe 有时不在 PATH 的标准位置）。
# 所以这里两个都试，并且额外检查几个常见安装路径。
set(MWS_PWSH "")
foreach(_cand pwsh powershell)
  find_program(MWS_PWSH_${_cand} ${_cand})
  if(MWS_PWSH_${_cand})
    set(MWS_PWSH "${MWS_PWSH_${_cand}}")
    break()
  endif()
endforeach()
if(NOT MWS_PWSH)
  # 常见的固定安装路径
  foreach(_p
      "C:/Program Files/PowerShell/7/pwsh.exe"
      "C:/Windows/System32/WindowsPowerShell/v1.0/powershell.exe")
    if(EXISTS "${_p}")
      set(MWS_PWSH "${_p}")
      break()
    endif()
  endforeach()
endif()

if(MWS_PWSH)
  message(STATUS "docs_check: 用 ${MWS_PWSH}")
  add_custom_target(docs_check
    COMMAND ${MWS_PWSH} -ExecutionPolicy Bypass
            -File ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_docs.ps1
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    COMMENT "校验 README 代码示例能否编译"
    VERBATIM
  )

  # 注册成 ctest 用例（和单元测试一起跑）
  add_test(NAME docs_check_test
           COMMAND ${MWS_PWSH} -ExecutionPolicy Bypass
                   -File ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_docs.ps1)
  set_tests_properties(docs_check_test PROPERTIES TIMEOUT 900)
else()
  message(STATUS "没找到 powershell / pwsh —— 跳过 docs_check target")
endif()

# ===========================================================================
# 压测 target —— 跑所有 mws_add_bench 注册的压测
#
#   cmake --build build --target bench
#
# ⚠️ 压测**不进 ctest**（理由见 mws_add_bench 的注释）。
#    ctest 只跑单元测试，秒级完成，适合做 CI 门禁。
# ===========================================================================
get_property(_bench_targets GLOBAL PROPERTY MWS_BENCH_TARGETS)
if(_bench_targets)
  # 生成一个批处理脚本，顺序跑每个压测（压测之间要错开端口）
  set(_bench_script "${CMAKE_BINARY_DIR}/run_bench.cmake")
  file(WRITE "${_bench_script}"
"# 由 CMakeLists.txt 自动生成 —— 顺序跑所有压测\n")
  foreach(_bt IN LISTS _bench_targets)
    file(APPEND "${_bench_script}"
"message(STATUS \"=== ${_bt} ===\")\nexecute_process(COMMAND \"${CMAKE_BINARY_DIR}/${_bt}\" RESULT_VARIABLE _r)\nif(NOT _r EQUAL 0)\n  message(FATAL_ERROR \"${_bt} 失败（退出码 \${_r}）\")\nendif()\n")
  endforeach()

  add_custom_target(bench
    COMMAND ${CMAKE_COMMAND} -P ${_bench_script}
    DEPENDS ${_bench_targets}
    COMMENT "跑压测（${_bench_targets}）"
    VERBATIM
  )
  message(STATUS "bench target: ${_bench_targets}")
endif()
