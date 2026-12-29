#define _GNU_SOURCE
#include "harness.h"

#include <dirent.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stddef.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <sys/wait.h>
#include "jx_vtty_proto.h"

#ifndef SYSFS_MAGIC
#define SYSFS_MAGIC 0x62656572L
#endif
#ifndef FIONREAD
#define FIONREAD 0x541B
#endif
#ifndef TIOCGWINSZ
#define TIOCGWINSZ 0x5413
#endif
#ifndef TIOCGPGRP
#define TIOCGPGRP 0x540F
#endif

/* ---------------- Host Mock Daemon (--mock-server <vtty_dir>) ---------------- */

static void write_all_or_ignore(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, p + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return;
        }
        if (n == 0) return;
        off += (size_t)n;
    }
}

static void touch_file(const char *path, const char *content) {
    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0660);
    if (fd >= 0) {
        if (content) write_all_or_ignore(fd, content, strlen(content));
        close(fd);
    }
}

static int make_unix_listener(const char *dir, const char *name, int sock_type) {
    int fd = socket(AF_UNIX, sock_type | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;

    struct sockaddr_un un;
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;

    char full[4096];
    int n = snprintf(full, sizeof(full), "%s/%s", dir, name);
    if (n <= 0 || (size_t)n >= sizeof(full)) {
        close(fd);
        return -1;
    }
    unlink(full);

    int dfd = -1;
    socklen_t slen = 0;
    if ((size_t)n < sizeof(un.sun_path)) {
        memcpy(un.sun_path, full, (size_t)n + 1);
        slen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + (size_t)n + 1);
    } else {
        dfd = open(dir, O_PATH | O_DIRECTORY | O_CLOEXEC);
        if (dfd < 0) {
            close(fd);
            return -1;
        }
        int pn = snprintf(un.sun_path, sizeof(un.sun_path), "/proc/self/fd/%d/%s", dfd, name);
        if (pn <= 0 || (size_t)pn >= sizeof(un.sun_path)) {
            close(dfd);
            close(fd);
            return -1;
        }
        slen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + (size_t)pn + 1);
    }

    int br = bind(fd, (struct sockaddr *)&un, slen);
    if (dfd >= 0) close(dfd);
    if (br != 0 || listen(fd, 64) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int parse_peer_oxtt(const struct sockaddr_un *un, socklen_t alen,
                           uint8_t *kind_out, uint8_t *idx_out,
                           int *writable_out, uint64_t *cookie_out) {
    if (!un || alen < (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 26U) ||
        un->sun_family != AF_UNIX) {
        return 0;
    }
    const char *p = un->sun_path;
    size_t len = (size_t)alen - offsetof(struct sockaddr_un, sun_path);
    if (p[0] != '\0' || strncmp(p + 1, VTTY_ADDR_PREFIX, VTTY_ADDR_PREFIX_LEN) != 0) return 0;
    size_t pos = 1U + VTTY_ADDR_PREFIX_LEN;
    uint8_t kind = 0;
    if (p[pos] == 'a') kind = VTTY_KIND_ACM;
    else if (p[pos] == 'u') kind = VTTY_KIND_USB;
    else return 0;
    pos++;
    uint32_t idx = 0;
    size_t dstart = pos;
    while (pos < len && p[pos] >= '0' && p[pos] <= '9') {
        idx = idx * 10U + (uint32_t)(p[pos] - '0');
        pos++;
        if (idx >= VTTY_MAX_PORTS) return 0;
    }
    if (pos == dstart || (pos - dstart > 1 && p[dstart] == '0')) return 0;
    if (pos + 18 != len) return 0;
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
    *kind_out = kind;
    *idx_out = (uint8_t)idx;
    *writable_out = writable;
    *cookie_out = cookie;
    return 1;
}

struct mock_port {
    struct vtty_termios2 tio;
    uint32_t modem;
    int brk;
    int outq;
    int last_sbrk_arg;
    uint64_t excl_cookie;
    uint64_t flock_ex_cookie;
    int flock_sh_count;
};

struct mock_client {
    int fd;
    uint8_t kind;
    uint8_t idx;
    int writable;
    uint64_t cookie;
    int has_sh_lock;
};

static int port_slot(uint8_t kind, uint8_t idx) {
    if (idx >= VTTY_MAX_PORTS) return -1;
    if (kind == VTTY_KIND_ACM) return (int)idx;
    if (kind == VTTY_KIND_USB) return (int)(VTTY_MAX_PORTS + idx);
    return -1;
}

static void send_ctl_resp(int cfd, int32_t ret, const void *payload, uint32_t plen) {
    struct vtty_ctl_resp resp;
    memset(&resp, 0, sizeof(resp));
    resp.magic = VTTY_MAGIC;
    resp.ret = ret;
    resp.out_len = plen;

    struct iovec iov[2];
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    iov[0].iov_base = &resp;
    iov[0].iov_len = sizeof(resp);
    msg.msg_iov = iov;
    msg.msg_iovlen = 1;
    if (plen > 0 && payload) {
        iov[1].iov_base = (void *)payload;
        iov[1].iov_len = plen;
        msg.msg_iovlen = 2;
    }
    ssize_t s = sendmsg(cfd, &msg, MSG_NOSIGNAL);
    (void)s;
}

static void init_mock_port(struct mock_port *p) {
    memset(p, 0, sizeof(*p));
    p->tio.c_cflag = 0000060U | 0000200U | 0004000U | 0010002U; /* CS8|CREAD|CLOCAL|B115200 */
    p->tio.c_ispeed = 115200U;
    p->tio.c_ospeed = 115200U;
    p->modem = VTTY_TIOCM_CTS | VTTY_TIOCM_DSR;
    p->outq = 0;
    p->last_sbrk_arg = -1;
}

static void setup_mock_tree(const char *dir) {
    char p[4096];
    snprintf(p, sizeof(p), "%s/dev", dir); mkdir(p, 0755);
    snprintf(p, sizeof(p), "%s/dev-view", dir); mkdir(p, 0755);
    snprintf(p, sizeof(p), "%s/sys-class-tty", dir); mkdir(p, 0755);
    snprintf(p, sizeof(p), "%s/sys-class-tty/ttyACM0", dir); mkdir(p, 0755);
    snprintf(p, sizeof(p), "%s/sys-class-tty/ttyUSB0", dir); mkdir(p, 0755);
    snprintf(p, sizeof(p), "%s/sys-dev-char", dir); mkdir(p, 0755);
    snprintf(p, sizeof(p), "%s/udev-data", dir); mkdir(p, 0755);

    /* 0-byte placeholders */
    const char *devs[] = { "ttyACM0", "ttyACM1", "ttyACM2", "ttyACM3", "ttyACM4", "ttyUSB0", "ttyUSB1" };
    for (size_t i = 0; i < sizeof(devs) / sizeof(devs[0]); i++) {
        snprintf(p, sizeof(p), "%s/dev/%s", dir, devs[i]);
        touch_file(p, NULL);
    }
    /* Non-empty file at ttyACM14 must fall through as regular file */
    snprintf(p, sizeof(p), "%s/dev/ttyACM14", dir);
    touch_file(p, "REGULAR_FILE\n");

    /* dev-view entries (mimicking vtty-daemon) */
    const char *view[] = { "null", "zero", "tty", "ptmx", "ttyACM0", "ttyUSB0" };
    for (size_t i = 0; i < sizeof(view) / sizeof(view[0]); i++) {
        snprintf(p, sizeof(p), "%s/dev-view/%s", dir, view[i]);
        touch_file(p, NULL);
    }

    /* /sys/class/tty/ttyACM0 & ttyUSB0 */
    snprintf(p, sizeof(p), "%s/sys-class-tty/ttyACM0/dev", dir);
    touch_file(p, "166:0\n");
    snprintf(p, sizeof(p), "%s/sys-class-tty/ttyACM0/uevent", dir);
    touch_file(p, "MAJOR=166\nMINOR=0\nDEVNAME=ttyACM0\n");
    snprintf(p, sizeof(p), "%s/sys-class-tty/ttyACM0/subsystem", dir);
    unlink(p);
    if (symlink("/sys/class/tty", p) != 0) {}
    snprintf(p, sizeof(p), "%s/sys-class-tty/ttyACM0/device", dir);
    unlink(p);
    if (symlink("/etc", p) != 0) {}

    snprintf(p, sizeof(p), "%s/sys-class-tty/ttyUSB0/dev", dir);
    touch_file(p, "188:0\n");
    snprintf(p, sizeof(p), "%s/sys-class-tty/ttyUSB0/uevent", dir);
    touch_file(p, "MAJOR=188\nMINOR=0\nDEVNAME=ttyUSB0\n");
    snprintf(p, sizeof(p), "%s/sys-class-tty/ttyUSB0/subsystem", dir);
    unlink(p);
    if (symlink("/sys/class/tty", p) != 0) {}

    /* /sys/dev/char/{166,188}:0 + invalid names that MUST NOT be routed */
    snprintf(p, sizeof(p), "%s/sys-dev-char/166:0", dir);
    unlink(p);
    if (symlink("../../class/tty/ttyACM0", p) != 0) {}
    snprintf(p, sizeof(p), "%s/sys-dev-char/188:0", dir);
    unlink(p);
    if (symlink("../../class/tty/ttyUSB0", p) != 0) {}
    snprintf(p, sizeof(p), "%s/sys-dev-char/166:00", dir);
    unlink(p);
    if (symlink("../../class/tty/bad-leadzero", p) != 0) {}
    snprintf(p, sizeof(p), "%s/sys-dev-char/166:16", dir);
    unlink(p);
    if (symlink("../../class/tty/bad-overflow", p) != 0) {}

    /* /run/udev/data/c{166,188}:0 + invalid names */
    snprintf(p, sizeof(p), "%s/udev-data/c166:0", dir);
    touch_file(p, "E:ID_BUS=usb\nE:ID_VENDOR_ID=303a\nE:ID_MODEL_ID=1001\nE:ID_SERIAL_SHORT=ESP32TEST\n");
    snprintf(p, sizeof(p), "%s/udev-data/c188:0", dir);
    touch_file(p, "E:ID_BUS=usb\nE:ID_VENDOR_ID=1a86\nE:ID_MODEL_ID=55d3\n");
    snprintf(p, sizeof(p), "%s/udev-data/c166:00", dir);
    touch_file(p, "BAD_LEADZERO\n");
    snprintf(p, sizeof(p), "%s/udev-data/c166:16", dir);
    touch_file(p, "BAD_OVERFLOW\n");
}

static int run_mock_server(const char *dir) {
    signal(SIGPIPE, SIG_IGN);
    setup_mock_tree(dir);

    int l_ctl = make_unix_listener(dir, "ctl", SOCK_SEQPACKET);
    int l_data = make_unix_listener(dir, "data", SOCK_STREAM);
    if (l_ctl < 0 || l_data < 0) return 3;

    struct mock_port ports[2 * VTTY_MAX_PORTS];
    for (int i = 0; i < (int)(2 * VTTY_MAX_PORTS); i++) init_mock_port(&ports[i]);

    struct mock_client clients[64];
    int nclients = 0;

    char rpath[4096];
    snprintf(rpath, sizeof(rpath), "%s/ready", dir);
    touch_file(rpath, "1");

    for (;;) {
        struct pollfd pfds[2 + 64];
        pfds[0].fd = l_ctl;  pfds[0].events = POLLIN; pfds[0].revents = 0;
        pfds[1].fd = l_data; pfds[1].events = POLLIN; pfds[1].revents = 0;
        int nc = nclients;
        for (int i = 0; i < nc; i++) {
            pfds[2 + i].fd = clients[i].fd;
            pfds[2 + i].events = POLLIN;
            pfds[2 + i].revents = 0;
        }
        int pr = poll(pfds, (nfds_t)(2 + nc), 50);
        if (pr <= 0) continue;

        /* 1. Accept new data connections */
        if (pfds[1].revents & POLLIN) {
            for (;;) {
                struct sockaddr_un peer;
                socklen_t plen = sizeof(peer);
                memset(&peer, 0, sizeof(peer));
                int c = accept4(l_data, (struct sockaddr *)&peer, &plen, SOCK_CLOEXEC);
                if (c < 0) break;

                uint8_t kind = 0, idx = 0;
                int writable = 0;
                uint64_t cookie = 0;
                if (!parse_peer_oxtt(&peer, plen, &kind, &idx, &writable, &cookie)) {
                    struct vtty_open_ack ack = { VTTY_MAGIC, -EINVAL };
                    write_all_or_ignore(c, &ack, sizeof(ack));
                    close(c);
                    continue;
                }

                /* Scripted error/edge ports */
                if (kind == VTTY_KIND_ACM && idx == 1) {
                    struct vtty_open_ack ack = { VTTY_MAGIC, -EBUSY };
                    write_all_or_ignore(c, &ack, sizeof(ack));
                    close(c);
                    continue;
                }
                if (kind == VTTY_KIND_ACM && idx == 2) {
                    struct vtty_open_ack ack = { VTTY_MAGIC, -EACCES };
                    write_all_or_ignore(c, &ack, sizeof(ack));
                    close(c);
                    continue;
                }
                if (kind == VTTY_KIND_ACM && idx == 3) {
                    struct vtty_open_ack ack = { 0xDEADBEEFU, 0 };
                    write_all_or_ignore(c, &ack, sizeof(ack));
                    close(c);
                    continue;
                }
                if (kind == VTTY_KIND_ACM && idx == 4) {
                    /* Truncated ack: close immediately without writing 8 bytes */
                    close(c);
                    continue;
                }
                if (kind == VTTY_KIND_USB && idx == 1) {
                    /* Disconnect / POLLHUP port */
                    struct vtty_open_ack ack = { VTTY_MAGIC, 0 };
                    write_all_or_ignore(c, &ack, sizeof(ack));
                    write_all_or_ignore(c, "BYE", 3);
                    close(c);
                    continue;
                }

                int ps = port_slot(kind, idx);
                if (ps < 0 || nclients >= 64) {
                    struct vtty_open_ack ack = { VTTY_MAGIC, -ENODEV };
                    write_all_or_ignore(c, &ack, sizeof(ack));
                    close(c);
                    continue;
                }
                if (ports[ps].excl_cookie != 0 && ports[ps].excl_cookie != cookie) {
                    struct vtty_open_ack ack = { VTTY_MAGIC, -EBUSY };
                    write_all_or_ignore(c, &ack, sizeof(ack));
                    close(c);
                    continue;
                }

                struct vtty_open_ack ack = { VTTY_MAGIC, 0 };
                write_all_or_ignore(c, &ack, sizeof(ack));

                int fl = fcntl(c, F_GETFL, 0);
                if (fl >= 0) (void)fcntl(c, F_SETFL, fl | O_NONBLOCK);
                clients[nclients].fd = c;
                clients[nclients].kind = kind;
                clients[nclients].idx = idx;
                clients[nclients].writable = writable;
                clients[nclients].cookie = cookie;
                clients[nclients].has_sh_lock = 0;
                nclients++;
            }
        }

        /* 2. Handle ctl RPCs */
        if (pfds[0].revents & POLLIN) {
            for (;;) {
                int c = accept4(l_ctl, NULL, NULL, SOCK_CLOEXEC);
                if (c < 0) break;

                uint8_t rbuf[sizeof(struct vtty_ctl_req) + VTTY_MAX_PAYLOAD];
                ssize_t nr = recv(c, rbuf, sizeof(rbuf), 0);
                if (nr < (ssize_t)sizeof(struct vtty_ctl_req)) {
                    close(c);
                    continue;
                }
                struct vtty_ctl_req req;
                memcpy(&req, rbuf, sizeof(req));
                if (req.magic != VTTY_MAGIC || req.version != VTTY_PROTO_VER ||
                    req.in_len > VTTY_MAX_PAYLOAD ||
                    (size_t)nr < sizeof(req) + (size_t)req.in_len) {
                    send_ctl_resp(c, -EINVAL, NULL, 0);
                    close(c);
                    continue;
                }
                int ps = port_slot(req.kind, req.port_idx);
                if (ps < 0) {
                    send_ctl_resp(c, -ENODEV, NULL, 0);
                    close(c);
                    continue;
                }
                struct mock_port *pt = &ports[ps];
                const uint8_t *in_data = rbuf + sizeof(req);

                switch (req.cmd) {
                case VTTY_TCGETS: {
                    struct vtty_termios t;
                    memcpy(&t, &pt->tio, sizeof(t));
                    send_ctl_resp(c, 0, &t, (uint32_t)sizeof(t));
                    break;
                }
                case VTTY_TCSETS:
                case VTTY_TCSETSW:
                case VTTY_TCSETSF: {
                    if (req.in_len != sizeof(struct vtty_termios)) {
                        send_ctl_resp(c, -EINVAL, NULL, 0);
                    } else {
                        memcpy(&pt->tio, in_data, sizeof(struct vtty_termios));
                        if (req.cmd == VTTY_TCSETSW || req.cmd == VTTY_TCSETSF) pt->outq = 0;
                        send_ctl_resp(c, 0, NULL, 0);
                    }
                    break;
                }
                case VTTY_TCGETS2: {
                    send_ctl_resp(c, 0, &pt->tio, (uint32_t)sizeof(pt->tio));
                    break;
                }
                case VTTY_TCSETS2:
                case VTTY_TCSETSW2:
                case VTTY_TCSETSF2: {
                    if (req.in_len != sizeof(struct vtty_termios2)) {
                        send_ctl_resp(c, -EINVAL, NULL, 0);
                    } else {
                        memcpy(&pt->tio, in_data, sizeof(pt->tio));
                        if (req.cmd == VTTY_TCSETSW2 || req.cmd == VTTY_TCSETSF2) pt->outq = 0;
                        send_ctl_resp(c, 0, NULL, 0);
                    }
                    break;
                }
                case VTTY_TIOCMGET: {
                    int m = (int)pt->modem;
                    send_ctl_resp(c, 0, &m, 4U);
                    break;
                }
                case VTTY_TIOCMBIS: {
                    int bits = 0;
                    memcpy(&bits, in_data, 4U);
                    pt->modem |= (uint32_t)bits & (VTTY_TIOCM_DTR | VTTY_TIOCM_RTS);
                    send_ctl_resp(c, 0, NULL, 0);
                    break;
                }
                case VTTY_TIOCMBIC: {
                    int bits = 0;
                    memcpy(&bits, in_data, 4U);
                    pt->modem &= ~((uint32_t)bits & (VTTY_TIOCM_DTR | VTTY_TIOCM_RTS));
                    send_ctl_resp(c, 0, NULL, 0);
                    break;
                }
                case VTTY_TIOCMSET: {
                    int bits = 0;
                    memcpy(&bits, in_data, 4U);
                    pt->modem = (pt->modem & ~(VTTY_TIOCM_DTR | VTTY_TIOCM_RTS)) |
                                ((uint32_t)bits & (VTTY_TIOCM_DTR | VTTY_TIOCM_RTS));
                    send_ctl_resp(c, 0, NULL, 0);
                    break;
                }
                case VTTY_TCFLSH: {
                    if (req.raw_arg > VTTY_TCIOFLUSH) {
                        send_ctl_resp(c, -EINVAL, NULL, 0);
                    } else {
                        if (req.raw_arg == VTTY_TCOFLUSH || req.raw_arg == VTTY_TCIOFLUSH) {
                            pt->outq = 0;
                        }
                        send_ctl_resp(c, 0, NULL, 0);
                    }
                    break;
                }
                case VTTY_TCSBRK: {
                    pt->last_sbrk_arg = (int)req.raw_arg;
                    if (req.raw_arg != 0) pt->outq = 0;
                    send_ctl_resp(c, 0, NULL, 0);
                    break;
                }
                case VTTY_TIOCSBRK: {
                    pt->brk = 1;
                    send_ctl_resp(c, 0, NULL, 0);
                    break;
                }
                case VTTY_TIOCCBRK: {
                    pt->brk = 0;
                    send_ctl_resp(c, 0, NULL, 0);
                    break;
                }
                case VTTY_TIOCOUTQ: {
                    int qv = pt->outq;
                    send_ctl_resp(c, 0, &qv, 4U);
                    break;
                }
                case VTTY_TIOCEXCL: {
                    if (pt->excl_cookie != 0 && pt->excl_cookie != req.cookie) {
                        send_ctl_resp(c, -EBUSY, NULL, 0);
                    } else {
                        pt->excl_cookie = req.cookie;
                        send_ctl_resp(c, 0, NULL, 0);
                    }
                    break;
                }
                case VTTY_TIOCNXCL: {
                    if (pt->excl_cookie == req.cookie) pt->excl_cookie = 0;
                    send_ctl_resp(c, 0, NULL, 0);
                    break;
                }
                case VTTY_CMD_FLOCK: {
                    uint64_t op = req.raw_arg & ~(uint64_t)VTTY_LOCK_NB;
                    int rc = 0;
                    if (op == VTTY_LOCK_EX) {
                        if (pt->flock_ex_cookie == req.cookie) {
                            rc = 0; /* re-entrant same cookie */
                        } else if (pt->flock_ex_cookie != 0 || pt->flock_sh_count > 0) {
                            rc = -EWOULDBLOCK;
                        } else {
                            pt->flock_ex_cookie = req.cookie;
                        }
                    } else if (op == VTTY_LOCK_SH) {
                        if (pt->flock_ex_cookie != 0 && pt->flock_ex_cookie != req.cookie) {
                            rc = -EWOULDBLOCK;
                        } else {
                            if (pt->flock_ex_cookie == req.cookie) pt->flock_ex_cookie = 0;
                            for (int i = 0; i < nclients; i++) {
                                if (clients[i].cookie == req.cookie && !clients[i].has_sh_lock) {
                                    clients[i].has_sh_lock = 1;
                                    pt->flock_sh_count++;
                                }
                            }
                        }
                    } else if (op == VTTY_LOCK_UN) {
                        if (pt->flock_ex_cookie == req.cookie) pt->flock_ex_cookie = 0;
                        for (int i = 0; i < nclients; i++) {
                            if (clients[i].cookie == req.cookie && clients[i].has_sh_lock) {
                                clients[i].has_sh_lock = 0;
                                if (pt->flock_sh_count > 0) pt->flock_sh_count--;
                            }
                        }
                    } else {
                        rc = -EINVAL;
                    }
                    send_ctl_resp(c, rc, NULL, 0);
                    break;
                }
                default:
                    send_ctl_resp(c, -ENOTTY, NULL, 0);
                    break;
                }
                close(c);
            }
        }

        /* 3. Process client data streams (echo + scripted triggers + cleanup on close) */
        int dst = 0;
        for (int i = 0; i < nclients; i++) {
            int alive = 1;
            if (i < nc && (pfds[2 + i].revents & (POLLIN | POLLHUP | POLLERR))) {
                char buf[512];
                ssize_t nr = recv(clients[i].fd, buf, sizeof(buf), MSG_DONTWAIT);
                if (nr > 0) {
                    int ps = port_slot(clients[i].kind, clients[i].idx);
                    if (nr == 7 && memcmp(buf, "PUSH_RX", 7) == 0) {
                        const char stale[] = "STALE_RX_PAYLOAD_0123456789ABCDE";
                        write_all_or_ignore(clients[i].fd, stale, 32);
                    } else if (nr == 8 && memcmp(buf, "SET_OUTQ", 8) == 0) {
                        if (ps >= 0) ports[ps].outq = 77;
                        write_all_or_ignore(clients[i].fd, "OK", 2);
                    } else if (nr == 7 && memcmp(buf, "GET_BRK", 7) == 0) {
                        char resp[16];
                        int n = snprintf(resp, sizeof(resp), "B%dS%d",
                                         ps >= 0 ? ports[ps].brk : -1,
                                         ps >= 0 ? ports[ps].last_sbrk_arg : -1);
                        if (n > 0) write_all_or_ignore(clients[i].fd, resp, (size_t)n);
                    } else {
                        write_all_or_ignore(clients[i].fd, buf, (size_t)nr);
                    }
                } else if (nr == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                    alive = 0;
                }
            }
            if (!alive) {
                int ps = port_slot(clients[i].kind, clients[i].idx);
                if (ps >= 0) {
                    if (ports[ps].excl_cookie == clients[i].cookie) ports[ps].excl_cookie = 0;
                    if (ports[ps].flock_ex_cookie == clients[i].cookie) ports[ps].flock_ex_cookie = 0;
                    if (clients[i].has_sh_lock && ports[ps].flock_sh_count > 0) ports[ps].flock_sh_count--;
                }
                close(clients[i].fd);
            } else {
                clients[dst++] = clients[i];
            }
        }
        nclients = dst;
    }
}

/* ---------------- Guest Test Helpers ---------------- */

static void read_exact(int fd, void *buf, size_t n) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < n) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
        TEST_ASSERT(poll(&pfd, 1, 2000) == 1);
        ssize_t r = read(fd, p + got, n - got);
        if (r < 0 && errno == EINTR) continue;
        TEST_ASSERT(r > 0);
        got += (size_t)r;
    }
}

