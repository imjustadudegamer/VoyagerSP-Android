# EF2 performance plan — implementation status

Implementation of the prioritised plan in `docs/EF2-PERF-STUDY.md`, on branch
`agent/perf-plan` (baseline: current main, version 1.3.15 / GLES3 round 5).

No device was available while this was written. Everything below is either a
code fact (file/function) or an **estimate** carried from the study's evidence
labels; the column "confidence" says which. The device matrix in §5 is the
gate: an item is "implemented" only once its row passes on the Thor.

The port is still one shared `renderervk/tr_*.c` front end compiled twice
(`USE_VULKAN` = shipping Vulkan, `USE_VULKAN` + `USE_GLES3_BACKEND` = GLES3
module). Vulkan changes are called out individually in §3.4.

---

## 1. Per-item status

| # | plan item | status | expected win at 60 fps | confidence | A/B switch |
|---|---|---|---|---|---|
| 1 | Instrumentation + per-draw dedupe (state / texture / uniform / pipeline constants) | **implemented** | 0.6–1.8 ms | medium | `r_glDedupe 0/1`, `r_glStats 1` |
| 2 | Static world vertex arena (`vk_vbo.c` in the GLES3 target) | **implemented, default off** | 0.5–2.0 ms + fewer draws | low–medium, **high visual risk** | `r_vbo 0/1` (latched) |
| 3 | Frame pacing: exact-µs wait, 5 kHz pump, 1 kHz pad poll, monotonic clock, forced swap 0 | **implemented** | 0.3–1.0 ms (clock/pacing; pad throttle inert in SP) | medium | `com_frameWait 0/1`, `in_padPollUsec 0/1000` |
| 4 | Direct pack into the mapped store + store cap/`store low` telemetry | **implemented** | 0.3–0.8 ms | medium | `r_tessMap 0/1` |
| 5 | 2D uniform-block skip + program-prewarm completeness | **implemented** | 0.1–0.3 ms + load-time | low; prewarm high | `r_glDedupe 0/1`, `r_glStats 1` |
| 6 | Interleaved vertex format + per-store VAO/base-vertex (P12/P7) | **evaluated, deferred** | 0.3–0.8 ms | low | — |
| 7 | 2D draw/window churn beyond the uniform block (command batching) | **evaluated, mostly not transferable; block skip landed** | 0.1–0.4 ms menus | low | — |
| 8 | Program/pipeline prewarm completeness | **implemented** | load-time only | high | — |
| 9 | Render thread (`r_smp 1`) | **not implemented by instruction** | wall time, not CPU | — | — |
| 10 | MSAA / quality A/B | **not implemented by instruction** | GPU/thermal | unknown | — |

"Needs device proof" for items 1–5 and 8: every pass/fail criterion is in §5.
Items marked implemented are code-complete and build-clean on both targets, not
device-proven.

---

## 2. What was built

### 2.1 Item 1 — instrumentation and per-draw dedupe

Files: `renderergles3/gl3_backend.c` only.

* **`r_glStats`** (default `0`, not archived): once per second prints
  ```
  [GL3:frame] t=1000ms frames=60 draws=... indexed=... verts=... indexes=...
              attr=... sends=... bytes=... store=used/size peak=... fallbacks=...
  [GL3:dedupe] state=I/S tex=I/S unif=I/S prog=I/S ubo=skip late=N
  ```
  Draws/indexed/verts/indexes, attribute-pointer calls, driver sends and bytes,
  store use/peak/fallbacks, and the issued/skipped split of every cache. `late`
  is programs built after the prewarm sweep (§2.5). When `r_glStats` is 0 the
  only cost is one cvar sample per frame plus a predictable test per counter.
* **`r_glDedupe`** (default `1`): the A/B switch. `0` issues every call exactly
  as the previous round did.
* **`GL3_SetState`** now hashes the state it applies (`state_bits` after the
  depth-fragment mask, `shader_type`, culling side, mirror, polygon offset,
  depth-clear, shadow phase, line width, and the two polygon-offset cvars) into a
  64-bit key and returns early on a match (EF2 `GL_State`).
* **`GL3_BindTextureUnit`** caches the texture name per unit (EF2 `GL_Bind`).
* **Uniform value cache** is EF2's `GLES3_UniformCached`: a 2048-slot
  direct-mapped table keyed `(program*31 + location) & 2047`, up to 16 floats,
  compared byte-for-byte; a collision only costs the call it would have made.
  It caches **values**, never the UBO contents (the block is per-draw).
