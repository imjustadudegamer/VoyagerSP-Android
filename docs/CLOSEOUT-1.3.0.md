# Closeout — VoyagerSP 1.3.0

State of the port at the 1.3.0 release. Written for the next session; nothing here
is a to-do unless it says so.

## Released

* GitHub: <https://github.com/imjustadudegamer/VoyagerSP-Android/releases/tag/v1.3.0>
  ("VoyagerSP 1.3.0 (Android + Linux)", marked Latest).
* Assets: `VoyagerSP-Android-1.3.0.apk` (versionCode 10300, release-signed with
  `personal/voyagersp-release.jks`), `VoyagerSP-1.3.0-x86_64.AppImage` (glibc 2.35),
  sha256 for both, AppImage build-info.
* Repo: `main` pushed; tag `v1.3.0` at the release-prep commit. Local release
  artifacts live in `dist/` and `app/appimage/dist/` (both gitignored).

## What 1.3.0 contains

* **OpenGL ES 3.2 renderer (Android)** — a full second renderer, selectable in
  Video Options → Renderer or `setrenderer gles3`, applied on the next launch.
  Vulkan remains the default; Vulkan is no longer a required device feature.
  The Linux AppImage stays Vulkan-only (the ES module is Android-only).
* Vulkan path unchanged; the shared front end keeps the audited
  `USE_VULKAN`/`USE_GLES3_BACKEND` seam, enforced by
  `tools/check-renderer-seams.sh` (build-breaking, 175 sites).
* Touch: overlay key bindings pinned (stale config could leave FIRE bound to
  movement); drag-to-aim always pitches.
* Perf: 60 fps default cap on fresh Android installs; exact-µs frame pacing;
  GLES3 geometry stores (persistent+3 rotating+fences, orphan fallback);
  per-draw state/texture/uniform dedupe; MSAA off by default on the ES renderer.
* Release logging: GLES3 diagnostics are `PRINT_DEVELOPER` (visible with
  `developer 1`); SP-bridge info logs are compiled out under `NDEBUG`.

## Known / deliberate

* **`r_vbo` (static world VBO) is opt-in, default 0.** It seemed faster on the
  Adreno Thor but lagged on the Mali Pixel, so it is not shipping on by default.
  Enabling needs a console `/r_vbo 1` after renderer init (a pre-init/config
  value is ignored by design, because the cvar is shared with Vulkan). Next step
  if revisited: measure the Mali cost (`[GL3:frame]` draw counts, KGSL, simpleperf
  with `r_vbo 0/1`) before changing the default.
* ES 3.2 is a first release: expect reports. Useful diagnostics (default off):
  `r_glStats 1` (`[GL3:frame]`/`[GL3:dedupe]` once a second), `r_glDedupe 0/1`,
  `com_frameWait 0/1`, `r_tessMap 0/1`, `r_vbo 0/1`.
* Versioning: public 1.3.0 is versionCode **10300**; development builds in this
  tree reached 10318. Installing the public APK over a dev build is a version
  downgrade (`adb install -d`, or uninstall first). The next public release must
  use a versionCode above 10300 (and note the dev-build range).
* AppImage: the Ubuntu 22.04 build box lives at `app/appimage/build/box` (~2 GB).
  **Never delete `app/appimage/build/box`** in a cleanup — only `build/engine`,
  `build/appimage` and `dist/` are safe to drop. Rebuilding it needs downloads and
  compiling SDL2/FFmpeg.
* Toolchain: NDK **29.0.14206865** (pinned); Android-only `-Wno-error` guard for
  Clang 19 in `app/src/main/cpp/CMakeLists.txt`. Linux builds with system SDL2/
  Vulkan/FFmpeg.

## Workflow that was used

* Agents work in isolated `git worktree`s (`tools/agent-worktree.sh <name>` copies
  the gitignored prebuilts) and commit on `agent/<name>`; the lead reviews, builds,
  device-tests and merges with `--no-ff`.
* Agents never use adb; device testing (`tools/device_perf.sh` — attach-only
  cpu/gpu/frames/faults/gpuq — and `tools/pull_device_log.sh`) is the lead's job.
* Device tests use the Thor (Adreno 740, rooted, debug APK) and the Pixel 8
  (Mali-G715, release APK, no root; `<profileable android:shell="true"/>` enables
  simpleperf).
