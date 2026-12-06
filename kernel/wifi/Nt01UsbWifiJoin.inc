#include "Nt01UsbTouch.h"

namespace {
enum Nt01UsbJoinState : unsigned { JoinIdle, JoinReserved, JoinQueued };
unsigned nt01UsbJoinState;
bool nt01UsbJoinReady;
Nt01UsbWifiJoin nt01UsbJoin;
uint64_t nt01UsbScanDeadline;
uint64_t nt01UsbNextCandidateCheck;
bool nt01UsbJoinTracing;
uint32_t nt01UsbLastState, nt01UsbLastOperation, nt01UsbLastControlStatus;

uint32_t nt01UsbJoinAkm(const nw_bss_info &candidate)
{
    const size_t total = candidate.ie_len < sizeof(candidate.ie) ? candidate.ie_len : sizeof(candidate.ie);
    for (size_t offset = 0; offset + 2 <= total;) {
        const uint8_t id = candidate.ie[offset], length = candidate.ie[offset + 1];
        offset += 2;
        if (length > total - offset)
            break;
        if (id == 48 && length >= 12) {
            const uint8_t *rsn = candidate.ie + offset;
            const size_t pairs = rsn[6] | (unsigned(rsn[7]) << 8);
            const size_t start = 8 + 4 * pairs;
            if (start + 2 > length)
                return 0;
            const size_t count = rsn[start] | (unsigned(rsn[start + 1]) << 8);
            if (count > (length - start - 2) / 4)
                return 0;
            uint32_t mask = 0;
            for (size_t i = 0; i < count; ++i) {
                const uint8_t *suite = rsn + start + 2 + i * 4;
                if (!suite[0] && suite[1] == 0x0f && suite[2] == 0xac && suite[3] < 32)
                    mask |= 1u << suite[3];
            }
            return mask;
        }
        offset += length;
    }
    return 0;
}

void nt01UsbJoinComplete(int result)
{
    nt01_usb_join_clear(&nt01UsbJoin, sizeof(nt01UsbJoin));
    nt01UsbScanDeadline = 0;
    nt01UsbNextCandidateCheck = 0;
    __atomic_store_n(&nt01UsbJoinState, JoinIdle, __ATOMIC_RELEASE);
    kprintf("NT01_WIFI_USB_JOIN requested=%d\n", result);
}

void nt01UsbWifiJoinPoll()
{
    if (__atomic_load_n(&nt01UsbJoinState, __ATOMIC_ACQUIRE) != JoinQueued && !nt01UsbJoinTracing)
        return;
    nw_control_stats session{};
    nw_wifi_control_stats_get(&session);
    if (nt01UsbJoinTracing) {
        nw_wifi_status status{};
        nw_wifi_status_get(&status);
        if (status.state != nt01UsbLastState || session.last_operation != nt01UsbLastOperation ||
            session.last_status != nt01UsbLastControlStatus) {
            kprintf("NT01_WIFI_USB_JOIN state=%u result=%d op=%u control=%u\n",
                    status.state, status.result, session.last_operation, session.last_status);
            nt01UsbLastState = status.state;
            nt01UsbLastOperation = session.last_operation;
            nt01UsbLastControlStatus = session.last_status;
        }
        if (status.state == NW_STA_IDLE || status.state == NW_STA_UP)
            nt01UsbJoinTracing = false;
    }
    if (__atomic_load_n(&nt01UsbJoinState, __ATOMIC_ACQUIRE) != JoinQueued)
        return;
    if (!session.active_session)
        return;
    const uint64_t now = pNow();
    if (now < nt01UsbNextCandidateCheck)
        return;
    nt01UsbNextCandidateCheck = now + 250;
    const auto &join = nt01UsbJoin;
    nw_bss_info best{};
    const int count = nw_wifi_bss_count();
    for (int i = 0; i < count; ++i) {
        nw_bss_info candidate{};
        if (!nw_wifi_bss_get(i, &candidate) && candidate.age_ms < 60000 &&
            candidate.ssid_len == join.ssidBytes && !memcmp(candidate.ssid, join.bytes, join.ssidBytes) &&
            (!best.ssid_len || candidate.signal_dbm > best.signal_dbm))
            best = candidate;
    }
    if (!best.ssid_len) {
        if (!nt01UsbScanDeadline) {
            constexpr uint32_t channels[] = {2412, 2417, 2422, 2427, 2432, 2437, 2442, 2447,
                                              2452, 2457, 2462, 2467, 2472, 5180, 5200, 5220,
                                              5240, 5745, 5765, 5785, 5805, 5825};
            const int result = nw_wifi_scan_frequencies(join.bytes, join.ssidBytes, channels,
                                                        sizeof(channels) / sizeof(*channels));
            if (result)
                nt01UsbJoinComplete(result);
            else
                nt01UsbScanDeadline = now + 15000;
        } else if (now >= nt01UsbScanDeadline) {
            kprintf("NT01_WIFI_USB_JOIN scan timeout cached=%d\n", count);
            nt01UsbJoinComplete(-2);
        }
        return;
    }
    kprintf("NT01_WIFI_USB_JOIN candidate frequency=%u rssi=%d akm=%x\n",
            best.freq_mhz, best.signal_dbm, nt01UsbJoinAkm(best));
    const int result = nw_wifi_connect(join.bytes, join.ssidBytes, best.bssid,
        reinterpret_cast<const char *>(join.bytes + join.ssidBytes), join.keyBytes);
    nt01UsbJoinTracing = result == 0;
    nt01UsbLastState = UINT32_MAX;
    nt01UsbJoinComplete(result);
}
}

extern "C" int nt01_usb_wifi_join_reserve(const Nt01UsbWifiJoin *join)
{
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("nt01-live-touch", &enabled, sizeof(enabled)) || enabled != 1 ||
        !__atomic_load_n(&nt01UsbJoinReady, __ATOMIC_ACQUIRE))
        return -1;
    unsigned idle = JoinIdle;
    if (!__atomic_compare_exchange_n(&nt01UsbJoinState, &idle, JoinReserved,
                                     false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return 0;
    nt01UsbJoin = *join;
    return 1;
}

extern "C" void nt01_usb_wifi_join_finish(int committed)
{
    if (!committed)
        nt01_usb_join_clear(&nt01UsbJoin, sizeof(nt01UsbJoin));
    __atomic_store_n(&nt01UsbJoinState, committed ? JoinQueued : JoinIdle, __ATOMIC_RELEASE);
    if (committed)
        sheng_wifi_wake();
}
