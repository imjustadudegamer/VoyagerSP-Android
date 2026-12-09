# EF2 → SP performance study

Study of how the Elite Force II Android port (`EF2_Android_WIP`) removed its
per-frame CPU cost, and what of that record applies to the Voyager Elite Force
single-player GLES3 port (the **SP port**).

> **Implementation status:** the top of this plan (items 1–5 and 8) is
> implemented on branch `agent/perf-plan`. Per-item status, estimates and the
> device verification matrix are in
> [`EF2-PERF-PLAN-STATUS.md`](EF2-PERF-PLAN-STATUS.md); the renderer-side
> contract is `renderergles3/AUDIT.md` §5l and `renderergles3/LAUNCH-TEST.md`
> §2e.

| item | value |
|---|---|
| EF2 tree read | `/home/adam/Desktop/PORTS/EF2_Android_WIP`, HEAD `1ff4baf` (2026-11-19) |
| SP tree read (baseline) | this worktree, HEAD `c101c97` (1.3.9-gles3c) |
| SP tree read (live main, read-only) | `/home/adam/Desktop/PORTS/VoyagerNX_Android/android-port-Single-Player`, HEAD `a02961f` (1.3.9-gles3d + videoMap seam, 2026-12-09 16:33) — **round 4 landed while this study was being written**; see §7 |
| profile studied | SP 1.3.13, Adreno 740, debug build, simpleperf app-mode, 8 s / 33,312 samples, kernel symbols resolved |
| method | read the EF2 docs, the handover/evidence record, the EF2 renderer, the perf harnesses; read the SP GLES3 backend and the shared `renderervk/` front end; no device, no build, no launch |
| renderer studied | `cl_renderer gles3` / `librenderer_gles3.so`; the Vulkan SP renderer is referenced only to mark non-transfer |

**Evidence labels used throughout.**

* **[SP-measured]** — the supplied SP simpleperf capture (§1).
* **[EF2-measured]** — a number quoted from an EF2 capture row or document, with
  its path and the quoted row.
* **[EF2-doc]** — an EF2 design statement without a capture row.
* **[derived]** — arithmetic over measured percentages; the arithmetic is shown.
* **[inference]** — a mechanism proposed from the numbers, not directly observed.
* **[unknown]** — the record is silent; do not treat as fact.

Nothing in this document was measured on a device by this study. Every claim
that is not labelled is either a source quote or arithmetic over a quote.

---

## 0. Executive answer

The SP port's CPU is not short of scene work. At 60 fps / 16.7 ms frames the
process uses ~79 % of one core ≈ **13.2 ms CPU per frame [derived]**, and
**70.1 % of all samples are kernel time** on `SDLThread` — which is also the GL
thread, because the GL3 backend forces `r_smp 0` (see §2.6) — with the GPU at
30 % busy **[SP-measured]**. The kernel rows are the signature of a driver
allocating, mapping, zeroing and cache-cleaning memory **per buffer write**:
`__pi_dcache_clean_poc 12.19 %`, `__pi_clear_page 12.05 %`,
`memcpy_opt 8.91 %`, the VMA walkers `find_vma_from_tree/get_vma 4.36 %`,
`unmap_page_range 2.05 %`, `__flush_tlb_range 1.28 %` **[SP-measured]**.

EF2 measured the same pathology on the same class of hardware and fixed it:

> *"The ring's per-send price is the allocation: `glBufferData' with the batch's
> own size hands the driver a fresh block 220 times a frame, and the stall is
> size-independent (a 12-vertex send cost 11.8 ms)."*
> — `docs/RENDERER.md:189` **[EF2-doc]**

> *"`[BE:send] sum=723374us batches=3552 first=239us mid=723135us`"*
> — `docs/RENDERER.md:173` **[EF2-measured]**

The fix is a store allocated once and written through a persistent mapping, so a
batch costs a `memcpy` and **no driver call**. EF2's device row after the fix is
`sum≈5–7 ms per 1000 ms window` over `10–18 k` batches, i.e. ~0.4–0.6 µs per
batch (`[BE:send] window=1000ms batches=13285 … sum=5456us … arena=2 fall=0`).

**This is also the SP port's most likely root cause, and round 4 (`b645505`,
merged `5aa95a2`, main `a02961f`) has just ported exactly that mechanism**:
three rotating stores, `GL_EXT_buffer_storage`, one fence per frame, mapped
writes. The capture predates round 4, so the first action is not another
optimisation — it is to **re-profile round 4 and A/B `r_tessMap 0/1`** to see
whether the 45 % of samples named above actually collapse.

What remains after the store is verified is a smaller but real list:

1. **Driver-call volume per draw.** Before round 4 the GL3 backend issued ~45
   calls per draw (state, uniforms, attributes, three buffer writes). The store
   removes the three buffer writes, not the rest; EF2's `GL_State` diff,
   `GL_Bind` cache and uniform cache are the model for the rest.
2. **World geometry is still streamed every frame.** The shared EF1 front end
   already has a static world VBO builder (`renderervk/vk_vbo.c`, used by
   Vulkan) but the GLES3 target deliberately does not compile it and
   `vk_alloc_vbo()` returns `qfalse` (`gl3_backend.c:3614`). EF2's GLES3 static
   arena covers only a narrow iterator class, so the EF1 builder is the better
   donor.
3. **Frame-loop policy.** EF2 caps at 60, forces swap interval 0 on Android,
   sleeps the exact sub-millisecond remainder with `Sys_SleepUsec`, pumps events
   at 5 kHz, polls the pad at 1 kHz, and reads a monotonic clock. The SP port
   now caps at 60 (round 4) but still uses the EF1 `NET_Sleep`/`gettimeofday`
   loop and an unthrottled pad poll.

The rest of the EF2 optimisation record is either **already present** in the SP
port (program binary cache, declared-sampler binds, screenmap 1/16, bloom order),
**not applicable to EF1's data or front end** (hwtex transcode, dynamic-lightmap
staging, 2D spans, tiled MSAA policy), or **a wall-clock lever, not a CPU
lever** (render thread).

---

## 1. The measurement: what the profile says and what it does not

### 1.1 Supplied rows

```
DSO      kernel 70.12%  libc 10.39%  libGLESv2_adreno 9.06%
         librenderer_gles3 5.20%  libmain 1.41%;  SDLThread 97.54%
kernel   __pi_dcache_clean_poc 12.19%   __pi_clear_page 12.05%
         memcpy_opt 8.91%   find_vma_from_tree 2.25%   get_vma 2.11%
         unmap_page_range 2.05%   spinlocks ~3.6%
         __flush_tlb_range 1.28%   do_handle_mm_fault 1.03%
other    GPU ~30% busy; frames 16.3 ms; 60 fps cap; debug build
```
**[SP-measured]**

### 1.2 Derived per-frame budget

79 % of one core over a 16.7 ms frame = 13.2 ms CPU/frame. Applying the sample
shares to that 13.2 ms (arithmetic only, not a second measurement):

| row | share | ms/frame [derived] |
|---|---:|---:|
| `__pi_dcache_clean_poc` | 12.19 % | 1.61 |
| `__pi_clear_page` | 12.05 % | 1.59 |
| `memcpy_opt` | 8.91 % | 1.18 |
| `find_vma_from_tree` + `get_vma` | 4.36 % | 0.58 |
| `unmap_page_range` | 2.05 % | 0.27 |
| spinlocks | 3.60 % | 0.48 |
| `__flush_tlb_range` | 1.28 % | 0.17 |
| `do_handle_mm_fault` | 1.03 % | 0.14 |
| **named kernel subtotal** | **45.47 %** | **6.00** |
| libc (all) | 10.39 % | 1.37 |
| libGLESv2_adreno | 9.06 % | 1.20 |
| librenderer_gles3 | 5.20 % | 0.69 |
| libmain | 1.41 % | 0.19 |

The remaining ~25 % of kernel samples are not named in the supplied rows
(syscalls, scheduler, binder, futex, KGSL submission) — **[unknown]**.

### 1.3 Why the rows mean "per-send allocation", not "too many bytes"

The named set is exactly what a graphics driver does when it cannot write into
storage the GPU may still read: allocate a replacement block
(`__pi_clear_page` zeroes it), map/unmap it (`find_vma`, `get_vma`,
`unmap_page_range`, `__flush_tlb_range`, `do_handle_mm_fault`), copy into it
(`memcpy_opt`, `__pi_dcache_clean_poc`), and clean the CPU cache before the GPU
reads it.

The size-independence is the decisive EF2 measurement: a **12-vertex** send cost
**11.8 ms** while the batch was being re-specified per send
(`docs/RENDERER.md:189`). If the cost were bytes, a 12-vertex batch would be
free. Therefore the SP cost scales with the **number of buffer writes**, not
with vertex count — which is why the fix is "stop writing through the driver",
not "send fewer vertices".

EF2's pre-fix row also shows the shape: the first send of a window is cheap and
the rest stall — `first=239us mid=723135us` over 3,552 batches
(`docs/RENDERER.md:173`). Storage that was free at the start of the window is in
flight by the middle of it.

**Count arithmetic [inference].** SP's GL3 backend issued three buffer writes
per draw before round 4: vertices (`gl3_backend.c:3205` →
`glBufferSubData(GL_ARRAY_BUFFER)`), indices (`:3326`), uniform block (`:3385`).
At a comparable 150–220 draws/frame (EF2's `[BE:ds]` rows show
`batchN=95.6/frame`, `drawN=206.4/frame` at 120 fps; SP's own 2D row shows
30–122 2D draws/frame), that is ~450–660 sends/frame. The 6.0 ms of named
kernel cost divided by 450–660 sends gives **~9–13 µs per send**, entirely
consistent with EF2's ~15–200 µs class. **This is an inference; the SP capture
does not contain a send count.** Round 4 should make it testable.

### 1.4 What the profile does **not** say

* It does **not** give SP's draws/frame, batches/frame or vertex bytes/frame.
  The 150–220 figure above is borrowed from EF2 and SP's 2D counter, not
  measured for this frame. **[unknown]**
* It does **not** attribute the 70 % kernel time to a call site. `SDLThread` is
  one thread doing simulation, front end and submission. The kernel symbols are
  the only mechanism evidence.
* It does **not** include a baseline (release build, `r_tessMap 0`, MSAA off,
  different map). All deltas below are therefore expected-value ranges, not
  measured wins on SP.
* The 30 % GPU figure is from the same 8 s window, but the mobile GPU counter's
  sampling method is not recorded here. **[unknown]**
* The build is a debug variant, but **not** an `-O0` build: the SP CMake targets
  pass `-O2 -fomit-frame-pointer` for `libmain`, `librenderer_vulkan` and
  `librenderer_gles3` (`src/CMakeLists.txt:233`, `:332`, `:414`). The DSO shares
  are therefore codegen-representative; debug logging and symbols are the main
  differences from a release-config build.

