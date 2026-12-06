static bool firmwareRangeRole(uint32_t address,uint32_t requested,unsigned &permissions){
    constexpr uint32_t starts[]={0x4000,0x100000,0x200000,0x300000,0x60000000,0x60001000};
    constexpr uint32_t sizes[]={77808,109432,76928,150520,4096,4096};
    for(unsigned i=0;i<6;i++)if(address==starts[i] && requested==sizes[i]){
        permissions=i==0 ? ArmSmmu4KRead|ArmSmmu4KExecute|ArmSmmu4KPrivileged : ArmSmmu4KRead|ArmSmmu4KWrite|ArmSmmu4KPrivileged;
        return true;
    }
    return false;
}
