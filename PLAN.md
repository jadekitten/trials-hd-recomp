# Trials HD on Windows — plan for the rest of the project

Status as of 2026-12-08. See `README.md` for what has been built and how.

## Where things stand

| Area | State |
|---|---|
| Recompiled game code (`ppc/`, `TrialsRecompLib`) | Done. Compiles; 0 unsupported instructions |
| Runtime: kernel, XAM, memory, files, threads, sync | Done. All 188 imports implemented |
| Boot | `Trials.exe` runs into the game's frame loop, no crashes |
| GPU command processor | Done for control packets; command stream parses cleanly (Phase 1) |
| Window / present | Done (Phase 2): D3D12 window presents every swap |
| Rendering | Phase 3 well under way: menus and the first skill game render correctly (deferred lighting, shadows, bloom) and can be played to the finish |
| Audio | Callbacks run, output discarded, XMA not decoded |
| Input | XInput pad merged with the keyboard as controller 0; menus navigate (`XamInputGetKeystrokeEx`) |
| Saves | Content packages map to `userdata/content/`; untested |
| Frame rate | Steady 59.9 presented frames per second, locked to vblank, with or without the window |

The goal is a `Trials.exe` that opens a window, renders the game correctly at
60 fps, plays sound, takes controller/keyboard input and saves progress.

## Phase 1 — Fix the command stream and frame pacing (done 2026-12-08)

Rendering builds on the command stream, so it has to be read correctly first.

1. **Stale indirect buffers.** Some command buffers are read before the game
   has finished writing them (stale words after a cache-flush
   `WAIT_REG_MEM`). Work out what the game uses to decide the GPU is done with
   a buffer: RPTR writeback, `EVENT_WRITE_SHD` fences, or `CP_COHER_*`
   registers. Make the command processor report progress only once it has
   really consumed the buffer, and process ring entries no earlier than
   hardware would.
2. **Wait semantics.** Implement `WAIT_REG_MEM` on registers that change
   asynchronously (vblank status, `COHER_STATUS_HOST`) properly instead of
   timing out.
3. **Frame pacing.** Find why the loop presents only 3–6 frames per second:
   vblank interrupt timing, the swap callback's present-interval logic, or
   GPU waits. Target: 60 swaps per second headless with no wait timeouts.
4. **Packet coverage.** Log every type-3 opcode the game uses and classify
   each one (state, draw, resolve, fence). This list is the renderer's
   to-do list.

**Done when:** a 5-minute headless run has zero overruns and zero wait
timeouts, and holds a steady 60 swaps per second.

### Result

A 5-minute headless run: 59.9 swaps per second on both the CPU (`VdSwap`) and
GPU (swap packet executed) side after loading, 59.9 vblanks per second, zero
misparsed packets, zero wait timeouts, no crashes.

What was wrong:

1. **The "stale" buffers were two threads writing one command buffer.** The
   guest's `GetCurrentThreadId` reads `KTHREAD+0x14C`, which the runtime left
   at 0 for every thread. D3D uses it to tell the device's owner thread from
   other threads (the job pool's texture loaders), which must queue their cache
   flushes instead of writing the command buffer. Fixed by giving each KTHREAD
   its id. This alone raised the frame rate from 3–6 to about 9 per second.
2. **`VdSwap` left its 64-dword block unwritten.** D3D reserves the block for
   `VdSwap` and skips it. That was harmless while the 2 MiB pool was still
   zero-filled and produced garbage after it wrapped. `VdSwap` now writes one
   packet with a private opcode across the block; the CP counts the frame
   when it reaches it.
3. **Ring wrap.** Packets straddling the end of the ring were cut off.
4. **Waits.** `COHER_STATUS_HOST` flushes complete immediately; `WAIT_REG_MEM`
   now blocks properly instead of timing out after 2 ms. The only wait that
   blocks is on memory `0x1B004` (released by the vblank interrupt): the
   per-frame wait, about 16.6 ms, as on hardware.
5. **VBlank timing.** It used `sleep_until`, which is quantised to the 15.6 ms
   system timer; it now uses a high-resolution waitable timer at 59.94 Hz.

### PM4 coverage (renderer to-do list)

Type-3 opcodes the game uses in a 5-minute headless run (boot and menus), with
counts. Type-0 register writes: 5.5 M; type-1: none; type-2 (NOP): 3.4 M.

| Opcode | Packet | Class | Count | Renderer work |
|---|---|---|---|---|
| 22 | `DRAW_INDX` | draw | 391 k | Draw with an index buffer or auto-index (3c) |
| 36 | `DRAW_INDX_2` | draw | 892 k | Draw with inline indices (3c) |
| 27 | `IM_LOAD` | shader | 214 k | Load shader microcode from memory (3b) |
| 2B | `IM_LOAD_IMMEDIATE` | shader | 160 k | Inline shader microcode (3b) |
| 2F | `LOAD_ALU_CONSTANT` | state | 71 k | Load ALU/fetch/bool/loop constants from memory (3a) |
| 3B | `INVALIDATE_STATE` | state | 143 k | Mark cached state dirty (3a) |
| 46 | `EVENT_WRITE` | event/resolve | 18 k (1 per frame) | Resolve EDRAM to memory, probably the front buffer copy (3e) |
| 60–63 | `SET_BIN_MASK/SELECT_LO/HI` | state | 36 k, 18 k ×3 | Binning; can be ignored on PC |
| 21 | `REG_RMW` | state | 18 k | Done |
| 3C | `WAIT_REG_MEM` | sync | 196 k | Done |
| 3F | `INDIRECT_BUFFER` | control | 178 k | Done |
| 45 | `COND_WRITE` | fence | 256 (gamma ramp upload) | Done; use the gamma ramp when presenting (2) |
| 54 | `INTERRUPT` | control | 18 k | Done |
| 58 | `EVENT_WRITE_SHD` | fence | 71 k | Done |
| 48 | `ME_INIT` | control | 1 | Done (ignored) |
| 64 | host swap (written by `VdSwap`) | present | 1 per frame | Present the front buffer (2) |

Not seen yet: `SET_CONSTANT` (constants are written with type-0 packets and
`LOAD_ALU_CONSTANT`), `DRAW_INDX_BIN`, `VIZ_QUERY`, `EVENT_WRITE_ZPD`. Gameplay
on a track may add some; the log's coverage table lists them as they appear.

Wait sites: `COHER_STATUS_HOST` (register `0xA31`, 88 k, never blocks), memory
`0x1B000`/`0x1B004`/`0x1B010`/`0x1B014` (scratch register writeback area; only
`0x1B004` blocks, once per frame), register `0x1973` (twice at boot).

## Phase 2 — Window and presentation (done 2026-12-08)

1. Create a Win32 window and a D3D12 device. D3D12 is the main backend;
   Vulkan is optional later.
2. Turn `VdSwap` into a real present: find the front buffer the game hands
   over and copy it to the swap chain. Before draws work, show a debug clear
   colour per frame.
3. Handle resize, fullscreen, vsync and window close (close routes to the
   game's exit path).
4. Feed keyboard input from the window's message loop. XInput already works.

**Done when:** a window opens, shows something every frame, and closes
cleanly.

### Result

`runtime/window.cpp`: a Win32 window on its own thread with a D3D12 device and
a flip-model swap chain (two buffers, stretched to the window). The CP calls
`Window::OnSwap` when it reaches the swap packet `VdSwap` wrote; the window
thread copies a frame into an upload buffer and copies that to the back
buffer. The game still runs at 59.9 swaps per second with the window, and
every swap is presented (title bar shows 59.9 fps).

- The front buffer is at physical `0x0021F000`, 1280x720, format
  `k_8_8_8_8` (6), endian 0, tiled, pitch 1280. Nothing resolves into it yet
  (its first 4 KiB hold unrelated data), so a debug pattern is shown
  instead. `TRIALS_FRONTBUFFER=1` shows the real buffer through a CPU
  detiler; check the detiler and the endian/channel order once 3e resolves
  into it, then move the copy to the GPU.
- Alt+Enter/F11 toggle borderless fullscreen (checked at 1920x1080); vsync
  on by default (`TRIALS_VSYNC=0` turns it off, with tearing if supported).
- Closing the window waits for the GPU and ends the process. The title has
  no exit path of its own (XBLA titles leave through the dashboard, which
  `XamLoaderTerminateTitle` already maps to process exit).
- Keyboard keys come from the window's messages and are released when it
  loses focus; headless, the global key state is used.
- Not done: the gamma ramp (`COND_WRITE` upload) is not applied; aspect
  ratio is stretched, not letterboxed.

## Phase 3 — Renderer (largest phase)

The Xbox 360 GPU (Xenos) has unified shaders, a 10 MB EDRAM render-target
memory and its own texture formats. Xenia is the public reference for how the
hardware behaves; it is used for documentation of hardware behaviour, not as
code to copy.

### Progress (2026-12-08)

Groundwork for 3a–3c is in `runtime/gpu_state.cpp`:

- The CP now executes `LOAD_ALU_CONSTANT` (constants into the register
  file), loads shaders (`IM_LOAD`, `IM_LOAD_IMMEDIATE`) and decodes draws
  (`DRAW_INDX`, `DRAW_INDX_2`).
- Shaders are keyed by a hash of their microcode; their control flow and
  fetch instructions are parsed (vertex fetch slots/formats/strides, texture
  fetch constants). `TRIALS_DUMP_SHADERS=1` writes the microcode to
  `userdata/shaders/`.
- Each distinct draw configuration is counted and written to
  `userdata/gpu_inventory.txt` every 30 s, with feature totals.

What the menus use (70 s run, 3417 frames, frame rate unchanged at 59.9):

- **13 shaders** (7 vertex, 6 pixel), all small: 9–48 dwords, at most 11
  ALU and 2 fetch instructions. The shader translator can start with these.
- **About 72 draws and exactly 1 resolve per frame.** All draws are
  auto-indexed (no index buffers yet). Vertices come from fetch slot 95,
  where D3D puts `DrawPrimitiveUP` data, as `32_32_FLOAT` (37),
  `32_32_32_32_FLOAT` (38) and `32_32_32_FLOAT` (57).
- Primitives: point list (48 per frame, no colour or depth written:
  purpose unknown, probably safe to skip), triangle list, quad list,
  triangle strip, triangle fan, rect list (the clear and the resolve).
- Textures: `k_DXT4_5` (20) and `k_DXT1` (18) tiled, `k_8` (2) linear
  (256x256, probably the font), `k_8_8_8_8` (6) tiled and linear.
- Render targets: colour format 0 (`k_8_8_8_8`); the frame starts with a
  4x MSAA clear of 4 colour targets and depth, then 2D draws without MSAA.
- The resolve: a rect list in EDRAM copy mode (edram mode 6), copying
  colour target 0 (1280x720, `k_8_8_8_8`, endian 0) to physical
  `0x00220000`, the front buffer. (`VdSwap` passes `E021F000`, the same
  memory in the 4 KiB-offset `0xE0000000` view.)

**3b, first pass (done 2026-12-08):** `runtime/shader_translator.cpp` turns
Xenos microcode into HLSL, compiled with `D3DCompile` (`vs_5_0`/`ps_5_0`) and
cached in `userdata/shader_cache/` by microcode hash. All 13 menu shaders
translate and compile. Supported:

- **Control flow:** exec clauses, conditional execs (bool constants or the
  predicate), predicated instructions.
- **ALU:** every vector op except `CUBEv` and the `PRED_SET*_PUSHv` ops;
  every scalar op except `MUL_PREV2s`, `PRED_SET_INVs` and `PRED_SET_POPs`.
  Includes the `*_CONST_*` forms and `a0`-relative constants.
- **Fetches:** vertex fetches, including mini fetches, in formats 6, 25, 26,
  31, 32, 36, 37, 38 and 57; 2D texture fetches.
- **Exports:** position, interpolators o0-o15, colour targets 0-3, depth.

Not supported yet (at the time; see Phase 3b notes for what is now done):
loops, calls and jumps, relative temp registers, cube and 3D textures,
texture fetch LOD/offset fields, pixel position generation, and memory
export. Each failure names the missing feature in the log and in the
inventory. `tools/xdis.py` disassembles dumped shaders.

Decisions made from the game's own shaders (worth re-checking if output
looks wrong):

- In scalar ops, operand a is the source swizzle's w slot and b its x slot.
- The `*_CONST_*` ops compute constant.a op temp.b, with the temp register
  = (swizzle & 0x3C) | (src3 select << 1) | (opcode & 1). The font shader
  (alpha = `c1.w` × texture alpha) confirms this.
- An export component written by both the vector and the scalar half gets
  1.0, and the scalar relative-destination bit is ignored on exports. Only
  the colourless point-list shader does either.
- Vertex data is read in the shader from guest memory (`xe_memory`, a raw
  buffer over physical memory) using the fetch constants, so no input
  layouts are needed. The plan for 3c is to expose the physical memory
  section to D3D12 directly (`OpenExistingHeapFromFileMapping`).

Next: 3c for auto-indexed draws with slot-95
vertices, 3d for DXT/`k_8`/8888 textures, and 3e for one colour target
plus the resolve to the front buffer. Together they should draw the menus.

### Progress: menus and first track (2026-12-08)

`runtime/renderer.cpp` draws with D3D12. The main menu renders correctly at
59.9 fps and the menus can be navigated with keyboard or pad. A skill game
("Inside the Ball") loads and runs at about 900–980 draws and 19 resolves per
frame without device loss.

Working in a track: shadow maps (`k_16_16` targets), the G-buffer (two
8888 targets: normals and albedo), depth resolves, cube maps, tiled deferred
lighting with scissor, the half-resolution bloom chain and the tone-mapped
composite. The skill game can be played to the finish ("You passed the
track and won the bronze medal").

Fixes that got the 3D scene drawing, each worth remembering:

- **VTE flags:** `PA_CL_VTE_CNTL.VTX_W0_FMT` (bit 10) set means w is a normal
  w; clear means the shader wrote 1/w. `VTX_XY_FMT` (8) and `VTX_Z_FMT` (9)
  mean xy and z were already divided by w. Inverting bit 10 collapsed all 3D
  geometry to the screen centre; the menus (vte 0x300, w = 1) hid it.
- **EDRAM aliasing and MSAA:** the game clears with a 4x MSAA surface of
  half the pitch (640, 4 samples) and then draws at 1x, 1280 wide, over the
  same EDRAM. MSAA surfaces are kept as 1x targets with each sample a pixel
  (2x: twice as tall; 4x: twice as wide and tall), and draws on them scale
  NDC accordingly, so both views share one host target.
- **Constant relative addressing:** the `const_0`/`const_1` relative flags
  belong to the first and second *constant* operand, not to src1 and
  src2/src3. Skinned shaders read bone matrices as `c[a0+n]` in src2.
- **Pixel parameter generation:** with `SQ_PROGRAM_CNTL.PARAM_GEN` (bit 18),
  register `SQ_CONTEXT_MISC.param_gen_pos` (bits 8–15) holds the pixel
  position (`SV_Position.xy`); screen-space passes take `abs()` of it and
  fetch with denormalised coordinates.
- **Scissor:** `PA_SC_WINDOW_SCISSOR_TL/BR` must be applied; the light pass
  draws one full-screen quad per 80x48 tile and relies on it.
- **Depth resolves** (copy source 4+) draw the depth target (now typeless
  `R24G8`) into an `R32_FLOAT` texture, which serves `k_24_8_FLOAT` (23)
  fetches. The copy happens before the depth clear of the same resolve.
  Copy command 3 (`RB_COPY_CONTROL` bits 20–21) means clear only.
- **16-bit vertex components:** x is the low half of the swapped dword.
  Swapping halves broke the shadow maps; the game's fetch swizzles
  (`r1 = f.yxw`) are written for this order.
- **Cube maps:** the fetch dimension is in texture fetch dword 2 bits 14–15
  (3 = cube). Coordinates are (s, t, face) with s, t in [1, 2] as produced
  by `CUBEv` plus `1.5`; faces are 4 KiB-aligned slices.

- **Resolve destination format, exp bias and swap:** `RB_COPY_DEST_INFO`
  bits 7–12 give the destination texture format (the 7e3 lighting buffer
  resolves to 8888 and saturates), bits 16–21 a signed exponent bias (shadow
  maps resolve with +10), bit 24 a red/blue swap. Resolves that change
  anything are drawn (load × 2^bias); the swap is folded into the component
  mapping of textures read from that resolve, so the front buffer stays
  unswapped for presenting.
- **Texture fetch constant fields:** sign modes (dword 0 bits 2–9: unsigned,
  signed, biased 2x−1, gamma) and `exp_adjust` (dword 3 bits 13–18) are
  applied after sampling. `k_16_16`/`k_16_16_16_16` render targets hold ±32,
  so shader output to them is scaled by 1/32; 7e3 targets clamp at 31.875.
- **EDRAM format aliasing:** the game clears its lighting buffer as 8888
  and then accumulates into the same EDRAM as 7e3. When a colour target
  takes over an EDRAM base last used by another format, the contents are
  copied over by value (`Claim`). Without it the lighting accumulated across
  frames until fp16 saturated (alpha stuck at 2048).
- **MSAA resolves:** surfaces kept supersampled are resolved by reading
  sample (x·sx, y·sy); copying the top-left corner made the half-res bloom
  a zoomed ghost.

Debugging tool: press **F12** in the window to capture every resolve of the
next frame to `build/userdata/capture/` (raw, with a header);
`python tools/capture.py` converts them to PNG. During the capture frame each
draw is logged (`capture:` lines) with its state.

Seen once, not reproduced: a guest crash in the menus right after pressing A
(`sub_82592D28+0x203`, guest read at `04000004`, log `work/run107.log`). The
next identical run was fine, so it may be timing-dependent. A second
one-off (`sub_8259AD50+0x2B0`, guest read at 0, right after the first
`XamInputGetState`, `work/run116.log`) also did not come back on rerun.

Shader control flow and addressing, as now implemented:
- `COND_JMP`, `LOOP_START` and `LOOP_END` run as a `while` loop over a program
  counter `xe_pc`: CF instruction n runs when `xe_pc <= n`, and a jump sets
  `xe_pc` and `continue`s. Loop constant `id` (CF word 0 bits 16-20) is
  `xe_loop[id >> 2][id & 3]`: count bits 0-7, aL start bits 8-15, signed
  step bits 16-23. `LOOP_START` jumps to its address when the count is 0;
  `LOOP_END` (bit 21 = predicated break) jumps back to its address while the
  iteration count is below the loop count; aL is saved and restored per loop.
- Relative constants: ALU word 1 bit 29 set means relative to a0 (the
  skinning shaders, which all `MOVA`); clear means relative to aL (only the
  three looping vertex shaders). This used to be the other way round, so
  a0 was ignored in skinned shaders.
- Relative temps (1 pixel shader, no loop or a0 write) read the register
  itself.
- `SET_TEX_LOD` (fetch op 24) sets `xe_lod`; fetches with word 1 bit 29
  (use_register_lod) sample at that level.
- Point lists are expanded by a geometry shader into squares: diameter from
  `oPts.x` (passed as `XEPOINT`) or `PA_SU_POINT_SIZE` (12.4 radius, /8),
  clamped by `PA_SU_POINT_MINMAX`; the sprite coordinate reaches the pixel
  shader's param-gen register zw (`xe_flags` bit 3). The ~195 point-list
  draws per frame in a track write no colour or depth, so they are still
  skipped ("nothing written"); they come with the memexport shaders.

The "Offline warning" dialog before each track is skipped: `xam.cpp`
overrides guest function `sub_820F0568` (the online-state object getter;
byte 8 = offline) and, for the one caller returning to `0x8263BB08`, returns
a copy with the flag clear. Guest functions are weak symbols, so a strong
`PPC_FUNC(sub_X)` in the runtime replaces one and can call `__imp__sub_X`.

Memory export (vertex shaders 67747E5C, 6A934622, CB3ED3F2: particle
vertex processing, drawn as point lists with nothing rasterized):
- The stream constant (`eA` before the index is added; c52 here) is
  x = `0x40000000 | base address in dwords`, y = `0x4B000000` (2^23, so adding
  the index as a float puts it in the low bits), z = `0x4B0xxxxx` with endian
  bits 0-2, format bits 8-13, number format bits 16-18, red/blue swap bit
  19, and w = `0x4B000000 | element count`. `eM<k>` goes to element
  index + k. Trials uses format 32 (`16_16_16_16_FLOAT`), endian 1, four
  elements (32 bytes) per particle vertex, at 0x02C59000; a quad-list draw
  (vs 4B7EA305) then fetches them with endian 2 and swizzles `yxwz`, which
  undoes the half swap.
- Implementation: `g_export` (64 MB default-heap buffer, root UAV u0). The
  renderer finds the stream constant by its signature, gives its base address
  a region, and passes the window in `xe_export`; the shader stores each
  element as guest memory would hold it (`XeSwap(packed, endian)`). Vertex
  fetches whose range lies in a region get address bit 31 and read
  `xe_export_buffer` instead of `xe_memory`. Export draws run with no
  targets and no pixel shader, followed by a UAV barrier. Nothing is read
  back to guest memory.
- Pitfalls hit: HLSL `?:` evaluates both sides (an unbounded root UAV read
  hung the GPU), and fxc crashes ("internal error") on UAV stores reached by
  a `return` inside the program-counter loop, so shaders with jumps `break`
  out and return once.
- Texture fetch constants 16-31 are bound (SRV table of 32, t1-t32); sampler
  registers are `tex & 15`, shared with 0-15.

- Alpha test: RB_COLORCONTROL (0x2202) bits 0-2 function (depth table),
  bit 3 enable; RB_ALPHA_REF (0x210E). Done in the PS epilogue (`discard`).
- Culling: PA_SU_SC_MODE_CNTL bits 0/1 cull front/back, bit 2 CW is front;
  `FrontCounterClockwise = !bit2`. Triangles only (not rect lists/exports).
- VIZ_QUERY (PM4 0x23; dword0 bit 8 = end): draws between begin and end are
  occlusion tests for flares and are skipped (they were the small dark squares).
- Debug aids: `TRIALS_PROBE=x,y` logs every draw that changes that pixel of a
  bound target; `TRIALS_TILES=1` outlines each deferred-lighting tile.

### Deferred lighting tiles and shadow maps (2026-12-08)

- Lighting is 16x14 screen tiles of 80x48 (1280x672), each drawn once per
  frame (vs 190C9F17, scissor = tile, blend ONE/ONE) by one of several pixel
  shader variants picked per tile by the lights touching it: 5D946D27 sun +
  ambient, 9CE79B0C adds a shadowed spot light, others more lights. All tiles
  of one variant share the same constants; the variants differ in texture
  slots (each extra shadow map shifts the rest up one).
- The rectangular blocks were tile-aligned: on flat floor 9CE79B0C tiles came
  out about half as bright as 5D946D27 ones. Both read the sun shadow atlas
  (02959000, 512x1536, 16_16, three 512x512 cascades). Channel 0 is depth
  (casters ps F1706D54, colour mask R). Channel 1 is light transmission: the
  clear writes 1, then ps 5A88EE28 (mask G, blend 04000400 = dst * src colour)
  multiplies in texture colour. Our 16_16 targets are SNORM holding value/32,
  and the 1/32 output scale was also applied to the multiplying source, so
  channel 1 came out 1/1024 instead of 1 and the variants that use it went
  dark. FIXED: the output scale is dropped for modulate blends (src ZERO +
  dest SRC_COLOR, or src DST_COLOR + dest ZERO). Other blends on 16_16 targets
  that use source colour or alpha as a factor would have the same problem.
- Spot-light tiles (fixed 2026-12-09): spot light was cut off at tile edges
  (hard yellow rectangles in Middle Name: Danger). Two translator bugs in
  scalar ops, both found in the lighting shaders:
  - The *_CONST_* scalar ops (42-47) always read src3 as a constant; its
    select bit is part of their temp register number. We treated it as
    temp/constant, so e.g. the depth linearisation read r3.y instead of c3.y
    and every reconstructed position was wrong.
  - Scalar operands are slot w (a) and slot x (b) of src3. The translator
    decoded the component from the raw swizzle and then indexed the already
    swizzled s3, applying the swizzle twice. The spot projection rows came
    out wrong in some variants (C8291294 never drew a light that 0D76597D
    drew), so the same light differed tile by tile.
  Tile-edge brightness steps fell from 3x the background to near it.
  Debug aids: `tilemap3.py`-style maps keyed by shader + c4-c9 (capture now
  logs PS constants for every lighting tile), `TRIALS_NOSPOT=1` zeroes c4 of
  9CE79B0C.
- Fixed on the way:
  - Fetch constant word 3 bit 0 (number format integer): the hardware returns
    the raw integer times 2^exp_adjust. The shadow maps read signed 16-bit
    with exp_adjust -15, i.e. about [-1,1); we applied 2^-15 to an already
    normalised SNORM value. XeTextureSign now un-normalises 16-bit formats.
  - Resolves from 16-bit fixed targets (SNORM, value/32) to 16-bit textures
    carry exp bias 10, which saturated the shadow maps to 0/1; the bias is now
    ignored for that pair (`TRIALS_SNORM_BIAS` overrides, for experiments).
  - A resolve whose destination lies inside an earlier, taller resolve target
    of the same width and format (the atlas's second cascade at 02A59000,
    rows 512-1535) now writes those rows of that texture.
  - `TRIALS_SWAPRG=1` swaps 16_16 resolve channels (leftover experiment;
    the channel order was right).

### Auto exposure (2026-12-10)

- Middle Name: Danger looked washed out (12-18% of the screen clipped to
  white). The tone step (ps E58BF113, modulate blend onto the 7e3 HDR
  buffer) multiplies by a CPU-set constant c0, which was stuck at 4.52 on
  every track. The game reduces the scene 64x64 -> 16x16 -> 4x4 -> 1x1
  (ps A392DAD3) and resolves the result to a ring of three one-row 8888
  targets (043CD000/043CE000/043CF000) that no shader samples: the CPU reads
  them back a few frames later. Resolves only existed as host textures, so
  the CPU never saw a luminance.
- FIXED: pixel 0 of one-row 8888 resolves is copied to a readback buffer and
  stored into guest memory when the frame's fence completes
  (`WritebackResolve`/`FinishWritebacks` in renderer.cpp;
  `TRIALS_NO_WRITEBACK=1` turns it off). c0 now adapts (2.0 on the same
  frame), clipped pixels 0-2% outside explosions. Channel order of the
  written dword (8-in-32 swap of the host RGBA dword) is assumed, not
  checked against the CPU code.
- F12 captures now log `untextured ps c0` for draws without textures.

### Lighting flicker (2026-12-10)

- The back wall of Middle Name: Danger flickered every 2-3 frames (frame
  mean 98 <-> 107 standing still; the 1x1 luminance swung ~25%). The sun
  shadow atlas (0295E000, 512x1536) redraws cascade 0 every frame and
  cascades 1 (02A5E000, rows 512-1023) and 2 (02B5E000, rows 1024-1535) in
  turn. Cascade 0's resolve names the whole atlas as destination (pitch
  512x1536) with a 512x512 rectangle, and we copied all 1536 rows, wiping
  the other cascades on frames that did not redraw them.
- FIXED: resolves copy only the window scissor rectangle (TL 0, BR = size)
  instead of the destination pitch (`TRIALS_FULL_RESOLVE=1` restores the
  old behaviour). This is the "resolve source rectangles" item, for the
  common TL = 0 case.
- That exposed a second bug: textures smaller than their resolve target
  (the 16x16 and 4x4 luminance steps live in 32-texel-pitch targets) were
  bound as the whole target, so UVs spanned padding. They now get a texture
  of the fetch size, copied from the target's top-left corner after each
  resolve (`Resolved::serial`, `CopyCorner`; `TRIALS_NO_SUBRESOLVE=1` turns
  it off). Luminance is now identical frame to frame and exposure adapts
  smoothly (1.66 at the MND start).
- Debug: `TRIALS_EXPOSURE_LOG=1` logs c0 and every writeback per frame,
  `TRIALS_LIGHT_LOG=1` logs lighting-tile variants with their textures and
  every resolve destination per frame; F12 captures log each copy's size.

Still skipped or missing: 3D textures, CF calls, mipmaps, real MSAA
resolves, resolve rectangles with a non-zero top-left corner, CPU readback
of resolves other than the one-row case above.

### Packed-mip base offset (2026-12-10)

- The Settings volume sliders drew as a greenish stripe and a speck. The
  bar (256x8 DXT5) and knob (16x32) have packed mips (fetch constant word 5
  bit 11) and a shorter side of 16 texels or less, so their base level
  already sits in the shared mip-tail tile: 16 texels down for a wide
  texture, 16 across for a tall or square one. FIXED in GetTexture
  (`PackedBaseOffset`, Xenia's GetPackedMipOffset for level 0);
  `TRIALS_NO_PACKED_MIPS=1` turns it off. Other small textures with packed
  mips now load from the right place too.

### Light shafts, fire and smoke (2026-12-10)

Compared against a 360 playthrough on YouTube (Middle Name: Danger, Building Blocks,
Where's the Ground). Base lighting matched; volumetric light shafts, barrel fire and smoke
were missing. They are built by vertex shaders (CB3ED3/6A9346) that write quads through
memory export in batches, each batch drawn with a different VGT_INDX_OFFSET; a second
draw (4B7EA3, quad list) renders them into the half-res effects layer. The offset was
never passed to shaders (SystemConstants.vertexIndexOffset stayed 0), so every batch
read the first input vertices and wrote over the first 100 output slots. Now r0.x starts
at SV_VertexID + VGT_INDX_OFFSET (as on Xenos), vertex fetch uses r0.x as is, and stream
uploads cover maxIndex + offset. Draws per frame on Where's the Ground went 186 -> 462;
flames, smoke and haze show. F12 captures also dump each memory export region
(..._2097152x1_fmt0.raw) and log the export constants. Remaining difference: the 360 looks
a bit hazier/softer (Building Blocks dust, window glow).

Follow-up: the softness was the composite's depth of field and glow (C984E160: lerp to a
blurred copy by distance from a focus depth, plus blur^2 * 0.8 as glow). Its blur pass
(B2496B00) takes 16 taps from one coordinate using texture fetch texel offsets (dword 2
bits 16-30, signed 5-bit half texels), which the translator ignored, so the "blur" was a
copy. Offsets are now applied (2D and 3D; cube fetches ignore them). Backgrounds now go
soft and bright windows glow as on the 360; menus unchanged. Shader cache version 26.
The 360's Building Blocks still shows somewhat more sandy haze in the distance.

### Engine sound vs the 360 (2026-12-10, explained)

Compared with the same YouTube playthrough (Middle Name: Danger start and first jump, port
recorded with TRIALS_AUDIO_DUMP and music volume at 0). On the ground under throttle the
tone balance matches within a few dB per third-octave band (60 Hz-12 kHz), and the faint
engine line rises 110-170 Hz in both. In the air the 360 has a loud harmonic stack (about
100-500 Hz, 15-20 dB above the 1 kHz band) whose pitch swings with throttle taps and
stutters like a rev limiter (also at 99 s and 111 s of the video); the port at the same
jump (same timer, 7.07 s) keeps faint, steady tones near 130/270 Hz, with or without taps.
The decoded XMA engine loops are clean and tonal (context 2: 100 Hz harmonic stack, 48 kHz)
and output rings rarely run empty (per-context counts in TRIALS_XMA_LOG), so the loss is
after decoding: the title's own mixing (voice pitch/volume driven by the bike's state).
Follow-up the same day:
- The title never rewrites a running context's input offset, loop points or loop count,
  so the engine is not granular playback inside one recording.
- Engine contexts 1-3 are read at 21k-50k samples/s, rising with throttle: the title's
  mixer does pitch them. Clients run 187.5 callbacks/s each, as on the console.
- Output rings were often found at 0-1 of 16 blocks: clients render several frames back
  to back when the device asks for a 40 ms chunk, faster than the 1 ms decoder wake. Every
  client callback now tops up all rings first (XmaPump; TRIALS_XMA_NOPUMP=1 turns it off);
  rings stay at 7-9 blocks and empty hits fell from ~150 to ~10 per run. The airborne
  sound did not visibly change, so this was not the cause.
- Resolved: the stack is not the engine. It is the rider's voice. Video frames: 99 s is a
  high jump next to an explosion, 111 s and 77 s are the finish (rider into the tyres),
  68-71 s is riding over the tutorial jumps. The "Voice-over" bank (XACT/Voice-over.xwb,
  225 XMA clips, loaded into memory at startup like the other banks) holds only rider
  sounds: BigAirYell, LandingBreathe{Medium,Heavy}Impact, RiderTakesDamage(Heavy),
  RiderBailOutGasp, RiderSuffering, each in 3 variants. The port requests and plays them:
  crash grunts decode on a free context (Voice-over data matched by the first bytes of the
  submitted buffer, TRIALS_XMA_SRC=1). Voice cues share a 60-frame cooldown (manager
  +0x3CBC8 holds the cue's priority and counts down), so most crash requests are dropped
  on the console too.
- BigAirYell (sub_8260D3F0): after both wheels have been off the ground for 5 frames the
  game traces the bike's ballistic path one step per frame (raycast per step) and sums its
  length; at the hit it yells if the length is over 20 m (float at 0x820BD354). My test
  jumps were predicted at 6.7 m, so no yell was due. With the threshold lowered
  (TRIALS_YELL_TEST=3) the yell cue is requested and its Voice-over clip decodes. The
  port's airborne audio differs from the video because of riding, not decoding.
- Debug switches: TRIALS_CUE_LOG=1 (runtime/sound_debug.cpp) logs voice cue requests with
  the caller, cooldown and result, and the jump predictor's state; TRIALS_XMA_SRC=1 logs
  the first bytes of each XMA buffer a context starts, to look the clip up in the banks
  (data.pak index: u32 magic, u32 index size, u32 count, then 17-byte rows hash, packed,
  unpacked, zlib flag, offset; names at the end in the same order).

### Distance fog and white skies (2026-12-10)

- Outdoor skies were flat white (The Great Wall, Smelling Hazard, The Crow's
  Dojo). The G-buffer clears sky pixels to the level's sky colour and the
  lighting shaders (ps 9CE79B0C and its tile variants) fade every pixel
  toward the fog colour c2 by saturate((distance - c0.x) * c1.x). That step
  uses the scalar SUB_CONST_0 / MUL_CONST_0 ops, and src3's negate bit was
  applied to the constant only: (-start) - distance instead of
  (-start) - (-distance). Fog never applied, so the sky (distance = the far
  plane) kept about 5x the fog colour in the HDR buffer and clipped to white
  in the 8888 resolve.
- FIXED in the translator: the negate bit applies to the temp register of
  the *_CONST_* scalar ops too (Xenia does the same). Shader cache version 24.
  The Great Wall now shows the orange haze of its menu preview, Smelling
  Hazard and The Crow's Dojo a misty grey-blue, and distant geometry fades
  into the fog on every track.
- Found on the way: the tone step's 7e3-as-16_16_16_16 view (colour format
  12, 4x MSAA at half size) is a separate target that Claim copies to and
  from correctly; F12 captures now log each claim.

### 3a. Register state → pipeline state
- Track the GPU register file: render targets (RB_*), depth/stencil, blend,
  rasterizer (PA_*), viewport/scissor, vertex fetch and texture fetch
  constants, ALU/bool/loop constants.
- Build D3D12 pipeline state objects from it, with a cache.

### 3b. Shader translation
- Parse Xenos shader microcode (`IM_LOAD`/`IM_LOAD_IMMEDIATE` packets).
- Translate to DXIL via HLSL, or directly: ALU vector/scalar ops,
  control-flow exec/loop/call, vertex fetch, texture fetch, exports.
- Cache translated shaders on disk by hash so later runs start fast.
- Trials HD has a small, fixed shader set, so coverage can be driven by what
  the game actually uses.

### 3c. Geometry
- `DRAW_INDX` / `DRAW_INDX_2`: index buffers (16/32-bit, big-endian),
  primitive types (including rect lists and quad lists, which D3D12 lacks).
- Vertex fetch: byte-swap and format conversion of vertex streams.

### 3d. Textures
- Untile (Xenos tiled layout) and byte-swap textures.
- Convert formats (DXT/DXN, 8888, 565, 16-bit float, `CTX1`, etc.).
- Cache uploads and invalidate when guest memory is written. Watch-page
  tracking or hashing are the options.

### 3e. Render targets and EDRAM
- Model EDRAM: render targets live there, and resolves (`EVENT_WRITE` with
  copy state) copy them out to textures in main memory.
- Start with the simple approach: one host render target per EDRAM
  configuration, plus resolve copies. Accuracy comes later.
- Handle MSAA resolves and the 7e3 float and 2:10:10:10 formats.

### 3f. Validation
- Compare against reference captures of the real game (screenshots or
  videos) for the menus, a loading screen and a few tracks.
- Add a debug overlay: draws per frame, shader/pipeline cache sizes, missing
  features hit.

**Done when:** the menus and a full track render correctly at 60 fps on a
mid-range PC.

## Phase 4 — Audio

1. **XMA decoding.** The XMA hardware contexts at MMIO 0x7FEA0000 and the
   `XMA*` imports. Decode XMA2 to PCM, using an existing decoder library with
   a compatible licence, and emulate the context state the game polls (input
   buffers, loop points, output write pointer).
2. **Mixer output.** Convert the 6-channel, 256-sample big-endian float
   frames from `XAudioSubmitRenderDriverFrame` and play them through WASAPI
   or XAudio2, with downmix to stereo.
3. **Timing.** Drive client callbacks from the host audio clock instead of a
   sleep loop. Done: callbacks are paced by the WASAPI buffer.
   Checked 2026-12-10 over 100 s rides: exactly 750 frames/s (4 clients x
   187.5), latency 35-45 ms (ring 3-15 ms + device buffer 30 ms, logged in
   the 10 s audio stats line), a few underruns only during track loads.
4. Check that `Music.xwb` playback (XACT) works. Done 2026-12-09: see below.

**Done when:** music and engine/crash sounds play in sync without crackling.

Progress (2026-12-09):
- Mixer output done (runtime/audio.cpp): WASAPI shared-mode stream, 48 kHz
  stereo float (Windows converts to the device format). The title registers
  four render clients (all callback 821E0F50); each adds its frames into one
  mix ring at its own position and the device plays up to the slowest
  client. Frames are 6 channels x 256 big-endian floats, one channel after
  another (FL FR C LFE SL SR), downmixed to stereo. Client callbacks run
  whenever fewer than 4 frames (21 ms) are queued, so the device clock paces
  the title's mixer (timer fallback without a device). No underruns, 60 fps.
- XMA decoding done (runtime/xma.cpp) with FFmpeg's xma2 decoder (LGPL shared
  build in thirdparty/ffmpeg; avcodec/avutil DLLs are copied next to
  Trials.exe). Contexts are commanded with byte-reversed bit masks written to
  0x7FEA1940 (kick/start), 0x7FEA1A40 (lock/stop) and 0x7FEA1A80 (clear); the
  register page is guarded and each access single-stepped so those writes run
  at once. A decoder thread fills each enabled context's output ring (256-byte
  blocks of 16-bit big-endian PCM) from its two 2048-byte-packet input
  buffers, swapping and handing back buffers and following loop points.
  Menus and Tutorial: about 9 contexts busy, 0 decode errors, music and
  effects audible in the mix (harmonic spectrum). Audio is on by default;
  `TRIALS_NO_AUDIO` turns it off, `TRIALS_NO_XMA` skips decoding.
