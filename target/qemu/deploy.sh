#!/bin/bash
# Copy the built programs to the QEMU guest started by run_qemu.sh and start
# the demo. Run from target/ after `make`.
set -e
OPTS=(-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR)
SRC=${1:-build/x86_64}
ssh "${OPTS[@]}" -p 2222 root@127.0.0.1 'mkdir -p /data/vsgw; slay -f vsgw-gateway vsgw-sub vsgw-load 2>/dev/null; true'
scp -q "${OPTS[@]}" -P 2222 "$SRC"/* root@127.0.0.1:/data/vsgw/
ssh "${OPTS[@]}" -p 2222 root@127.0.0.1 'cd /data/vsgw && chmod +x vsgw-* run_demo.sh && (nohup ./run_demo.sh > demo.log 2>&1 &); sleep 2; cat demo.log'
