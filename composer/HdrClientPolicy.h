//
// SPDX-FileCopyrightText: The LineageOS Project
// SPDX-License-Identifier: Apache-2.0
//

#pragma once

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace android::hardware::graphics::composer::huawei {

// Matches <system/graphics-base-v1.0.h> and <hardware/hwcomposer2.h>.
// Verified by static_assert in HuaweiHwcHal.h.
inline constexpr int32_t kTransferMask = 31 << 22;
inline constexpr int32_t kTransferSt2084 = 7 << 22;
inline constexpr int32_t kTransferHlg = 8 << 22;
inline constexpr int32_t kDataspaceV0Srgb = 142671872;

inline constexpr int32_t kCompositionInvalid = 0;
inline constexpr int32_t kCompositionClient = 1;
inline constexpr int32_t kCompositionDevice = 2;
inline constexpr int32_t kCompositionSideband = 5;

constexpr bool isHdrDataspace(int32_t dataspace) {
    const int32_t transfer = dataspace & kTransferMask;
    return transfer == kTransferSt2084 || transfer == kTransferHlg;
}

// Enforces HWC2 CLIENT composition for HDR (PQ / HLG) layers while keeping
// getHdrCapabilities() advertised to SurfaceFlinger, and sanitizes forwarded
// dataspace / metadata so hwcomposer.kirin970.so does not invoke EMUI
// displayengine@1.2 or pass raw un-tonemapped HDR frames to DSS.
class HdrClientPolicy {
   public:
    struct CompositionAction {
        int32_t forwardedType;
    };

    struct DataspaceAction {
        int32_t forwardedDataspace;
        bool updateCompositionType = false;
        int32_t forwardedCompositionType = kCompositionInvalid;
    };

    CompositionAction onSetLayerCompositionType(uint64_t display, uint64_t layer, int32_t type) {
        std::lock_guard<std::mutex> lock(mMutex);
        auto& state = mLayers[display][layer];
        state.requestedType = type;

        if (isHdrDataspace(state.dataspace) && type != kCompositionClient &&
            type != kCompositionSideband) {
            state.forcedClient = true;
            return CompositionAction{kCompositionClient};
        }

        state.forcedClient = false;
        return CompositionAction{type};
    }

    DataspaceAction onSetLayerDataspace(uint64_t display, uint64_t layer, int32_t dataspace) {
        std::lock_guard<std::mutex> lock(mMutex);
        auto& state = mLayers[display][layer];
        state.dataspace = dataspace;

        if (isHdrDataspace(dataspace)) {
            DataspaceAction action{kDataspaceV0Srgb, false, kCompositionInvalid};
            if (!state.forcedClient && state.requestedType != kCompositionInvalid &&
                state.requestedType != kCompositionClient &&
                state.requestedType != kCompositionSideband) {
                state.forcedClient = true;
                action.updateCompositionType = true;
                action.forwardedCompositionType = kCompositionClient;
            }
            return action;
        }

        DataspaceAction action{dataspace, false, kCompositionInvalid};
        if (state.forcedClient) {
            state.forcedClient = false;
            if (state.requestedType != kCompositionInvalid) {
                action.updateCompositionType = true;
                action.forwardedCompositionType = state.requestedType;
            }
        }
        return action;
    }

    bool shouldSuppressPerFrameMetadata(uint64_t display, uint64_t layer) const {
        std::lock_guard<std::mutex> lock(mMutex);
        const auto displayIt = mLayers.find(display);
        if (displayIt == mLayers.end()) {
            return false;
        }
        const auto layerIt = displayIt->second.find(layer);
        if (layerIt == displayIt->second.end()) {
            return false;
        }
        return isHdrDataspace(layerIt->second.dataspace);
    }

    void mergeChangedCompositionTypes(uint64_t display, std::vector<uint64_t>& layers,
                                      std::vector<int32_t>& types) const {
        std::lock_guard<std::mutex> lock(mMutex);
        const auto displayIt = mLayers.find(display);
        if (displayIt == mLayers.end()) {
            return;
        }

        for (const auto& [layer, state] : displayIt->second) {
            if (!state.forcedClient || state.requestedType == kCompositionClient) {
                continue;
            }

            const auto existingIt = std::find(layers.begin(), layers.end(), layer);
            if (existingIt != layers.end()) {
                const size_t idx = static_cast<size_t>(std::distance(layers.begin(), existingIt));
                types[idx] = kCompositionClient;
            } else {
                layers.push_back(layer);
                types.push_back(kCompositionClient);
            }
        }
    }

    bool hasPendingForcedClientChanges(uint64_t display) const {
        std::lock_guard<std::mutex> lock(mMutex);
        const auto displayIt = mLayers.find(display);
        if (displayIt == mLayers.end()) {
            return false;
        }
        for (const auto& [layer, state] : displayIt->second) {
            (void)layer;
            if (state.forcedClient && state.requestedType != kCompositionClient) {
                return true;
            }
        }
        return false;
    }

    void onAcceptDisplayChanges(uint64_t display) {
        std::lock_guard<std::mutex> lock(mMutex);
        const auto displayIt = mLayers.find(display);
        if (displayIt == mLayers.end()) {
            return;
        }
        for (auto& [layer, state] : displayIt->second) {
            (void)layer;
            if (state.forcedClient) {
                state.requestedType = kCompositionClient;
            }
        }
    }

    void onLayerDestroyed(uint64_t display, uint64_t layer) {
        std::lock_guard<std::mutex> lock(mMutex);
        const auto displayIt = mLayers.find(display);
        if (displayIt == mLayers.end()) {
            return;
        }
        displayIt->second.erase(layer);
        if (displayIt->second.empty()) {
            mLayers.erase(displayIt);
        }
    }

    void onDisplayDestroyed(uint64_t display) {
        std::lock_guard<std::mutex> lock(mMutex);
        mLayers.erase(display);
    }

    void reset() {
        std::lock_guard<std::mutex> lock(mMutex);
        mLayers.clear();
    }

   private:
    struct LayerState {
        int32_t requestedType = kCompositionInvalid;
        int32_t dataspace = 0;
        bool forcedClient = false;
    };

    mutable std::mutex mMutex;
    std::unordered_map<uint64_t, std::unordered_map<uint64_t, LayerState>> mLayers;
};

}  // namespace android::hardware::graphics::composer::huawei
