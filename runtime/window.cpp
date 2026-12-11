// The game window and presentation (D3D12).
//
// The window lives on its own thread, which pumps messages and presents. The CP thread calls
// Window::OnSwap when it reaches the swap packet VdSwap wrote; the window thread then copies
// the guest front buffer (detiled and byte-swapped on the CPU) into the swap chain's back
// buffer and presents. Nothing renders into the front buffer until the renderer resolves
// draws into it (Phase 3), so by default a debug pattern is shown instead (a colour that
// changes every few frames and a moving bar), which makes every presented frame visible.
//
// Keys: Alt+Enter or F11 toggles borderless fullscreen; F9 opens the achievement list (both
// hotkeys can be changed in userdata/keys.ini, see keymap.cpp).
// Closing the window ends the process. The overlay (overlay.cpp: achievement pop-ups and
// list) is blended over each frame after it is copied into the back buffer.
// Environment: TRIALS_HEADLESS=1 runs without a window, TRIALS_VSYNC=0 presents without
// waiting for the display's vblank, TRIALS_D3D_DEBUG=1 enables the D3D12 debug layer,
// TRIALS_FRONTBUFFER=1 shows the guest front buffer instead of the debug pattern.
#include "gpu.h"
#include "achievements.h"
#include "keymap.h"
#include "settings.h"
#include <d3dcompiler.h>
#include <chrono>
#include <thread>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <windows.h>

using Microsoft::WRL::ComPtr;

namespace
{
    constexpr uint32_t kBackBuffers = 2;
    constexpr DXGI_FORMAT kFormat = DXGI_FORMAT_R8G8B8A8_UNORM;

    // Latest swap, written by the CP thread.
    struct Frame { uint32_t address = 0, width = 0, height = 0, fetch0 = 0, fetch1 = 0, serial = 0; };
    std::mutex g_frameLock;
    Frame g_frame;
    HANDLE g_swapEvent = nullptr;

    std::atomic<bool> g_active{ false };
    std::atomic<uint8_t> g_keys[256];

    HWND g_hwnd = nullptr;
    bool g_fullscreen = false;
    WINDOWPLACEMENT g_windowedPlacement{ sizeof(WINDOWPLACEMENT) };

    // D3D12 state (window thread only).
    ComPtr<ID3D12Device> g_device;
    ComPtr<ID3D12CommandQueue> g_queue;
    ComPtr<ID3D12CommandAllocator> g_allocators[kBackBuffers];
    ComPtr<ID3D12GraphicsCommandList> g_list;
    ComPtr<IDXGIFactory4> g_factory;
    ComPtr<IDXGISwapChain3> g_swapChain;
    ComPtr<ID3D12Resource> g_backBuffers[kBackBuffers];
    ComPtr<ID3D12Resource> g_upload[kBackBuffers];
    uint8_t* g_uploadPtr[kBackBuffers] = {};
    ComPtr<ID3D12Fence> g_fence;
    HANDLE g_fenceEvent = nullptr;
    uint64_t g_fenceValue = 0, g_frameFence[kBackBuffers] = {};
    uint32_t g_width = 0, g_height = 0, g_rowPitch = 0;
    bool g_tearing = false, g_vsync = true, g_showFrontBuffer = false;

    uint32_t g_presented = 0;

    // Overlay blending: a full-screen triangle sampling the overlay texture (premultiplied
    // BGRA, the back buffer's size) blended with ONE / INV_SRC_ALPHA.
    ComPtr<ID3D12RootSignature> g_overlayRoot;
    ComPtr<ID3D12PipelineState> g_overlayPso;
    ComPtr<ID3D12DescriptorHeap> g_overlayRtvs, g_overlaySrv;
    ComPtr<ID3D12Resource> g_overlayTex, g_overlayUpload[kBackBuffers];
    uint32_t g_overlayW = 0, g_overlayH = 0, g_overlayPitch = 0;
    uint64_t g_overlayVersion = ~0ull;
    bool g_overlayFailed = false;

