# renderer_gles3 — launch test guide

This is for the first run **when the user decides to boot the game**. Nothing
here has been executed by the developer; the renderer is built and statically
verified (ELF, shader validation).

> **1.3.9 removed all debug instrumentation.** The per-call GL probe, the
> `GL3_TRACE` call tracing, the draw probe, the one-shot dumps and the
> `gles3_selftest` console command are gone from the shipped path on purpose.
> What the log contains now is real reporting only: backend/driver info, target
> completeness, shader compile/link failures, a missing embedded shader source,
> a full program table, out-of-range image sub-uploads, and GL errors with the
> pass that raised them. The historical sections below (§6–§10) describe the
> probes that existed while 1.3.5–1.3.8 were being diagnosed; their log lines
> are no longer printed.

## 0. Status you are testing

`renderer_backend_ready()` returns 0, so the client keeps using Vulkan. The
GLES backend is opt-in:

* **without a rebuild**: put `seta cl_renderer "gles3"` and
  `seta gles3_forceReady "1"` in `efspconfig.cfg` (or pass
  `+set cl_renderer gles3 +set gles3_forceReady 1`), then start the game;
* the forced case loads `librenderer_gles3.so`, runs `GetRefAPI`, and either
  initializes (log below) or returns NULL and the client falls back to Vulkan
  automatically (the "Load/fallback" path in `AUDIT.md §6`).

`gles3_forceReady` is read only by the game client, never by the module probe,
so the video menu keeps offering Vulkan only until readiness is turned on in
code (`gl3_backend.c`, `renderer_backend_ready`).

## 1. What to run

1. Start the game with the two cvars above.
2. Watch the log (`qconsole.log` in the game home dir, or `adb logcat -s
   VoyagerSP` on Android; `developer 1` shows the console).
3. Enter a map and play a few minutes, including a fogged room, a stencil-shadow
   caster (`cg_shadows 2`) and the HUD.
4. Compare the same scene under `setrenderer vulkan` if anything looks off.

## 2. What the log must print, stage by stage

```
----- Initializing Renderer ----
GLES3: vendor   : ...
GLES3: renderer : ...
GLES3: version  : OpenGL ES 3.2 ... (ES 3,2)
GLES3: config   : 1920x1080 depth=24 stencil=8 multisample=0 (samples=1) fbo=1
GLES3: extensions: ...
GLES3: target main      : complete (1920x1080, colour=.., depth=..)
GLES3: target screenMap : complete (120x67, colour=.., depth=..)   <- 1/16 per axis, like Vulkan
GLES3: backend initialized (1920x1080, gamma pass on, programs=N)
```
(`programs=0` at this point is normal: programs compile on first bind. A
`target ... : INCOMPLETE` warning names the attachment that cannot render.)

Acceptance, from the log alone:
* no `GLES3: shader source '...' is missing from the embedded table` — that is
  the class of fault that made fog a dead pass until 1.3.9;
* no `GLES3: could not build program for shader type ...` and no
  `GLES3: program cache full` — either one means some pass/permutation is being
  skipped (the table is now the Vulkan backend's 2304-entry limit and a failed
  build is attempted once, so a *repeating* line is always a real problem);
* no `GLES3: <GL error name> at <pass> (gl3_backend.c)` — the sweep names the
  pass that raised it and prints at most 16 lines;
* at most one `GLES3: image '...' subimage ... outside texture ...` per session.

## 2a. 1.3.10 acceptance — depth, 2D and lighting (read this first)

Four things to check on the first run of this build, in this order. None of
them needs a console command beyond the log.

**1. Depth / z-fighting (the clip-space fix).** Walk up to a wall with a decal,
a fence/grate and a distant corridor in view. Distant, nearly coplanar surfaces
must not shimmer, and the world must still be drawn with the correct near/far
clipping (nothing vanishes at the far plane). The projection is now the GL
[-1,1] one in reversed order; the whole 24-bit depth buffer is used instead of
its upper half. If the picture is unchanged in depth *and* the z-fighting is
gone, that is the expected result. If the world is suddenly inverted in depth
(everything drawn back-to-front / the near wall hidden behind the far one), the
sign of `R_SetupProjectionZ()`'s GLES3 branch is wrong — report it, do not
patch it locally.

