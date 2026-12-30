/* Included by janux/janux.c before src/jx_path.c.
 *
 * Read-only ISO9660 (Rock Ridge / Joliet names) & EROFS (uncompressed flat/inline) image
 * direct-read mounts for `-b image:guest[:ro]`.
 *
 * The image file is parsed in-process on each access (no extraction, no kernel mount):
 *   - path lookup / stat / access / readlink are served from image metadata;
 *   - opening a regular file materializes its bytes from the image into a memfd so that
 *     untrapped read/pread/lseek/mmap/exec semantics work natively;
 *   - opening a directory returns a memfd placeholder registered in g_img_fds; getdents64 is
 *     trapped and synthesized from image directory records (cursor kept in host f_pos so
 *     rewinddir/telldir/seekdir work without trapping lseek).
 */

#ifndef JANUX_ENABLE_IMG
#define JANUX_ENABLE_IMG 1
#endif

#if JANUX_ENABLE_IMG

#ifndef AT_EACCESS
#define AT_EACCESS 0x200
#endif
#ifndef DT_FIFO
#define DT_FIFO 1
#endif
#ifndef DT_CHR
#define DT_CHR 2
#endif
#ifndef DT_DIR
#define DT_DIR 4
#endif
#ifndef DT_BLK
#define DT_BLK 6
#endif
#ifndef DT_REG
#define DT_REG 8
#endif
#ifndef DT_LNK
#define DT_LNK 10
#endif
#ifndef DT_SOCK
#define DT_SOCK 12
#endif

#define IMG_MAX_MOUNTS 16
#define IMG_FD_SLOTS   64
#define IMG_FMT_ISO    1
#define IMG_FMT_EROFS  2

#define IMG_KIND_REG   0
#define IMG_KIND_DIR   1
#define IMG_KIND_LNK   2
#define IMG_KIND_OTHER 3

struct img_mount {
    char     guest[PATH_MAX_LEN];
    uint16_t guest_len;
    char     host[PATH_MAX_LEN];
    uint16_t host_len;
    uint8_t  fmt;
    uint8_t  blkszbits;
    uint32_t blocksize;
    uint32_t dirblock_size;
    /* EROFS superblock */
    uint32_t meta_blkaddr;
    uint64_t epoch;
    uint32_t fixed_nsec;
    uint32_t feature_compat;
    uint32_t feature_incompat;
    uint32_t root_nid;
    /* ISO9660 */
    uint32_t iso_root_lba;
    uint32_t iso_root_size;
    uint8_t  iso_root_rec[34];
};

struct img_node {
    uint64_t ino;
    uint64_t size;
    uint64_t mtime_sec;
    uint32_t mtime_nsec;
    uint32_t mode;       /* full st_mode */
    uint32_t uid;
    uint32_t gid;
    uint32_t nlink;
    uint8_t  mnt;
    uint8_t  kind;
    uint8_t  layout;     /* EROFS data layout: 0 flat plain, 2 flat inline */
    uint8_t  _pad;
    uint32_t erofs_nid;
    uint32_t erofs_startblk;
    uint32_t erofs_iloc;
    uint32_t erofs_xattr_isize;
    uint16_t erofs_isize;
    uint16_t _pad2;
    uint32_t iso_lba;
};

struct img_fd_slot {
    uint8_t  in_use;
    int      fd;
    uint64_t dev;
    uint64_t ino;
    uint16_t vlen;
    uint16_t _pad;
    struct img_node node;
    uint64_t last_use;
    char     vpath[PATH_MAX_LEN];
};

struct img_dir_ent {
    const char *name;
    uint16_t    name_len;
    uint8_t     d_type;
    uint64_t    ino;
    const struct img_node *node;
    const char *lnk;
    uint16_t    lnk_len;
};

typedef int (*img_dir_cb_t)(void *ctx, const struct img_dir_ent *e);

struct iso_rr {
    char     name[256];
    uint16_t name_len;
    uint8_t  has_name;
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    uint32_t nlink;
    uint8_t  has_px;
    char     lnk[PATH_MAX_LEN];
    uint16_t lnk_len;
    uint8_t  has_sl;
};

static struct img_mount g_imgs[IMG_MAX_MOUNTS];
static int g_nimgs;
static struct img_fd_slot g_img_fds[IMG_FD_SLOTS];
static uint64_t g_img_fd_tick;
static volatile uint64_t g_img_lock;
static char g_img_cwd[PATH_MAX_LEN];
static uint16_t g_img_cwd_len;
static uint8_t g_img_cwd_active;

/* --- Fork-safe PID-tagged spinlock --- */

