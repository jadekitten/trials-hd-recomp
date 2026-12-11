// Video (Vd*) exports and the GPU command processor (CP).
//
// The CP consumes the PM4 ring buffer the way the hardware does: packets are executed in
// order, the read pointer is written back after each ring packet, and waits block until
// their condition holds. Control packets (fences, waits, interrupts, memory writes) are
// executed; state, shader and draw packets are only counted until the renderer exists.
#include "kernel.h"
#include <array>
#include <atomic>
#include <chrono>
#include <map>
#include <windows.h>

namespace Watch { void Start(uint32_t begin, uint32_t size); uint32_t Alias(uint32_t va); void Dump(uint32_t va, uint32_t dwords); }
extern uint32_t g_watchIBCount;
#include "gpu.h"

namespace
{
    constexpr uint32_t kGpuRegs = 0x7FC80000;           // GPU register block (guest VA)
    constexpr uint32_t REG_CP_RB_RPTR = 0x01C4, REG_CP_RB_WPTR = 0x01C5;
    constexpr uint32_t REG_SCRATCH_UMSK = 0x01DC, REG_SCRATCH_ADDR = 0x01DD;
    constexpr uint32_t REG_SCRATCH_REG0 = 0x0578;
    constexpr uint32_t REG_COHER_STATUS_HOST = 0x0A31;
    constexpr uint32_t REG_D1MODE_VBLANK_STATUS = 0x1951;

    // VdSwap fills the 64 dwords D3D reserves for it with one type-3 packet using an opcode
    // the hardware does not have, so the CP sees the swap at its place in the stream.
    constexpr uint32_t kPm4HostSwap = 0x64;
    constexpr uint32_t kSwapMagic = 0x53574150;          // 'SWAP'

    std::mutex g_cpLock;
    uint32_t g_ringBase = 0, g_ringDwords = 0;          // guest VA
    uint32_t g_rptrWriteback = 0;                       // guest VA
    // Address D3D's GPU wait (sub_8212BC68) is polling, and its last value seen here.
    std::atomic<uint32_t> g_fenceWaitAddr{ 0 };
    uint32_t g_fenceLastValue = 0;
    void WakeFenceWaiter()
    {
        uint32_t a = g_fenceWaitAddr.load(std::memory_order_relaxed);
        if (!a) return;
        uint32_t v = Load32(a);
        if (v == g_fenceLastValue) return;
        g_fenceLastValue = v;
        WakeByAddressAll(GuestPtr<uint32_t>(a));
    }
    uint32_t g_rptr = 0;
    std::array<uint32_t, 0x10000> g_regs{};
    std::atomic<bool> g_cpStarted{ false };

    std::atomic<uint32_t> g_interruptCallback{ 0 }, g_interruptData{ 0 };
    std::mutex g_interruptLock;

    std::atomic<uint32_t> g_swapCount{ 0 };              // VdSwap calls (CPU side)
    std::atomic<uint32_t> g_gpuSwapCount{ 0 };           // swap packets executed (GPU side)
    std::atomic<uint32_t> g_vblankCount{ 0 };

    // Signalled after each vblank interrupt, so long GPU waits can sleep instead of spinning.
    std::mutex g_gpuEventLock;
    std::condition_variable g_gpuEvent;
    uint32_t g_frontBuffer = 0, g_frontBufferWidth = 0, g_frontBufferHeight = 0;

    // ------------------------------------------------------------------------------------
    // Statistics (CP thread only)
    // ------------------------------------------------------------------------------------
    struct WaitSite { uint64_t count = 0, blocked = 0, timeouts = 0; double ms = 0, maxMs = 0; };
    struct Stats
    {
        std::array<uint64_t, 128> opcodes{};
        uint64_t type0 = 0, type1 = 0, type2 = 0, packets = 0;
        uint64_t overruns = 0, waitTimeouts = 0;
        std::map<uint64_t, WaitSite> waits;              // key: memory poll << 32 | address/register
    };
    Stats g_stats, g_statsLast;
    std::array<bool, 128> g_opcodeSeen{};

