#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

static int ensure_dir(const char *path) {
    if (mkdir(path, 0777) == 0 || errno == EEXIST) {
        return 0;
    }
    perror(path);
    return -1;
}

static const char *env_or(const char *name, const char *fallback) {
    const char *v = getenv(name);
    return (v && v[0] != '\0') ? v : fallback;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: ovl_shim <target_bin> [args...]\n");
        return 2;
    }
    const char *lower = env_or("OVL_LOWER", "/tmp/ovl_lower");
    const char *upper = env_or("OVL_UPPER", "/tmp/ovl_upper");
    const char *work = env_or("OVL_WORK", "/tmp/ovl_work");
    const char *merged = env_or("OVL_MERGED", "/mnt/ovl");

    if (unshare(CLONE_NEWUSER | CLONE_NEWNS) != 0) {
        perror("ovl_shim: unshare(CLONE_NEWUSER|CLONE_NEWNS)");
        return 126;
    }
    if (ensure_dir(lower) != 0 || ensure_dir(upper) != 0 ||
        ensure_dir(work) != 0 || ensure_dir(merged) != 0) {
        return 126;
    }

    char opts[1024];
    int n = snprintf(opts, sizeof(opts), "lowerdir=%s,upperdir=%s,workdir=%s",
                     lower, upper, work);
    if (n < 0 || (size_t)n >= sizeof(opts)) {
        fprintf(stderr, "ovl_shim: mount options too long\n");
        return 126;
    }
    if (mount("overlay", merged, "overlay", 0, opts) != 0) {
        perror("ovl_shim: mount(overlay)");
        return 126;
    }
    if (setenv("TMPDIR", merged, 1) != 0) {
        perror("ovl_shim: setenv(TMPDIR)");
        return 126;
    }
    if (chdir(merged) != 0) {
        perror("ovl_shim: chdir");
        return 126;
    }

    execv(argv[1], &argv[1]);
    perror("ovl_shim: execv");
    return 127;
}
