/*
 * systemctl-lite — a minimal systemctl client for System A containers.
 *
 * Talks to the org.freedesktop.systemd1 name published by the
 * systema-sysw.systemd D-Bus bridge over the standard system bus.
 * Only dependency: dbus-1 (libdbus), which ships with the dbus
 * package and exists in any Debian rootfs.  No libsystemd.
 *
 * Unlike the real systemctl it has no PID 1 / chroot guard, so it
 * works inside ruri chroots where System A runs as a plain process.
 *
 * Supported commands:
 *   list-units [pattern...]        list-unit-files [pattern...]
 *   start|stop|restart|try-restart UNIT...
 *   reload|reload-or-restart UNIT...
 *   daemon-reload
 *   is-active|is-failed UNIT...
 *   is-enabled UNIT...
 *   status|show UNIT...
 *
 * enable/disable/link are intentionally not implemented: the bridge
 * does not expose EnableUnitFiles/DisableUnitFiles.
 *
 * Build:  make
 * Cross:  make CC=aarch64-linux-gnu-gcc \
 *             PKG_CONFIG_SYSROOT_DIR=<sysroot> ...
 */
#include <dbus/dbus.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DEST   "org.freedesktop.systemd1"
#define MPATH  "/org/freedesktop/systemd1"
#define IFACE  "org.freedesktop.systemd1.Manager"
#define UNITIF "org.freedesktop.systemd1.Unit"
#define PROPIF "org.freedesktop.DBus.Properties"

static const char *prog = "systemctl";

static void die(const char *what, DBusError *err) {
	fprintf(stderr, "%s: %s%s%s\n", prog, what,
		err && dbus_error_is_set(err) ? ": " : "",
		err && dbus_error_is_set(err) ? err->message : "");
	exit(1);
}

static DBusConnection *bus(void) {
	DBusError err;
	dbus_error_init(&err);
	DBusConnection *c = dbus_bus_get(DBUS_BUS_SYSTEM, &err);
	if (!c)
		die("cannot connect to system bus (is the broker running?)", &err);
	dbus_connection_set_exit_on_disconnect(c, FALSE);
	return c;
}

/* Generic synchronous call: call_at(path, iface, member, type1, val1,
 * ..., DBUS_TYPE_INVALID).  Types and values are interleaved.
 * NOTE: dbus >= 1.15 has a broken/changed dbus_message_append_args_valist
 * on some builds; arguments are appended manually via the iterator. */
static DBusMessage *call_at_q(DBusConnection *c, const char *path,
			      const char *iface, int quiet,
			      const char *member, ...)
{
	DBusError err;
	dbus_error_init(&err);
	DBusMessage *m = dbus_message_new_method_call(DEST, path, iface, member);
	if (!m)
		die("out of memory", NULL);

	va_list ap;
	va_start(ap, member);
	int first = va_arg(ap, int);
	if (first != DBUS_TYPE_INVALID) {
		DBusMessageIter it;
		dbus_message_iter_init_append(m, &it);
		int t = first;
		while (t != DBUS_TYPE_INVALID) {
			switch (t) {
			case DBUS_TYPE_STRING:
			case DBUS_TYPE_OBJECT_PATH: {
				char *s = va_arg(ap, char *);
				if (!dbus_message_iter_append_basic(&it, t, &s))
					die("out of memory", NULL);
				break;
			}
			case DBUS_TYPE_UINT32: {
				dbus_uint32_t v = va_arg(ap, dbus_uint32_t);
				if (!dbus_message_iter_append_basic(&it, t, &v))
					die("out of memory", NULL);
				break;
			}
			case DBUS_TYPE_BOOLEAN: {
				int v = va_arg(ap, int);
				dbus_bool_t b = v ? TRUE : FALSE;
				if (!dbus_message_iter_append_basic(&it, t, &b))
					die("out of memory", NULL);
				break;
			}
			default:
				die("unsupported argument type in call_at", NULL);
			}
			t = va_arg(ap, int);
		}
	}
	va_end(ap);

	DBusMessage *r = dbus_connection_send_with_reply_and_block(c, m, -1, &err);
	dbus_message_unref(m);
	if (!r) {
		const char *name = err.name ? err.name : "";
		if (strstr(name, "UnknownUnit") || strstr(name, "NoSuchUnit")) {
			fprintf(stderr, "%s: unit not found\n", prog);
			exit(3);
		}
		if (quiet) {
			dbus_error_free(&err);
			return NULL;
		}
		die("call failed", &err);
	}
	return r;
}

