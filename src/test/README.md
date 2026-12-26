# PC 单元 / 集成测试 —— CMake 构建与使用说明

本目录是产品源码树（`src/`）下的 PC 侧测试工程。**所有构建相关文件都放在 `test/` 内部**，
`app/ camera/ core/ lib/ platform/ protocols/` 的文件与目录结构一个字节都没有改动。

- 15 个测试套件 / 540 个用例，编进**一个**可执行文件 `pc_test_runner.exe`
- CTest 里登记 **15 条**（一套件一条，各自一个进程）
- VS Code 里 **2 条 task + 2 条 launch 配置**，靠下拉框选套件，不随套件增减而膨胀
- 仓库内**不写死任何工具链绝对路径**，全部靠环境变量 / PATH 解析

---

## 1. 环境准备（换机器只需设好一个环境变量）

需要：**gcc（MinGW-w64 / MSYS2 UCRT64 等均可）+ cmake + （可选）ninja + （调试用）gdb**。

把「含 `gcc.exe` 的那个 bin 目录」告诉构建系统，三选一（优先级从高到低）：

| 方式 | 做法 | 适用 |
| --- | --- | --- |
| **环境变量（推荐）** | 一次性设成 Windows 用户变量：<br>`setx PC_TEST_TOOLCHAIN_BIN C:\msys64\ucrt64\bin`<br>然后**重开终端 / 重开 VS Code** | `build.bat`、`tasks.json`、`launch.json`、CMake 全都认它 |
| 命令行显式指定 | `cmake -S test -B test/build -G Ninja -DCMAKE_C_COMPILER=<...>/gcc.exe` | 临时换编译器 |
| 直接在 MSYS2 终端里跑 | 打开 “MSYS2 UCRT64” 终端，`gcc/cmake/ninja` 已在 PATH | 不想设环境变量 |

> **为什么光给编译器路径还不够**：Windows 上 gcc 会另起 `cc1.exe` 并把同目录的 DLL 加载进来，
> 所以那个 `bin` 目录必须出现在 **PATH** 里。`build.bat` 与 `.vscode/tasks.json` 都会把
> `PC_TEST_TOOLCHAIN_BIN` 前置进 PATH；CMakeLists 只负责找到 gcc 的路径。
>
> 设变量时**不要带引号、不要在值后面留空格**（`set X=C:\a\b & cmd` 会把尾随空格算进值里，
> 症状是 `where gcc` 成功但 `cmake` 报「不是内部或外部命令」）。用 `setx` 或系统「环境变量」对话框最稳。

`build.bat` 的完整查找顺序（无需任何环境变量也能在老机器上跑）：

1. `PC_TEST_TOOLCHAIN_BIN`（若已定义）
2. PATH 上已有的 gcc（例如在 MSYS2 终端里）
3. `%MSYS2_ROOT%\ucrt64\bin`
4. `C:\msys64\ucrt64\bin`（MSYS2 默认安装位置，仅作为兜底）

四条都不成立时，脚本会打印怎么设置并 `exit /b 1`，不会假装成功。

> **改完环境变量必须重开 VS Code** —— VS Code 进程在启动时就定住了环境变量，
> 在已打开的窗口里重新 `setx` 是看不到的。

---

## 2. 快速开始

```bat
cd C:\Users\ynd\Desktop\work\src
test\build.bat          :: 配置 + 编译 → test\build\bin\pc_test_runner.exe
test\build.bat run      :: 配置 + 编译 + ctest 跑 15 条套件条目
test\build.bat clean    :: 删除 test\build
```

退出码已向外传递：`build.bat` 编译失败返回 1；`build.bat run` 把 ctest 的退出码原样返回
（有用例失败时为非 0），所以可以直接当 CI 门禁。

手工等价命令：

```
cmake -S test -B test/build -G Ninja
cmake --build test/build
ctest --test-dir test/build --output-on-failure
```

生成器：`build.bat` 优先 Ninja，没有则退 `MinGW Makefiles`。

## 3. 命令行

