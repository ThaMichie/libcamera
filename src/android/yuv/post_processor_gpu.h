/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * Copyright (C) 2026, The LineageOS Project
 *
 * Post Processor scaling NV12 on the GPU, straight into the destination buffer
 */

#pragma once

#include <deque>
#include <memory>
#include <optional>
#include <sys/types.h>
#include <utility>

#include <libcamera/geometry.h>

#include "libcamera/internal/egl.h"

#include "post_processor_yuv.h"

class PostProcessorGpu : public PostProcessor
{
public:
	PostProcessorGpu();
	~PostProcessorGpu();

	static bool enabled();

	int configure(const libcamera::StreamConfiguration &incfg,
		      const libcamera::StreamConfiguration &outcfg) override;
	void process(Camera3RequestDescriptor::StreamBuffer *streamBuffer) override;
	bool cpuAccess() const override { return false; }
	void threadExit() override;

private:
	struct PlaneImages {
		std::unique_ptr<libcamera::eGLImage> luma;
		std::unique_ptr<libcamera::eGLImage> chroma;
	};

	int initGpu();
	int sourceImages(const libcamera::FrameBuffer &source, PlaneImages **images);
	int destinationImages(buffer_handle_t handle, PlaneImages **images);
	int draw(const PlaneImages &src, const PlaneImages &dst);
	void fallback(Camera3RequestDescriptor::StreamBuffer *streamBuffer);

	libcamera::Size sourceSize_;
	unsigned int sourceStride_ = 0;
	libcamera::Size destinationSize_;
	libcamera::PixelFormat destinationFormat_;
	/* Texture coordinates of the centred crop, as PostProcessorYuv crops */
	float crop_[4][2] = {};

	/* GPU state, created on the post-processing thread at the first frame */
	enum class GpuState { Unset, Ready, Failed };
	GpuState gpuState_ = GpuState::Unset;
	std::unique_ptr<libcamera::eGL> egl_;
	GLuint program_ = 0;
	GLint attrPos_ = -1;
	GLint attrTex_ = -1;
	GLint uniformSrc_ = -1;

	/* Imported planes, cached per dma-buf (the stream's buffers recur) */
	std::deque<std::pair<ino_t, PlaneImages>> sourceCache_;
	std::deque<std::pair<ino_t, PlaneImages>> destinationCache_;

	PostProcessorYuv cpu_;
};