* **Per-pipeline constants** in `vk_bind_pipeline` are skipped when the same
  pipeline index is bound consecutively; the uniform cache alone would make each
  call a no-op, this also removes the probes.
* **Invalidation** (a direct GL write must never leave a cache claiming
  otherwise): `GL3_BeginTarget`, `GL3_ResolveMSAA`, the 2D phase
  (`GL3_Begin2DPhase` — state, texture units **and** uniform cache), the bloom
  chain, the flare visibility/render passes, `vk_clear_color`/`vk_clear_depth`,
  `vk_present_frame`, `vk_create_image`/`vk_upload_image_data` (textures), and
  `vk_shutdown`. A `r_glDedupe 0→1` toggle at runtime also clears the caches.

### 2.2 Item 2 — static world vertex arena

Files: `src/CMakeLists.txt`, `renderervk/tr_local.h` (comment only),
`renderervk/tr_init.c` (default), `renderergles3/gl3_backend.c`.

* `renderervk/vk_vbo.c` is compiled into `renderer_gles3` (it was in the
  `REMOVE_ITEM` list) and `USE_VBO` is defined for that target, so the same
  static-surface path Vulkan uses is compiled in. `vk_vbo.c` only calls four
  backend hooks.
* `vk_alloc_vbo` creates one `GL_STATIC_DRAW` buffer holding the whole map blob
  and stores its name in `vk.vbo.vertex_buffer`.
* `vk_tess_index` stages the short (`< MIN_IBO_RUN`) index runs in CPU memory
  and returns a byte offset; `vk_bind_index_buffer` binds either the static blob
  or the soft index buffer (uploading only the delta once per frame);
  `vk_draw_indexed` issues the GL draw with the byte offset. `VBO_RenderIBOItems`
  (in `vk_vbo.c`) loops the merged device runs and then the soft runs.
* `vk_bind_geometry` points the program's declared attributes into the blob at
  `shader->vboOffset` / `normalOffset` / stage `rgb_offset[]` / `tex_offset[]`;
  no per-item vertex offset is needed because the builder shifted every index by
  the shader's whole vertex count.
* `vk_bind_index` returns without uploading tessellation indexes when a VBO run
  is active, and `vk_draw_geometry` calls `VBO_RenderIBOItems()` instead of the
  streaming draw.
* **`r_vbo` defaults to 0 for the GLES3 module** (`tr_init.c`, scoped by
  `USE_GLES3_BACKEND`; Vulkan keeps 1). At 0 the builder returns before
  allocating, `shader->isStaticShader` stays false, `tess.vboIndex` never
  becomes non-zero, and the front end tessellates exactly as before. The
  streaming path's bytes and layout are unchanged.
* **Opt-in gate:** `r_vbo` is shared with Vulkan, whose default is 1 and whose
  sessions archive `seta r_vbo "1"` into the same config. `R_BuildWorldVBO`
  therefore asks `vk_static_vbo_enabled()` instead of the cvar directly: Vulkan
  answers from `r_vbo` exactly as before, while GLES3 requires the value to have
  been set **after renderer init**. The `modificationCount` baseline is captured
  once per process in `vk_create_pipelines` (which runs after `R_Register`, so
  the config has been read) and remembered in the engine cvar `r_vboSeen`, so it
  survives the module reload a `vid_restart` performs. A value inherited from
  the shared config cannot silently enable the arena, a console `/r_vbo 1`
  before the map load is the A/B, and Vulkan's archived value is never rewritten
  by a GLES3 session. GLES3 registers the cvar non-latched: the arena is chosen
  when the map is built, so a change takes effect on the next map load.
  A `+set r_vbo 1` **on the command line is treated as inherited** (it is read
  before the baseline); use the console or an `exec` after startup.
* Memory: the blob is one map-sized GL buffer (logs its KB), and `r_vbo 1`
  therefore raises graphics memory by that amount; the front-end hunk copy is
  freed after upload.

### 2.3 Item 3 — frame pacing and input policy

Files: `qcommon/common.c`, `qcommon/qcommon.h`, `sys/sys_unix.c`,
`sdl/sdl_input.c`, `renderergles3/gl_gles3_platform.c`.

* `Com_PaceUsec()` (`CLOCK_MONOTONIC`, µs) and `LIMIT_WaitDecision()` (the whole
  remainder minus a `com_frameWaitMargin` spin, µs floor 1000) are EF2's.
