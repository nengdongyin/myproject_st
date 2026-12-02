/**
 * @file vfs_core.c
 * @brief VFS 核心 —— 注册表 / 挂载 / 路径解析 / 句柄池 / 分派
 *
 * 本文件是 VFS 的中枢，但与具体文件系统完全解耦：只认 @ref vfs_fs_ops_t。
 *
 * @section flow open 流程
 * @code
 *   vfs_open("/app/foo.txt")
 *     → vfs_resolve()  先 path_normalize()（折叠 '//'、消 '.'/'..'、去尾 '/'）
 *     → vfs_resolve()  最长前缀匹配挂载点 "/app"，得相对路径 "foo.txt"
 *     → caps/RO 前置校验（不支持 → -ENOTSUP / 只读 → -EROFS）
 *     → 分配句柄槽 + 加挂载点锁
 *     → backend->open(file, "foo.txt", flags)
 * @endcode
 *
 * @section error_contract 不支持的操作
 * 可选回调为 NULL，或 caps 缺位（如 rawflash 的 APPEND）时，core 在调用
 * backend **之前**统一返回 -ENOTSUP，无需各 backend 自查。
 */

#include "vfs.h"
#include "vfs_private.h" /* vfs_obj / vfs_mount / 两张虚函数表 */
#include <string.h>
#include <errno.h>

#if VFS_ENABLE_MP_LOCK
#include "port.h"
#define VFS_LOCK_CREATE()   ((void *)sys_mutex_create())
#define VFS_LOCK_DESTROY(l) sys_mutex_destroy((sys_mutex_t *)(l))
#define VFS_LOCK(l)         sys_mutex_lock((sys_mutex_t *)(l))
#define VFS_UNLOCK(l)       sys_mutex_unlock((sys_mutex_t *)(l))
#else
#define VFS_LOCK_CREATE()   ((void *)0)
#define VFS_LOCK_DESTROY(l) ((void)0)
#define VFS_LOCK(l)         ((void)0)
#define VFS_UNLOCK(l)       ((void)0)
#endif

/* ================================================================
 *  内部数据结构
 * ================================================================ */

/** @brief 句柄种类：文件 */
#define VFS_KIND_FILE 0
/** @brief 句柄种类：目录 */
#define VFS_KIND_DIR  1

typedef struct vfs_node vfs_node_t; /**< 打开态节点（定义见下方节点表） */

/**
 * @brief 一个打开句柄（文件或目录）
 *
 * 文件与目录共用同一个句柄类型与同一个池：两者的差别只有“用哪组回调”，
 * 那由 kind 给出；会话对象 obj（mp + priv）完全同构，无需双份。
 */
typedef struct vfs_handle
{
    uint8_t used;             /**< 槽位占用标记 */
    uint8_t kind;             /**< VFS_KIND_FILE / VFS_KIND_DIR */
    uint8_t node_write;       /**< 1=本句柄以写意图打开（节点写计数用） */
    int oflags;               /**< 打开时的 VFS_O_* 原始标志 */
    vfs_obj_t obj;            /**< 会话对象（mp + priv）：文件/目录共用；后端表即 obj.mp->fs */
    vfs_node_t *node;         /**< 文件名下登记的打开态节点（OPEN_GUARD 关时恒 NULL） */
} vfs_handle_t;

/** @brief 文件系统类型注册项 */
typedef struct
{
    uint8_t used;              /**< 槽位占用标记 */
    uint8_t fstype;            /**< VFS_FSTYPE_* 类型 ID */
    const vfs_fs_ops_t *ops;   /**< 后端虚函数表指针 */
} vfs_reg_entry_t;

/** @brief 块设备注册项 */
typedef struct
{
    const char *name;          /**< 块设备全局唯一名字 */
    const vfs_bdev_t *bdev;    /**< 分区切片指针 */
} vfs_bdev_entry_t;

/**
 * @brief 打开句柄总槽数（文件 + 目录共用一个池，靠 kind 区分）
 *
 * 上限仍是二者之和：VFS_MAX_OPEN_FILES / VFS_MAX_OPEN_DIRS 各自的上限由
 * g_nfiles / g_ndirs 计数单独卡住（见 handle_alloc），因此合并池后**不会**
 * 出现“文件把目录额度占完”的语义变化，也不会把后端各自的静态池挤爆。
 */
#define VFS_MAX_HANDLES (VFS_MAX_OPEN_FILES + VFS_MAX_OPEN_DIRS)

/* ---- 全局状态（全部静态池，零堆） ---- */
/** @brief 文件系统类型注册表（静态池） */
static vfs_reg_entry_t g_registry[VFS_MAX_TYPES];
/** @brief 块设备注册表（静态池） */
static vfs_bdev_entry_t g_bdevs[VFS_MAX_BDEVS];
/** @brief 已注册块设备个数 */
static int g_bdev_n;
/** @brief 块设备切片静态池（表驱动注册用：register 存指针，须具静态生命周期） */
static vfs_bdev_t g_bdev_pool[VFS_MAX_BDEVS];
/** @brief 已用 bdev 池槽数 */
static int g_bdev_pool_n;
/**
 * @brief 挂载点表（静态池）—— 已配置未挂载 / 已挂载两种状态共用这一张表
 *
 * 槽位在 mount 时分配并**永久保留**直到 vfs_deinit：即使后端 mount 失败也留着
 * （fs == NULL），这样 vfs_format 仍能按路径反查 fstype/storage_dev，后续可重试挂载。
 * 原先为此单独维护的 g_mnt_cfgs 注册表已并入本表。
 */
static vfs_mount_t g_mounts[VFS_MAX_MOUNTS];
/** @brief 打开句柄池（静态池，零堆：文件与目录共用） */
static vfs_handle_t g_handles[VFS_MAX_HANDLES];
/** @brief 已用文件句柄数（卡 VFS_MAX_OPEN_FILES） */
static int g_nfiles;
/** @brief 已用目录句柄数（卡 VFS_MAX_OPEN_DIRS） */
static int g_ndirs;
/** @brief 核心锁：保护注册表/句柄池的短临界区 */
static void *g_core_lock;
/** @brief 已初始化标志（vfs_init 幂等判断） */
static int g_inited;

/* ================================================================
 *  内部辅助
 * ================================================================ */

/** @brief 在类型注册表中按 ID 查找后端虚函数表 */
static const vfs_fs_ops_t *registry_find(uint8_t fstype)
{
    for (int i = 0; i < VFS_MAX_TYPES; i++)
    {
        if (g_registry[i].used && g_registry[i].fstype == fstype)
            return g_registry[i].ops;
    }
    return NULL;
}

