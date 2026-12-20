/*
 * Local copies of the UAPI bits needed by the passthrough backends.
 *
 * We do NOT include <linux/fuse.h> here: v1 and v2 kernels disagree on ioctl
 * numbers, argument structs and flag bits, and the system header only matches
 * the host kernel. Declaring them locally keeps the framework buildable on
 * any host.
 */

#ifndef BINDFS_PT_COMPAT_H
#define BINDFS_PT_COMPAT_H

#include <stdint.h>
#include <sys/ioctl.h>

#define BINDFS_FUSE_DEV_IOC_MAGIC 229

/* ---- v1 (Android backport, e.g. OPPO MT6853 4.14.186) ---- */
#define BINDFS_FUSE_PASSTHROUGH_V1 (1UL << 31)
#define BINDFS_FOPEN_PASSTHROUGH_V1 (1U << 7) /* not used by v1 kernel */

struct bindfs_pt_v1_arg {
    uint32_t fd;
    uint32_t len;
    void *vec;
};

#define BINDFS_FUSE_DEV_IOC_PASSTHROUGH_OPEN_V1 \
    _IOW(BINDFS_FUSE_DEV_IOC_MAGIC, 127, struct bindfs_pt_v1_arg)

/* ---- v2 (upstream >= 5.15) ---- */
struct bindfs_pt_v2_map {
    int32_t fd;
    uint32_t flags;
    uint64_t padding;
};

#define BINDFS_FUSE_DEV_IOC_BACKING_OPEN_V2 \
    _IOW(BINDFS_FUSE_DEV_IOC_MAGIC, 1, struct bindfs_pt_v2_map)
#define BINDFS_FUSE_DEV_IOC_BACKING_CLOSE_V2 \
    _IOW(BINDFS_FUSE_DEV_IOC_MAGIC, 2, uint32_t)

/* libfuse >= 3.17 maps FUSE_CAP_PASSTHROUGH itself; keep our own value for
 * version checks so the framework compiles against older headers too. */
#ifndef FUSE_CAP_PASSTHROUGH
#define BINDFS_FUSE_CAP_PASSTHROUGH_VALUE (1UL << 29)
#else
#define BINDFS_FUSE_CAP_PASSTHROUGH_VALUE FUSE_CAP_PASSTHROUGH
#endif

/* libfuse patch defines this when it learned to negotiate the v1 bit. */
#ifndef FUSE_CAP_PASSTHROUGH_V1
#define FUSE_CAP_PASSTHROUGH_V1 (1UL << 30)
#endif

#endif /* BINDFS_PT_COMPAT_H */
