#!/usr/bin/env python3
# Generates do-nothing definitions for the given header functions.
# usage: genstubs.py out.cpp unresolved.txt header1 [header2 ...]
import re, sys
out, unres = sys.argv[1], sys.argv[2]
import os
skip=set(os.environ.get('SKIP','').split())
heads = sys.argv[3:]
need = set()
for l in open(unres):
    m = re.search(r"`([^'(]+)", l)
    if m: need.add(m.group(1).strip())
emitted = set()
body = []
for h in heads:
    t = open(h, encoding='utf-8', errors='replace').read()
    t = re.sub(r'/\*.*?\*/', '', t, flags=re.S)
    t = re.sub(r'//[^\n]*', '', t)
    t = re.sub(r'^\s*#[^\n]*(\\\n[^\n]*)*', '', t, flags=re.M)
    # remove inline function bodies / struct bodies roughly: keep only prototypes ending in ');'
    for m in re.finditer(r'([A-Za-z_][\w\s\*&:<>,]*?)\b(\w+)\s*\(([^;{}()]*(?:\([^()]*\)[^;{}()]*)*)\)\s*(?:const)?\s*;', t):
        ret, name, args = m.group(1).strip(), m.group(2), m.group(3)
        if name not in need or name in emitted or name in skip: continue
        if ret.startswith(('typedef', 'return', 'else')): continue
        ret = re.sub(r'\b(extern|static|inline)\b', '', ret).strip()
        args = re.sub(r'\s*=\s*[^,)]+', '', args)  # drop default args
        args = re.sub(r'\s+', ' ', args).strip()
        if ret == 'void':
            b = '{}'
        elif ret.endswith('*'):
            b = '{ return nullptr; }'
        elif ret.endswith('&'):
            b = '{ static %s v{}; return v; }' % ret[:-1].replace('const','').strip()
        else:
            b = '{ return %s(); }' % ret if ret not in ('const std::string',) else '{ return {}; }'
        body.append('%s %s(%s) %s' % (ret, name, args, b))
        emitted.add(name)
with open(out, 'w') as f:
    f.write('// AUTO-GENERATED do-nothing stubs (tools/genstubs.py). Replace by hand where behaviour is needed.\n')
    for h in heads:
        f.write('#include "%s"\n' % h)
    f.write('\n'.join(body) + '\n')
missing = sorted(need - emitted)
print('emitted', len(emitted), 'of', len(need), 'missing:', missing)