    struct OpcodeInfo { const char* name; const char* kind; };
    OpcodeInfo Pm4Opcode(uint32_t op)
    {
        switch (op)
        {
        case 0x10: return { "NOP", "control" };
        case 0x21: return { "REG_RMW", "state" };
        case 0x22: return { "DRAW_INDX", "draw" };
        case 0x23: return { "VIZ_QUERY", "query" };
        case 0x25: return { "SET_STATE", "state" };
        case 0x26: return { "WAIT_FOR_IDLE", "sync" };
        case 0x27: return { "IM_LOAD", "shader" };
        case 0x2B: return { "IM_LOAD_IMMEDIATE", "shader" };
        case 0x2C: return { "IM_STORE", "shader" };
        case 0x2D: return { "SET_CONSTANT", "state" };
        case 0x2E: return { "LOAD_CONSTANT_CONTEXT", "state" };
        case 0x2F: return { "LOAD_ALU_CONSTANT", "state" };
        case 0x34: return { "DRAW_INDX_BIN", "draw" };
        case 0x35: return { "DRAW_INDX_2_BIN", "draw" };
        case 0x36: return { "DRAW_INDX_2", "draw" };
        case 0x37: return { "INDIRECT_BUFFER_PFD", "control" };
        case 0x3B: return { "INVALIDATE_STATE", "state" };
        case 0x3C: return { "WAIT_REG_MEM", "sync" };
        case 0x3D: return { "MEM_WRITE", "fence" };
        case 0x3E: return { "REG_TO_MEM", "fence" };
        case 0x3F: return { "INDIRECT_BUFFER", "control" };
        case 0x44: return { "COND_EXEC", "control" };
        case 0x45: return { "COND_WRITE", "fence" };
        case 0x46: return { "EVENT_WRITE", "event/resolve" };
        case 0x48: return { "ME_INIT", "control" };
        case 0x4A: return { "SET_SHADER_BASES", "shader" };
        case 0x4B: return { "SET_BIN_BASE_OFFSET", "state" };
        case 0x4F: return { "MEM_WRITE_CNTR", "fence" };
        case 0x50: return { "SET_BIN_MASK", "state" };
        case 0x51: return { "SET_BIN_SELECT", "state" };
        case 0x52: return { "WAIT_REG_EQ", "sync" };
        case 0x53: return { "WAIT_REG_GTE", "sync" };
        case 0x54: return { "INTERRUPT", "control" };
        case 0x55: return { "SET_CONSTANT2", "state" };
        case 0x56: return { "SET_SHADER_CONSTANTS", "state" };
        case 0x58: return { "EVENT_WRITE_SHD", "fence" };
        case 0x59: return { "EVENT_WRITE_CFL", "fence" };
        case 0x5A: return { "EVENT_WRITE_EXT", "fence" };
        case 0x5B: return { "EVENT_WRITE_ZPD", "query" };
        case 0x5C: return { "WAIT_UNTIL_READ", "sync" };
        case 0x5D: return { "WAIT_IB_PFD_COMPLETE", "sync" };
        case 0x5E: return { "CONTEXT_UPDATE", "state" };
        case 0x60: return { "SET_BIN_MASK_LO", "state" };
        case 0x61: return { "SET_BIN_MASK_HI", "state" };
        case 0x62: return { "SET_BIN_SELECT_LO", "state" };
        case 0x63: return { "SET_BIN_SELECT_HI", "state" };
        case kPm4HostSwap: return { "HOST_SWAP (VdSwap)", "present" };
        default: return { "?", "unknown" };
        }
    }

    // ------------------------------------------------------------------------------------
    // Memory and registers
    // ------------------------------------------------------------------------------------
    uint32_t GpuToVirtual(uint32_t a)
    {
        return a < 0x20000000 ? Memory::PhysicalToVirtual(a) : a;
    }

    // Memory writes by the GPU: the low 2 address bits select the byte swap.
    void GpuWrite(uint32_t addrWithEndian, uint32_t value)
    {
        uint32_t endian = addrWithEndian & 3;
        uint32_t va = GpuToVirtual(addrWithEndian & ~3u);
        switch (endian)
        {
        case 0: *GuestPtr<uint32_t>(va) = value; break;                            // no swap
        case 1: *GuestPtr<uint32_t>(va) = ((value & 0x00FF00FF) << 8) | ((value >> 8) & 0x00FF00FF); break;
        case 2: Store32(va, value); break;                                         // 8in32 (big-endian)
        case 3: *GuestPtr<uint32_t>(va) = (value << 16) | (value >> 16); break;
        }
    }

    uint32_t GpuRead(uint32_t addrWithEndian)
    {
        uint32_t endian = addrWithEndian & 3;
        uint32_t va = GpuToVirtual(addrWithEndian & ~3u);
        uint32_t raw = *GuestPtr<volatile uint32_t>(va);
        switch (endian)
        {
        case 1: return ((raw & 0x00FF00FF) << 8) | ((raw >> 8) & 0x00FF00FF);
        case 2: return __builtin_bswap32(raw);
        case 3: return (raw << 16) | (raw >> 16);
        default: return raw;
        }
    }