/** @brief 在块设备注册表中按名字查找分区切片 */
static const vfs_bdev_t *bdev_find(const char *name)
{
    if (!name)
        return NULL;
    for (int i = 0; i < g_bdev_n; i++)
    {
        if (strcmp(g_bdevs[i].name, name) == 0)
            return g_bdevs[i].bdev;
    }
    return NULL;
}

/** @brief 规范化挂载点长度（去掉尾部 '/'，至少保留根 '/'） */
static size_t mnt_point_norm_len(const char *p)
{
    size_t l = strlen(p);
    while (l > 1 && p[l - 1] == '/')
        l--;
    return l;
}

/**
 * @brief 按挂载点查挂载槽（**含"已配置未挂载"槽**；容忍尾部 '/'）
 * @details 唯一的挂载点查找入口：mount 查重、vfs_unmount、vfs_format 都走这里，
 *          需要区分状态时由调用方看返回槽的 @c fs 是否为 NULL。
 * @return 命中槽指针；未配置返回 NULL
 */
static vfs_mount_t *mount_slot_find(const char *mnt_point)
{
    if (!mnt_point)
        return NULL;
    size_t plen = mnt_point_norm_len(mnt_point);
    for (int i = 0; i < VFS_MAX_MOUNTS; i++)
    {
        if (g_mounts[i].used && (size_t)g_mounts[i].mnt_len == plen &&
            strncmp(g_mounts[i].mnt_point, mnt_point, plen) == 0)
            return &g_mounts[i];
    }
    return NULL;
}

/**
 * @brief 由句柄指针编码出 vfs_fd_t（= 池下标，文件/目录同一命名空间）
 * @note 目录与文件共用一张池后，fd 就是裸下标：小整数、无高位魔法位，
 *       对 select/stdio 适配都更友好。
 */
static vfs_fd_t fd_of(const vfs_handle_t *h)
{
    return (vfs_fd_t)(h - g_handles);
}

/**
 * @brief 校验并取回 fd 对应的句柄
 * @param fd        vfs_fd_t 描述符
 * @param want_kind 期望的句柄种类（VFS_KIND_FILE/VFS_KIND_DIR）
 * @return 有效句柄指针；种类不匹配/越界/未占用返回 NULL
 */
static vfs_handle_t *handle_get(vfs_fd_t fd, uint8_t want_kind)
{
    if (fd < 0 || (uint32_t)fd >= (uint32_t)VFS_MAX_HANDLES)
        return NULL;
    vfs_handle_t *h = &g_handles[fd];
    return (h->used && h->kind == want_kind) ? h : NULL;
}

/**
 * @brief 在共用句柄池中分配一个空闲槽（返回前已置 used=1 并清零）
 * @param kind VFS_KIND_FILE / VFS_KIND_DIR
 * @return 分配成功返回句柄指针；**该种类的额度**已满（-ENFILE）返回 NULL
 */
static vfs_handle_t *handle_alloc(uint8_t kind)
{
    int *n_kind = (kind == VFS_KIND_DIR) ? &g_ndirs : &g_nfiles;
    int kind_cap = (kind == VFS_KIND_DIR) ? VFS_MAX_OPEN_DIRS : VFS_MAX_OPEN_FILES;

    VFS_LOCK(g_core_lock);
    if (*n_kind >= kind_cap)
    {
        VFS_UNLOCK(g_core_lock);
        return NULL;
    }
    for (int i = 0; i < VFS_MAX_HANDLES; i++)
    {
        if (!g_handles[i].used)
        {
            memset(&g_handles[i], 0, sizeof(g_handles[i]));
            g_handles[i].used = 1;
            g_handles[i].kind = kind;
            (*n_kind)++;
            VFS_UNLOCK(g_core_lock);
            return &g_handles[i];
        }
    }
    VFS_UNLOCK(g_core_lock);
    return NULL;
}

/** @brief 释放句柄槽（计数减一后清零归还池） */
static void handle_free(vfs_handle_t *h)
{
    if (!h)
        return;
    VFS_LOCK(g_core_lock);
    if (h->kind == VFS_KIND_DIR)
        g_ndirs--;
    else
        g_nfiles--;
    memset(h, 0, sizeof(*h));
    VFS_UNLOCK(g_core_lock);
}

/**
 * @brief 取句柄所属后端的**对象级**虚函数表（fops）
 *
 * 句柄不自己存 fops：唯一真相是 obj.mp->fs->fops。句柄有效 ⇒ obj.mp 有效；
 * 而 obj.mp->fs 仅在"已配置未挂载"槽为 NULL，那种槽不可能有句柄（vfs_resolve
 * 会跳过它），故正常路径下返回值非 NULL。
 */
static inline const vfs_file_ops_t *h_fops(const vfs_handle_t *h)
{
    const vfs_fs_ops_t *fs = h->obj.mp->fs;
    return fs ? fs->fops : NULL;
}

/* ================================================================
 *  打开态节点表（VFS_ENABLE_OPEN_GUARD）
 *
 *  这是一个"记账型 vnode"：**不共享后端句柄**，只按 (挂载点, 规范相对路径)
 *  记一条节点，记两个计数：
 *    - refs    ：该路径的打开实例数（含只读）；归零即回收节点；
 *    - writers ：其中写意图实例数（VFS_ENABLE_FILE_LOCK 用它挡第二个写者）。
 *
 *  它解决的问题：
 *    1) unlink / rename 命中"正被打开"的路径 → -EBUSY。后端对"删除被打开的
 *       文件"各行其是（littlefs 允许、rawflash 直接擦分区），core 统一兜住；
 *    2) 对外提供 vfs_is_open()（诊断/测试用）；
 *    3) 取代了原先独立的 g_flocks 表：少一张表、少一套两遍扫描，且从只跟踪
 *       "写打开"扩展到跟踪全部打开态。
 *
 *  局限（阶段 A，刻意为之）：节点不持有后端实例，同一路径被打开两次仍占用
 *  两个句柄槽与两份后端 cache；目录句柄不登记（VFS 无 rmdir，删目录由后端定）。
 *
 *  **不变式：节点存在 ⇒ 至少有一个句柄引用它**。每次 node_acquire 成功后必须
 *  在三条路径之一归还：open 失败回滚、vfs_close、vfs_deinit。若将来新增路径
 *  直接 handle_free 文件句柄而不调 node_release，该不变式就破了（表现为
 *  unlink 误报 -EBUSY）。
 * ================================================================ */
