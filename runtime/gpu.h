// Shared declarations of the GPU modules:
//   video.cpp             command processor (PM4 packets, waits, interrupts, swaps)
//   gpu_state.cpp         shaders and the draw inventory
//   shader_translator.cpp Xenos microcode -> HLSL
//   renderer.cpp          draws, textures, render targets and resolves on D3D12
//   window.cpp            the window, D3D12 device and presentation
#pragma once
#include "kernel.h"
#include <set>
#include <string>
#include <vector>

struct ID3D12Device;
struct ID3D12CommandQueue;
struct ID3D12Resource;

// Register indices (dword offsets in the GPU register file).
namespace Regs
{
    constexpr uint32_t RB_SURFACE_INFO = 0x2000, RB_COLOR_INFO = 0x2001, RB_DEPTH_INFO = 0x2002;
    constexpr uint32_t RB_COLOR1_INFO = 0x2003, RB_COLOR2_INFO = 0x2004, RB_COLOR3_INFO = 0x2005;
    constexpr uint32_t PA_SC_WINDOW_OFFSET = 0x2080, PA_SC_WINDOW_SCISSOR_TL = 0x2081, PA_SC_WINDOW_SCISSOR_BR = 0x2082;
    constexpr uint32_t VGT_INDX_OFFSET = 0x2102, RB_COLOR_MASK = 0x2104;
    constexpr uint32_t RB_BLEND_RED = 0x2105, RB_BLEND_GREEN = 0x2106, RB_BLEND_BLUE = 0x2107, RB_BLEND_ALPHA = 0x2108;
    constexpr uint32_t RB_ALPHA_REF = 0x210E;
    constexpr uint32_t PA_CL_VPORT_XSCALE = 0x210F, PA_CL_VPORT_XOFFSET = 0x2110, PA_CL_VPORT_YSCALE = 0x2111;
    constexpr uint32_t PA_CL_VPORT_YOFFSET = 0x2112, PA_CL_VPORT_ZSCALE = 0x2113, PA_CL_VPORT_ZOFFSET = 0x2114;
    constexpr uint32_t SQ_PROGRAM_CNTL = 0x2180, SQ_CONTEXT_MISC = 0x2181;
    constexpr uint32_t PA_SU_POINT_SIZE = 0x2280, PA_SU_POINT_MINMAX = 0x2281;
    constexpr uint32_t RB_DEPTHCONTROL = 0x2200, RB_BLENDCONTROL0 = 0x2201, RB_COLORCONTROL = 0x2202;
    constexpr uint32_t PA_SU_SC_MODE_CNTL = 0x2205, PA_CL_VTE_CNTL = 0x2206, RB_MODECONTROL = 0x2208;
    constexpr uint32_t RB_BLENDCONTROL1 = 0x2209, RB_BLENDCONTROL2 = 0x220A, RB_BLENDCONTROL3 = 0x220B;
    constexpr uint32_t RB_COPY_CONTROL = 0x2318, RB_COPY_DEST_BASE = 0x2319, RB_COPY_DEST_PITCH = 0x231A;
    constexpr uint32_t RB_COPY_DEST_INFO = 0x231B, RB_DEPTH_CLEAR = 0x231D, RB_COLOR_CLEAR = 0x231E;
    constexpr uint32_t SHADER_CONSTANT_000_X = 0x4000;   // 512 float4: vertex c0-c255, pixel c256-c511
    constexpr uint32_t SHADER_CONSTANT_FETCH_00_0 = 0x4800;   // 32 texture (6 dwords) = 96 vertex (2) fetch constants
    constexpr uint32_t SHADER_CONSTANT_BOOL_000_031 = 0x4900; // 8 dwords of bools, then 32 loop constants
}

namespace Xenos
{
    struct Translation
    {
        std::string hlsl, error;
        uint32_t textureMask = 0;       // texture fetch constants used
        uint32_t cubeMask = 0, volumeMask = 0;   // of those, fetched as cube maps / 3D textures
        uint32_t interpolatorMask = 0;  // vertex: o0-o15 written
        uint32_t colorMask = 0;         // pixel: o0-o3 written
        bool writesDepth = false;
        uint32_t memExportMask = 0;     // vertex: eM0-eM4 written (memory export through eA)
    };
    bool Translate(uint32_t type, const std::vector<uint32_t>& code, Translation& out);
    bool Compile(uint32_t type, const std::string& hlsl, std::vector<uint8_t>& bytecode, std::string& error);
    bool CompileHlsl(const std::string& hlsl, const char* target, std::vector<uint8_t>& bytecode, std::string& error);
    std::string InterpolatorStruct();   // the vertex -> pixel interface, for the rect list geometry shader
}

namespace Gpu
{
    struct VertexFetch { uint32_t slot, format, stride; int32_t offset; bool mini; };

    struct Shader
    {
        uint64_t hash = 0;
        uint32_t type = 0;                    // 0 vertex, 1 pixel
        std::vector<uint32_t> code;
        uint32_t cfInstructions = 0, aluInstructions = 0, fetchInstructions = 0;
        std::set<uint32_t> cfOpcodes, fetchOpcodes;
        std::vector<VertexFetch> vertexFetches;
        std::set<uint32_t> textures;          // texture fetch constant indices
        std::string error;
        uint64_t draws = 0;
        Xenos::Translation translation;       // HLSL and its interface
        std::vector<uint8_t> bytecode;        // compiled HLSL (empty if translation failed)
    };

    void SetRegisters(const uint32_t* regs);
    void LoadShader(uint32_t type, std::vector<uint32_t>&& code);
    void Draw(uint32_t initiator, bool indexInline, uint32_t indexBase, uint32_t indexSizeDword);
    // Set between VIZ_QUERY begin and end packets: draws there only test visibility (lens
    // flare occlusion and the like) and must not write colour or depth.
    extern bool g_vizQuery;
    void Frame();
}

namespace Renderer
{
    // Draws on the window's D3D12 device; does nothing when headless.
    void Draw(const uint32_t* regs, const Gpu::Shader* vs, const Gpu::Shader* ps, uint32_t initiator,
        uint32_t indexBase, uint32_t indexInfo);
    void EndFrame();          // at each swap: submit the frame's commands
    // The texture a resolve wrote at a physical address (e.g. the front buffer), with an added
    // reference, or null. It stays in a readable state (copy source / shader resource).
    ID3D12Resource* ResolvedTexture(uint32_t physical, uint32_t& width, uint32_t& height);
}

namespace Window
{
    void Start();
    bool Active();
    bool KeyDown(int vk);
    void OnSwap(uint32_t address, uint32_t width, uint32_t height, uint32_t fetch0, uint32_t fetch1);
    ID3D12Device* Device();          // null when headless
    ID3D12CommandQueue* Queue();
}
