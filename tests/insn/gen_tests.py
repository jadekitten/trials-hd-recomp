# Phase 6 instruction tests.
# Encodes each test's PowerPC words, computes the expected result with an independent
# Python model of the ISA, and writes:
#   build/insn_list.txt   - input for `XenonRecomp --insn-tests`
#   build/insn_expect.inc - initial and expected state for runner.cpp
# Values in this file use PowerPC (big-endian) element order; runner.cpp converts them
# to the recompiler's reversed vector layout.
import os, struct, math

OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'build')
M64 = (1 << 64) - 1

# ---------------------------------------------------------------- encoders
def D(op, d, a, imm): return (op << 26) | (d << 21) | (a << 16) | (imm & 0xFFFF)
def X(op, d, a, b, xo, rc=0): return (op << 26) | (d << 21) | (a << 16) | (b << 11) | (xo << 1) | rc
def XO(xo, d, a, b, rc=0): return (31 << 26) | (d << 21) | (a << 16) | (b << 11) | (xo << 1) | rc
def VX(xo, d, a, b): return (4 << 26) | (d << 21) | (a << 16) | (b << 11) | xo
def VXR(xo, d, a, b, rc=0): return VX(xo | (rc << 10), d, a, b)
def BC(bo, bi, disp): return (16 << 26) | (bo << 21) | (bi << 16) | (disp & 0xFFFC)
def CRX(xo, d, a, b): return (19 << 26) | (d << 21) | (a << 16) | (b << 11) | (xo << 1)
def vd128(v): return ((v & 0x60) >> 3) | ((v & 0x1F) << 21)
def va128(v): return ((v & 0x40) << 4) | (v & 0x20) | ((v & 0x1F) << 16)
def vb128(v): return ((v & 0x60) >> 5) | ((v & 0x1F) << 11)
def VX128(xop, d, a, b, op=5): return (op << 26) | (xop & 0x3D0) | vd128(d) | va128(a) | vb128(b)
def VX128_3(xop, d, b, uimm): return (6 << 26) | (xop & 0x7F0) | vd128(d) | vb128(b) | ((uimm & 0x1F) << 16)

ADDI = lambda d, a, imm: D(14, d, a, imm)

# ---------------------------------------------------------------- vector helpers
def split(v, size):           # 16 BE bytes -> list of unsigned elements
    return [int.from_bytes(v[i:i + size], 'big') for i in range(0, 16, size)]
def join(elems, size):
    return b''.join((e & ((1 << (8 * size)) - 1)).to_bytes(size, 'big') for e in elems)
def sx(x, bits):
    x &= (1 << bits) - 1
    return x - (1 << bits) if x >> (bits - 1) else x
def sat(x, lo, hi): return max(lo, min(hi, x))
def lanes(a, b, size, fn, signed=False):
    bits = size * 8
    ea, eb = split(a, size), split(b, size)
    if signed: ea, eb = [sx(x, bits) for x in ea], [sx(x, bits) for x in eb]
    return join([fn(x, y) for x, y in zip(ea, eb)], size)
def ssat(bits): return lambda x: sat(x, -(1 << (bits - 1)), (1 << (bits - 1)) - 1)
def usat(bits): return lambda x: sat(x, 0, (1 << bits) - 1)
def f32bits(f): return struct.unpack('>I', struct.pack('>f', f))[0]
def f32(bits): return struct.unpack('>f', struct.pack('>I', bits))[0]
def f64bits(f): return struct.unpack('>Q', struct.pack('>d', f))[0]
def vf(*fs): return b''.join(struct.pack('>f', f) for f in fs)

V1 = bytes.fromhex('7F80FF01407FC0018000017F00FFFE02')
V2 = bytes.fromhex('017F80FFC0C1407F7FFF80000102FDFF')
H1 = join([0x7FFF, 0x8000, 0x0001, 0xFFFF, 0x1234, 0xF00D, 0x4000, 0xC000], 2)
H2 = join([0x0001, 0xFFFF, 0x7FFF, 0x8000, 0x0011, 0x0003, 0x400F, 0x0010], 2)
W1 = join([0x7FFFFFF0, 0x80000010, 0xFFFFFFFF, 0x00012345], 4)
W2 = join([0x00000020, 0xFFFFFFE0, 0x80000000, 0x00010000], 4)

tests = []
def T(name, words, init, expect):
    tests.append((name, words, init, expect))

