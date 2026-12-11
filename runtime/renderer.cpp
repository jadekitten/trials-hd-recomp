// The renderer (Phase 3c-3e): executes Xenos draws with D3D12 on the window's device.
//
// Runs on the CP thread. Each draw gets its constants (float, fetch, bool/loop, system) and
// its vertex data from an upload ring; translated shaders read vertices from that ring
// (the fetch constants are patched to point into it), so there are no input layouts.
// Textures are untiled and byte-swapped on the CPU and cached by their fetch constant; their
// guest memory is re-hashed once per frame to catch changes. EDRAM is modelled simply: one
// host render target per (EDRAM base, format, pitch). A resolve (a draw in EDRAM copy mode)
// copies a render target into a texture keyed by its destination address; textures fetched
// from that address use it, and the window presents the one at the front buffer address.
//
// Not done yet: depth/stencil, MSAA, alpha test, culling, scissor, index offsets, mipmaps,
// cube/3D textures, resolve-to-memory (resolved data stays on the GPU).
#include "keymap.h"
#include "gpu.h"
#include <d3d12.h>
#include <wrl/client.h>
#include <chrono>
#include <filesystem>
#include <map>
#include <unordered_map>
#include <windows.h>

using Microsoft::WRL::ComPtr;

namespace
{
    using namespace Regs;
    constexpr uint32_t RB_STENCILREFMASK = 0x210D;

    constexpr uint32_t kFrames = 3;
    constexpr uint64_t kUploadPerFrame = 64ull << 20;
    constexpr uint32_t kViewsPerFrame = 131072, kTable = 16;   // kTable: samplers per draw (s0-s15)
    constexpr uint32_t kSrvTable = 32;                         // texture views per draw (fetch constants 0-31 -> t1-t32)
    constexpr uint32_t kSamplerTables = 2048 / kTable;
    constexpr D3D12_RESOURCE_STATES kReadState =
        D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_COPY_SOURCE;

    const uint32_t* g_regs = nullptr;
    uint32_t R(uint32_t i) { return g_regs[i]; }
    float F(uint32_t i) { float f; memcpy(&f, &g_regs[i], 4); return f; }

    uint64_t HashBytes(const void* data, size_t n, uint64_t h = 0x9E3779B97F4A7C15ull)
    {
        auto* p = (const uint8_t*)data;
        size_t i = 0;
        for (; i + 8 <= n; i += 8)
        {
            uint64_t w;
            memcpy(&w, p + i, 8);
            h = (h ^ w) * 0x100000001B3ull;
            h ^= h >> 29;
        }
        for (; i < n; i++) h = (h ^ p[i]) * 0x100000001B3ull;
        return h;
    }

    // ------------------------------------------------------------------------------------
    // Device objects
    // ------------------------------------------------------------------------------------
    ID3D12Device* g_device = nullptr;
    ID3D12CommandQueue* g_queue = nullptr;
    bool g_initDone = false, g_disabled = false;
    ComPtr<ID3D12RootSignature> g_rootSignature;
    ComPtr<ID3D12PipelineState> g_depthCopy;
    std::vector<uint8_t> g_copyVs, g_scaleCopyPs;
    std::map<DXGI_FORMAT, ComPtr<ID3D12PipelineState>> g_scaleCopies;   // colour resolve with format change / exp bias
    std::vector<uint8_t> g_rectGs, g_pointGs;
    ComPtr<ID3D12CommandAllocator> g_allocators[kFrames];
    ComPtr<ID3D12GraphicsCommandList> g_list;
    ComPtr<ID3D12Fence> g_fence;
    HANDLE g_fenceEvent = nullptr;
    uint64_t g_fenceValue = 0, g_frameFence[kFrames] = {};
    uint32_t g_slot = 0;
    uint64_t g_frameNumber = 1;
    bool g_open = false;

    ComPtr<ID3D12Resource> g_upload;

    // Memory export (vertex shaders writing through eA/eM): results stay on the GPU in
    // g_export, one region per stream base address; later vertex fetches from a region
    // read it there (fetch address bit 31).
    constexpr uint32_t kExportSize = 64u << 20;
    ComPtr<ID3D12Resource> g_export;
    struct ExportRegion { uint32_t base, size, offset; };
    std::vector<ExportRegion> g_exportRegions;
    uint32_t g_exportUsed = 0;

    const ExportRegion* ExportRegionAt(uint32_t address, uint64_t bytes)
    {
        for (auto& r : g_exportRegions)
            if (address >= r.base && address + bytes <= uint64_t(r.base) + r.size) return &r;
        return nullptr;
    }

    const ExportRegion* ExportRegionFor(uint32_t base, uint32_t size)
    {
        for (auto& r : g_exportRegions)
            if (r.base == base && r.size >= size) return &r;
        size = (size + 255) & ~255u;
        if (g_exportUsed + size > kExportSize) return nullptr;
        g_exportRegions.erase(std::remove_if(g_exportRegions.begin(), g_exportRegions.end(),
            [&](const ExportRegion& r) { return r.base == base; }), g_exportRegions.end());
        g_exportRegions.push_back({ base, size, g_exportUsed });
        g_exportUsed += size;
        LOG("renderer: memory export region %08X size %u at %u\n", base, size, g_exportRegions.back().offset);
        return &g_exportRegions.back();
    }
    uint8_t* g_uploadPtr = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS g_uploadGpu = 0;
    uint64_t g_uploadUsed = 0;
    bool g_uploadFull = false;

    ComPtr<ID3D12DescriptorHeap> g_viewHeap, g_samplerHeap, g_cpuViews, g_rtvHeap, g_dsvHeap;
    uint32_t g_viewSize = 0, g_samplerSize = 0, g_rtvSize = 0, g_dsvSize = 0, g_dsvsUsed = 0;
    uint32_t g_viewsUsed = 0, g_cpuViewsUsed = 3, g_rtvsUsed = 0;   // CPU views 0-2: null 2D, cube, 3D SRVs
    constexpr uint32_t kCpuViews = 16384, kRtvs = 256;

    std::mutex g_resolvedLock;   // guards g_resolved (the window reads it)

    // Resources still referenced by submitted frames are released once the GPU is past them.
    std::vector<std::pair<uint64_t, ComPtr<ID3D12Resource>>> g_garbage;
    std::vector<uint32_t> g_freeCpuViews;

    void Retire(ComPtr<ID3D12Resource> r)
    {
        if (r) g_garbage.emplace_back(g_fenceValue + 1, std::move(r));
    }

    uint32_t AllocCpuView()
    {
        if (!g_freeCpuViews.empty())
        {
            uint32_t v = g_freeCpuViews.back();
            g_freeCpuViews.pop_back();
            return v;
        }
        return g_cpuViewsUsed < kCpuViews ? g_cpuViewsUsed++ : 0;
    }

    struct Stats { uint64_t draws = 0, skipped = 0, resolves = 0; std::map<std::string, uint64_t> skips; };
    Stats g_stats;

    bool g_capturing = false;   // F12: this frame's resolves are being captured

    void Skip(const char* why)
    {
        if (g_capturing) LOG("capture:   skipped: %s\n", why);
        g_stats.skipped++;
        if (g_stats.skips[why]++ == 0) LOG("renderer: skipping draws: %s\n", why);
    }

    D3D12_CPU_DESCRIPTOR_HANDLE CpuView(uint32_t i)
    {
        auto h = g_cpuViews->GetCPUDescriptorHandleForHeapStart();
        h.ptr += size_t(i) * g_viewSize;
        return h;
    }

    void Barrier(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
    {
        if (from == to) return;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = r;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = from;
        b.Transition.StateAfter = to;
        g_list->ResourceBarrier(1, &b);
    }

    bool Init()
    {
        g_initDone = true;
        g_device = Window::Device();
        g_queue = Window::Queue();
        if (!g_device || getenv("TRIALS_NO_RENDER"))
        {
            g_disabled = true;
            LOG("renderer: off (%s)\n", g_device ? "TRIALS_NO_RENDER" : "headless");
            return false;
        }

        // Root signature: see shader_translator.cpp for the shader side.
        D3D12_DESCRIPTOR_RANGE srvRange{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kSrvTable, 1, 0, 0 };
        D3D12_DESCRIPTOR_RANGE samplerRange{ D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, kTable, 0, 0, 0 };
        D3D12_ROOT_PARAMETER p[9]{};
        auto cbv = [&](int i, uint32_t reg, D3D12_SHADER_VISIBILITY vis) {
            p[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            p[i].Descriptor.ShaderRegister = reg;
            p[i].ShaderVisibility = vis;
        };
        cbv(0, 0, D3D12_SHADER_VISIBILITY_VERTEX);
        cbv(1, 0, D3D12_SHADER_VISIBILITY_PIXEL);
        cbv(2, 1, D3D12_SHADER_VISIBILITY_ALL);
        cbv(3, 2, D3D12_SHADER_VISIBILITY_ALL);
        cbv(4, 3, D3D12_SHADER_VISIBILITY_ALL);
        // t0: the upload ring as a raw buffer. A descriptor (not a root SRV) so that reads
        // outside it return 0 instead of faulting the GPU.
        D3D12_DESCRIPTOR_RANGE memoryRange{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
        p[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[5].DescriptorTable = { 1, &memoryRange };
        p[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        p[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[6].DescriptorTable = { 1, &srvRange };
        p[6].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        p[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[7].DescriptorTable = { 1, &samplerRange };
        p[7].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        p[8].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;   // u0: memory export buffer
        p[8].Descriptor.ShaderRegister = 0;
        p[8].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rs{ 9, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
        ComPtr<ID3DBlob> blob, error;
        if (FAILED(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)) ||
            FAILED(g_device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                IID_PPV_ARGS(&g_rootSignature))))
            Fatal("renderer: root signature: %s", error ? (const char*)error->GetBufferPointer() : "?");

        // Rect lists: each triangle (three corners of a rectangle) becomes two, the fourth
        // corner being the sum of the two corners next to the right angle minus the third.
        std::string gs = Xenos::InterpolatorStruct();
        gs += "struct XeVertexOut { XeInterpolators i; float4 position : SV_Position; float4 sprite : XEPOINT; };\n";
        std::string pointGs = gs;
        gs += "XeVertexOut Corner(XeVertexOut a, XeVertexOut b, XeVertexOut k)\n{\n    XeVertexOut r;\n    r.sprite = a.sprite;\n";
        for (int i = 0; i < 16; i++)
        {
            std::string o = "o" + std::to_string(i);
            gs += "    r.i." + o + " = a.i." + o + " + b.i." + o + " - k.i." + o + ";\n";
        }
        gs += "    r.position = a.position + b.position - k.position;\n    return r;\n}\n"
              "[maxvertexcount(6)]\n"
              "void main(triangle XeVertexOut v[3], inout TriangleStream<XeVertexOut> s)\n{\n"
              "    float2 p0 = v[0].position.xy / v[0].position.w, p1 = v[1].position.xy / v[1].position.w,"
              " p2 = v[2].position.xy / v[2].position.w;\n"
              "    float d01 = dot(p0 - p1, p0 - p1), d12 = dot(p1 - p2, p1 - p2), d20 = dot(p2 - p0, p2 - p0);\n"
              "    uint c = (d01 >= d12 && d01 >= d20) ? 2 : (d12 >= d20 ? 0 : 1);\n"
              "    XeVertexOut k = v[c], a = v[(c + 1) % 3], b = v[(c + 2) % 3];\n"
              "    XeVertexOut d = Corner(a, b, k);\n"
              "    s.Append(a); s.Append(k); s.Append(b); s.RestartStrip();\n"
              "    s.Append(a); s.Append(b); s.Append(d); s.RestartStrip();\n}\n";
        std::string err;
        if (!Xenos::CompileHlsl(gs, "gs_5_0", g_rectGs, err)) Fatal("renderer: rect list shader: %s", err.c_str());

        // Point lists: each point becomes a screen-aligned square, its diameter in guest pixels
        // from the vertex shader (oPts.x) or PA_SU_POINT_SIZE, clamped by PA_SU_POINT_MINMAX.
        // XEPOINT carries the sprite coordinate (0,0 top left) to the pixel shader.
        pointGs += "cbuffer XeSystem : register(b3) { uint4 xe_misc; float4 xe_ndc[4]; float4 xe_point_size; float4 xe_point_scale; };\n"
              "[maxvertexcount(4)]\n"
              "void main(point XeVertexOut v[1], inout TriangleStream<XeVertexOut> s)\n{\n"
              "    float d = v[0].sprite.x > 0.0 ? v[0].sprite.x : xe_point_size.x;\n"
              "    d = clamp(d, xe_point_size.z, xe_point_size.w);\n"
              "    float2 r = d * xe_point_scale.xy * v[0].position.w;\n"
              "    static const float2 c[4] = { float2(-1, 1), float2(1, 1), float2(-1, -1), float2(1, -1) };\n"
              "    for (uint i = 0; i < 4; i++)\n    {\n"
              "        XeVertexOut o = v[0];\n"
              "        o.position.xy += c[i] * r;\n"
              "        o.sprite = float4(c[i].x * 0.5 + 0.5, 0.5 - c[i].y * 0.5, 0.0, 0.0);\n"
              "        s.Append(o);\n    }\n}\n";
        if (!Xenos::CompileHlsl(pointGs, "gs_5_0", g_pointGs, err)) Fatal("renderer: point list shader: %s", err.c_str());

        // Depth resolve: draws the depth buffer as R32_FLOAT into the resolve target.
        {
            std::vector<uint8_t> cvs, cps;
            const char* copyVs = "float4 main(uint id : SV_VertexID) : SV_Position\n"
                "{ return float4(float(id & 1) * 4.0 - 1.0, float(id >> 1) * -4.0 + 1.0, 0.0, 1.0); }\n";
            const char* copyPs = "Texture2D<float> d : register(t1);\n"
                "float main(float4 p : SV_Position) : SV_Target { return d.Load(int3(p.xy, 0)); }\n";
            const char* scalePs = "Texture2D<float4> s : register(t1);\n"
                "cbuffer XeCopy : register(b3) { float4 xe_copy_scale; };\n"
                "float4 main(float4 p : SV_Position) : SV_Target\n"
                "{ return s.Load(int3((floor(p.xy) - float2(0.0, xe_copy_scale.w)) * xe_copy_scale.yz, 0)) * xe_copy_scale.x; }\n";
            if (!Xenos::CompileHlsl(copyVs, "vs_5_0", cvs, err) || !Xenos::CompileHlsl(copyPs, "ps_5_0", cps, err) ||
                !Xenos::CompileHlsl(scalePs, "ps_5_0", g_scaleCopyPs, err))
                Fatal("renderer: copy shader: %s", err.c_str());
            g_copyVs = cvs;
            D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
            d.pRootSignature = g_rootSignature.Get();
            d.VS = { cvs.data(), cvs.size() };
            d.PS = { cps.data(), cps.size() };
            d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            d.SampleMask = UINT_MAX;
            d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            d.NumRenderTargets = 1;
            d.RTVFormats[0] = DXGI_FORMAT_R32_FLOAT;
            d.SampleDesc.Count = 1;
            if (FAILED(g_device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&g_depthCopy))))
                Fatal("renderer: depth copy pipeline");
        }

        for (auto& a : g_allocators)
            if (FAILED(g_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a))))
                Fatal("renderer: allocator");
        if (FAILED(g_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_allocators[0].Get(), nullptr,
                IID_PPV_ARGS(&g_list))))
            Fatal("renderer: command list");
        g_list->Close();
        g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence));
        g_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

