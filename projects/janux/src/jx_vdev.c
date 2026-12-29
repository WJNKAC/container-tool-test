/* Included by janux/janux.c (Unity Build).
 * Shared virtual char-device primitives (AF_UNIX connect, makedev/stat/statx patching,
 * and O_PATH fd virtual-path lookup) used by jx_vinput.c, jx_vtty.c, and jx_vusb.c.
 */

#if JANUX_ENABLE_VINPUT || JANUX_ENABLE_VUSB || JANUX_ENABLE_VTTY

static inline uint64_t vdev_makedev(uint32_t maj, uint32_t min) {
    return (((uint64_t)(maj & 0x00000FFFU)) << 8)  |
           (((uint64_t)(maj & 0xFFFFF000U)) << 32) |
           (((uint64_t)(min & 0x000000FFU)))       |
           (((uint64_t)(min & 0xFFFFFF00U)) << 12);
}

static void vdev_apply_stat_patch(struct stat *st, uint32_t maj, uint32_t min) {
    st->st_mode = (mode_t)(S_IFCHR | 0660);
    st->st_rdev = (dev_t)vdev_makedev(maj, min);
    st->st_size = 0;
    st->st_blocks = 0;
}

static void vdev_apply_statx_patch(struct statx *stx, uint32_t maj, uint32_t min) {
    stx->stx_mode = (uint16_t)(S_IFCHR | 0660);
    stx->stx_rdev_major = maj;
    stx->stx_rdev_minor = min;
    stx->stx_size = 0;
    stx->stx_blocks = 0;
    stx->stx_mask |= STATX_TYPE | STATX_MODE | STATX_SIZE;
}

static int __attribute__((noinline)) vdev_read_opath_vpath(int fd, char *p1, char *p2) {
    if (fd < 0 || !p1 || !p2) return 0;
    char fd_path[64];
    fmt_proc_fd(fd_path, fd);
    long rl = sc4(__NR_readlinkat, AT_FDCWD, (long)fd_path, (long)p1, PATH_MAX_LEN - 1);
    if (rl <= 0) return 0;
    p1[rl] = '\0';
    return strip_rootfs_prefix(p1, p2, PATH_MAX_LEN) == 1;
}

static long __attribute__((noinline)) vdev_connect_unix(int sfd, const char *dir,
                                                        size_t dir_len, const char *name) {
    if (!dir || dir_len == 0 || dir_len >= PATH_MAX_LEN || !name) return -EINVAL;
    size_t nlen = c_strlen(name);
    struct sockaddr_un un;
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;

    int is_root = (dir_len == 1 && dir[0] == '/');
    size_t total = is_root ? (1 + nlen) : (dir_len + 1 + nlen);

    if (total < sizeof(un.sun_path)) {
        if (is_root) {
            un.sun_path[0] = '/';
            memcpy(un.sun_path + 1, name, nlen + 1);
        } else {
            memcpy(un.sun_path, dir, dir_len);
            un.sun_path[dir_len] = '/';
            memcpy(un.sun_path + dir_len + 1, name, nlen + 1);
        }
        long r;
        do {
            r = sc3(__NR_connect, sfd, (long)&un,
                    (long)(offsetof(struct sockaddr_un, sun_path) + total + 1));
        } while (r == -EINTR);
        return r;
    }

    char dir_buf[PATH_MAX_LEN];
    memcpy(dir_buf, dir, dir_len);
    dir_buf[dir_len] = '\0';
    int dfd = (int)sc4(__NR_openat, AT_FDCWD, (long)dir_buf, O_PATH | O_DIRECTORY | O_CLOEXEC, 0);
    if (dfd < 0) return dfd;
    size_t pos = fmt_proc_fd(un.sun_path, dfd);
    un.sun_path[pos++] = '/';
    if (pos + nlen >= sizeof(un.sun_path)) {
        (void)sc1(__NR_close, dfd);
        return -ENAMETOOLONG;
    }
    memcpy(un.sun_path + pos, name, nlen + 1);
    long r;
    do {
        r = sc3(__NR_connect, sfd, (long)&un,
                (long)(offsetof(struct sockaddr_un, sun_path) + pos + nlen + 1));
    } while (r == -EINTR);
    (void)sc1(__NR_close, dfd);
    return r;
}

#endif /* JANUX_ENABLE_VINPUT || JANUX_ENABLE_VUSB || JANUX_ENABLE_VTTY */