- Music bank checked (2026-12-09): `Music.xwb` is a streaming XACT bank of
  20 stereo 44.1 kHz tracks in WMA v2 (codec tag 3, 8917-byte packets,
  about 192 kbps). The title streams the playing track in 128 KiB reads
  (one every ~5.2 s) and decodes the WMA in its own code, not with the XMA
  hardware, then mixes it like any other voice. Checked against FFmpeg's
  decode of the same entry (scratch script musiccmp.py): correlation
  0.999-1.000, speed exactly 1.0, no dropouts over 32 s; music volume in the
  mix is 0.217. The menu picks a random track each run.
- More debug switches: `TRIALS_READ_LOG=<text>` logs reads (offset, size,
  time) of files whose path contains the text; `TRIALS_XMA_MUTE=1` silences
  the XMA voices (leaves the music); `TRIALS_HWWATCH_RW=1` makes
  `TRIALS_HWWATCH` a read/write breakpoint.
- Debug: `TRIALS_AUDIO_DUMP=<file>` writes the final mix (raw 48 kHz stereo
  float); `TRIALS_XMA_LOG=1` logs decode counts and in-use contexts every 10 s.
  `TRIALS_MUTE=1` plays silence (and no achievement chime) while everything else, the
  dump included, runs as usual. `TRIALS_XMA_RATE=1` (or `=<ms>`) logs how many samples per
  second the title reads from each context, with the lowest/size ring fill seen; with
  `TRIALS_XMA_LOG` the title's own writes to a running context's offsets/loops are logged.
