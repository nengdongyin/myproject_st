/**
 * @file vfs.h
 * @brief 嵌入式轻量级虚拟文件系统 —— 公共接口
 *
 * 设计要点：
 *  - **POSIX 子集**：open/close/read/write/lseek/... 语义对齐，返回负 errno。
 *  - **RTOS 无关**：仅依赖项目 port 层（system_malloc / sys_mutex），不绑定任何 RTOS。
 *  - **开闭原则**：核心只认 @ref vfs_fs_ops_t 虚函数表。新增文件系统 =
 *    新增一个后端 .c + 注册一行，核心零改动。
 *  - **两级虚函数表**：@ref vfs_fs_ops_t 只管卷（mount/unmount/stat/unlink/...），
 *    针对已打开对象的操作在 @ref vfs_file_ops_t 里、由 @c fops 指向 —— 后端可以
 *    按编译开关换一张 fops，也可以在多个卷/后端间共享一张（见两表各自的注释）。
 *  - **挂载点命名空间**：路径 → 挂载点（最长前缀）→ 后端实例。分区归属由
 *    挂载绑定决定，不在打开时解析路径。
 *  - **路径规范化**：core 解析前折叠 '//'、消 '.' 与 '..'（不越过根）、去尾部
 *    '/'，后端只见规范化后的相对路径（挂载点根统一为 "/"）。
 *  - **句柄池**：静态池，零堆。文件与目录共用一张句柄池，按种类各自限额。
 *
 * @section errno_contract 返回码约定
 * 所有以 int 返回的 API：>= 0 成功（读/写返回字节数），< 0 为负 errno：
 *  - @c -ENOENT  文件/分区/挂载点不存在
 *  - @c -ENOTSUP 该文件系统不支持此操作，或功能被编译关闭
 *  - @c -ENOSPC  空间不足 / 挂载槽或锁池耗尽
 *  - @c -ENFILE  打开文件/目录数超过 VFS_MAX_OPEN_FILES / VFS_MAX_OPEN_DIRS
 *  - @c -EINVAL  参数非法
 *  - @c -EIO     硬件 I/O 错误
 *  - @c -EROFS   写只读挂载点
 *  - @c -EBUSY 同文件写冲突（VFS_ENABLE_FILE_LOCK），或路径正被打开（unlink/rename）
 *  - @c -EEXIST  O_EXCL 且文件已存在
 *  - @c -EBADF   对已关闭/非法句柄操作
 *
 * @section usage 使用示例
 * @code
 *   vfs_init();
 *   vfs_register(VFS_FSTYPE_LITTLEFS, &vfs_littlefs_ops);
 *
 *   // 介质驱动产出 vfs_storage_t（此处以 stor 为例），表驱动切片注册
 *   static const vfs_bdev_cfg_t bdevs[] = {
 *       { "flash_app", stor, 0x00000000, 4096, 256 },
 *   };
 *   vfs_bdev_register_table(bdevs, 1);
 *
 *   static const vfs_mount_cfg_t mnt[] = {
 *       { "/app", VFS_FSTYPE_LITTLEFS, "flash_app", 0, NULL },
 *   };
 *   vfs_mount_table(mnt, 1);
 *
 *   vfs_fd_t fd = vfs_open("/app/foo.bin", VFS_O_WRONLY | VFS_O_CREAT | VFS_O_TRUNC);
 *   vfs_write(fd, buf, len);
 *   vfs_close(fd);
 * @endcode
 */

#ifndef VFS_H
#define VFS_H

/* 类型约定：文件偏移与读写字节数统一用 int32_t（语义等价 newlib 的
 * off_t / ssize_t）。刻意不 include POSIX <sys/types.h> —— ARM C 库
 * （armcc / Keil MDK）不提供该头，一旦 include 整个工程在 Keil 下编不过。 */
#include <stdint.h>
#include <stddef.h>
#include "vfs_config.h"
#include "vfs_bdev.h"