#if VFS_ENABLE_OPEN_GUARD
struct vfs_node
{
    uint8_t used;               /**< 槽位占用标记 */
    uint8_t refs;               /**< 打开实例数 */
    uint8_t writers;            /**< 其中的写意图实例数 */
    vfs_mount_t *mp;            /**< 所属挂载点（键的一部分） */
    char rel[VFS_PATH_MAX];     /**< 挂载点内规范相对路径（键；挂载点根为 "/"） */
};

/** @brief 打开态节点表（静态池，零堆） */
static vfs_node_t g_nodes[VFS_MAX_NODES];

/** @brief 在节点表中查 (mp, rel)；调用方须已持核心锁 */
static vfs_node_t *node_find_locked(vfs_mount_t *mp, const char *rel)
{
    for (int i = 0; i < VFS_MAX_NODES; i++)
        if (g_nodes[i].used && g_nodes[i].mp == mp && strcmp(g_nodes[i].rel, rel) == 0)
            return &g_nodes[i];
    return NULL;
}

/**
 * @brief 登记一次打开（命中则 refs++，未命中则新建节点）
 * @param mp         挂载点
 * @param rel        挂载点内规范相对路径
 * @param want_write 1=写意图
 * @param out        输出节点指针
 * @return 0 成功；-EBUSY 写冲突（仅 VFS_ENABLE_FILE_LOCK）；-ENFILE 节点表满
 */
static int node_acquire(vfs_mount_t *mp, const char *rel, int want_write, vfs_node_t **out)
{
    VFS_LOCK(g_core_lock);
    vfs_node_t *n = node_find_locked(mp, rel);
    if (n)
    {
#if VFS_ENABLE_FILE_LOCK
        if (want_write && n->writers > 0)
        {
            VFS_UNLOCK(g_core_lock);
            return -EBUSY; /* 同一路径已有写意图实例在跑 */
        }
#endif
    }
    else
    {
        for (int i = 0; i < VFS_MAX_NODES; i++)
        {
            if (!g_nodes[i].used)
            {
                n = &g_nodes[i];
                memset(n, 0, sizeof(*n));
                n->used = 1;
                n->mp = mp;
                strncpy(n->rel, rel, VFS_PATH_MAX - 1);
                n->rel[VFS_PATH_MAX - 1] = '\0';
                break;
            }
        }
        if (!n)
        {
            VFS_UNLOCK(g_core_lock);
            return -ENFILE; /* 节点表满 */
        }
    }
    n->refs++;
    if (want_write)
        n->writers++;
    VFS_UNLOCK(g_core_lock);
    *out = n;
    return 0;
}

/** @brief 注销一次打开（refs--，归零回收节点） */
static void node_release(vfs_node_t *n, int was_write)
{
    if (!n)
        return;
    VFS_LOCK(g_core_lock);
    if (was_write && n->writers > 0)
        n->writers--;
    if (n->refs > 0)
        n->refs--;
    if (n->refs == 0)
        memset(n, 0, sizeof(*n));
    VFS_UNLOCK(g_core_lock);
}

/** @brief 该 (mp, rel) 当前是否有打开的实例 */
static int node_is_open(vfs_mount_t *mp, const char *rel)
{
    VFS_LOCK(g_core_lock);
    int open = (node_find_locked(mp, rel) != NULL);
    VFS_UNLOCK(g_core_lock);
    return open;
}

#else /* !VFS_ENABLE_OPEN_GUARD */

static inline int node_acquire(vfs_mount_t *mp, const char *rel, int want_write, vfs_node_t **out)
{
    (void)mp;
    (void)rel;
    (void)want_write;
    *out = NULL;
    return 0;
}

static inline void node_release(vfs_node_t *n, int was_write)
{
    (void)n;
    (void)was_write;
}

static inline int node_is_open(vfs_mount_t *mp, const char *rel)
{
    (void)mp;
    (void)rel;
    return 0;
}

#endif /* VFS_ENABLE_OPEN_GUARD */

/**
 * @brief 规范化绝对路径（就地写入调用方缓冲）
 * @details 折叠重复 '/'、消除 '.' 段、按栈弹方式消除 '..' 段（**不越过根**）、
 *          去掉尾部 '/'；输出保证以 '/' 开头且长度 ≤ VFS_PATH_MAX-1。
 *          规范化放在**挂载点解析之前**，故 "/lfs/../foo" 会先变成 "/foo"
 *          再匹配挂载点，不会把 '..' 透给后端、也不会跨挂载点越界。
 * @param in  待规范化的路径（必须以 '/' 开头）
 * @param out 输出缓冲（VFS_PATH_MAX 字节）
 * @return 0 成功；-EINVAL 参数错/非绝对路径/结果超长
 */
static int path_normalize(const char *in, char out[VFS_PATH_MAX])
{
    size_t o = 0;

    if (!in || in[0] != '/')
        return -EINVAL;

    out[o++] = '/';
    const char *s = in;
    while (*s)
    {
        while (*s == '/')
            s++;
        if (!*s)
            break;

        const char *seg = s;
        while (*s && *s != '/')
            s++;
        size_t len = (size_t)(s - seg);

        if (len == 1 && seg[0] == '.')
            continue; /* "./" 直接丢 */
        if (len == 2 && seg[0] == '.' && seg[1] == '.')
        {
            while (o > 1 && out[o - 1] != '/')
                o--;
            if (o > 1)
                o--; /* 同时吃掉上一级的分隔符；根 '/' 不弹 */
            continue;
        }

        if (o > 1)
        {
            if (o + 1 >= VFS_PATH_MAX)
                return -EINVAL;
            out[o++] = '/';
        }
        if (o + len >= VFS_PATH_MAX)
            return -EINVAL;
        memcpy(out + o, seg, len);
        o += len;
    }
    out[o] = '\0';
    return 0;
}

/**
 * @brief 路径解析：规范化 + 最长前缀匹配挂载点
 * @details 先 path_normalize() 再做最长前缀匹配，取能覆盖 path 且前缀最长的
 *          挂载点；同时做边界检查（前缀后必须是 '/' 或 '\0'），避免 "/app2"
 *          误配 "/app"。
 *
 * @param path    绝对路径（必须以 '/' 开头；内部自行规范化）
 * @param norm    调用方提供的规范化缓冲（VFS_PATH_MAX 字节，栈上即可）
 * @param out_mp  输出命中的挂载点
 * @param out_rel 输出挂载点内相对路径：普通路径不带前导 '/'；
 *                **挂载点根本身为字符串 "/"**
 * @return 0 成功，-EINVAL 路径非法，-ENOENT 无匹配挂载点
 */