- Context layout: see the header comment of runtime/xma.cpp.
- Loops (2026-12-09): the frame table of the input buffer turns the loop
  bit offsets into sample positions (all of the title's loops so far cover a
  whole sound and end on its last frame, subframe 3). Decoding runs to the
  loop end, the decoder is drained at the end of the buffer (FFmpeg holds
  back the last 4160 samples otherwise, so loops never ended and the title
  restarted the sounds), and the loop region replays from a PCM cache; the
  buffer is kept until the loop count runs out. The decoder thread uses a
  1 ms high-resolution timer. Debug: `TRIALS_XMA_DUMP=<dir>` writes each
  context's output; the engine streams show no discontinuities.
- Known gaps: the loop seam is the decoded start, not the hardware's
  continued overlap (small step at each wrap); a
  command write from a second thread while another thread is single-stepping
  the register page is missed (rare); a few underruns during track loads.
  wmapro-based xma2 decoder, LGPL).


## Phase 5 — Gameplay systems

1. **Input (controller checked 2026-12-11, no physical pad attached).** The
   controller state is passed to the title unchanged (XInput uses the 360's
   XINPUT_GAMEPAD layout), and menu keystrokes (VK_PAD_*) are made from the
   same state. Checked by scripting the pad through the same path a real one
   takes (`GetPad`: TRIALS_PADSCRIPT in menus, TRIALS_RIDE on tracks, both
   now driving sticks, triggers and buttons), with `TRIALS_PAD_LOG=1` logging
   every state the title reads:
   - Tracks: RT alone is the throttle (a ride on RT only finishes at the
     same frame, 1173, as RT + stick up); LT brakes and left stick X leans
     (a one-second press of either changes the run); Start opens the pause
     menu (the game reads it as a keystroke, not from the state).
   - The ride script's sticks and triggers go only to XamInputGetState; its
     buttons also make keystrokes. (Sending everything to the keystrokes
     too turned a held throttle into menu input, so the menu script picked
     the wrong track.)
   - Menus: d-pad and left stick move the selection in both directions, A
     selects, B goes back, Start selects, Back goes back; X and Y raise
     their keystrokes but do nothing on these screens; LB, RB, LT and RT
     raise VK_PAD_LSHOULDER/RSHOULDER/LTRIGGER/RTRIGGER (no visible use on
     the difficulty or track lists).
   Not checked: a physical controller (none connected), rumble.
   Keyboard bindings: item 10.
