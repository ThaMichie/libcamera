/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * Copyright (C) 2020, Google Inc.
 *
 * JPEG Post Processor
 */

#include "post_processor_jpeg.h"

#include <algorithm>
#include <chrono>

#include <libyuv/scale.h>

#include "../camera_device.h"
#include "../camera_metadata.h"
#include "../camera_request.h"
#if defined(OS_CHROMEOS)
#include "encoder_jea.h"
#else /* !defined(OS_CHROMEOS) */
#include "encoder_libjpeg.h"
#endif
#include "exif.h"

#include <libcamera/base/log.h>

#include <libcamera/formats.h>

#include "libcamera/internal/formats.h"
#include "libcamera/internal/mapped_framebuffer.h"

using namespace libcamera;
using namespace std::chrono_literals;

LOG_DEFINE_CATEGORY(JPEG)

PostProcessorJpeg::PostProcessorJpeg(CameraDevice *const device)
	: cameraDevice_(device)
{
}

int PostProcessorJpeg::configure(const StreamConfiguration &inCfg,
				 const StreamConfiguration &outCfg)
{
	if (outCfg.pixelFormat != formats::MJPEG) {
		LOG(JPEG, Error) << "Output stream pixel format is not JPEG";
		return -EINVAL;
	}

	streamSize_ = outCfg.size;

	thumbnailer_.configure(inCfg.size, inCfg.pixelFormat, inCfg.stride);

	/*
	 * A source stream larger than the JPEG stream (one libcamera stream
	 * serving every Android stream) is scaled down first, cropped centred
	 * to the JPEG's aspect ratio as the YUV streams are.
	 */
	scale_ = inCfg.size != outCfg.size;
	if (scale_) {
		if (inCfg.pixelFormat != formats::NV12 ||
		    !outCfg.size.width || !outCfg.size.height ||
		    outCfg.size.width > inCfg.size.width ||
		    outCfg.size.height > inCfg.size.height) {
			LOG(JPEG, Error) << "Can't encode a " << outCfg.size
					 << " JPEG from " << inCfg.toString();
			return -EINVAL;
		}

		Size crop = inCfg.size;
		const uint64_t srcW = inCfg.size.width, srcH = inCfg.size.height;
		const uint64_t dstW = outCfg.size.width, dstH = outCfg.size.height;
		if (srcW * dstH > srcH * dstW)
			crop.width = std::min<uint64_t>(srcW, srcH * dstW / dstH) & ~1u;
		else
			crop.height = std::min<uint64_t>(srcH, srcW * dstH / dstW) & ~1u;
		sourceCrop_ = Rectangle(((inCfg.size.width - crop.width) / 2) & ~1u,
					((inCfg.size.height - crop.height) / 2) & ~1u,
					crop);
		sourceStride_ = inCfg.stride;

		StreamConfiguration scaledCfg;
		scaledCfg.size = outCfg.size;
		scaledCfg.pixelFormat = formats::NV12;
		scaledCfg.stride = outCfg.size.width;
		scaled_.resize(PixelFormatInfo::info(formats::NV12)
				       .frameSize(outCfg.size, 1));

		LOG(JPEG, Debug) << "Scaling " << sourceCrop_ << " of "
				 << inCfg.size << " to " << outCfg.size;

		return scaledEncoder_.configure(scaledCfg);
	}

#if defined(OS_CHROMEOS)
	encoder_ = std::make_unique<EncoderJea>();
#else /* !defined(OS_CHROMEOS) */
	encoder_ = std::make_unique<EncoderLibJpeg>();
#endif

	return encoder_->configure(inCfg);
}

