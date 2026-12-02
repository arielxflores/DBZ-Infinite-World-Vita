#!/usr/bin/env python3
"""nestdecl.py FILE... (build 223): block-scope function declarations, one line each (FILE:LINE: the declaration).
None may be left in the runtime: clang's front-end PGO then gives the function entry count 0 (tools/pgo/hoistdecl.py
moves them out; tools/pgo/pgofix.py fits a profile taken before)."""
import re,sys
KW={'return','if','while','for','switch','case','else','do','goto','sizeof','break','continue'}
pat=re.compile(r'^\s*(?:extern\s+)?((?:const\s+|volatile\s+|unsigned\s+|signed\s+|struct\s+)*[A-Za-z_][A-Za-z_0-9]*)(?:\s+(\**)\s*|\s*(\*+)\s*)([A-Za-z_][A-Za-z_0-9]*)\s*\(([^;{}]*)\)\s*;')
for path in sys.argv[1:]:
    depth=0; incomment=False
    for ln,line in enumerate(open(path,errors='replace'),1):
        s=line
        # strip comments and strings crudely
        out=''; i=0
        while i < len(s):
            if incomment:
                j=s.find('*/',i)
                if j<0: i=len(s); break
                incomment=False; i=j+2; continue
            if s.startswith('/*',i): incomment=True; i+=2; continue
            if s.startswith('//',i): break
            if s[i]=='"':
                j=i+1
                while j < len(s) and s[j]!='"':
                    j+= 2 if s[j]=='\\' else 1
                out+='""'; i=j+1; continue
            if s[i]=="'":
                j=i+1
                while j < len(s) and s[j]!="'":
                    j+= 2 if s[j]=='\\' else 1
                out+="''"; i=j+1; continue
            out+=s[i]; i+=1
        if depth>=1 and not out.lstrip().startswith('#'):
            m=pat.match(out)
            if m and m.group(1) not in KW and m.group(4) not in KW and m.group(1) not in ('return','case'):
                args=m.group(5).strip()
                # a declaration has types in its parameters (or void / empty)
                if args=='' or args=='void' or re.search(r'\b(int|uint\d+_t|int\d+_t|char|void|float|double|size_t|const|unsigned|struct|long|short|uintptr_t|[A-Z][A-Za-z0-9_]*)\b[\s\*]+[A-Za-z_]',args) or args.endswith('*') or re.match(r'^(const\s+)?[A-Za-z_][A-Za-z_0-9]*\s*\*?\s*(,|$)',args) and args not in ('',):
                    print('%s:%d: %s' % (path, ln, out.strip()))
        depth += out.count('{') - out.count('}')
