// XMA audio decoder emulation.
//
// The console's decoder works on an array of 320 contexts of 64 bytes whose physical base is in
// the decoder register at 0x7FEA1800 (read little-endian). The title numbers each context
// (physical address - base) / 64 and uses the number to index its own 320-entry voice table, so
// contexts must come from that one array (a context outside it gave a wild index whose table
// write corrupted memory and crashed track loads).
//
// The title commands contexts with one bit per context, written byte-reversed to three register
// banks of ten dwords each: 0x7FEA1940 starts (kicks) a context, 0x7FEA1A40 stops (locks) it and
// 0x7FEA1A80 resets (clears) it. Those are commands, not memory, so the register page is guarded
// and every access is single-stepped: a write to a command register is handled at once.
//
// Context layout (big-endian dwords; bit 0 is the least significant bit of the value):
//   0: input buffer 0 packet count [0,12), loop count [12,20), buffer 0 valid [20], buffer 1 valid
//      [21], output buffer block count [22,27), output write offset in blocks [27,32)
//   1: input buffer 1 packet count [0,12), sample rate [27,29) (24/32/44.1/48 kHz), stereo [29],
//      output buffer valid [31]
//   2: input read offset in bits [0,26)       3: loop start in bits [0,26)
//   4: loop end in bits [0,26), current input buffer [31]
//   5, 6: input buffer 0 and 1 (physical)      7: output buffer      8: work buffer
//   9: output read offset in blocks [0,5)
// Input buffers hold 2048-byte XMA2 packets, decoded with FFmpeg's xma2 decoder. Output is a ring
// of 256-byte blocks of 16-bit big-endian PCM (interleaved when stereo).
#include "kernel.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <thread>
#include <vector>
#include <windows.h>

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/mem.h>
}

namespace
{
    constexpr uint32_t kContexts = 320, kContextSize = 64;
    constexpr uint32_t kRegisterPage = 0x7FEA1000, kBaseRegister = 0x7FEA1800;
    constexpr uint32_t kKick = 0x7FEA1940, kLock = 0x7FEA1A40, kClear = 0x7FEA1A80, kBankDwords = 10;
    constexpr uint32_t kPacketBytes = 2048, kPacketBits = kPacketBytes * 8, kBlockBytes = 256;

    struct Context
    {
        bool enabled = false;
        AVCodecContext* dec = nullptr;
        int channels = 0;
        std::vector<int16_t> pending;   // decoded, interleaved, not yet in the output ring
        size_t pendingPos = 0;
        // Loops are played from decoded PCM: decoding runs straight through to the loop end
        // (sample-accurate, from the frame table of the input buffer) while the loop region is
        // kept in `cache`, which then repeats until the loop count runs out.
        uint64_t produced = 0;          // per-channel samples decoded since the reset
        uint64_t bufferBase = 0;        // `produced` when packet 0 of the current buffer was fed
        bool loopReady = false, inLoop = false;
        uint64_t loopStart = 0, loopEnd = 0;   // in `produced` samples
        std::vector<int16_t> cache, tail;      // loop region; decoded samples past the loop end
        uint32_t seen[5] = {};                 // TRIALS_XMA_LOG: dwords 0-4 as the last Step left them
        uint32_t lastRead = 0;                 // TRIALS_XMA_RATE: output ring read block last seen
        uint64_t consumed = 0;                 // blocks the title has read since the last report
        uint32_t minUsed = 99, blocksSeen = 0; // fullest/emptiest the ring was found at a wake
    };

    std::mutex g_lock;                 // contexts, decoder state, free list
    uint32_t g_pool = 0;
    std::vector<uint32_t> g_free;
    Context g_ctx[kContexts];
    const AVCodec* g_codec = nullptr;
    AVPacket* g_packet = nullptr;
    AVFrame* g_frame = nullptr;
    std::atomic<uint64_t> g_packetsDecoded{ 0 }, g_decodeErrors{ 0 }, g_starved{ 0 }, g_wakes{ 0 };
    uint32_t g_starvedCtx[320];   // per context, for TRIALS_XMA_LOG

    uint32_t Addr(uint32_t i) { return g_pool + i * kContextSize; }
    uint32_t Dw(uint32_t i, int k) { return Load32(Addr(i) + k * 4); }