static int vfs_resolve(const char *path, char norm[VFS_PATH_MAX],
                       vfs_mount_t **out_mp, const char **out_rel)
{
    int rc = path_normalize(path, norm);
    if (rc < 0)
        return rc;

    vfs_mount_t *best = NULL;
    size_t best_len = 0;

    for (int i = 0; i < VFS_MAX_MOUNTS; i++)
    {
        vfs_mount_t *mp = &g_mounts[i];
        if (!mp->used || !mp->fs)
            continue; /* 跳过空闲槽与"已配置未挂载"槽 */

        size_t l = mp->mnt_len;
        if (l < best_len || l == 0)
            continue;
        if (strncmp(norm, mp->mnt_point, l) != 0)
            continue;
        /* 边界检查：前缀之后必须是 '/' 或字符串结束，避免 "/app2" 误配 "/app" */
        char c = norm[l];
        if (c != '\0' && c != '/')
            continue;

        best = mp;
        best_len = l;
    }

    if (!best)
        return -ENOENT;

    const char *rel = norm + best_len;
    if (*rel == '/')
        rel++; /* 跳过分隔符 */

    *out_mp = best;
    *out_rel = (*rel == '\0') ? "/" : rel; /* 挂载点根统一为 "/" */
    return 0;
}

/** @brief 加每挂载点锁（mp->lock），串行化同一卷的后端调用 */
static void mp_lock(vfs_mount_t *mp)
{
    VFS_LOCK(mp->lock);
}

/** @brief 释放每挂载点锁 */
static void mp_unlock(vfs_mount_t *mp)
{
    VFS_UNLOCK(mp->lock);
}

/** @brief 判断打开标志是否含"写意图"（O_WRONLY/O_RDWR） */
static int flags_is_write(int flags)
{
    int acc = flags & 0x3; /* 0=RDONLY 1=WRONLY 2=RDWR */
    return (acc == VFS_O_WRONLY) || (acc == VFS_O_RDWR);
}

/**
 * @brief 挂载单个卷（内部实现，静态表与动态挂载共用）
 * @details 流程：校验挂载点并算出有效长度 → 查后端注册表 → 持核心锁
 *          查重 + 分配/复用挂载槽 → 绑定 bdev 与后端配置 → 建每挂载点锁 →
 *          调用后端 mount() 填充 fs_ctx。
 *
 *          **回滚语义（与旧实现不同）**：挂载失败**不释放槽位**，只把 fs 置回
 *          NULL 并销毁锁 —— 槽位停留在"已配置未挂载"态。这样 vfs_format 仍能按
 *          路径反查到 fstype / storage_dev（SD 乱数据场景），之后可原样重试挂载。
 * @param cfg 挂载配置（不能为 NULL；cfg 本身可临时，但 cfg->mnt_point 指向的字符串
 *            与 cfg->fs_data 指向的对象须覆盖整个挂载期）
 * @return 0 成功；-EINVAL 参数错，-EEXIST 该挂载点已挂载，-ENOSPC 槽/锁耗尽，
 *         -ENOTSUP 类型未注册，< 0 后端 mount 失败的错误码
 */
static int mount_one(const vfs_mount_cfg_t *cfg)
{
    if (!cfg || !cfg->mnt_point || cfg->mnt_point[0] != '/')
        return -EINVAL;

    /* 挂载点有效长度按"去尾部 '/'"计算；字符串本体直接引用装配层，不复制 */
    size_t plen = mnt_point_norm_len(cfg->mnt_point);
    if (plen == 0 || plen >= VFS_PATH_MAX)
        return -EINVAL;

    const vfs_fs_ops_t *ops = registry_find(cfg->fstype);
    if (!ops || !ops->fops || !ops->fops->open)
        return -ENOTSUP; /* 文件系统类型未注册 / 不是有效后端 */

    /*
     * 分配挂载槽（持核心锁，并顺带查重）：
     *   - 命中且已挂载 → -EEXIST；
     *   - 命中但仅"已配置未挂载"（上次 mount 失败）→ 复用该槽重试；
     *   - 未命中 → 取第一个空闲槽。
     */
    vfs_mount_t *mp = NULL;
    VFS_LOCK(g_core_lock);
    for (int i = 0; i < VFS_MAX_MOUNTS; i++)
    {
        if (!g_mounts[i].used || (size_t)g_mounts[i].mnt_len != plen ||
            strncmp(g_mounts[i].mnt_point, cfg->mnt_point, plen) != 0)
            continue;
        if (g_mounts[i].fs)
        {
            VFS_UNLOCK(g_core_lock);
            return -EEXIST; /* 挂载点已挂载 */
        }
        mp = &g_mounts[i]; /* 已配置未挂载：复用槽位（挂载失败后重试的路径） */
        break;
    }
    if (!mp)
    {
        for (int i = 0; i < VFS_MAX_MOUNTS; i++)
        {
            if (!g_mounts[i].used)
            {
                mp = &g_mounts[i];
                break;
            }
        }
    }
    if (mp)
    {
        /* 槽位本身就是"挂载配置记录"：fs == NULL 表示已配置未挂载，供 vfs_format 反查。
         * 身份字段在锁内一次写完，保证不变式 used == 1 ⇒ mnt_point != NULL &&
         * mnt_len > 0（否则 mount_slot_find 可能读到半初始化的槽）。 */
        memset(mp, 0, sizeof(*mp));
        mp->used = 1;
        mp->mnt_point = cfg->mnt_point;
        mp->mnt_len = (uint16_t)plen;
        mp->fstype = cfg->fstype;
        mp->flags = cfg->flags;
        mp->fs_data = cfg->fs_data; /* [in]  装配层配置：mount 只读 */
        mp->fs_ctx = NULL;          /* [out] backend 运行时实例：mount 填充 */
    }
    VFS_UNLOCK(g_core_lock);
    if (!mp)
        return -ENOSPC;

    mp->storage_dev = bdev_find(cfg->bdev_name);

    /* 每挂载点锁（失败时槽位保留为"已配置未挂载"） */
#if VFS_ENABLE_MP_LOCK
    mp->lock = VFS_LOCK_CREATE();
    if (!mp->lock)
        return -ENOSPC;
#endif

    mp->fs = ops; /* 先填表：后端 mount 期间可见；失败时置回 NULL */

    /* 调后端 mount（可选） */
    if (ops->mount)
    {
        int rc = ops->mount(mp);
        if (rc < 0)
        {
            VFS_LOCK_DESTROY(mp->lock);
            mp->lock = NULL;
            mp->fs = NULL; /* 退回"已配置未挂载"态，供 vfs_format 反查 */
            return rc;
        }
    }
    return 0;
}