2. **Saves (round trip tested 2026-12-10).** Trials keeps settings and
   progress in the three title-specific profile settings (63E83FFF/FE/FD,
   1000 bytes each, saved as userdata/profile/<title>_<id>.bin). A copy of
   Trials.exe in work/savetest with its own empty userdata (tools/snap.ps1
   runs it with `SNAP_EXE_DIR`) started at 0 %, no medals. Middle Name:
   Danger was finished for a silver medal (hold throttle, lean forward about
   17.4-20 s); after two restarts the profile still showed Beginner 10.7 %,
   total 0.6 %, 1 silver and the medal on the track. The medal is two bits in
   the 63E83FFF block (offsets 0xD1 and 0xFF); the other two blocks stay
   zero. Finishing the Tutorial records nothing (TrackProgress is not set).
   The game writes the profile after a finish and when a track starts.
   Personal records ("XCONTENT_PERSONAL_RECORDS", trackScore:\record.bin
   and ghost.bin) are for custom tracks only. The result screen's save
   operation (sub_825CF5C8 creates it, update sub_825CF3A0) copies the
   track record's first byte (non-zero for a custom track) to +24, and
   only then shows the save branch: wait 1 s, then sub_825E3848 starts
   the writer task sub_825E4308 (opens the track's existing package,
   writes 408 bytes to record.bin). For built-in tracks the operation
   only shows finish_medal.xur and ends, so no package is ever created
   for them, and best times are not kept locally (Live leaderboards
   only). Traced on a scripted gold-medal finish (18.754 s). Still
   untested: custom tracks (editor save, XamShowDeviceSelectorUI, package
   create) and their records.
   Repeatable rides: `TRIALS_RIDE="<from>-<to>:<keys>;..."` drives
   controller 0 by rider frame (T throttle, F/B lean, K brake);
   `TRIALS_RIDE_LOG=1` logs the frame count. Middle Name: Danger finishes
   with "1-100000:T;701-771:F" (sometimes 700), though slow frames can
   shift the outcome. Fresh test folders: work/savetest, work/savetest2.