```bat
test\build\bin\pc_test_runner.exe                  :: 全部套件 + 汇总表（无参数 = 旧行为）
test\build\bin\pc_test_runner.exe --suite mkv      :: 只跑一个套件
test\build\bin\pc_test_runner.exe --suite=mkv      :: 同上，= 写法也接受
test\build\bin\pc_test_runner.exe --list           :: 列出已注册套件名
test\build\bin\pc_test_runner.exe --help           :: 用法
```

退出码：`0` 全部通过；`1` 有用例失败；`2` 参数错误（含未知套件名，此时会打印可用套件列表）。

---

## 4. 目标结构

```
pc_includes            INTERFACE  50 个头文件搜索路径 + -Wall + PORT_OS_LIBC=1（单一数据源）
pc_dut_core  (静态库)  platform/port/port_impl.c、param_manager、protocol_parser、
                       vfs(core/bdev/rawflash)、file_transfer、console、shell_parse
pc_dut_protocol        ymodem(common/sender/receiver/adapter)、imperx、camyu
pc_dut_camera          vsc_lite + vsc_lite 板级/模块 + ip 驱动(crop/binning/decimation/
                       decoder/histogram) + bridge(sensor_vsc/isc_bridge) + isc_core +
                       isc_sensor_imx477
pc_dut_lib             lib/mkv
pc_test_unity          test/core/unity（内置 Unity 2.6.3）
pc_test_harness        test/core/test_suite.c + 三个测试替身(mock_fal / mock_storage / mock_time)
pc_test_runner         unified_test_main.c + 25 个套件源文件 → build/bin/pc_test_runner.exe
```

设计要点：

- **按需链接**：被测代码拆成 4 个静态库，链接器只拉取被引用的目标文件。所以 `app/`、
  `platform/bsp/`、各存储后端（flashdb / iniparser / mkv 后端）、letter-shell、EasyLogger
  都不需要参与编译。
- **mock 单独成库**（`pc_test_harness`）。`mock_time.c` 提供 `system_get_time_ms()` 顶替
  时间源（PC 侧 `port_impl.c` 的 `PORT_OS_LIBC` 分支**不提供**这个函数，所以它必须由测试提供）；
  `mock_fal.c` / `mock_storage.c` 提供 `fal_*` 与块设备替身。
- **可执行文件静态链接**（`-static`），拿到 `pc_test_runner.exe` 后脱离工具链 PATH 也能直接跑。
- 默认 `CMAKE_BUILD_TYPE=Debug`（`-g`，无优化）；压测可 `-DCMAKE_BUILD_TYPE=Release`。

## 5. CTest 条目：一套件一条

`CMakeLists.txt` 里的 `PC_SUITE_NAMES` 展开成 15 条 `add_test`：

```
pc_tests_param_manager   pc_tests_ymodem_common   pc_tests_ymodem_sender
pc_tests_ymodem_receiver pc_tests_protocol_chain  pc_tests_imperx
pc_tests_camyu           pc_tests_vsc_lite        pc_tests_vfs_bdev
pc_tests_rawflash        pc_tests_vfs_core        pc_tests_vfs_format
pc_tests_mkv             pc_tests_file_transfer   pc_tests_shell_parse
```

- **还是同一个 exe**，只是 `add_test` 每次用 `--suite <name>` 单独启动一个进程 →
  崩溃隔离（某套件段错误/abort 只让那一条变红）与静态状态隔离都有了，代价是 15 次进程启动
  （共约 0.2 s）。
- 过滤单个套件：`ctest --test-dir test/build -R ymodem --output-on-failure`；
  按标签：`ctest --test-dir test/build -L protocol_chain`。
- 「全部套件 + 总表」没有登记成 ctest 条目 —— 否则同一个失败会被报两次，
  `failed out of N` 就不真实了。要跑就直接不带参数跑 `pc_test_runner.exe`。

## 6. VS Code 在线调试

把 **`test` 目录本身**作为工作区文件夹打开：`code C:\Users\ynd\Desktop\work\src\test`。
这样 `${workspaceFolder}` 就是 `test`，也不会在 `src/` 根下新增 `.vscode`。

