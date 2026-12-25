/*
 * bindfs passthrough backend framework
 *
 * Selects one of several kernel FUSE passthrough dialects at runtime and
 * gives bindfs a single set of hooks to call.
 *
 * Supported dialects:
 *   v1-android  - Android backport in MTK 4.14 kernels:
 *                 FUSE_PASSTHROUGH = 1<<31, ioctl PASSTHROUGH_OPEN (nr 127),
 *                 reply field fuse_open_out.passthrough_fh, no close ioctl.
 *   v1-generic  - same protocol as v1-android but ioctl number is configurable
 *                 (for vendor backports that moved the ioctl).
 *   v2-upstream - upstream >= 5.15:
 *                 FUSE_CAP_PASSTHROUGH, BACKING_OPEN (nr 1) / BACKING_CLOSE (nr 2),
 *                 reply field fuse_open_out.backing_id + FOPEN_PASSTHROUGH.
 *
 * The libfuse side must expose fuse_session_fd() and struct fuse_file_info::backing_id
 * (libfuse >= 3.17). For v1 dialects an additional libfuse patch is required;
 * see patches/libfuse-v1-capability.patch.
 */

#ifndef BINDFS_PT_BACKEND_H
#define BINDFS_PT_BACKEND_H

#include <stddef.h>
#include <stdint.h>

struct fuse_conn_info;
struct fuse_file_info;

enum bindfs_pt_kind {
    BINDFS_PT_OFF = 0,
    BINDFS_PT_AUTO,
    BINDFS_PT_V1_ANDROID,
    BINDFS_PT_V1_GENERIC,
    BINDFS_PT_V2_UPSTREAM,
};

struct bindfs_pt_backend {
    const char *name;
    enum bindfs_pt_kind kind;

    /* Called from bindfs_init(). Return 0 on success, -1 to disable. */
    int (*conn_init)(struct fuse_conn_info *conn);
    /* Register a backing fd. Return positive id, or <=0 to fall back. */
    int (*register_backing)(int fuse_fd, int backing_fd);
    /* Release a backing id. No-op for v1 (kernel releases on file close). */
    void (*release_backing)(int fuse_fd, int backing_id);
};

/* Public API used by bindfs.c */
int bindfs_pt_select(const char *request);
enum bindfs_pt_kind bindfs_pt_selected(void);
const char *bindfs_pt_selected_name(void);
int bindfs_pt_available(void);

int bindfs_pt_conn_init(struct fuse_conn_info *conn);
int bindfs_pt_attach(struct fuse_file_info *fi, int backing_fd);
void bindfs_pt_detach(struct fuse_file_info *fi);

/* Diagnostic: returns true when an option makes passthrough unsafe. */
int bindfs_pt_incompatible(int direct_io, int forward_odirect,
                           int has_read_limiter, int has_write_limiter);

#endif /* BINDFS_PT_BACKEND_H */
