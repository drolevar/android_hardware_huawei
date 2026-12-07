//
// SPDX-FileCopyrightText: 2026 The LineageOS Project
// SPDX-License-Identifier: Apache-2.0
//

#define LOG_TAG "BlancRawMetadata"

#include "blanc_raw_metadata.h"

#include <log/log.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace blanc::camera {
namespace {

constexpr int32_t kPixelFormatRaw16 = 0x20;
constexpr int32_t kFrontRawWidth = 3264;
constexpr int32_t kFrontRawHeight = 2448;
constexpr int64_t kFrontRawMinDurationNs = 33333333LL;

// Calibrated .225 D65 / StdA Camera-to-linear-sRGB CCMs (row sums = 1.0).
constexpr double kCcmD65[3][3] = {
    {1.6602, -0.5273, -0.1329},
    {-0.1818, 1.3283, -0.1465},
    {0.0078, -0.5171, 1.5093},
};

constexpr double kCcmStdA[3][3] = {
    {1.1321, -0.1753, 0.0432},
    {-0.3651, 1.4301, -0.0650},
    {0.0258, -1.0762, 2.0504},
};

// Empirical .225 DNG color/calibration/forward matrices for IMX386HYBIRD & IMX319.
constexpr camera_metadata_rational_t kColorTransform1[9] = {
    {547, 512}, {-153, 512}, {-73, 512},
    {-221, 512}, {347, 256}, {13, 256},
    {-13, 128}, {125, 512}, {75, 128},
};

constexpr camera_metadata_rational_t kColorTransform2[9] = {
    {2263, 1024}, {-341, 256}, {-145, 1024},
    {-97, 512}, {1257, 1024}, {-7, 128},
    {-3, 128}, {187, 1024}, {309, 512},
};

constexpr camera_metadata_rational_t kIdentityMatrix[9] = {
    {1, 1}, {0, 1}, {0, 1},
    {0, 1}, {1, 1}, {0, 1},
    {0, 1}, {0, 1}, {1, 1},
};

constexpr camera_metadata_rational_t kForwardMatrix1[9] = {
    {153, 256}, {233, 1024}, {139, 1024},
    {199, 1024}, {831, 1024}, {-3, 512},
    {15, 1024}, {-7, 32}, {1049, 1024},
};

constexpr camera_metadata_rational_t kForwardMatrix2[9] = {
    {441, 1024}, {317, 1024}, {113, 512},
    {29, 1024}, {227, 256}, {87, 1024},
    {9, 1024}, {-655, 1024}, {743, 512},
};

struct ValidatedMetadataView {
  const camera_metadata_t* meta = nullptr;
  camera_metadata_t* aligned_clone = nullptr;

  ~ValidatedMetadataView() {
    if (aligned_clone != nullptr) {
      free_camera_metadata(aligned_clone);
    }
  }