3. **System UI stubs:** sign-in, storage device selection and message boxes
   should either be skipped cleanly or shown as simple native dialogs
   (achievements: item 7).
4. **Online/leaderboards:** stub as offline. Out of scope beyond not
   crashing.
5. **Track editor:** check that it works and that saved tracks persist.

6. **Downloadable content (done 2026-12-10).** runtime/content_package.cpp
   finds STFS packages of content type 00000002 for 5841095A (search roots in
   README "Running"), XamContentCreateEnumerator lists them, and
   XamContentCreateEx extracts a package once to userdata/dlc/<file>/ (marker
   `<file>.extracted` holds a version, size and time) and mounts it as the
   requested device (the game uses `content:` and reads `content:\pack.pak`
   and `pack<N>.xus`). XamContentDelete never touches DLC. Both packages
   (Big Pack, Big Thrills) extract byte-exact against a Python reader; their
   tracks show in the lists ("Ode to Joy" in Beginner, Chessboard, Rooftop
   Rush, Aftershock, Bounce Castle, The Great Wall, Boot Camp, Underwater in
   Easy, ...), and Ode to Joy plays. Only read-only (one hash table copy)
   packages are tested; chained (non-consecutive) blocks follow the
   level-0 hash tables but no package here uses them.

7. **Achievements (2026-12-10).** The game awards through its own manager
   (sub_8262D870(manager, user, id, force), manager = *(*(8276A3FC) + 124)),
   which keeps a bit mask of awarded ids and sends them with
   XUserWriteAchievements = XMsgStartIORequest(app 0xFB, msg 0x000B0008,
   overlapped, {count, list of {user, id}}, 8). runtime/achievements.cpp reads
   the title's XDBF (resource section 5841095A: 12 achievements, 200G) and each
   DLC package's spa.bin (Big Pack: 15, Big Thrills: 18 = 300G); as on the
   console the largest table installed wins, with every package's pictures.
   Unlocks are saved in userdata/achievements/5841095A.txt (id and FILETIME).
   XamUserCreateAchievementEnumerator returns XACHIEVEMENT_DETAILS with the
   strings after the items and 0x20000 set on unlocked ones.
   runtime/overlay.cpp stands in for the console's UI: a pop-up ("Achievement
   unlocked / 15G - Name", the picture, a chime) for five seconds, and the
   achievement list (XamShowAchievementsUI, or F9), drawn with GDI+ and blended
   over the frame by window.cpp. The list takes the controller (the game sees
   nothing pressed until the closing button is released) and sends XN_SYS_UI.
   `TRIALS_ACHIEVEMENT_TEST=<id[,id]>` makes the game award ids through its own
   function 25 s after start.

