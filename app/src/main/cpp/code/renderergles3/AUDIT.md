# GLES 3.2 renderer — audit and port plan

Status: **implementation in progress, Android only.** The module now compiles
the *same* EF1 front end as the Vulkan module (`renderervk/tr_*.c`, unmodified)
and supplies the drawing backend (`gl3_backend.c`) plus the ported EF2 GL layer.
It still reports `renderer_backend_ready() == 0` on purpose: the module has now
been run on one device (Pixel 8 / Mali-G715, see §5c) but is not ready to be
offered, so the video menu lists Vulkan only and `GetRefAPI` returns NULL unless
the documented opt-in (`gles3_forceReady 1`) is set; the client then falls back
to Vulkan automatically if the module is missing or refuses (see "Load/fallback
contract" below). Linux does not build this module at all — the desktop stays
Vulkan-only.

Milestone state (M1–M5 are written; §5c lists what the first device runs found
and what was fixed): the module is at the point where every pass is implemented
and the remaining work is device verification, not missing code.

This document is the delta that has to be understood before writing backend
code. It was written before the port, deliberately.

## 1. `refexport_t` — engine ↔ renderer ABI

The renderer module is *this* engine's renderer, so it must fill **this
engine's** `refexport_t` (`renderercommon/tr_public.h`, `REF_API_VERSION` 9 with
`USE_FLEXIBLE_DISPLAY`, 8 without). EF2's renderer fills `REF_API_VERSION` 14,
a different struct. The two cannot be shared.

| EF1 (this tree, v9) | EF2 (v14) |
|---|---|
| Shutdown, BeginRegistration, RegisterModel/Skin/Shader/ShaderNoMip | same names, plus ForceRegisterModel, RefreshShaderNoMip |
| **RegisterShader3D** (EF1 3D-model UI/HUD shaders) | ReplaceShader, GetRegistrationSequence |
| LoadWorld/SetWorldVisData/EndRegistration | same |
| ClearScene/AddRefEntityToScene/AddPolyToScene | same + **AddRefSpriteToScene**, ClearFlares, SetDynamicLights, SetWindDirection/Intensity, SetTimeScale |
| AddLightToScene(org,intensity,r,g,b), AddAdditiveLightToScene | **AddLightToScene(..., int type)**, AddLensflareToScene, LensflareNameToNum |
| LightForPoint (EF1 polls player lighting) | absent |
| RenderScene, SetColor, DrawStretchPic, DrawStretchRaw, UploadCinematic | same (+more 2D helpers) |
| BeginFrame/EndFrame | same |
| MarkFragments/LerpTag/ModelBounds, A3D_RenderGeometry, RegisterFont, RemapShader, GetEntityToken, inPVS, TakeVideoFrame | same, plus **TIKI_*** (10 entry points), hwtex texture pipeline, view-screen API |
| **RequestSaveThumb/GetSaveThumb** (this port's savegame thumbnail) | absent |
| ResizeWindow (flexible display; never installed by renderervk today) | absent/different |

Only EF2's *GL layer* is reusable; the API it exports is not.

## 2. `refimport_t` — renderer → engine

| EF1 (this tree) | EF2 |
|---|---|
| `Cvar_CheckRange(cvar, const char *min, const char *max, int type)` — Quake3e signature, selected globally by `USE_VULKAN` in tr_public.h; any renderer module must use this variant | `Cvar_CheckRange(cvar, float, float, qboolean)` |
| `VKimp_Init/Shutdown`, `VK_GetInstanceProcAddr`, `VK_CreateSurface` — **Vulkan-specific**, implemented by the client's `sdl_glimp.c` and handed to the renderer through `ri` | no such hooks; its renderer owns the SDL/GLES context |
| `GLimp_SpawnRenderThread/RendererSleep/FrontEndSleep/WakeRenderer/ShutdownRenderThread` (r_smp) | different render-thread API |
| `CL_IsMinimized`, `CL_SetScaling`, `CL_SaveJPG*`, `Sys_SetClipboardBitmap`, `Com_RealTime`, `Cvar_SetGroup/CheckGroup/ResetGroup` stubs, `FS_FileIsInPAK`, `IN_Init/Shutdown/Restart`, `CM_ClusterPVS` | tiki/skeletor/hwtex calls, main-thread asset upload hooks |

Consequences for a GLES module here:

* It must not call `ri.VKimp_*`; those exist only for the Vulkan backend. The
  GLES renderer has to create its own SDL window and GLES 3.2 context, exactly
  as EF2's `gl_gles3_platform.c` does (`SDL_WINDOW_OPENGL`,
  `SDL_GL_CONTEXT_PROFILE_ES`, 3.2, `SDL_GL_MakeCurrent`).
* Everything else goes through `ri` — the module links no engine symbol, and
  `dlopen` stays `RTLD_LOCAL`, so the module's own `Com_Printf`/`Cvar_*`/`Q_*`
  copies (q_shared.c/q_math.c are compiled into every module) cannot interpose.
* The engine's `USE_VULKAN` define stays on for the client, which is why the
  Q3e `Cvar_CheckRange` signature is the one in the import table; GL-side code
  must call `ri.Cvar_CheckRange(cv, "min", "max", CV_INTEGER|CV_FLOAT)` and not
  the old float form.

## 3. Renderer-visible data

| Area | EF1 (this engine) | EF2 |
|---|---|---|
| World | BSP 46 (`qfiles.h: BSP_VERSION 46`), dlight → classic VQ3 textured-additive | BSP-derived + tiki worlds? EF2 uses its own lumps (no BSP 46) |
| Models | MD3 v15 (`MD3_IDENT`), MDR v2 (`MDR_IDENT`), IQM (`iqm.h`); per-surface shader names resolved at registration (`tr_model.c:544,813`), skins (`R_RegisterSkin`, EF facial viseme extension in `tr_image.c`) | tiki/skeletor `.tik/.skb/.ska` skeletal models with bone weights, morph controllers |
| Shader stages | `shaderStage_t` with up to 2 bundles, `tcGen` (incl. EF X/Y environment formula), `rgbGen/alphaGen`, texMods, `fogParms`, EF-only `depthfunc disable`, `RegisterShader3D` (un-mipped) | same stage model *plus* hwtex (ASTC/ETC2 transcode), program-cache permutations, lensflares |
| Entities | `refEntity_t` EF union (`data.sprite.radius/vertRGBA`, line/bezier/cylinder/electricity), RT_ORIENTEDSPRITE…RT_ELECTRICITY, `RF_FORCE_ENT_ALPHA`, `RF_FULLBRIGHT` | EF2 entity model with tiki handles and sprite APIs |
| Sky/portal/fog | EF1 sky (`r_origfastsky`), portals, fog collapse | same concepts, different code |

**Therefore:** the tr_* layer to adapt is *this port's own*
`renderervk/tr_*.c` (already EF1-correct, including the eight EF extensions and
the entity surface types), not EF2's tr_*. EF2's tr_* are bound to
tiki/skeletor/hwtex/ghost/swipe and bring the entire EF2 data model with them —
explicitly out of scope.

## 4. Implementation architecture (what replaced the plan below)

The plan of forking `renderervk/tr_*.c` was dropped: the module compiles those
files **unchanged** and implements their backend interface (`vk_*`,
`Vk_Pipeline_Def`, the `vk` state struct) in GLES 3.2 terms. That keeps one copy
of the EF1 front-end logic for both renderers. The only edits to files shared
with the Vulkan build are guarded by `USE_GLES3_BACKEND` and compile to the
original code otherwise:

* `renderervk/tr_init.c` — create the window/context through the module's own
  `GL3_PlatformInit` instead of the client's Vulkan `ri.VKimp_*`, skip the
  client-side window teardown, and refuse `GetRefAPI` while
  `renderer_backend_ready()` is 0.
* `renderervk/tr_local.h` — under `USE_GLES3_BACKEND`, include the real GLES
  headers and keep only the renderer-private tokens of the `glCompat`
  substitution enum (the standard GL names come from the GL header).
* `renderercommon/tr_common.h` — under `USE_GLES3_BACKEND`, include the GLES
  qgl table instead of SDL's desktop GL header.

`gl3_backend.c` implements: the pipeline-def registry (same `vk.pipelines[]`),
lazy GL program cache per `(shader_type, fog_stage)` with the same permutation
defines and specialization values the Vulkan backend bakes, state-bits →
blend/depth/cull/polygon-offset/stencil mapping, viewport/scissor rectangles,
reversed-depth conventions (clear 0, `GL_GEQUAL`), the std140 uniform block fed
by the front end's `VK_PushUniform`, per-draw attribute streaming and index
upload, GL textures (images and lightmaps, including sub-uploads and cinematic
frames), offscreen colour+depth targets for the main and screenMap/mirror
passes, the gamma composite on present, `glReadPixels` capture, and no-op/stub
implementations for the parts listed under "missing".

