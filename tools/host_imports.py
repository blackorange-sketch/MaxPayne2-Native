#!/usr/bin/env python3
"""host_imports: the Win32 functions the runtime has to implement, from prelink's imports.txt and analyze's
<module>.imports_used.txt files (direct `call [slot]` counts per import).

usage: host_imports.py <prelink dir> <analyze dir> [runtime dir]
With a runtime dir, imports already registered there (IMP_STD/IMP_C/IMP_ID) are marked done.
"""
import collections, os, re, sys

pl, an = sys.argv[1], sys.argv[2]
rtdir = sys.argv[3] if len(sys.argv) > 3 else None

host = {}   # "DLL!name" -> set of modules importing it
for line in open(os.path.join(pl, "imports.txt")):
    slot, mod, imp, tgt = line.split()
    if tgt == "host":
        d, n = imp.split("!", 1)
        host.setdefault(d.upper() + "!" + n, set()).add(mod)

calls = collections.Counter()
for f in os.listdir(an):
    if f.endswith(".imports_used.txt"):
        for line in open(os.path.join(an, f), errors="replace"):
            n, imp = line.split(None, 1)
            d, nm = imp.strip().split("!", 1)
            calls[d.upper() + "!" + nm] += int(n)

done = set()
if rtdir and os.path.isdir(rtdir):
    pat = re.compile(r'IMP_(?:STD|C)\("([^"]+)",\s*([A-Za-z_0-9@?$]+)|IMP_ID\("([^"]+)",\s*"([^"]+)"')
    for f in os.listdir(rtdir):
        if f.endswith(".cpp"):
            for m in pat.finditer(open(os.path.join(rtdir, f), errors="replace").read()):
                d, n = (m.group(1), m.group(2)) if m.group(1) else (m.group(3), m.group(4))
                done.add(d.upper() + "!" + n)

by = collections.defaultdict(list)
for k in host:
    by[k.split("!")[0]].append(k)
total = sum(len(v) for v in by.values())
print(f"host imports: {total} in {len(by)} DLLs, implemented {len(done & set(host))}")
for d in sorted(by):
    ks = sorted(by[d], key=lambda k: -calls[k])
    print(f"\n{d} ({len(ks)}, called directly: {sum(1 for k in ks if calls[k])})")
    for k in ks:
        mark = "x" if k in done else " "
        print(f"  [{mark}] {calls[k]:6d}  {k.split('!', 1)[1]:40s} {','.join(sorted(host[k]))[:60]}")
