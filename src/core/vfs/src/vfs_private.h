/**
 * @file vfs_private.h
 * @brief VFS 内部结构 —— 只有 core 与各 backend 可见（公共 API 见 vfs.h）
 *
 * 分层动机（对齐 rt-thread dfs 的 include/ + dfs_private.h 切法）：
 *  - **公共头 vfs.h**：句柄类型、打开标志、errno 约定、挂载配置、全部 API 原型。
 *    上层（log_file / file_transfer / stdio 适配 / 应用）只需要这些，改内部布局
 *    不必重编它们，也不会把句柄池与挂载点内存布局暴露给业务代码。
 *  - **本文件**：会话对象 / 挂载点 / 两张虚函数表。凡是 backend 要读写
 *    mp->fs_ctx、f->priv 或填一张 vfs_fs_ops_t 的地方，都必须包含它。
 *
 * @note 四个类型的 typedef（vfs_obj_t / vfs_mount_t / vfs_file_ops_t /
 *       vfs_fs_ops_t）留在 vfs.h，本文件只补完 struct 定义 —— 这样
 *       “面向指针的 API 声明”与“结构体布局”各在一边，且不必重复 typedef。
 *
 * @warning 本文件不属于对外接口。文件系统后端的**扩展契约**确实是
 *          @ref vfs_fs_ops_t / @ref vfs_file_ops_t（新增 FS = 填这两张表），
 *          但表内字段会随核心演进，外部后端应连同本文件一起版本对齐。
 */

#ifndef VFS_PRIVATE_H
#define VFS_PRIVATE_H

#include "vfs.h"

#ifdef __cplusplus
extern "C"
{
#endif

    /**
     * @brief 会话对象（core 持有，传给 backend）—— 文件与目录**共用**一个类型
     *
     * backend 在 open/opendir 时填充 priv 指向自己的私有句柄；文件/目录的区分
     * 由 core 的句柄种类给出（core 只把对应回调派给对应种类），会话对象本身
     * 不需要知道自己是哪种——所以不再有 vfs_file_t / vfs_dir_t 两个同构类型。
     */
    struct vfs_obj
    {
        struct vfs_mount *mp; /**< 所属挂载点 */
        void *priv;           /**< backend 私有句柄（文件或目录） */
    };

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
    struct vfs_mount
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
    };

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
    struct vfs_file_ops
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
    };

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
    struct vfs_fs_ops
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
    };

#ifdef __cplusplus
}
#endif

#endif /* VFS_PRIVATE_H */
