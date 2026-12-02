# SPDX-License-Identifier: CC0-1.0

platform = get_option('android_platform')
if platform == 'generic'
    android_hal_sources += files(['generic_camera_buffer.cpp',
                                  'generic_frame_buffer_allocator.cpp'])
    android_deps += [libdl]

    libhardware = dependency('libhardware', required : false)
    if libhardware.found()
        android_deps += [libhardware]
    else
        android_hal_sources += files(['libhardware_stub.c'])
    endif
elif platform == 'android'
    # Gralloc mapper (libui) for Android's buffers, dma-buf heaps for the
    # internal ones; every stream is post-processed from an internal buffer.
    android_hal_sources += files(['android_camera_buffer.cpp',
                                  'dmabuf_frame_buffer_allocator.cpp'])
    android_deps += [dependency('libui')]
    android_cpp_args += ['-DLIBCAMERA_ANDROID_COPY_STREAMS']
elif platform == 'cros'
    android_hal_sources += files(['cros_camera_buffer.cpp',
                                  'cros_frame_buffer_allocator.cpp'])
    android_deps += [dependency('libcros_camera')]
endif