## 4b. The GL layer ported in the earlier step

* `qgl_gles3.{c,h}`, `qgl_gles3_procs.h`, `qgl_gles3_tokens.h` — EF2's GLES 3.2
  entry-point loader (name → `void (*)(void)` table, `glGetString` sanity, EGL/
  GLES diagnostics), with EF2's `q_version.h` dependency replaced by this
  engine's version macros and the include path switched to the local
  `renderercommon/qgl.h` compatibility header.
* `gl_gles3_platform.{c,h}` — EF2's SDL + EGL/GLES 3.2 context layer, reduced to
  what an EF1 renderer needs: create the window (`SDL_WINDOW_OPENGL`), request
  an ES 3.2 core context, load the entry points, fill this engine's
  `glconfig_t` (vidWidth/vidHeight/windowAspect/deviceSupportsGamma=false,
  colorBits 32, depthBits 24, stencilBits 8), `SDL_GL_SwapWindow`, shutdown.
  EF2's hwtex/firstlight/texture-transcode initialisation is deliberately not
  imported (see §3).
* `gl3_shaders.h` — the GLSL ES 3.20 versions of the shader permutations the
  existing tr_* logic needs (`gen_vert`/`gen_frag` with tx0/tx1/tx2, env, fog,
  entity colour, atest; `light`; `fog`; `color`; `dot`), converted from
  `renderervk/shaders/*.tmpl` by hand: `#version 320 es`, `precision highp
  float`, the `push_constant` mat4 becomes a `uniform mat4`, `layout(set=N,
  binding=M)` becomes `layout(binding=M)` on samplers, and Vulkan
  specialization constants become `#define`d permutations. Every source in the
  file compiles with `glslangValidator -S vert|frag` as ESSL 3.20 (see the
  header comment for the exact command).
* `gl3_renderer.c` — the module entry point. Exports `GetRefAPI` (returns NULL
  with an explicit message until the backend exists) and
  `renderer_backend_ready()` (returns 0). It also carries the module's private
  `Com_Printf`/`Com_Error` shims over `ri` (q_shared.c calls them; a module
  cannot link the engine's qcommon — same shims renderervk/tr_init.c has for
  the Vulkan module).

## 5. Milestone status (Android)

| Milestone | State |
|---|---|
| M1 context / frame loop / present / shutdown | written: SDL ES 3.2 context, offscreen main target, glClear, gamma composite + swap, `r_mode`/`r_fullscreen` re-sync on vid_restart, clean shutdown. Unverified — nothing has been run. |
| M2 2D/UI | written: the same program/state/attribute path the world uses; 2D transform with the GL Y flip, blending, scissor, fonts and console go through it. Unverified. |
| M3 world | written: pipeline-def → program/state, streaming attributes + indices, std140 UBO from `VK_PushUniform`, lightmaps and sub-uploads, shader stages (`tcGen`/`rgbGen`/`tcMod` are front-end, so they arrive as the same defs), alpha test, env mapping, fog (fog-collapse and fog-only), `RT_*` surfaces (front-end), MD3/MDR/IQM (front-end), screenMap/mirror target. Unverified. |
| M4 post-process | complete: offscreen colour+depth, multisampled main target + resolve honouring `r_ext_multisample` (Mali/PowerVR gated, as the Android port documents), bloom extract/blur/blend chain with the Vulkan constants (threshold/mode/modulate/intensity), gamma composite after bloom, screenshots and save-thumbnail via a general-size readback (full target read + nearest resample to the requested rectangle), cinematic/Bink upload through `vk_upload_image_data(update=qtrue)`. |
| M5 the rest | complete: `r_smp` single-threaded by explicit decision (forced off with a printed reason), flares via `GL_ANY_SAMPLES_PASSED` occlusion queries (one 1px draw + query per flare per frame, one-frame latency like Vulkan), context-loss recovery through `GL_CONTEXT_LOST` + the client's existing teardown/recreate loop, program binary cache (`glGetProgramBinary`/`glProgramBinary`, disk file under `fs_homepath`, stamp-validated, atomic write, source fallback) with a prewarm sweep, and per-pixel lighting reachable (`r_dlightMode` no longer forced; fog/dlight/lighting pipeline defs created). |

Known gaps that a first launch will still hit: the module is unverified beyond
two device runs; the static world VBO cache is deliberately absent (dynamic
tessellation path, `vk_alloc_vbo` returns qfalse); the bloom ping-pong is
sequential rather than Vulkan's descriptor-set rotation; the program cache was
never exercised by a real run before 1.3.5; and the capture path assumes the
render target matches `gls.captureWidth/Height` (true with the shipped
`r_renderScale 0`, `r_ext_supersample 0`).

## 5c. Device-log delta: 1.3.3 → 1.3.5

What the Pixel 8 / Mali-G715 runs reported, and what changed.

**1.3.3 — `no gamma pass`, picture visible but wrong colours, two GL errors per
frame.** The cinematic/gamma/bloom shaders were missing from the embedded table
(`embed_shaders.py` had a hand-written allowlist), so `GL3_ShaderSource`
returned NULL for them.

**1.3.4 — `gamma pass on`, screen pure black, same two GL errors.** Black is a
composite bug with two independent causes, both fixed here:

1. `vk_present_frame` never bound the default framebuffer. `vk_end_frame`
   leaves `gl3_main_fbo` bound, so the composite sampled `gl3_main_color` while
   drawing into the framebuffer that texture is attached to (a feedback loop)
   and the window was never written at all. The blit fallback always bound
   framebuffer 0, which is exactly why 1.3.3 still showed a (wrong-coloured)
   picture: it took the fallback path.
2. The composite inherited the last drawSurf's pipeline state. A stencil phase
   leaves `GL_STENCIL_TEST` enabled and an edge/depth-fill pass leaves the
   colour mask off; either discards every composite fragment on its own. The
   pass now disables stencil/depth/scissor/blend/cull and sets
   `colorMask(1,1,1,1)`, `depthMask(false)` before drawing.

**The remaining `GL_INVALID_VALUE`** is now pinned by a temporary per-call probe
(`GL3_TRACE`, first 60 frames): it prints the *name of the call* plus `file:line`
immediately after the offending call and once more as
`FIRST offending call: ...`. `GL3_CHECK` additionally prints the bindings on the
first grouped error (`fbo/vao/program/pipeline/frame`). The probe is deliberately
temporary: once the call is known it is removed and only the grouped checks
remain. `glUseProgram` (invalid name) and `glBufferSubData` (range beyond the
store) are the only ES-3 calls in the draw path that can raise
`GL_INVALID_VALUE` — `glDrawElements`/`glDrawArrays` raise it only for a
negative count — so the probe's answer is one of those, not "any GL call".

Two further correctness fixes came out of reading the same paths:

* the program binary cache's stamp now hashes the embedded shader sources, so
  a shader change can no longer be served a stale binary compiled from the old
  source (this is what made the 1.3.4 embed fix look unapplied on a warm cache);
  entries are de-duplicated on store so repeated runs cannot fill the table;
* `vk_shutdown` released neither `gl3_gamma_vao`, the flare VBO, the flare
  query objects nor the flare program, leaking them on every vid_restart.

## 5d. 1.3.6 — the vertex-input binder

The 1.3.5 per-call probe named the remaining `GL_INVALID_VALUE` exactly:

```
GLES3: FIRST offending call: attr 3: glBufferSubData -> GL_INVALID_VALUE
```

Attribute 3 is `in_tex_coord1` (`TESS_ST1`), the UV set of the second texture
bundle — the lightmap of a collapsed world surface, or the second `map` layer of
a detail shader. The backend was feeding the stream wrongly in two ways, both
now removed:

1. **Over-binding.** The upload set was the front end's tess flags alone. Those
   describe what a *stage* prepared, while the linked permutation declares only
   the inputs its `#ifdef`s use (`gen_vert.glsl` guards `in_tex_coord1` with
   `USE_TX1`, `in_normal` with `USE_ENV`, `in_color0` with the colour modes).
   Each program's declared locations are now queried once at link time
   (`GL3_ProbeAttribMask`), stored in `gl3_program_t.attrib_mask`, and the
   upload is the intersection of that mask with the flags — the same contract
   the Vulkan backend derives from its pipeline input layout. Position is
   always uploaded when the program declares it, because `tess.xyz` is the one
   source that is always valid and the dynamic-light and stencil-shadow passes
   flag only their own inputs.
