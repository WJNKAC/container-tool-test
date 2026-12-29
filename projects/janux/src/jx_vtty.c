/* Included by janux/janux.c (Unity Build).
 * Virtual /dev/ttyACM<0..15> and /dev/ttyUSB<0..15> serial device interceptor.
 * Gated by JANUX_ENABLE_VTTY; compiles down to zero-cost inline stubs when disabled.
 *
 * Pure transport/mechanism layer: zero USB, chipset, or VID/PID knowledge.
 * Activated strictly when -b <vttyDir>:/run/oronix/vtty is bound.
 */

#if JANUX_ENABLE_VTTY

#include "jx_vtty_proto.h"

static int g_vtty_bind_idx = -1;
static size_t g_vtty_dir_len;
static uint32_t g_vtty_seq;

static inline int vtty_is_enabled(void) { return g_vtty_enabled; }
static inline void vtty_disable(void) {
    g_vtty_enabled = 0;
    g_vtty_bind_idx = -1;
    g_vtty_dir_len = 0;
}

static void vtty_init(void) {
    g_vtty_enabled = 0;
    g_vtty_bind_idx = -1;
    g_vtty_dir_len = 0;

    int bi = find_bind_by_guest(VTTY_GUEST_DIR);
    if (bi < 0 || c_strcmp(g_binds[bi].guest, VTTY_GUEST_DIR) != 0) return;

    size_t hl = g_binds[bi].host_len;
    if (hl == 0 || hl + 32 >= PATH_MAX_LEN) return;

    g_vtty_bind_idx = bi;
    g_vtty_dir_len = hl;
    g_vtty_enabled = 1;
}

static inline void vtty_dev_numbers(uint8_t kind, uint8_t idx, uint32_t *maj_out, uint32_t *min_out) {
    *maj_out = (kind == VTTY_KIND_USB) ? VTTY_USB_MAJOR : VTTY_ACM_MAJOR;
    *min_out = (uint32_t)idx;
}

/* Parse decimal port index 0..15 with no leading zeros; stops at '\0' (or '/' when allow_slash). */
static int vtty_parse_idx(const char *s, int allow_slash, uint8_t *idx_out) {
    if (!s || s[0] < '0' || s[0] > '9') return 0;
    if (s[0] == '0' && s[1] >= '0' && s[1] <= '9') return 0;
    uint32_t v = 0;
    const char *p = s;
    while (*p >= '0' && *p <= '9') {
        v = v * 10U + (uint32_t)(*p++ - '0');
        if (v >= VTTY_MAX_PORTS) return 0;
    }
    if (*p != '\0' && !(allow_slash && *p == '/')) return 0;
    if (idx_out) *idx_out = (uint8_t)v;
    return 1;
}

/* Match "ttyACM<0..15>" or "ttyUSB<0..15>" (exact or followed by '/' when allow_slash != 0). */
static int vtty_parse_port_name(const char *s, int allow_slash, uint8_t *kind_out, uint8_t *idx_out) {
    if (!s) return 0;
    uint8_t kind = 0;
    if (c_strncmp(s, "ttyACM", 6) == 0) kind = VTTY_KIND_ACM;
    else if (c_strncmp(s, "ttyUSB", 6) == 0) kind = VTTY_KIND_USB;
    else return 0;
    uint8_t idx = 0;
    if (!vtty_parse_idx(s + 6, allow_slash, &idx)) return 0;
    if (kind_out) *kind_out = kind;
    if (idx_out) *idx_out = idx;
    return 1;
}

/* Match "166:<0..15>" or "188:<0..15>" (exact or followed by '/' when allow_slash != 0). */
static int vtty_parse_char_dev(const char *s, int allow_slash) {
    if (!s) return 0;
    if (!(c_strncmp(s, "166:", 4) == 0 || c_strncmp(s, "188:", 4) == 0)) return 0;
    return vtty_parse_idx(s + 4, allow_slash, NULL);
}

static int vtty_match_vpath(const char *vpath, uint8_t *kind_out, uint8_t *idx_out) {
    if (!vpath || c_strncmp(vpath, "/dev/", 5) != 0) return 0;
    return vtty_parse_port_name(vpath + 5, 0, kind_out, idx_out);
}

