#!/usr/bin/env python3
"""Compares runtime/material_kernel.h and runtime/shadow_kernel.h with the game's own code, run in the Unicorn x86 emulator.
usage: hotpaths_test.py <dir with the prelinked modules>     (pip install unicorn pefile; needs g++)"""
import ctypes, os, random, struct, subprocess, sys, tempfile
import pefile
from unicorn import *
from unicorn.x86_const import *
here = os.path.dirname(os.path.abspath(__file__))
tmp = tempfile.mkdtemp()
open(tmp + '/k.cpp', 'w').write('''#include "material_kernel.h"
#include "shadow_kernel.h"
extern "C" int mat(const uint8_t* p, int fog, int wt, int pc, uint32_t* o) { int n = 0;
 material::apply(p, fog, wt, pc, [&](uint32_t s, uint32_t v) { o[n++] = 99; o[n++] = s; o[n++] = v; }, [&](uint32_t s, uint32_t t, uint32_t v) { o[n++] = s; o[n++] = t; o[n++] = v; });
 return n / 3; }
extern "C" uint32_t nxt(const uint8_t* v, const uint8_t* ix, const int32_t* list, const uint8_t* m, const uint8_t* r, const float* dir, const uint8_t* pl, const uint8_t* off, int np, uint32_t i, uint32_t n) {
 shadow::Search s; s.vertices = v; s.indices = ix; s.list = list; s.material = m; for (int k = 0; k < 3; k++) s.dir[k] = dir[k]; s.planes = pl; s.offsets = off; s.planeCount = np;
 return shadow::next(s, i, n, [&](uint8_t k) { return r[k] != 0; }); }
''')
subprocess.check_call(['g++', '-O2', '-std=c++17', '-shared', '-fPIC', '-I' + here + '/../runtime', tmp + '/k.cpp', '-o', tmp + '/k.so'])
lib = ctypes.CDLL(tmp + '/k.so')
rnd = random.Random(7)
HEAP, STACK, STUB = 0x10000000, 0x20000000, 0x30000000

class Machine:
    def __init__(self, path, pops):
        pe = pefile.PE(path); self.base = pe.OPTIONAL_HEADER.ImageBase; img = pe.get_memory_mapped_image()
        uc = self.uc = Uc(UC_ARCH_X86, UC_MODE_32)
        uc.mem_map(self.base, (len(img) + 0xffff) & ~0xffff); uc.mem_write(self.base, bytes(img))
        for a, n in ((HEAP, 0x800000), (STACK, 0x100000), (STUB, 0x20000), (0, 0x1000)): uc.mem_map(a, n)
        self.names, self.at = {}, {}
        k = 0
        for d in pe.DIRECTORY_ENTRY_IMPORT:
            for i in d.imports:
                k += 1; a = STUB + 16 * k; n = i.name.decode() if i.name else ''
                self.names[a] = n; self.stub(a, next((v for x, v in pops.items() if x in n), 0)); uc.mem_write(i.address, struct.pack('<I', a))
        self.top = HEAP
        uc.hook_add(UC_HOOK_CODE, self.imported, begin=STUB, end=STUB + 0x1ffff)
    def stub(self, a, pop): self.uc.mem_write(a, b'\x90' + (b'\xc2' + struct.pack('<H', pop) if pop else b'\xc3'))
    def imported(self, u, addr, size, _):
        n = self.names.get(addr)
        if n is None: return
        v = self.call(n, u.reg_read(UC_X86_REG_ECX), u.reg_read(UC_X86_REG_ESP))
        if v is not None: u.reg_write(UC_X86_REG_EAX, int(v) & 0xffffffff)
    def u32(self, a): return struct.unpack('<I', self.uc.mem_read(a, 4))[0]
    def alloc(self, b):
        a = self.top; self.uc.mem_write(a, bytes(b)); self.top = (a + len(b) + 31) & ~15; return a
    def run(self, fn, ecx, edx, *args):
        esp = STACK + 0xf0000
        self.uc.mem_write(esp, struct.pack('<%dI' % (len(args) + 1), STUB + 0x1ff00, *args))
        self.uc.reg_write(UC_X86_REG_ESP, esp); self.uc.reg_write(UC_X86_REG_ECX, ecx); self.uc.reg_write(UC_X86_REG_EDX, edx)
        self.uc.emu_start(fn, STUB + 0x1ff00)
        return self.uc.reg_read(UC_X86_REG_ESP) - esp

