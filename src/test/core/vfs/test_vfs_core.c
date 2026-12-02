/**
 * @file test_vfs_core.c
 * @brief VFS 核心单元测试 —— 注册 / 挂载 / 路径解析 / 句柄池 / 分派 / 前置校验
 *
 * 用一个内存 mock 后端（只认 vfs_fs_ops_t）驱动核心，无需任何真实文件系统，
 * 覆盖：最长前缀解析、RO 挂载拦截、caps 前置校验、fd 生命周期、ENFILE、EBADF 等。
 */

#include "unity.h"
#include "test_suite.h"
#include "vfs.h"
#include "vfs_private.h" /* mock 后端需填 vfs_fs_ops_t：内部结构见私有头 */
#include <string.h>
#include <errno.h>

/* ================================================================
 *  Mock 后端
 * ================================================================ */

#define MOCK_FILE_CAP 256

static uint8_t g_data[MOCK_FILE_CAP];
static int     g_len;                    /* 当前"文件"长度 */
static char    g_last_rel[64];           /* 后端收到的相对路径（验证解析） */
static int     g_mount_calls, g_unmount_calls, g_unlink_calls;

typedef struct { int used; int cursor; } mock_handle_t;
static mock_handle_t g_handles[VFS_MAX_OPEN_FILES];

static mock_handle_t *h_alloc(void)
{
    for (int i = 0; i < VFS_MAX_OPEN_FILES; i++)
        if (!g_handles[i].used)
        {
            g_handles[i].used = 1;
            g_handles[i].cursor = 0;
            return &g_handles[i];
        }
    return NULL;
}
static void h_free(mock_handle_t *h) { if (h) h->used = 0; }

static int mock_mount(vfs_mount_t *mp)   { (void)mp; g_mount_calls++;   return 0; }
static int mock_unmount(vfs_mount_t *mp) { (void)mp; g_unmount_calls++; return 0; }

static int mock_open(vfs_obj_t *f, const char *rel, int flags)
{
    mock_handle_t *h = h_alloc();
    if (!h)
        return -ENFILE;
    strncpy(g_last_rel, rel, sizeof(g_last_rel) - 1);
    g_last_rel[sizeof(g_last_rel) - 1] = '\0';
    if (flags & VFS_O_TRUNC)
        g_len = 0;
    f->priv = h;
    return 0;
}

static int32_t mock_read(vfs_obj_t *f, void *buf, size_t n)
{
    mock_handle_t *h = (mock_handle_t *)f->priv;
    if (!h)
        return -EBADF;
    size_t avail = (h->cursor < g_len) ? (size_t)(g_len - h->cursor) : 0;
    if (n > avail)
        n = avail;
    memcpy(buf, g_data + h->cursor, n);
    h->cursor += (int)n;
    return (int32_t)n;
}

static int32_t mock_write(vfs_obj_t *f, const void *buf, size_t n)
{
    mock_handle_t *h = (mock_handle_t *)f->priv;
    if (!h)
        return -EBADF;
    if (h->cursor >= MOCK_FILE_CAP)
        return -ENOSPC;
    size_t room = (size_t)(MOCK_FILE_CAP - h->cursor);
    if (n > room)
        n = room;
    memcpy(g_data + h->cursor, buf, n);
    h->cursor += (int)n;
    if (h->cursor > g_len)
        g_len = h->cursor;
    return (int32_t)n;
}

static int32_t mock_lseek(vfs_obj_t *f, int32_t off, int whence)
{
    mock_handle_t *h = (mock_handle_t *)f->priv;
    if (!h)
        return -EBADF;
    int32_t base = (whence == VFS_SEEK_SET) ? 0
               : (whence == VFS_SEEK_CUR) ? (int32_t)h->cursor
               : (whence == VFS_SEEK_END) ? (int32_t)g_len
                                          : -1;
    if (base < 0)
        return -EINVAL;
    int32_t np = base + off;
    if (np < 0)
        return -EINVAL;
    h->cursor = (int)np;
    return np;
}