### 1.5 Hypotheses the record argues against

| alternative | why it is unlikely | status |
|---|---|---|
| UI redraw is the cost | EF2's `PERF-REPORT.md:24` measured UI redraw ~20 % **of app CPU on Vulkan**; in the SP profile `libmain` is 1.41 % and `librenderer_gles3` 5.20 %. The UI is not where 70 % of kernel time can live. | rejected for this capture |
| Collision / skeleton / game logic | Would appear as user-time in the game DSOs; `libmain` is 1.41 %. EF2's collision ~10 %/skeleton ~10 % findings are Vulkan-era CPU shares, not kernel allocator time. | rejected for this capture |
| GPU wait / vsync | GPU is 30 % busy and frames are 16.3 ms with a 60 cap; the process is burning CPU, not blocking on the GPU. | rejected |
| Texture upload per frame | SP has no dynamic-lightmap upload path (grep: no `R_UploadDynamicLightmaps` in `renderervk/`); texture uploads happen at registration (`vk_upload_image_data`, `gl3_backend.c:2589`). Unless the tricorder videoMap is on screen every frame, this cannot be 70 %. | rejected as the main cost; see §2.8 |
| MSAA resolve | MSAA is GPU work; the GPU is at 30 %. It could add bandwidth but not kernel allocation rows. | not the main cost; still worth an A/B (§6) |

---

## 2. The EF2 optimisation inventory

Legend for **transfer**: `TRANSFER` (mechanism ports as-is),
`ADAPT` (concept ports, EF1 shape differs), `NO` (does not apply), `ALREADY`
(SP already has an equivalent), `UNKNOWN` (record insufficient).

Legend for **class**: `A` = architectural (front end, data path, threading,
asset pipeline), `B` = backend-local (a change confined to the renderer's
submission layer), `P` = policy/shared engine code (frame loop, input, clock).

### 2.1 Master table

| # | technique | problem it solves | EF2 mechanism (file:line) | evidence | class | transfer |
|---|---|---|---|---|---|---|
| P1 | fixed-size tess ring, one upload per batch | per-send `glBufferData` allocation | `tr_vbo.c:519-560`; 8 ring slots `:43`, VBO/EBO allocated once `:458-460` | `sum=723374us batches=3552` before; `docs/RENDERER.md:171-173` | B | ADAPT |
| P2 | fresh-orphan ring shape (default) | writing into storage the GPU last read stalls the writer | `tr_vbo.c:534-545`; `r_tessFresh` default 1 `:527` | Mali A/B `47,093` vs `381,283 µs/window` (`tr_vbo.c:534`) | B | ADAPT |
| P3 | persistent mapped store, 3 frames, fences | per-send driver allocation/map/cache-clean | `tr_vbo.c:1082` map pair; `:1193` frame open; `:1173-1190` fence wait / `:1437` plant; `:1491` send; `docs/RENDERER.md:189` | `arena=2 fall=0 sum≈5–7 ms/1000 ms`; `sum=723374us` before | B | **ALREADY (round 4)** |
| P4 | store sized by measured frame demand | fixed 2 MiB store spilled 16 % of batches to the ring | `tr_vbo.c:118-136`, `:1307-1314`; growth to 64/32 MiB | `window=1007ms batches=31167 … fall=7729`; `fall=10055`; 10,988–11,795 minor faults/s (`docs/RENDERER.md:177`) | B | ADAPT (SP cap is 8 MB) |
| P5 | append-only sub-data fallback when map refused | no extension ⇒ ring's two orphans a batch | `tr_vbo.c:1316-1460` (`s_arenaMapped` false path), `docs/RENDERER.md:181` | PC capture `arena=0` at 2 writes/batch (`docs/RENDERER.md:201`) | B | **ALREADY (round 4)** |
| P6 | one VAO per store, attribute base per batch | a VAO sharing stores reads a store the frame did not write | `tr_vbo.c:1118-1130`; `docs/RENDERER.md:183-185` | control `arena_store_harness` (doc) | B | ADAPT (SP re-points per draw) |
| P7 | base-vertex draws; multi-draw | driver calls per attribute and per record | `tr_vbo.c:1046-1063`, `1023-1045`, `:1821`, `:1935` | no capture row; `r_tessLocal` default **0** because it regressed on Mali (`tr_vbo.c:971-974`) | B | ADAPT with caution |
| P8 | static world vertex arena | same world bytes uploaded every frame | `tr_vbo.c:765` gate, `:884` bake, `:1023` local draw; record hook `tr_surface.c:382,605`; `docs/RENDERER.md:193` | gate counts: `batches=24964 … st=1080 … gi=12148 gd=5856`; no A/B win quoted | A | ADAPT (narrow class) |
| P9 | 2D immediate run into the frame store | per-widget flush shadow-copies the never-rotated stream buffer | `tr_vbo.c:1606-1690`; `RB_VboImmSend` | comment: "write into it after the GPU has read it is a driver shadow copy of the whole buffer" (`tr_vbo.c:1605`) | A | ADAPT |
| P10 | buffer/VAO bind dedupe | redundant bind driver calls | `tr_vbo.c:52-75` (`RB_BindBuffer`, `RB_BindVAO`) | no number | B | **ALREADY partial (round 4)** |
| P11 | parallel vertex pack | serial pack on the walk thread | `tr_vbo.c:314-420`, `:1728`; `docs/RENDERER.md:219-221` | "2.9x on the host" (Vulkan pack); GLES3 repack "slower than inline at every size" `tr_vbo.c:319-321` | A | **NO for GLES3** |
| P12 | 52-byte interleaved vertex format | fixed layout, base-vertex draws | `rbVertex_t`, `tr_vbo.c:36-41`; pack `:322-420` | none | A | ADAPT |
| P13 | `GL_State` state-bit diff | ~14–18 state calls per draw | `tr_backend.c:524-545` | no direct number; EF2's `[BE:ds]` unifskip shows the same caching philosophy | B | **TRANSFER** |
| P14 | cull/texenv dedupe | per-draw redundant `glCullFace`/`glTexEnv` | `tr_backend.c:283`, `:323` | none | B | **TRANSFER** |
| P15 | texture-unit bind cache | 2 calls per texture bind per draw | `tr_backend.c:208-240` (`GL_Bind`), `:254-280` (`GL_BindMultitexture`) | none | B | **TRANSFER** |
| P16 | uniform value cache | re-issuing the same uniform is a driver call | `tr_program.c:249-264`, `:1159-1193`; all setters | `[BE:ds] unifs=217.6/1 unifskip=5674.6/1` ⇒ ~96 % skipped | B | **TRANSFER** |
| P17 | 2D uniform-block skip | ~50 cache probes per 2D widget | `tr_program.c:2265-2336`; counters `issued/skipped` | comment: "on the load page is most of the frame" `tr_program.c:2245` | B | ADAPT |
| P18 | per-pipeline constants via permutations | fixed-function state into program variants | `tr_program.c:1484-1610`, `tr_program_table.inc` | 144 keys (`grep -c GLES3_PROGRAM_KEY = 144`) | B | ALREADY (different keying) |
| P19 | bind only declared samplers | 2–3 redundant binds per draw | EF2 `tr_program.c` loc checks; SP `gl3_backend.c:3508-3530` | none | B | ALREADY (SP) |
| P20 | program census + prewarm | first-use link in a fight | `tr_program.c:807-860`; `tr_init.c:1627` (a link failure aborts via `ERR_DROP`, `:687`; no failure cache) | `[PROGCACHE:pc] cold=2607.9ms` vs `restored=25.6–38.7ms` | B | **ALREADY (SP; SP additionally caches the failure, `gl3_backend.c:1148`)** |
| P21 | on-disk program binary cache | relink every launch | `tr_program_cache.c`; `tr_program.c:740-780` | `entries=111 saved=2102.2ms restored=26.4ms` | B | **ALREADY (SP)** |
| P22 | hwtex DXT→ETC2/ASTC transcode | compressed assets on GLES | `tr_hwtex.c`; `tr_texcache.c` | EF2 device log: `compressed_path=none transcode=none software_decode=yes`; `findimg 1.2–1.6 ms decode 0.6–0.9 ms upload 0.4–0.7 ms` | A | **NO** |
| P23 | on-disk texture transcode cache | repeat transcode at launch | `tr_texcache.c`; 96 MiB budget | no hit-rate row in the record | A | UNKNOWN/no frame win |
| P24 | dynamic-lightmap staging batch | 64 KiB alloc+map+fence per dirty page | Vulkan `VK_Lightmap_UploadBatch`; EF2 GLES3 still per-page `tr_world.c:527-560` | 5,632–7,616 faults/s convicted; fix in `personal/OPEN_ISSUES…:221-235` | A | **NO** (EF1 has no dynamic lightmaps) |
| P25 | mip-completeness completion | non-square textures black on GL | SP fix `gl3_backend.c:2312` | SP commit `c596948` | A | ALREADY (SP) |
| P26 | render thread (`r_smp 1`) | overlaps front end with submission | `gles3_renderthread.c`; `tr_init.c:1284-1286` forced 1; context ownership `:42-96` | operator: "performance on Android is far better now" after `r47` (mixed with other fixes) | A | ADAPT (wall time) |
| P27 | job pool `r_jobs -1`, pool takeover | parallel pack; renderer's pool silent no-op | `tr_init.c:1372-1375`; `JobPool_InitCritical`; `OPEN_ISSUES:2962-2990` | r47 operator-confirmed, mixed | A | **NO** (EF1 has no job pool; GLES3 pack slower parallel) |
| P28 | frame/command ring, two backEndData, 2D on walk thread | SMP races; 2D handoff | `tr_cmds.c`, `tr_scene.c`, `gles3_renderthread.c`; `c56ca2c` | history rows `OPEN_ISSUES:3353` | A | ADAPT with P26 |
| P29 | `com_maxfps 60` / `r_swapInterval 0` | twice the frames a 60 Hz panel shows | `common.c:1727`; `ef2_android_defaults.h:199`; vsync forced off `gl_gles3_platform.c:279-284` | defaults doc `ANDROID_PORT.md:123-129` | P | **PARTIAL** (cap round 4; forced swap 0 still owed) |
| P30 | exact µs sleep + 5 kHz event pump + bias | whole-ms truncation + spin tail + per-pass pad poll | `common.c:1952-2180` (`Com_PaceUsec`, `LIMIT_WaitDecision`, `COM_PACE_EVENT_POLL_USEC=200`) | `budget=16666usec measured=16666usec` (514 rows); `8333/8333` at 120 | P | **TRANSFER** |
| P31 | monotonic `Sys_Milliseconds` | realtime vDSO cost | `sys_unix.c` monotonic; `PERF-REPORT.md:159-190` | `__kernel_gettimeofday 1.90 %` + `clock_gettime 0.27 %` | P | **TRANSFER** |
| P32 | pad-poll throttle + SDL hint | 54 lock acquisitions × ~280 polls/frame | `sdl_input.c` `in_padPollUsec` 1000 + `SDL_HINT_AUTO_UPDATE_JOYSTICKS "0"`; `PERF-REPORT.md:100-157` | `Sys_SendKeyEvents 6.80 %` → expected ~1.5 % | P | **TRANSFER** |
| P33 | swapchain recreate / SUBOPTIMAL / sleep-wake | whole swapchain rebuilt every frame on Android | Vulkan `r47`; `OPEN_ISSUES:2962-2990` | operator "far better now" (mixed) | B | **NO** (GL/EGL path) |
| P34 | probe/readback gating | diagnostics tax the measured frame | `docs/ANDROID_PORT.md:326-338`; `perf-root2/REPORT.md` | 9.2 MB frame readback 7.4–12.4 ms/frame | P | NO (SP has almost no probes) |
| P35 | Vulkan-only: pipeline cache, push constants, descriptors, pre-rotation, 2D spans, upload queue | — | `vk_*.c` | various | B | **NO** |
| P36 | direct pack into the mapped store | one redundant staging copy | not in EF2 (EF2 packs to `s_tessStage` then memcpy, `tr_vbo.c:1728-1740`, `:1569`) | none | B | **EXTENSION, not EF2** |