# ---------------------------------------------------------------- integer
def carry32(*xs): return 1 if sum(x & 0xFFFFFFFF for x in xs) > 0xFFFFFFFF else 0
for i, (a, b) in enumerate([(0xFFFFFFFF, 1), (0x7FFFFFFF, 1), (0x80000000, 0x80000000), (5, 7), (0x1_00000000, 0xFFFFFFFF)]):
    T(f'addc_{i}', [XO(10, 3, 4, 5)], {'r4': a, 'r5': b, 'ca': 1 - carry32(a, b)},
      {'r3': (a + b) & M64, 'ca': carry32(a, b)})
    r = (a + b) & M64
    s = sx(r, 32)
    T(f'addc_rc_{i}', [XO(10, 3, 4, 5, 1)], {'r4': a, 'r5': b},
      {'r3': r, 'ca': carry32(a, b), 'cr0': (int(s < 0), int(s > 0), int(s == 0), 0)})
for i, (a, ca) in enumerate([(0, 0), (0, 1), (1, 0), (0xFFFFFFFF, 1), (0x80000000, 0)]):
    T(f'addme_{i}', [XO(234, 3, 4, 0)], {'r4': a, 'ca': ca},
      {'r3': (a + ca - 1) & M64, 'ca': carry32(a, ca, 0xFFFFFFFF)})
    T(f'subfze_{i}', [XO(200, 3, 4, 0)], {'r4': a, 'ca': ca},
      {'r3': (~a + ca) & M64, 'ca': carry32(~a, ca)})
T('eqv', [X(31, 4, 3, 5, 284)], {'r4': 0x0123456789ABCDEF, 'r5': 0xFF00FF00F0F0F0F0},
  {'r3': ~(0x0123456789ABCDEF ^ 0xFF00FF00F0F0F0F0) & M64})
T('eqv_rc', [X(31, 4, 3, 5, 284, 1)], {'r4': 0x12345678, 'r5': 0x12345678},
  {'r3': M64, 'cr0': (1, 0, 0, 0)})

# ---------------------------------------------------------------- loads/stores with update
MEM = 0x10000
mem = {MEM: bytes.fromhex('8123456789ABCDEF3FC00000400921FB54442D18FFEEDDCCBBAA9988')}
T('lhzu', [D(41, 3, 4, 2)], {'r4': MEM, 'mem': mem}, {'r3': 0x4567, 'r4': MEM + 2})
T('lhzu_neg', [D(41, 3, 4, -2)], {'r4': MEM + 2, 'mem': mem}, {'r3': 0x8123, 'r4': MEM})
T('lhau', [D(43, 3, 4, 0)], {'r4': MEM, 'mem': mem}, {'r3': sx(0x8123, 16) & M64, 'r4': MEM})
T('lhau_pos', [D(43, 3, 4, 2)], {'r4': MEM, 'mem': mem}, {'r3': 0x4567, 'r4': MEM + 2})
T('lfsu', [D(49, 1, 4, 8)], {'r4': MEM, 'mem': mem}, {'f1': f64bits(1.5), 'r4': MEM + 8})
T('lfdu', [D(51, 1, 4, 12)], {'r4': MEM, 'mem': mem}, {'f1': 0x400921FB54442D18, 'r4': MEM + 12})
T('lbzux', [X(31, 3, 4, 5, 119)], {'r4': MEM, 'r5': 3, 'mem': mem}, {'r3': 0x67, 'r4': MEM + 3})
T('lhzux', [X(31, 3, 4, 5, 311)], {'r4': MEM + 6, 'r5': -2 & M64, 'mem': mem}, {'r3': 0x89AB, 'r4': MEM + 4})
T('lwzux', [X(31, 3, 4, 5, 55)], {'r4': MEM, 'r5': 4, 'mem': mem}, {'r3': 0x89ABCDEF, 'r4': MEM + 4})
T('ldux', [X(31, 3, 4, 5, 53)], {'r4': MEM, 'r5': 0, 'mem': mem}, {'r3': 0x8123456789ABCDEF, 'r4': MEM})
T('lfsux', [X(31, 1, 4, 5, 567)], {'r4': MEM + 4, 'r5': 4, 'mem': mem}, {'f1': f64bits(1.5), 'r4': MEM + 8})
T('lfdux', [X(31, 1, 4, 5, 631)], {'r4': MEM + 4, 'r5': 8, 'mem': mem}, {'f1': 0x400921FB54442D18, 'r4': MEM + 12})
OUTM = 0x20000
T('sthu', [D(45, 3, 4, 6)], {'r3': 0x1234ABCD, 'r4': OUTM},
  {'r4': OUTM + 6, 'mem': {OUTM: bytes(6) + b'\xAB\xCD' + bytes(8)}})
