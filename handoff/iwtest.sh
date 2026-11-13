#!/usr/bin/env bash
# One test round of the Infinite World port on the Vita:
#     bash iwtest.sh <build number> [seconds to let it run, default 60]
# The VPK is expected as iw-results/iw-vita-<N>.vpk. Needs `python3 client/vita_agent.py serve` running in
# another tab, and the disc image on the Vita (iwdisc.sh puts it there, once).
# Uploads and installs the build, starts it, takes captures while it runs, closes it, fetches the log (only
# this run's part) and zips everything for the chat.
set -u
N="${1:-}"
[ -z "$N" ] && { echo "give the build number, e.g. bash iwtest.sh 1"; exit 1; }
SECS="${2:-60}"
R=/mnt/c/Users/<user>/OneDrive/Documents/iw-results
TID=DBIW00001
cd ~/vita-agent-use || { echo "no ~/vita-agent-use"; exit 1; }
VA="python3 client/vita_agent.py"
OUT="$R/test-$N"
mkdir -p "$OUT"
step() { echo; echo "== $*"; }
[ -f "$R/iw-vita-$N.vpk" ] || { echo "missing $R/iw-vita-$N.vpk (save the VPK from the chat there first)"; exit 1; }

step "clearing anything left uncertain"
$VA session recover >/dev/null 2>&1
$VA app close $TID >/dev/null 2>&1

step "uploading build $N"
for try in 1 2 3; do
  $VA fs upload --overwrite --yes --transfer-state /tmp/iwup$N.json "$R/iw-vita-$N.vpk" ux0:data/iw-$N.vpk | tail -1 | tee "$OUT/upload.json"
  grep -q '"status": *"ok"' "$OUT/upload.json" && break
  $VA session recover
done
grep -q '"status": *"ok"' "$OUT/upload.json" || { echo "upload failed, stopping"; exit 1; }

step "installing (tap OK on the Vita if it asks)"
$VA app install --yes --timeout 300 ux0:data/iw-$N.vpk | tail -1 | tee "$OUT/install.json"
if grep -q '"failed"' "$OUT/install.json"; then
  echo "The install failed. If it says -28936, the Vita's installer is out of memory: restart the Vita, start"
  echo "serve again in the other tab, and run this script again."
  exit 1
fi

step "movies on the Vita (only those not sent before: the first time about 400 MB, a few minutes)"
if [ -f "$R/iwmovies.sh" ]; then
  bash "$R/iwmovies.sh" || echo "  (some did not go: those play the old way for now; the next run sends them)"
else
  echo "  (no iwmovies.sh next to this script)"
fi

step "checking for the shader compiler on the Vita (libshacccg.suprx)"
rm -f "$OUT/shacccg.txt"
for d in ur0:data ur0:data/external; do
  echo "--- $d" >> "$OUT/shacccg.txt"
  $VA fs list "$d" >> "$OUT/shacccg.txt" 2>&1
  echo >> "$OUT/shacccg.txt"
done
if grep -iq 'libshacccg' "$OUT/shacccg.txt"; then echo "  found libshacccg.suprx"; else echo "  libshacccg.suprx not seen in ur0:data (the game's log will confirm)"; fi

step "starting the game for $SECS seconds"
$VA app launch $TID | tail -1
n=0
for t in $(seq 10 10 "$SECS"); do
  sleep 10
  n=$((n + 1))
  [ $((n % 2)) -eq 0 ] && $VA screen capture --output "$OUT/cap$n.jpg" >/dev/null 2>&1 && echo "capture at ${t}s"
done

step "closing the game and fetching the log"
$VA app close $TID | tail -1
sleep 2
$VA fs download ux0:data/iw/log.txt "$OUT/log-full.txt" | tail -1
python3 - "$OUT/log-full.txt" "$OUT/log-$N.txt" <<'PY'
import sys
lines = open(sys.argv[1], errors="replace").read().split("\n")
start = max([i for i, l in enumerate(lines) if "new run" in l] or [0])
open(sys.argv[2], "w").write("\n".join(lines[start:]))
PY
rm -f "$OUT/log-full.txt"
$VA fs list ux0:data >/dev/null 2>&1
cd "$R" && rm -f "test-$N.zip" && python3 -c "import shutil; shutil.make_archive('test-$N', 'zip', 'test-$N')"
step "done: attach $R/test-$N.zip in the chat"