    uint32_t ReadRegister(uint32_t index)
    {
        return *(volatile uint32_t*)&g_regs[index & 0xFFFF];
    }

    // Run the title's graphics interrupt callback once for each hardware thread in cpuMask.
    // The callback acknowledges by clearing (1 << PCR processor number) in a pending mask the
    // GPU waits on, so the PCR must report the targeted thread while it runs.
    void DispatchInterrupt(uint32_t source, uint32_t cpuMask)
    {
        uint32_t cb = g_interruptCallback;
        if (!cb) return;
        if (!CurrentGuestContext()) Kernel::AdoptHostThread(nullptr);
        PPCContext* ctx = CurrentGuestContext();
        uint32_t pcr = ctx->r13.u32;
        std::lock_guard lock(g_interruptLock);
        uint8_t savedCpu = Load8(pcr + 0x10C);
        for (uint32_t cpu = 0; cpu < 6; cpu++)
        {
            if (!(cpuMask & (1u << cpu))) continue;
            Store8(pcr + 0x10C, uint8_t(cpu));
            ctx->r3.u64 = source;
            ctx->r4.u64 = g_interruptData;
            GuestCall(*ctx, cb);
        }
        Store8(pcr + 0x10C, savedCpu);
    }

    void WriteRegister(uint32_t index, uint32_t value)
    {
        index &= 0xFFFF;
        // Host cache flushes (COHER_*_HOST) complete immediately: there is no GPU cache to
        // write back, so the busy bit the title polls for is never left set.
        if (index == REG_COHER_STATUS_HOST) value &= ~0x80000000u;
        g_regs[index] = value;
        // Mirror into the CPU-visible register block (titles read e.g. the scratch registers
        // holding GPU->CPU callback requests). CP_RB_WPTR is owned by the CPU.
        if (index != REG_CP_RB_WPTR)
            Store32(kGpuRegs + index * 4, value);
        if (index >= REG_SCRATCH_REG0 && index < REG_SCRATCH_REG0 + 8)
        {
            uint32_t i = index - REG_SCRATCH_REG0;
            if ((g_regs[REG_SCRATCH_UMSK] >> i) & 1)
                GpuWrite((g_regs[REG_SCRATCH_ADDR] + i * 4) | 2, value);
        }
    }

    bool Compare(uint32_t func, uint32_t value, uint32_t ref)
    {
        switch (func & 7)
        {
        case 0: return false;
        case 1: return value < ref;
        case 2: return value <= ref;
        case 3: return value == ref;
        case 4: return value != ref;
        case 5: return value >= ref;
        case 6: return value > ref;
        default: return true;
        }
    }

    // ------------------------------------------------------------------------------------
    // Packet execution
    // ------------------------------------------------------------------------------------

    // A command stream: an indirect buffer (linear) or the ring (wraps at `wrap` dwords).
    struct Stream
    {
        uint32_t base, wrap;
        uint32_t At(uint32_t pos) const { return Load32(base + (wrap ? pos % wrap : pos) * 4); }
        uint32_t Address(uint32_t pos) const { return base + (wrap ? pos % wrap : pos) * 4; }
    };

    void ExecuteBuffer(uint32_t va, uint32_t dwords, uint32_t depth);

    // Size in dwords of the packet whose header is h.
    uint32_t PacketSize(uint32_t h)
    {
        switch (h >> 30)
        {
        case 0: return ((h >> 16) & 0x3FFF) + 2;
        case 1: return 3;
        case 2: return 1;
        default: return ((h >> 16) & 0x3FFF) + 2;
        }
    }

    void WaitRegMem(uint32_t info, uint32_t poll, uint32_t ref, uint32_t mask)
    {
        bool memory = info & 0x10;
        auto read = [&] { return memory ? GpuRead(poll) : ReadRegister(poll); };
        auto& site = g_stats.waits[(uint64_t(memory) << 32) | (memory ? poll & ~3u : poll & 0xFFFF)];
        site.count++;
        if (Compare(info, read() & mask, ref)) return;

        // Block until the CPU (memory) or another GPU source such as vblank (registers) makes
        // the condition true. The hardware waits indefinitely; give up only after a long time
        // so a missing feature shows up in the log instead of hanging.
        site.blocked++;
        auto start = std::chrono::steady_clock::now();
        for (uint32_t spins = 0;; spins++)
        {
            if (Compare(info, read() & mask, ref)) break;
            auto waited = std::chrono::steady_clock::now() - start;
            if (waited > std::chrono::seconds(2))
            {
                site.timeouts++;
                if (g_stats.waitTimeouts++ < 10)
                    LOG("gpu: WAIT_REG_MEM timed out after 2 s (%s %08X, func %u, ref %08X, mask %08X, value %08X)\n",
                        memory ? "memory" : "register", poll, info & 7, ref, mask, read());
                break;
            }
            if (spins < 64) YieldProcessor();
            else if (waited < std::chrono::milliseconds(1)) std::this_thread::yield();
            else
            {
                // Most long waits end with a vblank interrupt; CPU writes are caught by the timeout.
                std::unique_lock lock(g_gpuEventLock);
                g_gpuEvent.wait_for(lock, std::chrono::milliseconds(1));
            }
        }
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        site.ms += ms;
        site.maxMs = (std::max)(site.maxMs, ms);
    }