static void img_lock_acquire(void) {
    uint32_t pid = (uint32_t)sc0(__NR_getpid);
    uint32_t tid = (uint32_t)sc0(__NR_gettid);
    uint64_t me = ((uint64_t)pid << 32) | (uint64_t)tid;
    for (;;) {
        uint64_t cur = __atomic_load_n(&g_img_lock, __ATOMIC_ACQUIRE);
        if (cur == 0ULL) {
            if (__atomic_compare_exchange_n(&g_img_lock, &cur, me, 0,
                                            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                return;
            }
        } else if ((uint32_t)(cur >> 32) != pid) {
            if (__atomic_compare_exchange_n(&g_img_lock, &cur, me, 0,
                                            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                return;
            }
        }
        cpu_relax();
    }
}

static inline void img_lock_release(void) {
    __atomic_store_n(&g_img_lock, 0ULL, __ATOMIC_RELEASE);
}

static void img_on_fork_child(void) {
    __atomic_store_n(&g_img_lock, 0ULL, __ATOMIC_RELEASE);
}

static void __attribute__((unused)) img_on_exec(void) {
    __atomic_store_n(&g_img_lock, 0ULL, __ATOMIC_RELEASE);
}

static inline int img_active(void) {
    return __atomic_load_n(&g_nimgs, __ATOMIC_ACQUIRE) > 0;
}

/* --- Little-endian readers --- */

static inline uint16_t img_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t img_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t img_le64(const uint8_t *p) {
    return (uint64_t)img_le32(p) | ((uint64_t)img_le32(p + 4) << 32);
}

static int img_write_all(int fd, const void *buf, size_t n) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t done = 0;
    while (done < n) {
        long w = sc3(__NR_write, fd, (long)(p + done), (long)(n - done));
        if (w == -EINTR) continue;
        if (w <= 0) return w < 0 ? (int)w : -EIO;
        done += (size_t)w;
    }
    return 0;
}

/* --- Mount registration & probing --- */

static int img_open_host(const struct img_mount *m) {
    return (int)sc4(__NR_openat, AT_FDCWD, (long)m->host, O_RDONLY | O_CLOEXEC, 0);
}

static int img_register_host_guest(const char *host, const char *guest, int force_ro) {
    if (g_nimgs >= IMG_MAX_MOUNTS) die("too many image mounts", 0);
    int fd = (int)sc4(__NR_openat, AT_FDCWD, (long)host, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) return 0;
    struct stat st;
    if (sc2(__NR_fstat, fd, (long)&st) != 0 || !S_ISREG(st.st_mode)) {
        (void)sc1(__NR_close, fd);
        return 0;
    }

    struct img_mount tmp;
    memset(&tmp, 0, sizeof(tmp));
    uint8_t sb[2048];
    int kind = 0;
    long r = pread_all(fd, sb, 144, 1024);
    if (r >= 32 && img_le32(sb) == 0xE0F5E1E2U) {
        kind = IMG_FMT_EROFS;
        uint8_t blkszbits = sb[12];
        if (blkszbits < 9 || blkszbits > 16) {
            (void)sc1(__NR_close, fd);
            return -EINVAL;
        }
        uint32_t finc = img_le32(sb + 80);
        if (finc != 0) {
            (void)sc1(__NR_close, fd);
            return -EOPNOTSUPP; /* compressed/chunked/48bit erofs not supported */
        }
        tmp.fmt = IMG_FMT_EROFS;
        tmp.blkszbits = blkszbits;
        tmp.blocksize = 1U << blkszbits;
        tmp.meta_blkaddr = img_le32(sb + 40);
        tmp.epoch = img_le64(sb + 24);
        tmp.fixed_nsec = img_le32(sb + 32);
        tmp.feature_compat = img_le32(sb + 8);
        tmp.feature_incompat = finc;
        tmp.root_nid = img_le16(sb + 14);
        uint8_t dbits = sb[90];
        tmp.dirblock_size = tmp.blocksize;
        if (dbits && dbits >= blkszbits && dbits <= 16) tmp.dirblock_size = 1U << dbits;
        if (tmp.root_nid == 0) {
            (void)sc1(__NR_close, fd);
            return -EINVAL;
        }
    } else {
        r = pread_all(fd, sb, sizeof(sb), 32768);
        if (r >= 190 && sb[0] == 1 && sb[1] == 'C' && sb[2] == 'D' && sb[3] == '0' &&
            sb[4] == '0' && sb[5] == '1') {
            uint16_t lbs = img_le16(sb + 128);
            if (lbs != 2048) {
                (void)sc1(__NR_close, fd);
                return -EINVAL;
            }
            kind = IMG_FMT_ISO;
            tmp.fmt = IMG_FMT_ISO;
            tmp.blkszbits = 11;
            tmp.blocksize = 2048;
            tmp.dirblock_size = 2048;
            const uint8_t *rr = sb + 156;
            if (rr[0] < 34 || rr[32] != 1) {
                (void)sc1(__NR_close, fd);
                return -EINVAL;
            }
            memcpy(tmp.iso_root_rec, rr, 34);
            tmp.iso_root_lba = img_le32(rr + 2);
            tmp.iso_root_size = img_le32(rr + 10);
        }
    }
    (void)sc1(__NR_close, fd);
    if (!kind) return 0;

    size_t hl = c_strlen(host), gl = c_strlen(guest);
    if (hl == 0 || hl >= PATH_MAX_LEN || gl == 0 || gl >= PATH_MAX_LEN) return -ENAMETOOLONG;
    memcpy(tmp.host, host, hl + 1);
    tmp.host_len = (uint16_t)hl;
    memcpy(tmp.guest, guest, gl + 1);
    tmp.guest_len = (uint16_t)gl;
    (void)force_ro;
    g_imgs[g_nimgs] = tmp;
    __atomic_store_n(&g_nimgs, g_nimgs + 1, __ATOMIC_RELEASE);
    return 1;
}

/* --- Image path helpers --- */

static inline int img_is_vpath(const char *vpath, size_t vlen) {
    if (!img_active() || !vpath || vpath[0] != '/') return 0;
    for (int i = 0; i < g_nimgs; i++) {
        const struct img_mount *m = &g_imgs[i];
        if ((size_t)m->guest_len <= vlen &&
            c_strncmp(vpath, m->guest, m->guest_len) == 0 &&
            (vpath[m->guest_len] == '\0' || vpath[m->guest_len] == '/')) {
            return 1;
        }
    }
    return 0;
}

/* Longest-prefix match; outputs mount index and pointer/len to relative path inside image. */
static int img_find_mount(const char *vpath, size_t vlen, const char **rel_out, size_t *rel_len_out) {
    int best = -1;
    size_t best_len = 0;
    for (int i = 0; i < g_nimgs; i++) {
        const struct img_mount *m = &g_imgs[i];
        if (m->guest_len >= best_len && (size_t)m->guest_len <= vlen &&
            c_strncmp(vpath, m->guest, m->guest_len) == 0 &&
            (vpath[m->guest_len] == '\0' || vpath[m->guest_len] == '/')) {
            best = i;
            best_len = m->guest_len;
        }
    }
    if (best < 0) return -1;
    const char *rel = vpath + best_len;
    size_t rl = vlen - best_len;
    while (rl > 0 && *rel == '/') { rel++; rl--; }
    if (rel_out) *rel_out = rel;
    if (rel_len_out) *rel_len_out = rl;
    return best;
}

/* --- Node data reading --- */

static long img_node_read(int imgfd, const struct img_node *n, uint64_t off, void *buf, size_t len) {
    if (off >= n->size) return 0;
    if (len > (size_t)(n->size - off)) len = (size_t)(n->size - off);
    if (len == 0) return 0;
    const struct img_mount *m = &g_imgs[n->mnt];
    uint8_t *p = (uint8_t *)buf;
    if (m->fmt == IMG_FMT_ISO) {
        uint64_t base = (uint64_t)n->iso_lba * m->blocksize + off;
        return pread_all(imgfd, p, len, base);
    }
    uint64_t bs = m->blocksize;
    if (n->layout == 0) {
        uint64_t base = (uint64_t)n->erofs_startblk * bs + off;
        return pread_all(imgfd, p, len, base);
    }
    if (n->layout == 2) {
        uint64_t full = (n->size / bs) * bs;
        uint64_t inline_off = (uint64_t)n->erofs_iloc + n->erofs_isize + n->erofs_xattr_isize;
        size_t done = 0;
        while (done < len) {
            uint64_t cur = off + done;
            size_t chunk = len - done;
            if (cur >= full) {
                uint64_t base = inline_off + (cur - full);
                long r = pread_all(imgfd, p + done, chunk, base);
                if (r < 0) return done ? (long)done : r;
                done += (size_t)r;
                break;
            }
            if (cur + chunk > full) chunk = (size_t)(full - cur);
            long r = pread_all(imgfd, p + done, chunk, (uint64_t)n->erofs_startblk * bs + cur);
            if (r <= 0) return r < 0 ? r : (done ? (long)done : -EIO);
            done += (size_t)r;
            if ((size_t)r < chunk) break;
        }
        return (long)done;
    }
    return -EOPNOTSUPP;
}

/* --- ISO9660 / Rock Ridge --- */

static uint64_t img_days_from_civil(int y, int m, int d) {
    y -= m <= 2;
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153U * (unsigned)(m + (m > 2 ? -3 : 9)) + 2U) / 5U + (unsigned)d - 1U;
    unsigned doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
    return (uint64_t)((int64_t)era * 146097 + (int64_t)doe - 719468);
}

static uint64_t img_iso_date(const uint8_t *d) {
    int y = 1900 + d[0];
    int mo = d[1];
    int day = d[2];
    if (mo < 1 || mo > 12 || day < 1 || day > 31) return 0;
    uint64_t days = img_days_from_civil(y, mo, day);
    int64_t sec = (int64_t)days * 86400 + (int64_t)d[3] * 3600 + (int64_t)d[4] * 60 + (int64_t)d[5];
    sec -= (int64_t)(int8_t)d[6] * 15 * 60;
    return sec > 0 ? (uint64_t)sec : 0;
}

static void img_sl_append(char *dst, uint16_t *len, uint16_t cap, const char *src, size_t slen) {
    if (*len >= cap - 1) return;
    if (*len > 0 && dst[*len - 1] != '/') {
        dst[(*len)++] = '/';
        if (*len >= cap - 1) return;
    }
    size_t room = (size_t)(cap - 1 - *len);
    size_t n = slen < room ? slen : room;
    memcpy(dst + *len, src, n);
    *len = (uint16_t)(*len + n);
}