| 文件 | 内容 |
| --- | --- |
| `.vscode/tasks.json` | **2 条** task：`pc_tests: build`（`group.build.isDefault`）/ `pc_tests: build + run`。两者都只是 `cmd /c build.bat [run]` —— 工具链查找只有 `build.bat` 一份实现 |
| `.vscode/launch.json` | **2 条**配置 + 1 个 `pickString` 输入：<br>`PC Tests: all suites`（无参数）/ `PC Tests: one suite`（下拉选套件 → `--suite <name>`） |
| `.vscode/c_cpp_properties.json` | IntelliSense 读 `build/compile_commands.json`（`CMAKE_EXPORT_COMPILE_COMMANDS`），不维护第二份 `-I` 列表 |

要点：

- **任务不直接调 `cmake`**，而是转给 `build.bat`：这样即使没设任何环境变量，
  `build.bat` 也会按第 1 节的兜底顺序找到工具链（MSYS2 默认安装位置也能走通）。
- `launch.json` 的 `miDebuggerPath` 用 **`${env:PC_TEST_TOOLCHAIN_BIN}/gdb.exe`**
  （仓库里不写死绝对路径）。所以**调试前请按第 1 节设好这个环境变量并重开 VS Code**；
  没设时断点调试会报找不到 gdb。
- 套件从 15 变成 30 也**不需要新增 task / 配置**，只在 `launch.json` 的
  `inputs[0].options` 里加名字。
- 断点可直接打在 `core/`、`protocols/` 产品代码里；二进制就是完整的那一个 exe，
  `--suite` 只决定调用哪个套件的 `run()`，别的套件断点自然不会命中。
- 装了 CMake Tools 扩展可以零配置：它自动枚举 ctest 条目，并在每条旁边给单条 Debug 按钮。

### 6.1 VS Code 里的常见报错

| 现象 | 原因 | 修法 |
| --- | --- | --- |
| 任务报 `cmake : 无法将“cmake”项识别为...` 或 `'cmake' 不是内部或外部命令` | 旧写法在任务里直接调 `cmake`，而 PATH 上没有；或 `PC_TEST_TOOLCHAIN_BIN` 未设 / 设了没重开 VS Code | 用现在的任务（转给 `build.bat`，自带兜底查找）；若仍失败按第 1 节`setx` 后**重开 VS Code** |
| F5 报找不到调试器 / 路径是 `/gdb.exe` | `${env:PC_TEST_TOOLCHAIN_BIN}` 对 VS Code 不可见（变量还没设，或 VS Code 在设变量之前就启动了） | 设环境变量 + 重开 VS Code；或临时把 `miDebuggerPath` 改成你的 `gdb.exe` 全路径 |
| 任务输出里 `PC_TEST_TOOLCHAIN_BIN` 明明设了却找不到 `cmake` | 值里带了尾随空格或引号 | 用 `setx` 或在系统「环境变量」对话框里设，不要在 cmd 里 `set X=Y & ...` |
| 下拉框里没有新套件 | 漏了 `launch.json` 的 `options` | 见第 7 节第 5 步 |

---

## 7. 新增一个测试套件（详细步骤）

### 7.1 五步总览

| 步骤 | 文件 | 改什么 | 漏了会怎样 |
| --- | --- | --- | --- |
| 1 | `test/core/<模块>/test_<名字>.c`（新文件） | 写用例 + `TEST_SUITE_DEFINE(...)` | —— |
| 2 | `CMakeLists.txt` → `PC_TEST_SUITE_SOURCES` | 加一行相对 `test/` 的路径 | 编译没进文件，第 3 步链接报 `undefined reference to _ts_<name>` |
| 3 | `core/unified_test_main.c` | 加 `extern` 声明 + `register_all_suites()` 里 `test_suite_add(&_ts_<name>);` | `--list` 里没有它；ctest 报「未知套件」退出码 2 |
| 4 | `CMakeLists.txt` → `PC_SUITE_NAMES` | 加套件名 | ctest 里没有 `pc_tests_<name>` 这一条 |
| 5 | `.vscode/launch.json` → `inputs[0].options` | 加套件名 | VS Code 下拉框里选不到它 |

**四处名字必须逐字一致**：`TEST_SUITE_DEFINE` 第 1 个参数、`PC_SUITE_NAMES`、
`register_all_suites()` 里的符号、`launch.json` 的 options。

下面用一个可跑通的最小例子 `demo` 走一遍（示例代码已实测编译通过、2 个用例全绿）。