/* ================================================================
 *  生命周期
 * ================================================================ */

int vfs_init(void)
{
    if (g_inited)
        return 0;

    memset(g_registry, 0, sizeof(g_registry));
    memset(g_bdevs, 0, sizeof(g_bdevs));
    memset(g_bdev_pool, 0, sizeof(g_bdev_pool));
    memset(g_mounts, 0, sizeof(g_mounts));
    memset(g_handles, 0, sizeof(g_handles));
    g_nfiles = 0;
    g_ndirs = 0;
#if VFS_ENABLE_OPEN_GUARD
    memset(g_nodes, 0, sizeof(g_nodes));
#endif
    g_bdev_n = 0;
    g_bdev_pool_n = 0;

    g_core_lock = VFS_LOCK_CREATE();
#if VFS_ENABLE_MP_LOCK
    if (!g_core_lock)
        return -ENOSPC; /* 锁池耗尽：不进入已初始化状态 */
#endif
    g_inited = 1;
    return 0;
}

/**
 * @brief 反初始化 VFS（关闭所有打开句柄、卸载所有挂载点）
 * @details 严格按"先句柄、后挂载"的顺序回收：先遍历共用句柄池，按 kind 分别
 *          调用后端 close/closedir 并释放打开态节点，再逐个调用后端 unmount
 *          释放 fs_ctx，最后销毁所有锁并复位全部静态池。顺序不能颠倒，否则
 *          后端 close/unmount 可能访问已被释放的 mp/fs_ctx。
 */
void vfs_deinit(void)
{
    int i;

    /* 关闭所有打开句柄（文件与目录同一池，按 kind 派发） */
    for (i = 0; i < VFS_MAX_HANDLES; i++)
    {
        vfs_handle_t *h = &g_handles[i];
        if (!h->used)
            continue;
        const vfs_file_ops_t *fop = h->obj.mp ? h_fops(h) : NULL;
        if (h->kind == VFS_KIND_FILE)
        {
            if (fop && fop->close)
                fop->close(&h->obj);
            node_release(h->node, h->node_write);
        }
        else
        {
            if (fop && fop->closedir)
                fop->closedir(&h->obj);
        }
    }
    memset(g_handles, 0, sizeof(g_handles));
    g_nfiles = 0;
    g_ndirs = 0;
#if VFS_ENABLE_OPEN_GUARD
    memset(g_nodes, 0, sizeof(g_nodes)); /* 兜底：正常路径下节点已随 close 全部回收 */
#endif

    /* 卸载所有挂载点（配置槽保留，fs 置空即可视为未挂载） */
    for (i = 0; i < VFS_MAX_MOUNTS; i++)
    {
        vfs_mount_t *mp = &g_mounts[i];
        if (!mp->used)
            continue;
        if (mp->fs && mp->fs->unmount)
            mp->fs->unmount(mp);
        if (mp->lock)
            VFS_LOCK_DESTROY(mp->lock);
    }
    memset(g_mounts, 0, sizeof(g_mounts));
    memset(g_registry, 0, sizeof(g_registry));
    memset(g_bdevs, 0, sizeof(g_bdevs));
    g_bdev_n = 0;

    VFS_LOCK_DESTROY(g_core_lock);
    g_core_lock = NULL;
    g_inited = 0;
}

int vfs_register(uint8_t fstype, const vfs_fs_ops_t *ops)
{
    /* fops 是必需项：没有它连 open 都做不了。在注册处就拒掉，避免拖到
     * mount_one / vfs_open 才报 -ENOTSUP（那时已很难定位是哪一行配错了）。 */
    if (!ops || !ops->fops || !ops->fops->open)
        return -EINVAL;

    VFS_LOCK(g_core_lock);
    for (int i = 0; i < VFS_MAX_TYPES; i++)
    {
        if (g_registry[i].used && g_registry[i].fstype == fstype)
        {
            VFS_UNLOCK(g_core_lock);
            return -EALREADY;
        }
    }
    for (int i = 0; i < VFS_MAX_TYPES; i++)
    {
        if (!g_registry[i].used)
        {
            g_registry[i].used = 1;
            g_registry[i].fstype = fstype;
            g_registry[i].ops = ops;
            VFS_UNLOCK(g_core_lock);
            return 0;
        }
    }
    VFS_UNLOCK(g_core_lock);
    return -ENOSPC;
}

int vfs_bdev_register(const char *name, const vfs_bdev_t *bdev)
{
    if (!name || !bdev)
        return -EINVAL;

    VFS_LOCK(g_core_lock);
    for (int i = 0; i < g_bdev_n; i++)
    {
        if (strcmp(g_bdevs[i].name, name) == 0)
        {
            VFS_UNLOCK(g_core_lock);
            return -EEXIST; /* 重名块设备 */
        }
    }
    if (g_bdev_n >= VFS_MAX_BDEVS)
    {
        VFS_UNLOCK(g_core_lock);
        return -ENOSPC;
    }
    g_bdevs[g_bdev_n].name = name;
    g_bdevs[g_bdev_n].bdev = bdev;
    g_bdev_n++;
    VFS_UNLOCK(g_core_lock);
    return 0;
}

int vfs_bdev_register_table(const vfs_bdev_cfg_t *tbl, size_t n)
{
    if (!tbl)
        return -EINVAL;

    int last = 0;
    for (size_t i = 0; i < n; i++)
    {
        const vfs_bdev_cfg_t *c = &tbl[i];
        if (!c->name || !c->storage || c->blk_size == 0 || c->blk_count == 0)
        {
            last = -EINVAL; /* 记录，继续尝试其余（部分失败不致命） */
            continue;
        }
        if (g_bdev_pool_n >= VFS_MAX_BDEVS)
        {
            last = -ENOSPC;
            break; /* 池满：后续条目必然也放不下 */
        }

        /* 先落到核心静态池（vfs_bdev_register 存指针），成功再占用池槽 */
        vfs_bdev_t *d = &g_bdev_pool[g_bdev_pool_n];
        vfs_bdev_init(d, c->name, c->storage, c->offset, c->blk_size, c->blk_count);
        int rc = vfs_bdev_register(c->name, d);
        if (rc < 0)
        {
            last = rc;
            continue; /* 失败不占用池槽，下一成功条目复用同槽 */
        }
        g_bdev_pool_n++;
    }
    return last;
}

