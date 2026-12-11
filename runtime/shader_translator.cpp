// Xenos shader microcode -> HLSL (Phase 3b).
//
// A Xenos shader is a control flow program (48-bit instructions, two per three dwords)
// whose exec clauses run ALU and fetch instructions (three dwords each). Each ALU
// instruction has a vector and a scalar half that read their sources before either writes.
// The translation is straight-line HLSL: exec clauses in order, conditional execs as `if`
// blocks, EXEC_END as the end of the program. Loops, calls and jumps are not supported yet
// (the menus do not use them); a shader that uses them fails with a message.
//
// Interface with the renderer (all shaders):
//   b0  XeFloatConstants  float4 xe_c[256]  (vertex: c0-c255; pixel: c256-c511 of the file)
//   b1  XeFetchConstants  uint4 xe_fetch[48] (the 192 fetch constant dwords at 0x4800)
//   b2  XeBoolLoop        uint4 xe_bool[2], xe_loop[8]
//   b3  XeSystem          see the prelude below
//   t0  xe_memory         guest physical memory (byte address = GPU address)
//   t1+N, s(N)            texture and sampler for texture fetch constant N
// Vertex shaders export TEXCOORD0-15 (Xenos interpolators o0-o15) and SV_Position (o62);
// pixel shaders read them into r0-r15 and export SV_Target0-3 (o0-o3) and SV_Depth (o61).
//
// Encodings follow the Xenos documentation in Xenia (hardware reference, no code copied).
#include "gpu.h"
#include <array>
#include <d3dcompiler.h>
#include <filesystem>
#include <windows.h>