**2. 2D after the 3D scene.** Load a map and look at the HUD (health/ammo) and
the touch controls. Both must be on top of the world. The backend now resolves
MSAA and binds the main colour target at the first 2D draw of the frame
(`GL3_Begin2DPhase`), and the 2D mvp is recomputed from the projection mode in
force, so neither a stale render target nor a stale matrix can hide them. If 2D
is still missing, `gfxinfo` (or `r_speeds 1`) in-game and the same view under
`renderer vulkan` is the discriminator:

* same 2D batch/vertex counts in both, but nothing on screen -> the fragments
  are being rejected (report the counts);
* the GLES3 counts are lower -> the draws are not issued (report the counts and
  any `GLES3:` warning in the log).

**3. Lighting / darkness.** Compare the same spot with Vulkan. The world is
`diffuse * lightmap`; if it is uniformly dark, check the log for
`GLES3: input N (...) has no source array` — that line now only appears when
the engine really has no array (the backend used to upload zeros for a missing
lightmap UV, which samples one atlas texel over the whole surface). The
fallback now uses `tess.texCoords[b]`, i.e. the surface's real lightmap UVs.

**4. Performance.** The biggest per-frame waste this round removes: the 4 MB
uniform-staging `memset` per frame, the redundant texture-unit binds, the
1/16-size screenMap target (Vulkan parity; unreachable in retail SP anyway) and
the Mali MSAA gate (MSAA is now whatever `r_ext_multisample` says). The
attach-only harness in `tools/` can name where the remaining time goes without
starting the game:

```
tools/pull_device_log.sh                 # right after the symptom: logcat + config
tools/device_perf.sh cpu 30              # per-function CPU share (intermediates/*.so symbols)
tools/device_perf.sh gpu 30              # GPU busy% / clock (Adreno KGSL or Mali devfreq)
tools/device_perf.sh frames 20           # gfxinfo frame times + jank
tools/device_perf.sh faults 30           # per-second minor faults / RSS (buffer storms)
```

`device_perf.sh` never starts the app; it attaches to the running pid.

## 2b. 1.3.11 acceptance — textures, MSAA, 2D

**0. Log lines that changed.** Expect
`GLES3: vertex stream N bytes (…), index stream M bytes`,
`GLES3: target screenMap : complete (W/16 x H/16, …)`, and on a Mali/PowerVR part
`GLES3: MSAA capped to 1 sample on <renderer> (…)`. `samples=1` in the config
line is the expected state on the Pixel 8 now; the resolve and the MSAA target
are gone with it.

**1. Textures (the black/missing class).** Look at in-game HUD/LCARS panels and
at non-square world art (strip lights, monitors, signage, decals) in a lit room.
They must be textured, not black. The cause was GL mipmap completeness: the
engine's chain stops when either dimension reaches 1, so any non-square
mipmapped texture was incomplete and sampled (0,0,0,1). Menu art (NoMip) was
never affected. If a *square* texture is still black, that is a different bug:
report which one (`r_showImages` cycles every image on screen) and its size.

**2. MSAA.** `r_ext_multisample` 4 on the Pixel 8 should now log the cap line and
run at 1 sample. If the lag is still present with 1 sample, the remaining cost is
CPU/texture-side; `tools/device_perf.sh cpu|frames|faults` attaches to the
running app and the simpleperf profile from the release build will name it.

**3. 2D.** HUD and touch overlay must be on top of the world. The 2D phase is
now entered from both `vk_bind_pipeline()` and `vk_draw_geometry()`, resolves
MSAA first, binds the main target, and recomputes the mvp whenever the
projection mode changed since the last `vk_update_mvp()` — a 2D quad drawn with
the 3D matrix is placed off the clip volume and disappears, which was the
strongest remaining mechanism. The touch overlay (`gfx/touch/*`, registered with
`RegisterShaderNoMip`) goes through the same `RB_StretchPic` → 2D-phase path as
the HUD.

**4. Build-time seam guard.** `tools/check-renderer-seams.sh` runs on every
build; a new `#ifdef USE_VULKAN` in the shared front end fails it until it is
audited (`--update` after review). Do not `--update` a site without reading
AUDIT.md §5h.5.

## 2c. 1.3.14 acceptance — frame cost, textures, state

**1. The geometry stores (the measured kernel cost).** The init log now states
the arm this device takes:

```
GLES3: geometry stores: 3 x 4096 KB, persistent-mapped (GL_EXT_buffer_storage) (uniform align 256)
GLES3: geometry stores: 3 x 4096 KB, per-frame orphan + append-only sub-data (uniform align 256)
GLES3: geometry stores disabled (r_tessMap 0); one glBufferSubData per draw
```