/* Disable dir_cache / fast_prepare_leaf_op for /run/udev* so /run/udev/data/c{166,188}:* always routes. */
static inline int vtty_is_udev_route_prefix(const char *vpath) {
    return g_vtty_enabled && vpath && vpath[0] == '/' && vpath[1] == 'r' &&
           path_prefix_match(vpath, "/run/udev", 9);
}

/* Keep intermediate path resolution alive even when /run/udev/data or /sys/class/tty are absent in rootfs. */
static int vtty_has_child_route(const char *vpath, size_t vlen) {
    if (!g_vtty_enabled || !vpath || vlen < 4 || vpath[0] != '/') return 0;
    if (vpath[1] == 'r') {
        return (vlen == 4  && c_memeq(vpath, "/run", 4)) ||
               (vlen == 9  && c_memeq(vpath, "/run/udev", 9)) ||
               (vlen == 14 && c_memeq(vpath, "/run/udev/data", 14));
    }
    if (vpath[1] == 's') {
        return (vlen == 4  && c_memeq(vpath, "/sys", 4)) ||
               (vlen == 10 && c_memeq(vpath, "/sys/class", 10)) ||
               (vlen == 14 && c_memeq(vpath, "/sys/class/tty", 14)) ||
               (vlen == 8  && c_memeq(vpath, "/sys/dev", 8)) ||
               (vlen == 13 && c_memeq(vpath, "/sys/dev/char", 13));
    }
    if (vpath[1] == 'd') {
        return vlen == 4 && c_memeq(vpath, "/dev", 4);
    }
    return 0;
}

static int vtty_join_host(const char *subdir, size_t slen, const char *tail, size_t tlen,
                          char *out, size_t out_sz) {
    if (g_vtty_bind_idx < 0) return -ENODEV;
    const char *dir = g_binds[g_vtty_bind_idx].host;
    int is_root = (g_vtty_dir_len == 1 && dir[0] == '/');
    size_t base = is_root ? 0 : g_vtty_dir_len;
    size_t total = base + slen + tlen;
    if (total + 1 > out_sz) return -ENAMETOOLONG;
    if (base > 0) memcpy(out, dir, base);
    memcpy(out + base, subdir, slen);
    if (tlen > 0) memcpy(out + base + slen, tail, tlen);
    out[total] = '\0';
    return 1;
}

/* Selective path routing (used by both static map_vpath_to_host and dynamic dmnt_map_vpath).
 * Returns 1 if mapped into out, 0 if not a vtty route, or negative errno (-ENAMETOOLONG). */
static int __attribute__((noinline)) vtty_try_map_vpath(const char *vpath, size_t vlen,
                                                        char *out, size_t out_sz,
                                                        int *is_pass_out) {
    if (!g_vtty_enabled || !vpath || vlen < 11 || vpath[0] != '/') return 0;

    if (vpath[1] == 'd') {
        /* /dev/ttyACM<0..15> and /dev/ttyUSB<0..15> -> <vttyDir>/dev/<name> */
        if (vlen >= 12 && c_strncmp(vpath, "/dev/", 5) == 0 &&
            vtty_parse_port_name(vpath + 5, 0, NULL, NULL)) {
            if (is_pass_out) *is_pass_out = 0;
            return vtty_join_host("/dev", 4, vpath + 4, vlen - 4, out, out_sz);
        }
        return 0;
    }

    if (vpath[1] == 's') {
        /* /sys/class/tty (dir itself) and /sys/class/tty/tty{ACM,USB}<0..15>[/...] */
        if (vlen == 14 && c_memeq(vpath, "/sys/class/tty", 14)) {
            if (is_pass_out) *is_pass_out = 0;
            return vtty_join_host("/sys-class-tty", 14, "", 0, out, out_sz);
        }
        if (vlen > 15 && c_strncmp(vpath, "/sys/class/tty/", 15) == 0 &&
            vtty_parse_port_name(vpath + 15, 1, NULL, NULL)) {
            if (is_pass_out) *is_pass_out = 0;
            return vtty_join_host("/sys-class-tty", 14, vpath + 14, vlen - 14, out, out_sz);
        }
        /* /sys/dev/char/{166,188}:<0..15>[/...] -> <vttyDir>/sys-dev-char/... */
        if (vlen > 14 && c_strncmp(vpath, "/sys/dev/char/", 14) == 0 &&
            vtty_parse_char_dev(vpath + 14, 1)) {
            if (is_pass_out) *is_pass_out = 0;
            return vtty_join_host("/sys-dev-char", 13, vpath + 13, vlen - 13, out, out_sz);
        }
        return 0;
    }

    if (vpath[1] == 'r') {
        /* /run/udev/data/c{166,188}:<0..15> -> <vttyDir>/udev-data/c{166,188}:<0..15> */
        if (vlen >= 21 && c_strncmp(vpath, "/run/udev/data/c", 16) == 0 &&
            vtty_parse_char_dev(vpath + 16, 0)) {
            if (is_pass_out) *is_pass_out = 0;
            return vtty_join_host("/udev-data", 10, vpath + 14, vlen - 14, out, out_sz);
        }
        return 0;
    }

    return 0;
}

