/**
 * @file mkv.h
 * @brief 极简 KV 存储库 — 面向嵌入式 NOR Flash 的追加写键值存储
 *
 * @details
 * 设计原则:
 *   - 固定 4 字节整数键 (param_id)，Blob 值
 *   - 追加写 (append-only) + 双 sector 轮转 GC
 *   - 每条记录 10 字节头 + CRC16 校验
 *   - 无待机动态内存分配: 仅 GC 期间向堆临时借一张迁移表, 用完即还
 *   - 无缓存、无遍历器
 *   - 依赖 FAL (Flash Abstraction Layer) 进行 flash 操作
 *
 * Sector 布局 (每分区 2 个 sector):
 * @code
 * ┌──────────────┬────────┬────────┬──────┬─────────────────────┐
 * │ sec_hdr (8B) │ rec #1 │ rec #2 │ ...  │      empty          │
 * └──────────────┴────────┴────────┴──────┴─────────────────────┘
 * @endcode
 *
 * Sector Header (8 字节):
 * ┌────────┬────────┬───────┐
 * │ magic  │  seq   │ crc16 │
 * │ 2B     │  4B    │  2B   │
 * │0xB0B0  │        │       │
 * └────────┴────────┴───────┘
 *
 * Record (10 字节头 + value + 2 字节 CRC16):
 * ┌─────────┬──────────┬───────────┬──────────────┬────────┐
 * │  magic  │ param_id │ value_len │    value     │ crc16  │
 * │  2B     │  4B      │  2B       │   N bytes    │  2B    │
 * │ 0xA5C3  │          │           │              │        │
 * └─────────┴──────────┴───────────┴──────────────┴────────┘
 *  CRC16 覆盖范围: [param_id + value_len + value]
 *
 * value_len = 0xFFFF → 墓碑记录 (删除标记)
 */

#ifndef MKV_H
#define MKV_H

#include <stdint.h>
#include <stdbool.h>

/** @brief 记录头大小 (magic + id + len) */
#define MKV_REC_HEAD_SIZE   8

/** @brief CRC16 大小 */
#define MKV_CRC_SIZE        2

/** @brief 记录固定开销 (头 + CRC，不含 value) */
#define MKV_REC_OVERHEAD    (MKV_REC_HEAD_SIZE + MKV_CRC_SIZE)

/** @brief Sector Header 大小 */
#define MKV_SEC_HDR_SIZE    8

/** @brief CRC16 实现: 1=查表(512B rodata), 0=运行时计算 */
#ifndef MKV_CRC16_TABLE
#define MKV_CRC16_TABLE 1
#endif     

/** @brief 记录有效魔数 */
#define MKV_REC_MAGIC       0xA5C3

/** @brief Sector Header 魔数 */
#define MKV_SEC_MAGIC       0xB0B0

/** @brief 墓碑标记 (value_len = 0xFFFF 表示已删除) */
#define MKV_TOMBSTONE       0xFFFF

/** @brief GC 迁移表容量不足 (活跃 sector 内 distinct id 数 > MKV_GC_MAP_MAX)
 *
 *  与 -1 (参数/IO 错误) 区分: 这是**配置**问题而非介质故障。返回时
 *  flash 内容与 kv 实例状态均未改变, 该条记录未写入; 不调大
 *  MKV_GC_MAP_MAX 则同样的写入会一直失败。 */
#define MKV_ERR_MAP_FULL    (-2)

/** @brief 最小 sector 大小 (必须 ≥ 2×最大记录) */
#define MKV_MIN_SECTOR_SIZE 256

/** @brief sector 大小 = 物理擦除块 × 倍数 (默认 1)
 *
 *  参数多 (512+) 或 value 大 (BLOB) 时提高倍数确保 GC 后装得下。
 *  例: W25Q64 擦除块 4KB, MULT=4 → sector=16KB, 30 sector/128KB 分区。
 *  必须整除分区总大小。
 *
 *  @note 与 MKV_GC_MAP_MAX 无关: 迁移表按 distinct id 数计, 不随 sector
 *        变大而变 (见下)。 */
#ifndef MKV_SECTOR_MULT
#define MKV_SECTOR_MULT 1
#endif

/** @brief GC 迁移表容量 (可容纳的 distinct id 数)
 *
 *  GC 时每个**不同** id 占一个槽: 同一 id 的多次写入只占一个 (取最后一次
 *  出现的位置), 所以容量需求 = 活跃 sector 内出现过的不同 id 数,
 *  与 sector 大小无关。
 *
 *    - 业务上界 (真实需求, 也是本宏该配多少的唯一依据):
 *        全部参数的 param_id 总数 + 旧固件遗留的已注销 id 数。
 *    - 物理上界: (sector_size - MKV_SEC_HDR_SIZE) / MKV_REC_OVERHEAD,
 *        即"每条记录都换了新 id 且都用最小记录"时才够得着的天花板。
 *        它只是上界, **不是**配置要求 —— 调大 MKV_SECTOR_MULT 不需要
 *        跟着动本宏 (早期版本拿该上界当需求校验, 属错误约束, 已移除)。
 *
 *  容量不足不丢数据: mkv_gc() 在搬运任何记录之前就放弃本次 GC, 返回
 *  MKV_ERR_MAP_FULL, flash 与实例状态原样不变, 只有这一次 set/del 失败。
 *
 *  例: 4KB sector 的物理上界是 408; 默认 512 对常见参数表 (数百个 id)
 *      已有余量。参数表很大或 flash 里遗留大量旧 id 时按实际情况调大。 */