static int32_t mock_tell(vfs_obj_t *f)
{
    mock_handle_t *h = (mock_handle_t *)f->priv;
    return h ? (int32_t)h->cursor : -EBADF;
}

static int mock_close(vfs_obj_t *f)
{
    h_free((mock_handle_t *)f->priv);
    f->priv = NULL;
    return 0;
}

static int mock_stat(vfs_mount_t *mp, const char *rel, vfs_stat_t *st)
{
    (void)mp; (void)rel;
    st->type = VFS_TYPE_FILE;
    st->size = (uint32_t)g_len;
    return 0;
}

#if VFS_ENABLE_DIR
/* 目录 mock：只吐一个固定条目，够验证「文件与目录共用句柄池」的分派 */
static int g_dir_cursor;

static int mock_opendir(vfs_obj_t *d, const char *rel)
{
    (void)rel;
    g_dir_cursor = 0;
    d->priv = &g_dir_cursor;
    return 0;
}

static int mock_readdir(vfs_obj_t *d, vfs_dirent_t *ent)
{
    (void)d;
    if (g_dir_cursor > 0)
        return 0;
    g_dir_cursor++;
    memset(ent, 0, sizeof(*ent));
    ent->type = VFS_TYPE_FILE;
    strcpy(ent->name, "entry");
    return 1;
}

static int mock_closedir(vfs_obj_t *d)
{
    d->priv = NULL;
    return 0;
}
#endif /* VFS_ENABLE_DIR */

static int mock_unlink(vfs_mount_t *mp, const char *rel)
{
    (void)mp; (void)rel;
    g_len = 0;
    g_unlink_calls++;
    return 0;
}

static char g_last_from[64];
static int  g_rename_calls;

static int mock_rename(vfs_mount_t *mp, const char *from, const char *to)
{
    (void)mp;
    (void)to;
    strncpy(g_last_from, from, sizeof(g_last_from) - 1);
    g_last_from[sizeof(g_last_from) - 1] = '\0';
    g_rename_calls++;
    return 0;
}

static int mock_truncate(vfs_obj_t *f, int32_t len)
{
    mock_handle_t *h = (mock_handle_t *)f->priv;
    if (!h)
        return -EBADF;
    if (len < 0)
        return -EINVAL;
    if (len > MOCK_FILE_CAP)
        len = MOCK_FILE_CAP;
    g_len = (int)len;
    if (h->cursor > g_len)
        h->cursor = g_len;
    return 0;
}

/* 对象级表：故意不含 VFS_CAP_APPEND（caps 在卷级表上），用于验证 caps 前置校验 */
static const vfs_file_ops_t mock_file_ops = {
    .open = mock_open,
    .read = mock_read,
    .write = mock_write,
    .lseek = mock_lseek,
    .close = mock_close,
    .tell = mock_tell,
    .truncate = mock_truncate,
#if VFS_ENABLE_DIR
    .opendir = mock_opendir,
    .readdir = mock_readdir,
    .closedir = mock_closedir,
#endif
};

static const vfs_fs_ops_t mock_ops = {
    .name = "mock",
    .caps = VFS_CAP_TRUNCATE,
    .fops = &mock_file_ops,
    .mount = mock_mount,
    .unmount = mock_unmount,
    .stat = mock_stat,
    .unlink = mock_unlink,
#if VFS_ENABLE_RENAME
    .rename = mock_rename,
#endif
};

/* 不含 truncate 能力/回调，用于验证 vfs_truncate 的 caps 前置校验 */
static const vfs_file_ops_t mock_file_ops_no_trunc = {
    .open = mock_open,
    .read = mock_read,
    .write = mock_write,
    .lseek = mock_lseek,
    .close = mock_close,
    .tell = mock_tell,
};