### 2.2 Detail: the tess vertex stores (P1–P6)

**Problem.** `RB_VboSendTess` originally allocated a fresh `glBufferData` per
send. On the Adreno KGSL driver that is not a copy into free storage: the driver
allocates a new block, maps it, zeroes it, copies the old contents when the
buffer is still referenced, and cleans the caches. The cost is per call and
size-independent.

**EF2 changes.**

1. A ring of 8 buffer pairs, each allocated once at the structural maximum
   (`tr_vbo.c:43`, `:458-460`); a send writes the batch's exact bytes with
   `glBufferSubData` (`:519-560`). The slot rotates per batch, so eight batches
   sit between writes to the same store.
2. On Mali the sub-data shape into an in-use buffer measured **8× worse** than
   orphaning: `47,093 vs 381,283 µs/window` (`tr_vbo.c:534`). The ring's default
   shape (`r_tessFresh 1`) is therefore `glBufferData` per send — the exact shape
   SP had before round 4.
3. The mapped store (`r_tessMap 1`, default) allocates each of three stores
   immutably with `GL_EXT_buffer_storage` and maps it for its lifetime
   (`tr_vbo.c:1082-1110`). A send is a `memcpy` (`:1569`). Three stores rotate
   by frame; a `GLsync` per store is planted after the frame and polled with
   timeout 0 before reuse (`:1173-1190`, planted at `:1437`); a held fence sends the
   frame to the ring rather than writing memory the GPU may read (`:1219-1223`).
4. The pool starts at 2 MiB VBO + 1 MiB EBO and **re-allocates at twice the
   frame's measured peak**, 1 MiB steps, ceiling 64/32 MiB
   (`tr_vbo.c:118-136`, `:1307-1314`). Growth converges in one or two frames and
   the size survives a `vid_restart`.
5. If the map is refused, the store is kept and runs the **append-only sub-data**
   shape: one orphan per frame, every batch appended at an advancing offset, so
   no two writes land on the same bytes (`:1316-1460`).

**Measured evidence.**

* Pre-fix: `[BE:send] sum=723374us batches=3552 first=239us mid=723135us`
  (`docs/RENDERER.md:173`).
* Post-fix mapped: `[BE:send] window=1000ms batches=13285 runs=120 sum=5456us
  first=109us mid=5347us max=51us … arena=2 fall=0 w=26570 … surfs=24881`
  (EF2 scratch `perf-*`; the row repeats across sessions). ~0.41 µs/batch.
* Spill: `[BE:send] window=1001ms batches=31666 runs=104 sum=103531us
  first=269us mid=103262us … fall=10055 w=62424` — a frame that overran the
  2.1 MiB store paid the ring for its tail. The 16 % spill is the 10,988–11,795
  minor faults/s the fault meter read (`docs/RENDERER.md:177`).
* The 45,917 verts/frame measurement against the 2.10 MiB store is the sizing
  evidence (`docs/RENDERER.md:177`).
* The A/B arms: `[BE:arm] store: map=1 legacy=0 fresh=1 -> mapped ran=2 dead=0
  why=0 … carried=… orphans=0` (EF2 scratch logs).

**What is not in the record.** No EF2 row isolates the mapped-store win from the
frame's other work; the before/after rows above are different windows and the
before row does not name its window length. The per-send mechanism statement is
the load-bearing evidence, not a single fps delta. **[unknown]** for a clean
"X ms saved" number.

### 2.3 Detail: static world geometry (P8)

**Problem.** A world surface emits the same vertices every frame. Streaming them
per frame costs a pack, a device write and (before P3) a driver allocation.

**EF2 mechanism.** A surface hook records every batch that satisfies a narrow
predicate (`tr_surface.c:382,605`): world entity only, no dlight, the
lightmapped-multitexture-unfogged iterator, the exact bundle signature and
constant colour, no debug overlays (`tr_vbo.c:765-860`; `docs/RENDERER.md:193`).
The first frame bakes the already-packed bytes into a 24 MiB device arena with
`glBufferSubData` (`:884-935`); later frames draw the surface from its region.
The optional device-local arm draws each record from a baked index block with
`glMultiDrawElementsEXT`/base vertex (`:963-1045`) and is **default off** because
it "regressed frame time on Mali-class GPUs" (`tr_vbo.c:971-974`).

**Measured evidence.** The gate counts are the only quantitative evidence:

```
[BE:send] window=1000ms batches=24964 … st=1080 … gw=5400 gd=5856 gi=12148
          gs=0 gr=480 rc=29201
```
That is **1,080 of 24,964 batches (~4.3 %)** accepted in that window; the
iterator gate refused 12,148 and dynamic lights 5,856. So EF2's arena is a
**narrow** optimisation: it is not "all world geometry". No A/B frame-time row
for the arena exists in the record. **[unknown]**

**Risk evidence.** The GLES3 fully-lit BSP investigation named the static bake
as the last unread suspect and was killed before its report
(`personal/OPEN_ISSUES_AND_PROBLEMS.md:65-88`). The Vulkan world arena also had
an open "arena loses world textures" row and shipped pinned off for a time
(`OPEN_ISSUES:2948`, `:3479-3481`); the EF2 tree at HEAD now seeds
`r_vboStatic 1` (`ef2_android_defaults.h:233`), but `docs/ANDROID_PORT.md:125`
still says `r_vboStatic 0` — the two records disagree, so the arena's current
status is **[uncertain]**.

**Transfer.** EF1 has a *different and broader* static builder already in the
tree: `renderervk/vk_vbo.c` (`R_BuildWorldVBO`, `isStaticShader`, per-shader
index blocks, `MIN_IBO_RUN 320`). It is used by Vulkan and excluded from the
GLES3 target by `src/CMakeLists.txt` (the `REMOVE_ITEM` list removes
`vk_vbo.c`), with `vk_alloc_vbo()` returning `qfalse` and every `VBO_*` entry
point stubbed (`gl3_backend.c:3614-3670`, `:3982`). That is the donor to use,
not EF2's narrow iterator gate.

### 2.4 Detail: per-draw state, uniform and texture caches (P13–P17)

**Problem.** Each draw re-applies fixed-function state and re-issues uniforms
that the previous draw already set. Every redundant call is a driver validation
pass.

**EF2 mechanisms.**

* `GL_State` XORs the requested bits with the last state word and returns on
  zero (`tr_backend.c:524-545`). `GL_Cull` and `GL_TexEnv` dedupe their own
  fields (`:283`, `:323`).
* `GL_Bind` compares `glState.currenttextures[tmu]` and skips
  `glActiveTexture`+`glBindTexture` on a hit; it also restores the wrap mode
  per unit (`tr_backend.c:208-240`).
* Every uniform setter goes through `GLES3_UniformCached`, a direct-mapped
  `(program*31+location) & 2047` table that compares the value and returns
  `UNIF_SKIP` on a hit (`tr_program.c:249-264`, `:1159-1193`). A miss costs one
  driver call; a collision only costs the call it would have made anyway.
* The 2D uniform block is skipped wholesale when its key and the uniform epoch
  are unchanged (`tr_program.c:2265-2336`).

**Measured evidence.** The `[BE:ds]` row gives the cache hit rate directly:

```
[BE:ds] roots=120 window=1000ms … batchN=95.6/1 … drawN=206.4/1
        unifs=217.6/1 unifskip=5674.6/1 binds=200.3/1
```
**~96 % of uniform writes (5,675 of 5,892) were elided.** There is no separate
row for state-bit or texture-bind elision; those are **[unknown]**.

**Transfer.** Direct: SP's `GL3_SetState` (`gl3_backend.c:1274`) applies ~14–18
state calls unconditionally per draw; `GL3_BindTextureUnit` (`:3372`) issues
`glActiveTexture`+`glBindTexture` every time; `vk_bind_pipeline` (`:3019`)
re-issues eight per-pipeline uniforms per draw; `GL3_UploadUniforms` is
unconditional. Round 4 deduped only program/viewport/scissor/depth-range.

### 2.5 Detail: program cache and prewarm (P20–P21)

**Problem.** A GLSL permutation linked on first use is a multi-ms stall inside a
fight. A failed permutation retried per draw is a link storm.

**EF2 mechanisms.** `tr_program_table.inc` is generated data: **144 rows**
(`grep -c GLES3_PROGRAM_KEY`), included five times by `tr_program.c` so the C
table and audit census are one file. `GLES3_PrebuildPrograms` links every stage
list (unfogged/fog/global-fog, both lightmap arms) at `RE_EndRegistration`
(`tr_program.c:807-860`, `tr_init.c:1627`). A link failure is fatal
(`ERR_DROP`, `tr_program.c:687`), not cached; SP's backend is ahead here and
caches the failed permutation (`gl3_backend.c:1148`). Compiled binaries are
written to `programcache/gles3_programs.bin` and loaded next launch
(`tr_program_cache.c`; `r_progCache 1`).

**Measured evidence.**

```
[PROGCACHE:pc] sweep state=nofile entries=89 … cold=2607.9ms … wrote=489828B
[PROGCACHE:pc] sweep state=loaded entries=111 … saved=2102.2ms restored=26.4ms
[PROGCACHE:pc] shutdown state=loaded entries=107 … saved=2586.1ms restored=38.7ms late=1
```
So a cold build is **~2.0–2.6 s**; a warm restore is **~26–39 ms**. This is
load-time, not frame-time.