#define call_at(c_, p_, i_, m_, ...) \
	call_at_q((c_), (p_), (i_), 0, (m_), ##__VA_ARGS__)

static char *get_unit_path(DBusConnection *c, const char *unit) {
	DBusMessage *r = call_at(c, MPATH, IFACE, "GetUnit",
				 DBUS_TYPE_STRING, unit, DBUS_TYPE_INVALID);
	char *path = NULL;
	if (!dbus_message_get_args(r, NULL, DBUS_TYPE_OBJECT_PATH, &path,
				   DBUS_TYPE_INVALID))
		die("bad reply from GetUnit", NULL);
	char *copy = strdup(path);
	dbus_message_unref(r);
	return copy;
}

/* Properties.Get returning a string/uint/bool as text (or NULL for other
 * variant types). */
static char *prop_text(DBusConnection *c, const char *upath, const char *prop)
{
	DBusMessage *r = call_at(c, upath, PROPIF, "Get",
				 DBUS_TYPE_STRING, UNITIF,
				 DBUS_TYPE_STRING, prop, DBUS_TYPE_INVALID);
	DBusMessageIter top, var;
	char *out = NULL;
	/* dbus >= 1.16: dbus_message_iter_init returns dbus_bool_t
	 * (success flag), NOT the type code. */
	if (!dbus_message_iter_init(r, &top) ||
	    dbus_message_iter_get_arg_type(&top) != DBUS_TYPE_VARIANT)
		die("bad property reply", NULL);
	dbus_message_iter_recurse(&top, &var);
	switch (dbus_message_iter_get_arg_type(&var)) {
	case DBUS_TYPE_STRING: {
		char *s;
		dbus_message_iter_get_basic(&var, &s);
		out = strdup(s);
		break;
	}
	case DBUS_TYPE_UINT32:
	case DBUS_TYPE_INT32: {
		dbus_uint32_t v = 0;
		dbus_message_iter_get_basic(&var, &v);
		char buf[32];
		snprintf(buf, sizeof buf, "%u", v);
		out = strdup(buf);
		break;
	}
	case DBUS_TYPE_BOOLEAN: {
		dbus_bool_t v = FALSE;
		dbus_message_iter_get_basic(&var, &v);
		out = strdup(v ? "yes" : "no");
		break;
	}
	}
	dbus_message_unref(r);
	return out ? out : strdup("");
}

static dbus_uint32_t prop_u32(DBusConnection *c, const char *upath,
			      const char *prop)
{
	DBusMessage *r = call_at_q(c, upath, PROPIF, 1, "Get",
				   DBUS_TYPE_STRING, UNITIF,
				   DBUS_TYPE_STRING, prop, DBUS_TYPE_INVALID);
	if (!r)
		return 0;	/* property not exposed by the bridge */
	DBusMessageIter top, var;
	dbus_uint32_t v = 0;
	if (!dbus_message_iter_init(r, &top) ||
	    dbus_message_iter_get_arg_type(&top) != DBUS_TYPE_VARIANT)
		die("bad property reply", NULL);
	dbus_message_iter_recurse(&top, &var);
	switch (dbus_message_iter_get_arg_type(&var)) {
	case DBUS_TYPE_UINT32:
		dbus_message_iter_get_basic(&var, &v);
		break;
	case DBUS_TYPE_INT32: {
		dbus_int32_t i = 0;
		dbus_message_iter_get_basic(&var, &i);
		v = (dbus_uint32_t)i;
		break;
	}
	}
	dbus_message_unref(r);
	return v;
}

/* ------------------------------------------------------------------ */
static int match(const char *s, int n, char **pats) {
	if (n == 0)
		return 1;
	for (int i = 0; i < n; i++)
		if (strstr(s, pats[i]))
			return 1;
	return 0;
}

static int cmd_list_units(DBusConnection *c, int argc, char **argv) {
	DBusMessage *r = call_at(c, MPATH, IFACE, "ListUnits", DBUS_TYPE_INVALID);
	DBusMessageIter top, arr;
	dbus_message_iter_init(r, &top);
	if (dbus_message_iter_get_arg_type(&top) != DBUS_TYPE_ARRAY)
		die("bad reply from ListUnits", NULL);
	dbus_message_iter_recurse(&top, &arr);
	printf("%-40s %-8s %-8s %-12s %s\n",
	       "UNIT", "LOAD", "ACTIVE", "SUB", "DESCRIPTION");
	while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_STRUCT) {
		DBusMessageIter st;
		dbus_message_iter_recurse(&arr, &st);
		char *name, *desc, *load, *active, *sub;
		dbus_message_iter_get_basic(&st, &name);   /* unit name */
		dbus_message_iter_next(&st);
		dbus_message_iter_get_basic(&st, &desc);   /* description */
		dbus_message_iter_next(&st);
		dbus_message_iter_get_basic(&st, &load);   /* load state */
		dbus_message_iter_next(&st);
		dbus_message_iter_get_basic(&st, &active); /* active state */
		dbus_message_iter_next(&st);
		dbus_message_iter_get_basic(&st, &sub);    /* sub state */
		for (int i = 0; i < 4; i++)                 /* followed, path, job type, job path */
			dbus_message_iter_next(&st);
		if (match(name, argc, argv))
			printf("%-40s %-8s %-8s %-12s %s\n",
			       name, load, active, sub, desc);
		dbus_message_iter_next(&arr);
	}
	dbus_message_unref(r);
	return 0;
}

