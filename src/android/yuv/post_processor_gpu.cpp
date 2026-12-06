/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * Copyright (C) 2026, The LineageOS Project
 *
 * Post Processor scaling NV12 on the GPU, straight into the destination buffer
 *
 * PostProcessorYuv locks the destination buffer for CPU writes and scales the
 * source frame into it with libyuv: at 8 MP every frame costs a 12 MB read and
 * a write through the CPU. This post-processor imports the source frame and the
 * destination gralloc buffer as dma-buf textures, one R8 image for the luma
 * plane and one GR88 image for the interleaved chroma plane, and scales each
 * plane with one draw using linear filtering. The CPU touches no pixels.
 *
 * The crop is the one PostProcessorYuv applies: the centred part of the source
 * with the destination's aspect ratio. Buffers it can't import (no plane layout
 * from the mapper, a non-linear modifier, another chroma order) and any GPU
 * failure fall back to PostProcessorYuv for that frame.
 *
 * GL state belongs to the post-processing thread: it is created at the first
 * frame on that thread and released in threadExit(), also on that thread.
 */

#include "post_processor_gpu.h"

#include <algorithm>
#include <cstring>
#include <span>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <vector>

#include <libcamera/base/log.h>

#include <libcamera/formats.h>

#include <GLES3/gl32.h>

#include <cutils/properties.h>
#include <aidl/android/hardware/graphics/common/PlaneLayoutComponentType.h>
#include <ui/GraphicBufferMapper.h>

#include "libcamera/internal/dma_buf_allocator.h"

#include "../camera_buffer.h"

using namespace libcamera;

LOG_DECLARE_CATEGORY(YUV)

namespace {

/* Imported buffers per stream: enough for the camera3 queue depth */
constexpr unsigned int kCacheSize = 8;

const char kVertexShader[] =
	"attribute vec2 pos;\n"
	"attribute vec2 tex;\n"
	"varying vec2 uv;\n"
	"void main(void)\n"
	"{\n"
	"	uv = tex;\n"
	"	gl_Position = vec4(pos, 0.0, 1.0);\n"
	"}\n";

/* One plane, R8 (luma) or GR88 (chroma): the texture's channels as they are */
const char kFragmentShader[] =
	"precision highp float;\n"
	"uniform sampler2D src;\n"
	"varying vec2 uv;\n"
	"void main(void)\n"
	"{\n"
	"	gl_FragColor = texture2D(src, uv);\n"
	"}\n";

std::span<const unsigned char> shaderSpan(const char *source)
{
	return { reinterpret_cast<const unsigned char *>(source), strlen(source) };
}

/* The dma-buf's inode identifies a buffer across fd numbers and handles */
ino_t bufferInode(int fd)
{
	struct stat st;
	return fstat(fd, &st) == 0 ? st.st_ino : 0;
}

} /* namespace */

PostProcessorGpu::PostProcessorGpu()
{
	/* The CPU scaler's completions are this post-processor's */
	cpu_.processComplete.connect(this, [this](Camera3RequestDescriptor::StreamBuffer *buffer,
						  PostProcessor::Status status) {
		processComplete.emit(buffer, status);
	});
}

PostProcessorGpu::~PostProcessorGpu()
{
	/*
	 * threadExit() released the GL state on its thread. If the thread
	 * never ran a frame there is none; otherwise the caches are empty and
	 * the context reset, which ~eGL() asserts.
	 */
}

/*
 * The GPU path is the default; vendor.camera.gpu_postprocess=false selects the
 * CPU scaler (for comparisons, read when a stream is configured).
 */
bool PostProcessorGpu::enabled()
{
	return property_get_bool("vendor.camera.gpu_postprocess", true);
}

int PostProcessorGpu::configure(const StreamConfiguration &inCfg,
				const StreamConfiguration &outCfg)
{
	int ret = cpu_.configure(inCfg, outCfg);
	if (ret)
		return ret;

	if (outCfg.pixelFormat != formats::NV12 && outCfg.pixelFormat != formats::NV21) {
		LOG(YUV, Error) << "Unsupported output format " << outCfg.pixelFormat;
		return -EINVAL;
	}

	sourceSize_ = inCfg.size;
	sourceStride_ = inCfg.stride;
	destinationSize_ = outCfg.size;
	destinationFormat_ = outCfg.pixelFormat;

	/* The centred crop of PostProcessorYuv, as texture coordinates */
	const double srcW = sourceSize_.width, srcH = sourceSize_.height;
	const double dstW = destinationSize_.width, dstH = destinationSize_.height;
	double w = srcW, h = srcH;
	if (srcW * dstH > srcH * dstW)
		w = srcH * dstW / dstH;
	else
		h = srcW * dstH / dstW;
	const float u0 = (srcW - w) / 2 / srcW, u1 = 1.0f - u0;
	const float v0 = (srcH - h) / 2 / srcH, v1 = 1.0f - v0;
	const float crop[4][2] = { { u0, v0 }, { u0, v1 }, { u1, v1 }, { u1, v0 } };
	std::copy(&crop[0][0], &crop[0][0] + 8, &crop_[0][0]);

	return 0;
}