  bool Init(const uint8_t* ptr, size_t len) {
    if (ptr == nullptr || len == 0) {
      return false;
    }
    const auto* raw = reinterpret_cast<const camera_metadata_t*>(ptr);
    size_t sz = len;
    const int val = validate_camera_metadata_structure(raw, &sz);
    if (val == CAMERA_METADATA_VALIDATION_ERROR) {
      return false;
    }
    if (val == CAMERA_METADATA_VALIDATION_SHIFTED) {
      aligned_clone = clone_camera_metadata(raw);
      if (aligned_clone == nullptr) {
        return false;
      }
      meta = aligned_clone;
      return true;
    }
    meta = raw;
    return true;
  }
};

bool AllFloatsFinite(const camera_metadata_ro_entry_t& entry) {
  if (entry.type != TYPE_FLOAT) {
    return false;
  }
  for (size_t i = 0; i < entry.count; ++i) {
    if (!std::isfinite(entry.data.f[i])) {
      return false;
    }
  }
  return true;
}

bool HasInvalidIntrinsicCalibration(const camera_metadata_t* meta) {
  camera_metadata_ro_entry_t entry{};
  if (find_camera_metadata_ro_entry(meta, ANDROID_LENS_INTRINSIC_CALIBRATION, &entry) != 0) {
    return false;
  }
  return entry.count != 5 || !AllFloatsFinite(entry);
}

bool HasInvalidPoseRotation(const camera_metadata_t* meta) {
  camera_metadata_ro_entry_t entry{};
  if (find_camera_metadata_ro_entry(meta, ANDROID_LENS_POSE_ROTATION, &entry) != 0) {
    return false;
  }
  return entry.count != 4 || !AllFloatsFinite(entry);
}

bool NeedsDeleteLensEntry(camera_metadata_t* dst, uint32_t tag, bool should_delete) {
  if (!should_delete) {
    return true;
  }
  camera_metadata_entry_t existing{};
  if (find_camera_metadata_entry(dst, tag, &existing) == 0) {
    return delete_camera_metadata_entry(dst, existing.index) == 0;
  }
  return true;
}

// Delete-then-add avoids libcamera_metadata update failures when count/bytes grow.
bool UpsertEntry(camera_metadata_t* dst,
                 uint32_t tag,
                 const void* data,
                 size_t count) {
  camera_metadata_entry_t existing{};
  if (find_camera_metadata_entry(dst, tag, &existing) == 0) {
    if (delete_camera_metadata_entry(dst, existing.index) != 0) {
      return false;
    }
  }
  return add_camera_metadata_entry(dst, tag, data, count) == 0;
}

template <typename T>
bool ContainsValue(const T* data, size_t count, const T& target) {
  for (size_t i = 0; i < count; ++i) {
    if (data[i] == target) {
      return true;
    }
  }
  return false;
}

template <typename T>
bool AppendMissingIntList(camera_metadata_t* dst,
                          uint32_t tag,
                          uint8_t expected_type,
                          const T* existing_data,
                          size_t existing_count,
                          const std::vector<T>& required) {
  std::vector<T> merged;
  merged.reserve(existing_count + required.size());
  if (existing_data != nullptr && existing_count > 0) {
    merged.assign(existing_data, existing_data + existing_count);
  }
  bool changed = false;
  for (const T& item : required) {
    if (!ContainsValue(merged.data(), merged.size(), item)) {
      merged.push_back(item);
      changed = true;
    }
  }
  if (!changed) {
    return true;
  }
  (void)expected_type;
  return UpsertEntry(dst, tag, merged.data(), merged.size());
}

template <typename T>
bool HasTuple4(const T* data, size_t count, T a, T b, T c, T d_match, bool check_d) {
  for (size_t i = 0; i + 3 < count; i += 4) {
    if (data[i] == a && data[i + 1] == b && data[i + 2] == c &&
        (!check_d || data[i + 3] == d_match)) {
      return true;
    }
  }
  return false;
}

bool NeedsShadingMapSizeUpdate(const camera_metadata_t* meta) {
  camera_metadata_ro_entry_t entry{};
  if (find_camera_metadata_ro_entry(meta, ANDROID_LENS_INFO_SHADING_MAP_SIZE, &entry) != 0) {
    return true;
  }
  return entry.type != TYPE_INT32 || entry.count != 2 ||
         entry.data.i32[0] != kShadingMapCols ||
         entry.data.i32[1] != kShadingMapRows;
}

bool CompactMetadata(camera_metadata_t* dst, std::vector<uint8_t>* out_rewritten) {
  if (sort_camera_metadata(dst) != 0) {
    return false;
  }
  if (validate_camera_metadata_structure(dst, nullptr) == CAMERA_METADATA_VALIDATION_ERROR) {
    return false;
  }
  const size_t compact_sz = get_camera_metadata_compact_size(dst);
  out_rewritten->resize(compact_sz);
  if (copy_camera_metadata(out_rewritten->data(), compact_sz, dst) == nullptr) {
    out_rewritten->clear();
    return false;
  }
  return true;
}

}  // namespace

void FrameColorControlRing::Reset() {
  last_awb_mode = ANDROID_CONTROL_AWB_MODE_AUTO;
  last_cc_mode = ANDROID_COLOR_CORRECTION_MODE_FAST;
  for (auto& slot : slots) {
    slot = Slot{};
  }
}

void FrameColorControlRing::UpdateFromMetadataBytes(const uint8_t* ptr,
                                                    size_t len,
                                                    bool record_frame,
                                                    uint32_t frame_number) {
  if (ptr != nullptr && len > 0) {
    ValidatedMetadataView view;
    if (view.Init(ptr, len)) {
      camera_metadata_ro_entry_t entry{};
      if (find_camera_metadata_ro_entry(view.meta, ANDROID_CONTROL_AWB_MODE, &entry) == 0 &&
          entry.type == TYPE_BYTE && entry.count > 0) {
        last_awb_mode = entry.data.u8[0];
      }
      if (find_camera_metadata_ro_entry(view.meta, ANDROID_COLOR_CORRECTION_MODE, &entry) == 0 &&
          entry.type == TYPE_BYTE && entry.count > 0) {
        last_cc_mode = entry.data.u8[0];
      }
    }
  }
  if (record_frame) {
    Slot& slot = slots[frame_number & (kCapacity - 1)];
    slot.frame_number = frame_number;
    slot.awb_mode = last_awb_mode;
    slot.cc_mode = last_cc_mode;
    slot.valid = true;
  }
}