# ---- materials
m = Machine(sys.argv[1] + '/e2_d3d8_driver_mfc.dll', {})
B = m.base
fog = [0]
m.call = lambda n, ecx, esp: fog[0] if 'RuntimeFog' in n else 0
want = []
def request(u, addr, size, _):
    e = u.reg_read(UC_X86_REG_ESP)
    want.append((99, m.u32(e + 4), m.u32(e + 8)) if addr == B + 0x23e20 else (m.u32(e + 4), m.u32(e + 8), m.u32(e + 12)))
for a in (0x23e20, 0x23eb0): m.uc.hook_add(UC_HOOK_CODE, request, begin=B + a, end=B + a)
vt = bytearray(0x200); s3, s4 = STUB + 0x1e000, STUB + 0x1e010
m.stub(s3, 12); m.stub(s4, 16)
struct.pack_into('<I', vt, 0xc8, s3); struct.pack_into('<I', vt, 0xfc, s4)
dev = bytearray(0x110); struct.pack_into('<I', dev, 0, B + 0x5a41c); struct.pack_into('<I', dev, 0x100, m.alloc(struct.pack('<I', m.alloc(vt))))
dev = m.alloc(dev)
for n in range(400):
    stages = rnd.randrange(0, 9)
    data = bytes([rnd.randrange(256), rnd.randrange(256), rnd.randrange(256), stages]) + os.urandom(10 + 40 * 8 + 8)
    idx, this = 3, bytearray(0x20)
    struct.pack_into('<I', this, 8, dev); struct.pack_into('<H', this, 0xc + idx * 2, 32); struct.pack_into('<I', this, 0x1c, m.alloc(b'\0' * 32 + data))
    fog[0], a2, a3 = rnd.randrange(2), rnd.randrange(2), rnd.randrange(2)
    want.clear()
    assert m.run(B + 0x1990, m.alloc(this), 0, idx, a2, a3) == 16
    out = (ctypes.c_uint32 * 1000)()
    k = lib.mat(data, fog[0], a2, a3, out)
    got = [tuple(out[i * 3:i * 3 + 3]) for i in range(k)]
    assert got == want, (n, stages, [(i, g, w) for i, (g, w) in enumerate(zip(got, want)) if g != w][:3])
print('materials: 400 random ones, the same state calls in the same order')

# ---- shadow receivers
m = Machine(sys.argv[1] + '/X_GameObjectsMFC.dll', {'getVertexIndex': 8, 'getVertex@': 4})
B = m.base
S = {}
def call(n, ecx, esp):
    if 'getTriangleCount' in n: return S['tris']
    if 'getSurfaceMaterialIndices' in n: return S['mat']
    if 'getSurfaceMaterialContainer' in n: return S['cont']
    if 'getVertexIndex' in n: return struct.unpack('<H', m.uc.mem_read(S['ix'] + m.u32(esp + 4) * 6 + m.u32(esp + 8) * 2, 2))[0]
    if 'getVertex@' in n: return S['v'] + m.u32(esp + 4) * 12
    if 'canReceiveShadows' in n: return m.uc.mem_read(ecx + 0x3a, 1)[0]
m.call = call
m.uc.mem_write(B + 0x72390, b'\xd9\x05' + struct.pack('<I', STUB + 0x1e000) + b'\xc2\x04\x00')     # inverse square root (a table filled elsewhere)
def inv(u, addr, size, _):
    x = struct.unpack('<f', u.mem_read(u.reg_read(UC_X86_REG_ESP) + 4, 4))[0]
    u.mem_write(STUB + 0x1e000, struct.pack('<f', x ** -0.5 if x > 0 else 0))