    void Check(HRESULT hr, const char* what)
    {
        if (FAILED(hr)) Fatal("window: %s failed (%08lX)", what, (unsigned long)hr);
    }

    // ------------------------------------------------------------------------------------
    // Xenos 2D tiling: 32x32-texel macro tiles made of micro tiles, as the GPU lays out
    // tiled textures and resolve targets. Returns a byte offset; `pitch` is in texels and
    // a multiple of 32.
    // ------------------------------------------------------------------------------------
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

    // Converts one Xenos texel (already in host byte order) to RGBA8.
    uint32_t ToRgba8(uint32_t v, uint32_t format)
    {
        if (format == 7)   // k_2_10_10_10: R in bits 0-9
        {
            uint32_t r = (v & 0x3FF) >> 2, g = ((v >> 10) & 0x3FF) >> 2, b = ((v >> 20) & 0x3FF) >> 2;
            return r | (g << 8) | (b << 16) | 0xFF000000u;
        }
        return v | 0xFF000000u;   // k_8_8_8_8: R in bits 0-7; alpha is not shown
    }

    uint32_t Swap(uint32_t v, uint32_t endian)
    {
        switch (endian)
        {
        case 1: return ((v & 0x00FF00FF) << 8) | ((v >> 8) & 0x00FF00FF);   // 8in16
        case 2: return _byteswap_ulong(v);                                   // 8in32
        case 3: return (v << 16) | (v >> 16);                                // 16in32
        default: return v;
        }
    }

    // Copies the guest front buffer into `dst` (row pitch g_rowPitch). Returns false when
    // the front buffer is blank (nothing has been resolved into it yet).
    bool CopyFrontBuffer(const Frame& f, uint8_t* dst)
    {
        uint32_t format = f.fetch1 & 0x3F, endian = (f.fetch1 >> 6) & 3;
        bool tiled = (f.fetch0 >> 31) != 0;
        uint32_t pitch = ((f.fetch0 >> 22) & 0x1FF) * 32;
        if (pitch < f.width) pitch = (f.width + 31) & ~31u;
        if (format != 6 && format != 7) return false;   // only 32-bit colour formats for now

        // D3D puts the front buffer's virtual address in the fetch constant (here in the
        // 0xE0000000 view, which is offset by 4 KiB from physical memory: E021F000 is the
        // resolve destination 0x00220000). Use it as is; a plain physical address maps 1:1
        // through the 0xA0000000 view.
        uint32_t va = f.address >= 0xA0000000u ? f.address : (0xA0000000u | f.address);
        const uint8_t* src = (const uint8_t*)GuestPtr(va);
        uint32_t any = 0;
        for (uint32_t y = 0; y < f.height && y < g_height; y++)
        {
            auto* out = (uint32_t*)(dst + size_t(y) * g_rowPitch);
            uint32_t rowBase = tiled ? TiledOffset2DOuter(y, pitch, 2) : y * pitch * 4;
            for (uint32_t x = 0; x < f.width && x < g_width; x++)
            {
                uint32_t offset = tiled ? TiledOffset2DInner(x, y, 2, rowBase) : rowBase + x * 4;
                uint32_t v;
                memcpy(&v, src + offset, 4);
                any |= v;
                out[x] = ToRgba8(Swap(v, endian), format);
            }
        }
        return any != 0;
    }

    // Debug pattern for frames without content: the colour changes every frame, a bar moves.
    void FillDebugPattern(uint8_t* dst, uint32_t serial)
    {
        static const uint32_t colours[] = { 0xFF402020, 0xFF204020, 0xFF202040, 0xFF404020, 0xFF204040, 0xFF402040 };
        uint32_t colour = colours[(serial / 4) % 6];
        uint32_t barX = (serial * 8) % (g_width ? g_width : 1), barW = 16;
        for (uint32_t y = 0; y < g_height; y++)
        {
            auto* out = (uint32_t*)(dst + size_t(y) * g_rowPitch);
            for (uint32_t x = 0; x < g_width; x++)
                out[x] = (x >= barX && x < barX + barW) ? 0xFFE0E0E0 : colour;
        }
    }