bool FrameColorControlRing::IsManualForFrame(uint32_t frame_number) const {
  const Slot& slot = slots[frame_number & (kCapacity - 1)];
  const uint8_t awb =
      (slot.valid && slot.frame_number == frame_number) ? slot.awb_mode : last_awb_mode;
  const uint8_t cc =
      (slot.valid && slot.frame_number == frame_number) ? slot.cc_mode : last_cc_mode;
  return awb == ANDROID_CONTROL_AWB_MODE_OFF ||
         cc == ANDROID_COLOR_CORRECTION_MODE_TRANSFORM_MATRIX;
}

bool ComputeSensorNoiseProfile(int camera_id,
                               int32_t iso,
                               double out_bggr_profile[8]) {
  if (out_bggr_profile == nullptr || iso <= 0 || (camera_id != 0 && camera_id != 1)) {
    return false;
  }

  // Channel order follows active CFA 2x2 mosaic: BGGR = [0:B, 1:Gb, 2:Gr, 3:R].
  double max_analog = 1600.0;
  double a = 0.0;
  double b = 0.0;
  double c_bggr[4] = {};
  double d_bggr[4] = {};

  if (camera_id == 0) {
    max_analog = 1600.0;
    a = 2.42215e-6;
    b = 1.58716e-5;
    c_bggr[0] = 2.239e-11;  // B
    c_bggr[1] = 2.426e-11;  // Gb
    c_bggr[2] = 2.309e-11;  // Gr
    c_bggr[3] = 2.252e-11;  // R
    d_bggr[0] = 2.610e-7;   // B
    d_bggr[1] = 3.334e-7;   // Gb
    d_bggr[2] = 2.523e-7;   // Gr
    d_bggr[3] = 2.547e-7;   // R
  } else {
    max_analog = 1166.0;
    a = 1.7418e-6;
    b = 3.4847e-4;
    for (int i = 0; i < 4; ++i) {
      c_bggr[i] = 1.66e-11;
      d_bggr[i] = 3.10e-7;
    }
  }

  const int32_t iso_eff = std::max<int32_t>(iso, 50);
  const double iso_a = std::min<double>(static_cast<double>(iso_eff), max_analog);
  const double d_gain = std::max<double>(1.0, static_cast<double>(iso_eff) / max_analog);

  for (int ch = 0; ch < 4; ++ch) {
    const double s_ch = d_gain * (a * iso_a + b);
    const double o_ch = (d_gain * d_gain) * (c_bggr[ch] * (iso_a * iso_a) + d_bggr[ch]);
    out_bggr_profile[ch * 2] = s_ch;
    out_bggr_profile[ch * 2 + 1] = o_ch;
  }
  return true;
}

bool ComputeWbGainsAndCcm(const camera_metadata_rational_t neutral[3],
                          float out_rggb_gains[4],
                          camera_metadata_rational_t out_ccm[9]) {
  if (neutral == nullptr || out_rggb_gains == nullptr || out_ccm == nullptr) {
    return false;
  }

  double n[3] = {};
  for (int i = 0; i < 3; ++i) {
    if (neutral[i].denominator == 0) {
      return false;
    }
    n[i] = static_cast<double>(neutral[i].numerator) /
           static_cast<double>(neutral[i].denominator);
    if (!std::isfinite(n[i]) || n[i] < 0.05 || n[i] > 10.0) {
      return false;
    }
  }

  const double gain_r = std::clamp(n[1] / n[0], 0.5, 8.0);
  const double gain_b = std::clamp(n[1] / n[2], 0.5, 8.0);
  out_rggb_gains[0] = static_cast<float>(gain_r);
  out_rggb_gains[1] = 1.0f;
  out_rggb_gains[2] = 1.0f;
  out_rggb_gains[3] = static_cast<float>(gain_b);

  const double rg = n[0] / n[1];
  const double alpha = std::clamp((rg - 0.556) / (0.806 - 0.556), 0.0, 1.0);
  constexpr int32_t kCcmDenom = 10000;

  for (int r = 0; r < 3; ++r) {
    double row[3] = {};
    double row_sum = 0.0;
    for (int c = 0; c < 3; ++c) {
      row[c] = (1.0 - alpha) * kCcmD65[r][c] + alpha * kCcmStdA[r][c];
      row_sum += row[c];
    }
    if (!std::isfinite(row_sum) || std::fabs(row_sum) <= 1e-6) {
      return false;
    }
    const double n0 = row[0] / row_sum;
    const double n1 = row[1] / row_sum;
    const int32_t q0 = static_cast<int32_t>(std::llround(n0 * kCcmDenom));
    const int32_t q1 = static_cast<int32_t>(std::llround(n1 * kCcmDenom));
    const int32_t q2 = kCcmDenom - q0 - q1;
    out_ccm[r * 3 + 0] = camera_metadata_rational_t{q0, kCcmDenom};
    out_ccm[r * 3 + 1] = camera_metadata_rational_t{q1, kCcmDenom};
    out_ccm[r * 3 + 2] = camera_metadata_rational_t{q2, kCcmDenom};
  }
  return true;
}

