# VoyagerSP 1.3.0

Release of the _Star Trek: Voyager — Elite Force_ single-player port — Android APK
and Linux AppImage.

**New on Android: OpenGL ES 3.2 renderer**
* A second renderer is now available next to Vulkan. Select it in **Video Options →
  Renderer**, or with `setrenderer gles3` in the console; the change applies on the
  next launch. Vulkan remains the default.
* Use it if Vulkan is unstable on your device — including several older NVIDIA/Tegra
  parts, some Mali drivers, and devices where the Vulkan driver crashes at renderer
  init. The ES 3.2 path is a full renderer (geometry, lighting, shadows, HUD, bloom,
  save thumbnails), not a reduced mode.
* Vulkan is no longer a required device feature, so the APK also installs on
  OpenGL ES-only devices.
* The ES 3.2 renderer ships in the Android APK; the Linux AppImage remains
  Vulkan-only.

**Fixes and compatibility**
* Fixed black or missing textures caused by incomplete non-square mip chains (GL
  requires the full chain; Vulkan does not).
* Fixed z-fighting and the far plane never clipping on the ES renderer (the Vulkan
  clip-space depth convention had leaked into the GL path).
* Fixed the in-game HUD and touch overlay disappearing under the ES renderer while
  menus still drew.
* Fixed the darker-than-Vulkan world on the ES renderer: missing lightmap texture
  coordinates were uploaded as zero, and multitexture collapse differed.
* Fixed the ES renderer sampling a cinematic/Tricorder frame in later 2D and 3D
  draws (descriptor slots are now completed per stage).
* Reduced ES renderer CPU cost: persistent, fenced geometry stores instead of a
  driver allocation per buffer send; state/texture/uniform/bind deduping; exact
  frame pacing.
* MSAA no longer defaults to 4× on mobile GPUs, and the frame cap defaults to 60 on
  Android — both were wasting GPU/CPU on a handset panel.

Existing saves are unaffected.

**Requires your own retail game data** (`pak0.pk3`–`pak3.pk3` and a genuine
`efgamex86.dll`; see README). No game assets are bundled.

Universal APK (`armeabi-v7a` + `arm64-v8a`), release-signed, Android 7.0+ (API 24).
Linux: x86-64 AppImage, glibc 2.35+ (Ubuntu 22.04, Debian 12, Fedora 36 or newer;
X11 or XWayland).