static int cmd_list_unit_files(DBusConnection *c, int argc, char **argv) {
	DBusMessage *r = call_at(c, MPATH, IFACE, "ListUnitFiles",
				 DBUS_TYPE_INVALID);
	DBusMessageIter top, arr;
	dbus_message_iter_init(r, &top);
	if (dbus_message_iter_get_arg_type(&top) != DBUS_TYPE_ARRAY)
		die("bad reply from ListUnitFiles", NULL);
	dbus_message_iter_recurse(&top, &arr);
	printf("%-56s %s\n", "UNIT FILE", "STATE");
	while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_STRUCT) {
		DBusMessageIter st;
		dbus_message_iter_recurse(&arr, &st);
		char *path, *state;
		dbus_message_iter_get_basic(&st, &path);
		dbus_message_iter_next(&st);
		dbus_message_iter_get_basic(&st, &state);
		if (match(path, argc, argv))
			printf("%-56s %s\n", path, state);
		dbus_message_iter_next(&arr);
	}
	dbus_message_unref(r);
	return 0;
}

static int cmd_job(DBusConnection *c, const char *member,
		   int argc, char **argv, const char *verb)
{
	if (argc < 1) {
		fprintf(stderr, "%s: %s requires a unit\n", prog, verb);
		return 1;
	}
	for (int i = 0; i < argc; i++) {
		DBusMessage *r = call_at(c, MPATH, IFACE, member,
					 DBUS_TYPE_STRING, argv[i],
					 DBUS_TYPE_STRING, "replace",
					 DBUS_TYPE_INVALID);
		dbus_message_unref(r);
		printf("%s %s\n", verb, argv[i]);
	}
	return 0;
}

static int cmd_daemon_reload(DBusConnection *c) {
	DBusMessage *r = call_at(c, MPATH, IFACE, "Reload", DBUS_TYPE_INVALID);
	dbus_message_unref(r);
	return 0;
}

static int cmd_is_active(DBusConnection *c, int argc, char **argv, int failed)
{
	if (argc < 1) {
		fprintf(stderr, "%s: is-active/is-failed requires a unit\n", prog);
		return 1;
	}
	int ret = 0;
	for (int i = 0; i < argc; i++) {
		char *up = get_unit_path(c, argv[i]);
		char *state = prop_text(c, up, "ActiveState");
		printf("%s\n", state);
		int ok = failed
			? strcmp(state, "failed") == 0
			: strcmp(state, "active") == 0 ||
			  strcmp(state, "reloading") == 0 ||
			  strcmp(state, "activating") == 0;
		if (!ok && ret == 0)
			ret = 3;
		free(up);
		free(state);
	}
	return ret;
}

