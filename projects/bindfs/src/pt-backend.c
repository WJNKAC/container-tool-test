/*
 * bindfs passthrough backend framework - implementation
 */

#include "pt-backend.h"
#include "pt-compat.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <fuse.h>
#include <fuse_lowlevel.h>

static enum bindfs_pt_kind pt_kind = BINDFS_PT_AUTO;
static const struct bindfs_pt_backend *pt_backend = NULL;
static int pt_fuse_fd = -1;
static int pt_v1_ioctl_nr = 127;

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static int pt_debug_on(void)
{
    static int cached = -1;

    if (cached < 0)
        cached = getenv("BINDFS_PT_DEBUG") != NULL;
    return cached;
}

static int pt_get_fuse_fd(void)
{
    struct fuse_context *ctx;
    struct fuse_session *se;

    if (pt_fuse_fd >= 0)
        return pt_fuse_fd;

    ctx = fuse_get_context();
    if (ctx == NULL || ctx->fuse == NULL)
        return -1;
    se = fuse_get_session(ctx->fuse);
    if (se == NULL)
        return -1;
    pt_fuse_fd = fuse_session_fd(se);
    return pt_fuse_fd;
}

static int pt_kind_from_name(const char *s)
{
    if (s == NULL || strcmp(s, "auto") == 0)
        return BINDFS_PT_AUTO;
    if (strcmp(s, "off") == 0 || strcmp(s, "none") == 0)
        return BINDFS_PT_OFF;
    if (strcmp(s, "v1") == 0 || strcmp(s, "v1-android") == 0)
        return BINDFS_PT_V1_ANDROID;
    if (strncmp(s, "v1:", 3) == 0)
        return BINDFS_PT_V1_GENERIC;
    if (strcmp(s, "v2") == 0 || strcmp(s, "v2-upstream") == 0)
        return BINDFS_PT_V2_UPSTREAM;
    return -1;
}

/* ------------------------------------------------------------------ */
/* v1 backends (Android-style passthrough)                             */
/* ------------------------------------------------------------------ */

static int pt_v1_conn_init(struct fuse_conn_info *conn)
{
    if (pt_debug_on())
        fprintf(stderr, "bindfs-pt: v1 init capable=0x%x want_before=0x%x\n",
                conn->capable, conn->want);
    /* This capability is only visible after applying the libfuse patch. */
    if ((conn->capable & FUSE_CAP_PASSTHROUGH_V1) == 0)
        return -1;
    conn->want |= FUSE_CAP_PASSTHROUGH_V1;
    return 0;
}

static int pt_v1_register(int fuse_fd, int backing_fd)
{
    struct bindfs_pt_v1_arg arg;
    unsigned long cmd = _IOW(BINDFS_FUSE_DEV_IOC_MAGIC,
                             (unsigned int)pt_v1_ioctl_nr,
                             struct bindfs_pt_v1_arg);
    int id;

    if (fuse_fd < 0)
        return 0;
    memset(&arg, 0, sizeof(arg));
    arg.fd = (uint32_t)backing_fd;
    arg.len = 0;
    arg.vec = NULL;
    errno = 0;
    id = ioctl(fuse_fd, cmd, &arg);
    if (pt_debug_on())
        fprintf(stderr,
                "bindfs-pt: v1 ioctl nr=%d fuse_fd=%d backing_fd=%d -> id=%d errno=%d (%s)\n",
                pt_v1_ioctl_nr, fuse_fd, backing_fd, id, errno, strerror(errno));
    return id > 0 ? id : 0;
}

static void pt_v1_release(int fuse_fd, int backing_id)
{
    /* v1 kernel releases the backing file in fuse_file_free(). */
    (void)fuse_fd;
    (void)backing_id;
}

static const struct bindfs_pt_backend pt_v1_android = {
    .name = "v1-android",
    .kind = BINDFS_PT_V1_ANDROID,
    .conn_init = pt_v1_conn_init,
    .register_backing = pt_v1_register,
    .release_backing = pt_v1_release,
};

static const struct bindfs_pt_backend pt_v1_generic = {
    .name = "v1-generic",
    .kind = BINDFS_PT_V1_GENERIC,
    .conn_init = pt_v1_conn_init,
    .register_backing = pt_v1_register,
    .release_backing = pt_v1_release,
};

/* ------------------------------------------------------------------ */
/* v2 backend (upstream)                                               */
/* ------------------------------------------------------------------ */

static int pt_v2_conn_init(struct fuse_conn_info *conn)
{
#ifdef HAVE_FUSE_CONN_WANT_EXT
    if ((conn->capable_ext & (uint64_t)FUSE_CAP_PASSTHROUGH) == 0)
        return -1;
    conn->want_ext |= (uint64_t)FUSE_CAP_PASSTHROUGH;
#else
    if ((conn->capable & FUSE_CAP_PASSTHROUGH) == 0)
        return -1;
    conn->want |= FUSE_CAP_PASSTHROUGH;
#endif
    return 0;
}

