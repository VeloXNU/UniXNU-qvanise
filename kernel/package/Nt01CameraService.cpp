// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include "Nt01CameraAbi.h"

class Nt01Camera : public IOService {
    OSDeclareDefaultStructors(Nt01Camera)
public:
    bool startCamera() {
        setProperty("NativeSandboxGrantProcess", "cameracaptured,mediaserverd");
        setProperty("IOUserClientClass", "Nt01CameraUserClient");
        registerService();
        return true;
    }
};
OSDefineMetaClassAndStructors(Nt01Camera, IOService)

class Nt01CameraUserClient : public IOUserClient {
    OSDeclareDefaultStructors(Nt01CameraUserClient)
    task_t owner = nullptr;
public:
    bool initWithTask(task_t task, void *security, UInt32 type, OSDictionary *properties) override {
        if (!IOUserClient::initWithTask(task, security, type, properties)) return false;
        owner = task;
        return true;
    }
    bool start(IOService *provider) override {
        if (!OSDynamicCast(Nt01Camera, provider) || !IOUserClient::start(provider)) return false;
        IOLog("NT01_CAM_UC open\n");
        kprintf("NT01_CAM_UC open\n");
        nt01_cam_uc_open();
        return true;
    }
    IOReturn clientClose() override {
        nt01_cam_uc_close();
        IOLog("NT01_CAM_UC close\n");
        terminate();
        return kIOReturnSuccess;
    }
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override {
        IOBufferMemoryDescriptor *m = nt01_cam_uc_memory(type);
        if (!m) return kIOReturnBadArgument;
        *options = 0;
        *memory = m;  // caller consumes retained reference
        return kIOReturnSuccess;
    }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch, OSObject *target,
                            void *reference) override {
        (void)dispatch;
        (void)target;
        (void)reference;
        if (!args) return kIOReturnBadArgument;

        switch (selector) {
        case kNt01CamSelStart: {
            if (args->scalarInputCount != 2 || args->scalarOutputCount < 8 || !args->scalarOutput) {
                return kIOReturnBadArgument;
            }
            uint64_t out[8]{};
            const int rc = nt01_cam_uc_start(
                static_cast<uint32_t>(args->scalarInput[0]),
                static_cast<uint32_t>(args->scalarInput[1]),
                out);
            if (rc != 0) return kIOReturnNotReady;
            for (unsigned i = 0; i < 8; ++i) args->scalarOutput[i] = out[i];
            args->scalarOutputCount = 8;
            return kIOReturnSuccess;
        }
        case kNt01CamSelStop: {
            if (args->scalarInputCount != 0) return kIOReturnBadArgument;
            (void)nt01_cam_uc_stop();
            args->scalarOutputCount = 0;
            return kIOReturnSuccess;
        }
        case kNt01CamSelAcquireFrame: {
            if (args->scalarInputCount != 1 || args->scalarOutputCount < 8 || !args->scalarOutput) {
                return kIOReturnBadArgument;
            }
            uint64_t out[8]{};
            const int rc = nt01_cam_uc_acquire(static_cast<uint32_t>(args->scalarInput[0]), out);
            if (rc == 1) return kIOReturnTimeout;
            if (rc != 0) return kIOReturnNotReady;
            for (unsigned i = 0; i < 8; ++i) args->scalarOutput[i] = out[i];
            args->scalarOutputCount = 8;
            return kIOReturnSuccess;
        }
        case kNt01CamSelReleaseFrame: {
            if (args->scalarInputCount != 1) return kIOReturnBadArgument;
            const int rc = nt01_cam_uc_release(static_cast<uint32_t>(args->scalarInput[0]));
            args->scalarOutputCount = 0;
            return rc == 0 ? kIOReturnSuccess : kIOReturnBadArgument;
        }
        case kNt01CamSelSetExposure: {
            if (args->scalarInputCount != 3) return kIOReturnBadArgument;
            const int rc = nt01_cam_uc_set_exposure(
                static_cast<uint32_t>(args->scalarInput[0]),
                static_cast<uint32_t>(args->scalarInput[1]),
                static_cast<uint32_t>(args->scalarInput[2]));
            args->scalarOutputCount = 0;
            return rc == 0 ? kIOReturnSuccess : kIOReturnNotReady;
        }
        case kNt01CamSelGetStatus: {
            if (args->scalarOutputCount < 6 || !args->scalarOutput) return kIOReturnBadArgument;
            uint64_t out[6]{};
            nt01_cam_uc_get_status(out);
            for (unsigned i = 0; i < 6; ++i) args->scalarOutput[i] = out[i];
            args->scalarOutputCount = 6;
            return kIOReturnSuccess;
        }
        case kNt01CamSelLog: {
            if (!args->structureInput || args->structureInputSize == 0 || args->structureInputSize > 240) {
                return kIOReturnBadArgument;
            }
            char msg[244]{};
            const uint32_t len = args->structureInputSize;
            memcpy(msg, args->structureInput, len);
            msg[len] = '\0';
            nt01_cam_uc_log(msg);
            args->scalarOutputCount = 0;
            return kIOReturnSuccess;
        }
        default:
            return kIOReturnUnsupported;
        }
    }
};
OSDefineMetaClassAndStructors(Nt01CameraUserClient, IOUserClient)

extern "C" void nt01_camera_service_start(void) {
    Nt01Camera *cam = OSTypeAlloc(Nt01Camera);
    if (!cam || !cam->init() || !cam->attach(IOService::getPlatform())) {
        if (cam) cam->release();
        IOLog("NT01_CAM_SVC attach failed\n");
        return;
    }
    if (!cam->start(IOService::getPlatform()) || !cam->startCamera()) {
        cam->detach(IOService::getPlatform());
        cam->release();
        IOLog("NT01_CAM_SVC start failed\n");
        return;
    }
    IOLog("NT01_CAM_SVC ready\n");
    kprintf("NT01_CAM_SVC ready\n");
    cam->release();  // platform attachment holds the service
}