static int cmd_is_enabled(DBusConnection *c, int argc, char **argv) {
	if (argc < 1) {
		fprintf(stderr, "%s: is-enabled requires a unit\n", prog);
		return 1;
	}
	for (int i = 0; i < argc; i++) {
		DBusMessage *r = call_at(c, MPATH, IFACE, "GetUnitFileState",
					 DBUS_TYPE_STRING, argv[i],
					 DBUS_TYPE_INVALID);
		char *st = NULL;
		if (dbus_message_get_args(r, NULL, DBUS_TYPE_STRING, &st,
					  DBUS_TYPE_INVALID))
			printf("%s\n", st);
		dbus_message_unref(r);
	}
	return 0;
}

static int cmd_status(DBusConnection *c, int argc, char **argv)
{
	if (argc < 1) {
		fprintf(stderr, "%s: status requires a unit\n", prog);
		return 1;
	}
	int ret = 0;
	for (int i = 0; i < argc; i++) {
		char *up = get_unit_path(c, argv[i]);
		char *desc = prop_text(c, up, "Description");
		char *load = prop_text(c, up, "LoadState");
		char *act  = prop_text(c, up, "ActiveState");
		char *sub  = prop_text(c, up, "SubState");
		char *frag = prop_text(c, up, "FragmentPath");
		dbus_uint32_t pid = prop_u32(c, up, "MainPID");
		printf("* %s - %s\n", argv[i], desc);
		printf("   Loaded: %s (%s)\n", load,
		       frag[0] ? frag : "no unit file");
		printf("   Active: %s (%s)\n", act, sub);
		if (pid)
			printf(" Main PID: %u\n", pid);
		if (strcmp(act, "active") != 0 && ret == 0)
			ret = 3;
		free(up); free(desc); free(load); free(act); free(sub); free(frag);
	}
	return ret;
}

static int cmd_show(DBusConnection *c, int argc, char **argv)
{
	if (argc < 1) {
		fprintf(stderr, "%s: show requires a unit\n", prog);
		return 1;
	}
	for (int i = 0; i < argc; i++) {
		char *up = get_unit_path(c, argv[i]);
		DBusMessage *r = call_at(c, up, PROPIF, "GetAll",
					 DBUS_TYPE_STRING, UNITIF,
					 DBUS_TYPE_INVALID);
		DBusMessageIter top, arr;
		dbus_message_iter_init(r, &top);
		if (dbus_message_iter_get_arg_type(&top) != DBUS_TYPE_ARRAY)
			die("bad GetAll reply", NULL);
		dbus_message_iter_recurse(&top, &arr);
		while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_STRUCT) {
			DBusMessageIter f, v;
			char *key;
			dbus_message_iter_recurse(&arr, &f);
			dbus_message_iter_get_basic(&f, &key);
			dbus_message_iter_next(&f);        /* to variant */
			dbus_message_iter_recurse(&f, &v);
			switch (dbus_message_iter_get_arg_type(&v)) {
			case DBUS_TYPE_STRING: {
				char *val;
				dbus_message_iter_get_basic(&v, &val);
				printf("%s=%s\n", key, val);
				break;
			}
			case DBUS_TYPE_UINT32:
			case DBUS_TYPE_INT32: {
				dbus_uint32_t val;
				dbus_message_iter_get_basic(&v, &val);
				printf("%s=%u\n", key, val);
				break;
			}
			case DBUS_TYPE_BOOLEAN: {
				dbus_bool_t val;
				dbus_message_iter_get_basic(&v, &val);
				printf("%s=%s\n", key, val ? "yes" : "no");
				break;
			}
			default:
				printf("%s=<...>\n", key);
			}
			dbus_message_iter_next(&arr);
		}
		dbus_message_unref(r);
		free(up);
	}
	return 0;
}

static void usage(void) {
	fprintf(stderr,
"systemctl-lite — client for the System A systemd1 D-Bus bridge\n"
"usage: %s COMMAND [UNIT...]\n"
"  list-units [pattern]      list loaded units\n"
"  list-unit-files [pattern] list unit files\n"
"  start|stop|restart|try-restart UNIT...\n"
"  reload|reload-or-restart UNIT...\n"
"  daemon-reload             rescan unit files\n"
"  is-active|is-failed UNIT...\n"
"  is-enabled UNIT...\n"
"  status|show UNIT...\n"
"\n"
"Unit arguments without a suffix get \".service\" appended (like systemctl).\n",
		prog);
}

