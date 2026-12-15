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
inline constexpr const char* kPropManualSensor = "persist.vendor.camera.blanc.manual_sensor";
inline constexpr int32_t kShadingMapCols = 17;
inline constexpr int32_t kShadingMapRows = 13;
inline constexpr size_t kShadingMapFloatCount =
    static_cast<size_t>(kShadingMapCols) * static_cast<size_t>(kShadingMapRows) * 4U;

inline constexpr int64_t kCam0MinManualExposureNs = 10000LL;        // 10 us
inline constexpr int64_t kCam1MinManualExposureNs = 100000LL;       // 100 us
inline constexpr int64_t kMaxVerifiedManualExposureNs = 200000000LL;  // 200 ms (AOSP cmd=110 verified)
inline constexpr int64_t kVerifiedMaxFrameDurationNs = 250000000LL;   // 250 ms
inline constexpr int32_t kMinManualIso = 50;
inline constexpr int32_t kCam0MaxManualIso = 3500;
inline constexpr int32_t kCam1MaxManualIso = 1166;

// Bounded per-frame tracking of request CONTROL_MODE / CONTROL_AE_MODE and 1-frame
// CaptureResult exposure/ISO alignment for manual-AE requests across all streams.
struct FrameManualSensorState {
  static constexpr size_t kCapacity = 64;

  struct ReqSlot {
    uint32_t frame_number = 0;
    bool is_manual_ae = false;
    bool valid = false;
  };

  uint8_t last_control_mode = ANDROID_CONTROL_MODE_AUTO;
  uint8_t last_ae_mode = ANDROID_CONTROL_AE_MODE_ON;
  bool was_manual_ae = false;
  std::array<ReqSlot, kCapacity> req_slots{};

  struct ResSlot {
    uint32_t frame_number = 0;
    int64_t raw_exp_ns = 0;
    int32_t raw_iso = 0;
    int64_t aligned_exp_ns = 0;
    int32_t aligned_iso = 0;
    bool aligned_changed = false;
    bool valid = false;
  };
  std::array<ResSlot, kCapacity> res_slots{};

  // Reset all request and result tracking state at session / stream-config boundaries.
  void Reset();

  // Clear only result-side 1-frame alignment history (e.g. after HAL flush()).
  void ResetResultHistory();

  // Latch AE mode across delta packets, strip/reset AE defaults in Auto, clamp in Manual.
  bool SanitizeRequestBytes(int camera_id,
                            const uint8_t* ptr,
                            size_t len,
                            bool record_frame,
                            uint32_t frame_number,
                            std::vector<uint8_t>* out_rewritten);

  // Return true if request for frame_number latched manual AE (CONTROL_MODE or AE_MODE == OFF).
  bool IsManualAeForFrame(uint32_t frame_number) const;

  // Delay manual-AE CaptureResult exposure/ISO by 1 frame to match physical sensor latch timing.
  bool AlignResultExposure(uint32_t frame_number,
                           bool req_manual_ae,
                           bool res_manual_ae,
                           int64_t raw_exp_ns,
                           int32_t raw_iso,
                           int64_t* out_exp_ns,
                           int32_t* out_iso);
};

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

// Sanitize constructDefaultRequestSettings templates (strip 10ms/ISO50 from non-MANUAL).
bool SanitizeDefaultTemplateBytes(int camera_id,
                                  int32_t template_type,
                                  const uint8_t* ptr,
                                  size_t len,
                                  std::vector<uint8_t>* out_rewritten);

// Extract SENSOR_EXPOSURE_TIME, SENSOR_SENSITIVITY, and manual AE flags from a CaptureResult.
bool InspectResultExposureAndAe(const uint8_t* ptr,
                                size_t len,
                                int64_t* out_exp_ns,
                                int32_t* out_iso,
                                bool* out_res_manual_ae);

// Sanitize static CameraCharacteristics and optionally unlock Camera 1 RAW16 & MANUAL_SENSOR.
bool SanitizeCharacteristicsBytes(int camera_id,
                                  bool front_raw_enabled,
                                  const uint8_t* ptr,
                                  size_t len,
                                  std::vector<uint8_t>* out_rewritten,
                                  bool manual_sensor_enabled = false);

// Sanitize per-frame CaptureResult metadata (lens arrays, NoiseProfile, WB/CCM, LSC map, exp/ISO).
bool SanitizeCaptureResultBytes(int camera_id,
                                bool has_raw16,
                                bool front_raw_enabled,
                                bool req_manual_color,
                                const uint8_t* ptr,
                                size_t len,
                                std::vector<uint8_t>* out_rewritten,
                                int64_t override_exposure_ns = 0,
                                int32_t override_iso = 0);

}  // namespace blanc::camera

#endif  // HUAWEI_BLANC_CAMERA_RAW_METADATA_H_