    // Executes the packet at `pos`; returns its size in dwords, or 0 if it does not fit in
    // `available` (the stream is being misparsed or is incomplete).
    uint32_t ExecutePacket(const Stream& s, uint32_t pos, uint32_t available, uint32_t depth)
    {
        uint32_t h = s.At(pos);
        uint32_t size = PacketSize(h);
        if (size > available)
        {
            if (g_stats.overruns++ < 5)
                LOG("gpu: packet %08X at %08X runs past the end of its %s (%u dwords, %u available)\n", h,
                    s.Address(pos), s.wrap ? "ring data" : "buffer", size, available);
            if (g_stats.overruns <= 5) Watch::Dump(s.Address(pos >= 8 ? pos - 8 : 0), 24);
            return 0;
        }
        g_stats.packets++;
        auto d = [&](uint32_t i) { return s.At(pos + 1 + i); };

        switch (h >> 30)
        {
        case 0:
        {
            g_stats.type0++;
            uint32_t base = h & 0x7FFF;
            bool oneReg = (h >> 15) & 1;
            for (uint32_t i = 0; i + 1 < size; i++) WriteRegister(oneReg ? base : base + i, d(i));
            return size;
        }
        case 1:
            g_stats.type1++;
            WriteRegister(h & 0x7FF, d(0));
            WriteRegister((h >> 11) & 0x7FF, d(1));
            return size;
        case 2:
            g_stats.type2++;
            return size;
        default:
            break;
        }

        uint32_t op = (h >> 8) & 0x7F, count = size - 1;
        g_stats.opcodes[op]++;
        if (!g_opcodeSeen[op])
        {
            g_opcodeSeen[op] = true;
            auto info = Pm4Opcode(op);
            TRACE("gpu: first PM4 %02X %s (%s), %u dwords: %08X %08X %08X\n", op, info.name, info.kind, count,
                count > 0 ? d(0) : 0, count > 1 ? d(1) : 0, count > 2 ? d(2) : 0);
        }

        switch (op)
        {
        case 0x3F: // INDIRECT_BUFFER
        case 0x37: // INDIRECT_BUFFER_PFD
            ExecuteBuffer(GpuToVirtual(d(0) & ~3u), d(1) & 0xFFFFF, depth + 1);
            break;
        case 0x3D: // MEM_WRITE
            for (uint32_t i = 1; i < count; i++) GpuWrite(d(0) + (i - 1) * 4, d(i));
            break;
        case 0x3E: // REG_TO_MEM
            GpuWrite(d(1), ReadRegister(d(0)));
            break;
        case 0x58: // EVENT_WRITE_SHD: write a value (or the frame counter) once the event is done
        {
            uint32_t initiator = d(0), addr = d(1), value = d(2);
            GpuWrite(addr, (initiator >> 31) ? g_gpuSwapCount.load() : value);
            break;
        }
        case 0x5A: // EVENT_WRITE_EXT: screen extents (used for occlusion/binning); report none
            GpuWrite(d(1) | 2, 0);
            break;
        case 0x3C: // WAIT_REG_MEM
            WaitRegMem(d(0), d(1), d(2), d(3));
            break;
        case 0x45: // COND_WRITE
        {
            uint32_t info = d(0), poll = d(1), ref = d(2), mask = d(3), dst = d(4), data = d(5);
            uint32_t v = (info & 0x10) ? GpuRead(poll) : ReadRegister(poll);
            if (Compare(info, v & mask, ref))
            {
                if (info & 0x100) GpuWrite(dst, data);
                else WriteRegister(dst, data);
            }
            break;
        }
        case 0x21: // REG_RMW
        {
            uint32_t info = d(0), reg = info & 0x1FFF;
            uint32_t andMask = (info & 0x80000000) ? ReadRegister(d(1) & 0x1FFF) : d(1);
            uint32_t orMask = (info & 0x40000000) ? ReadRegister(d(2) & 0x1FFF) : d(2);
            WriteRegister(reg, (ReadRegister(reg) & andMask) | orMask);
            break;
        }
        case 0x2D: // SET_CONSTANT
        {
            uint32_t offsetType = d(0), index = offsetType & 0x7FF, type = (offsetType >> 16) & 0xFF;
            static const uint32_t bases[] = { 0x4000, 0x4800, 0x4900, 0x4908, 0x2000 };
            uint32_t base = type < 5 ? bases[type] : 0;
            for (uint32_t i = 1; i < count; i++) WriteRegister(base + index + i - 1, d(i));
            break;
        }
        case 0x27: // IM_LOAD: shader microcode from memory
        {
            uint32_t type = d(0) & 3, addr = GpuToVirtual(d(0) & ~3u), dwords = d(1) & 0xFFFF;
            std::vector<uint32_t> code(dwords);
            for (uint32_t i = 0; i < dwords; i++) code[i] = Load32(addr + i * 4);
            Gpu::LoadShader(type, std::move(code));
            break;
        }
        case 0x2B: // IM_LOAD_IMMEDIATE: shader microcode inline
        {
            uint32_t type = d(0) & 3, dwords = (std::min)(d(1) & 0xFFFF, count >= 2 ? count - 2 : 0);
            std::vector<uint32_t> code(dwords);
            for (uint32_t i = 0; i < dwords; i++) code[i] = d(2 + i);
            Gpu::LoadShader(type, std::move(code));
            break;
        }
        case 0x2F: // LOAD_ALU_CONSTANT: constants from memory into the register file
        {
            uint32_t addr = GpuToVirtual(d(0) & 0x3FFFFFFC), offsetType = d(1), dwords = d(2) & 0xFFF;
            uint32_t index = offsetType & 0x7FF, type = (offsetType >> 16) & 0xFF;
            static const uint32_t bases[] = { 0x4000, 0x4800, 0x4900, 0x4908, 0x2000 };
            uint32_t base = type < 5 ? bases[type] : 0;
            for (uint32_t i = 0; i < dwords; i++) WriteRegister(base + index + i, Load32(addr + i * 4));
            break;
        }
        case 0x22: // DRAW_INDX: viz query, draw initiator, then (indexed from memory) index base and size
        {
            uint32_t initiator = d(1);
            bool dma = ((initiator >> 6) & 3) == 0;
            Gpu::Draw(initiator, false, dma && count > 2 ? d(2) : 0, dma && count > 3 ? d(3) : 0);
            break;
        }
        case 0x36: // DRAW_INDX_2: draw initiator, then inline indices
            Gpu::Draw(d(0), true, 0, 0);
            break;
        case 0x23: // VIZ_QUERY: dword 0 bits 0-5 query id, bit 8 end
            Gpu::g_vizQuery = !((d(0) >> 8) & 1);
            break;
        case 0x54: // INTERRUPT
            DispatchInterrupt(1, d(0));
            break;
        case kPm4HostSwap:
            if (count >= 4 && d(0) == kSwapMagic)
            {
                g_frontBuffer = d(1);
                g_frontBufferWidth = d(2);
                g_frontBufferHeight = d(3);
                g_gpuSwapCount++;
                Renderer::EndFrame();
                Window::OnSwap(d(1), d(2), d(3), d(4), d(5));
                Gpu::Frame();
            }
            break;
        default:
            break; // state, shader loads and draws: counted only until the renderer exists
        }
        return size;
    }