/* Mirror upstream systemd's unit_name_mangle_with_suffix() (src/basic/unit-name.c):
 * the daemon's LoadUnit expects a full unit name, and systemctl performs the
 * mangling client-side — an argument without a valid unit-type suffix gets
 * ".service" appended.  Glob patterns are passed through untouched. */
static const char *unit_type_suffixes[] = {
	"service", "socket", "target", "mount", "device", "timer",
	"path", "slice", "scope", "automount", "swap",
};

static int mangle_unit(char *dst, size_t dstsz, const char *name)
{
	const char *dot = strrchr(name, '.');

	if (strpbrk(name, "*?[")) {          /* glob pattern: leave as-is */
		snprintf(dst, dstsz, "%s", name);
		return 0;
	}
	if (dot && dot != name) {
		size_t i;
		for (i = 0; i < sizeof(unit_type_suffixes) / sizeof(*unit_type_suffixes); i++)
			if (!strcmp(dot + 1, unit_type_suffixes[i])) {
				snprintf(dst, dstsz, "%s", name);
				return 0;
			}
	}
	snprintf(dst, dstsz, "%s.service", name);
	return 1;
}

static char mangled_units[64][300];

static int takes_units(const char *cmd)
{
	return !strcmp(cmd, "start") || !strcmp(cmd, "stop") ||
	       !strcmp(cmd, "restart") || !strcmp(cmd, "try-restart") ||
	       !strcmp(cmd, "reload") || !strcmp(cmd, "reload-or-restart") ||
	       !strcmp(cmd, "is-active") || !strcmp(cmd, "is-failed") ||
	       !strcmp(cmd, "is-enabled") || !strcmp(cmd, "status") ||
	       !strcmp(cmd, "show");
}

int main(int argc, char **argv)
{
	if (argc >= 1)
		prog = strrchr(argv[0], '/') ? strrchr(argv[0], '/') + 1 : argv[0];
	if (argc < 2) {
		usage();
		return 1;
	}
	const char *cmd = argv[1];
	int nargs = argc - 2;
	char **args = argv + 2;

	if (takes_units(cmd)) {
		for (int i = 0; i < nargs && i < 64; i++) {
			if (mangle_unit(mangled_units[i], sizeof(mangled_units[i]),
					args[i]))
				args[i] = mangled_units[i];
		}
	}

	DBusConnection *c = bus();

	if (!strcmp(cmd, "list-units"))
		return cmd_list_units(c, nargs, args);
	if (!strcmp(cmd, "list-unit-files"))
		return cmd_list_unit_files(c, nargs, args);
	if (!strcmp(cmd, "start"))
		return cmd_job(c, "StartUnit", nargs, args, "start");
	if (!strcmp(cmd, "stop"))
		return cmd_job(c, "StopUnit", nargs, args, "stop");
	if (!strcmp(cmd, "restart"))
		return cmd_job(c, "RestartUnit", nargs, args, "restart");
	if (!strcmp(cmd, "try-restart"))
		return cmd_job(c, "TryRestartUnit", nargs, args, "try-restart");
	if (!strcmp(cmd, "reload"))
		return cmd_job(c, "ReloadUnit", nargs, args, "reload");
	if (!strcmp(cmd, "reload-or-restart"))
		return cmd_job(c, "ReloadOrRestartUnit", nargs, args,
			       "reload-or-restart");
	if (!strcmp(cmd, "daemon-reload"))
		return cmd_daemon_reload(c);
	if (!strcmp(cmd, "is-active"))
		return cmd_is_active(c, nargs, args, 0);
	if (!strcmp(cmd, "is-failed"))
		return cmd_is_active(c, nargs, args, 1);
	if (!strcmp(cmd, "is-enabled"))
		return cmd_is_enabled(c, nargs, args);
	if (!strcmp(cmd, "status"))
		return cmd_status(c, nargs, args);
	if (!strcmp(cmd, "show"))
		return cmd_show(c, nargs, args);

	usage();
	return 1;
}
