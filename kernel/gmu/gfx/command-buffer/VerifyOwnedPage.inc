static bool verifyOwnedPage(const Scratch::Walk &w,bool upper,uint64_t va,uint64_t pa,unsigned permissions,uint64_t &root,uint64_t &leaf) {
    if(!w.io || !w.arena || !w.config || w.arena->upper_region!=unsigned(upper) ||
       !w.arena->pages || !w.arena->pages->find || !w.io->read64) return false;
    const auto *meta=upper?w.config->upper_tables:w.config->lower_tables;
    if(!meta || meta->start_level>3 || w.arena->config.table_physical!=meta->root_physical)return false;
    ArmSmmu4KProgramResult pre{},post{};
    if(ArmSmmu4KObserveOwnedContext(w.io,w.bank,w.config,&pre)!=ArmSmmu4KSuccess || !pre.enabled)return false;
    const size_t ttbr=pre.context_offset+(upper?0x28:0x20);
    const uint64_t mask=UINT64_C(0x0000fffffffff000);
    uint64_t entry=0;
    if(w.io->read64(w.io->cookie,ttbr,&entry))return false;
    root=entry&mask;
    if(root!=meta->root_physical)return false;
    uint64_t table=root;
    for(unsigned level=meta->start_level;level<=3;level++){
        auto page=w.arena->pages->find(w.arena->pages->cookie,table);
        if(!page)return false;
        const unsigned shift=12+9*(3-level);
        const uint64_t relative=va & ((UINT64_C(1)<<w.arena->config.input_bits)-1);
        entry=page[(relative>>shift)&511u];
        if(level==3){leaf=entry;break;}
        if((entry&~mask)!=3)return false;
        table=entry&mask;
    }
    const uint64_t accessBits=(permissions&ArmSmmu4KPrivileged?0u:0x40u) |
                              (permissions&ArmSmmu4KWrite?0u:0x80u);
    const uint64_t expected=pa|(UINT64_C(3)<<53)|0xe03u|accessBits;
    return leaf==expected && ArmSmmu4KObserveOwnedContext(w.io,w.bank,w.config,&post)==ArmSmmu4KSuccess &&
           post.enabled && pre.context_offset==post.context_offset;
}