static void img_iso_susp_parse(int imgfd, const struct img_mount *m, const uint8_t *su,
                               size_t len, struct iso_rr *rr, int depth) {
    size_t pos = 0;
    while (pos + 4 <= len) {
        const uint8_t *e = su + pos;
        uint8_t elen = e[2];
        if (elen < 4 || (size_t)elen > len - pos) break;
        if (e[0] == 'N' && e[1] == 'M' && elen >= 5) {
            uint8_t fl = e[4];
            const uint8_t *nm = e + 5;
            size_t nl = (size_t)elen - 5;
            if (!(fl & 1)) { rr->name_len = 0; rr->has_name = 1; }
            if (fl & 2) {
                if (rr->name_len < 255) rr->name[rr->name_len++] = '.';
            } else if (fl & 4) {
                if (rr->name_len < 254) { rr->name[rr->name_len++] = '.'; rr->name[rr->name_len++] = '.'; }
            } else {
                for (size_t i = 0; i < nl && rr->name_len < 255; i++) {
                    if (nm[i]) rr->name[rr->name_len++] = (char)nm[i];
                }
            }
            rr->name[rr->name_len] = '\0';
        } else if (e[0] == 'P' && e[1] == 'X' && elen >= 36) {
            rr->mode = img_le32(e + 4);
            rr->nlink = img_le32(e + 12);
            rr->uid = img_le32(e + 20);
            rr->gid = img_le32(e + 28);
            rr->has_px = 1;
        } else if (e[0] == 'S' && e[1] == 'L' && elen >= 5) {
            const uint8_t *p = e + 5;
            const uint8_t *end = e + elen;
            while (p + 2 <= end) {
                uint8_t cfl = p[0];
                uint8_t clen = p[1];
                p += 2;
                if ((size_t)(end - p) < clen) break;
                if (cfl & 8) {
                    if (rr->lnk_len == 0) {
                        rr->lnk[rr->lnk_len++] = '/';
                        rr->lnk[rr->lnk_len] = '\0';
                    } else {
                        img_sl_append(rr->lnk, &rr->lnk_len, PATH_MAX_LEN, "", 0);
                    }
                } else if (cfl & 4) {
                    img_sl_append(rr->lnk, &rr->lnk_len, PATH_MAX_LEN, "..", 2);
                } else if (cfl & 2) {
                    img_sl_append(rr->lnk, &rr->lnk_len, PATH_MAX_LEN, ".", 1);
                } else if (clen > 0) {
                    /* If previous ended absolute root and dst is just "/", don't insert extra slash */
                    if (rr->lnk_len == 1 && rr->lnk[0] == '/') {
                        size_t room = PATH_MAX_LEN - 2;
                        size_t n = clen < room ? clen : room;
                        memcpy(rr->lnk + 1, p, n);
                        rr->lnk_len = (uint16_t)(1 + n);
                        rr->lnk[rr->lnk_len] = '\0';
                    } else {
                        img_sl_append(rr->lnk, &rr->lnk_len, PATH_MAX_LEN, (const char *)p, clen);
                    }
                }
                p += clen;
                rr->has_sl = 1;
            }
        } else if (e[0] == 'C' && e[1] == 'E' && elen >= 28 && depth < 2) {
            uint32_t blk = img_le32(e + 4);
            uint32_t off = img_le32(e + 12);
            uint32_t clen = img_le32(e + 20);
            if (clen > 0) {
                uint8_t cbuf[1024];
                if (clen > sizeof(cbuf)) clen = sizeof(cbuf);
                long r = pread_all(imgfd, cbuf, clen, (uint64_t)blk * m->blocksize + off);
                if (r > 0) img_iso_susp_parse(imgfd, m, cbuf, (size_t)r, rr, depth + 1);
            }
        }
        pos += elen;
    }
}

static int img_iso_parse_entry(int imgfd, const struct img_mount *m, const uint8_t *rec,
                               size_t rec_len, uint8_t mi, struct iso_rr *rr,
                               char *name_out, size_t name_cap, uint16_t *name_len_out,
                               struct img_node *node, uint8_t *d_type_out) {
    if (rec_len < 33) return -EIO;
    uint8_t nl = rec[32];
    if ((size_t)nl > rec_len - 33) return -EIO;
    uint8_t flags = rec[25];
    uint32_t lba = img_le32(rec + 2);
    uint32_t dlen = img_le32(rec + 10);

    memset(rr, 0, sizeof(*rr));
    rr->lnk[0] = '\0';

    if (nl == 1 && rec[33] == 0x00) {
        memcpy(name_out, ".", 2);
        *name_len_out = 1;
    } else if (nl == 1 && rec[33] == 0x01) {
        memcpy(name_out, "..", 3);
        *name_len_out = 2;
    } else {
        size_t nlen = 0;
        for (size_t i = 0; i < nl && nlen + 1 < name_cap; i++) {
            uint8_t c = rec[33 + i];
            if (c == ';') break;
            name_out[nlen++] = (char)c;
        }
        while (nlen > 1 && name_out[nlen - 1] == '.') nlen--;
        name_out[nlen] = '\0';
        *name_len_out = (uint16_t)nlen;
    }

    size_t su_off = (size_t)33 + nl + ((nl % 2 == 0) ? 1 : 0);
    if (su_off < rec_len) {
        img_iso_susp_parse(imgfd, m, rec + su_off, rec_len - su_off, rr, 0);
    }
    if (rr->has_name && rr->name_len > 0) {
        size_t n = rr->name_len < name_cap - 1 ? rr->name_len : name_cap - 1;
        memcpy(name_out, rr->name, n);
        name_out[n] = '\0';
        *name_len_out = (uint16_t)n;
    }

    uint32_t mode;
    uint32_t uid = 0, gid = 0, nlink = 1;
    if (rr->has_px) {
        mode = rr->mode;
        uid = rr->uid;
        gid = rr->gid;
        nlink = rr->nlink ? rr->nlink : 1;
    } else {
        int is_dir = (flags & 2) != 0;
        mode = is_dir ? (S_IFDIR | 0555) : (S_IFREG | 0444);
        nlink = is_dir ? 2 : 1;
    }
    int kind = IMG_KIND_REG;
    if (S_ISDIR(mode)) kind = IMG_KIND_DIR;
    else if (S_ISLNK(mode) || (!rr->has_px && rr->has_sl)) { kind = IMG_KIND_LNK; mode = S_IFLNK | (mode & 0777 ? (mode & 0777) : 0777); }
    else if (!S_ISREG(mode)) kind = IMG_KIND_OTHER;

    if (kind == IMG_KIND_LNK && !rr->has_sl) {
        /* Symlink without RR SL: cannot recover target */
        rr->lnk_len = 0;
        rr->lnk[0] = '\0';
    }

    if (node) {
        memset(node, 0, sizeof(*node));
        node->mnt = mi;
        node->kind = (uint8_t)kind;
        node->mode = mode;
        node->uid = uid;
        node->gid = gid;
        node->nlink = nlink;
        node->size = (kind == IMG_KIND_LNK) ? rr->lnk_len : dlen;
        node->ino = lba;
        node->iso_lba = lba;
        node->mtime_sec = img_iso_date(rec + 18);
        node->mtime_nsec = 0;
    }
    if (d_type_out) {
        if (kind == IMG_KIND_DIR) *d_type_out = DT_DIR;
        else if (kind == IMG_KIND_LNK) *d_type_out = DT_LNK;
        else if (kind == IMG_KIND_REG) *d_type_out = DT_REG;
        else *d_type_out = DT_UNKNOWN;
    }
    return 0;
}

static int img_iso_dir_scan(int imgfd, const struct img_mount *m, uint32_t lba, uint32_t size,
                            uint8_t mi, img_dir_cb_t cb, void *ctx) {
    uint8_t sec[2048];
    struct iso_rr rr;
    char name[256];
    uint32_t bs = m->blocksize;
    uint32_t done = 0;
    while (done < size) {
        uint32_t chunk = size - done;
        if (chunk > bs) chunk = bs;
        long r = pread_all(imgfd, sec, chunk, (uint64_t)lba * bs + done);
        if (r < 33) {
            if (r < 0) return (int)r;
            break;
        }
        uint32_t pos = 0;
        uint32_t n = (uint32_t)r;
        while (pos + 33 <= n) {
            uint8_t rl = sec[pos];
            if (rl == 0) break;
            if (rl < 33 || pos + rl > n) break;
            struct img_node node;
            uint16_t nlen = 0;
            uint8_t dt = DT_UNKNOWN;
            int pr = img_iso_parse_entry(imgfd, m, sec + pos, rl, mi, &rr,
                                         name, sizeof(name), &nlen, &node, &dt);
            if (pr == 0) {
                struct img_dir_ent e;
                e.name = name;
                e.name_len = nlen;
                e.d_type = dt;
                e.ino = node.ino;
                e.node = &node;
                e.lnk = rr.lnk;
                e.lnk_len = rr.lnk_len;
                int cr = cb(ctx, &e);
                if (cr != 0) return cr;
            }
            pos += rl;
        }
        done += chunk;
    }
    return 0;
}

