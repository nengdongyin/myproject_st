/**
 * @file vfs_config.h
 * @brief VFS 编译期配置 —— 容量上限与特性开关
 *
 * 所有上限均为编译期常量，配合静态池实现"零堆"分配。
 * 每个宏都可用编译参数（-D）在具体工程中覆盖，无需改本文件。
 *
 * 约定：默认值面向"轻量嵌入式"，非必要特性一律默认关闭以省 ROM/RAM。
 */

#ifndef VFS_CONFIG_H
#define VFS_CONFIG_H

/* ================================================================
 *  容量上限（静态池尺寸）
 * ================================================================ */

/** @brief 最大挂载点数（每挂载点占一个 vfs_mount_t + 一把锁） */
#ifndef VFS_MAX_MOUNTS
#define VFS_MAX_MOUNTS        8
#endif

/** @brief 最大文件系统类型注册槽 */
#ifndef VFS_MAX_TYPES
#define VFS_MAX_TYPES         6
#endif

/** @brief 最大同时打开文件数（文件句柄池） */
#ifndef VFS_MAX_OPEN_FILES
#define VFS_MAX_OPEN_FILES    6
#endif

/** @brief 最大同时打开目录数（目录句柄池） */
#ifndef VFS_MAX_OPEN_DIRS
#define VFS_MAX_OPEN_DIRS     8
#endif

/**
 * @brief 最大打开态节点数（节点 = 一条被打开的挂载点内相对路径）
 *
 * 节点表给 unlink/rename 提供“路径正被打开”判定，也给写冲突检测做记账。
 * 默认取 VFS_MAX_OPEN_FILES：同时被打开的**不同路径**不可能多于打开句柄数。
 * 每节点开销 ≈ 8 + VFS_PATH_MAX 字节（键就是路径字符串），全关需 VFS_ENABLE_OPEN_GUARD=0。
 */
#ifndef VFS_MAX_NODES
#define VFS_MAX_NODES         VFS_MAX_OPEN_FILES
#endif

/** @brief 最大块设备（分区切片）注册数 */
#ifndef VFS_MAX_BDEVS
#define VFS_MAX_BDEVS         8
#endif

/** @brief 最大物理存储设备（介质）数上限（如整块 flash / 整张 SD；每设备可切多个 bdev） */
#ifndef VFS_MAX_STORAGES
#define VFS_MAX_STORAGES      4
#endif

/** @brief 文件名最大长度（不含 '\\0'） */
#ifndef VFS_NAME_MAX
#define VFS_NAME_MAX          63
#endif

/** @brief 路径/挂载点最大长度（含 '\\0'） */
#ifndef VFS_PATH_MAX
#define VFS_PATH_MAX          128
#endif

/* ================================================================
 *  特性开关（编译期裁剪）
 * ================================================================ */

/** @brief 目录操作（opendir/readdir/closedir）。嵌入式少用，但保留 */
#ifndef VFS_ENABLE_DIR
#define VFS_ENABLE_DIR            1
#endif

/** @brief 动态挂载（vfs_mount/vfs_unmount）。默认关，静态表为主 */
#ifndef VFS_ENABLE_DYNAMIC_MOUNT
#define VFS_ENABLE_DYNAMIC_MOUNT  0
#endif

/** @brief rename 操作 */
#ifndef VFS_ENABLE_RENAME
#define VFS_ENABLE_RENAME         1
#endif

/** @brief statvfs（卷容量查询） */
#ifndef VFS_ENABLE_STATVFS
#define VFS_ENABLE_STATVFS        1
#endif

/** @brief 同文件写冲突检测（同一路径不允许两个写意图实例） */
#ifndef VFS_ENABLE_FILE_LOCK
#define VFS_ENABLE_FILE_LOCK      0
#endif

/**
 * @brief 打开态记账（节点表）
 *
 * 置 1：每个被打开的文件路径登记一个节点（引用计数），因此
 *   - unlink / rename 命中“正被打开”的路径会返回 -EBUSY；
 *   - 对外提供 vfs_is_open()；
 *   - VFS_ENABLE_FILE_LOCK 的写冲突检测也落在节点上。
 * 置 0：不分配节点表（省 VFS_MAX_NODES × (8 + VFS_PATH_MAX) 字节），
 *       但 unlink/rename 不再有打开态保护，vfs_is_open() 恒为 0。
 */
#ifndef VFS_ENABLE_OPEN_GUARD
#define VFS_ENABLE_OPEN_GUARD     1
#endif

#if VFS_ENABLE_FILE_LOCK && !VFS_ENABLE_OPEN_GUARD
#error "VFS_ENABLE_FILE_LOCK 依赖 VFS_ENABLE_OPEN_GUARD（写冲突记账落在节点表上）"
#endif

/** @brief stdio 适配层（_open_r / _sys_open 等） */
#ifndef VFS_ENABLE_STDIO
#define VFS_ENABLE_STDIO          1
#endif

/**
 * @brief 文件系统 shell 命令集（vfs_shell.c: pwd/cd/ls/cat/hexdump/...）
 *
 * 置 1 后把 vfs_shell.c 纳入构建。命令全部经 shell_api.h 门面注册, 因此与
 * shell 后端无关; 若 SHELL_BACKEND_NONE 生效, 本模块自动编译为空。
 *
 * @note 只影响“是否提供命令”, 不改变 VFS 内核行为。
 */
#ifndef VFS_ENABLE_SHELL
#define VFS_ENABLE_SHELL          1
#endif

/** @brief 多任务保护：每挂载点互斥锁 */
#ifndef VFS_ENABLE_MP_LOCK
#define VFS_ENABLE_MP_LOCK        1
#endif

/**
 * @brief SD 卡介质驱动（默认关：需 Zephyr 磁盘驱动 + STORAGE_SD_DISK_NAME 匹配）
 *
 * 置 1 后把 storage_drv_sd.c 纳入构建（把 Zephyr disk_access 封装为 vfs_storage_t）。
 * 依赖工程先启用一个磁盘驱动（SDMMC / SPI SD）并在 devicetree 给出对应盘名。
 */
#ifndef VFS_ENABLE_SD
#define VFS_ENABLE_SD             0
#endif

/**
 * @brief FatFs 后端（默认关：需工程先引入 FatFs 库 + SD 块设备）
 *
 * 置 1 后把 vfs_fatfs.c 纳入构建；FatFs 缺失时保持 0。
 */
#ifndef VFS_ENABLE_FATFS
#define VFS_ENABLE_FATFS          0
#endif

/**
 * @brief littlefs 后端 (默认开: 本工程的主文件系统, /lfs 挂载点由它提供)
 *
 * 置 1 后把 vfs_littlefs.c 纳入构建, 并保留 storage_config 挂载表里的
 * STORAGE_MNT_FILES (/lfs)。置 0 时该后端的整份文件与虚函数表都不参与编译,
 * 挂载表里也不再有 littlefs 条目。
 *
 * @note 置 0 前先确认没人依赖 /lfs: core/log/log_file.h 的 LOG_FILE_PATH
 *       与 core/file_transfer 的默认收发路径都以 STORAGE_MNT_FILES 为根,
 *       这些模块必须同时关闭或改指向别的挂载点。
 */
#ifndef VFS_ENABLE_LFS
#define VFS_ENABLE_LFS            1
#endif

#endif /* VFS_CONFIG_H */