2. **Two derivations of one layout.** The store was sized by a sum over the
   flags and each slice was uploaded at an offset recomputed in the macro. The
   attribute table (`gl3_attr_defs`) is now the only definition of every input:
   one loop computes the slice offsets *and* the total, the store is allocated
   once at init for the largest tessellation the engine can emit (`GL3_STREAM_SIZE`,
   size read back with `glGetBufferParameteriv`), and it is never resized, so
   no draw can hand the driver a slice that does not fit.

A source array the front end did not produce (`R_ComputeTexCoords` returns
before assigning `tess.svars.texcoordPtr[b]` when the surface is empty or the
bundle's `tcGen` is `TCGEN_BAD`) is no longer passed to GL: the binder uploads
zeros for that slice and prints the input, count, flags and mask once. The
first multi-texture draw also prints its whole layout
(`first multi-texture draw: count.. flags.. mask.. total.. store.. st1-src..`),
so a wrong UV set is visible in the log rather than only on screen.

Mechanism of the visible corruption: every stage that samples a second bundle
(world lightmaps, in-world screen/panel art collapsed to a two-texture
permutation) multiplies or adds that bundle's texel. With its UV attribute
invalid, the second bundle reads one constant texel over the whole surface, so
the surface loses its spatial lightmap/detail and takes a flat tint. Stages
with a single bundle — LCARS panels, HUD, console, fonts, the `<cinematic>`
movie — never enable attribute 3 and were unaffected, which is exactly the
split the user saw. The FMV is therefore *not* explained by this bug; its
first frame is now logged (`cinematic frame: WxH into '<name>' (texture WxH)`).

**Correction (1.3.7):** the last paragraph's split was wrong. 1.3.6's
`flags & mask` also dropped `TESS_ST0` from every single-bundle stage, so the
"unaffected" fonts and menu art were in fact the worst hit. See §5e.

## 5e. 1.3.7 — TESS flags and attribute locations are different encodings

1.3.6 intersected the front end's tess flags with the program's declared
attribute locations as raw bits:

```c
consumed = flags & mask;   /* WRONG: two encodings */
```

`flags` is the `TESS_*` set from `renderervk/vk.h`:

```
TESS_XYZ=1  TESS_RGBA0=2  TESS_RGBA1=4  TESS_RGBA2=8
TESS_ST0=16 TESS_ST1=32   TESS_ST2=64   TESS_NNN=128
```

and `mask` (`GL3_ProbeAttribMask`) is one bit per *location*, built as
`1u << loc`: loc 0 position, 1 colour0, 2 ST0, 3 ST1, 4 ST2, 5 normal,
6 colour1, 7 colour2. Only `TESS_XYZ` and `TESS_RGBA0` happen to share a bit
position with their locations. Everything else collides: `TESS_ST0` (bit 4)
reads as loc 4, `TESS_RGBA1` (bit 2) as loc 2, and so on.

A single-texture 2D stage (fonts, LCARS art, HUD) advertises `tessFlags` that
contain `TESS_ST0`; its linked program declares locs 0,1,2 and so has
`mask = 0x7`. `0x13 & 0x7 = 0x3`: position and colour survive, `TESS_ST0` is
gone. The binder then took the "declared but not supplied" branch and called
`glDisableVertexAttribArray(2)`, so `in_tex_coord0` fell back to the generic
default `(s,t) = (0,0)` and every glyph/panel/background quad sampled texel
`(0,0)` of its texture. The font atlas stores RGB=255 everywhere and puts the
glyph coverage in alpha, so the constant-texel font quads came out as solid
white bars; the menu background's `(0,0)` texel is black, hence the black
picture area. Untextured geometry never reads a sampler, which is why the
panels and bars kept their correct solid colours — the exact split in the
1.3.6 screenshot (2400x1080, Pixel 8 / Mali-G715).

The fix iterates the same `gl3_attr_defs[]` table and compares each input on
its own two fields, so the result is expressed in `TESS_*` bits:

```c
consumed = 0;
for ( i = 0; i < GL3_ATTR_COUNT; i++ ) {
    const gl3_attr_def_t *a = &gl3_attr_defs[i];
    if ( ( flags & a->flag ) && ( mask & ( 1u << a->loc ) ) )
        consumed |= a->flag;
}
if ( mask & ( 1u << 0 ) ) consumed |= TESS_XYZ;   /* tess.xyz always valid */
```

`flags` and `mask` are never ANDed as raw values again. This also repairs the
world path: a two-bundle stage previously lost *both* UV sets; an env/fog
permutation lost ST0 and could feed ST1's flag into the normal's location.

Verification added (`GLES3: draw probe (2D|world)`): once for the first 2D draw
and once for the first world draw, the backend prints the program, flags, mask,
the resolved `consumed` set, every input's source pointer/byte count and the
live VAO state, then each sampler uniform value against the texture actually
bound to units 0–3 (name from `tr.images`, real level-0 size, level count and
min/mag filter from GL). Expected after the fix for a 2D GUI draw:

```
GLES3: draw probe (2D): program=.. type=.. count=.. flags=0x.. mask=0x7 consumed=0x13
GLES3:   attr 0 in_position   : src=array bytes=...
GLES3:   attr 1 in_color0     : src=array bytes=...
GLES3:   attr 2 in_tex_coord0 : src=array bytes=... enabled=1 size=2 type=0x1406 stride=8
GLES3:   unit 0 texture0     : uniform=0 tex=.. 'fonts/fontImage_..' level0=256x256 levels=1 min=0x2601
```

`consumed` without `0x10` (TESS_ST0), or `in_tex_coord0` reported as "declared
but NOT supplied", is the 1.3.6 failure and must not recur. Texture upload was
re-checked independently and was not part of the fault: `tr_image.c` always
passes `mip_levels >= 1`, the upload loop creates level 0 before any mip, and
`GL3_CreateImage` downgrades a mipmap min filter when `IMGFLAG_MIPMAP` is
absent, so no incomplete texture can explain the flat texel. Sampler uniforms
are re-asserted per draw and each unit is bound through `glActiveTexture`, so
the unit-0 scene texture from the composite cannot leak into a draw.

## 5f. 1.3.8 — the 8-bit colour inputs were not normalised

1.3.7 put the texcoords back and the device ran it: text became readable and
the central display stopped being black, but the whole menu was *saturated*:
LCARS chrome white, title bar pure `(255,255,0)`, the `menu/space/universe.tga`
galaxy a white silhouette with pure-primary star fringes. A pixel histogram of
the frame contained only the eight corners of the RGB cube.

Cause: the one vertex-input table passed `GL_FALSE` as the `normalized`
argument for **every** input, including the three `GL_UNSIGNED_BYTE` colour
arrays:

```c
qglVertexAttribPointer( a->loc, a->size, a->type, GL_FALSE, a->stride, offset );
```

With `GL_FALSE` the GLSL `vec4 in_color0` receives 0..255 instead of 0..1, so
every `color = texture * in_color0` stage clamps. The Vulkan backend's
equivalent attribute is `VK_FORMAT_R8G8B8A8_UNORM` (`renderervk/vk.c`,
`create_pipeline`), so UNORM — i.e. normalized — is the contract the shared
front end was written against. The observed values are exactly that clamp:
the orange title `(206,135,0)` becomes `(255,255,0)`, purple `(165,143,199)`
becomes white, and the galaxy texture — bright RGB inside an alpha silhouette —
becomes white with the alpha shape intact. Text was affected too: the alpha
channel clamped as well, so glyphs were chunky/aliased instead of smoothly
coverage-blended. `TYPE_COLOR_*` solid geometry never reads `in_color0`, which
is why only textured/vertex-coloured draws were wrong.

Fix: `gl3_attr_def_t` now carries a `normalized` field — `GL_TRUE` for
`in_color0`/`in_color1`/`in_color2`, `GL_FALSE` for position/texcoords/normal —
and it is passed to `glVertexAttribPointer`. The draw probe prints the live
`GL_VERTEX_ATTRIB_ARRAY_NORMALIZED` value, so the log now shows
`attr 1 in_color0 ... normalized=1` next to the texcoord line. With both 1.3.7
and 1.3.8 in, the frame matches the Vulkan reference captured on the same
device: galaxy dust lanes and coloured stars, orange/purple LCARS palette,
antialiased glyphs.

## 5g. 1.3.9 — audit against the Vulkan backend's contract (this round)

This round does not chase symptoms. Every backend hook was compared against its
definition in `renderervk/vk.c` (the shipping backend, which renders the same
game correctly on the same device through the same `tr_*.c` front end), and the
full pass matrix was walked: `Vk_Shader_Type` (all 65 enumerators), the
per-type vertex-input layout, blend factors, depth/stencil state, primitive
topology, texture modes, program cache and the frame/composite order.

**1. The persistent pipeline table was never created — the shadow/sky/beam root
cause.** GLES only created the fog/dlight/lighting defs in `vk_create_pipelines`.
`vk.skybox_pipeline`, `vk.shadow_volume_pipelines[2][2]`,
`vk.shadow_finish_pipeline`, `vk.surface_beam_pipeline` and
`vk.surface_axis_pipeline` are indexed *directly* by the shared front end
(`tr_sky.c`, `tr_shadows.c`, `tr_surface.c`) and stayed zero. Zero is not "no
pipeline": `vk_bind_pipeline(0)` binds **index 0**, which is
`fog_pipelines[0][0][0]` (`TYPE_FOG_ONLY`). Consequences, all observed on
device: `RB_ShadowTessEnd` drew the stencil volume with the fog program (stencil
test off, colour writes on) so nothing ever incremented the stencil and
`RB_ShadowFinish` darkened nothing — no stencil shadows at all, with a stray
fullscreen fog draw in the pass; `DrawSkySide` drew the sky with the fog program
(no sky); `RB_SurfaceBeam`/`RB_SurfaceAxis` likewise. `vk_create_pipelines` now
mirrors `vk_alloc_persistent_pipelines()` (skybox, both cull modes × mirror of
the shadow volume, the finish quad, beam, axis, and the debug rows), and ends by
setting `vk.pipelines_world_base` exactly as `vk.c` does.

**2. Primitive topology was ignored.** `vk_draw_geometry` always issued
`GL_TRIANGLES`. `Vk_Pipeline_Def.primitives` is part of the Vulkan pipeline
(`create_pipeline`), and the front end really uses the other modes: the shadow
finish quad and the RT_BEAM surface are `TRIANGLE_STRIP`, `RB_SurfaceAxis` and
the triangle/normal debug passes are `LINE_LIST`. A 4-vertex strip drawn as
triangles is half a quad; a line list drawn as triangles is stray geometry. The
def's topology now selects the GL mode for both indexed and non-indexed draws.

**3. Fog was a dead pass: no vertex shader and no fog texture.**
`GL3_ClassifyDef` asks for `fog.vert`, but `convert_glsl.py` had never converted
it (the file did not exist) and `GL3_ShaderSource("fog.vert")` returned NULL:
`vk_bind_pipeline` failed for every `TYPE_FOG_ONLY` def, and with the old
failure path `vk_draw_geometry` drew the surface a second time with
`gl3_programs[0]`. On device this was ~46 failed link attempts per second for
the whole session (the "missing embedded shader fog.vert/fog.frag" line), a
per-frame log/link storm *and* a wrong program on every fogged surface.
`shaders/fog.vert` is now generated from `renderervk/shaders/fog.vert`, is in
the embedded table, and `GL3_GetProgram` caches a failed build so a permutation
is attempted (and logged) once.

Three fog-pass facts were also wrong and are fixed together:
`RB_FogPass` is a **per-surface** pass — the Vulkan pipeline's input layout for
`TYPE_FOG_ONLY` is attribute 0 (the xyz stream) and the pass re-uses the
surface's index buffer, so the old "4-vertex fullscreen quad with an empty VAO"
special case fed every vertex the generic default `(0,0,0,1)`, a degenerate
quad; the fog texture is at **unit 3** for `fog.frag` (`def->fog_stage` is 0 for
that def, so the old guard skipped the bind); and `light_frag`'s fog sampler is
spelled `fogtexture`, which the converter left on **binding 0 next to
`texture0`** — the per-pixel dlight pass sampled the surface's diffuse texture
as its fog map.

**4. Destination blend factors `SRC_COLOR`/`ONE_MINUS_SRC_COLOR` were mapped to
the wrong enum.** `GL3_BlendFactor` shared case labels between the source and
destination sides, so `GLS_DSTBLEND_SRC_COLOR` returned `GL_DST_COLOR` and
`GLS_DSTBLEND_ONE_MINUS_SRC_COLOR` returned `GL_ONE_MINUS_DST_COLOR`. The retail
shader scripts really use these: `blendFunc GL_DST_COLOR GL_SRC_COLOR` appears
in 705 stages, `GL_ONE GL_ONE_MINUS_SRC_COLOR` in 69, `GL_ZERO
GL_ONE_MINUS_SRC_COLOR` in 15 (counted over every `scripts/*.shader` in
pak0–pak3). `vk.c`'s `create_pipeline` maps them to `VK_BLEND_FACTOR_SRC_COLOR`
and `VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR`; the GL side now does the same.

**5. The program table held 64 entries; the shader-type enum alone has 65.**
`GL3_GetProgram` keys one program per `(shader_type, fog_stage)`, i.e. up to
~134 permutations, while `GL3_MAX_PROGRAMS` was 64 (Vulkan allows
`MAX_VK_PIPELINES` = 2304). `vk_prewarm_pipelines()` compiles every pipeline def
of a map at registration, so the cap was exhausted during the map load; a
permutation first requested *after* it — the cgame's HUD/LCARS media, which
`CG_Init` registers after the world's `EndRegistration` — failed to build. With
the old "draw with `gl3_programs[0]`" fallback that meant a wrong program *and*
the state of the previous pass (possibly a shadow pass with the colour mask off
or the stencil test left armed), which is how an entire in-game 2D HUD can
disappear while the menu (programs created before the map) still renders. The
cap is now `MAX_VK_PIPELINES` (the same limit the Vulkan backend uses), the
binary cache holds 512 entries, and a failed build is cached as a failed
permutation: it is linked once, reported once, and its draw is dropped with the
fixed-function state reset to neutral instead of drawing with a stale program.

**6. `TYPE_SIGNLE_TEXTURE_DF` must write depth.** `vk.c`'s `create_pipeline`
forces `GLS_DEPTHMASK_TRUE` for the depth-fragment pass (that pass exists to
seed depth with `gl_FragDepth` for the alpha-tested stage that follows). The GL
state now does the same; previously the pass wrote no depth and the following
alpha-tested draw sorted against the old buffer.

**7. Bloom walked the whole frame, including the 2D UI.**
`vk_bloom()` is called by `RB_StretchPic` once the opaque surfaces are drawn and
*before* the first 2D quad, and `vk_end_frame` only runs it when a frame had no
2D at all (`backEnd.doneBloom`). This backend deferred the chain to
`vk_end_frame`, so with `r_bloom 1` the HUD/menu was inside the bloom source and
got the additive glow. The chain now runs at the call point, gated exactly like
`vk_bloom()` (`RENDER_PASS_SCREENMAP`, `doneSurfaces`, `fboActive`, once per
frame), with the fallback in `vk_end_frame`. The MSAA resolve moved with it
(`GL3_ResolveMSAA`, once per frame, colour **and** depth so in-world 3D drawn
after the bloom still depth-tests). With MSAA the Vulkan backend has a separate
post-bloom render pass; this backend renders the remainder of the frame
single-sample into `gl3_main_fbo` after the resolve, which is visually
equivalent for EF1 SP (no depth-dependent 3D overlays after the bloom).

**8. Texture filtering was chosen from `IMGFLAG_MIPMAP`, not from the uploaded
chain.** A mipmap min-filter on a texture that only received level 0 is an
incomplete texture and samples black; `vk_create_image` now starts every texture
on `GL_LINEAR` and `vk_upload_image_data` selects the filter from the level
count it actually wrote (`mip_levels > 1`, the same test `vk_update_descriptor_set`
uses). `vk_update_descriptor_set` re-applies the menu's filter to existing
textures on a live `r_textureMode` change (that is what `GL_TextureMode` calls
it for in `vk.c`), and `vk.clearAttachment` is set so `r_clear`/`r_fastsky` see
the same value the Vulkan backend reports with `fboActive`.

**9. Diagnostics removed.** The temporary per-call probe, the GL3_TRACE calls,
the draw probe, the first-multi-texture-draw dump, the cinematic/one-shot
composition logs and the `gles3_selftest` command are gone. What remains is real
reporting only: the GL error name with the pass that raised it (capped), shader
compile/link failures with the permutation, a missing embedded shader source,
the program table being full, an out-of-range image sub-upload, and the backend
init/target-completeness lines.

**10. Smaller parity fixes found by the same walk.** `backEnd.screenMapDone`
is reset every frame in `vk_begin_frame` (Vulkan does this in `vk.c`); without
it a screen-surface shader (`TCGEN_ENVIRONMENT_MAPPED_FP` + `isScreenMap`) kept
sampling the previous frame's screen target forever. The debug pipeline defs now
match `vk_alloc_persistent_pipelines()` field for field (solid/outline
`RB_DebugPolygon`, the two `RB_ShowImages` rows, `r_showtris`/`r_shownormals`),
the gamma fallback blit targets the drawable size instead of the render-target
size, the registration summary the engine prints after a world load reports the
backend's real texture count/bytes instead of nothing, and the init log reports
the sample count the backend actually chose rather than a literal 1.

**Deliberate, documented substrate substitutions** (checked, not forgotten):
anisotropic filtering is not enabled (`vk.samplerAnisotropy = qfalse`, so the
video menu's row stays greyed like a Vulkan device without the feature);
`CLAMP_TO_BORDER` lightmaps use `CLAMP_TO_EDGE` because ES 3.2 has no core
border clamp and the lightmap atlas carries a 2-pixel painted border; the
per-pass `r_texturebits` downshift to RGB565/A4 is not applied (the defaults use
32-bit and every producer is RGBA8); `GLS_POLYMODE_LINE` has no GLES equivalent
(wireframe debug only); the low-end Mali/PowerVR `extraPicmip`/`maxTextureClamp`
tuning was needed for Vulkan's single-queue *staging-buffer* upload storm, which
this backend does not have (it uploads synchronously), so it is not applied and
UI/HUD/font textures stay full resolution.

## 5b. The original plan (historical)

> **Status now:** this list is the pre-implementation plan, kept for the record.
> The backend layer, the render targets/post-process, the program binary cache
> and the per-pixel lighting are implemented; see §4, §5d–§5g. The render thread
> (`r_smp`) remains deliberately single-threaded and flares use occlusion
> queries instead of a storage-buffer dot.

1. **Backend layer** (`gl3_backend.c`): implement the drawing interface the
   tr_* files call, in GL terms —
   `gl3_find_pipeline_ext`/`gl3_get_pipeline_def` (keep the Vulkan renderer's
   `Vk_Pipeline_Def` keying; it is plain data), `gl3_bind_pipeline` (def →
   program + blend/depth/cull/polygon-offset GL state), `gl3_bind_geometry`/
   `gl3_bind_index`/`gl3_draw_geometry` (VAO/VBO ring from `tess`),
   `gl3_update_mvp`/`gl3_update_descriptor` (std140 UBO + sampler bindings),
   `gl3_create_image`/`gl3_upload_image_data`/`gl3_image` (GL textures,
   replacing the `VkImage` handles).
2. **tr_* adaptation**: copy `renderervk/tr_*.c` into this directory and rename
   the backend prefix (`vk_` → `gl3_`, `vk.` → `gl3.`, `Vk_Pipeline_Def` →
   `gl3_pipeline_def_t`), keeping the EF1 logic byte-for-byte otherwise. The
   compiler then enumerates the remaining interface (35 entry points, 22
   `gl3.` fields at last count).
3. **Render targets**: FBO + optional MSAA resolve, gamma pass (the GLES
   equivalent of `vk_bloom`/`vk_create_post_process_pipeline`), which is also
   where `r_fbo`/screenshots/cinematic upload attach. Not implemented; GLES can
   render straight to the default framebuffer first, losing bloom and the gamma
   post-pass until this lands.
4. **Render thread** (`gles3_renderthread.c` in EF2): r_smp support. The
   single-threaded path is sufficient to start.
5. **Flares**: `vk_flares.c` uses a storage-buffer depth test; GLES needs a
   different visibility test (or the same fragment-shader-interlock technique
   via `GL_EXT_shader_framebuffer_fetch`/SSBO on ES 3.1+). Not ported.
6. **Video menu value**: text is already assigned in code ("GLES 3.2"); the row
   appears automatically once `renderer_backend_ready()` returns 1.

## 6. Load/fallback contract (why an incomplete module cannot brick the game)

* `renderer_backend_ready()` is exported by every renderer module (Vulkan: 1).
  The client's module probe (`CL_PublishRendererModules`) only lists a backend
  whose `renderer_backend_ready()` returns 1, so the UI never offers a
  half-built module.
* If a user nevertheless sets `cl_renderer gles3` (console), the client loads
  the module, calls `GetRefAPI`, gets NULL, unloads it, force-resets
  `cl_renderer` to its compiled default (`vulkan`), retries the load, and only
  fails fatally if that also fails — i.e. the same reset-then-fatal shape as a
  missing module. A half-ported backend therefore degrades to Vulkan instead of
  crashing.

## 5h. 1.3.10 — the GL clip-space convention, the 2D phase, and parity

The 1.3.9 build was run on two very different devices (Pixel 8 / Mali-G715 and
AYN Thor / Adreno 740): the in-game 2D and the lighting defects reproduce
identically on both, so they are backend logic, not a driver. The Thor added
one new symptom: **z-fighting**. This round is the audit of what the shared
front end assumes that is *Vulkan's* convention rather than GL's.

### 1. Clip-space z: the projection was Vulkan's, and GL only used half the depth buffer

The module compiles `renderervk/tr_*.c` with **both** `USE_VULKAN` and
`USE_GLES3_BACKEND` (src/CMakeLists.txt: `USE_VULKAN` is required for the
client's `refexport_t`/`refimport_t` ABI). `R_SetupProjectionZ()`
(tr_main.c) therefore took its Vulkan branch:

```c
dest->projectionMatrix[10] = zNear / depth;        // clip z -> [0,1]
dest->projectionMatrix[14] = zFar * zNear / depth;
```

That is Vulkan's clip volume. GL clips to **[-1,1]** and then maps that to
window depth [0,1], so the whole scene landed in window depth **[0.5, 1]**:
half of the 24-bit depth buffer unused (one bit of precision gone, which is
what the Thor's z-fighting showed) and the far plane silently unclipped (GL's
far clip is z=+1, which the Vulkan matrix never reaches). `R_TransformClipToWindow()`
(tr_main.c:290) already assumes GL's `(z+w)/2w`, and `R_MirrorViewBySurface()`
tests `clip[2]` against ±`clip[3]` — both GL conventions, so the Vulkan matrix
was also wrong for CPU-side clip tests.

Fix: a `USE_GLES3_BACKEND` branch in `R_SetupProjectionZ()` for the main and
the `portalView` (oblique near-plane) path, keeping the backend's **reversed
depth** (clear 0, `GL_GEQUAL`) but expressing it inside GL's [-1,1]:
`m[10] = (zFar+zNear)/depth`, `m[14] = 2*zFar*zNear/depth`; near -> NDC +1 ->
window depth 1, far -> NDC -1 -> window depth 0. The oblique path derives the
portal plane with the classic GL formula and negates the z row at the end. The
Vulkan branch is byte-for-byte unchanged (`#if defined(USE_VULKAN) &&
!defined(USE_GLES3_BACKEND)`), and the Linux build is unaffected.
`glDepthRangef()` needs no change: the depth-range mapping now matches
`vk.c`'s `get_viewport()` exactly (NORMAL 0..1, ZERO 1..1, ONE 0..0,
WEAPON 0.6..1.0 reversed).

### 2. The 2D phase is now a real transition, not an assumption

`RB_SetGL2D()` draws nothing under `USE_VULKAN`; it only sets
`backEnd.projection2D`, the mvp and a `depth_range` hint, and the 2D draws that
follow rely on *whoever ran before* leaving a usable target and state. With a
3D scene in front of them that is not guaranteed by construction. The backend
now owns an explicit 2D phase (`GL3_Begin2DPhase()`, entered from
`vk_bind_pipeline()` on the first pipeline drawn while
`backEnd.projection2D` is set) which, before the pipeline's own state is
applied:

* resolves MSAA first and binds `gl3_main_fbo` — the single-sample attachment
  the gamma composite reads — so 2D can never end up in the multisampled
  buffer or in a screenMap target that the composite does not sample (the same
  reason Vulkan has a dedicated single-sample post-bloom pass);
* forces viewport/scissor to the full render target with depth range 0..1,
  depth test/write off, stencil off, cull off, polygon offset off, colour mask
  on, `GL_CW` front face;
* is re-armed by `vk_begin_main_render_pass()` (so a screenMap switch re-opens
  it) and reset every frame in `vk_begin_frame()`.

`gl3_mvp` is now a function of the projection mode recorded at
`vk_update_mvp()` time: if `backEnd.projection2D` changed since, the draw
recomputes the matrix. A 2D quad drawn with the 3D matrix has `w = 0` and is
clipped away entirely, which is exactly how a HUD can disappear while 2D-only
frames (menus) are fine.

### 3. Lightmap/texcoord fallbacks: real arrays, never zeros

`R_ComputeTexCoords()` only publishes `tess.svars.texcoordPtr[b]` on the paths
that generate coordinates, and `R_ComputeColors()` writes its staging array in
place. When a bundle's array was not produced (bundle image missing, or the
`TCGEN_BAD` early-out) the pointer is NULL or stale, and the backend used to
upload **zeros** for that input — a lightmapped surface then samples one
constant texel of the atlas over its whole area, i.e. flat and dark (the
"`input 3 (in_tex_coord1) has no source array ... using zeros`" line). The
fallback is now the surface's own `tess.texCoords[b]` (bundle 0/1, the raw
diffuse/lightmap UVs the tessellation filled; bundle 2, which has no raw array
in this engine, uses its staging array). The anomaly line is kept for the
cases that really have no source.

