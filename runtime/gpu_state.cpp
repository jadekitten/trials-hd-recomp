// GPU state tracking and the draw inventory (Phase 3a groundwork).
//
// The CP hands every shader load and draw to this module. It keeps the shaders the game
// loads (keyed by a hash of their microcode), parses their control flow and fetch
// instructions, and records each distinct draw configuration: shaders, primitive type,
// index source, render target formats, vertex and texture fetch formats, and for resolves
// (draws in EDRAM copy mode) the copy state. The result is written to
// userdata/gpu_inventory.txt every 30 seconds: it is the list of features the renderer
// needs, ordered by how often the game uses them.
//
// TRIALS_DUMP_SHADERS=1 also writes each shader's microcode to userdata/shaders/.
//
// Register and microcode layouts follow the Xenos documentation in Xenia (used as a
// reference for hardware behaviour).
#include "gpu.h"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <map>
#include <unordered_map>
#include <windows.h>

using Gpu::Shader;
using Gpu::VertexFetch;

namespace
{
    using namespace Regs;
    constexpr uint32_t kFetchConstants = SHADER_CONSTANT_FETCH_00_0;

    const uint32_t* g_regs = nullptr;
    uint32_t Reg(uint32_t i) { return g_regs[i]; }   // NOLINT

    uint64_t Hash(const uint32_t* p, size_t n, uint64_t h = 0xCBF29CE484222325ull)
    {
        for (size_t i = 0; i < n; i++)
            for (int b = 0; b < 4; b++) { h ^= (p[i] >> (b * 8)) & 0xFF; h *= 0x100000001B3ull; }
        return h;
    }

    // Bump when the generated HLSL changes, so cached bytecode is rebuilt.
    constexpr uint32_t kShaderCacheVersion = 26;  // texture fetch texel offsets
    uint32_t g_shadersTranslated = 0, g_shadersFailed = 0;

    std::unordered_map<uint64_t, Shader> g_shaders;
    const Shader* g_vertexShader = nullptr;
    const Shader* g_pixelShader = nullptr;

    // Control flow instructions are 48 bits, packed two per three dwords; exec clauses point
    // at ALU and fetch instructions of three dwords each. A clause's sequence field has two
    // bits per instruction: bit 0 set means a fetch instruction.
    void Analyse(Shader& s)
    {
        const auto& c = s.code;
        uint32_t slots = uint32_t(c.size() / 3);
        uint32_t cfEnd = slots;           // first instruction slot (end of the control flow)
        for (uint32_t pair = 0; pair < slots && pair < cfEnd; pair++)
        {
            uint32_t d0 = c[pair * 3], d1 = c[pair * 3 + 1], d2 = c[pair * 3 + 2];
            uint32_t cf[2][2] = { { d0, d1 & 0xFFFF }, { (d1 >> 16) | (d2 << 16), d2 >> 16 } };
            for (auto& i : cf)
            {
                uint32_t op = (i[1] >> 12) & 0xF;
                s.cfInstructions++;
                s.cfOpcodes.insert(op);
                bool exec = (op >= 1 && op <= 6) || op == 13 || op == 14;
                if (!exec) continue;
                uint32_t address = i[0] & 0xFFF, count = (i[0] >> 12) & 7, sequence = (i[0] >> 16) & 0xFFF;
                if (!count) continue;
                if (address + count > slots)
                {
                    s.error = "exec clause past the end of the shader";
                    return;
                }
                cfEnd = (std::min)(cfEnd, address);
                for (uint32_t k = 0; k < count; k++, sequence >>= 2)
                {
                    const uint32_t* in = &c[(address + k) * 3];
                    if (!(sequence & 1)) { s.aluInstructions++; continue; }
                    s.fetchInstructions++;
                    uint32_t fop = in[0] & 0x1F;
                    s.fetchOpcodes.insert(fop);
                    if (fop == 0)   // vertex fetch
                    {
                        VertexFetch f;
                        f.slot = ((in[0] >> 20) & 0x1F) * 3 + ((in[0] >> 25) & 3);
                        f.format = (in[1] >> 16) & 0x3F;
                        f.mini = (in[1] >> 30) & 1;
                        f.stride = in[2] & 0xFF;
                        f.offset = int32_t(in[2] << 1) >> 9;   // bits 8-30, signed
                        s.vertexFetches.push_back(f);
                    }
                    else if (fop == 1)   // texture fetch
                        s.textures.insert((in[0] >> 20) & 0x1F);
                }
            }
        }
    }

