# ============================================================================
#  netmech —— 网络通信库（C++17 / 独立 Asio / 无 C++20）
#
#  独立可构建工程：
#      cmake -S . -B build -G "Visual Studio 16 2019" -A x64
#      cmake --build build --config Release
#      ctest --test-dir build -C Release          （或直接跑 netmech_ut.exe）
#  也可被父工程 add_subdirectory() 引入。
#
#  依赖策略：
#      * 网络 IO 使用 **独立 Asio 1.30.2**（header-only），已随仓库放在
#        thirdparty/asio/include，**无需安装 Boost**。
#      * 仅依赖标准库 + Asio，无任何需要链接的第三方库。
#      * 使用 /MD 或 /MDd（动态 CRT）。
# ============================================================================

cmake_minimum_required(VERSION 3.16)

project(netmech
        VERSION 0.91.0
        DESCRIPTION "netmech network library (standalone asio, C++17, optional TLS)"
        LANGUAGES CXX)

# ---------------------------------------------------------------------------
# 0. 全局编译标准
# ---------------------------------------------------------------------------
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)           # 关掉 gnu++17，保证严格 C++17

# 安装目录规范（CMAKE_INSTALL_LIBDIR / INCLUDEDIR / BINDIR / DATADIR）。
# 必须放在定义 target 之前 —— target_include_directories 里的
# $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/...> 是**立即展开**的，
# 变量还没定义就会展开成空串，导出出来的 Config 里 include 路径就断了。
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

