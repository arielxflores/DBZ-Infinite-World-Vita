#!/usr/bin/env python3
"""conv_hd.py: the cutscenes again, sharper, from a recording of all of them at a higher resolution (build 196).

The recording it was made for (1440 x 1080, 60 frames a second, 29:06) is the
game's 24 SFD movies one after another, upscaled, with a made-up frame between each two real ones (made-up frames
lose small fast things, such as flying rocks), and now and then one of a movie's frames missing (its timing slips by a
frame: FD07 at 30 s, FD08B at 10 s, FD12 at 70 s). So each movie is found in it by its sound (its English channel
against the video's: align), then each of the movie's own frames (its MP4 copy's, 30 a second) is matched to one of the
video's (map: the closest picture along a path that goes two of the video's frames a frame and steps otherwise only
where the pictures say so), and those frames, the movie's count of them, are scaled to the Vita's screen (960 x 544,
stretched, as the port shows movies) and given the movie's own sound (each language's copy: BASE.mp4 channel 0,
BASE_1.mp4 channel 1): the timing, subtitles and both languages as the game's. Out: <out>/BASE.mp4 and BASE_1.mp4 (the
port's movies/hd folder). The pictures in parts of at most PART frames (a device_bash call ends at 180 s), joined;
stops starting work after BUDGET seconds: run again to go on. State in <work>.
  python3 conv_hd.py VIDEO ORIG_MOVIES_DIR OUT_DIR WORK_DIR [BUDGET]"""
import json, os, subprocess, sys, time
import numpy as np

NAMES = ('OPENING2 FD01A FD01B FD02 FD03 FD04 FD05 FD06 FD07 FD08A FD08B FD09 FD10 FD11 FD12 FD13 FD14 FD15 FD16 '
         'FD17 FD18 FD19 FD20 ENDING').split()
PART = 2400
OW, OH = 960, 544
CRF = os.environ.get('CRF', '21')
# (build 202) one reference picture and no B-pictures: the Vita's movie player then asks 3 + 11 + 1 MB of physically
# contiguous memory for a 960 x 544 movie, within the app's 16 MB (r199i); as made in build 196 (x264 medium: 3
# references, B-pictures in a pyramid) 3 + 14 + 1, refused (r199bz), and with B-pictures but no pyramid 3 + 13 + 1
# (r199j). X264P= the x264 options instead.
X264P = os.environ.get('X264P', 'ref=1:bframes=0')
V = ['-c:v', 'libx264', '-preset', 'medium', '-crf', CRF, '-maxrate', '5000k', '-bufsize', '10000k', '-pix_fmt',
     'yuv420p', '-profile:v', 'main', '-level', '3.1', '-r', '30'] + (['-x264-params', X264P] if X264P else [])
TW, TH = 96, 72      # the pictures compared at this size
BAND = 24            # the video's frames either side of the path the sound puts a movie frame at
STEP_COST = 2.5      # a step other than two of the video's frames, against the pictures' difference (0-255)


def ff(*a):
    subprocess.run(['ffmpeg', '-nostdin', '-hide_banner', '-loglevel', 'error', '-y'] + list(a), check=True)


def raw_audio(path, out):
    if not os.path.exists(out):
        ff('-i', path, '-vn', '-ac', '1', '-ar', '4000', '-f', 's16le', out)
    a = np.fromfile(out, np.int16).astype(np.float32)
    return a - a.mean()


def frames_of(path):
    r = subprocess.run(['ffprobe', '-v', 'error', '-select_streams', 'v:0', '-count_packets', '-show_entries',
                        'stream=nb_read_packets', '-of', 'csv=p=0', path], capture_output=True, text=True, check=True)
    return int(r.stdout.strip())


def seek_args(k):
    """read the video from its frame k on (a seek half a frame before it), or from its start when k <= 0. The frames
    are numbered so: the seek keeps the first frame whose time is past the seek's"""
    if k > 0:
        return ['-ss', '%.6f' % ((k - 0.5) / 60.0)], k
    return [], 0


