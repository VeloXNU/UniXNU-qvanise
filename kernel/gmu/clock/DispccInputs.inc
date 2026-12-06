// Strictly verify the three variable-width specifiers and both regulator links
// before the existing bound GCC service can read the iface branch vote.
static bool boardInput(const char *path, const char *expectedSource, uint32_t handle)
{
    if (!handle) return false;
    IORegistryEntry *entry = IORegistryEntry::fromPath(path, gIODTPlane);
    if (!entry) return false;
    uint32_t physicalHandle = 0, alias = 0;
    OSData *source = OSDynamicCast(OSData, entry->getProperty("nt01,source-path"));
    const size_t size = strlen(expectedSource) + 1;
    const bool match = source && source->getLength() == size &&
        !memcmp(source->getBytesNoCopy(), expectedSource, size) &&
        copyValue(entry, "phandle", physicalHandle) && physicalHandle == handle &&
        copyValue(entry, "AAPL,phandle", alias) && alias == handle;
    entry->release();
    return match;
}

static bool dispccInputs(IOService *dispcc, uint32_t gcc)
{
    uint32_t clocks[5] = {}, mm = 0, mx = 0;
    return dispcc && OSDynamicCast(IOPlatformDevice, dispcc) &&
        !strcmp(dispcc->getName(), "nt01-dispcc") &&
        same(dispcc, "compatible", "qcom,pineapple-dispcc\0syscon") &&
        same(dispcc, "nt01,source-path", "/soc/clock-controller@af00000") &&
        same(dispcc, "clock-names", "bi_tcxo\0sleep_clk\0iface") &&
        copyValue(dispcc, "clocks", clocks) && clocks[1] == 0 && clocks[3] == gcc && clocks[4] == 17 &&
        copyValue(dispcc, "vdd_mm-supply", mm) && copyValue(dispcc, "vdd_mxa-supply", mx) &&
        boardInput("/arm-io/nt01-rpmh-clock", "/soc/rsc@17a00000/drv@2/clock-controller", clocks[0]) &&
        boardInput("/arm-io/nt01-sleep-clock", "/soc/clocks/sleep_clk", clocks[2]) &&
        boardInput("/arm-io/nt01-mmcx", "/soc/rsc@17a00000/drv@2/rpmh-regulator-mmcxlvl/regulator-pm-v8-s1-level", mm) &&
        boardInput("/arm-io/nt01-mx", "/soc/rsc@17a00000/drv@2/rpmh-regulator-mxlvl/regulator-pm-v8-s3-level", mx);
}