### 4. Parity items found by the same walk

* `glConfig.textureEnvAddAvailable` was hard-coded `qfalse` in
  `gl_gles3_platform.c`, while `renderervk/vk.c` sets it from
  `r_ext_texture_env_add` (default 1). `tr_shader.c`'s `CollapseMultitexture()`
  refuses the `GL_ADD` collapse when it is false, so every two-stage additive
  detail/lightmap shader stayed two draw calls where Vulkan does one, and the
  pipeline defs a map prewarms differed between renderers. It now follows the
  same cvar.
* The screenMap/mirror target was full resolution; Vulkan's is
  `vidWidth/16 x vidHeight/16` (vk.c:4602) — 256x the fill. The target and the
  pass viewport/scissor now use the same 1/16 size through
  `vk.renderScaleX/Y`, exactly like `vk.c`'s `get_viewport_rect()`.
  (EF1 retail has no `.shaderx` files, so `screenMap` shaders — and therefore
  this pass — do not occur in SP; it is fixed for correctness and cost, not as
  the cause of a symptom.)
* The Mali/PowerVR MSAA gate was a **Vulkan** device-loss workaround
  (QCOM/Mali swapchain+queue defect). It has no GLES equivalent and was
  suppressing the user's `r_ext_multisample` on Mali; GLES 3.2 multisampled
  renderbuffers are core and handled by both drivers. `GL3_ChooseSamples()`
  now honours the cvar (capped by `GL_MAX_SAMPLES`) and falls back to 1 sample
  with a printed line only if the framebuffer is actually incomplete.
