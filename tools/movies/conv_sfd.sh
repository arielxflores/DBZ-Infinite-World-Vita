#!/bin/bash
# The game's SFD movies (MPEG-2 + ADX) out of the disc image into MP4 (H.264 + AAC) for the Vita's hardware decoder.
# BASE.mp4 carries audio channel 0; a movie with a second audio channel (Japanese / English) also gets BASE_1.mp4.
# sfdlist.txt: "<lba> <size> <NAME.SFD>" per movie (the disc's /USR/*.SFD files).
# Runs for at most about BUDGET seconds per call (starts no new movie after that); run again to continue.
ISO="${ISO:-$HOME/mnt/Dragon Ball Z - Infinite World/Dragon Ball Z - Infinite World (USA).iso}"
OUT="${OUT:-$HOME/mnt/Dragon Ball Z - Infinite World/iw-results/movies}"
LIST="${LIST:-$HOME/sfdlist.txt}"
BUDGET=${BUDGET:-100}
T0=$(date +%s)
mkdir -p "$OUT"
V="-c:v libx264 -preset veryfast -crf 21 -maxrate 3500k -bufsize 7000k -pix_fmt yuv420p -profile:v main -level 3.1 -r 30 -vsync cfr"
A="-c:a aac -b:a 160k -ac 2 -ar 48000"
while read lba size name; do
  base="${name%.SFD}"
  [ -s "$OUT/$base.mp4" ] && { [ -e "$OUT/$base.na" ] || [ -s "$OUT/${base}_1.mp4" ]; } && continue
  [ $(( $(date +%s) - T0 )) -ge $BUDGET ] && { echo "budget used, run again"; exit 0; }
  echo "$(date +%T) $name"
  dd if="$ISO" bs=2048 skip=$lba count=$(( (size + 2047) / 2048 )) of="$HOME/cur.sfd" status=none
  na=$(ffprobe -v error -select_streams a -show_entries stream=index -of csv=p=0 "$HOME/cur.sfd" | wc -l)
  if [ ! -s "$OUT/$base.mp4" ]; then
    ffmpeg -nostdin -hide_banner -loglevel error -y -i "$HOME/cur.sfd" -map 0:v:0 -map 0:a:0? $V $A -movflags +faststart "$HOME/cur.mp4" \
      && mv "$HOME/cur.mp4" "$OUT/$base.mp4" || { echo "FAILED $name"; continue; }
  fi
  if [ "$na" -ge 2 ]; then
    ffmpeg -nostdin -hide_banner -loglevel error -y -i "$OUT/$base.mp4" -i "$HOME/cur.sfd" -map 0:v:0 -c:v copy -map 1:a:1 $A -movflags +faststart "$HOME/cur.mp4" \
      && mv "$HOME/cur.mp4" "$OUT/${base}_1.mp4" || echo "FAILED $name channel 1"
  else
    : > "$OUT/$base.na"
  fi
  echo "$(date +%T) $name done, $na audio: $(ls -l "$OUT/$base"*.mp4 | awk '{printf "%s ", $5}')"
done < "$LIST"
rm -f "$HOME/cur.sfd"
echo ALL DONE