T('stfsu', [D(53, 1, 4, 4)], {'f1': f64bits(-2.25), 'r4': OUTM},
  {'r4': OUTM + 4, 'mem': {OUTM: bytes(4) + struct.pack('>f', -2.25) + bytes(8)}})
T('stfdu', [D(55, 1, 4, 8)], {'f1': f64bits(math.pi), 'r4': OUTM},
  {'r4': OUTM + 8, 'mem': {OUTM: bytes(8) + struct.pack('>d', math.pi)}})
T('stbux', [X(31, 3, 4, 5, 247)], {'r3': 0x1234ABCD, 'r4': OUTM, 'r5': 5},
  {'r4': OUTM + 5, 'mem': {OUTM: bytes(5) + b'\xCD' + bytes(10)}})
T('sthux', [X(31, 3, 4, 5, 439)], {'r3': 0x1234ABCD, 'r4': OUTM + 4, 'r5': -2 & M64},
  {'r4': OUTM + 2, 'mem': {OUTM: bytes(2) + b'\xAB\xCD' + bytes(12)}})
T('stdux', [X(31, 3, 4, 5, 181)], {'r3': 0x0102030405060708, 'r4': OUTM, 'r5': 8},
  {'r4': OUTM + 8, 'mem': {OUTM: bytes(8) + bytes(range(1, 9))}})
T('stfsux', [X(31, 1, 4, 5, 695)], {'f1': f64bits(0.1), 'r4': OUTM, 'r5': 12},
  {'r4': OUTM + 12, 'mem': {OUTM: bytes(12) + struct.pack('>f', 0.1)}})

# ---------------------------------------------------------------- branches and CR logic
# bdzf / bdnzt: test; addi r3,r3,1 (skipped when taken); blr. Branch disp 8 lands on blr.
for ctr in (1, 2):
    for eq in (0, 1):
        taken = (ctr - 1) == 0 and not eq
        T(f'bdzf_ctr{ctr}_eq{eq}', [BC(0b00010, 2, 8), ADDI(3, 3, 1)], {'ctr': ctr, 'cr0': (0, 0, eq, 0), 'r3': 10},
          {'ctr': ctr - 1, 'r3': 10 if taken else 11})
        taken = (ctr - 1) != 0 and eq
        T(f'bdnzt_ctr{ctr}_eq{eq}', [BC(0b01000, 2, 8), ADDI(3, 3, 1)], {'ctr': ctr, 'cr0': (0, 0, eq, 0), 'r3': 10},
          {'ctr': ctr - 1, 'r3': 10 if taken else 11})
# cror/crorc crD=cr1.gt (bit 5), crA=cr2.lt (bit 8), crB=cr3.so (bit 15)
for a in (0, 1):
    for b in (0, 1):
        init = {'cr1': (1, 0, 1, 1), 'cr2': (a, 0, 0, 0), 'cr3': (0, 0, 0, b)}
        T(f'cror_{a}{b}', [CRX(449, 5, 8, 15)], init, {'cr1': (1, a | b, 1, 1), 'cr2': (a, 0, 0, 0), 'cr3': (0, 0, 0, b)})
        T(f'crorc_{a}{b}', [CRX(417, 5, 8, 15)], init, {'cr1': (1, a | (1 - b), 1, 1)})

# ---------------------------------------------------------------- VMX integer
def vt(name, word, a, b, res, extra=None):
    init = {'v1': a, 'v2': b, 'v3': bytes(range(0xA0, 0xB0))}
    exp = {'v3': res}
    if extra: exp.update(extra)
    T(name, [word], init, exp)

vt('vaddsbs', VX(768, 3, 1, 2), V1, V2, lanes(V1, V2, 1, lambda x, y: ssat(8)(x + y), True))
vt('vaddsws', VX(896, 3, 1, 2), W1, W2, lanes(W1, W2, 4, lambda x, y: ssat(32)(x + y), True))
vt('vsubshs', VX(1856, 3, 1, 2), H1, H2, lanes(H1, H2, 2, lambda x, y: ssat(16)(x - y), True))
vt('vsububm', VX(1024, 3, 1, 2), V1, V2, lanes(V1, V2, 1, lambda x, y: x - y))
vt('vavguh', VX(1090, 3, 1, 2), H1, H2, lanes(H1, H2, 2, lambda x, y: (x + y + 1) >> 1))
vt('vmaxsh', VX(322, 3, 1, 2), H1, H2, lanes(H1, H2, 2, max, True))
vt('vminsh', VX(834, 3, 1, 2), H1, H2, lanes(H1, H2, 2, min, True))
HEQ = join([0x7FFF, 0x1111, 0x0001, 0x2222, 0x1234, 0x3333, 0x4000, 0x4444], 2)
def cmpres(a, b, size, fn, signed):
    r = lanes(a, b, size, lambda x, y: -1 if fn(x, y) else 0, signed)
    el = split(r, size)
    return r, (int(all(el)), 0, int(not any(el)), 0)
