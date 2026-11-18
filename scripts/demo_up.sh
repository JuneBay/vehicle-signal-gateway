#!/bin/bash
# Bring the whole demo up on a Linux host (tested on Ubuntu 24.04 under
# WSL2) with QNX SDP 8.0 installed:
#
#   scripts/demo_up.sh            # build, boot QEMU, deploy, start console
#   scripts/demo_up.sh --down     # stop console and QEMU
#
# Environment: QNX_SDP (default ~/qnx800), VM_DIR (default ~/vsgw-vm),
# HTTP_PORT (default 8080).
set -euo pipefail
REPO=$(cd "$(dirname "$0")/.." && pwd)
QNX_SDP=${QNX_SDP:-$HOME/qnx800}
VM_DIR=${VM_DIR:-$HOME/vsgw-vm}
HTTP_PORT=${HTTP_PORT:-8080}
SSH_OPTS=(-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ConnectTimeout=3 -o BatchMode=yes)

down() {
  pkill -f "vsgw_host.console" 2>/dev/null || true
  [ -f "$VM_DIR/output/qemu.pid" ] && kill "$(cat "$VM_DIR/output/qemu.pid")" 2>/dev/null || true
  echo "stopped"
}
if [ "${1:-}" = "--down" ]; then down; exit 0; fi

# shellcheck disable=SC1091
source "$QNX_SDP/qnxsdp-env.sh" >/dev/null

echo "== build target programs"
make -C "$REPO/target" >/dev/null

if [ ! -f "$VM_DIR/output/ifs.bin" ]; then
  echo "== build QNX image in $VM_DIR"
  [ -f "$HOME/.ssh/id_ed25519.pub" ] || ssh-keygen -q -t ed25519 -N '' -f "$HOME/.ssh/id_ed25519"
  mkdir -p "$VM_DIR"
  (cd "$VM_DIR" && mkqnximage --type=qemu --arch=x86_64 --cpu=2 --ram=1G \
      --ssh-ident="$HOME/.ssh/id_ed25519.pub" --hostname=vsgw --noprompt >/dev/null)
fi

echo "== boot QEMU"
setsid nohup "$REPO/target/qemu/run_qemu.sh" "$VM_DIR" </dev/null >/tmp/vsgw-qemu.log 2>&1 &
for _ in $(seq 1 60); do
  ssh "${SSH_OPTS[@]}" -p 2222 root@127.0.0.1 true 2>/dev/null && break
  sleep 2
done
ssh "${SSH_OPTS[@]}" -p 2222 root@127.0.0.1 'uname -a'

echo "== deploy and start gateway"
(cd "$REPO/target" && bash qemu/deploy.sh)

echo "== start host console"
pkill -f "vsgw_host.console" 2>/dev/null || true
(cd "$REPO/host" && setsid nohup python3 -m vsgw_host.console --target 127.0.0.1 --http "$HTTP_PORT" </dev/null > /tmp/vsgw-console.log 2>&1 &)
sleep 2
echo "dashboard:     http://127.0.0.1:$HTTP_PORT/"
echo "public view:   http://127.0.0.1:$HTTP_PORT/?view=public"
echo "target stats:  ssh -p 2222 root@127.0.0.1 cat /dev/vsgw/stats"
