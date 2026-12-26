#ifndef TEST_SUITE_H
#define TEST_SUITE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct test_suite {
    const char *name;
    void (*set_up)(void);
    void (*tear_down)(void);
    int  (*run)(void);
} test_suite_t;

extern const test_suite_t *g_active_suite;

#define TEST_SUITE_DEFINE(_name, _setup, _tdown, _runner)               \
    const test_suite_t _ts_##_name = {                                  \
        .name = #_name, .set_up = (_setup),                             \
        .tear_down = (_tdown), .run = (_runner)                         \
    }

void test_suite_add(const test_suite_t *suite);
int  test_suite_run_all(void);

/* ---- 按名选择套件 (PC 侧 --suite <name> 用; 供 ctest / VS Code 单套件调试) ---- */
int                test_suite_count(void);              /* 已注册套件数 */
const char        *test_suite_name(int idx);            /* 第 idx 个套件名, 越界返回 NULL */
const test_suite_t *test_suite_find(const char *name);  /* 按名查找, 找不到返回 NULL */

/* 运行指定套件; 返回失败用例数 (>0 即失败).
 * 找不到该名字时返回 -1 (调用方可据此打印可用套件列表并报错退出). */
int  test_suite_run_named(const char *name);

#ifdef __cplusplus
}
#endif
#endif