    std::filesystem::path UserDir()
    {
        wchar_t buf[MAX_PATH];
        GetModuleFileNameW(nullptr, buf, MAX_PATH);
        return std::filesystem::path(buf).parent_path() / "userdata";
    }

    bool g_dumpShaders = false;

    bool ReadFile(const std::filesystem::path& p, std::vector<uint8_t>& data)
    {
        FILE* f = _wfopen(p.c_str(), L"rb");
        if (!f) return false;
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        data.resize(n > 0 ? size_t(n) : 0);
        bool ok = n > 0 && fread(data.data(), 1, data.size(), f) == data.size();
        fclose(f);
        return ok;
    }

    void WriteFile(const std::filesystem::path& p, const void* data, size_t size)
    {
        std::filesystem::create_directories(p.parent_path());
        if (FILE* f = _wfopen(p.c_str(), L"wb"))
        {
            fwrite(data, 1, size, f);
            fclose(f);
        }
    }

    // Translates a new shader to HLSL and compiles it; compiled bytecode is cached in
    // userdata/shader_cache/ so later runs skip the compiler.
    void Translate(Shader& s)
    {
        const char* kind = s.type ? "ps" : "vs";
        wchar_t name[80];
        swprintf(name, 80, L"%hs_%016llX", kind, (unsigned long long)s.hash);
        bool ok = Xenos::Translate(s.type, s.code, s.translation);
        if (g_dumpShaders)
            WriteFile(UserDir() / "shaders" / (std::wstring(name) + L".hlsl"), s.translation.hlsl.data(),
                s.translation.hlsl.size());
        if (!ok)
        {
            g_shadersFailed++;
            LOG("gpu: %s %016llX not translated: %s\n", kind, (unsigned long long)s.hash, s.translation.error.c_str());
            return;
        }
        wchar_t cacheName[96];
        swprintf(cacheName, 96, L"%ls_v%u.dxbc", name, kShaderCacheVersion);
        auto cachePath = UserDir() / "shader_cache" / cacheName;
        if (ReadFile(cachePath, s.bytecode)) { g_shadersTranslated++; return; }
        std::string error;
        if (!Xenos::Compile(s.type, s.translation.hlsl, s.bytecode, error))
        {
            g_shadersFailed++;
            s.translation.error = "HLSL compile failed";
            LOG("gpu: %s %016llX: HLSL does not compile:\n%s\n", kind, (unsigned long long)s.hash, error.c_str());
            return;
        }
        g_shadersTranslated++;
        WriteFile(cachePath, s.bytecode.data(), s.bytecode.size());
    }

    // ------------------------------------------------------------------------------------
    // Draw inventory
    // ------------------------------------------------------------------------------------
    struct DrawKey
    {
        uint64_t vs = 0, ps = 0;
        uint32_t prim = 0, source = 0, index32 = 0, edramMode = 0, msaa = 0;
        uint32_t color[4] = {}, depth = 0;    // formats + 1 (0 = not written)
        uint32_t vfetch[12][3] = {};          // slot+1, format, stride
        uint32_t tex[8][4] = {};              // index+1, format, width, height | tiled << 31
        uint32_t copy[5] = {};                // resolves: control, dest info, dest pitch, color info, surface
    };

    struct DrawRecord { DrawKey key; uint64_t count = 0; uint32_t sampleBase = 0, sampleClear = 0; };
    std::unordered_map<uint64_t, DrawRecord> g_draws;

    struct FrameStats { uint64_t draws = 0, resolves = 0, frames = 0, maxDraws = 0, maxResolves = 0; };
    FrameStats g_frame;
    uint64_t g_frameDraws = 0, g_frameResolves = 0;