    // Atomically replace the bits of `mask` in context dword k (the title updates other bits of
    // the same dwords concurrently).
    void SetBits(uint32_t i, int k, uint32_t mask, uint32_t value)
    {
        volatile LONG* p = (volatile LONG*)GuestPtr<uint32_t>(Addr(i) + k * 4);
        for (;;)
        {
            LONG raw = *p;
            uint32_t v = __builtin_bswap32(uint32_t(raw));
            uint32_t nv = (v & ~mask) | (value & mask);
            if (InterlockedCompareExchange(p, LONG(__builtin_bswap32(nv)), raw) == raw) return;
        }
    }

    void Reset(Context& c)
    {
        if (c.dec) avcodec_flush_buffers(c.dec);
        c.pending.clear();
        c.pendingPos = 0;
        c.produced = c.bufferBase = 0;
        c.loopReady = c.inLoop = false;
        c.cache.clear();
        c.tail.clear();
    }

    // Bit offsets of the frames of an input buffer of `packets` packets. Each packet has a
    // 32-bit header whose bits [11,26) give the offset of the first frame that starts in it
    // (after the header); each frame begins with its 15-bit length in bits, and frames run on
    // across packet headers. A length of 0x7FFF is padding to the end of the packet.
    std::vector<uint32_t> FrameTable(uint32_t buffer, uint32_t packets)
    {
        std::vector<uint32_t> frames;
        const uint8_t* b = GuestPtr<uint8_t>(buffer);
        constexpr uint32_t kPayload = kPacketBits - 32;
        auto absBit = [&](uint64_t p) { return uint32_t((p / kPayload) * kPacketBits + 32 + p % kPayload); };
        auto bit = [&](uint64_t p) { uint32_t a = absBit(p); return (b[a >> 3] >> (7 - (a & 7))) & 1; };
        uint32_t h = (b[0] << 24) | (b[1] << 16) | (b[2] << 8) | b[3];
        uint64_t p = (h >> 11) & 0x7FFF, end = uint64_t(packets) * kPayload;
        while (p + 15 <= end && frames.size() < 100000)
        {
            uint32_t len = 0;
            for (int k = 0; k < 15; k++) len = (len << 1) | bit(p + k);
            if (len == 0x7FFF)
            {
                // Padding to the end of the packet: resume at the next packet's first frame.
                uint64_t pkt = p / kPayload + 1;
                if (pkt >= packets) break;
                const uint8_t* q = b + pkt * kPacketBytes;
                uint32_t off = (((q[0] << 24) | (q[1] << 16) | (q[2] << 8) | q[3]) >> 11) & 0x7FFF;
                p = pkt * kPayload + off;
                continue;
            }
            if (len < 15) break;
            frames.push_back(absBit(p));
            p += len;
        }
        return frames;
    }

    // Converts the loop points of the current buffer to sample positions. Loop start and end
    // are bit offsets of frames; the loop plays from subframe `skip` of the start frame through
    // subframe `end` of the end frame (a frame is 4 subframes of 128 samples). The decoder emits
    // its first frame one frame late, which the -512 accounts for.
    void SetupLoop(uint32_t i, Context& c, uint32_t buffer, uint32_t packets)
    {
        c.loopReady = false;
        uint32_t d0 = Dw(i, 0), d1 = Dw(i, 1), d3 = Dw(i, 3), d4 = Dw(i, 4);
        uint32_t loopCount = (d0 >> 12) & 0xFF, startBit = d3 & 0x3FFFFFF, endBit = d4 & 0x3FFFFFF;
        if (!loopCount || !endBit) return;
        std::vector<uint32_t> frames = FrameTable(buffer, packets);
        auto index = [&](uint32_t bitOffset) -> int {
            for (size_t f = 0; f < frames.size(); f++)
                if (frames[f] >= bitOffset) return frames[f] == bitOffset || f == 0 ? int(f) : -1;
            return -1;
        };
        int fs = index(startBit), fe = index(endBit);
        uint32_t sfEnd = (d1 >> 12) & 3, sfSkip = (d1 >> 14) & 7;
        if (getenv("TRIALS_XMA_LOG"))
            LOG("xma %u: loop bits %u-%u, %zu frames, frame %d-%d, subframes %u/%u, count %u\n", i, startBit, endBit,
                frames.size(), fs, fe, sfSkip, sfEnd, loopCount);
        if (fs < 0 || fe < 0 || fe < fs) return;
        int64_t start = int64_t(fs) * 512 + sfSkip * 128 - 512, end = int64_t(fe) * 512 + (sfEnd + 1) * 128 - 512;
        start = std::max<int64_t>(start, 0);
        if (end <= start) return;
        c.loopStart = c.bufferBase + uint64_t(start);
        c.loopEnd = c.bufferBase + uint64_t(end);
        c.cache.clear();
        c.tail.clear();
        c.loopReady = true;
    }

