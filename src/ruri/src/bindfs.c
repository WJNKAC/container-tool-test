// SPDX-License-Identifier: MIT
/*
 *
 * This file is part of ruri, with ABSOLUTELY NO WARRANTY.
 *
 * MIT License
 *
 * Copyright (c) 2022-2024 Moe-hacker
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 *
 *
 */
#include "include/ruri.h"
/*
 * This file provides the BINDFS: mount source support.
 * bindfs is an EXTERNAL binary (not linked into ruri), following the same
 * idea as the busybox detection in chroot.c:
 *   1. $RURI_BINDFS_BIN environment variable;
 *   2. "ruri-bindfs" next to the ruri executable itself;
 *   3. "bindfs" from $PATH.
 * If none is found, the mount is skipped with a warning.
 *
 * Source syntax (parsed by mount.c and stored verbatim in the config):
 *   BINDFS::<source>
 *   BINDFS::<options>::<source>
 * Options are comma separated:
 *   backend=<v1-android|v2-upstream|auto|off>
 *   uid=<uid>  gid=<gid>  other
 * Examples:
 *   -m BINDFS::/data/dir /mnt/dir
 *   -m BINDFS::backend=v2-upstream,uid=10000::/data/dir /mnt/dir
 */
#define RURI_BINDFS_SUPER_MAGIC 0x65735546
#define RURI_BINDFS_WAIT_SEC 8
#ifndef FUSE_SUPER_MAGIC
#define FUSE_SUPER_MAGIC RURI_BINDFS_SUPER_MAGIC
#endif

static bool bindfs_wait_mounted(const char *_Nonnull target)
{
	/*
	 * Wait until target is a FUSE mount (bindfs daemonizes).
	 */
	for (int i = 0; i < RURI_BINDFS_WAIT_SEC * 10; i++) {
		struct statfs buf;
		if (statfs(target, &buf) == 0 && (buf.f_type == FUSE_SUPER_MAGIC || buf.f_type == RURI_BINDFS_SUPER_MAGIC)) {
			return true;
		}
		struct timespec ts = { 0, 100 * 1000 * 1000 }; // 100ms.
		nanosleep(&ts, NULL);
	}
	return false;
}

bool ruri_bindfs_find_binary(char *_Nonnull out, size_t len)
{
	/*
	 * Find the external bindfs binary.
	 */
	// 1. Environment variable.
	const char *env = getenv("RURI_BINDFS_BIN");
	if (env != NULL && access(env, X_OK) == 0) {
		snprintf(out, len, "%s", env);
		return true;
	}
	// 2. Same directory as the ruri executable.
	// NOTE: ruri re-executes itself from a memfd, so /proc/self/exe points
	// to a memfd. argv[0] (from /proc/self/cmdline) is preserved across the
	// re-exec, and the "ruri_path" env is unset by ruri after arg parsing,
	// so prefer cmdline here.
	char exe[PATH_MAX] = { '\0' };
	ssize_t r = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
	if (r > 0) {
		exe[r] = '\0';
	}
	if (r <= 0 || strstr(exe, "memfd") != NULL) {
		// Recover argv[0] from /proc/self/cmdline.
		int cmdfd = open("/proc/self/cmdline", O_RDONLY);
		if (cmdfd >= 0) {
			ssize_t n = read(cmdfd, exe, sizeof(exe) - 1);
			close(cmdfd);
			if (n > 0) {
				exe[n] = '\0';
				r = n;
			}
		}
		// If argv[0] is relative, try to resolve it against the current cwd.
		if (r > 0 && exe[0] != '/') {
			char cwd[PATH_MAX];
			if (getcwd(cwd, sizeof(cwd)) != NULL) {
				char resolved[PATH_MAX * 2];
				snprintf(resolved, sizeof(resolved), "%s/%s", cwd, exe);
				if (access(resolved, F_OK) == 0) {
					snprintf(exe, sizeof(exe), "%s", resolved);
				}
			}
		}
	}
	// Also try the saved ruri_path as a last resort.
	const char *saved_path = getenv("ruri_path");
	if (r <= 0 && saved_path != NULL) {
		snprintf(exe, sizeof(exe), "%s", saved_path);
		r = strlen(exe);
	}
	if (r > 0) {
		char *slash = strrchr(exe, '/');
		if (slash != NULL) {
			slash[1] = '\0';
			char path[PATH_MAX];
			snprintf(path, sizeof(path), "%sruri-bindfs", exe);
			if (access(path, X_OK) == 0) {
				snprintf(out, len, "%s", path);
				return true;
			}
		}
	}
	// 3. $PATH.
	const char *path_env = getenv("PATH");
	if (path_env != NULL) {
		char *path_copy = strdup(path_env);
		char *dir = strtok(path_copy, ":");
		while (dir != NULL) {
			char path[PATH_MAX];
			snprintf(path, sizeof(path), "%s/bindfs", dir);
			if (access(path, X_OK) == 0) {
				snprintf(out, len, "%s", path);
				free(path_copy);
				return true;
			}
			dir = strtok(NULL, ":");
		}
		free(path_copy);
	}
	return false;
}