int PostProcessorGpu::initGpu()
{
	EGLDisplay display = eGL::probeDisplay();
	if (display == EGL_NO_DISPLAY)
		return -ENODEV;

	egl_ = std::make_unique<eGL>(display);
	if (egl_->initEGLContext()) {
		egl_.reset();
		return -ENODEV;
	}

	const std::vector<std::string> env = { "#version 100\n" };
	GLuint vs = 0, fs = 0;
	if (egl_->compileVertexShader(vs, shaderSpan(kVertexShader), env) ||
	    egl_->compileFragmentShader(fs, shaderSpan(kFragmentShader), env) ||
	    egl_->linkProgram(program_, vs, fs)) {
		LOG(YUV, Error) << "GPU scaler shaders failed";
		if (vs)
			glDeleteShader(vs);
		if (fs)
			glDeleteShader(fs);
		threadExit();
		return -ENODEV;
	}
	glDeleteShader(vs);
	glDeleteShader(fs);

	attrPos_ = glGetAttribLocation(program_, "pos");
	attrTex_ = glGetAttribLocation(program_, "tex");
	uniformSrc_ = glGetUniformLocation(program_, "src");

	return 0;
}

void PostProcessorGpu::threadExit()
{
	sourceCache_.clear();
	destinationCache_.clear();

	if (egl_) {
		if (program_)
			glDeleteProgram(program_);
		program_ = 0;
		egl_->resetEGLContext();
		egl_.reset();
	}

	gpuState_ = GpuState::Unset;
}

int PostProcessorGpu::sourceImages(const FrameBuffer &source, PlaneImages **images)
{
	const auto planes = source.planes();
	if (planes.size() != 2)
		return -EINVAL;

	const int fd = planes[0].fd.get();
	const ino_t ino = bufferInode(fd);
	for (auto &[key, entry] : sourceCache_) {
		if (key == ino) {
			*images = &entry;
			return 0;
		}
	}

	PlaneImages entry;
	entry.luma = std::make_unique<eGLImage>(GL_RED, sourceSize_.width, sourceSize_.height,
						sourceStride_, GL_TEXTURE0, 0);
	entry.luma->offset_ = planes[0].offset;
	entry.chroma = std::make_unique<eGLImage>(GL_RG, sourceSize_.width / 2,
						  sourceSize_.height / 2, sourceStride_,
						  GL_TEXTURE0, 0);
	entry.chroma->offset_ = planes[1].offset;

	if (egl_->createInputDMABufTexture2D(*entry.luma, fd) ||
	    egl_->createInputDMABufTexture2D(*entry.chroma, planes[1].fd.get()))
		return -ENODEV;

	/* Scaling: sample with linear filtering (the import sets nearest) */
	for (eGLImage *img : { entry.luma.get(), entry.chroma.get() }) {
		egl_->activateBindTexture(*img);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	}

	if (sourceCache_.size() >= kCacheSize)
		sourceCache_.pop_front();
	sourceCache_.emplace_back(ino, std::move(entry));
	*images = &sourceCache_.back().second;

	return 0;
}

int PostProcessorGpu::destinationImages(buffer_handle_t handle, PlaneImages **images)
{
	if (!handle || handle->numFds < 1)
		return -EINVAL;

	const int fd = handle->data[0];
	const ino_t ino = bufferInode(fd);
	for (auto &[key, entry] : destinationCache_) {
		if (key == ino) {
			*images = &entry;
			return 0;
		}
	}

	android::GraphicBufferMapper &mapper = android::GraphicBufferMapper::get();

	/* Pitch-linear only: the import below describes no modifier */
	uint64_t modifier = 0;
	if (mapper.getPixelFormatModifier(handle, &modifier) != android::OK ||
	    modifier != 0 /* DRM_FORMAT_MOD_LINEAR */)
		return -ENOTSUP;

	std::vector<android::ui::PlaneLayout> layouts;
	if (mapper.getPlaneLayouts(handle, &layouts) != android::OK || layouts.size() != 2)
		return -ENOTSUP;

	/* The chroma plane interleaved, in the stream format's order */
	const android::ui::PlaneLayout &uv = layouts[1];
	if (uv.components.size() != 2 || uv.sampleIncrementInBits != 16)
		return -ENOTSUP;
	using ::aidl::android::hardware::graphics::common::PlaneLayoutComponentType;
	const bool cbFirst = uv.components[0].type.value ==
			     static_cast<int64_t>(PlaneLayoutComponentType::CB);
	if (cbFirst != (destinationFormat_ == formats::NV12))
		return -ENOTSUP;

	/* Each plane's own fd when the handle carries one per plane */
	const int uvFd = handle->numFds >= 2 ? handle->data[1] : fd;

	PlaneImages entry;
	entry.luma = std::make_unique<eGLImage>(GL_RED, destinationSize_.width,
						destinationSize_.height,
						layouts[0].strideInBytes, GL_TEXTURE1, 1);
	entry.luma->offset_ = layouts[0].offsetInBytes;
	entry.chroma = std::make_unique<eGLImage>(GL_RG, destinationSize_.width / 2,
						  destinationSize_.height / 2,
						  uv.strideInBytes, GL_TEXTURE1, 1);
	entry.chroma->offset_ = uv.offsetInBytes;

	if (egl_->createOutputDMABufTexture2D(*entry.luma, fd) ||
	    egl_->createOutputDMABufTexture2D(*entry.chroma, uvFd))
		return -ENODEV;

	if (destinationCache_.size() >= kCacheSize)
		destinationCache_.pop_front();
	destinationCache_.emplace_back(ino, std::move(entry));
	*images = &destinationCache_.back().second;

	return 0;
}

