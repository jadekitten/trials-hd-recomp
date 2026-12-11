"""Xenos shader microcode disassembler (for checking the translator against real shaders).

    python tools/xdis.py build/userdata/shaders/vs_XXXX.bin [...]

Input: microcode as written by TRIALS_DUMP_SHADERS (host-order 32-bit words).
"""
import struct
import sys

CF_NAMES = {0: "NOP", 1: "EXEC", 2: "EXEC_END", 3: "COND_EXEC", 4: "COND_EXEC_END", 5: "COND_PRED_EXEC",
            6: "COND_PRED_EXEC_END", 7: "LOOP_START", 8: "LOOP_END", 9: "COND_CALL", 10: "RETURN",
            11: "COND_JMP", 12: "ALLOC", 13: "COND_EXEC_PRED_CLEAN", 14: "COND_EXEC_PRED_CLEAN_END",
            15: "MARK_VS_FETCH_DONE"}
VEC = ["ADDv", "MULv", "MAXv", "MINv", "SETEv", "SETGTv", "SETGTEv", "SETNEv", "FRACv", "TRUNCv", "FLOORv",
       "MULADDv", "CNDEv", "CNDGTEv", "CNDGTv", "DOT4v", "DOT3v", "DOT2ADDv", "CUBEv", "MAX4v",
       "PRED_SETE_PUSHv", "PRED_SETNE_PUSHv", "PRED_SETGT_PUSHv", "PRED_SETGTE_PUSHv", "KILLEv", "KILLGTv",
       "KILLGTEv", "KILLNEv", "DSTv", "MOVAv", "?30", "?31"]
SCA = ["ADDs", "ADD_PREVs", "MULs", "MUL_PREVs", "MUL_PREV2s", "MAXs", "MINs", "SETEs", "SETGTs", "SETGTEs",
       "SETNEs", "FRACs", "TRUNCs", "FLOORs", "EXP_IEEE", "LOG_CLAMP", "LOG_IEEE", "RECIP_CLAMP", "RECIP_FF",
       "RECIP_IEEE", "RECIPSQ_CLAMP", "RECIPSQ_FF", "RECIPSQ_IEEE", "MOVAs", "MOVA_FLOORs", "SUBs",
       "SUB_PREVs", "PRED_SETEs", "PRED_SETNEs", "PRED_SETGTs", "PRED_SETGTEs", "PRED_SET_INVs",
       "PRED_SET_POPs", "PRED_SET_CLRs", "PRED_SET_RESTOREs", "KILLEs", "KILLGTs", "KILLGTEs", "KILLNEs",
       "KILLONEs", "SQRT_IEEE", "?41", "MUL_CONST_0", "MUL_CONST_1", "ADD_CONST_0", "ADD_CONST_1",
       "SUB_CONST_0", "SUB_CONST_1", "SIN", "COS", "RETAIN_PREV"] + ["?%d" % i for i in range(51, 64)]
XYZW = "xyzw"


def swz(s):
    return "".join(XYZW[((s >> (2 * i)) + i) & 3] for i in range(4))


def src(reg, sel, swiz, neg, absconst):
    if sel:
        r = "r%d" % (reg & 0x3F)
        if reg & 0x40: r = "r[%d+aL]" % (reg & 0x3F)
        if reg & 0x80: r = "|%s|" % r
    else:
        r = "c%d" % reg
        if absconst: r = "|%s|" % r
    return ("-" if neg else "") + r + "." + swz(swiz)


