/*
 * Copyright (C) 2010-2011 Chia-I Wu <olvaffe@gmail.com>
 * Copyright (C) 2010-2011 LunarG Inc.
 * Copyright (C) 2016 Linaro, Ltd., Rob Herring <robh@kernel.org>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included
 * in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */

#define LOG_TAG "GRALLOC-GBM"

#include <log/log.h>
#include <cutils/atomic.h>
#include <cutils/properties.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <assert.h>

#include <hardware/gralloc.h>
#include <system/graphics.h>

#include <gbm.h>

#include "gralloc_gbm_priv.h"
#include <android/gralloc_handle.h>

#include <atomic>
#include <unordered_map>

#define MAX(a, b) (((a) > (b)) ? (a) : (b))

#define unlikely(x) __builtin_expect(!!(x), 0)

static std::unordered_map<buffer_handle_t, struct gbm_bo *> gbm_bo_handle_map;

struct bo_data_t {
	void *map_data;
	int lock_count;
	int locked_for;
};

void gralloc_gbm_destroy_user_data(struct gbm_bo *bo, void *data)
{
	struct bo_data_t *bo_data = (struct bo_data_t *)data;
	delete bo_data;

	(void)bo;
}

static struct bo_data_t *gbm_bo_data(struct gbm_bo *bo) {
	return (struct bo_data_t *)gbm_bo_get_user_data(bo);
}


static uint32_t get_gbm_format(int format)
{
	uint32_t fmt;

	switch (format) {
	case HAL_PIXEL_FORMAT_RGBA_8888:
		fmt = GBM_FORMAT_ABGR8888;
		break;
	case HAL_PIXEL_FORMAT_RGBX_8888:
		fmt = GBM_FORMAT_XBGR8888;
		break;
	case HAL_PIXEL_FORMAT_RGB_888:
		fmt = GBM_FORMAT_RGB888;
		break;
	case HAL_PIXEL_FORMAT_RGB_565:
		fmt = GBM_FORMAT_RGB565;
		break;
	case HAL_PIXEL_FORMAT_BGRA_8888:
		fmt = GBM_FORMAT_ARGB8888;
		break;
	case HAL_PIXEL_FORMAT_YV12:
		/* YV12 is planar, but must be a single buffer so ask for GR88 */
		fmt = GBM_FORMAT_GR88;
		break;
	case HAL_PIXEL_FORMAT_RGBA_FP16:
		fmt = GBM_FORMAT_ABGR16161616F;
		break;
	case HAL_PIXEL_FORMAT_RGBA_1010102:
		fmt = GBM_FORMAT_ABGR2101010;
		break;
	case HAL_PIXEL_FORMAT_YCbCr_422_SP:
	case HAL_PIXEL_FORMAT_YCrCb_420_SP:
	default:
		fmt = 0;
		break;
	}

	return fmt;
}

static int gralloc_gbm_get_bpp(int format)
{
	int bpp;

	switch (format) {
	case HAL_PIXEL_FORMAT_RGBA_FP16:
		bpp = 8;
		break;
	case HAL_PIXEL_FORMAT_RGBA_8888:
	case HAL_PIXEL_FORMAT_RGBX_8888:
	case HAL_PIXEL_FORMAT_BGRA_8888:
	case HAL_PIXEL_FORMAT_RGBA_1010102:
		bpp = 4;
		break;
	case HAL_PIXEL_FORMAT_RGB_888:
		bpp = 3;
		break;
	case HAL_PIXEL_FORMAT_RGB_565:
	case HAL_PIXEL_FORMAT_YCbCr_422_I:
		bpp = 2;
		break;
	/* planar; only Y is considered */
	case HAL_PIXEL_FORMAT_YV12:
	case HAL_PIXEL_FORMAT_YCbCr_422_SP:
	case HAL_PIXEL_FORMAT_YCrCb_420_SP:
		bpp = 1;
		break;
	default:
		bpp = 0;
		break;
	}

	return bpp;
}