* The uniform staging area (4 MB) was `memset` to zero on every frame although
  it is a write-only ring rewritten before use — removed.
* Texture units are bound only for the samplers a permutation declares
  (`gl3_program_t`'s texture1/texture2/fog locations), instead of unit 1/2/fog
  on every draw.
* `GL3_SetState` now also sets `glBlendEquation(GL_FUNC_ADD)`, the value
  `create_pipeline()` bakes into every Vulkan pipeline.
* `RB_RenderFlares()`' 2D ortho no longer clobbers the cached mvp (it is saved
  and restored with its projection mode).

### 5. Seam vs fork (why the shared front end stays)

The alternative to the seam is copying `renderervk/tr_*.c` into
`renderergles3/` like EF2 does. That was rejected again: the front end is the
EF1-correct data path for this game (BSP46, MD3/MDR/IQM, the EF entity types,
the shader grammar and its collapse rules); a fork would be ~25k lines that
must be kept in step with every future EF1 fix, and the 1.3.7–1.3.9 rounds show
the two renderers are diagnosed side by side. What was missing was not
separation but an **audit of the semantic `#ifdef USE_VULKAN` sites**, which
this round did file by file. The GL-hostile ones are: `tr_main.c`
`R_SetupProjectionZ()` (both paths, fixed above) and the clip-space tests that
depend on it (`R_TransformClipToWindow()`, `R_MirrorViewBySurface()` — correct
again once the matrix is GL-convention); `tr_init.c`'s window/context seams
(already `USE_GLES3_BACKEND`-guarded); `setArrayOnce`/`GL_State`-style blocks
in `tr_shade.c`/`tr_backend.c` are the legacy fixed-function path and are not
compiled here at all; every other site is data (formats, descriptors,
lightmap upload, VBO plumbing) that the backend implements. No further
GL-hostile *semantic* site was found in this walk.