static void read_file_text(const char *path, char *buf, size_t sz) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    TEST_ASSERT(fd >= 0);
    ssize_t n = read(fd, buf, sz - 1);
    close(fd);
    TEST_ASSERT(n > 0);
    buf[n] = '\0';
}

static void wait_fionread(int fd, int want) {
    for (int i = 0; i < 200; i++) {
        int avail = -1;
        TEST_ASSERT(ioctl(fd, FIONREAD, &avail) == 0);
        if (avail == want) return;
        struct timespec ts = { 0, 5000000L };
        nanosleep(&ts, NULL);
    }
    int avail = -1;
    TEST_ASSERT(ioctl(fd, FIONREAD, &avail) == 0 && avail == want);
}

static void verify_vtty_core_fs(void) {
    /* 1. /dev readdir via dev-view + openat(dev_dirfd, "ttyACM0" | "null") + fchdir/getcwd + readlink */
    DIR *d = opendir("/dev");
    TEST_ASSERT(d != NULL);
    int seen_null = 0, seen_acm0 = 0, seen_usb0 = 0, seen_urandom = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, "null") == 0) seen_null = 1;
        if (strcmp(de->d_name, "ttyACM0") == 0) seen_acm0 = 1;
        if (strcmp(de->d_name, "ttyUSB0") == 0) seen_usb0 = 1;
        if (strcmp(de->d_name, "urandom") == 0) seen_urandom = 1;
    }
    TEST_ASSERT(seen_null && seen_acm0 && seen_usb0 && !seen_urandom);

    int dfd = dirfd(d);
    TEST_ASSERT(dfd >= 0);

    char lbuf[256];
    char fdp[64];
    snprintf(fdp, sizeof(fdp), "/proc/self/fd/%d", dfd);
    ssize_t rl = readlink(fdp, lbuf, sizeof(lbuf) - 1);
    TEST_ASSERT(rl > 0);
    lbuf[rl] = '\0';
    TEST_ASSERT(strcmp(lbuf, "/dev") == 0);

    int acm_fd = openat(dfd, "ttyACM0", O_RDWR | O_NOCTTY | O_CLOEXEC);
    TEST_ASSERT(acm_fd >= 0);
    struct stat st;
    TEST_ASSERT(fstat(acm_fd, &st) == 0 && S_ISCHR(st.st_mode) &&
                major(st.st_rdev) == VTTY_ACM_MAJOR && minor(st.st_rdev) == 0 &&
                (st.st_mode & 0777) == 0660 && st.st_size == 0);
    close(acm_fd);

    int null_fd = openat(dfd, "null", O_RDWR | O_CLOEXEC);
    TEST_ASSERT(null_fd >= 0);
    TEST_ASSERT(fstat(null_fd, &st) == 0 && S_ISCHR(st.st_mode) &&
                major(st.st_rdev) == 1 && minor(st.st_rdev) == 3);
    TEST_ASSERT(write(null_fd, "x", 1) == 1);
    close(null_fd);

    char orig_cwd[512], dev_cwd[512];
    TEST_ASSERT(getcwd(orig_cwd, sizeof(orig_cwd)) != NULL);
    TEST_ASSERT(fchdir(dfd) == 0);
    TEST_ASSERT(getcwd(dev_cwd, sizeof(dev_cwd)) != NULL && strcmp(dev_cwd, "/dev") == 0);
    TEST_ASSERT(chdir(orig_cwd) == 0);
    closedir(d);

    /* 2. /proc/tty/drivers synthesized memfd */
    char txt[1024];
    read_file_text("/proc/tty/drivers", txt, sizeof(txt));
    TEST_ASSERT(strstr(txt, "/dev/tty") != NULL);
    TEST_ASSERT(strstr(txt, "pty_slave") != NULL);
    TEST_ASSERT(strstr(txt, "/dev/ttyACM") != NULL && strstr(txt, "166") != NULL);
    TEST_ASSERT(strstr(txt, "/dev/ttyUSB") != NULL && strstr(txt, "188") != NULL);

    /* 3. /sys/class/tty & SYSFS_MAGIC statfs/fstatfs & selective passthrough */
    DIR *sd = opendir("/sys/class/tty");
    TEST_ASSERT(sd != NULL);
    int seen_sys_acm0 = 0, seen_sys_usb0 = 0;
    while ((de = readdir(sd)) != NULL) {
        if (strcmp(de->d_name, "ttyACM0") == 0) seen_sys_acm0 = 1;
        if (strcmp(de->d_name, "ttyUSB0") == 0) seen_sys_usb0 = 1;
    }
    TEST_ASSERT(seen_sys_acm0 && seen_sys_usb0);
    struct statfs sfs;
    memset(&sfs, 0, sizeof(sfs));
    TEST_ASSERT(fstatfs(dirfd(sd), &sfs) == 0 && (long)sfs.f_type == SYSFS_MAGIC);
    closedir(sd);

    memset(&sfs, 0, sizeof(sfs));
    TEST_ASSERT(statfs("/sys/class/tty", &sfs) == 0 && (long)sfs.f_type == SYSFS_MAGIC);
    memset(&sfs, 0, sizeof(sfs));
    TEST_ASSERT(statfs("/sys/class/tty/ttyACM0", &sfs) == 0 && (long)sfs.f_type == SYSFS_MAGIC);

    read_file_text("/sys/class/tty/ttyACM0/dev", txt, sizeof(txt));
    TEST_ASSERT(strcmp(txt, "166:0\n") == 0);
    read_file_text("/sys/class/tty/ttyACM0/uevent", txt, sizeof(txt));
    TEST_ASSERT(strstr(txt, "MAJOR=166") != NULL && strstr(txt, "DEVNAME=ttyACM0") != NULL);
    read_file_text("/sys/class/tty/ttyUSB0/dev", txt, sizeof(txt));
    TEST_ASSERT(strcmp(txt, "188:0\n") == 0);

    /* Follow symlink /sys/class/tty/ttyACM0/device/os-release -> /etc/os-release */
    read_file_text("/sys/class/tty/ttyACM0/device/os-release", txt, sizeof(txt));
    TEST_ASSERT(strstr(txt, "oronix-test") != NULL);

    /* Non-vtty /sys/class/tty/tty passes through to host sysfs (if present on host) */
    if (stat("/sys/class/tty/tty/dev", &st) == 0) {
        read_file_text("/sys/class/tty/tty/dev", txt, sizeof(txt));
        TEST_ASSERT(strcmp(txt, "5:0\n") == 0);
    }

    /* 4. /sys/dev/char/{166,188}:0 selective routing + invalid names rejected + 1:3 host passthrough */
    rl = readlink("/sys/dev/char/166:0", lbuf, sizeof(lbuf) - 1);
    TEST_ASSERT(rl > 0);
    lbuf[rl] = '\0';
    TEST_ASSERT(strcmp(lbuf, "../../class/tty/ttyACM0") == 0);
    read_file_text("/sys/dev/char/166:0/dev", txt, sizeof(txt));
    TEST_ASSERT(strcmp(txt, "166:0\n") == 0);

    rl = readlink("/sys/dev/char/188:0", lbuf, sizeof(lbuf) - 1);
    TEST_ASSERT(rl > 0);
    lbuf[rl] = '\0';
    TEST_ASSERT(strcmp(lbuf, "../../class/tty/ttyUSB0") == 0);

    TEST_ASSERT_ERRNO(lstat("/sys/dev/char/166:00", &st), ENOENT);
    TEST_ASSERT_ERRNO(lstat("/sys/dev/char/166:16", &st), ENOENT);
    TEST_ASSERT_ERRNO(lstat("/sys/dev/char/188:16", &st), ENOENT);
    rl = readlink("/sys/dev/char/1:3", lbuf, sizeof(lbuf) - 1);
    TEST_ASSERT(rl > 0);
    lbuf[rl] = '\0';
    TEST_ASSERT(strstr(lbuf, "null") != NULL);

    /* 5. /run/udev/data/c{166,188}:0 selective routing + invalid names rejected */
    read_file_text("/run/udev/data/c166:0", txt, sizeof(txt));
    TEST_ASSERT(strstr(txt, "ID_VENDOR_ID=303a") != NULL && strstr(txt, "ESP32TEST") != NULL);
    read_file_text("/run/udev/data/c188:0", txt, sizeof(txt));
    TEST_ASSERT(strstr(txt, "ID_VENDOR_ID=1a86") != NULL);
    TEST_ASSERT_ERRNO(stat("/run/udev/data/c166:00", &st), ENOENT);
    TEST_ASSERT_ERRNO(stat("/run/udev/data/c166:16", &st), ENOENT);
    TEST_ASSERT_ERRNO(stat("/run/udev/data/c188:16", &st), ENOENT);
}