static int vtty_copy_vpath(const char *pfx, size_t plen, const char *tail,
                           char *out, size_t out_sz) {
    size_t tlen = c_strlen(tail);
    if (plen + tlen + 1 > out_sz) return -ERANGE;
    memcpy(out, pfx, plen);
    memcpy(out + plen, tail, tlen + 1);
    return 1;
}

/* Reverse-map routed <vttyDir> host paths back to guest virtual paths (used by strip_rootfs_prefix
 * and dmnt_strip_prefix so openat(dev_dirfd, "ttyACM0"|"null"), O_PATH fstat, and fstatfs work). */
static int __attribute__((noinline)) vtty_strip_prefix(const char *host, char *out, size_t out_sz) {
    if (!g_vtty_enabled || g_vtty_bind_idx < 0 || !host) return 0;
    const char *dir = g_binds[g_vtty_bind_idx].host;
    if (!path_prefix_match(host, dir, g_vtty_dir_len)) return 0;

    const char *sub = (g_vtty_dir_len == 1 && dir[0] == '/') ? host : (host + g_vtty_dir_len);
    if (sub[0] != '/') return 0;

    if (c_strcmp(sub, "/dev-view") == 0) {
        return vtty_copy_vpath("/dev", 4, "", out, out_sz);
    }
    if (c_strncmp(sub, "/dev/", 5) == 0 && vtty_parse_port_name(sub + 5, 0, NULL, NULL)) {
        return vtty_copy_vpath("/dev/", 5, sub + 5, out, out_sz);
    }
    if (c_strcmp(sub, "/sys-class-tty") == 0) {
        return vtty_copy_vpath("/sys/class/tty", 14, "", out, out_sz);
    }
    if (c_strncmp(sub, "/sys-class-tty/", 15) == 0 && vtty_parse_port_name(sub + 15, 1, NULL, NULL)) {
        return vtty_copy_vpath("/sys/class/tty/", 15, sub + 15, out, out_sz);
    }
    if (c_strncmp(sub, "/sys-dev-char/", 14) == 0 && vtty_parse_char_dev(sub + 14, 1)) {
        return vtty_copy_vpath("/sys/dev/char/", 14, sub + 14, out, out_sz);
    }
    if (c_strncmp(sub, "/udev-data/c", 12) == 0 && vtty_parse_char_dev(sub + 12, 0)) {
        return vtty_copy_vpath("/run/udev/data/c", 16, sub + 12, out, out_sz);
    }
    return 0;
}

/* Route open("/dev", O_DIRECTORY) -> <vttyDir>/dev-view when host passthrough /dev is targeted.
 * Reuses caller's host_p1 scratch buffer to keep SIGSYS stack usage tiny; falls back to /dev if absent. */
static int __attribute__((noinline)) vtty_try_open_dev_dir(char *host_p1, const char *vpath_p2,
                                                           long flags, long *ret_out) {
    if (!g_vtty_enabled || !host_p1 || !vpath_p2) return 0;
    if (!(flags & O_DIRECTORY) || (flags & (O_PATH | O_CREAT))) return 0;
    if (c_strcmp(vpath_p2, "/dev") != 0 || c_strcmp(host_p1, "/dev") != 0) return 0;

    if (vtty_join_host("/dev-view", 9, "", 0, host_p1, PATH_MAX_LEN) <= 0) {
        memcpy(host_p1, "/dev", 5);
        return 0;
    }
    long fd = sc4(__NR_openat, AT_FDCWD, (long)host_p1, flags, 0);
    if (fd >= 0) {
        *ret_out = fd;
        return 1;
    }
    memcpy(host_p1, "/dev", 5);
    return 0;
}

