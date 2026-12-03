#!/usr/bin/env bash
# One test round of the Infinite World port on the Vita:
#     bash iwtest.sh <build number> [seconds to let it run, default 180] [results name, default the build number]
#                    [settings file: put on the Vita as ux0:data/iw/env.txt for this run (iw-auto.sh's rounds)]
# IW_PROF="DELAY SECONDS [CORES]" also takes a CPU profile: Grarak's psp2prof samples every core SECONDS long from
# DELAY s after the launch (at most 30 s), into test-<name>/prof-<name>.p2pf. Over Wi-Fi: the psp2prof the BT3 chat
# made Wi-Fi capable (PSP2PROF0, put on the Vita by bt3profwifi.sh) takes its request from and writes its capture to
# the memory card, ux0:data/psp2prof, so no USB cable is needed and the Vita can charge from the wall; retail-cp must
# still be installed.
# IW_PROF_USB=1: the USB way instead (psp2-tooling's link, as bt3prof.sh: usbipd attach and sudo).
# The VPK is expected as iw-results/iw-vita-<N>.vpk. Needs `python3 client/vita_agent.py serve` running in
# another tab, and the disc image on the Vita (iwdisc.sh puts it there, once).
# Uploads and installs the build, starts it, takes captures while it runs, closes it, fetches the log (only
# this run's part) and zips everything for the chat.
set -u
N="${1:-}"
[ -z "$N" ] && { echo "give the build number, e.g. bash iwtest.sh 1"; exit 1; }
SECS="${2:-180}"
LABEL="${3:-$N}"
ENVF="${4:-}"
R="/mnt/c/Users/<user>/Desktop/Dragon Ball Z - Infinite World/iw-results"
TID=DBIW00001
cd ~/vita-agent-use || { echo "no ~/vita-agent-use"; exit 1; }
VA="python3 client/vita_agent.py"
# (what the client means by an uncertain command, for the chat: queue/va-diag.txt)
{ echo "== grep uncertain"; grep -rn -i "uncertain" client/ 2>/dev/null | head -40
  echo "== recover's code"; f=$(grep -rln "def .*recover" client/ 2>/dev/null | head -3); echo "$f"
  for x in $f; do grep -n -A40 "def .*recover" "$x" | head -120; done
  echo "== state files"; ls -la ~/.vita-agent* ~/.config/vita-agent* client/*.json state* 2>/dev/null | head -20
  echo "== help"; $VA --help 2>&1 | head -40; $VA server --help 2>&1 | head -20; $VA server status 2>&1 | head -20
  # (build 244: r243a / r243b's uploads timed out committing a package 283 KB larger than 242's: where the reply's
  #  time limit is set, and the upload command's options)
  echo "== response timeouts"; grep -rn -i "response timed out\|timed out\|timeout *=\|TIMEOUT" client/*.py 2>/dev/null | head -60
  echo "== fs upload --help"; $VA fs upload --help 2>&1 | head -40; } > "$R/queue/va-diag.txt" 2>&1
# a small file to the Vita (with its own transfer state: the client wants one; the answer kept in $OUT/uploads.log)
up() {
  local st="/tmp/iwst-$$-$RANDOM.json" r
  rm -f "$st"
  $VA fs upload --overwrite --yes --transfer-state "$st" "$1" "$2" > /tmp/iwup-$$.txt 2>&1
  r=$?
  { echo "== $1 -> $2 (rc $r)"; tail -2 /tmp/iwup-$$.txt; } >> "${OUT:-/tmp}/uploads.log" 2>/dev/null
  rm -f "$st"
  grep -Eq '"status": *"ok"|"complete": *true' /tmp/iwup-$$.txt
}
OUT="$R/test-$LABEL"
mkdir -p "$OUT"
rm -f "$OUT/vita-files.txt"
step() { echo; echo "== $*"; }
[ -f "$R/iw-vita-$N.vpk" ] || { echo "missing $R/iw-vita-$N.vpk (save the VPK from the chat there first)"; exit 1; }

# psp2-tooling (the profiler's link; the same one bt3prof.sh starts, so the two share it)
# (the project files moved off OneDrive: the local Documents copy first)
PT=/mnt/c/Users/<user>/Documents/vita-agent-use/bt3-prof/psp2-tooling
[ -f "$PT/devkit/deci4p_host.py" ] || PT=/mnt/c/Users/<user>/OneDrive/Documents/vita-agent-use/bt3-prof/psp2-tooling
PWORK=$HOME/.bt3prof; PHOST0=$PWORK/host0; PSOCK=$PWORK/deci4p.sock
link_up() { [ -S "$PSOCK" ] && pgrep -f "deci4p_host.py --usb --host0 $PHOST0 " > /dev/null; }

# (the Vita restarted or turned off and on since the last round: wait up to 5 minutes for serve to see it again)
for i in $(seq 1 60); do $VA server status 2>/dev/null | grep -q '"connected": *true' && break; [ "$i" = 1 ] && echo "waiting for the Vita to be connected"; sleep 5; done
$VA session recover > /dev/null 2>&1

# IW_REBOOT=1 in the round's settings: the Vita restarted first (a clean start: no profiler or other leftovers)
if [ -n "$ENVF" ] && grep -q '^IW_REBOOT=1' "$ENVF" 2>/dev/null; then
  step "restarting the Vita first (about 2 minutes)"
  $VA session recover > /dev/null 2>&1
  $VA system reboot 2>&1 | tail -1 | cut -c1-160
  sleep 60
  for i in $(seq 1 60); do $VA server status 2>/dev/null | grep -q '"connected": *true' && break; sleep 5; done
  sleep 15
  $VA session recover > /dev/null 2>&1
  $VA server status 2>/dev/null | grep -q '"connected": *true' && echo "  back" || echo "  the Vita did not come back yet (the round goes on)"
fi

step "clearing anything left uncertain"
$VA session recover >/dev/null 2>&1
$VA app close $TID >/dev/null 2>&1
# (in retail-cp's development mode a crashed game stays stopped and blocks the next launch: ended over the link)
link_up && python3 "$PT/devkit/psp2_input.py" "$PSOCK" kill $TID > /dev/null 2>&1

# (a build already installed by an earlier round is not sent again: queue/installed.md5)
SUM=$(md5sum "$R/iw-vita-$N.vpk" | cut -d' ' -f1)
if [ "$(cat "$R/queue/installed.md5" 2>/dev/null)" = "$SUM" ] && [ "${IW_FORCE_INSTALL:-0}" != 1 ]; then
  step "build $N is installed already (same package as the last round's): not sent again"
else
step "uploading build $N"
# (sent from a copy in WSL's own /tmp: OneDrive can touch the file in the synced folder mid-transfer, which the
# uploader reports as "Upload source changed")
SRC="/tmp/iw-vita-$N.vpk"
cp -f "$R/iw-vita-$N.vpk" "$SRC" || { echo "cannot copy the VPK to $SRC"; exit 1; }
echo "md5 $SUM"
upload_vpk() {
  ST="/tmp/iwup$N-local-$$.json"   # (a fresh transfer state each run: an old one can belong to an earlier pairing)
  rm -f "$ST"
  ok=0
  for try in 1 2 3 4; do
    if [ "$try" -le 2 ]; then
      $VA fs upload --overwrite --yes --transfer-state "$ST" "$SRC" ux0:data/iw-$N.vpk > "$OUT/upload.json" 2>&1
    else   # (then from a fresh resume state: the client wants one now; an uncertain command recovered first)
      { echo "== recover (try $try)"; $VA session recover 2>&1 | tail -5; $VA session --help 2>&1 | tail -15; $VA session recover --help 2>&1 | tail -15; } >> "$OUT/recover.txt" 2>&1
      sleep 5
      rm -f "$ST"
      $VA fs upload --overwrite --yes --transfer-state "$ST" "$SRC" ux0:data/iw-$N.vpk > "$OUT/upload.json" 2>&1
    fi
    tail -1 "$OUT/upload.json" | cut -c1-200
    # done: a plain upload ends with "status": "ok", a resumed one with "complete": true
    if grep -Eq '"status": *"ok"|"complete": *true' "$OUT/upload.json"; then ok=1; break; fi
    # (build 247: the client waits 20 s for each of the Vita's replies (client/server.py, timeout=20); committing a
    #  ~14.5 MB package takes ~19 s there (242c's 18.7 s) and goes on after the client gives up: r243a-r246a's
    #  "failed during commit" left the file whole on the Vita. So: the pending command recovered after a wait, and
    #  the file looked for at its full size)
    if grep -q 'failed during commit' "$OUT/upload.json"; then
      sleep 25
      $VA session recover > "$OUT/recover-commit.json" 2>&1
      if grep -Eq '"complete": *true' "$OUT/recover-commit.json"; then
        echo "  the commit finished on the Vita after the client's wait (recovered)"; ok=1; break
      fi
      SIZE=$(stat -c %s "$SRC")
      if $VA fs list ux0:data 2>/dev/null | grep -q "\"name\":\"iw-$N.vpk\",\"kind\":\"file\",\"bytes\":\"$SIZE\""; then
        echo "  the commit finished on the Vita after the client's wait: ux0:data/iw-$N.vpk is there whole ($SIZE bytes)"; ok=1; break
      fi
    fi
    grep -q 'pairing credentials' "$OUT/upload.json" && rm -f "$ST"
    $VA session recover >/dev/null 2>&1
  done
  rm -f "$ST"
}
reboot_vita() {   # (restart and wait for serve to see the Vita again)
  echo "restarting the Vita (about 2 minutes)"
  $VA session recover > /dev/null 2>&1
  $VA system reboot 2>&1 | tail -1 | cut -c1-160
  sleep 60
  for i in $(seq 1 60); do $VA server status 2>/dev/null | grep -q '"connected": *true' && break; sleep 5; done
  sleep 15
  $VA session recover > /dev/null 2>&1
}
usb_vpk() {   # (over the profiler's USB link when it is up, as iw-usb.sh sends a build: faster and steadier than Wi-Fi)
  ok=0
  { [ -S "$PSOCK" ] && grep -aq 'protocol 0x80030007' "$PWORK/deci4p.log" 2>/dev/null && link_up; } || return 0
  { mkdir -p "$PHOST0/iwvita" && cp -f "$SRC" "$PHOST0/iwvita/iw-vita-$N.vpk"; } 2>/dev/null || return 0
  local ck="[retail-cp] copy host0:/iwvita/iw-vita-$N.vpk ux0:data/iw-$N.vpk:" before start line
  before=$(grep -acF "$ck" "$PWORK/tty.log" 2>/dev/null)
  echo "over USB (the profiler's link is up)"
  python3 "$PT/devkit/psp2_input.py" "$PSOCK" power copy "host0:/iwvita/iw-vita-$N.vpk" "ux0:data/iw-$N.vpk" > /dev/null 2>&1
  start=$(date +%s)
  while [ $(( $(date +%s) - start )) -lt 180 ]; do
    if [ "$(grep -acF "$ck" "$PWORK/tty.log" 2>/dev/null)" -gt "${before:-0}" ]; then
      line=$(grep -aF "$ck" "$PWORK/tty.log" | tail -1 | tr -d '\0')
      case $line in *": 0x00000000 "*) ok=1; echo "  copied in $(( $(date +%s) - start )) s" ;; *) echo "  the Vita says: ${line#*\[retail-cp\] }" ;; esac
      break
    fi
    link_up || break
    sleep 0.3
  done
  rm -f "$PHOST0/iwvita/iw-vita-$N.vpk"
  [ "$ok" = 1 ] || echo "  not copied over USB: over Wi-Fi instead"
}
usb_vpk
[ "$ok" = 1 ] || upload_vpk
if [ "$ok" != 1 ]; then
  echo "upload failed, stopping"
  if grep -q 'pairing credentials' "$OUT/upload.json"; then
    echo "The Vita link's pairing is not the one this client has now (another tab may have paired again since serve"
    echo "started): stop serve in its tab (Ctrl+C), start it again (python3 client/vita_agent.py serve), rerun this."
  fi
  exit 1
fi

step "installing (tap OK on the Vita if it asks)"
for itry in 1 2; do
  $VA app install --yes --timeout 300 ux0:data/iw-$N.vpk | tail -1 | tee "$OUT/install.json" | cut -c1-200
  grep -q '"failed"' "$OUT/install.json" || break
  if [ "$itry" = 1 ] && grep -q -- '-28936' "$OUT/install.json"; then
    # (the Vita's installer out of memory, as after a profiler or many installs: restart, send again, retry once)
    reboot_vita
    upload_vpk
  else
    echo "The install failed."
    exit 1
  fi
done
grep -q '"failed"' "$OUT/install.json" && { echo "The install failed after a restart too."; exit 1; }
echo "$SUM" > "$R/queue/installed.md5"
$VA fs trash --yes ux0:data/iw-$N.vpk > /dev/null 2>&1
fi

step "looking for the disc image on the Vita"
# (the game takes ux0:data/iw/disc.iso, else the first .iso in ux0:data/iw, ux0:data, ux0: or ux0:iso)
for d in ux0:data/iw ux0:data ux0: ux0:iso; do
  echo "--- $d" >> "$OUT/vita-files.txt"
  $VA fs list "$d" >> "$OUT/vita-files.txt" 2>&1
  echo >> "$OUT/vita-files.txt"
done
grep -io '[^"/]*\.iso' "$OUT/vita-files.txt" | sort -u | sed 's/^/  found: /'
grep -iq '\.iso' "$OUT/vita-files.txt" || echo "  (no .iso seen in those folders: the game will say what it finds in its log)"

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

PROF="${IW_PROF:-}"
prof_ok=0
if [ -n "$PROF" ] && [ "${IW_PROF_USB:-0}" != 1 ]; then
  read -r PD PS PC <<< "$PROF"
  PD=${PD:-150}; PS=${PS:-20}; PC=${PC:-0x7}
  [ "$PS" -gt 30 ] && PS=30   # (as bt3profwifi.sh: at most 30 s a capture)
  step "the profiler over Wi-Fi (psp2prof: $PS s from $PD s after the launch, cores $PC)"
  $VA session recover > /dev/null 2>&1
  $VA app launch PSP2PROF0 > /dev/null 2>&1
  sleep 5
  $VA app close PSP2PROF0 > /dev/null 2>&1
  rm -f /tmp/iwprof-status.txt
  $VA fs download ux0:data/psp2prof/status.txt /tmp/iwprof-status.txt > /dev/null 2>&1
  if grep -q 'ready\|done\|capturing\|failed\|refused' /tmp/iwprof-status.txt 2>/dev/null; then
    echo "  profiler: $(tr -d '\r\n' < /tmp/iwprof-status.txt)"
    prof_ok=2
    PNAME=$(printf %s "$LABEL" | tr -cd 'A-Za-z0-9')
    $VA fs trash --yes "ux0:data/psp2prof/$PNAME.p2pf" > /dev/null 2>&1
    [ $((PD + PS + 40)) -gt "$SECS" ] && SECS=$((PD + PS + 40))
  else
    echo "  the Wi-Fi profiler did not answer: it is installed by BT3's bt3profwifi.sh (run it once, it restarts the"
    echo "  Vita), and loaded after a restart. No profile this run."
  fi
elif [ -n "$PROF" ]; then
  read -r PD PS PC <<< "$PROF"
  PD=${PD:-150}; PS=${PS:-20}; PC=${PC:-0x7}
  step "the profiler over USB (psp2prof: $PS s from $PD s after the launch, cores $PC)"
  [ -t 0 ] && ! sudo -n true 2>/dev/null && { echo "  your Ubuntu password, for the profiler's USB link:"; sudo -v; }
  if [ ! -f "$PT/profile/psp2prof.py" ]; then
    echo "  no psp2-tooling at $PT: no profile this run"
  elif ! lsusb -d 054c:04cd > /dev/null 2>&1; then
    echo "  the Vita's USB (054c:04cd) is not in WSL: in PowerShell as administrator run"
    echo "    usbipd attach --wsl --auto-attach --hardware-id 054c:04cd"
    echo "  no profile this run"
  elif ! sudo -n true 2>/dev/null; then
    echo "  sudo has no password yet (run sudo -v first, or start iw-auto.sh again): no profile this run"
  else
    mkdir -p "$PHOST0"
    if ! link_up; then
      sudo pkill -f "deci4p_host.py --usb --host0 $PHOST0 " 2>/dev/null
      sudo rm -f "$PSOCK" "$PWORK/deci4p.log" "$PWORK/tty.log"
      sudo python3 -u "$PT/devkit/deci4p_host.py" --usb --host0 "$PHOST0" --control "$PSOCK" --log-dir "$PWORK" \
        > "$PWORK/deci4p.out" 2>&1 &
      # (LOADP, 0x24000, starts apps; DRFP, 0x11100, is host0:, where psp2prof writes)
      for i in $(seq 1 600); do
        [ -S "$PSOCK" ] && grep -aq 'protocol 0x24000' "$PWORK/deci4p.log" 2>/dev/null && grep -aq 'protocol 0x11100' "$PWORK/deci4p.log" 2>/dev/null && break
        sleep 0.2
      done
    fi
    if [ -S "$PSOCK" ] && grep -aq 'protocol 0x11100' "$PWORK/deci4p.log" 2>/dev/null; then
      sudo chmod 666 "$PSOCK"
      python3 "$PT/devkit/psp2_input.py" "$PSOCK" launch PSP2PROF0 > /dev/null 2>&1
      sleep 4
      grep -a '\[psp2prof\]' "$PWORK/tty.log" 2>/dev/null | tail -1 | cut -c1-160
      prof_ok=1
      [ $((PD + PS + 20)) -gt "$SECS" ] && SECS=$((PD + PS + 20))
    else
      echo "  no DECI4p link (is retail-cp loaded on the Vita?): no profile this run"
      tail -3 "$PWORK/deci4p.out" 2>/dev/null
    fi
  fi
fi

step "starting the game for $SECS seconds"
# (the game's settings for this run: env.txt, empty unless a settings file was given)
EMPTY="/tmp/iw-env-empty.txt"; echo "# no settings" > "$EMPTY"
if [ -n "$ENVF" ] && [ -f "$ENVF" ]; then
  cp -f "$ENVF" "/tmp/iw-env-$$.txt"
  # (three tries: right after the Wi-Fi profiler's launch the first upload timed out, r167d / r167e)
  sent=0
  for try in 1 2 3; do
    if up "/tmp/iw-env-$$.txt" ux0:data/iw/env.txt; then sent=1; break; fi
    sleep 5; $VA session recover > /dev/null 2>&1; sleep 2
  done
  if [ "$sent" = 1 ]; then echo "  settings: $(tr '\n' ' ' < "$ENVF")"
  else echo "  SETTINGS NOT SENT (see uploads.log): $(tr '\n' ' ' < "$ENVF")"; fi
  rm -f "/tmp/iw-env-$$.txt"
else
  up "$EMPTY" ux0:data/iw/env.txt || echo "  (the empty settings file was not sent: see uploads.log)"
fi
$VA session recover > /dev/null 2>&1
$VA app launch $TID | tail -1
PJOB=
if [ "$prof_ok" = 1 ]; then
  PNAME=$(printf %s "$LABEL" | tr -cd 'A-Za-z0-9')
  rm -f "$PHOST0/psp2prof/$PNAME.p2pf" 2>/dev/null
  ( sleep "$PD"; echo "profiling $PS s"
    python3 "$PT/profile/psp2prof.py" "$PHOST0" --seconds "$PS" --hz 1000 --cores "$PC" --name "$PNAME" --timeout 60 \
      > "$OUT/psp2prof.txt" 2>&1
    cp -f "$PHOST0/psp2prof/$PNAME.p2pf" "$OUT/prof-$PNAME.p2pf" 2>/dev/null && echo "profile: prof-$PNAME.p2pf" ) &
  PJOB=$!
fi
n=0
preq=0
for t in $(seq 10 10 "$SECS"); do
  sleep 10
  n=$((n + 1))
  if [ "$prof_ok" = 2 ] && [ "$preq" = 0 ] && [ "$t" -ge "$PD" ]; then   # (Wi-Fi: the request, PS seconds of sampling)
    printf 'seconds=%s hz=1000 cores=%s name=%s\n' "$PS" "$PC" "$PNAME" > /tmp/iwprof-req.txt
    # (written beside it, then renamed: the profiler never reads half a request; each step's answer kept in
    # prof-request.log)
    PL="$OUT/prof-request.log"
    # (build 194: three tries, the session recovered between: r194m's upload failed once over Wi-Fi, no profile)
    { for try in 1 2 3; do
        rm -f /tmp/iwprof-req.json
        echo "== upload at ${t}s (try $try)"; $VA fs upload --overwrite --yes --transfer-state /tmp/iwprof-req.json /tmp/iwprof-req.txt ux0:data/psp2prof/request.tmp 2>&1 | tail -2
        echo "== move"; mvo=$($VA fs move --yes ux0:data/psp2prof/request.tmp ux0:data/psp2prof/request 2>&1 | tail -2); echo "$mvo"
        echo "$mvo" | grep -q '"status":"ok"' && break
        $VA session recover > /dev/null 2>&1; sleep 2
      done
      sleep 3; echo "== the folder 3 s later"; $VA fs list ux0:data/psp2prof 2>&1 | tail -3
      rm -f /tmp/iwprof-st.txt; $VA fs download ux0:data/psp2prof/status.txt /tmp/iwprof-st.txt > /dev/null 2>&1
      echo "== status: $(tr -d '\r\n' < /tmp/iwprof-st.txt 2>/dev/null)"; } >> "$PL"
    if grep -q 'capturing' /tmp/iwprof-st.txt 2>/dev/null; then echo "profiling $PS s (from ${t}s)"
    else echo "the profiler has not taken the request yet ($(tr -d '\r\n' < /tmp/iwprof-st.txt 2>/dev/null)); see prof-request.log"; fi
    preq=$t
  fi
  if [ "$prof_ok" = 2 ] && [ "$preq" -gt 0 ] && [ "$t" -ge $((preq + PS + 10)) ] && [ ! -s "$OUT/prof-$PNAME.p2pf" ]; then
    if $VA fs list ux0:data/psp2prof 2>/dev/null | grep -q "$PNAME.p2pf"; then
      $VA fs download "ux0:data/psp2prof/$PNAME.p2pf" "$OUT/prof-$PNAME.p2pf" > /dev/null 2>&1 &&
        echo "profile: prof-$PNAME.p2pf ($(stat -c %s "$OUT/prof-$PNAME.p2pf") bytes)"
      $VA fs download ux0:data/psp2prof/status.txt "$OUT/psp2prof-status.txt" > /dev/null 2>&1
      [ -s "$OUT/prof-$PNAME.p2pf" ] && $VA fs trash --yes "ux0:data/psp2prof/$PNAME.p2pf" > /dev/null 2>&1
    fi
  fi
  [ $((n % 2)) -eq 0 ] && $VA screen capture --output "$OUT/cap$n.jpg" >/dev/null 2>&1 && echo "capture at ${t}s"
done

[ -n "$PJOB" ] && wait "$PJOB"
if [ "$prof_ok" = 2 ] && [ ! -s "$OUT/prof-$PNAME.p2pf" ]; then
  $VA fs download ux0:data/psp2prof/status.txt "$OUT/psp2prof-status.txt" > /dev/null 2>&1
  { echo "== at the end: the folder"; $VA fs list ux0:data/psp2prof 2>&1 | tail -3; } >> "$OUT/prof-request.log"
  echo "no profile came back; the plugin's last word: $(tr -d '\r\n' < "$OUT/psp2prof-status.txt" 2>/dev/null)"
fi
[ "$prof_ok" = 1 ] && grep -a '\[psp2prof\]' "$PWORK/tty.log" 2>/dev/null | tail -4 > "$OUT/psp2prof-tty.txt"

step "closing the game and fetching the log (and a crash dump if there is a new one)"
$VA app close $TID | tail -1
link_up && python3 "$PT/devkit/psp2_input.py" "$PSOCK" kill $TID > /dev/null 2>&1
sleep 2
bash "$R/iwlog.sh" "$LABEL"
# (build 205) an instrumented build's profile (a round with IW_PGO_SECS in its settings): ux0:data/iw/iw.profraw
if [ -n "$ENVF" ] && grep -q '^IW_PGO' "$ENVF" 2>/dev/null; then
  $VA fs download ux0:data/iw/iw.profraw "$OUT/iw-$LABEL.profraw" > /dev/null 2>&1 &&
    echo "profile: $OUT/iw-$LABEL.profraw ($(stat -c %s "$OUT/iw-$LABEL.profraw") bytes)" || echo "profile: none written"
fi
# (build 194: a profile that came back without the game in it said so nowhere, r168d: checked here, one line)
if [ -n "${PNAME:-}" ] && [ -s "$OUT/prof-$PNAME.p2pf" ] && [ -f "$R/tools/p2pf_check.py" ]; then
  python3 "$R/tools/p2pf_check.py" "$OUT/prof-$PNAME.p2pf" | tee "$OUT/prof-check.txt"
fi
[ -n "$ENVF" ] && up "$EMPTY" ux0:data/iw/env.txt
step "done: $R/test-$LABEL"
