#ifndef JANUX_VTTY_PROTO_H
#define JANUX_VTTY_PROTO_H

/*
 * Frozen wire contract shared byte-for-byte between:
 *   - wmdroid/janux/src/jx_vtty.c (freestanding -nostdlib guest syscall interceptor)
 *   - oronix-usbbridge/cli/oronix-usb-serial.c (--vtty-daemon userspace serial engine)
 *   - host C unit & integration tests (janux/test/t_vtty.c, cli/test_vtty_daemon.c)
 *
 * Keep this header freestanding-safe: depend only on <stddef.h> and <stdint.h>.
 * Zero static pointers or relocatable globals (janux requires zero relocs).
 */
#include <stddef.h>
#include <stdint.h>

#define VTTY_MAGIC             0x54545931U /* "TTY1" */
#define VTTY_PROTO_VER         1U

#define VTTY_KIND_ACM          1U          /* /dev/ttyACM<0..15> */
#define VTTY_KIND_USB          2U          /* /dev/ttyUSB<0..15> */

#define VTTY_ACM_MAJOR         166U
#define VTTY_USB_MAJOR         188U
#define VTTY_MAX_PORTS         16U         /* 0..15 per kind (32 total) */

#define VTTY_OPEN_TIMEOUT_MS   5000U
#define VTTY_CTL_TIMEOUT_MS    3000U
#define VTTY_DRAIN_TIMEOUT_MS  10000U
#define VTTY_MAX_PAYLOAD       64U         /* covers struct vtty_termios2 (44B) */

/* Single canonical guest mountpoint whose presence activates janux vtty. */
#define VTTY_GUEST_DIR         "/run/oronix/vtty"

/*
 * Abstract AF_UNIX client bind address encoding (mirrors jx_vinput_proto.h):
 *   sun_path[0] = '\0'
 *   "oxtt:<a|u><idx><r|w>:<16-hex-cookie>"
 * Example (26 bytes total including leading NUL):
 *   "\0oxtt:a0w:0000123400000001"
 *
 * Properties:
 *   - Stateless across dup/dup3/fcntl(F_DUPFD)/fork/execve/SCM_RIGHTS.
 *   - Survives server disconnect (unlike getpeername which clears on peer close).
 *   - Carries port kind ('a'=ACM, 'u'=USB), index (0..15), write flag ('w'/'r'),
 *     and 64-bit cookie so vtty-daemon can pair ctl RPCs with the open data stream
 *     and linearize TX drain / RX flush / flock / TIOCEXCL ownership.
 */
#define VTTY_ADDR_PREFIX       "oxtt:"
#define VTTY_ADDR_PREFIX_LEN   5U
#define VTTY_ADDR_MAX_LEN      40U

/* Request flags in vtty_ctl_req.flags */
#define VTTY_REQ_F_WRITABLE    (1U << 0)

/* Exact Linux UAPI TTY ioctl command numbers (aarch64 & x86_64 LP64) */
#define VTTY_TCGETS            0x00005401U
#define VTTY_TCSETS            0x00005402U
#define VTTY_TCSETSW           0x00005403U
#define VTTY_TCSETSF           0x00005404U
#define VTTY_TCSBRK            0x00005409U
#define VTTY_TCFLSH            0x0000540BU
#define VTTY_TIOCEXCL          0x0000540CU
#define VTTY_TIOCNXCL          0x0000540DU
#define VTTY_TIOCOUTQ          0x00005411U
#define VTTY_TIOCMGET          0x00005415U
#define VTTY_TIOCMBIS          0x00005416U
#define VTTY_TIOCMBIC          0x00005417U
#define VTTY_TIOCMSET          0x00005418U
#define VTTY_TIOCSBRK          0x00005427U
#define VTTY_TIOCCBRK          0x00005428U
#define VTTY_TCGETS2           0x802C542AU
#define VTTY_TCSETS2           0x402C542BU
#define VTTY_TCSETSW2          0x402C542CU
#define VTTY_TCSETSF2          0x402C542DU

