#!/usr/bin/env python3
"""Compares runtime/skin_kernel.h with the game's own skinning function, run in the Unicorn x86 emulator.
usage: skin_test.py <prelinked e2_d3d8_driver_mfc.dll>     (pip install unicorn pefile; needs g++)"""
import ctypes, os, random, struct, subprocess, sys, tempfile, time
import pefile
from unicorn import *
from unicorn.x86_const import *
FN = 0x14ac0
here = os.path.dirname(os.path.abspath(__file__))
src = '''#include "skin_kernel.h"
using namespace skin;
static Bone pal[256];
extern "C" void run(const float* bones, int nb, const uint8_t* pos, const uint8_t* nrm, const uint8_t* const* w, const uint8_t* inf, const uint8_t* uv,
 int mode, int influences, int nex, const uint8_t* const* ex, const uint32_t* exs, uint32_t count, uint32_t stride, uint8_t* out) {
 for (int i = 0; i < nb; i++) for (int r = 0; r < 4; r++) pal[i].r[r] = V4{bones[i*12+r*3], bones[i*12+r*3+1], bones[i*12+r*3+2], 0};
 Mesh m; m.pos = pos; m.nrm = nrm; m.influences = inf; for (int i = 0; i < 4; i++) m.weight[i] = w[i];
 if (mode < 2) { skinSimple(pal, m, uv, count, mode == 0, out); return; }
 Extra e[12]; for (int i = 0; i < nex; i++) e[i] = {ex[i], exs[i]};
 skinGeneral(pal, m, influences, e, nex, count, stride, out); }
'''
tmp = tempfile.mkdtemp()
open(tmp + '/k.cpp', 'w').write(src)
subprocess.check_call(['g++', '-O2', '-std=c++17', '-shared', '-fPIC', '-I' + here + '/../runtime', tmp + '/k.cpp', '-o', tmp + '/k.so'])
lib = ctypes.CDLL(tmp + '/k.so')

pe = pefile.PE(sys.argv[1]); base = pe.OPTIONAL_HEADER.ImageBase; img = pe.get_memory_mapped_image()
uc = Uc(UC_ARCH_X86, UC_MODE_32)
uc.mem_map(base, (len(img) + 0xffff) & ~0xffff); uc.mem_write(base, bytes(img))
HEAP, STACK, STUB = 0x10000000, 0x20000000, 0x30000000
uc.mem_map(HEAP, 0x800000); uc.mem_map(STACK, 0x100000); uc.mem_map(STUB, 0x10000)
uc.mem_map(0, 0x1000)                       # fs:[0]
names = {}
pops = {'isTextureCoordinateSet': 4, '??0R_Profile': 4, '??4G_Color': 4, '?copy@R_Memory': 4}
for d in pe.DIRECTORY_ENTRY_IMPORT:
    for i in d.imports:
        a = STUB + 16 * len(names) + 16
        n = i.name.decode() if i.name else ''
        names[a] = n
        pop = next((v for k, v in pops.items() if k in n), 0)
        uc.mem_write(a, b'\x90' + (b'\xc2' + struct.pack('<H', pop) if pop else b'\xc3'))
        uc.mem_write(i.address, struct.pack('<I', a))
