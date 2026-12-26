# =============================================================================
# PC 单元/集成测试 —— 统一 CMake 构建
#
# 位置约定: 本文件位于 <repo>/test/ , <repo> = 本文件的上级目录 (即 src/ 的兄弟,
#           实际就是被测试的产品源码根)。**不向 test/ 之外写任何文件**:
#           产品源码目录 (app/ camera/ core/ lib/ platform/ protocols/) 结构零改动。
#
# 用法 (MSYS2 UCRT64 工具链, 见同目录 build.bat / README.md):
#   build.bat                                            # 配置 + 编译
#   build.bat run                                        # 配置 + 编译 + 跑全部套件
#
# 等价的手工命令 (先保证 gcc / cmake / ninja 可以被找到, 见下方“工具链”段):
#   cmake -S test -B test/build -G Ninja                # 配置
#   cmake --build test/build                            # 编译
#   ctest --test-dir test/build --output-on-failure     # 运行
#
# 结构:
#   pc_includes     INTERFACE 头文件搜索路径 (单一数据源)
#   pc_dut_*        被测产品代码 (core / protocols / camera / lib), 静态库
#   pc_test_unity   Unity 框架
#   pc_test_harness 测试替身 (mock) + 套件注册框架 (test_suite.c)
#   pc_test_runner  唯一测试可执行文件 (unified_test_main.c)
# =============================================================================

cmake_minimum_required(VERSION 3.20)

# -----------------------------------------------------------------------------
# 工具链: 本文件**不写死任何绝对路径** (换机器/换路径拷过去就能用)
#
# 编译器查找顺序:
#   1. 命令行 -DCMAKE_C_COMPILER=...  或环境变量 CC (CMake 自带约定)
#   2. 环境变量 PC_TEST_TOOLCHAIN_BIN 指定的目录下的 gcc
#   3. 当前 PATH 上的 gcc
#
# 注意: gcc 在 Windows 上调用 cc1.exe 时仍需其同目录 DLL, 所以光给编译器路径
# 不够, PATH 里得有那个 bin 目录 —— build.bat 与 .vscode/tasks.json 会做这件事,
# 手工配置时请确保在 “MSYS2 UCRT64” 终端里, 或已把目录加进 PATH。
# -----------------------------------------------------------------------------
if(NOT DEFINED CMAKE_C_COMPILER AND NOT DEFINED ENV{CC})
    if(DEFINED ENV{PC_TEST_TOOLCHAIN_BIN})
        find_program(PC_TEST_GCC NAMES gcc gcc.exe
                     PATHS "$ENV{PC_TEST_TOOLCHAIN_BIN}" NO_DEFAULT_PATH)
    else()
        find_program(PC_TEST_GCC NAMES gcc gcc.exe)
    endif()

    if(PC_TEST_GCC)
        set(CMAKE_C_COMPILER "${PC_TEST_GCC}" CACHE FILEPATH "PC 测试用 C 编译器")
    endif()
endif()

project(pc_tests LANGUAGES C)

# -----------------------------------------------------------------------------
# 路径约定
# -----------------------------------------------------------------------------
set(PC_TEST_ROOT "${CMAKE_CURRENT_SOURCE_DIR}")           # <repo>/test
get_filename_component(PC_ROOT "${PC_TEST_ROOT}" DIRECTORY)  # <repo>

# -----------------------------------------------------------------------------
# 选项
# -----------------------------------------------------------------------------
option(PC_TEST_ENABLE_RESOLVER_SUITE
       "编译 VSC 完整版解析器套件 (需要 gen/vsc 生成代码)" OFF)
option(PC_TEST_ENABLE_ISC_SUITE
       "编译 ISC 套件 (需要 test/camera/isc 测试文件)" OFF)
set(PC_TEST_PREINCLUDE_CONFIG "" CACHE FILEPATH
    "可选: 强制预包含的工程配置头 (对应固件的 -include config.h), 留空则不预包含")

# -----------------------------------------------------------------------------
# 全局编译参数
# -----------------------------------------------------------------------------
set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

# 单配置生成器 (MinGW Makefiles / Ninja) 下默认不带构建类型, 固定为调试友好档
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "" FORCE)
endif()

# 生成 compile_commands.json → 供 test/.vscode/c_cpp_properties.json 的 IntelliSense 直接读,
# 避免在 c_cpp_properties.json 里再拄一份 -I 列表 (两份必然漂移)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(PC_TEST_WARN_FLAGS -Wall)