    bool OpenDecoder(Context& c, int channels, int rate)
    {
        if (c.dec && c.channels == channels) return true;
        if (c.dec) avcodec_free_context(&c.dec);
        c.dec = avcodec_alloc_context3(g_codec);
        av_channel_layout_default(&c.dec->ch_layout, channels);
        c.dec->sample_rate = rate;
        c.dec->block_align = kPacketBytes;
        // XMA2WAVEFORMATEX extension: one stream with all channels.
        uint8_t extra[34] = {};
        extra[0] = 1;                                   // NumStreams (little-endian word)
        uint32_t mask = channels == 2 ? 3 : 4;          // front left+right, or front centre
        memcpy(extra + 2, &mask, 4);
        extra[31] = 4;                                  // EncoderVersion
        extra[32] = 1;                                  // BlockCount
        c.dec->extradata = (uint8_t*)av_mallocz(sizeof(extra) + AV_INPUT_BUFFER_PADDING_SIZE);
        memcpy(c.dec->extradata, extra, sizeof(extra));
        c.dec->extradata_size = sizeof(extra);
        if (avcodec_open2(c.dec, g_codec, nullptr) < 0)
        {
            avcodec_free_context(&c.dec);
            return false;
        }
        c.channels = channels;
        c.pending.clear();
        c.pendingPos = 0;
        return true;
    }

    // Moves everything the decoder has finished into `pending`, splitting off the loop region
    // into `cache` and anything past the loop end into `tail`.
    void Receive(Context& c)
    {
        while (avcodec_receive_frame(c.dec, g_frame) >= 0)
        {
            int n = g_frame->nb_samples, ch = std::min(c.channels, g_frame->ch_layout.nb_channels);
            for (int s = 0; s < n; s++, c.produced++)
            {
                bool past = c.loopReady && c.produced >= c.loopEnd;
                bool inRegion = c.loopReady && !past && c.produced >= c.loopStart;
                for (int k = 0; k < c.channels; k++)
                {
                    float v = ((const float*)g_frame->data[std::min(k, ch - 1)])[s];
                    int16_t q = int16_t(std::clamp(v, -1.0f, 1.0f) * 32767.0f);
                    (past ? c.tail : c.pending).push_back(q);
                    if (inRegion) c.cache.push_back(q);
                }
            }
        }
    }

    void EnterLoop(uint32_t i, Context& c)
    {
        if (c.cache.empty()) { c.loopReady = false; return; }
        c.inLoop = true;
        if (getenv("TRIALS_XMA_LOG"))
        {
            // Seam check: the step from the loop's last sample to its first, against the average
            // step inside the loop.
            size_t n = c.cache.size(), C = c.channels;
            double avg = 0;
            for (size_t k = C; k < n; k++) avg += std::abs(c.cache[k] - c.cache[k - C]);
            avg /= double(n);
            LOG("xma %u: loop of %zu samples, tail %zu, seam step %d (average %.0f)\n", i, n / C, c.tail.size() / C,
                std::abs(c.cache[0] - c.cache[n - C]), avg);
        }
    }

    // Queues one more pass of the loop, or leaves the loop when its count has run out (the
    // title can also end it early by clearing the count).
    void LoopPass(uint32_t i, Context& c)
    {
        uint32_t loopCount = (Dw(i, 0) >> 12) & 0xFF;
        if (loopCount)
        {
            c.pending.insert(c.pending.end(), c.cache.begin(), c.cache.end());
            if (loopCount != 255) SetBits(i, 0, 0xFFu << 12, (loopCount - 1) << 12);
            return;
        }
        c.inLoop = c.loopReady = false;
        c.pending.insert(c.pending.end(), c.tail.begin(), c.tail.end());
        c.tail.clear();
        c.cache.clear();
    }

