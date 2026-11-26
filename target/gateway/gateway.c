/*
 * vsgw-gateway - priority-aware vehicle signal gateway for QNX 8.0.
 *
 *   UDP frames --> ingest thread --> per-subscriber queues --> pulses
 *                                     |
 *                     /dev/vsgw/sub   (resource manager: subscribe/read/report)
 *                     /dev/vsgw/stats (resource manager: plain-text stats)
 *                     /dev/vsgw/status (resource manager: deadline status, no figures)
 *
 * QNX features used:
 *   - resource manager framework (iofunc/dispatch) for /dev/vsgw/sub and stats
 *   - registered pulse events + MsgDeliverEvent() for "data ready"
 *   - message-passing priority inheritance: a subscriber's read() is served
 *     by a gateway thread running at that subscriber's priority
 *   - priority-inheriting mutexes protecting the queues
 *   - ClockCycles() timestamps for end-to-end latency
 *   - SCHED_FIFO priorities per criticality class
 */
/* The resource manager handlers take the standard iofunc OCB. These must be
 * defined before any QNX header pulls in <sys/resmgr.h>, otherwise
 * RESMGR_OCB_T defaults to void. */
struct _iofunc_ocb;
#define RESMGR_OCB_T struct _iofunc_ocb
#define IOFUNC_OCB_T struct _iofunc_ocb

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/wait.h>

#include <sys/dispatch.h>
#include <sys/iofunc.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>

#include "vsgw_proto.h"
#include "vsgw_qnx.h"

#define MAX_SUBS      16
#define QUEUE_LEN     2048       /* samples per subscriber, power of two */
#define DISPATCH_THREADS 4
#define INGEST_PRIORITY  62
/* Harness threads and the load generator. io-sock, the QNX network stack,
 * runs at priority 21 on the QNX 8.0 QEMU image. Anything above it starves
 * the network, including the commands that would stop the load, so the load
 * always stays below 21 and the harness threads stay above the load. */
#define LOAD_PRIORITY      15   /* priority mode: above COMFORT, below io-sock */
#define CONTROL_PRIORITY   50   /* commands must get through under load */
#define TELEMETRY_PRIORITY 25   /* above any load, below CONTROL */
#define LOAD_MAX_SECONDS   "300"/* load generator stops itself after this */

extern char **environ;

/* ------------------------------------------------------------------ */
/* Subscriber table                                                    */
/* ------------------------------------------------------------------ */
typedef struct subscriber {
    int              in_use;
    iofunc_ocb_t    *ocb;          /* identifies the open() of /dev/vsgw/sub */
    int              rcvid;        /* for MsgDeliverEvent */
    pid_t            pid;
    struct sigevent  event;        /* registered by client */
    uint32_t         class_mask;
    uint8_t          cls;          /* highest-criticality class subscribed */
    char             name[VSGW_NAME_MAX];
    int              pending;      /* a pulse is in flight, not yet read */
    uint32_t         head, tail;   /* ring indices */
    uint64_t         dropped;
    vsgw_sample      q[QUEUE_LEN];
    vsgw_hist        total;        /* cumulative, from REPORT */
    vsgw_hist        window;       /* last REPORT window */
    vsgw_hist        since_tx;     /* REPORT windows merged since last telemetry */
    uint32_t         reports;      /* REPORT messages received */
    uint64_t         last_report;  /* ClockCycles() at the last REPORT */
    uint32_t         work_us;
} subscriber;

static subscriber       g_subs[MAX_SUBS];
static pthread_mutex_t  g_lock;           /* priority-inheriting */

static const vsgw_catalogue *g_cat = &vsgw_default_catalogue;
static vsgw_index        g_index;

static volatile int      g_mode = VSGW_MODE_PRIORITY;
static volatile uint32_t g_generation = 1;
static uint64_t          g_cps;           /* ClockCycles per second */

/* counters */
static uint64_t g_rx_datagrams, g_rx_frames, g_rx_bad, g_rx_unknown, g_seq;

/* host address for telemetry, learned from the frame sender */
static struct sockaddr_in g_host;
static int                g_host_known;

/* load generator child */
/* g_load_lock guards g_load_pid and g_load_desc: the control thread starts
 * and stops the load, the telemetry thread reaps it when it exits by itself. */
