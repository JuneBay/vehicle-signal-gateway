<!-- DRAFT 2026-11-19. Built and run on QNX 8.0 (QEMU). -->
# Vehicle Signal Gateway for QNX 8.0

*(working title)*

A mixed-criticality signal gateway for a software-defined vehicle, running on QNX 8.0.
It takes CAN-style frames, decodes them into signals and hands them to subscriber
processes in priority order: brakes and steering first, dashboard second, infotainment last.
Each subscriber checks its own signals against a deadline and counts the misses, so the
gateway's configuration can be checked while the CPU is loaded and the infotainment domain
floods the bus.

The gateway's own configuration can be switched live between **per-class priorities** and
**one flat priority for everything**. That lets a developer see, on one screen, how the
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

```
 Host (Windows/Linux)                         QNX 8.0 target (QEMU)
 ------------------------------               ------------------------------------------------
 drive simulator / candump replay --UDP-->    vsgw-gateway
                                              ingest thread (prio 62, ClockCycles stamp)
                                                |  decode + criticality-ordered fan-out
                                                v
                                              per-subscriber queues -- pulse --> vsgw-sub brake_ecu    (60)
                                              /dev/vsgw/sub  (resource manager)  vsgw-sub dashboard    (40)
                                              /dev/vsgw/stats (cat-able text)    vsgw-sub infotainment (12)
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

The first version ran the load at 30. That starved io-sock, so frames stopped arriving, and the
command to stop the load could not get in either. A receive path is only as fast as the
network stack below it: any background work has to stay under io-sock, and anything that must
stay reachable has to sit above the background work. The load generator also stops itself
after 300 seconds (`vsgw-load -d`), so a lost command can't leave the target stuck.

## QNX-specific technology used

| What | Where |
|------|-------|
| Resource manager for `/dev/vsgw/sub` and `/dev/vsgw/stats` (`resmgr_attach`, `iofunc_*`, `dispatch_*`) | [`target/gateway/gateway.c`](target/gateway/gateway.c) `main()`, `io_read()`, `io_devctl()`, `io_close_ocb()` |
| Custom `devctl()` commands for subscribe / report / re-arm (`__DIOTF`, `__DIOT`) | [`common/vsgw_qnx.h`](common/vsgw_qnx.h), `io_devctl()` |
| Pulses as "data ready" events: client `SIGEV_PULSE_INIT` + `MsgRegisterEvent()`, server `MsgDeliverEvent()` | [`target/sub/subscriber.c`](target/sub/subscriber.c) `arm_event()`, gateway `notify_ready()` |
| Message-passing priority inheritance: a subscriber's `read()` is served at that subscriber's priority | gateway `io_read()` |
| Priority-inheriting mutex protecting the queues (`PTHREAD_PRIO_INHERIT`) | gateway `main()` |
| `SCHED_FIFO` / `SCHED_RR` priorities per criticality class, changed live | gateway `set_self_priority()`, `set_mode()`; subscriber `set_priority()` |
| `ClockCycles()` and `SYSPAGE_ENTRY(qtime)->cycles_per_sec` for latency | gateway `ingest_thread()`, subscriber `cycles_to_us()` |
| Private channel, side-channel connection, `MsgReceivePulse()` and a pulse-driven POSIX timer | subscriber `main()` |
| `posix_spawn()` of the load generator at a chosen priority | gateway `load_start()` |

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
mkqnximage --type=qemu --arch=x86_64 --cpu=2 --ram=1G     --ssh-ident=$HOME/.ssh/id_ed25519.pub --hostname=vsgw --noprompt
path/to/vsgw/target/qemu/run_qemu.sh ~/vsgw-vm &     # serial console log: output/serial.log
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
ssh -p 2222 root@127.0.0.1 cat /dev/vsgw/stats
```

On the target, `./run_demo.sh -f` starts in flat-priority mode instead.

### 3. Start the host console

```sh
cd host
python -m vsgw_host.console --target 127.0.0.1        # QEMU with the forwards above
# or replay a recorded bus log:
python -m vsgw_host.console --target 127.0.0.1 --replay drive.log --loop
```

Open http://127.0.0.1:8080/ (or http://127.0.0.1:8080/?view=public, which shows only
whether deadlines were met, without figures). The buttons switch the scheduling mode, start CPU load,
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

<!-- TODO (on hold): whether any measured numbers may be published here is undecided.
     The QNX non-commercial licence (section 4.6(i)) forbids publishing results of a
     performance or functional evaluation of QNX software without BlackBerry's written
     approval. Until that is settled, keep this section to what the gateway does, with no
     latency figures and no comparison against any other operating system. -->

The dashboard and `cat /dev/vsgw/stats` let you run the gateway in either configuration
under the same load and see each subscriber's deadline-miss counter. This project is a
gateway application and its test harness. It is not a benchmark of QNX or of any other
operating system.

**Measurement note.** On QEMU, latencies include jitter from the host operating system and
the emulator.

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
