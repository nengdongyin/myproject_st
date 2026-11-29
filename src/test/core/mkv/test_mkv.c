/**
 * @file test_mkv.c
 * @brief mkv 极简 KV 库原生单测 — 重点回归 GC 数据丢失缺陷
 *
 * 通过 RAM-backed mock FAL 驱动 mkv 真实逻辑 (非 mock storage)。
 * 覆盖:
 *   - set/get/del 基础往返
 *   - #1 回归: >502B 的 value 在 GC 后必须完整读回
 *   - #2 回归: >256 个 distinct id 在 GC 后必须全部读回
 *   - 最小 sector (256B) 上反复 GC 的边界健壮性 (probe_erased 边界钳制)
 */

#include "unity.h"
#include "test_suite.h"
#include "mkv.h"
#include "mock_fal.h"
#include <string.h>

/* ── 每个用例独立复位 (默认 4KB×2 sector; 单用例可覆盖) ── */
void mkv_setup(void)    { mock_fal_reset(4096, 4096 * 2); }
void mkv_teardown(void) {}

/* ═════════════════════════════ 基础往返 ═══════════════ */

static void test_roundtrip_basic(void)
{
    mkv_t kv;
    TEST_ASSERT_EQUAL_INT(0, mkv_init(&kv, MOCK_PART_NAME));

    uint8_t in[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    uint8_t out[16] = {0};
    TEST_ASSERT_EQUAL_INT(0, mkv_set(&kv, 0xABCDu, in, sizeof(in)));
    TEST_ASSERT_EQUAL_INT(16, mkv_get(&kv, 0xABCDu, out, sizeof(out)));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(in, out, 16);

    /* 不存在的 id → 0 */
    TEST_ASSERT_EQUAL_INT(0, mkv_get(&kv, 0xFFFFu, out, sizeof(out)));

    /* 删除后再读 → 0 */
    TEST_ASSERT_EQUAL_INT(0, mkv_del(&kv, 0xABCDu));
    TEST_ASSERT_EQUAL_INT(0, mkv_get(&kv, 0xABCDu, out, sizeof(out)));
}

/* ═════════════════════════ #1 回归: 大 value GC 不丢 ══════════════ */

static void test_gc_preserves_large_value(void)
{
    mkv_t kv;
    TEST_ASSERT_EQUAL_INT(0, mkv_init(&kv, MOCK_PART_NAME));

    /* 600B blob —— 旧实现 GC 的 512B 缓冲会静默丢弃它 */
    uint8_t blob[600];
    for (int i = 0; i < (int)sizeof(blob); i++)
        blob[i] = (uint8_t)(i * 7 + 13);
    TEST_ASSERT_EQUAL_INT(0, mkv_set(&kv, 1, blob, (uint16_t)sizeof(blob)));

    /* 写满 sector 迫使 GC: 每条 8B value, distinct id */
    uint32_t seq0 = kv.active_seq;
    uint32_t id = 100;
    uint8_t small[8];
    while (kv.active_seq == seq0 && id < 400)
    {
        for (int j = 0; j < (int)sizeof(small); j++) small[j] = (uint8_t)(id + j);
        (void)mkv_set(&kv, id, small, (uint16_t)sizeof(small));
        id++;
    }
    TEST_ASSERT_TRUE_MESSAGE(kv.active_seq > seq0, "GC 未触发");

    /* GC 后 600B blob 必须完整读回 */
    uint8_t out[600];
    TEST_ASSERT_EQUAL_INT(600, mkv_get(&kv, 1, out, 600));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(blob, out, 600);
}

/* ═══════════════════ #2 回归: >256 个 id GC 不丢 ═══════════════ */

static void test_gc_preserves_many_ids(void)
{
    mkv_t kv;
    TEST_ASSERT_EQUAL_INT(0, mkv_init(&kv, MOCK_PART_NAME));

    /* 每条 2B value (总 12B)，写满 sector: 触发 GC 前可写 ~340 条 */
    uint32_t seq0 = kv.active_seq;
    uint32_t id = 1;
    int written = 0;
    while (kv.active_seq == seq0 && id < 500)
    {
        uint8_t v[2] = { (uint8_t)id, (uint8_t)(id >> 8) };
        if (mkv_set(&kv, id, v, 2) == 0) written++;
        id++;
    }
    TEST_ASSERT_TRUE_MESSAGE(written > 256, "未达到 >256 个 distinct id, 无法覆盖 #2");
    TEST_ASSERT_TRUE_MESSAGE(kv.active_seq > seq0, "GC 未触发");

    /* GC 后每个已写入的 id 都必须可读回 (旧实现 map=256 会丢第 257 条起) */
    for (uint32_t i = 1; i <= (uint32_t)written; i++)
    {
        uint8_t out[2];
        TEST_ASSERT_EQUAL_INT(2, mkv_get(&kv, i, out, 2));
        TEST_ASSERT_EQUAL_UINT8((uint8_t)i, out[0]);
        TEST_ASSERT_EQUAL_UINT8((uint8_t)(i >> 8), out[1]);
    }
}

/* ═══════════════════ 最小 sector 上反复 GC 的边界健壮性 ═══════════ */

static void test_smallest_sector_gc(void)
{
    mkv_t kv;
    mock_fal_reset(256, 256 * 4); /* blk=256 (= MKV_MIN_SECTOR_SIZE), 4 sector */
    TEST_ASSERT_EQUAL_INT(0, mkv_init(&kv, MOCK_PART_NAME));

    uint32_t seq0 = kv.active_seq;
    uint32_t id = 1;
    int written = 0;
    /* 反复写触发多次 GC (跨 sector 轮转)，探测擦除区与边界 */
    while (written < 200 && kv.active_seq < seq0 + 5)
    {
        uint8_t v[4] = { (uint8_t)id, (uint8_t)(id >> 8),
                         (uint8_t)(id >> 16), (uint8_t)(id >> 24) };
        if (mkv_set(&kv, id, v, 4) == 0) written++;
        id++;
    }
    TEST_ASSERT_TRUE_MESSAGE(kv.active_seq > seq0, "最小 sector 上 GC 未触发");

    /* 已写入的 id 均应可读 (不越界、不误判擦除区) */
    for (uint32_t i = 1; i <= (uint32_t)written; i++)
    {
        uint8_t out[4];
        TEST_ASSERT_EQUAL_INT(4, mkv_get(&kv, i, out, 4));
        TEST_ASSERT_EQUAL_UINT32(i, ((uint32_t)out[0] | ((uint32_t)out[1] << 8) |
                                    ((uint32_t)out[2] << 16) | ((uint32_t)out[3] << 24)));
    }
}

/* ─── 批量恢复: 索引式两遍扫描 ─── */

typedef struct
{
    int      calls;            /**< 回调总次数 */
    int      count[16];        /**< 按 id 计数 (只关心低位 id) */
    uint16_t len_by_id[16];    /**< 按 id 记录最后得到的长度 */
    uint8_t  val_by_id[16][8]; /**< 按 id 记录前 8 字节 */
    int      tomb_calls;       /**< 墓碑回调次数 (len==0) */
    uint16_t big_len;          /**< 超过 8B 的 value 的长度 */
    uint8_t  big_head[4];      /**< 超过 8B 的 value 的前 4 字节 */
} scan_rec_t;

static void scan_rec_cb(uint32_t id, const uint8_t *data, uint16_t len, void *user)
{
    scan_rec_t *r = (scan_rec_t *)user;
    r->calls++;
    if (id < 16) r->count[id]++;

    if (!data || len == 0) { r->tomb_calls++; return; }

    if (len > sizeof(r->val_by_id[0]))
    {
        r->big_len = len;
        memcpy(r->big_head, data, sizeof(r->big_head));
        return;
    }
    if (id < 16)
    {
        r->len_by_id[id] = len;
        memcpy(r->val_by_id[id], data, len);
    }
}

/* 同一 id 写多次: 只有最新值该被回调 (历史版本不再回调) */
static void test_scan_latest_only(void)
{
    mkv_t kv;
    TEST_ASSERT_EQUAL_INT(0, mkv_init(&kv, MOCK_PART_NAME));

    uint8_t v1[4] = {1, 1, 1, 1};
    uint8_t v2[4] = {2, 2, 2, 2};
    uint8_t v3[4] = {3, 3, 3, 3};
    TEST_ASSERT_EQUAL_INT(0, mkv_set(&kv, 5, v1, 4));
    TEST_ASSERT_EQUAL_INT(0, mkv_set(&kv, 5, v2, 4));
    TEST_ASSERT_EQUAL_INT(0, mkv_set(&kv, 5, v3, 4));
    TEST_ASSERT_EQUAL_INT(0, mkv_set(&kv, 6, v1, 4));

    scan_rec_t r; memset(&r, 0, sizeof(r));
    TEST_ASSERT_EQUAL_INT(0, mkv_scan(&kv, scan_rec_cb, &r));

    TEST_ASSERT_EQUAL_INT(1, r.count[5]);   /* 3 条记录 → 1 次回调 */
    TEST_ASSERT_EQUAL_INT(1, r.count[6]);
    TEST_ASSERT_EQUAL_INT(2, r.calls);
    TEST_ASSERT_EQUAL_INT(4, (int)r.len_by_id[5]);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(v3, r.val_by_id[5], 4);  /* 取最新值 */
}

/* >128B 的大 value: 旧实现只置 incomplete 不回调, 现在必须完整回调 */
static void test_scan_large_value(void)
{
    mkv_t kv;
    TEST_ASSERT_EQUAL_INT(0, mkv_init(&kv, MOCK_PART_NAME));

    uint8_t blob[600];
    for (int i = 0; i < (int)sizeof(blob); i++)
        blob[i] = (uint8_t)(i * 3 + 1);
    TEST_ASSERT_EQUAL_INT(0, mkv_set(&kv, 7, blob, (uint16_t)sizeof(blob)));

    scan_rec_t r; memset(&r, 0, sizeof(r));
    TEST_ASSERT_EQUAL_INT(0, mkv_scan(&kv, scan_rec_cb, &r));
    TEST_ASSERT_EQUAL_INT(1, r.calls);
    TEST_ASSERT_EQUAL_INT(600, (int)r.big_len);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(blob, r.big_head, 4);
}

/* 墓碑是该 id 的最新记录 → 回调一次 len=0 (上层据此重置默认值) */
static void test_scan_tombstone(void)
{
    mkv_t kv;
    TEST_ASSERT_EQUAL_INT(0, mkv_init(&kv, MOCK_PART_NAME));

    uint8_t v[4] = {9, 9, 9, 9};
    TEST_ASSERT_EQUAL_INT(0, mkv_set(&kv, 3, v, 4));
    TEST_ASSERT_EQUAL_INT(0, mkv_del(&kv, 3));

    scan_rec_t r; memset(&r, 0, sizeof(r));
    TEST_ASSERT_EQUAL_INT(0, mkv_scan(&kv, scan_rec_cb, &r));

    TEST_ASSERT_EQUAL_INT(1, r.calls);   /* 值记录被墓碑覆盖, 只剩一条 */
    TEST_ASSERT_EQUAL_INT(1, r.tomb_calls);
    TEST_ASSERT_EQUAL_INT(1, r.count[3]);
}

/* GC 之后扫描结果必须与逐条 mkv_get 一致, 且每个 id 恰好一次 */
static void test_scan_matches_get_after_gc(void)
{
    mkv_t kv;
    TEST_ASSERT_EQUAL_INT(0, mkv_init(&kv, MOCK_PART_NAME));

    uint32_t seq0 = kv.active_seq;
    uint32_t id = 1, last_ok = 0;
    uint8_t  v[4];
    while (kv.active_seq == seq0 && id < 300)
    {
        v[0] = (uint8_t)id; v[1] = (uint8_t)(id >> 8); v[2] = 0; v[3] = 0;
        if (mkv_set(&kv, id, v, 4) == 0) last_ok = id;
        id++;
    }
    TEST_ASSERT_TRUE_MESSAGE(kv.active_seq > seq0, "GC 未触发");

    scan_rec_t r; memset(&r, 0, sizeof(r));
    TEST_ASSERT_EQUAL_INT(0, mkv_scan(&kv, scan_rec_cb, &r));

    TEST_ASSERT_EQUAL_INT((int)last_ok, r.calls);
    for (uint32_t i = 1; i <= last_ok && i < 16; i++)
    {
        uint8_t got[8];
        int n = mkv_get(&kv, i, got, sizeof(got));
        TEST_ASSERT_EQUAL_INT(1, r.count[i]);
        TEST_ASSERT_EQUAL_INT(n, (int)r.len_by_id[i]);
        TEST_ASSERT_EQUAL_UINT8_ARRAY(got, r.val_by_id[i], (size_t)n);
    }
}

/* ═════════════════════════════ Runner ═════════════════════════════ */

int mkv_run_all_tests(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_roundtrip_basic);
    RUN_TEST(test_gc_preserves_large_value);
    RUN_TEST(test_gc_preserves_many_ids);
    RUN_TEST(test_smallest_sector_gc);
    RUN_TEST(test_scan_latest_only);
    RUN_TEST(test_scan_large_value);
    RUN_TEST(test_scan_tombstone);
    RUN_TEST(test_scan_matches_get_after_gc);
    return UNITY_END();
}

TEST_SUITE_DEFINE(mkv, mkv_setup, mkv_teardown, mkv_run_all_tests);