static const vfs_fs_ops_t mock_ops_no_trunc = {
    .name = "mock_no_trunc",
    .caps = 0,
    .fops = &mock_file_ops_no_trunc,
    .mount = mock_mount,
    .unmount = mock_unmount,
    .stat = mock_stat,
    .unlink = mock_unlink,
};

/* ================================================================
 *  setUp / tearDown
 * ================================================================ */

static void core_setup(void)
{
    memset(g_data, 0, sizeof(g_data));
    g_len = 0;
    g_last_rel[0] = '\0';
    memset(g_handles, 0, sizeof(g_handles));
    g_mount_calls = g_unmount_calls = g_unlink_calls = 0;
    g_rename_calls = 0;
    g_last_from[0] = '\0';

    vfs_deinit();          /* 清空核心状态（幂等安全） */
    TEST_ASSERT_EQUAL_INT(0, vfs_init());
    TEST_ASSERT_EQUAL_INT(0, vfs_register(VFS_FSTYPE_EXTERNAL_BASE, &mock_ops));
    TEST_ASSERT_EQUAL_INT(0, vfs_register(VFS_FSTYPE_EXTERNAL_BASE + 1, &mock_ops_no_trunc));

    static const vfs_mount_cfg_t mnts[] = {
        {"/mnt",    VFS_FSTYPE_EXTERNAL_BASE,     NULL, 0, NULL},
        {"/ro",     VFS_FSTYPE_EXTERNAL_BASE,     NULL, VFS_MNT_RO, NULL},
        {"/ntrunc", VFS_FSTYPE_EXTERNAL_BASE + 1, NULL, 0, NULL},
    };
    TEST_ASSERT_EQUAL_INT(0, vfs_mount_table(mnts, 3));
}

static void core_teardown(void)
{
    vfs_deinit();
}

/* ================================================================
 *  Case: 挂载 / 打开
 * ================================================================ */

static void test_mount_called(void)
{
    TEST_ASSERT_EQUAL_INT(3, g_mount_calls);
}

static void test_open_ok(void)
{
    vfs_fd_t fd = vfs_open("/mnt/foo", VFS_O_RDONLY);
    TEST_ASSERT_TRUE(fd >= 0);
    TEST_ASSERT_EQUAL_INT(0, vfs_close(fd));
}

static void test_open_relative_path_rejected(void)
{
    TEST_ASSERT_EQUAL_INT(-EINVAL, vfs_open("foo", VFS_O_RDONLY));
}

static void test_open_unmounted_returns_enoent(void)
{
    TEST_ASSERT_EQUAL_INT(-ENOENT, vfs_open("/nomnt/foo", VFS_O_RDONLY));
}

/* 边界：/mntx 不应匹配挂载点 /mnt */
static void test_prefix_boundary_not_matched(void)
{
    TEST_ASSERT_EQUAL_INT(-ENOENT, vfs_open("/mntx/foo", VFS_O_RDONLY));
}

/* 最长前缀：/mnt/deep 比 /mnt 更长，应命中前者，rel = "x" */
static void test_longest_prefix_resolve(void)
{
    static const vfs_mount_cfg_t deep[] = {
        {"/mnt/deep", VFS_FSTYPE_EXTERNAL_BASE, NULL, 0, NULL},
    };
    TEST_ASSERT_EQUAL_INT(0, vfs_mount_table(deep, 1));

    vfs_fd_t fd = vfs_open("/mnt/deep/x", VFS_O_RDONLY);
    TEST_ASSERT_TRUE(fd >= 0);
    TEST_ASSERT_EQUAL_STRING("x", g_last_rel); /* 后端收到的是去前缀相对路径 */
    vfs_close(fd);
}