**Transfer.** SP already has the equivalent: `GL3_GetProgram`
(`gl3_backend.c:1082`) keys `(shader_type, fog_stage)`, `vk_prewarm_pipelines`
(`:2414`, called from `tr_init.c:2228`) prewarms the registered pipelines, and
`GL3_CacheLoad/Save` writes `gl3_programs.bin`. SP's key space is ~134
permutations, and its `GL3_GetProgram` caches a failure in `gl3_programs[]` with
`failed=qtrue` (`:1148`), which EF2 does not. No work here.

### 2.6 Detail: render thread and job pools (P26–P28)

**EF2 render thread.** `r_smp` is forced to 1 and made `CVAR_ROM`
(`tr_init.c:1284-1286`). `gles3_renderthread.c` owns the handoff and, crucially,
the GL context ownership: `GLimp_GLSetOwner` calls
`GLimp_GLContextMakeCurrent` when ownership changes, so the one context is made
current on the render thread while the front end is parked, and back on the main
thread when it needs to draw (`gles3_renderthread.c:42-96`, `:150-220`). The
`2D` font path and `RE_StretchRaw` draw only inside the parked window.

**EF2 job pool.** `r_jobs -1` / `cl_jobs -1` are forced ROM (`tr_init.c:1372-1375`,
`client/cl_main.cpp:2315-2319`). `JobPool_InitCritical` takes over a pool whose
worker count differs (`OPEN_ISSUES:2962-2990`). The walk pack is a
`JobPool_ParallelRange` over 256-vertex chunks in Vulkan (`docs/RENDERER.md:219-221`,
2.9× on the host). **The GLES3 repack is deliberately serial**: "the measured
split is slower than inline at every size — the repack is streaming stores, so it
stays inline by decision" (`tr_vbo.c:319-321`).

**Measured evidence.** `r_smp`'s own contribution is mixed with the swapchain
and job-pool fixes in the r47 round; the operator's "performance on Android is
far better now" cannot be attributed to `r_smp`
(`OPEN_ISSUES:2962-2990`). No isolated `r_smp` A/B exists. **[unknown]**

**Transfer.** The SP front end already has the SMP command ring and
`GLimp_RendererSleep/WakeRenderer`; its SDL implementation
(`sdl/sdl_glimp.c:1450-1600`) has **no GL-context ownership**, because it was
written for Vulkan. The GL3 backend forces `r_smp 0` with the stated reason
"GLES contexts are thread-affine" (`gl3_backend.c:1931-1946`). EF2's twin proves
the same one-context handoff is possible with `SDL_GL_MakeCurrent`; the reason is
therefore not strictly true, but the work is a renderer-platform change, not a
backend tweak. Also: a render thread **does not reduce total CPU time**; it
overlaps it. For a 60 fps cap with 79 % of one core it might reduce wall time and
jitter, not the burn the profile measures. Ranked low for this objective.

### 2.7 Detail: frame policy and clocks (P29–P32)

**EF2 policy.**

* `com_maxfps 60` (`common.c:1727`), `r_swapInterval 0` seeded
  (`ef2_android_defaults.h:199`), and vsync **forced off on Android** because
  "a pending swap stalls every subsequent GL call on this driver — buffer writes
  included" (`gl_gles3_platform.c:279-284`).
* The frame budget is in µs (`minUsec = 1e6/com_maxfps`), with a bias that
  accumulates the last full period and clamps to one frame each way
  (`common.c:2070-2105`).
* `LIMIT_WaitDecision` hands the whole remainder to `Sys_SleepUsec`
  (`nanosleep` of the exact remainder) and leaves only the 1 ms margin to spin
  (`common.c:1956-1990`, `:2095-2160`; `sys_unix.c` `Sys_SleepUsec`).
* Events/network are pumped on a fixed **5 kHz** cadence (`200 µs`,
  `COM_PACE_EVENT_POLL_USEC`, `common.c:1952`, `:2120-2145`) instead of every
  pass.
* `Sys_Milliseconds` reads `CLOCK_MONOTONIC`, not `gettimeofday`
  (`PERF-REPORT.md:159-190`), because the realtime vDSO path cost 1.90 % + 0.27 %
  of app CPU.
* Pad polling is throttled to **1 kHz** (`in_padPollUsec 1000`) and
  `SDL_HINT_AUTO_UPDATE_JOYSTICKS` is set to `"0"`, removing ~54 lock
  acquisitions per poll at ~280 polls/frame (`PERF-REPORT.md:100-157`).

**Measured evidence.** The pacing precision is explicit:

```
[PERF:fps] t=1s fps=60 drift=+0% base=60 fe=1ms be=57ms park=0ms frames=60 smp=1
budget=16666usec measured=16666usec        (514 rows)
budget=8333usec  measured=8333usec         (339 rows)
```
**[EF2-measured]** — the cap is exact to the microsecond.

**What SP does today (baseline `c101c97`).** `common.c:3325-3343` is the EF1
loop: `minMsec = 1000/com_maxfps`, `NET_Sleep(timeVal - 1)` (millisecond `poll`
granularity), spin until `Com_TimeVal(minMsec)`, and `Com_EventLoop()` on every
pass. `Sys_Milliseconds` reads `gettimeofday`
(`sys/sys_unix.c:214-225`). `IN_GamepadMove` reads all 27 controls through SDL's
locked accessors with no throttle (`sdl/sdl_input.c:981-1060`, called from
`:1151`). The profile's `libmain 1.41 %` does not suggest a large spin tax in
*this* capture, but the loop is the reason a 60 fps cap still leaves a
sub-millisecond spin tail and a pad poll per pass.

**Recommendation.** Port P30–P32, but accept them behind cvars and verify at a
fixed scene. They are cheap and low-risk individually; together they remove the
spin tail, the realtime clock tax, and the pad-lock churn that EF2 measured at
~5.9 % of app CPU. They do not touch the 70 % kernel allocator cost.

### 2.8 Detail: texture pipeline (P22–P25)

**hwtex transcode / texcache.** EF2 has a full DXT→ETC2/ASTC transcoder and a
96 MiB on-disk cache (`tr_hwtex.c`, `tr_texcache.c`). The device log from the
same Adreno 740 says the arm did not run:

```
[GLES3:gltex] s3tc=1 etc1=1 etc2=1 etc2_core=1 astc_ldr=1 astc_sliced_3d=1
              -> compressed_path=none transcode=none software_decode=yes
[SMP:rload] window=2924ms … findimg=1.6/4 decode=0.9/3 transcode=0.0/0 upload=0.5/2
```
So on EF2's own data/device this was a load-time non-factor. SP ships RGBA,
`TC_NONE` (`AUDIT.md:903`), so there is no compressed source to transcode. This
is **NO** for the SP frame cost (possible memory/load-time win, out of scope).

**Dynamic lightmaps.** EF2's Vulkan path batches dynamic lightmap pages into one
staging buffer because per-page allocation caused a 5,632–7,616 faults/s storm
(`OPEN_ISSUES:221-235`). EF1 has no `R_UploadDynamicLightmaps` path at all
(grep of `renderervk/`), so this is **NO**.

**Texture units.** SP already binds only the samplers a permutation declares
(`gl3_backend.c:3508-3530` loc checks), and round 4 clears unused descriptor
slots per stage. Matches EF2's P19. **ALREADY.**

### 2.9 Detail: Vulkan-only record (P33, P35)

These are real EF2 wins with no GL3/SP analogue and should not be re-attempted:

* per-frame swapchain rebuild on Android (SUBOPTIMAL treated as rebuild) — r47,
  operator-confirmed; EGL does not have this failure mode.
* pipeline cache / `vkCreateGraphicsPipelines` on the walk thread; push-constant
  descriptor restructure; per-frame descriptor ring; `VK_Upload_Quiesce`.
* pre-rotation transform and sleep/wake surface lost handling.
* 2D state spans (fewer surface ends per widget); GLES3 twin has no span concept,
  and SP's front end emits `RB_StretchPic` commands, not EF2's window command.
* frame readback probe gating (9.2 MB copy, 7.4–12.4 ms/frame when armed).

### 2.10 What EF2 found but did **not** fix

These are in EF2's record as measured costs; do not expect them from an EF2
technique:

| cost | EF2 measurement | status |
|---|---|---|
| UI redraw | ~23 % / ~20 % in EF2's cost/children row on Vulkan (`PERF-REPORT.md:24`); the per-frame 2D alloc/free storm first blamed on the UI was later root-corrected to the dynamic-lightmap staging (`OPEN_ISSUES:221-235`), so do not cite UI allocation as the mechanism | not fixed; `PERF-REPORT.md:44` ranks it #1 future work |
| collision | `G_Trace` + `CM_*` ~10 % (`PERF-REPORT.md:25`) | not fixed |
| skeleton | ~10 %+ on crew-dense scenes (`PERF-REPORT.md:26`) | not fixed |
| lock churn | `_raw_spin_unlock_irqrestore` 3.7 %, attributed to syscall/wake volume, not an engine lock (`PERF-REPORT.md:65-98`) | not a target |
| 42 % backend stalls | memory-latency bound (`PERF-REPORT.md:201-207`) | headroom, not fixed |

In the SP capture the UI/collision/skeleton classes do not appear (the DSO
shares are too small), so none of these should be imported as a priority.

---

## 3. EF1 vs EF2: the input-shape differences that decide transfer

| dimension | EF2 GLES3 twin | SP (EF1 front end + GL3 backend) | consequence |
|---|---|---|---|
| stage iterators | Generic, Sky **and** `RB_StageIteratorLightmappedMultitextureUnfogged` | Generic + Sky only (`renderervk/tr_shade.c:2088-2106`) | EF2's static-arena gate keys on an iterator EF1 does not have; use `isStaticShader`/`vk_vbo` instead |
| multitexture collapse | present | present (`tr_shader.c:2171-2359`) and reaches the GL3 backend through `Vk_Pipeline_Def` | same one-draw-per-surface shape; no change needed |
| world static VBO | GLES3 arena (narrow) + Vulkan arena | Vulkan static VBO exists (`renderervk/vk_vbo.c`) but is **excluded** from the GLES3 target; `vk_alloc_vbo` false | the donor for static world exists but is not wired |
| dynamic lightmaps | yes, per-page GLES3 upload + Vulkan batch | **no path** | P24 does not transfer |
| texture data | DXT in the paks; hwtex path available (but `transcode=none` on device) | RGBA / `TC_NONE` (`AUDIT.md:903`) | P22/P23 do not transfer |
| program permutation | generated table, 144 keys; per-stage defs | keyed `(shader_type, fog_stage)`, ~134 rows; binary cache | equivalent; no work |
| job pool | `r_jobs -1`, parallel pack | **none**; no `q_jobs`, no `r_jobs` | P11/P27 do not transfer; GLES3 pack is serial by measurement |
| render thread | `r_smp 1`, one context migrated between threads | `r_smp 0` forced by GL3 backend; SDL SMP has no context ownership | P26 is a platform change; wall-time only |
| 2D model | Vulkan state spans + a window command | `RB_StretchPic` commands, no window command | P35 2D spans do not transfer; the 2D store path (P9) does |
| frame loop | µs budget, exact sleep, 5 kHz pump | ms budget, `NET_Sleep`, per-pass pump | P30 transfers but is a shared-code rewrite |
| pad input | throttled 1 kHz + SDL hint | unthrottled per pass | P32 transfers directly |
| clock | monotonic | `gettimeofday` | P31 transfers directly |
| MSAA | none in GLES3; Vulkan 1 sample | Adreno 4×; Mali capped to 1 | SP-only cost; not an EF2 technique |