static bool bindfs_opts_valid(const char *s)
{
	/*
	 * A segment is only treated as options if ALL comma-separated items
	 * are known options. This prevents a source path containing "::"
	 * (e.g. "/data/a::b") from being misparsed as an options segment.
	 */
	bool any = false;
	char *copy = strdup(s);
	if (copy == NULL) {
		return false;
	}
	for (char *opt = strtok(copy, ","); opt != NULL; opt = strtok(NULL, ",")) {
		any = true;
		if (strncmp(opt, "backend=", strlen("backend=")) != 0 && strncmp(opt, "uid=", strlen("uid=")) != 0 && strncmp(opt, "gid=", strlen("gid=")) != 0 && strcmp(opt, "other") != 0) {
			free(copy);
			return false;
		}
	}
	free(copy);
	return any;
}

static bool bindfs_numeric(const char *s)
{
	if (s == NULL || *s == '\0') {
		return false;
	}
	for (const char *p = s; *p != '\0'; p++) {
		if (*p < '0' || *p > '9') {
			return false;
		}
	}
	return true;
}

int ruri_bindfs_mount(const char *_Nonnull spec, const char *_Nonnull target, unsigned int mountflags)
{
	/*
	 * Mount a bindfs passthrough mount.
	 * spec: "BINDFS::[options::]<source>", spec is already stripped of
	 * "BINDFS::" by the caller.
	 * Returns 0 on success, -1 on failure.
	 */
	// Parse options and source.
	char *work = strdup(spec);
	char *opts_str = NULL;
	char *source = NULL;
	char *first_sep = strstr(work, "::");
	if (first_sep != NULL) {
		// Tentatively split at the first "::" and validate ONLY the
		// options segment; validating the whole spec here would always
		// fail, because the last comma-token would contain "::source".
		*first_sep = '\0';
		if (bindfs_opts_valid(work)) {
			// Only treat the first segment as options when it fully
			// parses as known options; otherwise the whole spec is
			// the source, so paths containing "::" cannot be smuggled in.
			opts_str = work;
			source = first_sep + 2;
		} else {
			*first_sep = ':';
			source = work;
		}
	} else {
		source = work;
	}
	if (strlen(source) == 0) {
		ruri_error("{red}Error: {base}Invalid BINDFS mount source: %s\n", spec);
		free(work);
		return -1;
	}
	if (source[0] != '/') {
		// Also blocks a leading '-' from being parsed as a bindfs
		// option by bindfs's getopt (argument injection).
		ruri_error("{red}Error: {base}BINDFS source must be an absolute path: %s\n", source);
		free(work);
		return -1;
	}
	// Defaults.
	char backend[64] = "auto";
	char uid[64] = { '\0' };
	char gid[64] = { '\0' };
	bool allow_other = false;
	if (opts_str != NULL) {
		char *opt = strtok(opts_str, ",");
		while (opt != NULL) {
			if (strncmp(opt, "backend=", strlen("backend=")) == 0) {
				// Whitelist the backend value: it is embedded into
				// bindfs's own "--passthrough=" argument.
				const char *val = opt + strlen("backend=");
				bool ok = strcmp(val, "auto") == 0 || strcmp(val, "off") == 0 || strcmp(val, "v1") == 0 || strcmp(val, "v1-android") == 0 || strncmp(val, "v1:", 3) == 0 || strcmp(val, "v2") == 0 || strcmp(val, "v2-upstream") == 0;
				if (!ok) {
					ruri_error("{red}Error: {base}Invalid BINDFS backend: %s\n", val);
					free(work);
					return -1;
				}
				snprintf(backend, sizeof(backend), "%s", val);
			} else if (strncmp(opt, "uid=", strlen("uid=")) == 0) {
				if (!bindfs_numeric(opt + strlen("uid="))) {
					ruri_error("{red}Error: {base}BINDFS uid must be numeric: %s\n", opt);
					free(work);
					return -1;
				}
				snprintf(uid, sizeof(uid), "%s", opt + strlen("uid="));
			} else if (strncmp(opt, "gid=", strlen("gid=")) == 0) {
				if (!bindfs_numeric(opt + strlen("gid="))) {
					ruri_error("{red}Error: {base}BINDFS gid must be numeric: %s\n", opt);
					free(work);
					return -1;
				}
				snprintf(gid, sizeof(gid), "%s", opt + strlen("gid="));
			} else if (strcmp(opt, "other") == 0) {
				allow_other = true;
			} else {
				ruri_warning("{yellow}Warning: {base}Unknown BINDFS option: %s\n", opt);
			}
			opt = strtok(NULL, ",");
		}
	}
	// Find external binary.
	char exe_hint[PATH_MAX] = { '\0' };
	ssize_t hint_len = readlink("/proc/self/exe", exe_hint, sizeof(exe_hint) - 1);
	if (hint_len > 0) {
		exe_hint[hint_len] = '\0';
	} else {
		snprintf(exe_hint, sizeof(exe_hint), "(unreadable)");
	}
	char bin[PATH_MAX] = { '\0' };
	if (!ruri_bindfs_find_binary(bin, sizeof(bin))) {
		const char *saved = getenv("ruri_path");
		ruri_warning("{yellow}Warning: {base}No bindfs binary found (tried $RURI_BINDFS_BIN, ruri-bindfs next to ruri [exe=%s, ruri_path=%s, rexec=%s], bindfs in $PATH), skipping BINDFS mount for %s\n", exe_hint, saved ? saved : "(null)", getenv("ruri_rexec") ? "yes" : "no", target);
		free(work);
		return -1;
	}
	// The source must exist.
	struct stat st;
	if (stat(source, &st) != 0) {
		ruri_error("{red}Error: {base}BINDFS source does not exist: %s\n", source);
		free(work);
		return -1;
	}
	// Build argv.
	char *argv[32] = { 0 };
	int argc = 0;
	argv[argc++] = bin;
	char backend_opt[128];
	snprintf(backend_opt, sizeof(backend_opt), "--passthrough=%s", backend);
	argv[argc++] = backend_opt;
	if (uid[0] != '\0') {
		argv[argc++] = "-u";
		argv[argc++] = uid;
	}
	if (gid[0] != '\0') {
		argv[argc++] = "-g";
		argv[argc++] = gid;
	}
	if (allow_other) {
		argv[argc++] = "-o";
		argv[argc++] = "allow_other";
	}
	if ((mountflags & MS_RDONLY) != 0) {
		argv[argc++] = "-o";
		argv[argc++] = "ro";
	}
	// "--" terminates bindfs option parsing, so the source cannot inject
	// bindfs arguments even if it starts with '-' (belt-and-braces on top
	// of the absolute-path check above).
	argv[argc++] = "--";
	argv[argc++] = (char *)source;
	argv[argc++] = (char *)target;
	argv[argc] = NULL;
	ruri_log("{base}Mounting {cyan}%s{base} to {cyan}%s{base} with bindfs backend {cyan}%s{base}\n", source, target, backend);
	// bindfs daemonizes itself, so we just exec it and wait.
	pid_t pid = fork();
	if (pid < 0) {
		ruri_error("{red}Error: {base}fork() failed for bindfs\n");
		free(work);
		return -1;
	}
	if (pid == 0) {
		// Child: redirect daemon stdout to /dev/null to keep ruri's
		// stdout clean. stderr is intentionally kept visible so that
		// bindfs's passthrough-degrade warning ("...disabling") is not
		// silently swallowed - otherwise an explicit
		// --passthrough=v2-upstream could silently downgrade to a plain
		// FUSE mount without any trace.
		int devnull = open("/dev/null", O_WRONLY);
		if (devnull >= 0) {
			dup2(devnull, STDOUT_FILENO);
		}
		execv(bin, argv);
		// execv() only returns on error.
		_exit(127);
	}
	// Parent: wait for daemon init.
	int status = 0;
	waitpid(pid, &status, 0);
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		ruri_warning("{yellow}Warning: {base}bindfs exited with status %d, mount may have failed\n", WIFEXITED(status) ? WEXITSTATUS(status) : -1);
	}
	if (!bindfs_wait_mounted(target)) {
		ruri_warning("{yellow}Warning: {base}bindfs mount did not appear in %ds, continuing\n", RURI_BINDFS_WAIT_SEC);
		// Residue guard: bindfs daemonizes internally, so we cannot track
		// the daemon pid. If the mount appears late (after our wait
		// timeout), it would be orphaned: not tracked by the caller's
		// error path. Do a final check and lazily detach it so the FUSE
		// connection is aborted and the daemon exits (it sees ENODEV on
		// /dev/fuse). ruri -U would also catch it via extra_mountpoint,
		// but only if the container keeps running until then.
		struct statfs buf;
		if (statfs(target, &buf) == 0 && (buf.f_type == FUSE_SUPER_MAGIC || buf.f_type == RURI_BINDFS_SUPER_MAGIC)) {
			ruri_warning("{yellow}Warning: {base}late bindfs mount detected at %s, detaching\n", target);
			umount2(target, MNT_DETACH);
		}
		free(work);
		return -1;
	}
	free(work);
	return 0;
}
