#ifndef JANUX_EXEC_POLICY_H
#define JANUX_EXEC_POLICY_H

static inline int jx_probe_guest_regfile(const char *guest_path, int access_mode) {
    char host[PATH_MAX_LEN];
    struct stat st;
    return resolve_guest_path(AT_FDCWD, guest_path, RP_FOLLOW | RP_EXIST,
                              host, sizeof(host), NULL, 0) >= 0 &&
           sc4(__NR_newfstatat, AT_FDCWD, (long)host, (long)&st, 0) == 0 &&
           S_ISREG(st.st_mode) &&
           sc3(__NR_faccessat, AT_FDCWD, (long)host, access_mode) == 0;
}

/* Policies see only the staged strings. The loader owns all argv/envp edits. */
#ifdef JANUX_EXEC_POLICY_INC
#include JANUX_EXEC_POLICY_INC
#else
static inline int jx_policy_resolve_foreign_elf(uint16_t e_machine, int envc, const char *const *envp,
                                                char *out_vpath, size_t out_sz) {
    (void)e_machine; (void)envc; (void)envp; (void)out_vpath; (void)out_sz;
    return 0;
}

static inline const char *jx_policy_extra_argv1(const char *host_path, int argc, const char *const *argv,
                                                int envc, const char *const *envp) {
    (void)host_path; (void)argc; (void)argv; (void)envc; (void)envp;
    return NULL;
}

static inline const char *jx_policy_ensure_preload(const char *interp, int envc, const char *const *envp) {
    (void)interp; (void)envc; (void)envp;
    return NULL;
}
#endif

#endif /* JANUX_EXEC_POLICY_H */