void PostProcessorJpeg::generateThumbnail(const FrameBuffer &source,
					  const Size &targetSize,
					  unsigned int quality,
					  std::vector<unsigned char> *thumbnail)
{
	/* Stores the raw scaled-down thumbnail bytes. */
	std::vector<unsigned char> rawThumbnail;

	thumbnailer_.createThumbnail(source, targetSize, &rawThumbnail);

	StreamConfiguration thCfg;
	thCfg.size = targetSize;
	thCfg.pixelFormat = thumbnailer_.pixelFormat();
	int ret = thumbnailEncoder_.configure(thCfg);

	if (!rawThumbnail.empty() && !ret) {
		/*
		 * \todo Avoid value-initialization of all elements of the
		 * vector.
		 */
		thumbnail->resize(rawThumbnail.size());

		/*
		 * Split planes manually as the encoder expects a vector of
		 * planes.
		 *
		 * \todo Pass a vector of planes directly to
		 * Thumbnailer::createThumbnailer above and remove the manual
		 * planes split from here.
		 */
		std::vector<std::span<uint8_t>> thumbnailPlanes;
		const PixelFormatInfo &formatNV12 = PixelFormatInfo::info(formats::NV12);
		size_t yPlaneSize = formatNV12.planeSize(targetSize, 0);
		size_t uvPlaneSize = formatNV12.planeSize(targetSize, 1);
		thumbnailPlanes.push_back({ rawThumbnail.data(), yPlaneSize });
		thumbnailPlanes.push_back({ rawThumbnail.data() + yPlaneSize, uvPlaneSize });

		int jpeg_size = thumbnailEncoder_.encode(thumbnailPlanes,
							 *thumbnail, {}, quality);
		thumbnail->resize(jpeg_size);

		LOG(JPEG, Debug)
			<< "Thumbnail compress returned "
			<< jpeg_size << " bytes";
	}
}

/*
 * Scale the source frame's crop into scaled_. Return 0 on success or a
 * negative error code.
 */
int PostProcessorJpeg::scaleSource(const FrameBuffer &source)
{
	const MappedFrameBuffer mapped(&source, MappedFrameBuffer::MapFlag::Read);
	if (!mapped.isValid() || mapped.planes().size() != 2) {
		LOG(JPEG, Error) << "Failed to map the source frame";
		return -EINVAL;
	}

	/* sourceCrop_ has even coordinates: chroma is subsampled by 2 */
	const uint8_t *srcY = mapped.planes()[0].data() +
			      sourceCrop_.y * sourceStride_ + sourceCrop_.x;
	const uint8_t *srcUV = mapped.planes()[1].data() +
			       sourceCrop_.y / 2 * sourceStride_ + sourceCrop_.x;
	uint8_t *dstY = scaled_.data();
	uint8_t *dstUV = dstY + streamSize_.width * streamSize_.height;

	int ret = libyuv::NV12Scale(srcY, sourceStride_, srcUV, sourceStride_,
				    sourceCrop_.width, sourceCrop_.height,
				    dstY, streamSize_.width, dstUV, streamSize_.width,
				    streamSize_.width, streamSize_.height,
				    libyuv::FilterMode::kFilterBilinear);
	if (ret) {
		LOG(JPEG, Error) << "Failed NV12 scaling: " << ret;
		return -EINVAL;
	}

	return 0;
}