### 7.2 第 1 步：写测试文件

新建 `test/core/demo/test_demo.c`：

```c
/**
 * @file test_demo.c
 * @brief 最小示例套件: 演示新增一个套件要写的全部内容
 */
#include <string.h>
#include "unity.h"
#include "test_suite.h"

/* ================================================================
 *  每个用例前后各调一次
 *  —— 由 TEST_SUITE_DEFINE 的第 2/3 个参数传进来。
 *  ⚠ 不要在本文件里定义 setUp() / tearDown(): 这两个名字被
 *    core/test_suite.c 占用了 (Unity 每次测试都会无条件调用它们),
 *    自己再定义会链接报 duplicate symbol。
 * ================================================================ */
static int s_setup_calls;

static void demo_setup(void)
{
    s_setup_calls++;
}

static void demo_teardown(void)
{
    /* 释放本套件用到的资源; 没有就留空 */
}

/* ================================================================
 *  用例: 一个函数一个用例, 用 Unity 断言
 * ================================================================ */
static void test_demo_arithmetic(void)
{
    TEST_ASSERT_EQUAL_INT(4, 2 + 2);
}

static void test_demo_setup_ran(void)
{
    TEST_ASSERT_GREATER_THAN_INT(0, s_setup_calls);
}

/* ================================================================
 *  Runner 清单: 新增用例就在下面多加一行 RUN_TEST()
 *  两端必须是 UNITY_BEGIN() / UNITY_END(), 返回值是失败用例数。
 * ================================================================ */
static int demo_run_all_tests(void)
{
    UNITY_BEGIN();

    RUN_TEST(test_demo_arithmetic);
    RUN_TEST(test_demo_setup_ran);

    return UNITY_END();
}

/* ================================================================
 *  注册: 第一个参数 demo 就是 --suite demo / pc_tests_demo 里的名字
 * ================================================================ */
TEST_SUITE_DEFINE(demo, demo_setup, demo_teardown, demo_run_all_tests);
```

说明：

- 没有 setup/teardown 需求时传 `NULL`，例如现有套件
  `TEST_SUITE_DEFINE(shell_parse, NULL, NULL, shell_parse_run_all_tests);`
- 用例函数可以是 `static`（`RUN_TEST` 只在同一 TU 内引用它），现有套件里两种写法都有。
- 需要访问被测模块的内部结构时（比如 `vfs_private.h`），照现有套件的做法直接 `#include`，
  头文件路径已经在 `PC_INCLUDE_DIRS` 里。

### 7.3 第 2 步：让 CMake 编到它

`test/CMakeLists.txt` → `PC_TEST_SUITE_SOURCES`（第 304 行起）里，按目录分组加一行：

```cmake
    # ---- core/demo ----
    core/demo/test_demo.c
```

路径**相对 `test/`**（脚本内部统一 `PREPEND "${PC_TEST_ROOT}/"`，不要写绝对路径）。

### 7.4 第 3 步：注册进 runner

`test/core/unified_test_main.c`，两处：

```c
/* ① 文件顶部 extern 声明区, 挨着现有的写 */
extern const test_suite_t _ts_demo;
```

```c
/* ② register_all_suites() 里, 决定"全部套件"的执行顺序, 建议 append 在最后 */
    test_suite_add(&_ts_demo);
```

### 7.5 第 4 步：登记 ctest 条目

`test/CMakeLists.txt` → `PC_SUITE_NAMES`（第 397 行起）加一行：

```cmake
    demo
```

`foreach` 会据此自动生成 `pc_tests_demo` 这条 ctest。

### 7.6 第 5 步：加到 VS Code 下拉框

`test/.vscode/launch.json` → `inputs[0].options` 加一行 `"demo"`。

### 7.7 验证清单

```bat
:: ① 重新配置 + 编译（新增套件必然要重新 configure, 因为改了 CMakeLists）
test\build.bat

:: ② runner 认到它了
test\build\bin\pc_test_runner.exe --list
::   期望: 已注册套件 (16):  ...  demo

:: ③ 单套件能跑通
test\build\bin\pc_test_runner.exe --suite demo
::   期望: 2 Tests 0 Failures / OK / demo 2 passed 0 failed [ OK ]

:: ④ ctest 多了一条
ctest --test-dir test/build -N -R demo
::   期望: Total Tests: 1  →  Test #16: pc_tests_demo
```