    void ExecuteBuffer(uint32_t va, uint32_t dwords, uint32_t depth)
    {
        if (depth > 4)
        {
            LOG("gpu: indirect buffers nested too deeply at %08X\n", va);
            return;
        }
        static bool watchStarted = false;   // TRIALS_WATCH: guard the command buffer pool
        if (!watchStarted)
        {
            watchStarted = true;
            Watch::Start(Memory::PhysicalBase(va), Memory::PhysicalSize(va));
        }
        g_watchIBCount++;
        Stream s{ Watch::Alias(va), 0 };
        for (uint32_t i = 0; i < dwords;)
        {
            uint32_t size = ExecutePacket(s, i, dwords - i, depth);
            if (!size) break;
            i += size;
        }
    }

    // ------------------------------------------------------------------------------------
    // Statistics output
    // ------------------------------------------------------------------------------------
    void LogCoverage()
    {
        LOG("gpu: PM4 type-3 opcodes used so far:\n");
        for (uint32_t op = 0; op < 128; op++)
            if (g_stats.opcodes[op])
            {
                auto info = Pm4Opcode(op);
                LOG("gpu:   %02X %-22s %-14s %llu\n", op, info.name, info.kind, (unsigned long long)g_stats.opcodes[op]);
            }
        LOG("gpu:   type-0 %llu, type-1 %llu, type-2 %llu packets\n", (unsigned long long)g_stats.type0,
            (unsigned long long)g_stats.type1, (unsigned long long)g_stats.type2);
        LOG("gpu: WAIT_REG_MEM sites:\n");
        for (auto& [key, w] : g_stats.waits)
            LOG("gpu:   %s %08X: %llu waits, %llu blocked (%.2f ms total, %.2f ms max), %llu timeouts\n",
                (key >> 32) ? "memory  " : "register", uint32_t(key), (unsigned long long)w.count,
                (unsigned long long)w.blocked, w.ms, w.maxMs, (unsigned long long)w.timeouts);
    }

