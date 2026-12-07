//
// SPDX-FileCopyrightText: 2026 The LineageOS Project
// SPDX-License-Identifier: Apache-2.0
//

#include "blanc_raw_metadata.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <vector>

namespace {

using blanc::camera::BuildRadialShadingMap;
using blanc::camera::ComputeLscCornerGain;
using blanc::camera::ComputeSensorNoiseProfile;
using blanc::camera::ComputeWbGainsAndCcm;
using blanc::camera::FrameColorControlRing;
using blanc::camera::kShadingMapCols;
using blanc::camera::kShadingMapFloatCount;
using blanc::camera::kShadingMapRows;
using blanc::camera::SanitizeCaptureResultBytes;
using blanc::camera::SanitizeCharacteristicsBytes;

std::vector<uint8_t> PackMetadata(const camera_metadata_t* meta) {
  const size_t sz = get_camera_metadata_compact_size(meta);
  std::vector<uint8_t> buf(sz);
  assert(copy_camera_metadata(buf.data(), sz, meta) != nullptr);
  return buf;
}

const camera_metadata_t* ViewMetadata(const std::vector<uint8_t>& buf) {
  const auto* m = reinterpret_cast<const camera_metadata_t*>(buf.data());
  size_t sz = buf.size();
  assert(validate_camera_metadata_structure(m, &sz) == 0);
  return m;
}

bool ContainsI32(const int32_t* arr, size_t cnt, int32_t val) {
  for (size_t i = 0; i < cnt; ++i) {
    if (arr[i] == val) {
      return true;
    }
  }
  return false;
}

bool ContainsU8(const uint8_t* arr, size_t cnt, uint8_t val) {
  for (size_t i = 0; i < cnt; ++i) {
    if (arr[i] == val) {
      return true;
    }
  }
  return false;
}

void test_noise_profile_bggr_order_and_monotonicity() {
  double p50[8] = {};
  double p1600[8] = {};
  double p3200[8] = {};
  assert(ComputeSensorNoiseProfile(0, 50, p50));
  assert(ComputeSensorNoiseProfile(0, 1600, p1600));
  assert(ComputeSensorNoiseProfile(0, 3200, p3200));

  for (int ch = 0; ch < 4; ++ch) {
    assert(std::isfinite(p50[ch * 2]) && p50[ch * 2] > 0.0);
    assert(std::isfinite(p50[ch * 2 + 1]) && p50[ch * 2 + 1] > 0.0);
    assert(p1600[ch * 2] > p50[ch * 2]);
    assert(p3200[ch * 2] > p1600[ch * 2]);
    assert(p3200[ch * 2 + 1] > p1600[ch * 2 + 1]);
  }
  // Rear Camera 0 ISO 50 BGGR per-channel check: B < Gr < R < Gb in O floor.
  assert(p50[5] < p50[7]);  // O_Gr < O_R
  assert(p50[7] < p50[1]);  // O_R < O_B
  assert(p50[1] < p50[3]);  // O_B < O_Gb
  // Digital gain scaling at ISO 3200 = 2.0 * maxAnalog (1600): S doubles cleanly.
  assert(std::fabs(p3200[0] - 2.0 * p1600[0]) < 1e-9);

  // Front Camera 1 IMX319: 10-bit raw noise floor (d=3.10e-7), analog clamped at 1166.
  double f50[8] = {};
  double f115[8] = {};
  double f1166[8] = {};
  double f1600[8] = {};
  assert(ComputeSensorNoiseProfile(1, 50, f50));
  assert(std::fabs(f50[1] - (1.66e-11 * 2500.0 + 3.10e-7)) < 1e-12);
  assert(ComputeSensorNoiseProfile(1, 115, f115));
  assert(ComputeSensorNoiseProfile(1, 1166, f1166));
  assert(ComputeSensorNoiseProfile(1, 1600, f1600));
  assert(f1600[0] > f1166[0] && f1166[0] > f115[0]);
  assert(!ComputeSensorNoiseProfile(0, 0, p50));
  assert(!ComputeSensorNoiseProfile(2, 100, p50));
}

void test_wb_gains_and_unitary_ccm() {
  // Neutral point from indoor probe: [13/14, 1/1, 91/274] -> R/G = 0.9286 -> StdA end.
  const camera_metadata_rational_t warm[3] = {{13, 14}, {1, 1}, {91, 274}};
  float gains[4] = {};
  camera_metadata_rational_t ccm[9] = {};
  assert(ComputeWbGainsAndCcm(warm, gains, ccm));
  assert(std::fabs(gains[0] - (14.0f / 13.0f)) < 1e-4f);
  assert(std::fabs(gains[1] - 1.0f) < 1e-6f);
  assert(std::fabs(gains[2] - 1.0f) < 1e-6f);
  assert(std::fabs(gains[3] - (274.0f / 91.0f)) < 1e-4f);

  // Verify exact row sums == 10000 / 10000 (1.0) across D65, TL84, StdA.
  const camera_metadata_rational_t pts[3][3] = {
      {{556, 1000}, {1000, 1000}, {528, 1000}},  // D65 (alpha = 0)
      {{639, 1000}, {1000, 1000}, {447, 1000}},  // TL84
      {{806, 1000}, {1000, 1000}, {312, 1000}},  // StdA (alpha = 1)
  };
  for (int p = 0; p < 3; ++p) {
    assert(ComputeWbGainsAndCcm(pts[p], gains, ccm));
    for (int r = 0; r < 3; ++r) {
      int32_t sum = 0;
      for (int c = 0; c < 3; ++c) {
        assert(ccm[r * 3 + c].denominator == 10000);
        sum += ccm[r * 3 + c].numerator;
      }
      assert(sum == 10000);
    }
  }

  // Zero denominator and out-of-range neutral points fail cleanly without NaN.
  const camera_metadata_rational_t zero_den[3] = {{1, 0}, {1, 1}, {1, 2}};
  const camera_metadata_rational_t tiny[3] = {{1, 100}, {1, 1}, {1, 2}};
  assert(!ComputeWbGainsAndCcm(zero_den, gains, ccm));
  assert(!ComputeWbGainsAndCcm(tiny, gains, ccm));
}

void test_lens_sanitization_and_valid_preservation() {
  camera_metadata_t* m = allocate_camera_metadata(16, 512);
  assert(m != nullptr);
  const float bad_intr[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  const float bad_pose[2] = {1.0f, 1.0f};
  const int32_t iso = 100;
  const camera_metadata_rational_t ncp[3] = {{556, 1000}, {1, 1}, {528, 1000}};
  const float dummy_lsc[48] = {1.0f};
  assert(add_camera_metadata_entry(m, ANDROID_LENS_INTRINSIC_CALIBRATION, bad_intr, 8) == 0);
  assert(add_camera_metadata_entry(m, ANDROID_LENS_POSE_ROTATION, bad_pose, 2) == 0);
  assert(add_camera_metadata_entry(m, ANDROID_SENSOR_SENSITIVITY, &iso, 1) == 0);
  assert(add_camera_metadata_entry(m, ANDROID_SENSOR_NEUTRAL_COLOR_POINT, ncp, 3) == 0);
  assert(add_camera_metadata_entry(m, ANDROID_STATISTICS_LENS_SHADING_MAP, dummy_lsc, 48) == 0);

  auto in_buf = PackMetadata(m);
  free_camera_metadata(m);

  std::vector<uint8_t> out_buf;
  assert(SanitizeCaptureResultBytes(0, /*has_raw16=*/true, /*front_raw=*/false,
                                    /*req_manual=*/false, in_buf.data(), in_buf.size(),
                                    &out_buf));
  const camera_metadata_t* out = ViewMetadata(out_buf);
  camera_metadata_ro_entry_t e{};
  assert(find_camera_metadata_ro_entry(out, ANDROID_LENS_INTRINSIC_CALIBRATION, &e) != 0);
  assert(find_camera_metadata_ro_entry(out, ANDROID_LENS_POSE_ROTATION, &e) != 0);

  assert(find_camera_metadata_ro_entry(out, ANDROID_SENSOR_DYNAMIC_BLACK_LEVEL, &e) == 0);
  assert(e.count == 4 && std::fabs(e.data.f[0] - 64.0f) < 1e-6f);
  assert(find_camera_metadata_ro_entry(out, ANDROID_SENSOR_DYNAMIC_WHITE_LEVEL, &e) == 0);
  assert(e.count == 1 && e.data.i32[0] == 1023);
  assert(find_camera_metadata_ro_entry(out, ANDROID_SENSOR_NOISE_PROFILE, &e) == 0);
  assert(e.count == 8);
  assert(find_camera_metadata_ro_entry(out, ANDROID_STATISTICS_LENS_SHADING_MAP, &e) == 0);
  assert(e.count == kShadingMapFloatCount);
  // Center (x=8, y=6) must be 1.0f, corner (0,0) = 1.80f.
  const size_t center_idx = (6U * 17U + 8U) * 4U;
  assert(std::fabs(e.data.f[center_idx] - 1.0f) < 1e-5f);
  assert(std::fabs(e.data.f[0] - 1.80f) < 1e-4f);

  // Valid static 5-float intrinsic & [0,0,0,0] 4-float pose must survive, whereas NaN is erased.
  camera_metadata_t* c = allocate_camera_metadata(8, 256);
  const float ok_intr[5] = {3000.0f, 3000.0f, 1984.0f, 1488.0f, 0.0f};
  const float ok_pose[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  const int32_t old_lsm[2] = {4, 3};
  assert(add_camera_metadata_entry(c, ANDROID_LENS_INTRINSIC_CALIBRATION, ok_intr, 5) == 0);
  assert(add_camera_metadata_entry(c, ANDROID_LENS_POSE_ROTATION, ok_pose, 4) == 0);
  assert(add_camera_metadata_entry(c, ANDROID_LENS_INFO_SHADING_MAP_SIZE, old_lsm, 2) == 0);
  auto cin = PackMetadata(c);
  free_camera_metadata(c);
  std::vector<uint8_t> cout_buf;
  assert(SanitizeCharacteristicsBytes(0, false, cin.data(), cin.size(), &cout_buf));
  const camera_metadata_t* cout = ViewMetadata(cout_buf);
  assert(find_camera_metadata_ro_entry(cout, ANDROID_LENS_INTRINSIC_CALIBRATION, &e) == 0);
  assert(e.count == 5);
  assert(find_camera_metadata_ro_entry(cout, ANDROID_LENS_POSE_ROTATION, &e) == 0);
  assert(e.count == 4);
  assert(find_camera_metadata_ro_entry(cout, ANDROID_LENS_INFO_SHADING_MAP_SIZE, &e) == 0);
  assert(e.data.i32[0] == kShadingMapCols && e.data.i32[1] == kShadingMapRows);
}

void test_manual_awb_ccm_ring_and_yuv_flat_lsc_invariant() {
  FrameColorControlRing ring;
  ring.Reset();
  assert(!ring.IsManualForFrame(1));

  // Frame 10 sets AWB_MODE = OFF; Frame 11 is empty repeating delta (retains OFF).
  camera_metadata_t* req = allocate_camera_metadata(4, 64);
  const uint8_t awb_off = ANDROID_CONTROL_AWB_MODE_OFF;
  assert(add_camera_metadata_entry(req, ANDROID_CONTROL_AWB_MODE, &awb_off, 1) == 0);
  auto req_buf = PackMetadata(req);
  free_camera_metadata(req);

  ring.UpdateFromMetadataBytes(req_buf.data(), req_buf.size(), true, 10);
  ring.UpdateFromMetadataBytes(nullptr, 0, true, 11);
  assert(ring.IsManualForFrame(10));
  assert(ring.IsManualForFrame(11));

  // Verify CaptureResult preserves manual gains & transform when req_manual == true,
  // while STILL flattening 48-float LSC map -> 884 flat 1.0f floats on YUV session.
  camera_metadata_t* res = allocate_camera_metadata(10, 512);
  const float manual_gains[4] = {2.1f, 1.0f, 1.0f, 1.5f};
  const camera_metadata_rational_t manual_ccm[9] = {
      {1, 1}, {0, 1}, {0, 1}, {0, 1}, {1, 1}, {0, 1}, {0, 1}, {0, 1}, {1, 1}};
  const camera_metadata_rational_t ncp[3] = {{556, 1000}, {1, 1}, {528, 1000}};
  float old_lsc[48];
  std::fill_n(old_lsc, 48, 1.0f);
  assert(add_camera_metadata_entry(res, ANDROID_COLOR_CORRECTION_GAINS, manual_gains, 4) == 0);
  assert(add_camera_metadata_entry(res, ANDROID_COLOR_CORRECTION_TRANSFORM, manual_ccm, 9) == 0);
  assert(add_camera_metadata_entry(res, ANDROID_SENSOR_NEUTRAL_COLOR_POINT, ncp, 3) == 0);
  assert(add_camera_metadata_entry(res, ANDROID_STATISTICS_LENS_SHADING_MAP, old_lsc, 48) == 0);
  auto res_buf = PackMetadata(res);
  free_camera_metadata(res);

  std::vector<uint8_t> out_buf;
  assert(SanitizeCaptureResultBytes(0, /*has_raw16=*/false, /*front_raw=*/false,
                                    ring.IsManualForFrame(11), res_buf.data(), res_buf.size(),
                                    &out_buf));
  const camera_metadata_t* out = ViewMetadata(out_buf);
  camera_metadata_ro_entry_t e{};
  assert(find_camera_metadata_ro_entry(out, ANDROID_COLOR_CORRECTION_GAINS, &e) == 0);
  assert(std::fabs(e.data.f[0] - 2.1f) < 1e-6f);
  assert(find_camera_metadata_ro_entry(out, ANDROID_STATISTICS_LENS_SHADING_MAP, &e) == 0);
  assert(e.count == kShadingMapFloatCount);
  for (size_t i = 0; i < kShadingMapFloatCount; ++i) {
    assert(std::fabs(e.data.f[i] - 1.0f) < 1e-6f);
  }

  // Empty/partial result without LENS_SHADING_MAP or SENSITIVITY must NOT be mutated.
  camera_metadata_t* partial = allocate_camera_metadata(4, 64);
  const int64_t ts = 123456789LL;
  assert(add_camera_metadata_entry(partial, ANDROID_SENSOR_TIMESTAMP, &ts, 1) == 0);
  auto p_buf = PackMetadata(partial);
  free_camera_metadata(partial);
  std::vector<uint8_t> p_out;
  assert(!SanitizeCaptureResultBytes(0, false, false, false, p_buf.data(), p_buf.size(), &p_out));
}

void test_front_raw16_property_gate() {
  camera_metadata_t* base = allocate_camera_metadata(16, 512);
  const uint8_t caps[2] = {ANDROID_REQUEST_AVAILABLE_CAPABILITIES_BACKWARD_COMPATIBLE,
                           ANDROID_REQUEST_AVAILABLE_CAPABILITIES_MANUAL_POST_PROCESSING};
  const int32_t streams[4] = {0x22, 1440, 1080, 0};
  const int64_t min_dur[4] = {0x22, 1440, 1080, 33333333LL};
  const int64_t stall_dur[4] = {0x22, 1440, 1080, 0LL};
  const int32_t rk[1] = {static_cast<int32_t>(ANDROID_SENSOR_TIMESTAMP)};
  const int32_t old_lsm[2] = {4, 3};
  assert(add_camera_metadata_entry(base, ANDROID_REQUEST_AVAILABLE_CAPABILITIES, caps, 2) == 0);
  assert(add_camera_metadata_entry(base, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, streams,
                                   4) == 0);
  assert(add_camera_metadata_entry(base, ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS, min_dur,
                                   4) == 0);
  assert(add_camera_metadata_entry(base, ANDROID_SCALER_AVAILABLE_STALL_DURATIONS, stall_dur, 4) ==
         0);
  assert(add_camera_metadata_entry(base, ANDROID_REQUEST_AVAILABLE_RESULT_KEYS, rk, 1) == 0);
  assert(add_camera_metadata_entry(base, ANDROID_LENS_INFO_SHADING_MAP_SIZE, old_lsm, 2) == 0);
  auto base_buf = PackMetadata(base);
  free_camera_metadata(base);

  // Off by default: updates shadingMapSize to [17, 13], does NOT advertise RAW capability.
  std::vector<uint8_t> off_buf;
  assert(SanitizeCharacteristicsBytes(1, /*front_raw_enabled=*/false, base_buf.data(),
                                      base_buf.size(), &off_buf));
  const camera_metadata_t* off_meta = ViewMetadata(off_buf);
  camera_metadata_ro_entry_t e{};
  assert(find_camera_metadata_ro_entry(off_meta, ANDROID_REQUEST_AVAILABLE_CAPABILITIES, &e) == 0);
  assert(!ContainsU8(e.data.u8, e.count, ANDROID_REQUEST_AVAILABLE_CAPABILITIES_RAW));
  assert(!ContainsU8(e.data.u8, e.count, ANDROID_REQUEST_AVAILABLE_CAPABILITIES_MANUAL_SENSOR));

  // Enabled: appends RAW capability (3), 3264x2448 0x20 stream/min/stall, DNG static tags.
  std::vector<uint8_t> on_buf;
  assert(SanitizeCharacteristicsBytes(1, /*front_raw_enabled=*/true, base_buf.data(),
                                      base_buf.size(), &on_buf));
  const camera_metadata_t* on_meta = ViewMetadata(on_buf);
  assert(find_camera_metadata_ro_entry(on_meta, ANDROID_REQUEST_AVAILABLE_CAPABILITIES, &e) == 0);
  assert(ContainsU8(e.data.u8, e.count, ANDROID_REQUEST_AVAILABLE_CAPABILITIES_RAW));
  assert(!ContainsU8(e.data.u8, e.count, ANDROID_REQUEST_AVAILABLE_CAPABILITIES_MANUAL_SENSOR));
  assert(find_camera_metadata_ro_entry(on_meta, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS,
                                       &e) == 0);
  assert(e.count == 8 && e.data.i32[4] == 0x20 && e.data.i32[5] == 3264 &&
         e.data.i32[6] == 2448 && e.data.i32[7] == 0);
  assert(find_camera_metadata_ro_entry(on_meta, ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT,
                                       &e) == 0);
  assert(e.data.u8[0] == ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_BGGR);
  assert(find_camera_metadata_ro_entry(on_meta, ANDROID_SENSOR_INFO_WHITE_LEVEL, &e) == 0);
  assert(e.data.i32[0] == 1023);
  assert(find_camera_metadata_ro_entry(on_meta, ANDROID_REQUEST_AVAILABLE_RESULT_KEYS, &e) == 0);
  assert(ContainsI32(e.data.i32, e.count,
                     static_cast<int32_t>(ANDROID_STATISTICS_LENS_SHADING_CORRECTION_MAP)));
  assert(ContainsI32(e.data.i32, e.count, static_cast<int32_t>(ANDROID_SENSOR_NOISE_PROFILE)));

  // NaN intrinsic calibration must be erased, while valid 5-float intrinsic survives.
  camera_metadata_t* nan_c = allocate_camera_metadata(8, 256);
  const float nan_intr[5] = {3000.0f, 3000.0f, std::numeric_limits<float>::quiet_NaN(), 1488.0f, 0.0f};
  assert(add_camera_metadata_entry(nan_c, ANDROID_LENS_INTRINSIC_CALIBRATION, nan_intr, 5) == 0);
  auto nan_in = PackMetadata(nan_c);
  free_camera_metadata(nan_c);
  std::vector<uint8_t> nan_out;
  assert(SanitizeCharacteristicsBytes(0, false, nan_in.data(), nan_in.size(), &nan_out));
  const camera_metadata_t* nan_meta = ViewMetadata(nan_out);
  assert(find_camera_metadata_ro_entry(nan_meta, ANDROID_LENS_INTRINSIC_CALIBRATION, &e) != 0);

  // Corner gain on Front 1 tapers at ISO 1600 (3.10 * 0.88 = 2.728).
  assert(std::fabs(ComputeLscCornerGain(1, 115) - 3.10f) < 1e-4f);
  assert(std::fabs(ComputeLscCornerGain(1, 1600) - (3.10f * 0.88f)) < 1e-4f);

  // Result-side COLOR_CORRECTION_MODE == TRANSFORM_MATRIX must preserve app CCM even if
  // request ring was AUTO.
  camera_metadata_t* man_res = allocate_camera_metadata(8, 256);
  const uint8_t cc_mat = ANDROID_COLOR_CORRECTION_MODE_TRANSFORM_MATRIX;
  const float app_gains[4] = {1.9f, 1.0f, 1.0f, 1.7f};
  const camera_metadata_rational_t app_ccm[9] = {
      {2, 1}, {0, 1}, {0, 1}, {0, 1}, {1, 1}, {0, 1}, {0, 1}, {0, 1}, {1, 1}};
  const camera_metadata_rational_t ncp2[3] = {{556, 1000}, {1, 1}, {528, 1000}};
  assert(add_camera_metadata_entry(man_res, ANDROID_COLOR_CORRECTION_MODE, &cc_mat, 1) == 0);
  assert(add_camera_metadata_entry(man_res, ANDROID_COLOR_CORRECTION_GAINS, app_gains, 4) == 0);
  assert(add_camera_metadata_entry(man_res, ANDROID_COLOR_CORRECTION_TRANSFORM, app_ccm, 9) == 0);
  assert(add_camera_metadata_entry(man_res, ANDROID_SENSOR_NEUTRAL_COLOR_POINT, ncp2, 3) == 0);
  auto man_in = PackMetadata(man_res);
  free_camera_metadata(man_res);
  std::vector<uint8_t> man_out;
  assert(!SanitizeCaptureResultBytes(1, /*has_raw16=*/false, /*front_raw=*/false,
                                     /*req_manual=*/false, man_in.data(), man_in.size(),
                                     &man_out));
}

}  // namespace

int main() {
  test_noise_profile_bggr_order_and_monotonicity();
  test_wb_gains_and_unitary_ccm();
  test_lens_sanitization_and_valid_preservation();
  test_manual_awb_ccm_ring_and_yuv_flat_lsc_invariant();
  test_front_raw16_property_gate();
  std::printf("ALL 5 RAW METADATA TESTS PASSED\n");
  return 0;
}
