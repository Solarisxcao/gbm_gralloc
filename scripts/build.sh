#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/.."
root=$PWD
base=${BASE_IMAGE:-redroid/redroid@sha256:0a611199ba2e0b5d60af39b3327a517f6407231f4352114ed3bd3cbfe2be69aa}
force_linear_default=${GBM_FORCE_LINEAR_DEFAULT:-1}
[[ "$force_linear_default" == 0 || "$force_linear_default" == 1 ]] || { echo "GBM_FORCE_LINEAR_DEFAULT must be 0 or 1" >&2; exit 1; }
tag=${AOSP_TAG:-android-14.0.0_r1}
ndk_version=${NDK_VERSION:-26.3.11579264}
ndk="${ANDROID_SDK_ROOT:-${ANDROID_HOME:-}}/ndk/$ndk_version"
if [[ -n "${ANDROID_NDK_HOME:-}" && -d "$ANDROID_NDK_HOME/toolchains/llvm" ]]; then
  # Only use the override when it is the explicitly selected NDK revision.
  if grep -Fqx "Pkg.Revision = $ndk_version" "$ANDROID_NDK_HOME/source.properties"; then
    ndk=$ANDROID_NDK_HOME
  fi
fi
bin="$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin"
cxx="$bin/x86_64-linux-android34-clang++"
readelf="$bin/llvm-readelf"
nm="$bin/llvm-nm"
test -x "$cxx" || { echo "Install Android NDK $ndk_version first." >&2; exit 1; }
work=$(mktemp -d)
cid=
cleanup() {
  if [[ -n "$cid" ]]; then docker rm "$cid" >/dev/null || true; fi
  rm -rf "$work"
}
trap cleanup EXIT
mkdir -p "$work/deps" "$work/runtime" "$work/gbm" "$root/dist"

# AOSP source header checkouts only; no platform or kernel build.
header_tree() {
  local repo=$1 dest=$2
  shift 2
  git clone --quiet --depth 1 --filter=blob:none --sparse -b "$tag" \
    "https://android.googlesource.com/platform/$repo" "$work/deps/$dest"
  git -C "$work/deps/$dest" sparse-checkout set "$@"
  printf '%s %s\n' "$repo" "$(git -C "$work/deps/$dest" rev-parse HEAD)" >> "$work/headers.txt"
}
header_tree hardware/libhardware hardware include include_all
header_tree system/core core libcutils/include libsystem/include
header_tree system/logging logging liblog/include
header_tree external/libdrm drm android
header_tree external/mesa3d mesa src/gbm/main
test -f "$work/deps/drm/android/gralloc_handle.h"
grep -Eq '^#define[[:space:]]+GRALLOC_HANDLE_VERSION[[:space:]]+4([[:space:]]|$)' \
  "$work/deps/drm/android/gralloc_handle.h" || { echo 'Unexpected gralloc handle ABI; review before replacing HAL.' >&2; exit 1; }
test -f "$work/deps/mesa/src/gbm/main/gbm.h"
# Isolated Mesa header: do not add host /usr/include to the Android sysroot.
cp "$work/deps/mesa/src/gbm/main/gbm.h" "$work/gbm/gbm.h"

docker pull --platform linux/amd64 "$base"
digest=$(docker image inspect --format '{{index .RepoDigests 0}}' "$base")
[[ "$digest" == *@sha256:* ]] || { echo "Unable to pin image digest" >&2; exit 1; }
[[ "$(docker image inspect --format '{{.Architecture}}' "$base")" == amd64 ]] || exit 1
cid=$(docker create --platform linux/amd64 "$digest")