int PostProcessorGpu::draw(const PlaneImages &src, const PlaneImages &dst)
{
	static const GLfloat positions[4][2] = {
		{ -1.0f, -1.0f }, { -1.0f, +1.0f }, { +1.0f, +1.0f }, { +1.0f, -1.0f },
	};

	glUseProgram(program_);
	glEnableVertexAttribArray(attrPos_);
	glVertexAttribPointer(attrPos_, 2, GL_FLOAT, GL_FALSE, 0, positions);
	glEnableVertexAttribArray(attrTex_);
	glVertexAttribPointer(attrTex_, 2, GL_FLOAT, GL_FALSE, 0, crop_);

	const std::pair<eGLImage *, eGLImage *> passes[] = {
		{ src.luma.get(), dst.luma.get() },
		{ src.chroma.get(), dst.chroma.get() },
	};
	for (const auto &[in, out] : passes) {
		egl_->attachTextureToFBO(*out);
		glViewport(0, 0, out->width_, out->height_);
		egl_->activateBindTexture(*in);
		glUniform1i(uniformSrc_, in->texture_unit_uniform_id_);
		glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
	}

	/* \todo Return a native fence as the release fence instead */
	egl_->syncOutput();

	GLenum err = glGetError();
	if (err != GL_NO_ERROR) {
		LOG(YUV, Error) << "GPU scaling failed: " << err;
		return -EIO;
	}

	return 0;
}

void PostProcessorGpu::fallback(Camera3RequestDescriptor::StreamBuffer *streamBuffer)
{
	/* The CPU scaler writes through a mapping of the destination */
	if (!streamBuffer->dstBuffer) {
		streamBuffer->dstBuffer = std::make_unique<CameraBuffer>(
			*streamBuffer->camera3Buffer, destinationFormat_, destinationSize_,
			PROT_READ | PROT_WRITE);
		if (!streamBuffer->dstBuffer->isValid()) {
			processComplete.emit(streamBuffer, PostProcessor::Status::Error);
			return;
		}
	}

	/* The CPU reads the source: sync it as the worker does for CPU processors */
	std::vector<DmaSyncer> syncers;
	std::vector<int> fds;
	for (const FrameBuffer::Plane &plane : streamBuffer->srcBuffer->planes()) {
		if (std::find(fds.begin(), fds.end(), plane.fd.get()) != fds.end())
			continue;
		fds.push_back(plane.fd.get());
		syncers.emplace_back(plane.fd, DmaSyncer::SyncType::Read);
	}

	cpu_.process(streamBuffer);
}

void PostProcessorGpu::process(Camera3RequestDescriptor::StreamBuffer *streamBuffer)
{
	if (gpuState_ == GpuState::Unset) {
		gpuState_ = initGpu() ? GpuState::Failed : GpuState::Ready;
		if (gpuState_ == GpuState::Failed)
			LOG(YUV, Warning) << "GPU scaling unavailable, scaling on the CPU";
	}

	if (gpuState_ != GpuState::Ready) {
		fallback(streamBuffer);
		return;
	}

	PlaneImages *src = nullptr;
	PlaneImages *dst = nullptr;
	int ret = sourceImages(*streamBuffer->srcBuffer, &src);
	if (!ret)
		ret = destinationImages(*streamBuffer->camera3Buffer, &dst);
	if (!ret)
		ret = draw(*src, *dst);

	if (ret) {
		LOG(YUV, Debug) << "GPU scaling not possible for this buffer (" << ret
				<< "), scaling on the CPU";
		fallback(streamBuffer);
		return;
	}

	processComplete.emit(streamBuffer, PostProcessor::Status::Success);
}