        D3D12_HEAP_PROPERTIES uploadHeap{ D3D12_HEAP_TYPE_UPLOAD };
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = kUploadPerFrame * kFrames;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(g_device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &bd,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&g_upload))))
            Fatal("renderer: upload buffer");
        g_upload->Map(0, nullptr, (void**)&g_uploadPtr);
        {
            D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT };
            D3D12_RESOURCE_DESC ed = bd;
            ed.Width = kExportSize;
            ed.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(g_device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &ed,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&g_export))))
                Fatal("renderer: memory export buffer");
        }
        g_uploadGpu = g_upload->GetGPUVirtualAddress();

        auto heap = [&](D3D12_DESCRIPTOR_HEAP_TYPE type, uint32_t n, bool visible, ComPtr<ID3D12DescriptorHeap>& h) {
            D3D12_DESCRIPTOR_HEAP_DESC d{ type, n,
                visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
            if (FAILED(g_device->CreateDescriptorHeap(&d, IID_PPV_ARGS(&h)))) Fatal("renderer: descriptor heap");
        };
        heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kViewsPerFrame * kFrames + 1, true, g_viewHeap);
        heap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, kSamplerTables * kTable, true, g_samplerHeap);
        heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kCpuViews, false, g_cpuViews);
        heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kRtvs, false, g_rtvHeap);
        heap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, kRtvs, false, g_dsvHeap);
        g_dsvSize = g_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
        g_viewSize = g_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_samplerSize = g_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        g_rtvSize = g_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

        D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv{};
        nullSrv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        nullSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        nullSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        nullSrv.Texture2D.MipLevels = 1;
        g_device->CreateShaderResourceView(nullptr, &nullSrv, CpuView(0));
        nullSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        nullSrv.TextureCube.MipLevels = 1;
        g_device->CreateShaderResourceView(nullptr, &nullSrv, CpuView(1));
        nullSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        nullSrv.Texture3D.MipLevels = 1;
        g_device->CreateShaderResourceView(nullptr, &nullSrv, CpuView(2));

        D3D12_SHADER_RESOURCE_VIEW_DESC raw{};
        raw.Format = DXGI_FORMAT_R32_TYPELESS;
        raw.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        raw.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        raw.Buffer.NumElements = UINT(kUploadPerFrame * kFrames / 4);
        raw.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        auto memoryView = g_viewHeap->GetCPUDescriptorHandleForHeapStart();
        memoryView.ptr += size_t(kViewsPerFrame * kFrames) * g_viewSize;
        g_device->CreateShaderResourceView(g_upload.Get(), &raw, memoryView);
        LOG("renderer: on\n");
        return true;
    }

    // ------------------------------------------------------------------------------------
    // Frames, upload ring, descriptors
    // ------------------------------------------------------------------------------------
    void WaitFence(uint64_t v)
    {
        if (g_fence->GetCompletedValue() >= v) return;
        g_fence->SetEventOnCompletion(v, g_fenceEvent);
        WaitForSingleObject(g_fenceEvent, INFINITE);
    }

    void Begin()
    {
        if (g_open) return;
        WaitFence(g_frameFence[g_slot]);
        g_allocators[g_slot]->Reset();
        g_list->Reset(g_allocators[g_slot].Get(), nullptr);
        ID3D12DescriptorHeap* heaps[] = { g_viewHeap.Get(), g_samplerHeap.Get() };
        g_list->SetDescriptorHeaps(2, heaps);
        g_list->SetGraphicsRootSignature(g_rootSignature.Get());
        g_uploadUsed = 0;
        g_uploadFull = false;
        g_viewsUsed = 0;
        g_open = true;
    }

    // Returns the offset of `size` bytes in the upload buffer (from its start), or ~0 if full.
    uint64_t Upload(const void* data, size_t size, uint64_t align = 256)
    {
        uint64_t at = (g_uploadUsed + align - 1) & ~(align - 1);
        if (at + size > kUploadPerFrame)
        {
            if (!g_uploadFull) LOG("renderer: upload ring full this frame\n");
            g_uploadFull = true;
            return ~0ull;
        }
        g_uploadUsed = at + size;
        uint64_t offset = uint64_t(g_slot) * kUploadPerFrame + at;
        if (data) memcpy(g_uploadPtr + offset, data, size);
        return offset;
    }

    const uint8_t* Physical(uint32_t phys) { return (const uint8_t*)GuestPtr(0xA0000000u | (phys & 0x1FFFFFFF)); }

    uint32_t Swap(uint32_t v, uint32_t endian)
    {
        switch (endian)
        {
        case 1: return ((v & 0x00FF00FF) << 8) | ((v >> 8) & 0x00FF00FF);
        case 2: return _byteswap_ulong(v);
        case 3: return (v << 16) | (v >> 16);
        default: return v;
        }
    }

    // ------------------------------------------------------------------------------------
    // Textures
    // ------------------------------------------------------------------------------------
    struct FormatInfo { DXGI_FORMAT dxgi; uint32_t bytes, block; };   // bytes per block, block size in texels
    FormatInfo TextureFormat(uint32_t f)
    {
        switch (f)
        {
        case 2: case 8: case 9: return { DXGI_FORMAT_R8_UNORM, 1, 1 };
        case 14: case 50: return { DXGI_FORMAT_R8G8B8A8_UNORM, 4, 1 };
        case 51: return { DXGI_FORMAT_BC1_UNORM, 8, 4 };
        case 52: return { DXGI_FORMAT_BC2_UNORM, 16, 4 };
        case 53: return { DXGI_FORMAT_BC3_UNORM, 16, 4 };
        case 54: return { DXGI_FORMAT_R10G10B10A2_UNORM, 4, 1 };
        case 24: return { DXGI_FORMAT_R16_UNORM, 2, 1 };
        case 30: return { DXGI_FORMAT_R16_FLOAT, 2, 1 };
        case 6: return { DXGI_FORMAT_R8G8B8A8_UNORM, 4, 1 };
        case 7: return { DXGI_FORMAT_R10G10B10A2_UNORM, 4, 1 };
        case 10: return { DXGI_FORMAT_R8G8_UNORM, 2, 1 };
        case 18: return { DXGI_FORMAT_BC1_UNORM, 8, 4 };
        case 19: return { DXGI_FORMAT_BC2_UNORM, 16, 4 };
        case 20: return { DXGI_FORMAT_BC3_UNORM, 16, 4 };
        case 25: return { DXGI_FORMAT_R16G16_UNORM, 4, 1 };
        case 26: return { DXGI_FORMAT_R16G16B16A16_UNORM, 8, 1 };
        case 31: return { DXGI_FORMAT_R16G16_FLOAT, 4, 1 };
        case 32: return { DXGI_FORMAT_R16G16B16A16_FLOAT, 8, 1 };
        case 36: return { DXGI_FORMAT_R32_FLOAT, 4, 1 };
        case 37: return { DXGI_FORMAT_R32G32_FLOAT, 8, 1 };
        case 38: return { DXGI_FORMAT_R32G32B32A32_FLOAT, 16, 1 };
        case 49: return { DXGI_FORMAT_BC5_UNORM, 16, 4 };
        default: return { DXGI_FORMAT_UNKNOWN, 0, 0 };
        }
    }

    uint32_t TiledOffset2DOuter(uint32_t y, uint32_t pitch, uint32_t log2Bpp)
    {
        uint32_t macro = ((y >> 5) * (pitch >> 5)) << (log2Bpp + 7);
        uint32_t micro = ((y & 6) << 2) << log2Bpp;
        return macro + ((micro & ~0xFu) << 1) + (micro & 0xF) + ((y & 8) << (3 + log2Bpp)) + ((y & 1) << 4);
    }

    uint32_t TiledOffset2DInner(uint32_t x, uint32_t y, uint32_t log2Bpp, uint32_t baseOffset)
    {
        uint32_t macro = (x >> 5) << (log2Bpp + 7);
        uint32_t micro = (x & 7) << log2Bpp;
        uint32_t offset = baseOffset + macro + ((micro & ~0xFu) << 1) + (micro & 0xF);
        return ((offset & ~0x1FFu) << 3) + ((offset & 0x1C0) << 2) + (offset & 0x3F) + ((y & 16) << 7) +
            (((((y & 8) >> 2) + (x >> 3)) & 3) << 6);
    }

    uint32_t Log2(uint32_t v) { uint32_t r = 0; while ((1u << r) < v) r++; return r; }

    struct Texture
    {
        ComPtr<ID3D12Resource> resource;
        uint32_t srv = 0;              // CPU view index
        uint64_t dataHash = 0, checkedFrame = 0;
        uint32_t address = 0, sourceSize = 0;
        bool resolved = false;          // view of a resolve target (no upload)
        ID3D12Resource* resolvedFrom = nullptr;
        bool sub = false;               // copy of the top-left corner of a larger resolve target
        uint64_t serial = 0;            // the resolve serial it was copied at
    };
    std::unordered_map<uint64_t, Texture> g_textures;

    struct Resolved { ComPtr<ID3D12Resource> resource; uint32_t width, height; DXGI_FORMAT format; int rtv = -1; bool swapped = false;
        uint64_t serial = 0; };   // serial: bumped by every resolve into it
    uint64_t g_resolveSerial = 0;
    std::unordered_map<uint64_t, Resolved> g_resolvedTargets;   // by physical address << 8 | format
    std::unordered_map<uint32_t, Resolved> g_resolved;          // latest resolve at each physical address

    UINT ComponentMapping(uint32_t swizzle)
    {
        static const D3D12_SHADER_COMPONENT_MAPPING map[8] = {
            D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0, D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_1,
            D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_2, D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_3,
            D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1,
            D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0 };
        return D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(map[swizzle & 7], map[(swizzle >> 3) & 7],
            map[(swizzle >> 6) & 7], map[(swizzle >> 9) & 7]);
    }

    // Converts the guest texture into `dst` (rows of blocks, `rowPitch` bytes apart).
    // (offX, offY): where the image starts inside the tiled surface, in blocks (packed mips).
    void Untile(const uint8_t* src, uint8_t* dst, uint32_t rowPitch, uint32_t blocksW, uint32_t blocksH,
        uint32_t pitchBlocks, uint32_t bytes, bool tiled, uint32_t offX = 0, uint32_t offY = 0)
    {
        uint32_t log2Bpp = Log2(bytes);
        for (uint32_t y = 0; y < blocksH; y++)
        {
            uint8_t* out = dst + size_t(y) * rowPitch;
            if (!tiled)
            {
                memcpy(out, src + size_t(y) * pitchBlocks * bytes, size_t(blocksW) * bytes);
                continue;
            }
            uint32_t rowBase = TiledOffset2DOuter(y + offY, pitchBlocks, log2Bpp);
            for (uint32_t x = 0; x < blocksW; x++)
                memcpy(out + size_t(x) * bytes,
                    src + (TiledOffset2DInner(x + offX, y + offY, log2Bpp, rowBase) >> log2Bpp) * bytes, bytes);
        }
    }

    // Packed mips (fetch constant word 5 bit 11): once a level's shorter side is 16 texels or
    // less, it shares one 32x32-block tile with the smaller levels. That can include the base
    // level: a wide texture's base then starts 16 texels down, a tall (or square) one 16
    // texels across. Returns the offset in texels (Xenia's GetPackedMipOffset, level 0).
    void PackedBaseOffset(uint32_t width, uint32_t height, uint32_t& x, uint32_t& y)
    {
        auto log2Ceil = [](uint32_t v) { uint32_t l = 0; while ((1u << l) < v) l++; return l; };
        uint32_t lw = log2Ceil(width), lh = log2Ceil(height);
        x = y = 0;
        if ((std::min)(lw, lh) > 4) return;     // shorter side above 16: not packed
        if (lw > lh) y = 16;
        else x = 16;
    }

    // Copies the top-left width x height texels of `from` into `to` (both in kReadState).
    void CopyCorner(ID3D12Resource* from, ID3D12Resource* to, uint32_t width, uint32_t height)
    {
        Barrier(from, kReadState, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Barrier(to, kReadState, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION dst{ to, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
        D3D12_TEXTURE_COPY_LOCATION src{ from, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
        D3D12_BOX box{ 0, 0, 0, width, height, 1 };
        g_list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
        Barrier(to, D3D12_RESOURCE_STATE_COPY_DEST, kReadState);
        Barrier(from, D3D12_RESOURCE_STATE_COPY_SOURCE, kReadState);
    }

    // Returns the CPU view index for texture fetch constant `index`, or 0 (null view).
    // `want` is the dimension the shader samples it as: 1 2D, 2 3D, 3 cube.
    uint32_t GetTexture(uint32_t index, uint32_t want)
    {
        const uint32_t* fc = &g_regs[SHADER_CONSTANT_FETCH_00_0 + index * 6];
        if ((fc[0] & 3) != 2) { Skip("texture fetch constant of the wrong type"); return 0; }
        uint32_t format = fc[1] & 0x3F, endian = (fc[1] >> 6) & 3, address = fc[1] & 0xFFFFF000;
        uint32_t width = (fc[2] & 0x1FFF) + 1, height = ((fc[2] >> 13) & 0x1FFF) + 1;
        bool tiled = fc[0] >> 31;
        uint32_t pitch = ((fc[0] >> 22) & 0x1FF) * 32;
        uint32_t dimension = (fc[5] >> 9) & 3;
        uint32_t swizzle = (fc[3] >> 1) & 0xFFF;
        if (dimension != want) { Skip("texture dimension differs from the shader's"); return 0; }
        if (dimension == 2) { Skip("3D textures"); return 0; }
        uint32_t layers = dimension == 3 ? 6 : 1;
        address = Memory::VirtualToPhysical(address) & 0x1FFFF000;

        bool packed = tiled && ((fc[5] >> 11) & 1) && !getenv("TRIALS_NO_PACKED_MIPS");
        uint32_t key[6] = { address, format | (endian << 8) | (tiled << 10) | (dimension << 11) | (uint32_t(packed) << 13),
            width, height, pitch, swizzle };
        uint64_t k = HashBytes(key, sizeof(key));
        auto it = g_textures.find(k);
        if (it != g_textures.end())
        {
            Texture& t = it->second;
            if (t.resolved)
            {
                // Still the same resolve target?
                auto r = g_resolved.find(address);
                if (r != g_resolved.end() && r->second.resource.Get() == t.resolvedFrom)
                {
                    if (t.sub && t.serial != r->second.serial)
                    {
                        CopyCorner(r->second.resource.Get(), t.resource.Get(), width, height);
                        t.serial = r->second.serial;
                    }
                    return t.srv;
                }
                Retire(t.resource);
                g_freeCpuViews.push_back(t.srv);
                g_textures.erase(it);
            }
            else
            {
                if (t.checkedFrame == g_frameNumber) return t.srv;
                t.checkedFrame = g_frameNumber;
                uint64_t h = HashBytes(Physical(address), t.sourceSize);
                if (h == t.dataHash) return t.srv;
                Retire(t.resource);     // changed: rebuild below
                g_freeCpuViews.push_back(t.srv);
                g_textures.erase(it);
            }
        }

        Texture t;
        t.address = address;
        t.checkedFrame = g_frameNumber;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = ComponentMapping(swizzle);
        srv.Texture2D.MipLevels = 1;

        if (auto r = g_resolved.find(address); r != g_resolved.end() && layers == 1)
        {
            // Render to texture: use the resolve target directly.
            t.resolved = true;
            t.resolvedFrom = r->second.resource.Get();
            t.resource = r->second.resource;
            srv.Format = r->second.format;
            // The fetch may be smaller than the resolve target, which is as large as the copy
            // destination's pitch (a 4x4 texture resolved with a 32-texel pitch). Texture
            // coordinates are relative to the fetch size, so give the shader a texture of
            // exactly that size, copied from the target's top-left corner after each resolve.
            static const bool noSub = getenv("TRIALS_NO_SUBRESOLVE") != nullptr;
            if (!noSub && (width < r->second.width || height < r->second.height))
            {
                D3D12_HEAP_PROPERTIES heap{ D3D12_HEAP_TYPE_DEFAULT };
                D3D12_RESOURCE_DESC d{};
                d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                d.Width = width;
                d.Height = height;
                d.DepthOrArraySize = 1;
                d.MipLevels = 1;
                d.Format = r->second.format;
                d.SampleDesc.Count = 1;
                ComPtr<ID3D12Resource> res;
                if (SUCCEEDED(g_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, kReadState, nullptr,
                        IID_PPV_ARGS(&res))))
                {
                    t.resource = res;
                    t.sub = true;
                    t.serial = r->second.serial;
                    CopyCorner(r->second.resource.Get(), res.Get(), width, height);
                }
            }
            if (r->second.swapped)
            {
                // The resolve swapped red and blue in memory (RB_COPY_DEST_INFO bit 24); the
                // fetch swizzle expects that, so swap the components it names.
                uint32_t sw = 0;
                for (uint32_t c = 0; c < 4; c++)
                {
                    uint32_t v = (swizzle >> (3 * c)) & 7;
                    if (v == 0 || v == 2) v ^= 2;
                    sw |= v << (3 * c);
                }
                srv.Shader4ComponentMapping = ComponentMapping(sw);
            }
            static const bool swapRg = getenv("TRIALS_SWAPRG") != nullptr;
            if (swapRg && r->second.format == DXGI_FORMAT_R16G16_SNORM)
            {
                // Experiment: 16_16 resolves with the halves the other way round.
                uint32_t sw = 0;
                for (uint32_t c = 0; c < 4; c++)
                {
                    uint32_t v = (swizzle >> (3 * c)) & 7;
                    if (v == 0 || v == 1) v ^= 1;
                    sw |= v << (3 * c);
                }
                srv.Shader4ComponentMapping = ComponentMapping(sw);
            }
        }
        else
        {
            FormatInfo fi = TextureFormat(format);
            if (!fi.bytes)
            {
                char why[64];
                snprintf(why, sizeof(why), "texture format %u", format);
                Skip(why);
                return 0;
            }
            uint32_t blocksW = (width + fi.block - 1) / fi.block, blocksH = (height + fi.block - 1) / fi.block;
            uint32_t pitchBlocks = (std::max)(pitch / fi.block, blocksW);
            if (tiled) pitchBlocks = (pitchBlocks + 31) & ~31u;
            uint32_t offX = 0, offY = 0;
            if (packed)
            {
                PackedBaseOffset(width, height, offX, offY);
                offX /= fi.block;
                offY /= fi.block;
            }
            uint32_t rows = tiled ? (blocksH + offY + 31) & ~31u : blocksH;
            uint32_t faceSize = pitchBlocks * rows * fi.bytes;
            if (layers > 1) faceSize = (faceSize + 4095) & ~4095u;
            t.sourceSize = faceSize * layers;

            // Byte-swap a copy of the source, then untile it into the upload ring.
            std::vector<uint32_t> swapped((t.sourceSize + 3) / 4);
            memcpy(swapped.data(), Physical(address), t.sourceSize);
            t.dataHash = HashBytes(Physical(address), t.sourceSize);
            if (endian)
                for (auto& w : swapped) w = Swap(w, endian);

            uint32_t texW = blocksW * fi.block, texH = blocksH * fi.block;
            uint32_t rowPitch = (blocksW * fi.bytes + 255) & ~255u;
            uint64_t layerSize = (uint64_t(rowPitch) * blocksH + 511) & ~511ull;
            uint64_t at = Upload(nullptr, size_t(layerSize * layers), 512);
            if (at == ~0ull) return 0;
            for (uint32_t l = 0; l < layers; l++)
                Untile((const uint8_t*)swapped.data() + size_t(l) * faceSize, g_uploadPtr + at + l * layerSize, rowPitch,
                    blocksW, blocksH, pitchBlocks, fi.bytes, tiled, offX, offY);

            D3D12_HEAP_PROPERTIES heap{ D3D12_HEAP_TYPE_DEFAULT };
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = texW;
            d.Height = texH;
            d.DepthOrArraySize = UINT16(layers);
            d.MipLevels = 1;
            d.Format = fi.dxgi;
            d.SampleDesc.Count = 1;
            if (FAILED(g_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST,
                    nullptr, IID_PPV_ARGS(&t.resource))))
            {
                Skip("texture creation failed");
                return 0;
            }
            for (uint32_t l = 0; l < layers; l++)
            {
                D3D12_TEXTURE_COPY_LOCATION dst{ t.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
                dst.SubresourceIndex = l;
                D3D12_TEXTURE_COPY_LOCATION src{ g_upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
                src.PlacedFootprint.Offset = at + l * layerSize;
                src.PlacedFootprint.Footprint = { fi.dxgi, texW, texH, 1, rowPitch };
                g_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            }
            if (layers == 6)
            {
                srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
                srv.TextureCube.MipLevels = 1;
            }
            Barrier(t.resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST, kReadState);
            srv.Format = fi.dxgi;
        }
        t.srv = AllocCpuView();
        if (!t.srv) { Skip("out of texture views"); return 0; }
        g_device->CreateShaderResourceView(t.resource.Get(), &srv, CpuView(t.srv));
        uint32_t view = t.srv;
        g_textures[k] = std::move(t);
        return view;
    }

    // Sampler state from a texture fetch constant.
    uint32_t SamplerKey(uint32_t index)
    {
        const uint32_t* fc = &g_regs[SHADER_CONSTANT_FETCH_00_0 + index * 6];
        uint32_t clampX = (fc[0] >> 10) & 7, clampY = (fc[0] >> 13) & 7;
        uint32_t mag = (fc[3] >> 19) & 3, min = (fc[3] >> 21) & 3;
        return clampX | (clampY << 3) | (mag << 6) | (min << 8);
    }

    std::unordered_map<uint64_t, uint32_t> g_samplerTables;

    D3D12_GPU_DESCRIPTOR_HANDLE SamplerTable(const uint32_t (&keys)[kTable])
    {
        uint64_t h = HashBytes(keys, sizeof(keys));
        auto it = g_samplerTables.find(h);
        uint32_t table;
        if (it != g_samplerTables.end()) table = it->second;
        else
        {
            table = uint32_t(g_samplerTables.size());
            if (table >= kSamplerTables) { table = 0; Skip("out of sampler tables"); }
            else
            {
                g_samplerTables[h] = table;
                static const D3D12_TEXTURE_ADDRESS_MODE modes[8] = { D3D12_TEXTURE_ADDRESS_MODE_WRAP,
                    D3D12_TEXTURE_ADDRESS_MODE_MIRROR, D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                    D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE, D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                    D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE, D3D12_TEXTURE_ADDRESS_MODE_BORDER,
                    D3D12_TEXTURE_ADDRESS_MODE_BORDER };
                for (uint32_t i = 0; i < kTable; i++)
                {
                    uint32_t k = keys[i];
                    D3D12_SAMPLER_DESC s{};
                    bool linear = ((k >> 6) & 3) == 1 || ((k >> 8) & 3) == 1;
                    s.Filter = linear ? D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT : D3D12_FILTER_MIN_MAG_MIP_POINT;
                    s.AddressU = modes[k & 7];
                    s.AddressV = modes[(k >> 3) & 7];
                    s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
                    s.MaxLOD = D3D12_FLOAT32_MAX;
                    s.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
                    auto cpu = g_samplerHeap->GetCPUDescriptorHandleForHeapStart();
                    cpu.ptr += size_t(table * kTable + i) * g_samplerSize;
                    g_device->CreateSampler(&s, cpu);
                }
            }
        }
        auto gpu = g_samplerHeap->GetGPUDescriptorHandleForHeapStart();
        gpu.ptr += uint64_t(table) * kTable * g_samplerSize;
        return gpu;
    }

    // ------------------------------------------------------------------------------------
    // Render targets (EDRAM)
    // ------------------------------------------------------------------------------------
    DXGI_FORMAT ColorFormat(uint32_t f)
    {
        switch (f)
        {
        case 0: case 1: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case 2: case 10: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case 3: case 7: case 12: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case 4: return DXGI_FORMAT_R16G16_SNORM;
        case 5: return DXGI_FORMAT_R16G16B16A16_SNORM;
        case 6: return DXGI_FORMAT_R16G16_FLOAT;
        case 14: return DXGI_FORMAT_R32_FLOAT;
        case 15: return DXGI_FORMAT_R32G32_FLOAT;
        default: return DXGI_FORMAT_UNKNOWN;
        }
    }

    struct RenderTarget
    {
        ComPtr<ID3D12Resource> resource;
        D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        uint32_t width = 0, height = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        uint32_t base = 0;
    };
    std::map<uint64_t, RenderTarget> g_targets;
    std::unordered_map<uint32_t, RenderTarget*> g_edramOwner;   // colour target that last used each EDRAM base

    // MSAA surfaces are kept as 1x targets with each sample a pixel (2x: twice as tall,
    // 4x: twice as wide and tall), so they alias the same EDRAM as 1x surfaces do.
    void MsaaScale(uint32_t& sx, uint32_t& sy)
    {
        uint32_t msaa = (R(RB_SURFACE_INFO) >> 16) & 3;
        sx = msaa == 2 ? 2 : 1;
        sy = msaa ? 2 : 1;
    }

    uint32_t SurfacePitch()
    {
        uint32_t pitch = R(RB_SURFACE_INFO) & 0x3FFF, sx, sy;
        if (!pitch) pitch = 1280;
        MsaaScale(sx, sy);
        return pitch * sx;
    }

    RenderTarget* GetTarget(uint32_t info)
    {
        uint32_t base = info & 0xFFF, format = (info >> 16) & 0xF;
        uint32_t pitch = SurfacePitch();
        DXGI_FORMAT dxgi = ColorFormat(format);
        if (dxgi == DXGI_FORMAT_UNKNOWN) { Skip("render target format"); return nullptr; }
        uint64_t key = uint64_t(base) | (uint64_t(format) << 12) | (uint64_t(pitch) << 16);
        auto it = g_targets.find(key);
        if (it != g_targets.end()) return &it->second;

        RenderTarget t;
        t.width = pitch;
        t.height = (std::min)(4096u, (10u << 20) / 4 / pitch);   // as much as EDRAM holds at 32 bpp
        t.format = dxgi;
        D3D12_HEAP_PROPERTIES heap{ D3D12_HEAP_TYPE_DEFAULT };
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = t.width;
        d.Height = t.height;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = dxgi;
        d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_CLEAR_VALUE clear{ dxgi, { 0, 0, 0, 0 } };
        if (FAILED(g_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_RENDER_TARGET,
                &clear, IID_PPV_ARGS(&t.resource))) || g_rtvsUsed >= kRtvs)
        {
            Skip("render target creation failed");
            return nullptr;
        }
        t.rtv = g_rtvHeap->GetCPUDescriptorHandleForHeapStart();
        t.rtv.ptr += size_t(g_rtvsUsed++) * g_rtvSize;
        g_device->CreateRenderTargetView(t.resource.Get(), nullptr, t.rtv);
        float zero[4] = {};
        g_list->ClearRenderTargetView(t.rtv, zero, 0, nullptr);
        LOG("renderer: render target at EDRAM %03X, format %u, %ux%u\n", base, format, t.width, t.height);
        t.base = base;
        return &(g_targets[key] = std::move(t));
    }

    std::map<uint64_t, RenderTarget> g_depthTargets;   // same struct; rtv holds the DSV

    RenderTarget* GetDepthTarget()
    {
        uint32_t base = R(RB_DEPTH_INFO) & 0xFFF;
        uint32_t pitch = SurfacePitch();
        uint64_t key = uint64_t(base) | (uint64_t(pitch) << 16);
        auto it = g_depthTargets.find(key);
        if (it != g_depthTargets.end()) return &it->second;
        RenderTarget t;
        t.width = pitch;
        t.height = (std::min)(4096u, (10u << 20) / 4 / pitch);
        t.format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        t.state = D3D12_RESOURCE_STATE_DEPTH_WRITE;
        D3D12_HEAP_PROPERTIES heap{ D3D12_HEAP_TYPE_DEFAULT };
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = t.width;
        d.Height = t.height;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = DXGI_FORMAT_R24G8_TYPELESS;
        d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_CLEAR_VALUE clear{};
        clear.Format = t.format;
        clear.DepthStencil = { 1.0f, 0 };
        if (FAILED(g_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                &clear, IID_PPV_ARGS(&t.resource))) || g_dsvsUsed >= kRtvs)
        {
            Skip("depth target creation failed");
            return nullptr;
        }
        t.rtv = g_dsvHeap->GetCPUDescriptorHandleForHeapStart();
        t.rtv.ptr += size_t(g_dsvsUsed++) * g_dsvSize;
        D3D12_DEPTH_STENCIL_VIEW_DESC dsv{ t.format, D3D12_DSV_DIMENSION_TEXTURE2D };
        g_device->CreateDepthStencilView(t.resource.Get(), &dsv, t.rtv);
        g_list->ClearDepthStencilView(t.rtv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0, 0, nullptr);
        LOG("renderer: depth target at EDRAM %03X, %ux%u\n", base, t.width, t.height);
        return &(g_depthTargets[key] = std::move(t));
    }

    void SetState(RenderTarget& t, D3D12_RESOURCE_STATES s)
    {
        Barrier(t.resource.Get(), t.state, s);
        t.state = s;
    }

    // Frame capture (F12): every resolve of the next frame is copied to a readback buffer
    // and written to userdata/capture/ as raw rows with a 16-byte header (w, h, DXGI format,
    // row pitch); tools/capture.py converts them to PNG.
    struct Capture { ComPtr<ID3D12Resource> buffer; uint32_t w, h, format, rowPitch, dest, index; };
    std::vector<Capture> g_captures;
    uint32_t g_captureCount = 0;

    void CaptureResolve(ID3D12Resource* res, uint32_t w, uint32_t h, DXGI_FORMAT format, uint32_t dest)
    {
        if (!g_capturing) return;
        D3D12_RESOURCE_DESC rd = res->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
        UINT64 total = 0;
        g_device->GetCopyableFootprints(&rd, 0, 1, 0, &fp, nullptr, nullptr, &total);
        D3D12_HEAP_PROPERTIES heap{ D3D12_HEAP_TYPE_READBACK };
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = total;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        Capture c{ nullptr, uint32_t(rd.Width), rd.Height, uint32_t(format), fp.Footprint.RowPitch, dest,
            uint32_t(g_captures.size()) };
        if (FAILED(g_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                nullptr, IID_PPV_ARGS(&c.buffer))))
            return;
        Barrier(res, kReadState, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION dst{ c.buffer.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
        dst.PlacedFootprint = fp;
        D3D12_TEXTURE_COPY_LOCATION src{ res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
        g_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        Barrier(res, D3D12_RESOURCE_STATE_COPY_SOURCE, kReadState);
        g_captures.push_back(std::move(c));
    }

    // F12 captures also keep each memory export region after the draw that wrote it
    // (file name ..._exportNNNNNNNN_<bytes>x1_fmt0.raw, raw bytes as the GPU holds them).
    void CaptureExport(uint32_t base, uint32_t offset, uint32_t size)
    {
        if (!g_capturing || !size) return;
        D3D12_HEAP_PROPERTIES heap{ D3D12_HEAP_TYPE_READBACK };
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = size;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        Capture c{ nullptr, size, 1, 0, size, base, uint32_t(g_captures.size()) };
        if (FAILED(g_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                nullptr, IID_PPV_ARGS(&c.buffer))))
            return;
        Barrier(g_export.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        g_list->CopyBufferRegion(c.buffer.Get(), 0, g_export.Get(), offset, size);
        Barrier(g_export.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        g_captures.push_back(std::move(c));
    }

    // TRIALS_LIGHT_LOG=1: per frame, the lighting-tile shader variants with the textures they
    // read, and the resolve destinations, to find what differs between frames.
    std::map<std::string, uint32_t> g_lightLog;
    std::string g_resolveLog;
    bool LightLog() { static const bool on = getenv("TRIALS_LIGHT_LOG") != nullptr; return on; }

    // CPU readback of small resolves: the title resolves its average scene luminance to a
    // one-row 8888 target (a ring of three) and reads it back on the CPU a few frames later
    // to set the exposure. Resolves only exist as host textures, so pixel 0 of such
    // targets is copied to a readback buffer and stored into guest memory once the GPU has
    // finished the frame (TRIALS_NO_WRITEBACK=1 turns this off).
    struct Writeback { uint64_t fence; uint32_t slot, dest; };
    std::vector<Writeback> g_writebacks;
    ComPtr<ID3D12Resource> g_writebackBuffer;
    constexpr uint32_t kWritebackSlots = 64, kWritebackStride = 512;
    uint32_t g_writebackNext = 0;

    void WritebackResolve(ID3D12Resource* res, DXGI_FORMAT format, uint32_t dest)
    {
        static const bool off = getenv("TRIALS_NO_WRITEBACK") != nullptr;
        if (off || format != DXGI_FORMAT_R8G8B8A8_UNORM || g_writebacks.size() >= kWritebackSlots) return;
        if (!g_writebackBuffer)
        {
            D3D12_HEAP_PROPERTIES heap{ D3D12_HEAP_TYPE_READBACK };
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = uint64_t(kWritebackSlots) * kWritebackStride;
            bd.Height = 1;
            bd.DepthOrArraySize = 1;
            bd.MipLevels = 1;
            bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (FAILED(g_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                    nullptr, IID_PPV_ARGS(&g_writebackBuffer))))
                return;
        }
        // Slots in flight are never reused: at most kWritebackSlots outstanding.
        uint32_t slot = g_writebackNext++ % kWritebackSlots;
        D3D12_TEXTURE_COPY_LOCATION dst{ g_writebackBuffer.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
        dst.PlacedFootprint.Offset = uint64_t(slot) * kWritebackStride;
        dst.PlacedFootprint.Footprint = { format, 1, 1, 1, 256 };
        D3D12_TEXTURE_COPY_LOCATION src{ res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
        D3D12_BOX box{ 0, 0, 0, 1, 1, 1 };
        Barrier(res, kReadState, D3D12_RESOURCE_STATE_COPY_SOURCE);
        g_list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
        Barrier(res, D3D12_RESOURCE_STATE_COPY_SOURCE, kReadState);
        g_writebacks.push_back({ g_fenceValue + 1, slot, dest });
    }

    void FinishWritebacks(uint64_t done)
    {
        if (g_writebacks.empty()) return;
        const uint8_t* data = nullptr;
        if (FAILED(g_writebackBuffer->Map(0, nullptr, (void**)&data))) return;
        std::erase_if(g_writebacks, [&](const Writeback& w) {
            if (w.fence > done) return false;
            uint32_t v;
            memcpy(&v, data + size_t(w.slot) * kWritebackStride, 4);
            // k_8_8_8_8 with 8-in-32 endian swap: the guest reads the dword the host holds.
            Store32(0xA0000000u | w.dest, v);
            static const bool exposureLog = getenv("TRIALS_EXPOSURE_LOG") != nullptr;
            if (exposureLog) LOG("exposure: frame %llu writeback %08X = %08X (queued at fence %llu)\n",
                (unsigned long long)g_frameNumber, w.dest, v, (unsigned long long)w.fence);
            return true;
        });
        D3D12_RANGE none{ 0, 0 };
        g_writebackBuffer->Unmap(0, &none);
    }

    // Pixel probe (TRIALS_PROBE=x,y, guest pixels): during a capture frame, the pixel of
    // each colour target is copied out after every draw; draws that change it are logged.
    struct Probe { uint64_t vs, ps; uint32_t draw, target, format, resolves; const void* rt; };
    std::vector<Probe> g_probes;
    ComPtr<ID3D12Resource> g_probeBuffer;
    constexpr uint32_t kProbeSlots = 16384, kProbeStride = 512;
    int g_probeX = -2, g_probeY = -1;
    uint32_t g_probeDraw = 0;

    void ProbeDraw(const Gpu::Shader* vs, const Gpu::Shader* ps, RenderTarget* const* targets, uint32_t n,
        uint32_t msx, uint32_t msy)
    {
        if (g_probeX == -2)
        {
            g_probeX = -1;
            if (const char* v = getenv("TRIALS_PROBE")) sscanf(v, "%d,%d", &g_probeX, &g_probeY);
        }
        uint32_t draw = g_probeDraw++;
        if (g_probeX < 0) return;
        if (!g_probeBuffer)
        {
            D3D12_HEAP_PROPERTIES heap{ D3D12_HEAP_TYPE_READBACK };
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = uint64_t(kProbeSlots) * kProbeStride;
            bd.Height = 1;
            bd.DepthOrArraySize = 1;
            bd.MipLevels = 1;
            bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (FAILED(g_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                    nullptr, IID_PPV_ARGS(&g_probeBuffer))))
                return;
        }
        for (uint32_t i = 0; i < n; i++)
        {
            RenderTarget* t = targets[i];
            uint32_t x = uint32_t(g_probeX) * msx, y = uint32_t(g_probeY) * msy;
            if (!t || x >= t->width || y >= t->height || g_probes.size() >= kProbeSlots) continue;
            D3D12_TEXTURE_COPY_LOCATION dst{ g_probeBuffer.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
            dst.PlacedFootprint.Offset = uint64_t(g_probes.size()) * kProbeStride;
            dst.PlacedFootprint.Footprint = { t->format, 1, 1, 1, 256 };
            D3D12_TEXTURE_COPY_LOCATION src{ t->resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
            D3D12_BOX box{ x, y, 0, x + 1, y + 1, 1 };
            D3D12_RESOURCE_STATES old = t->state;
            SetState(*t, D3D12_RESOURCE_STATE_COPY_SOURCE);
            g_list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
            SetState(*t, old);
            g_probes.push_back({ vs->hash, ps->hash, draw, i, uint32_t(t->format), uint32_t(g_stats.resolves), t });
        }
    }

    void WriteProbes()
    {
        g_probeDraw = 0;
        if (g_probes.empty()) return;
        const uint8_t* data = nullptr;
        if (FAILED(g_probeBuffer->Map(0, nullptr, (void**)&data))) return;
        std::map<const void*, uint64_t> last;
        for (size_t i = 0; i < g_probes.size(); i++)
        {
            auto& p = g_probes[i];
            uint64_t v;
            memcpy(&v, data + i * kProbeStride, 8);
            if (p.format == DXGI_FORMAT_R8G8B8A8_UNORM || p.format == DXGI_FORMAT_R10G10B10A2_UNORM ||
                p.format == DXGI_FORMAT_R32_FLOAT || p.format == DXGI_FORMAT_R16G16_FLOAT)
                v &= 0xFFFFFFFFull;
            auto it = last.find(p.rt);
            if (it != last.end() && it->second == v) continue;
            last[p.rt] = v;
            LOG("probe: draw %u resolves %u vs %016llX ps %016llX rt%u (%p) fmt %u value %016llX\n", p.draw, p.resolves,
                (unsigned long long)p.vs, (unsigned long long)p.ps, p.target, p.rt, p.format, (unsigned long long)v);
        }
        g_probeBuffer->Unmap(0, nullptr);
        g_probes.clear();
    }

    void WriteCaptures()
    {
        WriteProbes();
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        auto dir = std::filesystem::path(exe).parent_path() / "userdata" / "capture";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        for (auto& c : g_captures)
        {
            char name[96];
            snprintf(name, sizeof(name), "f%u_%02u_%08X_%ux%u_fmt%u.raw", g_captureCount, c.index, c.dest, c.w, c.h, c.format);
            void* data = nullptr;
            if (FAILED(c.buffer->Map(0, nullptr, &data))) continue;
            if (FILE* f = _wfopen((dir / name).c_str(), L"wb"))
            {
                uint32_t header[4] = { c.w, c.h, c.format, c.rowPitch };
                fwrite(header, sizeof(header), 1, f);
                fwrite(data, size_t(c.rowPitch) * c.h, 1, f);
                fclose(f);
            }
            c.buffer->Unmap(0, nullptr);
        }
        LOG("renderer: captured %zu resolves to %ls\n", g_captures.size(), dir.c_str());
        g_captures.clear();
        g_captureCount++;
    }

    ID3D12PipelineState* ScaleCopyPipeline(DXGI_FORMAT format)
    {
        auto& pso = g_scaleCopies[format];
        if (pso) return pso.Get();
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        d.pRootSignature = g_rootSignature.Get();
        d.VS = { g_copyVs.data(), g_copyVs.size() };
        d.PS = { g_scaleCopyPs.data(), g_scaleCopyPs.size() };
        d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        d.SampleMask = UINT_MAX;
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.NumRenderTargets = 1;
        d.RTVFormats[0] = format;
        d.SampleDesc.Count = 1;
        if (FAILED(g_device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso))))
            LOG("renderer: copy pipeline for DXGI format %u failed\n", uint32_t(format));
        return pso.Get();
    }

    // Host format for a resolve destination (RB_COPY_DEST_INFO bits 7-12, a texture format).
    DXGI_FORMAT ResolveFormat(uint32_t f, DXGI_FORMAT source)
    {
        switch (f)
        {
        case 2: return DXGI_FORMAT_R8_UNORM;
        case 6: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case 7: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case 10: return DXGI_FORMAT_R8G8_UNORM;
        case 25: return DXGI_FORMAT_R16G16_SNORM;
        case 26: return DXGI_FORMAT_R16G16B16A16_SNORM;
        case 31: return DXGI_FORMAT_R16G16_FLOAT;
        case 32: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case 36: return DXGI_FORMAT_R32_FLOAT;
        case 37: return DXGI_FORMAT_R32G32_FLOAT;
        case 38: return DXGI_FORMAT_R32G32B32A32_FLOAT;
        default: return source;
        }
    }

    // The resolve target for `dest`, created or resized as needed.
    uint32_t FormatBytes(DXGI_FORMAT f)
    {
        switch (f)
        {
        case DXGI_FORMAT_R8_UNORM: return 1;
        case DXGI_FORMAT_R8G8_UNORM: return 2;
        case DXGI_FORMAT_R16G16B16A16_SNORM: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R32G32_FLOAT: return 8;
        case DXGI_FORMAT_R32G32B32A32_FLOAT: return 16;
        default: return 4;
        }
    }

    // A resolve into the middle of a taller texture resolved earlier (the shadow atlas resolves
    // its second cascade 512 rows down): the rows of that texture it covers, if any.
    Resolved* EnclosingTarget(uint32_t dest, uint32_t w, uint32_t h, DXGI_FORMAT format, uint32_t& row)
    {
        std::lock_guard lock(g_resolvedLock);
        uint32_t rowBytes = w * FormatBytes(format);
        for (auto& [key, t] : g_resolvedTargets)
        {
            uint32_t base = uint32_t(key >> 8);
            if (t.format != format || t.width != w || t.rtv < 0 || dest <= base) continue;
            uint32_t offset = dest - base;
            if (offset % rowBytes || offset / rowBytes + h > t.height) continue;
            row = offset / rowBytes;
            return &t;
        }
        return nullptr;
    }

    Resolved* ResolveTarget(uint32_t dest, uint32_t w, uint32_t h, DXGI_FORMAT format, bool renderTarget)
    {
        std::lock_guard lock(g_resolvedLock);
        auto& slot = g_resolvedTargets[(uint64_t(dest) << 8) | uint32_t(format)];
        if (!slot.resource || slot.width != w || slot.height != h)
        {
            Retire(slot.resource);
            D3D12_HEAP_PROPERTIES heap{ D3D12_HEAP_TYPE_DEFAULT };
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = w;
            d.Height = h;
            d.DepthOrArraySize = 1;
            d.MipLevels = 1;
            d.Format = format;
            d.SampleDesc.Count = 1;
            if (renderTarget) d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            ComPtr<ID3D12Resource> res;
            if (FAILED(g_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, kReadState, nullptr,
                    IID_PPV_ARGS(&res))))
            {
                Skip("resolve target creation failed");
                return nullptr;
            }
            int rtv = slot.rtv;
            if (renderTarget && rtv < 0)
            {
                if (g_rtvsUsed >= kRtvs) { Skip("out of RTVs"); return nullptr; }
                rtv = int(g_rtvsUsed++);
            }
            slot = { res, w, h, format, rtv };
            if (renderTarget)
            {
                auto h2 = g_rtvHeap->GetCPUDescriptorHandleForHeapStart();
                h2.ptr += size_t(rtv) * g_rtvSize;
                g_device->CreateRenderTargetView(res.Get(), nullptr, h2);
            }
            LOG("renderer: resolve target at %08X, %ux%u, format %u\n", dest, w, h, uint32_t(format));
        }
        slot.serial = ++g_resolveSerial;
        g_resolved[dest] = slot;
        return &slot;
    }

    // EDRAM aliasing: the same EDRAM can be used in different formats (the game clears its
    // lighting buffer as 8888 and accumulates into it as 7e3). When a colour target takes over
    // a base another format last used, carry the contents over (by value) first.
    void Claim(RenderTarget* t)
    {
        if (!t) return;
        RenderTarget*& owner = g_edramOwner[t->base];
        if (owner == t) return;
        RenderTarget* from = owner;
        owner = t;
        if (g_capturing)
            LOG("capture:   claim EDRAM %03X: %p (%ux%u fmt %u) from %p (%ux%u fmt %u)\n", t->base, (void*)t, t->width,
                t->height, unsigned(t->format), (void*)from, from ? from->width : 0, from ? from->height : 0,
                from ? unsigned(from->format) : 0);
        if (!from || from->width != t->width) return;
        ID3D12PipelineState* pso = ScaleCopyPipeline(t->format);
        if (!pso || g_viewsUsed + kSrvTable > kViewsPerFrame) return;
        uint32_t tableIndex = g_slot * kViewsPerFrame + g_viewsUsed;
        g_viewsUsed += kSrvTable;
        auto cpu = g_viewHeap->GetCPUDescriptorHandleForHeapStart();
        cpu.ptr += size_t(tableIndex) * g_viewSize;
        g_device->CreateShaderResourceView(from->resource.Get(), nullptr, cpu);
        auto gpu = g_viewHeap->GetGPUDescriptorHandleForHeapStart();
        gpu.ptr += uint64_t(tableIndex) * g_viewSize;
        float scale[4] = { 1, 1, 1, 0 };
        uint64_t cb = Upload(scale, sizeof(scale));
        if (cb == ~0ull) return;
        SetState(*from, kReadState);
        SetState(*t, D3D12_RESOURCE_STATE_RENDER_TARGET);
        g_list->OMSetRenderTargets(1, &t->rtv, FALSE, nullptr);
        uint32_t h = (std::min)(from->height, t->height);
        D3D12_VIEWPORT vp{ 0, 0, float(t->width), float(h), 0, 1 };
        D3D12_RECT sc{ 0, 0, LONG(t->width), LONG(h) };
        g_list->RSSetViewports(1, &vp);
        g_list->RSSetScissorRects(1, &sc);
        g_list->SetPipelineState(pso);
        g_list->SetGraphicsRootConstantBufferView(4, g_uploadGpu + cb);
        g_list->SetGraphicsRootDescriptorTable(6, gpu);
        g_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        g_list->DrawInstanced(3, 1, 0, 0);
    }

    void Resolve()
    {
        uint32_t control = R(RB_COPY_CONTROL), source = control & 7;
        bool copy = ((control >> 20) & 3) != 3;    // copy command 3: clear only
        if (g_capturing)
            LOG("capture: resolve %u control %08X dest %08X pitch %08X info %08X color %08X surf %08X woff %08X sc %08X-%08X\n",
                g_stats.resolves, control, R(RB_COPY_DEST_BASE), R(RB_COPY_DEST_PITCH), R(RB_COPY_DEST_INFO),
                R(RB_COLOR_INFO), R(RB_SURFACE_INFO), R(PA_SC_WINDOW_OFFSET), R(PA_SC_WINDOW_SCISSOR_TL),
                R(PA_SC_WINDOW_SCISSOR_BR));
        uint32_t dest = R(RB_COPY_DEST_BASE) & 0x1FFFFFFF;
        if (LightLog()) { char b[16]; snprintf(b, sizeof(b), " %08X", dest); g_resolveLog += b; }
        uint32_t destPitch = R(RB_COPY_DEST_PITCH);
        uint32_t w = destPitch & 0x3FFF, h = (destPitch >> 16) & 0x3FFF;
        if (copy && (!w || !h)) { Skip("resolve with an empty destination"); copy = false; }
        // Copy only the source rectangle (the window scissor), not the whole destination: the
        // sun shadow atlas resolves its first cascade with the full 512x1536 atlas as the
        // destination but a 512x512 rectangle, and copying all of it wiped the other two
        // cascades on frames where they were not redrawn (lighting flicker).
        uint32_t cw = w, ch = h;
        {
            uint32_t tl = R(PA_SC_WINDOW_SCISSOR_TL), br = R(PA_SC_WINDOW_SCISSOR_BR);
            uint32_t brx = br & 0x7FFF, bry = (br >> 16) & 0x7FFF;
            static const bool full = getenv("TRIALS_FULL_RESOLVE") != nullptr;
            if (!full && (tl & 0x7FFF7FFF) == 0 && brx && bry)
            {
                cw = (std::min)(w, brx);
                ch = (std::min)(h, bry);
            }
        }

        static const uint32_t infos[] = { RB_COLOR_INFO, RB_COLOR1_INFO, RB_COLOR2_INFO, RB_COLOR3_INFO };
        RenderTarget* rt = GetTarget(R(infos[source & 3]));
        if (source < 4) Claim(rt);
        if (copy && source >= 4)
        {
            RenderTarget* dt = GetDepthTarget();
            Resolved* r = dt ? ResolveTarget(dest, w, h, DXGI_FORMAT_R32_FLOAT, true) : nullptr;
            if (r && g_viewsUsed + kSrvTable <= kViewsPerFrame)
            {
                uint32_t tableIndex = g_slot * kViewsPerFrame + g_viewsUsed;
                g_viewsUsed += kSrvTable;
                auto cpu = g_viewHeap->GetCPUDescriptorHandleForHeapStart();
                cpu.ptr += size_t(tableIndex) * g_viewSize;
                D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
                srv.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
                srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                srv.Texture2D.MipLevels = 1;
                g_device->CreateShaderResourceView(dt->resource.Get(), &srv, cpu);
                auto gpu = g_viewHeap->GetGPUDescriptorHandleForHeapStart();
                gpu.ptr += uint64_t(tableIndex) * g_viewSize;

                SetState(*dt, kReadState);
                Barrier(r->resource.Get(), kReadState, D3D12_RESOURCE_STATE_RENDER_TARGET);
                auto rtv = g_rtvHeap->GetCPUDescriptorHandleForHeapStart();
                rtv.ptr += size_t(r->rtv) * g_rtvSize;
                g_list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
                D3D12_VIEWPORT vp{ 0, 0, float(w), float(h), 0, 1 };
                D3D12_RECT sc{ 0, 0, LONG(cw), LONG(ch) };
                g_list->RSSetViewports(1, &vp);
                g_list->RSSetScissorRects(1, &sc);
                g_list->SetPipelineState(g_depthCopy.Get());
                g_list->SetGraphicsRootDescriptorTable(6, gpu);
                g_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                g_list->DrawInstanced(3, 1, 0, 0);
                Barrier(r->resource.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, kReadState);
                CaptureResolve(r->resource.Get(), w, h, DXGI_FORMAT_R32_FLOAT, dest);
                g_stats.resolves++;
            }
        }
        else if (copy && rt)
        {
            uint32_t info = R(RB_COPY_DEST_INFO);
            DXGI_FORMAT format = ResolveFormat((info >> 7) & 0x3F, rt->format);
            bool swapped = ((info >> 24) & 1) && (format == DXGI_FORMAT_R8G8B8A8_UNORM || format == DXGI_FORMAT_R10G10B10A2_UNORM);
            int32_t bias = int32_t(info << 10) >> 26;   // bits 16-21, signed
            // 16-bit fixed render targets (+-32, kept as SNORM / 32) resolved to 16-bit textures:
            // the shadow maps use an exponent bias of 10 and read the copy back as integers
            // scaled by 2^-15. Experiment: TRIALS_SNORM_BIAS overrides the bias for these.
            if ((rt->format == DXGI_FORMAT_R16G16_SNORM || rt->format == DXGI_FORMAT_R16G16B16A16_SNORM) &&
                (format == DXGI_FORMAT_R16G16_SNORM || format == DXGI_FORMAT_R16G16B16A16_SNORM))
            {
                static const char* env = getenv("TRIALS_SNORM_BIAS");
                bias = env ? atoi(env) : 0;
            }
            uint32_t msx, msy;
            MsaaScale(msx, msy);
            uint32_t row = 0;
            Resolved* r = EnclosingTarget(dest, w, h, format, row);
            bool draw = bias != 0 || format != rt->format || msx > 1 || msy > 1 || row;
            if (!r) r = ResolveTarget(dest, w, h, format, true);
            if (g_capturing)
                LOG("capture:   copy %ux%u of %ux%u from rt %ux%u fmt %u draw %d ms %ux%u row %u\n", cw, ch, w, h,
                    rt->width, rt->height, unsigned(rt->format), int(draw), msx, msy, row);
            else if (g_capturing) LOG("capture:   into %08X rows %u-%u of an earlier target\n", dest, row, row + h);
            if (r && !row)
            {
                r->swapped = swapped;
                std::lock_guard lock(g_resolvedLock);
                g_resolved[dest].swapped = swapped;
            }
            ID3D12PipelineState* pso = draw && r ? ScaleCopyPipeline(format) : nullptr;
            if (draw && r && pso && g_viewsUsed + kSrvTable <= kViewsPerFrame)
            {
                uint32_t tableIndex = g_slot * kViewsPerFrame + g_viewsUsed;
                g_viewsUsed += kSrvTable;
                auto cpu = g_viewHeap->GetCPUDescriptorHandleForHeapStart();
                cpu.ptr += size_t(tableIndex) * g_viewSize;
                g_device->CreateShaderResourceView(rt->resource.Get(), nullptr, cpu);
                auto gpu = g_viewHeap->GetGPUDescriptorHandleForHeapStart();
                gpu.ptr += uint64_t(tableIndex) * g_viewSize;
                float scale[4] = { std::ldexp(1.0f, bias), float(msx), float(msy), float(row) };
                uint64_t cb = Upload(scale, sizeof(scale));
                if (cb != ~0ull)
                {
                    SetState(*rt, kReadState);
                    Barrier(r->resource.Get(), kReadState, D3D12_RESOURCE_STATE_RENDER_TARGET);
                    auto rtv = g_rtvHeap->GetCPUDescriptorHandleForHeapStart();
                    rtv.ptr += size_t(r->rtv) * g_rtvSize;
                    g_list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
                    D3D12_VIEWPORT vp{ 0, float(row), float(w), float(h), 0, 1 };
                    D3D12_RECT sc{ 0, LONG(row), LONG(cw), LONG(row + ch) };
                    g_list->RSSetViewports(1, &vp);
                    g_list->RSSetScissorRects(1, &sc);
                    g_list->SetPipelineState(pso);
                    g_list->SetGraphicsRootConstantBufferView(4, g_uploadGpu + cb);
                    g_list->SetGraphicsRootDescriptorTable(6, gpu);
                    g_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                    g_list->DrawInstanced(3, 1, 0, 0);
                    Barrier(r->resource.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, kReadState);
                    CaptureResolve(r->resource.Get(), w, h, format, dest);
                    if (r->height == 1) WritebackResolve(r->resource.Get(), format, dest);
                    g_stats.resolves++;
                }
            }
            else if (r && !draw)
            {
                SetState(*rt, D3D12_RESOURCE_STATE_COPY_SOURCE);
                Barrier(r->resource.Get(), kReadState, D3D12_RESOURCE_STATE_COPY_DEST);
                D3D12_TEXTURE_COPY_LOCATION dst{ r->resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
                D3D12_TEXTURE_COPY_LOCATION src{ rt->resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
                D3D12_BOX box{ 0, 0, 0, (std::min)(cw, rt->width), (std::min)(ch, rt->height), 1 };
                g_list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
                Barrier(r->resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST, kReadState);
                CaptureResolve(r->resource.Get(), w, h, r->format, dest);
                if (r->height == 1) WritebackResolve(r->resource.Get(), r->format, dest);
                g_stats.resolves++;
            }
        }

        if (control & 0x100 && rt)   // clear the colour target after the copy
        {
            uint32_t c = R(RB_COLOR_CLEAR);
            float color[4] = { ((c >> 16) & 0xFF) / 255.0f, ((c >> 8) & 0xFF) / 255.0f, (c & 0xFF) / 255.0f,
                (c >> 24) / 255.0f };
            SetState(*rt, D3D12_RESOURCE_STATE_RENDER_TARGET);
            g_list->ClearRenderTargetView(rt->rtv, color, 0, nullptr);
        }
        if (control & 0x200)   // clear depth/stencil
            if (RenderTarget* dt = GetDepthTarget())
            {
                uint32_t c = R(RB_DEPTH_CLEAR);
                SetState(*dt, D3D12_RESOURCE_STATE_DEPTH_WRITE);
                g_list->ClearDepthStencilView(dt->rtv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL,
                    float(c >> 8) / 16777215.0f, UINT8(c & 0xFF), 0, nullptr);
            }
    }

    // ------------------------------------------------------------------------------------
    // Pipelines
    // ------------------------------------------------------------------------------------
    D3D12_BLEND BlendFactor(uint32_t f, bool alpha)
    {
        switch (f)
        {
        case 0: return D3D12_BLEND_ZERO;
        case 1: return D3D12_BLEND_ONE;
        case 4: return alpha ? D3D12_BLEND_SRC_ALPHA : D3D12_BLEND_SRC_COLOR;
        case 5: return alpha ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_INV_SRC_COLOR;
        case 6: return D3D12_BLEND_SRC_ALPHA;
        case 7: return D3D12_BLEND_INV_SRC_ALPHA;
        case 8: return alpha ? D3D12_BLEND_DEST_ALPHA : D3D12_BLEND_DEST_COLOR;
        case 9: return alpha ? D3D12_BLEND_INV_DEST_ALPHA : D3D12_BLEND_INV_DEST_COLOR;
        case 10: return D3D12_BLEND_DEST_ALPHA;
        case 11: return D3D12_BLEND_INV_DEST_ALPHA;
        case 12: case 14: return D3D12_BLEND_BLEND_FACTOR;
        case 13: case 15: return D3D12_BLEND_INV_BLEND_FACTOR;
        case 16: return D3D12_BLEND_SRC_ALPHA_SAT;
        default: return D3D12_BLEND_ONE;
        }
    }

    D3D12_BLEND_OP BlendOp(uint32_t op)
    {
        static const D3D12_BLEND_OP ops[] = { D3D12_BLEND_OP_ADD, D3D12_BLEND_OP_SUBTRACT, D3D12_BLEND_OP_MIN,
            D3D12_BLEND_OP_MAX, D3D12_BLEND_OP_REV_SUBTRACT };
        return op < 5 ? ops[op] : D3D12_BLEND_OP_ADD;
    }

    struct PipelineKey
    {
        uint64_t vs, ps;
        uint32_t topology, rect, targets, exportOnly;
        uint32_t formats[4], blend[4], mask;
        uint32_t depthControl, stencilMasks, depth;
        uint32_t cull;   // PA_SU_SC_MODE_CNTL bits 0-2: cull front, cull back, clockwise is front
    };
    std::unordered_map<uint64_t, ComPtr<ID3D12PipelineState>> g_pipelines;

    ID3D12PipelineState* GetPipeline(const PipelineKey& k, const Gpu::Shader* vs, const Gpu::Shader* ps)
    {
        uint64_t h = HashBytes(&k, sizeof(k));
        auto it = g_pipelines.find(h);
        if (it != g_pipelines.end()) return it->second.Get();

        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        d.pRootSignature = g_rootSignature.Get();
        d.VS = { vs->bytecode.data(), vs->bytecode.size() };
        if (!k.exportOnly) d.PS = { ps->bytecode.data(), ps->bytecode.size() };
        if (k.rect == 1) d.GS = { g_rectGs.data(), g_rectGs.size() };
        if (k.rect == 2) d.GS = { g_pointGs.data(), g_pointGs.size() };
        d.BlendState.IndependentBlendEnable = TRUE;
        for (uint32_t i = 0; i < k.targets; i++)
        {
            auto& t = d.BlendState.RenderTarget[i];
            uint32_t b = k.blend[i];
            uint32_t cs = b & 0x1F, cop = (b >> 5) & 7, cd = (b >> 8) & 0x1F;
            uint32_t as = (b >> 16) & 0x1F, aop = (b >> 21) & 7, ad = (b >> 24) & 0x1F;
            t.BlendEnable = !(cs == 1 && cd == 0 && cop == 0 && as == 1 && ad == 0 && aop == 0);
            t.SrcBlend = BlendFactor(cs, false);
            t.DestBlend = BlendFactor(cd, false);
            t.BlendOp = BlendOp(cop);
            t.SrcBlendAlpha = BlendFactor(as, true);
            t.DestBlendAlpha = BlendFactor(ad, true);
            t.BlendOpAlpha = BlendOp(aop);
            t.LogicOp = D3D12_LOGIC_OP_NOOP;
            t.RenderTargetWriteMask = UINT8((k.mask >> (4 * i)) & 0xF);
            d.RTVFormats[i] = DXGI_FORMAT(k.formats[i]);
        }
        if (k.depth)
        {
            static const D3D12_COMPARISON_FUNC funcs[8] = { D3D12_COMPARISON_FUNC_NEVER, D3D12_COMPARISON_FUNC_LESS,
                D3D12_COMPARISON_FUNC_EQUAL, D3D12_COMPARISON_FUNC_LESS_EQUAL, D3D12_COMPARISON_FUNC_GREATER,
                D3D12_COMPARISON_FUNC_NOT_EQUAL, D3D12_COMPARISON_FUNC_GREATER_EQUAL, D3D12_COMPARISON_FUNC_ALWAYS };
            static const D3D12_STENCIL_OP ops[8] = { D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_ZERO,
                D3D12_STENCIL_OP_REPLACE, D3D12_STENCIL_OP_INCR_SAT, D3D12_STENCIL_OP_DECR_SAT,
                D3D12_STENCIL_OP_INVERT, D3D12_STENCIL_OP_INCR, D3D12_STENCIL_OP_DECR };
            uint32_t dc = k.depthControl;
            auto& ds = d.DepthStencilState;
            ds.DepthEnable = (dc >> 1) & 1;
            ds.DepthWriteMask = ((dc >> 2) & 1) ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
            ds.DepthFunc = funcs[(dc >> 4) & 7];
            ds.StencilEnable = dc & 1;
            ds.StencilReadMask = UINT8((k.stencilMasks >> 8) & 0xFF);
            ds.StencilWriteMask = UINT8((k.stencilMasks >> 16) & 0xFF);
            ds.FrontFace = { ops[(dc >> 11) & 7], ops[(dc >> 17) & 7], ops[(dc >> 14) & 7], funcs[(dc >> 8) & 7] };
            ds.BackFace = ((dc >> 7) & 1)
                ? D3D12_DEPTH_STENCILOP_DESC{ ops[(dc >> 23) & 7], ops[(dc >> 29) & 7], ops[(dc >> 26) & 7], funcs[(dc >> 20) & 7] }
                : ds.FrontFace;
            d.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
        }
        d.SampleMask = UINT_MAX;
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        // Guest screen space maps onto the target with y down in both, so winding carries over.
        d.RasterizerState.CullMode = (k.cull & 1) ? D3D12_CULL_MODE_FRONT : (k.cull & 2) ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE;
        d.RasterizerState.FrontCounterClockwise = (k.cull & 4) ? FALSE : TRUE;
        d.RasterizerState.DepthClipEnable = TRUE;
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE(k.topology);
        d.NumRenderTargets = k.targets;
        d.SampleDesc.Count = 1;
        ComPtr<ID3D12PipelineState> pso;
        HRESULT hr = g_device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
        if (FAILED(hr))
        {
            LOG("renderer: pipeline for vs %016llX ps %016llX failed (%08lX)\n", (unsigned long long)k.vs,
                (unsigned long long)k.ps, (unsigned long)hr);
            g_pipelines[h] = nullptr;
            return nullptr;
        }
        return (g_pipelines[h] = pso).Get();
    }

    // ------------------------------------------------------------------------------------
    // Draws
    // ------------------------------------------------------------------------------------
    struct SystemConstants
    {
        uint32_t flags;
        int32_t vertexIndexOffset;
        int32_t paramGen;
        uint32_t pad;
        float ndcScale[4], ndcOffset[4];
        float colorScale[4];
        float colorMax[4];
        float pointSize[4];    // default diameter x, y, minimum, maximum (guest pixels)
        float pointScale[4];   // NDC radius per pixel of diameter
        uint32_t exportWindow[4];   // memory export: guest byte address, g_export offset, size
        uint32_t alphaTest[4];      // RB_COLORCONTROL bits 0-3, RB_ALPHA_REF
        float debugRect[4];         // TRIALS_TILES: tile outline (target pixels) and colour
        float debugTint[4];
    };

    void LogFirstDraw()
    {
        LOG("renderer: first draw: surface %08X color %08X mask %08X vte %08X vport x %g/%g y %g/%g z %g/%g "
            "scissor %08X-%08X window offset %08X mode cntl %08X blend %08X\n",
            R(RB_SURFACE_INFO), R(RB_COLOR_INFO), R(RB_COLOR_MASK), R(PA_CL_VTE_CNTL), F(PA_CL_VPORT_XSCALE),
            F(PA_CL_VPORT_XOFFSET), F(PA_CL_VPORT_YSCALE), F(PA_CL_VPORT_YOFFSET), F(PA_CL_VPORT_ZSCALE),
            F(PA_CL_VPORT_ZOFFSET), R(PA_SC_WINDOW_SCISSOR_TL), R(PA_SC_WINDOW_SCISSOR_BR), R(PA_SC_WINDOW_OFFSET),
            R(PA_SU_SC_MODE_CNTL), R(RB_BLENDCONTROL0));
    }

    void Draw(const Gpu::Shader* vs, const Gpu::Shader* ps, uint32_t initiator, uint32_t indexBase, uint32_t indexInfo)
    {
        uint32_t mode = R(RB_MODECONTROL) & 7;
        if (mode == 6) { Begin(); Resolve(); return; }
        if (mode != 4 && mode != 5) { Skip("EDRAM mode other than colour+depth or depth"); return; }
        uint32_t prim = initiator & 0x3F, source = (initiator >> 6) & 3, count = initiator >> 16;
        bool index32 = (initiator >> 11) & 1;
        if (!count) return;
        if (Gpu::g_vizQuery)
        {
            if (g_capturing && vs && ps)
                LOG("capture: visibility query draw vs %016llX ps %016llX prim %u n %u\n", (unsigned long long)vs->hash,
                    (unsigned long long)ps->hash, prim, count);
            Skip("visibility query draws");
            return;
        }
        if (!vs || !ps || vs->bytecode.empty() || ps->bytecode.empty()) { Skip("untranslated shader"); return; }
        if (source == 1) { Skip("inline indices"); return; }

        // Render targets the pixel shader writes and the colour mask enables.
        static const uint32_t infos[] = { RB_COLOR_INFO, RB_COLOR1_INFO, RB_COLOR2_INFO, RB_COLOR3_INFO };
        uint32_t mask = R(RB_COLOR_MASK);
        RenderTarget* targets[4] = {};
        uint32_t numTargets = 0;
        // Vertex shaders with memory export only run for their writes: no targets, no pixel shader.
        bool exporting = vs->translation.memExportMask != 0;
        for (uint32_t i = 0; i < 4 && mode == 4 && !exporting; i++)
            if (((mask >> (4 * i)) & 0xF) && ((ps->translation.colorMask >> i) & 1))
            {
                Begin();
                targets[i] = GetTarget(R(infos[i]));
                Claim(targets[i]);
                if (!targets[i]) return;
                numTargets = i + 1;
            }
        uint32_t depthControl = R(RB_DEPTHCONTROL);
        bool useDepth = (depthControl & 7) != 0;   // stencil, z test or z write
        Begin();
        RenderTarget* depth = useDepth && !exporting ? GetDepthTarget() : nullptr;
        if (!numTargets && !depth && !exporting)
        {
            if (g_capturing)
                LOG("capture:   nothing written: vs %016llX ps %016llX mode %u dc %08X mask %08X colorMask %X depthInfo %08X\n",
                    (unsigned long long)vs->hash, (unsigned long long)ps->hash, mode, depthControl, mask,
                    ps->translation.colorMask, R(RB_DEPTH_INFO));
            Skip("nothing written");
            return;
        }
        if (g_capturing)
            LOG("capture: draw %u vs %016llX ps %016llX prim %u n %u color %08X/%08X depth %08X dc %08X mode %08X "
                "vte %08X vp %g,%g %g,%g %g,%g win %08X sc %08X-%08X surf %08X\n",
                g_stats.resolves, (unsigned long long)vs->hash, (unsigned long long)ps->hash, prim, count,
                R(RB_COLOR_INFO), mask, R(RB_DEPTH_INFO), depthControl, R(PA_SU_SC_MODE_CNTL), R(PA_CL_VTE_CNTL),
                F(PA_CL_VPORT_XSCALE), F(PA_CL_VPORT_XOFFSET), F(PA_CL_VPORT_YSCALE), F(PA_CL_VPORT_YOFFSET),
                F(PA_CL_VPORT_ZSCALE), F(PA_CL_VPORT_ZOFFSET), R(PA_SC_WINDOW_OFFSET), R(PA_SC_WINDOW_SCISSOR_TL),
                R(PA_SC_WINDOW_SCISSOR_BR), R(RB_SURFACE_INFO));
        if (g_capturing)
            LOG("capture:   targets %u (%p %p %p %p) depth %p psmask %X blend %08X rt1 %08X rt2 %08X rt3 %08X modecntl %08X cc %08X ref %g\n",
                numTargets, (void*)targets[0], (void*)targets[1], (void*)targets[2], (void*)targets[3], (void*)depth,
                ps->translation.colorMask, R(RB_BLENDCONTROL0), R(RB_COLOR1_INFO), R(RB_COLOR2_INFO), R(RB_COLOR3_INFO),
                R(RB_MODECONTROL), R(RB_COLORCONTROL), F(RB_ALPHA_REF));
        static bool logged = false;
        if (!logged) { logged = true; LogFirstDraw(); }

        // Primitive type and index list.
        D3D12_PRIMITIVE_TOPOLOGY topology;
        D3D12_PRIMITIVE_TOPOLOGY_TYPE type;
        uint32_t rect = 0;   // 1 rect list, 2 point list (geometry shader expansion)
        std::vector<uint32_t> indices;
        bool needIndices = source == 0;
        if (needIndices)
        {
            uint32_t endian = indexInfo >> 30;
            const uint8_t* p = Physical(indexBase);
            indices.resize(count);
            for (uint32_t i = 0; i < count; i++)
            {
                if (index32) { uint32_t v; memcpy(&v, p + i * 4, 4); indices[i] = Swap(v, endian); }
                else { uint16_t v; memcpy(&v, p + i * 2, 2); indices[i] = endian ? _byteswap_ushort(v) : v; }
            }
        }
        auto index = [&](uint32_t i) { return needIndices ? indices[i] : i; };
        std::vector<uint32_t> converted;
        switch (prim)
        {
        case 2: topology = D3D_PRIMITIVE_TOPOLOGY_LINELIST; type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE; break;
        case 3: topology = D3D_PRIMITIVE_TOPOLOGY_LINESTRIP; type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE; break;
        case 4: topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST; type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE; break;
        case 6: topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP; type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE; break;
        case 8:
            topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
            type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            rect = 1;
            break;
        case 1:
            topology = D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
            type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
            rect = 2;
            break;
        case 5:   // triangle fan -> list
            topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
            type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            for (uint32_t i = 1; i + 1 < count; i++) converted.insert(converted.end(), { index(0), index(i), index(i + 1) });
            break;
        case 13:  // quad list -> list
            topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
            type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            for (uint32_t i = 0; i + 3 < count; i += 4)
                converted.insert(converted.end(), { index(i), index(i + 1), index(i + 2), index(i), index(i + 2), index(i + 3) });
            break;
        default:
        {
            char why[48];
            snprintf(why, sizeof(why), "primitive type %u", prim);
            Skip(why);
            return;
        }
        }
        if (prim == 5 || prim == 13) { indices = std::move(converted); needIndices = true; }
        if (exporting) rect = 0;

        // Vertex data: copy each vertex stream the shader fetches into the ring and point the
        // fetch constant at it (offsets are from the start of the ring, bound as t0).
        uint32_t maxIndex = count - 1;
        if (needIndices && !indices.empty())
        {
            maxIndex = 0;
            for (uint32_t i : indices) maxIndex = (std::max)(maxIndex, i);
        }
        uint32_t fetch[192];
        memcpy(fetch, &g_regs[SHADER_CONSTANT_FETCH_00_0], sizeof(fetch));
        std::set<uint32_t> slotsDone;
        for (auto& f : vs->vertexFetches)
        {
            if (f.mini || !slotsDone.insert(f.slot).second) continue;
            uint32_t d0 = fetch[f.slot * 2], d1 = fetch[f.slot * 2 + 1];
            uint32_t address = d0 & 0x1FFFFFFC, sizeDwords = (d1 >> 2) & 0xFFFFFF;
            uint32_t maxOffset = 0;
            for (auto& g : vs->vertexFetches)
                if (g.slot == f.slot || g.mini) maxOffset = (std::max)(maxOffset, uint32_t((std::max)(g.offset, 0)) + 4);
            // VGT_INDX_OFFSET is added to every index (and is what the shader sees in r0.x).
            int64_t lastIndex = int64_t(maxIndex) + int32_t(R(VGT_INDX_OFFSET));
            uint64_t needed = uint64_t((std::max)(lastIndex, int64_t(0)) + 1) * f.stride + maxOffset;
            if (sizeDwords && sizeDwords < needed) needed = sizeDwords;
            if (g_capturing)
                LOG("capture:   slot %u address %08X size %u stride %u maxIndex %u offset %u needed %llu endian %u\n",
                    f.slot, address, sizeDwords, f.stride, maxIndex, R(VGT_INDX_OFFSET), (unsigned long long)needed, d1 & 3);
            if (g_capturing && needed <= 40 && (d1 & 3) == 2)
            {
                std::string v;
                const uint8_t* m = Physical(address);
                for (uint64_t k = 0; k < needed; k++)
                {
                    uint32_t u;
                    memcpy(&u, m + k * 4, 4);
                    u = _byteswap_ulong(u);
                    float fl;
                    memcpy(&fl, &u, 4);
                    char b[24];
                    snprintf(b, sizeof(b), " %g", fl);
                    v += b;
                }
                LOG("capture:   vertices%s\n", v.c_str());
            }
            if (const ExportRegion* r = ExportRegionAt(address, needed * 4))
            {
                fetch[f.slot * 2] = (r->offset + (address - r->base)) | 0x80000000u | (d0 & 3);
                continue;
            }
            if (needed > (16u << 20) / 4) { Skip("vertex stream too large"); return; }
            uint64_t at = Upload(Physical(address), size_t(needed) * 4, 16);
            if (at == ~0ull) return;
            fetch[f.slot * 2] = uint32_t(at) | (d0 & 3);
        }

        // Constants.
        uint64_t vsConst = Upload(&g_regs[SHADER_CONSTANT_000_X], 256 * 16);
        uint64_t psConst = Upload(&g_regs[SHADER_CONSTANT_000_X + 256 * 4], 256 * 16);
        static const bool noSpot = getenv("TRIALS_NOSPOT") != nullptr;   // experiment: zero the spot colour
        if (noSpot && ps->hash == 0x9CE79B0C1867C37Bull)
        {
            static uint32_t c[256 * 4];
            memcpy(c, &g_regs[SHADER_CONSTANT_000_X + 256 * 4], sizeof(c));
            c[16] = c[17] = c[18] = 0;
            psConst = Upload(c, sizeof(c));
        }
        uint64_t fetchConst = Upload(fetch, sizeof(fetch));
        uint64_t boolConst = Upload(&g_regs[SHADER_CONSTANT_BOOL_000_031], 40 * 4);

        RenderTarget* t0 = numTargets ? (targets[0] ? targets[0] : targets[numTargets - 1]) : depth;
        uint32_t tw = t0 ? t0->width : 1280, th = t0 ? t0->height : 720;
        uint32_t msx, msy;
        MsaaScale(msx, msy);
        float w = float(tw), h = float(th);
        float lw = w / float(msx), lh = h / float(msy);   // guest pixels across the target
        uint32_t vte = R(PA_CL_VTE_CNTL);
        float sx = (vte & 1) ? F(PA_CL_VPORT_XSCALE) : 1.0f, ox = (vte & 2) ? F(PA_CL_VPORT_XOFFSET) : 0.0f;
        float sy = (vte & 4) ? F(PA_CL_VPORT_YSCALE) : 1.0f, oy = (vte & 8) ? F(PA_CL_VPORT_YOFFSET) : 0.0f;
        float sz = (vte & 16) ? F(PA_CL_VPORT_ZSCALE) : 1.0f, oz = (vte & 32) ? F(PA_CL_VPORT_ZOFFSET) : 0.0f;
        SystemConstants sys{};
        sys.vertexIndexOffset = int32_t(R(VGT_INDX_OFFSET));
        // VTE: W0_FMT (bit 10) clear means the shader wrote 1/w; XY_FMT (8) and Z_FMT (9) mean xy, z were divided by w.
        sys.flags = ((~vte >> 10) & 1) | (((vte >> 8) & 1) << 1) | (((vte >> 9) & 1) << 2);
        for (uint32_t i = 0; i < 4; i++)
        {
            uint32_t f = (R(infos[i]) >> 16) & 0xF;
            sys.colorScale[i] = (f == 4 || f == 5) ? 1.0f / 32.0f : 1.0f;
            // Fixed 16-bit targets hold [-32,32] scaled to [-1,1]. A modulate blend (src ZERO, dest SRC_COLOR, or
            // src DST_COLOR, dest ZERO) multiplies the target by the source, so the source must stay unscaled:
            // the shadow pass multiplies a light-transmission channel that starts at 1 by texture colour.
            static const uint32_t blendRegs[] = { RB_BLENDCONTROL0, RB_BLENDCONTROL1, RB_BLENDCONTROL2, RB_BLENDCONTROL3 };
            uint32_t bc = R(blendRegs[i]), sb = bc & 0x1F, db = (bc >> 8) & 0x1F;
            if (sys.colorScale[i] != 1.0f && ((sb == 0 && db == 4) || (sb == 8 && db == 0)))
                sys.colorScale[i] = 1.0f;
            sys.colorMax[i] = (f == 3 || f == 12) ? 31.875f : 3.0e38f;
        }
        sys.paramGen = (R(SQ_PROGRAM_CNTL) >> 18) & 1 ? int32_t((R(SQ_CONTEXT_MISC) >> 8) & 0xFF) : -1;
        {
            uint32_t cc = R(RB_COLORCONTROL);
            sys.alphaTest[0] = cc & 0xF;
            sys.alphaTest[1] = R(RB_ALPHA_REF);
            static std::set<uint32_t> seen;
            if (seen.size() < 32 && seen.insert(cc & 0xFF).second)
                LOG("renderer: RB_COLORCONTROL %08X (alpha func %u, test %u, to mask %u), ref %g\n", cc, cc & 7,
                    (cc >> 3) & 1, (cc >> 4) & 1, F(RB_ALPHA_REF));
        }
        static const bool tiles = getenv("TRIALS_TILES") != nullptr;
        if (tiles && vs->hash == 0x190C9F17A26ADA11ull)
        {
            // Lighting tiles: outline each in a colour picked from its shader variant.
            uint32_t tl = R(PA_SC_WINDOW_SCISSOR_TL), br = R(PA_SC_WINDOW_SCISSOR_BR);
            sys.debugRect[0] = float(tl & 0x7FFF);
            sys.debugRect[1] = float((tl >> 16) & 0x7FFF);
            sys.debugRect[2] = float(br & 0x7FFF);
            sys.debugRect[3] = float((br >> 16) & 0x7FFF);
            uint32_t h = uint32_t(ps->hash >> 32);
            sys.debugTint[0] = float((h >> 24) & 0xFF) / 255.0f;
            sys.debugTint[1] = float((h >> 16) & 0xFF) / 255.0f;
            sys.debugTint[2] = float((h >> 8) & 0xFF) / 255.0f;
            sys.debugTint[3] = 1.0f;
        }
        sys.ndcScale[0] = sx * 2.0f / lw;
        sys.ndcOffset[0] = ox * 2.0f / lw - 1.0f;
        sys.ndcScale[1] = -sy * 2.0f / lh;
        sys.ndcOffset[1] = 1.0f - oy * 2.0f / lh;
        sys.ndcScale[2] = sz;
        if (exporting)
        {
            // The stream constant (eA before the index is added) has a fixed signature.
            const uint32_t* c = &g_regs[SHADER_CONSTANT_000_X];
            const ExportRegion* region = nullptr;
            for (uint32_t i = 0; i < 256 && !region; i++)
            {
                const uint32_t* k = c + i * 4;
                if ((k[0] >> 30) != 1 || k[1] != 0x4B000000u || (k[2] >> 20) != 0x4B0 || (k[3] >> 23) != 0x96) continue;
                uint32_t format = (k[2] >> 8) & 0x3F;
                uint32_t size = (format == 32 || format == 37) ? 8 : format == 38 ? 16 : 4;
                if (format != 6 && format != 31 && format != 32 && format != 36 && format != 37 && format != 38)
                {
                    char why[48];
                    snprintf(why, sizeof(why), "memory export format %u", format);
                    Skip(why);
                    return;
                }
                uint32_t base = (k[0] & 0x3FFFFFFF) * 4, elements = k[3] & 0x7FFFFF;
                region = ExportRegionFor(base, (std::min)(elements * size, 16u << 20));
                if (!region) { Skip("memory export buffer full"); return; }
            }
            if (!region) { Skip("memory export stream constant not found"); return; }
            if (g_capturing)
            {
                const uint32_t* k = c + 52 * 4;
                LOG("capture:   export base %08X size %u indexOffset %d c52 %08X %08X %08X %08X c255 %g %g\n",
                    region->base, region->size, int32_t(R(VGT_INDX_OFFSET)), k[0], k[1], k[2], k[3],
                    F(SHADER_CONSTANT_000_X + 255 * 4), F(SHADER_CONSTANT_000_X + 255 * 4 + 1));
            }
            sys.exportWindow[0] = region->base;
            sys.exportWindow[1] = region->offset;
            sys.exportWindow[2] = region->size;
        }
        if (rect == 2)
        {
            uint32_t size = R(PA_SU_POINT_SIZE), minmax = R(PA_SU_POINT_MINMAX);   // 12.4 radii
            sys.flags |= 8;
            sys.pointSize[0] = float(size >> 16) / 8.0f;
            sys.pointSize[1] = float(size & 0xFFFF) / 8.0f;
            sys.pointSize[2] = float(minmax & 0xFFFF) / 8.0f;
            sys.pointSize[3] = float(minmax >> 16) / 8.0f;
            sys.pointScale[0] = 1.0f / lw;
            sys.pointScale[1] = 1.0f / lh;
        }
        sys.ndcOffset[2] = oz;
        uint64_t sysConst = Upload(&sys, sizeof(sys));
        if (vsConst == ~0ull || psConst == ~0ull || fetchConst == ~0ull || boolConst == ~0ull || sysConst == ~0ull) return;

        // Textures and samplers.
        uint32_t texMask = vs->translation.textureMask | ps->translation.textureMask;
        static const bool exposureLog = getenv("TRIALS_EXPOSURE_LOG") != nullptr;
        if (exposureLog && ps->hash == 0xE58BF113CEA3EC5Aull)
        {
            const float* c = (const float*)&g_regs[SHADER_CONSTANT_000_X + 256 * 4];
            LOG("exposure: frame %llu c0 %g\n", (unsigned long long)g_frameNumber, c[0]);
        }
        if (LightLog() && vs->hash == 0x190C9F17A26ADA11ull)
        {
            char k[512];
            int n = snprintf(k, sizeof(k), "%08X", uint32_t(ps->hash >> 32));
            for (uint32_t i = 0; i < 16 && n < 480; i++)
                if ((texMask >> i) & 1)
                    n += snprintf(k + n, sizeof(k) - n, " %u:%08X", i, g_regs[SHADER_CONSTANT_FETCH_00_0 + i * 6 + 1] & 0xFFFFF000);
            g_lightLog[k]++;
        }
        if (g_capturing && !texMask)
        {
            const float* c = (const float*)&g_regs[SHADER_CONSTANT_000_X + 256 * 4];
            LOG("capture:   untextured ps c0 = %g %g %g %g\n", c[0], c[1], c[2], c[3]);
        }
        uint32_t samplerKeys[kTable] = {};
        if (g_viewsUsed + kSrvTable > kViewsPerFrame) { Skip("out of descriptors this frame"); return; }
        uint32_t tableIndex = g_slot * kViewsPerFrame + g_viewsUsed;
        g_viewsUsed += kSrvTable;
        for (uint32_t i = 0; i < kSrvTable; i++)
        {
            uint32_t cube = ((vs->translation.cubeMask | ps->translation.cubeMask) >> i) & 1;
            uint32_t volume = ((vs->translation.volumeMask | ps->translation.volumeMask) >> i) & 1;
            uint32_t view = ((texMask >> i) & 1) ? GetTexture(i, cube ? 3 : volume ? 2 : 1) : 0;
            if (g_capturing && ((texMask >> i) & 1))
            {
                const uint32_t* fc = &g_regs[SHADER_CONSTANT_FETCH_00_0 + i * 6];
                uint32_t a = Memory::VirtualToPhysical(fc[1] & 0xFFFFF000) & 0x1FFFF000;
                LOG("capture:   tex %u: %08X fmt %u %ux%u dim %u view %u%s fc %08X %08X %08X %08X %08X %08X\n", i, a,
                    fc[1] & 0x3F, (fc[2] & 0x1FFF) + 1, ((fc[2] >> 13) & 0x1FFF) + 1, (fc[5] >> 9) & 3, view,
                    g_resolved.count(a) ? " (resolved)" : "", fc[0], fc[1], fc[2], fc[3], fc[4], fc[5]);
                if ((texMask & ((1u << i) - 1)) == 0 && (vs->hash == 0x190C9F17A26ADA11ull || ps->hash == 0xC984E160ACFA5DFBull))
                {
                    const float* c = (const float*)&g_regs[SHADER_CONSTANT_000_X + 256 * 4];
                    for (uint32_t k : { 0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 10u, 11u, 12u, 13u, 14u, 15u, 16u, 17u, 18u, 19u,
                             20u, 21u, 22u, 23u, 24u, 251u, 252u, 253u, 254u, 255u })
                        LOG("capture:   ps c%u = %g %g %g %g\n", k, c[k * 4], c[k * 4 + 1], c[k * 4 + 2], c[k * 4 + 3]);
                }
            }
            if (!view) view = cube ? 1 : volume ? 2 : 0;
            // Fetch constants 16-31 share sampler registers with 0-15 (shader model 5.0 has 16).
            if (((texMask >> i) & 1) && !samplerKeys[i & 15]) samplerKeys[i & 15] = SamplerKey(i);
            auto dst = g_viewHeap->GetCPUDescriptorHandleForHeapStart();
            dst.ptr += size_t(tableIndex + i) * g_viewSize;
            g_device->CopyDescriptorsSimple(1, dst, CpuView(view), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
        auto srvTable = g_viewHeap->GetGPUDescriptorHandleForHeapStart();
        srvTable.ptr += uint64_t(tableIndex) * g_viewSize;

        // Pipeline.
        PipelineKey key{};
        key.vs = vs->hash;
        key.ps = ps->hash;
        key.topology = type;
        key.rect = rect;
        // Culling applies to triangles only (not rect lists, points or lines).
        if (type == D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE && !rect && !exporting)
        {
            uint32_t sc = R(PA_SU_SC_MODE_CNTL);
            if ((sc & 3) == 3) { Skip("both faces culled"); return; }
            key.cull = sc & 7;
        }
        key.exportOnly = exporting;
        key.targets = numTargets;
        static const uint32_t blends[] = { RB_BLENDCONTROL0, RB_BLENDCONTROL1, RB_BLENDCONTROL2, RB_BLENDCONTROL3 };
        for (uint32_t i = 0; i < numTargets; i++)
        {
            key.formats[i] = targets[i] ? uint32_t(targets[i]->format) : uint32_t(DXGI_FORMAT_R8G8B8A8_UNORM);
            key.blend[i] = R(blends[i]);
        }
        for (uint32_t i = 0; i < numTargets; i++)
            if (targets[i]) key.mask |= ((mask >> (4 * i)) & 0xF) << (4 * i);
        if (depth)
        {
            key.depth = 1;
            key.depthControl = depthControl;
            key.stencilMasks = R(RB_STENCILREFMASK) & 0xFFFF00;
        }
        ID3D12PipelineState* pso = GetPipeline(key, vs, ps);
        if (!pso) { Skip("pipeline creation failed"); return; }

        // Record.
        D3D12_CPU_DESCRIPTOR_HANDLE rtvs[4];
        for (uint32_t i = 0; i < numTargets; i++)
        {
            if (!targets[i]) { Skip("gap in render targets"); return; }
            SetState(*targets[i], D3D12_RESOURCE_STATE_RENDER_TARGET);
            rtvs[i] = targets[i]->rtv;
        }
        if (depth) SetState(*depth, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        g_list->OMSetRenderTargets(numTargets, rtvs, FALSE, depth ? &depth->rtv : nullptr);
        if (depth) g_list->OMSetStencilRef(R(RB_STENCILREFMASK) & 0xFF);
        D3D12_VIEWPORT vp{ 0, 0, w, h, 0, 1 };
        // Window scissor (guest pixels; scaled for MSAA surfaces kept as 1x).
        uint32_t tl = R(PA_SC_WINDOW_SCISSOR_TL), br = R(PA_SC_WINDOW_SCISSOR_BR);
        D3D12_RECT sc{ LONG((tl & 0x7FFF) * msx), LONG(((tl >> 16) & 0x7FFF) * msy),
            LONG((std::min)((br & 0x7FFF) * msx, tw)), LONG((std::min)(((br >> 16) & 0x7FFF) * msy, th)) };
        if (sc.right <= sc.left || sc.bottom <= sc.top) { if (g_capturing) LOG("capture:   empty scissor\n"); return; }
        g_list->RSSetViewports(1, &vp);
        g_list->RSSetScissorRects(1, &sc);
        float blendFactor[4] = { F(RB_BLEND_RED), F(RB_BLEND_GREEN), F(RB_BLEND_BLUE), F(RB_BLEND_ALPHA) };
        g_list->OMSetBlendFactor(blendFactor);
        g_list->SetPipelineState(pso);
        g_list->SetGraphicsRootConstantBufferView(0, g_uploadGpu + vsConst);
        g_list->SetGraphicsRootConstantBufferView(1, g_uploadGpu + psConst);
        g_list->SetGraphicsRootConstantBufferView(2, g_uploadGpu + fetchConst);
        g_list->SetGraphicsRootConstantBufferView(3, g_uploadGpu + boolConst);
        g_list->SetGraphicsRootConstantBufferView(4, g_uploadGpu + sysConst);
        auto memoryTable = g_viewHeap->GetGPUDescriptorHandleForHeapStart();
        memoryTable.ptr += uint64_t(kViewsPerFrame * kFrames) * g_viewSize;
        g_list->SetGraphicsRootDescriptorTable(5, memoryTable);
        g_list->SetGraphicsRootDescriptorTable(6, srvTable);
        g_list->SetGraphicsRootDescriptorTable(7, SamplerTable(samplerKeys));
        g_list->SetGraphicsRootUnorderedAccessView(8, g_export->GetGPUVirtualAddress());
        g_list->IASetPrimitiveTopology(topology);
        if (needIndices)
        {
            if (indices.empty()) return;
            uint64_t at = Upload(indices.data(), indices.size() * 4, 4);
            if (at == ~0ull) return;
            D3D12_INDEX_BUFFER_VIEW ib{ g_uploadGpu + at, UINT(indices.size() * 4), DXGI_FORMAT_R32_UINT };
            g_list->IASetIndexBuffer(&ib);
            g_list->DrawIndexedInstanced(UINT(indices.size()), 1, 0, 0, 0);
        }
        else
            g_list->DrawInstanced(count, 1, 0, 0);
        if (g_capturing) ProbeDraw(vs, ps, targets, numTargets, msx, msy);
        if (exporting)
        {
            D3D12_RESOURCE_BARRIER b{ D3D12_RESOURCE_BARRIER_TYPE_UAV };
            b.UAV.pResource = g_export.Get();
            g_list->ResourceBarrier(1, &b);
            if (g_capturing) CaptureExport(sys.exportWindow[0], sys.exportWindow[1], sys.exportWindow[2]);
        }
        g_stats.draws++;
    }
}

namespace Renderer
{
    void Draw(const uint32_t* regs, const Gpu::Shader* vs, const Gpu::Shader* ps, uint32_t initiator,
        uint32_t indexBase, uint32_t indexInfo)
    {
        if (!g_initDone) Init();
        if (g_disabled) return;
        g_regs = regs;
        ::Draw(vs, ps, initiator, indexBase, indexInfo);
    }

    void EndFrame()
    {
        if (g_disabled || !g_initDone) return;
        g_frameNumber++;
        if (g_open)
        {
            g_list->Close();
            ID3D12CommandList* lists[] = { g_list.Get() };
            g_queue->ExecuteCommandLists(1, lists);
            g_queue->Signal(g_fence.Get(), ++g_fenceValue);
            g_frameFence[g_slot] = g_fenceValue;
            g_slot = (g_slot + 1) % kFrames;
            g_open = false;
        }
        if (g_capturing)
        {
            WaitFence(g_fenceValue);
            WriteCaptures();
            g_capturing = false;
        }
        static bool f12 = false;
        bool down = Keymap::Down(Keymap::Capture, Window::KeyDown);
        if (down && !f12) g_capturing = true;
        f12 = down;
        uint64_t done = g_fence->GetCompletedValue();
        FinishWritebacks(done);
        if (LightLog())
        {
            std::string line;
            for (auto& [k, n] : g_lightLog) line += " [" + k + " x" + std::to_string(n) + "]";
            LOG("light: frame %llu%s\nlight: resolves%s\n", (unsigned long long)g_frameNumber, line.c_str(), g_resolveLog.c_str());
            g_lightLog.clear();
            g_resolveLog.clear();
        }
        std::erase_if(g_garbage, [&](auto& g) { return g.first <= done; });

        using clock = std::chrono::steady_clock;
        static auto last = clock::now();
        static uint64_t lastDraws = 0, lastFrames = 0;
        auto now = clock::now();
        if (now - last >= std::chrono::seconds(10))
        {
            double frames = double(g_frameNumber - lastFrames);
            LOG("renderer: %.1f draws per frame, %zu pipelines, %zu textures, %zu render targets, %llu draws skipped\n",
                frames ? (g_stats.draws - lastDraws) / frames : 0.0, g_pipelines.size(), g_textures.size(),
                g_targets.size(), (unsigned long long)g_stats.skipped);
            static std::map<std::string, uint64_t> lastSkips;
            for (auto& [why, count] : g_stats.skips)
                if (count != lastSkips[why])
                    LOG("renderer:   %8llu  %s\n", (unsigned long long)(count - lastSkips[why]), why.c_str());
            lastSkips = g_stats.skips;
            last = now;
            lastDraws = g_stats.draws;
            lastFrames = g_frameNumber;
        }
    }

    ID3D12Resource* ResolvedTexture(uint32_t physical, uint32_t& width, uint32_t& height)
    {
        std::lock_guard lock(g_resolvedLock);
        auto it = g_resolved.find(physical & 0x1FFFFFFF);
        if (it == g_resolved.end() || !it->second.resource) return nullptr;
        width = it->second.width;
        height = it->second.height;
        ID3D12Resource* r = it->second.resource.Get();
        r->AddRef();
        return r;
    }
}
