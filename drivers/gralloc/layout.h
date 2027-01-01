#pragma once
#include "gpu_protocol.h"
#include <cstddef>
#include <cstdint>

// RanchuのComposerはMapperを介さずcros_gralloc_handleを読む。
// native_handle_tと先頭の1 fdはBinderが運び、その直後からを整数列にする。
struct __attribute__((packed)) Layout {
  int32_t unused_fds[4];
  uint32_t strides[4], offsets[4], sizes[4];
  uint32_t id;
  int32_t width, height;
  uint32_t fourcc, tiling;
  uint64_t modifier, use_flags;
  uint32_t magic, pixel_stride;
  int32_t format;
  uint64_t usage;
  uint32_t planes;
  uint64_t reserved_size, total_size;

  static constexpr int Words = 35;
  static constexpr int32_t Rgba8888 = 1, Rgbx8888 = 2;
  static constexpr uint32_t Magic = 0xabcddcba;

  uint32_t drm_format() const
  {
    constexpr uint32_t Abgr8888 = 0x34324241, Xbgr8888 = 0x34324258;
    return format == Rgbx8888 ? Xbgr8888 : Abgr8888;
  }

  void set_plane()
  {
    planes = 1;
    magic = Magic;
    fourcc = drm_format();
    pixel_stride = width;
    strides[0] = width * 4;
    total_size = sizes[0] = bytes();
  }

  bool valid_plane() const
  {
    return valid() && magic == Magic && planes == 1 && fourcc == drm_format() &&
           !tiling && !modifier && !offsets[0] && !reserved_size &&
           pixel_stride == uint32_t(width) && strides[0] == pixel_stride * 4 &&
           sizes[0] == bytes() && total_size == bytes();
  }

  bool gpu() const { return usage & 0x1b00; }
  bool valid() const
  {
    if (width <= 0 || unsigned(width) > Gpu_ipc::Max_dimension ||
        height <= 0 || unsigned(height) > Gpu_ipc::Max_dimension)
      return false;
    if (format != Rgba8888 && format != Rgbx8888)
      return false;
    if (gpu()) {
      // ranchu はプレビューと JPEG 変換用の中間画像を CAMERA_OUTPUT で確保する。
      constexpr uint64_t Camera_output = 0x20000;
      uint64_t allowed = 0x1b00;
      if (usage & Camera_output) allowed |= Camera_output | 0x3;
      return bytes() <= Gpu_ipc::Max_image_bytes && !(usage & ~allowed);
    }
    return usage && !(usage & ~uint64_t(0x33));
  }
  size_t bytes() const { return size_t(width) * height * 4; }
};
static_assert(sizeof(Layout) == Layout::Words * 4);
static_assert(offsetof(Layout, strides) == 16 && offsetof(Layout, width) == 68);