if(NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# 统一输出目录（便于脚本定位产物）
set(NETMECH_OUTPUT_DIR "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY         "${NETMECH_OUTPUT_DIR}")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_DEBUG   "${NETMECH_OUTPUT_DIR}")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE "${NETMECH_OUTPUT_DIR}")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY         "${CMAKE_BINARY_DIR}/lib")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY         "${CMAKE_BINARY_DIR}/lib")

# 作为子工程被引入时默认不建测试/示例，由父工程决定
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(NETMECH_TOP_LEVEL ON)
else()
    set(NETMECH_TOP_LEVEL OFF)
endif()

# ---------------------------------------------------------------------------
# 1. 选项
# ---------------------------------------------------------------------------
option(NETMECH_BUILD_TESTS    "构建 netmech 单元测试" ON)
option(NETMECH_BUILD_EXAMPLES "构建 netmech 示例（echo server/client）" ON)
option(NETMECH_BUILD_BENCH    "构建 netmech 性能基准（默认 OFF）" OFF)
option(NETMECH_COROUTINES     "构建 C++20 协程适配层（netmech/coro.hpp）的测试/基准（默认 OFF）" OFF)
option(NETMECH_WARNINGS_AS_ERRORS
       "把**库与示例**的编译告警当错误（CI 用，默认 OFF；test/ 不受此约束）" OFF)

# ---------------------------------------------------------------------------
# TLS（v0.91）：进程内 TLS 终结。
#
# ★ 默认 **OFF**：不显式要求就不编 TLS。默认构建的产物、依赖、体积与
#   0.90 完全一致（零第三方依赖）；`listen()/connect()` 传 `tls` 选项会得到
#   `NetErrc::tls_unsupported`（不是静默降级成明文）。
#
# ★ **只有一条路**：用系统 / 自备的 OpenSSL（find_package）。
#    Windows 与 Linux 行为**完全一致** —— 谁要 TLS，谁先把 OpenSSL 装好
#    （或用 -DOPENSSL_ROOT_DIR 指定），没有任何"仓内自带"的第二条路径。
#
#    曾经考虑过"把 OpenSSL 放 thirdparty、静态链进 netmech"以便发布单文件，
#    但它会带来两个平台不一致的行为（CRT 匹配、静态库命名、Linux 还要
#    --exclude-libs 隐藏符号），且"编译/获取 OpenSSL"这一步只是从用户身上
#    转移到了构建机上 —— 组合问题更多、收益不明显，故**不做**。
#
# ★ 显式 `-DNETMECH_TLS=ON` 但找不到 OpenSSL ⇒ 配置期**硬失败**：
#    用户已经明确表达了意图，悄悄降级只会得到"编出来还是不支持 TLS"的困惑。
#
# 用法：
#   cmake -S . -B build -DNETMECH_TLS=ON
#   cmake -S . -B build -DNETMECH_TLS=ON -DOPENSSL_ROOT_DIR=<OpenSSL 前缀>
# ---------------------------------------------------------------------------
option(NETMECH_TLS "启用进程内 TLS 终结（默认 OFF；需要 OpenSSL 1.1.1+）" OFF)

if(NETMECH_TLS)
    find_package(OpenSSL QUIET)
    if(NOT OpenSSL_FOUND)
        message(FATAL_ERROR
            "netmech: 显式要求了 -DNETMECH_TLS=ON，但没找到 OpenSSL。\n"
            "   请先准备 OpenSSL 1.1.1+ 开发包：\n"
            "     Linux : sudo apt install -y libssl-dev   （或发行版等价命令）\n"
            "     Windows: 安装 OpenSSL 开发包 / vcpkg install openssl，\n"
            "              再用 -DOPENSSL_ROOT_DIR=<前缀> 指路\n"
            "   不想要 TLS：去掉 -DNETMECH_TLS（默认就是 OFF）。")
    endif()
    message(STATUS "   TLS           : ON  (OpenSSL ${OPENSSL_VERSION})")
else()
    message(STATUS "   TLS           : OFF（默认；-DNETMECH_TLS=ON 可启用）")
endif()

# 位置无关代码。
#
# 本库只出静态库，但静态库常常被链进 .so（公司项目里 netmech + modbusmech
# 一起链进 moc 的 .so）。缺 -fPIC 时编静态库、跑单测都正常，**只在最终链
# .so 那一步**报：
#     relocation R_X86_64_PC32 against symbol `...' can not be used when
#     making a shared object; recompile with -fPIC
# 纯静态场景（板端）可 -DNETMECH_PIC=OFF 关掉。
option(NETMECH_PIC "编译为位置无关代码（静态库要链进 .so 时必须开）" ON)

# 静态库（默认）还是共享库。
#
# 什么时候需要 SHARED：**一个进程里有多个 .so 各自链接 netmech**（例如
# 宿主同时加载 modbusmech 和 httpmech 两个 SO）。静态库会把 netmech 的代码与
# 静态数据（IoPool、asio 的线程局部状态、注册表…）复制进每个 SO —— 每个 SO
# 各有一套 io 线程池，且**跨模块混用同一个 io_context 会崩**（asio 的 per-thread
# 状态也是每模块一份）。改成 SHARED 后整个进程只有一份代码，问题消失。
#
# ⚠ Windows 共享库需要导出宏（NETMECH_API）：公共非 inline 函数/类均已标注，
#   导出面由 test_contracts.cpp 的引用用例 + CI 的 windows-shared job 守着。
set(NETMECH_LIBRARY_TYPE "STATIC" CACHE STRING "netmech 库类型：STATIC 或 SHARED")
set_property(CACHE NETMECH_LIBRARY_TYPE PROPERTY STRINGS STATIC SHARED)

# ---------------------------------------------------------------------------
# 2. 第三方依赖：独立 Asio（header-only，随仓库提供）
# ---------------------------------------------------------------------------
#  为什么用独立 Asio 而非 Boost.Asio：
#    * 独立 Asio 直接使用 std::error_code，不依赖 Boost.System；
#    * header-only，**无需安装或链接任何第三方库**；
#    * 使用者无需安装 Boost，`git clone` 即可构建。
#
message(STATUS "   Asio 目录     : ${NETMECH_ASIO_INCLUDE_DIR}")
#  升级方式：替换 thirdparty/asio 目录即可（API 兼容 1.20+ 均可）。
set(NETMECH_ASIO_INCLUDE_DIR
    "${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/asio/include"
    CACHE PATH "独立 Asio 头文件目录（默认使用仓库内置版本）")

if(NOT EXISTS "${NETMECH_ASIO_INCLUDE_DIR}/asio.hpp")
    message(FATAL_ERROR
        "找不到独立 Asio：${NETMECH_ASIO_INCLUDE_DIR}/asio.hpp\n"
        "   仓库应自带 thirdparty/asio。若使用系统安装的 Asio，请设置：\n"
        "     cmake -DNETMECH_ASIO_INCLUDE_DIR=<asio 的 include 目录> ...")
endif()

# ---------------------------------------------------------------------------
# 3. 公共编译定义 / 选项（做成 interface 目标，库/测试/示例共享）
# ---------------------------------------------------------------------------
add_library(netmech_compile_options INTERFACE)

# Asio 是 header-only：只需把其 include 目录挂到 interface 目标上。


if(NETMECH_ASIO_INCLUDE_DIR)
    # Asio **只在本仓编译自己时用**（src/ 里的实现），公共头一行 asio 都不引。
    #
    # 所以这里只挂 BUILD_INTERFACE：对外既不导出 include 路径，也不随包安装
    # Asio。使用者装了 netmech 就能用，不需要另外准备 Asio —— 这一点由
    # `quality` 里那条"对外头文件不得包含 asio"的检查守着。
    target_include_directories(netmech_compile_options SYSTEM INTERFACE
        $<BUILD_INTERFACE:${NETMECH_ASIO_INCLUDE_DIR}>)
endif()

target_compile_definitions(netmech_compile_options INTERFACE
    _WIN32_WINNT=0x0601                         # Win7+ socket API
    WIN32_LEAN_AND_MEAN
    NOMINMAX


    _CRT_SECURE_NO_WARNINGS
)

# CRT：强制 /MD 或 /MDd，禁止 /MT
if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

    target_compile_options(netmech_compile_options INTERFACE
        /W4                     # 设计约定要求：四警告级
        /bigobj                 # 模板/asio 头文件实例化多
        /permissive-            # 严格标准一致性
        /Zc:__cplusplus         # 让 __cplusplus 正确反映 C++17
        /utf-8                  # 源码 UTF-8 + 中文注释（不依赖 BOM）
        /wd4819                 # C4819: "字符无法在当前代码页表示"
                                #   MSVC 2019 在已知源码为 UTF-8（/utf-8）时仍会对
                                #   部分字符串字面量报 C4819（报位还常有偏移），属工具
                                #   链噪音。源码本身校验为合法 UTF-8 + BOM，中文不会被
                                #   截断，故在此关闭该警告。保留 /utf-8 以确保真正按
                                #   UTF-8 解码（这才是防止 C4430 连锁的关键）。
        # C4459: 符号遮蔽。Asio 1.30 的 resolver_service.hpp 内部存在此类代码；
        #   属第三方头问题，且实例化由我们触发，故定向抑制（而非放宽 /W4）。
        /MP                     # 并行编译
    )
else()
    target_compile_options(netmech_compile_options INTERFACE
        -Wall -Wextra
        -finput-charset=UTF-8
        -fexec-charset=UTF-8
    )
endif()
# 注意：`-Werror` / `/WX` **不在这里**。它是"库与示例"的策略，不是所有使用者的
# 策略 —— 见下面"严格告警只作用于库与示例"一节。

# 平台系统库
if(WIN32)
    # Windows socket API
    target_link_libraries(netmech_compile_options INTERFACE ws2_32 mswsock)
elseif(UNIX)
    # POSIX 线程：std::thread / std::mutex / std::condition_variable 都要 -pthread
    set(THREADS_PREFER_PTHREAD_FLAG ON)
    find_package(Threads REQUIRED)
    target_link_libraries(netmech_compile_options INTERFACE Threads::Threads)
endif()

# ---------------------------------------------------------------------------
# TLS 依赖（NETMECH_TLS=ON 时）
# ---------------------------------------------------------------------------
#  为什么挂在 interface 目标上而不是 netmech 私有链接：
#    静态库的使用者最终要链接 OpenSSL 的符号，导出包里必须带上这条依赖
#    （netmechConfig.cmake.in 里的 find_dependency 与它配对）。
#  为什么把 NETMECH_HAS_TLS 也做成 INTERFACE 定义：
#    src/ 用它来编译 TLS 实现；测试/示例用它来决定跑不跑 TLS 用例，
#    保证"同一个构建里所有人看到的编译开关一致"——比各自判断
#    OpenSSL_FOUND 更不容易出错。
if(NETMECH_TLS)
    target_compile_definitions(netmech_compile_options INTERFACE NETMECH_HAS_TLS)
    # OpenSSL 是**对外依赖**：静态库的使用者最终要靠它解析 SSL_* 符号，
    # 所以挂在 INTERFACE 上；导出包里的 find_dependency(OpenSSL) 与之配对。
    # （想要单文件交付就静态链接 OpenSSL 自己：
    #   -DOPENSSL_USE_STATIC_LIBS=TRUE -DOPENSSL_ROOT_DIR=<静态 OpenSSL 前缀>）
    target_link_libraries(netmech_compile_options INTERFACE
        OpenSSL::SSL
        OpenSSL::Crypto)
endif()

# ---------------------------------------------------------------------------
# 4. 源文件收集
# ---------------------------------------------------------------------------
set(NETMECH_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/include")

file(GLOB NETMECH_PUBLIC_HEADERS CONFIGURE_DEPENDS "${NETMECH_INCLUDE_DIR}/netmech/*.hpp")

set(NETMECH_SOURCES "")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src")
    file(GLOB_RECURSE NETMECH_SOURCES CONFIGURE_DEPENDS
         "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
         "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cc")
endif()

if(NETMECH_SOURCES)
    add_library(netmech ${NETMECH_LIBRARY_TYPE} ${NETMECH_SOURCES} ${NETMECH_PUBLIC_HEADERS})
    set(NETMECH_IS_INTERFACE OFF)
else()
    message(STATUS "netmech: src/ 下暂无 .cpp，构建为 INTERFACE（header-only）库")
    add_library(netmech INTERFACE)
    target_sources(netmech INTERFACE ${NETMECH_PUBLIC_HEADERS})
    set(NETMECH_IS_INTERFACE ON)
endif()

# 共享库：导出/导入宏（见 include/netmech/export.hpp）
if(NETMECH_LIBRARY_TYPE STREQUAL "SHARED")
    target_compile_definitions(netmech PUBLIC NETMECH_SHARED)
    target_compile_definitions(netmech PRIVATE NETMECH_BUILDING_LIBRARY)
    if(MSVC)
        # 导出类里的 std:: 成员会触发 C4251；这是 DLL 边界的正常噪音
        # （std 容器/智能指针的 ABI 由工具链保证），按常规做法抑制。
        target_compile_options(netmech PRIVATE /wd4251)
    endif()
endif()

set_target_properties(netmech PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    POSITION_INDEPENDENT_CODE ${NETMECH_PIC}
    OUTPUT_NAME "netmech"
    FOLDER "netmech")

target_include_directories(netmech PUBLIC
    $<BUILD_INTERFACE:${NETMECH_INCLUDE_DIR}>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)

if(NOT NETMECH_IS_INTERFACE)
    target_include_directories(netmech PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    set_target_properties(netmech PROPERTIES
        ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib"
        PUBLIC_HEADER "${NETMECH_PUBLIC_HEADERS}")
endif()

# 独立 Asio 是 header-only：无需链接任何第三方库。
target_link_libraries(netmech PUBLIC netmech_compile_options)

# ---------------------------------------------------------------------------
# 严格告警（-Werror / /WX）**只作用于库本体与示例**，不作用于 test/
# ---------------------------------------------------------------------------
#  为什么要分开：
#    · 库代码要上生产环境 → 必须零告警；
#    · `example/` 会被使用者照着写 → 也必须零告警；
#    · `test/` 的价值是"验证行为能过"，而第三方头在新版本里经常引入弃用警告
#      （实例：OpenSSL 4.1 弃用 X509_check_host、4.x 把一批 getter 改成返回
#      const），为了这些去反复改测试，只是拿精力跟工具链赛跑。
#
#  实现上**不能**把 /WX 挂在 `netmech_compile_options` 上：那是 PUBLIC
#  interface，会顺着依赖一路传给测试、示例和下游使用者。这里改成按目标加。
set(NETMECH_STRICT_WARNING_FLAGS "")
if(NETMECH_WARNINGS_AS_ERRORS)
    if(MSVC)
        set(NETMECH_STRICT_WARNING_FLAGS /WX)
    else()
        set(NETMECH_STRICT_WARNING_FLAGS -Werror)
    endif()
endif()

if(NOT NETMECH_IS_INTERFACE)
    target_compile_options(netmech PRIVATE ${NETMECH_STRICT_WARNING_FLAGS})
endif()

# 导出给 netmechConfig.cmake.in 用（configure_package_config_file 会替换）。
if(NETMECH_TLS)
    set(NETMECH_TLS_ENABLED ON)
else()
    set(NETMECH_TLS_ENABLED OFF)
endif()

# ---------------------------------------------------------------------------
# 5. 头文件就绪性检查（并行开发期间给出清晰提示而不是一堆模板错误）
# ---------------------------------------------------------------------------
if(NOT EXISTS "${NETMECH_INCLUDE_DIR}/netmech")
    message(WARNING
        "netmech: 公共头目录 ${NETMECH_INCLUDE_DIR}/netmech 尚不存在，"
        "测试/示例暂时无法编译。")
endif()

# ---------------------------------------------------------------------------
# 6. 单元测试
# ---------------------------------------------------------------------------
if(NETMECH_BUILD_TESTS)
    enable_testing()
    if(NOT EXISTS "${NETMECH_INCLUDE_DIR}/netmech/mechanism.hpp")
        message(WARNING "netmech: 缺少 netmech/mechanism.hpp，跳过测试目标")
    else()
        file(GLOB NETMECH_TEST_SOURCES CONFIGURE_DEPENDS
             "${CMAKE_CURRENT_SOURCE_DIR}/test/*.cpp")
        if(NETMECH_TEST_SOURCES)
            add_executable(netmech_ut ${NETMECH_TEST_SOURCES})
            set_target_properties(netmech_ut PROPERTIES FOLDER "netmech/test")
            target_include_directories(netmech_ut PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/test")
            # netmech 的 INTERFACE 依赖已经把 OpenSSL::SSL / OpenSSL::Crypto
            # 带过来了（测试直接调 OpenSSL C API 生成自签证书），无需重复链接。
            target_link_libraries(netmech_ut PRIVATE netmech)

            add_test(NAME netmech_ut COMMAND netmech_ut)
            set_tests_properties(netmech_ut PROPERTIES
                TIMEOUT 300
                WORKING_DIRECTORY "${NETMECH_OUTPUT_DIR}")

            # -----------------------------------------------------------------
            # 多 .so 回归（SHARED 部署形态）：netmech 以共享库构建，两个
            # consumer .so 链接**同一份** netmech；宿主创建一个 Runtime，
            # 经 dlopen + 导出函数注入两个 .so，断言：
            #   * 两个 .so 看到同一个 Runtime（io_threads 一致）；
            #   * 各建一个 Mechanism 后进程线程数不增长（共用一套 io 池）。
            # 这是多 .so 进程"一份代码、一份池"主推部署形态的回归。
            # （"每个 .so 各静态链一份"的旧注释描述有误：跨静态副本注入
            #   会在 asio 内部崩溃，见 runtime.hpp，不是本用例的构建形态。）
            #
            # 仅 UNIX + SHARED 下注册；CI 的 shared job（Linux/gcc/Shared）
            # 会常规执行它。Windows DLL 形态由 windows-shared job 与
            # test_contracts 的导出面用例守着。
            # -----------------------------------------------------------------
            if(UNIX AND NETMECH_LIBRARY_TYPE STREQUAL "SHARED")
                add_library(netmech_multi_so_a SHARED test/multi_so/consumer.cpp)
                add_library(netmech_multi_so_b SHARED test/multi_so/consumer.cpp)
                foreach(lib netmech_multi_so_a netmech_multi_so_b)
                    target_link_libraries(${lib} PRIVATE netmech)
                    set_target_properties(${lib} PROPERTIES FOLDER "netmech/test")
                endforeach()

                add_executable(netmech_multi_so_main test/multi_so/main.cpp)
                target_link_libraries(netmech_multi_so_main PRIVATE netmech ${CMAKE_DL_LIBS})
                target_compile_definitions(netmech_multi_so_main PRIVATE
                    CONSUMER_DIR="${CMAKE_LIBRARY_OUTPUT_DIRECTORY}")
                add_dependencies(netmech_multi_so_main netmech_multi_so_a netmech_multi_so_b)
                set_target_properties(netmech_multi_so_main PROPERTIES FOLDER "netmech/test")

                add_test(NAME netmech_multi_so COMMAND netmech_multi_so_main)
                set_tests_properties(netmech_multi_so PROPERTIES TIMEOUT 60)
            endif()
        endif()

        # -----------------------------------------------------------------
        # C++20 协程适配层（可选，默认 OFF）：单独一个 C++20 可执行文件。
        # 库本体仍是 C++17；coro.hpp 是 header-only，只在这个目标里以 C++20
        # 编译，因此默认构建完全不受影响。
        # -----------------------------------------------------------------
        if(NETMECH_COROUTINES)
            file(GLOB NETMECH_CORO_TEST_SOURCES CONFIGURE_DEPENDS
                 "${CMAKE_CURRENT_SOURCE_DIR}/test/coro/*.cpp")
            if(NETMECH_CORO_TEST_SOURCES)
                add_executable(netmech_coro_ut ${NETMECH_CORO_TEST_SOURCES})
                set_target_properties(netmech_coro_ut PROPERTIES
                    FOLDER "netmech/test"
                    CXX_STANDARD 20
                    CXX_STANDARD_REQUIRED ON
                    CXX_EXTENSIONS OFF)
                target_include_directories(netmech_coro_ut PRIVATE
                    "${CMAKE_CURRENT_SOURCE_DIR}/test")
                target_link_libraries(netmech_coro_ut PRIVATE netmech)
                add_test(NAME netmech_coro_ut COMMAND netmech_coro_ut)
                set_tests_properties(netmech_coro_ut PROPERTIES
                    TIMEOUT 120
                    WORKING_DIRECTORY "${NETMECH_OUTPUT_DIR}")
            endif()
        endif()
    endif()
endif()

# ---------------------------------------------------------------------------
# 6.5 性能基准（默认不构建）
# ---------------------------------------------------------------------------
#  用途：量化设计决策的性能影响（例如 strand 的有无）。
#  这些程序不是测试、不进 ctest；手动运行并对比输出。
#
#  用法：
#      bench_strand post plain
#      bench_strand post strand
#      bench_strand send plain
#      bench_strand send strand
# ---------------------------------------------------------------------------
if(NETMECH_BUILD_BENCH)
    file(GLOB NETMECH_BENCH_SOURCES CONFIGURE_DEPENDS
         "${CMAKE_CURRENT_SOURCE_DIR}/bench/*.cpp")
    foreach(src ${NETMECH_BENCH_SOURCES})
        get_filename_component(name ${src} NAME_WE)
        add_executable(${name} ${src})
        set_target_properties(${name} PROPERTIES FOLDER "netmech/bench")
        target_link_libraries(${name} PRIVATE netmech)
    endforeach()
    # 协程基准单独放 bench/coro/（C++20），不混进上面的 C++17 glob。
    if(NETMECH_COROUTINES)
        file(GLOB NETMECH_CORO_BENCH_SOURCES CONFIGURE_DEPENDS
             "${CMAKE_CURRENT_SOURCE_DIR}/bench/coro/*.cpp")
        foreach(src ${NETMECH_CORO_BENCH_SOURCES})
            get_filename_component(name ${src} NAME_WE)
            add_executable(${name} ${src})
            set_target_properties(${name} PROPERTIES
                FOLDER "netmech/bench"
                CXX_STANDARD 20
                CXX_STANDARD_REQUIRED ON
                CXX_EXTENSIONS OFF)
            target_link_libraries(${name} PRIVATE netmech)
        endforeach()
    endif()
endif()

# ---------------------------------------------------------------------------
# 7. 示例
#    * netmech_echo —— TCP echo server/client（演示 Mechanism/Endpoint）
#    * netmech_udp  —— UDP echo server/client（演示 Receiver/Session/Channel）
# ---------------------------------------------------------------------------
if(NETMECH_BUILD_EXAMPLES)
    if(EXISTS "${NETMECH_INCLUDE_DIR}/netmech/mechanism.hpp"
       AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/example/echo_main.cpp")
        add_executable(netmech_echo example/echo_main.cpp)
        set_target_properties(netmech_echo PROPERTIES FOLDER "netmech/example")
        target_link_libraries(netmech_echo PRIVATE netmech)
        # 示例会被使用者照着写 → 与库本体同一套严格告警
        target_compile_options(netmech_echo PRIVATE ${NETMECH_STRICT_WARNING_FLAGS})

    # 串口自检（Windows 的 com0com / Linux 的 pty 都能用）
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/example/serial_check.cpp")
        add_executable(serial_check example/serial_check.cpp)
        set_target_properties(serial_check PROPERTIES FOLDER "netmech/example")
        target_link_libraries(serial_check PRIVATE netmech)
        target_compile_options(serial_check PRIVATE ${NETMECH_STRICT_WARNING_FLAGS})
    endif()
    endif()

    if(EXISTS "${NETMECH_INCLUDE_DIR}/netmech/udp.hpp"
       AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/example/udp_echo_main.cpp")
        add_executable(netmech_udp example/udp_echo_main.cpp)
        set_target_properties(netmech_udp PROPERTIES FOLDER "netmech/example")
        target_link_libraries(netmech_udp PRIVATE netmech)
        target_compile_options(netmech_udp PRIVATE ${NETMECH_STRICT_WARNING_FLAGS})
    endif()
endif()

# ---------------------------------------------------------------------------
# 8. 安装与导出
# ---------------------------------------------------------------------------
#  装完之后使用者只需要：
#      find_package(netmech REQUIRED)
#      target_link_libraries(app PRIVATE netmech::netmech)
#  Asio（自带的那份）、Threads、ws2_32 都由导出的 target 带着走。
#
#  默认前缀：Linux -> /usr/local，Windows -> C:/Program Files/netmech
# ---------------------------------------------------------------------------
if(NOT NETMECH_IS_INTERFACE)
    # ★ RUNTIME / LIBRARY 两行不能省：SHARED 构建在 Windows 上的产物是
    #   `netmech.dll`（属于 RUNTIME），Linux 上是 `libnetmech.so`（属于 LIBRARY）。
    #   只写 ARCHIVE 的话，装出来的包里**没有 .dll/.so** —— 下游 find_package
    #   能配置、能编译，但一运行就 0xC0000135（找不到 netmech.dll）。
    #   （0.9.0 没暴露这个问题，因为当时只在 Windows 上装了静态库。）
    install(TARGETS netmech
            EXPORT netmechTargets
            ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
            LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
            RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
            PUBLIC_HEADER DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/netmech")
else()
    install(TARGETS netmech EXPORT netmechTargets)
    install(DIRECTORY "${NETMECH_INCLUDE_DIR}/netmech"
            DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
            FILES_MATCHING PATTERN "*.hpp")
endif()

# 编译选项载体是 PUBLIC 依赖，导出时会被引用到，必须一起进导出集
install(TARGETS netmech_compile_options EXPORT netmechTargets)

# 不安装 Asio：公共头不依赖它（见上面 target_include_directories 的说明）。
# 之前这里会把整份 asio 装到 include/netmech/thirdparty/asio，装出来的包
# 又多 2 万多个头文件 —— 那是"公共头引了 asio"时期的遗留。

install(EXPORT netmechTargets
        FILE netmechTargets.cmake
        NAMESPACE netmech::
        DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/netmech")

configure_package_config_file(cmake/netmechConfig.cmake.in
        "${CMAKE_CURRENT_BINARY_DIR}/netmechConfig.cmake"
        INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/netmech")

write_basic_package_version_file(
        "${CMAKE_CURRENT_BINARY_DIR}/netmechConfigVersion.cmake"
        VERSION ${PROJECT_VERSION}
        COMPATIBILITY SameMinorVersion)

install(FILES
        "${CMAKE_CURRENT_BINARY_DIR}/netmechConfig.cmake"
        "${CMAKE_CURRENT_BINARY_DIR}/netmechConfigVersion.cmake"
        DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/netmech")

install(FILES LICENSE AUTHORS.md
        DESTINATION "${CMAKE_INSTALL_DATADIR}/doc/netmech")

# ---------------------------------------------------------------------------
# 9. 配置摘要
# ---------------------------------------------------------------------------
message(STATUS "----------------------------------------------------------")
message(STATUS " netmech ${PROJECT_VERSION}")
message(STATUS "   C++ 标准      : ${CMAKE_CXX_STANDARD}")
message(STATUS "   构建类型      : ${CMAKE_BUILD_TYPE} ${CMAKE_CONFIGURATION_TYPES}")
message(STATUS "   NETMECH_BUILD_TESTS    : ${NETMECH_BUILD_TESTS}")
message(STATUS "   NETMECH_BUILD_EXAMPLES : ${NETMECH_BUILD_EXAMPLES}")
message(STATUS "   NETMECH_BUILD_BENCH    : ${NETMECH_BUILD_BENCH}")
message(STATUS "   NETMECH_TLS            : ${NETMECH_TLS}")
message(STATUS "   Asio 目录     : ${NETMECH_ASIO_INCLUDE_DIR}")
message(STATUS "   输出目录      : ${NETMECH_OUTPUT_DIR}")
message(STATUS "----------------------------------------------------------")
