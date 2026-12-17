//
// SPDX-FileCopyrightText: The LineageOS Project
// SPDX-License-Identifier: Apache-2.0
//

#include <cassert>
#include <cstdint>
#include <vector>

#include "../HdrClientPolicy.h"

using namespace android::hardware::graphics::composer::huawei;

namespace {

constexpr uint64_t kDisplay0 = 0;
constexpr uint64_t kDisplay1 = 1;
constexpr uint64_t kLayerVideo = 100;
constexpr uint64_t kLayerUi = 200;

constexpr int32_t kDataspaceBt2020ItuPq = 0x11c60000;
constexpr int32_t kDataspaceBt2020Pq = 0x09c60000;
constexpr int32_t kDataspaceBt2020Hlg = 0x12060000;
constexpr int32_t kDataspaceBt2020ItuHlg = 0x0a060000;
constexpr int32_t kDataspaceBt709 = 0x10c10000;
constexpr int32_t kDataspaceUnknown = 0;

void testDataspaceDetection() {
    assert(isHdrDataspace(kDataspaceBt2020ItuPq));
    assert(isHdrDataspace(kDataspaceBt2020Pq));
    assert(isHdrDataspace(kDataspaceBt2020Hlg));
    assert(isHdrDataspace(kDataspaceBt2020ItuHlg));

    assert(!isHdrDataspace(kDataspaceV0Srgb));
    assert(!isHdrDataspace(kDataspaceBt709));
    assert(!isHdrDataspace(kDataspaceUnknown));
}

void testDataspaceThenCompositionType() {
    HdrClientPolicy policy;

    const auto ds = policy.onSetLayerDataspace(kDisplay0, kLayerVideo, kDataspaceBt2020ItuPq);
    assert(ds.forwardedDataspace == kDataspaceV0Srgb);
    assert(!ds.updateCompositionType);
    assert(policy.shouldSuppressPerFrameMetadata(kDisplay0, kLayerVideo));

    const auto comp = policy.onSetLayerCompositionType(kDisplay0, kLayerVideo, kCompositionDevice);
    assert(comp.forwardedType == kCompositionClient);
    assert(policy.hasPendingForcedClientChanges(kDisplay0));

    std::vector<uint64_t> layers;
    std::vector<int32_t> types;
    policy.mergeChangedCompositionTypes(kDisplay0, layers, types);
    assert(layers.size() == 1);
    assert(layers[0] == kLayerVideo);
    assert(types[0] == kCompositionClient);

    policy.onAcceptDisplayChanges(kDisplay0);
    assert(!policy.hasPendingForcedClientChanges(kDisplay0));

    layers.clear();
    types.clear();
    policy.mergeChangedCompositionTypes(kDisplay0, layers, types);
    assert(layers.empty());
}

void testCompositionTypeThenDataspaceAndOverlap() {
    HdrClientPolicy policy;

    const auto comp0 = policy.onSetLayerCompositionType(kDisplay0, kLayerVideo, kCompositionDevice);
    assert(comp0.forwardedType == kCompositionDevice);

    const auto ds = policy.onSetLayerDataspace(kDisplay0, kLayerVideo, kDataspaceBt2020Hlg);
    assert(ds.forwardedDataspace == kDataspaceV0Srgb);
    assert(ds.updateCompositionType);
    assert(ds.forwardedCompositionType == kCompositionClient);
    assert(policy.hasPendingForcedClientChanges(kDisplay0));

    // Underlying HWC also reported a change on kLayerVideo plus a disjoint kLayerUi.
    std::vector<uint64_t> layers{kLayerUi, kLayerVideo};
    std::vector<int32_t> types{kCompositionClient, kCompositionDevice};
    policy.mergeChangedCompositionTypes(kDisplay0, layers, types);
    assert(layers.size() == 2);
    assert(layers[0] == kLayerUi && types[0] == kCompositionClient);
    assert(layers[1] == kLayerVideo && types[1] == kCompositionClient);
}

void testHdrToSdrRestoration() {
    HdrClientPolicy policy;

    policy.onSetLayerCompositionType(kDisplay0, kLayerVideo, kCompositionDevice);
    policy.onSetLayerDataspace(kDisplay0, kLayerVideo, kDataspaceBt2020ItuPq);
    assert(policy.hasPendingForcedClientChanges(kDisplay0));

    const auto dsSdr = policy.onSetLayerDataspace(kDisplay0, kLayerVideo, kDataspaceBt709);
    assert(dsSdr.forwardedDataspace == kDataspaceBt709);
    assert(dsSdr.updateCompositionType);
    assert(dsSdr.forwardedCompositionType == kCompositionDevice);
    assert(!policy.shouldSuppressPerFrameMetadata(kDisplay0, kLayerVideo));
    assert(!policy.hasPendingForcedClientChanges(kDisplay0));
}

void testSidebandAndCleanup() {
    HdrClientPolicy policy;

    policy.onSetLayerDataspace(kDisplay0, kLayerVideo, kDataspaceBt2020ItuPq);
    const auto compSideband =
            policy.onSetLayerCompositionType(kDisplay0, kLayerVideo, kCompositionSideband);
    assert(compSideband.forwardedType == kCompositionSideband);
    assert(!policy.hasPendingForcedClientChanges(kDisplay0));

    policy.onSetLayerCompositionType(kDisplay1, kLayerUi, kCompositionDevice);
    policy.onSetLayerDataspace(kDisplay1, kLayerUi, kDataspaceBt2020Pq);
    assert(policy.hasPendingForcedClientChanges(kDisplay1));

    policy.onLayerDestroyed(kDisplay1, kLayerUi);
    assert(!policy.hasPendingForcedClientChanges(kDisplay1));
    assert(!policy.shouldSuppressPerFrameMetadata(kDisplay1, kLayerUi));

    policy.onSetLayerCompositionType(kDisplay1, kLayerUi, kCompositionDevice);
    policy.onSetLayerDataspace(kDisplay1, kLayerUi, kDataspaceBt2020Pq);
    policy.onDisplayDestroyed(kDisplay1);
    assert(!policy.hasPendingForcedClientChanges(kDisplay1));

    policy.onSetLayerCompositionType(kDisplay0, kLayerVideo, kCompositionDevice);
    assert(policy.hasPendingForcedClientChanges(kDisplay0));
    policy.reset();
    assert(!policy.hasPendingForcedClientChanges(kDisplay0));
}

void testVendorFiveSdrClientLayersPreservedAndMixedHdr() {
    HdrClientPolicy policy;
    const std::vector<uint64_t> sdrLayers{5, 6, 19, 20, 23};

    for (const uint64_t layer : sdrLayers) {
        const auto ds = policy.onSetLayerDataspace(kDisplay0, layer, kDataspaceV0Srgb);
        assert(ds.forwardedDataspace == kDataspaceV0Srgb);
        assert(!ds.updateCompositionType);
        const auto comp = policy.onSetLayerCompositionType(kDisplay0, layer, kCompositionDevice);
        assert(comp.forwardedType == kCompositionDevice);
    }
    assert(!policy.hasPendingForcedClientChanges(kDisplay0));

    // Unlocked Launcher + Wallpaper + StatusBar + Taskbar + ColorFade scenario:
    // hwcomposer.kirin970.so returns all 5 SDR layers changed to CLIENT.
    std::vector<uint64_t> changedLayers = sdrLayers;
    std::vector<int32_t> changedTypes(sdrLayers.size(), kCompositionClient);
    policy.mergeChangedCompositionTypes(kDisplay0, changedLayers, changedTypes);
    assert(changedLayers == sdrLayers);
    assert(changedTypes == std::vector<int32_t>(5, kCompositionClient));

    // Mixed case: 5 vendor CLIENT SDR layers plus 1 HDR layer forced to CLIENT.
    const auto hdrComp =
            policy.onSetLayerCompositionType(kDisplay0, kLayerVideo, kCompositionDevice);
    assert(hdrComp.forwardedType == kCompositionDevice);
    const auto hdrDs =
            policy.onSetLayerDataspace(kDisplay0, kLayerVideo, kDataspaceBt2020ItuPq);
    assert(hdrDs.updateCompositionType);
    assert(hdrDs.forwardedCompositionType == kCompositionClient);

    changedLayers = sdrLayers;
    changedTypes.assign(5, kCompositionClient);
    policy.mergeChangedCompositionTypes(kDisplay0, changedLayers, changedTypes);
    assert(changedLayers.size() == 6);
    for (size_t i = 0; i < 5; ++i) {
        assert(changedLayers[i] == sdrLayers[i]);
        assert(changedTypes[i] == kCompositionClient);
    }
    assert(changedLayers[5] == kLayerVideo);
    assert(changedTypes[5] == kCompositionClient);
}

}  // namespace

int main() {
    testDataspaceDetection();
    testDataspaceThenCompositionType();
    testCompositionTypeThenDataspaceAndOverlap();
    testHdrToSdrRestoration();
    testSidebandAndCleanup();
    testVendorFiveSdrClientLayersPreservedAndMixedHdr();
    return 0;
}
