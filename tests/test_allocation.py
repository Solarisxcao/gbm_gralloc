#!/usr/bin/env python3
"""Host-side unit test of the actual GBM allocation functions with mock HAL calls."""
from pathlib import Path
import re
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "gralloc_gbm.cpp").read_text()

def function(name):
    start = re.search(r"(?m)^(?:static |buffer_handle_t )[^\n]*\b" + name + r"\(", source)
    assert start, name
    left = source.index("{", start.end())
    depth = 1
    end = left + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start.start():end]

format_fn = function("get_gbm_format")
bpp_fn = function("gralloc_gbm_get_bpp")
alloc_fn = function("gralloc_gbm_bo_create")
pipe_bind_fn = function("get_pipe_bind")

harness = r"""
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <unordered_map>
#define ALOGE(...) ((void)0)
enum {
  HAL_PIXEL_FORMAT_RGBA_8888=1, HAL_PIXEL_FORMAT_RGBX_8888=2,
  HAL_PIXEL_FORMAT_RGB_888=3, HAL_PIXEL_FORMAT_RGB_565=4,
  HAL_PIXEL_FORMAT_BGRA_8888=5, HAL_PIXEL_FORMAT_RGBA_FP16=22,
  HAL_PIXEL_FORMAT_RGBA_1010102=43, HAL_PIXEL_FORMAT_YV12=0x32315659,
  HAL_PIXEL_FORMAT_YCbCr_422_SP=16, HAL_PIXEL_FORMAT_YCrCb_420_SP=17,
  HAL_PIXEL_FORMAT_YCbCr_422_I=20
};
enum { GRALLOC_USAGE_SW_READ_OFTEN=3, GRALLOC_USAGE_SW_WRITE_OFTEN=0x30,
       GRALLOC_USAGE_HW_TEXTURE=0x100, GRALLOC_USAGE_HW_RENDER=0x200,
       GRALLOC_USAGE_HW_COMPOSER=0x800, GRALLOC_USAGE_HW_FB=0x1000 };
enum { GBM_BO_USE_LINEAR=1, GBM_BO_USE_RENDERING=2, GBM_BO_USE_SCANOUT=4 };
enum {GBM_FORMAT_ABGR8888=1, GBM_FORMAT_XBGR8888, GBM_FORMAT_RGB888,
 GBM_FORMAT_RGB565, GBM_FORMAT_ARGB8888, GBM_FORMAT_GR88,
 GBM_FORMAT_ABGR16161616F, GBM_FORMAT_ABGR2101010};
struct gbm_device {};
struct gbm_bo {};
struct native_handle_t {int stride;};
using buffer_handle_t = const native_handle_t*;
using gralloc_handle_t = native_handle_t;
static std::unordered_map<buffer_handle_t, struct gbm_bo *> gbm_bo_handle_map;
static int handle_calls=0, bo_calls=0, deletes=0;
static bool fail_bo=false;
static gbm_bo dummy_bo;
static native_handle_t *gralloc_handle_create(int,int,int,int) {
  ++handle_calls;
  return new native_handle_t{256};
}
static native_handle_t *gralloc_handle(buffer_handle_t h) {
  return const_cast<native_handle_t*>(h);
}
static void native_handle_delete(native_handle_t *h) {
  ++deletes; delete h; errno=EBUSY; // cleanup may overwrite errno
}
static gbm_bo *gbm_alloc(gbm_device*, buffer_handle_t) {
  ++bo_calls;
  if (fail_bo) { errno=ENOSPC; return nullptr; }
  return &dummy_bo;
}
"""
tests = r"""
int main() {
  gbm_device dev;
  int stride=-1;
  // Force linear backing while preserving HAL usage translation.
  assert(get_pipe_bind(0, false) == 0);
  assert(get_pipe_bind(0, true) == GBM_BO_USE_LINEAR);
  assert(get_pipe_bind(GRALLOC_USAGE_HW_TEXTURE, false) == GBM_BO_USE_RENDERING);
  assert(get_pipe_bind(GRALLOC_USAGE_HW_TEXTURE, true) ==
         (GBM_BO_USE_LINEAR | GBM_BO_USE_RENDERING));
  assert(get_pipe_bind(GRALLOC_USAGE_HW_COMPOSER, true) ==
         (GBM_BO_USE_LINEAR | GBM_BO_USE_RENDERING | GBM_BO_USE_SCANOUT));
  assert(get_pipe_bind(GRALLOC_USAGE_SW_WRITE_OFTEN, false) == GBM_BO_USE_LINEAR);
  // New formats that commonly appear in GPU mode.
  assert(get_gbm_format(HAL_PIXEL_FORMAT_RGBA_1010102) == GBM_FORMAT_ABGR2101010);
  assert(gralloc_gbm_get_bpp(HAL_PIXEL_FORMAT_RGBA_1010102) == 4);
  assert(gralloc_gbm_get_bpp(HAL_PIXEL_FORMAT_RGBA_FP16) == 8);
  assert(gralloc_gbm_get_bpp(0x7fffffff) == 0);
  // Unknown formats (and formats with bpp but no GBM mapping) must not allocate.
  assert(!gralloc_gbm_bo_create(&dev, 32, 32, 0x7fffffff, 0, &stride));
  assert(errno == EINVAL && handle_calls == 0 && bo_calls == 0);
  assert(!gralloc_gbm_bo_create(&dev, 32, 32, HAL_PIXEL_FORMAT_YCbCr_422_SP, 0, &stride));
  assert(errno == EINVAL && handle_calls == 0 && bo_calls == 0);
  assert(!gralloc_gbm_bo_create(&dev, 32, 32, HAL_PIXEL_FORMAT_RGBA_8888, 0, nullptr));
  assert(errno == EINVAL && handle_calls == 0 && bo_calls == 0);
  auto handle=gralloc_gbm_bo_create(&dev, 32, 32, HAL_PIXEL_FORMAT_RGBA_1010102, 0, &stride);
  assert(handle && stride == 64 && gbm_bo_handle_map.size() == 1);
  gbm_bo_handle_map.erase(handle);
  delete handle;
  handle=gralloc_gbm_bo_create(&dev, 32, 32, HAL_PIXEL_FORMAT_RGBA_FP16, 0, &stride);
  assert(handle && stride == 32);
  gbm_bo_handle_map.erase(handle);
  delete handle;
  fail_bo=true;
  assert(!gralloc_gbm_bo_create(&dev, 32, 32, HAL_PIXEL_FORMAT_RGBA_8888, 0, &stride));
  assert(stride == 0 && errno == ENOSPC && deletes == 1 && gbm_bo_handle_map.empty());
}
"""
with tempfile.TemporaryDirectory() as d:
    f = Path(d) / "test.cpp"
    exe = Path(d) / "test"
    f.write_text("\n".join([harness, format_fn, bpp_fn, pipe_bind_fn, alloc_fn, tests]))
    subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=undefined", "-fno-sanitize-recover=undefined",
                    str(f), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
# Check that the HAL caller cannot report a valid handle on failure.
caller = (root / 'gralloc.cpp').read_text()
assert 'err = errno ? -errno : -ENOMEM;' in caller
print("PASS: 10-bit RGBA, FP16, unsupported formats, null stride, allocation failure/errno, force-linear flags")