lock_stub = STUB + 0xf000
uc.mem_write(lock_stub, b'\x90\xc3')
# M_LUTInverseSqrt is a table filled at run time by another module; the test gives the exact answer instead
INV = 0x120a0
state = {}
def u32(a): return struct.unpack('<I', uc.mem_read(a, 4))[0]
def hook(u, addr, size, _):
    esp = u.reg_read(UC_X86_REG_ESP)
    if addr == lock_stub: u.reg_write(UC_X86_REG_EAX, state['out']); return
    n = names.get(addr)
    if n is None: return
    r = lambda v: u.reg_write(UC_X86_REG_EAX, int(v) & 0xffffffff)
    s = state
    if 'getBoneMatrices' in n: r(s['bonevec'])
    elif 'getSkinQuality' in n: r(s['quality'])
    elif 'hasNormal' in n: r(s['normal'])
    elif 'hasDiffuse' in n: r(s['diffuse'])
    elif 'hasSpecular' in n: r(s['specular'])
    elif 'getTextureCoordinateCount' in n: r(len(s['uv']))
    elif 'isTextureCoordinateSet' in n: r(s['uv'][u32(esp + 4)] == int(n[n.index('Set') + 3]))
    elif 'getBoneCount' in n: r(s['bones'])
    elif 'getVSVectorCount' in n: r(s['nvec'])
    elif 'getVSVectorType' in n: r(s['vtype'])
    elif '??4G_Color' in n: u.mem_write(u.reg_read(UC_X86_REG_ECX), bytes(u.mem_read(u32(esp + 4), 4)))
    elif '?copy@R_Memory' in n:
        k = u32(esp + 4); u.mem_write(u.reg_read(UC_X86_REG_ECX), bytes(u.mem_read(u.reg_read(UC_X86_REG_EDX), k)))
uc.hook_add(UC_HOOK_CODE, hook, begin=STUB, end=STUB + 0xffff)
# inverse square root: fld [exact value], ret 4
def inv(u, addr, size, _):
    esp = u.reg_read(UC_X86_REG_ESP)
    x = struct.unpack('<f', u.mem_read(esp + 4, 4))[0]
    u.mem_write(STUB + 0xe000, struct.pack('<f', x ** -0.5 if x > 0 else 0))
uc.mem_write(base + INV, b'\xd9\x05' + struct.pack('<I', STUB + 0xe000) + b'\xc2\x04\x00')
uc.hook_add(UC_HOOK_CODE, inv, begin=base + INV, end=base + INV)

state['mid'] = None
for a in (0x14c2d, 0x15322): uc.hook_add(UC_HOOK_CODE, lambda *q: state['mid'] and state['mid'](*q), begin=base + a, end=base + a)