* The client wait is: budget `1000000/com_maxfps`, a one-frame-each-way bias
  clamp, one `Sys_SleepUsec(remain - margin)`, then a spin that pumps events on
  a fixed **200 µs** cadence (`Com_EventLoopAt`), with a final pump after
  `IN_Frame()` so its queued input reaches the game this frame.
  `msec` is computed from the wait clock against the previous frame's
  `com_frameTime`, so a 60 Hz frame hands the simulation ~16 ms, not ~0.
* `Sys_Milliseconds` reads `CLOCK_MONOTONIC`; `Sys_MillisecondsFromUsec` maps a
  pace sample onto the same millisecond timeline. All existing callers take
  deltas.
* `com_frameWait` (default 1, not archived) is the A/B: 0 restores the old
  whole-ms `NET_Sleep` + spin shape. `com_frameWaitMargin` (default 1 ms) is the
  spin margin.
* **The dedicated branch keeps the old EF1 loop verbatim**, including
  `SV_SendQueuedPackets()`, so a dedicated host is unaffected.
* `in_padPollUsec` (default 1000, not archived): `IN_JoyMove` returns until the
  interval has elapsed, and `IN_InitJoystick` sets
  `SDL_HINT_AUTO_UPDATE_JOYSTICKS "0"` so SDL does not update every joystick on
  every event-pump pass. 0 restores the per-pass poll. **SP caveat:** `IN_Frame`
  already polls the pad once per frame, so at 60 fps the 1 kHz throttle is inert
  (it guards a future per-pump poll rather than removing an existing per-pass
  one). The EF2 measurement of ~5.9 % of app CPU does not transfer one-for-one;
  the clock/pacing part of item 3 is the one expected to pay here.
* On Android `GL3_PlatformInit` forces `SDL_GL_SetSwapInterval(0)` and logs it;
  EF2's reason is that a pending swap stalls subsequent GL calls, buffer writes
  included. Desktop/other platforms keep the `r_swapInterval` behaviour.

### 2.4 Item 4 — direct pack, store ceiling, `store low` telemetry

File: `renderergles3/gl3_backend.c`.

* `GL3_BindTessellation` and `GL3_BindLightingGeometry` resolve every source,
  reserve the whole draw, then copy each slice **straight into the persistent
  mapping** (`mapped + base + slice_offset`). A mapped draw is now one memcpy
  per attribute and no staging pass and no driver call; the previous shape
  copied staging→map (two copies). On the orphan/sub-data arm the staging image
  and single `glBufferSubData` are kept unchanged.
* Store ceiling raised 8 MiB → **16 MiB** (3 stores → 48 MiB worst case) and
  growth is now "twice the measured peak, 1 MiB steps" (EF2 policy), so a frame
  that just overran does not overrun again.
* `geometry store low` now reports frame use, the rejected draw's size, a
  session fallback count and the new target size, and re-arms when the store is
  recreated; the counter also appears in `[GL3:frame]` as `fallbacks=`.

### 2.5 Item 5 — 2D churn and prewarm completeness

File: `renderergles3/gl3_backend.c`.

* **2D uniform-block skip (P17):** `GL3_UploadUniforms` compares this draw's
  128-byte block with the block it last appended **in the same frame**; on a
  match it neither appends nor rebinds (`ubo=` in `[GL3:dedupe]`). Same-frame
  only, because the store behind the old binding is reused `GL3_STORE_COUNT`
  frames later. HUD/menu pages repeat the same block across widgets, so this
  removes a memcpy + `glBindBufferRange` per repeated widget.
* **Prewarm completeness:** `vk_prewarm_pipelines` now also builds the two
  programs that are not pipeline defs — the bloom chain (when `r_bloom`) and the
  flare visibility program — so neither links on first use in a fight. The flare
  default uniform is now set with the program current (the old code could issue
  it against another program). Any program still built after the sweep is
  counted and named once:
  `GLES3: program built after the prewarm sweep: shader type N fog stage F (late link)`.
  The prewarm row reports the number built and the time.

---

## 3. Explicitly not implemented / rejected (with reasons)

### 3.1 Item 6 — interleaved vertex format, per-store VAO, base-vertex (P12/P7)

