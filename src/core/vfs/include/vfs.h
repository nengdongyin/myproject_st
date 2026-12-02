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
 *    按编译开关换一张 fops，也可以在多个卷/后端间共享一张（两表**定义**在 vfs_private.h，见其注释）。
 *  - **挂载点命名空间**：路径 → 挂载点（最长前缀）→ 后端实例。分区归属由
 *    挂载绑定决定，不在打开时解析路径。
 *  - **路径规范化**：core 解析前折叠 '//'、消 '.' 与 '..'（不越过根）、去尾部
 *    '/'，后端只见规范化后的相对路径（挂载点根统一为 "/"）。
 *  - **句柄池**：静态池，零堆。文件与目录共用一张句柄池，按种类各自限额。
 *
 * @section layout 目录分层
 * @verbatim
 *   include/     对外门面：vfs.h(本文件) / vfs_config.h / vfs_bdev.h /
 *                storage_drv.h / storage_config.h —— 上层只包含这里
 *   src/         核心实现 + 内部结构：vfs_core.c / vfs_bdev.c / vfs_shell.c /
 *                vfs_private.h(会话对象、挂载点、两张虚函数表)
 *   filesystems/ 每个后端一个目录：littlefs/ fatfs/ rawflash/
 *   bdev/        介质层（dfs 无对应物，对应 rt-thread 的 block device 层）：
 *                storage_config.c(装配表) / storage_drv_fal.* / storage_drv_sd.*
 *   port/        libc 适配（dfs 无对应物）：vfs_stdio_newlib.c / vfs_stdio_armcc.c
 * @endverbatim
 * 编译期需要三个搜索根（见 .cproject / .port/args.rsp）：
 *   -I src/core/vfs          根：供 "filesystems/&lt;fs&gt;/xxx.h"、"bdev/xxx.h" 限定引用
 *   -I src/core/vfs/include  公共头（vfs.h 一族）
 *   -I src/core/vfs/src      内部头（vfs_private.h）
 * 后端不再逐个目录加 -I，故"多一个后端"不增加构建配置项。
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

    /* ---- 前向声明 ----
     *
     * 四个内部结构（vfs_obj / vfs_mount / vfs_file_ops / vfs_fs_ops）的**定义**
     * 位于 src/vfs_private.h：只有 core 与各 backend 需要它们；使用本公共头的
     * 上层（log / file_transfer / stdio 适配 / 测试）只见句柄与 API，不见内部
     * 布局。此处保留 typedef，使旧代码仍可按 vfs_xxx_t 书写指针。 */
    struct vfs_mount;
    struct vfs_obj;
    struct vfs_fs_ops;
    struct vfs_file_ops;
    typedef struct vfs_obj vfs_obj_t;
    typedef struct vfs_mount vfs_mount_t;
    typedef struct vfs_fs_ops vfs_fs_ops_t;
    typedef struct vfs_file_ops vfs_file_ops_t;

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
