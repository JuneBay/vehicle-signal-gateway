/*
 * vsgw_proto.h - wire formats and portable data types shared by the
 * host tools, the QNX gateway and the unit tests.
 *
 * Everything in this header is plain C99 so it builds with qcc (QNX 8.0),
 * gcc/clang and MSVC.
 */
#ifndef VSGW_PROTO_H
#define VSGW_PROTO_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* Criticality classes                                                 */
/* ------------------------------------------------------------------ */
enum vsgw_class {
    VSGW_CLASS_SAFETY  = 0,
    VSGW_CLASS_CONTROL = 1,
    VSGW_CLASS_COMFORT = 2,
    VSGW_CLASS_COUNT   = 3
};

/* ------------------------------------------------------------------ */
/* Host -> target frame batch (UDP)                                    */
/* All multi-byte fields are little-endian on the wire.                */
/* ------------------------------------------------------------------ */
#define VSGW_BATCH_MAGIC     0x31475356u   /* "VSG1" read as LE uint32 */
#define VSGW_MAX_BATCH       64            /* frames per datagram */
#define VSGW_UDP_PORT_FRAMES 29500
#define VSGW_UDP_PORT_STATS  29501         /* target -> host telemetry */
#define VSGW_UDP_PORT_CTRL   29502         /* host -> target commands */

#define VSGW_BATCH_HDR_SIZE  20
#define VSGW_FRAME_WIRE_SIZE 16

typedef struct vsgw_can_frame {
    uint32_t can_id;     /* 11-bit or 29-bit identifier */
    uint8_t  dlc;        /* 0..8 */
    uint8_t  flags;      /* bit0 = extended id */
    uint8_t  data[8];
} vsgw_can_frame;

typedef struct vsgw_batch_hdr {
    uint32_t magic;
    uint16_t count;
    uint16_t reserved;
    uint32_t seq;
    uint64_t host_time_ns;   /* informational only, host clock */
} vsgw_batch_hdr;

/* Parse a datagram. Returns number of frames written to out (<= max_out),
 * or -1 if the datagram is malformed. */
int vsgw_parse_batch(const uint8_t *buf, size_t len, vsgw_batch_hdr *hdr,
                     vsgw_can_frame *out, int max_out);

/* Serialise frames into buf. Returns bytes written or -1 if buf too small. */
int vsgw_build_batch(uint8_t *buf, size_t cap, uint32_t seq, uint64_t host_ns,
                     const vsgw_can_frame *frames, int count);

/* ------------------------------------------------------------------ */
/* Signal catalogue (generated from spec/vehicle.json)                 */
/* ------------------------------------------------------------------ */
typedef struct vsgw_signal_def {
    const char *name;
    const char *unit;
    uint8_t  start;      /* little-endian (Intel) start bit */
    uint8_t  length;     /* 1..64 */
    uint8_t  is_signed;
    double   factor;
    double   offset;
} vsgw_signal_def;

typedef struct vsgw_message_def {
    uint32_t can_id;
    const char *name;
    uint8_t  cls;        /* enum vsgw_class */
    uint8_t  dlc;
    uint16_t period_ms;
    uint16_t first_signal;   /* index into signal table */
    uint16_t signal_count;
} vsgw_message_def;

typedef struct vsgw_class_def {
    const char *name;
    int      priority;       /* QNX thread / pulse priority */
    uint32_t deadline_us;
} vsgw_class_def;

typedef struct vsgw_catalogue {
    const vsgw_class_def   *classes;      /* VSGW_CLASS_COUNT entries */
    const vsgw_message_def *messages;
    int                     message_count;
    const vsgw_signal_def  *signals;
    int                     signal_count;
} vsgw_catalogue;

/* The generated default catalogue. */
extern const vsgw_catalogue vsgw_default_catalogue;

/* Look up a message by CAN id. Returns index or -1. Linear probe over a
 * small open-addressing table built by vsgw_index_build(). */
typedef struct vsgw_index {
    int16_t slot[256];       /* message index or -1 */
    uint32_t key[256];
} vsgw_index;

void vsgw_index_build(vsgw_index *ix, const vsgw_catalogue *cat);
int  vsgw_index_find(const vsgw_index *ix, uint32_t can_id);

/* Extract raw (unscaled) bits of a little-endian signal. */
int64_t vsgw_extract_raw(const uint8_t data[8], const vsgw_signal_def *sig);
/* Apply factor/offset. */
double  vsgw_scale(const vsgw_signal_def *sig, int64_t raw);
/* Encode a physical value back into a frame (used by the host simulator
 * and tests). Values are clamped to the representable range. */
void    vsgw_insert_phys(uint8_t data[8], const vsgw_signal_def *sig, double phys);

/* ------------------------------------------------------------------ */
/* Decoded sample handed to subscribers                                */
/* ------------------------------------------------------------------ */
typedef struct vsgw_sample {
    uint64_t ingest_cycles;  /* ClockCycles() at UDP receive on target */
    uint32_t seq;            /* gateway-wide sequence number */
    uint16_t signal_index;   /* index into catalogue signal table */
    uint8_t  cls;
    uint8_t  reserved;
    double   value;          /* physical value */
} vsgw_sample;

/* ------------------------------------------------------------------ */
/* Latency histogram (log2 buckets in microseconds)                    */
/* bucket 0: <1us, bucket k: [2^(k-1), 2^k) us, last bucket: overflow  */
/* ------------------------------------------------------------------ */
#define VSGW_HIST_BUCKETS 24

typedef struct vsgw_hist {
    uint64_t count;
    uint64_t missed;         /* samples over deadline */
    uint64_t dropped;        /* samples lost before delivery */
    uint64_t sum_us;
    uint32_t max_us;
    uint32_t bucket[VSGW_HIST_BUCKETS];
} vsgw_hist;

void     vsgw_hist_reset(vsgw_hist *h);
void     vsgw_hist_add(vsgw_hist *h, uint32_t latency_us, uint32_t deadline_us);
void     vsgw_hist_merge(vsgw_hist *dst, const vsgw_hist *src);
/* Approximate percentile (0..100) from buckets, returns upper bucket edge. */
uint32_t vsgw_hist_percentile(const vsgw_hist *h, double pct);

#ifdef __cplusplus
}
#endif

#endif /* VSGW_PROTO_H */