    void MaybeLogStats()
    {
        using clock = std::chrono::steady_clock;
        static auto last = clock::now();
        static uint32_t lastSwaps = 0, lastGpuSwaps = 0, lastVblanks = 0;
        static int intervals = 0;
        auto now = clock::now();
        double secs = std::chrono::duration<double>(now - last).count();
        if (secs < 10) return;
        uint32_t swaps = g_swapCount, gpuSwaps = g_gpuSwapCount, vblanks = g_vblankCount;
        uint64_t blocked = 0;
        double waitMs = 0;
        for (auto& [key, w] : g_stats.waits) { blocked += w.blocked; waitMs += w.ms; }
        static uint64_t lastBlocked = 0;
        static double lastWaitMs = 0;
        LOG("gpu: %.0f s: %.1f swaps/s (GPU %.1f/s), %.1f vblanks/s, %llu packets, %llu waits blocked %.1f ms, "
            "%llu overruns, %llu wait timeouts (totals)\n",
            secs, (swaps - lastSwaps) / secs, (gpuSwaps - lastGpuSwaps) / secs, (vblanks - lastVblanks) / secs,
            (unsigned long long)(g_stats.packets - g_statsLast.packets), (unsigned long long)(blocked - lastBlocked),
            waitMs - lastWaitMs, (unsigned long long)g_stats.overruns, (unsigned long long)g_stats.waitTimeouts);
        lastBlocked = blocked;
        lastWaitMs = waitMs;
        g_statsLast.packets = g_stats.packets;
        last = now;
        lastSwaps = swaps;
        lastGpuSwaps = gpuSwaps;
        lastVblanks = vblanks;
        if (++intervals == 3 || intervals % 30 == 0) LogCoverage();
    }

    // ------------------------------------------------------------------------------------
    // Threads
    // ------------------------------------------------------------------------------------
    void CommandProcessorThread()
    {
        SetThreadDescription(GetCurrentThread(), L"GPU command processor");
        Gpu::SetRegisters(g_regs.data());
        uint32_t idle = 0;
        for (;;)
        {
            uint32_t wptr = Load32(kGpuRegs + REG_CP_RB_WPTR * 4);
            bool worked = false;
            {
                std::lock_guard lock(g_cpLock);
                if (g_ringBase && g_ringDwords)
                {
                    wptr %= g_ringDwords;
                    Stream ring{ g_ringBase, g_ringDwords };
                    while (g_rptr != wptr)
                    {
                        // Packets may straddle the end of the ring; Stream wraps the reads.
                        uint32_t available = (wptr + g_ringDwords - g_rptr) % g_ringDwords;
                        uint32_t size = ExecutePacket(ring, g_rptr, available, 0);
                        g_rptr = size ? (g_rptr + size) % g_ringDwords : wptr;
                        // Report progress per packet, once it has really been consumed.
                        if (g_rptrWriteback) Store32(g_rptrWriteback, g_rptr);
                        WakeFenceWaiter();
                        worked = true;
                    }
                }
            }
            MaybeLogStats();
            // Poll quickly while the title is submitting, back off when idle.
            if (worked) idle = 0;
            if (idle++ < 200) std::this_thread::yield();
            else std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
    }

    void StartCommandProcessor()
    {
        if (!g_cpStarted.exchange(true)) std::thread(CommandProcessorThread).detach();
    }

    void StartVblank()
    {
        static std::atomic<bool> started{ false };
        if (started.exchange(true)) return;
        std::thread([]
        {
            SetThreadDescription(GetCurrentThread(), L"VBlank");
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
            // A high-resolution waitable timer keeps the 60 Hz period accurate; plain sleeps
            // are quantised to the system timer (up to 15.6 ms).
            HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                TIMER_ALL_ACCESS);
            using clock = std::chrono::steady_clock;
            const auto period = std::chrono::nanoseconds(16'683'350);   // 59.94 Hz
            auto next = clock::now();
            for (;;)
            {
                next += period;
                auto wait = next - clock::now();
                if (wait > std::chrono::microseconds(0))
                {
                    if (timer)
                    {
                        LARGE_INTEGER due;
                        due.QuadPart = -std::chrono::duration_cast<std::chrono::nanoseconds>(wait).count() / 100;
                        SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
                        WaitForSingleObject(timer, INFINITE);
                    }
                    else
                        std::this_thread::sleep_until(next);
                }
                else if (wait < -period * 4)
                    next = clock::now();   // fell far behind (debugger, suspend): don't burst
                g_vblankCount++;
                // The title's handler only does its vblank work while bit 0 of register
                // 0x1951 (display vblank status) is set.
                Store32(kGpuRegs + REG_D1MODE_VBLANK_STATUS * 4, 1);
                g_regs[REG_D1MODE_VBLANK_STATUS] = 1;
                DispatchInterrupt(0, 1u << 2);   // vblank is delivered on hardware thread 2
                Store32(kGpuRegs + REG_D1MODE_VBLANK_STATUS * 4, 0);
                g_regs[REG_D1MODE_VBLANK_STATUS] = 0;
                g_gpuEvent.notify_all();
            }
        }).detach();
    }
}

