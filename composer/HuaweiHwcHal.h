//
// SPDX-FileCopyrightText: The LineageOS Project
// SPDX-License-Identifier: Apache-2.0
//

#pragma once

#include <cstdint>
#include <vector>

#include <composer-passthrough/2.2/HwcHal.h>
#include <system/graphics-base-v1.0.h>

#include "HdrClientPolicy.h"

namespace android::hardware::graphics::composer::huawei {

static_assert(kTransferMask == HAL_DATASPACE_TRANSFER_MASK);
static_assert(kTransferSt2084 == HAL_DATASPACE_TRANSFER_ST2084);
static_assert(kTransferHlg == HAL_DATASPACE_TRANSFER_HLG);
static_assert(kDataspaceV0Srgb == HAL_DATASPACE_V0_SRGB);

static_assert(kCompositionInvalid == HWC2_COMPOSITION_INVALID);
static_assert(kCompositionClient == HWC2_COMPOSITION_CLIENT);
static_assert(kCompositionDevice == HWC2_COMPOSITION_DEVICE);
static_assert(kCompositionSideband == HWC2_COMPOSITION_SIDEBAND);

class HuaweiHwcHal : public android::hardware::graphics::composer::V2_2::passthrough::HwcHal {
   public:
    using Base = android::hardware::graphics::composer::V2_2::passthrough::HwcHal;
    using Display = android::hardware::graphics::composer::V2_1::Display;
    using Error = android::hardware::graphics::composer::V2_1::Error;
    using IComposerClient = android::hardware::graphics::composer::V2_2::IComposerClient;
    using Layer = android::hardware::graphics::composer::V2_1::Layer;
    using V21IComposerClient = android::hardware::graphics::composer::V2_1::IComposerClient;

    Error setLayerCompositionType(Display display, Layer layer, int32_t type) override {
        const auto action = mHdrPolicy.onSetLayerCompositionType(display, layer, type);
        return Base::setLayerCompositionType(display, layer, action.forwardedType);
    }

    Error setLayerDataspace(Display display, Layer layer, int32_t dataspace) override {
        const auto action = mHdrPolicy.onSetLayerDataspace(display, layer, dataspace);
        const Error err = Base::setLayerDataspace(display, layer, action.forwardedDataspace);
        if (err == Error::NONE && action.updateCompositionType) {
            return Base::setLayerCompositionType(display, layer, action.forwardedCompositionType);
        }
        return err;
    }

    Error setLayerPerFrameMetadata(
            Display display, Layer layer,
            const std::vector<IComposerClient::PerFrameMetadata>& metadata) override {
        if (mHdrPolicy.shouldSuppressPerFrameMetadata(display, layer)) {
            return Error::NONE;
        }
        return Base::setLayerPerFrameMetadata(display, layer, metadata);
    }

    Error acceptDisplayChanges(Display display) override {
        const Error err = Base::acceptDisplayChanges(display);
        if (err == Error::NONE) {
            mHdrPolicy.onAcceptDisplayChanges(display);
        }
        return err;
    }

    Error presentDisplay(Display display, int32_t* outPresentFence, std::vector<Layer>* outLayers,
                         std::vector<int32_t>* outReleaseFences) override {
        if (mHdrPolicy.hasPendingForcedClientChanges(display)) {
            return Error::NOT_VALIDATED;
        }
        return Base::presentDisplay(display, outPresentFence, outLayers, outReleaseFences);
    }

    Error destroyVirtualDisplay(Display display) override {
        const Error err = Base::destroyVirtualDisplay(display);
        mHdrPolicy.onDisplayDestroyed(display);
        return err;
    }

    void unregisterEventCallback() override {
        Base::unregisterEventCallback();
        mHdrPolicy.reset();
    }

    Error validateDisplay(Display display, std::vector<Layer>* outChangedLayers,
                          std::vector<V21IComposerClient::Composition>* outCompositionTypes,
                          uint32_t* outDisplayRequestMask, std::vector<Layer>* outRequestedLayers,
                          std::vector<uint32_t>* outRequestMasks) override {
        const Error err = Base::validateDisplay(display, outChangedLayers, outCompositionTypes,
                                                outDisplayRequestMask, outRequestedLayers,
                                                outRequestMasks);
        if (err != Error::NONE) {
            return err;
        }

        std::vector<int32_t> mergedTypes;
        mergedTypes.reserve(outCompositionTypes->size());
        for (const auto type : *outCompositionTypes) {
            mergedTypes.push_back(static_cast<int32_t>(type));
        }

        mHdrPolicy.mergeChangedCompositionTypes(display, *outChangedLayers, mergedTypes);

        outCompositionTypes->resize(mergedTypes.size());
        for (size_t i = 0; i < mergedTypes.size(); ++i) {
            (*outCompositionTypes)[i] =
                    static_cast<V21IComposerClient::Composition>(mergedTypes[i]);
        }
        return Error::NONE;
    }

   protected:
    void onLayerDestroyed(Display display, Layer layer) override {
        mHdrPolicy.onLayerDestroyed(display, layer);
    }

   private:
    HdrClientPolicy mHdrPolicy;
};

}  // namespace android::hardware::graphics::composer::huawei