static int run_post_exec_check(const char *fd_str) {
    int fd = atoi(fd_str);
    TEST_ASSERT(fd >= 3);

    struct stat st;
    TEST_ASSERT(fstat(fd, &st) == 0 && S_ISCHR(st.st_mode) &&
                major(st.st_rdev) == VTTY_ACM_MAJOR && minor(st.st_rdev) == 0);

    int opt = 0;
    socklen_t olen = sizeof(opt);
    TEST_ASSERT_ERRNO(getsockopt(fd, SOL_SOCKET, SO_TYPE, &opt, &olen), ENOTSOCK);

    struct vtty_termios2 t2;
    memset(&t2, 0, sizeof(t2));
    TEST_ASSERT(ioctl(fd, VTTY_TCGETS2, &t2) == 0);
    TEST_ASSERT((t2.c_cflag & VTTY_CBAUD) == VTTY_BOTHER);
    TEST_ASSERT(t2.c_ispeed == 921600U && t2.c_ospeed == 921600U);

    int m = 0;
    TEST_ASSERT(ioctl(fd, VTTY_TIOCMGET, &m) == 0);
    TEST_ASSERT((m & VTTY_TIOCM_RTS) != 0);

    const char msg[] = "POST_EXEC_PING";
    TEST_ASSERT(write(fd, msg, sizeof(msg) - 1) == (ssize_t)(sizeof(msg) - 1));
    char rbuf[32];
    read_exact(fd, rbuf, sizeof(msg) - 1);
    TEST_ASSERT(memcmp(rbuf, msg, sizeof(msg) - 1) == 0);

    TEST_ASSERT(flock(fd, LOCK_EX | LOCK_NB) == 0);
    TEST_ASSERT(flock(fd, LOCK_UN) == 0);

    close(fd);
    printf("VTTY_POST_EXEC_OK\n");
    return 0;
}