static int img_iso_root_node(int imgfd, const struct img_mount *m, uint8_t mi, struct img_node *out) {
    /* Prefer the root directory's "." record (carries Rock Ridge PX timestamps/mode/owner). */
    uint8_t rec[255];
    long r = pread_all(imgfd, rec, sizeof(rec), (uint64_t)m->iso_root_lba * m->blocksize);
    if (r >= 34 && rec[0] >= 34 && rec[0] <= r) {
        struct iso_rr rr;
        char nm[256];
        uint16_t nl = 0;
        uint8_t dt = DT_DIR;
        if (img_iso_parse_entry(imgfd, m, rec, rec[0], mi, &rr, nm, sizeof(nm), &nl, out, &dt) == 0 &&
            out->kind == IMG_KIND_DIR) {
            out->size = m->iso_root_size;
            return 0;
        }
    }
    struct iso_rr rr;
    char nm[256];
    uint16_t nl = 0;
    uint8_t dt = DT_DIR;
    int rc = img_iso_parse_entry(imgfd, m, m->iso_root_rec, 34, mi, &rr,
                                 nm, sizeof(nm), &nl, out, &dt);
    if (rc < 0) return rc;
    out->size = m->iso_root_size;
    return 0;
}

/* --- EROFS --- */

static int img_erofs_inode(int imgfd, uint8_t mi, uint32_t nid, struct img_node *out) {
    const struct img_mount *m = &g_imgs[mi];
    uint8_t b[64];
    uint64_t iloc = (uint64_t)m->meta_blkaddr * m->blocksize + ((uint64_t)nid << 5);
    long r = pread_all(imgfd, b, sizeof(b), iloc);
    if (r < 32) return r < 0 ? (int)r : -EIO;
    uint16_t fmt = img_le16(b);
    uint16_t xc = img_le16(b + 2);
    uint16_t mode = img_le16(b + 4);
    uint8_t ver = (uint8_t)(fmt & 1);
    uint8_t layout = (uint8_t)((fmt >> 1) & 7);
    if (layout != 0 && layout != 2) return -EOPNOTSUPP;

    uint64_t size;
    uint32_t startblk, ino, uid, gid, nlink;
    uint64_t mtime;
    uint32_t nsec;
    if (ver == 0) {
        size = img_le32(b + 8);
        startblk = img_le32(b + 16);
        ino = img_le32(b + 20);
        uid = img_le16(b + 24);
        gid = img_le16(b + 26);
        nlink = img_le16(b + 6);
        mtime = m->epoch + ((m->feature_compat & 2U) ? img_le32(b + 12) : 0U);
        nsec = m->fixed_nsec;
    } else {
        size = img_le64(b + 8);
        startblk = img_le32(b + 16);
        ino = img_le32(b + 20);
        uid = img_le32(b + 24);
        gid = img_le32(b + 28);
        mtime = img_le64(b + 32);
        nsec = img_le32(b + 40);
        nlink = img_le32(b + 44);
    }
    uint32_t xattr_isize = xc ? (uint32_t)(12U + 4U * (uint32_t)(xc - 1U)) : 0U;
    memset(out, 0, sizeof(*out));
    out->mnt = mi;
    out->mode = mode;
    out->uid = uid;
    out->gid = gid;
    out->nlink = nlink ? nlink : 1;
    out->size = size;
    out->ino = ino ? ino : nid;
    out->mtime_sec = mtime;
    out->mtime_nsec = nsec;
    out->layout = layout;
    out->erofs_nid = nid;
    out->erofs_startblk = startblk;
    out->erofs_iloc = (uint32_t)iloc;
    out->erofs_xattr_isize = xattr_isize;
    out->erofs_isize = ver ? 64 : 32;
    if (S_ISDIR(mode)) out->kind = IMG_KIND_DIR;
    else if (S_ISLNK(mode)) out->kind = IMG_KIND_LNK;
    else if (S_ISREG(mode)) out->kind = IMG_KIND_REG;
    else out->kind = IMG_KIND_OTHER;
    return 0;
}

static uint8_t img_erofs_dtype(uint8_t ft) {
    switch (ft) {
    case 1: return DT_REG;
    case 2: return DT_DIR;
    case 3: return DT_CHR;
    case 4: return DT_BLK;
    case 5: return DT_FIFO;
    case 6: return DT_SOCK;
    case 7: return DT_LNK;
    default: return DT_UNKNOWN;
    }
}

static int img_erofs_dir_scan(int imgfd, uint8_t mi, const struct img_node *dir,
                              img_dir_cb_t cb, void *ctx) {
    const struct img_mount *m = &g_imgs[mi];
    uint32_t dbs = m->dirblock_size;
    if (dbs > 4096) return -EOPNOTSUPP;
    uint8_t blk[4096];
    uint64_t size = dir->size;
    for (uint64_t boff = 0; boff < size; boff += dbs) {
        uint32_t n = (uint32_t)((size - boff < dbs) ? (size - boff) : dbs);
        long r = img_node_read(imgfd, dir, boff, blk, n);
        if (r < 0) return (int)r;
        if ((uint32_t)r < n) n = (uint32_t)r;
        if (n < 12) break;
        uint16_t first_no = img_le16(blk + 8);
        uint32_t count = (uint32_t)first_no / 12U;
        if (count == 0 || (size_t)count * 12U > n) continue;
        for (uint32_t i = 0; i < count; i++) {
            const uint8_t *d = blk + (size_t)i * 12U;
            uint64_t nid = img_le64(d);
            uint16_t no = img_le16(d + 8);
            uint8_t ft = d[10];
            uint16_t no_next = (i + 1 < count) ? img_le16(blk + (size_t)(i + 1) * 12U + 8) : (uint16_t)n;
            if (no < 12 || no >= no_next || no_next > n) continue;
            struct img_dir_ent e;
            e.name = (const char *)(blk + no);
            e.name_len = (uint16_t)(no_next - no);
            e.d_type = img_erofs_dtype(ft);
            e.ino = nid;
            e.node = NULL;
            e.lnk = NULL;
            e.lnk_len = 0;
            int cr = cb(ctx, &e);
            if (cr != 0) return cr;
        }
    }
    return 0;
}

/* --- Path lookup (inside one image) --- */

struct img_find_ctx {
    const char *comp;
    size_t      comp_len;
    int         found;
    struct img_node node;
    char       *lnk;
    size_t      lnk_sz;
    uint16_t    lnk_len;
    int         imgfd;
    uint8_t     mi;
};

static int img_iso_find_cb(void *vctx, const struct img_dir_ent *e) {
    struct img_find_ctx *c = (struct img_find_ctx *)vctx;
    if ((size_t)e->name_len != c->comp_len || c->comp_len == 0) return 0;
    if (!c_memeq(e->name, c->comp, c->comp_len)) return 0;
    c->node = *e->node;
    c->found = 1;
    c->lnk_len = 0;
    if (c->lnk && e->node->kind == IMG_KIND_LNK && e->lnk) {
        size_t n = e->lnk_len;
        if (n > 0 && e->lnk[0] == '/' && c->lnk_sz > 1) {
            /* copy absolute target */
        }
        if (n > c->lnk_sz - 1) n = c->lnk_sz - 1;
        memcpy(c->lnk, e->lnk, n);
        c->lnk[n] = '\0';
        c->lnk_len = (uint16_t)n;
        c->node.size = n;
    }
    return 1;
}

