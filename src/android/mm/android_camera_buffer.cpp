/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * Camera buffer backend for Android, through the gralloc mapper
 *
 * The generic backend assumes a single dmabuf with tightly packed planes, which
 * doesn't hold for allocators that pad strides or align planes. This one asks
 * the platform's gralloc mapper (libui's GraphicBufferMapper) for the plane
 * layout by locking the buffer for CPU access. It is meant for buffers that the
 * HAL fills in software (post-processed streams), whose usage includes CPU
 * access.
 */

#include "../camera_buffer.h"

#include <algorithm>
#include <cmath> /* ui/Rect.h uses std::round without including it */
#include <sys/mman.h>
#include <vector>

#include <libcamera/base/log.h>

#include <libcamera/formats.h>

#include "libcamera/internal/formats.h"

#include <hardware/gralloc.h>
#include <system/graphics.h>
#include <ui/GraphicBufferMapper.h>
#include <ui/Rect.h>

using namespace libcamera;

LOG_DECLARE_CATEGORY(HAL)

class CameraBuffer::Private : public Extensible::Private
{
	LIBCAMERA_DECLARE_PUBLIC(CameraBuffer)

public:
	Private(CameraBuffer *cameraBuffer, buffer_handle_t camera3Buffer,
		PixelFormat pixelFormat, const Size &size, int flags);
	~Private();

	bool isValid() const { return locked_; }

	unsigned int numPlanes() const { return planes_.size(); }

	std::span<uint8_t> plane(unsigned int plane);

	unsigned int stride(unsigned int plane) const;
	unsigned int offset(unsigned int plane) const;
	unsigned int size(unsigned int plane) const;

	size_t jpegBufferSize(size_t maxJpegBufferSize) const;

private:
	struct Plane {
		uint8_t *data;
		unsigned int stride;
		unsigned int offset;
		unsigned int size;
	};

	buffer_handle_t handle_;
	bool locked_;
	std::vector<Plane> planes_;
};

CameraBuffer::Private::Private([[maybe_unused]] CameraBuffer *cameraBuffer,
			       buffer_handle_t camera3Buffer,
			       PixelFormat pixelFormat,
			       const Size &size, int flags)
	: handle_(camera3Buffer), locked_(false)
{
	android::GraphicBufferMapper &mapper = android::GraphicBufferMapper::get();

	uint32_t usage = 0;
	if (flags & PROT_READ)
		usage |= GRALLOC_USAGE_SW_READ_OFTEN;
	if (flags & PROT_WRITE)
		usage |= GRALLOC_USAGE_SW_WRITE_OFTEN;

	android::ui::PixelFormat format;
	android::status_t ret = mapper.getPixelFormatRequested(handle_, &format);
	if (ret != android::OK) {
		LOG(HAL, Error) << "Failed to get the buffer format: " << ret;
		return;
	}

	if (static_cast<int>(format) == HAL_PIXEL_FORMAT_BLOB) {
		/* A BLOB buffer is width bytes long and one line high. */
		uint64_t width = 0;
		ret = mapper.getWidth(handle_, &width);
		if (ret != android::OK || !width) {
			LOG(HAL, Error) << "Failed to get the BLOB size: " << ret;
			return;
		}

		void *address = nullptr;
		ret = mapper.lock(handle_, usage,
				  android::Rect(static_cast<int32_t>(width), 1),
				  &address);
		if (ret != android::OK || !address) {
			LOG(HAL, Error) << "Failed to lock the BLOB buffer: " << ret;
			return;
		}

		locked_ = true;
		planes_.push_back({ static_cast<uint8_t *>(address),
				    static_cast<unsigned int>(width), 0,
				    static_cast<unsigned int>(width) });
		return;
	}

	if (pixelFormat != formats::NV12 && pixelFormat != formats::NV21) {
		LOG(HAL, Error) << "Unsupported pixel format " << pixelFormat;
		return;
	}

	android_ycbcr ycbcr = {};
	ret = mapper.lockYCbCr(handle_, usage,
			       android::Rect(size.width, size.height), &ycbcr);
	if (ret != android::OK) {
		LOG(HAL, Error) << "Failed to lock the YUV buffer: " << ret;
		return;
	}
	locked_ = true;

	uint8_t *y = static_cast<uint8_t *>(ycbcr.y);
	uint8_t *cb = static_cast<uint8_t *>(ycbcr.cb);
	uint8_t *cr = static_cast<uint8_t *>(ycbcr.cr);

	/* Semi-planar only, in the requested chroma order. */
	const bool cbFirst = cb < cr;
	if (ycbcr.chroma_step != 2 ||
	    static_cast<size_t>(std::max(cb, cr) - std::min(cb, cr)) != 1 ||
	    cbFirst != (pixelFormat == formats::NV12)) {
		LOG(HAL, Error)
			<< "Buffer layout doesn't match " << pixelFormat
			<< " (chroma step " << ycbcr.chroma_step << ")";
		mapper.unlock(handle_);
		locked_ = false;
		return;
	}

	uint8_t *uv = std::min(cb, cr);
	const unsigned int yStride = ycbcr.ystride;
	const unsigned int uvStride = ycbcr.cstride;

	planes_.push_back({ y, yStride, 0,
			    yStride * (size.height - 1) + size.width });
	planes_.push_back({ uv, uvStride, static_cast<unsigned int>(uv - y),
			    uvStride * (size.height / 2 - 1) + size.width });
}

CameraBuffer::Private::~Private()
{
	if (locked_)
		android::GraphicBufferMapper::get().unlock(handle_);
}

std::span<uint8_t> CameraBuffer::Private::plane(unsigned int plane)
{
	if (plane >= planes_.size())
		return {};

	return { planes_[plane].data, planes_[plane].size };
}

unsigned int CameraBuffer::Private::stride(unsigned int plane) const
{
	if (plane >= planes_.size())
		return 0;

	return planes_[plane].stride;
}

unsigned int CameraBuffer::Private::offset(unsigned int plane) const
{
	if (plane >= planes_.size())
		return 0;

	return planes_[plane].offset;
}

unsigned int CameraBuffer::Private::size(unsigned int plane) const
{
	if (plane >= planes_.size())
		return 0;

	return planes_[plane].size;
}

size_t CameraBuffer::Private::jpegBufferSize(size_t maxJpegBufferSize) const
{
	if (planes_.empty())
		return 0;

	return std::min<size_t>(planes_[0].size, maxJpegBufferSize);
}

PUBLIC_CAMERA_BUFFER_IMPLEMENTATION