namespace
{
    constexpr const char* kPrelude = R"(// Generated from Xenos microcode by runtime/shader_translator.cpp
cbuffer XeFloatConstants : register(b0) { float4 xe_c[256]; };
cbuffer XeFetchConstants : register(b1) { uint4 xe_fetch[48]; };
cbuffer XeBoolLoop : register(b2) { uint4 xe_bool[2]; uint4 xe_loop[8]; };
cbuffer XeSystem : register(b3)
{
    uint xe_flags;              // bit 0: position w is 1/w, bit 1: xyz not divided by w
    int xe_vertex_index_offset; // VGT_INDX_OFFSET
    int xe_param_gen;           // pixel shader register given the pixel position, or -1
    uint xe_pad0;
    float4 xe_ndc_scale;        // guest position -> D3D clip space
    float4 xe_ndc_offset;
    float4 xe_color_scale;      // per render target: 1/32 for the +-32 fixed-point 16-bit formats
    float4 xe_color_max;        // per render target: 31.875 for 7e3 float formats, else a large value
    float4 xe_point_size;       // point lists: default diameter x, y, minimum, maximum
    float4 xe_point_scale;
    uint4 xe_export;            // memory export window: guest byte address, buffer offset, size
    uint4 xe_alpha_test;        // x: RB_COLORCONTROL function (bits 0-2) and enable (bit 3); y: reference (float bits)
    float4 xe_debug_rect;       // TRIALS_TILES: outline this rectangle (target pixels) in xe_debug_tint
    float4 xe_debug_tint;
};
RWByteAddressBuffer xe_export_buffer : register(u0);   // memory export results, read back by vertex fetch
ByteAddressBuffer xe_memory : register(t0);

uint XeSwap(uint v, uint endian)
{
    if (endian == 1) return ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu);
    if (endian == 2) return (v << 24) | ((v & 0xFF00u) << 8) | ((v >> 8) & 0xFF00u) | (v >> 24);
    if (endian == 3) return (v << 16) | (v >> 16);
    return v;
}
uint XeFetchDword(uint slot, uint i)
{
    uint4 f = xe_fetch[slot >> 1];
    return (slot & 1) ? (i ? f.w : f.z) : (i ? f.y : f.x);
}
uint XeVertexDword(uint slot, uint dwordIndex)
{
    // Bit 31 of the address: the stream was written by memory export and lives in xe_export_buffer.
    uint raw = XeFetchDword(slot, 0), base = raw & 0x1FFFFFFCu;
    // (Not ?:, which evaluates both sides; root UAVs have no bounds checking, hence the clamp.)
    uint v;
    [branch] if (raw & 0x80000000u) v = xe_export_buffer.Load(min(base + dwordIndex * 4, 0x3FFFFFCu));
    else v = xe_memory.Load(base + dwordIndex * 4);
    return XeSwap(v, XeFetchDword(slot, 1) & 3);
}
// Memory export: eA is the stream constant plus the element index: x = base address in
// dwords (bits 0-29), y = 2^23 + index, z = endian (bits 0-2), format (8-13), number
// format (16-18), red/blue swap (19), w = 2^23 + element count. eM<k> goes to index + k,
// stored as guest memory would hold it.
void XeMemExport(float4 eA, float4 v, uint k)
{
    uint4 a = asuint(eA);
    uint index = (a.y & 0x7FFFFFu) + k;
    if (index >= (a.w & 0x7FFFFFu)) return;
    uint endian = a.z & 7u, format = (a.z >> 8) & 0x3Fu, number = (a.z >> 16) & 7u;
    if ((a.z >> 19) & 1u) v = v.zyxw;
    uint size = (format == 32u || format == 37u) ? 8u : format == 38u ? 16u : 4u;
    uint address = (a.x & 0x3FFFFFFFu) * 4u + index * size;
    if (address < xe_export.x || address + size > xe_export.x + xe_export.z) return;
    uint at = address - xe_export.x + xe_export.y;
    uint4 d = 0u;
    if (format == 6u)
    {
        uint4 c = number == 1u ? uint4(int4(round(clamp(v, -1.0, 1.0) * 127.0))) & 0xFFu : uint4(round(saturate(v) * 255.0));
        d.x = c.x | (c.y << 8) | (c.z << 16) | (c.w << 24);
    }
    else if (format == 31u || format == 32u)
    {
        d.x = f32tof16(v.x) | (f32tof16(v.y) << 16);
        d.y = f32tof16(v.z) | (f32tof16(v.w) << 16);
    }
    else d = asuint(v);
    xe_export_buffer.Store(at, XeSwap(d.x, endian));
    if (size >= 8u) xe_export_buffer.Store(at + 4u, XeSwap(d.y, endian));
    if (size >= 16u) { xe_export_buffer.Store(at + 8u, XeSwap(d.z, endian)); xe_export_buffer.Store(at + 12u, XeSwap(d.w, endian)); }
}
// Texture fetch constant sign modes (dword 0 bits 2-9, two bits per component):
// 0 unsigned, 1 signed (8-bit formats here; 16-bit ones use SNORM views), 2 biased (2x - 1), 3 gamma.
float4 XeTextureSign(float4 f, uint tex)
{
    uint d0 = xe_fetch[(tex * 6u) >> 2][(tex * 6u) & 3u];
    uint d1 = xe_fetch[(tex * 6u + 1u) >> 2][(tex * 6u + 1u) & 3u];
    uint format = d1 & 0x3Fu;
    bool bytes = format == 2u || format == 6u || format == 10u;
    bool shorts = format == 24u || format == 25u || format == 26u;
    uint d3 = xe_fetch[(tex * 6u + 3u) >> 2][(tex * 6u + 3u) & 3u];
    // Number format integer (word 3 bit 0): the raw integer, scaled only by the exponent
    // adjust (shadow maps read signed 16-bit values with an adjust of -15). Host views
    // are normalised (16-bit signed ones are SNORM), so undo the normalisation.
    bool integer = (d3 & 1u) != 0u;
    float4 r = f;
    [unroll] for (uint i = 0u; i < 4u; i++)
    {
        uint s = (d0 >> (2u + 2u * i)) & 3u;
        if (s == 1u && bytes)
        {
            float b = round(f[i] * 255.0);
            b = b >= 128.0 ? b - 256.0 : b;
            r[i] = max(b / 127.0, -1.0);
        }
        else if (integer && shorts) r[i] = round(f[i] * (s == 1u ? 32767.0 : 65535.0));
        else if (s == 2u) r[i] = f[i] * 2.0 - 1.0;
        else if (s == 3u) r[i] = pow(max(f[i], 0.0), 2.2);
    }
    int expAdjust = int(d3 << 13) >> 26;    // bits 13-18, signed
    return r * exp2(float(expAdjust));
}
uint XeHalves(uint v) { return v; }   // x in the low half: swapping made the shadow maps worse
float XeUnorm8(uint v, uint s) { return float((v >> s) & 0xFF) / 255.0; }
float XeSnorm8(uint v, uint s) { return max(float(int(v << (24 - s)) >> 24) / 127.0, -1.0); }
float XeUnorm16(uint v, uint s) { return float((v >> s) & 0xFFFF) / 65535.0; }
float XeSnorm16(uint v, uint s) { return max(float(int(v << (16 - s)) >> 16) / 32767.0, -1.0); }
float4 XeCube(float3 v)
{
    float3 a = abs(v);
    if (a.z >= a.x && a.z >= a.y) return float4(-v.y, v.z < 0.0 ? -v.x : v.x, 2.0 * v.z, v.z < 0.0 ? 5.0 : 4.0);
    if (a.y >= a.x) return float4(v.y < 0.0 ? -v.z : v.z, v.x, 2.0 * v.y, v.y < 0.0 ? 3.0 : 2.0);
    return float4(-v.y, v.x < 0.0 ? v.z : -v.z, 2.0 * v.x, v.x < 0.0 ? 1.0 : 0.0);
}
float3 XeCubeDirection(float3 c)
{
    float sc = (c.x - 1.5) * 2.0, tc = (c.y - 1.5) * 2.0;
    switch (uint(c.z + 0.5))
    {
    case 0: return float3(1.0, -tc, -sc);
    case 1: return float3(-1.0, -tc, sc);
    case 2: return float3(sc, 1.0, tc);
    case 3: return float3(sc, -1.0, -tc);
    case 4: return float3(sc, -tc, 1.0);
    default: return float3(-sc, -tc, -1.0);
    }
}
float4 XePosition(float4 p)
{
    if (xe_flags & 1) p.w = 1.0 / p.w;
    if (xe_flags & 2) p.xy *= p.w;
    if (xe_flags & 4) p.z *= p.w;
    p.xyz = p.xyz * xe_ndc_scale.xyz + xe_ndc_offset.xyz * p.w;
    return p;
}
)";

    const char* kSwz = "xyzw";

    std::string Swizzle(uint32_t s)
    {
        std::string r = ".";
        for (int i = 0; i < 4; i++) r += kSwz[((s >> (2 * i)) + i) & 3];
        return r;
    }

    struct Translator
    {
        uint32_t type;
        const std::vector<uint32_t>& c;
        Xenos::Translation& out;
        std::string body;
        std::set<uint32_t> temps;
        bool usesA0 = false, usesPredicate = false;
        int indent = 1;

        Translator(uint32_t t, const std::vector<uint32_t>& code, Xenos::Translation& o) : type(t), c(code), out(o) {}

        void Line(const std::string& s) { body += std::string(indent * 4, ' ') + s + "\n"; }
        bool Fail(const std::string& e) { if (out.error.empty()) out.error = e; return false; }

        std::string Temp(uint32_t r) { temps.insert(r & 0x3F); return "r" + std::to_string(r & 0x3F); }

        // ALU source n (1-3) of an instruction, swizzled, with abs and negate applied.
        std::string Source(const uint32_t* in, int n)
        {
            uint32_t reg = (in[2] >> (8 * (3 - n))) & 0xFF;
            uint32_t sel = (in[2] >> (32 - n)) & 1;          // src1 bit 31, src2 bit 30, src3 bit 29
            // The scalar *_CONST_* ops (42-47) always read a constant as src3; its select bit is
            // then a bit of their temp register number, not a temp/constant switch.
            uint32_t sop = (in[0] >> 26) & 0x3F;
            if (n == 3 && sop >= 42 && sop <= 47) sel = 0;
            uint32_t swiz = (in[1] >> (8 * (3 - n))) & 0xFF;
            uint32_t neg = (in[1] >> (27 - n)) & 1;          // src1 bit 26, src2 bit 25, src3 bit 24
            std::string v;
            if (sel)
            {
                // Relative temps would add aL; only one pixel shader uses them, outside any
                // loop, where aL is 0, so the register itself is read.
                v = Temp(reg);
                if (reg & 0x80) v = "abs(" + v + ")";
            }
            else
            {
                // Constants: the first constant operand uses the const_0 relative flag, the
                // second const_1 (src1 is the first unless it is a temp, and so on).
                uint32_t before = 0;
                for (int m = 1; m < n; m++) before += ((in[2] >> (32 - m)) & 1) == 0;
                bool relFlag = before == 0 ? ((in[1] >> 31) & 1) : ((in[1] >> 30) & 1);
                bool absolute = (in[1] >> 29) & 1;
                std::string index = std::to_string(reg);
                if (relFlag && absolute) { usesA0 = true; index = "(xe_a0 + " + index + ") & 255"; }
                else if (relFlag) index = "(xe_aL + " + index + ") & 255";
                v = "xe_c[" + index + "]";
                if ((in[0] >> 7) & 1) v = "abs(" + v + ")";
            }
            v = "(" + v + ")" + Swizzle(swiz);
            return neg ? "(-" + v + ")" : v;
        }

        std::string Mask(uint32_t m)
        {
            std::string r = ".";
            for (int i = 0; i < 4; i++)
                if ((m >> i) & 1) r += kSwz[i];
            return r;
        }

        // Destination for an export register, or empty if unsupported.
        std::string Export(uint32_t d)
        {
            if (type == 0)
            {
                if (d == 62) return "xe_position";
                if (d == 63) return "xe_point";
                if (d == 32) return "xe_eA";
                if (d >= 33 && d <= 37) { out.memExportMask |= 1u << (d - 33); return "xe_eM" + std::to_string(d - 33); }
                if (d < 16) { out.interpolatorMask |= 1u << d; return "xe_out.o" + std::to_string(d); }
            }
            else
            {
                if (d < 4) { out.colorMask |= 1u << d; return "xe_color" + std::to_string(d); }
                if (d == 61) { out.writesDepth = true; return "xe_depth4"; }
            }
            Fail("export to register " + std::to_string(d));
            return "";
        }

        void Write(const std::string& dst, uint32_t mask, const std::string& value)
        {
            if (!mask || dst.empty()) return;
            if (mask == 0xF) Line(dst + " = " + value + ";");
            else
            {
                std::string m = Mask(mask);
                Line(dst + m + " = (" + value + ")" + m + ";");
            }
        }

        bool Alu(const uint32_t* in)
        {
            uint32_t vdst = in[0] & 0x3F, sdst = (in[0] >> 8) & 0x3F;
            bool vrel = (in[0] >> 6) & 1, srel = (in[0] >> 14) & 1, exp = (in[0] >> 15) & 1;
            uint32_t vmask = (in[0] >> 16) & 0xF, smask = (in[0] >> 20) & 0xF;
            bool vclamp = (in[0] >> 24) & 1, sclamp = (in[0] >> 25) & 1;
            uint32_t sop = (in[0] >> 26) & 0x3F, vop = (in[2] >> 24) & 0x1F;
            bool predicated = (in[1] >> 28) & 1, predCond = (in[1] >> 27) & 1;
            uint32_t sel3 = (in[2] >> 29) & 1;
            // Exports always go to the vector destination, so the scalar relative bit means
            // nothing there (the point-list vertex shader sets it on its exports).
            if (vrel || (srel && !exp)) return Fail("relative destination register");

            if (predicated)
            {
                usesPredicate = true;
                Line(std::string("if (") + (predCond ? "" : "!") + "xe_p)");
                Line("{");
                indent++;
            }

            std::string s1 = Source(in, 1), s2 = Source(in, 2), s3 = Source(in, 3);
            Line("{");
            indent++;
            Line("float4 s1 = " + s1 + ", s2 = " + s2 + ", s3 = " + s3 + ";");

            // Vector op.
            std::string v;
            switch (vop)
            {
            case 0: v = "s1 + s2"; break;
            case 1: v = "s1 * s2"; break;
            case 2: v = "max(s1, s2)"; break;
            case 3: v = "min(s1, s2)"; break;
            case 4: v = "float4(s1 == s2)"; break;
            case 5: v = "float4(s1 > s2)"; break;
            case 6: v = "float4(s1 >= s2)"; break;
            case 7: v = "float4(s1 != s2)"; break;
            case 8: v = "frac(s1)"; break;
            case 9: v = "trunc(s1)"; break;
            case 10: v = "floor(s1)"; break;
            case 11: v = "s1 * s2 + s3"; break;
            case 12: v = "(s1 == 0.0) ? s2 : s3"; break;
            case 13: v = "(s1 >= 0.0) ? s2 : s3"; break;
            case 14: v = "(s1 > 0.0) ? s2 : s3"; break;
            case 15: v = "dot(s1, s2).xxxx"; break;
            case 16: v = "dot(s1.xyz, s2.xyz).xxxx"; break;
            case 17: v = "(s1.x * s2.x + s1.y * s2.y + s3.x).xxxx"; break;
            case 18: v = "XeCube(float3(s1.z, s1.w, s1.x))"; break;
            case 19: v = "max(max(s1.x, s1.y), max(s1.z, s1.w)).xxxx"; break;
            case 24: case 25: case 26: case 27:
            {
                if (type != 1) return Fail("kill in a vertex shader");
                static const char* ops[] = { "==", ">", ">=", "!=" };
                Line(std::string("bool kill = any(s1 ") + ops[vop - 24] + " s2);");
                Line("if (kill) discard;");
                v = "float4(kill.xxxx)";
                break;
            }
            case 28: v = "float4(1.0, s1.y * s2.y, s1.z, s2.w)"; break;
            case 29: usesA0 = true; Line("xe_a0 = int(floor(s1.w + 0.5));"); v = "s1"; break;
            default: return Fail("vector op " + std::to_string(vop));
            }
            Line("float4 v = " + v + ";");
            if (vclamp) Line("v = saturate(v);");

            // Scalar op: a is the source's w swizzle slot, b its x slot. The *_CONST_* ops take
            // a constant (src3, component a) and a temp register encoded in the swizzle and
            // opcode (component b).
            // s3 is already swizzled, so the slots are read directly (decoding the component from
            // the raw swizzle here as well applied the swizzle twice).
            uint32_t swiz3 = (in[1]) & 0xFF;
            std::string a = "s3.w";
            std::string b = "s3.x";
            std::string s;
            switch (sop)
            {
            case 0: s = a + " + " + b; break;
            case 1: s = a + " + xe_ps"; break;
            case 2: s = a + " * " + b; break;
            case 3: s = a + " * xe_ps"; break;
            case 5: s = "max(" + a + ", " + b + ")"; break;
            case 6: s = "min(" + a + ", " + b + ")"; break;
            case 7: s = "float(" + a + " == 0.0)"; break;
            case 8: s = "float(" + a + " > 0.0)"; break;
            case 9: s = "float(" + a + " >= 0.0)"; break;
            case 10: s = "float(" + a + " != 0.0)"; break;
            case 11: s = "frac(" + a + ")"; break;
            case 12: s = "trunc(" + a + ")"; break;
            case 13: s = "floor(" + a + ")"; break;
            case 14: s = "exp2(" + a + ")"; break;
            case 15: s = "max(log2(" + a + "), -3.402823466e38)"; break;
            case 16: s = "log2(" + a + ")"; break;
            case 17: s = "clamp(1.0 / " + a + ", -3.402823466e38, 3.402823466e38)"; break;
            case 18: s = "(" + a + " == 0.0 ? 0.0 : 1.0 / " + a + ")"; break;
            case 19: s = "1.0 / " + a; break;
            case 20: s = "clamp(rsqrt(" + a + "), -3.402823466e38, 3.402823466e38)"; break;
            case 21: s = "(" + a + " == 0.0 ? 0.0 : rsqrt(" + a + "))"; break;
            case 22: s = "rsqrt(" + a + ")"; break;
            case 23: usesA0 = true; Line("xe_a0 = int(floor(" + a + " + 0.5));"); s = a; break;
            case 24: usesA0 = true; Line("xe_a0 = int(floor(" + a + "));"); s = a; break;
            case 25: s = a + " - " + b; break;
            case 26: s = a + " - xe_ps"; break;
            case 27: usesPredicate = true; Line("xe_p = " + a + " == 0.0;"); s = "(xe_p ? 0.0 : 1.0)"; break;
            case 28: usesPredicate = true; Line("xe_p = " + a + " != 0.0;"); s = "(xe_p ? 0.0 : 1.0)"; break;
            case 29: usesPredicate = true; Line("xe_p = " + a + " > 0.0;"); s = "(xe_p ? 0.0 : 1.0)"; break;
            case 30: usesPredicate = true; Line("xe_p = " + a + " >= 0.0;"); s = "(xe_p ? 0.0 : 1.0)"; break;
            case 33: usesPredicate = true; Line("xe_p = false;"); s = "3.402823466e38"; break;
            case 34: usesPredicate = true; Line("xe_p = " + a + " == 0.0;"); s = "(xe_p ? 0.0 : " + a + ")"; break;
            case 35: case 36: case 37: case 38: case 39:
            {
                if (type != 1) return Fail("kill in a vertex shader");
                static const char* conds[] = { " == 0.0", " > 0.0", " >= 0.0", " != 0.0", " == 1.0" };
                Line("bool skill = " + a + conds[sop - 35] + ";");
                Line("if (skill) discard;");
                s = "float(skill)";
                break;
            }
            case 40: s = "sqrt(" + a + ")"; break;
            case 42: case 43: case 44: case 45: case 46: case 47:
            {
                // The constant operand is src3; the temp register is (swizzle & 0x3C) |
                // (src3 select << 1) | (opcode & 1), read at component b.
                // src3's negate bit applies to both operands (there is only one): the lighting
                // fog is (-start) - (-distance); negating only the constant made it
                // -start - distance, so fog never applied and the sky stayed at its lit colour.
                uint32_t tempReg = (swiz3 & 0x3C) | (sel3 << 1) | (sop & 1);
                std::string t = Temp(tempReg) + "." + std::string(1, kSwz[swiz3 & 3]);
                if ((in[1] >> 24) & 1) t = "(-" + t + ")";
                static const char* ops[] = { " * ", " + ", " - " };
                s = a + ops[(sop - 42) / 2] + t;
                break;
            }
            case 48: s = "sin(" + a + ")"; break;
            case 49: s = "cos(" + a + ")"; break;
            case 50: s = "xe_ps"; break;
            default: return Fail("scalar op " + std::to_string(sop));
            }
            Line("float s = " + s + ";");
            if (sclamp) Line("s = saturate(s);");

            if (exp)
            {
                // Exports: the scalar result goes to the vector destination's export; a
                // component in both masks is written with 1.0.
                std::string dst = Export(vdst);
                uint32_t both = vmask & smask;
                Write(dst, vmask & ~both, "v");
                Write(dst, smask & ~both, "s.xxxx");
                Write(dst, both, "float4(1.0, 1.0, 1.0, 1.0)");
            }
            else
            {
                if (vmask) Write(Temp(vdst), vmask, "v");
                if (smask) Write(Temp(sdst), smask, "s.xxxx");
            }
            Line("xe_ps = s;");
            indent--;
            Line("}");
            if (predicated) { indent--; Line("}"); }
            return out.error.empty();
        }

        // Destination swizzle of a fetch: 3 bits per component (0-3 xyzw, 4 = 0, 5 = 1, 7 = keep).
        void FetchWrite(uint32_t dst, uint32_t dstSwiz, const std::string& value)
        {
            std::string r = Temp(dst);
            for (int i = 0; i < 4; i++)
            {
                uint32_t sel = (dstSwiz >> (3 * i)) & 7;
                if (sel == 7) continue;
                std::string v = sel < 4 ? "f." + std::string(1, kSwz[sel]) : sel == 4 ? "0.0" : sel == 5 ? "1.0" : "";
                if (v.empty()) { Fail("fetch destination swizzle 6"); return; }
                Line(r + "." + kSwz[i] + " = " + v + ";");
            }
        }

        bool VertexFetch(const uint32_t* in, uint32_t& lastSlot, uint32_t& lastStride)
        {
            if (type != 0) return Fail("vertex fetch in a pixel shader");
            uint32_t src = (in[0] >> 5) & 0x3F, dst = (in[0] >> 12) & 0x3F;
            uint32_t srcComp = (in[0] >> 30) & 3;
            if ((in[0] >> 11) & 1 || (in[0] >> 18) & 1) return Fail("relative vertex fetch register");
            uint32_t slot = ((in[0] >> 20) & 0x1F) * 3 + ((in[0] >> 25) & 3);
            uint32_t dstSwiz = in[1] & 0xFFF;
            bool isSigned = (in[1] >> 12) & 1, isInt = (in[1] >> 13) & 1, rounded = (in[1] >> 15) & 1;
            uint32_t format = (in[1] >> 16) & 0x3F;
            int32_t expAdjust = int32_t(in[1] << 2) >> 26;   // bits 24-29
            bool mini = (in[1] >> 30) & 1;
            uint32_t stride = in[2] & 0xFF;
            int32_t offset = int32_t(in[2] << 1) >> 9;
            if (mini) { slot = lastSlot; stride = lastStride; }
            else { lastSlot = slot; lastStride = stride; }

            Line("{");
            indent++;
            std::string idx = std::string(rounded ? "round(" : "floor(") + Temp(src) + "." + kSwz[srcComp] + ")";
            Line("uint vi = uint(int(" + idx + "));");   // r0.x already includes VGT_INDX_OFFSET
            Line("uint vd = vi * " + std::to_string(stride) + "u + " + std::to_string(uint32_t(offset)) + "u;");
            auto dw = [&](int i) { return "XeVertexDword(" + std::to_string(slot) + "u, vd + " + std::to_string(i) + "u)"; };
            std::string f;
            auto norm8 = [&](const char* s) { return std::string(isSigned ? "XeSnorm8(" : "XeUnorm8(") + "w, " + s + ")"; };
            auto norm16 = [&](const std::string& w, const char* s) { return std::string(isSigned ? "XeSnorm16(" : "XeUnorm16(") + w + ", " + s + ")"; };
            switch (format)
            {
            case 36: f = "float4(asfloat(" + dw(0) + "), 0.0, 0.0, 1.0)"; break;
            case 37: f = "float4(asfloat(" + dw(0) + "), asfloat(" + dw(1) + "), 0.0, 1.0)"; break;
            case 57: f = "float4(asfloat(" + dw(0) + "), asfloat(" + dw(1) + "), asfloat(" + dw(2) + "), 1.0)"; break;
            case 38: f = "float4(asfloat(" + dw(0) + "), asfloat(" + dw(1) + "), asfloat(" + dw(2) + "), asfloat(" + dw(3) + "))"; break;
            case 6:   // 8_8_8_8: x in the low byte
                Line("uint w = " + dw(0) + ";");
                if (isInt)
                    f = isSigned ? "float4(int4(w << 24, w << 16, w << 8, w) >> 24)"
                                 : "float4((w >> uint4(0, 8, 16, 24)) & 0xFF)";
                else
                    f = "float4(" + norm8("0") + ", " + norm8("8") + ", " + norm8("16") + ", " + norm8("24") + ")";
                break;
            case 7:   // 2_10_10_10: x in bits 0-9, w in 30-31
                Line("uint w = " + dw(0) + ";");
                if (isInt)
                    f = isSigned ? "float4(int4(w << 22, w << 12, w << 2, w) >> int4(22, 22, 22, 30))"
                                 : "float4((w >> uint4(0, 10, 20, 30)) & uint4(0x3FF, 0x3FF, 0x3FF, 3))";
                else
                    f = isSigned ? "max(float4(int4(w << 22, w << 12, w << 2, w) >> int4(22, 22, 22, 30)) / float4(511.0, 511.0, 511.0, 1.0), -1.0)"
                                 : "float4((w >> uint4(0, 10, 20, 30)) & uint4(0x3FF, 0x3FF, 0x3FF, 3)) / float4(1023.0, 1023.0, 1023.0, 3.0)";
                break;
            case 25:  // 16_16: x in the half at the lower address (high half after an 8-in-32 swap)
                Line("uint w = XeHalves(" + dw(0) + ");");
                if (isInt)
                    f = isSigned ? "float4(float2(int2(w << 16, w) >> 16), 0.0, 1.0)"
                                 : "float4(float2(w & 0xFFFF, w >> 16), 0.0, 1.0)";
                else
                    f = "float4(" + norm16("w", "0") + ", " + norm16("w", "16") + ", 0.0, 1.0)";
                break;
            case 26:  // 16_16_16_16
                Line("uint w = XeHalves(" + dw(0) + "), w1 = XeHalves(" + dw(1) + ");");
                if (isInt)
                    f = isSigned ? "float4(int4(w << 16, w, w1 << 16, w1) >> 16)"
                                 : "float4(w & 0xFFFF, w >> 16, w1 & 0xFFFF, w1 >> 16)";
                else
                    f = "float4(" + norm16("w", "0") + ", " + norm16("w", "16") + ", " + norm16("w1", "0") + ", " + norm16("w1", "16") + ")";
                break;
            case 31:  // 16_16_FLOAT
                Line("uint w = XeHalves(" + dw(0) + ");");
                f = "float4(f16tof32(w), f16tof32(w >> 16), 0.0, 1.0)";
                break;
            case 32:  // 16_16_16_16_FLOAT
                Line("uint w = XeHalves(" + dw(0) + "), w1 = XeHalves(" + dw(1) + ");");
                f = "float4(f16tof32(w), f16tof32(w >> 16), f16tof32(w1), f16tof32(w1 >> 16))";
                break;
            case 33:  // 32 (integer)
                f = isSigned ? "float4(float(asint(" + dw(0) + ")), 0.0, 0.0, 1.0)" : "float4(float(" + dw(0) + "), 0.0, 0.0, 1.0)";
                break;
            case 34:  // 32_32
                f = "float4(float2(" + std::string(isSigned ? "asint(uint2(" : "(uint2(") + dw(0) + ", " + dw(1) + "))), 0.0, 1.0)";
                break;
            case 35:  // 32_32_32_32
                f = "float4(" + std::string(isSigned ? "asint(uint4(" : "(uint4(") + dw(0) + ", " + dw(1) + ", " + dw(2) + ", " + dw(3) + ")))";
                break;
            default:
                return Fail("vertex format " + std::to_string(format));
            }
            Line("float4 f = " + f + ";");
            if (expAdjust) Line("f *= exp2(" + std::to_string(expAdjust) + ".0);");
            FetchWrite(dst, dstSwiz, "f");
            indent--;
            Line("}");
            return out.error.empty();
        }

        bool TextureFetch(const uint32_t* in)
        {
            uint32_t op = in[0] & 0x1F;
            if (op == 24)   // SET_TEX_LOD: the level for later fetches with use_register_lod
            {
                if ((in[0] >> 11) & 1) return Fail("relative texture fetch register");
                Line("xe_lod = " + Temp((in[0] >> 5) & 0x3F) + "." + kSwz[(in[0] >> 26) & 3] + ";");
                return out.error.empty();
            }
            if (op != 1) return Fail("fetch op " + std::to_string(op));
            uint32_t src = (in[0] >> 5) & 0x3F, dst = (in[0] >> 12) & 0x3F;
            if ((in[0] >> 11) & 1 || (in[0] >> 18) & 1) return Fail("relative texture fetch register");
            uint32_t tex = (in[0] >> 20) & 0x1F;
            bool denorm = (in[0] >> 25) & 1;
            uint32_t dimension = (in[2] >> 14) & 3;   // 0 1D, 1 2D, 2 3D, 3 cube
            std::string coords = Temp(src) + ".";
            for (int i = 0; i < 3; i++) coords += kSwz[(in[0] >> (26 + 2 * i)) & 3];
            out.textureMask |= 1u << tex;
            if (dimension == 3) out.cubeMask |= 1u << tex;
            if (dimension == 2) out.volumeMask |= 1u << tex;
            if (((out.cubeMask | out.volumeMask) >> tex) & 1 && dimension < 2)
                return Fail("texture fetch constant used with different dimensions");
            std::string t = "xe_texture" + std::to_string(tex), smp = "xe_sampler" + std::to_string(tex);
            // Texel offsets (dword 2 bits 16-30, signed 5 bits each, in half texels): the bloom
            // blur takes 16 taps from one coordinate with offsets; without them it was a copy.
            auto off5 = [&](int bit) { return int32_t(in[2] << (27 - bit)) >> 27; };
            int32_t ox = off5(16), oy = off5(21), oz = off5(26);
            if (dimension == 3) ox = oy = oz = 0;
            Line("{");
            indent++;
            if (dimension == 3)
                Line("float3 uv = XeCubeDirection(" + coords + ");");
            else if (dimension == 2)
            {
                Line("float3 uv = " + coords + ";");
                if (denorm || ox || oy || oz)
                    Line("float tw, th, td; " + t + ".GetDimensions(tw, th, td);");
                if (ox || oy || oz)
                {
                    std::string o = "float3(" + std::to_string(ox * 0.5f) + ", " + std::to_string(oy * 0.5f) + ", " +
                                    std::to_string(oz * 0.5f) + ")";
                    Line(denorm ? "uv += " + o + ";" : "uv += " + o + " / float3(tw, th, td);");
                }
                if (denorm) Line("uv /= float3(tw, th, td);");
            }
            else
            {
                Line("float2 uv = " + coords + ".xy;");
                if (denorm || ox || oy)
                    Line("float tw, th; " + t + ".GetDimensions(tw, th);");
                if (ox || oy)
                {
                    std::string o = "float2(" + std::to_string(ox * 0.5f) + ", " + std::to_string(oy * 0.5f) + ")";
                    Line(denorm ? "uv += " + o + ";" : "uv += " + o + " / float2(tw, th);");
                }
                if (denorm) Line("uv /= float2(tw, th);");
            }
            bool regLod = (in[1] >> 29) & 1;
            Line(std::string("float4 f = ") + t + (type == 1 && !regLod ? ".Sample(" + smp + ", uv);"
                                                   : ".SampleLevel(" + smp + ", uv, " + (regLod ? "xe_lod" : "0.0") + ");"));
            Line("f = XeTextureSign(f, " + std::to_string(tex) + "u);");
            FetchWrite(dst, in[1] & 0xFFF, "f");
            indent--;
            Line("}");
            return out.error.empty();
        }

        bool Run()
        {
            uint32_t slots = uint32_t(c.size() / 3);
            uint32_t cfEnd = slots;
            uint32_t lastSlot = 0, lastStride = 0;

            // Control flow instructions as (word 0, word 1), up to the first exec clause's code.
            std::vector<std::array<uint32_t, 2>> cfs;
            for (uint32_t pair = 0; pair < slots && pair < cfEnd; pair++)
            {
                uint32_t d0 = c[pair * 3], d1 = c[pair * 3 + 1], d2 = c[pair * 3 + 2];
                std::array<uint32_t, 2> two[2] = { { d0, d1 & 0xFFFF }, { (d1 >> 16) | (d2 << 16), d2 >> 16 } };
                for (auto& i : two)
                {
                    uint32_t op = (i[1] >> 12) & 0xF;
                    bool exec = (op >= 1 && op <= 6) || op == 13 || op == 14;
                    if (exec && ((i[0] >> 12) & 7)) cfEnd = (std::min)(cfEnd, i[0] & 0xFFF);
                    cfs.push_back(i);
                }
            }

            // Shaders with jumps run as a loop over a program counter: instruction n executes
            // when xe_pc <= n, so execution falls through in order and a jump restarts the loop.
            Line("float xe_lod = 0.0;");
            bool jumps = false;
            uint32_t loopIds = 0;
            for (auto& i : cfs)
            {
                uint32_t op = (i[1] >> 12) & 0xF;
                jumps |= op == 11 || op == 7 || op == 8;
                if (op == 7 || op == 8) loopIds |= 1u << ((i[0] >> 16) & 0x1F);
            }
            for (uint32_t l = 0; l < 32; l++)
                if ((loopIds >> l) & 1)
                    Line("uint xe_count" + std::to_string(l) + " = 0u; int xe_saved_aL" + std::to_string(l) + " = 0;");
            if (jumps)
            {
                Line("uint xe_pc = 0u;");
                Line("[loop] while (true)");
                Line("{");
                indent++;
            }

            auto boolTest = [&](uint32_t i1, bool cond) {
                uint32_t b = (i1 >> 2) & 0xFF;
                return "((xe_bool[" + std::to_string(b >> 7) + "][" + std::to_string((b >> 5) & 3) + "] >> " +
                       std::to_string(b & 31) + ") & 1) " + (cond ? "!= 0u" : "== 0u");
            };

            bool ended = false;
            for (uint32_t n = 0; n < cfs.size() && !ended; n++)
            {
                auto& i = cfs[n];
                uint32_t op = (i[1] >> 12) & 0xF;
                if (op == 0 || op == 12 || op == 15) continue;     // NOP, ALLOC, MARK_VS_FETCH_DONE
                if (op == 7 || op == 8)   // LOOP_START, LOOP_END
                {
                    // Loop constant: count bits 0-7, start (aL) bits 8-15, signed step bits 16-23.
                    uint32_t id = (i[0] >> 16) & 0x1F, target = i[0] & 0x1FFF;
                    std::string l = std::to_string(id);
                    std::string k = "xe_loop[" + std::to_string(id >> 2) + "][" + std::to_string(id & 3) + "]";
                    Line("if (xe_pc <= " + std::to_string(n) + "u)");
                    Line("{");
                    indent++;
                    if (op == 7)
                    {
                        Line("xe_saved_aL" + l + " = xe_aL; xe_aL = int((" + k + " >> 8) & 0xFFu); xe_count" + l + " = 0u;");
                        Line("if ((" + k + " & 0xFFu) == 0u) { xe_aL = xe_saved_aL" + l + "; xe_pc = " +
                             std::to_string(target) + "u; continue; }");
                    }
                    else
                    {
                        std::string brk = "false";
                        if ((i[0] >> 21) & 1)
                        {
                            usesPredicate = true;
                            brk = std::string((i[1] >> 10) & 1 ? "" : "!") + "xe_p";
                        }
                        Line("xe_count" + l + "++; xe_aL += int(" + k + " << 8) >> 24;");
                        Line("if (xe_count" + l + " < (" + k + " & 0xFFu) && !(" + brk + ")) { xe_pc = " +
                             std::to_string(target) + "u; continue; }");
                        Line("xe_aL = xe_saved_aL" + l + ";");
                    }
                    indent--;
                    Line("}");
                    continue;
                }
                if (op == 11)   // COND_JMP
                {
                    uint32_t target = i[0] & 0x1FFF;
                    bool unconditional = (i[0] >> 13) & 1, predicated = (i[0] >> 14) & 1;
                    bool cond = (i[1] >> 10) & 1;
                    std::string test = unconditional ? "true"
                        : predicated ? (usesPredicate = true, std::string(cond ? "" : "!") + "xe_p")
                        : boolTest(i[1], cond);
                    Line("if (xe_pc <= " + std::to_string(n) + "u && (" + test + ")) { xe_pc = " +
                         std::to_string(target) + "u; continue; }");
                    continue;
                }
                bool exec = (op >= 1 && op <= 6) || op == 13 || op == 14;
                if (!exec) return Fail("control flow op " + std::to_string(op));
                uint32_t address = i[0] & 0xFFF, count = (i[0] >> 12) & 7, sequence = (i[0] >> 16) & 0xFFF;
                bool end = op == 2 || op == 4 || op == 6 || op == 14;
                bool conditional = op != 1 && op != 2;
                if (address + count > slots) return Fail("exec clause past the end of the shader");
                if (jumps)
                {
                    Line("if (xe_pc <= " + std::to_string(n) + "u)");
                    Line("{");
                    indent++;
                }
                if (conditional)
                {
                    bool cond = (i[1] >> 10) & 1;
                    if (op == 3 || op == 4)
                        Line("if (" + boolTest(i[1], cond) + ")");
                    else
                    {
                        usesPredicate = true;
                        Line(std::string("if (") + (cond ? "" : "!") + "xe_p)");
                    }
                    Line("{");
                    indent++;
                }
                for (uint32_t k = 0; k < count; k++, sequence >>= 2)
                {
                    const uint32_t* in = &c[(address + k) * 3];
                    bool ok;
                    if (!(sequence & 1)) ok = Alu(in);
                    else if ((in[0] & 0x1F) == 0) ok = VertexFetch(in, lastSlot, lastStride);
                    else ok = TextureFetch(in);
                    if (!ok) return false;
                }
                if (conditional)
                {
                    // With jumps, leave the program counter loop instead: fxc fails on memory
                    // export stores reached by a return from inside it.
                    if (end) Line(jumps ? "break;" : "return XeFinish(xe_out);");
                    indent--;
                    Line("}");
                }
                if (jumps)
                {
                    if (end && !conditional) Line("break;");
                    indent--;
                    Line("}");
                }
                else if (end && !conditional) ended = true;
            }
            if (jumps)
            {
                Line("break;");
                indent--;
                Line("}");
            }
            return out.error.empty();
        }

        std::string Assemble()
        {
            std::string h = kPrelude;
            for (uint32_t t = 0; t < 32; t++)
                if ((out.textureMask >> t) & 1)
                    h += std::string((out.cubeMask >> t) & 1 ? "TextureCube" : (out.volumeMask >> t) & 1 ? "Texture3D" : "Texture2D") +
                        "<float4> xe_texture" + std::to_string(t) + " : register(t" + std::to_string(t + 1) +
                        ");\nSamplerState xe_sampler" + std::to_string(t) + " : register(s" + std::to_string(t & 15) + ");\n";

            h += "\nstruct XeInterpolators\n{\n";
            for (int i = 0; i < 16; i++) h += "    float4 o" + std::to_string(i) + " : TEXCOORD" + std::to_string(i) + ";\n";
            h += "};\n\n";

            std::string decl = "    int xe_a0 = 0;\n    int xe_aL = 0;\n    bool xe_p = false;\n    float xe_ps = 0.0;\n";
            if (type == 0)
            {
                h += "struct XeVertexOut\n{\n    XeInterpolators i;\n    float4 position : SV_Position;\n    float4 sprite : XEPOINT;\n};\n\n";
                h += "static float4 xe_position;\nstatic float4 xe_point;\nstatic float4 xe_eA, xe_eM0, xe_eM1, xe_eM2, xe_eM3, xe_eM4;\n\n";
                h += "XeVertexOut XeFinish(XeInterpolators xe_out)\n{\n";
                for (uint32_t k = 0; k < 5; k++)
                    if ((out.memExportMask >> k) & 1)
                        h += "    XeMemExport(xe_eA, xe_eM" + std::to_string(k) + ", " + std::to_string(k) + "u);\n";
                h += "    XeVertexOut o;\n    o.i = xe_out;\n"
                     "    o.position = XePosition(xe_position);\n    o.sprite = xe_point;\n    return o;\n}\n\n";
                h += "XeVertexOut main(uint xe_vertex_id : SV_VertexID)\n{\n";
                h += "    XeInterpolators xe_out = (XeInterpolators)0;\n";
                h += "    xe_position = float4(0.0, 0.0, 0.0, 1.0);\n    xe_point = 0.0;\n";
                h += decl;
                for (uint32_t r : temps)
                    // The index the shader sees includes VGT_INDX_OFFSET: memory export addresses its
                    // output by it (light shafts are built in batches at increasing offsets).
                    h += r == 0 ? "    float4 r0 = float4(float(int(xe_vertex_id) + xe_vertex_index_offset), 0.0, 0.0, 0.0);\n"
                                : "    float4 r" + std::to_string(r) + " = 0.0;\n";
            }
            else
            {
                h += "struct XePixelOut\n{\n";
                for (int i = 0; i < 4; i++)
                    if ((out.colorMask >> i) & 1)
                        h += "    float4 color" + std::to_string(i) + " : SV_Target" + std::to_string(i) + ";\n";
                if (out.writesDepth) h += "    float depth : SV_Depth;\n";
                if (!out.colorMask && !out.writesDepth) h += "    float4 color0 : SV_Target0;\n";
                h += "};\n\n";
                h += "static float4 xe_color0, xe_color1, xe_color2, xe_color3, xe_depth4, xe_pixel;\n\n";
                h += "XePixelOut XeFinish(XeInterpolators xe_out)\n{\n    XePixelOut o;\n";
                // Alpha test on colour 0 (functions as for depth: never, <, ==, <=, >, !=, >=, always).
                if (out.colorMask & 1)
                    h += "    if (xe_alpha_test.x & 8u)\n    {\n"
                         "        float a = xe_color0.a, r = asfloat(xe_alpha_test.y);\n"
                         "        uint f = xe_alpha_test.x & 7u;\n"
                         "        bool xe_pass = (f & 7u) == 7u || ((f & 1u) && a < r) || ((f & 2u) && a == r) || ((f & 4u) && a > r);\n"
                         "        if (!xe_pass) discard;\n    }\n";
                if (out.colorMask & 1)
                    h += "    if (xe_debug_tint.a > 0.0 && (any(xe_pixel.xy < xe_debug_rect.xy + 2.0) || any(xe_pixel.xy > xe_debug_rect.zw - 2.0)))\n"
                         "        xe_color0 = xe_debug_tint;\n";
                for (int i = 0; i < 4; i++)
                    if ((out.colorMask >> i) & 1)
                        h += "    o.color" + std::to_string(i) + " = min(xe_color" + std::to_string(i) + " * xe_color_scale[" +
                             std::to_string(i) + "], xe_color_max[" + std::to_string(i) + "]);\n";
                if (out.writesDepth) h += "    o.depth = xe_depth4.x;\n";
                if (!out.colorMask && !out.writesDepth) h += "    o.color0 = 0.0;\n";
                h += "    return o;\n}\n\n";
                h += "XePixelOut main(XeInterpolators xe_in, float4 xe_frag_position : SV_Position, float4 xe_point_coord : XEPOINT)\n{\n";
                h += "    XeInterpolators xe_out = xe_in;\n";
                h += "    xe_color0 = 0.0; xe_color1 = 0.0; xe_color2 = 0.0; xe_color3 = 0.0; xe_depth4 = 0.0; xe_pixel = xe_frag_position;\n";
                h += decl;
                for (uint32_t r : temps)
                    h += r < 16 ? "    float4 r" + std::to_string(r) + " = xe_in.o" + std::to_string(r) + ";\n"
                                : "    float4 r" + std::to_string(r) + " = 0.0;\n";
                // Parameter generation (SQ_PROGRAM_CNTL.PARAM_GEN): one register gets the pixel
                // position, and for points (xe_flags bit 3) the point sprite coordinate in zw.
                for (uint32_t r : temps)
                    if (r < 16)
                        h += "    if (xe_param_gen == " + std::to_string(r) + ") r" + std::to_string(r) +
                             " = float4(xe_frag_position.xy, (xe_flags & 8u) ? xe_point_coord.xy : 0.0);\n";
            }
            h += body;
            h += "    return XeFinish(xe_out);\n}\n";
            return h;
        }
    };
}