static int img_erofs_find_cb(void *vctx, const struct img_dir_ent *e) {
    struct img_find_ctx *c = (struct img_find_ctx *)vctx;
    if ((size_t)e->name_len != c->comp_len || c->comp_len == 0) return 0;
    if (!c_memeq(e->name, c->comp, c->comp_len)) return 0;
    struct img_node n;
    int rc = img_erofs_inode(c->imgfd, c->mi, (uint32_t)e->ino, &n);
    if (rc < 0) return rc;
    c->node = n;
    c->found = 1;
    c->lnk_len = 0;
    if (c->lnk && n.kind == IMG_KIND_LNK) {
        size_t want = (size_t)n.size;
        if (want > c->lnk_sz - 1) want = c->lnk_sz - 1;
        long r = img_node_read(c->imgfd, &n, 0, c->lnk, want);
        if (r < 0) return (int)r;
        c->lnk[r] = '\0';
        c->lnk_len = (uint16_t)r;
    }
    return 1;
}

static int img_lookup_in(int imgfd, uint8_t mi, const char *rel, size_t rel_len,
                         struct img_node *out, char *lnk, size_t lnk_sz, uint16_t *lnk_len_out) {
    const struct img_mount *m = &g_imgs[mi];
    struct img_node cur;
    if (rel_len == 0) {
        if (m->fmt == IMG_FMT_ISO) {
            int rc = img_iso_root_node(imgfd, m, mi, &cur);
            if (rc < 0) return rc;
        } else {
            int rc = img_erofs_inode(imgfd, mi, m->root_nid, &cur);
            if (rc < 0) return rc;
        }
        *out = cur;
        if (lnk && m->fmt == IMG_FMT_EROFS && cur.kind == IMG_KIND_LNK) {
            size_t want = (size_t)cur.size;
            if (want > lnk_sz - 1) want = lnk_sz - 1;
            long r = img_node_read(imgfd, &cur, 0, lnk, want);
            if (r < 0) return (int)r;
            lnk[r] = '\0';
            if (lnk_len_out) *lnk_len_out = (uint16_t)r;
        }
        return 0;
    }
    if (m->fmt == IMG_FMT_ISO) {
        int rc = img_iso_root_node(imgfd, m, mi, &cur);
        if (rc < 0) return rc;
    } else {
        int rc = img_erofs_inode(imgfd, mi, m->root_nid, &cur);
        if (rc < 0) return rc;
    }

    size_t pos = 0;
    while (pos < rel_len) {
        while (pos < rel_len && rel[pos] == '/') pos++;
        if (pos >= rel_len) break;
        size_t start = pos;
        while (pos < rel_len && rel[pos] != '/') pos++;
        size_t clen = pos - start;
        if (clen == 0) continue;
        if (cur.kind != IMG_KIND_DIR) return -ENOTDIR;
        int is_last = 1;
        for (size_t k = pos; k < rel_len; k++) {
            if (rel[k] && rel[k] != '/') { is_last = 0; break; }
        }
        struct img_find_ctx fc;
        memset(&fc, 0, sizeof(fc));
        fc.comp = rel + start;
        fc.comp_len = clen;
        fc.imgfd = imgfd;
        fc.mi = mi;
        if (is_last) {
            fc.lnk = lnk;
            fc.lnk_sz = lnk_sz;
        }
        int scb;
        if (m->fmt == IMG_FMT_ISO) {
            scb = img_iso_dir_scan(imgfd, m, cur.iso_lba, (uint32_t)cur.size, mi,
                                   img_iso_find_cb, &fc);
        } else {
            scb = img_erofs_dir_scan(imgfd, mi, &cur, img_erofs_find_cb, &fc);
        }
        if (scb < 0) return scb;
        if (!fc.found) return -ENOENT;
        cur = fc.node;
        if (is_last && lnk_len_out) *lnk_len_out = fc.lnk_len;
    }
    *out = cur;
    return 0;
}

/* Global lookup by guest vpath. Returns 0/negative; fills node and optional symlink target. */
static int img_vpath_lookup_lnk(const char *vpath, size_t vlen, struct img_node *out,
                                char *lnk, size_t lnk_sz, uint16_t *lnk_len_out) {
    const char *rel = NULL;
    size_t rel_len = 0;
    int mi = img_find_mount(vpath, vlen, &rel, &rel_len);
    if (mi < 0) return -EINVAL;
    int fd = img_open_host(&g_imgs[mi]);
    if (fd < 0) return fd;
    int rc = img_lookup_in(fd, (uint8_t)mi, rel, rel_len, out, lnk, lnk_sz, lnk_len_out);
    (void)sc1(__NR_close, fd);
    return rc;
}

static int img_check_trailing_slash(const char *vpath, size_t vlen, int flags) {
    struct img_node n;
    int rc = img_vpath_lookup_lnk(vpath, vlen, &n, NULL, 0, NULL);
    if (rc < 0) {
        if (rc == -ENOENT && !(flags & RP_EXIST)) return 0;
        return rc;
    }
    if (n.kind != IMG_KIND_DIR) return -ENOTDIR;
    return 0;
}

static long img_vpath_readlink(const char *vpath, size_t vlen, char *target, size_t target_sz) {
    const char *rel = NULL;
    size_t rel_len = 0;
    int mi = img_find_mount(vpath, vlen, &rel, &rel_len);
    if (mi < 0) return -EINVAL;
    int fd = img_open_host(&g_imgs[mi]);
    if (fd < 0) return fd;
    struct img_node n;
    uint16_t ll = 0;
    int rc = img_lookup_in(fd, (uint8_t)mi, rel, rel_len, &n, target, target_sz, &ll);
    (void)sc1(__NR_close, fd);
    if (rc < 0) return rc;
    if (n.kind != IMG_KIND_LNK) return -EINVAL;
    if (ll >= target_sz) ll = (uint16_t)(target_sz - 1);
    target[ll] = '\0';
    return (long)ll;
}

/* --- stat / statx / access helpers --- */

static void img_fill_stat(const struct img_node *n, struct stat *st) {
    memset(st, 0, sizeof(*st));
    st->st_dev = 0x494D4700UL;
    st->st_ino = (unsigned long)n->ino;
    st->st_nlink = (unsigned long)(n->nlink ? n->nlink : 1);
    st->st_mode = (mode_t)n->mode;
    st->st_uid = (uid_t)n->uid;
    st->st_gid = (gid_t)n->gid;
    st->st_size = (off_t)n->size;
    st->st_blksize = 4096;
    st->st_blocks = (blkcnt_t)((n->size + 511ULL) / 512ULL);
    st->st_atim.tv_sec = (time_t)n->mtime_sec;
    st->st_atim.tv_nsec = (long)n->mtime_nsec;
    st->st_mtim = st->st_atim;
    st->st_ctim = st->st_atim;
}

static void img_fill_statx(const struct img_node *n, struct statx *stx) {
    memset(stx, 0, sizeof(*stx));
    stx->stx_mask = STATX_TYPE | STATX_MODE | STATX_NLINK | STATX_UID | STATX_GID |
                    STATX_ATIME | STATX_MTIME | STATX_CTIME | STATX_INO | STATX_SIZE |
                    STATX_BLOCKS;
    stx->stx_blksize = 4096;
    stx->stx_nlink = n->nlink ? n->nlink : 1;
    stx->stx_uid = n->uid;
    stx->stx_gid = n->gid;
    stx->stx_mode = (uint16_t)n->mode;
    stx->stx_ino = n->ino;
    stx->stx_size = n->size;
    stx->stx_blocks = (n->size + 511ULL) / 512ULL;
    stx->stx_atime.tv_sec = (int64_t)n->mtime_sec;
    stx->stx_atime.tv_nsec = (uint32_t)n->mtime_nsec;
    stx->stx_mtime = stx->stx_atime;
    stx->stx_ctime = stx->stx_atime;
}