Evaluated, not implemented this round. The current store is structure-of-arrays
with one `glVertexAttribPointer` per input; base-vertex/index-shifted draws
already do the job the static VBO needs (the VBO blob shifts indexes, and the
per-draw streaming path does not need a base vertex). Interleaving would change
the pack layout and every attribute offset for both the streaming and VBO paths
— a large byte-layout change for a cache-locality win the profile does not show
as the bottleneck (the measured cost is per-send driver work, which items 3–4
remove). Per-store VAOs would also require re-pointing per draw anyway because
the stores are append-only. Keep as a future item, gated on a device profile
that shows vertex fetch/CPU pack dominating.

### 3.2 Item 7 — 2D draw/window churn beyond the block skip

EF2's 2D win is a per-widget "window command" and state span layer; EF1's front
end emits `RB_StretchPic` commands and the GLES3 backend already owns the 2D
phase, so the EF2 mechanism does not transfer (the study reaches the same
conclusion). Merging consecutive 2D quads would need a deferred 2D batch in the
shared command execution (`tr_backend.c`), i.e. a front-end behaviour change
riskier than its 0.1–0.4 ms menu-only expectation. The safe part that does
transfer — the uniform-block skip and the per-draw caches — is in items 1/4.

### 3.3 Items 9 and 10

Not implemented by instruction. The render thread needs GL-context ownership in
the SDL SMP layer and is a wall-time lever, not a CPU-burn lever; MSAA/quality
is a GPU/thermal A/B that needs a quality gate. Both remain in the study's plan.

### 3.4 Vulkan impact

* `gl3_backend.c`, `gl_gles3_platform.c`, the GLES3 CMake target and the
  `USE_GLES3_BACKEND` branch in `tr_init.c` are not in the Vulkan module.
* `renderervk/tr_local.h`: comment only. `renderervk/tr_init.c`: the `r_vbo`
  default is split by `USE_GLES3_BACKEND`; Vulkan still sees `"1"`.
* Shared engine files (`common.c`, `sys_unix.c`, `sdl_input.c`,
  `qcommon.h`): pacing, clock and pad poll are renderer-independent. The new
  default changes pacing for Vulkan too, but it is not renderer semantics, and
  `com_frameWait 0` / `in_padPollUsec 0` restore the previous shape exactly.
  The dedicated server branch is the old loop verbatim.
* The seam check (`tools/check-renderer-seams.sh`) is green with the one
  reviewed entry updated: the `r_vbo` site now records the `USE_GLES3_BACKEND`
  split instead of the old single guarded line.

---

## 4. Build evidence

| target | command | result |
|---|---|---|
| Android (NDK 29) | `bash gradlew :app:assembleDebug --offline` | **BUILD SUCCESSFUL** |
| Linux | `cmake -S app/src/main/cpp -B app/src/main/cpp/build-linux -G Ninja -DEF_PLATFORM=linux -DCMAKE_BUILD_TYPE=Release` then `cmake --build …` | **BUILD SUCCESSFUL** |
| seam check | `tools/check-renderer-seams.sh` | **175 site(s), all audited** |

`versionCode`/`versionName` are untouched.

---

## 5. Device verification matrix

Everything is compared at the **same map, save, camera and cap** (`com_maxfps
60`, `r_swapInterval` irrelevant on Android now). Pull the log with
`tools/pull_device_log.sh`; attach-only CPU/GPU/fault windows with
`tools/device_perf.sh cpu|gpu|frames|faults N`.

The instrumentation row is the primary evidence. Turn it on with `/r_glStats 1`
(console) for the A/B runs and off afterwards; it is `0` in the shipped config.

### 5.1 Item 1 — dedupe