/* 路径规范化：'//'、'.'、'..' 在解析前折叠，后端只会看到规范相对路径 */
static void test_path_normalized_before_dispatch(void)
{
    vfs_fd_t fd = vfs_open("/mnt//./x", VFS_O_RDONLY);
    TEST_ASSERT_TRUE(fd >= 0);
    TEST_ASSERT_EQUAL_STRING("x", g_last_rel);
    vfs_close(fd);

    fd = vfs_open("/mnt/sub/../x", VFS_O_RDONLY);
    TEST_ASSERT_TRUE(fd >= 0);
    TEST_ASSERT_EQUAL_STRING("x", g_last_rel);
    vfs_close(fd);

    /* 尾部 '/' 与挂载点根本身：stat 应报目录 */
    vfs_stat_t st;
    TEST_ASSERT_EQUAL_INT(0, vfs_stat("/mnt/", &st));
    TEST_ASSERT_EQUAL_UINT8(VFS_TYPE_DIR, st.type);
}

/* '..' 不越过挂载点根，也不会跨挂载点 */
static void test_dotdot_cannot_escape_mount(void)
{
    /* /mnt/../ro/x 规范化成 /ro/x，命中 /ro（只读）→ 写意图被 -EROFS 拦下 */
    TEST_ASSERT_EQUAL_INT(-EROFS, vfs_open("/mnt/../ro/x", VFS_O_WRONLY));

    /* 根处的 '..' 被吃掉："/../mnt/x" 等价于 "/mnt/x"，不会逃出根 */
    vfs_fd_t fd = vfs_open("/../mnt/x", VFS_O_RDONLY);
    TEST_ASSERT_TRUE(fd >= 0);
    TEST_ASSERT_EQUAL_STRING("x", g_last_rel);
    vfs_close(fd);
}

#if VFS_ENABLE_DIR
/* 文件与目录共用一个句柄池：同一套 fd 空间、各按 kind 派发 */
static void test_dir_and_file_share_handle_pool(void)
{
    vfs_fd_t dfd = vfs_opendir("/mnt");
    TEST_ASSERT_TRUE(dfd >= 0);

    vfs_fd_t ffd = vfs_open("/mnt/f", VFS_O_RDONLY);
    TEST_ASSERT_TRUE(ffd >= 0);
    TEST_ASSERT_TRUE(dfd != ffd);

    vfs_dirent_t ent;
    TEST_ASSERT_EQUAL_INT(1, vfs_readdir(dfd, &ent));
    TEST_ASSERT_EQUAL_STRING("entry", ent.name);

    /* 种类不匹配视为非法 fd */
    TEST_ASSERT_EQUAL_INT(-EBADF, vfs_readdir(ffd, &ent));
    TEST_ASSERT_EQUAL_INT(-EBADF, (int)vfs_read(dfd, (void *)"x", 1));

    TEST_ASSERT_EQUAL_INT(0, vfs_closedir(dfd));
    TEST_ASSERT_EQUAL_INT(0, vfs_close(ffd));
}

/* 合并池后仍按种类各自限额：目录占满不影响文件打开 */
static void test_per_kind_quota_kept(void)
{
    vfs_fd_t dirs[VFS_MAX_OPEN_DIRS];
    for (int i = 0; i < VFS_MAX_OPEN_DIRS; i++)
    {
        dirs[i] = vfs_opendir("/mnt");
        TEST_ASSERT_TRUE(dirs[i] >= 0);
    }
    TEST_ASSERT_EQUAL_INT(-ENFILE, vfs_opendir("/mnt")); /* 目录额度已满 */

    vfs_fd_t fd = vfs_open("/mnt/f", VFS_O_RDONLY); /* 文件额度独立 */
    TEST_ASSERT_TRUE(fd >= 0);
    vfs_close(fd);

    for (int i = 0; i < VFS_MAX_OPEN_DIRS; i++)
        vfs_closedir(dirs[i]);
}
#endif /* VFS_ENABLE_DIR */

/* ================================================================
 *  Case: 前置校验（RO 挂载 / caps / 非法标志）
 * ================================================================ */