    // Feeds the next input packet of context i to its decoder. False when no input is ready.
    bool FeedPacket(uint32_t i, Context& c)
    {
        if (c.inLoop)
        {
            LoopPass(i, c);
            return true;
        }
        for (int tries = 0; tries < 2; tries++)
        {
            uint32_t d0 = Dw(i, 0), d1 = Dw(i, 1), d2 = Dw(i, 2), d3 = Dw(i, 3), d4 = Dw(i, 4);
            uint32_t cur = d4 >> 31;
            bool valid[2] = { ((d0 >> 20) & 1) != 0, ((d0 >> 21) & 1) != 0 };
            uint32_t count[2] = { d0 & 0xFFF, d1 & 0xFFF };
            if (!valid[cur])
            {
                if (!valid[cur ^ 1]) return false;      // starved: the title has not queued more
                cur ^= 1;
                SetBits(i, 4, 1u << 31, cur << 31);
                SetBits(i, 2, 0x3FFFFFF, 32);
                continue;
            }
            uint32_t packet = (d2 & 0x3FFFFFF) / kPacketBits;
            if (packet >= count[cur])
            {
                if (c.loopReady)
                {
                    // The loop ends in the buffer's last frames, which FFmpeg holds back (about
                    // 4160 samples) until it is drained: drain it, loop what was decoded, and
                    // keep the buffer until the loop is over (as the hardware does).
                    avcodec_send_packet(c.dec, nullptr);
                    Receive(c);
                    avcodec_flush_buffers(c.dec);
                    c.loopEnd = std::min(c.loopEnd, c.produced);
                    EnterLoop(i, c);
                    if (c.inLoop) return FeedPacket(i, c);
                }
                // Buffer used up: hand it back and move to the other one.
                SetBits(i, 0, 1u << (20 + cur), 0);
                SetBits(i, 4, 1u << 31, (cur ^ 1) << 31);
                SetBits(i, 2, 0x3FFFFFF, 32);
                continue;
            }
            uint32_t buffer = Memory::PhysicalToVirtual(Dw(i, 5 + cur) & 0x1FFFFFFF);
            if (packet == 0)
            {
                c.bufferBase = c.produced;
                SetupLoop(i, c, buffer, count[cur]);
                // Debug: TRIALS_XMA_SRC=1 logs each new input buffer (first bytes) to identify the sound.
                if (static const bool src = getenv("TRIALS_XMA_SRC") != nullptr; src)
                {
                    const uint8_t* b = GuestPtr<uint8_t>(buffer);
                    char hex[65];
                    for (int k = 0; k < 32; k++) snprintf(hex + 2 * k, 3, "%02X", b[k]);
                    LOG("xma src %u: buf %08X packets %u t=%.2f %s\n", i, buffer, count[cur], GetTickCount64() / 1000.0, hex);
                }
            }
            memcpy(g_packet->data, GuestPtr<uint8_t>(buffer + packet * kPacketBytes), kPacketBytes);
            int r = avcodec_send_packet(c.dec, g_packet);
            if (r < 0 && r != AVERROR(EAGAIN)) g_decodeErrors++;
            g_packetsDecoded++;
            Receive(c);
            if (c.loopReady && c.produced >= c.loopEnd) EnterLoop(i, c);
            // Without a usable frame table, fall back to looping at packet granularity.
            uint32_t loopEnd = d4 & 0x3FFFFFF, loopCount = (d0 >> 12) & 0xFF;
            uint32_t next = (packet + 1) * kPacketBits + 32;
            if (!c.loopReady && loopCount && loopEnd && packet == loopEnd / kPacketBits)
            {
                next = ((d3 & 0x3FFFFFF) / kPacketBits) * kPacketBits + 32;
                if (loopCount != 255) SetBits(i, 0, 0xFFu << 12, (loopCount - 1) << 12);
            }
            SetBits(i, 2, 0x3FFFFFF, next);
            return true;
        }
        return false;
    }