m.uc.hook_add(UC_HOOK_CODE, inv, begin=B + 0x72390, end=B + 0x72390)
runs = [0]
def mid(u, addr, size, _):                                  # what runtime/hotpaths.cpp does at hook 54
    runs[0] += 1
    if not S['hook']: return
    e = u.reg_read(UC_X86_REG_ESP); i = u.reg_read(UC_X86_REG_EBP)
    assert (m.u32(e + 0x28), m.u32(e + 0x2c), m.u32(e + 0x30), m.u32(e + 0x40)) == (i, S['n'], S['listobj'], S['cont'])
    assert (m.u32(e + 0x94), m.u32(e + 0x98), m.u32(e + 0x9c), u.reg_read(UC_X86_REG_EBX)) == (S['planes'], S['np'], S['dir'], S['geo'])
    rd = lambda a, n: bytes(u.mem_read(a, n))
    j = lib.nxt(S['vb'], S['ib'], S['lb'], S['mb'], S['rb'], S['db'], S['pb'], rd(m.u32(B + 0x742c7), 4 * S['np']), S['np'], i, S['n'])
    u.reg_write(UC_X86_REG_EBP, j); u.mem_write(e + 0x28, struct.pack('<I', j))
m.uc.hook_add(UC_HOOK_CODE, mid, begin=B + 0x74047, end=B + 0x74047)
total = [0, 0]
for case in range(120):
    m.top = HEAP
    nv, nt = 60, rnd.choice((1, 2, 40, 300)); np = rnd.choice((3, 4, 5, 6, 8))
    vb = struct.pack('<%df' % (nv * 3), *[rnd.uniform(-6, 6) for _ in range(nv * 3)])
    ib = struct.pack('<%dH' % (nt * 3), *[rnd.randrange(nv) for _ in range(nt * 3)])
    mb = bytes(rnd.randrange(4) for _ in range(nt)); rb = bytes([1, 1, 0, 1]) + bytes(252)
    pb = b''
    for k in range(np):                                     # planes around the origin, normals outwards
        x = [rnd.gauss(0, 1) for _ in range(3)]; l = sum(c * c for c in x) ** .5; x = [c / l for c in x]
        pb += struct.pack('<7f', 0, *x, *[c * rnd.uniform(1, 3) for c in x])
    lst = rnd.random() < .5 and nt > 1
    order = [rnd.randrange(nt) for _ in range(nt // 2 + 1)] if lst else list(range(nt))
    lb = struct.pack('<%di' % len(order), *order) if lst else None
    S.update(tris=nt, n=len(order), np=np, vb=vb, ib=ib, mb=mb, rb=rb, pb=pb, lb=lb, db=(ctypes.c_float * 3)(*[rnd.uniform(-1, 1) for _ in range(3)]))
    S['v'], S['ix'], S['mat'], S['planes'], S['dir'], S['geo'] = m.alloc(vb), m.alloc(ib), m.alloc(mb), m.alloc(pb), m.alloc(bytes(S['db'])), m.alloc(bytes(64))
    mats = [m.alloc(bytes(0x3a) + bytes([rb[k]]) + bytes(8)) for k in range(4)]
    S['cont'] = m.alloc(struct.pack('<3I', 0, 0, m.alloc(struct.pack('<4I', *mats))))
    S['listobj'] = 0
    if lst: a = m.alloc(lb); S['listobj'] = m.alloc(struct.pack('<3I', 0, a, a + len(lb)))
    res = []
    for S['hook'] in (False, True):
        for g in (0x1a7d0c, 0x1a7d1c):
            a = m.alloc(bytes(0x40000)); m.uc.mem_write(B + g + 4, struct.pack('<3I', a, a, a + 0x40000))
        runs[0] = 0
        assert m.run(B + 0x73e70, S['geo'], S['listobj'], S['planes'], np, S['dir']) == 16
        total[S['hook']] += runs[0]
        r = [bytes(m.uc.mem_read(m.u32(B + g + 4), m.u32(B + g + 8) - m.u32(B + g + 4))) for g in (0x1a7d0c, 0x1a7d1c)]
        # x, y, z; the 4th float is the clipper's scratch, stale from earlier triangles
        res.append([b''.join(r[0][i:i + 12] for i in range(0, len(r[0]), 16)), r[1]])
    assert res[0] == res[1], ('different receivers', case, [len(x) for r in res for x in r])
    if case < 4: print('  case', case, 'triangles', len(order), 'kept vertices', len(res[0][0]) // 12)
print('shadow receivers: 120 cases, identical vertices and indices; triangles through the original code %d -> %d' % tuple(total))
print('OK')