On the Thor (Adreno 740) and the Pixel (Mali-G715) it should be the
persistent-mapped arm. Re-run the identical simpleperf command and compare the
kernel share: `__pi_dcache_clean_poc`, `__pi_clear_page`,
`unmap_page_range`, `__flush_tlb_range`, `find_vma_from_tree`/`get_vma` and
`memcpy_opt` should collapse, `librenderer_gles3` should stay small, and the
GPU busy percentage should rise (it was 30%). If the kernel share is unchanged,
check that the log says "persistent-mapped" and that the frame is not hitting
the low-store warning (`GLES3: geometry store low ...`), which sends that draw
to the per-draw path.

A/B on device: `r_tessMap 0` (per-draw sub-data) vs `1` (default). Both arms are
correct; only the cost differs.

**2. Textures (tricorder/LCARS leak).** Play the tricorder overlay, then look at
the HUD, the menus and in-world screens: every surface must show its own art
again. The overlay's animated screen is a `videoMap` stage, which now binds the
scratch image its upload produced, and every stage clears the texture slots it
does not use before binding its own (so a stage without an image samples white,
never the previous stage's texture). A surface still showing the last tricorder
frame means a stage is binding nothing *and* the slot reset did not run — report
which surface.

**3. 60 fps cap.** `com_maxfps` now defaults to 60 (was 120). It is archived, so
on an existing install set it once (`/com_maxfps 60`) to get the same shape the
new default gives.

## 2d. 1.3.15 acceptance — stores arm + MSAA

Expect exactly one of these two store lines, and on Adreno 740 it must now be
the first:

```
GLES3: geometry stores: 3 x 4096 KB, persistent-mapped (GL_EXT_buffer_storage) (uniform align 32)
GLES3: geometry stores: 3 x 4096 KB, per-frame orphan + append-only sub-data (uniform align 32); reason: <...>
```

and the MSAA line:

```
GLES3: MSAA off on <renderer>: r_ext_multisample 4 is the port default, not an explicit request (...)
GLES3: MSAA on, N samples (explicit r_ext_multisample N)
```

`samples=1` in the config line, no `target msaa` log line, and KGSL busy should
drop sharply (the 4x fill and the ~50 MB/frame resolve are gone). To see MSAA
deliberately: `r_ext_multisample 8; vid_restart`.

## 2e. 1.3.16 acceptance — dedupe, static VBO, pacing

This round implements the top of `docs/EF2-PERF-STUDY.md`; the full matrix is in
`docs/EF2-PERF-PLAN-STATUS.md` §5. Turn the counters on for the A/B and off
afterwards (`/r_glStats 1`, default 0):

```
[GL3:frame] t=1000ms frames=60 draws=... indexed=... verts=... indexes=...
            attr=... sends=... bytes=... store=used/size peak=... fallbacks=...
[GL3:dedupe] state=I/S tex=I/S unif=I/S prog=I/S ubo=N late=N
```

**1. Dedupe (`r_glDedupe 0/1`).** Same scene and camera. Pass: combined skip
ratio > 60 %, `libGLESv2_adreno` share and thread `stime` down at equal frame
time, pixels equal between arms. A pixel difference only with dedupe on is a
missed invalidation (the direct-writer list is AUDIT §5l.1).

**2. Static world VBO (`r_vbo`; set it **after** the renderer is up, then
`vid_restart` or load the save).** The GLES3 default is **0**, and the backend
only honours an `r_vbo` set after renderer init (`vk_static_vbo_enabled`, with
the process baseline captured in `vk_create_pipelines`). A `1` inherited from a
Vulkan session's archived config is ignored, a `+set r_vbo 1` on the command
line is also treated as inherited, and a GLES3 session never rewrites Vulkan's
value. With a console `r_vbo 1` the log adds
`GLES3: static world VBO N KB uploaded (r_vbo 1)` and
`...found N VBO surfaces (X vertexes, Y indexes)`; `[GL3:frame]` should show
fewer vertex sends/draws. Pass (all four): the world is visible, lit and
textured on a lightmapped room, a two-stage additive detail surface, a skybox, a
fogged room, a stencil-shadow caster and a transparent surface; a screenshot A/B
at a static view is equal; a 10 s framebuffer hash is equal; vertex bytes and
draw count fall. Anything wrong: `/r_vbo 0; vid_restart` and report the surface
type. This is the one item shipped off because EF2 has two visual precedents
(fully-lit BSP, lost world textures).

**3. Pacing (`com_frameWait 0/1`, `in_padPollUsec 0/1000`).** Pass: a 1 s window
at `com_maxfps 60` reports `frames≈60` with no drift; per-thread CPU lower with
the new wait; pad movement/fire/menu unchanged and touch unaffected. The
Android log now says `GLES3: swap interval 0 (forced on Android; r_swapInterval
ignored)` — that is expected.

**4. Store (`r_tessMap 0/1`).** Pass: the init line is the persistent-mapped
arm on the Adreno 740, **no** `GLES3: geometry store low` after the first two
frames, `fallbacks=0`, and the simpleperf kernel allocator rows collapse vs
`r_tessMap 0`. A repeating `store low` row names the size and the new growth
target — report it, do not hand-raise the cap on the device.

**5. Prewarm.** Pass: `GLES3: prewarmed N programs (M total) in T msec` at the
loading screen and **no** `GLES3: program built after the prewarm sweep: ...
(late link)` afterwards, including the first flare and, when `r_bloom 1`, the
first bloom; `late=0` in the dedupe row. The flare and bloom programs are now
built by the sweep.

`r_glStats`, `r_glDedupe`, `com_frameWait`, `com_frameWaitMargin` and
`in_padPollUsec` are not archived, so an A/B value never outlives the session
that set it.

## 3. Likely failure signatures

| Log / symptom | Meaning | Where to look |
|---|---|---|
| `renderer_gles3: ... not marked ready; refusing to start` then the game runs on Vulkan | `gles3_forceReady` was not set (or not archived into the config actually read). The fallback worked; nothing is broken. | the two cvars, section 0 |
| `GLES3: shader compile failed (vertex/fragment) defines=...: <log>` | A program permutation did not compile on this driver. The message names every `#define` used for that permutation. | `gl3_backend.c` `GL3_ClassifyDef` / `GL3_GetProgram`; the GLSL is `shaders/*.glsl` |
| `GLES3: program link failed: ...` | Stage locations disagree (varyings) even though each stage compiled. | `convert_glsl.py` locations |
| `GLES3: could not build program for shader type N (fog stage F)` | That permutation is skipped for the rest of the run (attempted once). The define set is derived from the type in `GL3_ClassifyDef`. | `gl3_backend.c` `GL3_ClassifyDef` / the GLSL in `shaders/` |
| `GLES3: program cache full (...)` | More permutations than `MAX_VK_PIPELINES`; a corrupted shader table or an enormous shader set. | `GL3_MAX_PROGRAMS` |
| `GLES3: <GL error name> at <pass> (gl3_backend.c)` | The named pass raised it; at most 16 lines are printed. | the named pass |
| `GLES3: target ... : INCOMPLETE` | Depth/stencil renderbuffer format unsupported. | `GL3_CreateTarget` |
| `GLES3: context lost` / `GL_CONTEXT_LOST` | Driver reset the EGL context; the client will recreate the renderer. | `vk_device_lost()` path |
| Game runs but the screen is black, log clean | A draw-path issue rather than init: verify `cl_renderer` and compare the same frame on Vulkan. | `GL3_BindTessellation`, `GL3_DefaultMVP` |

## 4. One-step fallback to Vulkan

Console: `setrenderer vulkan` (writes the config immediately), then restart the
game. Or edit `efspconfig.cfg` and replace `cl_renderer "gles3"` with
`cl_renderer "vulkan"` and remove `gles3_forceReady`. No rebuild, no reinstall;
`cl_rendererModules` will list only `vulkan` again.

## 5. What to expect from the optional paths

* bloom: honoured (`r_bloom`, `r_bloom_threshold`, `_threshold_mode`,
  `_intensity`, `_modulate`). The log prints nothing extra; a failed bloom
  program build prints one warning and disables bloom.
* MSAA: honoured (`r_ext_multisample`), except on Mali/PowerVR where it is
  disabled with a printed line (the documented device-loss caution). The init
  log prints the chosen `samples`.
* flares: honoured (`r_flares`) through occlusion queries; cost is one 1px draw
  and one query per flare per frame with a one-frame latency.
* `r_smp` is forced to 0 with a printed reason (single GL context).
* `r_dlightMode` 0 (classic multipass) and 1/2 (per-pixel) are both supported;
  the per-pixel path uses the lighting pipeline defs created at init.
* static world geometry is re-submitted per draw (no world VBO; deliberate).
* the program binary cache lives at `<fs_homepath>/gl3_programs.bin` and is
  revalidated against a vendor/renderer/version/uniform-size stamp each run;
  any mismatch recompiles from source.

`renderer_gles3/AUDIT.md` §5 has the full milestone table and remaining work.


## 6. After the 1.2.1 colour fix — what should change, what to send if not

The 1.2.1 module fixes three root causes found from the 1.2.0 device log
(Pixel 8 / Mali-G715). No per-texture swizzles were added; the byte order was
verified against each producer instead.

What the log must now show, and what changed:

* `GLES3: backend initialized (2400x1080, gamma pass on, programs=N)` — the
  gamma program now builds. 1.2.0 said "no gamma pass": Mali rejected
  `gamma.vert` because the converted GLSL carried C-style `1.0f` literals
  (glslang tolerated them, GLSL ES does not). The converter now strips the
  suffix; the same fixed vertex shader also feeds the bloom/blur/blend passes.
  The final image is therefore the gamma/bloom composite of the resolved main
  target, not the raw blit.
* No `GL_INVALID_VALUE`/`GL_INVALID_OPERATION` lines at present. The uniform
  buffer object was only `glGenBuffers`'d, never allocated, so every draw's
  `glBufferSubData(0, 128)` exceeded a zero-sized store (INVALID_VALUE) and the
  fog/env/entity-colour uniforms never reached the shaders. That is why the 2D
  UI (whose shaders do not declare the block) looked right while the 3D scene
  did not. It is now allocated once as a dynamic uniform buffer.
* Wrong colours on multi-texture / fixed-colour / identity stages were also
  caused by the program's default uniforms being written without making the
  program current (INVALID_OPERATION, and every value left at zero:
  `tex_mode`, `color_mode`, `identity_color/alpha`). The defaults are now set
  with the program bound, and `tex_mode`/`color_mode` are re-applied per draw.

Byte order (proven, not assumed): every producer feeds RGBA — the TGA/BMP
decoders write RGBA, the JPEG decoder explicitly expands RGB to RGBA, lightmap
tiles are RGBA 4-byte pixels, the cinematic decoder (`sp/bink_ff.c`) converts to
`AV_PIX_FMT_RGBA`, and `ResampleTexture`/the mip builder operate on 4-byte
pixels. The Vulkan backend uploads these same buffers as
`VK_FORMAT_R8G8B8A8_UNORM` (not BGRA). `GL_RGBA`/`GL_RGBA8` is therefore the
correct upload for every class, and the UI art already rendered correctly with
it — a global R/B swap would have broken the UI.

If something is still wrong, send the log from the first ~10 seconds
(`adb logcat -s VoyagerSP`), specifically:
1. the `backend initialized (...)` line (must say `gamma pass on`);
2. every `GLES3:` warning line (shader compile/link failures name the
   permutation; GL errors name the pass that raised them);
3. whether the wrong colour is in the whole 3D view, only fogged areas, only
   certain surfaces, or only the FMV — that distinguishes the remaining fog,
   env, multitexture or cinematic paths. (This paragraph is 1.2.1-era history;
   the current acceptance list is §2.)

The intro FMV is a cinematic quad through the same 2D path and the same RGBA
upload as the UI; with the uniform-default and UBO fixes in, if it is still
magenta the next step is to add a one-shot log of the scratch image's
`uploadWidth/uploadHeight` versus the frame's `cols/rows` (the only remaining
way the upload rectangle can disagree with the texture).