const vfs_bdev_t *vfs_bdev_find(const char *name)
{
    return bdev_find(name);
}

int vfs_mount_table(const vfs_mount_cfg_t *tbl, size_t n)
{
    return vfs_mount_table_ex(tbl, n, NULL);
}

int vfs_mount_table_ex(const vfs_mount_cfg_t *tbl, size_t n, int *rc_out)
{
    if (!tbl)
        return -EINVAL;

    int last = 0;
    for (size_t i = 0; i < n; i++)
    {
        int rc = mount_one(&tbl[i]);
        if (rc_out)
            rc_out[i] = rc;
        if (rc < 0)
            last = rc; /* 记录，但继续尝试其余（部分失败不致命） */
    }
    return last;
}

#if VFS_ENABLE_DYNAMIC_MOUNT
int vfs_mount(const vfs_mount_cfg_t *cfg)
{
    return mount_one(cfg);
}

int vfs_unmount(const char *mnt_point)
{
    if (!mnt_point)
        return -EINVAL;

    VFS_LOCK(g_core_lock);
    vfs_mount_t *mp = mount_slot_find(mnt_point);
    if (mp && !mp->fs)
        mp = NULL; /* 已配置未挂载：视作不存在 */
    VFS_UNLOCK(g_core_lock);
    if (!mp)
        return -ENOENT;

    /* 仍有打开句柄则拒绝卸载，避免悬垂 mp/fs_ctx */
    VFS_LOCK(g_core_lock);
    for (int i = 0; i < VFS_MAX_HANDLES; i++)
        if (g_handles[i].used && g_handles[i].obj.mp == mp)
        {
            VFS_UNLOCK(g_core_lock);
            return -EBUSY;
        }
    VFS_UNLOCK(g_core_lock);

    if (mp->fs->unmount)
    {
        int rc = mp->fs->unmount(mp);
        if (rc < 0)
            return rc;
    }
    if (mp->lock)
        VFS_LOCK_DESTROY(mp->lock);
    VFS_LOCK(g_core_lock);
    /* 退回"已配置未挂载"态：保留 mnt_point / fstype / storage_dev，供 vfs_format 与重挂 */
    mp->fs = NULL;
    mp->fs_ctx = NULL;
    mp->lock = NULL;
    mp->flags = 0;
    VFS_UNLOCK(g_core_lock);
    return 0;
}
#else /* !VFS_ENABLE_DYNAMIC_MOUNT */
int vfs_mount(const vfs_mount_cfg_t *cfg)
{
    (void)cfg;
    return -ENOTSUP;
}

int vfs_unmount(const char *mnt_point)
{
    (void)mnt_point;
    return -ENOTSUP;
}
#endif /* VFS_ENABLE_DYNAMIC_MOUNT */

int vfs_format(const char *path)
{
    char norm[VFS_PATH_MAX];
    int rc = path_normalize(path, norm);
    if (rc < 0)
        return rc;

    /* 直接查挂载槽（不要求卷已挂载：SD 乱数据挂载失败后仍可解析） */
    VFS_LOCK(g_core_lock);
    vfs_mount_t *mp = mount_slot_find(norm);
    VFS_UNLOCK(g_core_lock);
    if (!mp)
        return -ENOENT;

    const vfs_fs_ops_t *ops = registry_find(mp->fstype);
    if (!ops || !ops->format || !(ops->caps & VFS_CAP_FORMAT))
        return -ENOTSUP;

    if (!mp->storage_dev)
        return -ENOENT; /* 介质未就绪（如未插卡） */

    /* 卷已挂载则拒绝：格式化会破坏活动挂载点，须先 vfs_unmount */
    if (mp->fs)
        return -EBUSY;

    return ops->format(mp->storage_dev);
}

const vfs_fs_ops_t *vfs_fstype_lookup(uint8_t fstype)
{
    return registry_find(fstype);
}

int vfs_mount_get(size_t idx, const char **mnt_point, uint8_t *fstype, uint8_t *flags)
{
    size_t seen = 0;

    for (int i = 0; i < VFS_MAX_MOUNTS; i++)
    {
        if (!g_mounts[i].used || !g_mounts[i].fs)
            continue; /* 只列出已挂载的卷 */
        if (seen++ != idx)
            continue;

        if (mnt_point)
            *mnt_point = g_mounts[i].mnt_point;
        if (fstype)
            *fstype = g_mounts[i].fstype;
        if (flags)
            *flags = g_mounts[i].flags;
        return 1;
    }
    return 0;
}

/* ================================================================
 *  文件操作
 * ================================================================ */

vfs_fd_t vfs_open(const char *path, int flags)
{
    /* 访问模式合法性：0/1/2 合法，3 非法 */
    if ((flags & 0x3) == 0x3)
        return -EINVAL;
    /* 截断必须带写意图，避免 O_RDONLY|O_TRUNC 触发后端擦除 */
    if ((flags & VFS_O_TRUNC) && (flags & 0x3) == VFS_O_RDONLY)
        return -EINVAL;

    char norm[VFS_PATH_MAX];
    vfs_mount_t *mp;
    const char *rel;
    int rc = vfs_resolve(path, norm, &mp, &rel);
    if (rc < 0)
        return rc;

    const vfs_fs_ops_t *fs = mp->fs;
    const vfs_file_ops_t *fop = fs ? fs->fops : NULL;
    if (!fop || !fop->open)
        return -ENOTSUP;

    /* 只读挂载点上的写意图 → -EROFS */
    if ((mp->flags & VFS_MNT_RO) &&
        (flags_is_write(flags) || (flags & (VFS_O_CREAT | VFS_O_TRUNC))))
        return -EROFS;

    /* caps 前置校验：不支持的能力直接返回 -ENOTSUP */
    if ((flags & VFS_O_APPEND) && !(fs->caps & VFS_CAP_APPEND))
        return -ENOTSUP;
    if ((flags & VFS_O_TRUNC) && !(fs->caps & VFS_CAP_TRUNCATE))
        return -ENOTSUP;

    /* 打开态记账：同路径 refs++；写意图登记（VFS_ENABLE_FILE_LOCK 下挡第二个写者） */
    const int want_write = (flags_is_write(flags) || (flags & (VFS_O_TRUNC | VFS_O_CREAT))) ? 1 : 0;
    vfs_node_t *node = NULL;
    rc = node_acquire(mp, rel, want_write, &node);
    if (rc < 0)
        return rc;

    vfs_handle_t *h = handle_alloc(VFS_KIND_FILE);
    if (!h)
    {
        node_release(node, want_write);
        return -ENFILE;
    }

    h->oflags = flags;
    h->node = node;
    h->node_write = (uint8_t)want_write;
    h->obj.mp = mp;
    h->obj.priv = NULL;

    mp_lock(mp);
    rc = fop->open(&h->obj, rel, flags);
    mp_unlock(mp);

    if (rc < 0)
    {
        node_release(node, want_write);
        handle_free(h);
        return rc;
    }
    return fd_of(h);
}

