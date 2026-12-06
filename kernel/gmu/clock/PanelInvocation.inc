// The display root is a boot-lived IOService. All hardware work belongs to the
// synchronous caller currently holding the per-device submission token.
namespace {
struct PanelInvocation {
    Nt01Panel::Request *request;
    uint32_t expectedScan;
    IOReturn result;
    uint32_t held,released,powerResult;
    uint32_t iface[64],scan[128],pipes[112],domain[32],row[32];
};
PanelInvocation currentCallStorage{};
thread_t panelOwnerThread, fixtureThread;
IOService *panelFramebuffer;
uint32_t panelReadyTag, panelShown=0xe3940000,actualOffers;
bool panelUncertain;
unsigned panelBusy;
PanelInvocation *currentPanelCall(){
    return (__atomic_load_n(&panelOwnerThread,__ATOMIC_ACQUIRE)==current_thread())?&currentCallStorage:nullptr;
}
}
