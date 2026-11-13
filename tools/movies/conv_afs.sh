#!/bin/bash
# The stage-select preview movies (SFD files 1113-1125 in DATA_CMN.AFS, the game's AFS partition 0; MPEG-1,
# 224x224, no sound) to MP4, named AFS0_<file>.mp4 (runtime/movie.c looks for that name)
ISO="${ISO:-$HOME/mnt/Dragon Ball Z - Infinite World/Dragon Ball Z - Infinite World (USA).iso}"
OUT="${OUT:-$HOME/mnt/Dragon Ball Z - Infinite World/iw-results/movies}"
AFS_LBA=${AFS_LBA:-300185}   # /USR/DATA_CMN.AFS on the USA disc
for fid in $(seq 1113 1125); do
  [ -s "$OUT/AFS0_$fid.mp4" ] && continue
  python3 - "$ISO" $fid $AFS_LBA <<'PY'
import sys,struct
f=open(sys.argv[1],'rb'); base=int(sys.argv[3])*2048; fid=int(sys.argv[2])
f.seek(base+8+fid*8); o,s=struct.unpack('<II',f.read(8))
f.seek(base+o); open('/tmp/afs.sfd','wb').write(f.read(s))
PY
  ffmpeg -nostdin -hide_banner -loglevel error -y -i /tmp/afs.sfd -map 0:v:0 -an -c:v libx264 -preset veryfast -crf 20 -pix_fmt yuv420p -profile:v main -level 3.1 -movflags +faststart /tmp/afs.mp4 \
    && mv /tmp/afs.mp4 "$OUT/AFS0_$fid.mp4" && echo "AFS0_$fid $(stat -c %s "$OUT/AFS0_$fid.mp4")"
done
rm -f /tmp/afs.sfd