# -----------------------------------------------------------------------------
# 头文件搜索路径 (单一数据源; 不存在的目录自动跳过)
#
# 全部相对 <repo>, 与旧 build.rsp 的 -I 列表一一对应 (仅去掉 gen/vsc 与
# test/camera/isc —— 那两个依赖在当前源码树下不存在)。
# -----------------------------------------------------------------------------
set(PC_INCLUDE_DIRS
    # ---- 顶层 ----
    .
    # ---- 平台移植层 ----
    platform
    platform/port
    # ---- core ----
    core/console
    core/log
    core/file_transfer
    core/shell
    core/protocol_parser
    core/param_manager/config
    core/param_manager/core
    core/param_manager/storage
    core/vfs                 # 供 "filesystems/rawflash/rawflash.h" 这类包含
    core/vfs/include
    core/vfs/src             # 供测试用 vfs_private.h
    core/vfs/bdev
    core/vfs/filesystems/rawflash
    # ---- protocols ----
    protocols/ymodem/src
    protocols/ymodem/adapter
    protocols/imperx
    protocols/camyu
    # ---- camera ----
    camera/board
    camera/core/isc/core
    camera/core/isc/port
    camera/core/vsc
    camera/core/vsc_lite
    camera/modules/vsc_lite
    camera/drivers/ip/crop
    camera/drivers/ip/binning
    camera/drivers/ip/decimation
    camera/drivers/ip/decoder
    camera/drivers/ip/histogram
    camera/drivers/bridge
    camera/drivers/sensors
    # ---- lib (仅头文件) ----
    lib/mkv
    lib/flashdb/port/fal/inc
    lib/flashdb/config
    lib/flashdb/inc
    # ---- test ----
    test/core
    test/core/unity
    test/core/param_manager
    test/core/protocol_chain
    test/core/file_transfer
    test/core/shell
    test/core/vfs
    test/core/mkv
    test/camera/vsc
    test/protocols/ymodem/unit
    test/protocols/ymodem/mocks
    test/protocols/imperx
    test/protocols/camyu
)

set(_pc_inc_valid "")
foreach(_d IN LISTS PC_INCLUDE_DIRS)
    if(IS_DIRECTORY "${PC_ROOT}/${_d}")
        list(APPEND _pc_inc_valid "${PC_ROOT}/${_d}")
    endif()
endforeach()

add_library(pc_includes INTERFACE)
target_include_directories(pc_includes INTERFACE ${_pc_inc_valid})
target_compile_options(pc_includes INTERFACE ${PC_TEST_WARN_FLAGS})

# 宏定义: PC 侧无 RTOS, 走 libc 端口 (与固件 config.h 的 ARM/FreeRTOS 侧相对)
target_compile_definitions(pc_includes INTERFACE PORT_OS_LIBC=1)

if(PC_TEST_PREINCLUDE_CONFIG)
    target_compile_options(pc_includes INTERFACE
        -include "${PC_TEST_PREINCLUDE_CONFIG}")
endif()

# 套件开关下传到源码 (仅 unified_test_main.c 用)
if(PC_TEST_ENABLE_ISC_SUITE)
    target_compile_definitions(pc_includes INTERFACE PC_TEST_ENABLE_ISC_SUITE=1)
endif()

# =============================================================================
# 被测产品代码 (DUT)
#
# 只编译 PC 套件真正用到的 TU —— 静态库按需拉取, 未被引用的目标文件不会
# 进链接, 因此不需要把 app/ 、bsp/ 、各存储后端全部拖进来。
# =============================================================================

# ---- core: 平台端口 / 参数管理 / 协议链 / VFS / 文件传输 / 控制台 / shell 解析 ----
set(PC_DUT_CORE_SOURCES
    platform/port/port_impl.c

    core/param_manager/core/param_manager.c
    core/param_manager/core/app_param_manager.c
    core/param_manager/core/ip_param_manager.c
    core/param_manager/core/param_data_ops.c
    core/param_manager/core/param_boot.c
    core/param_manager/core/param_service.c
    core/param_manager/core/param_dump.c

    core/protocol_parser/protocol_parser.c
    core/protocol_parser/protocol_chain.c

    core/vfs/src/vfs_core.c
    core/vfs/src/vfs_bdev.c
    core/vfs/filesystems/rawflash/rawflash.c
    core/vfs/filesystems/rawflash/vfs_rawflash.c

    core/file_transfer/file_transfer.c
    core/file_transfer/file_transfer_param.c

    core/console/console_mode.c
    core/shell/shell_parse.c
)