float ComputeLscCornerGain(int camera_id, int32_t iso) {
  const int32_t iso_eff = std::max<int32_t>(iso, 50);
  const float base_corner = (camera_id == 0) ? 1.80f : 3.10f;
  const float iso_min = (camera_id == 0) ? 1600.0f : 1166.0f;
  const float iso_max = (camera_id == 0) ? 3500.0f : 1600.0f;
  const float t = std::clamp((static_cast<float>(iso_eff) - iso_min) / (iso_max - iso_min),
                             0.0f, 1.0f);
  const float taper = 1.0f + (0.88f - 1.0f) * t;
  return base_corner * taper;
}

void BuildRadialShadingMap(int camera_id,
                           int32_t iso,
                           bool has_raw16,
                           float out_map[kShadingMapFloatCount]) {
  if (out_map == nullptr) {
    return;
  }
  if (!has_raw16) {
    std::fill_n(out_map, kShadingMapFloatCount, 1.0f);
    return;
  }
  const float corner_gain = ComputeLscCornerGain(camera_id, iso);
  for (int32_t y = 0; y < kShadingMapRows; ++y) {
    const int32_t dy = y - 6;
    for (int32_t x = 0; x < kShadingMapCols; ++x) {
      const int32_t dx = x - 8;
      const float r2 = static_cast<float>(dx * dx + dy * dy) / 100.0f;
      const float gain = 1.0f + (corner_gain - 1.0f) * r2;
      const size_t base =
          (static_cast<size_t>(y) * static_cast<size_t>(kShadingMapCols) +
           static_cast<size_t>(x)) *
          4U;
      out_map[base + 0] = gain;
      out_map[base + 1] = gain;
      out_map[base + 2] = gain;
      out_map[base + 3] = gain;
    }
  }
}

