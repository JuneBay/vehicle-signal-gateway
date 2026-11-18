#!/bin/sh
# Start the gateway and three subscribers on the QNX target.
# Usage: ./run_demo.sh [-f]     (-f starts in flat-priority comparison mode)
DIR=$(cd "$(dirname "$0")" && pwd)

slay -f vsgw-gateway vsgw-sub vsgw-load 2>/dev/null

"$DIR/vsgw-gateway" "$@" &
# wait for the resource manager to appear
i=0
while [ ! -e /dev/vsgw/sub ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done

"$DIR/vsgw-sub" -n brake_ecu    -c safety  -w 20   &
"$DIR/vsgw-sub" -n dashboard    -c control -w 100  &
"$DIR/vsgw-sub" -n infotainment -c comfort -w 1500 &

echo "gateway running; stats: cat /dev/vsgw/stats"
wait