    const char* PrimName(uint32_t p)
    {
        static const char* names[] = { "none", "point list", "line list", "line strip", "triangle list",
            "triangle fan", "triangle strip", "tri with flags", "rect list", "?9", "?10", "?11", "line loop",
            "quad list", "quad strip", "polygon" };
        return p < 16 ? names[p] : "?";
    }

    void WriteInventory()
    {
        auto dir = UserDir();
        FILE* f = _wfopen((dir / "gpu_inventory.txt").c_str(), L"w");
        if (!f) return;
        fprintf(f, "# Trials HD GPU inventory (written by runtime/gpu_state.cpp)\n");
        fprintf(f, "# %llu frames, %llu draws (max %llu per frame), %llu resolves (max %llu per frame)\n\n",
            (unsigned long long)g_frame.frames, (unsigned long long)g_frame.draws, (unsigned long long)g_frame.maxDraws,
            (unsigned long long)g_frame.resolves, (unsigned long long)g_frame.maxResolves);

        std::vector<const Shader*> shaders;
        for (auto& [h, s] : g_shaders) shaders.push_back(&s);
        std::sort(shaders.begin(), shaders.end(), [](auto a, auto b) { return a->draws > b->draws; });
        uint32_t vsCount = 0, psCount = 0;
        for (auto* s : shaders) (s->type ? psCount : vsCount)++;
        fprintf(f, "## Shaders: %u vertex, %u pixel\n", vsCount, psCount);
        fprintf(f, "# type hash dwords cf alu fetch draws | cf opcodes | fetch opcodes | vertex fetches (slot:format/stride@offset) | textures\n");
        for (auto* s : shaders)
        {
            fprintf(f, "%s %016llX %5zu %3u %4u %3u %9llu |", s->type ? "ps" : "vs", (unsigned long long)s->hash,
                s->code.size(), s->cfInstructions, s->aluInstructions, s->fetchInstructions,
                (unsigned long long)s->draws);
            for (auto o : s->cfOpcodes) fprintf(f, " %u", o);
            fprintf(f, " |");
            for (auto o : s->fetchOpcodes) fprintf(f, " %u", o);
            fprintf(f, " |");
            for (auto& v : s->vertexFetches)
                fprintf(f, " %u:%u/%u@%d%s", v.slot, v.format, v.stride, v.offset, v.mini ? "m" : "");
            fprintf(f, " |");
            for (auto t : s->textures) fprintf(f, " t%u", t);
            if (!s->error.empty()) fprintf(f, " | ERROR: %s", s->error.c_str());
            if (!s->translation.error.empty()) fprintf(f, " | NOT TRANSLATED: %s", s->translation.error.c_str());
            else fprintf(f, " | hlsl ok, %zu bytes of bytecode", s->bytecode.size());
            fprintf(f, "\n");
        }

        // Feature totals: how many draws use each primitive type, format, etc.
        std::map<std::string, uint64_t> features;
        for (auto& [h, r] : g_draws)
        {
            auto& k = r.key;
            char buf[96];
            snprintf(buf, sizeof(buf), "primitive %u (%s)", k.prim, PrimName(k.prim));
            features[buf] += r.count;
            snprintf(buf, sizeof(buf), "index source %s%s", k.source == 0 ? "memory" : k.source == 1 ? "inline" : "auto",
                k.source == 2 ? "" : (k.index32 ? ", 32-bit" : ", 16-bit"));
            features[buf] += r.count;
            snprintf(buf, sizeof(buf), "edram mode %u, msaa %u", k.edramMode, k.msaa);
            features[buf] += r.count;
            for (int i = 0; i < 4; i++)
                if (k.color[i]) { snprintf(buf, sizeof(buf), "color target format %u", k.color[i] - 1); features[buf] += r.count; }
            if (k.depth) { snprintf(buf, sizeof(buf), "depth format %u", k.depth - 1); features[buf] += r.count; }
            for (auto& v : k.vfetch)
                if (v[0]) { snprintf(buf, sizeof(buf), "vertex format %u", v[1]); features[buf] += r.count; }
            for (auto& t : k.tex)
                if (t[0]) { snprintf(buf, sizeof(buf), "texture format %u%s", t[1], (t[3] >> 31) ? " tiled" : " linear"); features[buf] += r.count; }
        }
        fprintf(f, "\n## Features (draws using each)\n");
        for (auto& [name, n] : features) fprintf(f, "%-40s %llu\n", name.c_str(), (unsigned long long)n);

        std::vector<const DrawRecord*> draws;
        for (auto& [h, r] : g_draws) draws.push_back(&r);
        std::sort(draws.begin(), draws.end(), [](auto a, auto b) { return a->count > b->count; });
        fprintf(f, "\n## Draw configurations: %zu\n", draws.size());
        for (auto* r : draws)
        {
            auto& k = r->key;
            fprintf(f, "%9llu  vs %016llX ps %016llX  %s, %s%s  edram %u msaa %u  rt", (unsigned long long)r->count,
                (unsigned long long)k.vs, (unsigned long long)k.ps, PrimName(k.prim),
                k.source == 0 ? "indexed" : k.source == 1 ? "inline indices" : "auto index",
                k.source == 2 ? "" : (k.index32 ? " 32" : " 16"), k.edramMode, k.msaa);
            for (int i = 0; i < 4; i++)
                if (k.color[i]) fprintf(f, " c%d:%u", i, k.color[i] - 1);
            if (k.depth) fprintf(f, " d:%u", k.depth - 1);
            fprintf(f, "  vf");
            for (auto& v : k.vfetch)
                if (v[0]) fprintf(f, " %u:%u/%u", v[0] - 1, v[1], v[2]);
            fprintf(f, "  tex");
            for (auto& t : k.tex)
                if (t[0]) fprintf(f, " %u:fmt%u %ux%u%s", t[0] - 1, t[1], t[2], t[3] & 0x7FFFFFFF, (t[3] >> 31) ? "t" : "");
            if (k.edramMode == 6)
                fprintf(f, "  copy ctl %08X dest info %08X pitch %08X color info %08X surface %08X, e.g. dest %08X clear %08X",
                    k.copy[0], k.copy[1], k.copy[2], k.copy[3], k.copy[4], r->sampleBase, r->sampleClear);
            fprintf(f, "\n");
        }
        fclose(f);
    }
}

