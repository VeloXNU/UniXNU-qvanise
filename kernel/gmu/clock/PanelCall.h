#pragma once
#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>
namespace Nt01Panel {
enum class RequestKind : unsigned { ReadyFamilySurface=1, Restore=2, BootstrapDefault=3, BootstrapPrivate=4 };
struct Request {
    RequestKind kind;
    OSObject *surface;
    IOMemoryDescriptor *descriptor;
    uint32_t expectedFence;
    uint32_t completedFence;
    uint64_t descriptorPitch;
    bool touched=false;
    bool restored=false;
    uint32_t beforeEdge=0,afterEdge=0,firstPipe=0,secondPipe=0;
};
}
extern "C" IOReturn nt01_framebuffer_submit(IOService *,Nt01Panel::Request *);
extern "C" bool nt01_framebuffer_eligible(IOService *);
extern "C" void nt01_panel_publish_framebuffer(IOService *);
extern "C" void nt01_panel_unpublish_framebuffer(IOService *);