    // Decodes into the output ring of context i while it has room.
    void Step(uint32_t i)
    {
        Context& c = g_ctx[i];
        uint32_t d0 = Dw(i, 0), d1 = Dw(i, 1);
        if (!(d1 >> 31)) return;                         // output buffer not valid
        static const int kRates[4] = { 24000, 32000, 44100, 48000 };
        int channels = ((d1 >> 29) & 1) ? 2 : 1;
        if (!OpenDecoder(c, channels, kRates[(d1 >> 27) & 3])) return;
        uint32_t blocks = (d0 >> 22) & 0x1F;
        if (!blocks) return;
        uint32_t out = Memory::PhysicalToVirtual(Dw(i, 7) & 0x1FFFFFFF);
        uint32_t samplesPerBlock = kBlockBytes / 2;      // int16 values per block
        static const bool trace = getenv("TRIALS_XMA_LOG") != nullptr;
        if (trace && c.produced)
        {
            // Changes the title made since the last step: input offset (2), loop start/end
            // (3, 4) and loop count (0 bits 12-19), excluding bits the decoder itself moves.
            uint32_t now[5];
            for (int k = 0; k < 5; k++) now[k] = Dw(i, k);
            bool changed = ((now[0] ^ c.seen[0]) & 0x000FF000u) || ((now[2] ^ c.seen[2]) & 0x3FFFFFF) ||
                           ((now[3] ^ c.seen[3]) & 0x3FFFFFF) || ((now[4] ^ c.seen[4]) & 0x3FFFFFF);
            if (changed)
                LOG("xma %u: title wrote d0 %08X->%08X d2 %08X->%08X d3 %08X->%08X d4 %08X->%08X (produced %llu)\n", i,
                    c.seen[0], now[0], c.seen[2], now[2], c.seen[3], now[3], c.seen[4], now[4], (unsigned long long)c.produced);
        }
        static const bool rate = getenv("TRIALS_XMA_RATE") != nullptr;
        if (rate)
        {
            uint32_t rd = Dw(i, 9) & 0x1F;
            c.consumed += (rd + blocks - c.lastRead) % blocks;
            c.lastRead = rd;
        }
        struct Seen { Context& c; uint32_t i; bool on; ~Seen() { if (on) for (int k = 0; k < 5; k++) c.seen[k] = Dw(i, k); } } seenGuard{ c, i, trace };
        bool first = true;
        for (;;)
        {
            uint32_t write = (Dw(i, 0) >> 27) & 0x1F, read = Dw(i, 9) & 0x1F;
            uint32_t used = (write + blocks - read) % blocks;
            if (first && used == 0 && c.produced) { g_starved++; g_starvedCtx[i]++; }   // the title drained it all
            if (first && c.produced) { c.minUsed = std::min(c.minUsed, used); c.blocksSeen = blocks; }
            first = false;
            if (used + 1 >= blocks) return;              // keep one block free: full
            while (c.pending.size() - c.pendingPos < samplesPerBlock)
            {
                if (c.pendingPos)
                {
                    c.pending.erase(c.pending.begin(), c.pending.begin() + c.pendingPos);
                    c.pendingPos = 0;
                }
                if (!FeedPacket(i, c)) return;
            }
            uint16_t* dst = GuestPtr<uint16_t>(out + write * kBlockBytes);
            if (static const char* dir = getenv("TRIALS_XMA_DUMP"); dir)
            {
                // Debug: each context's output as raw 16-bit PCM (ctxNNN_<channels>ch.raw).
                static FILE* files[kContexts][2];
                FILE*& f = files[i][c.channels - 1];
                if (!f)
                {
                    char path[512];
                    snprintf(path, sizeof(path), "%s/ctx%03u_%dch.raw", dir, i, c.channels);
                    f = fopen(path, "wb");
                }
                if (f) fwrite(&c.pending[c.pendingPos], 2, samplesPerBlock, f);
            }
            static const bool mute = getenv("TRIALS_XMA_MUTE") != nullptr;   // debug: silence XMA voices
            for (uint32_t s = 0; s < samplesPerBlock; s++)
                dst[s] = mute ? 0 : __builtin_bswap16(uint16_t(c.pending[c.pendingPos + s]));
            c.pendingPos += samplesPerBlock;
            SetBits(i, 0, 0x1Fu << 27, ((write + 1) % blocks) << 27);
        }
    }