static void verify_bpf_canary_vtty_enabled(int tty_fd, int with_vinput) {
    int reg_fd = open("/etc/os-release", O_RDONLY | O_CLOEXEC);
    TEST_ASSERT(reg_fd >= 0);

    unsigned char *astk = mmap(NULL, 32768, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    TEST_ASSERT(astk != MAP_FAILED);
    stack_t nss = { .ss_sp = astk, .ss_flags = 0, .ss_size = 32768 };
    TEST_ASSERT(sigaltstack(&nss, NULL) == 0);

    /* Never-trapped ioctls MUST leave every byte of canary altstack untouched */
    memset(astk, 0xAA, 32768);
    int avail = -1;
    TEST_ASSERT(ioctl(tty_fd, FIONREAD, &avail) == 0 && avail == 0);
    unsigned char ws[8] = {0};
    int pgrp = 0;
    unsigned char dma_req[24] = {0};
    TEST_ASSERT_ERRNO(syscall(SYS_ioctl, reg_fd, (long)TIOCGWINSZ, ws), ENOTTY);
    TEST_ASSERT_ERRNO(syscall(SYS_ioctl, reg_fd, (long)TIOCGPGRP, &pgrp), ENOTTY);
    TEST_ASSERT_ERRNO(syscall(SYS_ioctl, reg_fd, (long)0xc0184800U /* DMA_HEAP_IOCTL_ALLOC */, dma_req), ENOTTY);
    TEST_ASSERT_ERRNO(syscall(SYS_ioctl, reg_fd, (long)0xc0086400U /* DRM */, ws), ENOTTY);
    if (!with_vinput) {
        int ver = 0;
        TEST_ASSERT_ERRNO(syscall(SYS_ioctl, reg_fd, (long)0x80044501U /* EVIOCGVERSION */, &ver), ENOTTY);
    }

    size_t touched = 0;
    for (size_t i = 0; i < 32768; i++) {
        if (astk[i] != 0xAA) touched++;
    }
    TEST_ASSERT(touched == 0);

    /* Positive controls: VTTY ioctl + flock MUST trap */
    int m = 0;
    TEST_ASSERT(ioctl(tty_fd, VTTY_TIOCMGET, &m) == 0);
    touched = 0;
    for (size_t i = 0; i < 32768; i++) {
        if (astk[i] != 0xAA) touched++;
    }
    TEST_ASSERT(touched > 0);

    memset(astk, 0xAA, 32768);
    TEST_ASSERT(flock(tty_fd, LOCK_EX | LOCK_NB) == 0);
    TEST_ASSERT(flock(tty_fd, LOCK_UN) == 0);
    touched = 0;
    for (size_t i = 0; i < 32768; i++) {
        if (astk[i] != 0xAA) touched++;
    }
    TEST_ASSERT(touched > 0);

    stack_t dss = { .ss_sp = NULL, .ss_flags = SS_DISABLE, .ss_size = 0 };
    TEST_ASSERT(sigaltstack(&dss, NULL) == 0);
    TEST_ASSERT(munmap(astk, 32768) == 0);
    close(reg_fd);
}

static int run_inert_check(void) {
    /* When vtty is disabled: 0 BPF delta -> TCGETS, TIOCMGET, TCFLSH, flock, getsockopt(SO_TYPE) must NOT trap */
    int reg_fd = open("/etc/os-release", O_RDONLY | O_CLOEXEC);
    TEST_ASSERT(reg_fd >= 0);

    unsigned char *astk = mmap(NULL, 32768, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    TEST_ASSERT(astk != MAP_FAILED);
    stack_t nss = { .ss_sp = astk, .ss_flags = 0, .ss_size = 32768 };
    TEST_ASSERT(sigaltstack(&nss, NULL) == 0);

    memset(astk, 0xAA, 32768);
    struct vtty_termios tio;
    int m = 0;
    TEST_ASSERT_ERRNO(syscall(SYS_ioctl, reg_fd, (long)VTTY_TCGETS, &tio), ENOTTY);
    TEST_ASSERT_ERRNO(syscall(SYS_ioctl, reg_fd, (long)VTTY_TIOCMGET, &m), ENOTTY);
    TEST_ASSERT_ERRNO(syscall(SYS_ioctl, reg_fd, (long)VTTY_TCFLSH, 0), ENOTTY);
    TEST_ASSERT_ERRNO(syscall(SYS_ioctl, reg_fd, (long)VTTY_TCSBRK, 1), ENOTTY);
    TEST_ASSERT_ERRNO(syscall(SYS_ioctl, reg_fd, (long)VTTY_TIOCEXCL, 0), ENOTTY);
    TEST_ASSERT(syscall(SYS_ioctl, reg_fd, (long)FIONREAD, &m) == 0);
    TEST_ASSERT(flock(reg_fd, LOCK_SH | LOCK_NB) == 0);
    TEST_ASSERT(flock(reg_fd, LOCK_UN) == 0);
    int opt = 0;
    socklen_t olen = sizeof(opt);
    TEST_ASSERT_ERRNO(getsockopt(reg_fd, SOL_SOCKET, SO_TYPE, &opt, &olen), ENOTSOCK);

    size_t touched = 0;
    for (size_t i = 0; i < 32768; i++) {
        if (astk[i] != 0xAA) touched++;
    }
    TEST_ASSERT(touched == 0);

    /* Positive control: faccessat traps */
    TEST_ASSERT(syscall(SYS_faccessat, AT_FDCWD, "/etc/os-release", F_OK) == 0);
    for (size_t i = 0; i < 32768; i++) {
        if (astk[i] != 0xAA) touched++;
    }
    TEST_ASSERT(touched > 0);

    stack_t dss = { .ss_sp = NULL, .ss_flags = SS_DISABLE, .ss_size = 0 };
    TEST_ASSERT(sigaltstack(&dss, NULL) == 0);
    TEST_ASSERT(munmap(astk, 32768) == 0);
    close(reg_fd);

    /* Verify /dev/ttyACM0 is not synthesized */
    struct stat st;
    TEST_ASSERT_ERRNO(stat("/dev/ttyACM0", &st), ENOENT);

    printf("VTTY_INERT_OK\n");
    return 0;
}

static int run_long_path_check(void) {
    int fd = open("/dev/ttyACM0", O_RDWR | O_NOCTTY | O_CLOEXEC);
    TEST_ASSERT(fd >= 0);
    const char ping[] = "LONG_PATH_OK";
    TEST_ASSERT(write(fd, ping, sizeof(ping) - 1) == (ssize_t)(sizeof(ping) - 1));
    char rbuf[32];
    read_exact(fd, rbuf, sizeof(ping) - 1);
    TEST_ASSERT(memcmp(rbuf, ping, sizeof(ping) - 1) == 0);
    int m = 0;
    TEST_ASSERT(ioctl(fd, VTTY_TIOCMGET, &m) == 0 && (m & VTTY_TIOCM_CTS) != 0);
    close(fd);
    printf("VTTY_LONG_OK\n");
    return 0;
}

static int run_tcgets2_denied_check(void) {
    /* Even when host kernel/SELinux denies TCGETS2/TCSETS2 with EACCES, virtual TTY
     * TCSETS2/TCGETS2 MUST hit vtty_try_ioctl() first and preserve BOTHER 921600! */
    int fd = open("/dev/ttyACM0", O_RDWR | O_NOCTTY | O_CLOEXEC);
    TEST_ASSERT(fd >= 0);
    struct vtty_termios2 t2;
    memset(&t2, 0, sizeof(t2));
    TEST_ASSERT(ioctl(fd, VTTY_TCGETS2, &t2) == 0);
    t2.c_cflag = (t2.c_cflag & ~VTTY_CBAUD) | VTTY_BOTHER;
    t2.c_ispeed = 921600U;
    t2.c_ospeed = 921600U;
    TEST_ASSERT(ioctl(fd, VTTY_TCSETS2, &t2) == 0);

    struct vtty_termios2 back;
    memset(&back, 0, sizeof(back));
    TEST_ASSERT(ioctl(fd, VTTY_TCGETS2, &back) == 0);
    TEST_ASSERT((back.c_cflag & VTTY_CBAUD) == VTTY_BOTHER);
    TEST_ASSERT(back.c_ispeed == 921600U && back.c_ospeed == 921600U);
    close(fd);
    printf("VTTY_TCGETS2_DENIED_OK\n");
    return 0;
}

static int run_bwrap_check(void) {
    verify_vtty_core_fs();
    int fd = open("/dev/ttyACM0", O_RDWR | O_NOCTTY | O_CLOEXEC);
    TEST_ASSERT(fd >= 0);
    const char msg[] = "BWRAP_VTTY";
    TEST_ASSERT(write(fd, msg, sizeof(msg) - 1) == (ssize_t)(sizeof(msg) - 1));
    char rbuf[32];
    read_exact(fd, rbuf, sizeof(msg) - 1);
    TEST_ASSERT(memcmp(rbuf, msg, sizeof(msg) - 1) == 0);
    int m = VTTY_TIOCM_DTR;
    TEST_ASSERT(ioctl(fd, VTTY_TIOCMSET, &m) == 0);
    m = 0;
    TEST_ASSERT(ioctl(fd, VTTY_TIOCMGET, &m) == 0 && (m & VTTY_TIOCM_DTR) != 0);
    TEST_ASSERT(flock(fd, LOCK_EX | LOCK_NB) == 0);
    TEST_ASSERT(flock(fd, LOCK_UN) == 0);
    close(fd);
    printf("VTTY_BWRAP_OK\n");
    return 0;
}

static int run_dev_fallback_check(void) {
    /* When <vttyDir>/dev-view does NOT exist, opendir("/dev") transparently falls back to real /dev
     * without losing host entries, while selective /dev/ttyACM0 routing continues to work cleanly. */
    DIR *d = opendir("/dev");
    TEST_ASSERT(d != NULL);
    int seen_null = 0, seen_zero = 0, seen_urandom = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, "null") == 0) seen_null = 1;
        if (strcmp(de->d_name, "zero") == 0) seen_zero = 1;
        if (strcmp(de->d_name, "urandom") == 0) seen_urandom = 1;
    }
    TEST_ASSERT(seen_null && seen_zero && seen_urandom);

    int dfd = dirfd(d);
    TEST_ASSERT(dfd >= 0);

    char lbuf[256];
    char fdp[64];
    snprintf(fdp, sizeof(fdp), "/proc/self/fd/%d", dfd);
    ssize_t rl = readlink(fdp, lbuf, sizeof(lbuf) - 1);
    TEST_ASSERT(rl > 0);
    lbuf[rl] = '\0';
    TEST_ASSERT(strcmp(lbuf, "/dev") == 0);

    struct stat st;
    int null_fd = openat(dfd, "null", O_RDWR | O_CLOEXEC);
    TEST_ASSERT(null_fd >= 0);
    TEST_ASSERT(fstat(null_fd, &st) == 0 && S_ISCHR(st.st_mode) &&
                major(st.st_rdev) == 1 && minor(st.st_rdev) == 3);
    TEST_ASSERT(write(null_fd, "x", 1) == 1);
    close(null_fd);

    int urand_fd = openat(dfd, "urandom", O_RDONLY | O_CLOEXEC);
    TEST_ASSERT(urand_fd >= 0);
    unsigned char rbytes[4];
    TEST_ASSERT(read(urand_fd, rbytes, sizeof(rbytes)) == (ssize_t)sizeof(rbytes));
    close(urand_fd);

    int acm_fd = openat(dfd, "ttyACM0", O_RDWR | O_NOCTTY | O_CLOEXEC);
    TEST_ASSERT(acm_fd >= 0);
    TEST_ASSERT(fstat(acm_fd, &st) == 0 && S_ISCHR(st.st_mode) &&
                major(st.st_rdev) == VTTY_ACM_MAJOR && minor(st.st_rdev) == 0);
    const char ping[] = "FALLBACK_OK";
    TEST_ASSERT(write(acm_fd, ping, sizeof(ping) - 1) == (ssize_t)(sizeof(ping) - 1));
    char rbuf[32];
    read_exact(acm_fd, rbuf, sizeof(ping) - 1);
    TEST_ASSERT(memcmp(rbuf, ping, sizeof(ping) - 1) == 0);
    close(acm_fd);

    closedir(d);
    printf("VTTY_DEV_FALLBACK_OK\n");
    return 0;
}