# Extract only runtime libraries; fail rather than link against Linux/glibc.
extract() {
  local output=$1
  shift
  local path
  for path in "$@"; do
    if docker cp -L "$cid:$path" "$output" 2>/dev/null; then
      echo "Extracted $path"
      return 0
    fi
  done
  echo "Missing Android runtime library: $*" >&2
  return 1
}
extract "$work/runtime/system-build.prop" /system/build.prop /system/system/build.prop
grep -Eq '^ro\.(system\.)?build\.version\.sdk=34[[:space:]]*$' "$work/runtime/system-build.prop" || {
  echo "This is not an Android API 34 base image; refusing replacement." >&2
  exit 1
}
original="$work/runtime/original.so"
# A derived image must use the same /vendor path. Reject different layouts.
extract "$original" /vendor/lib64/hw/gralloc.gbm.so
extract "$work/runtime/libgbm.so.1" /vendor/lib64/libgbm.so.1 /system/lib64/libgbm.so.1
extract "$work/runtime/libcutils.so" /vendor/lib64/libcutils.so /system/lib64/libcutils.so /system/lib64/vndk-34/libcutils.so /system/lib64/vndk-sp-34/libcutils.so /apex/com.android.vndk.v34/lib64/libcutils.so
for lib in "$original" "$work/runtime/libgbm.so.1" "$work/runtime/libcutils.so"; do
  "$readelf" -h "$lib" | grep -E 'Machine:.*(X86-64|x86-64|AMD x86-64)'
  "$readelf" -d "$lib" | tee "$lib.dynamic" >/dev/null
  if grep -Eq 'libc\.so\.6|libstdc\+\+\.so\.6|ld-linux' "$lib.dynamic"; then
    echo "Reject non-Android ELF: $lib" >&2
    exit 1
  fi
done
# Preserve the original GBM SONAME for Android linker namespace compatibility.
grep -F '[libgbm.so.1]' "$work/runtime/libgbm.so.1.dynamic"
grep -F '[libcutils.so]' "$work/runtime/libcutils.so.dynamic"
grep -F '[libgbm.so.1]' "$original.dynamic"

"$cxx" -std=gnu++17 -O2 -fPIC -shared -static-libstdc++ \
  -DREDROID_GBM_FORCE_LINEAR_DEFAULT="$force_linear_default" \
  -I"$work/deps/hardware/include" \
  -I"$work/deps/hardware/include_all" \
  -I"$work/deps/core/libcutils/include" \
  -I"$work/deps/core/libsystem/include" \
  -I"$work/deps/logging/liblog/include" \
  -I"$work/deps/drm" -I"$work/gbm" \
  gralloc.cpp gralloc_gbm.cpp \
  -Wl,-soname,gralloc.gbm.so -Wl,--no-undefined -Wl,--exclude-libs,ALL \
  "$work/runtime/libgbm.so.1" "$work/runtime/libcutils.so" -llog \
  -o "$root/dist/gralloc.gbm.so"

# Static sanity checks against the actual selected image.
"$readelf" -h "$root/dist/gralloc.gbm.so" | tee "$root/dist/elf-header.txt"
"$readelf" -d "$root/dist/gralloc.gbm.so" | tee "$root/dist/elf-dynamic.txt"
"$readelf" -d "$original" > "$root/dist/original-elf-dynamic.txt"
"$nm" -D --defined-only "$original" > "$work/original.exports"
"$nm" -D --defined-only "$root/dist/gralloc.gbm.so" > "$work/new.exports"
python3 scripts/verify_elf.py "$root/dist" "$work/original.exports" "$work/new.exports"

printf 'BASE_IMAGE=%s\nUPSTREAM_GBM_COMMIT=a8874a18ad7884ea713f45047efad080fe973712\nAOSP_TAG=%s\nNDK_VERSION=%s\nGBM_FORCE_LINEAR_DEFAULT=%s\n' \
  "$digest" "$tag" "$ndk_version" "$force_linear_default" > "$root/dist/build-info.txt"
cat "$work/headers.txt" >> "$root/dist/build-info.txt"
cat > "$root/dist/Dockerfile" <<DOCKERFILE
FROM $digest
COPY gralloc.gbm.so /vendor/lib64/hw/gralloc.gbm.so
DOCKERFILE
(
  cd "$root/dist"
  sha256sum gralloc.gbm.so Dockerfile build-info.txt > SHA256SUMS
)
echo "Build artifacts ready. GPU/Android boot testing must be done on the target."