### 6. Still open / needs a device

The in-game 2D disappearance is now impossible to explain by the target, the
state reset or the mvp (all three are forced unconditionally), but it has not
been *proven* which of them it was: no device was available while writing
this. `gfxinfo`/`r_speeds` on the device (2D batch counts vs Vulkan) and the
`GLES3:` lines are the discriminator; see LAUNCH-TEST.md §2a.

## 5i. 1.3.11 — black textures (mipmap completeness), MSAA policy, per-draw cost

Run 10312 on the Pixel 8 (Mali-G715): MSAA came up at 4x (`samples=4`), and the
user reported lag plus "a bunch of textures missing or rendering black in both
3D and 2D", menus still fine.

### 1. Black textures: the mip chain is complete for Vulkan, not for GL

`generate_image_upload_data()` (renderervk/tr_image.c) builds the mip chain with

```c
while (scaled_width > 1 && scaled_height > 1) { ... miplevel++; }
upload_data->mip_levels = miplevel + 1;
```

so the chain stops as soon as **either** dimension reaches 1. For a 256x32
texture that is 5 levels (…, 16x2). Vulkan does not care: `vk_create_image`
creates the image with exactly those `mipLevels` and the sampler clamps the LOD
to level 4.

GL does care. GLES 3.x texture completeness (§3.8.13) requires every level
from 0 through floor(log2(max(w,h))) to be defined when a mipmap min filter is
selected — 9 levels for that 256x32 texture. A short chain makes the texture
**incomplete, and sampling an incomplete texture returns (0,0,0,1): black.**
Every non-square mipmapped texture (world art, model skins, HUD/LCARS panels;
menu art is registered with `RegisterShaderNoMip` and has one level, which is
why menus looked right) renders black on this backend only.

Fix (`gl3_backend.c`, `vk_upload_image_data`): after the uploaded levels, if the
last one is not 1x1, `glGenerateMipmap()` fills the tail so the chain is
complete. Load-time only; the levels that were uploaded are regenerated from the
same base data, so the image is visually unchanged.

Checked and **not** a cause (with the call chain, so this is proof, not a guess):

* **Upload format / bytes-per-pixel.** `upload_vk_image()` hands
  `vk_upload_image_data()` the buffer produced by `generate_image_upload_data()`,
  which always allocates `2 * 4 * w * h` and emits `4` bytes per pixel for every
  level (`buffer_size` is the sum of `w*h*4`). The `VK_FORMAT_*` in
  `image->internalFormat` is only a *destination* format: `resample_image_data()`
  converts the 4bpp RGBA input inside **vk.c's** upload. The GLES3 uploader
  therefore reads exactly the same 4bpp RGBA chain, and ignoring
  `internalFormat` is correct — there is no 2bpp buffer on this path (the
  16-bit `r_texturebits` path never changes it; it only changes the Vulkan
  image format).
* **Cubemaps / compressed / array / 3D images.** `IMGFLAG_CUBEMAP` is declared in
  tr_common.h but never set anywhere; `R_LoadCubeImages`/`GL_TEXTURE_CUBE_MAP`
  do not exist in this renderer; `glConfig.textureCompression` is `TC_NONE`. The
  skybox is six 2D images through the ordinary path.
* **Lightmap sub-uploads.** `vk_upload_image_data(..., update=qtrue)` writes the
  4bpp RGBA tile from `R_ProcessLightmap` at `x*LIGHTMAP_LEN` inside a
  `IMGFLAG_NOSCALE` atlas whose `uploadWidth/Height` is the real allocation, and
  the rect is validated before the call. The atlas is POT (132 -> 256/512/…)
  with no mipmaps, so it is complete.
* **Cinematic frames.** `RE_UploadCinematic` re-creates the scratch image when
  the frame size changes (`vk_create_image(..., 1)` -> `upload(update=qfalse)`)
  and otherwise sub-uploads level 0 (`update=qtrue`), both 4bpp RGBA.
* **NoMip atlases.** `mipmaps <= 1` takes the `GL_LINEAR` branch;
  `vk_update_descriptor_set()` is only ever called for `IMGFLAG_MIPMAP` images
  (`GL_TextureMode`), and its own guard (`uploadWidth/Height > 1`) keeps
  one-level textures off a mipmap filter.

### 2. MSAA policy on tile-based GPUs