    void DecoderThread()
    {
        SetThreadDescription(GetCurrentThread(), L"XMA decoder");
        // A 1 ms high-resolution timer: plain Sleep(1) lasts a whole scheduler tick (often
        // 15.6 ms), longer than a fast-playing voice takes to drain its output ring.
        HANDLE timer = getenv("TRIALS_XMA_SLOWTIMER") ? nullptr
            : CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        for (;;)
        {
            if (timer)
            {
                LARGE_INTEGER due;
                due.QuadPart = -10000;   // 1 ms
                SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
                WaitForSingleObject(timer, INFINITE);
            }
            else
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            g_wakes++;
            std::lock_guard<std::mutex> lock(g_lock);
            for (uint32_t i = 0; i < kContexts; i++)
                if (g_ctx[i].enabled) Step(i);
            // TRIALS_XMA_RATE=1 (or =<ms>): every 250 ms (or <ms>), how many samples per second the title read from
            // each running context's output ring (a voice pitched up reads faster).
            static const char* rateEnv = getenv("TRIALS_XMA_RATE");
            static const bool rate = rateEnv != nullptr;
            static const int rateMs = rateEnv && atoi(rateEnv) > 1 ? atoi(rateEnv) : 250;
            static auto last = std::chrono::steady_clock::now();
            if (rate && std::chrono::steady_clock::now() - last >= std::chrono::milliseconds(rateMs))
            {
                double dt = std::chrono::duration<double>(std::chrono::steady_clock::now() - last).count();
                last = std::chrono::steady_clock::now();
                std::string line;
                for (uint32_t i = 0; i < kContexts; i++)
                {
                    Context& c = g_ctx[i];
                    if (!c.enabled || !c.consumed) { c.consumed = 0; continue; }
                    char b[48];
                    snprintf(b, sizeof(b), " %u:%.0f(%u/%u)", i, c.consumed * (kBlockBytes / 2) / std::max(c.channels, 1) / dt,
                             c.minUsed == 99 ? 0 : c.minUsed, c.blocksSeen);
                    line += b;
                    c.consumed = 0;
                    c.minUsed = 99;
                }
                if (!line.empty()) LOG("xma rate:%s\n", line.c_str());
            }
        }
    }

    void Command(uint32_t bank, uint32_t index, uint32_t bits)
    {
        std::lock_guard<std::mutex> lock(g_lock);
        for (uint32_t b = 0; b < 32; b++)
        {
            if (!(bits >> b & 1)) continue;
            uint32_t i = index * 32 + b;
            if (i >= kContexts) continue;
            Context& c = g_ctx[i];
            if (bank == kKick) c.enabled = true;
            else if (bank == kLock) c.enabled = false;
            else { c.enabled = false; Reset(c); }
        }
    }

    // Register page trap: every access faults, is single-stepped with the page open, and a write
    // to a command register is handled (and the register zeroed) after the step.
    std::atomic_flag g_trapBusy = ATOMIC_FLAG_INIT;
    thread_local uint32_t t_trapAddr = 0;

    void Protect(DWORD prot)
    {
        DWORD old;
        VirtualProtect(GuestPtr<uint8_t>(kRegisterPage), 0x1000, prot, &old);
    }

