/*
 * vsgw-sub - a gateway client that stands in for an ECU or an application.
 *
 *   vsgw-sub -n brake_ecu   -c safety  [-w 50]
 *   vsgw-sub -n dashboard   -c control [-w 200]
 *   vsgw-sub -n infotainment -c comfort [-w 2000]
 *
 * It opens /dev/vsgw/sub, registers a pulse event at its class priority,
 * blocks in MsgReceivePulse(), drains samples with read(), measures
 * ingest-to-handle latency with ClockCycles(), simulates per-sample work
 * (-w microseconds) and reports a histogram window to the gateway every
 * 250 ms. When the gateway changes policy (priority <-> flat) the reply to
 * the report carries the new priority and the client re-arms its pulse.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/neutrino.h>
#include <sys/syspage.h>

#include "vsgw_proto.h"
#include "vsgw_qnx.h"

static uint64_t g_cps;

static uint32_t cycles_to_us(uint64_t c)
{
    uint64_t us = c / (g_cps / 1000000u ? g_cps / 1000000u : 1u);
    return us > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)us;
}

/* Busy work standing in for real processing (control law, rendering...). */
static void spin_us(uint32_t us)
{
    if (us == 0) return;
    uint64_t end = ClockCycles() + (uint64_t)us * (g_cps / 1000000u);
    while (ClockCycles() < end) { /* spin */ }
}

static void set_priority(int prio, int policy)
{
    struct sched_param sp;
    memset(&sp, 0, sizeof sp);
    sp.sched_priority = prio;
    int rc = pthread_setschedparam(pthread_self(), policy, &sp);
    if (rc) fprintf(stderr, "vsgw-sub: setschedparam %d: %s\n", prio, strerror(rc));
}

static int arm_event(int fd, int coid, int prio, struct sigevent *ev)
{
    SIGEV_PULSE_INIT(ev, coid, prio, VSGW_PULSE_DATA, 0);
    /* QNX 7.1+ secure events: register so the gateway can only deliver
     * exactly this event to us. */
    if (MsgRegisterEvent(ev, fd) == -1) {
        fprintf(stderr, "vsgw-sub: MsgRegisterEvent: %s\n", strerror(errno));
        return -1;
    }
    return 0;
}

static int parse_class(const char *s)
{
    if (strcmp(s, "safety") == 0)  return VSGW_CLASS_SAFETY;
    if (strcmp(s, "control") == 0) return VSGW_CLASS_CONTROL;
    if (strcmp(s, "comfort") == 0) return VSGW_CLASS_COMFORT;
    return -1;
}

