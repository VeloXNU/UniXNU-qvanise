#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSBoolean.h>
#include <sys/codesign.h>
#include <sys/proc.h>

namespace {
IOService *nt01WifiApiInterface;

struct Nt01WifiPreparedMemory {
    IOMemoryDescriptor *memory;
    IOReturn status;

    explicit Nt01WifiPreparedMemory(IOMemoryDescriptor *descriptor)
        : memory(descriptor), status(descriptor ? descriptor->prepare() : kIOReturnSuccess) {}

    ~Nt01WifiPreparedMemory() {
        if (memory && status == kIOReturnSuccess)
            memory->complete();
    }
};
}

class IO80211APIUserClient : public IOUserClient {
    OSDeclareDefaultStructors(IO80211APIUserClient);

public:
    IOReturn clientClose() APPLE_KEXT_OVERRIDE {
        terminate();
        return kIOReturnSuccess;
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                            IOExternalMethodDispatch *, OSObject *, void *) APPLE_KEXT_OVERRIDE {
        if (!nt01WifiClientEntitled(current_task()))
            return kIOReturnNotPermitted;
        int reqType = -1;
        char reqDir = '-';
        const IOReturn result = dispatchWifiApi(selector, arguments, &reqType, &reqDir);
        if (arguments) {
            const auto *input = arguments->structureInputDescriptor;
            const auto *output = arguments->structureOutputDescriptor;
            log(7, "wifi-net: native selector %u type=%d%c in=%llu out=%llu scalar=%u/%u async=%u rc=%x",
                selector, reqType, reqDir,
                static_cast<unsigned long long>(input ? input->getLength() : arguments->structureInputSize),
                static_cast<unsigned long long>(output ? output->getLength() : arguments->structureOutputSize),
                arguments->scalarInputCount, arguments->scalarOutputCount,
                static_cast<unsigned>(arguments->asyncWakePort != 0), result);
        }
        return result;
    }