// X_VIDEO_MODE (0x30)
void WriteVideoMode(uint32_t p)
{
    memset(GuestPtr(p), 0, 0x30);
    Store32(p + 0x00, 1280);
    Store32(p + 0x04, 720);
    Store32(p + 0x08, 0);        // interlaced
    Store32(p + 0x0C, 1);        // widescreen
    Store32(p + 0x10, 1);        // HD
    StoreF32(p + 0x14, 60.0f);
    Store32(p + 0x18, 1);        // NTSC-M
    Store32(p + 0x1C, 0x4A);
    Store32(p + 0x20, 0x01);
}

GUEST_EXPORT(VdQueryVideoMode) { WriteVideoMode(ARG(0)); RETURN(0); }
GUEST_EXPORT(VdQueryVideoFlags) { RETURN(7); }   // widescreen | 1080p capable | 720p
GUEST_EXPORT(VdSetDisplayMode) { RETURN(0); }
GUEST_EXPORT(VdInitializeEngines) { RETURN(1); }
GUEST_EXPORT(VdShutdownEngines) { RETURN(0); }
GUEST_EXPORT(VdIsHSIOTrainingSucceeded) { RETURN(1); }
GUEST_EXPORT(VdRetrainEDRAM) { RETURN(0); }
GUEST_EXPORT(VdRetrainEDRAMWorker) { RETURN(0); }
GUEST_EXPORT(VdEnableDisableClockGating) { RETURN(0); }
GUEST_EXPORT(VdCallGraphicsNotificationRoutines) { RETURN(0); }
GUEST_EXPORT(VdPersistDisplay) { if (ARG(1)) Store32(ARG(1), 0); RETURN(0); }

GUEST_EXPORT(VdGetCurrentDisplayGamma)
{
    Store32(ARG(0), 2);
    StoreF32(ARG(1), 2.22222233f);
    RETURN(0);
}

GUEST_EXPORT(VdGetCurrentDisplayInformation)
{
    uint32_t p = ARG(0);
    memset(GuestPtr(p), 0, 0x58);
    Store16(p + 0x00, 1280);          // front buffer width
    Store16(p + 0x02, 720);           // front buffer height
    Store16(p + 0x40, 1280);          // display width
    Store16(p + 0x42, 720);           // display height
    StoreF32(p + 0x44, 60.0f);
    Store16(p + 0x4E, 1280);
    RETURN(0);
}

GUEST_EXPORT(VdInitializeRingBuffer)
{
    std::lock_guard lock(g_cpLock);
    g_ringBase = GpuToVirtual(ARG(0));
    g_ringDwords = (8u << ARG(1)) / 4;
    g_rptr = 0;
    LOG("gpu: ring buffer at %08X, %u dwords\n", g_ringBase, g_ringDwords);
    StartCommandProcessor();
    RETURN(0);
}