namespace Xenos
{
    bool Translate(uint32_t type, const std::vector<uint32_t>& code, Translation& out)
    {
        Translator t(type, code, out);
        bool ok = t.Run();
        out.hlsl = t.Assemble();
        return ok && out.error.empty();
    }
}

namespace Xenos
{
    bool Compile(uint32_t type, const std::string& hlsl, std::vector<uint8_t>& bytecode, std::string& error)
    {
        return CompileHlsl(hlsl, type ? "ps_5_0" : "vs_5_0", bytecode, error);
    }

    std::string InterpolatorStruct()
    {
        std::string h = "struct XeInterpolators\n{\n";
        for (int i = 0; i < 16; i++) h += "    float4 o" + std::to_string(i) + " : TEXCOORD" + std::to_string(i) + ";\n";
        return h + "};\n";
    }

    bool CompileHlsl(const std::string& hlsl, const char* target, std::vector<uint8_t>& bytecode, std::string& error)
    {
        ID3DBlob* blob = nullptr;
        ID3DBlob* errors = nullptr;
        HRESULT hr = D3DCompile(hlsl.data(), hlsl.size(), target, nullptr, nullptr, "main",
            target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &errors);
        if (errors)
        {
            error.assign((const char*)errors->GetBufferPointer(), errors->GetBufferSize());
            errors->Release();
        }
        if (FAILED(hr) || !blob)
        {
            if (error.empty()) error = "D3DCompile failed";
            if (blob) blob->Release();
            return false;
        }
        auto* p = (const uint8_t*)blob->GetBufferPointer();
        bytecode.assign(p, p + blob->GetBufferSize());
        blob->Release();
        return true;
    }
}