static long img_check_access(const struct img_node *n, long mode, int use_eff) {
    if (mode == F_OK) return 0;
    if (mode & W_OK) return -EROFS;
    uint32_t uid = use_eff ? g_euid : g_ruid;
    uint32_t gid = use_eff ? g_egid : g_rgid;
    int is_root = g_fake_root && uid == 0;
    if (is_root) {
        if ((mode & X_OK) && n->kind != IMG_KIND_DIR && (n->mode & 0111) == 0) return -EACCES;
        return 0;
    }
    uint32_t bits;
    if (uid == n->uid) bits = (n->mode >> 6) & 7;
    else if (gid == n->gid) bits = (n->mode >> 3) & 7;
    else bits = n->mode & 7;
    if ((mode & R_OK) && !(bits & 4)) return -EACCES;
    if ((mode & X_OK) && !(bits & 1)) return -EACCES;
    return 0;
}

/* --- FD slots --- */

static void img_fd_register(int fd, const struct img_node *node,
                            const char *vpath, size_t vlen) {
    if (fd < 0) return;
    struct stat st;
    if (sc2(__NR_fstat, fd, (long)&st) != 0) return;
    if (vlen >= PATH_MAX_LEN) return;
    img_lock_acquire();
    int slot = -1, free_i = -1, lru = 0;
    uint64_t min_use = ~(uint64_t)0;
    for (int i = 0; i < IMG_FD_SLOTS; i++) {
        struct img_fd_slot *s = &g_img_fds[i];
        if (s->in_use && s->fd == fd) { slot = i; break; }
        if (!s->in_use) { if (free_i < 0) free_i = i; continue; }
        if (s->last_use < min_use) { min_use = s->last_use; lru = i; }
    }
    if (slot < 0) slot = (free_i >= 0) ? free_i : lru;
    struct img_fd_slot *s = &g_img_fds[slot];
    s->in_use = 0;
    s->fd = fd;
    s->dev = (uint64_t)st.st_dev;
    s->ino = (uint64_t)st.st_ino;
    s->node = *node;
    s->vlen = (uint16_t)vlen;
    memcpy(s->vpath, vpath, vlen + 1);
    s->last_use = ++g_img_fd_tick;
    s->in_use = 1;
    img_lock_release();
}

/* Copy slot for fd; validates fd identity via host fstat. Returns 1 if found. */
static int img_fd_get(int fd, struct img_node *node_out, char *vpath_out, size_t vsz) {
    if (!img_active() || fd < 0) return 0;
    img_lock_acquire();
    struct img_fd_slot *s = NULL;
    for (int i = 0; i < IMG_FD_SLOTS; i++) {
        if (g_img_fds[i].in_use && g_img_fds[i].fd == fd) { s = &g_img_fds[i]; break; }
    }
    if (!s) { img_lock_release(); return 0; }
    struct stat st;
    if (sc2(__NR_fstat, fd, (long)&st) != 0 ||
        (uint64_t)st.st_dev != s->dev || (uint64_t)st.st_ino != s->ino) {
        s->in_use = 0;
        img_lock_release();
        return 0;
    }
    if (node_out) *node_out = s->node;
    if (vpath_out && vsz > 0) {
        size_t n = s->vlen;
        if (n + 1 > vsz) n = vsz - 1;
        memcpy(vpath_out, s->vpath, n);
        vpath_out[n] = '\0';
    }
    img_lock_release();
    return 1;
}

static int img_fd_vpath(int fd, char *out, size_t out_sz) {
    return img_fd_get(fd, NULL, out, out_sz);
}

static void img_fd_dup(int oldfd, int newfd) {
    if (!img_active() || oldfd < 0 || newfd < 0 || oldfd == newfd) return;
    img_lock_acquire();
    struct img_fd_slot *src = NULL;
    for (int i = 0; i < IMG_FD_SLOTS; i++) {
        if (g_img_fds[i].in_use && g_img_fds[i].fd == oldfd) { src = &g_img_fds[i]; break; }
    }
    if (!src) { img_lock_release(); return; }
    struct stat st;
    if (sc2(__NR_fstat, newfd, (long)&st) != 0 ||
        (uint64_t)st.st_dev != src->dev || (uint64_t)st.st_ino != src->ino) {
        img_lock_release();
        return;
    }
    struct img_fd_slot copy = *src;
    struct img_fd_slot *dst = NULL;
    int free_i = -1, lru = 0;
    uint64_t min_use = ~(uint64_t)0;
    for (int i = 0; i < IMG_FD_SLOTS; i++) {
        struct img_fd_slot *s = &g_img_fds[i];
        if (s->in_use && s->fd == newfd) { dst = s; break; }
        if (!s->in_use) { if (free_i < 0) free_i = i; continue; }
        if (s->last_use < min_use) { min_use = s->last_use; lru = i; }
    }
    if (!dst) dst = (free_i >= 0) ? &g_img_fds[free_i] : &g_img_fds[lru];
    dst->in_use = 0;
    dst->fd = newfd;
    dst->dev = (uint64_t)st.st_dev;
    dst->ino = (uint64_t)st.st_ino;
    dst->node = copy.node;
    dst->vlen = copy.vlen;
    memcpy(dst->vpath, copy.vpath, (size_t)copy.vlen + 1);
    dst->last_use = ++g_img_fd_tick;
    dst->in_use = 1;
    img_lock_release();
}

/* --- Image virtual cwd --- */

static int img_get_cwd(char *out, size_t out_sz) {
    if (!img_active() || !g_img_cwd_active) return 0;
    if ((size_t)g_img_cwd_len + 1 > out_sz) return 0;
    memcpy(out, g_img_cwd, (size_t)g_img_cwd_len + 1);
    return 1;
}

static void img_cwd_clear(void) {
    g_img_cwd_active = 0;
    g_img_cwd_len = 0;
    g_img_cwd[0] = '\0';
}

/* --- Open a node as an fd --- */

static long img_open_node(const struct img_mount *m, const char *vpath, size_t vlen,
                          const struct img_node *n, long flags) {
    if (!(flags & O_PATH)) {
        int acc = (int)(flags & O_ACCMODE);
        if (acc != O_RDONLY || (flags & (O_CREAT | O_TRUNC | O_APPEND))) return -EROFS;
    }
    if ((flags & O_DIRECTORY) && n->kind != IMG_KIND_DIR) return -ENOTDIR;
    if (n->kind == IMG_KIND_LNK && !(flags & O_PATH)) return -ELOOP;
    if (n->kind != IMG_KIND_REG && n->kind != IMG_KIND_DIR && n->kind != IMG_KIND_LNK)
        return -EOPNOTSUPP;

    int mfd = (int)sc2(__NR_memfd_create, (long)"janux-img",
                       (flags & O_CLOEXEC) ? K_MFD_CLOEXEC : 0);
    if (mfd < 0) return mfd;

    if (n->kind == IMG_KIND_REG && n->size > 0) {
        int imgfd = img_open_host(m);
        if (imgfd < 0) { (void)sc1(__NR_close, mfd); return imgfd; }
        uint8_t buf[2048];
        uint64_t off = 0;
        while (off < n->size) {
            size_t chunk = sizeof(buf);
            if ((uint64_t)chunk > n->size - off) chunk = (size_t)(n->size - off);
            long r = img_node_read(imgfd, n, off, buf, chunk);
            if (r <= 0) {
                (void)sc1(__NR_close, imgfd);
                (void)sc1(__NR_close, mfd);
                return r < 0 ? (long)r : -EIO;
            }
            int wr = img_write_all(mfd, buf, (size_t)r);
            if (wr < 0) {
                (void)sc1(__NR_close, imgfd);
                (void)sc1(__NR_close, mfd);
                return wr;
            }
            off += (uint64_t)r;
        }
        (void)sc1(__NR_close, imgfd);
        (void)sc3(__NR_lseek, mfd, 0, SEEK_SET);
    }
    img_fd_register(mfd, n, vpath, vlen);
    return mfd;
}