static int path_has_entry(const char *path, const char *entry) {
    if (!path || !entry) return 0;
    size_t elen = strlen(entry);
    const char *p = path;
    while (*p) {
        const char *seg = p;
        while (*p && *p != ':') p++;
        if ((size_t)(p - seg) == elen && memcmp(seg, entry, elen) == 0) return 1;
        if (*p == ':') p++;
    }
    return 0;
}

static void assert_probe_exec(const char *prog, const char *expected_out, int expect_found) {
    if (expect_found) {
        int ppipe[2];
        TEST_ASSERT(pipe(ppipe) == 0);
        pid_t fp = fork();
        if (fp == 0) {
            close(ppipe[0]);
            TEST_ASSERT(dup2(ppipe[1], STDOUT_FILENO) == STDOUT_FILENO);
            close(ppipe[1]);
            execlp(prog, prog, (char *)NULL);
            _exit(127);
        }
        close(ppipe[1]);
        char out[64];
        ssize_t n = read(ppipe[0], out, sizeof(out) - 1);
        close(ppipe[0]);
        int wst = 0;
        TEST_ASSERT(fp > 0 && waitpid(fp, &wst, 0) == fp &&
                    WIFEXITED(wst) && WEXITSTATUS(wst) == 0);
        TEST_ASSERT(n > 0);
        out[n] = '\0';
        TEST_ASSERT(strcmp(out, expected_out) == 0);
    } else {
        pid_t fp = fork();
        if (fp == 0) {
            execlp(prog, prog, (char *)NULL);
            _exit(errno == ENOENT ? 42 : 99);
        }
        int wst = 0;
        TEST_ASSERT(fp > 0 && waitpid(fp, &wst, 0) == fp &&
                    WIFEXITED(wst) && WEXITSTATUS(wst) == 42);
    }
}