Removing the Mali/PowerVR gate in 1.3.10 was correct on *correctness* grounds
(that gate exists for a Vulkan swapchain/queue device-loss bug), but it left the
port's `r_ext_multisample 4` in force on a tiler at 2400x1080, i.e. a full-scene
4x render plus a full-resolution resolve every frame. The user sees it as lag,
and Vulkan never ran MSAA on this device (its gate), so it was not a like-for-
like comparison either.

`GL3_ChooseSamples()` now caps a Mali/PowerVR renderer to 1 sample when the
request is at or below the port default (4) and says so once, naming the cvar;
8/16 still get through for anyone who really wants them. Adreno and everything
else honour `r_ext_multisample` exactly as before. `samples == 1` already skips
the MSAA target allocation (`GL3_CreateMSAA`) and the resolve blit
(`GL3_ResolveMSAA`).

### 3. Per-draw CPU cost

* The index store is allocated once at init (`SHADER_MAX_INDEXES * 4`) and
  updated with `glBufferSubData`; it used to be re-specified with `glBufferData`
  on **every draw**, i.e. a driver-side allocation per draw call.
* The vertex stream is packed in a CPU staging image and uploaded with **one**
  `glBufferSubData` per draw instead of one per attribute (3..8 calls on the
  multitexture/blend permutations). Bytes and offsets are identical.
* The uniform buffer is bound to block binding point 0 once per frame instead of
  on every draw.
* Texture binds only cover the units a permutation declares (1.3.10), the 4 MB
  staging memset is gone (1.3.10), the screenMap pass is 1/16 (1.3.10), and the
  MSAA resolve is skipped entirely at 1 sample (above).

Remaining per-frame work that Vulkan also does: one `glBufferSubData` of the
tessellation + one of the index list + one 128-byte uniform write per draw,
`glUseProgram`, per-unit `glActiveTexture`/`glBindTexture`, and the
`GL3_UpdateViewport` `glViewport`/`glScissor`/`glDepthRangef` trio per draw
(Vulkan sets these as dynamic state only when the depth range changes — a
candidate for a small state cache if the profile shows it).

### 4. Build-time seam guard

`tools/check-renderer-seams.sh` enumerates every `#ifdef USE_VULKAN` in the
shared front end (`renderervk/`, `renderercommon/`, excluding the Vulkan
backend files) and compares it with `tools/renderer-seams.allowlist`, which is
the audited set of 175 sites. A CMake custom target (`check_renderer_seams`,
`ALL`) runs it on every build, so adding a convention-dependent branch without
an audit fails the build. Entries are keyed by file, ordinal, directive and the
first guarded line (not by line number) so ordinary edits do not churn it.

## 5j. 1.3.14 — the per-frame CPU cost (measured), and descriptor completeness

The lead profiled 1.3.13 on the Thor (Adreno 740, rooted, **debug** build) with
simpleperf app-mode, 8 s / 33312 samples, kernel symbols via kallsyms:

```
kernel 70.12%  libc 10.39%  libGLESv2_adreno 9.06%  librenderer_gles3 5.20%
__pi_dcache_clean_poc 12.19%  __pi_clear_page 12.05%  memcpy_opt 8.91%
find_vma_from_tree 2.25%  get_vma 2.11%  unmap_page_range 2.05%
spin_lock/unlock ~3.6%  __flush_tlb_range 1.28%  do_handle_mm_fault 1.03%
GPU 30% busy at 401 MHz, frame pacing 16.3 ms
```

That signature is allocate → map → zero → cache-clean → unmap per buffer send,
in the draw thread, with the GPU idle. It is the pathology EF2 already
measured and fixed (docs/RENDERER.md 181-201, renderergles3/tr_vbo.c): on this
hardware a per-batch `glBufferData`/`glBufferSubData` is a size-independent
~12 ms stall, and the cure is to allocate each store once and write through a
persistent mapping.

### 1. Geometry stores (gl3_backend.c, `gl3_store[]`)

* Three stores rotate by frame. A frame **appends** its vertices, indices and
  uniform blocks; nothing is ever re-specified inside a frame, so a draw's data
  cannot be overwritten before the GPU reads it. The store is reused
  `GL3_STORE_COUNT-1` frames later, and a `glFenceSync` placed in
  `vk_end_frame()` (after every draw of that frame) is waited on
  (`glClientWaitSync`, 2 ms cap) before reuse.
* **Persistent arm** (`GL_EXT_buffer_storage` + `r_tessMap 1`):
  `glBufferStorageEXT(..., MAP_WRITE|MAP_PERSISTENT|MAP_COHERENT)` then one
  `glMapBufferRange` for the whole store at creation. A draw is a `memcpy`
  into the mapping plus a `glBindBufferRange` for its uniform block — **no
  driver call that allocates**.
* **Fallback arm** (no extension, or `r_tessMap 0`, or a refused mapping): one
  orphan per frame (`glBufferData(NULL)`) and append-only `glBufferSubData` at
  the same advancing offsets — one allocation per *frame* instead of one per
  draw.
* Growth: a frame that does not fit records its need; every store is recreated
  to that size at its next rotation (2 MB start, 8 MB cap). The draw that did
  not fit takes the per-draw buffer for that frame only.
* The store is bound as `GL_ARRAY_BUFFER` per draw and as the VAO's
  `GL_ELEMENT_ARRAY_BUFFER`; **attribute pointers are re-specified on every
  draw** with `base + slice offset`, so the VAO always captures the current
  store (EF2 keeps one VAO per store; here the pointers are per draw instead,
  which is equivalent and needs no per-store VAO).
* 2D quads use the same path: `RB_AddQuadStamp2` → `RB_IterateStagesGeneric` →
  `GL3_BindTessellation`/`vk_bind_index_ext`, so the HUD, menus, fonts and the
  touch overlay are all in the arena.
* `r_tessMap` (0/1, default 1) is the A/B switch; the init log states the arm
  and the store size.

### 2. Descriptor completeness — the tricorder/LCARS texture leak

The GLES3 backend decodes Vulkan's per-role descriptor slots into texture units.
Vulkan binds a whole descriptor set per draw and
`vk_bind_descriptor_sets()` fills a slot the front end did not write with the
white image; the GLES3 translation had no equivalent, so a stage that bound
nothing sampled whatever the previous stage left in that slot. Two holes:

* **`R_BindAnimatedImage()`'s videoMap branch only uploaded the frame**
  (`CIN_RunCinematic`/`CIN_UploadCinematic`) and then returned without binding
  anything. On the desktop GL renderer that was covered by
  `RE_UploadCinematic()`'s own `GL_Bind()`, which this port compiles out under
  `USE_VULKAN`. The animated in-game screens (tricorder, LCARS displays) are
  videoMap materials, so they drew with the previous stage's texture and left
  their own frame behind. Now the branch binds `bundle->image[0]`, the scratch
  image the upload just wrote.
* **The stage never reset the slots it does not use.** `RB_IterateStagesGeneric`
  now clears `VK_DESC_TEXTURE0..2` at the start of every stage (guarded by
  `USE_GLES3_BACKEND`, so the Vulkan backend is untouched), and
  `GL3_BindTextureUnit()` already substitutes `tr.whiteImage` for an empty slot.
  After the reset a draw can only see the textures that stage bound, or white —
  the same contract as Vulkan's descriptor-set binding.

### 3. State cache (EF2's `GLES3_ApplyStateBits` / window dedupe, ported)

`GL3_UseProgram()`, and the viewport / scissor / depth-range writes in
`GL3_UpdateViewport()`, are deduped against the last value. The world draws
hundreds of surfaces per frame with the same viewport, scissor, depth range and
often the same program; this removes those driver validation passes. The caches
are reset in `vk_shutdown()` and kept truthful by `GL3_BeginTarget()` and
`vk_present_frame()`, which write the viewport directly.

### 4. What deliberately was NOT adopted from EF2

Each was checked against EF1's pass model and rejected:

* **Render thread** (`gles3_renderthread.c`): needs a second shared GL context
  and VAO/FBO migration; `r_smp` stays forced off (documented since 1.3.0).
* **`tr_hwtex` texture transcode/streaming**: EF2's assets are ASTC/ETC2; this
  port ships RGBA and `TC_NONE`.
* **Forked front end with a per-widget 2D "window command"** (`tr_draw.c`
  `RB_2D_SetWindow`): EF1's 2D goes through `RB_StretchPic`, and the backend
  already owns the 2D phase; copying EF2's command type would duplicate the
  front end for no gain.
* **`tr_imm_decompose` / immediate-mode decompose, `tr_sprite`, `tr_swipe`,
  `tr_ghost`, firstlight**: EF2 feature layers with no EF1 equivalent.