bool SanitizeCharacteristicsBytes(int camera_id,
                                  bool front_raw_enabled,
                                  const uint8_t* ptr,
                                  size_t len,
                                  std::vector<uint8_t>* out_rewritten) {
  if (out_rewritten == nullptr || (camera_id != 0 && camera_id != 1)) {
    return false;
  }
  ValidatedMetadataView view;
  if (!view.Init(ptr, len)) {
    return false;
  }
  const camera_metadata_t* meta = view.meta;
  const bool raw_contract_active = (camera_id == 0) || (camera_id == 1 && front_raw_enabled);

  const bool bad_intrinsic = HasInvalidIntrinsicCalibration(meta);
  const bool bad_pose = HasInvalidPoseRotation(meta);
  const bool need_shading_size = NeedsShadingMapSizeUpdate(meta);

  camera_metadata_ro_entry_t entry{};
  const bool need_cfa =
      raw_contract_active &&
      (find_camera_metadata_ro_entry(
           meta, ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT, &entry) != 0 ||
       entry.type != TYPE_BYTE || entry.count == 0);
  const bool need_black_level =
      raw_contract_active &&
      (find_camera_metadata_ro_entry(meta, ANDROID_SENSOR_BLACK_LEVEL_PATTERN, &entry) != 0 ||
       entry.type != TYPE_INT32 || entry.count != 4);
  const bool need_white_level =
      raw_contract_active &&
      (find_camera_metadata_ro_entry(meta, ANDROID_SENSOR_INFO_WHITE_LEVEL, &entry) != 0 ||
       entry.type != TYPE_INT32 || entry.count == 0 || entry.data.i32[0] <= 0);
  const bool need_lsc_applied =
      raw_contract_active &&
      (find_camera_metadata_ro_entry(
           meta, ANDROID_SENSOR_INFO_LENS_SHADING_APPLIED, &entry) != 0 ||
       entry.type != TYPE_BYTE || entry.count == 0);

  if (!bad_intrinsic && !bad_pose && !need_shading_size && !raw_contract_active) {
    return false;
  }

  // Allocate generous headroom for potential 3264x2448 stream/matrix/key appends.
  camera_metadata_t* dst = allocate_camera_metadata(
      get_camera_metadata_entry_count(meta) + 24,
      get_camera_metadata_data_count(meta) + 2048);
  if (dst == nullptr) {
    ALOGE("SanitizeCharacteristicsBytes: failed to allocate camera_metadata_t");
    return false;
  }

  if (append_camera_metadata(dst, meta) != 0) {
    free_camera_metadata(dst);
    return false;
  }

  bool ok = true;
  ok = ok && NeedsDeleteLensEntry(dst, ANDROID_LENS_INTRINSIC_CALIBRATION, bad_intrinsic);
  ok = ok && NeedsDeleteLensEntry(dst, ANDROID_LENS_POSE_ROTATION, bad_pose);

  if (ok && need_shading_size) {
    const int32_t size_val[2] = {kShadingMapCols, kShadingMapRows};
    ok = UpsertEntry(dst, ANDROID_LENS_INFO_SHADING_MAP_SIZE, size_val, 2);
  }

  if (ok && raw_contract_active) {
    if (need_cfa) {
      const uint8_t bggr = ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_BGGR;
      ok = UpsertEntry(dst, ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT, &bggr, 1);
    }
    if (ok && need_black_level) {
      const int32_t bl[4] = {64, 64, 64, 64};
      ok = UpsertEntry(dst, ANDROID_SENSOR_BLACK_LEVEL_PATTERN, bl, 4);
    }
    if (ok && need_white_level) {
      const int32_t wl = 1023;
      ok = UpsertEntry(dst, ANDROID_SENSOR_INFO_WHITE_LEVEL, &wl, 1);
    }
    if (ok && need_lsc_applied) {
      const uint8_t lsc_applied = ANDROID_SENSOR_INFO_LENS_SHADING_APPLIED_FALSE;
      ok = UpsertEntry(dst, ANDROID_SENSOR_INFO_LENS_SHADING_APPLIED, &lsc_applied, 1);
    }

    if (ok && find_camera_metadata_ro_entry(
                  dst, ANDROID_SENSOR_REFERENCE_ILLUMINANT1, &entry) != 0) {
      const uint8_t d65 = ANDROID_SENSOR_REFERENCE_ILLUMINANT1_D65;
      ok = UpsertEntry(dst, ANDROID_SENSOR_REFERENCE_ILLUMINANT1, &d65, 1);
    }
    if (ok && find_camera_metadata_ro_entry(
                  dst, ANDROID_SENSOR_REFERENCE_ILLUMINANT2, &entry) != 0) {
      const uint8_t std_a = ANDROID_SENSOR_REFERENCE_ILLUMINANT1_STANDARD_A;
      ok = UpsertEntry(dst, ANDROID_SENSOR_REFERENCE_ILLUMINANT2, &std_a, 1);
    }
    if (ok && find_camera_metadata_ro_entry(dst, ANDROID_SENSOR_COLOR_TRANSFORM1, &entry) != 0) {
      ok = UpsertEntry(dst, ANDROID_SENSOR_COLOR_TRANSFORM1, kColorTransform1, 9);
    }
    if (ok && find_camera_metadata_ro_entry(dst, ANDROID_SENSOR_COLOR_TRANSFORM2, &entry) != 0) {
      ok = UpsertEntry(dst, ANDROID_SENSOR_COLOR_TRANSFORM2, kColorTransform2, 9);
    }
    if (ok &&
        find_camera_metadata_ro_entry(dst, ANDROID_SENSOR_CALIBRATION_TRANSFORM1, &entry) != 0) {
      ok = UpsertEntry(dst, ANDROID_SENSOR_CALIBRATION_TRANSFORM1, kIdentityMatrix, 9);
    }
    if (ok &&
        find_camera_metadata_ro_entry(dst, ANDROID_SENSOR_CALIBRATION_TRANSFORM2, &entry) != 0) {
      ok = UpsertEntry(dst, ANDROID_SENSOR_CALIBRATION_TRANSFORM2, kIdentityMatrix, 9);
    }
    if (ok && find_camera_metadata_ro_entry(dst, ANDROID_SENSOR_FORWARD_MATRIX1, &entry) != 0) {
      ok = UpsertEntry(dst, ANDROID_SENSOR_FORWARD_MATRIX1, kForwardMatrix1, 9);
    }
    if (ok && find_camera_metadata_ro_entry(dst, ANDROID_SENSOR_FORWARD_MATRIX2, &entry) != 0) {
      ok = UpsertEntry(dst, ANDROID_SENSOR_FORWARD_MATRIX2, kForwardMatrix2, 9);
    }

    if (ok) {
      camera_metadata_ro_entry_t rk_entry{};
      const int32_t* rk_ptr = nullptr;
      size_t rk_cnt = 0;
      if (find_camera_metadata_ro_entry(dst, ANDROID_REQUEST_AVAILABLE_RESULT_KEYS, &rk_entry) ==
              0 &&
          rk_entry.type == TYPE_INT32) {
        rk_ptr = rk_entry.data.i32;
        rk_cnt = rk_entry.count;
      }
      const std::vector<int32_t> required_result_keys = {
          static_cast<int32_t>(ANDROID_SENSOR_NOISE_PROFILE),
          static_cast<int32_t>(ANDROID_SENSOR_DYNAMIC_BLACK_LEVEL),
          static_cast<int32_t>(ANDROID_SENSOR_DYNAMIC_WHITE_LEVEL),
          static_cast<int32_t>(ANDROID_COLOR_CORRECTION_GAINS),
          static_cast<int32_t>(ANDROID_COLOR_CORRECTION_TRANSFORM),
          static_cast<int32_t>(ANDROID_STATISTICS_LENS_SHADING_CORRECTION_MAP),
          static_cast<int32_t>(ANDROID_STATISTICS_LENS_SHADING_MAP_MODE),
      };
      std::vector<int32_t> rk_copy;
      if (rk_ptr != nullptr && rk_cnt > 0) {
        rk_copy.assign(rk_ptr, rk_ptr + rk_cnt);
      }
      ok = AppendMissingIntList(dst, ANDROID_REQUEST_AVAILABLE_RESULT_KEYS, TYPE_INT32,
                                rk_copy.data(), rk_copy.size(), required_result_keys);
    }

    if (ok) {
      camera_metadata_ro_entry_t ck_entry{};
      if (find_camera_metadata_ro_entry(
              dst, ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS, &ck_entry) == 0 &&
          ck_entry.type == TYPE_INT32) {
        const std::vector<int32_t> required_char_keys = {
            static_cast<int32_t>(ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT),
            static_cast<int32_t>(ANDROID_SENSOR_BLACK_LEVEL_PATTERN),
            static_cast<int32_t>(ANDROID_SENSOR_INFO_WHITE_LEVEL),
            static_cast<int32_t>(ANDROID_SENSOR_INFO_LENS_SHADING_APPLIED),
            static_cast<int32_t>(ANDROID_LENS_INFO_SHADING_MAP_SIZE),
        };
        std::vector<int32_t> ck_copy(ck_entry.data.i32, ck_entry.data.i32 + ck_entry.count);
        ok = AppendMissingIntList(dst, ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS, TYPE_INT32,
                                  ck_copy.data(), ck_copy.size(), required_char_keys);
      }
    }

    if (ok && camera_id == 1 && front_raw_enabled) {
      camera_metadata_ro_entry_t cap_entry{};
      const uint8_t* cap_ptr = nullptr;
      size_t cap_cnt = 0;
      if (find_camera_metadata_ro_entry(
              dst, ANDROID_REQUEST_AVAILABLE_CAPABILITIES, &cap_entry) == 0 &&
          cap_entry.type == TYPE_BYTE) {
        cap_ptr = cap_entry.data.u8;
        cap_cnt = cap_entry.count;
      }
      std::vector<uint8_t> cap_copy;
      if (cap_ptr != nullptr && cap_cnt > 0) {
        cap_copy.assign(cap_ptr, cap_ptr + cap_cnt);
      }
      const uint8_t raw_cap = ANDROID_REQUEST_AVAILABLE_CAPABILITIES_RAW;
      if (!ContainsValue(cap_copy.data(), cap_copy.size(), raw_cap)) {
        cap_copy.push_back(raw_cap);
        ok = UpsertEntry(dst, ANDROID_REQUEST_AVAILABLE_CAPABILITIES, cap_copy.data(),
                         cap_copy.size());
      }

      if (ok) {
        camera_metadata_ro_entry_t sc_entry{};
        const int32_t* sc_ptr = nullptr;
        size_t sc_cnt = 0;
        if (find_camera_metadata_ro_entry(
                dst, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, &sc_entry) == 0 &&
            sc_entry.type == TYPE_INT32) {
          sc_ptr = sc_entry.data.i32;
          sc_cnt = sc_entry.count;
        }
        constexpr int32_t kOut = ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT;
        if (!HasTuple4(sc_ptr, sc_cnt, kPixelFormatRaw16, kFrontRawWidth, kFrontRawHeight, kOut,
                       /*check_d=*/true)) {
          std::vector<int32_t> sc_copy;
          if (sc_ptr != nullptr && sc_cnt > 0) {
            sc_copy.assign(sc_ptr, sc_ptr + sc_cnt);
          }
          sc_copy.push_back(kPixelFormatRaw16);
          sc_copy.push_back(kFrontRawWidth);
          sc_copy.push_back(kFrontRawHeight);
          sc_copy.push_back(kOut);
          ok = UpsertEntry(dst, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, sc_copy.data(),
                           sc_copy.size());
        }
      }

      if (ok) {
        camera_metadata_ro_entry_t md_entry{};
        const int64_t* md_ptr = nullptr;
        size_t md_cnt = 0;
        if (find_camera_metadata_ro_entry(
                dst, ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS, &md_entry) == 0 &&
            md_entry.type == TYPE_INT64) {
          md_ptr = md_entry.data.i64;
          md_cnt = md_entry.count;
        }
        if (!HasTuple4<int64_t>(md_ptr, md_cnt, kPixelFormatRaw16, kFrontRawWidth,
                                kFrontRawHeight, 0LL, /*check_d=*/false)) {
          std::vector<int64_t> md_copy;
          if (md_ptr != nullptr && md_cnt > 0) {
            md_copy.assign(md_ptr, md_ptr + md_cnt);
          }
          md_copy.push_back(kPixelFormatRaw16);
          md_copy.push_back(kFrontRawWidth);
          md_copy.push_back(kFrontRawHeight);
          md_copy.push_back(kFrontRawMinDurationNs);
          ok = UpsertEntry(dst, ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS, md_copy.data(),
                           md_copy.size());
        }
      }

      if (ok) {
        camera_metadata_ro_entry_t sd_entry{};
        const int64_t* sd_ptr = nullptr;
        size_t sd_cnt = 0;
        if (find_camera_metadata_ro_entry(
                dst, ANDROID_SCALER_AVAILABLE_STALL_DURATIONS, &sd_entry) == 0 &&
            sd_entry.type == TYPE_INT64) {
          sd_ptr = sd_entry.data.i64;
          sd_cnt = sd_entry.count;
        }
        if (!HasTuple4<int64_t>(sd_ptr, sd_cnt, kPixelFormatRaw16, kFrontRawWidth,
                                kFrontRawHeight, 0LL, /*check_d=*/false)) {
          std::vector<int64_t> sd_copy;
          if (sd_ptr != nullptr && sd_cnt > 0) {
            sd_copy.assign(sd_ptr, sd_ptr + sd_cnt);
          }
          sd_copy.push_back(kPixelFormatRaw16);
          sd_copy.push_back(kFrontRawWidth);
          sd_copy.push_back(kFrontRawHeight);
          sd_copy.push_back(0LL);
          ok = UpsertEntry(dst, ANDROID_SCALER_AVAILABLE_STALL_DURATIONS, sd_copy.data(),
                           sd_copy.size());
        }
      }
    }
  }

  const bool compact_ok = ok && CompactMetadata(dst, out_rewritten);
  free_camera_metadata(dst);
  return compact_ok;
}

