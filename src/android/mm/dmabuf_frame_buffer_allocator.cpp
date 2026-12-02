/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * Allocate the HAL's internal frame buffers from a dma-buf heap
 *
 * Internal buffers are only written by libcamera and read by the HAL's
 * post-processors, never handed to Android, so they need no gralloc handle.
 * Allocating them as plain dma-bufs avoids depending on a gralloc0 module,
 * which current Android platforms don't provide.
 */

#include <memory>
#include <vector>

#include <libcamera/base/log.h>
#include <libcamera/base/shared_fd.h>

#include "libcamera/internal/dma_buf_allocator.h"
#include "libcamera/internal/formats.h"
#include "libcamera/internal/framebuffer.h"

#include <hardware/camera3.h>

#include "../camera_capabilities.h"
#include "../camera_device.h"
#include "../frame_buffer_allocator.h"
#include "../hal_framebuffer.h"

using namespace libcamera;

LOG_DECLARE_CATEGORY(HAL)

class PlatformFrameBufferAllocator::Private : public Extensible::Private
{
	LIBCAMERA_DECLARE_PUBLIC(PlatformFrameBufferAllocator)

public:
	Private(CameraDevice *const cameraDevice)
		: cameraDevice_(cameraDevice),
		  /*
		   * Not the CMA heap: CPU-only buffers don't need contiguous
		   * memory, and CMA areas are small.
		   */
		  allocator_(DmaBufAllocator::DmaBufAllocatorFlag::SystemHeap |
			     DmaBufAllocator::DmaBufAllocatorFlag::UDmaBuf)
	{
		if (!allocator_.isValid())
			LOG(HAL, Error) << "No dma-buf allocator available";
	}

	std::unique_ptr<HALFrameBuffer>
	allocate(int halPixelFormat, const libcamera::Size &size, uint32_t usage,
		 unsigned int stride);

private:
	const CameraDevice *const cameraDevice_;
	DmaBufAllocator allocator_;
};

std::unique_ptr<HALFrameBuffer>
PlatformFrameBufferAllocator::Private::allocate(int halPixelFormat,
						const libcamera::Size &size,
						[[maybe_unused]] uint32_t usage,
						unsigned int stride)
{
	if (!allocator_.isValid())
		return nullptr;

	const PixelFormat pixelFormat =
		cameraDevice_->capabilities()->toPixelFormat(halPixelFormat);
	const PixelFormatInfo &info = PixelFormatInfo::info(pixelFormat);
	if (!info.isValid()) {
		LOG(HAL, Error) << "Unsupported format " << utils::hex(halPixelFormat);
		return nullptr;
	}

	/*
	 * Planes stored contiguously with the line length of the libcamera
	 * stream (8-byte aligned lines without one), the layout libcamera
	 * writes and the post-processors read.
	 */
	std::vector<unsigned int> planeSizes;
	size_t frameSize = 0;
	for (unsigned int i = 0; i < info.numPlanes(); i++) {
		/* Semi-planar formats have one line length for both planes */
		unsigned int planeSize = stride ? info.planeSize(size.height, i, stride)
						: info.planeSize(size, i, 8);
		planeSizes.push_back(planeSize);
		frameSize += planeSize;
	}

	UniqueFD fd = allocator_.alloc("libcamera-hal", frameSize);
	if (!fd.isValid()) {
		LOG(HAL, Error) << "Failed to allocate " << frameSize << " bytes";
		return nullptr;
	}

	SharedFD sharedFd(std::move(fd));
	std::vector<FrameBuffer::Plane> planes(info.numPlanes());
	size_t offset = 0;
	for (auto [i, plane] : utils::enumerate(planes)) {
		plane.fd = sharedFd;
		plane.offset = offset;
		plane.length = planeSizes[i];
		offset += plane.length;
	}

	return std::make_unique<HALFrameBuffer>(planes, nullptr);
}

PUBLIC_FRAME_BUFFER_ALLOCATOR_IMPLEMENTATION
