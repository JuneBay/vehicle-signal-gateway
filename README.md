# Vehicle Signal Gateway for QNX 8.0

A mixed-criticality signal gateway for a software-defined vehicle, running on QNX 8.0.
It takes CAN-style frames, decodes them into signals and hands them to subscriber
processes in priority order: brakes and steering first, dashboard second, infotainment last.
Each subscriber checks its own signals against a deadline and counts the misses, so the
gateway's configuration can be checked while the CPU is loaded and the infotainment domain
floods the bus.

The gateway's own configuration can be switched live between **per-class priorities** (safety
frames in a batch are handed out first) and **one flat priority for everything** (frames are
handled in arrival order). That lets a developer see, on one screen, how the
gateway's priority settings affect its own signal delivery.

> Category: **Automotive & Mobility** · Target: **QNX SDP 8.0 on QEMU (x86_64)** · Host: Windows or Linux

## The problem

A modern vehicle computer runs brake control and media playback side by side. When the
less important side gets busy, the important side must not get late. A 1 ms brake-signal
budget doesn't care how many album-art updates are queued.

The gateway assigns every signal to a class:

| Class   | Example signals              | Priority | Deadline |
|---------|------------------------------|---------:|---------:|
| SAFETY  | brake pedal, steering angle  | 60       | 1 ms     |
| CONTROL | wheel speeds, engine rpm     | 40       | 5 ms     |
| COMFORT | climate, infotainment        | 12       | 50 ms    |

Priorities and deadlines come from [`spec/vehicle.json`](spec/vehicle.json), the single
source for message ids, signal layout and classes. The signal catalogue is synthetic and
doesn't describe any real vehicle.

## Architecture