/* Diagnostic-only sampling. Include opaque/flexible video formats as well
 * as YV12 and legacy YUV. No buffer contents or process pointers are logged.
 */
static bool trace_video_format(uint32_t format)
{
	switch (format) {
	case HAL_PIXEL_FORMAT_YV12:
	case HAL_PIXEL_FORMAT_YCrCb_420_SP:
	case HAL_PIXEL_FORMAT_YCbCr_422_SP:
	case HAL_PIXEL_FORMAT_YCbCr_422_I:
	case 0x22: /* IMPLEMENTATION_DEFINED */
	case 0x23: /* YCbCr_420_888 */
	case 0x36: /* YCBCR_P010 */
		return true;
	default:
		return false;
	}
}

static bool trace_sample(uint32_t format, std::atomic<unsigned> &video,
			 std::atomic<unsigned> &other)
{
	if (trace_video_format(format)) {
		const unsigned n = video.fetch_add(1, std::memory_order_relaxed);
		return n < 96 || n % 256 == 0;
	}
	return other.fetch_add(1, std::memory_order_relaxed) < 16;
}

static unsigned int get_pipe_bind(int usage)
{
	unsigned int bind = 0;

	if (usage & (GRALLOC_USAGE_SW_READ_OFTEN | GRALLOC_USAGE_SW_WRITE_OFTEN))
		bind |= GBM_BO_USE_LINEAR;
	if (usage & GRALLOC_USAGE_CURSOR)
		;//bind |= GBM_BO_USE_CURSOR;
	if (usage & (GRALLOC_USAGE_HW_RENDER | GRALLOC_USAGE_HW_TEXTURE))
		bind |= GBM_BO_USE_RENDERING;
	if (usage & GRALLOC_USAGE_HW_FB)
		bind |= GBM_BO_USE_SCANOUT;
	if (usage & GRALLOC_USAGE_HW_COMPOSER)
		bind |= GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING;

	return bind;
}

static struct gbm_bo *gbm_import(struct gbm_device *gbm,
		buffer_handle_t _handle)
{
	struct gbm_bo *bo;
	struct gralloc_handle_t *handle = gralloc_handle(_handle);
	#ifdef GBM_BO_IMPORT_FD_MODIFIER
	struct gbm_import_fd_modifier_data data;
	#else
	struct gbm_import_fd_data data;
	#endif

	int format = get_gbm_format(handle->format);
	if (handle->prime_fd < 0)
		return NULL;

	memset(&data, 0, sizeof(data));
	data.width = handle->width;
	data.height = handle->height;
	data.format = format;
	/* Adjust the width and height for a GBM GR88 buffer */
	if (handle->format == HAL_PIXEL_FORMAT_YV12) {
		data.width /= 2;
		data.height += handle->height / 2;
	}

	#ifdef GBM_BO_IMPORT_FD_MODIFIER
	data.num_fds = 1;
	data.fds[0] = handle->prime_fd;
	data.strides[0] = handle->stride;
	data.modifier = handle->modifier;
	bo = gbm_bo_import(gbm, GBM_BO_IMPORT_FD_MODIFIER, &data, 0);
	#else
	data.fd = handle->prime_fd;
	data.stride = handle->stride;
	bo = gbm_bo_import(gbm, GBM_BO_IMPORT_FD, &data, 0);
	#endif

	/* The GBM handle ABI has one dma-buf fd; inspect real imports, not
	 * an assumed video format or an invented modifier.
	 */
	const int saved_errno = errno;
	static std::atomic<unsigned> video_imports{0}, other_imports{0};
	if (trace_sample(handle->format, video_imports, other_imports) || !bo) {
		#ifdef GBM_BO_IMPORT_FD_MODIFIER
		ALOGI("YUVTRACE IMPORT fmt=0x%x fourcc=0x%x size=%ux%u bo=%ux%u usage=0x%x stride=%u fds=%d modifier=0x%016llx ok=%d errno=%d",
		      handle->format, static_cast<unsigned>(format), handle->width, handle->height,
		      data.width, data.height, handle->usage, handle->stride,
		      _handle->numFds, static_cast<unsigned long long>(handle->modifier),
		      bo != NULL, bo ? 0 : saved_errno);
		#else
		ALOGI("YUVTRACE IMPORT fmt=0x%x fourcc=0x%x size=%ux%u bo=%ux%u usage=0x%x stride=%u fds=%d modifier=unavailable ok=%d errno=%d",
		      handle->format, static_cast<unsigned>(format), handle->width, handle->height,
		      data.width, data.height, handle->usage, handle->stride,
		      _handle->numFds, bo != NULL, bo ? 0 : saved_errno);
		#endif
	}
	errno = saved_errno;
	return bo;
}