static int pt_v2_register(int fuse_fd, int backing_fd)
{
    struct bindfs_pt_v2_map map;
    int id;

    if (fuse_fd < 0)
        return 0;
    memset(&map, 0, sizeof(map));
    map.fd = (int32_t)backing_fd;
    map.flags = 0;
    map.padding = 0;
    errno = 0;
    id = ioctl(fuse_fd, BINDFS_FUSE_DEV_IOC_BACKING_OPEN_V2, &map);
    if (pt_debug_on())
        fprintf(stderr,
                "bindfs-pt: v2 ioctl backing_open fuse_fd=%d backing_fd=%d -> id=%d errno=%d (%s)\n",
                fuse_fd, backing_fd, id, errno, strerror(errno));
    return id > 0 ? id : 0;
}

static void pt_v2_release(int fuse_fd, int backing_id)
{
    uint32_t id = (uint32_t)backing_id;

    if (fuse_fd >= 0 && backing_id > 0)
        (void)ioctl(fuse_fd, BINDFS_FUSE_DEV_IOC_BACKING_CLOSE_V2, &id);
}

static const struct bindfs_pt_backend pt_v2_upstream = {
    .name = "v2-upstream",
    .kind = BINDFS_PT_V2_UPSTREAM,
    .conn_init = pt_v2_conn_init,
    .register_backing = pt_v2_register,
    .release_backing = pt_v2_release,
};

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

int bindfs_pt_select(const char *request)
{
    int kind = pt_kind_from_name(request);

    if (kind < 0)
        return -1;
    pt_kind = (enum bindfs_pt_kind)kind;

    if (kind == BINDFS_PT_V1_GENERIC && request != NULL &&
        strncmp(request, "v1:", 3) == 0) {
        long nr = strtol(request + 3, NULL, 0);
        if (nr <= 0 || nr > 255)
            return -1;
        pt_v1_ioctl_nr = (int)nr;
    }

    pt_backend = NULL;
    switch (pt_kind) {
    case BINDFS_PT_V1_ANDROID:
        pt_v1_ioctl_nr = 127;
        pt_backend = &pt_v1_android;
        break;
    case BINDFS_PT_V1_GENERIC:
        pt_backend = &pt_v1_generic;
        break;
    case BINDFS_PT_V2_UPSTREAM:
        pt_backend = &pt_v2_upstream;
        break;
    case BINDFS_PT_AUTO:
    case BINDFS_PT_OFF:
    default:
        break;
    }
    return 0;
}

enum bindfs_pt_kind bindfs_pt_selected(void)
{
    return pt_kind;
}

const char *bindfs_pt_selected_name(void)
{
    return pt_backend != NULL ? pt_backend->name : "off";
}

int bindfs_pt_available(void)
{
    if (pt_kind == BINDFS_PT_OFF)
        return 0;
    if (pt_kind == BINDFS_PT_AUTO)
        return 1; /* resolved in bindfs_pt_conn_init() */
    return pt_backend != NULL;
}

int bindfs_pt_conn_init(struct fuse_conn_info *conn)
{
    if (pt_kind == BINDFS_PT_OFF || conn == NULL)
        return 0;

    if (pt_kind == BINDFS_PT_AUTO) {
        /* Prefer v2 when libfuse advertises it, otherwise try v1. */
        if (pt_v2_conn_init(conn) == 0) {
            pt_backend = &pt_v2_upstream;
            pt_kind = BINDFS_PT_V2_UPSTREAM;
            return 0;
        }
        if (pt_v1_conn_init(conn) == 0) {
            pt_backend = &pt_v1_android;
            pt_kind = BINDFS_PT_V1_ANDROID;
            return 0;
        }
        pt_kind = BINDFS_PT_OFF;
        return 0;
    }

    if (pt_backend == NULL || pt_backend->conn_init == NULL)
        return 0;
    if (pt_backend->conn_init(conn) != 0) {
        fprintf(stderr,
                "bindfs: passthrough backend %s is not supported by this "
                "kernel/libfuse combination; disabling\n",
                pt_backend->name);
        pt_kind = BINDFS_PT_OFF;
        pt_backend = NULL;
    }
    return 0;
}

int bindfs_pt_attach(struct fuse_file_info *fi, int backing_fd)
{
    int id;
    int fuse_fd;

    if (pt_backend == NULL || fi == NULL)
        return 0;
    fuse_fd = pt_get_fuse_fd();
    id = pt_backend->register_backing(fuse_fd, backing_fd);
    if (pt_debug_on())
        fprintf(stderr, "bindfs-pt: attach backend=%s fuse_fd=%d backing_fd=%d -> id=%d\n",
                pt_backend->name, fuse_fd, backing_fd, id);
    if (id <= 0)
        return 0;

    /* Both v1 and v2 kernels read a 32-bit id at the same offset of
     * fuse_open_out: passthrough_fh (v1) and backing_id (v2). libfuse's
     * high-level fill_open() writes fi->backing_id there and adds
     * FOPEN_PASSTHROUGH, which v1 kernels ignore. */
    fi->backing_id = id;
    return id;
}

void bindfs_pt_detach(struct fuse_file_info *fi)
{
    if (pt_backend == NULL || fi == NULL)
        return;
    if (fi->backing_id <= 0)
        return;
    pt_backend->release_backing(pt_fuse_fd, fi->backing_id);
    fi->backing_id = 0;
}

int bindfs_pt_incompatible(int direct_io, int forward_odirect,
                           int has_read_limiter, int has_write_limiter)
{
    return direct_io || forward_odirect || has_read_limiter || has_write_limiter;
}