void PostProcessorJpeg::process(Camera3RequestDescriptor::StreamBuffer *streamBuffer)
{
	ASSERT(encoder_ || scale_);

	const FrameBuffer &source = *streamBuffer->srcBuffer;
	CameraBuffer *destination = streamBuffer->dstBuffer.get();

	ASSERT(destination->numPlanes() == 1);

	const CameraMetadata &requestMetadata = streamBuffer->request->settings_;
	CameraMetadata *resultMetadata = streamBuffer->request->resultMetadata_.get();
	camera_metadata_ro_entry_t entry;
	int ret;

	/* Set EXIF metadata for various tags. */
	Exif exif;
	exif.setMake(cameraDevice_->maker());
	exif.setModel(cameraDevice_->model());

	ret = requestMetadata.getEntry(ANDROID_JPEG_ORIENTATION, &entry);

	const uint32_t jpegOrientation = ret ? *entry.data.i32 : 0;
	resultMetadata->addEntry(ANDROID_JPEG_ORIENTATION, jpegOrientation);
	exif.setOrientation(jpegOrientation);

	exif.setSize(streamSize_);
	/*
	 * We set the frame's EXIF timestamp as the time of encode.
	 * Since the precision we need for EXIF timestamp is only one
	 * second, it is good enough.
	 */
	exif.setTimestamp(std::time(nullptr), 0ms);

	ret = resultMetadata->getEntry(ANDROID_SENSOR_EXPOSURE_TIME, &entry);
	exif.setExposureTime(ret ? *entry.data.i64 : 0);
	ret = requestMetadata.getEntry(ANDROID_LENS_APERTURE, &entry);
	if (ret)
		exif.setAperture(*entry.data.f);

	ret = resultMetadata->getEntry(ANDROID_SENSOR_SENSITIVITY, &entry);
	exif.setISO(ret ? *entry.data.i32 : 100);

	exif.setFlash(Exif::Flash::FlashNotPresent);
	exif.setWhiteBalance(Exif::WhiteBalance::Auto);

	exif.setFocalLength(1.0);

	ret = requestMetadata.getEntry(ANDROID_JPEG_GPS_TIMESTAMP, &entry);
	if (ret) {
		exif.setGPSDateTimestamp(*entry.data.i64);
		resultMetadata->addEntry(ANDROID_JPEG_GPS_TIMESTAMP,
					 *entry.data.i64);
	}

	ret = requestMetadata.getEntry(ANDROID_JPEG_THUMBNAIL_SIZE, &entry);
	if (ret) {
		const int32_t *data = entry.data.i32;
		Size thumbnailSize = { static_cast<uint32_t>(data[0]),
				       static_cast<uint32_t>(data[1]) };

		ret = requestMetadata.getEntry(ANDROID_JPEG_THUMBNAIL_QUALITY, &entry);
		uint8_t quality = ret ? *entry.data.u8 : 95;
		resultMetadata->addEntry(ANDROID_JPEG_THUMBNAIL_QUALITY, quality);

		if (thumbnailSize != Size(0, 0)) {
			std::vector<unsigned char> thumbnail;
			generateThumbnail(source, thumbnailSize, quality, &thumbnail);
			if (!thumbnail.empty())
				exif.setThumbnail(std::move(thumbnail), Exif::Compression::JPEG);
		}

		resultMetadata->addEntry(ANDROID_JPEG_THUMBNAIL_SIZE, data, 2);
	}

	ret = requestMetadata.getEntry(ANDROID_JPEG_GPS_COORDINATES, &entry);
	if (ret) {
		exif.setGPSLocation(entry.data.d);
		resultMetadata->addEntry(ANDROID_JPEG_GPS_COORDINATES,
					 entry.data.d, 3);
	}

	ret = requestMetadata.getEntry(ANDROID_JPEG_GPS_PROCESSING_METHOD, &entry);
	if (ret) {
		std::string method(entry.data.u8, entry.data.u8 + entry.count);
		exif.setGPSMethod(method);
		resultMetadata->addEntry(ANDROID_JPEG_GPS_PROCESSING_METHOD,
					 entry.data.u8, entry.count);
	}

	if (exif.generate() != 0)
		LOG(JPEG, Error) << "Failed to generate valid EXIF data";

	ret = requestMetadata.getEntry(ANDROID_JPEG_QUALITY, &entry);
	const uint8_t quality = ret ? *entry.data.u8 : 95;
	resultMetadata->addEntry(ANDROID_JPEG_QUALITY, quality);

	int jpeg_size;
	if (scale_) {
		jpeg_size = scaleSource(source);
		if (jpeg_size == 0) {
			const unsigned int ySize = streamSize_.width * streamSize_.height;
			std::vector<std::span<uint8_t>> planes = {
				{ scaled_.data(), ySize },
				{ scaled_.data() + ySize, scaled_.size() - ySize },
			};
			jpeg_size = scaledEncoder_.encode(planes, destination->plane(0),
							  exif.data(), quality);
		}
	} else {
		jpeg_size = encoder_->encode(streamBuffer, exif.data(), quality);
	}
	if (jpeg_size < 0) {
		LOG(JPEG, Error) << "Failed to encode stream image";
		processComplete.emit(streamBuffer, PostProcessor::Status::Error);
		return;
	}

	/* Fill in the JPEG blob header. */
	uint8_t *resultPtr = destination->plane(0).data()
			   + destination->jpegBufferSize(cameraDevice_->maxJpegBufferSize())
			   - sizeof(struct camera3_jpeg_blob);
	auto *blob = reinterpret_cast<struct camera3_jpeg_blob *>(resultPtr);
	blob->jpeg_blob_id = CAMERA3_JPEG_BLOB_ID;
	blob->jpeg_size = jpeg_size;

	/* Update the JPEG result Metadata. */
	resultMetadata->addEntry(ANDROID_JPEG_SIZE, jpeg_size);
	processComplete.emit(streamBuffer, PostProcessor::Status::Success);
}
