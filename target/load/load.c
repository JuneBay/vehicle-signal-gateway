/*
 * vsgw-load - CPU and memory load generator used to stress the gateway.
 *
 *   vsgw-load -t <threads> -p <priority> -k int|float|mem|mix [-d seconds]
 *
 * Every thread runs at the given priority (SCHED_RR) until SIGTERM, or until
 * -d seconds have passed.
 */
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;
static volatile uint64_t     g_sink = 0;
static int g_prio = 10;
static int g_kind = 3;   /* 0 int, 1 float, 2 mem, 3 mix */

static void on_term(int sig) { (void)sig; g_stop = 1; }

static void burn_int(void)
{
    uint64_t x = 0x9E3779B97F4A7C15ull, acc = 0;
    for (int i = 0; i < 200000; ++i) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; acc += x * 0x2545F4914F6CDD1Dull; }
    g_sink += acc;
}

static void burn_float(void)
{
    double a = 1.000001, b = 0.999999, c = 0.0;
    for (int i = 0; i < 200000; ++i) { c = c * b + a; a = a * 1.0000001 - 1e-9; }
    g_sink += (uint64_t)c;
}

static void burn_mem(uint8_t *src, uint8_t *dst, size_t n)
{
    memcpy(dst, src, n);
    src[g_sink % n] ^= dst[(g_sink * 7919u) % n];
    g_sink += dst[n / 2];
}

static void *worker(void *arg)
{
    long id = (long)arg;
    struct sched_param sp;
    memset(&sp, 0, sizeof sp);
    sp.sched_priority = g_prio;
    pthread_setschedparam(pthread_self(), SCHED_RR, &sp);

    const size_t n = 16u << 20;   /* 16 MiB per buffer */
    uint8_t *src = NULL, *dst = NULL;
    if (g_kind == 2 || g_kind == 3) {
        src = malloc(n); dst = malloc(n);
        if (!src || !dst) { free(src); free(dst); return NULL; }
        memset(src, (int)id, n);
    }
    unsigned round = 0;
    while (!g_stop) {
        int k = g_kind == 3 ? (int)(round++ % 3) : g_kind;
        if (k == 0) burn_int();
        else if (k == 1) burn_float();
        else burn_mem(src, dst, n);
    }
    free(src); free(dst);
    return NULL;
}

int main(int argc, char **argv)
{
    int threads = 1, opt, max_seconds = 0;
    while ((opt = getopt(argc, argv, "t:p:k:d:")) != -1) {
        if (opt == 't') threads = atoi(optarg);
        else if (opt == 'd') max_seconds = atoi(optarg);
        else if (opt == 'p') g_prio = atoi(optarg);
        else if (opt == 'k') {
            g_kind = strcmp(optarg, "int") == 0 ? 0 : strcmp(optarg, "float") == 0 ? 1
                   : strcmp(optarg, "mem") == 0 ? 2 : 3;
        }
    }
    if (threads < 1) threads = 1;
    if (threads > 64) threads = 64;
    signal(SIGTERM, on_term);
    signal(SIGALRM, on_term);   /* -d: stop by itself even if nobody asks */
    if (max_seconds > 0) alarm((unsigned)max_seconds);
    signal(SIGINT, on_term);
    pthread_t th[64];
    int started = 0;
    for (long i = 0; i < threads; ++i) {
        int rc = pthread_create(&th[started], NULL, worker, (void *)i);
        if (rc != 0) { fprintf(stderr, "vsgw-load: pthread_create: %s\n", strerror(rc)); break; }
        ++started;
    }
    for (int i = 0; i < started; ++i) pthread_join(th[i], NULL);
    return started > 0 ? 0 : 1;
}