static void test_readonly_mount_rejects_write(void)
{
    TEST_ASSERT_EQUAL_INT(-EROFS, vfs_open("/ro/x", VFS_O_WRONLY));
    TEST_ASSERT_EQUAL_INT(-EROFS, vfs_open("/ro/x", VFS_O_RDONLY | VFS_O_CREAT));
    /* 合法写组合（WRONLY|TRUNC）；注意 RDONLY|TRUNC 属非法组合，在挂载检查前即 -EINVAL */
    TEST_ASSERT_EQUAL_INT(-EROFS, vfs_open("/ro/x", VFS_O_WRONLY | VFS_O_TRUNC));
    /* 只读访问允许 */
    vfs_fd_t fd = vfs_open("/ro/x", VFS_O_RDONLY);
    TEST_ASSERT_TRUE(fd >= 0);
    vfs_close(fd);
}

static void test_append_cap_unsupported(void)
{
    TEST_ASSERT_EQUAL_INT(-ENOTSUP, vfs_open("/mnt/x", VFS_O_WRONLY | VFS_O_APPEND));
}

static void test_invalid_access_mode(void)
{
    TEST_ASSERT_EQUAL_INT(-EINVAL, vfs_open("/mnt/x", 0x3));
}

static void test_rdonly_trunc_rejected(void)
{
    TEST_ASSERT_EQUAL_INT(-EINVAL, vfs_open("/mnt/x", VFS_O_RDONLY | VFS_O_TRUNC));
}

/* ================================================================
 *  Case: 读 / 写 / 定位 分派
 * ================================================================ */