static uint32_t vtty_format_addr(struct sockaddr_un *un, uint8_t kind, uint8_t idx,
                                 int writable, uint64_t cookie) {
    memset(un, 0, sizeof(*un));
    un->sun_family = AF_UNIX;
    char *p = un->sun_path;
    size_t pos = 0;
    p[pos++] = '\0';
    memcpy(p + pos, VTTY_ADDR_PREFIX, VTTY_ADDR_PREFIX_LEN);
    pos += VTTY_ADDR_PREFIX_LEN;
    p[pos++] = (kind == VTTY_KIND_USB) ? 'u' : 'a';
    pos += fmt_u64(p + pos, idx);
    p[pos++] = writable ? 'w' : 'r';
    p[pos++] = ':';
    for (int i = 15; i >= 0; i--) {
        unsigned d = (unsigned)((cookie >> (i * 4)) & 0xFU);
        p[pos++] = (char)(d < 10U ? ('0' + d) : ('a' + d - 10U));
    }
    return (uint32_t)(offsetof(struct sockaddr_un, sun_path) + pos);
}

static int vtty_parse_addr(const struct sockaddr_un *un, uint32_t alen,
                           uint8_t *kind_out, uint8_t *idx_out,
                           int *writable_out, uint64_t *cookie_out) {
    if (!un || alen < offsetof(struct sockaddr_un, sun_path) + 26U ||
        alen > sizeof(struct sockaddr_un) || un->sun_family != AF_UNIX) {
        return 0;
    }
    const char *p = un->sun_path;
    size_t len = (size_t)alen - offsetof(struct sockaddr_un, sun_path);
    if (p[0] != '\0' || c_strncmp(p + 1, VTTY_ADDR_PREFIX, VTTY_ADDR_PREFIX_LEN) != 0) return 0;

    size_t pos = 1U + VTTY_ADDR_PREFIX_LEN;
    uint8_t kind = 0;
    if (p[pos] == 'a') kind = VTTY_KIND_ACM;
    else if (p[pos] == 'u') kind = VTTY_KIND_USB;
    else return 0;
    pos++;

    if (pos >= len || p[pos] < '0' || p[pos] > '9') return 0;
    uint32_t idx = 0;
    size_t dstart = pos;
    while (pos < len && p[pos] >= '0' && p[pos] <= '9') {
        idx = idx * 10U + (uint32_t)(p[pos] - '0');
        pos++;
        if (idx >= VTTY_MAX_PORTS) return 0;
    }
    if (pos - dstart > 1 && p[dstart] == '0') return 0;

    if (pos + 18 != len) return 0; /* <r|w> + ':' + 16 hex */
    int writable = 0;
    if (p[pos] == 'w') writable = 1;
    else if (p[pos] == 'r') writable = 0;
    else return 0;
    pos++;

    if (p[pos] != ':') return 0;
    pos++;

    uint64_t cookie = 0;
    for (int i = 0; i < 16; i++) {
        char c = p[pos + (size_t)i];
        uint64_t d;
        if (c >= '0' && c <= '9') d = (uint64_t)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (uint64_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = (uint64_t)(c - 'A' + 10);
        else return 0;
        cookie = (cookie << 4) | d;
    }

    if (kind_out) *kind_out = kind;
    if (idx_out) *idx_out = (uint8_t)idx;
    if (writable_out) *writable_out = writable;
    if (cookie_out) *cookie_out = cookie;
    return 1;
}

static int __attribute__((noinline)) vtty_identify_fd(int fd, uint8_t *kind_out, uint8_t *idx_out,
                                                      int *writable_out, uint64_t *cookie_out) {
    if (!g_vtty_enabled || fd < 0) return 0;
    struct sockaddr_un un;
    uint32_t alen = sizeof(un);
    if (sc3(__NR_getsockname, fd, (long)&un, (long)&alen) != 0) return 0;
    return vtty_parse_addr(&un, alen, kind_out, idx_out, writable_out, cookie_out);
}

static void vtty_apply_stat_patch(struct stat *st, uint8_t kind, uint8_t idx) {
    uint32_t maj = 0, min = 0;
    vtty_dev_numbers(kind, idx, &maj, &min);
    vdev_apply_stat_patch(st, maj, min);
}

static void vtty_apply_statx_patch(struct statx *stx, uint8_t kind, uint8_t idx) {
    uint32_t maj = 0, min = 0;
    vtty_dev_numbers(kind, idx, &maj, &min);
    vdev_apply_statx_patch(stx, maj, min);
}

static void __attribute__((noinline)) vtty_patch_vpath_stat(const char *vpath, struct stat *st) {
    if (!g_vtty_enabled || !st || !S_ISREG(st->st_mode) || st->st_size != 0) return;
    uint8_t kind = 0, idx = 0;
    if (vtty_match_vpath(vpath, &kind, &idx)) {
        vtty_apply_stat_patch(st, kind, idx);
    }
}

static void __attribute__((noinline)) vtty_patch_vpath_statx(const char *vpath, struct statx *stx) {
    if (!g_vtty_enabled || !stx || !S_ISREG(stx->stx_mode) || stx->stx_size != 0) return;
    uint8_t kind = 0, idx = 0;
    if (vtty_match_vpath(vpath, &kind, &idx)) {
        vtty_apply_statx_patch(stx, kind, idx);
    }
}

static void __attribute__((noinline)) vtty_patch_fd_stat(int fd, struct stat *st, char *p1, char *p2) {
    if (!g_vtty_enabled || !st) return;
    uint8_t kind = 0, idx = 0;
    if (S_ISSOCK(st->st_mode)) {
        if (vtty_identify_fd(fd, &kind, &idx, NULL, NULL)) {
            vtty_apply_stat_patch(st, kind, idx);
        }
    } else if (S_ISREG(st->st_mode) && st->st_size == 0) {
        if (vdev_read_opath_vpath(fd, p1, p2) && vtty_match_vpath(p2, &kind, &idx)) {
            vtty_apply_stat_patch(st, kind, idx);
        }
    }
}

static void __attribute__((noinline)) vtty_patch_fd_statx(int fd, struct statx *stx, char *p1, char *p2) {
    if (!g_vtty_enabled || !stx) return;
    uint8_t kind = 0, idx = 0;
    if (S_ISSOCK(stx->stx_mode)) {
        if (vtty_identify_fd(fd, &kind, &idx, NULL, NULL)) {
            vtty_apply_statx_patch(stx, kind, idx);
        }
    } else if (S_ISREG(stx->stx_mode) && stx->stx_size == 0) {
        if (vdev_read_opath_vpath(fd, p1, p2) && vtty_match_vpath(p2, &kind, &idx)) {
            vtty_apply_statx_patch(stx, kind, idx);
        }
    }
}

static long __attribute__((noinline)) vtty_open_device(const char *host_path, uint8_t kind,
                                                       uint8_t idx, long flags,
                                                       int *slot_idx, int *handled) {
    *handled = 1;
    struct stat st;
    long sr = sc4(__NR_newfstatat, AT_FDCWD, (long)host_path, (long)&st, AT_SYMLINK_NOFOLLOW);
    if (sr < 0) return sr; /* e.g. -ENOENT if placeholder missing */
    if (!S_ISREG(st.st_mode) || st.st_size != 0) {
        /* Real character device, directory, symlink, or non-empty regular file: fall through */
        *handled = 0;
        return 0;
    }
    if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) return -EEXIST;

    /* Scratch buffers are no longer needed; release before blocking IPC. */
    release_slot_now(slot_idx);

    int sfd = (int)sc3(__NR_socket, AF_UNIX, K_SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (sfd < 0) return sfd;

    int writable = ((flags & O_ACCMODE) != O_RDONLY);
    uint32_t pid = (uint32_t)sc0(__NR_getpid);
    struct sockaddr_un local;
    long br = -EADDRINUSE;
    for (int attempt = 0; attempt < 64; attempt++) {
        uint32_t seq = __atomic_add_fetch(&g_vtty_seq, 1U, __ATOMIC_RELAXED);
        uint64_t cookie = ((uint64_t)pid << 32) | (uint64_t)seq;
        uint32_t alen = vtty_format_addr(&local, kind, idx, writable, cookie);
        br = sc3(__NR_bind, sfd, (long)&local, (long)alen);
        if (br == 0 || br != -EADDRINUSE) break;
    }
    if (br < 0) {
        (void)sc1(__NR_close, sfd);
        return br;
    }

    struct k_timeval tv;
    tv.tv_sec = (long)(VTTY_OPEN_TIMEOUT_MS / 1000U);
    tv.tv_usec = (long)((VTTY_OPEN_TIMEOUT_MS % 1000U) * 1000U);
    (void)sc5(__NR_setsockopt, sfd, K_SOL_SOCKET, SO_RCVTIMEO, (long)&tv, sizeof(tv));
    (void)sc5(__NR_setsockopt, sfd, K_SOL_SOCKET, SO_SNDTIMEO, (long)&tv, sizeof(tv));

    const char *dir = (g_vtty_bind_idx >= 0) ? g_binds[g_vtty_bind_idx].host : NULL;
    long cr = vdev_connect_unix(sfd, dir, g_vtty_dir_len, "data");
    if (cr < 0) {
        (void)sc1(__NR_close, sfd);
        return (cr == -EAGAIN || cr == -EWOULDBLOCK) ? -ETIMEDOUT : -ENODEV;
    }

    struct vtty_open_ack ack;
    memset(&ack, 0, sizeof(ack));
    uint8_t *abuf = (uint8_t *)&ack;
    size_t got = 0;
    while (got < sizeof(ack)) {
        long rr = sc6(__NR_recvfrom, sfd, (long)(abuf + got),
                      (long)(sizeof(ack) - got), (long)K_MSG_WAITALL, 0, 0);
        if (rr == -EINTR) continue;
        if (rr < 0) {
            (void)sc1(__NR_close, sfd);
            return (rr == -EAGAIN || rr == -EWOULDBLOCK) ? -ETIMEDOUT : -EIO;
        }
        if (rr == 0) {
            (void)sc1(__NR_close, sfd);
            return -EIO;
        }
        got += (size_t)rr;
    }

    if (ack.magic != VTTY_MAGIC) {
        (void)sc1(__NR_close, sfd);
        return -EIO;
    }
    if (ack.err != 0) {
        (void)sc1(__NR_close, sfd);
        return (ack.err < 0 && ack.err >= -4095) ? (long)ack.err : -EIO;
    }

    tv.tv_sec = 0;
    tv.tv_usec = 0;
    (void)sc5(__NR_setsockopt, sfd, K_SOL_SOCKET, SO_RCVTIMEO, (long)&tv, sizeof(tv));
    (void)sc5(__NR_setsockopt, sfd, K_SOL_SOCKET, SO_SNDTIMEO, (long)&tv, sizeof(tv));

    if (!(flags & O_CLOEXEC)) {
        (void)sc3(__NR_fcntl, sfd, F_SETFD, 0);
    }
    if (flags & O_NONBLOCK) {
        long fl = sc3(__NR_fcntl, sfd, F_GETFL, 0);
        if (fl >= 0) (void)sc3(__NR_fcntl, sfd, F_SETFL, fl | O_NONBLOCK);
    }
    return sfd;
}

static int __attribute__((noinline)) vtty_try_open(const char *host_path, const char *vpath,
                                                   long flags, int *slot_idx, long *ret_out) {
    uint8_t kind = 0, idx = 0;
    if (!vtty_match_vpath(vpath, &kind, &idx)) return 0;
    int handled = 0;
    long r = vtty_open_device(host_path, kind, idx, flags, slot_idx, &handled);
    if (!handled) return 0;
    *ret_out = r;
    return 1;
}

static void __attribute__((noinline)) vtty_drain_guest_rx(int fd) {
    uint8_t discard[512];
    for (;;) {
        long n = sc6(__NR_recvfrom, fd, (long)discard, (long)sizeof(discard),
                     (long)K_MSG_DONTWAIT, 0, 0);
        if (n > 0 || n == -EINTR) continue;
        break;
    }
}

static long __attribute__((noinline)) vtty_ctl_rpc(uint8_t kind, uint8_t idx, int writable,
                                                   uint64_t cookie, uint32_t cmd, unsigned long arg,
                                                   enum vtty_ioctl_mode mode,
                                                   uint32_t in_len, uint32_t out_cap) {
    if ((in_len > 0U || out_cap > 0U) && arg == 0) return -EFAULT;
    if (in_len > VTTY_MAX_PAYLOAD || out_cap > VTTY_MAX_PAYLOAD) return -EINVAL;

    int cfd = (int)sc3(__NR_socket, AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (cfd < 0) return -ENODEV;

    uint64_t raw_arg = (mode == VTTY_IOCTL_VALUE) ? (uint64_t)arg : 0ULL;
    uint32_t tmo_ms = vtty_ctl_timeout_ms(cmd, raw_arg);
    struct k_timeval tv;
    tv.tv_sec = (long)(tmo_ms / 1000U);
    tv.tv_usec = (long)((tmo_ms % 1000U) * 1000U);
    (void)sc5(__NR_setsockopt, cfd, K_SOL_SOCKET, SO_RCVTIMEO, (long)&tv, sizeof(tv));
    (void)sc5(__NR_setsockopt, cfd, K_SOL_SOCKET, SO_SNDTIMEO, (long)&tv, sizeof(tv));

    const char *dir = (g_vtty_bind_idx >= 0) ? g_binds[g_vtty_bind_idx].host : NULL;
    if (vdev_connect_unix(cfd, dir, g_vtty_dir_len, "ctl") < 0) {
        (void)sc1(__NR_close, cfd);
        return -ENODEV;
    }

    struct vtty_ctl_req req;
    memset(&req, 0, sizeof(req));
    req.magic    = VTTY_MAGIC;
    req.version  = VTTY_PROTO_VER;
    req.kind     = kind;
    req.port_idx = idx;
    req.cookie   = cookie;
    req.cmd      = cmd;
    req.in_len   = in_len;
    req.out_cap  = out_cap;
    req.flags    = writable ? VTTY_REQ_F_WRITABLE : 0U;
    req.raw_arg  = raw_arg;

    struct k_iovec iov[2];
    struct k_msghdr msg;
    memset(&msg, 0, sizeof(msg));
    iov[0].iov_base = &req;
    iov[0].iov_len  = sizeof(req);
    msg.msg_iov     = iov;
    msg.msg_iovlen  = 1;
    if (in_len > 0U) {
        iov[1].iov_base = (void *)arg;
        iov[1].iov_len  = in_len;
        msg.msg_iovlen  = 2;
    }

    long sr;
    do {
        sr = sc3(__NR_sendmsg, cfd, (long)&msg, MSG_NOSIGNAL);
    } while (sr == -EINTR);
    if (sr < 0) {
        (void)sc1(__NR_close, cfd);
        if (sr == -EFAULT) return -EFAULT;
        return (sr == -EAGAIN || sr == -EWOULDBLOCK) ? -ETIMEDOUT : -ENODEV;
    }
    if ((size_t)sr != sizeof(req) + (size_t)in_len) {
        (void)sc1(__NR_close, cfd);
        return -ENODEV;
    }

    struct vtty_ctl_resp resp;
    memset(&resp, 0, sizeof(resp));
    memset(&msg, 0, sizeof(msg));
    iov[0].iov_base = &resp;
    iov[0].iov_len  = sizeof(resp);
    msg.msg_iov     = iov;
    msg.msg_iovlen  = 1;
    if (out_cap > 0U) {
        iov[1].iov_base = (void *)arg;
        iov[1].iov_len  = out_cap;
        msg.msg_iovlen  = 2;
    }

    long rr;
    do {
        rr = sc3(__NR_recvmsg, cfd, (long)&msg, 0);
    } while (rr == -EINTR);
    (void)sc1(__NR_close, cfd);

    if (rr < 0) {
        if (rr == -EFAULT) return -EFAULT;
        return (rr == -EAGAIN || rr == -EWOULDBLOCK) ? -ETIMEDOUT : -ENODEV;
    }
    if ((size_t)rr < sizeof(resp) || resp.magic != VTTY_MAGIC) {
        return -ENODEV;
    }
    if ((msg.msg_flags & K_MSG_TRUNC) || resp.out_len > out_cap ||
        (size_t)rr < sizeof(resp) + (size_t)resp.out_len) {
        return -EIO;
    }
    return (long)resp.ret;
}

static int __attribute__((noinline)) vtty_try_ioctl(int fd, uint32_t cmd, unsigned long arg,
                                                    long *ret_out) {
    uint8_t kind = 0, idx = 0;
    int writable = 0;
    uint64_t cookie = 0;
    if (!vtty_identify_fd(fd, &kind, &idx, &writable, &cookie)) return 0;

    uint32_t in_len = 0, out_cap = 0;
    enum vtty_ioctl_mode mode = vtty_classify_ioctl(cmd, &in_len, &out_cap);
    if (cmd == VTTY_CMD_FLOCK || mode == VTTY_IOCTL_UNSUPPORTED) {
        *ret_out = -ENOTTY;
        return 1;
    }

    long r = vtty_ctl_rpc(kind, idx, writable, cookie, cmd, arg, mode, in_len, out_cap);
    if (r == 0 && vtty_needs_guest_rx_drain(cmd, (mode == VTTY_IOCTL_VALUE) ? (uint64_t)arg : 0ULL)) {
        vtty_drain_guest_rx(fd);
    }
    *ret_out = r;
    return 1;
}

static int __attribute__((noinline)) vtty_try_flock(int fd, unsigned long op, long *ret_out) {
    uint8_t kind = 0, idx = 0;
    int writable = 0;
    uint64_t cookie = 0;
    if (!vtty_identify_fd(fd, &kind, &idx, &writable, &cookie)) return 0;
    *ret_out = vtty_ctl_rpc(kind, idx, writable, cookie,
                            VTTY_CMD_FLOCK, op, VTTY_IOCTL_VALUE, 0U, 0U);
    return 1;
}

#else /* !JANUX_ENABLE_VTTY */

static inline int vtty_is_enabled(void) { return 0; }
static inline void vtty_disable(void) {}
static inline void vtty_init(void) {}
static inline int vtty_is_trapped_ioctl(uint32_t cmd) { (void)cmd; return 0; }
static inline int vtty_match_vpath(const char *vpath, uint8_t *k, uint8_t *i) {
    (void)vpath; (void)k; (void)i; return 0;
}
static inline int vtty_is_udev_route_prefix(const char *vpath) { (void)vpath; return 0; }
static inline int vtty_has_child_route(const char *vpath, size_t vlen) {
    (void)vpath; (void)vlen; return 0;
}
static inline int vtty_try_map_vpath(const char *vpath, size_t vlen, char *out, size_t out_sz,
                                     int *is_pass_out) {
    (void)vpath; (void)vlen; (void)out; (void)out_sz; (void)is_pass_out; return 0;
}
static inline int vtty_strip_prefix(const char *host, char *out, size_t out_sz) {
    (void)host; (void)out; (void)out_sz; return 0;
}
static inline int vtty_try_open_dev_dir(char *host_p1, const char *vpath_p2, long flags, long *ret_out) {
    (void)host_p1; (void)vpath_p2; (void)flags; (void)ret_out; return 0;
}
static inline int vtty_identify_fd(int fd, uint8_t *k, uint8_t *i, int *w, uint64_t *c) {
    (void)fd; (void)k; (void)i; (void)w; (void)c; return 0;
}
static inline void vtty_patch_vpath_stat(const char *vpath, struct stat *st) {
    (void)vpath; (void)st;
}
static inline void vtty_patch_vpath_statx(const char *vpath, struct statx *stx) {
    (void)vpath; (void)stx;
}
static inline void vtty_patch_fd_stat(int fd, struct stat *st, char *p1, char *p2) {
    (void)fd; (void)st; (void)p1; (void)p2;
}
static inline void vtty_patch_fd_statx(int fd, struct statx *stx, char *p1, char *p2) {
    (void)fd; (void)stx; (void)p1; (void)p2;
}
static inline int vtty_try_open(const char *host_path, const char *vpath, long flags,
                                int *slot_idx, long *ret_out) {
    (void)host_path; (void)vpath; (void)flags; (void)slot_idx; (void)ret_out; return 0;
}
static inline int vtty_try_ioctl(int fd, uint32_t cmd, unsigned long arg, long *ret_out) {
    (void)fd; (void)cmd; (void)arg; (void)ret_out; return 0;
}
static inline int vtty_try_flock(int fd, unsigned long op, long *ret_out) {
    (void)fd; (void)op; (void)ret_out; return 0;
}

#endif /* JANUX_ENABLE_VTTY */