![Architecture: host simulator and dashboard, QNX 8.0 target with io-sock, the gateway's threads and resource manager, and three subscribers woken by pulses](docs/architecture.svg)

```
 Host (Windows/Linux)                         QNX 8.0 target (QEMU)
 ------------------------------               ------------------------------------------------
 drive simulator / candump replay --UDP-->    vsgw-gateway
                                              ingest thread (prio 62, ClockCycles stamp)
                                                |  decode + criticality-ordered fan-out
                                                v
                                              per-subscriber queues -- pulse --> vsgw-sub brake_ecu    (60)
                                              /dev/vsgw/sub  (resource manager)  vsgw-sub dashboard    (40)
                                              /dev/vsgw/stats  (text, figures)   vsgw-sub infotainment (12)
                                              /dev/vsgw/status (text, met/late)
 dashboard (http://127.0.0.1:8080) <--UDP--   telemetry (every 250 ms)
 commands: mode / load / kill   ----UDP-->    control thread --> spawns vsgw-load (CPU/memory stress)
```

1. **Host side (Python, standard library only).** A drive-cycle simulator, or a replayer
   for `candump -l` logs, streams frames over UDP. The console serves a live dashboard.
2. **`vsgw-gateway` (C).** Receives frames, timestamps them with `ClockCycles()`, decodes
   signals and queues them per subscriber. In priority mode, SAFETY frames in a batch are
   fanned out before CONTROL and COMFORT.
3. **`vsgw-sub` (C).** Stands in for an ECU or an application. It subscribes through
   `/dev/vsgw/sub`, waits for pulses, drains samples with `read()` and measures latency
   from ingest to handling. It adds simulated per-sample work and reports a latency
   histogram every 250 ms.
4. **`vsgw-load` (C).** Integer, floating-point and memory stress threads at a chosen priority.

## How the design uses QNX

The gateway is built from QNX's own building blocks rather than from a generic socket server.
Each one does a specific job:

1. **A resource manager is the interface.** The gateway registers `/dev/vsgw/sub`,
   `/dev/vsgw/stats` and `/dev/vsgw/status` in the QNX path namespace. A subscriber is any
   process that calls `open()`, `devctl()` and `read()` on it; no client library is needed.
   The two text nodes can be read with `cat` or any other QNX tool.
2. **Pulses wake subscribers without blocking the gateway.** A subscriber builds a pulse event
   at its own class priority and registers it with `MsgRegisterEvent()`. The gateway keeps
   only the registered event and fires it with `MsgDeliverEvent()` when samples are queued.
   The gateway does not wait for a subscriber to process its data: delivering the pulse does
   not block, and a read holds the queue lock only while samples are copied. The gateway can
   deliver only the event the subscriber registered.
3. **Message passing carries the priority.** A subscriber's `read()` is a QNX message to the
   gateway. The receiving dispatch thread runs at the sender's priority, so the brake
   subscriber's read is served at 60 even while a comfort read is in progress. The queues are
   protected by a priority-inheriting mutex, so a low-priority holder is raised to the waiting
   thread's priority until it releases the lock.
4. **Process lifetime comes for free.** When a subscriber process ends, for any reason, QNX
   closes its connection and the gateway's `io_close_ocb()` drops it from the table. The demo's
   "Kill infotainment" button shows this.
5. **Everything is a scheduled thread, including the network stack.** In the QNX microkernel
   design io-sock is an ordinary process with a priority. The priority layout below had to
   fit around it (see the lesson under the table).

| QNX feature | Where |
|-------------|-------|
| Resource manager for `/dev/vsgw/sub`, `/dev/vsgw/stats`, `/dev/vsgw/status` (`resmgr_attach`, `iofunc_*`, `dispatch_*`, 4 dispatch threads) | [`target/gateway/gateway.c`](target/gateway/gateway.c) `main()`, `io_read()`, `io_devctl()`, `io_close_ocb()`, `dispatch_worker()` |
| Custom `devctl()` commands for subscribe / report / re-arm (`__DIOTF`, `__DIOT`) | [`common/vsgw_qnx.h`](common/vsgw_qnx.h), gateway `io_devctl()`, subscriber `main()` |
| Pulses as "data ready" events: client `SIGEV_PULSE_INIT` + `MsgRegisterEvent()`, server `MsgDeliverEvent()` | [`target/sub/subscriber.c`](target/sub/subscriber.c) `arm_event()`, gateway `notify_ready()` |
| Message-passing priority inheritance: a subscriber's `read()` is served at that subscriber's priority | gateway `io_read()` |
| Priority-inheriting mutex protecting the queues (`PTHREAD_PRIO_INHERIT`) | gateway `main()` |
| `SCHED_FIFO` / `SCHED_RR` priorities per criticality class, changed live through `devctl` replies | gateway `set_self_priority()`, `set_mode()`, `fill_policy()`; subscriber `set_priority()` |
| Criticality-ordered fan-out: in priority mode, SAFETY frames in a batch go out before CONTROL and COMFORT | gateway `ingest_thread()` |
| `ClockCycles()` and `SYSPAGE_ENTRY(qtime)->cycles_per_sec` for ingest-to-handling time | gateway `ingest_thread()`, subscriber `cycles_to_us()` |
| Private channel, side-channel connection, `MsgReceivePulse()` and a pulse-driven POSIX timer | subscriber `main()` |
| `posix_spawn()` of the load generator; its threads set the priority passed with `-p` | gateway `load_start()` |
| QNX 8.0 image built with `mkqnximage`, programs built with `qcc` | [`target/Makefile`](target/Makefile), [`scripts/demo_up.sh`](scripts/demo_up.sh) |

## Priority layout

| Thread | Priority | Policy | Why |
|--------|---------:|--------|-----|
| gateway ingest (UDP receive, decode, fan-out) | 62 | FIFO | first in line for every frame |
| `brake_ecu` subscriber (SAFETY) | 60 | FIFO | class priority |
| gateway control (commands) | 50 | FIFO | must stay reachable under any load |
| `dashboard` subscriber (CONTROL) | 40 | FIFO | class priority |
| gateway telemetry | 25 | FIFO | above any test load |
| io-sock (QNX network stack, image default) | 21 | RR | not changed by this project |
| `vsgw-load` in per-class mode | 15 | RR | above COMFORT, below the network stack |
| `infotainment` subscriber (COMFORT) | 12 | FIFO | class priority |

In flat mode the gateway ingest thread, the subscribers and the load all run at 20 (round robin).

The first version ran the load at 30. That starved io-sock and the target stopped responding
over the network, which is also how the command to stop the load arrives. A receive path is only as fast as the
network stack below it: any background work has to stay under io-sock, and anything that must
stay reachable has to sit above the background work. The load generator also stops itself
after 300 seconds (`vsgw-load -d`), so a lost command can't leave the target stuck.

## Build and run

### Requirements

1. QNX Software Development Platform **8.0** (free non-commercial licence from QNX Everywhere),
   installed with QNX Software Center. Tested with baseline `com.qnx.qnx800` and patch set 806.
2. A Linux host for the QEMU target: Ubuntu 22.04 or 24.04 with `qemu-system-x86_64`
   (tested: Ubuntu 24.04 under WSL2 on Windows 11, QEMU 8.2.2, KVM available).
3. Toolchain: `qcc` from SDP 8.0, variant `gcc_ntox86_64` (`gcc_ntoaarch64le` for a Raspberry Pi 4/5).
4. Host tools: Python 3.10 or newer, no third-party packages; `ssh`/`scp`.

### Quick start (one command)

```sh
scripts/demo_up.sh          # build, make the QNX image, boot QEMU, deploy, start the console
scripts/demo_up.sh --down   # stop everything
```

The steps below are what the script does.

### 1. Build the target programs

```sh
source ~/qnx800/qnxsdp-env.sh
cd target
make                    # x86_64 for QEMU
# make ARCH=aarch64le   # Raspberry Pi 4/5
```

The outputs go to `target/build/x86_64/`: `vsgw-gateway`, `vsgw-sub`, `vsgw-load` and `run_demo.sh`.

### 2. Build and boot the QNX 8.0 target in QEMU

`mkqnximage` (part of SDP 8.0) builds the image. Its own `runimage` expects a network
bridge (`brctl`, `dnsmasq`, root), so [`target/qemu/run_qemu.sh`](target/qemu/run_qemu.sh)
boots the same image with QEMU user-mode networking and port forwards instead:

```sh
mkdir -p ~/vsgw-vm && cd ~/vsgw-vm
mkqnximage --type=qemu --arch=x86_64 --cpu=2 --ram=1G \
    --ssh-ident=$HOME/.ssh/id_ed25519.pub --hostname=vsgw --noprompt
path/to/vsgw/target/qemu/run_qemu.sh ~/vsgw-vm &    # serial console log: output/serial.log
ssh -p 2222 root@127.0.0.1 uname -a                   # QNX vsgw 8.0.0 ... x86_64
```

| Host | Guest | Use |
|------|-------|-----|
| udp/29500 | udp/29500 | frames, host to target |
| udp/29502 | udp/29502 | commands, host to target |
| tcp/2222 | tcp/22 | ssh |
| 127.0.0.1:29501 | 10.0.2.2:29501 | telemetry, target to host |

Copy the programs to the target and start the gateway and its three subscribers:

```sh
cd target && qemu/deploy.sh          # copies build/x86_64 to /data/vsgw and runs run_demo.sh
ssh -p 2222 root@127.0.0.1 cat /dev/vsgw/status   # per subscriber: met / a few late / missed
ssh -p 2222 root@127.0.0.1 cat /dev/vsgw/stats    # the same with counters and latency figures
```

On the target, `./run_demo.sh -f` starts in flat-priority mode instead.

What the running programs look like on the QNX 8.0 target (per-class mode, load off; process
IDs and build date will differ):

```text
# uname -a
QNX vsgw 8.0.0 2026/10/30-09:10:05EDT x86pc x86_64
# pidin | grep -e STATE -e vsgw
     pid tid name                             prio STATE           Blocked
  ...                                                              (seven vsgw-gateway threads)
  811032   1 data/vsgw/vsgw-sub                60f RECEIVE         1
  811033   1 data/vsgw/vsgw-sub                40f RECEIVE         1
  811035   1 data/vsgw/vsgw-sub                12f RECEIVE         1
```

### 3. Start the host console

```sh
cd host
python -m vsgw_host.console --target 127.0.0.1        # QEMU with the forwards above
# or replay a recorded bus log:
python -m vsgw_host.console --target 127.0.0.1 --replay drive.log --loop
```

Open http://127.0.0.1:8080/ (or http://127.0.0.1:8080/?view=public, which shows only
deadline levels, without figures: green = no signal late in that 250 ms window, amber = fewer
than 1 in 10 late, red = 1 in 10 or more late, grey = nothing delivered; `/dev/vsgw/status`
uses the same levels). The buttons switch the scheduling mode, start CPU load,
flood the comfort class and kill the infotainment subscriber. The **Scenario comparison**
table groups every 250 ms window by mode, load and flood level. **Save results** writes
JSON and CSV to `results/`.