* **Per-program shader permutation table** (`tr_program_table.inc`): this port
  already keys programs by `(shader_type, fog_stage)` and has a binary cache;
  EF2's table exists because its permutation space is larger.
* **`GL_EXT_buffer_storage` bits are from EF2, adopted**: PERSISTENT|COHERENT,
  three rotating stores, fence-per-store, orphan fallback.

### 5. Frame cap

`android_defaults.cfg` shipped `com_maxfps 120` with `r_swapInterval 0`, twice
what a 60 Hz panel shows; at 60 fps the CPU was still ~79% of a core, so the cap
only removed the surplus frames. The default is now 60 (matching the panel and
EF2). `com_maxfps` is archived, so an existing install keeps 120 until it is
re-asserted on the device.

## 5k. 1.3.15 — why Adreno missed the persistent arm, and the MSAA default

Device results for 1.3.14 (Thor/Adreno 740, 1920x1080, debug): graphics fixed,
CPU down from 79% to 31% of one core with the **fallback** arm, but the GPU was
87% busy (KGSL 873452/1006186 at 550 MHz) and the log showed
`geometry stores: 3 x 4096 KB, per-frame orphan + append-only sub-data` with no
reason line.

### 1. The extension probe, not the extension

The arm was chosen by `strstr( glConfig.extensions_string, "GL_EXT_buffer_storage" )`.
`glConfig.extensions_string` is filled from `glGetString( GL_EXTENSIONS )`,
which in an OpenGL ES 3.x context is optional and **Adreno returns NULL for**,
so the platform stored "" and every extension looked absent. (Mali happens to
return the list, which is why the Pixel took the persistent arm.) The loader
already ships the correct probe — `QGL_GLES3_HasExtension()` enumerates
`GL_NUM_EXTENSIONS`/`glGetStringi`, the ES 3 way — and the backend now uses it.

The arm line now always states the arm **and, when it is not the persistent one,
the reason**, e.g.

```
GLES3: geometry stores: 3 x 4096 KB, per-frame orphan + append-only sub-data
       (uniform align 32); reason: GL_EXT_buffer_storage not advertised
GLES3: geometry stores: 3 x 4096 KB, persistent-mapped (GL_EXT_buffer_storage) (uniform align 32)
```

Reasons that can be printed: `r_tessMap 0`, `GL_EXT_buffer_storage not
advertised`, `driver refused a persistent coherent mapping` (the map returned
NULL and the store was recreated with `glBufferData`), or `store creation
failed`. The persistent map no longer passes `GL_MAP_INVALIDATE_BUFFER_BIT`
(there is nothing to invalidate on a fresh store, and it keeps the persistent
path clear of the invalidate-coherence rules).

### 2. MSAA is now opt-in on every mobile GPU

`r_ext_multisample 4` comes from android_defaults.cfg and is a Vulkan-era
default. 1.3.11 capped it on Mali/PowerVR only, so the Thor ran 4x at 1080p:
a 4x colour+depth render plus, every frame, a resolve of 1920x1080x4 samples
(~16.6 MB of colour plus ~33 MB of depth/stencil read, ~50 MB of traffic per
frame, ~3 GB/s at 60 fps) — the measured 87% GPU busy.

Policy now (any mobile GPU, since this module only builds for Android): a
request at or below the port default (4) is treated as "no explicit request" and
runs at 1 sample; `r_ext_multisample` above 4 is a deliberate opt-in and is
honoured up to `GL_MAX_SAMPLES`. One log line states which happened:

```
GLES3: MSAA off on Adreno (TM) 740: r_ext_multisample 4 is the port default, not an explicit
       request (... set r_ext_multisample above 4 to force it)
GLES3: MSAA on, 8 samples (explicit r_ext_multisample 8)
```

With `samples == 1` the MSAA renderbuffers are not allocated
(`GL3_CreateMSAA` returns) and `GL3_ResolveMSAA` does no blit, so both the 4x
fill and the per-frame resolve disappear. Remaining GPU cost at 1080p: the world
pass (textured, overdraw as authored), one full-screen gamma composite quad, no
bloom (`r_bloom 0` default), no screenMap pass (retail SP has no `.shaderx`).

## 5l. 1.3.16 — per-draw dedupe, static world arena, exact frame pacing

The round that implements the top of `docs/EF2-PERF-STUDY.md`. The full
per-item status, the estimates and the device matrix are in
`docs/EF2-PERF-PLAN-STATUS.md`; this section is the renderer-side contract.

### 1. Per-draw dedupe (EF2 `GL_State` / `GL_Bind` / `GLES3_UniformCached`)

`r_glDedupe` (default 1) is the A/B switch; `r_glStats` (default 0) prints the
once-per-second `[GL3:frame]`/`[GL3:dedupe]` rows. `GL3_SetState` hashes the
state it is about to apply into a 64-bit key and skips on a match;
`GL3_BindTextureUnit` caches the texture per unit; a 2048-slot direct-mapped
uniform-value cache keyed `(program*31+location)` elides repeated
`glUniform*` calls; and `vk_bind_pipeline` skips the per-pipeline constant block
when the same pipeline is bound again (uniform state lives in the program
object). The flare `color_mode` default is now set with its program current.

Every function that writes GL state or texture bindings outside those caches
invalidates them: `GL3_BeginTarget`, `GL3_ResolveMSAA`, `GL3_Begin2DPhase`,
`GL3_RunBloom`, the flare test/render, `vk_clear_color`, `vk_clear_depth`,
`vk_present_frame`, `vk_create_image`, `vk_upload_image_data` and `vk_shutdown`.
A runtime `r_glDedupe` toggle also clears them. This is the property the device
A/B depends on: a pixel difference between `r_glDedupe 0` and `1` is a missed
invalidation, not a rendering change.

### 2. Static world VBO is compiled in, off by default

`renderervk/vk_vbo.c` is now part of the GLES3 target and `USE_VBO` is defined
for it, so the front end's static-surface queue and `R_BuildWorldVBO` are the
same code Vulkan uses. `gl3_backend.c` supplies the four hooks
(`vk_alloc_vbo`, `vk_tess_index`, `vk_bind_index_buffer`, `vk_draw_indexed`),
points attributes into the blob in `vk_bind_geometry`, suppresses the
tessellation index upload in `vk_bind_index`, and calls `VBO_RenderIBOItems()`
from `vk_draw_geometry`. `r_vbo` defaults to **0** for this module
(`tr_init.c`, `USE_GLES3_BACKEND` branch); at 0 the builder returns before
allocating and the streaming path is unchanged byte for byte. Because the cvar
is shared with Vulkan (whose default is 1 and whose sessions archive it into the
same config), `R_BuildWorldVBO` asks `vk_static_vbo_enabled()`: Vulkan answers
from `r_vbo` as before, GLES3 only honours a value set after renderer init (the
`modificationCount` baseline is captured once per process in
`vk_create_pipelines`, after `R_Register`, and remembered in the engine cvar
`r_vboSeen`). A console `/r_vbo 1` before a map load is the A/B and takes effect
at that map load; an inherited value cannot silently enable the arena. The arena
is the high-risk visual item: it ships off until the LAUNCH-TEST §2e A/B passes.

### 3. Frame policy

The shared engine frame wait is EF2's exact-microsecond shape (µs budget from
`com_maxfps`, one `Sys_SleepUsec` for the remainder minus a 1 ms spin, 200 µs
event pump, `Com_EventLoopAt` so the pump costs no clock read), `Sys_Milliseconds`
reads `CLOCK_MONOTONIC`, the pad poll is throttled by `in_padPollUsec`
(default 1000) with `SDL_HINT_AUTO_UPDATE_JOYSTICKS "0"`, and Android forces
`SDL_GL_SetSwapInterval(0)`. `com_frameWait 0` restores the old whole-ms loop.
The dedicated-server wait keeps the EF1 shape verbatim.

### 4. Store policy

The persistent-mapped arm now packs each attribute straight into the mapping
(one memcpy, no staging pass); the orphan/sub-data arm keeps the staging image
and one send. The ceiling is 16 MiB per store (3 × 16 MiB worst case), growth is
twice the measured peak, and `geometry store low` reports use, the rejected
draw, a session fallback count and the new target.

### 5. What to read first on the device

`r_glStats 1`, then the `[GL3:dedupe]` skip ratios; the `GLES3: geometry stores`
arm line; `GLES3: static world VBO …` only if `r_vbo 1`; and the absence of
`program built after the prewarm sweep`. LAUNCH-TEST §2e has the pass criteria.