---

## 4. Mapping table: where each item lands in SP

Line numbers are the **baseline worktree `c101c97`** unless marked `main`.
`round 4` = main-tree commit `b645505`, not present in the worktree.

| # | SP landing | verdict | expected win/frame | risk | effort |
|---|---|---|---|---|---|
| P1/P2 | `gl3_backend.c` store send (was `vk_bind_index_ext` / `GL3_BindTessellation`) | superseded by P3 in round 4 | — | — | — |
| P3 | `gl3_store[]` round 4 (`main` `gl3_backend.c`) | **landed** | 4–6 ms if the allocator rows are this mechanism | medium (device verify) | done |
| P4 | store growth: 4 MB start / 8 MB cap round 4 vs EF2 2→64 MB | ADAPT | avoids overflow cliff | low | S |
| P5 | round 4 fallback | **landed** | — | — | — |
| P6 | one VAO + per-draw pointers (round 4) | ADAPT | 0.2–0.5 ms if replaced by per-store VAO | low | M |
| P7 | `glDrawElementsBaseVertex` (ES 3.2) + `glMultiDrawElementsEXT` | ADAPT | 0.2–0.5 ms | medium | M |
| P8 | `renderervk/vk_vbo.c` + `gl3_backend.c:3614-3670`, `:3982` | ADAPT | 0.5–2 ms + draw merge | **high** (visual) | M–L |
| P9 | 2D goes through `RB_AddQuadStamp2` → `GL3_BindTessellation`; round 4 store already covers it | ALREADY | — | — | — |
| P10 | `GL3_BindArrayBuffer`/`GL3_BindElementBuffer` round 4 | **partial** | — | — | — |
| P11 | no `q_jobs` in SP | NO | — | — | — |
| P12 | `gl3_attr_defs` slice layout; switch to interleaved for base-vertex | ADAPT | enables P7 | medium | M |
| P13 | `GL3_SetState` `gl3_backend.c:1274` | TRANSFER | 0.4–1.0 ms | low | S–M |
| P14 | same function (cull/texenv inside) | TRANSFER | included above | low | S |
| P15 | `GL3_BindTextureUnit` `:3372` | TRANSFER | 0.2–0.6 ms | low | S |
| P16 | `GL3_UploadUniforms` `:3385` + `vk_bind_pipeline` `:3019` constants | TRANSFER | 0.3–0.8 ms | low | S–M |
| P17 | 2D block skip in `RB_IterateStagesGeneric`/`GL3_UploadUniforms` | ADAPT | 0.1–0.3 ms menus | low | M |
| P18–P21 | `GL3_GetProgram` `:1082`, `GL3_CacheLoad` `:453`, prewarm `:2414` | ALREADY | — | — | — |
| P22/P23 | no compressed data | NO | — | — | — |
| P24 | no dynamic lightmaps | NO | — | — | — |
| P25 | mip completion `:2312` | ALREADY | — | — | — |
| P26 | `gl3_backend.c:1931-1946` force-off; `sdl/sdl_glimp.c:1450-1600` lacks context ownership | ADAPT | wall time only | high | XL |
| P27 | no pool | NO | — | — | — |
| P28 | `tr_cmds.c`, `tr_init.c` SMP ring | ADAPT with P26 | — | high | L |
| P29 | `common.c:2934-2936`, `android_defaults.cfg`; `gl_gles3_platform.c:165` | **cap landed round 4; force swap 0 owed** | — | low | S |
| P30 | `common.c:3243-3343` | TRANSFER | 0.5–1.0 ms | medium | M |
| P31 | `sys/sys_unix.c:214` | TRANSFER | 0.2–0.4 ms | low | S |
| P32 | `sdl/sdl_input.c:981-1060`, `:1151` | TRANSFER | 0.2–0.6 ms | low | S |
| P33/P35 | Vulkan-only | NO | — | — | — |
| P34 | SP has almost no probes | NO | — | — | — |

---

## 5. Frame-pacing policy: what EF2 ships and what SP should ship

| policy | EF2 | SP baseline `c101c97` | SP main `a02961f` | recommendation |
|---|---|---|---|---|
| `com_maxfps` | 60 (`common.c:1727`; `ANDROID_PORT.md:123`) | 120 (`assets/baseEF/android_defaults.cfg:90`) | 60 (round 4) | **60**; the cap only removes surplus frames; per-frame cost is unchanged |
| `r_swapInterval` | 0, and forced 0 on Android (`gl_gles3_platform.c:279-284`) | 0 from cvar (`gl_gles3_platform.c:165`) | 0 | **force 0 on Android** regardless of the archived cvar; EF2's reason is a driver stall on pending swaps |
| `r_smp` | 1, ROM (`tr_init.c:1284-1286`) | 0, forced by GL3 backend (`gl3_backend.c:1931-1946`) | 0 | keep 0 for now; it is a wall-time lever, not a CPU-burn lever, and needs context-ownership work |
| `r_jobs`/`cl_jobs` | -1, ROM | absent | absent | no action |
| budget arithmetic | µs, `1000000/com_maxfps`, bias on the last full period | ms, `1000/com_maxfps`, EF1 bias | same | **port P30** |
| sleep | exact remainder `Sys_SleepUsec`, 1 ms spin margin | `NET_Sleep(timeVal-1)`, whole ms | same | **port P30** |
| event pump | fixed 5 kHz (`200 µs`) | every pass | every pass | **port P30** |
| clock | `CLOCK_MONOTONIC` | `gettimeofday` | `gettimeofday` | **port P31** |
| pad poll | 1 kHz + `SDL_HINT_AUTO_UPDATE_JOYSTICKS "0"` | per pass, 27 locked accessors | same | **port P32** |

`com_maxfps` is `CVAR_ARCHIVE`: changing the shipped default only reaches a
fresh install, or an install whose config is re-asserted. Round 4's message says
this explicitly. Check the device's `config.cfg` before comparing captures; a
device still carrying `com_maxfps 120` is testing a different frame count, not a
different per-frame cost.

**Policy answer.** EF2's frame pacing is not "a lower cap". It is:
a **60 Hz cap with an exact µs budget**, the whole remaining sleep handed to the
OS, a 1 ms spin margin, events pumped at a fixed 5 kHz, input sampled at 1 kHz,
and a monotonic clock. The measured result is `budget=16666usec
measured=16666usec` on 514 rows. The SP port should adopt that whole shape, not
just the cvar value; otherwise the cap still leaves a spin tail and a pad poll
per pass.

At 60 fps the SP profile's 79 % of one core is 13.2 ms of work against a 16.7 ms
budget — only ~3.5 ms of tail. So pacing is expected to recover **~0.5–1.0 ms**
(spin + redundant event/pad work), not the 70 % kernel cost. It is a cheap win,
not the main one.

---

## 6. Prioritised top-10 plan

Rank is expected CPU win × risk × effort, after the round-4 store. "Gain" is
per-frame CPU at 60 fps; confidence is in the evidence labels of the item.

| rank | item | expected gain | risk | effort | confidence | gate |
|---|---|---|---|---|---|---|
| 1 | **Instrument + re-profile round 4 + A/B `r_tessMap 0/1`** | confirms 4–6 ms | none | S | high | kernel named rows collapse; `dcache`/`clear_page`/`memcpy_opt`/VMA rows → near zero |
| 2 | **State/uniform/texture dedupe** (P13–P16) | 0.6–1.8 ms | low | S–M | medium | `[GLES3:dedupe] issued/skipped`; visual A/B |
| 3 | **Static world geometry** (P8 via `vk_vbo.c`) | 0.5–2.0 ms + draw merge | high | M–L | low–medium | `found N VBO surfaces`; screenshot A/B; no fully-lit/missing world |
| 4 | **Frame-pacing port** (P30–P32) | 0.5–1.0 ms | medium | M | medium | `measured==budget`, input latency, thread CPU |
| 5 | **Direct pack into the mapped store + store cap/telemetry** (P36/P4) | 0.3–0.8 ms | low–medium | S | medium | one memcpy per draw not two; no `store low` rows |
| 6 | **Interleaved vertex format + per-store VAO/base-vertex** (P12/P7) | 0.3–0.8 ms | medium | M | low | byte-identical frames; attribute audit |
| 7 | **2D draw/window churn** (SP-specific; EF2 spans do not transfer) | 0.1–0.4 ms menus | low–medium | M | low | draw-count/CPU row |
| 8 | **Program/pipeline prewarm completeness** | load-time only | low | S | high | cold/warm program rows; no late links |
| 9 | **Render-thread evaluation** (P26) | wall time only, not CPU | high | XL | low | frame-time distribution; CPU unchanged |
| 10 | **GPU-policy A/B: MSAA 1 vs 4, `r_subdivisions`, `r_lodbias`** | 0–0.3 ms CPU; GPU/thermal | medium (quality) | S | unknown | GPU busy, frame time; **quality gate required** |

**Tree note.** This plan assumes the round-4 store is present (main `a02961f`).
On the baseline worktree `c101c97` the store does not exist; landing round 4 is
then item 1a. The plan is otherwise identical.

**Why #1 is a task.** Round 4 was written against the same profile and merged
after it. Without a re-profile, every later item is judged against a cost that
may already be gone. The A/B `r_tessMap 0` is built into round 4; one 8 s
simpleperf run per arm settles it.

**The instrument to add first.** SP has no `[BE:*]`-style frame row (EF2's
`[BE:send]`/`[BE:ds]` are the reason its record is quantified). Add one
`[GL3:frame]` row, gated by a cvar, once per second: draws, attribute-pointer
calls, buffer sends and bytes, store used/peak/fallbacks, uniform sets/skips,
texture binds/skips, program binds/skips. This is a ~100-line change and it is
what makes every A/B below conclusive.

### 6.1 First concrete action: per-draw state/uniform/texture dedupe

