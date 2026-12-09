# VoyagerSP 1.3.0

Release of the _Star Trek: Voyager — Elite Force_ single-player port — Android APK
and Linux AppImage.

**New on Android: the OpenGL ES 3.2 renderer**
* A second, full renderer ships in the Android APK: geometry, lighting and lightmaps,
  stencil shadows, HUD and menus, bloom, save thumbnails and the touch overlay all
  work on it. It is not a reduced mode.
* Select it in **Video Options → Renderer**, or with `setrenderer gles3` in the
  console; the choice applies on the next launch. Vulkan remains the default.
* Use it when Vulkan is unstable or refuses to start — including several older
  NVIDIA/Tegra parts, some Mali drivers, and devices whose Vulkan driver crashes
  during renderer initialisation.
* Vulkan is no longer a required device feature, so the APK also installs on
  OpenGL ES-only devices.
* This is the first release of the ES 3.2 renderer: please report anything that
  renders or performs wrongly, with the device name and renderer in the report.
* The ES 3.2 renderer is Android-only; the Linux AppImage remains Vulkan.

**Changes since 1.2.0**
* Touch controls: the on-screen buttons' key bindings are now pinned. A stale config
  could leave FIRE bound to movement, which made the fire button walk the character
  forward; dragging to aim also no longer turns vertical motion into forward.
* Fresh Android installs now default to a 60 fps cap (was 120), which cuts CPU,
  GPU and heat with no visible difference on a 60 Hz panel.
* The renderer is selectable in the video menu and with `setrenderer <vulkan|gles3>`;
  the choice is stored and applied on the next start.
* Exact-microsecond frame pacing on both platforms, for steadier frame times and
  less CPU spent waiting. Linux also gets the same pacing.
* Vulkan rendering and existing saves are unchanged.

**Requires your own retail game data** (`pak0.pk3`–`pak3.pk3` and a genuine
`efgamex86.dll`; see README). No game assets are bundled.

Universal APK (`armeabi-v7a` + `arm64-v8a`), release-signed, Android 7.0+ (API 24)
with Vulkan or OpenGL ES 3.2. Linux: x86-64 AppImage, glibc 2.35+ (Ubuntu 22.04,
Debian 12, Fedora 36 or newer; X11 or XWayland).