/* --- Directory listing (getdents64) --- */

struct img_dents_ctx {
    uint8_t *buf;
    size_t   count;
    size_t   written;
    uint64_t stream_off;
    uint64_t start;
    int      full;
};

static int img_dents_cb(void *vctx, const struct img_dir_ent *e) {
    struct img_dents_ctx *c = (struct img_dents_ctx *)vctx;
    size_t nlen = e->name_len;
    size_t reclen = (offsetof(struct linux_dirent64, d_name) + nlen + 1 + 7) & ~(size_t)7;
    if (c->stream_off + reclen <= c->start) {
        c->stream_off += reclen;
        return 0;
    }
    if (c->written + reclen > c->count) {
        c->full = 1;
        return 1;
    }
    if (c->count > 0 && c->buf) {
        struct linux_dirent64 *d = (struct linux_dirent64 *)(c->buf + c->written);
        d->d_ino = e->ino;
        d->d_off = (int64_t)(c->stream_off + reclen);
        d->d_reclen = (uint16_t)reclen;
        d->d_type = e->d_type;
        memcpy(d->d_name, e->name, nlen);
        d->d_name[nlen] = '\0';
        size_t base = offsetof(struct linux_dirent64, d_name) + nlen + 1;
        if (reclen > base) memset((uint8_t *)d + base, 0, reclen - base);
    }
    c->written += reclen;
    c->stream_off += reclen;
    return 0;
}

static long img_handle_getdents64(int fd, void *dirp, size_t count) {
    struct img_node node;
    char vpath[PATH_MAX_LEN];
    if (!img_fd_get(fd, &node, vpath, sizeof(vpath))) return -ENOTDIR;
    if (node.kind != IMG_KIND_DIR) return -ENOTDIR;
    long start = sc3(__NR_lseek, fd, 0, SEEK_CUR);
    if (start < 0) return start;

    struct img_dents_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.buf = (uint8_t *)dirp;
    ctx.count = count;
    ctx.start = (uint64_t)start;
    ctx.stream_off = 0;

    int imgfd = img_open_host(&g_imgs[node.mnt]);
    if (imgfd < 0) return imgfd;
    int rc;
    if (g_imgs[node.mnt].fmt == IMG_FMT_ISO) {
        rc = img_iso_dir_scan(imgfd, &g_imgs[node.mnt], node.iso_lba, (uint32_t)node.size,
                              node.mnt, img_dents_cb, &ctx);
    } else {
        rc = img_erofs_dir_scan(imgfd, node.mnt, &node, img_dents_cb, &ctx);
    }
    (void)sc1(__NR_close, imgfd);
    if (rc < 0) return rc;
    (void)sc3(__NR_lseek, fd, (long)ctx.stream_off, SEEK_SET);
    if (ctx.written == 0 && ctx.full) return -EINVAL;
    return (long)ctx.written;
}

/* Returns 1 if fd is an image directory fd (sets *ret_out), 0 otherwise. */
static int img_handle_fchdir(int fd, long *ret_out) {
    if (!img_active()) return 0;
    struct img_node n;
    char vpath[PATH_MAX_LEN];
    if (!img_fd_get(fd, &n, vpath, sizeof(vpath))) return 0;
    if (n.kind != IMG_KIND_DIR) { *ret_out = -ENOTDIR; return 1; }
    size_t vl = c_strlen(vpath);
    if (vl >= PATH_MAX_LEN) { *ret_out = -ENAMETOOLONG; return 1; }
    memcpy(g_img_cwd, vpath, vl + 1);
    g_img_cwd_len = (uint16_t)vl;
    g_img_cwd_active = 1;
    *ret_out = 0;
    return 1;
}

/* --- Syscall pre-dispatch for image paths --- */

static long img_resolve_image(int dirfd, const char *path, int rflags, char *p1, char *p2,
                              struct scratch_slot *sc, int *is_img, int *err_out) {
    if (!path) { *is_img = 0; return 0; }
    int rc = resolve_guest_path_slot(dirfd, path, rflags, p1, PATH_MAX_LEN, p2, PATH_MAX_LEN, sc);
    if (rc < 0) { *is_img = 0; *err_out = rc; return 0; }
    size_t plen = c_strlen(p2);
    if (!img_is_vpath(p2, plen)) { *is_img = 0; return 0; }
    *is_img = 1;
    return (long)plen;
}