**Files.** `app/src/main/cpp/code/renderergles3/gl3_backend.c` only.

**a. State key.** In `GL3_SetState` (`:1274`) compute a 64-bit key from
`state_bits` plus `def->face_culling`, `def->mirror`, `def->polygon_offset`,
`def->depth_clear`, `def->shadow_phase`, `def->line_width`, and return early when
it equals the last applied key. Store the key after applying. Invalidate the key
in every function that writes GL state directly: `GL3_Begin2DPhase` (`:2800`),
`GL3_BeginTarget`, `vk_present_frame` (`:2911`), `GL3_RenderFlare`
(`:3810`), `GL3_RunBloom`, and `vk_shutdown`.

**b. Texture-unit cache.** Add `static GLuint gl3_bound_tex[4]` to
`GL3_BindTextureUnit` (`:3372`); if the texture is already bound on that unit,
skip both calls. Invalidate the array (set to `0`) in `vk_present_frame`,
`GL3_RunBloom`, the gamma composite, `GL3_TestFlare`, and `vk_shutdown`, because
those paths call `qglBindTexture` directly.

**c. Uniform cache.** Port `GLES3_UniformCached` (`tr_program.c:1159-1193`)
verbatim as a 2048-slot direct-mapped table keyed by
`(program*31 + location) & 2047`, storing up to 16 floats and comparing with
`memcmp`; wrap the calls in `vk_bind_pipeline` (identity colour/alpha,
`abs_light`, `acff`, `tex_mode`, `color_mode`, alpha test func/value), the
`loc_mvp` matrix in `vk_draw_geometry`, and the sampler-unit ints. Do **not**
cache the UBO contents; the block is per-draw by design.

**d. Per-pipeline constants.** The eight constants in `vk_bind_pipeline`
(`:3019-3120`) depend only on `def`; skip them when `pipeline == last_pipeline`
and the state key also matched. Invalidate on 2D phase entry (the 2D program
path re-applies state).

**e. Counters.** Add `r_glDedupe` (default 1) and a once-per-second row:
`[GLES3:dedupe] state=issued/skipped tex=… unif=… prog=…`. This is both the
verification and the rollback.

**Expected.** EF2's uniform row shows ~96 % of writes elided; SP's per-draw
uniform count is ~9, so ~8 calls saved per draw. State ~14 and texture ~2–4.
At 150–220 draws/frame that is ~2.5–5 k calls/frame. If the driver share is
1.2 ms/frame, a 50–70 % call reduction is ~0.6–0.9 ms/frame; include cache
overhead and the range is **0.6–1.8 ms**.

**Risk.** State leakage is the failure mode: a skipped state application after
the 2D phase, shadow pass, bloom or flare. Mitigate by invalidating in every
direct-GL-state writer and by an A/B screenshot set (menu, HUD, world, stencil
shadows, mirror). No data-path change, so no vertex/index risk.

**Verification.** (1) `[GLES3:dedupe]` skip ratio >60 %; (2) simpleperf DSO
share of `libGLESv2_adreno` falls; (3) `stime` from `/proc/<pid>/task` falls;
(4) frame time does not rise; (5) screenshots byte-equal at the same scene
(allow MSAA nondeterminism; compare with MSAA 1).

### 6.2 Second concrete action: static world geometry through the existing EF1 VBO

**Why this donor.** `renderervk/vk_vbo.c` already builds a per-shader static
blob at map load: `R_BuildWorldVBO` scans surfaces, accepts `isStaticShader`,
sorts by shader, tessellates once, packs xyz/normals/svars into `vbo_buffer`,
mirrors indices into `ibo_buffer`, and calls
`vk_alloc_vbo(vbo->vbo_buffer, vbo->vbo_size)` (`vk_vbo.c:484-680`). At draw
time `VBO_QueueItem` collects item indices, `VBO_PrepareQueues` merges adjacent
items into runs ≥ `MIN_IBO_RUN` (320) and `VBO_RenderIBOItems` issues one
`vk_draw_indexed` per run (`vk_vbo.c:783-850`). The GLES3 target excludes the
file and stubs the interface (`gl3_backend.c:3614-3670`, `:3982`).

**Steps.**

1. Add `renderervk/vk_vbo.c` to `RENDERER_GLES3_SRC` in
   `app/src/main/cpp/src/CMakeLists.txt` (remove it from the `REMOVE_ITEM`
   list). It contains no Vulkan calls other than the four backend hooks.
2. Implement `vk_alloc_vbo` in `gl3_backend.c`: create one GL buffer, upload the
   blob once with `glBufferData(..., data, GL_STATIC_DRAW)`, keep the handle and
   size. The blob holds both the index arrays and vertex arrays (offsets are
   `shader->iboOffset`, `shader->vboOffset`, `shader->normalOffset`,
   `pStage->rgb_offset[]`, `pStage->tex_offset[]`).
3. Implement the index hooks: `vk_tess_index(numIndexes, src)` appends to a
   dedicated host-visible soft index buffer for the sub-`MIN_IBO_RUN` runs and
   returns the byte offset; `vk_bind_index_buffer(buffer, offset)` records the
   current index store/offset (the static blob or the soft buffer);
   `vk_draw_indexed(count, first)` calls `qglDrawElements` with that offset.
4. In `vk_draw_geometry`, add a static-VBO branch: when `tess.vboIndex != 0`,
   skip `GL3_BindTessellation` and call the existing `VBO_RenderIBOItems()`
   (`vk_vbo.c:845`, which loops the merged runs) instead of the direct
   `qglDrawElements`. Before the loop, point the program's declared attributes
   once into the static buffer at `tess.shader->vboOffset` (xyz),
   `normalOffset`, `pStage->rgb_offset[]` and `tex_offset[]`. **No per-item
   vertex offset is needed**: `VBO_AddGeometry` already shifted every index by
   `input->shader->curVertexes` (`vk_vbo.c:366-375`), so index values address
   the shader's whole vertex block and every run shares one attribute base. The
   backend's VAO/bind cache must be invalidated when leaving the static path.
5. Keep `r_vbo` default **0** for the first device build, with a row naming
   `found N VBO surfaces (X vertexes, Y indexes)`; flip to 1 only after the
   visual gate.

**Note on the loader.** `qgl_gles3_procs.h:192` already lists
`DrawElementsBaseVertex` (core ES 3.2), so P7's base-vertex path has a loader
entry. `glMultiDrawElementsEXT` is **not** in the loader; resolve it with
`QGL_GLES3_GetGetProcAddress()` and gate on the extension string, as EF2 does in
`tr_vbo.c:88-105`.

**Expected.** World surfaces leave the per-frame stream: their vertex pack,
store append and index append all disappear, and adjacent same-shader items
merge into runs. EF2's GLES3 arena is not a proxy (only ~4 % of batches accepted
in the sampled window); EF1's `isStaticShader` coverage is **[unknown]** until
the row prints. Range **0.5–2.0 ms/frame** plus fewer draw calls; the GPU-side
saving is a bonus.

**Risk: high.** EF2 has two open visual precedents: the GLES3 fully-lit BSP
(static bake named as last unread suspect, `OPEN_ISSUES:65-88`) and the Vulkan
arena's lost world textures (`OPEN_ISSUES:2948`; current EF2 defaults now seed
`r_vboStatic 1`, so status is contradictory). Gates: (a) load a known content-
dense save twice; (b) screenshot A/B with `r_vbo 1` and `0` on the same frame;
(c) check `[GLES3:bind]` for `tex=0` or a `*white` lightmap on a shader that
should bind `*lightmapN`; (d) compare the framebuffer hash for 10 s of a static
view. Any miss ⇒ keep `r_vbo 0` and fall back to the EF2 narrow arena.

### 6.3 Third concrete action: frame-pacing and input policy

**Files.** `qcommon/common.c`, `sys/sys_unix.c`, `sdl/sdl_input.c`
(plus prototypes in `qcommon/qcommon.h` / `sys/sys.h`).

**Steps.**

1. Add `Com_PaceUsec()` (`clock_gettime(CLOCK_MONOTONIC)`) and
   `Sys_SleepUsec(int usec)` (`nanosleep` of the exact remainder; clamp negative
   to 0). Port `LIMIT_WaitDecision(minUsec, elapsed, marginUsec, minimized)` with
   the 1 ms `com_frameWaitMargin` and the 1,000 µs floor.
2. Replace the `minMsec` budget with `minUsec = 1000000 / com_maxfps`, keep EF1's
   one-frame bias clamp, and sleep the whole `remain - margin` with
   `Sys_SleepUsec`; spin only the margin.
3. Pump `Com_EventLoop` at a fixed 200 µs cadence while waiting
   (`Com_EventLoopAt(Sys_MillisecondsFromUsec(paceNow))` or the equivalent
   timestamped pump), instead of once per pass.
4. Switch `Sys_Milliseconds` to `CLOCK_MONOTONIC` with the same base semantics
   (all callers take deltas). Keep the wall-clock API (if any) separate.
5. Pad poll: add `in_padPollUsec` (default 1000, 0 = old behaviour), set
   `SDL_HINT_AUTO_UPDATE_JOYSTICKS` to `"0"` in `IN_InitJoystick`, and gate
   `IN_GamepadMove`/`IN_JoyMove` on the last-poll timestamp. One
   `SDL_LockJoysticks()` pair around the 27 accessors is the optional second
   step if the throttle alone is not enough.
6. Force `SDL_GL_SetSwapInterval(0)` in `gl_gles3_platform.c` on Android,
   ignoring `r_swapInterval`, for EF2's stated reason (a pending swap stalls
   subsequent GL calls, buffer writes included).