int main(int argc, char **argv)
{
    const char *name = NULL;
    int cls = -1;
    uint32_t work_us = 0;
    int opt;
    while ((opt = getopt(argc, argv, "n:c:w:")) != -1) {
        switch (opt) {
        case 'n': name = optarg; break;
        case 'c': cls = parse_class(optarg); break;
        case 'w': work_us = (uint32_t)strtoul(optarg, NULL, 10); break;
        default: break;
        }
    }
    if (name == NULL || cls < 0) {
        fprintf(stderr, "usage: %s -n name -c safety|control|comfort [-w work_us]\n", argv[0]);
        return 2;
    }
    g_cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;

    int chid = ChannelCreate(_NTO_CHF_PRIVATE);
    if (chid == -1) { perror("ChannelCreate"); return 1; }
    int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    if (coid == -1) { perror("ConnectAttach"); return 1; }

    int fd = open(VSGW_PATH_SUB, O_RDWR);
    if (fd == -1) { perror("open " VSGW_PATH_SUB); return 1; }

    /* Start at our class's nominal priority; the gateway's reply confirms. */
    vsgw_sub_msg sub;
    memset(&sub, 0, sizeof sub);
    sub.in.class_mask = 1u << cls;
    strncpy(sub.in.name, name, VSGW_NAME_MAX - 1);
    if (arm_event(fd, coid, 10, &sub.in.event) == -1) return 1;
    /* sub is a union: the reply overwrites the event, so keep a copy to
     * unregister once the re-armed event is in place. */
    struct sigevent first_event = sub.in.event;
    int rc = devctl(fd, DCMD_VSGW_SUBSCRIBE, &sub, sizeof sub, NULL);
    if (rc != EOK) { fprintf(stderr, "subscribe: %s\n", strerror(rc)); return 1; }
    vsgw_policy pol = sub.out;

    /* Now that we know our priority, re-arm the pulse at that priority and
     * run our receiving thread there too. */
    vsgw_rearm_msg rearm;
    set_priority(pol.priority, pol.mode == VSGW_MODE_FLAT ? SCHED_RR : SCHED_FIFO);
    if (arm_event(fd, coid, pol.priority, &rearm.event) == -1) return 1;
    rc = devctl(fd, DCMD_VSGW_REARM, &rearm, sizeof rearm, NULL);
    if (rc != EOK) { fprintf(stderr, "rearm: %s\n", strerror(rc)); return 1; }
    MsgUnregisterEvent(&first_event);
    printf("vsgw-sub %s: class %d prio %d deadline %u us, work %u us/sample\n",
           name, cls, pol.priority, pol.deadline_us, work_us);

    /* A periodic timer pulse drives the 250 ms report. */
    struct sigevent tev;
    SIGEV_PULSE_INIT(&tev, coid, pol.priority, VSGW_PULSE_TIMER, 0);
    timer_t tid;
    if (timer_create(CLOCK_MONOTONIC, &tev, &tid) == -1) { perror("timer_create"); return 1; }
    struct itimerspec it = { { 0, 250000000 }, { 0, 250000000 } };
    timer_settime(tid, 0, &it, NULL);

    vsgw_hist window;
    vsgw_hist_reset(&window);
    static vsgw_sample buf[256];

    for (;;) {
        struct _pulse p;
        if (MsgReceivePulse(chid, &p, sizeof p, NULL) == -1) {
            if (errno == EINTR) continue;
            perror("MsgReceivePulse");
            return 1;
        }
        if (p.code == VSGW_PULSE_DATA) {
            for (;;) {
                ssize_t n = read(fd, buf, sizeof buf);
                if (n <= 0) break;
                int count = (int)(n / (ssize_t)sizeof(vsgw_sample));
                for (int i = 0; i < count; ++i) {
                    uint32_t lat = cycles_to_us(ClockCycles() - buf[i].ingest_cycles);
                    vsgw_hist_add(&window, lat, pol.deadline_us);
                    spin_us(work_us);
                }
                if (count < (int)(sizeof buf / sizeof buf[0])) break;
            }
        } else if (p.code == VSGW_PULSE_TIMER) {
            vsgw_report_msg rep;
            memset(&rep, 0, sizeof rep);
            rep.in.window  = window;
            rep.in.work_us = work_us;
            rc = devctl(fd, DCMD_VSGW_REPORT, &rep, sizeof rep, NULL);
            if (rc != EOK) { fprintf(stderr, "report: %s\n", strerror(rc)); return 1; }
            vsgw_hist_reset(&window);
            if (rep.out.generation != pol.generation) {
                pol = rep.out;
                set_priority(pol.priority, pol.mode == VSGW_MODE_FLAT ? SCHED_RR : SCHED_FIFO);
                /* Register the new event, hand it over, then release the
                 * old one so registrations do not pile up. */
                struct sigevent old_event = rearm.event;
                if (arm_event(fd, coid, pol.priority, &rearm.event) == 0) {
                    if (devctl(fd, DCMD_VSGW_REARM, &rearm, sizeof rearm, NULL) == EOK) {
                        MsgUnregisterEvent(&old_event);
                    } else {
                        MsgUnregisterEvent(&rearm.event);
                        rearm.event = old_event;
                    }
                } else {
                    rearm.event = old_event;   /* registration failed: keep the one in use */
                }
                SIGEV_PULSE_INIT(&tev, coid, pol.priority, VSGW_PULSE_TIMER, 0);
                timer_delete(tid);
                timer_create(CLOCK_MONOTONIC, &tev, &tid);
                timer_settime(tid, 0, &it, NULL);
                printf("vsgw-sub %s: policy -> %s, prio %d\n", name,
                       pol.mode == VSGW_MODE_FLAT ? "flat" : "priority", pol.priority);
            }
        }
    }
}