int vfs_close(vfs_fd_t fd)
{
    vfs_handle_t *h = handle_get(fd, VFS_KIND_FILE);
    if (!h)
        return -EBADF;

    const vfs_file_ops_t *fop = h_fops(h);
    int rc = 0;
    if (fop && fop->close)
    {
        mp_lock(h->obj.mp);
        rc = fop->close(&h->obj);
        mp_unlock(h->obj.mp);
    }
    node_release(h->node, h->node_write);
    handle_free(h);
    return rc;
}

int32_t vfs_read(vfs_fd_t fd, void *buf, size_t n)
{
    vfs_handle_t *h = handle_get(fd, VFS_KIND_FILE);
    if (!h)
        return -EBADF;
    const vfs_file_ops_t *fop = h_fops(h);
    if (!fop || !fop->read)
        return -ENOTSUP;

    mp_lock(h->obj.mp);
    int32_t rc = fop->read(&h->obj, buf, n);
    mp_unlock(h->obj.mp);
    return rc;
}

int32_t vfs_write(vfs_fd_t fd, const void *buf, size_t n)
{
    vfs_handle_t *h = handle_get(fd, VFS_KIND_FILE);
    if (!h)
        return -EBADF;
    const vfs_file_ops_t *fop = h_fops(h);
    if (!fop || !fop->write)
        return -ENOTSUP;

    mp_lock(h->obj.mp);
    int32_t rc = fop->write(&h->obj, buf, n);
    mp_unlock(h->obj.mp);
    return rc;
}

int32_t vfs_lseek(vfs_fd_t fd, int32_t off, int whence)
{
    vfs_handle_t *h = handle_get(fd, VFS_KIND_FILE);
    if (!h)
        return -EBADF;
    const vfs_file_ops_t *fop = h_fops(h);
    if (!fop || !fop->lseek)
        return -ENOTSUP;

    mp_lock(h->obj.mp);
    int32_t rc = fop->lseek(&h->obj, off, whence);
    mp_unlock(h->obj.mp);
    return rc;
}

int32_t vfs_tell(vfs_fd_t fd)
{
    vfs_handle_t *h = handle_get(fd, VFS_KIND_FILE);
    if (!h)
        return -EBADF;
    const vfs_file_ops_t *fop = h_fops(h);
    if (!fop || !fop->tell)
        return -ENOTSUP;

    mp_lock(h->obj.mp);
    int32_t rc = fop->tell(&h->obj);
    mp_unlock(h->obj.mp);
    return rc;
}

int vfs_sync(vfs_fd_t fd)
{
    vfs_handle_t *h = handle_get(fd, VFS_KIND_FILE);
    if (!h)
        return -EBADF;
    const vfs_file_ops_t *fop = h_fops(h);
    if (!fop || !fop->sync)
        return 0; /* 无 sync 视为已同步 */

    mp_lock(h->obj.mp);
    int rc = fop->sync(&h->obj);
    mp_unlock(h->obj.mp);
    return rc;
}

int32_t vfs_pread(vfs_fd_t fd, void *buf, size_t n, int32_t off)
{
    vfs_handle_t *h = handle_get(fd, VFS_KIND_FILE);
    if (!h)
        return -EBADF;
    const vfs_file_ops_t *fop = h_fops(h);
    if (!fop || !fop->lseek || !fop->read)
        return -ENOTSUP;

    mp_lock(h->obj.mp);
    int32_t seek_rc = fop->lseek(&h->obj, off, VFS_SEEK_SET);
    if (seek_rc < 0)
    {
        mp_unlock(h->obj.mp);
        return seek_rc;
    }
    int32_t rc = fop->read(&h->obj, buf, n);
    mp_unlock(h->obj.mp);
    return rc;
}

int vfs_truncate(vfs_fd_t fd, int32_t len)
{
    vfs_handle_t *h = handle_get(fd, VFS_KIND_FILE);
    if (!h)
        return -EBADF;
    /* 语义对齐 ftruncate：fd 须以写意图打开；len 非负 */
    if (!flags_is_write(h->oflags))
        return -EINVAL;
    if (len < 0)
        return -EINVAL;
    if (h->obj.mp->flags & VFS_MNT_RO)
        return -EROFS;
    const vfs_fs_ops_t *fs = h->obj.mp->fs;
    const vfs_file_ops_t *fop = h_fops(h);
    if (!fs || !fop || !(fs->caps & VFS_CAP_TRUNCATE) || !fop->truncate)
        return -ENOTSUP;

    mp_lock(h->obj.mp);
    int rc = fop->truncate(&h->obj, len);
    mp_unlock(h->obj.mp);
    return rc;
}

/* ================================================================
 *  文件系统级操作
 * ================================================================ */

/**
 * @brief 查询某个路径当前是否被打开（诊断/测试用）
 * @param path 绝对路径（含挂载前缀；允许 //、.、..、尾斜杠）
 * @return 1 有打开实例；0 没有（含路径非法/未挂载）；VFS_ENABLE_OPEN_GUARD=0 时恒 0
 */
int vfs_is_open(const char *path)
{
    char norm[VFS_PATH_MAX];
    vfs_mount_t *mp;
    const char *rel;

    if (vfs_resolve(path, norm, &mp, &rel) < 0)
        return 0; /* 路径非法/无挂载点：谈不上"打开着" */
    return node_is_open(mp, rel);
}