static struct gbm_bo *gbm_alloc(struct gbm_device *gbm,
		buffer_handle_t _handle)
{
	struct gbm_bo *bo;
	struct gralloc_handle_t *handle = gralloc_handle(_handle);
	int format = get_gbm_format(handle->format);
	int usage = get_pipe_bind(handle->usage);
	int width, height;

	width = handle->width;
	height = handle->height;
	if (usage & GBM_BO_USE_CURSOR) {
		if (handle->width < 64)
			width = 64;
		if (handle->height < 64)
			height = 64;
	}

	/*
	 * For YV12, we request GR88, so halve the width since we're getting
	 * 16bpp. Then increase the height by 1.5 for the U and V planes.
	 */
	if (handle->format == HAL_PIXEL_FORMAT_YV12) {
		width /= 2;
		height += handle->height / 2;
	}

	ALOGV("create BO, size=%dx%d, fmt=%d, usage=%x",
	      handle->width, handle->height, handle->format, usage);
	bo = gbm_bo_create(gbm, width, height, format, usage);
	if (!bo) {
		ALOGE("failed to create BO, size=%dx%d, fmt=%d, usage=%x",
		      handle->width, handle->height, handle->format, usage);
		return NULL;
	}

	handle->prime_fd = gbm_bo_get_fd(bo);
	handle->stride = gbm_bo_get_stride(bo);
	#ifdef GBM_BO_IMPORT_FD_MODIFIER
	handle->modifier = gbm_bo_get_modifier(bo);
	#endif

	const int saved_errno = errno;
	static std::atomic<unsigned> video_allocs{0}, other_allocs{0};
	if (trace_sample(handle->format, video_allocs, other_allocs)) {
		#ifdef GBM_BO_IMPORT_FD_MODIFIER
		ALOGI("YUVTRACE ALLOC fmt=0x%x fourcc=0x%x size=%ux%u bo=%dx%d usage=0x%x flags=0x%x stride=%u modifier=0x%016llx",
		      handle->format, static_cast<unsigned>(format), handle->width, handle->height,
		      width, height, handle->usage, static_cast<unsigned>(usage), handle->stride,
		      static_cast<unsigned long long>(handle->modifier));
		#else
		ALOGI("YUVTRACE ALLOC fmt=0x%x fourcc=0x%x size=%ux%u bo=%dx%d usage=0x%x flags=0x%x stride=%u modifier=unavailable",
		      handle->format, static_cast<unsigned>(format), handle->width, handle->height,
		      width, height, handle->usage, static_cast<unsigned>(usage), handle->stride);
		#endif
	}
	errno = saved_errno;
	return bo;
}

void gbm_free(buffer_handle_t handle)
{
	struct gbm_bo *bo = gralloc_gbm_bo_from_handle(handle);

	if (!bo)
		return;

	gbm_bo_handle_map.erase(handle);
	gbm_bo_destroy(bo);
}

/*
 * Return the bo of a registered handle.
 */
struct gbm_bo *gralloc_gbm_bo_from_handle(buffer_handle_t handle)
{
	return gbm_bo_handle_map[handle];
}