/* Pseudo-ioctl command used to forward flock(fd, op) over <vttyDir>/ctl */
#define VTTY_CMD_FLOCK         0xFFFFFFFFU

/* Portable modem line bits, flush selectors, and flock flags */
#define VTTY_TIOCM_DTR         0x002U
#define VTTY_TIOCM_RTS         0x004U
#define VTTY_TIOCM_CTS         0x020U
#define VTTY_TIOCM_CAR         0x040U
#define VTTY_TIOCM_RNG         0x080U
#define VTTY_TIOCM_DSR         0x100U

#define VTTY_TCIFLUSH          0U
#define VTTY_TCOFLUSH          1U
#define VTTY_TCIOFLUSH         2U

#define VTTY_LOCK_SH           1U
#define VTTY_LOCK_EX           2U
#define VTTY_LOCK_NB           4U
#define VTTY_LOCK_UN           8U

#define VTTY_CBAUD             0010017U
#define VTTY_BOTHER            0010000U

/* ABI-exact Linux LP64 termios & termios2 structures (aarch64 & x86_64) */
struct vtty_termios {
    uint32_t c_iflag;
    uint32_t c_oflag;
    uint32_t c_cflag;
    uint32_t c_lflag;
    uint8_t  c_line;
    uint8_t  c_cc[19];
};

struct vtty_termios2 {
    uint32_t c_iflag;
    uint32_t c_oflag;
    uint32_t c_cflag;
    uint32_t c_lflag;
    uint8_t  c_line;
    uint8_t  c_cc[19];
    uint32_t c_ispeed;
    uint32_t c_ospeed;
};

/*
 * Synchronous 8-byte open acknowledgement written by vtty-daemon on each newly
 * accepted <vttyDir>/data SOCK_STREAM connection immediately after Lazy Claim
 * & exclusive-open validation. Byte 8 onward is pure raw serial byte stream.
 */
struct vtty_open_ack {
    uint32_t magic;      /* VTTY_MAGIC */
    int32_t  err;        /* 0 on success, negative Linux errno on failure */
};

/*
 * Control RPC wire headers (SOCK_SEQPACKET on <vttyDir>/ctl).
 * Request message  = [struct vtty_ctl_req]  + [in_len bytes (if in_len > 0)].
 * Response message = [struct vtty_ctl_resp] + [out_len bytes (if out_len > 0)].
 */
struct vtty_ctl_req {
    uint32_t magic;
    uint16_t version;
    uint8_t  kind;       /* VTTY_KIND_ACM or VTTY_KIND_USB */
    uint8_t  port_idx;   /* 0..VTTY_MAX_PORTS-1 */
    uint64_t cookie;     /* client identity from abstract socket name */
    uint32_t cmd;        /* VTTY_* ioctl command or VTTY_CMD_FLOCK */
    uint32_t in_len;     /* bytes appended after this header (<= VTTY_MAX_PAYLOAD) */
    uint32_t out_cap;    /* max bytes guest buffer accepts (<= VTTY_MAX_PAYLOAD) */
    uint32_t flags;      /* VTTY_REQ_F_* */
    uint64_t raw_arg;    /* raw integer arg for value-based commands */
};

struct vtty_ctl_resp {
    uint32_t magic;
    int32_t  ret;        /* syscall return value (>= 0 or -errno) */
    uint32_t out_len;    /* payload bytes appended after this header (<= out_cap) */
    uint32_t reserved;
};

_Static_assert(sizeof(struct vtty_termios)  == 36, "vtty_termios must be 36B LP64");
_Static_assert(sizeof(struct vtty_termios2) == 44, "vtty_termios2 must be 44B LP64");
_Static_assert(sizeof(struct vtty_open_ack) ==  8, "vtty_open_ack must be 8B");
_Static_assert(sizeof(struct vtty_ctl_req)  == 40, "vtty_ctl_req must be 40B");
_Static_assert(sizeof(struct vtty_ctl_resp) == 16, "vtty_ctl_resp must be 16B");

