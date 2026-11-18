#!/bin/bash
# Boot a QNX 8.0 image built by mkqnximage with QEMU user-mode networking
# instead of the bridge that mkqnximage's own runimage expects (no root
# bridge, no dnsmasq; works under WSL2).
#
#   cd <vm-dir> && mkqnximage --type=qemu --arch=x86_64 --cpu=2 --ram=1G \
#       --ssh-ident=$HOME/.ssh/id_ed25519.pub --hostname=vsgw --noprompt
#   path/to/run_qemu.sh <vm-dir>
#
# Forwards: host udp/29500 -> guest (frames), host udp/29502 -> guest
# (commands), host tcp/2222 -> guest ssh. The guest reaches the host at
# 10.0.2.2, so gateway telemetry to udp/29501 arrives on the host loopback.
set -e
VM=${1:-.}
cd "$VM"
MAC=$(sed -n "s/^OPT_MACADDR='\(.*\)'/\1/p" output/options)
KVM=()
[ -w /dev/kvm ] && KVM=(-enable-kvm -cpu host)
[ -f output/qemu.pid ] && kill "$(cat output/qemu.pid)" 2>/dev/null || true
exec qemu-system-x86_64 \
  -pidfile output/qemu.pid -display none -serial file:output/serial.log -monitor none \
  -m "${RAM:-1G}" -smp "${CPUS:-2}" "${KVM[@]}" \
  -drive file=output/disk-qemu.vmdk,if=ide,id=drv0 \
  -netdev user,id=net0,hostfwd=udp::29500-:29500,hostfwd=udp::29502-:29502,hostfwd=tcp::2222-:22 \
  -device virtio-net-pci,netdev=net0,mac="$MAC" \
  -object rng-random,filename=/dev/urandom,id=rng0 -device virtio-rng-pci,rng=rng0 \
  -kernel output/ifs.bin
