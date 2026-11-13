#!/usr/bin/env bash
# Puts the game's disc image on the Vita, once:   bash iwdisc.sh "/mnt/c/path/to/your Infinite World.iso"
# It goes to ux0:data/iw/disc.iso. The transfer can be resumed: if it stops, run the same command again.
set -u
ISO="${1:-}"
[ -f "$ISO" ] || { echo "give the path of the .iso, e.g. bash iwdisc.sh /mnt/c/Users/<user>/Downloads/iw.iso"; exit 1; }
cd ~/vita-agent-use || exit 1
VA="python3 client/vita_agent.py"
$VA fs mkdir --yes ux0:data/iw >/dev/null 2>&1
for try in 1 2 3 4 5; do
  $VA fs upload --overwrite --yes --transfer-state ~/iwdisc.state "$ISO" ux0:data/iw/disc.iso | tail -1 | tee /tmp/iwdisc.json
  grep -q '"status": *"ok"' /tmp/iwdisc.json && { echo "disc image is on the Vita"; exit 0; }
  echo "transfer interrupted, resuming"
  $VA session recover
done
echo "the transfer did not finish; run the same command again to resume"