⑤ VS Code 里 F5 → `PC Tests: one suite` → 下拉框出现 `demo`。

### 7.8 常见坑与对应现象

| 现象 | 原因 | 修法 |
| --- | --- | --- |
| 链接报 `undefined reference to '_ts_demo'` | 第 2 步漏了 | 把文件加进 `PC_TEST_SUITE_SOURCES` |
| `--suite demo` 报 `未知套件: demo`，退出码 2 | 第 3 步漏了，或名字拼写不一致 | 补 `extern` + `test_suite_add()`；核对名字 |
| ctest 里压根没有 `pc_tests_demo` | 第 4 步漏了 | 加进 `PC_SUITE_NAMES` 后 **重新 configure** |
| VS Code 下拉框里没有 `demo`，但命令行能跑 | 第 5 步漏了 | 加进 `launch.json` 的 `options` |
| 链接报 duplicate symbol `setUp` / `tearDown` | 测试文件里自己定义了这两个函数 | 改名成 `xxx_setup` / `xxx_teardown`，通过 `TEST_SUITE_DEFINE` 第 2/3 个参数传 |
| 链接报 `undefined reference to foo_init`（被测函数） | 用到的产品 `.c` 还没进构建 | 加进对应 `PC_DUT_*_SOURCES`（核心/协议/相机/库四个库之一） |
| 编译报 `xxx.h: No such file or directory` | 新的头文件目录没进搜索路径 | 加进 `PC_INCLUDE_DIRS`（不存在的目录会被自动跳过，不会报错） |
| 编译报 `undefined reference to system_get_time_ms` | PC 侧时间源只有 `mock_time.c` 提供 | 别自己再定义；确认 `pc_test_harness` 被链接（默认已链） |
| 套件在 ctest 里超时（默认 120 s） | 死循环或等真实时钟 | 用 `mock_time_ms` 控制时间；确需放宽改 `set_tests_properties` 的 `TIMEOUT` |

### 7.9 需要自己写测试替身（mock）时

- 替身放 `test/.../mocks/` 下，加进 `pc_test_harness` 的 `PC_TEST_HARNESS_SOURCES`
  （`CMakeLists.txt` 第 290 行附近）。现有三个：`mock_fal.c`（`fal_*`）、
  `mock_storage.c`（块设备）、`mock_time.c`（`system_get_time_ms`）。
- ⚠ 整个 exe 里同名符号只有一份 —— 替身定义的名字不能与现有替身/产品实现重复，
  否则链接报 duplicate symbol。PC 侧由测试提供实现的符号目前只有
  `system_get_time_ms` 和 `fal_*` 那一组。
- 替身的复位函数（如 `mock_storage_reset()`）要在本套件的 setup 或每个用例开头调用，
  因为同一进程内联跑时状态是累积的。

### 7.10 需要新的被测代码时

- 加进 `PC_DUT_CORE_SOURCES` / `PC_DUT_PROTOCOL_SOURCES` / `PC_DUT_CAMERA_SOURCES` /
  `PC_DUT_LIB_SOURCES` 之一（相对仓库根 `src/` 的路径，与现有条目写法一致）。
- 不需要为新库写链接命令：`pc_test_runner` 已经链接了全部四个被测库 + harness + unity，
  静态库按需拉取，没引用到的目标文件不会进链接、也不会引发多余的依赖。
- 产品配置宏（日志后端、shell 后端、参数存储后端）默认就是"全关"，通常不用动。

---

## 8. 可选开关

| CMake 选项 | 默认 | 说明 |
| --- | --- | --- |
| `PC_TEST_ENABLE_RESOLVER_SUITE` | `OFF` | VSC 完整版解析器套件。需要 `gen/vsc/vsc_system_init.c` 等生成代码（由 `tools/vsc_prop_gen.py` 从 schema 生成），当前源码树没有 |
| `PC_TEST_ENABLE_ISC_SUITE` | `OFF` | ISC 套件。需要 `test/camera/isc/*` 测试文件，当前源码树没有（`unified_test_main.c` 里 `_ts_isc` 已加条件编译守卫） |
| `PC_TEST_PREINCLUDE_CONFIG` | 空 | 对应固件的 `-include config.h` 强制预包含机制，填一个工程配置头路径即可全局注入 |