enum vtty_ioctl_mode {
    VTTY_IOCTL_UNSUPPORTED = 0,
    VTTY_IOCTL_NONE        = 1,
    VTTY_IOCTL_VALUE       = 2,
    VTTY_IOCTL_IN          = 3,
    VTTY_IOCTL_OUT         = 4,
};

static inline enum vtty_ioctl_mode vtty_classify_ioctl(uint32_t cmd,
                                                       uint32_t *in_len_out,
                                                       uint32_t *out_cap_out) {
    if (in_len_out) *in_len_out = 0U;
    if (out_cap_out) *out_cap_out = 0U;
    switch (cmd) {
        case VTTY_TCGETS:
            if (out_cap_out) *out_cap_out = (uint32_t)sizeof(struct vtty_termios);
            return VTTY_IOCTL_OUT;
        case VTTY_TCSETS:
        case VTTY_TCSETSW:
        case VTTY_TCSETSF:
            if (in_len_out) *in_len_out = (uint32_t)sizeof(struct vtty_termios);
            return VTTY_IOCTL_IN;
        case VTTY_TCGETS2:
            if (out_cap_out) *out_cap_out = (uint32_t)sizeof(struct vtty_termios2);
            return VTTY_IOCTL_OUT;
        case VTTY_TCSETS2:
        case VTTY_TCSETSW2:
        case VTTY_TCSETSF2:
            if (in_len_out) *in_len_out = (uint32_t)sizeof(struct vtty_termios2);
            return VTTY_IOCTL_IN;
        case VTTY_TIOCMGET:
        case VTTY_TIOCOUTQ:
            if (out_cap_out) *out_cap_out = 4U;
            return VTTY_IOCTL_OUT;
        case VTTY_TIOCMBIS:
        case VTTY_TIOCMBIC:
        case VTTY_TIOCMSET:
            if (in_len_out) *in_len_out = 4U;
            return VTTY_IOCTL_IN;
        case VTTY_TCFLSH:
        case VTTY_TCSBRK:
        case VTTY_CMD_FLOCK:
            return VTTY_IOCTL_VALUE;
        case VTTY_TIOCSBRK:
        case VTTY_TIOCCBRK:
        case VTTY_TIOCEXCL:
        case VTTY_TIOCNXCL:
            return VTTY_IOCTL_NONE;
        default:
            return VTTY_IOCTL_UNSUPPORTED;
    }
}

static inline int vtty_is_trapped_ioctl(uint32_t cmd) {
    return cmd != VTTY_CMD_FLOCK && vtty_classify_ioctl(cmd, NULL, NULL) != VTTY_IOCTL_UNSUPPORTED;
}

static inline int vtty_needs_guest_rx_drain(uint32_t cmd, uint64_t raw_arg) {
    if (cmd == VTTY_TCSETSF || cmd == VTTY_TCSETSF2) return 1;
    if (cmd == VTTY_TCFLSH && (raw_arg == VTTY_TCIFLUSH || raw_arg == VTTY_TCIOFLUSH)) return 1;
    return 0;
}

static inline uint32_t vtty_ctl_timeout_ms(uint32_t cmd, uint64_t raw_arg) {
    if (cmd == VTTY_TCSETSW || cmd == VTTY_TCSETSW2 ||
        cmd == VTTY_TCSETSF || cmd == VTTY_TCSETSF2) {
        return VTTY_DRAIN_TIMEOUT_MS;
    }
    if (cmd == VTTY_TCSBRK && raw_arg != 0U) {
        return VTTY_DRAIN_TIMEOUT_MS;
    }
    return VTTY_CTL_TIMEOUT_MS;
}

#endif /* JANUX_VTTY_PROTO_H */