## 7. 1.3.5 — the black frame, and the per-call probe

1.3.4 printed `gamma pass on` (the shader-embed fix landed) but the screen was
pure black while audio and the game loop ran. That is a composite bug, not a
scene bug: the scene was rendered and then thrown away. Two independent causes,
both fixed:

* **The composite drew into the scene target.** `vk_end_frame` leaves
  `gl3_main_fbo` bound; `vk_present_frame` never bound the default framebuffer,
  so the gamma draw sampled `gl3_main_color` while writing into the framebuffer
  that texture is attached to, and the window was never touched. (The blit
  fallback always bound 0 — that is exactly why the pre-composite builds still
  showed a picture, and why "the scene path used to work".) The pass now binds
  framebuffer 0 first and the window size is used for the viewport.
* **The composite inherited the last drawSurf's state.** A stencil phase leaves
  `GL_STENCIL_TEST` on and an edge/depth-fill pass leaves the colour mask off;
  either one discards every composite fragment. The pass now sets its own state
  (stencil/depth/scissor/blend/cull off, `colorMask` all on, depth mask off).

What the log should now show:

```
GLES3: target main      : complete (2400x1080, colour=..., depth=...)
GLES3: target screenMap : complete (2400x1080, colour=..., depth=...)
GLES3: backend initialized (2400x1080, gamma pass on, programs=0)
GLES3: composite: scene texture N -> drawable 2400x1080 (program M, gamma 1.00, overbright X)
```