namespace Gpu
{
    void SetRegisters(const uint32_t* regs)
    {
        g_regs = regs;
        if (const char* v = getenv("TRIALS_DUMP_SHADERS")) g_dumpShaders = atoi(v) != 0;
    }

    void LoadShader(uint32_t type, std::vector<uint32_t>&& code)
    {
        uint64_t h = Hash(code.data(), code.size(), 0xCBF29CE484222325ull ^ type);
        auto [it, added] = g_shaders.try_emplace(h);
        Shader& s = it->second;
        if (added)
        {
            s.hash = h;
            s.type = type;
            s.code = std::move(code);
            Analyse(s);
            Translate(s);
            TRACE("gpu: new %s shader %016llX, %zu dwords, %u alu, %u fetch%s%s\n", type ? "pixel" : "vertex",
                (unsigned long long)h, s.code.size(), s.aluInstructions, s.fetchInstructions,
                s.error.empty() ? "" : ", error: ", s.error.c_str());
            if (g_dumpShaders)
            {
                auto dir = UserDir() / "shaders";
                std::filesystem::create_directories(dir);
                wchar_t name[64];
                swprintf(name, 64, L"%ls_%016llX.bin", type ? L"ps" : L"vs", (unsigned long long)h);
                if (FILE* f = _wfopen((dir / name).c_str(), L"wb"))
                {
                    fwrite(s.code.data(), 4, s.code.size(), f);
                    fclose(f);
                }
            }
        }
        (type ? g_pixelShader : g_vertexShader) = &s;
    }

    bool g_vizQuery = false;

