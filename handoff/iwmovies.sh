#!/usr/bin/env bash
# Puts the movies on the Vita (needs `python3 client/vita_agent.py serve` in another tab):
#     bash iwmovies.sh
# They are the game's SFD movies converted to MP4 (iw-results/movies), which the Vita's hardware video decoder
# plays; they go to ux0:data/iw/movies. A movie the game cannot find there plays the old, slow way.
# movies/hd (build 196, tools/conv_hd.py: the cutscenes at 960 x 544 from a sharper recording, with the game's own
# sound) go to ux0:data/iw/movies/hd; the game plays those first.
# What was sent is recorded (name and size in ~/iwmovies-sent.txt): running it again sends only what is missing
# or changed. iwtest.sh runs it before each test.
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
M="$HERE/movies"
ls "$M"/*.mp4 >/dev/null 2>&1 || { echo "no movies in $M"; exit 0; }
cd ~/vita-agent-use || { echo "no ~/vita-agent-use"; exit 1; }
VA="python3 client/vita_agent.py"
SENT=~/iwmovies-sent.txt
touch "$SENT"
todo=()
# (build 202) the HD ones (movies/hd) only over USB, iw-movies-usb.sh: over Wi-Fi the big ones time out in their
# verify (r197e); IW_MOVIES_WIFI_HD=1 sends them here too
hdw=()
[ "${IW_MOVIES_WIFI_HD:-0}" = 1 ] && hdw=("$M"/hd/*.mp4)
hdmiss=0
for f in "$M"/hd/*.mp4; do
  [ -f "$f" ] || continue
  grep -qx "${f#$M/} $(stat -c %s "$f")" "$SENT" || hdmiss=$((hdmiss + 1))
done
[ "$hdmiss" -gt 0 ] && [ ${#hdw[@]} -eq 0 ] && echo "movies: $hdmiss HD cutscenes not on the Vita yet (not sent over Wi-Fi): bash iw-movies-usb.sh"
# the opening first (it is the one seen at every start), then the rest
for pass in first rest; do
  for f in "$M"/*.mp4 "${hdw[@]}"; do
    [ -f "$f" ] || continue
    name=${f#$M/}
    case "$pass:$name" in first:OPENING*|first:hd/OPENING*|rest:*) ;; *) continue ;; esac
    [ "$pass" = rest ] && case "$name" in OPENING*|hd/OPENING*) continue ;; esac
    grep -qx "$name $(stat -c %s "$f")" "$SENT" || todo+=("$f")
  done
done
[ ${#todo[@]} -eq 0 ] && { echo "movies: all on the Vita already"; exit 0; }
mb=0
for f in "${todo[@]}"; do mb=$((mb + $(stat -c %s "$f") / 1048576)); done
echo "movies: sending ${#todo[@]} files ($mb MB) to ux0:data/iw/movies"
$VA fs mkdir --yes ux0:data/iw >/dev/null 2>&1
$VA fs mkdir --yes ux0:data/iw/movies >/dev/null 2>&1
$VA fs mkdir --yes ux0:data/iw/movies/hd >/dev/null 2>&1
sent=0
failed=0
for f in "${todo[@]}"; do
  name=${f#$M/}
  size=$(stat -c %s "$f")
  # (sent from a copy in WSL's /tmp: OneDrive can touch files in its folders while they are read)
  cp -f "$f" /tmp/iwmovie.mp4 || { echo "cannot copy $name"; failed=$((failed + 1)); continue; }
  ok=0
  # (the client wants a transfer state: the same one for the first two tries, which resume, a fresh one after)
  ST=/tmp/iwmovie-st-$$.json
  rm -f "$ST"
  for try in 1 2 3; do
    [ "$try" = 3 ] && rm -f "$ST"
    $VA fs upload --overwrite --yes --transfer-state "$ST" /tmp/iwmovie.mp4 "ux0:data/iw/movies/$name" > /tmp/iwmovie.json 2>&1
    if grep -Eq '"status": *"ok"|"complete": *true' /tmp/iwmovie.json; then ok=1; break; fi
    $VA session recover >/dev/null 2>&1
  done
  rm -f "$ST"
  if [ "$ok" = 1 ]; then
    grep -v "^$name " "$SENT" > "$SENT.tmp"; echo "$name $size" >> "$SENT.tmp"; mv -f "$SENT.tmp" "$SENT"
    sent=$((sent + 1))
    echo "  $name ($((size / 1048576)) MB) sent"
  else
    failed=$((failed + 1))
    echo "  $name FAILED: $(tail -1 /tmp/iwmovie.json)"
  fi
done
rm -f /tmp/iwmovie.mp4
echo "movies: $sent sent, $failed failed"
[ "$failed" = 0 ]