8. **Track locks (test switch).** Before starting a track the menu asks the
   progress record (game + 108) sub_825E5A78(progress, track, -1) "track
   unlocked" and sub_825E5AF8(progress, difficulty) "difficulty unlocked"; the
   bike screen asks sub_8263A858 "bike locked" (bit in progress word +76) and
   sub_8263A490 "bike barred by the track's class". `TRIALS_UNLOCK_ALL=1`
   answers all four so any track can be started with any bike; nothing is
   written to the progress data, and the list still labels the tracks
   "Locked". Used to test every DLC track.

9. **DLC track sweep (2026-12-10).** With `TRIALS_UNLOCK_ALL=1` every DLC
   track was started from its list and ridden for a few seconds: Easy 7-14
   (8 tracks), Medium 12-36 (25, Workshop of Secrets to The Crow's Dojo; the
   list ends at 36), Hard 9-32 (24, Wheels of Misfortune to High Voltage) and
   Extreme 4-8 (5, Greatest Hits to Blast From the Past). All load, show the
   right name and preview, ride, and log no errors. Two Medium runs lost
   their screenshots and were repeated (1 Bit Trip, House of Horrors).

10. **Keyboard bindings (2026-12-10).** runtime/keymap.cpp reads
   `userdata/keys.ini` (written with the defaults when missing, re-read when
   it changes): every pad input of controller 0 (now with X = X, Y = Y,
   LB/RB = Q/E), the window hotkeys and the achievement list's keys. Tested:
   a rebound A (Z), Y opening Track Highscores, and LB/RB switching its tabs.

**Done when:** a new save can unlock and finish several tracks, quit, restart
and keep its progress.

## Phase 6 — Correctness and performance

1. **Instruction tests (done 2026-12-10).** `tests/insn/run.bat` (no game
   files, no window): `gen_tests.py` encodes 181 tests and computes the
   expected results with its own Python model of the ISA;
   `XenonRecomp --insn-tests` recompiles them through the normal code path;
   `runner.cpp` sets registers/memory, runs each one and compares.
   `run.bat --selftest` corrupts every expected value and checks each test
   then fails (181/181). Covers every instruction added for Trials, the
   changed `vcmpbfp`/`vcmpgtuh.`/`vpkd3d128`/`vupkd3d128` (float16_2) cases,
   and physics-relevant math: vector multiply-add/sub, dot products,
   `vperm`, `vrlimi128`, float/int conversions, scalar `fmadd`/`fmsub`/
   `fnmsub`/`fmadds`, `frsp`, `fctiwz`, `fctidz`, `fsel`.
   Found and fixed: vector multiply-add (`vmaddfp`, `vmaddfp128`,
   `vmaddcfp128`) and `vnmsubfp(128)` did a separate multiply and add, so
   results could differ from the hardware's single rounding in the last bit
   (1157 sites in the game). They now use FMA. Also fixed: `vcmpbfp.`
   warned "no comparison generated" during recompiles.
   Not checked: estimate instructions (`vrefp`, `vrsqrtefp`, `vexptefp`,
   `vlogefp`, `fres`, `frsqrte`), where the port is exact and the hardware is
   an estimate; rounding of float-to-half packing (only exact values and
   the clamp are tested); dot-product rounding order; `blrl`.
2. **Physics determinism.** Compare replays and ghost runs with the original
   (track times on recorded inputs) to catch subtle float or rounding
   differences.
   Started 2026-12-10: rides can now run with no window.
   `work/headless_ride.ps1` (TRIALS_HEADLESS + TRIALS_MUTE in work/savetest2)
   drives the menus with `TRIALS_PADSCRIPT="<seconds>:<buttons>;..."`
   (A B X Y U D L R S=start K=back, held 150 ms; while set, controller 0
   ignores the real keyboard and pad) and the ride with TRIALS_RIDE.
   With TRIALS_SAVE_LOG the finish logs the exact rider frame. Middle
   Name: Danger with "1-100000:T;701-771:F" finished at rider frame 1173 in
   3 of 3 runs on the FMA build, so the port is repeatable run to run.
   Still to do: compare against the 360 (recorded times/replays).
3. **Profiling (done 2026-12-10, headless).** `TRIALS_PROFILE="<start s>,<duration s>"`
   (runtime/profiler.cpp) samples every thread that used CPU since the last
   tick (~2 ms) and writes `userdata/profile_report.txt`: busy share per
   thread and the hottest functions (self time, from Trials.pdb, which must
   sit next to the exe). Samples in wait calls count as idle.
   Profiled ride (Middle Name: Danger, scripted, headless): one guest thread
   was 95% busy, 40% of all samples in sub_8212BC68/sub_821349A8, D3D's
   wait for a GPU fence (the CP writes it at E001E000). On the 360 each poll
   step burns cycles with db16cyc; recompiled it spun a whole host core.
   Fixed: the step sleeps (WaitOnAddress, at most 1 ms) until the fence
   value changes, and the CP thread wakes it after each ring packet that
   changed it. That thread dropped to 13.5% busy and total CPU use roughly
   halved; the ride still finishes at rider frame 1173, 59.9 swaps/s, no
   wait timeouts. Nothing else is hot: the rest is a few percent each,
   mostly lock and wake overhead in the kernel wait path (item 4). Headless
   runs do not include the renderer; profile a windowed run when windows
   are allowed again.
4. **Threading.** Remaining overhead after item 3: SRW lock acquire
   (~12% of samples, spread over many threads), condition-variable sleeps,
   thread alerts, and the CP thread's idle polling (ZwYieldExecution). Not
   urgent: the game uses well under one core.
5. **Track-load crash (fixed 2026-12-08).** Loading Beginner "Middle Name:
   Danger" crashed in about 3 of 5 runs (null read in sub_8259AD50, a string
   compare). Cause: the XMA stubs. The title numbers each XMA context
   (physical address - base) / 64, with the base read (lwbrx) from the
   decoder register 0x7FEA1800, and stores the voice at that index in its
   table at 0x8272BE00 (sub_821C5008). Our XMACreateContext allocated contexts
   anywhere and the register was 0, so the index was wild; the table write hit
   the text pointer of the shared empty string (0x8276AD00), and the next
   string compare crashed. XMA contexts now come from a fixed 320 x 64-byte
   pool whose physical base is written to 0x7FEA1800 at startup
   (`XmaInit` in audio.cpp). Five of five loads pass. Found with the new
   `TRIALS_HWWATCH=<guest address>` switch: a CPU data breakpoint on every
   thread that logs each write with its host backtrace and source line.