# ---- protocols: ymodem / imperx / camyu ----
set(PC_DUT_PROTOCOL_SOURCES
    protocols/ymodem/src/ymodem_common.c
    protocols/ymodem/src/ymodem_sender.c
    protocols/ymodem/src/ymodem_receiver.c
    protocols/ymodem/adapter/protocol_parser_ymodem.c

    protocols/imperx/protocol_parser_imperx.c
    protocols/imperx/imperx_cmd_map.c

    protocols/camyu/protocol_parser_camyu.c
)

# ---- camera: VSC-Lite (轻量属性系统) + IP 驱动 ----
set(PC_DUT_CAMERA_SOURCES
    camera/core/vsc_lite/vsc_lite.c
    camera/board/vsc_lite_board_default.c
    camera/modules/vsc_lite/vsc_lite_control.c

    camera/drivers/ip/crop/crop_driver.c
    camera/drivers/ip/crop/crop_vsc.c
    camera/drivers/ip/binning/binning_driver.c
    camera/drivers/ip/binning/binning_vsc.c
    camera/drivers/ip/decimation/decimation_driver.c
    camera/drivers/ip/decimation/decimation_vsc.c
    camera/drivers/ip/decoder/decoder_driver.c
    camera/drivers/ip/decoder/decoder_vsc.c
    camera/drivers/ip/histogram/histogram_driver.c
    camera/drivers/ip/histogram/histogram_vsc.c

    camera/drivers/bridge/sensor_vsc.c
    camera/drivers/bridge/sensor_imx296_vsc.c
    camera/drivers/bridge/isc_bridge.c
    camera/core/isc/core/isc_core.c
    camera/drivers/sensors/isc_sensor_imx477.c
)

if(PC_TEST_ENABLE_RESOLVER_SUITE)
    list(APPEND PC_DUT_CAMERA_SOURCES
        camera/core/vsc/vsc_resolver.c
        camera/core/vsc/vsc_feature.c
        camera/core/vsc/vsc_loader.c
        camera/core/vsc/vsc_driver_registry.c
    )
endif()

# ---- lib: mkv 键值表 ----
set(PC_DUT_LIB_SOURCES
    lib/mkv/mkv.c
)

# 上面的源列表写成相对 <repo> 的路径 (便于阅读/对照源码树), 这里统一补全为绝对路径
foreach(_v IN ITEMS PC_DUT_CORE_SOURCES PC_DUT_PROTOCOL_SOURCES
                       PC_DUT_CAMERA_SOURCES PC_DUT_LIB_SOURCES)
    list(TRANSFORM ${_v} PREPEND "${PC_ROOT}/")
endforeach()

function(pc_add_dut_library _name _sources)
    add_library(${_name} STATIC ${_sources})
    target_link_libraries(${_name} PUBLIC pc_includes)
endfunction()

pc_add_dut_library(pc_dut_core     "${PC_DUT_CORE_SOURCES}")
pc_add_dut_library(pc_dut_protocol "${PC_DUT_PROTOCOL_SOURCES}")
pc_add_dut_library(pc_dut_camera   "${PC_DUT_CAMERA_SOURCES}")
pc_add_dut_library(pc_dut_lib      "${PC_DUT_LIB_SOURCES}")

# =============================================================================
# 测试框架
# =============================================================================

# ---- Unity (随源码内置的第三方测试框架) ----
add_library(pc_test_unity STATIC
    "${PC_TEST_ROOT}/core/unity/unity.c"
)
target_link_libraries(pc_test_unity PUBLIC pc_includes)

# ---- 套件注册/汇总框架 + 各套件的测试替身 (mock) ----
set(PC_TEST_HARNESS_SOURCES
    core/test_suite.c

    core/mkv/mock_fal.c          # fal_* 替身, 供 test_mkv
    core/vfs/mock_storage.c      # 块设备替身, 供 vfs / rawflash 套件
    protocols/ymodem/mocks/mock_time.c  # 时间源替身, 供 ymodem 套件
)
add_library(pc_test_harness STATIC ${PC_TEST_HARNESS_SOURCES})
target_link_libraries(pc_test_harness PUBLIC pc_includes)

# =============================================================================
# 测试套件源码
# =============================================================================