外加环境变量 `PC_TEST_TOOLCHAIN_BIN`（见第 1 节）。

> 当前源码树没有 `config.h`（它属于产品工程层，在 `myproject/` 里），因此本构建**不预包含**任何配置头。
> 三个后端选择宏（`PARAM_FLASHDB_ENABLE` / `PARAM_INIPARSER_ENABLE` / `PARAM_MKV_ENABLE`）默认全 0，
> 正符合"参数测试走 mock 存储"的意图；日志（`LOG_BACKEND_EASYLOGGER=0`）与 shell
> （`SHELL_BACKEND_LETTER=0` → 自动置 `SHELL_BACKEND_NONE`）也自动退化为空宏，无需 `-D`。

## 9. 本次实测结果（MSYS2 UCRT64 gcc 15.2.0 / CMake 4.1.0 / Ninja）

```
pc_test_runner.exe               TOTAL  537 passed   3 failed   (退出码 1)
ctest --test-dir test/build      87% tests passed, 2 tests failed out of 15
                                 └─ pc_tests_protocol_chain (Failed)
                                 └─ pc_tests_vsc_lite (Failed)
```

ctest 的 2 条 ≈ 全部套件里的 3 个失败用例（protocol_chain 2 个 + vsc_lite 1 个）；
数字不同只是粒度不同（ctest 计「套件」，runner 计「用例」）。

> ymodem 三套件已全绿：`ymodem_common` 12 / `ymodem_sender` 51 / `ymodem_receiver` 74。
> 其中 25 个用例是 `test_regression_*`（多文件帧号、第二个 EOT 重应答、重传信息帧 ACK+C、
> FINISHING 非 EOT 错误计数、CAN 不回 ACK、文件信息格式非法、buffer 溢出保护、
> FILE_INFO 事件字段生效、data_len 清零/截断、data_seq 对齐、ABORTED 重启、
> parse 返回码、信息帧大小串定界、ESTABLISHING 非预期帧回 NAK、FINISHED 超时重发 ACK+C 等）。

这 3 个失败属于**测试期望与当前实现不一致**，与构建方案无关：

| 套件 | 用例 | 现象 / 初步定位 |
| --- | --- | --- |
| `protocol_chain` | `test_chain_timeout_poll_locked_triggers_and_unlocks` | `protocol_parser_check_timeout_poll()` 在 `parser->ops->poll != NULL` 时提前 return，基础超时逻辑被跳过 |
| `protocol_chain` | `test_chain_timeout_poll_unlocked_checks_all` | 同上（mock 解析器 `.poll = mock_poll_timeout`） |
| `vsc_lite` | `test_intent_exceeds_sensor` | 期望裁剪到 4056×3040，实际返回 0，`vsc_lite_try_fmt` 协商失败待查 |

编译告警集中在被编译的产品/测试源码自身（不影响构建通过）：
`camera/modules/vsc_lite/vsc_lite_control.c` 未使用 `s_map`、
`camera/drivers/sensors/isc_sensor_imx477.c` 结构体初始化元素过多（`-Wall`）、
`test/camera/vsc/test_vsc_lite.c` 大量 `rc` 未使用。

## 10. 与旧 `myproject/test_build/build.rsp` 的差异

旧的响应文件是「一份 `-I` 列表 + 一长串 `.c` 文件」，这里改为 CMake 等价物并修正了漂移：

- 路径适配当前源码树：`core/vfs/vfs_core.c` → `core/vfs/src/vfs_core.c`、
  `core/vfs/rawflash/*` → `core/vfs/filesystems/rawflash/*` 等。
- 补上新增的 TU：`param_boot.c`、`param_service.c`、`param_dump.c`、`imperx_cmd_map.c`、
  `isc_bridge.c`、`isc_sensor_imx477.c`、`decimation_{driver,vsc}.c` 等。
- 去掉当前树中不存在的东西：`gen/vsc/*.c`、`test/camera/isc/*`、`-include config.h`。
