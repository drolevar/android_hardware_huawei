//
// SPDX-FileCopyrightText: 2026 The LineageOS Project
// SPDX-License-Identifier: Apache-2.0
//

#ifndef HUAWEI_BLANC_CAMERA_RAW_METADATA_H_
#define HUAWEI_BLANC_CAMERA_RAW_METADATA_H_

#include <system/camera_metadata.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace blanc::camera {

inline constexpr const char* kPropFrontRaw = "persist.vendor.camera.blanc.front_raw";
inline constexpr int32_t kShadingMapCols = 17;
inline constexpr int32_t kShadingMapRows = 13;
inline constexpr size_t kShadingMapFloatCount =
    static_cast<size_t>(kShadingMapCols) * static_cast<size_t>(kShadingMapRows) * 4U;

// Bounded per-frame tracking of request CONTROL_AWB_MODE and COLOR_CORRECTION_MODE
// across HIDL delta settings packets (including RAW16 / video streams).
struct FrameColorControlRing {
  static constexpr size_t kCapacity = 64;

  struct Slot {
    uint32_t frame_number = 0;
    uint8_t awb_mode = ANDROID_CONTROL_AWB_MODE_AUTO;
    uint8_t cc_mode = ANDROID_COLOR_CORRECTION_MODE_FAST;
    bool valid = false;
  };

  uint8_t last_awb_mode = ANDROID_CONTROL_AWB_MODE_AUTO;
  uint8_t last_cc_mode = ANDROID_COLOR_CORRECTION_MODE_FAST;
  std::array<Slot, kCapacity> slots{};

  // Reset latched and per-frame manual control state on session boundary.
  void Reset();

  // Latch AWB/CCM mode from non-empty settings and optionally record for frame_number.
  void UpdateFromMetadataBytes(const uint8_t* ptr,
                               size_t len,
                               bool record_frame,
                               uint32_t frame_number);

  // Return true if request for frame_number disables auto AWB or selects TRANSFORM_MATRIX.
  bool IsManualForFrame(uint32_t frame_number) const;
};

// Compute BGGR-ordered [B, Gb, Gr, R] NoiseProfile (S_i, O_i) pairs for camera_id (0 or 1).
bool ComputeSensorNoiseProfile(int camera_id,
                               int32_t iso,
                               double out_bggr_profile[8]);

// Compute [R, G_even, G_odd, B] WB gains and row-normalized linear-sRGB CCM (den=10000).
bool ComputeWbGainsAndCcm(const camera_metadata_rational_t neutral[3],
                          float out_rggb_gains[4],
                          camera_metadata_rational_t out_ccm[9]);

// Compute analytic corner shading gain factor vs ISO for unshaded RAW16 captures.
float ComputeLscCornerGain(int camera_id, int32_t iso);

// Fill a 17x13x4 (884 floats) shading map: radial r^2 if has_raw16, else flat 1.0f.
void BuildRadialShadingMap(int camera_id,
                           int32_t iso,
                           bool has_raw16,
                           float out_map[kShadingMapFloatCount]);

// Sanitize static CameraCharacteristics and optionally unlock Camera 1 RAW16 capability.
bool SanitizeCharacteristicsBytes(int camera_id,
                                  bool front_raw_enabled,
                                  const uint8_t* ptr,
                                  size_t len,
                                  std::vector<uint8_t>* out_rewritten);

// Sanitize per-frame CaptureResult metadata (lens arrays, NoiseProfile, WB/CCM, LSC map).
bool SanitizeCaptureResultBytes(int camera_id,
                                bool has_raw16,
                                bool front_raw_enabled,
                                bool req_manual_color,
                                const uint8_t* ptr,
                                size_t len,
                                std::vector<uint8_t>* out_rewritten);

}  // namespace blanc::camera

#endif  // HUAWEI_BLANC_CAMERA_RAW_METADATA_H_
