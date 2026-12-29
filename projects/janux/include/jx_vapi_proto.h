#ifndef JX_VAPI_PROTO_H
#define JX_VAPI_PROTO_H

/*
 * Frozen wire contract shared between:
 *   - wmdroid ApiServer.java (via PtyBridge SOCK_SEQPACKET + SCM_RIGHTS helpers)
 *   - oronix-api/cli/ (standalone Linux CLI & static multi-call oronix-api-tools)
 *
 * Keep this header freestanding-safe: depend only on <stdint.h>.
 * Zero static pointers or relocatable globals.
 */
#include <stdint.h>

#define VAPI_MAGIC              0x41504931U /* "API1" */
#define VAPI_PROTO_VER          1U

#define VAPI_MAX_PAYLOAD_LEN    65536U      /* 64 KiB max UTF-8 JSON per packet */
#define VAPI_DEFAULT_TIMEOUT_MS 15000U
#define VAPI_ACTION_TIMEOUT_MS  65000U

/* Guest socket and read-only tools mount paths inside container */
#define VAPI_DEFAULT_GUEST_SOCK "/run/user/0/api.sock"
#define VAPI_GUEST_TOOLS_DIR    "/run/oronix/api-tools"

/* Message types */
#define VAPI_MSG_REQ            1U /* Guest -> Host: JSON {"method":...,"params":{...}} + optional FD */
#define VAPI_MSG_RESP           2U /* Host -> Guest: final JSON {"ok":...,"code":...,"data":...} + optional FD */
#define VAPI_MSG_EVENT          3U /* Host -> Guest: intermediate/streaming JSON event */
#define VAPI_MSG_CANCEL         4U /* Guest -> Host: cancel active call/stream for req_id */

/* Message header flags */
#define VAPI_FLAG_HAS_FD        (1U << 0) /* Packet accompanies 1 SCM_RIGHTS file descriptor */
#define VAPI_FLAG_STREAM        (1U << 1) /* Caller expects 0..N VAPI_MSG_EVENT packets before VAPI_MSG_RESP */
#define VAPI_FLAG_EOF           (1U << 2) /* Terminal response / stream end */
#define VAPI_FLAG_ACTION_WAIT   (1U << 3) /* Host/companion is waiting for user interaction */

/* Event types carried inside VAPI_MSG_EVENT JSON ("event_type") */
#define VAPI_EVENT_DATA            1U
#define VAPI_EVENT_ACTION_REQUIRED 2U
#define VAPI_EVENT_PROGRESS        3U

struct vapi_msg_hdr {
    uint32_t magic;       /* VAPI_MAGIC ("API1") */
    uint16_t version;     /* VAPI_PROTO_VER (1) */
    uint16_t msg_type;    /* VAPI_MSG_* */
    uint32_t flags;       /* VAPI_FLAG_* bitmask */
    uint32_t req_id;      /* Client-chosen non-zero request identifier */
    int32_t  err;         /* 0 on success, negative Linux errno on error */
    uint32_t payload_len; /* Trailing UTF-8 JSON bytes (<= VAPI_MAX_PAYLOAD_LEN) */
};

_Static_assert(sizeof(struct vapi_msg_hdr) == 24, "vapi_msg_hdr must be 24B");

#endif /* JX_VAPI_PROTO_H */
