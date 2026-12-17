//
// SPDX-FileCopyrightText: The LineageOS Project
// SPDX-License-Identifier: Apache-2.0
//

#include <cerrno>
#include <memory>

#include <android/hardware/graphics/composer/2.2/IComposer.h>
#include <binder/ProcessState.h>
#include <composer-passthrough/2.2/HwcLoader.h>
#include <hidl/HidlTransportSupport.h>
#include <log/log.h>
#include <sched.h>

#include "HuaweiHwcHal.h"

using android::hardware::graphics::composer::V2_2::IComposer;
using android::hardware::graphics::composer::V2_2::hal::ComposerHal;
using android::hardware::graphics::composer::V2_2::passthrough::HwcLoader;
using android::hardware::graphics::composer::huawei::HuaweiHwcHal;

namespace {

class HuaweiHwcLoader : public HwcLoader {
   public:
    static IComposer* load() {
        const hw_module_t* module = loadModule();
        if (!module) {
            return nullptr;
        }

        bool adapted = false;
        hwc2_device_t* device = openDeviceWithAdapter(module, &adapted);
        if (!device) {
            return nullptr;
        }

        auto hal = std::make_unique<HuaweiHwcHal>();
        if (!hal->initWithDevice(std::move(device), !adapted)) {
            return nullptr;
        }

        ALOGI("Huawei Composer 2.2 HAL loaded (HDR CLIENT tonemapping policy active)");
        return createComposer(std::unique_ptr<ComposerHal>(std::move(hal))).release();
    }
};

}  // namespace

int main() {
    // the conventional HAL might start binder services
    android::ProcessState::initWithDriver("/dev/vndbinder");
    android::ProcessState::self()->setThreadPoolMaxThreadCount(4);
    android::ProcessState::self()->startThreadPool();

    // same as SF main thread
    struct sched_param param = {0};
    param.sched_priority = 2;
    if (sched_setscheduler(0, SCHED_FIFO | SCHED_RESET_ON_FORK, &param) != 0) {
        ALOGE("Couldn't set SCHED_FIFO: %d", errno);
    }

    android::hardware::configureRpcThreadpool(4, true /* will join */);

    android::sp<IComposer> composer = HuaweiHwcLoader::load();
    if (composer == nullptr) {
        return 1;
    }
    if (composer->registerAsService() != android::NO_ERROR) {
        ALOGE("failed to register service");
        return 1;
    }

    android::hardware::joinRpcThreadpool();

    ALOGE("service is terminating");
    return 1;
}
