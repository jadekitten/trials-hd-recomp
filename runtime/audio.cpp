// Audio: the title's XAudio render driver client mixes 256-sample frames of 6-channel
// 48 kHz float audio and submits them with XAudioSubmitRenderDriverFrame. The frames are
// downmixed to stereo into a ring buffer that a WASAPI shared-mode stream plays. The client
// callback is paced by that buffer: it runs whenever less than kTargetFrames are queued, so
// the host audio clock drives the title's mixer (without an audio device it falls back to
// a 5.333 ms timer). XMA decoding is in xma.cpp.
#include "kernel.h"
#include <algorithm>
#include <audioclient.h>
#include <chrono>
#include <cmath>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <string>
#include "settings.h"
#include <mutex>
#include <vector>
#include <windows.h>

void XmaLogContexts();
void XmaPump();

namespace
{
    struct Client
    {
        uint32_t callback = 0, context = 0, contextCell = 0;   // callback gets r3 = &cell (cell holds context)
        std::atomic<bool> active{ false };
    };
    Client g_clients[8];
    std::atomic<uint64_t> g_framesSubmitted{ 0 };

    // Stereo mix ring, in samples (pairs of floats). The title registers several render
    // clients and the console sums their frames, so each client adds its frames into the ring
    // at its own write position; the render thread plays up to the slowest client's position
    // and clears what it played.
    constexpr uint32_t kFrameSamples = 256, kRingSamples = 1 << 14, kTargetFrames = 4;
    float g_ring[kRingSamples * 2];
    std::atomic<uint64_t> g_clientWritten[8];
    std::atomic<bool> g_clientLive[8];                  // has submitted, still registered
    std::atomic<uint64_t> g_read{ 0 }, g_underruns{ 0 };
    std::atomic<bool> g_outputActive{ false };
    std::atomic<float> g_peak{ 0.0f };   // since the last stats line
    FILE* g_dump = nullptr;              // TRIALS_AUDIO_DUMP: raw 48 kHz stereo float of the mix

    // Samples every live client has written and the device has not played yet.
    uint32_t Mixed()
    {
        uint64_t r = g_read.load(), w = ~0ull;
        for (int c = 0; c < 8; c++)
            if (g_clientLive[c]) w = std::min(w, g_clientWritten[c].load());
        return w == ~0ull || w < r ? 0 : uint32_t(w - r);
    }
    uint32_t Queued(int c) { return uint32_t(g_clientWritten[c].load() - g_read.load()); }