UDP ports: frames 29500 (host to target), telemetry 29501 (target to host), commands 29502 (host to target).

### Without a target (development only)

```sh
python tools/dev_mock_target.py
python -m vsgw_host.console --target 127.0.0.1      # run from host/
```

The mock produces invented latencies so the dashboard can be developed without QEMU.
Its telemetry is tagged: the dashboard shows a red **MOCK DATA** banner, and saved files
get a `MOCK-` prefix.

## Tests

| Command | What it checks |
|---------|----------------|
| `tests/run_tests_msvc.bat` (Windows) or `tests/run_tests.sh` (Linux) | C unit tests for the wire format, signal packing, catalogue index and histogram, plus a mutation test for malformed datagrams |
| same scripts, `test_vectors` | 492 frames encoded by the Python host are decoded and re-encoded by the target C code; values and bytes must match |
| `python -m unittest discover -s tests -p "test_*.py"` | host wire format, simulator message rates, histogram mirror, scenario comparison, candump parser and replay timing, and that generated files are up to date |

Generated files: `common/catalogue_gen.c` (`python tools/gen_catalogue.py`) and
`tests/vectors/frames.txt` (`python tools/make_vectors.py`).

## Gateway behaviour

<!-- No measured figures are published in this repository: the QNX non-commercial licence
     (section 4.6(i)) needs BlackBerry's written approval for publishing evaluation results. -->