static int gbm_map(buffer_handle_t handle, int enable_write, void **addr)
{
	int err = 0;
	int flags = GBM_BO_TRANSFER_READ;
	struct gbm_bo *bo = gralloc_gbm_bo_from_handle(handle);
	struct bo_data_t *bo_data = gbm_bo_data(bo);
	uint32_t stride;

	if (bo_data->map_data)
		return -EINVAL;

	if (enable_write)
		flags |= GBM_BO_TRANSFER_WRITE;

	*addr = gbm_bo_map(bo, 0, 0, gbm_bo_get_width(bo), gbm_bo_get_height(bo),
	                   flags, &stride, &bo_data->map_data);
	ALOGV("mapped bo %p at %p", bo, *addr);
	if (*addr == NULL) {
		const int saved_errno = errno;
		const struct gralloc_handle_t *hnd = gralloc_handle(handle);
		ALOGE("YUVTRACE MAP_FAIL fmt=0x%x size=%ux%u stride=%u errno=%d",
		      hnd->format, hnd->width, hnd->height, hnd->stride, saved_errno);
		errno = saved_errno;
		return -ENOMEM;
	}

	const int saved_errno = errno;
	const struct gralloc_handle_t *hnd = gralloc_handle(handle);
	static std::atomic<unsigned> video_maps{0}, other_maps{0};
	if (trace_sample(hnd->format, video_maps, other_maps))
		ALOGI("YUVTRACE MAP fmt=0x%x size=%ux%u handle_stride=%u bo_stride=%u map_stride=%u write=%d",
		      hnd->format, hnd->width, hnd->height, hnd->stride,
		      gbm_bo_get_stride(bo), stride, enable_write);
	errno = saved_errno;

	assert(stride == gbm_bo_get_stride(bo));

	return err;
}

static void gbm_unmap(struct gbm_bo *bo)
{
	struct bo_data_t *bo_data = gbm_bo_data(bo);

	gbm_bo_unmap(bo, bo_data->map_data);
	bo_data->map_data = NULL;
}

void gbm_dev_destroy(struct gbm_device *gbm)
{
	int fd = gbm_device_get_fd(gbm);

	gbm_device_destroy(gbm);
	close(fd);
}

struct gbm_device *gbm_dev_create(void)
{
	struct gbm_device *gbm;
	char path[PROPERTY_VALUE_MAX];
	int fd;

	property_get("gralloc.gbm.device", path, "/dev/dri/renderD128");
	fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		ALOGE("failed to open %s", path);
		return NULL;
	}

	gbm = gbm_create_device(fd);
	if (!gbm) {
		ALOGE("failed to create gbm device");
		close(fd);
	}

	return gbm;
}

/*
 * Register a buffer handle.
 */
int gralloc_gbm_handle_register(buffer_handle_t _handle, struct gbm_device *gbm)
{
	struct gbm_bo *bo;

	if (!_handle)
		return -EINVAL;

	if (gbm_bo_handle_map.count(_handle))
		return -EINVAL;

	bo = gbm_import(gbm, _handle);
	if (!bo)
		return -EINVAL;

	gbm_bo_handle_map.emplace(_handle, bo);

	return 0;
}

/*
 * Unregister a buffer handle.  It is no-op for handles created locally.
 */
int gralloc_gbm_handle_unregister(buffer_handle_t handle)
{
	gbm_free(handle);

	return 0;
}

/*
 * Create a bo.
 */