static int run_usb_tools_path_check(int expect_present) {
    const char *path = getenv("PATH");
    TEST_ASSERT(path != NULL);
    if (expect_present) {
        TEST_ASSERT(strcmp(path,
            "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin:/run/oronix/usb-tools") == 0);
        TEST_ASSERT(path_has_entry(path, "/run/oronix/usb-tools") == 1);
        TEST_ASSERT(path_has_entry(path, "/run/oronix/api-tools") == 0);
        assert_probe_exec("oronix-usb-probe", "USB_TOOL_EXEC_OK\n", 1);
        printf("VTTY_USB_TOOLS_PATH_OK\n");
    } else {
        TEST_ASSERT(strcmp(path,
            "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin") == 0);
        TEST_ASSERT(path_has_entry(path, "/run/oronix/usb-tools") == 0);
        TEST_ASSERT(path_has_entry(path, "/run/oronix/api-tools") == 0);
        assert_probe_exec("oronix-usb-probe", NULL, 0);
        printf("VTTY_NO_USB_TOOLS_PATH_OK\n");
    }
    return 0;
}

static int run_api_tools_path_check(int expect_usb, int expect_api) {
    const char *path = getenv("PATH");
    TEST_ASSERT(path != NULL);
    if (!expect_usb && expect_api) {
        TEST_ASSERT(strcmp(path,
            "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin:/run/oronix/api-tools") == 0);
        TEST_ASSERT(path_has_entry(path, "/run/oronix/usb-tools") == 0);
        TEST_ASSERT(path_has_entry(path, "/run/oronix/api-tools") == 1);
        assert_probe_exec("oronix-api-probe", "API_TOOL_EXEC_OK\n", 1);
        assert_probe_exec("oronix-usb-probe", NULL, 0);
        printf("VTTY_API_TOOLS_PATH_OK\n");
    } else if (expect_usb && expect_api) {
        TEST_ASSERT(strcmp(path,
            "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin:"
            "/run/oronix/usb-tools:/run/oronix/api-tools") == 0);
        TEST_ASSERT(path_has_entry(path, "/run/oronix/usb-tools") == 1);
        TEST_ASSERT(path_has_entry(path, "/run/oronix/api-tools") == 1);
        assert_probe_exec("oronix-usb-probe", "USB_TOOL_EXEC_OK\n", 1);
        assert_probe_exec("oronix-api-probe", "API_TOOL_EXEC_OK\n", 1);
        printf("VTTY_BOTH_TOOLS_PATH_OK\n");
    } else {
        TEST_ASSERT(strcmp(path,
            "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin") == 0);
        TEST_ASSERT(path_has_entry(path, "/run/oronix/usb-tools") == 0);
        TEST_ASSERT(path_has_entry(path, "/run/oronix/api-tools") == 0);
        assert_probe_exec("oronix-api-probe", NULL, 0);
        printf("VTTY_NO_API_TOOLS_PATH_OK\n");
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc >= 3 && strcmp(argv[1], "--mock-server") == 0) {
        return run_mock_server(argv[2]);
    }
    if (argc >= 3 && strcmp(argv[1], "--post-exec") == 0) {
        return run_post_exec_check(argv[2]);
    }
    if (argc >= 2 && strcmp(argv[1], "--inert") == 0) {
        return run_inert_check();
    }
    if (argc >= 2 && strcmp(argv[1], "--long-path") == 0) {
        return run_long_path_check();
    }
    if (argc >= 2 && strcmp(argv[1], "--tcgets2-denied") == 0) {
        return run_tcgets2_denied_check();
    }
    if (argc >= 2 && strcmp(argv[1], "--bwrap-check") == 0) {
        return run_bwrap_check();
    }
    if (argc >= 2 && strcmp(argv[1], "--dev-fallback") == 0) {
        return run_dev_fallback_check();
    }
    if (argc >= 2 && strcmp(argv[1], "--usb-tool-ok") == 0) {
        printf("USB_TOOL_EXEC_OK\n");
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "--api-tool-ok") == 0) {
        printf("API_TOOL_EXEC_OK\n");
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "--usb-tools-path") == 0) {
        return run_usb_tools_path_check(1);
    }
    if (argc >= 2 && strcmp(argv[1], "--no-usb-tools-path") == 0) {
        return run_usb_tools_path_check(0);
    }
    if (argc >= 2 && strcmp(argv[1], "--api-tools-path") == 0) {
        return run_api_tools_path_check(0, 1);
    }
    if (argc >= 2 && strcmp(argv[1], "--both-tools-path") == 0) {
        return run_api_tools_path_check(1, 1);
    }
    if (argc >= 2 && strcmp(argv[1], "--no-api-tools-path") == 0) {
        return run_api_tools_path_check(0, 0);
    }
    int with_vinput = (argc >= 2 && strcmp(argv[1], "--with-vinput") == 0);
    int with_vusb = (argc >= 2 && strcmp(argv[1], "--with-vusb") == 0);

    /* 1. Filesystem discovery, dev-view, /proc/tty/drivers, /sys/class/tty, /sys/dev/char, /run/udev/data */
    verify_vtty_core_fs();
    if (with_vusb) {
        char ulnk[256];
        ssize_t ull = readlink("/sys/dev/char/189:1", ulnk, sizeof(ulnk) - 1);
        TEST_ASSERT(ull > 0);
        ulnk[ull] = '\0';
        TEST_ASSERT(strcmp(ulnk, "../../bus/usb/devices/1-2") == 0);
    }

    /* 2. stat / lstat / statx / O_PATH fstat on placeholders + non-empty file fallthrough */
    struct stat st;
    TEST_ASSERT(stat("/dev/ttyACM0", &st) == 0 && S_ISCHR(st.st_mode) &&
                major(st.st_rdev) == VTTY_ACM_MAJOR && minor(st.st_rdev) == 0 &&
                (st.st_mode & 0777) == 0660 && st.st_size == 0);
    TEST_ASSERT(lstat("/dev/ttyUSB0", &st) == 0 && S_ISCHR(st.st_mode) &&
                major(st.st_rdev) == VTTY_USB_MAJOR && minor(st.st_rdev) == 0 &&
                (st.st_mode & 0777) == 0660 && st.st_size == 0);
    TEST_ASSERT_ERRNO(stat("/dev/ttyACM00", &st), ENOENT);
    TEST_ASSERT_ERRNO(stat("/dev/ttyACM16", &st), ENOENT);
    TEST_ASSERT_ERRNO(stat("/dev/ttyUSB16", &st), ENOENT);
    TEST_ASSERT(stat("/dev/ttyACM14", &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0);

    struct statx stx;
    memset(&stx, 0, sizeof(stx));
    TEST_ASSERT(syscall(SYS_statx, AT_FDCWD, "/dev/ttyACM0", 0, STATX_BASIC_STATS, &stx) == 0);
    TEST_ASSERT(S_ISCHR(stx.stx_mode) && stx.stx_rdev_major == VTTY_ACM_MAJOR &&
                stx.stx_rdev_minor == 0 && stx.stx_size == 0);

    int opath_fd = open("/dev/ttyUSB0", O_PATH | O_CLOEXEC);
    TEST_ASSERT(opath_fd >= 0);
    TEST_ASSERT(fstat(opath_fd, &st) == 0 && S_ISCHR(st.st_mode) &&
                major(st.st_rdev) == VTTY_USB_MAJOR && minor(st.st_rdev) == 0);
    memset(&stx, 0, sizeof(stx));
    TEST_ASSERT(syscall(SYS_statx, opath_fd, "", AT_EMPTY_PATH, STATX_BASIC_STATS, &stx) == 0);
    TEST_ASSERT(S_ISCHR(stx.stx_mode) && stx.stx_rdev_major == VTTY_USB_MAJOR &&
                stx.stx_rdev_minor == 0);
    close(opath_fd);

    /* O_CREAT|O_EXCL must fail with EEXIST on existing placeholder */
    TEST_ASSERT_ERRNO(open("/dev/ttyACM0", O_RDWR | O_CREAT | O_EXCL, 0660), EEXIST);

    /* RO check compatibility: access(W_OK) on char placeholder succeeds even under --ro-root */
    TEST_ASSERT(access("/dev/ttyACM0", R_OK | W_OK) == 0);

    /* 3. Synchronous open_ack error propagation */
    TEST_ASSERT_ERRNO(open("/dev/ttyACM1", O_RDWR | O_CLOEXEC), EBUSY);
    TEST_ASSERT_ERRNO(open("/dev/ttyACM2", O_RDWR | O_CLOEXEC), EACCES);
    TEST_ASSERT_ERRNO(open("/dev/ttyACM3", O_RDWR | O_CLOEXEC), EIO);
    TEST_ASSERT_ERRNO(open("/dev/ttyACM4", O_RDWR | O_CLOEXEC), EIO);
    TEST_ASSERT_ERRNO(open("/dev/ttyACM9", O_RDWR | O_CLOEXEC), ENOENT);

    /* 4. Open /dev/ttyACM0 (no CLOEXEC so we can test execve later) & verify socket camouflage */
    int fd = open("/dev/ttyACM0", O_RDWR | O_NOCTTY);
    TEST_ASSERT(fd >= 0);
    TEST_ASSERT((fcntl(fd, F_GETFD, 0) & FD_CLOEXEC) == 0);
    TEST_ASSERT(fstat(fd, &st) == 0 && S_ISCHR(st.st_mode) &&
                major(st.st_rdev) == VTTY_ACM_MAJOR && minor(st.st_rdev) == 0 && st.st_size == 0);
    memset(&stx, 0, sizeof(stx));
    TEST_ASSERT(syscall(SYS_statx, fd, "", AT_EMPTY_PATH, STATX_BASIC_STATS, &stx) == 0);
    TEST_ASSERT(S_ISCHR(stx.stx_mode) && stx.stx_rdev_major == VTTY_ACM_MAJOR &&
                stx.stx_rdev_minor == 0);

    int opt = 0;
    socklen_t olen = sizeof(opt);
    TEST_ASSERT_ERRNO(getsockopt(fd, SOL_SOCKET, SO_TYPE, &opt, &olen), ENOTSOCK);
    struct sockaddr_un tmp_un;
    socklen_t tlen = sizeof(tmp_un);
    TEST_ASSERT_ERRNO(getsockname(fd, (struct sockaddr *)&tmp_un, &tlen), ENOTSOCK);
    tlen = sizeof(tmp_un);
    TEST_ASSERT_ERRNO(getpeername(fd, (struct sockaddr *)&tmp_un, &tlen), ENOTSOCK);

    /* Non-blocking open check */
    int nb_fd = open("/dev/ttyUSB0", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    TEST_ASSERT(nb_fd >= 0);
    TEST_ASSERT((fcntl(nb_fd, F_GETFD, 0) & FD_CLOEXEC) != 0);
    char ch = 0;
    TEST_ASSERT_ERRNO(read(nb_fd, &ch, 1), EAGAIN);
    close(nb_fd);

    /* 5. BPF zero-trap verification (FIONREAD / TIOCGWINSZ / TIOCGPGRP / DMA_HEAP / DRM never trap) */
    verify_bpf_canary_vtty_enabled(fd, with_vinput);

    /* 6. Bidirectional raw stream read/write + native kernel FIONREAD */
    const char payload[] = "HELLO_VTTY_STREAM_9876543210";
    TEST_ASSERT(write(fd, payload, sizeof(payload) - 1) == (ssize_t)(sizeof(payload) - 1));
    wait_fionread(fd, (int)(sizeof(payload) - 1));
    char rbuf[64];
    read_exact(fd, rbuf, sizeof(payload) - 1);
    TEST_ASSERT(memcmp(rbuf, payload, sizeof(payload) - 1) == 0);
    int avail = -1;
    TEST_ASSERT(ioctl(fd, FIONREAD, &avail) == 0 && avail == 0);

    /* 7. TCGETS / TCSETS / TCSETSW / TCSETSF */
    struct vtty_termios tio, tio_back;
    memset(&tio, 0, sizeof(tio));
    TEST_ASSERT(ioctl(fd, VTTY_TCGETS, &tio) == 0);
    tio.c_iflag = 0x1234U;
    tio.c_oflag = 0x5678U;
    tio.c_lflag = 0;
    tio.c_cc[6] = 1; /* VMIN */
    TEST_ASSERT(ioctl(fd, VTTY_TCSETS, &tio) == 0);
    memset(&tio_back, 0, sizeof(tio_back));
    TEST_ASSERT(ioctl(fd, VTTY_TCGETS, &tio_back) == 0);
    TEST_ASSERT(tio_back.c_iflag == 0x1234U && tio_back.c_oflag == 0x5678U && tio_back.c_cc[6] == 1);
    TEST_ASSERT(ioctl(fd, VTTY_TCSETSW, &tio) == 0);

    /* TCSETSF must drain guest RX buffer */
    TEST_ASSERT(write(fd, "PUSH_RX", 7) == 7);
    wait_fionread(fd, 32);
    TEST_ASSERT(ioctl(fd, VTTY_TCSETSF, &tio) == 0);
    TEST_ASSERT(ioctl(fd, FIONREAD, &avail) == 0 && avail == 0);

    /* 8. TCGETS2 / TCSETS2 / TCSETSW2 / TCSETSF2 with BOTHER 921600 */
    struct vtty_termios2 t2, t2_back;
    memset(&t2, 0, sizeof(t2));
    TEST_ASSERT(ioctl(fd, VTTY_TCGETS2, &t2) == 0);
    t2.c_cflag = (t2.c_cflag & ~VTTY_CBAUD) | VTTY_BOTHER;
    t2.c_ispeed = 921600U;
    t2.c_ospeed = 921600U;
    TEST_ASSERT(ioctl(fd, VTTY_TCSETS2, &t2) == 0);
    memset(&t2_back, 0, sizeof(t2_back));
    TEST_ASSERT(ioctl(fd, VTTY_TCGETS2, &t2_back) == 0);
    TEST_ASSERT((t2_back.c_cflag & VTTY_CBAUD) == VTTY_BOTHER);
    TEST_ASSERT(t2_back.c_ispeed == 921600U && t2_back.c_ospeed == 921600U);
    TEST_ASSERT(ioctl(fd, VTTY_TCSETSW2, &t2) == 0);

    /* TCSETSF2 must drain guest RX buffer */
    TEST_ASSERT(write(fd, "PUSH_RX", 7) == 7);
    wait_fionread(fd, 32);
    TEST_ASSERT(ioctl(fd, VTTY_TCSETSF2, &t2) == 0);
    TEST_ASSERT(ioctl(fd, FIONREAD, &avail) == 0 && avail == 0);

    /* 9. TIOCMGET / TIOCMSET / TIOCMBIS / TIOCMBIC */
    int m = 0;
    TEST_ASSERT(ioctl(fd, VTTY_TIOCMGET, &m) == 0);
    TEST_ASSERT((m & (VTTY_TIOCM_CTS | VTTY_TIOCM_DSR)) == (VTTY_TIOCM_CTS | VTTY_TIOCM_DSR));
    int set_m = VTTY_TIOCM_DTR | VTTY_TIOCM_RTS;
    TEST_ASSERT(ioctl(fd, VTTY_TIOCMSET, &set_m) == 0);
    TEST_ASSERT(ioctl(fd, VTTY_TIOCMGET, &m) == 0 &&
                (m & (VTTY_TIOCM_DTR | VTTY_TIOCM_RTS)) == (VTTY_TIOCM_DTR | VTTY_TIOCM_RTS));
    int clr_dtr = VTTY_TIOCM_DTR;
    TEST_ASSERT(ioctl(fd, VTTY_TIOCMBIC, &clr_dtr) == 0);
    TEST_ASSERT(ioctl(fd, VTTY_TIOCMGET, &m) == 0 &&
                (m & VTTY_TIOCM_DTR) == 0 && (m & VTTY_TIOCM_RTS) != 0);
    int bis_dtr = VTTY_TIOCM_DTR;
    TEST_ASSERT(ioctl(fd, VTTY_TIOCMBIS, &bis_dtr) == 0);
    TEST_ASSERT(ioctl(fd, VTTY_TIOCMGET, &m) == 0 &&
                (m & (VTTY_TIOCM_DTR | VTTY_TIOCM_RTS)) == (VTTY_TIOCM_DTR | VTTY_TIOCM_RTS));
    /* Clear DTR, keep RTS set for post-exec verification */
    TEST_ASSERT(ioctl(fd, VTTY_TIOCMBIC, &clr_dtr) == 0);

    /* 10. TCFLSH: TCOFLUSH preserves RX; TCIFLUSH & TCIOFLUSH drain guest RX -> FIONREAD == 0 */
    TEST_ASSERT(write(fd, "PUSH_RX", 7) == 7);
    wait_fionread(fd, 32);
    TEST_ASSERT(ioctl(fd, VTTY_TCFLSH, VTTY_TCOFLUSH) == 0);
    TEST_ASSERT(ioctl(fd, FIONREAD, &avail) == 0 && avail == 32);
    TEST_ASSERT(ioctl(fd, VTTY_TCFLSH, VTTY_TCIFLUSH) == 0);
    TEST_ASSERT(ioctl(fd, FIONREAD, &avail) == 0 && avail == 0);

    TEST_ASSERT(write(fd, "PUSH_RX", 7) == 7);
    wait_fionread(fd, 32);
    TEST_ASSERT(ioctl(fd, VTTY_TCFLSH, VTTY_TCIOFLUSH) == 0);
    TEST_ASSERT(ioctl(fd, FIONREAD, &avail) == 0 && avail == 0);

    /* 11. TIOCOUTQ + TCSBRK(1) + TIOCSBRK / TIOCCBRK */
    TEST_ASSERT(write(fd, "SET_OUTQ", 8) == 8);
    read_exact(fd, rbuf, 2);
    TEST_ASSERT(memcmp(rbuf, "OK", 2) == 0);
    int outq = -1;
    TEST_ASSERT(ioctl(fd, VTTY_TIOCOUTQ, &outq) == 0 && outq == 77);
    TEST_ASSERT(ioctl(fd, VTTY_TCSBRK, 1) == 0);
    TEST_ASSERT(ioctl(fd, VTTY_TIOCOUTQ, &outq) == 0 && outq == 0);

    TEST_ASSERT(ioctl(fd, VTTY_TIOCSBRK, 0) == 0);
    TEST_ASSERT(write(fd, "GET_BRK", 7) == 7);
    read_exact(fd, rbuf, 4);
    TEST_ASSERT(memcmp(rbuf, "B1S1", 4) == 0);
    TEST_ASSERT(ioctl(fd, VTTY_TIOCCBRK, 0) == 0);
    TEST_ASSERT(ioctl(fd, VTTY_TCSBRK, 0) == 0);
    TEST_ASSERT(write(fd, "GET_BRK", 7) == 7);
    read_exact(fd, rbuf, 4);
    TEST_ASSERT(memcmp(rbuf, "B0S0", 4) == 0);

    /* 12. NULL pointer EFAULT & unsupported ioctl ENOTTY */
    TEST_ASSERT_ERRNO(syscall(SYS_ioctl, fd, (long)VTTY_TCGETS, 0), EFAULT);
    TEST_ASSERT_ERRNO(syscall(SYS_ioctl, fd, (long)VTTY_TIOCMGET, 0), EFAULT);
    TEST_ASSERT_ERRNO(syscall(SYS_ioctl, fd, (long)0x8933U /* SIOCGIFINDEX */, rbuf), ENOTTY);
    TEST_ASSERT_ERRNO(syscall(SYS_ioctl, fd, (long)TIOCGWINSZ, rbuf), ENOTTY);

    /* 13. TIOCEXCL / TIOCNXCL (including auto-release on close) + flock(LOCK_EX | LOCK_NB) across 2 fds */
    TEST_ASSERT(ioctl(fd, VTTY_TIOCEXCL, 0) == 0);
    TEST_ASSERT_ERRNO(open("/dev/ttyACM0", O_RDWR | O_CLOEXEC), EBUSY);
    TEST_ASSERT(ioctl(fd, VTTY_TIOCNXCL, 0) == 0);

    {
        int ex_fd = open("/dev/ttyUSB0", O_RDWR | O_CLOEXEC);
        TEST_ASSERT(ex_fd >= 0);
        TEST_ASSERT(ioctl(ex_fd, VTTY_TIOCEXCL, 0) == 0);
        TEST_ASSERT_ERRNO(open("/dev/ttyUSB0", O_RDWR | O_CLOEXEC), EBUSY);
        close(ex_fd);
        /* Wait briefly for mock daemon poll loop to observe EOF and auto-release excl_cookie */
        int reopened = -1;
        for (int tries = 0; tries < 50; tries++) {
            reopened = open("/dev/ttyUSB0", O_RDWR | O_CLOEXEC);
            if (reopened >= 0) break;
            TEST_ASSERT(errno == EBUSY);
            struct timespec ts = { 0, 10000000L };
            nanosleep(&ts, NULL);
        }
        TEST_ASSERT(reopened >= 0);
        close(reopened);
    }

    int fd2 = open("/dev/ttyACM0", O_RDWR | O_CLOEXEC);
    TEST_ASSERT(fd2 >= 0);
    TEST_ASSERT(flock(fd, LOCK_EX | LOCK_NB) == 0);
    TEST_ASSERT(flock(fd, LOCK_EX | LOCK_NB) == 0); /* same-cookie reentrant */
    TEST_ASSERT_ERRNO(flock(fd2, LOCK_EX | LOCK_NB), EWOULDBLOCK);
    TEST_ASSERT(flock(fd, LOCK_UN) == 0);
    TEST_ASSERT(flock(fd2, LOCK_EX | LOCK_NB) == 0);
    TEST_ASSERT_ERRNO(flock(fd, LOCK_EX | LOCK_NB), EWOULDBLOCK);
    TEST_ASSERT(flock(fd2, LOCK_UN) == 0);
    close(fd2);

    /* Host regular-file flock passthrough still works */
    int rfd = open("/etc/os-release", O_RDONLY | O_CLOEXEC);
    TEST_ASSERT(rfd >= 0);
    TEST_ASSERT(flock(rfd, LOCK_SH | LOCK_NB) == 0);
    TEST_ASSERT(flock(rfd, LOCK_UN) == 0);
    close(rfd);

    /* 14. POLLHUP on daemon close (ttyUSB1) */
    int hfd = open("/dev/ttyUSB1", O_RDWR | O_CLOEXEC);
    TEST_ASSERT(hfd >= 0);
    char hbuf[8];
    read_exact(hfd, hbuf, 3);
    TEST_ASSERT(memcmp(hbuf, "BYE", 3) == 0);
    struct pollfd hpfd = { .fd = hfd, .events = POLLIN, .revents = 0 };
    TEST_ASSERT(poll(&hpfd, 1, 2000) == 1 && (hpfd.revents & POLLHUP) != 0);
    TEST_ASSERT(read(hfd, hbuf, sizeof(hbuf)) == 0);
    TEST_ASSERT(fstat(hfd, &st) == 0 && S_ISCHR(st.st_mode) &&
                major(st.st_rdev) == VTTY_USB_MAJOR && minor(st.st_rdev) == 1);
    TEST_ASSERT_ERRNO(getsockopt(hfd, SOL_SOCKET, SO_TYPE, &opt, &olen), ENOTSOCK);
    close(hfd);

    /* 15. Stateless survival across dup(), fork(), and execve() */
    int df = dup(fd);
    TEST_ASSERT(df >= 0);
    TEST_ASSERT(fstat(df, &st) == 0 && S_ISCHR(st.st_mode) &&
                major(st.st_rdev) == VTTY_ACM_MAJOR && minor(st.st_rdev) == 0);
    TEST_ASSERT(ioctl(df, VTTY_TIOCMGET, &m) == 0 && (m & VTTY_TIOCM_RTS) != 0);
    TEST_ASSERT_ERRNO(getsockopt(df, SOL_SOCKET, SO_TYPE, &opt, &olen), ENOTSOCK);
    close(df);

    int ppipe[2];
    TEST_ASSERT(pipe(ppipe) == 0);
    int wst = 0;
    pid_t fp = fork();
    if (fp == 0) {
        close(ppipe[0]);
        TEST_ASSERT(dup2(ppipe[1], STDOUT_FILENO) == STDOUT_FILENO);
        close(ppipe[1]);
        struct vtty_termios2 ct2;
        memset(&ct2, 0, sizeof(ct2));
        TEST_ASSERT(ioctl(fd, VTTY_TCGETS2, &ct2) == 0 && ct2.c_ospeed == 921600U);
        char fd_arg[16];
        snprintf(fd_arg, sizeof(fd_arg), "%d", fd);
        char *ea[] = { "/bin/t_vtty", "--post-exec", fd_arg, NULL };
        execv("/bin/t_vtty", ea);
        _exit(127);
    }
    close(ppipe[1]);
    char pout[64];
    ssize_t pn = read(ppipe[0], pout, sizeof(pout) - 1);
    close(ppipe[0]);
    TEST_ASSERT(fp > 0 && waitpid(fp, &wst, 0) == fp && WIFEXITED(wst) && WEXITSTATUS(wst) == 0);
    TEST_ASSERT(pn > 0);
    pout[pn] = '\0';
    TEST_ASSERT(strcmp(pout, "VTTY_POST_EXEC_OK\n") == 0);
    close(fd);

    /* 16. Dynamic mount namespace (unshare(CLONE_NEWNS)) compatibility */
    fp = fork();
    if (fp == 0) {
        TEST_ASSERT(unshare(CLONE_NEWNS) == 0);
        verify_vtty_core_fs();
        int ufd = open("/dev/ttyACM0", O_RDWR | O_NOCTTY | O_CLOEXEC);
        TEST_ASSERT(ufd >= 0);
        struct vtty_termios2 ut2;
        memset(&ut2, 0, sizeof(ut2));
        TEST_ASSERT(ioctl(ufd, VTTY_TCGETS2, &ut2) == 0 && ut2.c_ospeed == 921600U);
        TEST_ASSERT(flock(ufd, LOCK_EX | LOCK_NB) == 0);
        TEST_ASSERT(flock(ufd, LOCK_UN) == 0);
        close(ufd);
        _exit(0);
    }
    TEST_ASSERT(fp > 0 && waitpid(fp, &wst, 0) == fp && WIFEXITED(wst) && WEXITSTATUS(wst) == 0);

    printf("VTTY_ALL_OK\n");
    return 0;
}
