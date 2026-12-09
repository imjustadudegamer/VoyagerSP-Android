#!/bin/bash
# Pull everything a GLES3 report needs from the device, early.
#
# The logcat ring is only 1 MiB per buffer, so a played session's log is usually
# gone by the time it is pulled. This script is meant to be run right after the
# symptom is seen (or from a loop). It grabs:
#   * logcat for the app's tag/pid, unfiltered by level (GLES3 lines are PRINT_ALL)
#   * the engine's console log (qconsole.log) from the app's files dir, if any
#   * the config the run actually used (efspconfig.cfg) - r_ext_multisample,
#     r_overBrightBits, r_fbloom etc. decide what the renderer does
#   * device/driver identity (getprop) so a report is never ambiguous
#
# Usage: tools/pull_device_log.sh [tag]      (default tag: session timestamp)
# Requires: adb. Read-only on the device.
set -u
PKG="${EFSP_PKG:-com.voyager.efsp}"
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TAG="${1:-$(date +%Y%m%d-%H%M%S)}"
OUT="$ROOT/logs/$TAG"
ADB="adb"
if [ -n "${EFSP_SERIAL:-}" ]; then ADB="adb -s $EFSP_SERIAL"; fi

$ADB get-state >/dev/null 2>&1 || { echo "no device (set EFSP_SERIAL)" >&2; exit 2; }
mkdir -p "$OUT"

PID=$($ADB shell pidof "$PKG" 2>/dev/null | tr -d '\r\n ')

{
    echo "# package $PKG pid ${PID:-none}"
    $ADB shell getprop ro.product.model
    $ADB shell getprop ro.build.version.release
    $ADB shell getprop ro.hardware.egl
    $ADB shell getprop ro.board.platform
} > "$OUT/device.txt" 2>&1

# The renderer's own lines are PRINT_ALL; take the whole main+crash ring for the
# pid when we have one, otherwise filter for the engine's prefixes.
if [ -n "$PID" ]; then
    $ADB logcat -d --pid="$PID" > "$OUT/logcat.txt" 2>&1
fi
$ADB logcat -d 2>/dev/null | grep -E "GLES3|VoyagerSP|R_Init|----- |GL_INVALID|shader|pipeline|renderer" \
    > "$OUT/logcat_renderer.txt"

for f in qconsole.log efspconfig.cfg; do
    $ADB shell "run-as $PKG cat files/$f" > "$OUT/$f" 2>/dev/null || \
    $ADB shell "cat /sdcard/Android/data/$PKG/files/$f" > "$OUT/$f" 2>/dev/null || true
    [ -s "$OUT/$f" ] || rm -f "$OUT/$f"
done

echo "pulled into $OUT:"
ls -la "$OUT"
echo
echo "the GLES3 acceptance lines to look for (see renderergles3/LAUNCH-TEST.md):"
echo "  GLES3: backend initialized (... gamma pass on, programs=N)"
echo "  GLES3: target main/screenMap : complete (...)"
echo "  no 'could not build program', no 'program cache full', no GL error lines"
echo "  no 'input N has no source array' (a zero lightmap UV = flat/dark world)"