set(PC_TEST_SUITE_SOURCES
    # ---- core/param_manager ----
    core/param_manager/test_main.c
    core/param_manager/test_common.c
    core/param_manager/test_read_write.c
    core/param_manager/test_boundary.c
    core/param_manager/test_init_order.c
    core/param_manager/test_error_handling.c
    core/param_manager/test_load_save.c
    core/param_manager/test_flush.c
    core/param_manager/test_reset.c
    core/param_manager/test_other.c
    core/param_manager/test_multi_bank.c

    # ---- core/protocol_chain ----
    core/protocol_chain/test_chain.c

    # ---- core/file_transfer ----
    core/file_transfer/test_ft.c

    # ---- core/shell ----
    core/shell/test_shell_parse.c

    # ---- core/vfs ----
    core/vfs/test_vfs_bdev.c
    core/vfs/test_rawflash.c
    core/vfs/test_vfs_core.c
    core/vfs/test_vfs_format.c

    # ---- core/mkv ----
    core/mkv/test_mkv.c

    # ---- protocols ----
    protocols/ymodem/unit/test_common.c
    protocols/ymodem/unit/test_sender.c
    protocols/ymodem/unit/test_receiver.c
    protocols/imperx/test_imperx.c
    protocols/camyu/test_camyu.c

    # ---- camera/vsc (VSC-Lite) ----
    camera/vsc/test_vsc_lite.c
)

if(PC_TEST_ENABLE_RESOLVER_SUITE)
    list(APPEND PC_TEST_SUITE_SOURCES camera/vsc/test_vsc_resolver.c)
endif()

# 套件源码同样相对 <repo>/test , 统一补全 (内部已带 test/ 前缀)
list(TRANSFORM PC_TEST_SUITE_SOURCES PREPEND "${PC_TEST_ROOT}/")
list(TRANSFORM PC_TEST_HARNESS_SOURCES PREPEND "${PC_TEST_ROOT}/")

# =============================================================================
# 唯一测试可执行文件
# =============================================================================
add_executable(pc_test_runner
    "${PC_TEST_ROOT}/core/unified_test_main.c"
    ${PC_TEST_SUITE_SOURCES}
)

target_link_libraries(pc_test_runner PRIVATE
    pc_test_harness
    pc_test_unity
    pc_dut_core
    pc_dut_protocol
    pc_dut_camera
    pc_dut_lib
    pc_includes
)

# MinGW: 静态链接 libgcc/libwinpthread, 让测试可执行文件脱离工具链 bin 目录的 PATH 也能跑
if(MINGW)
    target_link_options(pc_test_runner PRIVATE -static)
endif()

set_target_properties(pc_test_runner PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_BINARY_DIR}/bin"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/bin"
)

# =============================================================================
# CTest 注册
#
# 每条 add_test 就是一次独立进程调用: 一个套件崩溃 (段错误/abort) 只让那一条
# 变红, 不会影响其余套件, 静态状态也不会串到下一条。
# 套件名单必须与 TEST_SUITE_DEFINE(_name, ...) 里的 _name 逐字一致。
#
# 注: "全部套件 + 总表" 这个用法仍然保留 —— 直接不带参数跑 pc_test_runner.exe
#     (build.bat 就这么跑)。它没有登记成 ctest 条目, 否则同一个失败会被报两次,
#     ctest 的"failed out of N"就不真实了。
# =============================================================================
enable_testing()

set(PC_SUITE_NAMES
    param_manager
    ymodem_common
    ymodem_sender
    ymodem_receiver
    protocol_chain
    imperx
    camyu
    vsc_lite
    vfs_bdev
    rawflash
    vfs_core
    vfs_format
    mkv
    file_transfer
    shell_parse
)

foreach(_s IN LISTS PC_SUITE_NAMES)
    add_test(NAME pc_tests_${_s} COMMAND pc_test_runner --suite ${_s})
    set_tests_properties(pc_tests_${_s} PROPERTIES
        TIMEOUT 120
        LABELS "pc;${_s}")
endforeach()

list(LENGTH PC_SUITE_NAMES PC_SUITE_COUNT)
message(STATUS "CTest 条目          : ${PC_SUITE_COUNT} 条 (每套件一条独立进程)")

message(STATUS "PC 测试源码根      : ${PC_ROOT}")
message(STATUS "C 编译器           : ${CMAKE_C_COMPILER}")
message(STATUS "VSC 完整版套件     : ${PC_TEST_ENABLE_RESOLVER_SUITE}")
message(STATUS "ISC 套件           : ${PC_TEST_ENABLE_ISC_SUITE}")