static int img_try_dispatch(long nr, long a1, long a2, long a3, long a4, long a5, long a6,
                            char *p1, char *p2, struct scratch_slot *sc, int *slot_idx, long *ret_out) {
    (void)a6;
    (void)slot_idx;
    if (!img_active()) return 0;

    switch (nr) {
    case __NR_open:
    case __NR_creat:
    case __NR_openat: {
        int dirfd;
        const char *path;
        long flags, mode;
        if (nr == __NR_open) { dirfd = AT_FDCWD; path = (const char *)a1; flags = a2; mode = a3; }
        else if (nr == __NR_creat) { dirfd = AT_FDCWD; path = (const char *)a1; flags = O_CREAT | O_WRONLY | O_TRUNC; mode = a2; }
        else { dirfd = (int)a1; path = (const char *)a2; flags = a3; mode = a4; }
        (void)mode;
        int excl = (flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL);
        int follow = !(flags & O_NOFOLLOW) && !excl;
        int rflags = (follow ? RP_FOLLOW : 0) | ((flags & O_CREAT) ? 0 : RP_EXIST);
        int is_img = 0, err = 0;
        long plen = img_resolve_image(dirfd, path, rflags, p1, p2, sc, &is_img, &err);
        if (!is_img) return 0;
        (void)plen;
        struct img_node n;
        uint16_t ll = 0;
        int lrc = img_vpath_lookup_lnk(p2, c_strlen(p2), &n, NULL, 0, &ll);
        (void)ll;
        if (lrc < 0) {
            if ((flags & O_CREAT) && lrc == -ENOENT) { *ret_out = -EROFS; return 1; }
            *ret_out = lrc;
            return 1;
        }
        if (excl) { *ret_out = -EEXIST; return 1; }
        if (n.kind == IMG_KIND_LNK && !(flags & O_PATH)) {
            *ret_out = -ELOOP;
            return 1;
        }
        *ret_out = img_open_node(&g_imgs[n.mnt], p2, c_strlen(p2), &n, flags);
        return 1;
    }
    case __NR_stat:
    case __NR_lstat:
    case __NR_newfstatat:
    case __NR_statx: {
        int is_statx = (nr == __NR_statx);
        int dirfd;
        const char *path;
        long flags = 0, mask = 0;
        void *buf;
        if (nr == __NR_stat) { dirfd = AT_FDCWD; path = (const char *)a1; buf = (void *)a2; }
        else if (nr == __NR_lstat) { dirfd = AT_FDCWD; path = (const char *)a1; buf = (void *)a2; flags = AT_SYMLINK_NOFOLLOW; }
        else if (nr == __NR_newfstatat) { dirfd = (int)a1; path = (const char *)a2; buf = (void *)a3; flags = a4; }
        else { dirfd = (int)a1; path = (const char *)a2; flags = a3; mask = a4; buf = (void *)a5; }
        (void)mask;
        if (flags & AT_EMPTY_PATH) {
            if (path && path[0] == '\0') {
                struct img_node n;
                if (!img_fd_get(dirfd, &n, NULL, 0)) return 0;
                if (is_statx) img_fill_statx(&n, (struct statx *)buf);
                else img_fill_stat(&n, (struct stat *)buf);
                *ret_out = 0;
                return 1;
            }
        }
        int follow = !(flags & AT_SYMLINK_NOFOLLOW);
        int rflags = (follow ? RP_FOLLOW : 0) | RP_EXIST;
        int is_img = 0, err = 0;
        img_resolve_image(dirfd, path, rflags, p1, p2, sc, &is_img, &err);
        if (!is_img) return 0;
        struct img_node n;
        int lrc = img_vpath_lookup_lnk(p2, c_strlen(p2), &n, NULL, 0, NULL);
        if (lrc < 0) { *ret_out = lrc; return 1; }
        if (is_statx) {
            img_fill_statx(&n, (struct statx *)buf);
        } else {
            struct stat *st = (struct stat *)buf;
            img_fill_stat(&n, st);
            if (follow && n.kind == IMG_KIND_LNK) { /* resolver followed; unreachable */ }
        }
        *ret_out = 0;
        return 1;
    }
    case __NR_fstat: {
        struct img_node n;
        if (!img_fd_get((int)a1, &n, NULL, 0)) return 0;
        img_fill_stat(&n, (struct stat *)a2);
        *ret_out = 0;
        return 1;
    }
    case __NR_access:
    case __NR_faccessat:
    case __NR_faccessat2: {
        int dirfd;
        const char *path;
        long mode, flags = 0;
        if (nr == __NR_access) { dirfd = AT_FDCWD; path = (const char *)a1; mode = a2; }
        else if (nr == __NR_faccessat) { dirfd = (int)a1; path = (const char *)a2; mode = a3; }
        else { dirfd = (int)a1; path = (const char *)a2; mode = a3; flags = a4; }
        if ((flags & AT_EMPTY_PATH) && path && path[0] == '\0') {
            struct img_node n;
            if (!img_fd_get(dirfd, &n, NULL, 0)) return 0;
            *ret_out = img_check_access(&n, mode, (flags & AT_EACCESS) != 0);
            return 1;
        }
        int follow = !(flags & AT_SYMLINK_NOFOLLOW);
        int rflags = (follow ? RP_FOLLOW : 0) | RP_EXIST;
        int is_img = 0, err = 0;
        img_resolve_image(dirfd, path, rflags, p1, p2, sc, &is_img, &err);
        if (!is_img) return 0;
        struct img_node n;
        int lrc = img_vpath_lookup_lnk(p2, c_strlen(p2), &n, NULL, 0, NULL);
        if (lrc < 0) { *ret_out = lrc; return 1; }
        *ret_out = img_check_access(&n, mode, (flags & AT_EACCESS) != 0);
        return 1;
    }
    case __NR_readlink:
    case __NR_readlinkat: {
        int dirfd;
        const char *path;
        char *buf;
        size_t bufsiz;
        if (nr == __NR_readlink) { dirfd = AT_FDCWD; path = (const char *)a1; buf = (char *)a2; bufsiz = (size_t)a3; }
        else { dirfd = (int)a1; path = (const char *)a2; buf = (char *)a3; bufsiz = (size_t)a4; }
        if ((long)bufsiz <= 0) { *ret_out = -EINVAL; return 1; }
        if (path && path[0] == '\0') return 0;
        int is_img = 0, err = 0;
        img_resolve_image(dirfd, path, 0, p1, p2, sc, &is_img, &err);
        if (!is_img) return 0;
        if (!buf) { *ret_out = -EFAULT; return 1; }
        char target[PATH_MAX_LEN];
        long tl = img_vpath_readlink(p2, c_strlen(p2), target, sizeof(target));
        if (tl < 0) { *ret_out = tl; return 1; }
        size_t n = (size_t)tl < bufsiz ? (size_t)tl : bufsiz;
        memcpy(buf, target, n);
        *ret_out = (long)n;
        return 1;
    }
    case __NR_getdents64: {
        struct img_node n;
        if (!img_fd_get((int)a1, &n, NULL, 0)) return 0;
        *ret_out = img_handle_getdents64((int)a1, (void *)a2, (size_t)a3);
        return 1;
    }
    case __NR_getxattr:
    case __NR_lgetxattr: {
        int follow = (nr == __NR_getxattr);
        int is_img = 0, err = 0;
        img_resolve_image(AT_FDCWD, (const char *)a1, (follow ? RP_FOLLOW : 0) | RP_EXIST,
                          p1, p2, sc, &is_img, &err);
        if (!is_img) return 0;
        *ret_out = -ENODATA;
        return 1;
    }
    case __NR_listxattr:
    case __NR_llistxattr: {
        int follow = (nr == __NR_listxattr);
        int is_img = 0, err = 0;
        img_resolve_image(AT_FDCWD, (const char *)a1, (follow ? RP_FOLLOW : 0) | RP_EXIST,
                          p1, p2, sc, &is_img, &err);
        if (!is_img) return 0;
        *ret_out = 0;
        return 1;
    }
    case __NR_setxattr:
    case __NR_lsetxattr:
    case __NR_removexattr:
    case __NR_lremovexattr: {
        int is_img = 0, err = 0;
        img_resolve_image(AT_FDCWD, (const char *)a1, RP_EXIST, p1, p2, sc, &is_img, &err);
        if (!is_img) return 0;
        *ret_out = -EROFS;
        return 1;
    }
    case __NR_chdir: {
        const char *path = (const char *)a1;
        int is_img = 0, err = 0;
        img_resolve_image(AT_FDCWD, path, RP_FOLLOW | RP_EXIST, p1, p2, sc, &is_img, &err);
        if (!is_img) return 0;
        struct img_node n;
        int lrc = img_vpath_lookup_lnk(p2, c_strlen(p2), &n, NULL, 0, NULL);
        if (lrc < 0) { *ret_out = lrc; return 1; }
        if (n.kind != IMG_KIND_DIR) { *ret_out = -ENOTDIR; return 1; }
        size_t plen = c_strlen(p2);
        if (plen >= PATH_MAX_LEN) { *ret_out = -ENAMETOOLONG; return 1; }
        memcpy(g_img_cwd, p2, plen + 1);
        g_img_cwd_len = (uint16_t)plen;
        g_img_cwd_active = 1;
        *ret_out = 0;
        return 1;
    }
    case __NR_getcwd: {
        if (!g_img_cwd_active) return 0;
        char *buf = (char *)a1;
        size_t sz = (size_t)a2;
        size_t need = (size_t)g_img_cwd_len + 1;
        if (!buf) { *ret_out = -EFAULT; return 1; }
        if (sz < need) { *ret_out = -ERANGE; return 1; }
        memcpy(buf, g_img_cwd, need);
        *ret_out = (long)need;
        return 1;
    }
    default:
        return 0;
    }
}

#else /* !JANUX_ENABLE_IMG */

static inline int img_active(void) { return 0; }
static int img_register_host_guest(const char *h, const char *g, int ro) { (void)h; (void)g; (void)ro; return 0; }
static inline int img_is_vpath(const char *v, size_t n) { (void)v; (void)n; return 0; }
static long img_vpath_readlink(const char *v, size_t n, char *t, size_t sz) { (void)v; (void)n; (void)t; (void)sz; return -EINVAL; }
static int img_check_trailing_slash(const char *v, size_t n, int f) { (void)v; (void)n; (void)f; return 0; }
static void img_fd_dup(int o, int n) { (void)o; (void)n; }
static int img_fd_vpath(int fd, char *o, size_t sz) { (void)fd; (void)o; (void)sz; return 0; }
static int img_get_cwd(char *o, size_t sz) { (void)o; (void)sz; return 0; }
static void img_cwd_clear(void) {}
static void img_on_fork_child(void) {}
static void img_on_exec(void) {}
static int img_handle_fchdir(int fd, long *ret_out) { (void)fd; (void)ret_out; return 0; }
static int img_try_dispatch(long nr, long a1, long a2, long a3, long a4, long a5, long a6,
                            char *p1, char *p2, struct scratch_slot *sc, int *slot_idx, long *ret_out) {
    (void)nr; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    (void)p1; (void)p2; (void)sc; (void)slot_idx; (void)ret_out;
    return 0;
}

#endif /* JANUX_ENABLE_IMG */