static void test_write_read_seek_roundtrip(void)
{
    vfs_fd_t fd = vfs_open("/mnt/f", VFS_O_RDWR);
    TEST_ASSERT_TRUE(fd >= 0);

    TEST_ASSERT_EQUAL_INT(2, (int)vfs_write(fd, "hi", 2));
    TEST_ASSERT_EQUAL_INT(0, (int)vfs_lseek(fd, 0, VFS_SEEK_SET));
    char buf[4] = {0};
    TEST_ASSERT_EQUAL_INT(2, (int)vfs_read(fd, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_MEMORY("hi", buf, 2);
    TEST_ASSERT_EQUAL_INT(2, (int)vfs_tell(fd));

    vfs_close(fd);
}

/* ================================================================
 *  Case: fd 生命周期 / EBADF / ENFILE
 * ================================================================ */

static void test_ebadf_after_close(void)
{
    vfs_fd_t fd = vfs_open("/mnt/f", VFS_O_RDWR);
    TEST_ASSERT_TRUE(fd >= 0);
    TEST_ASSERT_EQUAL_INT(0, vfs_close(fd));
    TEST_ASSERT_EQUAL_INT(-EBADF, (int)vfs_read(fd, (void *)"x", 1));
    TEST_ASSERT_EQUAL_INT(-EBADF, (int)vfs_write(fd, "x", 1));
    TEST_ASSERT_EQUAL_INT(-EBADF, vfs_close(fd));
}

static void test_bad_fd_values(void)
{
    TEST_ASSERT_EQUAL_INT(-EBADF, (int)vfs_read(-1, (void *)"x", 1));
    TEST_ASSERT_EQUAL_INT(-EBADF, (int)vfs_read(9999, (void *)"x", 1));
}

static void test_enfile_on_pool_exhaustion(void)
{
    vfs_fd_t fds[VFS_MAX_OPEN_FILES];
    for (int i = 0; i < VFS_MAX_OPEN_FILES; i++)
    {
        fds[i] = vfs_open("/mnt/f", VFS_O_RDONLY);
        TEST_ASSERT_TRUE(fds[i] >= 0);
    }
    /* 池已满 */
    TEST_ASSERT_EQUAL_INT(-ENFILE, vfs_open("/mnt/f", VFS_O_RDONLY));
    for (int i = 0; i < VFS_MAX_OPEN_FILES; i++)
        vfs_close(fds[i]);
}

/* ================================================================
 *  Case: stat / unlink
 * ================================================================ */

static void test_stat_root_is_dir(void)
{
    vfs_stat_t st;
    TEST_ASSERT_EQUAL_INT(0, vfs_stat("/mnt", &st));
    TEST_ASSERT_EQUAL_UINT8(VFS_TYPE_DIR, st.type);
}

static void test_stat_file_reports_size(void)
{
    vfs_fd_t fd = vfs_open("/mnt/f", VFS_O_RDWR);
    vfs_write(fd, "abcd", 4);
    vfs_close(fd);

    vfs_stat_t st;
    TEST_ASSERT_EQUAL_INT(0, vfs_stat("/mnt/f", &st));
    TEST_ASSERT_EQUAL_UINT8(VFS_TYPE_FILE, st.type);
    TEST_ASSERT_EQUAL_UINT32(4, st.size);
}

static void test_unlink_file(void)
{
    TEST_ASSERT_EQUAL_INT(0, vfs_unlink("/mnt/f"));
    TEST_ASSERT_EQUAL_INT(1, g_unlink_calls);
}

static void test_unlink_root_rejected(void)
{
    TEST_ASSERT_EQUAL_INT(-EINVAL, vfs_unlink("/mnt"));
}

/* ================================================================
 *  Case: 打开态节点（vfs_is_open / unlink + rename 的 -EBUSY）
 * ================================================================ */

#if VFS_ENABLE_OPEN_GUARD
static void test_is_open_tracks_handles(void)
{
    TEST_ASSERT_EQUAL_INT(0, vfs_is_open("/mnt/f"));
    TEST_ASSERT_EQUAL_INT(0, vfs_is_open("/nomnt/f")); /* 未挂载：谈不上打开着 */
    TEST_ASSERT_EQUAL_INT(0, vfs_is_open("f"));        /* 非绝对路径 */

    vfs_fd_t fd = vfs_open("/mnt/f", VFS_O_RDONLY);
    TEST_ASSERT_TRUE(fd >= 0);
    TEST_ASSERT_EQUAL_INT(1, vfs_is_open("/mnt/f"));
    TEST_ASSERT_EQUAL_INT(1, vfs_is_open("/mnt/./f")); /* 规范化后是同一路径 */

    vfs_fd_t fd2 = vfs_open("/mnt/f", VFS_O_RDONLY); /* 同路径再开一次：refs=2 */
    TEST_ASSERT_TRUE(fd2 >= 0);
    TEST_ASSERT_EQUAL_INT(1, vfs_is_open("/mnt/f"));

    vfs_close(fd);
    TEST_ASSERT_EQUAL_INT(1, vfs_is_open("/mnt/f")); /* 还剩一个句柄 */
    vfs_close(fd2);
    TEST_ASSERT_EQUAL_INT(0, vfs_is_open("/mnt/f")); /* 节点已回收 */
}

static void test_unlink_open_file_returns_ebusy(void)
{
    vfs_fd_t fd = vfs_open("/mnt/f", VFS_O_RDONLY);
    TEST_ASSERT_TRUE(fd >= 0);
    TEST_ASSERT_EQUAL_INT(-EBUSY, vfs_unlink("/mnt/f"));
    TEST_ASSERT_EQUAL_INT(0, g_unlink_calls); /* 后端根本没被调用 */
    vfs_close(fd);

    TEST_ASSERT_EQUAL_INT(0, vfs_unlink("/mnt/f")); /* 关掉后可删 */
    TEST_ASSERT_EQUAL_INT(1, g_unlink_calls);
}
#endif /* VFS_ENABLE_OPEN_GUARD */

#if VFS_ENABLE_OPEN_GUARD && VFS_ENABLE_RENAME
static void test_rename_open_file_returns_ebusy(void){
    vfs_fd_t fd = vfs_open("/mnt/f", VFS_O_RDONLY);
    TEST_ASSERT_TRUE(fd >= 0);
    TEST_ASSERT_EQUAL_INT(-EBUSY, vfs_rename("/mnt/f", "/mnt/g"));
    TEST_ASSERT_EQUAL_INT(0, g_rename_calls);
    vfs_close(fd);

    TEST_ASSERT_EQUAL_INT(0, vfs_rename("/mnt/f", "/mnt/g"));
    TEST_ASSERT_EQUAL_INT(1, g_rename_calls);
    TEST_ASSERT_EQUAL_STRING("f", g_last_from);

    /* 目标被打开时同样拒绝 */
    vfs_fd_t g = vfs_open("/mnt/g", VFS_O_RDONLY);
    TEST_ASSERT_TRUE(g >= 0);
    TEST_ASSERT_EQUAL_INT(-EBUSY, vfs_rename("/mnt/h", "/mnt/g"));
    vfs_close(g);
}
#endif /* VFS_ENABLE_RENAME */

#if VFS_ENABLE_FILE_LOCK
/* 写冲突检测（非默认配置，仅 VFS_ENABLE_FILE_LOCK=1 时编译） */
static void test_write_conflict_returns_ebusy(void)
{
    vfs_fd_t w1 = vfs_open("/mnt/f", VFS_O_RDWR);
    TEST_ASSERT_TRUE(w1 >= 0);
    TEST_ASSERT_EQUAL_INT(-EBUSY, vfs_open("/mnt/f", VFS_O_WRONLY));

    vfs_fd_t r = vfs_open("/mnt/f", VFS_O_RDONLY); /* 只读不受写者影响 */
    TEST_ASSERT_TRUE(r >= 0);
    vfs_close(r);

    vfs_close(w1);
    vfs_fd_t w2 = vfs_open("/mnt/f", VFS_O_RDWR); /* 写者关掉后可再写开 */
    TEST_ASSERT_TRUE(w2 >= 0);
    vfs_close(w2);
}
#endif /* VFS_ENABLE_FILE_LOCK */

/* ================================================================
 *  Case: vfs_truncate
 * ================================================================ */

static void test_truncate_shrinks_file(void)
{
    vfs_fd_t fd = vfs_open("/mnt/f", VFS_O_RDWR);
    TEST_ASSERT_TRUE(fd >= 0);
    TEST_ASSERT_EQUAL_INT(4, (int)vfs_write(fd, "abcd", 4));
    TEST_ASSERT_EQUAL_INT(0, vfs_truncate(fd, 2));

    TEST_ASSERT_EQUAL_INT(0, (int)vfs_lseek(fd, 0, VFS_SEEK_SET));
    char buf[8] = {0};
    TEST_ASSERT_EQUAL_INT(2, (int)vfs_read(fd, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_MEMORY("ab", buf, 2);
    vfs_close(fd);

    vfs_stat_t st;
    TEST_ASSERT_EQUAL_INT(0, vfs_stat("/mnt/f", &st));
    TEST_ASSERT_EQUAL_UINT32(2, st.size);
}

static void test_truncate_requires_write_intent(void)
{
    vfs_fd_t fd = vfs_open("/mnt/f", VFS_O_RDONLY);
    TEST_ASSERT_TRUE(fd >= 0);
    TEST_ASSERT_EQUAL_INT(-EINVAL, vfs_truncate(fd, 0));
    vfs_close(fd);
}

static void test_truncate_bad_fd(void)
{
    TEST_ASSERT_EQUAL_INT(-EBADF, vfs_truncate(-1, 0));
    TEST_ASSERT_EQUAL_INT(-EBADF, vfs_truncate(9999, 0));
}

static void test_truncate_negative_len(void)
{
    vfs_fd_t fd = vfs_open("/mnt/f", VFS_O_RDWR);
    TEST_ASSERT_TRUE(fd >= 0);
    TEST_ASSERT_EQUAL_INT(-EINVAL, vfs_truncate(fd, -1));
    vfs_close(fd);
}

static void test_truncate_unsupported_backend(void)
{
    vfs_fd_t fd = vfs_open("/ntrunc/f", VFS_O_RDWR);
    TEST_ASSERT_TRUE(fd >= 0);
    TEST_ASSERT_EQUAL_INT(-ENOTSUP, vfs_truncate(fd, 0));
    vfs_close(fd);

    /* 后端无 TRUNCATE 能力时，O_TRUNC 打开同样被 caps 拦截 */
    TEST_ASSERT_EQUAL_INT(-ENOTSUP, vfs_open("/ntrunc/f", VFS_O_RDWR | VFS_O_TRUNC));
}

/* ================================================================
 *  Case: vfs_mount_table_ex
 * ================================================================ */

static void test_mount_table_ex_results(void)
{
    static const vfs_mount_cfg_t mnts[] = {
        {"/mnt2", VFS_FSTYPE_EXTERNAL_BASE, NULL, 0, NULL}, /* 新挂载点：成功 */
        {"/mnt",  VFS_FSTYPE_EXTERNAL_BASE, NULL, 0, NULL}, /* 重复：-EEXIST */
    };
    int rc[2] = {0, 0};
    int last = vfs_mount_table_ex(mnts, 2, rc);
    TEST_ASSERT_EQUAL_INT(-EEXIST, last);
    TEST_ASSERT_EQUAL_INT(0, rc[0]);
    TEST_ASSERT_EQUAL_INT(-EEXIST, rc[1]);

    /* 旧接口等价于 rc_out=NULL */
    TEST_ASSERT_EQUAL_INT(-EEXIST, vfs_mount_table(mnts, 2));
}

/* ================================================================
 *  Runner
 * ================================================================ */

int vfs_core_run_all_tests(void)
{
    UNITY_BEGIN();

    RUN_TEST(test_mount_called);
    RUN_TEST(test_open_ok);
    RUN_TEST(test_open_relative_path_rejected);
    RUN_TEST(test_open_unmounted_returns_enoent);
    RUN_TEST(test_prefix_boundary_not_matched);
    RUN_TEST(test_longest_prefix_resolve);
    RUN_TEST(test_path_normalized_before_dispatch);
    RUN_TEST(test_dotdot_cannot_escape_mount);
#if VFS_ENABLE_DIR
    RUN_TEST(test_dir_and_file_share_handle_pool);
    RUN_TEST(test_per_kind_quota_kept);
#endif

    RUN_TEST(test_readonly_mount_rejects_write);
    RUN_TEST(test_append_cap_unsupported);
    RUN_TEST(test_invalid_access_mode);
    RUN_TEST(test_rdonly_trunc_rejected);

    RUN_TEST(test_write_read_seek_roundtrip);

    RUN_TEST(test_ebadf_after_close);
    RUN_TEST(test_bad_fd_values);
    RUN_TEST(test_enfile_on_pool_exhaustion);

    RUN_TEST(test_stat_root_is_dir);
    RUN_TEST(test_stat_file_reports_size);
    RUN_TEST(test_unlink_file);
    RUN_TEST(test_unlink_root_rejected);

#if VFS_ENABLE_OPEN_GUARD
    RUN_TEST(test_is_open_tracks_handles);
    RUN_TEST(test_unlink_open_file_returns_ebusy);
#if VFS_ENABLE_RENAME
    RUN_TEST(test_rename_open_file_returns_ebusy);
#endif
#endif /* VFS_ENABLE_OPEN_GUARD */

#if VFS_ENABLE_FILE_LOCK
    RUN_TEST(test_write_conflict_returns_ebusy);
#endif

    RUN_TEST(test_truncate_shrinks_file);
    RUN_TEST(test_truncate_requires_write_intent);
    RUN_TEST(test_truncate_bad_fd);
    RUN_TEST(test_truncate_negative_len);
    RUN_TEST(test_truncate_unsupported_backend);

    RUN_TEST(test_mount_table_ex_results);

    return UNITY_END();
}

TEST_SUITE_DEFINE(vfs_core, core_setup, core_teardown, vfs_core_run_all_tests);