    IOReturn dispatchWifiApi(uint32_t selector, IOExternalMethodArguments *arguments,
                             int *outReqType = nullptr, char *outReqDir = nullptr) {
        if (!arguments || arguments->scalarInputCount || arguments->scalarOutputCount ||
            arguments->asyncWakePort || arguments->structureVariableOutputData)
            return kIOReturnBadArgument;

        if (selector == 1 || selector == 5 || selector == 7) {
            if (arguments->structureInputSize || arguments->structureInputDescriptor ||
                !arguments->structureOutput || arguments->structureOutputSize != 1)
                return kIOReturnBadArgument;
            *static_cast<uint8_t *>(arguments->structureOutput) = selector == 1;
            return kIOReturnSuccess;
        }
        if (selector != 0 && selector != 6)
            return kIOReturnUnsupported;

        // The small and large Apple80211 API envelopes have an 8-byte
        // prefix, inline bytes, then the native Apple80211 ioctl header.
        const IOByteCount capacity = selector == 0 ? 0x3c00 : 0x3c000;
        const IOByteCount wireSize = 8 + capacity + sizeof(apple80211req);
        const auto *input = static_cast<const uint8_t *>(arguments->structureInput);
        auto *inputDescriptor = arguments->structureInputDescriptor;
        const IOByteCount inputSize = inputDescriptor ? inputDescriptor->getLength() : arguments->structureInputSize;
        if (inputSize != wireSize || (!input && !inputDescriptor))
            return kIOReturnBadArgument;
        const Nt01WifiPreparedMemory preparedInput(inputDescriptor);
        if (preparedInput.status)
            return preparedInput.status;

        uint32_t header[2];
        apple80211req request;
        if (inputDescriptor) {
            if (inputDescriptor->readBytes(0, header, sizeof(header)) != sizeof(header) ||
                inputDescriptor->readBytes(8 + capacity, &request, sizeof(request)) != sizeof(request))
                return kIOReturnBadArgument;
        } else {
            memcpy(header, input, sizeof(header));
            memcpy(&request, input + 8 + capacity, sizeof(request));
        }
        const bool set = header[0] == SIOCSA80211;
        const size_t inputBytes = header[1];
        if (outReqType) *outReqType = request.req_type;
        if (outReqDir) *outReqDir = set ? 'S' : 'G';
        if ((!set && header[0] != SIOCGA80211) ||
            (request.req_if_name[0] && (memcmp(request.req_if_name, "en0", 3) || request.req_if_name[3])) ||
            inputBytes > 0x3c00 || inputBytes > capacity || request.req_len > inputBytes)
            return kIOReturnBadArgument;

        auto *outputDescriptor = arguments->structureOutputDescriptor;
        const IOByteCount outputSize = outputDescriptor ? outputDescriptor->getLength() :
            arguments->structureOutputSize;
        // IO80211 probes the driver version with both input lengths zero and
        // a 384-byte structure output. For ordinary requests, the framework
        // puts the length in the envelope and leaves the ioctl length zero.
        const bool versionProbe = selector == 0 && !set && request.req_type == kDriverVersion &&
            !inputBytes && !request.req_len && outputSize == 0x180;
        if (versionProbe)
            request.req_len = outputSize;
        else if (!request.req_len)
            request.req_len = inputBytes;
        const size_t requestLimit = request.req_len;
        const size_t payloadBytes = versionProbe ? requestLimit : inputBytes;
        const bool scalarReply = !set && !requestLimit && outputSize == sizeof(request.req_val);
        if (!set && requestLimit &&
            (outputSize < requestLimit || (!outputDescriptor && !arguments->structureOutput)))
            return kIOReturnBadArgument;
        if (outputDescriptor && (set || outputSize > 0x3c000))
            return kIOReturnBadArgument;
        const Nt01WifiPreparedMemory preparedOutput(outputDescriptor);
        if (preparedOutput.status)
            return preparedOutput.status;
        auto *scratch = payloadBytes ? static_cast<uint8_t *>(IOMallocData(payloadBytes)) : nullptr;
        if (payloadBytes && !scratch)
            return kIOReturnNoMemory;
        IOReturn result = kIOReturnSuccess;
        if (scratch) {
            if (inputBytes) {
                if (inputDescriptor) {
                    if (inputDescriptor->readBytes(8, scratch, inputBytes) != inputBytes)
                        result = kIOReturnBadArgument;
                } else {
                    memcpy(scratch, input + 8, inputBytes);
                }
            } else {
                bzero(scratch, payloadBytes);
            }
        }
        if (!result) {
            request.req_kernel = 1;
            request.req_data = reinterpret_cast<user_addr_t>(scratch);
            result = apple80211(set, request);
            if (result) {
                const bool scanEnd = !set && result == EIO &&
                    (request.req_type == kScanResult || request.req_type == kBeaconScanCache);
                if (result == EOPNOTSUPP || result == ENOTSUP) {
                    static uint32_t seenUnsupported[2][32];
                    const unsigned t = static_cast<unsigned>(request.req_type);
                    const unsigned d = set ? 1u : 0u;
                    bool first = true;
                    if (t < 1024u) {
                        const uint32_t bit = 1u << (t & 31u);
                        first = (__atomic_fetch_or(&seenUnsupported[d][t >> 5], bit, __ATOMIC_RELAXED) & bit) == 0;
                    }
                    if (first) {
                        log(6, "wifi-net: unsupported native request %d %c bytes=%u rc=%d (not implemented on WCN7850/nativewifi)",
                            request.req_type, set ? 'S' : 'G', static_cast<unsigned>(requestLimit), result);
                    }
                } else if (!scanEnd && result != ENOENT) {
                    log(6, "wifi-net: native request %d %c bytes=%u rc=%d", request.req_type,
                        set ? 'S' : 'G', static_cast<unsigned>(requestLimit), result);
                } else {
                    log(7, "wifi-net: native request %d %c bytes=%u rc=%d", request.req_type,
                        set ? 'S' : 'G', static_cast<unsigned>(requestLimit), result);
                }
            }
            if (request.req_type == kAssociate || request.req_type == kAssociateResult)
                log(6, "wifi-net: native API association request %d returned %d",
                    request.req_type, result);
        }

        if (!set) {
            const void *reply = scalarReply ? static_cast<const void *>(&request.req_val) : scratch;
            const size_t replyLimit = scalarReply ? sizeof(request.req_val) : requestLimit;
            const size_t replyBytes = result ? 0 : (scalarReply || request.req_len >= replyLimit ?
                replyLimit : request.req_len);
            if (replyBytes) {
                if (outputDescriptor) {
                    if (outputDescriptor->writeBytes(0, reply, replyBytes) != replyBytes)
                        result = kIOReturnBadArgument;
                } else if (arguments->structureOutput) {
                    memcpy(arguments->structureOutput, reply, replyBytes);
                } else {
                    result = kIOReturnBadArgument;
                }
            }
            if (outputDescriptor)
                arguments->structureOutputDescriptorSize = result ? 0 : replyBytes;
            else
                arguments->structureOutputSize = result ? 0 : replyBytes;
        }
        if (scratch) {
            if (inputBytes) {
                volatile uint8_t *clear = scratch;
                for (size_t i = 0; i < payloadBytes; ++i)
                    clear[i] = 0;
            }
            IOFreeData(scratch, payloadBytes);
        }
        return result;
    }

    static bool nt01WifiClientEntitled(task_t task) {
        OSObject *entitlement = copyClientEntitlement(task, "com.apple.wifi.manager-access");
        const auto *allowed = OSDynamicCast(OSBoolean, entitlement);
        const bool permitted = allowed && allowed->isTrue();
        if (entitlement)
            entitlement->release();
        return permitted;
    }
};
OSDefineMetaClassAndStructors(IO80211APIUserClient, IOUserClient);

extern "C" bool nt01WifiApiMayOpenService(IOService *service, task_t task, uint32_t type)
{
    if (type != 0 || !service ||
        service != __atomic_load_n(&nt01WifiApiInterface, __ATOMIC_ACQUIRE))
        return false;

    // CodeDirectory hash of /usr/sbin/wifid in the mounted 24A446 system image.
    constexpr uint8_t stockWifid[CS_CDHASH_LEN] = {
        0x3a, 0xe5, 0xd0, 0x09, 0x80, 0x44, 0xce, 0xc3, 0x99, 0x23,
        0x04, 0x69, 0xf8, 0x3d, 0x1a, 0x24, 0x1f, 0xe9, 0xfd, 0x26,
    };
    const uint8_t *hash = cs_get_cdhash(current_proc());
    if (!hash || memcmp(hash, stockWifid, sizeof(stockWifid)) != 0 ||
        !IO80211APIUserClient::nt01WifiClientEntitled(task))
        return false;
    log(6, "wifi-net: native API service opened by the stock wifid identity");
    return true;
}
