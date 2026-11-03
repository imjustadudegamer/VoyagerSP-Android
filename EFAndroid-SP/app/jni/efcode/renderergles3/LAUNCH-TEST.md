# renderer_gles3 — launch test guide

This is for the first run **when the user decides to boot the game**. Nothing
here has been executed by the developer; the renderer is built, statically
verified (ELF, shader validation) and instrumented so that a single run says
exactly where it stops.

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
3. At the main menu, open the console and run **`gles3_selftest`**.
4. Then enter a map.

## 2. What the log must print, stage by stage

```
----- Initializing Renderer ----
GLES3: vendor   : ...
GLES3: renderer : ...
GLES3: version  : OpenGL ES 3.2 ... (ES 3,2)
GLES3: config   : 1920x1080 depth=24 stencil=8 multisample=0 (samples=1) fbo=1
GLES3: extensions: ...
GLES3: target main      : complete (1920x1080, colour=.., depth=..)
GLES3: target screenMap : complete (1920x1080, colour=.., depth=..)
GLES3: backend initialized (1920x1080, gamma pass on, programs=N)
Renderer modules available: vulkan
...
GLES3: composite: scene texture .. -> drawable 1920x1080 (program .., gamma 1.00, overbright N)
```
(`programs=0` at this point is normal: programs compile on first bind. The
`composite:` line prints once, on the first presented frame: it names the
texture the composite reads and the window size it draws into. A missing
`target ... : complete` line means that pass cannot render at all; the warning
variant says which attachment is at fault.)

`gles3_selftest` must print:
* `objects: programs=N textures=M fbo=.. screenmap_fbo=.. vbo=.. ibo=.. ubo=.. vao=..`
* `UBO block=0 data_size=128 expected=128 (delta=0)` — **delta must be 0**; a
  non-zero delta means the GLSL block and `vkUniform_t` disagree and colours,
  fog or lighting will be wrong;
* `attrib in_position=0`, `in_color0=1`, `in_tex_coord0=2`,
  `in_normal=5 or -1` — other values mean the attribute contract in
  `gl3_backend.c` (the tess-flags table) needs adjusting;
* `main FBO status=complete`, `screenMap FBO status=complete`;
* no `GLES3: <GL error> at ...` lines (the sweep prints the first 16 with
  `file:line`, then suppresses).

## 3. Likely failure signatures

| Log / symptom | Meaning | Where to look |
|---|---|---|
| `renderer_gles3: ... not marked ready; refusing to start` then the game runs on Vulkan | `gles3_forceReady` was not set (or not archived into the config actually read). The fallback worked; nothing is broken. | the two cvars, section 0 |
| `GLES3: shader compile failed (vertex/fragment) defines=...: <log>` | A program permutation did not compile on this driver. The message names every `#define` used for that permutation. | `gl3_backend.c` `GL3_ClassifyDef` / `GL3_GetProgram`; the GLSL is `shaders/*.glsl` |
| `GLES3: program link failed: ...` | Stage locations disagree (varyings) even though each stage compiled. | `convert_glsl.py` locations |
| `GLES3 selftest: UBO ... (delta != 0)` | Driver padded the block differently; every draw would read shifted colours/fog. | `vkUniform_t` vs `gen_vert/gen_frag` block |
| `GLES3: GL_INVALID_OPERATION at ...` / `INVALID_VALUE at ...` | First offending call site is printed. Most likely a buffer not sized before `glBufferSubData`, a texture unit, or a draw with no program. | the printed `file:line` |
| `main FBO status=INCOMPLETE` | Depth/stencil renderbuffer format unsupported. | `GL3_CreateTarget` |
| `GLES3: context lost` / `GL_CONTEXT_LOST` | Driver reset the EGL context; the client will recreate the renderer. | `vk_device_lost()` path |
| Game runs but the screen is black, selftest clean | Most likely a draw-path issue rather than init: check whether the log shows `programs=N` growing, then the tess-flag/attribute table. | `GL3_BindTessellation`, `GL3_DefaultMVP` |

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

If something is still wrong after flashing 1.2.1, send the log from the first
~10 seconds plus the output of `gles3_selftest`, specifically:
1. the `backend initialized (...)` line (must say `gamma pass on`);
2. every `GLES3:` warning line (shader compile/link failures name the
   permutation defines; GL errors now print the call group and `file:line`:
   `bind index`, `draw: state`, `draw: uniform upload`, `present`);
3. the selftest `UBO block=... data_size=... expected=128 (delta=...)` line
   (delta must be 0) and the `attrib in_*` lines (0/1/2/5);
4. whether the wrong colour is in the whole 3D view, only fogged areas, only
   certain surfaces, or only the FMV — that distinguishes the remaining fog,
   env, multitexture or cinematic paths.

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
