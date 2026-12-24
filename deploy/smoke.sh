#!/usr/bin/env bash
# smoke.sh IMAGE: with 1.5 GB of memory and no network, the server of the image runs a sweep, a layout, a field
# and a picture, refuses a sweep that is too large, and gets the same bits as every other machine.
set -euo pipefail
image=$1
root=$(cd "$(dirname "$0")/.." && pwd)
docker run --rm -i --network=none --read-only --cap-drop=ALL --security-opt=no-new-privileges \
  --memory=1500m --memory-swap=1500m --cpus=3 --pids-limit=256 \
  --tmpfs /tmp:size=256m --tmpfs /work:size=256m,uid=10001,gid=10001 \
  -v "$root/examples:/examples:ro" -v "$root/deploy/smoke.py:/smoke.py:ro" --entrypoint python "$image" /smoke.py
