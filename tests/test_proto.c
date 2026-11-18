/* Portable unit tests for common/vsgw_proto.c. Build on any host:
 *   cc -std=c99 -I../common test_proto.c ../common/vsgw_proto.c ../common/catalogue_gen.c -lm
 */
#include "vsgw_proto.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int g_fail = 0;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); g_fail++; } } while (0)

static void test_roundtrip_signals(void)
{
    const vsgw_catalogue *cat = &vsgw_default_catalogue;
    for (int m = 0; m < cat->message_count; ++m) {
        const vsgw_message_def *md = &cat->messages[m];
        uint8_t data[8] = {0};
        for (int s = 0; s < md->signal_count; ++s) {
            const vsgw_signal_def *sd = &cat->signals[md->first_signal + s];
            /* a value in range: mid-scale, or negative for signed */
            double phys = sd->offset + sd->factor * (sd->is_signed ? -((1ll << (sd->length - 2)) - 1) : ((1ll << (sd->length - 1)) - 1));
            vsgw_insert_phys(data, sd, phys);
            double back = vsgw_scale(sd, vsgw_extract_raw(data, sd));
            CHECK(fabs(back - phys) < sd->factor * 0.51 + 1e-9);
        }
        /* inserting later signals must not disturb earlier ones */
        for (int s = 0; s < md->signal_count; ++s) {
            const vsgw_signal_def *sd = &cat->signals[md->first_signal + s];
            double phys = sd->offset + sd->factor * (sd->is_signed ? -((1ll << (sd->length - 2)) - 1) : ((1ll << (sd->length - 1)) - 1));
            double back = vsgw_scale(sd, vsgw_extract_raw(data, sd));
            CHECK(fabs(back - phys) < sd->factor * 0.51 + 1e-9);
        }
    }
}

static void test_signed_and_clamp(void)
{
    vsgw_signal_def s = { "x", "", 4, 12, 1, 0.5, 0.0 };
    uint8_t d[8] = {0};
    vsgw_insert_phys(d, &s, -100.0);
    CHECK(vsgw_extract_raw(d, &s) == -200);
    vsgw_insert_phys(d, &s, 1e9);              /* clamps to +2047 */
    CHECK(vsgw_extract_raw(d, &s) == 2047);
    CHECK((d[0] & 0x0F) == 0);                 /* bits below start untouched */
}

static void test_batch(void)
{
    vsgw_can_frame f[3];
    memset(f, 0, sizeof f);
    for (int i = 0; i < 3; ++i) { f[i].can_id = 0x100 + i; f[i].dlc = 8; f[i].data[7] = (uint8_t)(i * 3); }
    uint8_t buf[512];
    int n = vsgw_build_batch(buf, sizeof buf, 42, 123456789ull, f, 3);
    CHECK(n == VSGW_BATCH_HDR_SIZE + 3 * VSGW_FRAME_WIRE_SIZE);
    vsgw_batch_hdr h; vsgw_can_frame g[8];
    int k = vsgw_parse_batch(buf, (size_t)n, &h, g, 8);
    CHECK(k == 3);
    CHECK(h.seq == 42 && h.host_time_ns == 123456789ull);
    CHECK(g[2].can_id == 0x102 && g[2].data[7] == 6);
    CHECK(vsgw_parse_batch(buf, (size_t)n - 1, &h, g, 8) == -1);   /* truncated */
    buf[0] ^= 0xFF;
    CHECK(vsgw_parse_batch(buf, (size_t)n, &h, g, 8) == -1);       /* bad magic */
}

static void test_index(void)
{
    vsgw_index ix;
    vsgw_index_build(&ix, &vsgw_default_catalogue);
    for (int m = 0; m < vsgw_default_catalogue.message_count; ++m)
        CHECK(vsgw_index_find(&ix, vsgw_default_catalogue.messages[m].can_id) == m);
    CHECK(vsgw_index_find(&ix, 0x7FF) == -1);
}

