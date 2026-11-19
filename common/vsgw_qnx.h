/*
 * vsgw_qnx.h - QNX-only interface between the gateway resource manager
 * (/dev/vsgw/sub, /dev/vsgw/stats) and its clients. Requires QNX SDP 8.0 headers.
 */
#ifndef VSGW_QNX_H
#define VSGW_QNX_H

#include <devctl.h>
#include <sys/siginfo.h>
#include <stdint.h>

#include "vsgw_proto.h"

#define VSGW_PATH_SUB    "/dev/vsgw/sub"
#define VSGW_PATH_STATS  "/dev/vsgw/stats"
#define VSGW_PATH_STATUS "/dev/vsgw/status"   /* plain text, no figures */

#define VSGW_NAME_MAX 24

enum vsgw_mode {
    VSGW_MODE_PRIORITY = 0,   /* per-class priorities */
    VSGW_MODE_FLAT     = 1    /* everything at one priority, for comparison */
};

#define VSGW_FLAT_PRIORITY 20

/* Pulse codes sent to subscribers. */
#define VSGW_PULSE_DATA  (_PULSE_CODE_MINAVAIL + 1)
#define VSGW_PULSE_TIMER (_PULSE_CODE_MINAVAIL + 2)

/* Reply common to SUBSCRIBE and REPORT: tells the client how to run. */
typedef struct vsgw_policy {
    int32_t  mode;           /* enum vsgw_mode */
    int32_t  priority;       /* thread + pulse priority for this client */
    uint32_t deadline_us;    /* latency budget for this client's class */
    uint32_t generation;     /* bumps whenever the policy changes */
} vsgw_policy;

typedef union vsgw_sub_msg {
    struct {
        uint32_t class_mask;          /* bit n = enum vsgw_class n */
        char     name[VSGW_NAME_MAX];
        struct sigevent event;        /* registered pulse event */
    } in;
    vsgw_policy out;
} vsgw_sub_msg;

typedef union vsgw_report_msg {
    struct {
        vsgw_hist window;             /* latencies since last report */
        uint32_t  work_us;            /* simulated per-sample work */
    } in;
    vsgw_policy out;
} vsgw_report_msg;

/* Re-arm the pulse with a new priority after a policy change. */
typedef union vsgw_rearm_msg {
    struct sigevent event;
} vsgw_rearm_msg;

#define DCMD_VSGW_SUBSCRIBE __DIOTF(_DCMD_MISC, 0x51, vsgw_sub_msg)
#define DCMD_VSGW_REPORT    __DIOTF(_DCMD_MISC, 0x52, vsgw_report_msg)
#define DCMD_VSGW_REARM     __DIOT(_DCMD_MISC, 0x53, vsgw_rearm_msg)

#endif /* VSGW_QNX_H */
