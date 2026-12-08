/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * libcamera's config.h for the Soong build (lineage/external-libcamera of the
 * tegra-x1-lineage project), in place of the one meson generates. Bionic, 64-bit,
 * everything installed to /vendor.
 */

#pragma once

/* The software ISP on the GPU (Mesa's EGL/GLES on Android), CPU as fallback */
#define HAVE_DEBAYER_EGL 1
#define HAVE_FILE_SEALS 1
#define HAVE_LOCALE_T 1
#define HAVE_MEMFD_CREATE 1

/*
 * Not available or not wanted: HAVE_BACKTRACE (no execinfo.h in bionic),
 * HAVE_CLOSE_RANGE, HAVE_SECURE_GETENV (bionic has neither; libcamera falls
 * back), HAVE_LIBUDEV (sysfs enumeration instead), HAVE_CRYPTO and HAVE_IPA_PUBKEY (Soong can't sign IPA modules:
 * the installed ones are trusted instead, see below), HAVE_TRACING.
 */

#define IPA_CONFIG_DIR "/vendor/etc/libcamera/ipa"
#define IPA_MODULE_DIR "/vendor/lib64/libcamera/ipa"
#define IPA_PROXY_DIR "/vendor/libexec/libcamera"
#define LIBCAMERA_DATA_DIR "/vendor/etc/libcamera"
#define LIBCAMERA_SYSCONF_DIR "/vendor/etc/libcamera"

/* IPA modules in IPA_MODULE_DIR (read-only /vendor; no verified boot on the Pixel C, W2) run in-process */
#define LIBCAMERA_IPA_TRUST_INSTALLED_MODULES 1
