/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * Copyright (C) 2021, Google Inc.
 *
 * Camera HAL configuration file manager
 */

#pragma once

#include <map>
#include <string>
#include <utility>
#include <vector>

#include <libcamera/base/class.h>

#include <libcamera/geometry.h>

struct CameraConfigData {
	int facing = -1;
	int rotation = -1;
	/* Highest frame rate per output size: (smallest size it applies to, fps) */
	std::vector<std::pair<libcamera::Size, unsigned int>> frameRateLimits;
	/* Position of the camera in the configuration file, from 0 */
	int index = -1;
};

class CameraHalConfig final : public libcamera::Extensible
{
	LIBCAMERA_DECLARE_PRIVATE()

public:
	CameraHalConfig();

	bool exists() const { return exists_; }
	bool isValid() const { return valid_; }

	const CameraConfigData *cameraConfigData(const std::string &cameraId) const;

private:
	bool exists_;
	bool valid_;
	std::map<std::string, CameraConfigData> cameras_;

	int parseConfigurationFile();
};