for nm, xo, a, b, size, fn, sg in [('vcmpequh', 70, H1, HEQ, 2, lambda x, y: x == y, False),
                                   ('vcmpgtsh', 838, H1, H2, 2, lambda x, y: x > y, True),
                                   ('vcmpgtsw', 902, W1, W2, 4, lambda x, y: x > y, True)]:
    r, c6 = cmpres(a, b, size, fn, sg)
    vt(nm, VXR(xo, 3, 1, 2), a, b, r)
    vt(nm + '_rc', VXR(xo, 3, 1, 2, 1), a, b, r, {'cr6': c6})
r, c6 = cmpres(H1, H1, 2, lambda x, y: x == y, False)
vt('vcmpequh_rc_all', VXR(70, 3, 1, 2, 1), H1, H1, r, {'cr6': c6})
r, c6 = cmpres(H1, H2, 2, lambda x, y: x == y, False)
vt('vcmpequh_rc_none', VXR(70, 3, 1, 2, 1), H1, H2, r, {'cr6': c6})
for simm in (-16, -1, 0, 5, 15):
    T(f'vspltish_{simm & 31}', [VX(844, 3, simm & 31, 0)], {}, {'v3': join([simm] * 8, 2)})
vt('vslh', VX(324, 3, 1, 2), H1, H2, lanes(H1, H2, 2, lambda x, y: x << (y & 15)))
vt('vsrh', VX(580, 3, 1, 2), H1, H2, lanes(H1, H2, 2, lambda x, y: x >> (y & 15)))
vt('vsrah', VX(836, 3, 1, 2), H1, H2, lanes(H1, H2, 2, lambda x, y: sx(x, 16) >> (y & 15)))
vt('vsrab', VX(772, 3, 1, 2), V1, V2, lanes(V1, V2, 1, lambda x, y: sx(x, 8) >> (y & 7)))
vt('vrlh', VX(68, 3, 1, 2), H1, H2, lanes(H1, H2, 2, lambda x, y: (x << (y & 15)) | (x >> (16 - (y & 15)))))
SRC = bytes(range(0x10, 0x20))
for sh in (0, 1, 5, 15):
    b = bytes(15) + bytes([sh << 3 | 0x87 & 0x07])
    want = SRC[sh:] + bytes(sh)
    vt(f'vslo_{sh}', VX(1036, 3, 1, 2), SRC, b, want)
    T(f'vslo128_{sh}', [VX128(912, 3, 1, 2)], {'v1': SRC, 'v2': b}, {'v3': want})
    T(f'vslo128_hi_{sh}', [VX128(912, 100, 65, 98)], {'v65': SRC, 'v98': b}, {'v100': want})