#ifndef MKV_GC_MAP_MAX
#define MKV_GC_MAP_MAX 512
#endif

/**
 * @brief 极简 KV 实例句柄
 *
 * 每个 FAL 分区对应一个 mkv_t 实例。
 * 所有字段由 mkv_init() 填充，用户只读。
 */
typedef struct
{
    const struct fal_partition *part;  /**< FAL 分区描述符 */
    uint32_t sector_size;              /**< 单个 sector 大小 (字节), = 物理擦除块 */
    uint32_t active_base;              /**< 当前活跃 sector 起始偏移 */
    uint32_t active_seq;               /**< 当前活跃 sector 的 seq */
    uint32_t write_offset;             /**< 当前 sector 内写入偏移 */
    uint8_t  sector_count;             /**< 扇区总数 (≥2) */
    bool     initialized;              /**< 是否已初始化 */
} mkv_t;

/**
 * @brief 初始化 KV 实例
 *
 * 扫描两个 sector header，选择 seq 较大且 CRC 正确的作为活跃 sector。
 * 全新的分区 (两个 sector 均无效) 自动格式化 sector 0。
 *
 * @param kv            未初始化的 mkv_t 实例
 * @param fal_part_name FAL 分区名 (如 "param_user0")
 * @return 0 成功，-1 失败 (分区不存在)
 */
int mkv_init(mkv_t *kv, const char *fal_part_name);

/** @brief 扫描回调 — 逐条接收扇区中的有效记录 */
typedef void (*mkv_scan_cb)(uint32_t id, const uint8_t *data, uint16_t len, void *user);

/**
 * @brief 批量恢复: 对每个 id 的**最新值**调用一次回调
 *
 * 两遍式: 先扫描记录头建索引 (每个 id 只留最后出现的那条), 再按索引把值
 * 读出来回调。因此
 *   - 历史版本 (已被后续写入覆盖的旧记录) **不会**回调 —— 每个 id 恰好一次;
 *   - value 尺寸不受限制, 大 BLOB/STRING 同样能一次性完整恢复;
 *   - 回调顺序是 id 首次出现的顺序, 不是写入顺序 (与“谁覆盖谁”无关)。
 * 墓碑记录 (vlen=0xFFFF) 回调 len=0, 调用方据此把该 id 重置为默认值。
 *
 * 索引表从堆临时借出 (每项只有 id+偏移, 不缓存 value 长度), 用完即还; 只存
 * 索引不存值, 因此峰值内存远小于“把全部参数值读进 RAM”。
 *
 * @param kv   已初始化实例
 * @param cb   回调
 * @param user 透传
 * @return 0  全部 id 的最新值已回调完成;
 *         1  本次批量未完成, 需调用方回退逐条读 —— 索引表申请不到内存、
 *            distinct id 数超过 MKV_GC_MAP_MAX、扫描期间活跃 sector 被 GC
 *            轮转 (索引失效), 或读取大 value 时值缓冲申请失败。注意**可能
 *            已回调部分记录**: 回退路径按条目真实容量重读并以权威值覆盖,
 *            重复提交无副作用;
 *        -1  参数错误
 */
int mkv_scan(mkv_t *kv, mkv_scan_cb cb, void *user);

/**
 * @brief 读取 param_id 的最新有效值
 *
 * 从活跃 sector 头部顺序扫描，找到 param_id 匹配的最后一条记录:
 *   - 若最后一条是墓碑 (value_len=0xFFFF) → 返回 0 (不存在)
 *   - 若最后一条有效 → 拷贝 value 到 buf，返回实际字节数
 *
 * @param kv      已初始化的实例
 * @param id      参数 ID
 * @param buf     输出缓冲区
 * @param max_len 缓冲区最大长度
 * @return >0 实际读取字节数，0 不存在，-1 参数错误
 */
int mkv_get(mkv_t *kv, uint32_t id, uint8_t *buf, uint16_t max_len);

/**
 * @brief 写入 param_id 的值 (追加写)
 *
 * 若当前 sector 剩余空间不足，触发 GC 后再写入。
 * 同 id 多次写入产生多条记录，get 返回最新一条。
 *
 * @param kv   已初始化的实例
 * @param id   参数 ID
 * @param data 值数据
 * @param len  值长度 (1~65534; 0 与 0xFFFF 都被拒，前者与墓碑无法区分)
 * @return 0 成功; -1 失败; MKV_ERR_MAP_FULL GC 迁移表容量不足 (记录未写入,
 *         flash 与实例状态未变, 需调大 MKV_GC_MAP_MAX)
 */
int mkv_set(mkv_t *kv, uint32_t id, const uint8_t *data, uint16_t len);

/**
 * @brief 删除 param_id (追加墓碑记录)
 *
 * 写入一条 value_len=0xFFFF 的记录表示删除。
 *
 * @param kv 已初始化的实例
 * @param id 参数 ID
 * @return 0 成功; -1 失败; MKV_ERR_MAP_FULL GC 迁移表容量不足 (墓碑未写入,
 *         flash 与实例状态未变, 需调大 MKV_GC_MAP_MAX)
 */
int mkv_del(mkv_t *kv, uint32_t id);

/**
 * @brief 擦除整个分区 (两个 sector 全部擦除并重新格式化)
 *
 * @param kv 已初始化的实例
 * @return 0 成功，-1 失败
 */
int mkv_erase_all(mkv_t *kv);

/**
 * @brief 反初始化 (当前为空操作，保留用于未来扩展)
 *
 * @param kv 已初始化的实例
 */
void mkv_deinit(mkv_t *kv);

#endif /* MKV_H */