rnd = random.Random(1)
def case(general, quality, count, **kw):
    top = [HEAP]
    def alloc(b):
        a = top[0]; uc.mem_write(a, b); top[0] = (a + len(b) + 31) & ~15; return a
    fl = lambda n, k: struct.pack('<%df' % n, *[rnd.uniform(-k, k) for _ in range(n)])
    nb = 40
    bones = fl(nb * 12, 1.5)
    ba = alloc(bones); pv = alloc(struct.pack('<%dI' % nb, *[ba + i * 48 for i in range(nb)]))
    state.update(normal=1, diffuse=0, specular=0, uv=[2], bones=2, nvec=0, vtype=0); state.update(kw)
    state['quality'] = quality; state['bonevec'] = alloc(struct.pack('<3I', 0, pv, pv + nb * 4))
    pos, nrm = fl(count * 3, 2), fl(count * 3, 1)
    ws = [b''.join(struct.pack('<I', struct.unpack('<I', struct.pack('<f', rnd.uniform(0, 1)))[0] & ~0xff | rnd.randrange(nb)) for _ in range(count)) for _ in range(4)]
    inf = struct.pack('<%di' % count, *[rnd.randint(1, 4) for _ in range(count)])
    data = bytearray(0x80)
    def put(f, b): struct.pack_into('<I', data, f, alloc(b)); return b
    put(0x2c, pos); put(0x30, nrm)
    for i in range(4): put(0x5c + i * 4, ws[i])
    ex = []
    if state['diffuse']: ex.append((put(0x34, os.urandom(count * 4)), 4))
    if state['specular']: ex.append((put(0x38, os.urandom(count * 4)), 4))
    uv0 = b''
    for i, k in enumerate(state['uv']):
        b = put(0x3c + i * 4, fl(count * k, 4)); uv0 = uv0 or b; ex.append((b, k * 4))
    if state['nvec']: ex.append((put(0x6c + (state['vtype'] - 1) * 4, fl(count * state['nvec'] * state['vtype'], 1)), 4 * state['nvec'] * state['vtype']))
    stride = 24 + sum(e[1] for e in ex)
    self_ = bytearray(0x20); struct.pack_into('<I', self_, 0x14, alloc(inf)); this = alloc(bytes(self_))
    vt = bytearray(0x100); struct.pack_into('<I', vt, 0xc4, lock_stub); buf = alloc(struct.pack('<I', alloc(bytes(vt))))
    d = alloc(bytes(data)); out = state['out'] = alloc(b'\xcc' * (count * stride + 32))
    esp = STACK + 0xf0000
    uc.mem_write(esp, struct.pack('<6I', STUB + 0xff00, buf, d, count, 0x1234, 0x5678))
    uc.reg_write(UC_X86_REG_ESP, esp); uc.reg_write(UC_X86_REG_ECX, this)
    uc.emu_start(base + FN, STUB + 0xff00)
    want = bytes(uc.mem_read(out, count * stride))
    # the hooks of runtime/skinning.cpp: the stack is laid out as they expect, and count = 0 ends the function cleanly
    seen = []
    def mid(u, addr, size, _):
        e, b = u.reg_read(UC_X86_REG_ESP), u.reg_read(UC_X86_REG_EBP)
        simple = addr == base + 0x14c2d
        assert (u32(e + 0x30), u32(e + 0x34), u32(e + 0x44)) == (state['bonevec'], this, quality)
        assert (u.reg_read(UC_X86_REG_ESI), u32(b + 0xc), u32(b + 0x10), u32(b + 0x18)) == (out, d, count, 0x5678)
        seen.append(simple); u.mem_write(b + 0x10, bytes(4))
        if simple: u.reg_write(UC_X86_REG_EDI, 0)
    state['mid'] = mid
    uc.mem_write(out, b'\xcc' * (count * stride))
    uc.mem_write(esp, struct.pack('<6I', STUB + 0xff00, buf, d, count, 0x1234, 0x5678))
    uc.reg_write(UC_X86_REG_ESP, esp); uc.reg_write(UC_X86_REG_ECX, this)
    uc.emu_start(base + FN, STUB + 0xff00)
    state['mid'] = None
    assert seen == [not general] and uc.reg_read(UC_X86_REG_ESP) == esp + 24, (seen, hex(uc.reg_read(UC_X86_REG_ESP) - esp))
    assert uc.mem_read(out, count * stride) == b'\xcc' * (count * stride)
    # the original's tail bytes must be untouched by ours too
    got = ctypes.create_string_buffer(b'\xcc' * (count * stride + 32), count * stride + 32)
    P = ctypes.c_char_p
    lib.run(bones, nb, pos, nrm if state['normal'] else None, (P * 4)(*ws), inf, uv0, 2 if general else (1 if quality else 0), state['bones'], len(ex),
            (P * 12)(*[e[0] for e in ex]), (ctypes.c_uint32 * 12)(*[e[1] for e in ex]), count, stride, got)
    assert got.raw[count * stride:] == b'\xcc' * 32, 'wrote past the end'
    worst = 0
    for i in range(count):
        a, b = want[i * stride:(i + 1) * stride], got.raw[i * stride:(i + 1) * stride]
        assert a[24:] == b[24:], ('copied streams differ', i, a[24:].hex(), b[24:].hex())
        worst = max(worst, max(abs(x - y) for x, y in zip(struct.unpack('<6f', a[:24]), struct.unpack('<6f', b[:24]))))
    print('%-8s quality %d count %4d stride %3d %s: largest difference %.2g' % ('general' if general else 'simple', quality, count, stride, kw, worst))
    assert worst < 2e-3

for n in (1, 3, 4, 7, 64, 501):
    case(False, 0, n); case(False, 1, n)
for n in (1, 63, 64, 65, 200):
    case(True, 1, n, diffuse=1)
    case(True, 1, n, uv=[2, 2], specular=1, bones=3)
    case(True, 1, n, nvec=2, vtype=3, bones=4, diffuse=1)   # (plain formats take the simple loop)
    case(True, 0, n, nvec=1, vtype=4, uv=[2, 3, 4], bones=1)
    case(True, 1, n, normal=0, diffuse=1)
print('OK')