The dashboard's public view and `cat /dev/vsgw/status` let you run the gateway in either
configuration under the same load and see, per subscriber, whether its signals were on time.
This project is a gateway application and its test harness. It is not a benchmark of QNX or
of any other operating system.

1. **Latency on QEMU** includes jitter from the host operating system and the emulator.
2. **Under load, low-priority work waits, including QNX's own ssh server** (default priority
   10). Run terminal commands on the target before starting the load, or after it stops.
3. **A killed subscriber is dropped only once its process can be torn down.** With the load
   running, the infotainment process (priority 12) sits below the load, and "Kill infotainment"
   completes when the load stops.

## What's not in this repository

This repository holds only the project's own source code. QNX SDP, QNX binaries, QNX
target images and QEMU images aren't included and must not be added. Get them from
QNX under your own licence.

## Repository layout

```
spec/vehicle.json        signal catalogue, classes, priorities, deadlines
common/                  portable C: wire format, decoding, histogram (+ QNX devctl interface)
target/                  QNX programs: gateway, subscriber, load generator, Makefile
host/vsgw_host/          simulator, candump replay, console, dashboard
tools/                   code and test-vector generators, development mock target
tests/                   C and Python tests
```

## License

MIT, see [LICENSE](LICENSE). This covers the code in this repository only.
QNX SDP, QNX images and QNX tools are not included and are not covered by it;
they come with QNX's own licence.