    void Draw(uint32_t initiator, bool indexInline, uint32_t indexBase, uint32_t indexSizeDword)
    {
        if (!g_regs) return;
        DrawKey k;
        k.vs = g_vertexShader ? g_vertexShader->hash : 0;
        k.ps = g_pixelShader ? g_pixelShader->hash : 0;
        k.prim = initiator & 0x3F;
        k.source = (initiator >> 6) & 3;
        k.index32 = (initiator >> 11) & 1;
        k.edramMode = Reg(RB_MODECONTROL) & 7;
        k.msaa = (Reg(RB_SURFACE_INFO) >> 16) & 3;

        if (k.edramMode == 4 || k.edramMode == 5)
        {
            if (k.edramMode == 4)
            {
                static const uint32_t infos[] = { RB_COLOR_INFO, RB_COLOR1_INFO, RB_COLOR2_INFO, RB_COLOR3_INFO };
                uint32_t mask = Reg(RB_COLOR_MASK);
                for (int i = 0; i < 4; i++)
                    if ((mask >> (i * 4)) & 0xF) k.color[i] = ((Reg(infos[i]) >> 16) & 0xF) + 1;
            }
            if (Reg(RB_DEPTHCONTROL) & 6)   // z enable or z write
                k.depth = ((Reg(RB_DEPTH_INFO) >> 16) & 1) + 1;
        }

        if (g_vertexShader)
        {
            int n = 0;
            for (auto& v : g_vertexShader->vertexFetches)
                if (n < 12)
                {
                    k.vfetch[n][0] = v.slot + 1;
                    k.vfetch[n][1] = v.format;
                    k.vfetch[n][2] = v.mini ? 0 : v.stride;
                    n++;
                }
        }
        int t = 0;
        for (const Shader* s : { g_vertexShader, g_pixelShader })
            if (s)
                for (uint32_t index : s->textures)
                    if (t < 8)
                    {
                        const uint32_t base = kFetchConstants + index * 6;
                        uint32_t d0 = Reg(base), d1 = Reg(base + 1), d2 = Reg(base + 2);
                        k.tex[t][0] = index + 1;
                        k.tex[t][1] = d1 & 0x3F;
                        k.tex[t][2] = (d2 & 0x1FFF) + 1;
                        k.tex[t][3] = (((d2 >> 13) & 0x1FFF) + 1) | (d0 & 0x80000000);
                        t++;
                    }
        if (k.edramMode == 6)
        {
            k.copy[0] = Reg(RB_COPY_CONTROL);
            k.copy[1] = Reg(RB_COPY_DEST_INFO);
            k.copy[2] = Reg(RB_COPY_DEST_PITCH);
            k.copy[3] = Reg(RB_COLOR_INFO);
            k.copy[4] = Reg(RB_SURFACE_INFO);
            g_frameResolves++;
        }
        g_frameDraws++;

        auto& r = g_draws[Hash((const uint32_t*)&k, sizeof(k) / 4)];
        if (!r.count)
        {
            r.key = k;
            r.sampleBase = Reg(RB_COPY_DEST_BASE);
            r.sampleClear = Reg(RB_COLOR_CLEAR);
        }
        r.count++;
        if (g_vertexShader) const_cast<Shader*>(g_vertexShader)->draws++;
        if (g_pixelShader) const_cast<Shader*>(g_pixelShader)->draws++;
        (void)indexInline;
        Renderer::Draw(g_regs, g_vertexShader, g_pixelShader, initiator, indexBase, indexSizeDword);
    }

    // Called by the CP at each swap.
    void Frame()
    {
        g_frame.frames++;
        g_frame.draws += g_frameDraws;
        g_frame.resolves += g_frameResolves;
        g_frame.maxDraws = (std::max)(g_frame.maxDraws, g_frameDraws);
        g_frame.maxResolves = (std::max)(g_frame.maxResolves, g_frameResolves);
        g_frameDraws = g_frameResolves = 0;

        using clock = std::chrono::steady_clock;
        static auto last = clock::now();
        auto now = clock::now();
        if (now - last >= std::chrono::seconds(30))
        {
            last = now;
            WriteInventory();
            LOG("gpu: inventory: %zu shaders (%u translated, %u failed), %zu draw configurations, %.0f draws and %.1f resolves per frame\n",
                g_shaders.size(), g_shadersTranslated, g_shadersFailed, g_draws.size(), g_frame.frames ? double(g_frame.draws) / g_frame.frames : 0.0,
                g_frame.frames ? double(g_frame.resolves) / g_frame.frames : 0.0);
        }
    }
}