    // settings.ini audio_device: the first active output whose name contains it (any case).
    // Lists the device names in the log either way, so players can see what to type.
    IMMDevice* PickDevice(IMMDeviceEnumerator* en)
    {
        std::string want = Settings::Get("audio_device");
        for (char& c : want) c = char(tolower((unsigned char)c));
        IMMDeviceCollection* list = nullptr;
        IMMDevice* found = nullptr;
        if (FAILED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &list))) return nullptr;
        UINT count = 0;
        list->GetCount(&count);
        for (UINT i = 0; i < count; i++)
        {
            IMMDevice* d = nullptr;
            IPropertyStore* props = nullptr;
            if (FAILED(list->Item(i, &d))) continue;
            std::string name;
            if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, &props)))
            {
                PROPVARIANT v;
                PropVariantInit(&v);
                if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR)
                {
                    int n = WideCharToMultiByte(CP_UTF8, 0, v.pwszVal, -1, nullptr, 0, nullptr, nullptr);
                    name.resize(n > 0 ? n - 1 : 0);
                    WideCharToMultiByte(CP_UTF8, 0, v.pwszVal, -1, name.data(), n, nullptr, nullptr);
                }
                PropVariantClear(&v);
                props->Release();
            }
            LOG("audio: output device \"%s\"\n", name.c_str());
            std::string lower = name;
            for (char& c : lower) c = char(tolower((unsigned char)c));
            if (!found && !want.empty() && lower.find(want) != std::string::npos) found = d;
            else d->Release();
        }
        list->Release();
        if (!want.empty()) LOG(found ? "audio: using the device matching \"%s\"\n" : "audio: no device matches \"%s\"; using the default\n", want.c_str());
        return found;
    }

    void RenderThread()
    {
        SetThreadDescription(GetCurrentThread(), L"Audio output");
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        IMMDeviceEnumerator* en = nullptr;
        IMMDevice* dev = nullptr;
        IAudioClient* client = nullptr;
        IAudioRenderClient* render = nullptr;
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        WAVEFORMATEX fmt{};
        fmt.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
        fmt.nChannels = 2;
        fmt.nSamplesPerSec = 48000;
        fmt.wBitsPerSample = 32;
        fmt.nBlockAlign = 8;
        fmt.nAvgBytesPerSec = 48000 * 8;
        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
        if (SUCCEEDED(hr)) dev = PickDevice(en);
        if (SUCCEEDED(hr) && !dev) hr = en->GetDefaultAudioEndpoint(eRender, eConsole, &dev);
        if (SUCCEEDED(hr)) hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&client);
        // AUTOCONVERTPCM lets Windows resample and remap from 48 kHz stereo float to the mix format.
        if (SUCCEEDED(hr))
            hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                400000 /* 40 ms */, 0, &fmt, nullptr);
        if (SUCCEEDED(hr)) hr = client->SetEventHandle(ev);
        if (SUCCEEDED(hr)) hr = client->GetService(IID_PPV_ARGS(&render));
        UINT32 bufferFrames = 0;
        if (SUCCEEDED(hr)) hr = client->GetBufferSize(&bufferFrames);
        if (SUCCEEDED(hr)) hr = client->Start();
        if (FAILED(hr))
        {
            LOG("audio: no output device (%08lX); audio is discarded\n", (unsigned long)hr);
            return;
        }
        LOG("audio: WASAPI output, 48 kHz stereo, %u-sample buffer\n", bufferFrames);
        if (const char* d = getenv("TRIALS_AUDIO_DUMP")) g_dump = fopen(d, "wb");
        g_outputActive = true;
        auto stats = std::chrono::steady_clock::now();
        uint64_t lastSubs = 0, padSum = 0, padSamples = 0;
        for (;;)
        {
            if (std::chrono::steady_clock::now() - stats > std::chrono::seconds(10))
            {
                stats = std::chrono::steady_clock::now();
                // Latency from submit to speaker: what the clients have queued in the ring plus
                // what the device holds (padding, averaged since the last line) plus its own latency.
                REFERENCE_TIME lat = 0;
                client->GetStreamLatency(&lat);
                uint64_t subs = g_framesSubmitted.load();
                LOG("audio: %llu frames submitted (%.1f/s), %llu underruns, peak %.3f, latency ring %.1f + device %.1f + stream %.1f ms\n",
                    (unsigned long long)subs, (subs - lastSubs) / 10.0, (unsigned long long)g_underruns.load(), g_peak.exchange(0.0f),
                    Mixed() / 48.0, padSamples ? padSum / double(padSamples) / 48.0 : 0.0, lat / 10000.0);
                lastSubs = subs; padSum = 0; padSamples = 0;
                if (getenv("TRIALS_XMA_LOG")) XmaLogContexts();
            }
            WaitForSingleObject(ev, 100);
            UINT32 padding = 0;
            if (FAILED(client->GetCurrentPadding(&padding))) continue;
            padSum += padding; padSamples++;
            UINT32 n = bufferFrames - padding;
            if (!n) continue;
            BYTE* out = nullptr;
            if (FAILED(render->GetBuffer(n, &out))) continue;
            float* f = (float*)out;
            uint32_t have = std::min<uint32_t>(Mixed(), n);
            static const float volume = std::clamp(Settings::GetInt("volume", 100), 0, 100) / 100.0f;
            uint64_t r = g_read.load();
            for (uint32_t i = 0; i < have; i++)
            {
                uint32_t k = uint32_t((r + i) % kRingSamples);
                f[i * 2] = std::clamp(g_ring[k * 2] * volume, -1.0f, 1.0f);
                f[i * 2 + 1] = std::clamp(g_ring[k * 2 + 1] * volume, -1.0f, 1.0f);
                g_ring[k * 2] = g_ring[k * 2 + 1] = 0.0f;
            }
            if (g_dump && have) fwrite(f, 8, have, g_dump);
            g_read = r + have;
            if (have < n)
            {
                memset(f + have * 2, 0, (n - have) * 8);
                if (g_framesSubmitted) g_underruns++;
            }
            // mute = 1 (or TRIALS_MUTE=1): everything runs and dumps as usual, but the device plays silence.
            static const bool muted = Settings::GetBool("mute", false);
            render->ReleaseBuffer(n, muted ? AUDCLNT_BUFFERFLAGS_SILENT : 0);
        }
    }

    void ClientThread(int index)
    {
        SetThreadDescription(GetCurrentThread(), L"XAudio client");
        Kernel::AdoptHostThread(nullptr);
        PPCContext& ctx = *CurrentGuestContext();
        // Give the title time to finish setting up the client before the
        // first callback (the console's driver also starts asynchronously).
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        uint32_t c = g_clients[index].context;
        LOG("audio: client %d first callback, context %08X -> %08X\n", index, c, c ? Load32(c) : 0);
        auto next = std::chrono::steady_clock::now();
        while (g_clients[index].active)
        {
            if (g_outputActive)
            {
                // Keep kTargetFrames frames (about 21 ms) queued ahead of the device.
                while (g_clientLive[index] && Queued(index) >= kTargetFrames * kFrameSamples && g_clients[index].active)
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            else
            {
                next += std::chrono::microseconds(5333);   // 256 samples @ 48 kHz
                std::this_thread::sleep_until(next);
            }
            XmaPump();
            ctx.r3.u64 = g_clients[index].contextCell;
            GuestCall(ctx, g_clients[index].callback);
        }
    }
}