and then either the menu/FMV rendered normally, or — if the still-unexplained
`GL_INVALID_VALUE` is still there — this line, which names the exact call:

```
GLES3: FIRST offending call: <call> -> GL_INVALID_VALUE at gl3_backend.c:<line>
GLES3: offending call: <call> -> GL_INVALID_VALUE at gl3_backend.c:<line>
GLES3:   first-error state: fbo=.. vao=.. program=.. pipeline=.. frame=.. (<check name>)
```

The probe runs for the first 60 frames and stops by itself
(`GLES3: per-call probe closed after 60 frames ...`), so it cannot mask the
normal grouped checks later.

If the screen is still black, send, in this order:
1. the seven lines above (targets, initialized, composite, probe lines);
2. whether the `composite:` line appears at all — if it does not, the frame is
   not reaching present and the problem is earlier;
3. the same information for `setrenderer vulkan` (the reference: Vulkan must
   keep working exactly as before).

## 8. 1.3.6 — the vertex-input binder (the colour corruption)

1.3.5's probe answered the question it was built for: the rejection is not a
generic GL error, it is

```
GLES3: FIRST offending call: attr 3: glBufferSubData -> GL_INVALID_VALUE
```

i.e. `TESS_ST1` (shader input 3, `in_tex_coord1`, the UV set of the *second*
texture bundle) was handed to `glBufferSubData`. Two things were wrong with how
this backend fed the stream:

