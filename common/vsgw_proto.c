/*
 * vsgw_proto.c - portable implementation of the wire format, signal
 * decoding and latency histogram.
 */
#include "vsgw_proto.h"

#include <math.h>
#include <string.h>

/* ---------------- little-endian helpers ---------------- */
static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }
static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void wr64(uint8_t *p, uint64_t v) { wr32(p, (uint32_t)v); wr32(p + 4, (uint32_t)(v >> 32)); }

/* ---------------- batch ---------------- */
int vsgw_parse_batch(const uint8_t *buf, size_t len, vsgw_batch_hdr *hdr,
                     vsgw_can_frame *out, int max_out)
{
    if (buf == NULL || len < VSGW_BATCH_HDR_SIZE) return -1;
    vsgw_batch_hdr h;
    h.magic        = rd32(buf);
    h.count        = rd16(buf + 4);
    h.reserved     = rd16(buf + 6);
    h.seq          = rd32(buf + 8);
    h.host_time_ns = rd64(buf + 12);
    if (h.magic != VSGW_BATCH_MAGIC) return -1;
    if (h.count > VSGW_MAX_BATCH) return -1;
    if (len < VSGW_BATCH_HDR_SIZE + (size_t)h.count * VSGW_FRAME_WIRE_SIZE) return -1;
    if (hdr) *hdr = h;

    int n = h.count < max_out ? h.count : max_out;
    const uint8_t *p = buf + VSGW_BATCH_HDR_SIZE;
    for (int i = 0; i < n; ++i, p += VSGW_FRAME_WIRE_SIZE) {
        out[i].can_id = rd32(p);
        out[i].dlc    = p[4] > 8 ? 8 : p[4];
        out[i].flags  = p[5];
        memcpy(out[i].data, p + 8, 8);
    }
    return n;
}

int vsgw_build_batch(uint8_t *buf, size_t cap, uint32_t seq, uint64_t host_ns,
                     const vsgw_can_frame *frames, int count)
{
    if (count < 0 || count > VSGW_MAX_BATCH) return -1;
    size_t need = VSGW_BATCH_HDR_SIZE + (size_t)count * VSGW_FRAME_WIRE_SIZE;
    if (cap < need) return -1;
    wr32(buf, VSGW_BATCH_MAGIC);
    wr16(buf + 4, (uint16_t)count);
    wr16(buf + 6, 0);
    wr32(buf + 8, seq);
    wr64(buf + 12, host_ns);
    uint8_t *p = buf + VSGW_BATCH_HDR_SIZE;
    for (int i = 0; i < count; ++i, p += VSGW_FRAME_WIRE_SIZE) {
        wr32(p, frames[i].can_id);
        p[4] = frames[i].dlc;
        p[5] = frames[i].flags;
        p[6] = 0; p[7] = 0;
        memcpy(p + 8, frames[i].data, 8);
    }
    return (int)need;
}

/* ---------------- catalogue index ---------------- */
static unsigned hash_id(uint32_t id) { return (id * 2654435761u) >> 24; }

void vsgw_index_build(vsgw_index *ix, const vsgw_catalogue *cat)
{
    for (int i = 0; i < 256; ++i) { ix->slot[i] = -1; ix->key[i] = 0; }
    for (int m = 0; m < cat->message_count && m < 200; ++m) {
        unsigned h = hash_id(cat->messages[m].can_id);
        while (ix->slot[h & 255] >= 0) h++;
        ix->slot[h & 255] = (int16_t)m;
        ix->key[h & 255]  = cat->messages[m].can_id;
    }
}

int vsgw_index_find(const vsgw_index *ix, uint32_t can_id)
{
    unsigned h = hash_id(can_id);
    for (int probe = 0; probe < 256; ++probe, ++h) {
        int s = ix->slot[h & 255];
        if (s < 0) return -1;
        if (ix->key[h & 255] == can_id) return s;
    }
    return -1;
}

/* ---------------- signal bits ---------------- */
static uint64_t frame_u64(const uint8_t data[8])
{
    return rd64(data);
}

int64_t vsgw_extract_raw(const uint8_t data[8], const vsgw_signal_def *sig)
{
    uint64_t all = frame_u64(data);
    unsigned len = sig->length;
    if (len == 0 || len > 64 || sig->start + len > 64) return 0;
    uint64_t v = (len == 64) ? all : (all >> sig->start) & ((1ull << len) - 1ull);
    if (sig->is_signed && len < 64 && (v & (1ull << (len - 1)))) {
        v |= ~((1ull << len) - 1ull);   /* sign-extend */
    }
    return (int64_t)v;
}

double vsgw_scale(const vsgw_signal_def *sig, int64_t raw)
{
    return (double)raw * sig->factor + sig->offset;
}

void vsgw_insert_phys(uint8_t data[8], const vsgw_signal_def *sig, double phys)
{
    unsigned len = sig->length;
    if (len == 0 || len > 63 || sig->start + len > 64 || sig->factor == 0.0) return;
    double rawd = (phys - sig->offset) / sig->factor;
    rawd = rawd >= 0 ? floor(rawd + 0.5) : ceil(rawd - 0.5);
    int64_t lo, hi;
    if (sig->is_signed) { lo = -(1ll << (len - 1)); hi = (1ll << (len - 1)) - 1; }
    else                { lo = 0;                   hi = (int64_t)((1ull << len) - 1ull); }
    int64_t raw = rawd < (double)lo ? lo : rawd > (double)hi ? hi : (int64_t)rawd;
    uint64_t mask = ((1ull << len) - 1ull) << sig->start;
    uint64_t all = frame_u64(data);
    all = (all & ~mask) | (((uint64_t)raw << sig->start) & mask);
    wr64(data, all);
}

/* ---------------- histogram ---------------- */
void vsgw_hist_reset(vsgw_hist *h) { memset(h, 0, sizeof(*h)); }

static int bucket_of(uint32_t us)
{
    if (us == 0) return 0;
    int b = 1;
    while (b < VSGW_HIST_BUCKETS - 1 && us >= (1u << b)) b++;
    return b;
}

void vsgw_hist_add(vsgw_hist *h, uint32_t latency_us, uint32_t deadline_us)
{
    h->count++;
    h->sum_us += latency_us;
    if (latency_us > h->max_us) h->max_us = latency_us;
    if (deadline_us && latency_us > deadline_us) h->missed++;
    h->bucket[bucket_of(latency_us)]++;
}

void vsgw_hist_merge(vsgw_hist *dst, const vsgw_hist *src)
{
    dst->count   += src->count;
    dst->missed  += src->missed;
    dst->dropped += src->dropped;
    dst->sum_us  += src->sum_us;
    if (src->max_us > dst->max_us) dst->max_us = src->max_us;
    for (int i = 0; i < VSGW_HIST_BUCKETS; ++i) dst->bucket[i] += src->bucket[i];
}

uint32_t vsgw_hist_percentile(const vsgw_hist *h, double pct)
{
    if (h->count == 0) return 0;
    uint64_t target = (uint64_t)ceil((double)h->count * pct / 100.0);
    if (target == 0) target = 1;
    uint64_t acc = 0;
    for (int i = 0; i < VSGW_HIST_BUCKETS; ++i) {
        acc += h->bucket[i];
        if (acc >= target) {
            /* The overflow bucket has no upper edge: report the true max. */
            if (i == VSGW_HIST_BUCKETS - 1) return h->max_us;
            uint32_t edge = (i == 0) ? 1u : (1u << i);
            return edge < h->max_us ? edge : h->max_us;
        }
    }
    return h->max_us;
}
