#!/usr/bin/env python3
"""hoist.py FILE...: block-scope function declarations moved to file scope, before the function that held them
(clang's front-end PGO gives a function with one its entry count from the declaration's unused counter: 0)."""
import re, sys
KW = {'return','if','while','for','switch','case','else','do','goto','sizeof','break','continue','typedef'}
PAT = re.compile(r'^\s*(?:extern\s+)?((?:const\s+|volatile\s+|unsigned\s+|signed\s+|struct\s+)*[A-Za-z_][A-Za-z_0-9]*)(?:\s+(\**)\s*|\s*(\*+)\s*)([A-Za-z_][A-Za-z_0-9]*)\s*\(([^;{}]*)\)\s*(,[^;{}]*)?;\s*$')
def strip(s, st):
    out = ''; i = 0
    while i < len(s):
        if st['c']:
            j = s.find('*/', i)
            if j < 0: return out, st
            st['c'] = False; i = j + 2; continue
        if s.startswith('/*', i): st['c'] = True; i += 2; continue
        if s.startswith('//', i): break
        if s[i] in '"\'':
            q = s[i]; j = i + 1
            while j < len(s) and s[j] != q: j += 2 if s[j] == '\\' else 1
            out += q + q; i = j + 1; continue
        out += s[i]; i += 1
    return out, st
def is_decl(code):
    m = PAT.match(code)
    if not m or m.group(1) in KW or m.group(4) in KW: return False
    args = m.group(5).strip()
    return (args in ('', 'void') or args.endswith('...') or
            re.search(r'\b(int|uint\d+_t|int\d+_t|char|void|float|double|size_t|const|unsigned|struct|long|short|uintptr_t|[A-Z][A-Za-z0-9_]*)\b[\s\*]+[A-Za-z_]', args) is not None or
            re.match(r'^(const\s+)?[A-Za-z_][A-Za-z_0-9]*\s*\*?\s*(,|$)', args) is not None and not re.search(r'\d|"|\(', args))
total = 0
for path in sys.argv[1:]:
    lines = open(path).read().split('\n')
    st = {'c': False}; depth = 0; fstart = None; moves = {}
    code_lines = []
    for k, line in enumerate(lines):
        code, st = strip(line, st)
        code_lines.append(code)
        if depth == 0 and '{' in code and not code.lstrip().startswith('#'):
            fstart = k
        if depth >= 1 and not code.lstrip().startswith('#') and is_decl(code):
            moves.setdefault(fstart, []).append(k)
        depth += code.count('{') - code.count('}')
    if not moves: continue
    out = []; drop = set(x for v in moves.values() for x in v); ins = {}
    for f, ks in moves.items():
        # the function's header: back from its brace to the line after the last blank / ';' / '}' / '*/' / '#' line
        h = f
        while h > 0:
            p = code_lines[h - 1].strip(); raw = lines[h - 1].strip()
            if p == '' or p.endswith(';') or p.endswith('}') or raw.endswith('*/') or p.startswith('#'): break
            h -= 1
        seen = set(); decl = []
        for k in ks:
            d = code_lines[k].strip()
            if d not in seen: seen.add(d); decl.append(d)
        ins.setdefault(h, []).extend(decl)
    for k, line in enumerate(lines):
        if k in ins:
            out.extend(ins[k])
        if k in drop:
            if lines[k].strip() and lines[k].strip() != code_lines[k].strip():   # (a comment after it kept)
                c = lines[k][lines[k].find('/*') if '/*' in lines[k] else lines[k].find('//'):]
                out.append(re.match(r'^\s*', lines[k]).group(0) + c)
            continue
        out.append(line)
    open(path, 'w').write('\n'.join(out))
    n = len(drop); total += n
    print('%s: %d moved' % (path, n))
print('total', total)