buffer_handle_t gralloc_gbm_bo_create(struct gbm_device *gbm,
		int width, int height, int format, int usage, int *stride)
{
	struct gbm_bo *bo;
	native_handle_t *handle;
	const int bpp = gralloc_gbm_get_bpp(format);

	/* Reject layouts we cannot describe before allocating or dividing.
	 * In particular, never guess a stride for an unknown pixel format.
	 */
	if (bpp <= 0 || !get_gbm_format(format) || !stride) {
		ALOGE("YUVTRACE REJECT fmt=0x%x size=%dx%d usage=0x%x bpp=%d stride_arg=%d",
		      static_cast<unsigned>(format), width, height, static_cast<unsigned>(usage), bpp, stride != NULL);
		ALOGE("redroid-amd: unsupported buffer format %d or invalid stride", format);
		errno = EINVAL;
		return NULL;
	}
	*stride = 0;

	handle = gralloc_handle_create(width, height, format, usage);
	if (!handle)
		return NULL;

	bo = gbm_alloc(gbm, handle);
	if (!bo) {
		const int alloc_errno = errno ? errno : ENOMEM;
		native_handle_delete(handle);
		errno = alloc_errno;
		return NULL;
	}

	gbm_bo_handle_map.emplace(handle, bo);

	/* in pixels */
	*stride = gralloc_handle(handle)->stride / bpp;

	return handle;
}

/*
 * Lock a bo.  XXX thread-safety?
 */
int gralloc_gbm_bo_lock(buffer_handle_t handle,
		int usage, int /*x*/, int /*y*/, int /*w*/, int /*h*/,
		void **addr)
{
	struct gralloc_handle_t *gbm_handle = gralloc_handle(handle);
	struct gbm_bo *bo = gralloc_gbm_bo_from_handle(handle);
	struct bo_data_t *bo_data;

	if (!bo)
		return -EINVAL;

	if ((gbm_handle->usage & usage) != (uint32_t)usage) {
		/* make FB special for testing software renderer with */

		if (!(gbm_handle->usage & GRALLOC_USAGE_SW_READ_OFTEN) &&
				!(gbm_handle->usage & GRALLOC_USAGE_HW_FB) &&
				!(gbm_handle->usage & GRALLOC_USAGE_HW_TEXTURE)) {
			ALOGE("bo.usage:x%X/usage:x%X is not GRALLOC_USAGE_HW_FB or GRALLOC_USAGE_HW_TEXTURE",
				gbm_handle->usage, usage);
			return -EINVAL;
		}
	}

	bo_data = gbm_bo_data(bo);
	if (!bo_data) {
		bo_data = new struct bo_data_t();
		gbm_bo_set_user_data(bo, bo_data, gralloc_gbm_destroy_user_data);
	}

	ALOGV("lock bo %p, cnt=%d, usage=%x", bo, bo_data->lock_count, usage);

	/* allow multiple locks with compatible usages */
	if (bo_data->lock_count && (bo_data->locked_for & usage) != usage)
		return -EINVAL;

	usage |= bo_data->locked_for;

	if (usage & (GRALLOC_USAGE_SW_WRITE_MASK |
		     GRALLOC_USAGE_SW_READ_MASK)) {
		/* the driver is supposed to wait for the bo */
		int write = !!(usage & GRALLOC_USAGE_SW_WRITE_MASK);
		int err = gbm_map(handle, write, addr);
		if (err)
			return err;
	}
	else {
		/* kernel handles the synchronization here */
	}

	bo_data->lock_count++;
	bo_data->locked_for |= usage;

	return 0;
}

/*
 * Unlock a bo.
 */
int gralloc_gbm_bo_unlock(buffer_handle_t handle)
{
	struct gbm_bo *bo = gralloc_gbm_bo_from_handle(handle);
	struct bo_data_t *bo_data;
	if (!bo)
		return -EINVAL;

	bo_data = gbm_bo_data(bo);

	int mapped = bo_data->locked_for &
		(GRALLOC_USAGE_SW_WRITE_MASK | GRALLOC_USAGE_SW_READ_MASK);

	if (!bo_data->lock_count)
		return 0;

	if (mapped)
		gbm_unmap(bo);

	bo_data->lock_count--;
	if (!bo_data->lock_count)
		bo_data->locked_for = 0;

	return 0;
}

#define GRALLOC_ALIGN(value, base) (((value) + ((base)-1)) & ~((base)-1))