**Acceptance.** A row like EF2's `[PERF:fps] budget=16666usec
measured=16666usec` at the fixed scene, thread CPU (`/proc/<pid>/task/*/stat`)
down, input latency unchanged (pad test), and no frame-time regression. Roll
back with `com_frameWait 0`, `in_padPollUsec 0`.

**Risk.** Medium: pacing and input latency are player-visible. The exact-sleep
change is the same one EF2 shipped and confirmed (`measured==budget` on 514
rows); the pad throttle is EF2-confirmed and frame-rate independent.

---

## 7. What the SP port already does (do not redo)

### 7.1 Baseline `c101c97` (the tree this study is committed on)

* One vertex/IBO/UBO store allocated once, **one** `glBufferSubData` per draw
  instead of one per attribute; index store allocated once; UBO bound once per
  frame (`gl3_backend.c:1886-2020`, round 3 `c596948`).
* The 4 MB uniform staging buffer is **not** memset per frame (write-only ring,
  `gl3_backend.c:2873-2877`).
* Program binary cache `gl3_programs.bin` with a source/driver stamp
  (`:453-560`), prewarm at first registration (`:2414`), failed-permutation cache
  (`:1148`). Keyed `(shader_type, fog_stage)`, ~134 permutations.
* Only declared samplers are bound (`loc_textureN >= 0` guards, `:3508-3530`).
* MSAA policy: Mali/PowerVR capped to 1 sample when `r_ext_multisample <= 4`;
  Adreno keeps 4× (`:1536-1560`). Mip-chain completion (`:2312`).
* Screenmap/mirror target at 1/16 per axis (`:1603-1627`).
* Bloom chain identical to Vulkan, and `r_bloom 0` in the shipped Android
  defaults (`assets/baseEF/android_defaults.cfg:81`).
* VSync 0 from the cvar; `com_maxfps` 60 only in the round-4 main tree.
* Static world VBO **exists for Vulkan** (`renderervk/vk_vbo.c`) and is
  **disabled for GL3** (`gl3_backend.c:3614-3670`, `:3982`).

### 7.2 Round 4 `b645505` (main `a02961f`, not in this worktree)

* Three rotating geometry stores (`gl3_store[]`), append-only per frame, one
  fence per frame, persistent `GL_EXT_buffer_storage` + `GL_MAP_PERSISTENT` +
  `GL_MAP_COHERENT`; fallback one orphan per frame + append-only sub-data;
  growth 4 MB → 8 MB cap; uniform blocks in the same store with
  `glBindBufferRange`; `r_tessMap` A/B default 1.
* `GL3_UseProgram`, viewport, scissor and depth-range dedupe.
* Descriptor-slot completeness: `R_BindAnimatedImage` videoMap binds the
  uploaded scratch image; `RB_IterateStagesGeneric` clears
  `VK_DESC_TEXTURE0..2` per stage under `USE_GLES3_BACKEND`.
* `com_maxfps 120 → 60` in `android_defaults.cfg`.
* Explicitly **not** adopted: render thread, hwtex transcode, forked 2D window
  command, immediate-mode decompose, per-program table (`AUDIT.md:903`).

**Assessment of the non-adoptions.** hwtex is correctly rejected (EF1 ships
RGBA, and EF2's own device log says `transcode=none`). The 2D window command and
immediate-mode decompose are EF2 feature layers with no EF1 equivalent —
correct. The per-program table is unnecessary at 134 permutations — correct. The
render thread is *not proven* impossible: EF2 ships one context migrated between
threads with `SDL_GL_MakeCurrent`, and SP's SDL SMP layer simply lacks that
ownership. But it is a wall-time lever, not a CPU-burn lever, so deferring it is
right for this objective even if the stated reason is too strong.

---

## 8. Device verification kit

The profile is one capture. Every item above needs a before/after row. These are
the procedures; none require root except the kernel-symbol simpleperf run
(already used).

### 8.1 The baseline capture

```sh
# app-mode, 8 s, kernel symbols, same scene/save, 60 fps cap
simpleperf record --app com.voyager.efsp -g --duration 8 -o /data/local/tmp/sp.data
simpleperf report -i /data/local/tmp/sp.data --sort dso
simpleperf report -i /data/local/tmp/sp.data --sort symbol --dsym /path/to/symbols
# per-thread CPU, no profiler
for t in /proc/$PID/task/*; do ... utime+stime ...; done   # 10 s delta
```
Record: DSO shares, the nine named kernel rows, `stime`/`utime` per thread,
`/proc/<pid>/status` VmHWM, minor faults/s. Compare only at the same cap, map
and camera.

### 8.2 Per-item matrix

| item | A/B or row | pass |
|---|---|---|
| round-4 store | `r_tessMap 0` vs `1` (vid_restart) | kernel named rows fall ≥50 %; no visual change |
| store sizing | log `geometry stores: 3 x N KB` + `store low` rows | no repeated growth; no per-draw fallback after 2 frames |
| state/uniform/texture dedupe | `r_glDedupe 0/1` + `[GLES3:dedupe]` | skip ratio >60 %; `libGLESv2`/`stime` down; screenshots equal |
| static world | `r_vbo 0/1` + `found N VBO surfaces` | world visible, lit, textured; vertex bytes/frame down; draw count down |
| frame pacing | `[PERF:fps] budget/measured` + thread CPU | measured==budget±1 µs; pad latency unchanged |
| clock | simpleperf `__kernel_gettimeofday`/`__kernel_clock_gettime` | gettimeofday → ~0; monotonic rises |
| pad throttle | `in_padPollUsec 0/1000`; `SDL_Join`/`futex` rows | `Sys_SendKeyEvents` share down; no missed input |
| MSAA | `r_ext_multisample 1/4` | frame time/GPU busy; **quality gate** |
| 2D churn | `[2D:sum] draws`/frame + CPU | draw count/CPU down; UI pixel-equal |

### 8.3 Per-item verification (every P# in §2.1)

| # | method | pass |
|---|---|---|
| P1/P2/P3 | `r_tessMap 0` vs `1`, same save/camera; simpleperf DSO+symbol; `/proc` stime | `dcache`/`clear_page`/`memcpy_opt`/VMA rows fall; frame time not worse |
| P4 | read `GLES3: geometry stores: 3 x N KB` at init and after 60 s; `store low` rows | no growth after the first two frames; zero `store low` |
| P5 | force the fallback: `r_tessMap 1` on a context without `GL_EXT_buffer_storage`, or inspect the init arm row | append-only shape runs; no per-draw allocation (kernel rows) |
| P6 | screenshot A/B on a scene with multiple stores; check no stale-store geometry | pixels equal |
| P7 | add a draw-call counter; `r_tessLocal`-style A/B | draw count falls; screenshots equal |
| P8 | `r_vbo 0/1`; log `found N VBO surfaces`; screenshots; `[GLES3:bind]` audit | world present/lit/textured; vertex bytes/frame down |
| P9 | `[2D:sum] draws`/frame + CPU before/after | draw/CPU down; UI equal |
| P10 | bind-call counter | redundant binds → 0 |
| P11 | n/a (no pool) | — |
| P12 | attribute audit + screenshots | bytes equal |
| P13–P19 | `r_glDedupe 0/1`; `[GLES3:dedupe]` issued/skipped; screenshots | skip >60 %; state-correct |
| P20/P21 | program cold/warm rows; `late=` | cold ~2 s once; warm <40 ms; no late links in play |
| P22/P23 | `[GLES3:gltex]` text; asset census | `transcode=none` expected; no frame cost |
| P24 | n/a (no path) | — |
| P25 | screenshot non-square mipmapped textures (HUD/LCARS/world) | not black |
| P26 | `r_smp 1` vs `0`; frame-time distribution + thread CPU + screenshots | wall time down, total CPU flat, pixels equal |
| P27 | n/a | — |
| P28 | with P26 | same |
| P29 | `config.cfg` + `SDL_GL_GetSwapInterval` | cap 60, swap 0 |
| P30 | `[PERF:fps] budget/measured`; thread CPU | measured==budget±1 µs |
| P31 | simpleperf `__kernel_gettimeofday` / `__kernel_clock_gettime` | gettimeofday → 0 |
| P32 | `in_padPollUsec 0/1000`; `Sys_SendKeyEvents` share; pad test | CPU down, no missed input |
| P33/P35 | n/a (Vulkan/EGL) | — |
| P34 | n/a | — |
| P36 | count memcpys per draw or compare CPU | one copy, not two |

### 8.4 The traps in this device's harness

* `dumpsys gfxinfo` does not see the SDL GL surface (SP's own
  `perf-*/gfxinfo_summary.txt` shows 3 HWUI frames for the whole window). Use the
  engine's fps counter or SurfaceFlinger `--timestats`, never gfxinfo, as the
  pacing truth. EF2 hit the same wall (`PERF-REPORT.md:55-62`).
* `dumpsys SurfaceFlinger --latency` returned empty for the SDL layer in SP's
  captures (`sf_latency.txt` 9 bytes). **[SP-measured]**
* A probe-armed/debug build measures the instrument. EF2's readback probe cost
  7.4–12.4 ms/frame (`perf-root2/REPORT.md`), and its quiet boot is the only
  performance boot. SP's profile is a debug build; re-profile a quiet release-
  config build with symbols before quoting a user-facing win.
* The app is `profileable` (`AndroidManifest.xml:79`), so app-mode simpleperf
  works without root; kernel symbols need the rooted path used for the supplied
  capture.

---

## 9. Unknowns and places the record is silent

1. **No SP send/draw/byte counters.** The number of buffer writes per frame is
   unknown; the 450–660 estimate is borrowed from EF2's `[BE:ds]` and SP's 2D
   counter. Add a counter before claiming a per-send model.
2. **No EF2 A/B for the mapped store itself.** The before/after rows are
   different windows; the size-independence statement and the 12-vertex 11.8 ms
   stall are the evidence, not a clean fps delta.
3. **No EF2 A/B for the static arena.** The only numbers are gate counts
   (1,080/24,964 accepted in one window) and the open fully-lit BSP row. Its win
   is unquantified, and its current status is contradictory between
   `ANDROID_PORT.md:125` (`r_vboStatic 0`) and `ef2_android_defaults.h:233`
   (`r_vboStatic 1`).
4. **No EF2 number for state-bit or texture-bind elision.** Only the uniform
   cache has a direct hit-rate row (`unifskip/unifs`).
5. **No EF2 number for the 2D store path or the uniform-block skip.** The
   comments state the mechanism; the counters exist (`issued/skipped`) but no
   capture row is indexed here.
6. **No EF2 hit rate for the texture transcode cache**, and the device log says
   the path was off; the 96 MiB cache's value is unmeasured.
7. **No isolated `r_smp` measurement.** The r47 confirmation mixes `r_smp`,
   the job-pool takeover and the swapchain fix.
8. **The 25 % of kernel samples not named are unexplained** — scheduler, binder,
   futex, KGSL submission, or more allocation. Do not attribute them to the
   buffer sends without a new capture.
9. **MSAA's CPU/kernel contribution on Adreno 740 is not measured.** The profile
   shows 30 % GPU; MSAA is a GPU/bandwidth cost, but the resolve blit could have
   a small kernel component. A/B it; do not assume.
10. **SP's `r_smp` viability with the GL3 backend is untested.** EF2's mechanism
    proves the context can move; SP's SDL layer has no ownership code, so the
    integration is unproven.

---

## 10. Evidence index

### 10.1 EF2 documents

| path:line | quoted/used for |
|---|---|
| `docs/RENDERER.md:171-173` | ring of persistent pairs; `[BE:send] sum=723374us batches=3552 first=239us mid=723135us` |
| `docs/RENDERER.md:175-177` | 2 MiB store vs 45,917 verts/frame; `fall=10055`; 10,988–11,795 faults/s |
| `docs/RENDERER.md:179-181` | refused map ⇒ append-only sub-data; `arena=1` |
| `docs/RENDERER.md:183-185` | one VAO a store; rotation correctness |
| `docs/RENDERER.md:187-189` | mapped store: `glBufferData` 220×/frame; 12-vertex send 11.8 ms; three stores + fence |
| `docs/RENDERER.md:191-193` | static world arena predicate and bake |
| `docs/RENDERER.md:201` | PC capture `arena=0`, 18.8k–80k batches/s |
| `docs/RENDERER.md:219-221` | walk pack job, 2.9× host |
| `docs/ANDROID_PORT.md:123-129` | EF2 defaults: `com_maxfps 60`, `r_swapInterval 0`, `r_smp 1`, `r_jobs -1`, `r_vboStatic 0` |
| `docs/ANDROID_PORT.md:326-338` | `qa_probe`; quiet boot is the only performance boot |
| `personal/PERF-REPORT.md:11-53` | GPU 21 %, CPU-bound; UI ~20 %, collision ~10 %, skeleton ~10 % |
| `personal/PERF-REPORT.md:100-157` | pad poll 54 locks × ~280/frame; 5.87 % of app CPU |
| `personal/PERF-REPORT.md:159-190` | gettimeofday 1.90 % + clock_gettime 0.27 % |
| `personal/PERF-REPORT.md:201-230` | 42 % backend stalls; stream problem |
| `personal/OPEN_ISSUES_AND_PROBLEMS.md:221-235` | 64 KiB lightmap staging/fence storm; fix |
| `personal/OPEN_ISSUES_AND_PROBLEMS.md:2962-2990` | r47: r_smp + job pool + swapchain, operator-confirmed |
| `personal/OPEN_ISSUES_AND_PROBLEMS.md:65-88` | GLES3 fully-lit BSP; static bake is last unread suspect |
| `personal/OPEN_ISSUES_AND_PROBLEMS.md:2948`, `:3479-3481` | Vulkan arena `r_vboStatic 0` |
| `personal/handover/lane-evidence-1107/perf-root2/REPORT.md` | 9.2 MB readback 7.4–12.4 ms/frame; probe tax |
| `personal/handover/wt-snapshots/ui-cost.patch` | "write into it after the GPU has read it is a driver shadow copy of the whole buffer" |

### 10.2 EF2 code

| path:line | mechanism |
|---|---|
| `renderergles3/tr_vbo.c:36-41` | `rbVertex_t`, 52-byte interleaved format |
| `tr_vbo.c:43`, `:458-460` | 8-slot ring, allocated once |
| `tr_vbo.c:52-75` | `RB_BindBuffer`/`RB_BindVAO` dedupe |
| `tr_vbo.c:118-136` | store sizing and spill note |
| `tr_vbo.c:170-176` | `r_tessFresh` A/B and Mali 47,093 vs 381,283 |
| `tr_vbo.c:519-560` | ring send; per-send `glBufferData` |
| `tr_vbo.c:644` | `RB_VboStaticRecord` |
| `tr_vbo.c:765` | `RB_StaticBatch` gate |
| `tr_vbo.c:884` | `RB_VboStaticBake` |
| `tr_vbo.c:963-1045` | local device draw / multi-draw |
| `tr_vbo.c:1082-1110` | `RB_VboArenaMapPair` |
| `tr_vbo.c:1193-1240` | frame map; fence wait `:1173-1190`, plant `:1437` |
| `tr_vbo.c:1307-1314` | growth policy |
| `tr_vbo.c:1491-1590` | `RB_VboArenaSend` |
| `tr_vbo.c:1606-1690` | `RB_VboImmSend` |
| `tr_vbo.c:1690-1745` | `RB_VBO_DrawTessArrays` pack |
| `tr_backend.c:208-280` | `GL_Bind`, `GL_BindMultitexture` |
| `tr_backend.c:283`, `:323` | `GL_Cull`, `GL_TexEnv` |
| `tr_backend.c:524` | `GL_State` diff |
| `tr_program.c:249-264`, `:1159-1193` | uniform cache |
| `tr_program.c:2265-2336` | 2D uniform block skip |
| `tr_program.c:807-860` | `GLES3_PrebuildPrograms` |
| `tr_program.c:740-780` | program cache load/save |
| `tr_program_table.inc` | 144 keys |
| `tr_init.c:1284-1286` | `r_smp` forced 1 |
| `tr_init.c:1627` | prebuild call |
| `qcommon/common.c:1727` | `com_maxfps 60` |
| `qcommon/common.c:1732-1733` | `com_frameWait`, margin 1 |
| `qcommon/common.c:1952-2180` | µs budget, exact sleep, 5 kHz pump |
| `sys/sys_unix.c` | `Sys_SleepUsec`, monotonic `Sys_Milliseconds` |
| `sdl/sdl_input.c` | pad throttle + `SDL_HINT_AUTO_UPDATE_JOYSTICKS` |
| `renderergles3/gl_gles3_platform.c:279-284` | Android vsync forced off |
| `renderergles3/gles3_renderthread.c:42-96`, `:150-220` | GL context ownership |
| `renderergles3/tr_world.c:527-560` | per-page dynamic lightmap upload (GLES3) |

### 10.3 EF2 captured rows (quoted)

```
[BE:send] sum=723374us batches=3552 first=239us mid=723135us
[BE:send] window=1000ms batches=13285 runs=120 sum=5456us first=109us mid=5347us
          max=51us gapMax=8675us verts=421905 big=120 bigVerts=87120 arena=2 fall=0
          w=26570 loc=0 st=0 md=0 sq=0 d2=2640 d2sum=886us surfs=24881 …