def dis(path):
    data = open(path, "rb").read()
    w = list(struct.unpack("<%dI" % (len(data) // 4), data))
    slots = len(w) // 3
    is_ps = "ps_" in path.replace("\\", "/").split("/")[-1]
    print("==== %s (%d dwords)" % (path, len(w)))
    cf_end = slots
    pair = 0
    execs = []
    while pair < slots and pair < cf_end:
        d0, d1, d2 = w[pair * 3:pair * 3 + 3]
        for lo, hi in ((d0, d1 & 0xFFFF), ((d1 >> 16) | ((d2 << 16) & 0xFFFFFFFF), d2 >> 16)):
            op = (hi >> 12) & 0xF
            text = CF_NAMES[op]
            if op in (1, 2, 3, 4, 5, 6, 13, 14):
                addr, count, seq = lo & 0xFFF, (lo >> 12) & 7, (lo >> 16) & 0xFFF
                text += " addr %d count %d seq %03X" % (addr, count, seq)
                if op in (3, 4):
                    text += " bool %d cond %d" % ((hi >> 2) & 0xFF, (hi >> 10) & 1)
                if op in (5, 6, 13, 14):
                    text += " pred cond %d" % ((hi >> 10) & 1)
                if count:
                    cf_end = min(cf_end, addr)
                    execs.append((addr, count, seq))
            elif op == 12:
                text += " size %d type %d" % (lo & 7, (hi >> 8) & 3)  # rough
            print("  cf: %s  [%08X %04X]" % (text, lo, hi))
        pair += 1
    for addr, count, seq in execs:
        for k in range(count):
            a, b, c = w[(addr + k) * 3:(addr + k) * 3 + 3]
            fetch = (seq >> (2 * k)) & 1
            if fetch:
                fop = a & 0x1F
                dst = (a >> 12) & 0x3F
                srcr = (a >> 5) & 0x3F
                if fop == 0:
                    slot = ((a >> 20) & 0x1F) * 3 + ((a >> 25) & 3)
                    dsw = "".join("xyzw01?_"[(b >> (3 * i)) & 7] for i in range(4))
                    fmt = (b >> 16) & 0x3F
                    signed, numint, mini = (b >> 12) & 1, (b >> 13) & 1, (b >> 30) & 1
                    off = (((c >> 8) & 0x7FFFFF) ^ 0x400000) - 0x400000
                    print("  %3d: VFETCH%s r%d.%s, r%d.%s, vf%d fmt %d stride %d offset %d signed %d int %d round %d" % (
                        addr + k, "_MINI" if mini else "", dst, dsw, srcr, XYZW[(a >> 30) & 3], slot, fmt, c & 0xFF, off,
                        signed, numint, (b >> 15) & 1))
                elif fop == 1:
                    dsw = "".join("xyzw01?_"[(b >> (3 * i)) & 7] for i in range(4))
                    ssw = "".join(XYZW[(a >> (26 + 2 * i)) & 3] for i in range(3))
                    print("  %3d: TFETCH r%d.%s, r%d.%s, tf%d  [%08X %08X %08X]" % (
                        addr + k, dst, dsw, srcr, ssw, (a >> 20) & 0x1F, a, b, c))
                else:
                    print("  %3d: FETCH op %d [%08X %08X %08X]" % (addr + k, fop, a, b, c))
                continue
            vdst, sdst = a & 0x3F, (a >> 8) & 0x3F
            absc, export = (a >> 7) & 1, (a >> 15) & 1
            vmask, smask = (a >> 16) & 0xF, (a >> 20) & 0xF
            vclamp, sclamp = (a >> 24) & 1, (a >> 25) & 1
            sop = (a >> 26) & 0x3F
            sw3, sw2, sw1 = b & 0xFF, (b >> 8) & 0xFF, (b >> 16) & 0xFF
            n3, n2, n1 = (b >> 24) & 1, (b >> 25) & 1, (b >> 26) & 1
            pcond, pred = (b >> 27) & 1, (b >> 28) & 1
            rel = (b >> 29) & 7
            r3, r2, r1 = c & 0xFF, (c >> 8) & 0xFF, (c >> 16) & 0xFF
            vop = (c >> 24) & 0x1F
            s3, s2, s1 = (c >> 29) & 1, (c >> 30) & 1, (c >> 31) & 1
            m = lambda x: "".join(XYZW[i] if (x >> i) & 1 else "_" for i in range(4))
            dname = lambda d: ("o%d" % d if export else "r%d" % d)
            pre = ("(%sp) " % ("" if pcond else "!")) if pred else ""
            print("  %3d: %s%s%s %s.%s, %s, %s, %s" % (addr + k, pre, VEC[vop], "_sat" if vclamp else "", dname(vdst),
                  m(vmask), src(r1, s1, sw1, n1, absc), src(r2, s2, sw2, n2, absc), src(r3, s3, sw3, n3, absc)))
            print("       + %s%s %s.%s, %s (a=%s b=%s)%s" % (SCA[sop], "_sat" if sclamp else "", dname(sdst), m(smask),
                  src(r3, s3, sw3, n3, absc), XYZW[sw3 & 3], XYZW[((sw3 >> 6) + 3) & 3],
                  "  rel %d" % rel if rel else ""))


for p in sys.argv[1:]:
    dis(p)
