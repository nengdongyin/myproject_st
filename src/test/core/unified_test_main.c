#include <stdio.h>
#include <string.h>
#define UNITY_OUTPUT_CHAR(a) putchar(a)
#include "unity.h"
#include "test_suite.h"

extern const test_suite_t _ts_param_manager;
extern const test_suite_t _ts_ymodem_common;
extern const test_suite_t _ts_ymodem_sender;
extern const test_suite_t _ts_ymodem_receiver;
extern const test_suite_t _ts_protocol_chain;
extern const test_suite_t _ts_imperx;
extern const test_suite_t _ts_camyu;
#ifdef PC_TEST_ENABLE_ISC_SUITE
extern const test_suite_t _ts_isc;
#endif
extern const test_suite_t _ts_vsc_lite;
extern const test_suite_t _ts_vsc_resolver;
extern const test_suite_t _ts_vfs_bdev;
extern const test_suite_t _ts_rawflash;
extern const test_suite_t _ts_vfs_core;
extern const test_suite_t _ts_vfs_format;
extern const test_suite_t _ts_mkv;
extern const test_suite_t _ts_file_transfer;
extern const test_suite_t _ts_shell_parse;

/* 套件注册清单 —— 唯一一处集中列全部套件的地方 (增删套件改这里) */
static void register_all_suites(void)
{
    test_suite_add(&_ts_param_manager);
    test_suite_add(&_ts_ymodem_common);
    test_suite_add(&_ts_ymodem_sender);
    test_suite_add(&_ts_ymodem_receiver);
    test_suite_add(&_ts_protocol_chain);
    test_suite_add(&_ts_imperx);
    test_suite_add(&_ts_camyu);
#ifdef PC_TEST_ENABLE_ISC_SUITE
    test_suite_add(&_ts_isc);
#endif
    test_suite_add(&_ts_vsc_lite);
    //test_suite_add(&_ts_vsc_resolver);

    test_suite_add(&_ts_vfs_bdev);
    test_suite_add(&_ts_rawflash);
    test_suite_add(&_ts_vfs_core);
    test_suite_add(&_ts_vfs_format);
    test_suite_add(&_ts_mkv);
    test_suite_add(&_ts_file_transfer);
    test_suite_add(&_ts_shell_parse);
}

static void print_suite_names(void)
{
    int n = test_suite_count();
    printf("已注册套件 (%d):\n", n);
    for (int i = 0; i < n; i++)
        printf("  %s\n", test_suite_name(i));
}

static void print_usage(const char *argv0)
{
    printf("用法: %s [选项]\n", argv0);
    printf("  (无参数)          依次运行全部套件, 打印汇总表\n");
    printf("  --suite <name>    只运行指定套件 (名字见 --list); ctest / VS Code 单套件调试用\n");
    printf("  --list            列出已注册套件名\n");
    printf("  --help            显示本帮助\n");
    printf("退出码: 0 全部通过; 1 有用例失败; 2 参数错误 (含未知套件名)\n");
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0); /* 无缓冲输出：便于在调试器之外运行/捕获结果 */
    printf("=== Test Suite Runner ===\n");

    register_all_suites();

    int failures = 0;

    if (argc <= 1) {
        failures = test_suite_run_all();
    } else if (strcmp(argv[1], "--list") == 0) {
        print_suite_names();
        return 0;
    } else if (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0) {
        print_usage(argv[0]);
        return 0;
    } else if (strcmp(argv[1], "--suite") == 0 && argc >= 3) {
        failures = test_suite_run_named(argv[2]);
        if (failures < 0) {
            printf("未知套件: %s\n", argv[2]);
            print_suite_names();
            return 2;
        }
    } else if (strncmp(argv[1], "--suite=", 8) == 0) {
        failures = test_suite_run_named(argv[1] + 8);
        if (failures < 0) {
            printf("未知套件: %s\n", argv[1] + 8);
            print_suite_names();
            return 2;
        }
    } else {
        print_usage(argv[0]);
        return 2;
    }

#ifdef PORT_OS_LIBC
    /* PC 测试 (PORT_OS_LIBC 由构建系统注入): 正常返回退出码, 供 CI/脚本判定 */
    return failures ? 1 : 0;
#else
    /* 嵌入式目标: main 永不返回 */
    (void)failures;
    while (1) {}
    return 0;
#endif
}