bool SanitizeCaptureResultBytes(int camera_id,
                                bool has_raw16,
                                bool front_raw_enabled,
                                bool req_manual_color,
                                const uint8_t* ptr,
                                size_t len,
                                std::vector<uint8_t>* out_rewritten) {
  if (out_rewritten == nullptr || (camera_id != 0 && camera_id != 1)) {
    return false;
  }
  ValidatedMetadataView view;
  if (!view.Init(ptr, len)) {
    return false;
  }
  const camera_metadata_t* meta = view.meta;

  const bool bad_intrinsic = HasInvalidIntrinsicCalibration(meta);
  const bool bad_pose = HasInvalidPoseRotation(meta);

  camera_metadata_ro_entry_t iso_entry{};
  int32_t iso = 0;
  const bool has_iso =
      (find_camera_metadata_ro_entry(meta, ANDROID_SENSOR_SENSITIVITY, &iso_entry) == 0 &&
       iso_entry.type == TYPE_INT32 && iso_entry.count > 0 && iso_entry.data.i32[0] > 0);
  if (has_iso) {
    iso = iso_entry.data.i32[0];
  }

  const bool raw_tags_active =
      (camera_id == 0) || (camera_id == 1 && (has_raw16 || front_raw_enabled));
  const bool do_raw_dynamic = raw_tags_active && has_iso;

  bool res_manual_color = false;
  camera_metadata_ro_entry_t mode_entry{};
  if (find_camera_metadata_ro_entry(meta, ANDROID_CONTROL_AWB_MODE, &mode_entry) == 0 &&
      mode_entry.type == TYPE_BYTE && mode_entry.count > 0 &&
      mode_entry.data.u8[0] == ANDROID_CONTROL_AWB_MODE_OFF) {
    res_manual_color = true;
  }
  if (find_camera_metadata_ro_entry(meta, ANDROID_COLOR_CORRECTION_MODE, &mode_entry) == 0 &&
      mode_entry.type == TYPE_BYTE && mode_entry.count > 0 &&
      mode_entry.data.u8[0] == ANDROID_COLOR_CORRECTION_MODE_TRANSFORM_MATRIX) {
    res_manual_color = true;
  }

  float wb_gains[4] = {};
  camera_metadata_rational_t ccm_matrix[9] = {};
  bool do_wb_ccm = false;
  if (!req_manual_color && !res_manual_color) {
    camera_metadata_ro_entry_t ncp_entry{};
    if (find_camera_metadata_ro_entry(meta, ANDROID_SENSOR_NEUTRAL_COLOR_POINT, &ncp_entry) ==
            0 &&
        ncp_entry.type == TYPE_RATIONAL && ncp_entry.count >= 3) {
      do_wb_ccm = ComputeWbGainsAndCcm(ncp_entry.data.r, wb_gains, ccm_matrix);
    }
  }

  camera_metadata_ro_entry_t lsc_entry{};
  const bool has_lsc_map =
      (find_camera_metadata_ro_entry(meta, ANDROID_STATISTICS_LENS_SHADING_MAP, &lsc_entry) == 0);
  const bool do_lsc = has_raw16 ? (has_lsc_map || has_iso) : has_lsc_map;

  if (!bad_intrinsic && !bad_pose && !do_raw_dynamic && !do_wb_ccm && !do_lsc) {
    return false;
  }

  camera_metadata_t* dst = allocate_camera_metadata(
      get_camera_metadata_entry_count(meta) + 12,
      get_camera_metadata_data_count(meta) + 6144);
  if (dst == nullptr) {
    ALOGE("SanitizeCaptureResultBytes: failed to allocate camera_metadata_t");
    return false;
  }

  if (append_camera_metadata(dst, meta) != 0) {
    free_camera_metadata(dst);
    return false;
  }

  bool ok = true;
  ok = ok && NeedsDeleteLensEntry(dst, ANDROID_LENS_INTRINSIC_CALIBRATION, bad_intrinsic);
  ok = ok && NeedsDeleteLensEntry(dst, ANDROID_LENS_POSE_ROTATION, bad_pose);

  if (ok && do_raw_dynamic) {
    const float dyn_bl[4] = {64.0f, 64.0f, 64.0f, 64.0f};
    const int32_t dyn_wl = 1023;
    double noise_profile[8] = {};
    ok = ComputeSensorNoiseProfile(camera_id, iso, noise_profile);
    ok = ok && UpsertEntry(dst, ANDROID_SENSOR_DYNAMIC_BLACK_LEVEL, dyn_bl, 4);
    ok = ok && UpsertEntry(dst, ANDROID_SENSOR_DYNAMIC_WHITE_LEVEL, &dyn_wl, 1);
    ok = ok && UpsertEntry(dst, ANDROID_SENSOR_NOISE_PROFILE, noise_profile, 8);
  }

  if (ok && do_wb_ccm) {
    ok = UpsertEntry(dst, ANDROID_COLOR_CORRECTION_GAINS, wb_gains, 4);
    ok = ok && UpsertEntry(dst, ANDROID_COLOR_CORRECTION_TRANSFORM, ccm_matrix, 9);
  }

  if (ok && do_lsc) {
    float lsc_map[kShadingMapFloatCount];
    BuildRadialShadingMap(camera_id, has_iso ? iso : 100, has_raw16, lsc_map);
    ok = UpsertEntry(dst, ANDROID_STATISTICS_LENS_SHADING_MAP, lsc_map,
                     kShadingMapFloatCount);
    if (ok && has_raw16) {
      camera_metadata_ro_entry_t lsc_mode_entry{};
      const bool mode_is_on =
          (find_camera_metadata_ro_entry(
               dst, ANDROID_STATISTICS_LENS_SHADING_MAP_MODE, &lsc_mode_entry) == 0 &&
           lsc_mode_entry.type == TYPE_BYTE && lsc_mode_entry.count > 0 &&
           lsc_mode_entry.data.u8[0] == ANDROID_STATISTICS_LENS_SHADING_MAP_MODE_ON);
      if (!mode_is_on) {
        const uint8_t lsc_on = ANDROID_STATISTICS_LENS_SHADING_MAP_MODE_ON;
        ok = UpsertEntry(dst, ANDROID_STATISTICS_LENS_SHADING_MAP_MODE, &lsc_on, 1);
      }
    }
  }

  const bool compact_ok = ok && CompactMetadata(dst, out_rewritten);
  free_camera_metadata(dst);
  return compact_ok;
}

}  // namespace blanc::camera
