// SPDX-License-Identifier: MIT
// Reuse the pinned driver's batch builders. This harness only emits host-side PM4.
#define main unused_v59_test_main
#include "pm4_a740_test.cpp"
#undef main

using namespace nm::pm4;
struct Tail {
    bool color=false, resolve=false, flush=false, drain=false, idle=false, wm=false, wi=false, f7=false;
    unsigned blits=0;
};
static Tail inspect(const uint32_t *words, size_t count) {
    Tail t{};
    for (size_t i=0; i<count;) {
        const uint32_t h=words[i++], type=h>>28, op=(h>>16)&127;
        assert(type==4 || type==7);
        const size_t payload=type==4 ? h&127 : h&0x3fff;
        assert(payload<=count-i);
        if (type==7 && op==CP_BLIT) {
            unsigned n=t.blits;
            t=Tail{}; t.blits=n+1;
        } else if (type==7 && op==CP_EVENT_WRITE7 && payload && t.blits) {
            const unsigned ev=words[i]&255u;
            if(ev==CCU_CLEAN_COLOR)t.color=true;
            if(ev==CCU_RESOLVE_CLEAN)t.resolve=true;
            if(ev==CACHE_FLUSH7)t.f7=true;
            if(ev==CACHE_FLUSH7 && t.resolve && t.color)t.flush=true;
        } else if(type==7 && op==CP_WAIT_MEM_WRITES && t.blits) {
            t.wm=true;
            if(t.flush)t.drain=true;
        } else if(type==7 && op==CP_WAIT_FOR_IDLE && t.blits) {
            t.wi=true;
            if(t.drain)t.idle=true;
        }
        i+=payload;
    }
    return t;
}
static void check(const char *label, const SegmentedBatch &b, size_t index, bool fixed) {
    const auto &s=b.segments.at(index);
    assert(s.flags & NM_IB_SEG_CONTAINS_BLIT);
    const auto r=inspect(b.words.data()+s.word_offset,s.word_count);
    printf("%s cp_blit=%u color=%d resolve=%d flush7=%d wmw=%d wfi=%d ordered=%d\n",
           label,r.blits,r.color,r.resolve,r.f7,r.wm,r.wi,r.idle);
    assert(r.blits && (!fixed || r.idle));
}
static void readback(bool fixed) {
    const std::vector<NmResourceDescriptor> resources = {
        make_res(1,NM_RES_BUFFER,0x00000001A3000000ULL,8192,1),
        make_res(2,NM_RES_TEXTURE_2D,0x00000001A3100000ULL,4096,1,
                 NM_FMT_RGBA8_UNORM,32,32,128,NM_LAYOUT_LINEAR),
    };
    NmBufferTextureCopyPayload cp{};
    cp.buf_va=resources[0].gpu_addr.va;
    cp.tex_va=resources[1].gpu_addr.va;
    cp.buf_bytes_per_row=256; cp.tex_bytes_per_row=128; cp.tex_size_bytes=4096;
    cp.tex_width=cp.copy_width=32; cp.tex_height=cp.copy_height=32;
    cp.pixel_format=NM_FMT_RGBA8_UNORM; cp.tex_layout=NM_LAYOUT_LINEAR;
    std::vector<uint8_t> payload(sizeof(cp));
    std::memcpy(payload.data(),&cp,sizeof(cp));
    NmCommandRecord copy{};
    copy.opcode=NM_CMD_BLIT_COPY_TEXTURE_TO_BUFFER;
    copy.flags=NM_CMD_FLAG_SAFE_SPLIT_POINT;
    copy.resource_count=2; copy.payload_bytes=sizeof(cp);
    auto batch=build_batch(1,{copy},resources,{},{},payload);
    IbLimits lim{};
    SegmentedBatch b;
    assert(emit_command_batch(batch.data(),batch.size(),1,lim,b)==NM_EMIT_OK);
    assert(b.segments.size()==1);
    check("T2B",b,0,fixed);
}
static void segment(const char *name, uint32_t chip, bool live, bool split, bool previous,
                    bool fixed) {
    IbLimits lim{};
    lim.chip_id=chip;
    lim.emit_ib1_preamble=live; lim.max_bo_refs_per_ib=1;
    IbWriter w(lim);
    const uint32_t arg=0;
    assert(w.ensure_budget(64,1,0,NM_IB_SEG_CONTAINS_BLIT)==NM_EMIT_OK);
    assert(w.add_bo_ref({1u,1u,NM_RES_TEXTURE_2D,0u})==NM_EMIT_OK);
    assert(w.emit_pkt7(CP_BLIT,&arg,1)==NM_EMIT_OK);
    if(previous)assert(w.emit_a740_barrier(true,false,true)==NM_EMIT_OK);
    const size_t start=w.word_count();
    if(split) {
        assert(w.ensure_budget(4,1,0,NM_IB_SEG_CONTAINS_COMPUTE)==NM_EMIT_OK);
        assert(w.emit_pkt7(CP_NOP,&arg,1)==NM_EMIT_OK);
    }
    SegmentedBatch b;
    assert(w.finish(b)==NM_EMIT_OK && b.segments.size()==(split?2u:1u));
    const auto &first=b.segments.front();
    const size_t extra=first.word_count-start;
    assert(extra<=24);
    const bool target=live && chip!=NM_ADRENO750_CHIP_ID;
    if(target) {
        check(name,b,0,fixed);
        if(fixed)assert(extra>=8u);
    } else {
        printf("control %s words=%zu hash=",name,b.words.size());
        uint64_t hash=0;
        for(auto x:b.words)hash=hash*31+x;
        printf("%llx\n",(unsigned long long)hash);
    }
    if(!live)assert(extra==0);
    if(split) {
        const auto &last=b.segments.back();
        assert(!(last.flags&NM_IB_SEG_CONTAINS_BLIT));
        assert(inspect(b.words.data()+last.word_offset,last.word_count).blits==0);
    }
}
static void control(unsigned flag, bool fixed) {
    IbWriter w(IbLimits{});
    const uint32_t arg=0;
    assert(w.ensure_budget(8,0,0,flag)==NM_EMIT_OK);
    assert(w.emit_pkt7(CP_NOP,&arg,1)==NM_EMIT_OK);
    auto start=w.word_count();
    SegmentedBatch b;
    assert(w.finish(b)==NM_EMIT_OK);
    auto dw=b.words.size()-start;
    printf("%s %zu dwords\n",flag==NM_IB_SEG_CONTAINS_BLIT ? "flag-only" : "control compute",dw);
    if(fixed && flag==NM_IB_SEG_CONTAINS_BLIT)assert(dw>=8 && dw<=24);
}
int main(int argc,char **argv) {
    std::setvbuf(stdout,nullptr,_IONBF,0);
    const bool fixed=argc<2 || std::strcmp(argv[1],"baseline");
    readback(fixed);
    segment("A740",NM_ADRENO740_CHIP_ID,true,false,false,fixed);
    segment("X1-85",0x43050c01u,true,false,false,fixed);
    segment("split",NM_ADRENO740_CHIP_ID,true,true,false,fixed);
    segment("prior-barrier",NM_ADRENO740_CHIP_ID,true,false,true,fixed);
    segment("scratch",NM_ADRENO740_CHIP_ID,false,false,false,fixed);
    segment("A750",NM_ADRENO750_CHIP_ID,true,false,false,fixed);
    control(NM_IB_SEG_CONTAINS_COMPUTE,fixed);
    control(NM_IB_SEG_CONTAINS_BLIT,fixed);
    puts(fixed ? "PASS targeted packet checks" : "OBSERVED baseline");
}