int gralloc_gbm_bo_lock_ycbcr(buffer_handle_t handle,
		int usage, int x, int y, int w, int h,
		struct android_ycbcr *ycbcr)
{
	struct gralloc_handle_t *hnd = gralloc_handle(handle);
	int ystride, cstride;
	void *addr = 0;
	int err;

	ALOGV("handle %p, hnd %p, usage 0x%x", handle, hnd, usage);

	err = gralloc_gbm_bo_lock(handle, usage, x, y, w, h, &addr);
	if (err) {
		const int saved_errno = errno;
		ALOGE("YUVTRACE LOCK_YCBCR_FAIL fmt=0x%x size=%ux%u stride=%u ret=%d",
		      hnd->format, hnd->width, hnd->height, hnd->stride, err);
		errno = saved_errno;
		return err;
	}

	memset(ycbcr->reserved, 0, sizeof(ycbcr->reserved));

	switch (hnd->format) {
	case HAL_PIXEL_FORMAT_YCrCb_420_SP:
		ystride = cstride = GRALLOC_ALIGN(hnd->width, 16);
		ycbcr->y = addr;
		ycbcr->cr = (unsigned char *)addr + ystride * hnd->height;
		ycbcr->cb = (unsigned char *)addr + ystride * hnd->height + 1;
		ycbcr->ystride = ystride;
		ycbcr->cstride = cstride;
		ycbcr->chroma_step = 2;
		break;
	case HAL_PIXEL_FORMAT_YV12:
		ystride = hnd->width;
		cstride = GRALLOC_ALIGN(ystride / 2, 16);
		ycbcr->y = addr;
		ycbcr->cr = (unsigned char *)addr + ystride * hnd->height;
		ycbcr->cb = (unsigned char *)addr + ystride * hnd->height + cstride * hnd->height / 2;
		ycbcr->ystride = ystride;
		ycbcr->cstride = cstride;
		ycbcr->chroma_step = 1;
		break;
	default:
		ALOGE("Can not lock buffer, invalid format: 0x%x", hnd->format);
		return -EINVAL;
	}

	/* Diagnostic only: compare the existing advertised plane layout with
	 * the real allocation pitch. Deliberately do NOT change the offsets.
	 */
	const int saved_errno = errno;
	static std::atomic<unsigned> video_locks{0}, other_locks{0};
	if (trace_sample(hnd->format, video_locks, other_locks)) {
		const uint64_t reported_cr = uint64_t(ycbcr->ystride) * hnd->height;
		const uint64_t reported_cb = hnd->format == HAL_PIXEL_FORMAT_YV12 ?
			reported_cr + uint64_t(ycbcr->cstride) * hnd->height / 2 :
			reported_cr + 1;
		ALOGI("YUVTRACE LOCK_YCBCR fmt=0x%x size=%ux%u handle_stride=%u ystride=%zu cstride=%zu chroma_step=%zu cr_offset=%llu cb_offset=%llu",
		      hnd->format, hnd->width, hnd->height, hnd->stride,
		      ycbcr->ystride, ycbcr->cstride, ycbcr->chroma_step,
		      static_cast<unsigned long long>(reported_cr),
		      static_cast<unsigned long long>(reported_cb));
		if (hnd->format == HAL_PIXEL_FORMAT_YV12 && hnd->stride != ycbcr->ystride) {
			const uint64_t actual_y = hnd->stride;
			const uint64_t expected_c = (actual_y / 2 + 15) & ~uint64_t(15);
			ALOGW("YUVTRACE YV12_PITCH_MISMATCH logical_width=%u actual_y_stride=%u reported_y_stride=%zu expected_c_stride=%llu expected_cr_offset=%llu expected_cb_offset=%llu",
			      hnd->width, hnd->stride, ycbcr->ystride,
			      static_cast<unsigned long long>(expected_c),
			      static_cast<unsigned long long>(actual_y * hnd->height),
			      static_cast<unsigned long long>(actual_y * hnd->height + expected_c * hnd->height / 2));
		}
	}
	errno = saved_errno;
	return 0;
}