GUEST_EXPORT(VdEnableRingBufferRPtrWriteBack)
{
    std::lock_guard lock(g_cpLock);
    g_rptrWriteback = GpuToVirtual(ARG(0));
    LOG("gpu: rptr writeback at %08X\n", g_rptrWriteback);
    RETURN(0);
}

GUEST_EXPORT(VdSetSystemCommandBufferGpuIdentifierAddress) { RETURN(0); }

GUEST_EXPORT(VdGetSystemCommandBuffer)
{
    static uint32_t buf = Memory::AllocPhysical(0x10000, 0x1000, 0x20000000);
    if (ARG(0)) Store32(ARG(0), buf);
    if (ARG(1)) Store32(ARG(1), 0x10000);
    RETURN(0);
}

GUEST_EXPORT(VdInitializeScalerCommandBuffer)
{
    // Fill the caller's buffer with type-2 NOP packets; the game copies them into its ring.
    uint32_t dest = ARG(10), capacity = ARG(11);
    uint32_t words = (std::min)(0x1CCu / 4, capacity ? capacity : 0x1CCu / 4);
    if (dest)
        for (uint32_t i = 0; i < words; i++) Store32(dest + i * 4, 0x80000000);
    else
        words = 0;
    RETURN(words);
}

GUEST_EXPORT(VdSetGraphicsInterruptCallback)
{
    g_interruptCallback = ARG(0);
    g_interruptData = ARG(1);
    LOG("gpu: interrupt callback %08X (data %08X)\n", ARG(0), ARG(1));
    StartVblank();
    RETURN(0);
}

// VdSwap(buffer, frontBufferFetch, systemWriteback, systemBuffer, systemBufferValue,
//        frontBufferPtr, formatPtr, colorSpacePtr, widthPtr, heightPtr)
// The caller reserves 64 dwords of command buffer at `buffer` for the swap commands and skips
// past them afterwards, so all 64 must be written here: the block is not cleared otherwise,
// and once the command buffer pool wraps it would hold stale commands.
GUEST_EXPORT(VdSwap)
{
    uint32_t buffer = ARG(0), fetch = ARG(1);
    uint32_t n = ++g_swapCount;

    // Texture fetch constant of the front buffer: dword 1 holds the base address (4 KiB units),
    // dword 2 the size (width-1 in bits 0-12, height-1 in bits 13-25).
    uint32_t fetch0 = Load32(fetch), fetch1 = Load32(fetch + 4), fetch2 = Load32(fetch + 8);
    uint32_t address = fetch1 & 0xFFFFF000;
    uint32_t width = (fetch2 & 0x1FFF) + 1, height = ((fetch2 >> 13) & 0x1FFF) + 1;

    if (buffer)
    {
        for (uint32_t i = 0; i < 64; i++) Store32(buffer + i * 4, 0);
        Store32(buffer, 0xC0000000 | (62u << 16) | (kPm4HostSwap << 8));   // type 3, 63 data dwords
        Store32(buffer + 4, kSwapMagic);
        Store32(buffer + 8, address);
        Store32(buffer + 12, width);
        Store32(buffer + 16, height);
        Store32(buffer + 20, fetch0);   // tiling and pitch
        Store32(buffer + 24, fetch1);   // format and endianness
    }
    if (n == 1)
        LOG("gpu: first VdSwap: front buffer %08X, %ux%u\n", address, width, height);
    RETURN(0);
}

// Diagnostics (TRIALS_WATCH, see gpu_watch.cpp): the device's command write pointer.
uint32_t WatchPointerAddress() { return g_interruptData + 48; }

// D3D's wait for the GPU (sub_821349A8) spins on sub_8212BC68 until a GPU-written value
// (here the fence at E001E000, next to the read-pointer writeback) passes its target. On the
// 360 each step burns cycles with db16cyc; recompiled, those are no-ops and the thread spun a
// whole host core (95% busy, 40% of all CPU samples in a profiled ride). Each step now first
// sleeps until that value changes (the CP thread wakes the address after each ring packet
// that changed it), for at most 1 ms, so the title's own timeout and checks still run.
extern "C" PPC_FUNC(__imp__sub_8212BC68);
PPC_FUNC(sub_8212BC68)
{
    uint32_t device = Load32(ctx.r3.u32);
    uint32_t wb = device ? Load32(device + 10896) : 0;
    if (wb)
    {
        g_fenceWaitAddr.store(wb, std::memory_order_relaxed);
        uint32_t* p = GuestPtr<uint32_t>(wb);
        uint32_t seen = *p;
        WaitOnAddress(p, &seen, sizeof(seen), 1);
    }
    __imp__sub_8212BC68(ctx, base);
}