def pack(a, b, size, conv, signed):
    bits = size * 8
    ea = split(a, size) + split(b, size)
    if signed: ea = [sx(x, bits) for x in ea]
    return join([conv(x) for x in ea], size // 2)
for nm, xo, xop128, a, b, size, conv, sg in [
        ('vpkshss', 398, 512, H1, H2, 2, ssat(8), True),
        ('vpkswss', 462, 640, W1, W2, 4, ssat(16), True),
        ('vpkswus', None, 704, W1, W2, 4, usat(16), True),
        ('vpkuhus', None, 832, H1, H2, 2, usat(8), False)]:
    want = pack(a, b, size, conv, sg)
    if xo is not None:
        vt(nm, VX(xo, 3, 1, 2), a, b, want)
    T(nm + '128', [VX128(xop128, 3, 1, 2)], {'v1': a, 'v2': b}, {'v3': want})
    T(nm + '128_hi', [VX128(xop128, 127, 64, 33)], {'v64': a, 'v33': b}, {'v127': want})

FV = vf(1.5, -3.0, 70000.25, float('nan'))
FV2 = vf(4294967296.0, 0.4999, 1e-30, float('inf'))
def cfpux(v, u):
    out = []
    for x in struct.unpack('>4f', v):
        y = x * (1 << u)
        out.append(0 if (y != y or y <= 0) else 0xFFFFFFFF if y >= 4294967295.0 else int(y))
    return join(out, 4)
for u in (0, 1, 8, 31):
    T(f'vcfpuxws128_{u}', [VX128_3(624, 3, 2, u)], {'v2': FV}, {'v3': cfpux(FV, u)})
T('vcfpuxws128_big', [VX128_3(624, 70, 90, 0)], {'v90': FV2}, {'v70': cfpux(FV2, 0)})

MSK = bytes.fromhex('FF00F00F0FF0AA5500FFFF00123456FF')
def vsel(a, b, c): return bytes((x & ~m | y & m) & 0xFF for x, y, m in zip(a, b, c))
T('vsel128', [VX128(848, 3, 1, 2)], {'v1': V1, 'v2': V2, 'v3': MSK}, {'v3': vsel(V1, V2, MSK)})
T('vsel128_hi', [VX128(848, 99, 66, 34)], {'v66': V1, 'v34': V2, 'v99': MSK}, {'v99': vsel(V1, V2, MSK)})

# lvehx: only the addressed halfword is defined, so compare that element only.
VMEM = 0x30000
vbytes = bytes(range(0x40, 0x50))
for off in (0, 6, 14):
    mask = bytes(0xFF if off <= i < off + 2 else 0 for i in range(16))
    T(f'lvehx_{off}', [X(31, 3, 4, 5, 39)], {'r4': VMEM, 'r5': off, 'mem': {VMEM: vbytes}},
      {'v3': vbytes, 'v3_mask': mask})

# ---------------------------------------------------------------- batch 2: other changed instructions
# vcmpbfp: word bit 31 set unless a <= b, bit 30 set unless a >= -b (NaN sets both).
def cmpbfp(a, b):
    out = []
    for x, y in zip(struct.unpack('>4f', a), struct.unpack('>4f', b)):
        out.append((0 if x <= y else 0x80000000) | (0 if x >= -y else 0x40000000))
    r = join(out, 4)
    return r, (0, 0, int(not any(out)), 0)
BA = vf(0.5, 2.0, -3.0, float('nan'))
BB = vf(1.0, 1.0, 2.0, 1.0)
IN = vf(0.5, -1.0, 0.0, 1.0)
for nm, a, b in (('mixed', BA, BB), ('inside', IN, BB)):
    r, c6 = cmpbfp(a, b)
    vt(f'vcmpbfp_{nm}', VXR(966, 3, 1, 2), a, b, r)
    vt(f'vcmpbfp_rc_{nm}', VXR(966, 3, 1, 2, 1), a, b, r, {'cr6': c6})
    T(f'vcmpbfp128_{nm}', [VX128(384, 3, 1, 2, op=6)], {'v1': a, 'v2': b}, {'v3': r})
    T(f'vcmpbfp128_rc_{nm}', [VX128(448, 70, 41, 100, op=6)], {'v41': a, 'v100': b}, {'v70': r, 'cr6': c6})
HU1 = join([0xFFFF, 0x8000, 0x0001, 0x7FFF, 5, 6, 7, 8], 2)
HU2 = join([0x0001, 0x7FFF, 0x0001, 0x8000, 4, 6, 8, 0], 2)
for nm, a, b in (('some', HU1, HU2), ('all', HU1, join([0] * 8, 2)), ('none', HU2, HU2)):
    r, c6 = cmpres(a, b, 2, lambda x, y: x > y, False)
    vt(f'vcmpgtuh_rc_{nm}', VXR(582, 3, 1, 2, 1), a, b, r, {'cr6': c6})

# vpkd3d128 type 3 (float16_2), one word: word 3-shift of vD = half(x) << 16 | half(y), rest kept.
def VPKD3D(d, b, typ, mask, shift): return (6 << 26) | (1552 & 0x730) | vd128(d) | vb128(b) | (typ << 18) | (mask << 16) | (shift << 6)
def VUPKD3D(d, b, uimm): return VX128_3(2032, d, b, uimm)
OLD = join([0x11111111, 0x22222222, 0x33333333, 0x44444444], 4)
for shift in range(4):
    src = vf(1.0, -2.0, 7.0, 9.0)
    words = split(OLD, 4)
    words[3 - shift] = 0x3C00C000
    T(f'vpkd3d128_f16x2_s{shift}', [VPKD3D(3, 2, 3, 1, shift)], {'v2': src, 'v3': OLD}, {'v3': join(words, 4)})
T('vpkd3d128_f16x2_clamp', [VPKD3D(3, 2, 3, 1, 0)], {'v2': vf(200000.0, 65536.0, 0, 0), 'v3': OLD},
  {'v3': join([0x11111111, 0x22222222, 0x33333333, 0x7FFF7C00], 4)})
T('vpkd3d128_f16x2_small', [VPKD3D(3, 2, 3, 1, 0)], {'v2': vf(0.5, 2.0 ** -20, 0, 0), 'v3': OLD},
  {'v3': join([0x11111111, 0x22222222, 0x33333333, 0x38000010], 4)})
T('vupkd3d128_f16x2', [VUPKD3D(3, 2, 3 << 2)], {'v2': join([0x3C00C000, 0xAAAAAAAA, 0xBBBBBBBB, 0xCCCCCCCC], 4)},
  {'v3': vf(1.0, -2.0, 0.0, 1.0)})
T('vupkd3d128_f16x2_big', [VUPKD3D(3, 2, 3 << 2)], {'v2': join([0x7FFF7C00, 0, 0, 0], 4)},
  {'v3': vf(131008.0, 65536.0, 0.0, 1.0)})

# ---------------------------------------------------------------- batch 3: physics float/vector math
FA = vf(1.5, -2.0, 0.25, 3.0)
FB = vf(4.0, 0.5, -8.0, 2.0)
FC = vf(10.0, 1.0, 1.0, -6.0)
def fl(v): return struct.unpack('>4f', v)
def fmap(fn, *vs): return vf(*[fn(*xs) for xs in zip(*map(fl, vs))])
T('vmaddfp', [(4 << 26) | (3 << 21) | (1 << 16) | (2 << 11) | (4 << 6) | 46], {'v1': FA, 'v2': FB, 'v4': FC},
  {'v3': fmap(lambda a, b, c: a * c + b, FA, FB, FC)})          # vmaddfp vD,vA,vC,vB: A*C+B (C at bits 6..10)
T('vmaddfp128', [VX128(208, 3, 1, 2)], {'v1': FA, 'v2': FB, 'v3': FC}, {'v3': fmap(lambda a, b, d: a * b + d, FA, FB, FC)})
T('vmaddcfp128', [VX128(272, 3, 1, 2)], {'v1': FA, 'v2': FB, 'v3': FC}, {'v3': fmap(lambda a, b, d: a * d + b, FA, FB, FC)})
T('vnmsubfp128', [VX128(336, 3, 1, 2)], {'v1': FA, 'v2': FB, 'v3': FC}, {'v3': fmap(lambda a, b, d: d - a * b, FA, FB, FC)})
T('vmulfp128', [VX128(144, 3, 1, 2)], {'v1': FA, 'v2': FB}, {'v3': fmap(lambda a, b: a * b, FA, FB)})
d3 = sum(a * b for a, b in list(zip(fl(FA), fl(FB)))[:3])
d4 = sum(a * b for a, b in zip(fl(FA), fl(FB)))
T('vmsum3fp128', [VX128(400, 3, 1, 2)], {'v1': FA, 'v2': FB}, {'v3': vf(d3, d3, d3, d3)})
T('vmsum4fp128', [VX128(464, 3, 1, 2)], {'v1': FA, 'v2': FB}, {'v3': vf(d4, d4, d4, d4)})
# Fused multiply-add: the hardware rounds once. a*b = 1 - 2^-26 exactly, which is 1.0 once
# rounded to single, so an unfused multiply then add gives 0 instead of -2^-26.
FU_A, FU_B, FU_C = vf(*[1 + 2 ** -13] * 4), vf(*[1 - 2 ** -13] * 4), vf(*[-1.0] * 4)
T('vmaddfp128_fused', [VX128(208, 3, 1, 2)], {'v1': FU_A, 'v2': FU_B, 'v3': FU_C}, {'v3': vf(*[-2.0 ** -26] * 4)})
T('vnmsubfp128_fused', [VX128(336, 3, 1, 2)], {'v1': FU_A, 'v2': FU_B, 'v3': vf(*[1.0] * 4)}, {'v3': vf(*[2.0 ** -26] * 4)})

PERM_A, PERM_B = bytes(range(0x00, 0x10)), bytes(range(0x10, 0x20))
PC = bytes([0x1F, 0x00, 0x10, 0x0F, 0x05, 0x15, 0x2A, 0x3B, 0x08, 0x18, 0x07, 0x17, 0xEE, 0x01, 0x11, 0x0C])
def vperm(a, b, c): return bytes((a + b)[x & 0x1F] for x in c)
T('vperm', [(4 << 26) | (3 << 21) | (1 << 16) | (2 << 11) | (4 << 6) | 43], {'v1': PERM_A, 'v2': PERM_B, 'v4': PC},
  {'v3': vperm(PERM_A, PERM_B, PC)})
def VPERM128(d, a, b, c): return (5 << 26) | (0 & 0x210) | vd128(d) | va128(a) | vb128(b) | (c << 6)
T('vperm128', [VPERM128(100, 70, 40, 5)], {'v70': PERM_A, 'v40': PERM_B, 'v5': PC}, {'v100': vperm(PERM_A, PERM_B, PC)})

def VRLIMI(d, b, mask, rot): return (6 << 26) | (1808 & 0x730) | vd128(d) | vb128(b) | (mask << 16) | (rot << 6)
RB = join([0xA0, 0xA1, 0xA2, 0xA3], 4)
for mask, rot in ((0xF, 0), (0x8, 1), (0x5, 2), (0x3, 3), (0xE, 1)):
    old = split(OLD, 4); src = split(RB, 4)
    rotd = [src[(i + rot) % 4] for i in range(4)]
    want = [rotd[i] if mask & (8 >> i) else old[i] for i in range(4)]
    T(f'vrlimi128_m{mask:X}_r{rot}', [VRLIMI(3, 2, mask, rot)], {'v2': RB, 'v3': OLD}, {'v3': join(want, 4)})

CV = vf(1.75, -2.5, 3e9, float('nan'))
CV2 = vf(-3e9, 0.999, -0.999, 1e-3)
def ctsx(v, u):
    out = []
    for x in fl(v):
        y = x * (1 << u)
        out.append(0 if y != y else sat(int(y), -(1 << 31), (1 << 31) - 1))
    return join(out, 4)
for u in (0, 4):
    T(f'vctsxs_{u}', [VX(970, 3, u, 2)], {'v2': CV}, {'v3': ctsx(CV, u)})
    T(f'vcfpsxws128_{u}', [VX128_3(560, 3, 2, u)], {'v2': CV2}, {'v3': ctsx(CV2, u)})
SI = join([1, -3 & 0xFFFFFFFF, 1 << 20, 0x7FFFFFFF], 4)
for u in (0, 2):
    want = vf(*[sx(x, 32) / (1 << u) for x in split(SI, 4)])
    T(f'vcfsx_{u}', [VX(842, 3, u, 2)], {'v2': SI}, {'v3': want})
    T(f'vcsxwfp128_{u}', [VX128_3(688, 3, 2, u)], {'v2': SI}, {'v3': want})

# Scalar FPU. A-form: frD, frA, frB, frC, xo; fmadd frD = frA*frC + frB.
def AF(op, xo, d, a, b, c, rc=0): return (op << 26) | (d << 21) | (a << 16) | (b << 11) | (c << 6) | (xo << 1) | rc
def fx(xo, d, b): return (63 << 26) | (d << 21) | (b << 11) | (xo << 1)
def fd(x): return f64bits(x)
T('fmadd', [AF(63, 29, 1, 2, 3, 4)], {'f2': fd(1.5), 'f4': fd(-4.0), 'f3': fd(0.25)}, {'f1': fd(1.5 * -4.0 + 0.25)})
T('fmadd_fused', [AF(63, 29, 1, 2, 3, 4)], {'f2': fd(1 + 2 ** -30), 'f4': fd(1 - 2 ** -30), 'f3': fd(-1.0)}, {'f1': fd(-2.0 ** -60)})
T('fmsub_fused', [AF(63, 28, 1, 2, 3, 4)], {'f2': fd(1 + 2 ** -30), 'f4': fd(1 - 2 ** -30), 'f3': fd(1.0)}, {'f1': fd(-2.0 ** -60)})
T('fnmsub_fused', [AF(63, 30, 1, 2, 3, 4)], {'f2': fd(1 + 2 ** -30), 'f4': fd(1 - 2 ** -30), 'f3': fd(1.0)}, {'f1': fd(2.0 ** -60)})
T('fmadds', [AF(59, 29, 1, 2, 3, 4)], {'f2': fd(1.5), 'f4': fd(-4.0), 'f3': fd(0.25)}, {'f1': fd(-5.75)})
T('fmadds_fused', [AF(59, 29, 1, 2, 3, 4)], {'f2': fd(1 + 2 ** -13), 'f4': fd(1 - 2 ** -13), 'f3': fd(-1.0)}, {'f1': fd(-2.0 ** -26)})
T('fnmsubs', [AF(59, 30, 1, 2, 3, 4)], {'f2': fd(1.5), 'f4': fd(-4.0), 'f3': fd(0.25)}, {'f1': fd(6.25)})
T('frsp', [fx(12, 1, 2)], {'f2': fd(1 / 3)}, {'f1': fd(f32(f32bits(1 / 3)))})
T('frsp_max', [fx(12, 1, 2)], {'f2': fd(3.5e38)}, {'f1': fd(float('inf'))})
LO32 = bytes(4) + bytes([255] * 4) + bytes(8)
for nm, x, want in (('pos', 2.9, 2), ('neg', -2.9, -2), ('big', 1e20, 0x7FFFFFFF), ('nbig', -1e20, -0x80000000), ('nan', float('nan'), -0x80000000)):
    T(f'fctiwz_{nm}', [fx(15, 1, 2)], {'f2': fd(x)}, {'f1': want & M64, 'f1_mask': LO32})
for nm, x, want in (('pos', 3e12 + 0.5, 3000000000000), ('neg', -7.99, -7), ('big', 1e30, (1 << 63) - 1), ('nbig', -1e30, -(1 << 63)), ('nan', float('nan'), -(1 << 63))):
    T(f'fctidz_{nm}', [fx(815, 1, 2)], {'f2': fd(x)}, {'f1': want & M64})
for nm, a in (('pos', 1.0), ('zero', 0.0), ('negzero', -0.0), ('neg', -1.0), ('nan', float('nan'))):
    pick = 5.0 if (a == a and a >= 0) else 7.0
    T(f'fsel_{nm}', [AF(63, 23, 1, 2, 3, 4)], {'f2': fd(a), 'f4': fd(5.0), 'f3': fd(7.0)}, {'f1': fd(pick)})

# ---------------------------------------------------------------- output
def cpp_bytes(b): return '{' + ','.join(f'0x{x:02X}' for x in b) + '}'
def entries(st):
    out = []
    for k, val in st.items():
        if k.endswith('_mask'): continue
        if k == 'mem':
            for addr, data in val.items():
                for i in range(0, len(data), 16):
                    chunk = data[i:i + 16]
                    out.append(f"{{'m',0x{addr + i:X},{len(chunk)},{cpp_bytes(chunk.ljust(16, bytes(1)))},{cpp_bytes(bytes([255]*16))}}}")
        elif k[0] == 'v':
            mask = st.get(k + '_mask', bytes([255] * 16))
            out.append(f"{{'v',{int(k[1:])},16,{cpp_bytes(val)},{cpp_bytes(mask)}}}")
        elif k[0] == 'r' or k[0] == 'f':
            mask = st.get(k + '_mask', bytes([255] * 16))
            out.append(f"{{'{k[0]}',{int(k[1:])},8,{cpp_bytes((val & M64).to_bytes(8, 'big'))},{cpp_bytes(mask)}}}")
        elif k.startswith('cr'):
            out.append(f"{{'c',{int(k[2:])},4,{cpp_bytes(bytes(val).ljust(16, bytes(1)))},{cpp_bytes(bytes([255]*16))}}}")
        elif k == 'ca':
            out.append(f"{{'x',0,1,{cpp_bytes(bytes([val]).ljust(16, bytes(1)))},{cpp_bytes(bytes([255]*16))}}}")
        elif k == 'ctr':
            out.append(f"{{'t',0,8,{cpp_bytes((val & M64).to_bytes(8, 'big'))},{cpp_bytes(bytes([255]*16))}}}")
        else:
            raise ValueError(k)
    return out

os.makedirs(OUT, exist_ok=True)
with open(os.path.join(OUT, 'insn_list.txt'), 'w') as f:
    for name, words, _, _ in tests:
        f.write(name + ' ' + ' '.join(f'{w:08X}' for w in words) + '\n')
with open(os.path.join(OUT, 'insn_expect.inc'), 'w') as f:
    f.write('// Generated by gen_tests.py. Do not edit.\n')
    for i, (name, _, init, exp) in enumerate(tests):
        for tag, st in (('init', init), ('exp', exp)):
            e = entries(st) + ["{0,0,0,{},{}}"]
            f.write(f'static const StateEntry k_{tag}_{i}[] = {{ {", ".join(e)} }};\n')
    f.write('static const TestCase k_tests[] = {\n')
    for i, (name, _, _, _) in enumerate(tests):
        f.write(f'    {{ "{name}", k_init_{i}, k_exp_{i} }},\n')
    f.write('};\n')
print(f'{len(tests)} tests')