def align(video, orig, work):
    """each movie's start in the video (s), by its sound; the channel that matched (the video's is English)"""
    st = os.path.join(work, 'align.json')
    if os.path.exists(st):
        return json.load(open(st))
    yt = raw_audio(video, os.path.join(work, 'yt.raw'))
    N = 1
    while N < len(yt) * 2:
        N *= 2
    Y = np.fft.rfft(yt, N)
    c2 = np.concatenate([[0], np.cumsum(yt.astype(np.float64) ** 2)])
    res = {}
    for nm in NAMES:
        best = None
        for ch in ('', '_1'):
            p = os.path.join(orig, nm + ch + '.mp4')
            if not os.path.exists(p):
                continue
            a = raw_audio(p, os.path.join(work, nm + ch + '.raw'))
            L = len(a)
            cc = np.fft.irfft(Y * np.conj(np.fft.rfft(a, N)), N)[:len(yt) - L + 1]
            en = np.sqrt(np.maximum(c2[L:L + len(cc)] - c2[:len(cc)], 1e-9)) * np.sqrt((a.astype(np.float64) ** 2).sum())
            sc = cc / en
            k = int(np.argmax(sc))
            if best is None or sc[k] > best[1]:
                best = (k / 4000.0, float(sc[k]), ch or '_0')
        res[nm] = {'t': best[0], 'score': best[1], 'ch': best[2]}
        print('%-9s at %8.2f s (sound match %.3f, channel %s)' % (nm, best[0], best[1], best[2][-1]), flush=True)
    json.dump(res, open(st, 'w'), indent=1)
    return res


def gray(path, args, t):
    r = subprocess.run(['ffmpeg', '-nostdin', '-loglevel', 'error', *args, '-i', path, '-t', '%.3f' % t, '-vf',
                        'scale=%d:%d,format=gray' % (TW, TH), '-f', 'rawvideo', '-'], capture_output=True, check=True)
    return np.frombuffer(r.stdout, np.uint8).reshape(-1, TH, TW)


def make_map(video, orig_mp4, t, nf):
    """for each of the movie's nf frames, the video's frame (seek_args' numbering) that shows it"""
    k_start = max(0, int(round(t * 60)) - BAND - 2)
    args, base = seek_args(k_start)
    y = gray(video, args, (2 * nf + 2 * BAND + 8) / 60.0)
    o = gray(orig_mp4, [], nf / 30.0 + 0.5)[:nf]
    nf = len(o)
    c = int(round(t * 60)) - base             # the path: frame i near c + 2i
    W = 2 * BAND + 1
    cost = np.full((nf, W), np.inf)
    ov = o.reshape(nf, -1).astype(np.int16)
    yv = y.reshape(len(y), -1)
    for i in range(nf):
        lo = c + 2 * i - BAND
        js = np.arange(lo, lo + W)
        ok = (js >= 0) & (js < len(yv))
        if ok.any():
            cost[i, ok] = np.abs(yv[js[ok]].astype(np.int16) - ov[i]).mean(axis=1)
    # path: frame i at band slot b (video frame c + 2i - BAND + b); from i-1 at slot b': step = 2 + b - b'
    acc = cost[0].copy()
    back = np.zeros((nf, W), np.int16)
    for i in range(1, nf):
        best = np.full(W, np.inf)
        arg = np.zeros(W, np.int16)
        for s in (0, 1, 2, 3, 4):              # the video's frames from the one before
            db = s - 2                          # slot change
            prev = np.full(W, np.inf)
            if db >= 0:
                prev[db:] = acc[:W - db] if db else acc
            else:
                prev[:db] = acc[-db:]
            pc = prev + (0.0 if s == 2 else STEP_COST * (2 if s in (0, 4) else 1))
            better = pc < best
            best[better] = pc[better]
            arg[better] = db
        acc = best + cost[i]
        back[i] = arg
    b = int(np.argmin(acc))
    slots = [0] * nf
    for i in range(nf - 1, -1, -1):
        slots[i] = b
        b -= int(back[i, b])
    js = [base + c + 2 * i - BAND + slots[i] for i in range(nf)]
    errs = [float(cost[i, slots[i]]) for i in range(nf)]
    steps = np.diff(js)
    return js, errs, {int(s): int((steps == s).sum()) for s in sorted(set(steps.tolist()))}