* **It uploaded inputs the program does not read.** The upload set came only
  from the front end's tess flags (what the stage *prepared*); the linked
  permutation declares only what its `#ifdef`s use. This backend now asks the
  program (`glGetAttribLocation` per input) and uploads the intersection — the
  same contract the Vulkan backend gets from its pipeline input layout.
* **Allocation and per-slice offsets were derived twice.** The store was sized
  by one sum over the flags and each slice uploaded at an offset recomputed in
  the upload macro. Both now come from one table and one loop, and the store is
  allocated once at init (`GLES3: vertex stream ... bytes`) and never resized,
  so a slice cannot be out of range and no draw can shrink the buffer.

A source array the front end never produced (it can be left NULL: the shared
`R_ComputeTexCoords` returns early for an empty surface and for `TCGEN_BAD`) is
no longer handed to the driver — zeros are uploaded and it is named once.

New log lines and what they mean:

```
GLES3: vertex stream 136016 bytes (136016 requested, 132 KB)
GLES3: first multi-texture draw: count=N flags=0x.. mask=0x.. total=.. store=.. st1-src=array|NULL slices: 0:0+.. 1:..+.. 2:..+..
GLES3: input 3 (in_tex_coord1) has no source array for this surface (...) -- using zeros
GLES3: cinematic frame: WxH into '*scratch0' (texture WxH, sub-image)
```

`st1-src=array` means the front end did produce the lightmap/detail UVs: with
the store fixed there is nothing left for the driver to reject, and the
multi-textured surfaces (world, in-world screens) get real per-pixel UVs again.
`st1-src=NULL` (or the `has no source array` warning) means the stage flagged a
bundle it never filled — the surface is then lit by a constant instead of the
lightmap, and that line says exactly which input and which draw shape.

The last line is for the FMV, which is *not* part of this bug: `<cinematic>` is
a single-stage, single-bundle shader (`CreateInternalShaders` in tr_shader.c),
so it never touches input 3. If the movie still looks wrong while the world is
right, send that line plus the texture size it names.

## 9. 1.3.7 — every textured draw became one texel (the 1.3.6 regression)