    LONG CALLBACK TrapHandler(EXCEPTION_POINTERS* ep)
    {
        auto* rec = ep->ExceptionRecord;
        uintptr_t page = (uintptr_t)GuestPtr<uint8_t>(kRegisterPage);
        if (rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && rec->NumberParameters >= 2 &&
            rec->ExceptionInformation[1] - page < 0x1000)
        {
            while (g_trapBusy.test_and_set(std::memory_order_acquire)) YieldProcessor();
            t_trapAddr = kRegisterPage + uint32_t(rec->ExceptionInformation[1] - page);
            if (rec->ExceptionInformation[0] != 1) t_trapAddr |= 1;   // a read: nothing to handle
            Protect(PAGE_READWRITE);
            ep->ContextRecord->EFlags |= 0x100;                          // trap after one instruction
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        if (rec->ExceptionCode == EXCEPTION_SINGLE_STEP && t_trapAddr)
        {
            uint32_t a = t_trapAddr & ~3u;
            bool write = !(t_trapAddr & 1);
            t_trapAddr = 0;
            if (write)
            {
                for (uint32_t bank : { kKick, kLock, kClear })
                    if (a >= bank && a < bank + kBankDwords * 4)
                    {
                        uint32_t* reg = GuestPtr<uint32_t>(a);
                        uint32_t bits = *reg;                 // stored byte-reversed: host order is the mask
                        *reg = 0;
                        if (bits) Command(bank, (a - bank) / 4, bits);
                    }
            }
            Protect(PAGE_NOACCESS);
            g_trapBusy.clear(std::memory_order_release);
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }
}

void XmaInit()
{
    g_pool = Memory::AllocPhysical(kContexts * kContextSize, 0x1000, 0x20000000);
    for (uint32_t i = kContexts; i-- > 0;) g_free.push_back(i);
    uint32_t phys = Memory::VirtualToPhysical(g_pool);
    memcpy(GuestPtr<uint8_t>(kBaseRegister), &phys, 4);   // little-endian, as lwbrx reads it
    LOG("audio: XMA contexts at %08X (physical %08X)\n", g_pool, phys);
    g_codec = avcodec_find_decoder(AV_CODEC_ID_XMA2);
    if (!g_codec || getenv("TRIALS_NO_XMA"))
    {
        LOG("audio: XMA decoding off%s\n", g_codec ? "" : " (no xma2 decoder in FFmpeg)");
        return;
    }
    g_packet = av_packet_alloc();
    av_new_packet(g_packet, kPacketBytes);
    g_frame = av_frame_alloc();
    AddVectoredExceptionHandler(1, TrapHandler);
    Protect(PAGE_NOACCESS);
    std::thread(DecoderThread).detach();
    LOG("audio: XMA decoding with FFmpeg %s\n", av_version_info());
}

GUEST_EXPORT(XMACreateContext)
{
    std::lock_guard<std::mutex> lock(g_lock);
    if (g_free.empty()) { Store32(ARG(0), 0); RETURN(STATUS_NO_MEMORY); }
    uint32_t i = g_free.back();
    g_free.pop_back();
    memset(GuestPtr<uint8_t>(Addr(i)), 0, kContextSize);
    g_ctx[i].enabled = false;
    Reset(g_ctx[i]);
    Store32(ARG(0), Addr(i));
    RETURN(STATUS_SUCCESS);
}

GUEST_EXPORT(XMAReleaseContext)
{
    uint32_t a = ARG(0);
    std::lock_guard<std::mutex> lock(g_lock);
    if (a >= g_pool && a < g_pool + kContexts * kContextSize)
    {
        uint32_t i = (a - g_pool) / kContextSize;
        g_ctx[i].enabled = false;
        Reset(g_ctx[i]);
        g_free.push_back(i);
    }
    RETURN(STATUS_SUCCESS);
}

// Tops up every running context's output ring. Called right before each audio client
// callback: the title mixes several frames back to back when the device asks for a large
// chunk, and between decoder wakes a voice pitched up (the engine in the air) emptied its
// ring mid-burst and dropped out. The console's decoder keeps up on demand.
void XmaPump()
{
    if (getenv("TRIALS_XMA_NOPUMP")) return;
    std::lock_guard<std::mutex> lock(g_lock);
    for (uint32_t i = 0; i < kContexts; i++)
        if (g_ctx[i].enabled) Step(i);
}

// Debug (TRIALS_XMA_LOG): decode counters and the raw dwords of every context in use.
void XmaLogContexts()
{
    LOG("xma: %llu packets decoded, %llu errors, %llu wakes, %llu output rings found empty\n",
        (unsigned long long)g_packetsDecoded.load(), (unsigned long long)g_decodeErrors.load(),
        (unsigned long long)g_wakes.load(), (unsigned long long)g_starved.load());
    for (uint32_t i = 0; i < kContexts; i++)
    {
        uint32_t d[10];
        for (int k = 0; k < 10; k++) d[k] = Dw(i, k);
        if (!d[5] && !d[6] && !d[7]) continue;
        LOG("xma %3u%s: %08X %08X %08X %08X %08X in %08X %08X out %08X work %08X %08X empty %u\n", i, g_ctx[i].enabled ? "*" : " ",
            d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7], d[8], d[9], g_starvedCtx[i]);
    }
}