static pthread_mutex_t g_load_lock;   /* priority-inheriting, set up in main() */
static pid_t g_load_pid = -1;
static char  g_load_desc[64] = "off";
static char  g_self_dir[256] = ".";

static iofunc_attr_t g_attr_sub, g_attr_stats, g_attr_status;

static void logf_(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "vsgw-gateway: ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

static int class_priority(int cls)
{
    return g_mode == VSGW_MODE_FLAT ? VSGW_FLAT_PRIORITY : g_cat->classes[cls].priority;
}

static void set_self_priority(int prio, int policy)
{
    struct sched_param sp;
    memset(&sp, 0, sizeof sp);
    sp.sched_priority = prio;
    int rc = pthread_setschedparam(pthread_self(), policy, &sp);
    if (rc != 0) logf_("pthread_setschedparam(%d): %s", prio, strerror(rc));
}

static void fill_policy(vsgw_policy *p, const subscriber *s)
{
    p->mode        = g_mode;
    p->priority    = class_priority(s->cls);
    p->deadline_us = g_cat->classes[s->cls].deadline_us;
    p->generation  = g_generation;
}

static subscriber *find_sub(iofunc_ocb_t *ocb)
{
    for (int i = 0; i < MAX_SUBS; ++i)
        if (g_subs[i].in_use && g_subs[i].ocb == ocb) return &g_subs[i];
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Ingest                                                              */
/* ------------------------------------------------------------------ */
static void enqueue(subscriber *s, const vsgw_sample *smp)
{
    uint32_t next = (s->head + 1) & (QUEUE_LEN - 1);
    if (next == s->tail) {                 /* full: drop oldest */
        s->tail = (s->tail + 1) & (QUEUE_LEN - 1);
        s->dropped++;
    }
    s->q[s->head] = *smp;
    s->head = next;
}

/* Deliver one decoded frame to every interested subscriber. */
static void fan_out(const vsgw_can_frame *f, uint64_t cycles)
{
    int m = vsgw_index_find(&g_index, f->can_id);
    if (m < 0) { g_rx_unknown++; return; }
    const vsgw_message_def *md = &g_cat->messages[m];
    uint32_t bit = 1u << md->cls;

    for (int k = 0; k < md->signal_count; ++k) {
        const vsgw_signal_def *sd = &g_cat->signals[md->first_signal + k];
        vsgw_sample smp;
        smp.ingest_cycles = cycles;
        smp.seq           = (uint32_t)++g_seq;
        smp.signal_index  = (uint16_t)(md->first_signal + k);
        smp.cls           = md->cls;
        smp.reserved      = 0;
        smp.value         = vsgw_scale(sd, vsgw_extract_raw(f->data, sd));
        for (int i = 0; i < MAX_SUBS; ++i) {
            subscriber *s = &g_subs[i];
            if (s->in_use && (s->class_mask & bit)) enqueue(s, &smp);
        }
    }
}

static void notify_ready(void)
{
    for (int i = 0; i < MAX_SUBS; ++i) {
        subscriber *s = &g_subs[i];
        if (!s->in_use || s->pending || s->head == s->tail) continue;
        s->pending = 1;
        if (MsgDeliverEvent(s->rcvid, &s->event) == -1) {
            logf_("MsgDeliverEvent to %s failed: %s", s->name, strerror(errno));
            s->pending = 0;
        }
    }
}

static void *ingest_thread(void *arg)
{
    (void)arg;
    pthread_setname_np(pthread_self(), "ingest");
    set_self_priority(g_mode == VSGW_MODE_FLAT ? VSGW_FLAT_PRIORITY : INGEST_PRIORITY,
                      g_mode == VSGW_MODE_FLAT ? SCHED_RR : SCHED_FIFO);
    uint32_t gen = g_generation;

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) { logf_("socket: %s", strerror(errno)); exit(1); }
    int rcvbuf = 1 << 20;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(VSGW_UDP_PORT_FRAMES);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0) { logf_("bind: %s", strerror(errno)); exit(1); }
    logf_("listening for frames on udp/%d", VSGW_UDP_PORT_FRAMES);

    uint8_t buf[VSGW_BATCH_HDR_SIZE + VSGW_MAX_BATCH * VSGW_FRAME_WIRE_SIZE];
    vsgw_can_frame frames[VSGW_MAX_BATCH];
    for (;;) {
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        ssize_t n = recvfrom(fd, buf, sizeof buf, 0, (struct sockaddr *)&from, &fl);
        uint64_t now = ClockCycles();
        if (n < 0) { if (errno == EINTR) continue; logf_("recvfrom: %s", strerror(errno)); continue; }

        if (gen != g_generation) {         /* policy changed: re-prioritise */
            gen = g_generation;
            set_self_priority(g_mode == VSGW_MODE_FLAT ? VSGW_FLAT_PRIORITY : INGEST_PRIORITY,
                              g_mode == VSGW_MODE_FLAT ? SCHED_RR : SCHED_FIFO);
        }

        vsgw_batch_hdr hdr;
        int count = vsgw_parse_batch(buf, (size_t)n, &hdr, frames, VSGW_MAX_BATCH);
        if (count < 0) { g_rx_bad++; continue; }

        pthread_mutex_lock(&g_lock);
        g_rx_datagrams++;
        g_rx_frames += (uint64_t)count;
        if (!g_host_known || g_host.sin_addr.s_addr != from.sin_addr.s_addr) {
            g_host = from;
            g_host.sin_port = htons(VSGW_UDP_PORT_STATS);
            g_host_known = 1;
        }
        /* Criticality-ordered dispatch: in priority mode, safety frames in a
         * batch are fanned out before control, control before comfort. In
         * flat mode frames are handled in arrival order. */
        if (g_mode == VSGW_MODE_PRIORITY) {
            for (int cls = 0; cls < VSGW_CLASS_COUNT; ++cls) {
                for (int i = 0; i < count; ++i) {
                    int m = vsgw_index_find(&g_index, frames[i].can_id);
                    if (m >= 0 && g_cat->messages[m].cls == cls) fan_out(&frames[i], now);
                    else if (m < 0 && cls == 0) g_rx_unknown++;
                }
            }
        } else {
            for (int i = 0; i < count; ++i) fan_out(&frames[i], now);
        }
        notify_ready();
        pthread_mutex_unlock(&g_lock);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Load generator control                                              */
/* ------------------------------------------------------------------ */
/* Ends a load generator child and waits for it so no zombie is left. Called
 * without g_load_lock held, so telemetry and status reads are not held up
 * while it waits. The load threads stop on SIGTERM; SIGKILL follows if they
 * have not stopped within about two seconds. */
static void end_child(pid_t pid)
{
    if (pid <= 0) return;
    kill(pid, SIGTERM);
    for (int waited = 0; waitpid(pid, NULL, WNOHANG) == 0; ++waited) {
        if (waited >= 40) {
            kill(pid, SIGKILL);
            waitpid(pid, NULL, 0);
            break;
        }
        struct timespec d = { 0, 50 * 1000 * 1000 };
        nanosleep(&d, NULL);
    }
}

/* Takes the running child out of the shared state (so load_reap() leaves
 * it alone) and returns its pid. */
static pid_t load_detach(void)
{
    pthread_mutex_lock(&g_load_lock);
    pid_t pid = g_load_pid;
    g_load_pid = -1;
    snprintf(g_load_desc, sizeof g_load_desc, "off");
    pthread_mutex_unlock(&g_load_lock);
    return pid;
}

static void load_stop(void)
{
    end_child(load_detach());
}

/* The load generator stops itself after LOAD_MAX_SECONDS. Collect it and
 * show the load as off. Called from the telemetry thread. */
static void load_reap(void)
{
    pthread_mutex_lock(&g_load_lock);
    if (g_load_pid > 0 && waitpid(g_load_pid, NULL, WNOHANG) == g_load_pid) {
        logf_("load ended by itself (pid %d)", (int)g_load_pid);
        g_load_pid = -1;
        snprintf(g_load_desc, sizeof g_load_desc, "off");
    }
    pthread_mutex_unlock(&g_load_lock);
}

/* threads, kind = int|float|mem|mix. Priority follows the mode: in priority
 * mode the load runs above COMFORT and below CONTROL (and below io-sock); in
 * flat mode it competes with the gateway and subscribers at the flat
 * priority. The load generator exits by itself after LOAD_MAX_SECONDS. */
static void load_start(int threads, const char *kind)
{
    end_child(load_detach());
    int prio = g_mode == VSGW_MODE_FLAT ? VSGW_FLAT_PRIORITY : LOAD_PRIORITY;
    char path[300], t[16], p[16];
    snprintf(path, sizeof path, "%s/vsgw-load", g_self_dir);
    snprintf(t, sizeof t, "%d", threads);
    snprintf(p, sizeof p, "%d", prio);
    char *argv[] = { path, "-t", t, "-p", p, "-k", (char *)kind, "-d", LOAD_MAX_SECONDS, NULL };
    pid_t pid;
    int rc = posix_spawn(&pid, path, NULL, NULL, argv, environ);
    if (rc != 0) { logf_("spawn %s: %s", path, strerror(rc)); return; }
    pthread_mutex_lock(&g_load_lock);
    g_load_pid = pid;
    snprintf(g_load_desc, sizeof g_load_desc, "%s x%d @%d", kind, threads, prio);
    pthread_mutex_unlock(&g_load_lock);
    logf_("load started: %s x%d @%d (pid %d)", kind, threads, prio, (int)pid);
}

static void set_mode(int mode)
{
    if (mode == g_mode) return;
    char kind[16] = "mix";
    int threads = 0;
    pthread_mutex_lock(&g_load_lock);
    int had_load = g_load_pid > 0;
    if (had_load) sscanf(g_load_desc, "%15s x%d", kind, &threads);
    pthread_mutex_unlock(&g_load_lock);
    g_mode = mode;
    g_generation++;
    logf_("mode -> %s (generation %u)", mode == VSGW_MODE_FLAT ? "flat" : "priority", g_generation);
    if (had_load) load_start(threads, kind);
}

static void kill_subscriber(const char *name)
{
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_SUBS; ++i) {
        if (g_subs[i].in_use && strcmp(g_subs[i].name, name) == 0) {
            logf_("killing subscriber %s (pid %d)", name, (int)g_subs[i].pid);
            kill(g_subs[i].pid, SIGKILL);
        }
    }
    pthread_mutex_unlock(&g_lock);
}

/* Text commands on udp/VSGW_UDP_PORT_CTRL:
 *   mode priority | mode flat
 *   load <threads> <int|float|mem|mix> | load off
 *   kill <subscriber-name>
 *   reset                      (clear statistics)
 */
static void *control_thread(void *arg)
{
    (void)arg;
    pthread_setname_np(pthread_self(), "control");
    set_self_priority(CONTROL_PRIORITY, SCHED_FIFO);
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(VSGW_UDP_PORT_CTRL);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof a) < 0) {
        logf_("control socket: %s", strerror(errno));
        return NULL;
    }
    char buf[128];
    for (;;) {
        ssize_t n = recv(fd, buf, sizeof buf - 1, 0);
        if (n <= 0) continue;
        buf[n] = 0;
        char cmd[16] = "", a1[32] = "", a2[32] = "";
        sscanf(buf, "%15s %31s %31s", cmd, a1, a2);
        if (strcmp(cmd, "mode") == 0) {
            set_mode(strcmp(a1, "flat") == 0 ? VSGW_MODE_FLAT : VSGW_MODE_PRIORITY);
        } else if (strcmp(cmd, "load") == 0) {
            if (strcmp(a1, "off") == 0) load_stop();
            else load_start(atoi(a1) > 0 ? atoi(a1) : 1, a2[0] ? a2 : "mix");
        } else if (strcmp(cmd, "kill") == 0) {
            kill_subscriber(a1);
        } else if (strcmp(cmd, "reset") == 0) {
            pthread_mutex_lock(&g_lock);
            for (int i = 0; i < MAX_SUBS; ++i) {
                vsgw_hist_reset(&g_subs[i].total);
                vsgw_hist_reset(&g_subs[i].window);
                vsgw_hist_reset(&g_subs[i].since_tx);
                g_subs[i].dropped = 0;
            }
            g_rx_datagrams = g_rx_frames = g_rx_bad = g_rx_unknown = 0;
            pthread_mutex_unlock(&g_lock);
        } else {
            logf_("unknown command: %s", buf);
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Stats (text) and telemetry (JSON over UDP)                          */
/* ------------------------------------------------------------------ */
static void load_desc_copy(char *dst, size_t cap)
{
    pthread_mutex_lock(&g_load_lock);
    snprintf(dst, cap, "%s", g_load_desc);
    pthread_mutex_unlock(&g_load_lock);
}

static int format_stats(char *out, size_t cap)
{
    int n = 0;
    char load_desc[sizeof g_load_desc];
    load_desc_copy(load_desc, sizeof load_desc);
    pthread_mutex_lock(&g_lock);
    n += snprintf(out + n, cap - (size_t)n,
                  "mode %s  load %s  rx_frames %llu  bad %llu  unknown %llu\n"
                  "%-16s %-8s %4s %10s %8s %8s %8s %8s %8s\n",
                  g_mode == VSGW_MODE_FLAT ? "flat" : "priority", load_desc,
                  (unsigned long long)g_rx_frames, (unsigned long long)g_rx_bad,
                  (unsigned long long)g_rx_unknown,
                  "subscriber", "class", "prio", "samples", "missed", "dropped", "p50us", "p99us", "maxus");
    for (int i = 0; i < MAX_SUBS && (size_t)n < cap; ++i) {
        subscriber *s = &g_subs[i];
        if (!s->in_use) continue;
        n += snprintf(out + n, cap - (size_t)n, "%-16s %-8s %4d %10llu %8llu %8llu %8u %8u %8u\n",
                      s->name, g_cat->classes[s->cls].name, class_priority(s->cls),
                      (unsigned long long)s->total.count, (unsigned long long)s->total.missed,
                      (unsigned long long)s->dropped,
                      vsgw_hist_percentile(&s->total, 50), vsgw_hist_percentile(&s->total, 99),
                      s->total.max_us);
    }
    pthread_mutex_unlock(&g_lock);
    return n < (int)cap ? n : (int)cap - 1;
}

/* Deadline status for people, without any figures: per subscriber, how the
 * last 250 ms report window went. "a few signals late" means fewer than one
 * in ten samples missed its deadline; the host dashboard's public view uses
 * the same levels. A subscriber that has not reported for a second (for
 * example one starved of CPU) shows as "not reporting" rather than keeping
 * its last answer. */
static const char *window_status(const subscriber *s, uint64_t now)
{
    if (s->reports == 0 || now - s->last_report > g_cps) return "not reporting";
    if (s->window.count == 0) return "no samples";
    if (s->window.missed == 0) return "deadlines met";
    return s->window.missed * 10 < s->window.count ? "a few signals late" : "deadlines missed";
}

static int format_status(char *out, size_t cap)
{
    int n = 0;
    uint64_t now = ClockCycles();
    char load_desc[sizeof g_load_desc];
    load_desc_copy(load_desc, sizeof load_desc);
    pthread_mutex_lock(&g_lock);
    n += snprintf(out + n, cap - (size_t)n, "mode %s  load %s\n%-16s %-8s %4s  %s\n",
                  g_mode == VSGW_MODE_FLAT ? "flat" : "priority", load_desc,
                  "subscriber", "class", "prio", "last window");
    for (int k = 0; k < VSGW_CLASS_COUNT * MAX_SUBS && (size_t)n < cap; ++k) {
        const subscriber *s = &g_subs[k % MAX_SUBS];     /* by class, then slot */
        if (!s->in_use || s->cls != k / MAX_SUBS) continue;
        n += snprintf(out + n, cap - (size_t)n, "%-16s %-8s %4d  %s\n",
                      s->name, g_cat->classes[s->cls].name, class_priority(s->cls),
                      window_status(s, now));
    }
    pthread_mutex_unlock(&g_lock);
    return n < (int)cap ? n : (int)cap - 1;
}

/* The w_* fields and buckets cover every REPORT window received since the
 * previous telemetry packet (since_tx), which is then cleared. Subscriber
 * reports and telemetry both run every 250 ms but are not synchronised, so
 * sending only the latest window would count some windows twice and skip
 * others. w_reports lets the host see how many windows were merged. */
/* Appends to out; on truncation the packet is dropped (returns -1). */
#define TEL_APPEND(...) do {                                              \
        int k_ = snprintf(out + n, cap - (size_t)n, __VA_ARGS__);         \
        if (k_ < 0 || (size_t)k_ >= cap - (size_t)n) { n = -1; goto done; } \
        n += k_;                                                          \
    } while (0)

static int format_telemetry(char *out, size_t cap)
{
    int n = 0;
    struct timespec ts;
    char load_desc[sizeof g_load_desc];
    clock_gettime(CLOCK_MONOTONIC, &ts);
    load_desc_copy(load_desc, sizeof load_desc);
    pthread_mutex_lock(&g_lock);
    TEL_APPEND("{\"t\":%.3f,\"mode\":\"%s\",\"load\":\"%s\",\"rx_frames\":%llu,\"bad\":%llu,\"subs\":[",
               ts.tv_sec + ts.tv_nsec / 1e9, g_mode == VSGW_MODE_FLAT ? "flat" : "priority",
               load_desc, (unsigned long long)g_rx_frames, (unsigned long long)g_rx_bad);
    int first = 1;
    for (int i = 0; i < MAX_SUBS; ++i) {
        subscriber *s = &g_subs[i];
        if (!s->in_use) continue;
        TEL_APPEND("%s{\"name\":\"%s\",\"cls\":\"%s\",\"prio\":%d,\"deadline_us\":%u,"
                   "\"count\":%llu,\"missed\":%llu,\"dropped\":%llu,\"max_us\":%u,"
                   "\"w_reports\":%u,\"w_count\":%llu,\"w_missed\":%llu,\"w_p50\":%u,\"w_p99\":%u,"
                   "\"w_max\":%u,\"buckets\":[",
                   first ? "" : ",", s->name, g_cat->classes[s->cls].name, class_priority(s->cls),
                   g_cat->classes[s->cls].deadline_us,
                   (unsigned long long)s->total.count, (unsigned long long)s->total.missed,
                   (unsigned long long)s->dropped, s->total.max_us, s->reports,
                   (unsigned long long)s->since_tx.count, (unsigned long long)s->since_tx.missed,
                   vsgw_hist_percentile(&s->since_tx, 50), vsgw_hist_percentile(&s->since_tx, 99),
                   s->since_tx.max_us);
        for (int b = 0; b < VSGW_HIST_BUCKETS; ++b)
            TEL_APPEND("%s%u", b ? "," : "", s->since_tx.bucket[b]);
        TEL_APPEND("]}");
        vsgw_hist_reset(&s->since_tx);
        first = 0;
    }
    TEL_APPEND("]}");
done:
    pthread_mutex_unlock(&g_lock);
    return n;
}
#undef TEL_APPEND

static void *telemetry_thread(void *arg)
{
    (void)arg;
    pthread_setname_np(pthread_self(), "telemetry");
    set_self_priority(TELEMETRY_PRIORITY, SCHED_FIFO);
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    static char buf[8192];
    for (;;) {
        struct timespec d = { 0, 250 * 1000 * 1000 };
        nanosleep(&d, NULL);
        load_reap();
        if (!g_host_known || fd < 0) continue;
        int n = format_telemetry(buf, sizeof buf);
        if (n > 0) sendto(fd, buf, (size_t)n, 0, (struct sockaddr *)&g_host, sizeof g_host);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Resource manager handlers                                           */
/* ------------------------------------------------------------------ */
static resmgr_connect_funcs_t g_connect_funcs;
static resmgr_io_funcs_t      g_io_funcs;

static int io_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (status != EOK) return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;

    size_t want = msg->i.nbytes;

    if (ocb->attr == &g_attr_stats || ocb->attr == &g_attr_status) {
        static __thread char text[4096];
        int len = ocb->attr == &g_attr_stats ? format_stats(text, sizeof text)
                                             : format_status(text, sizeof text);
        off_t off = ocb->offset;
        size_t avail = off < len ? (size_t)(len - off) : 0;
        size_t n = avail < want ? avail : want;
        ocb->offset += (off_t)n;
        _IO_SET_READ_NBYTES(ctp, n);
        if (n == 0) return _RESMGR_NPARTS(0);
        MsgReply(ctp->rcvid, (long)n, text + off, n);
        return _RESMGR_NOREPLY;
    }

    /* /dev/vsgw/sub: drain as many whole samples as fit. This handler runs
     * at the reading subscriber's priority (message-passing priority
     * inheritance), so a safety subscriber's read is served at its own
     * priority. */
    static __thread vsgw_sample out[256];
    size_t max = want / sizeof(vsgw_sample);
    if (max > 256) max = 256;
    size_t n = 0;
    pthread_mutex_lock(&g_lock);
    subscriber *s = find_sub(ocb);
    if (s == NULL) { pthread_mutex_unlock(&g_lock); return EBADF; }
    while (n < max && s->tail != s->head) {
        out[n++] = s->q[s->tail];
        s->tail = (s->tail + 1) & (QUEUE_LEN - 1);
    }
    if (s->tail == s->head) s->pending = 0;   /* next frame re-arms the pulse */
    pthread_mutex_unlock(&g_lock);

    size_t bytes = n * sizeof(vsgw_sample);
    _IO_SET_READ_NBYTES(ctp, bytes);
    if (bytes == 0) return _RESMGR_NPARTS(0);
    MsgReply(ctp->rcvid, (long)bytes, out, bytes);
    return _RESMGR_NOREPLY;
}

static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_devctl_default(ctp, msg, ocb);
    if (status != _RESMGR_DEFAULT) return status;
    if (ocb->attr != &g_attr_sub) return ENOTTY;

    void *data = _DEVCTL_DATA(msg->i);
    size_t nbytes = 0;

    switch (msg->i.dcmd) {
    case DCMD_VSGW_SUBSCRIBE: {
        if (msg->i.nbytes < sizeof(vsgw_sub_msg)) return EINVAL;
        vsgw_sub_msg *m = data;
        pthread_mutex_lock(&g_lock);
        subscriber *s = find_sub(ocb);
        if (s == NULL) {
            for (int i = 0; i < MAX_SUBS; ++i) if (!g_subs[i].in_use) { s = &g_subs[i]; break; }
        }
        if (s == NULL) { pthread_mutex_unlock(&g_lock); return EAGAIN; }
        memset(s, 0, sizeof *s);
        s->in_use     = 1;
        s->ocb        = ocb;
        s->rcvid      = ctp->rcvid;
        s->pid        = ctp->info.pid;
        s->event      = m->in.event;
        s->class_mask = m->in.class_mask & ((1u << VSGW_CLASS_COUNT) - 1);
        s->cls        = VSGW_CLASS_COMFORT;
        for (int c = 0; c < VSGW_CLASS_COUNT; ++c) if (s->class_mask & (1u << c)) { s->cls = (uint8_t)c; break; }
        memcpy(s->name, m->in.name, VSGW_NAME_MAX);
        s->name[VSGW_NAME_MAX - 1] = 0;
        fill_policy(&m->out, s);
        pthread_mutex_unlock(&g_lock);
        logf_("subscriber %s (pid %d) class %s prio %d", s->name, (int)s->pid,
              g_cat->classes[s->cls].name, m->out.priority);
        nbytes = sizeof(vsgw_policy);
        break;
    }
    case DCMD_VSGW_REPORT: {
        if (msg->i.nbytes < sizeof(vsgw_report_msg)) return EINVAL;
        vsgw_report_msg *m = data;
        pthread_mutex_lock(&g_lock);
        subscriber *s = find_sub(ocb);
        if (s == NULL) { pthread_mutex_unlock(&g_lock); return EBADF; }
        s->window  = m->in.window;
        s->work_us = m->in.work_us;
        s->reports++;
        s->last_report = ClockCycles();
        vsgw_hist_merge(&s->total, &m->in.window);
        vsgw_hist_merge(&s->since_tx, &m->in.window);
        fill_policy(&m->out, s);
        pthread_mutex_unlock(&g_lock);
        nbytes = sizeof(vsgw_policy);
        break;
    }
    case DCMD_VSGW_REARM: {
        if (msg->i.nbytes < sizeof(vsgw_rearm_msg)) return EINVAL;
        vsgw_rearm_msg *m = data;
        pthread_mutex_lock(&g_lock);
        subscriber *s = find_sub(ocb);
        if (s == NULL) { pthread_mutex_unlock(&g_lock); return EBADF; }
        s->event   = m->event;
        s->rcvid   = ctp->rcvid;
        s->pending = 0;
        pthread_mutex_unlock(&g_lock);
        break;
    }
    default:
        return ENOSYS;
    }

    memset(&msg->o, 0, sizeof msg->o);
    msg->o.ret_val = 0;
    msg->o.nbytes  = (uint32_t)nbytes;
    return _RESMGR_PTR(ctp, &msg->o, sizeof msg->o + nbytes);
}

static int io_close_ocb(resmgr_context_t *ctp, void *reserved, RESMGR_OCB_T *ocb)
{
    pthread_mutex_lock(&g_lock);
    subscriber *s = find_sub(ocb);
    if (s) {
        logf_("subscriber %s left", s->name);
        s->in_use = 0;
        s->ocb = NULL;
    }
    pthread_mutex_unlock(&g_lock);
    return iofunc_close_ocb_default(ctp, reserved, ocb);
}

static void *dispatch_worker(void *arg)
{
    dispatch_t *dpp = arg;
    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    if (ctp == NULL) { logf_("dispatch_context_alloc failed"); return NULL; }
    for (;;) {
        dispatch_context_t *c = dispatch_block(ctp);
        if (c == NULL) { if (errno == EINTR) continue; logf_("dispatch_block: %s", strerror(errno)); continue; }
        ctp = c;
        dispatch_handler(ctp);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
int main(int argc, char **argv)
{
    int opt;
    while ((opt = getopt(argc, argv, "f")) != -1) {
        if (opt == 'f') g_mode = VSGW_MODE_FLAT;
        else { fprintf(stderr, "usage: %s [-f]   (-f = start in flat-priority mode)\n", argv[0]); return 2; }
    }
    const char *slash = strrchr(argv[0], '/');
    if (slash) {
        size_t len = (size_t)(slash - argv[0]);
        if (len >= sizeof g_self_dir) len = sizeof g_self_dir - 1;
        memcpy(g_self_dir, argv[0], len);
        g_self_dir[len] = 0;
    }

    g_cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    vsgw_index_build(&g_index, g_cat);

    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_setprotocol(&ma, PTHREAD_PRIO_INHERIT);
    pthread_mutex_init(&g_lock, &ma);
    pthread_mutex_init(&g_load_lock, &ma);

    dispatch_t *dpp = dispatch_create();
    if (dpp == NULL) { logf_("dispatch_create: %s", strerror(errno)); return 1; }

    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max   = 1;
    rattr.msg_max_size = 4096;

    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &g_connect_funcs, _RESMGR_IO_NFUNCS, &g_io_funcs);
    g_io_funcs.read      = io_read;
    g_io_funcs.devctl    = io_devctl;
    g_io_funcs.close_ocb = io_close_ocb;

    iofunc_attr_init(&g_attr_sub, S_IFCHR | 0666, NULL, NULL);
    iofunc_attr_init(&g_attr_stats, S_IFCHR | 0444, NULL, NULL);
    iofunc_attr_init(&g_attr_status, S_IFCHR | 0444, NULL, NULL);

    if (resmgr_attach(dpp, &rattr, VSGW_PATH_SUB, _FTYPE_ANY, 0,
                      &g_connect_funcs, &g_io_funcs, &g_attr_sub) == -1 ||
        resmgr_attach(dpp, &rattr, VSGW_PATH_STATS, _FTYPE_ANY, 0,
                      &g_connect_funcs, &g_io_funcs, &g_attr_stats) == -1 ||
        resmgr_attach(dpp, &rattr, VSGW_PATH_STATUS, _FTYPE_ANY, 0,
                      &g_connect_funcs, &g_io_funcs, &g_attr_status) == -1) {
        logf_("resmgr_attach: %s (are you root?)", strerror(errno));
        return 1;
    }
    logf_("%s, %s and %s ready, %d messages / %d signals in catalogue, %llu cycles/s",
          VSGW_PATH_SUB, VSGW_PATH_STATS, VSGW_PATH_STATUS, g_cat->message_count, g_cat->signal_count,
          (unsigned long long)g_cps);

    pthread_t th;
    pthread_create(&th, NULL, ingest_thread, NULL);
    pthread_create(&th, NULL, control_thread, NULL);
    pthread_create(&th, NULL, telemetry_thread, NULL);
    for (int i = 1; i < DISPATCH_THREADS; ++i) pthread_create(&th, NULL, dispatch_worker, dpp);
    dispatch_worker(dpp);
    return 0;
}
