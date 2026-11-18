/* Cross-language check: frames encoded by the Python host simulator must
 * decode to the same physical values with the C code used on the QNX
 * target, and re-encoding those values in C must give the same bytes.
 *
 * Vectors come from tools/make_vectors.py (tests/vectors/frames.txt).
 *   cc -std=c99 -I../common test_vectors.c ../common/vsgw_proto.c ../common/catalogue_gen.c -lm
 *   ./a.out vectors/frames.txt
 */
#define _CRT_SECURE_NO_WARNINGS
#include "vsgw_proto.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "vectors/frames.txt";
    FILE *fp = fopen(path, "r");
    if (fp == NULL) { printf("cannot open %s\n", path); return 2; }

    const vsgw_catalogue *cat = &vsgw_default_catalogue;
    vsgw_index ix;
    vsgw_index_build(&ix, cat);

    char line[1024];
    int lineno = 0, frames = 0, values = 0, fail = 0;
    while (fgets(line, sizeof line, fp)) {
        ++lineno;
        if (line[0] == '#' || line[0] == '\n') continue;
        char *p = line, *end;
        unsigned long can_id = strtoul(p, &end, 16);
        if (end == p) { printf("line %d: bad id\n", lineno); fail++; continue; }
        p = end;
        while (*p == ' ') ++p;
        uint8_t data[8];
        for (int i = 0; i < 8; ++i) {
            int hi = hexval(p[2 * i]), lo = hexval(p[2 * i + 1]);
            if (hi < 0 || lo < 0) { printf("line %d: bad data\n", lineno); fail++; goto next; }
            data[i] = (uint8_t)(hi << 4 | lo);
        }
        p += 16;
        long nsig = strtol(p, &end, 10);
        p = end;

        int m = vsgw_index_find(&ix, (uint32_t)can_id);
        if (m < 0) { printf("line %d: id %lx not in catalogue\n", lineno, can_id); fail++; continue; }
        const vsgw_message_def *md = &cat->messages[m];
        if (nsig != md->signal_count) {
            printf("line %d: %s has %d signals, vector has %ld\n", lineno, md->name, md->signal_count, nsig);
            fail++;
            continue;
        }

        uint8_t again[8] = {0};
        for (int k = 0; k < md->signal_count; ++k) {
            const vsgw_signal_def *sd = &cat->signals[md->first_signal + k];
            double want = strtod(p, &end);
            if (end == p) { printf("line %d: missing value %d\n", lineno, k); fail++; goto next; }
            p = end;
            double got = vsgw_scale(sd, vsgw_extract_raw(data, sd));
            if (fabs(got - want) > 1e-9 * (fabs(want) > 1.0 ? fabs(want) : 1.0)) {
                printf("line %d: %s.%s decoded %.17g, python %.17g\n", lineno, md->name, sd->name, got, want);
                fail++;
            }
            vsgw_insert_phys(again, sd, want);
            ++values;
        }
        if (memcmp(again, data, 8) != 0) {
            printf("line %d: %s re-encoded bytes differ\n", lineno, md->name);
            fail++;
        }
        ++frames;
    next:;
    }
    fclose(fp);
    if (frames == 0) { printf("no vectors read from %s\n", path); return 2; }
    printf(fail ? "%d failure(s) in %d frames\n" : "vectors ok: %d frames, %d values\n",
           fail ? fail : frames, fail ? frames : values);
    return fail ? 1 : 0;
}