## Phase 7 — Packaging

1. **Release build (done 2026-12-10).** `Trials.exe` finds the game from the
   command line, `game_path` in settings.ini, or a `game` folder next to the
   exe or one level up, and shows a message box if it finds none. A fresh
   checkout configures without `ppc/` (only the tools build until
   `regen.sh` has run), `FFMPEG_DIR` can be overridden and is checked, and
   `regen.sh` creates `work/image.bin` itself. `tools/make_dist.ps1` copies
   your own build (exe, pdb, FFmpeg DLLs) into `dist/TrialsHD/` (own use
   only: it contains code derived from the game). `tools/make_source.ps1`
   packs only the project's own files into `dist/trials-recomp-src.zip`
   (58 files; no game data, `ppc/`, generated config or XenonRecomp clone).
2. **Setup guide (done).** `SETUP.md`: requirements, cloning XenonRecomp at
   ddd128b and applying the patch, unpacking, building, playing, DLC
   folders, settings, saves and logs.
3. **Settings file (done).** `userdata/settings.ini` (runtime/settings.cpp),
   written with comments on first run, missing entries added later:
   game_path, fullscreen, window_width/height, vsync, audio_device (part of
   a device name; trials.log lists them), volume, mute, achievement_sound.
   `TRIALS_<NAME>` environment variables override it. Key bindings stay in
   keys.ini.
4. **Crash reports (done).** A crash, abort or fatal error also writes
   `userdata/crash_<date>_<time>.txt`: the report, host backtrace and the
   last 300 log lines. `TRIALS_CRASH_TEST=1` crashes a thread after 5 s to
   check it (verified headless).
Verified 2026-12-11 with windowed, muted runs (`tools/snap.ps1` has a new
`rect` step that prints the real window size): default 1280x720 client;
window_width/height 960/540 gives a 960x540 client; fullscreen = 1 starts
borderless at 1920x1080 covering the monitor; audio_device = Headphones
picks that device (logged); volume = 30 cuts the output peak to about a
third (0.092 vs 0.265, measured from TRIALS_AUDIO_DUMP). Fresh-checkout build (2026-12-11, in a new folder): unpacked
`tools/make_source.ps1`'s zip and followed SETUP.md step by step. Offline:
XenonRecomp and its six submodules were cloned from the local copy (same
commits) instead of GitHub, and FFmpeg was copied from thirdparty/. The
patch applies cleanly to ddd128b; configure prints the empty-ppc/ notice and
builds only the tools; `regen.sh` needs one pass (0 unrecognized
instructions, 0 switch errors); `ppc/` and `config/Trials.toml` are
byte-identical to the main tree; Trials builds with no errors; the
instruction tests pass (181/181); `build\Trials.exe` with no arguments finds
`game\` one level up, creates settings.ini and runs. The headless scripted
ride finished at rider frame 1173, the same as the main tree (on the second
launch: on the very first launch of a new profile the fixed-time menu
script lands elsewhere). Repeated online the same day from the repository's
files: XenonRecomp and its submodules cloned from GitHub (same commits as the
local copy), FFmpeg downloaded with SETUP.md's `curl` line (the BtbN link now
redirects to the FFmpeg-Builds organisation and still works); same results:
identical `ppc/`, clean build, 181/181 tests, FFmpeg n8.1.4 decoding XMA, ride
finished at frame 1173 (on the profile's third launch). SETUP.md now gives the
exact FFmpeg download commands and the right path of `Music.xwb`.

5. **Installer (2026-12-12).** `Install.bat` opens `tools/installer/Installer.ps1`,
   a WPF window (Windows PowerShell 5.1, nothing extra to install) in four
   pages: requirements (64-bit Windows, AVX2, Visual Studio C++, clang-cl,
   CMake/Ninja, Git Bash, Python 3, disk space; each missing one links to its
   download), the game (finds the package and DLC next to the project folder
   by reading STFS headers, or browse; install folder; desktop/Start menu
   shortcuts; fullscreen), install (seven steps with a progress bar, ninja
   [n/N] and download progress, elapsed time, the log behind Show details,
   Cancel / Try again), and done (Play, Open folder, controls). The work runs
   in a background runspace; each step is skipped when its result is there,
   so re-running after an update or failure continues. It copies Trials.exe,
   its DLLs, the game files and the DLC (in the `dlc\<name>\5841095A\00000002`
   layout) to the install folder; the log is `work\install.log`.
   `-Auto -Package -Dest [-ExitWhenDone]` runs it unattended (testing also
   has -SnapDir, -ShortcutDir, -XenonRecompUrl, -FfmpegUrl).
   Tested in a new folder (XenonRecomp pre-cloned from the local copy, FFmpeg
   from the local zip through the installer's own download code, no network):
   every step ran, about 2 minutes on this PC (i9-12900K); the installed game
   boots headless, reads both DLC packs and its settings; a second run skips
   all steps; a failed download shows the error page and exits with 1. Not
   tested: a real download inside the installer, Cancel, and the shortcuts on
   the real desktop and Start menu (tested in a scratch folder).
6. **Release zip (2026-12-12).** `tools/make_release.ps1` builds
   `dist/TrialsHD-Installer-<version>.zip` (one `TrialsHD-Installer` folder):
   the project at HEAD (`git archive`), XenonRecomp at ddd128b with its
   submodules and the patch applied (marked by `TRIALS_BUNDLED.txt`, so the
   installer skips the clone), the FFmpeg LGPL shared build, a
   THIRD-PARTY-NOTICES.txt and READ-ME-FIRST.txt. No game files or generated
   code. The build tools cannot be bundled (Visual Studio's license forbids
   redistribution), so the installer's first page has **Install missing
   tools**: winget installs `Microsoft.VisualStudio.2022.BuildTools` (VCTools
   workload with recommended components, clang and CMake), `Git.Git` and
   `Python.Python.3.12`; an existing Visual Studio without clang-cl or CMake
   gets them through the Visual Studio Installer (`setup.exe modify`). PATH is
   re-read from the registry afterwards. Tested with `-PretendMissing` and
   `-ToolsDryRun` (the commands are logged, not run) for both paths; the real
   tool installs were not run on this PC, which has all the tools.

## Risks

| Risk | Impact | Mitigation |
|---|---|---|
| Renderer scope (shaders, EDRAM, texture formats) | Largest effort; can stall the project | Drive coverage from the game's actual shaders and formats; reference Xenia's hardware docs |
| Untested recompiled VMX instructions | Wrong physics or visuals that are hard to trace | Tested (Phase 6 item 1); estimate instructions and half-float rounding still unchecked |
| XMA decoder availability and licence | No music or sound effects | Evaluate decoder options at the start of Phase 4 |
| Frame pacing tied to vblank and interrupts | Wrong game speed | Pacing is locked to a 59.94 Hz vblank, with or without the window; on displays above 60 Hz frames are presented once each, so check smoothness in play |
| Kernel structures the runtime leaves zeroed (as the thread id was) | Subtle multithreading bugs | Fill the KTHREAD/KPCR fields titles read; `TRIALS_WATCH` finds command buffer races |

## Suggested order

Phase 1 → Phase 2 → Phase 3 (in the order 3a, 3c, 3b, 3d, 3e), with Phase 4
in parallel once Phase 2 is done → Phase 5 → Phase 6 → Phase 7.

Phase 4 (audio) and Phase 5 (input and saves) are independent of the
renderer and can run alongside it.