void AudioInit()
{
    static bool started = false;
    if (started || getenv("TRIALS_NO_AUDIO")) return;
    started = true;
    std::thread(RenderThread).detach();
}

GUEST_EXPORT(XAudioRegisterRenderDriverClient)
{
    uint32_t info = ARG(0), pDriver = ARG(1);
    for (int i = 0; i < 8; i++)
    {
        if (g_clients[i].active) continue;
        g_clients[i].callback = Load32(info);
        g_clients[i].context = Load32(info + 4);
        if (!g_clients[i].contextCell) g_clients[i].contextCell = Memory::AllocKernel(4, 4);
        Store32(g_clients[i].contextCell, g_clients[i].context);
        g_clients[i].active = true;
        Store32(pDriver, 0x41550000 | i);
        LOG("audio: client %d callback %08X\n", i, g_clients[i].callback);
        std::thread(ClientThread, i).detach();
        RETURN(STATUS_SUCCESS);
    }
    RETURN(STATUS_UNSUCCESSFUL);
}

GUEST_EXPORT(XAudioUnregisterRenderDriverClient)
{
    uint32_t i = ARG(0) & 0xFF;
    if (i < 8) { g_clients[i].active = false; g_clientLive[i] = false; }
    RETURN(STATUS_SUCCESS);
}

GUEST_EXPORT(XAudioSubmitRenderDriverFrame)
{
    // ARG(1): 6 channels of 256 big-endian float samples, one channel after another
    // (front left, front right, centre, LFE, surround left, surround right).
    g_framesSubmitted++;
    uint32_t c = ARG(0) & 0xFF, src = ARG(1);
    if (!g_outputActive || !src || c >= 8) RETURN(STATUS_SUCCESS);
    if (!g_clientLive[c])
    {
        g_clientWritten[c] = g_read.load();   // join the mix at the play position
        g_clientLive[c] = true;
    }
    if (Queued(c) + kFrameSamples > kRingSamples) RETURN(STATUS_SUCCESS);   // device stalled: drop
    uint64_t w = g_clientWritten[c].load();
    constexpr float kSide = 0.7071f;
    for (uint32_t i = 0; i < kFrameSamples; i++)
    {
        float ch[6];
        for (uint32_t c = 0; c < 6; c++) ch[c] = LoadF32(src + (c * kFrameSamples + i) * 4);
        float l = ch[0] + kSide * (ch[2] + ch[4]), r = ch[1] + kSide * (ch[2] + ch[5]);
        uint32_t k = uint32_t((w + i) % kRingSamples);
        float m = std::max(std::fabs(l), std::fabs(r));
        if (m > g_peak.load()) g_peak = m;
        g_ring[k * 2] += l;
        g_ring[k * 2 + 1] += r;
    }
    g_clientWritten[c] = w + kFrameSamples;
    RETURN(STATUS_SUCCESS);
}

GUEST_EXPORT(XAudioGetSpeakerConfig) { Store32(ARG(0), 0x00010001); RETURN(STATUS_SUCCESS); }
GUEST_EXPORT(XAudioGetVoiceCategoryVolume) { StoreF32(ARG(1), 1.0f); RETURN(STATUS_SUCCESS); }