| | |
|---|---|
| A/B | `/r_glDedupe 0` → restart/play same scene → `/r_glDedupe 1`; also `r_glStats 1` |
| log | `[GL3:dedupe] state=I/S tex=I/S unif=I/S prog=I/S ubo=N late=N` once per second |
| pass | combined skip ratio > 60 % (the study's EF2 reference: ~96 % of uniform writes); `libGLESv2_adreno` share and `stime` fall at equal frame time; pixels equal between the two arms (menus, HUD, world, stencil shadows, mirror). |
| fail hints | a visual difference only with dedupe on points at a missed invalidation; the four direct-writer sites above are the first to check. `state` issued≈skipped but `unif` low means the per-pipeline constants are mostly first-time (expected on a menu page). |

### 5.2 Item 2 — static world VBO (the high-risk item)

| | |
|---|---|
| A/B | set `/r_vbo 1` (after the renderer is up; it must be a change this session) and reload the map (`vid_restart` or load the same save); same camera; then `/r_vbo 0` and reload for the reference. Default is 0, and an `r_vbo 1` inherited from a Vulkan session's config does not enable the arena. |
| log | with 1: `GLES3: static world VBO N KB uploaded (r_vbo 1)` and `...found N VBO surfaces (X vertexes, Y indexes)`; `[GL3:frame]` shows fewer `sends/bytes` and fewer `draws`; with 0 no VBO line and the pre-1.3.16 numbers. |
| pass (all four) | (1) **world visible, lit and textured** — check a lightmapped room, a two-stage additive detail shader, a skybox, a fogged room, a stencil shadow caster, and a transparent surface; (2) screenshot A/B at a static view: no missing/white `*lightmap` surfaces, no shifted geometry, no missing decals; (3) a 10 s static-view framebuffer hash equal between arms (same MSAA state); (4) `[GL3:frame]` vertex bytes/frame and draw count fall. |
| known risks | EF2's two precedents: the fully-lit BSP and the Vulkan arena's lost world textures (AUDIT references in the study §2.3). The arena covers only `isStaticShader` surfaces; if anything looks wrong, keep `r_vbo 0` and report which surface/iterator. |
| rollback | `r_vbo 0` + `vid_restart`; the streaming path is unchanged. |

### 5.3 Item 3 — pacing/input

| | |
|---|---|
| A/B | `/com_frameWait 0` (old loop) vs `1` (default); `/in_padPollUsec 0` vs `1000` |
| log | no new row is needed: the `[GL3:frame]` `t=…ms frames=N` gives achieved frames; `tools/device_perf.sh cpu 30` shows thread `stime`/`utime`; `faults` unchanged or lower. |
| pass | at `com_maxfps 60` a 1000 ms window reports `frames≈60` with no drift; CPU (per-thread utime+stime) lower with the new wait than with `com_frameWait 0`; pad input latency unchanged (movement, fire, menu navigation; touch unaffected); no audio stutter. |
| fail hints | a frame count below ~58 at 60 with the new wait means the budget/sleep path is over-waiting (check `com_frameWaitMargin`); a stalled pad means the poll throttle is too coarse (set `in_padPollUsec 0`). |

### 5.4 Item 4 — direct pack/store

| | |
|---|---|
| A/B | `r_tessMap 0` (per-draw sub-data) vs `1` (default) |
| log | init line: `GLES3: geometry stores: 3 x N KB, persistent-mapped …` (the Adreno 740 must now take this arm; the 1.3.15 extension probe fix is in); no `geometry store low` rows after the first two frames; `[GL3:frame] store=used/size peak=… fallbacks=0`. |
| pass | persistent arm taken, zero `store low` after settling, `sends` per frame near zero on the mapped arm (the `[GL3:frame]` row counts driver sends only), and the simpleperf kernel rows (`__pi_dcache_clean_poc`, `__pi_clear_page`, `memcpy_opt`, VMA walkers) collapse vs `r_tessMap 0`. |
| note | a `store low` line names the size and the new target; if it repeats every second the ceiling (16 MiB) is still too small for that map — report the row, do not raise it on device. |

### 5.5 Item 5 — 2D block skip and prewarm

| | |
|---|---|
| A/B | `r_glDedupe 0/1` with `r_glStats 1` on the same menu page |
| log | `[GL3:dedupe] … ubo=N` (N > 0 on a HUD/menu page); `GLES3: prewarmed N programs (M total) in T msec`; **no** `program built after the prewarm sweep … (late link)`; `late=0` in the dedupe row. |
| pass | `ubo` > 0 on a repeated-widget page; no late-link line after the loading screen (first flare and bloom included); the menu/HUD remains pixel-equal. |
| fail hints | a late link names the permutation; a bloom late link means `r_bloom` was off at prewarm and on later (expected if toggled at runtime; restart to re-prewarm). |

### 5.6 Item 8 — prewarm cold/warm (same row)

Cold first run: `prewarmed N programs (M total) in T msec` (the study's EF2
cold reference is ~2.0–2.6 s for 89–111 entries; this port's cache is its own
equivalent). Warm run: the prewarm row is small (cache restore) and `late=0`.
Any late link in play is a fail.

### 5.7 Not run by this matrix

Items 6, 7, 9 and 10 have no device row this round (6/7 deferred, 9/10 out of
scope by instruction). If item 6 is picked up later, the gate is byte-identical
frames plus an attribute audit; if 10 is, the gate is a quality A/B, not a CPU
row.