1.3.6's new binder did `consumed = flags & mask`, mixing the front end's
`TESS_*` bit set with the program's attribute-location bitmask (built as
`1u << loc`). Only `TESS_XYZ` and `TESS_RGBA0` share a bit position with their
locations, so every texcoord input was dropped: for a single-texture 2D stage
`flags = 0x13`, `mask = 0x7`, `consumed = 0x3` — no `TESS_ST0`. The texcoord
array was disabled and the shader sampled `(0,0)` of each texture. Font-atlas
texel `(0,0)` is opaque white (the atlas is RGB=255 with glyph coverage in
alpha), so text rows became solid white bars; the menu art's `(0,0)` is black,
so the picture area went black. Solid untextured geometry never samples, hence
the correct LCARS panels next to the broken text.

The binder now resolves the intersection per input through `gl3_attr_defs[]`
(`( flags & a->flag ) && ( mask & (1u << a->loc) )`) and keeps the result in
`TESS_*` bits. `flags`/`mask` are never ANDed as raw integers again.

New one-shot lines (first 2D draw and first world draw only):

```
GLES3: draw probe (2D): program=.. type=.. fog=.. count=.. flags=0x.. mask=0x.. consumed=0x..
GLES3:   attr 0 in_position   : src=array bytes=.. enabled=1 size=4 type=0x1406 stride=16 offset=..
GLES3:   attr 1 in_color0     : src=array bytes=.. enabled=1 size=4 type=0x1401 stride=4 offset=..
GLES3:   attr 2 in_tex_coord0 : src=array bytes=.. enabled=1 size=2 type=0x1406 stride=8 offset=..
GLES3:   unit 0 texture0     : uniform=0 tex=.. 'fonts/fontImage_0_..' level0=256x256 levels=1 min=0x2601 mag=0x2601
```

What to check:

* `consumed` must contain `0x10` (`TESS_ST0`) for a textured 2D draw and
  `0x10|0x20` (`TESS_ST0|TESS_ST1`) for a two-bundle world draw.
* `in_tex_coord0` must be `enabled=1 ... stride=8`; "declared but NOT supplied
  by this stage" is the 1.3.6 failure.
* unit 0's texture must be the font/art image (not `*white` or `*default`) and
  `uniform` must be `0`; `levels` must be at least 1.
* The world probe must show the sampler unit and the texture each unit holds;
  if a world draw still looks flat while `consumed` is right, that line pair is
  what identifies the wrong unit/texture.

If text is still wrong with `consumed` correct, send both probe blocks plus the
screenshot; the next question is per-glyph UVs (the probe's `stride`/`src`
already covers the attribute side) rather than texture selection.

## 10. 1.3.8 — vertex colours were not normalised (the saturation)

1.3.7 put the texcoords back: text became readable and the central display was
no longer black. But the frame was saturated — LCARS chrome white, title bar
pure yellow `(255,255,0)`, and the `menu/space/universe.tga` galaxy a white
silhouette with pure-primary fringes. The histogram of the frame held only the
eight corners of the RGB cube.

The binder passed `GL_FALSE` for the `normalized` argument of
`glVertexAttribPointer` on **every** input, including the `GL_UNSIGNED_BYTE`
colour arrays, so `vec4 in_color0` received 0..255 and `texture * in_color0`
clamped. The Vulkan pipeline's equivalent is `VK_FORMAT_R8G8B8A8_UNORM`, so
the shared front end expects normalised colours. The clamp values are exact:
orange `(206,135,0)` → `(255,255,0)`, purple `(165,143,199)` → white, galaxy
RGB → white while its alpha silhouette survives. Text alpha clamped too, which
is why the glyphs were chunky instead of antialiased.

`gl3_attr_defs[]` now has a `normalized` column (`GL_TRUE` for the three
colour inputs) and `GL3_BindTessellation` passes it. The draw probe prints
`GL_VERTEX_ATTRIB_ARRAY_NORMALIZED`, so the acceptance log for a shared
draw should read:

```
GLES3:   attr 1 in_color0     : src=array bytes=.. enabled=1 size=4 type=0x1401 normalized=1 stride=4 offset=..
GLES3:   attr 2 in_tex_coord0 : src=array bytes=.. enabled=1 size=2 type=0x1406 normalized=0 stride=8 offset=..
```

`normalized=0` on `in_color0` is the 1.3.7 failure. With 1.3.7+1.3.8 the frame
should match the Vulkan reference on the same device: orange/purple LCARS,
galaxy with dust lanes and coloured stars, smooth glyph edges.
