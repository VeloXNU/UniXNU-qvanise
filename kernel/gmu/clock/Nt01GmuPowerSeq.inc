static void handshakePhase(unsigned);
extern "C" bool nt01_enter_gpu_ddr();
extern "C" bool nt01_leave_gpu_ddr();
extern "C" void nt01_bcm_boot_votes(uint32_t*);
struct SeqLease {
    IOMemoryMap *v=nullptr;
    volatile uint32_t *p=nullptr;
    ~SeqLease(){if(v)v->release();}
    bool open(IOService *nub,unsigned idx,unsigned start,unsigned n,uint64_t pa){
        auto mem=nub->getDeviceMemoryWithIndex(idx);
        if(!mem || mem->getLength()!=4096)return false;
        IOSubMemoryDescriptor *part=IOSubMemoryDescriptor::withSubRange(mem,start,n,kIODirectionInOut);
        v=part?part->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
        if(part)part->release();
        if(!v || v->getPhysicalAddress()!=pa || v->getLength()!=n || !v->getVirtualAddress())return false;
        p=reinterpret_cast<volatile uint32_t*>(v->getVirtualAddress());return true;
    }
};
template<class Ready> static void withPowerSequencers(IOService *nub,volatile uint32_t *cm3,uint32_t *e,Ready ready){
    uint32_t *s=seqObservation;bzero(s,57*sizeof(*s));s[0]=1;s[1]=loadGpuClock(cm3);s[2]=loadGpuClock(cm3+0x1c);
    if(s[1]!=1 || (s[2]&511))return;
    SeqLease rs,pd;
    if(!rs.open(nub,3,0,0x564,0x3d50000) || !pd.open(nub,4,0x500,0x24,0xb284500))return;
    constexpr uint16_t at[]={4,18,340,341,342,343,344};
    constexpr uint32_t want[]={1u<<24,0x80000021,0xeaaae5a0,0xe1a1ebab,0xa2e0a581,0xecac82e2,0x0020edad};
    s[0]=2;
    s[3]=loadGpuClock(rs.p+257);s[4]=loadGpuClock(pd.p+8);s[5]=loadGpuClock(pd.p);
    for(unsigned j=0;j<7;j++)s[6+j]=loadGpuClock(rs.p+at[j]);
    s[13]=loadGpuClock(rs.p+13);s[14]=loadGpuClock(rs.p+15);s[15]=loadGpuClock(rs.p+17);
    if(s[3] || s[4] || s[5]!=0x101 || s[13]!=0x82204514 || s[14]!=0x82204510 || s[15]!=0x82204520)return;
    for(unsigned j=0;j<7;j++)if(s[6+j] && s[6+j]!=want[j])return;
    if(loadGpuClock(cm3)!=1 || loadGpuClock(rs.p+257))return;
    s[0]=3;
    // The start address is already zero. Apply the vendor's exact PDC enable
    // write. Record bits as exposed, including any hardwired capability bits.
    write(pd.p,0x80000001);s[16]=loadGpuClock(pd.p);
    if(loadGpuClock(rs.p+257) || loadGpuClock(cm3)!=1)keep(e,50);
    for(unsigned j=0;j<7;j++){
        if(s[6+j]!=want[j])write(rs.p+at[j],want[j]);
        s[17+j]=loadGpuClock(rs.p+at[j]);
        if(s[17+j]==want[j])s[24]|=1u<<j;
    }
    // Hidden command address fields are already populated by this board;
    // retain them across the entire clocked interval.
    s[25]=loadGpuClock(rs.p+13);s[26]=loadGpuClock(rs.p+15);s[27]=loadGpuClock(rs.p+17);
    s[28]=loadGpuClock(rs.p+257);
    if(s[28] || loadGpuClock(cm3)!=1)keep(e,51);
    // Cold boot is deliberately not released until the other owned dependencies
    // are live. Exercise the normal HFI allocation/config inside this lease.
    if(nt01_enter_gpu_ddr()){
        ready();
        bool released=nt01_leave_gpu_ddr();uint32_t detail[16]{};nt01_bcm_boot_votes(detail);handshakeObservation[48]=detail[1];handshakeObservation[49]=detail[9];handshakeObservation[50]=detail[10];handshakePhase(released?27:63);if(!released)keep(e,63);
    }else{
        uint32_t detail[16]{};nt01_bcm_boot_votes(detail);
        if(detail[11])keep(e,65);
    }
    s[29]=loadGpuClock(rs.p+257);s[30]=loadGpuClock(cm3);
    if(s[29] || s[30]!=1)keep(e,52);
    for(unsigned n=7;n>0;n--){unsigned j=n-1;
        if(s[6+j]!=want[j])write(rs.p+at[j],s[6+j]);
        s[31+j]=loadGpuClock(rs.p+at[j]);
        if(s[31+j]==s[6+j])s[38]|=1u<<j;
    }
    write(pd.p,s[5]);s[39]=loadGpuClock(pd.p);
    s[40]=loadGpuClock(rs.p+13);s[41]=loadGpuClock(rs.p+15);s[42]=loadGpuClock(rs.p+17);
    s[43]=loadGpuClock(rs.p+257);s[44]=loadGpuClock(cm3);s[45]=loadGpuClock(cm3+0x1c);
    if(s[38]!=127 || s[39]!=s[5] || s[40]!=s[13] || s[41]!=s[14] || s[42]!=s[15] || s[43] || s[44]!=1 || (s[45]&511))keep(e,53);
    s[0]=4;
}