    // ------------------------------------------------------------------------------------
    // D3D12
    // ------------------------------------------------------------------------------------
    void WaitForFence(uint64_t value)
    {
        if (g_fence->GetCompletedValue() >= value) return;
        Check(g_fence->SetEventOnCompletion(value, g_fenceEvent), "SetEventOnCompletion");
        WaitForSingleObject(g_fenceEvent, INFINITE);
    }

    void WaitIdle()
    {
        if (!g_queue) return;
        Check(g_queue->Signal(g_fence.Get(), ++g_fenceValue), "Signal");
        WaitForFence(g_fenceValue);
    }

    // (Re)creates the back buffers and upload buffers for a front buffer of the given size.
    void CreateBuffers(uint32_t width, uint32_t height)
    {
        WaitIdle();
        for (auto& b : g_backBuffers) b.Reset();
        for (auto& u : g_upload) u.Reset();

        UINT flags = g_tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
        if (!g_swapChain)
        {
            DXGI_SWAP_CHAIN_DESC1 desc{};
            desc.Width = width;
            desc.Height = height;
            desc.Format = kFormat;
            desc.SampleDesc.Count = 1;
            desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            desc.BufferCount = kBackBuffers;
            desc.Scaling = DXGI_SCALING_STRETCH;           // the window may be any size
            desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
            desc.Flags = flags;
            ComPtr<IDXGISwapChain1> sc;
            Check(g_factory->CreateSwapChainForHwnd(g_queue.Get(), g_hwnd, &desc, nullptr, nullptr, &sc),
                "CreateSwapChainForHwnd");
            Check(sc.As(&g_swapChain), "IDXGISwapChain3");
            g_factory->MakeWindowAssociation(g_hwnd, DXGI_MWA_NO_ALT_ENTER);
        }
        else
            Check(g_swapChain->ResizeBuffers(kBackBuffers, width, height, kFormat, flags), "ResizeBuffers");

        g_width = width;
        g_height = height;
        g_rowPitch = (width * 4 + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);

        D3D12_HEAP_PROPERTIES heap{ D3D12_HEAP_TYPE_UPLOAD };
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = uint64_t(g_rowPitch) * height;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        for (uint32_t i = 0; i < kBackBuffers; i++)
        {
            Check(g_swapChain->GetBuffer(i, IID_PPV_ARGS(&g_backBuffers[i])), "GetBuffer");
            Check(g_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&g_upload[i])), "upload buffer");
            Check(g_upload[i]->Map(0, nullptr, (void**)&g_uploadPtr[i]), "Map");
        }
        LOG("window: swap chain %ux%u\n", width, height);
    }

    void InitD3D()
    {
        if (getenv("TRIALS_D3D_DEBUG"))
        {
            ComPtr<ID3D12Debug> debug;
            if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) debug->EnableDebugLayer();
        }
        Check(CreateDXGIFactory2(0, IID_PPV_ARGS(&g_factory)), "CreateDXGIFactory2");
        Check(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&g_device)), "D3D12CreateDevice");

        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        Check(g_device->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_queue)), "CreateCommandQueue");
        for (auto& a : g_allocators)
            Check(g_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)), "allocator");
        Check(g_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_allocators[0].Get(), nullptr,
            IID_PPV_ARGS(&g_list)), "CreateCommandList");
        g_list->Close();
        Check(g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence)), "CreateFence");
        g_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

        ComPtr<IDXGIFactory5> f5;
        BOOL tearing = FALSE;
        if (SUCCEEDED(g_factory.As(&f5)))
            f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing));
        g_tearing = tearing != FALSE;
        g_vsync = Settings::GetBool("vsync", g_vsync);
        if (const char* v = getenv("TRIALS_FRONTBUFFER")) g_showFrontBuffer = atoi(v) != 0;

        ComPtr<IDXGIAdapter1> adapter;
        ComPtr<IDXGIFactory4> f4 = g_factory;
        LUID luid = g_device->GetAdapterLuid();
        if (SUCCEEDED(f4->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter))))
        {
            DXGI_ADAPTER_DESC1 ad;
            adapter->GetDesc1(&ad);
            LOG("window: D3D12 on %ls, vsync %s\n", ad.Description, g_vsync ? "on" : "off");
        }
        CreateBuffers(1280, 720);
    }

    void Transition(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
    {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = r;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = from;
        b.Transition.StateAfter = to;
        g_list->ResourceBarrier(1, &b);
    }

    bool CreateOverlayPipeline()
    {
        static const char* kVs =
            "float4 main(uint id : SV_VertexID) : SV_Position {\n"
            "  float2 uv = float2((id << 1) & 2, id & 2);\n"
            "  return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1); }\n";
        static const char* kPs =
            "Texture2D t : register(t0);\n"
            "cbuffer c : register(b0) { float opacity; };\n"
            "float4 main(float4 pos : SV_Position) : SV_Target { return t.Load(int3(pos.xy, 0)) * opacity; }\n";
        ComPtr<ID3DBlob> vs, ps, err;
        if (FAILED(D3DCompile(kVs, strlen(kVs), "overlay_vs", nullptr, nullptr, "main", "vs_5_0", 0, 0, &vs, &err)) ||
            FAILED(D3DCompile(kPs, strlen(kPs), "overlay_ps", nullptr, nullptr, "main", "ps_5_0", 0, 0, &ps, &err)))
        {
            LOG("window: overlay shader: %s\n", err ? (const char*)err->GetBufferPointer() : "?");
            return false;
        }
        D3D12_DESCRIPTOR_RANGE range{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[0].DescriptorTable = { 1, &range };
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[1].Constants = { 0, 0, 1 };
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC rd{ 2, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
        ComPtr<ID3DBlob> sig;
        if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) ||
            FAILED(g_device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&g_overlayRoot))))
            return false;

        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = g_overlayRoot.Get();
        pd.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
        pd.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
        auto& b = pd.BlendState.RenderTarget[0];
        b.BlendEnable = TRUE;
        b.SrcBlend = D3D12_BLEND_ONE; b.DestBlend = D3D12_BLEND_INV_SRC_ALPHA; b.BlendOp = D3D12_BLEND_OP_ADD;
        b.SrcBlendAlpha = D3D12_BLEND_ONE; b.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA; b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pd.SampleMask = UINT_MAX;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.RasterizerState.DepthClipEnable = TRUE;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1;
        pd.RTVFormats[0] = kFormat;
        pd.SampleDesc.Count = 1;
        if (FAILED(g_device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&g_overlayPso)))) return false;

        D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kBackBuffers };
        if (FAILED(g_device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_overlayRtvs)))) return false;
        hd = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE };
        if (FAILED(g_device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_overlaySrv)))) return false;
        return true;
    }

    // Blends the overlay over back buffer `i` (in COPY_DEST state; left in RENDER_TARGET).
    bool DrawOverlay(uint32_t i, const Overlay::Image& img)
    {
        if (!g_overlayPso && !CreateOverlayPipeline())
        {
            g_overlayFailed = true;
            LOG("window: overlay disabled (pipeline creation failed)\n");
            return false;
        }
        bool fresh = false;
        if (!g_overlayTex || g_overlayW != img.width || g_overlayH != img.height)
        {
            WaitIdle();
            g_overlayW = img.width;
            g_overlayH = img.height;
            g_overlayPitch = (img.width * 4 + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
            D3D12_HEAP_PROPERTIES heap{ D3D12_HEAP_TYPE_DEFAULT };
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            desc.Width = img.width;
            desc.Height = img.height;
            desc.DepthOrArraySize = 1;
            desc.MipLevels = 1;
            desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            desc.SampleDesc.Count = 1;
            Check(g_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&g_overlayTex)), "overlay texture");
            g_device->CreateShaderResourceView(g_overlayTex.Get(), nullptr, g_overlaySrv->GetCPUDescriptorHandleForHeapStart());
            D3D12_HEAP_PROPERTIES up{ D3D12_HEAP_TYPE_UPLOAD };
            desc = {};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Width = uint64_t(g_overlayPitch) * img.height;
            desc.Height = 1;
            desc.DepthOrArraySize = 1;
            desc.MipLevels = 1;
            desc.SampleDesc.Count = 1;
            desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            for (auto& u : g_overlayUpload)
                Check(g_device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &desc,
                    D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&u)), "overlay upload");
            fresh = true;
        }
        if (fresh || img.version != g_overlayVersion)
        {
            g_overlayVersion = img.version;
            uint8_t* dst = nullptr;
            Check(g_overlayUpload[i]->Map(0, nullptr, (void**)&dst), "overlay Map");
            for (uint32_t y = 0; y < img.height; y++)
                memcpy(dst + size_t(y) * g_overlayPitch, img.pixels + size_t(y) * img.width, img.width * 4);
            g_overlayUpload[i]->Unmap(0, nullptr);
            Transition(g_overlayTex.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            D3D12_TEXTURE_COPY_LOCATION dst2{ g_overlayTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
            D3D12_TEXTURE_COPY_LOCATION src{ g_overlayUpload[i].Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
            src.PlacedFootprint.Footprint = { DXGI_FORMAT_B8G8R8A8_UNORM, img.width, img.height, 1, g_overlayPitch };
            g_list->CopyTextureRegion(&dst2, 0, 0, 0, &src, nullptr);
            Transition(g_overlayTex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        }

        ID3D12Resource* bb = g_backBuffers[i].Get();
        Transition(bb, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = g_overlayRtvs->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += i * g_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        g_device->CreateRenderTargetView(bb, nullptr, rtv);
        g_list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        D3D12_VIEWPORT vp{ 0, 0, float(g_width), float(g_height), 0, 1 };
        D3D12_RECT sc{ 0, 0, LONG(g_width), LONG(g_height) };
        g_list->RSSetViewports(1, &vp);
        g_list->RSSetScissorRects(1, &sc);
        g_list->SetPipelineState(g_overlayPso.Get());
        g_list->SetGraphicsRootSignature(g_overlayRoot.Get());
        ID3D12DescriptorHeap* heaps[] = { g_overlaySrv.Get() };
        g_list->SetDescriptorHeaps(1, heaps);
        g_list->SetGraphicsRootDescriptorTable(0, g_overlaySrv->GetGPUDescriptorHandleForHeapStart());
        float opacity = img.opacity;
        g_list->SetGraphicsRoot32BitConstants(1, 1, &opacity, 0);
        g_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        g_list->DrawInstanced(3, 1, 0, 0);
        return true;
    }

    void Present(const Frame& f)
    {
        if (f.width && f.height && (f.width != g_width || f.height != g_height) && f.width <= 8192 && f.height <= 8192)
            CreateBuffers(f.width, f.height);

        uint32_t i = g_swapChain->GetCurrentBackBufferIndex();
        WaitForFence(g_frameFence[i]);

        // The renderer's resolve into the front buffer, if there is one; otherwise the guest
        // memory copy (TRIALS_FRONTBUFFER=1) or the debug pattern.
        uint32_t rw = 0, rh = 0;
        ComPtr<ID3D12Resource> resolved;
        resolved.Attach(Renderer::ResolvedTexture(Memory::VirtualToPhysical(f.address), rw, rh));
        if (!resolved && (!g_showFrontBuffer || !CopyFrontBuffer(f, g_uploadPtr[i])))
            FillDebugPattern(g_uploadPtr[i], f.serial);

        Check(g_allocators[i]->Reset(), "allocator Reset");
        Check(g_list->Reset(g_allocators[i].Get(), nullptr), "list Reset");
        ID3D12Resource* bb = g_backBuffers[i].Get();
        Transition(bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION dst{ bb, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
        dst.SubresourceIndex = 0;
        if (resolved)
        {
            D3D12_TEXTURE_COPY_LOCATION src{ resolved.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
            src.SubresourceIndex = 0;
            D3D12_BOX box{ 0, 0, 0, (std::min)(rw, g_width), (std::min)(rh, g_height), 1 };
            g_list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
        }
        else
        {
            D3D12_TEXTURE_COPY_LOCATION src{ g_upload[i].Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
            src.PlacedFootprint.Footprint = { kFormat, g_width, g_height, 1, g_rowPitch };
            g_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
        Overlay::Image overlay;
        if (!g_overlayFailed && Overlay::Update(g_width, g_height, overlay) && DrawOverlay(i, overlay))
            Transition(bb, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
        else
            Transition(bb, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
        Check(g_list->Close(), "list Close");
        ID3D12CommandList* lists[] = { g_list.Get() };
        g_queue->ExecuteCommandLists(1, lists);

        UINT interval = g_vsync ? 1 : 0;
        UINT flags = (!g_vsync && g_tearing && !g_fullscreen) ? DXGI_PRESENT_ALLOW_TEARING : 0;
        HRESULT hr = g_swapChain->Present(interval, flags);
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
            Fatal("window: D3D12 device lost (%08lX)", (unsigned long)g_device->GetDeviceRemovedReason());
        Check(g_queue->Signal(g_fence.Get(), ++g_fenceValue), "Signal");
        g_frameFence[i] = g_fenceValue;

        if (++g_presented == 1)
            LOG("window: first present: front buffer %08X %ux%u, format %u, endian %u, %s, pitch %u\n", f.address,
                f.width, f.height, f.fetch1 & 0x3F, (f.fetch1 >> 6) & 3, (f.fetch0 >> 31) ? "tiled" : "linear",
                ((f.fetch0 >> 22) & 0x1FF) * 32);
    }

    // ------------------------------------------------------------------------------------
    // Window
    // ------------------------------------------------------------------------------------
    void ToggleFullscreen()
    {
        g_fullscreen = !g_fullscreen;
        if (g_fullscreen)
        {
            GetWindowPlacement(g_hwnd, &g_windowedPlacement);
            MONITORINFO mi{ sizeof(mi) };
            GetMonitorInfoW(MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTONEAREST), &mi);
            SetWindowLongW(g_hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
            SetWindowPos(g_hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
        }
        else
        {
            SetWindowLongW(g_hwnd, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
            SetWindowPlacement(g_hwnd, &g_windowedPlacement);
            SetWindowPos(g_hwnd, nullptr, 0, 0, 0, 0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        }
    }

    void Shutdown()
    {
        LOG("window: closed after %u presented frames, exiting\n", g_presented);
        g_active = false;
        WaitIdle();
        if (g_fullscreen) ToggleFullscreen();
        fflush(nullptr);
        // The title has no exit path of its own (XBLA titles leave through the dashboard), so
        // closing the window ends the process, as XamLoaderTerminateTitle does.
        ExitProcess(0);
    }

    LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
    {
        switch (msg)
        {
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
            if (wp == VK_RETURN && (lp & (1 << 29)))   // Alt+Enter
            {
                if (!(lp & (1 << 30))) ToggleFullscreen();   // ignore auto-repeat
                return 0;
            }
            // Hotkeys from userdata/keys.ini (F11 fullscreen, F9 achievements by default); the
            // key is still recorded, so it can also be bound to a game action.
            if (!(lp & (1 << 30)) && wp < 256)
            {
                if (Keymap::Is(Keymap::Fullscreen, int(wp))) ToggleFullscreen();
                if (Keymap::Is(Keymap::Achievements, int(wp))) Overlay::ToggleAchievements();
            }
            if (wp < 256) g_keys[wp] = 1;
            if (msg == WM_SYSKEYDOWN && wp == VK_F4) break;  // Alt+F4 closes
            return 0;
        case WM_KEYUP:
        case WM_SYSKEYUP:
            if (wp < 256) g_keys[wp] = 0;
            return 0;
        case WM_KILLFOCUS:
            for (auto& k : g_keys) k = 0;
            return 0;
        case WM_SYSCHAR:
            return 0;   // no menu beep for Alt+key
        case WM_CLOSE:
            Shutdown();
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    void CreateGameWindow()
    {
        WNDCLASSEXW wc{ sizeof(wc) };
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = WndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
        wc.hIcon = LoadIconW(nullptr, MAKEINTRESOURCEW(32512));
        wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
        wc.lpszClassName = L"TrialsHD";
        RegisterClassExW(&wc);

        RECT r{ 0, 0, Settings::GetInt("window_width", 1280), Settings::GetInt("window_height", 720) };
        if (r.right < 320 || r.bottom < 180) r = { 0, 0, 1280, 720 };
        AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
        g_hwnd = CreateWindowExW(0, wc.lpszClassName, L"Trials HD", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
            r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
        if (!g_hwnd) Fatal("window: CreateWindowEx failed (%lu)", GetLastError());
    }

    void WindowThread(HANDLE ready)
    {
        SetThreadDescription(GetCurrentThread(), L"Window");
        CreateGameWindow();
        InitD3D();
        ShowWindow(g_hwnd, SW_SHOWDEFAULT);
        if (Settings::GetBool("fullscreen", false)) ToggleFullscreen();
        g_active = true;
        SetEvent(ready);

        uint32_t lastSerial = 0, titleSerial = 0;
        auto titleTime = std::chrono::steady_clock::now();
        for (;;)
        {
            MsgWaitForMultipleObjects(1, &g_swapEvent, FALSE, 100, QS_ALLINPUT);
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
            {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }

            Frame f;
            {
                std::lock_guard lock(g_frameLock);
                f = g_frame;
            }
            if (f.serial != lastSerial)
            {
                lastSerial = f.serial;
                Present(f);
            }

            auto now = std::chrono::steady_clock::now();
            double secs = std::chrono::duration<double>(now - titleTime).count();
            if (secs >= 1.0)
            {
                wchar_t title[96];
                swprintf(title, 96, L"Trials HD - %.1f fps", (f.serial - titleSerial) / secs);
                SetWindowTextW(g_hwnd, title);
                titleSerial = f.serial;
                titleTime = now;
            }
        }
    }
}

namespace Window
{
    void Start()
    {
        if (const char* h = getenv("TRIALS_HEADLESS"); h && atoi(h))
        {
            LOG("window: headless\n");
            return;
        }
        g_swapEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        std::thread(WindowThread, ready).detach();
        WaitForSingleObject(ready, INFINITE);
        CloseHandle(ready);
    }

    bool Active() { return g_active; }

    ID3D12Device* Device() { return g_device.Get(); }

    ID3D12CommandQueue* Queue() { return g_queue.Get(); }

    bool KeyDown(int vk) { return vk >= 0 && vk < 256 && g_keys[vk]; }

    void OnSwap(uint32_t address, uint32_t width, uint32_t height, uint32_t fetch0, uint32_t fetch1)
    {
        if (!g_swapEvent) return;
        {
            std::lock_guard lock(g_frameLock);
            g_frame = { address, width, height, fetch0, fetch1, g_frame.serial + 1 };
        }
        SetEvent(g_swapEvent);
    }
}