static void test_hist(void)
{
    vsgw_hist h; vsgw_hist_reset(&h);
    for (uint32_t i = 1; i <= 1000; ++i) vsgw_hist_add(&h, i, 900);
    CHECK(h.count == 1000 && h.missed == 100 && h.max_us == 1000);
    CHECK(vsgw_hist_percentile(&h, 50) == 512);
    CHECK(vsgw_hist_percentile(&h, 100) == 1000);

    /* overflow bucket (>= 2^22 us) must report the real maximum */
    vsgw_hist o; vsgw_hist_reset(&o);
    vsgw_hist_add(&o, 10, 0);
    vsgw_hist_add(&o, 20000000u, 0);
    CHECK(vsgw_hist_percentile(&o, 100) == 20000000u);
    CHECK(o.bucket[VSGW_HIST_BUCKETS - 1] == 1);

    /* merge keeps every field */
    vsgw_hist a, b; vsgw_hist_reset(&a); vsgw_hist_reset(&b);
    vsgw_hist_add(&a, 5, 4); vsgw_hist_add(&b, 300, 100); b.dropped = 2;
    vsgw_hist_merge(&a, &b);
    CHECK(a.count == 2 && a.missed == 2 && a.dropped == 2 && a.max_us == 300 && a.sum_us == 305);
}

/* Malformed and hostile datagrams must be rejected without touching memory
 * outside the buffer. A simple xorshift drives the mutations. */
static void test_parse_robust(void)
{
    vsgw_can_frame f[VSGW_MAX_BATCH], g[VSGW_MAX_BATCH];
    memset(f, 0, sizeof f);
    uint8_t buf[VSGW_BATCH_HDR_SIZE + VSGW_MAX_BATCH * VSGW_FRAME_WIRE_SIZE];
    int n = vsgw_build_batch(buf, sizeof buf, 1, 0, f, VSGW_MAX_BATCH);
    CHECK(n == (int)sizeof buf);
    CHECK(vsgw_build_batch(buf, sizeof buf - 1, 1, 0, f, VSGW_MAX_BATCH) == -1);
    CHECK(vsgw_build_batch(buf, sizeof buf, 1, 0, f, VSGW_MAX_BATCH + 1) == -1);

    /* count field larger than the maximum */
    uint8_t big[sizeof buf];
    memcpy(big, buf, sizeof buf);
    big[4] = (uint8_t)(VSGW_MAX_BATCH + 1);
    CHECK(vsgw_parse_batch(big, sizeof big, NULL, g, VSGW_MAX_BATCH) == -1);

    /* max_out smaller than count: only max_out frames are written */
    g[2].can_id = 0xDEADu;
    CHECK(vsgw_parse_batch(buf, sizeof buf, NULL, g, 2) == 2);
    CHECK(g[2].can_id == 0xDEADu);

    /* oversized dlc is clamped to 8 */
    buf[VSGW_BATCH_HDR_SIZE + 4] = 200;
    CHECK(vsgw_parse_batch(buf, sizeof buf, NULL, g, VSGW_MAX_BATCH) == VSGW_MAX_BATCH);
    CHECK(g[0].dlc == 8);

    uint64_t x = 0x9E3779B97F4A7C15ull;
    for (int round = 0; round < 20000; ++round) {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        size_t len = (size_t)(x % sizeof buf);
        uint8_t m[sizeof buf];
        memcpy(m, buf, sizeof buf);
        m[(x >> 16) % sizeof buf] ^= (uint8_t)(x >> 40);
        int k = vsgw_parse_batch(m, len, NULL, g, VSGW_MAX_BATCH);
        CHECK(k >= -1 && k <= VSGW_MAX_BATCH);
        if (k > 0) CHECK(len >= VSGW_BATCH_HDR_SIZE + (size_t)k * VSGW_FRAME_WIRE_SIZE);
    }
}

int main(void)
{
    test_roundtrip_signals();
    test_signed_and_clamp();
    test_batch();
    test_index();
    test_hist();
    test_parse_robust();
    printf(g_fail ? "%d check(s) failed\n" : "all tests passed\n", g_fail);
    return g_fail ? 1 : 0;
}