[BE:send] window=1001ms batches=31666 runs=104 sum=103531us first=269us
          mid=103262us max=413us gapMax=7995us verts=5793261 big=3580
          bigVerts=3298830 arena=2 fall=10055 w=62424 …
[BE:send] window=1007ms batches=31167 runs=114 sum=51368us first=291us
          mid=51077us verts=5234548 big=3336 bigVerts=2579200 arena=2 fall=7729 …
[BE:send] window=1000ms batches=24964 runs=120 sum=31098us … arena=2 fall=139
          w=48848 … st=1080 … gw=5400 gd=5856 gi=12148 gs=0 gr=480 rc=29201
[BE:ds] roots=120 window=1000ms walk=2.4/5.4 end=2.0/0.3 … surfsN=581.9/1235
        batchN=95.6/1 vertN=4224.6/750 stageN=95.6/1 drawN=206.4/1
        unifs=217.6/1 unifskip=5674.6/1 binds=200.3/1 …
[BE:arm] store: map=1 legacy=0 fresh=1 -> mapped ran=2 dead=0 why=0
         asked(0x0) carried=… orphans=0 f=…
[PROGCACHE:pc] sweep state=nofile entries=89 … cold=2607.9ms … wrote=489828B
[PROGCACHE:pc] sweep state=loaded entries=111 … saved=2102.2ms restored=26.4ms
[PERF:fps] t=1s fps=60 drift=+0% base=60 fe=1ms be=57ms park=0ms frames=60 smp=1
budget=16666usec measured=16666usec
[GLES3:gltex] s3tc=1 etc1=1 etc2=1 … -> compressed_path=none transcode=none
              software_decode=yes
```

Rows without a path are in `personal/scratch/perf-*/` and
`personal/evidence/perf-logs/`; the canonical statements are the
`docs/RENDERER.md` quotes above.

### 10.4 SP code and captures

| path:line | what |
|---|---|
| `renderergles3/gl3_backend.c:1082` | `GL3_GetProgram` (program build/lookup) |
| `:1274` | `GL3_SetState` (~14–18 state calls/draw) |
| `:1536` | `GL3_ChooseSamples` (tiler MSAA cap) |
| `:1742` | `GL3_ResolveMSAA` |
| `:1886-2020` | init: stores, uniform staging, targets |
| `:2414` | `vk_prewarm_pipelines` |
| `:2589` | `vk_upload_image_data` |
| `:2830-2990` | begin/end/present frame |
| `:3205` | `GL3_BindTessellation` |
| `:3326` | `vk_bind_index_ext` |
| `:3372` | `GL3_BindTextureUnit` |
| `:3385` | `GL3_UploadUniforms` |
| `:3423` | `vk_draw_geometry` |
| `:3614-3670` | `vk_alloc_vbo`, `VBO_*` stubs |
| `:3982` | `R_BuildWorldVBO` no-op |
| `renderervk/vk_vbo.c:484-680` | EF1 static world VBO builder |
| `renderervk/vk_vbo.c:783-850` | queue/merge/draw items |
| `renderervk/tr_surface.c:312-327` | static VBO draw branch |
| `renderervk/tr_shade.c:957-1150` | stage iteration, per-stage uniforms |
| `renderervk/tr_init.c:1792` | `r_smp 0` default |
| `renderervk/tr_init.c:2228` | prewarm call |
| `qcommon/common.c:2934-2936` | `com_maxfps` default (0/85) |
| `qcommon/common.c:3325-3343` | EF1 ms budget / `NET_Sleep` |
| `sys/sys_unix.c:214-225` | `gettimeofday` |
| `sdl/sdl_input.c:981-1060`, `:1151` | unthrottled pad poll |
| `sdl/sdl_glimp.c:1450-1600` | SMP handoff without GL context ownership |
| `src/CMakeLists.txt` | GLES3 target excludes `vk_vbo.c` |
| `assets/baseEF/android_defaults.cfg:62-95` | SP defaults: picmip 0, subdivisions 4, lodbias 0, MSAA 4, bloom 0, swap 0, cap (120→60 in round 4) |
| `perf-20261209-161536/…`, `perf-20261209-162626/…` | SP gfxinfo/frames captures (gfxinfo sees only HWUI) |

---

## 11. Bottom line

The SP port's cost is a **driver allocation per buffer send**, and EF2's record
is a controlled, measured demonstration of that mechanism and its cure. Round 4
has just ported the cure; the first job is to prove it on the device with the
built-in A/B. If the kernel rows collapse, the port is over the main wall and
the remaining work is ordinary: fewer driver calls per draw (EF2's state, bind,
uniform caches), world geometry that is not re-sent every frame (the EF1
`vk_vbo` builder that is already in the tree), and the frame-loop policy
(EF2's exact sleep, 5 kHz pump, 1 kHz pad poll, monotonic clock). If the kernel
rows do **not** collapse, the store is not the arm that ran or the driver is
still shadow-copying; the decision table in §8.2 says which row to read.

Do not port EF2's hwtex transcode, dynamic-lightmap staging, Vulkan pipeline
cache/descriptors, 2D spans or tiled-MSAA policy: the EF1 data and front end do
not have the inputs those fixes consume. Do not expect EF2's UI/collision/
skeleton findings to pay here: the SP profile's app-side DSO shares are too small
for them to be the measured cost.