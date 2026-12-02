#!/usr/bin/env python3
"""pgofix.py OLD_IR_DIR NEW_IR_DIR IN.txt OUT.txt (build 223): a front-end profile (llvm-profdata merge --text) made
to fit code whose block-scope function declarations were moved to file scope.

clang's front-end PGO gives such a declaration a counter of its own (never incremented) keyed by its empty body,
the same key as the function's entry count: every function with one got entry count 0 from the profile, as if never
run (GsVu1_Call, GsVu1_Unpack, GsVu1_Program, Gs_Gif, nv_strip_dir, ska_strip...: optimized for size, and with
LLVM's hot-cold splitting marked cold and minsize). Moved out, the function has one counter fewer, the same hash,
and the old profile would be read shifted from that counter on. OLD_IR_DIR / NEW_IR_DIR: the runtime's files before
and after, compiled as the instrumented build is (front end only: tools/pgo/pgogaps.sh); a function's counters with
no increment are the unused ones. Each record whose name, hash and count match the old code loses the counters the
new code no longer has (checked: all zero), so that it matches the new code; a record that cannot be matched that
way is dropped (no profile for that function)."""
import re, sys, glob, itertools
# --unrun-game: the game's functions (F_xxxxxxxx, recompiled) the profile never saw run left without a record, so
# that they are built as the rest of the code rather than as cold code (a scene the profile's fight did not cover:
# another stage's or character's code); the runtime's never-run functions stay cold
UNRUN_GAME = '--unrun-game' in sys.argv
# --warm-loops: a function entered a few times whose loops run a great deal (a thread's own loop: the draw, GS and
# render threads', the timers', the game's main loop) given entry count 2000 at least: LLVM's hot-cold splitting
# takes a function as cold by its entry count alone (the profile's cold line: ~600) and builds the whole of it for
# size (minsize), loops and what was inlined into them included
WARM_LOOPS = '--warm-loops' in sys.argv
sys.argv = [a for a in sys.argv if a not in ('--unrun-game', '--warm-loops')]
def scan(d):
    res = {}
    for f in glob.glob(d + '/*.ll'):
        t = open(f).read()
        names = dict(re.findall(r'^(@__profn_[^ ]+) = private constant \[\d+ x i8\] c"([^"]*)"', t, re.M))
        for m in re.finditer(r'llvm\.instrprof\.increment(?:\.step)?\(ptr (@__profn_[^,]+), i64 (-?\d+), i32 (\d+), i32 (\d+)', t):
            pn = names.get(m.group(1), m.group(1)).replace('\\3A', ':')
            r = res.setdefault((pn, int(m.group(2)) & 0xFFFFFFFFFFFFFFFF), [int(m.group(3)), set()])
            r[1].add(int(m.group(4)))
    return {k: (n, sorted(set(range(n)) - s)) for k, (n, s) in res.items()}
old, new = scan(sys.argv[1]), scan(sys.argv[2])
GAME = re.compile(r'^(F|gap)_[0-9a-f]{8}$')
unrun = 0
warmed = 0
plan = {}
for k, (n, g) in old.items():
    if k not in new: continue
    n2, g2 = new[k]
    if n2 == n: continue
    drop = n - n2
    sols = []
    for R in itertools.combinations(g, drop):
        rest = [x for x in g if x not in R]
        mapped = [x - sum(1 for r in R if r < x) for x in rest]
        if mapped == g2: sols.append(R)
        if len(sols) > 1: break
    plan[k] = (n, sols[0] if len(sols) == 1 else None)
lines = open(sys.argv[3]).read().split('\n')
out, i, fixed, dropped, kept = [], 0, 0, 0, 0
while i < len(lines):
    if lines[i] == '' or i + 5 >= len(lines) or lines[i + 1] != '# Func Hash:':
        out.append(lines[i]); i += 1; continue
    name, h, n = lines[i], int(lines[i + 2]), int(lines[i + 4])
    vals = lines[i + 6:i + 6 + n]
    j = i + 6 + n
    extra = []
    while j < len(lines) and lines[j] != '':
        extra.append(lines[j]); j += 1
    if UNRUN_GAME and GAME.match(name) and all(int(v) == 0 for v in vals):
        unrun += 1; i = j; continue
    if WARM_LOOPS and int(vals[0]) < 2000 and max(int(v) for v in vals) >= 1000000:
        vals = ['2000'] + vals[1:]
        warmed += 1
    p = plan.get((name, h))
    if p and p[0] == n:
        R = p[1]
        if R is None or any(int(vals[r]) != 0 for r in R):
            dropped += 1; i = j; continue
        vals = [v for x, v in enumerate(vals) if x not in R]
        fixed += 1
    else:
        kept += 1
    out += [name, '# Func Hash:', str(h), '# Num Counters:', str(len(vals)), '# Counter Values:'] + vals + extra
    i = j
open(sys.argv[4], 'w').write('\n'.join(out))
print('%d records fitted to the moved declarations, %d dropped, %d as they were; %d functions changed in the code; %d never-run game functions left without a record; %d functions with loops warmed' % (fixed, dropped, kept, len(plan), unrun, warmed))
