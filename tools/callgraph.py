"""Call graph of the recompiled code (ppc/*.cpp).

usage: callgraph.py callees <func> [depth]     functions/imports called from func
       callgraph.py callers <func> [depth]     functions that call func
       callgraph.py imports <func> [depth]     imports reachable from func
Function names are guest addresses (e.g. 825865C8) or import names.
"""
import glob
import os
import re
import sys

here = os.path.dirname(os.path.abspath(__file__))
ppc = os.path.join(here, '..', 'ppc')

func_re = re.compile(r'^PPC_FUNC_IMPL\(__imp__(sub_[0-9A-F]+)\)')
call_re = re.compile(r'^\t(sub_[0-9A-F]+|__imp__[A-Za-z_0-9]+)\(ctx, base\);')

callees = {}
cur = None
for path in sorted(glob.glob(os.path.join(ppc, 'ppc_recomp.*.cpp'))):
    with open(path, encoding='utf-8', errors='replace') as f:
        for line in f:
            m = func_re.match(line)
            if m:
                cur = m.group(1)
                callees.setdefault(cur, set())
                continue
            m = call_re.match(line)
            if m and cur:
                name = m.group(1)
                if name.startswith('__imp__sub_'):
                    name = name[7:]
                callees[cur].add(name)

# Thunks: functions whose only call is one import.
thunk = {f: next(iter(c)) for f, c in callees.items()
         if len(c) == 1 and next(iter(c)).startswith('__imp__')}


def norm(n):
    if n.startswith('__imp__') or n.startswith('sub_'):
        return n
    if re.fullmatch(r'[0-9A-Fa-f]{8}', n):
        return 'sub_' + n.upper()
    return '__imp__' + n


def label(n):
    return f'{n} ({thunk[n][7:]})' if n in thunk else n


def walk(start, depth, edges):
    seen = {start}
    frontier = [start]
    for d in range(depth):
        nxt = []
        for f in frontier:
            for c in sorted(edges.get(f, ())):
                print('  ' * (d + 1) + label(c))
                if c not in seen:
                    seen.add(c)
                    nxt.append(c)
        frontier = nxt


mode, name = sys.argv[1], norm(sys.argv[2])
depth = int(sys.argv[3]) if len(sys.argv) > 3 else 1
if mode == 'callees':
    print(label(name))
    walk(name, depth, callees)
elif mode == 'callers':
    rev = {}
    for f, cs in callees.items():
        for c in cs:
            rev.setdefault(c, set()).add(f)
    print(label(name))
    walk(name, depth, rev)
elif mode == 'imports':
    seen, stack, found = set(), [name], set()
    while stack:
        f = stack.pop()
        if f in seen:
            continue
        seen.add(f)
        for c in callees.get(f, ()):
            if c.startswith('__imp__'):
                found.add(c[7:])
            elif c in thunk:
                found.add(thunk[c][7:])
            else:
                stack.append(c)
    print('\n'.join(sorted(found)))