def encode_part(video, js, out):
    """the video's frames js (seek_args' numbering, rising) as a 30-a-second H.264 file"""
    j0, j1 = js[0], js[-1]
    args, base = seek_args(j0)
    dec = subprocess.Popen(['ffmpeg', '-nostdin', '-loglevel', 'error', *args, '-i', video, '-frames:v',
                            str(j1 - base + 1), '-vf', 'scale=%d:%d:flags=lanczos,format=yuv420p' % (OW, OH), '-f',
                            'rawvideo', '-'], stdout=subprocess.PIPE)
    enc = subprocess.Popen(['ffmpeg', '-nostdin', '-hide_banner', '-loglevel', 'error', '-y', '-f', 'rawvideo',
                            '-pix_fmt', 'yuv420p', '-s', '%dx%d' % (OW, OH), '-r', '30', '-i', '-', *V, '-an', out],
                           stdin=subprocess.PIPE)
    fs = OW * OH * 3 // 2
    k = base
    cur = None
    w = 0
    for j in js:
        while k <= j:
            cur = dec.stdout.read(fs)
            if len(cur) != fs:
                raise RuntimeError('the video ended at its frame %d (wanted %d)' % (k, j))
            k += 1
        enc.stdin.write(cur)
        w += 1
    enc.stdin.close()
    dec.stdout.close()
    dec.wait()
    if enc.wait() != 0:
        raise RuntimeError('the encoder failed')
    return w


def main():
    if len(sys.argv) < 5:
        print(__doc__)
        return 1
    video, orig, out, work = sys.argv[1:5]
    budget = float(sys.argv[5]) if len(sys.argv) > 5 else 150
    t0 = time.time()
    os.makedirs(out, exist_ok=True)
    os.makedirs(work, exist_ok=True)
    al = align(video, orig, work)
    for nm in NAMES:
        outs = [nm + '.mp4'] + ([nm + '_1.mp4'] if os.path.exists(os.path.join(orig, nm + '_1.mp4')) else [])
        if all(os.path.exists(os.path.join(out, o)) for o in outs):
            continue
        if time.time() - t0 > budget:
            print('budget used: run again', flush=True)
            return 0
        om = os.path.join(orig, nm + '.mp4')
        mf = os.path.join(work, nm + '.map.json')
        if not os.path.exists(mf):
            nf = frames_of(om)
            js, errs, steps = make_map(video, om, al[nm]['t'], nf)
            e = np.array(errs)
            json.dump({'js': js, 'errs': [round(x, 2) for x in errs], 'steps': steps}, open(mf, 'w'))
            print('%-9s %d frames matched: picture difference mean %.1f, 95%% %.1f, worst %.1f; the video\'s frames '
                  'between them %s' % (nm, len(js), e.mean(), np.percentile(e, 95), e.max(), steps), flush=True)
        js = json.load(open(mf))['js']
        parts = []
        for p0 in range(0, len(js), PART):
            pf = os.path.join(work, '%s.p%02d.mp4' % (nm, p0 // PART))
            parts.append(pf)
            if os.path.exists(pf):
                continue
            if time.time() - t0 > budget:
                print('budget used: run again', flush=True)
                return 0
            n = encode_part(video, js[p0:p0 + PART], pf + '.tmp.mp4')
            os.replace(pf + '.tmp.mp4', pf)
            print('%-9s part %d: %d frames (%.0f s in)' % (nm, p0 // PART, n, time.time() - t0), flush=True)
        vid = os.path.join(work, nm + '.v.mp4')
        if not os.path.exists(vid):
            lst = os.path.join(work, nm + '.parts.txt')
            with open(lst, 'w') as f:
                for pf in parts:
                    f.write("file '%s'\n" % os.path.abspath(pf).replace("'", "'\\''"))
            ff('-f', 'concat', '-safe', '0', '-i', lst, '-c', 'copy', vid + '.tmp.mp4')
            os.replace(vid + '.tmp.mp4', vid)
        for o in outs:
            dst = os.path.join(out, o)
            if os.path.exists(dst):
                continue
            ff('-i', vid, '-i', os.path.join(orig, o), '-map', '0:v:0', '-map', '1:a:0', '-c', 'copy',
               '-movflags', '+faststart', dst + '.tmp.mp4')
            os.replace(dst + '.tmp.mp4', dst)
            print('%-9s -> %s (%.1f MB)' % (nm, o, os.path.getsize(dst) / 1e6), flush=True)
    print('ALL DONE', flush=True)
    return 0


if __name__ == '__main__':
    sys.exit(main())