int vfs_stat(const char *path, vfs_stat_t *st)
{
    if (!st)
        return -EINVAL;

    char norm[VFS_PATH_MAX];
    vfs_mount_t *mp;
    const char *rel;
    int rc = vfs_resolve(path, norm, &mp, &rel);
    if (rc < 0)
        return rc;

    /* 挂载点根目录本身（rel 为规范化的 "/"） */
    if (rel[0] == '/' && rel[1] == '\0')
    {
        st->type = VFS_TYPE_DIR;
        st->size = 0;
        return 0;
    }

    if (!mp->fs || !mp->fs->stat)
        return -ENOTSUP;

    mp_lock(mp);
    rc = mp->fs->stat(mp, rel, st);
    mp_unlock(mp);
    return rc;
}

int vfs_unlink(const char *path)
{
    char norm[VFS_PATH_MAX];
    vfs_mount_t *mp;
    const char *rel;
    int rc = vfs_resolve(path, norm, &mp, &rel);
    if (rc < 0)
        return rc;
    if (rel[0] == '/' && rel[1] == '\0')
        return -EINVAL; /* 不允许删挂载点根 */
    if (mp->flags & VFS_MNT_RO)
        return -EROFS;
    if (!mp->fs || !mp->fs->unlink)
        return -ENOTSUP;

    /* 打开态保护：删正在被读写的路径，行为由后端各自决定（littlefs 允许、
       rawflash 直接擦分区），core 统一拒绝。与 DFS 的 unlink 前置检查一致。 */
    if (node_is_open(mp, rel))
        return -EBUSY;

    mp_lock(mp);
    rc = mp->fs->unlink(mp, rel);
    mp_unlock(mp);
    return rc;
}

int vfs_mkdir(const char *path)
{
    char norm[VFS_PATH_MAX];
    vfs_mount_t *mp;
    const char *rel;
    int rc = vfs_resolve(path, norm, &mp, &rel);
    if (rc < 0)
        return rc;
    if (rel[0] == '/' && rel[1] == '\0')
        return -EINVAL;
    if (mp->flags & VFS_MNT_RO)
        return -EROFS;
    if (!mp->fs || !mp->fs->mkdir)
        return -ENOTSUP;

    mp_lock(mp);
    rc = mp->fs->mkdir(mp, rel);
    mp_unlock(mp);
    return rc;
}

#if VFS_ENABLE_RENAME
int vfs_rename(const char *from, const char *to)
{
    if (!from || !to)
        return -EINVAL;

    char norm_from[VFS_PATH_MAX];
    char norm_to[VFS_PATH_MAX];
    vfs_mount_t *mp;
    const char *rel_from;
    int rc = vfs_resolve(from, norm_from, &mp, &rel_from);
    if (rc < 0)
        return rc;
    if (rel_from[0] == '/' && rel_from[1] == '\0')
        return -EINVAL; /* 不允许重命名挂载点根 */

    /* 目标必须落在同一挂载点（相对路径同前缀） */
    const char *rel_to;
    vfs_mount_t *mp_to;
    rc = vfs_resolve(to, norm_to, &mp_to, &rel_to);
    if (rc < 0)
        return rc;
    if (mp_to != mp)
        return -EINVAL; /* 不支持跨挂载点移动 */
    if (rel_to[0] == '/' && rel_to[1] == '\0')
        return -EINVAL; /* 不允许把目标落到挂载点根本身 */
    if (mp->flags & VFS_MNT_RO)
        return -EROFS;
    if (!mp->fs || !mp->fs->rename)
        return -ENOTSUP;

    /* 打开态保护：源或目标任一被打开都拒绝，否则重命名会让打开者持旧路径 */
    if (node_is_open(mp, rel_from) || node_is_open(mp, rel_to))
        return -EBUSY;

    mp_lock(mp);
    rc = mp->fs->rename(mp, rel_from, rel_to);
    mp_unlock(mp);
    return rc;
}
#endif /* VFS_ENABLE_RENAME */

#if VFS_ENABLE_STATVFS
int vfs_statvfs(const char *path, vfs_statvfs_t *st)
{
    if (!st)
        return -EINVAL;

    char norm[VFS_PATH_MAX];
    vfs_mount_t *mp;
    const char *rel;
    int rc = vfs_resolve(path, norm, &mp, &rel);
    if (rc < 0)
        return rc;
    if (!mp->fs || !mp->fs->statvfs)
        return -ENOTSUP;

    mp_lock(mp);
    rc = mp->fs->statvfs(mp, st);
    mp_unlock(mp);
    return rc;
}
#endif /* VFS_ENABLE_STATVFS */

/* ================================================================
 *  目录操作
 * ================================================================ */
#if VFS_ENABLE_DIR

vfs_fd_t vfs_opendir(const char *path)
{
    char norm[VFS_PATH_MAX];
    vfs_mount_t *mp;
    const char *rel;
    int rc = vfs_resolve(path, norm, &mp, &rel);
    if (rc < 0)
        return rc;
    const vfs_file_ops_t *fop = mp->fs ? mp->fs->fops : NULL;
    if (!fop || !fop->opendir)
        return -ENOTSUP;

    vfs_handle_t *h = handle_alloc(VFS_KIND_DIR);
    if (!h)
        return -ENFILE;

    h->obj.mp = mp;
    h->obj.priv = NULL;

    mp_lock(mp);
    rc = fop->opendir(&h->obj, rel);
    mp_unlock(mp);
    if (rc < 0)
    {
        handle_free(h);
        return rc;
    }
    return fd_of(h);
}

int vfs_readdir(vfs_fd_t fd, vfs_dirent_t *ent)
{
    vfs_handle_t *h = handle_get(fd, VFS_KIND_DIR);
    if (!h || !ent)
        return -EBADF;
    const vfs_file_ops_t *fop = h_fops(h);
    if (!fop || !fop->readdir)
        return -ENOTSUP;

    mp_lock(h->obj.mp);
    int rc = fop->readdir(&h->obj, ent);
    mp_unlock(h->obj.mp);
    return rc;
}

int vfs_closedir(vfs_fd_t fd)
{
    vfs_handle_t *h = handle_get(fd, VFS_KIND_DIR);
    if (!h)
        return -EBADF;

    const vfs_file_ops_t *fop = h_fops(h);
    int rc = 0;
    if (fop && fop->closedir)
    {
        mp_lock(h->obj.mp);
        rc = fop->closedir(&h->obj);
        mp_unlock(h->obj.mp);
    }
    handle_free(h);
    return rc;
}

#endif /* VFS_ENABLE_DIR */