#ifdef __cplusplus
extern "C"
{
#endif

/* ================================================================
 *  打开标志（与 newlib O_* 数值对齐，便于 stdio 适配）
 * ================================================================ */
#define VFS_O_RDONLY 0x0000 /**< 只读 */
#define VFS_O_WRONLY 0x0001 /**< 只写 */
#define VFS_O_RDWR   0x0002 /**< 读写 */
#define VFS_O_CREAT  0x0040 /**< 不存在则创建 */
#define VFS_O_EXCL   0x0080 /**< 与 O_CREAT 合用，存在则失败(-EEXIST) */
#define VFS_O_TRUNC  0x0200 /**< 打开即截断/擦除 */
#define VFS_O_APPEND 0x0400 /**< 追加写（rawflash 不支持） */

/* ================================================================
 *  定位原点
 * ================================================================ */
/** @brief 定位原点：从文件头开始 */
#define VFS_SEEK_SET 0
/** @brief 定位原点：从当前偏移开始 */
#define VFS_SEEK_CUR 1
/** @brief 定位原点：从文件尾开始 */
#define VFS_SEEK_END 2

    /** @brief 文件描述符类型（句柄池下标），失败为负 errno */
    typedef int32_t vfs_fd_t;

/** @brief 非法 fd 哨兵 */
#define VFS_FD_INVALID (-1)

    /** @brief 文件/目录类型 */
    typedef enum
    {
        VFS_TYPE_FILE = 0, /**< 普通文件 */
        VFS_TYPE_DIR = 1   /**< 目录 */
    } vfs_type_t;

    /** @brief stat 结果 */
    typedef struct vfs_stat
    {
        uint8_t type;   /**< VFS_TYPE_FILE / VFS_TYPE_DIR */
        uint32_t size;  /**< 文件字节数（目录为 0） */
    } vfs_stat_t;

    /** @brief 目录项 */
    typedef struct vfs_dirent
    {
        uint8_t type;                /**< VFS_TYPE_FILE / VFS_TYPE_DIR */
        char name[VFS_NAME_MAX + 1]; /**< 条目名 */
        uint32_t size;               /**< 文件字节数 */
    } vfs_dirent_t;

    /** @brief 卷容量统计 */
    typedef struct vfs_statvfs
    {
        uint64_t total_bytes;
        uint64_t free_bytes;
    } vfs_statvfs_t;

/* ================================================================
 *  文件系统类型 ID（注册用）
 * ================================================================ */
    typedef enum
    {
        VFS_FSTYPE_RAWFLASH = 0, /**< 裸 flash 静态注册伪 FS */
        VFS_FSTYPE_LITTLEFS,     /**< littlefs */
        VFS_FSTYPE_FATFS,        /**< fatfs */
        VFS_FSTYPE_EXTERNAL_BASE /**< 外部扩展起始（第三方 FS 从此往后） */
    } vfs_fstype_t;

/* ================================================================
 *  挂载标志
 * ================================================================ */
#define VFS_MNT_RO (1u << 0) /**< 只读挂载 */
#define VFS_MNT_AUTOFORMAT (1u << 1) /**< 挂载失败（分区未格式化/损坏）时自动格式化后重试挂载（破坏性，由 backend 实现，如 littlefs） */

/* ================================================================
 *  后端能力位（caps）
 *
 *  只保留**无法用回调指针 NULL 表达**的三项——它们都是"打开那一刻的语义
 *  降级"，core 必须在调用 backend 之前就拦下，不能等回调返回：
 *    - APPEND / TRUNCATE：出现在 open 的 flags 里；
 *    - FORMAT：vfs_format 需要"后端不支持格式化"和"后端 mount 失败"两种
 *      情况可区分。
 *  其余能力（read/write/seek/dir/rename/mkdir/statvfs）一律以**回调是否为
 *  NULL** 为准，core 分派前查指针即返回 -ENOTSUP，不再维护第二份真相。
 * ================================================================ */
/** @brief 支持追加写（VFS_O_APPEND） */
#define VFS_CAP_APPEND   (1u << 0)
/** @brief 支持截断（VFS_O_TRUNC / vfs_truncate） */
#define VFS_CAP_TRUNCATE (1u << 1)
/** @brief 支持格式化（vfs_format） */
#define VFS_CAP_FORMAT   (1u << 2)

    /* ---- 前向声明 ---- */
    struct vfs_mount;
    struct vfs_fs_ops;
    struct vfs_file_ops;

    /**
     * @brief 会话对象（core 持有，传给 backend）—— 文件与目录**共用**一个类型
     *
     * backend 在 open/opendir 时填充 priv 指向自己的私有句柄；文件/目录的区分
     * 由 core 的句柄种类给出（core 只把对应回调派给对应种类），会话对象本身
     * 不需要知道自己是哪种——所以不再有 vfs_file_t / vfs_dir_t 两个同构类型。
     */
    typedef struct vfs_obj
    {
        struct vfs_mount *mp; /**< 所属挂载点 */
        void *priv;           /**< backend 私有句柄（文件或目录） */
    } vfs_obj_t;

    /**
     * @brief 挂载点（backend 可见：读 fs_data / fs_ctx / storage_dev / flags）
     *
     * @note 两个 void* 字段各司其职、互不重叠：
     *       - @c fs_data 为 [in]：装配层传入的 backend 初始化数据，mount 只读；
     *       - @c fs_ctx  为 [out]：backend 运行时实例，由 mount 填充、unmount 释放。
     *
     * @note 槽位有**两种状态**，由 @c fs 是否为 NULL 区分（两者共用同一张挂载点表，
     *       不再有第二张"挂载配置注册表"）：
     *       - @c fs != NULL：已挂载。lock 已建立，fs_ctx 由 backend 持有；
     *       - @c fs == NULL：仅"已配置未挂载"（mount 失败、或 vfs_unmount 之后）。
     *         此时 fstype / storage_dev / mnt_point 仍然有效，供 vfs_format 按路径
     *         反查后端；vfs_resolve、vfs_mount_get、vfs_unmount 都会跳过这类槽位。
     */
    typedef struct vfs_mount
    {
        /** @brief 挂载点字符串，如 "/app"
         *
         *  **直接引用装配层 vfs_mount_cfg_t::mnt_point**，不复制。生命周期要求与
         *  @c fs_data 完全同级：core 保留的是 cfg 里这两个**指针值**，不保留 cfg
         *  结构体本身 —— 所以
         *    - 不必让 vfs_mount_cfg_t 结构体长期存活（临时数组/栈上数组也可以），
         *    - 但 @c mnt_point 指向的**字符串**与 @c fs_data 指向的对象必须覆盖
         *      整个挂载期（装配层用字符串字面量/静态表即天然满足）。
         *  core 只按 @c mnt_len 比较前缀，故尾部带 '/' 的写法也能正常工作，
         *  但 vfs_mount_get 会原样回传该串。 */
        const char *mnt_point;
        uint16_t mnt_len;             /**< 挂载点有效长度（core 计算：去掉尾部 '/'） */
        uint8_t fstype;               /**< vfs_fstype_t */
        const struct vfs_fs_ops *fs;  /**< 后端虚函数表（core 填入） */
        const void *fs_data;          /**< [in]  装配层传入的 backend 初始化数据（mount 只读） */
        void *fs_ctx;                 /**< [out] backend 运行时实例（mount 填充，unmount 释放） */
        const vfs_bdev_t *storage_dev;/**< 挂载源（rawflash 可空） */
        uint8_t flags;                /**< VFS_MNT_* */
        void *lock;                   /**< 每挂载点锁句柄（core 内部使用） */
        uint8_t used;                 /**< 槽位占用标记 */
    } vfs_mount_t;

    /**
     * @brief **对象级**虚函数表 —— 针对一个已打开对象（文件/目录）的操作
     *
     * 与 @ref vfs_fs_ops_t（卷级：mount/unmount/stat/unlink/...）分层。分开的理由：
     *   - **可换**：同一后端可按条件挂不同的 fops（如 littlefs 有/无目录支持时
     *     给两张表），而不必在表里逐项置 NULL；
     *   - **可复用**：多个后端能共享同一份 fops（非持久卷 console/pipe/ramfs 的
     *     open/read/write 骨架相同，只有 mount/stat 不同），core 也因此不需要为
     *     “没有卷概念的设备”再开一条通路；
     *   - **语义边界**：本表的方法只认“一个打开的对象”，不认“一个卷”。
     *
     * 必需回调：open/read/write/lseek/close。
     * 可选回调置 NULL → core 分派前返回 -ENOTSUP，后端无需自查。
     *
     * @section rel_contract rel 参数契约
     * 所有回调的路径参数 rel 均为**已规范化的挂载点内相对路径**（core 负责
     * 折叠 '//'、消 '.' 与 '..'、去尾部 '/'，再剪掉挂载前缀）：
     *   - 普通路径：不带前导 '/'，如 "dir/file.bin"；
     *   - **挂载点根本身：恰好是字符串 "/"**（POSIX 直觉，无需再翻译）。
     * 后端直接把 rel 拼到自己的命名空间即可：
     *   - littlefs：原生就认 "/"，rel 直接传；
     *   - FatFs   ：盘符前缀本身就是根，rel=="/" 时只给前缀；
     *   - rawflash：扁平命名空间，rel=="/" 即卷根（仅 opendir 接受）。
     * 可能收到 "/" 的入口：**open / opendir / rename**
     * （stat / unlink / mkdir 的"路径就是挂载点本身"情况已由 core 拦掉，
     * 不会下发到后端）。
     */
    typedef struct vfs_file_ops
    {
        /* ---- 文件操作（open/read/write/lseek/close 必需） ---- */
        /**
         * @brief 打开/创建挂载点内的相对路径文件
         * @param f     会话对象，成功时须填充 f->priv 指向后端私有句柄
         * @param rel   挂载点内相对路径（见上方的 rel 契约）
         * @param flags VFS_O_* 组合（core 已做 caps/RO 前置校验）
         * @return 0 成功；< 0 负 errno（-ENOENT/-EROFS/-ENOSPC 等）
         */
        int (*open)(vfs_obj_t *f, const char *rel, int flags);
        /**
         * @brief 从当前文件偏移读取数据
         * @return 实际读取字节数（0 表示 EOF）；< 0 负 errno
         */
        int32_t (*read)(vfs_obj_t *f, void *buf, size_t n);
        /**
         * @brief 从当前文件偏移写入数据
         * @return 实际写入字节数；< 0 负 errno（-ENOSPC 空间不足）
         */
        int32_t (*write)(vfs_obj_t *f, const void *buf, size_t n);
        /**
         * @brief 移动文件偏移
         * @param off    目标偏移（相对 whence）
         * @param whence VFS_SEEK_SET/CUR/END
         * @return 新的绝对偏移；< 0 负 errno
         */
        int32_t (*lseek)(vfs_obj_t *f, int32_t off, int whence);
        /**
         * @brief 关闭文件，释放 f->priv 指向的后端私有句柄
         * @return 0 成功；< 0 负 errno
         */
        int (*close)(vfs_obj_t *f);

        /* ---- 文件操作（可选） ---- */
        int32_t (*tell)(vfs_obj_t *f);          /**< 返回当前偏移；< 0 负 errno */
        int (*sync)(vfs_obj_t *f);              /**< 刷缓存；无缓存后端可直接返回 0 */
        int (*truncate)(vfs_obj_t *f, int32_t len);/**< 截断/扩展到 len；< 0 负 errno */

        /* ---- 目录（可选，回调为 NULL 即不支持） ---- */
        /**
         * @brief 打开目录，成功时填充 d->priv（rel 见上方的 rel 契约）
         * @return 0 成功；< 0 负 errno
         */
        int (*opendir)(vfs_obj_t *d, const char *rel);
        /**
         * @brief 读取下一个目录项
         * @return 1 有项；0 结束；< 0 负 errno
         */
        int (*readdir)(vfs_obj_t *d, vfs_dirent_t *ent);
        /**
         * @brief 关闭目录，释放 d->priv
         * @return 0 成功；< 0 负 errno
         */
        int (*closedir)(vfs_obj_t *d);
    } vfs_file_ops_t;

    /**
     * @brief **卷级**虚函数表（后端注册的唯一入口）
     *
     * 只放“针对一个挂载点”的操作：挂载生命周期、格式化、文件系统级元数据。
     * 针对“一个打开对象”的操作全部在 @ref vfs_file_ops_t 里，由 @c fops 指向。
     *
     * 必需：@c fops（且 @c fops->open 非 NULL）、stat、unlink。
     * 可选回调置 NULL → core 返回 -ENOTSUP。
     *
     * @note @c caps 只承载**无法用回调指针 NULL 表达**的三项能力：
     *       APPEND / TRUNCATE 出现在 open 的 flags 里，属于“打开那一刻的语义降级”；
     *       FORMAT 需要区分“后端不支持格式化”与“mount 失败”两种情况。
     *       其余能力一律以回调是否为 NULL 为准，不维护第二份真相。
     */
    typedef struct vfs_fs_ops
    {
        const char *name;           /**< 文件系统名（诊断用） */
        uint32_t caps;              /**< VFS_CAP_* 位集合（APPEND/TRUNCATE/FORMAT） */
        const vfs_file_ops_t *fops; /**< 对象级虚函数表（必需） */

        /* ---- 挂载生命周期 ---- */
        int (*mount)(vfs_mount_t *mp);   /**< 读 mp->fs_data、建 mp->fs_ctx；可 NULL */
        int (*unmount)(vfs_mount_t *mp); /**< 释放 mp->fs_ctx；可 NULL */
        /**
         * @brief 格式化挂载点背后的块设备（破坏性，由 vfs_format 调用）
         * @param bdev 挂载点绑定的分区切片（= mp->storage_dev，不依赖 mount 是否成功）
         * @return 0 成功；< 0 负 errno
         * @note 仅对声明 VFS_CAP_FORMAT 的后端有意义；不可格式化（如 rawflash）置 NULL。
         */
        int (*format)(const vfs_bdev_t *bdev);

        /* ---- 文件系统级（stat/unlink 必需） ---- */
        /**
         * @brief 查询文件/目录状态
         * @param rel 挂载点内相对路径
         * @param st  输出类型与大小（成功时填充）
         * @return 0 成功；< 0 负 errno
         */
        int (*stat)(vfs_mount_t *mp, const char *rel, vfs_stat_t *st);
        /**
         * @brief 删除文件（目录的删除约束由后端决定）
         * @return 0 成功；< 0 负 errno
         */
        int (*unlink)(vfs_mount_t *mp, const char *rel);

        /* ---- 文件系统级（可选） ---- */
        int (*rename)(vfs_mount_t *mp, const char *from, const char *to); /**< 重命名；< 0 负 errno */
        int (*mkdir)(vfs_mount_t *mp, const char *rel);                  /**< 创建目录；< 0 负 errno */
        int (*statvfs)(vfs_mount_t *mp, vfs_statvfs_t *st);              /**< 卷容量统计；< 0 负 errno */
    } vfs_fs_ops_t;

    /**
     * @brief 挂载配置（storage_config.c 中静态定义）
     */
    typedef struct vfs_mount_cfg
    {
        const char *mnt_point; /**< 挂载点，如 "/app" */
        uint8_t fstype;        /**< vfs_fstype_t */
        const char *bdev_name; /**< 绑定的块设备名（rawflash 可 NULL） */
        uint8_t flags;         /**< VFS_MNT_* */
        const void *fs_data;   /**< backend 私有初始化数据（littlefs cfg / rawflash 表） */
    } vfs_mount_cfg_t;

/* ================================================================
 *  生命周期
 * ================================================================ */

    /**
     * @brief 初始化 VFS（清空所有池 + 建核心锁）。可重复调用
     * @return 0 成功；-ENOSPC 核心锁创建失败（仅 VFS_ENABLE_MP_LOCK=1 时）
     */
    int vfs_init(void);

    /**
     * @brief 反初始化 VFS（关闭所有打开句柄、卸载所有挂载点）
     * @details 先关闭所有打开的文件/目录句柄并释放文件锁，再逐个调用后端
     *          unmount 释放 fs_ctx，最后释放每挂载点锁与核心锁并复位所有池。
     *          调用后如需再次使用，须重新执行 vfs_init()。
     */
    void vfs_deinit(void);

    /**
     * @brief 注册文件系统类型
     * @param fstype VFS_FSTYPE_*
     * @param ops    后端卷级虚函数表（须静态常量化；@c ops->fops 及其 open 回调必需）
     * @return 0 成功，-EINVAL 参数错（含 @c ops->fops 缺失 / 无 open 回调），
     *         -EALREADY 已注册，-ENOSPC 注册表满
     */
    int vfs_register(uint8_t fstype, const vfs_fs_ops_t *ops);

    /**
     * @brief 注册块设备（分区切片）
     * @param name bdev 的全局唯一名字（不能为 NULL）
     * @param bdev 待注册的分区切片指针（不能为 NULL）
     * @return 0 成功，-EINVAL 参数错，-EEXIST 名字已注册，-ENOSPC 表满
     */
    int vfs_bdev_register(const char *name, const vfs_bdev_t *bdev);

    /**
     * @brief 批量挂载静态表（在 vfs_init 后、单线程阶段调用）
     * @param tbl 挂载配置数组（不能为 NULL）
     * @param n   数组元素个数
     * @return 0 全部成功，否则最后一个失败的错误码
     */
    int vfs_mount_table(const vfs_mount_cfg_t *tbl, size_t n);

    /**
     * @brief 批量挂载静态表并输出逐项结果
     * @param tbl    挂载配置数组（不能为 NULL）
     * @param n      数组元素个数
     * @param rc_out 输出各条目结果（长度 ≥ n；可为 NULL，NULL 时等价 vfs_mount_table）
     * @return 0 全部成功，否则最后一个失败的错误码
     * @note 部分失败不致命：失败条目记录到 rc_out[i] 后继续处理其余条目。
     */
    int vfs_mount_table_ex(const vfs_mount_cfg_t *tbl, size_t n, int *rc_out);

    /**
     * @brief 动态挂载单个卷
     * @param cfg 挂载配置（不能为 NULL）
     * @return 0 成功；< 0 负 errno
     * @note **生命周期**：挂载成功后 core 只保存 @c cfg->mnt_point（字符串）与
     *       @c cfg->fs_data 的指针值，不保留 cfg 结构体本身；这两个指针指向的对象
     *       必须存活到对应 vfs_unmount / vfs_deinit。传栈上临时字符串会致悬垂指针。
     * @note 未开 VFS_ENABLE_DYNAMIC_MOUNT 时返回 -ENOTSUP（静态表仍可用）
     * @note 并发：本接口与 vfs_unmount 仅限启动/关闭阶段单线程调用；运行期与
     *       文件操作（vfs_open 等）并发不受保护。
     */
    int vfs_mount(const vfs_mount_cfg_t *cfg);

    /**
     * @brief 动态卸载指定挂载点
     * @param mnt_point 挂载点绝对路径，如 "/app"
     * @return 0 成功；-ENOENT 不存在（含仅"已配置未挂载"的槽位），-EBUSY 仍有打开句柄，
     *         < 0 其他负 errno
     * @note 卸载只把槽位退回"已配置未挂载"态：释放 backend 的 fs_ctx、销毁每挂载点锁，
     *       但**保留** mnt_point / fstype / storage_dev，以便 vfs_format 按路径反查、
     *       以及原样重挂。槽位不会被回收，故整个生命周期内最多可挂载
     *       @c VFS_MAX_MOUNTS 个**不同**的挂载点（同一点可反复卸载/重挂）。
     * @note 未开 VFS_ENABLE_DYNAMIC_MOUNT 时返回 -ENOTSUP
     * @note 并发：仅限启动/关闭阶段单线程调用（见 vfs_mount）。
     */
    int vfs_unmount(const char *mnt_point);

    /**
     * @brief 按路径强制格式化对应卷（破坏性，仅格式化，不重挂载）
     * @details 流程：由挂载配置注册表解析路径（不要求卷已挂载，挂载失败/未挂载
     *          仍可解析）→ 校验后端支持 VFS_CAP_FORMAT → 解析块设备 → 卷已挂载则
     *          拒绝(-EBUSY，须先 vfs_unmount) → 调用后端 format 格式化块设备。
     *          本接口只做格式化，重新挂载由应用层负责。
     * @param path 挂载点绝对路径，如 "/sd"
     * @retval 0      成功
     * @retval -EINVAL 路径非绝对
     * @retval -ENOENT 挂载点未配置 / 介质未就绪（无块设备）
     * @retval -ENOTSUP 后端不支持格式化（无 VFS_CAP_FORMAT / format 回调）
     * @retval -EBUSY 卷已挂载（须先 vfs_unmount）
     * @note 并发：仅限启动/恢复期单线程调用（见 vfs_mount）；格式化是破坏性操作，
     *       是否执行应由应用层确认。
     */
    int vfs_format(const char *path);

/* ================================================================
 *  文件操作
 * ================================================================ */

    /**
     * @brief 打开/创建文件
     * @details 流程：路径规范化 + 最长前缀解析挂载点 → 校验访问模式与 O_TRUNC 合法性 →
     *          只读挂载点写意图拦截(-EROFS) → caps 前置校验(-ENOTSUP) →
     *          登记打开态节点(refs++，写意图记 writers) → 分配文件句柄槽 →
     *          加挂载点锁并调用后端 open。成功后返回由句柄池下标编码的 vfs_fd_t。
     *          （VFS_ENABLE_OPEN_GUARD 置 0 时“登记节点”一步不存在）
     * @param path  绝对路径（含挂载前缀），如 "/app/foo.bin"
     * @param flags VFS_O_* 组合
     * @retval >= 0 文件描述符
     * @retval -EINVAL 非法访问模式 / O_RDONLY|O_TRUNC
     * @retval -EROFS  只读挂载点上的写意图
     * @retval -ENOTSUP 后端不支持 APPEND/TRUNC
     * @retval -ENFILE 文件句柄池或打开态节点表耗尽
     * @retval -EBUSY  同文件写冲突（仅 VFS_ENABLE_FILE_LOCK；同一路径已有写意图实例）
     */
    vfs_fd_t vfs_open(const char *path, int flags);

    /**
     * @brief 关闭文件句柄
     * @param fd vfs_open 返回的文件描述符
     * @return 0 成功；-EBADF 非法 fd，< 0 其他负 errno
     */
    int vfs_close(vfs_fd_t fd);

    /**
     * @brief 读取：返回读取字节数，< 0 为错误
     * @param fd  文件描述符
     * @param buf 输出缓冲区（不能为 NULL）
     * @param n   期望读取字节数
     * @return >= 0 实际读取字节数（0 表示 EOF）；< 0 负 errno
     */
    int32_t vfs_read(vfs_fd_t fd, void *buf, size_t n);

    /**
     * @brief 写入：返回写入字节数，< 0 为错误
     * @param fd  文件描述符
     * @param buf 数据缓冲区（不能为 NULL）
     * @param n   期望写入字节数
     * @return >= 0 实际写入字节数；< 0 负 errno
     */
    int32_t vfs_write(vfs_fd_t fd, const void *buf, size_t n);

    /**
     * @brief 移动文件偏移
     * @param fd     文件描述符
     * @param off    目标偏移（相对 whence）
     * @param whence VFS_SEEK_SET/CUR/END
     * @return >= 0 新的绝对偏移；< 0 负 errno
     */
    int32_t vfs_lseek(vfs_fd_t fd, int32_t off, int whence);

    /**
     * @brief 获取当前文件偏移
     * @param fd 文件描述符
     * @return >= 0 当前偏移；< 0 负 errno（后端无 tell 时 -ENOTSUP）
     */
    int32_t vfs_tell(vfs_fd_t fd);

    /**
     * @brief 刷缓存（把未落盘数据写回介质）
     * @param fd 文件描述符
     * @return 0 成功；后端无 sync 时也返回 0；< 0 负 errno
     */
    int vfs_sync(vfs_fd_t fd);

    /**
     * @brief 定位读（等价 lseek(fd,off,SEEK_SET)+read）
     * @note 与 POSIX pread 语义不同：**会改变文件当前偏移**。连续按偏移读时请递增 off。
     */
    int32_t vfs_pread(vfs_fd_t fd, void *buf, size_t n, int32_t off);

    /**
     * @brief 截断/扩展打开的文件到 len 字节（对齐 POSIX ftruncate）
     * @details 前置校验：fd 须以写意图打开（否则 -EINVAL）；len < 0 → -EINVAL；
     *          只读挂载点 → -EROFS；后端无 VFS_CAP_TRUNCATE 或无 truncate 回调 →
     *          -ENOTSUP。后端可只支持截断到 0（如 rawflash，其余长度 -ENOTSUP）。
     * @param fd  文件描述符（须以写意图打开）
     * @param len 目标长度（字节）
     * @return 0 成功；< 0 负 errno
     */
    int vfs_truncate(vfs_fd_t fd, int32_t len);

/* ================================================================
 *  文件系统级操作
 * ================================================================ */

    /**
     * @brief 查询文件/目录状态
     * @param path 绝对路径（含挂载前缀）；为挂载点根时返回目录
     * @param st   输出状态（不能为 NULL）
     * @return 0 成功；< 0 负 errno
     */
    int vfs_stat(const char *path, vfs_stat_t *st);

    /**
     * @brief 删除文件
     * @param path 绝对路径（不能为挂载点根）
     * @return 0 成功；< 0 负 errno（-EROFS/-ENOTSUP/-EBUSY/-EINVAL 等）
     * @note **打不开的路径不允许删**：若还有打开句柄（含只读）则返回 -EBUSY，
     *       否则各后端行为不一（littlefs 允许、rawflash 直接擦分区）。
     *       该保护由 VFS_ENABLE_OPEN_GUARD 提供；置 0 时此检查不存在。
     */
    int vfs_unlink(const char *path);

    /**
     * @brief 查询某个路径当前是否被打开（诊断/测试用）
     * @details 以 (挂载点, 规范化相对路径) 为键查打开态节点表，与打开方式无关
     *          （只读打开也算打开）。仅跟踪**文件**句柄，目录句柄不登记。
     * @param path 绝对路径（含挂载前缀；允许 //、.、..、尾斜杠）
     * @return 1 有打开实例；0 没有（含路径非法/未挂载）；
     *         VFS_ENABLE_OPEN_GUARD=0 时恒为 0
     */
    int vfs_is_open(const char *path);

    /**
     * @brief 创建目录（后端不支持则 -ENOTSUP）
     * @param path 绝对路径（不能为挂载点根）
     * @return 0 成功；< 0 负 errno
     */
    int vfs_mkdir(const char *path);

#if VFS_ENABLE_RENAME
    /**
     * @brief 重命名文件/目录
     * @param from 源绝对路径（不能为 NULL）
     * @param to   目标绝对路径（不能为 NULL，须与 from 在同一挂载点）
     * @return 0 成功；< 0 负 errno（跨挂载点 -EINVAL，源/目标被打开 -EBUSY）
     */
    int vfs_rename(const char *from, const char *to);
#endif

#if VFS_ENABLE_STATVFS
    /**
     * @brief 查询卷容量
     * @param path 绝对路径（用于解析挂载点）
     * @param st   输出容量统计（不能为 NULL）
     * @return 0 成功；< 0 负 errno
     */
    int vfs_statvfs(const char *path, vfs_statvfs_t *st);
#endif

/* ================================================================
 *  目录操作（VFS_ENABLE_DIR）
 * ================================================================ */
#if VFS_ENABLE_DIR
    /**
     * @brief 打开目录，返回目录描述符
     * @param path 绝对路径（含挂载前缀）
     * @return >= 0 目录描述符；< 0 负 errno
     */
    vfs_fd_t vfs_opendir(const char *path);

    /**
     * @brief 读下一个目录项
     * @param fd  目录描述符
     * @param ent 输出目录项（不能为 NULL）
     * @return 1 有项，0 结束，< 0 负 errno
     */
    int vfs_readdir(vfs_fd_t fd, vfs_dirent_t *ent);

    /**
     * @brief 关闭目录
     * @param fd 目录描述符
     * @return 0 成功；-EBADF 非法 fd，< 0 其他负 errno
     */
    int vfs_closedir(vfs_fd_t fd);
#endif

    /**
     * @brief 按类型 ID 查后端（诊断/测试用）
     * @param fstype VFS_FSTYPE_*
     * @return 命中返回后端虚函数表指针，未注册返回 NULL
     */
    const vfs_fs_ops_t *vfs_fstype_lookup(uint8_t fstype);

    /**
     * @brief 遍历已挂载卷（诊断/工具用，只读）
     *
     * 供 shell、生产测试等需要的“列出挂载点”场景：从 idx=0 开始递增直到
     * 返回 0。本接口不分配任何资源，调用方自带循环变量。
     *
     * 只遍历**已挂载**的卷："已配置未挂载"的槽位（mount 失败 / 已卸载）不计入。
     *
     * @param idx       遍历下标（从 0 开始）
     * @param mnt_point 输出挂载点字符串（如 "/lfs"）；可为 NULL。指向 core 内部的
     *                  **装配层原始字符串**（非副本），格式见 vfs_mount_t::mnt_point
     * @param fstype    输出 vfs_fstype_t；可为 NULL
     * @param flags     输出 VFS_MNT_* 标志；可为 NULL
     * @retval 1 命中，输出参数已填充
     * @retval 0 idx 越界，遍历结束
     *
     * @note 只读且不加锁（与 vfs_fstype_lookup 同级）：挂载点表在启动阶段
     *       固定，运行期只读安全；仅适合 shell/诊断这类非装配场景。
     */
    int vfs_mount_get(size_t idx, const char **mnt_point, uint8_t *fstype, uint8_t *flags);

#ifdef __cplusplus
}
#endif

#endif /* VFS_H */
