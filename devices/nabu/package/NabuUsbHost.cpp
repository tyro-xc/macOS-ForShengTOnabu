// SPDX-License-Identifier: GPL-2.0-only
#include "OriginalUsbXhciABI.h"
#include "NabuInputHardware.h"
#include "NabuUsb2Core.h"
#include "NabuUsbDma.h"
#include "NabuUsbTransfer.h"
#include "NabuUsbRouting.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include "NabuUsbRole.h"
#include "NabuRpmh.h"
#include <IOKit/IOPlatformExpert.h>
#include <pexpert/pexpert.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <kern/thread.h>
#include <mach/kmod.h>
extern "C" {
int armcpu_spi_attach(uint32_t,bool,void (*)(void *),void *,uint32_t *,uint64_t *);
int armcpu_spi_mask(uint32_t,bool);
kern_return_t OSKextLoadKextWithIdentifier(const char *);
extern kmod_info_t g_kernel_kmod_info;
// Exact 26C5035r native factory/callback bindings. Keep Apple's DMACommand
// subclass, mapper sessions, segment limits and teardown; change only the
// coherency contract passed to its factory.
IODMACommand *nabu_usb_dma_with_service(IODMACommand::SegmentFunction,
    bool (*)(OSObject *,IODMACommand::Segment64,uint32_t,bool),IOService *,
    IODMACommand::MappingOptions,void *);
bool nabu_usb_dma_aligned_mapper(OSObject *,IODMACommand::Segment64,uint32_t,bool);
unsigned int pmap_cache_attributes(unsigned int);
int pmap_valid_page(unsigned int);
vm_offset_t ml_vtophys(vm_offset_t);
vm_map_address_t phystokv_range(uint64_t,vm_size_t *);
vm_size_t ml_nofault_copy(vm_offset_t,vm_offset_t,vm_size_t);
extern uint64_t gPhysBase,gPhysSize;
void nabu_usb_static_init(void) __asm__("__GLOBAL__sub_I_NabuUsbHost.cpp");
}
namespace {
// p171 single-variable A/B: SMMU context MAIR for USB DMA. Default 0x44
// (Normal-NC inner-shareable, current behaviour). boot-arg
// nabu-usb-mair-ff=1 selects 0xff (WBWA-ish) to test whether the persistent
// HSE / all-zero descriptors come from MAIR memory-type mismatch. Runtime
// value only; the constexpr in NabuUsbDma.h and its tests stay untouched.
inline uint32_t usbDmaMairSelected(){
    int ff=0;
    if(PE_parse_boot_argn("nabu-usb-mair-ff",&ff,sizeof(ff)) && ff==1)return 0xffu;
    return nabu::usbDmaMair; // 0x44 default
}
constexpr uint32_t irq=165,sid=0x140;
// Secondary (keyboard) controller: SM8150 DTS usb@a800000 / usb@a8f8800 /
// phy@88e3000, GIC SPI 138 (intid 170), SMMU SID 0x160. GCC USB30_SEC
// registers are USB30_PRIM + 0x1000; QUSB2PHY_SEC_BCR is 0x12004.
struct UsbConfig {
    uint32_t irq,sid;
    uint64_t phyBase,scratchBase,coreBase;
    nabu::UsbCoreOffsets offsets;
};
struct PrimaryUsb {
    static constexpr UsbConfig value={165,0x140,0x88e2000,0xa6f8800,0xa600000,{}};
};
struct SecondaryUsb {
    static constexpr UsbConfig value={170,0x160,0x88e3000,0xa8f8800,0xa800000,
        {0x10004,0x10008,0x10000,0x52000,0x1001c,0x10034,
         0x10010,0x10078,0x1007c,0x10018,0x10014,0x12004}};
};
template<class Tag> struct HardwareT {
    static constexpr UsbConfig cfg=Tag::value;
    IOBufferMemoryDescriptor *dmaTable=nullptr;
    uint32_t dmaBank=0,dmaSlot=0,dmaGlobalPages=0;
    bool dmaReady=false;
    nabu::RegisterWindow gcc,phy,scratch,core,smmu,rsc,dbPointer,db,rcal;
    nabu::RegisterWindow &region(nabu::UsbBlock b){
        switch(b){case nabu::UsbBlock::Gcc:return gcc;case nabu::UsbBlock::Phy:return phy;
        case nabu::UsbBlock::Scratch:return scratch;case nabu::UsbBlock::Core:return core;}
        __builtin_unreachable();
    }
    uint32_t read(nabu::UsbBlock b,uint32_t off){return region(b).read(off);}
    void write(nabu::UsbBlock b,uint32_t off,uint32_t v){region(b).write(off,v);}
    void delayUs(unsigned us){IODelay(us);}
    void checkpoint(const char *phase){IOLog("NABU USB: init enter=%s\n",phase);}
    bool map(){return gcc.map(0x100000,0x100000)&&phy.map(cfg.phyBase,0x1000)&&
        scratch.map(cfg.scratchBase,0x400)&&rcal.map(0x7801f8,4)&&core.map(cfg.coreBase,0x10000)&&smmu.map(0x15000000,0x100000);}
    bool rails(){
        if(!dbPointer.map(0xc3f000c,8)||!rsc.map(0x18220000,0x4000))return false;
        uint32_t address=dbPointer.read(0),bytes=dbPointer.read(4);
        if(address<0x80000000 || bytes<144 || bytes>0x40000 || !db.map(address,bytes))return false;
        // DB is immutable reserved memory. Copy volatile bytes before parsing.
        auto *copy=static_cast<uint8_t *>(IOMalloc(bytes));if(!copy)return false;
        const volatile uint8_t *src=reinterpret_cast<volatile uint8_t *>(db.words);
        for(unsigned i=0;i<bytes;++i)copy[i]=src[i];
        struct TcsIo {nabu::RegisterWindow &w;uint32_t read(uint32_t o){return w.read(o);}
            void write(uint32_t o,uint32_t v){w.write(o,v);}void delayUs(unsigned us){IODelay(us);}} io{rsc};
        nabu::RpmhTcs<TcsIo> tcs(io);
        const char *names[]={"ldoa5","ldoa12","ldoa2"};const uint32_t millivolts[]={880,1800,3072};
        bool ok=true;
        for(unsigned i=0;i<3 && ok;++i){
            uint32_t resource=0;ok=nabu::cmdDbAddress(copy,bytes,names[i],resource);
            if(ok)ok=tcs.send(0,resource,millivolts[i])&&tcs.send(0,resource+8,7)&&tcs.send(0,resource+4,1);
            IOLog("NABU USB: RPMh %s addr=%08x mV=%u complete=%u\n",names[i],resource,millivolts[i],ok);
        }
        uint32_t xo=0;
        if(ok)ok=nabu::cmdDbAddress(copy,bytes,"xo.lvl",xo)&&tcs.send(0,xo,3);
        IOLog("NABU USB: RPMh XO addr=%08x vote=3 complete=%u\n",xo,ok);
        IOFree(copy,bytes);return ok;
    }
    bool dma(){
        namespace sm=nabu_usb::smmu;
        auto read=[this](uint32_t o){return smmu.read(o);};
        sm::Info info{};if(!sm::read_info(read,&info) || ((info.idr2>>4)&15)<1)return false;
        auto plan=nabu::usbIdentityPlan(read,info,cfg.sid);
        if(!plan.valid){IOLog("NABU USB: SMMU refused %s\n",plan.error);return false;}
        if(plan.index==2 || plan.bank==1){IOLog("NABU USB: refused UFS reserved slot/CB\n");return false;}
        IOLog("NABU USB: SMMU plan slot=%u CB=%u old_sctlr=%08x cbar=%08x cba2r=%08x M=0 unreferenced=1\n",
            plan.index,plan.bank,plan.sctlr,plan.cbar,plan.cba2r);
        const uint32_t ufsSmr=smmu.read(sm::kSmrBase+8),ufsRoute=smmu.read(sm::kS2crBase+8);
        const uint32_t ufsCb=sm::context_offset(info.global_pages,1);
        const uint32_t ufsRegisters[]={0,0x10,0x20,0x24,0x28,0x2c,0x30,0x38,0x3c};
        uint32_t ufsBefore[9];for(unsigned i=0;i<9;++i)ufsBefore[i]=smmu.read(ufsCb+ufsRegisters[i]);
        dmaTable=IOBufferMemoryDescriptor::withOptions(IOOptionBits(kIODirectionInOut)|IOOptionBits(kIOMemoryPhysicallyContiguous),4096,4096);
        if(!dmaTable || dmaTable->prepare()!=kIOReturnSuccess)return false;
        auto *table=static_cast<uint64_t *>(dmaTable->getBytesNoCopy());
        uint64_t span=0,pa=dmaTable->getPhysicalSegment(0,&span,0);
        if(!table || !pa || (pa&4095) || span<4096 || pa>=(1ull<<36))return false;
        for(unsigned i=0;i<512;++i)table[i]=nabu::usbIdentityBlock(i);
        for(uintptr_t at=reinterpret_cast<uintptr_t>(table);at<reinterpret_cast<uintptr_t>(table)+4096;at+=64)
            asm volatile("dc cvac, %0"::"r"(at):"memory");
        asm volatile("dsb sy":::"memory");
        const auto current=nabu::usbIdentityPlan(read,info,cfg.sid);
        if(!current.valid || current.index!=plan.index || current.bank!=plan.bank ||
            current.sctlr!=plan.sctlr || current.cbar!=plan.cbar || current.cba2r!=plan.cba2r) {
            IOLog("NABU USB: SMMU candidate changed before programming\n");return false;
        }
        uint32_t cb=sm::context_offset(info.global_pages,plan.bank);
        // Disable only USB's exact stream; UFS and all other firmware mappings survive.
        smmu.write(sm::kSmrBase+4*plan.index,0);
        smmu.write(cb,0);
        if(smmu.read(cb)!=0){IOLog("NABU USB: SMMU context disable readback failed CB=%u\n",plan.bank);return false;}
        smmu.write(sm::kCba2rBase+4*plan.bank,1);
        smmu.write(sm::kCbarBase+4*plan.bank,(1u<<16)|(15u<<12)|(3u<<8));
        smmu.write(cb+0x10,1u|(7u<<15)); // 36-bit output, matching SM8150 DRAM
        smmu.write(cb+0x30,28u|(1u<<8)|(1u<<10)|(3u<<12)|(1u<<23));
        smmu.write(cb+0x20,uint32_t(pa));smmu.write(cb+0x24,uint32_t(pa>>32));
        smmu.write(cb+0x28,0);smmu.write(cb+0x2c,0);
        const uint32_t selectedMair=usbDmaMairSelected();
        IOLog("NABU USB: SMMU MAIR SELECTED=0x%02x (default=0x44 boot-arg nabu-usb-mair-ff)\n",selectedMair);
        smmu.write(cb+0x38,selectedMair);smmu.write(cb+0x3c,0);
        smmu.write(cb+0x610,0);smmu.write(cb+0x7f0,0);
        if(!smmu.wait(cb+0x7f4,1,0,10000))return false;
        smmu.write(cb+0x58,smmu.read(cb+0x58));
        smmu.write(cb,1u|2u|4u|(1u<<5)|(1u<<12));
        if(!(smmu.read(cb)&1) || smmu.read(cb+0x20)!=uint32_t(pa) || smmu.read(cb+0x38)!=selectedMair)return false;
        smmu.write(sm::kS2crBase+4*plan.index,plan.bank);
        smmu.write(sm::kSmrBase+4*plan.index,sm::kSmrValid|cfg.sid);
        bool ok=smmu.read(sm::kSmrBase+4*plan.index)==(sm::kSmrValid|cfg.sid) && smmu.read(sm::kS2crBase+4*plan.index)==plan.bank;
        bool ufsPreserved=smmu.read(sm::kSmrBase+8)==ufsSmr && smmu.read(sm::kS2crBase+8)==ufsRoute;
        for(unsigned i=0;i<9;++i)ufsPreserved=ufsPreserved && smmu.read(ufsCb+ufsRegisters[i])==ufsBefore[i];
        IOLog("NABU USB: UFS slot2=%08x route=%08x CB1 preserved=%u USB slot=%u CB=%u\n",ufsSmr,ufsRoute,ufsPreserved,plan.index,plan.bank);
        if(!ufsPreserved)return false;
        dmaBank=plan.bank;dmaSlot=plan.index;dmaGlobalPages=info.global_pages;dmaReady=ok;
        IOLog("NABU USB: SID=%x slot=%u context=%u identity=%u table=%llx GFSR=%x output=Normal-NC-inner-shareable table_walk=WBWA coherence=unverified\n",cfg.sid,plan.index,plan.bank,ok,pa,smmu.read(sm::kGfsr));
        return ok;
    }
};
using Hardware=HardwareT<PrimaryUsb>;
using SecondaryHardware=HardwareT<SecondaryUsb>;
} // namespace
static Hardware hardware;
static SecondaryHardware hardware2;
class NabuXhciNub;
NabuXhciNub *active=nullptr;bool lineAttached=false;
volatile bool gEnumGuardArmed=false,gEnumQuarantined=false;
struct UsbIrqCounters {uint32_t arrivals=0,forwarded=0,inactive=0,masks=0,unmasks=0,errors=0,lastStatus=0,inFlight=0;} usbIrqs;
int usbMask(bool masked) {
    __atomic_fetch_add(masked?&usbIrqs.masks:&usbIrqs.unmasks,1,__ATOMIC_RELAXED);
    const int status=armcpu_spi_mask(irq,masked);
    __atomic_store_n(&usbIrqs.lastStatus,uint32_t(status),__ATOMIC_RELAXED);
    if(status)__atomic_fetch_add(&usbIrqs.errors,1,__ATOMIC_RELAXED);
    return status;
}
void usbQuiesceInterrupt() {
    // Match IOInterruptController: thread-context disable/unregister waits for
    // the primary action; a level filter disabling itself must never wait.
    if(!IOService::getPlatform()->atInterruptLevel())
        while(__atomic_load_n(&usbIrqs.inFlight,__ATOMIC_SEQ_CST))IODelay(1);
}
class NabuXhciNub : public IOService {
    OSDeclareDefaultStructors(NabuXhciNub)
    IOInterruptAction action=nullptr;OSObject *target=nullptr;void *refcon=nullptr;uint32_t enabled=0;
    static void primary(void *) {
        __atomic_fetch_add(&usbIrqs.inFlight,1,__ATOMIC_SEQ_CST);
        __atomic_fetch_add(&usbIrqs.arrivals,1,__ATOMIC_RELAXED);
        if(__atomic_load_n(&gEnumQuarantined,__ATOMIC_ACQUIRE)) {
            __atomic_fetch_add(&usbIrqs.inactive,1,__ATOMIC_RELAXED);
            usbMask(true);
            __atomic_fetch_sub(&usbIrqs.inFlight,1,__ATOMIC_SEQ_CST);return;
        }
        auto *self=__atomic_load_n(&active,__ATOMIC_SEQ_CST);
        const auto handler=self?__atomic_load_n(&self->action,__ATOMIC_ACQUIRE):nullptr;
        if(!self || !__atomic_load_n(&self->enabled,__ATOMIC_ACQUIRE) || !handler) {
            // armcpu_spi_attach enables the level line before it returns.
            // An asserted source during registration must be masked here,
            // otherwise ArmCpu's IRQ drain can never return to registration.
            __atomic_fetch_add(&usbIrqs.inactive,1,__ATOMIC_RELAXED);usbMask(true);
            __atomic_fetch_sub(&usbIrqs.inFlight,1,__ATOMIC_SEQ_CST);return;
        }
        __atomic_fetch_add(&usbIrqs.forwarded,1,__ATOMIC_RELAXED);
        // IO[Filter]InterruptEventSource owns level masking/re-enable after
        // its filter accepts the IRQ. Do not unconditionally re-enable here.
        handler(self->target,self->refcon,self,0);
        __atomic_fetch_sub(&usbIrqs.inFlight,1,__ATOMIC_SEQ_CST);
    }
public:
    bool interruptEnabled() const {return __atomic_load_n(&enabled,__ATOMIC_ACQUIRE)!=0;}
    IOReturn getInterruptType(int source,int *type) override {
        if(source || !type)return kIOReturnNoInterrupt;*type=kIOInterruptTypeLevel;return kIOReturnSuccess;
    }
    IOReturn registerInterrupt(int source,OSObject *owner,IOInterruptAction handler,void *context) override {
        if(source || !handler)return kIOReturnNoInterrupt;
        if(__atomic_load_n(&action,__ATOMIC_ACQUIRE))return kIOReturnNoResources;
        target=owner;refcon=context;__atomic_store_n(&enabled,0,__ATOMIC_RELEASE);
        __atomic_store_n(&action,handler,__ATOMIC_RELEASE);__atomic_store_n(&active,this,__ATOMIC_SEQ_CST);
        if(!lineAttached){
            uint32_t config=0;uint64_t route=0;
            auto r=armcpu_spi_attach(irq,false,primary,nullptr,&config,&route);
            if(r){__atomic_store_n(&active,nullptr,__ATOMIC_SEQ_CST);usbQuiesceInterrupt();__atomic_store_n(&action,nullptr,__ATOMIC_RELEASE);return r;}lineAttached=true;
            IOLog("NABU USB: GIC intid=%u config=%08x router=%llx type=level\n",irq,config,route);
        }
        return usbMask(true);
    }
    IOReturn unregisterInterrupt(int source) override {
        if(source)return kIOReturnNoInterrupt;__atomic_store_n(&enabled,0,__ATOMIC_RELEASE);auto r=usbMask(true);
        __atomic_store_n(&active,nullptr,__ATOMIC_SEQ_CST);usbQuiesceInterrupt();
        __atomic_store_n(&action,nullptr,__ATOMIC_RELEASE);target=nullptr;refcon=nullptr;return r;
    }
    IOReturn enableInterrupt(int source) override {
        if(source||!__atomic_load_n(&action,__ATOMIC_ACQUIRE))return kIOReturnNoInterrupt;
        usbQuiesceInterrupt();
        __atomic_store_n(&enabled,1,__ATOMIC_RELEASE);const auto status=usbMask(false);
        if(status)__atomic_store_n(&enabled,0,__ATOMIC_RELEASE);return status;
    }
    IOReturn disableInterrupt(int source) override {
        if(source)return kIOReturnNoInterrupt;__atomic_store_n(&enabled,0,__ATOMIC_RELEASE);
        const auto status=usbMask(true);usbQuiesceInterrupt();return status;
    }
};
OSDefineMetaClassAndStructors(NabuXhciNub,IOService)
struct UsbRegisterIo {
    volatile uint32_t *words;
    uint32_t read32(uint32_t off) const {return words[off/4];}
    void write32(uint32_t off,uint32_t v) {words[off/4]=v;}
    void readBarrier() {asm volatile("dmb oshld":::"memory");}
    void writeBarrier() {asm volatile("dmb oshst":::"memory");}
    void complete() {asm volatile("dsb sy":::"memory");}
};
static_assert(kIOMapCacheMask==0xf00 && kIOMapWriteCombineCache==0x400,"USB cache ABI");
namespace {
nabu::UsbTransferTrace usbTransfers;
nabu::UsbSingleInterrupter usbRouting;
nabu::UsbSingleInterrupter::Cursor *usbRouteCursors=nullptr;
uint32_t usbRouteChanged=0,usbRouteFailed=0,usbRouteSlot=0,usbRouteEndpoint=0;
uint64_t usbRouteFailedAddress=0;
struct UsbTraceIo {
    uint32_t reg(unsigned off) const {return hardware.core.read(off);}
    uint32_t status() const {const unsigned cap=reg(0)&255;return cap>=0x20 && cap<=0x80?reg(cap+4):~0u;}
    unsigned cache(uint64_t pa) const {return pmap_cache_attributes(unsigned(pa>>PAGE_SHIFT));}
    void readBarrier() const {
#if defined(__aarch64__)
        asm volatile("dmb oshld":::"memory");
#else
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
    }
    bool store32(uint64_t pa,uint32_t value) const {
        if((pa&3) || pa<gPhysBase || pa-gPhysBase>=gPhysSize || 4>gPhysSize-(pa-gPhysBase) ||
           !pmap_valid_page(unsigned(pa>>PAGE_SHIFT)) || cache(pa)!=nabu::usbCpuDmaCache)return false;
        vm_size_t span=4;const auto address=phystokv_range(pa,&span);
        return address && span==4 && ml_nofault_copy(reinterpret_cast<vm_offset_t>(&value),address,4)==4;
    }
    bool read(uint64_t pa,void *output,unsigned bytes) const {
        // Do not trust a DMA pointer enough to fault the kernel. Bound every
        // sample to DRAM, split at XNU physmap aperture/page boundaries and
        // use the native no-fault accessor. No manual gVirtBase arithmetic.
        if(!bytes || bytes>128 || pa<gPhysBase || pa-gPhysBase>=gPhysSize || bytes>gPhysSize-(pa-gPhysBase))return false;
        // Normal-NC is not an acquire operation. Order the observed event
        // cycle/status before sampling the device's preceding DATA IN writes.
        readBarrier();
        auto *destination=static_cast<uint8_t *>(output);
        while(bytes) {
            if(!pmap_valid_page(unsigned(pa>>PAGE_SHIFT)))return false;
            vm_size_t span=PAGE_SIZE-(pa&PAGE_MASK);if(span>bytes)span=bytes;
            const auto address=phystokv_range(pa,&span);
            if(!address || !span || span>bytes || ml_nofault_copy(address,reinterpret_cast<vm_offset_t>(destination),span)!=span)return false;
            readBarrier();
            destination+=span;pa+=span;bytes-=unsigned(span);
        }
        return true;
    }
};
bool usbRegisterOffset(void *base,unsigned offset,unsigned &result) {
    // Native AppleUSBXHCI owns a different mapping from hardware.core.
    // Resolve the real register PA; never compare unrelated kernel VAs.
    const auto address=reinterpret_cast<vm_offset_t>(base)+offset;
    const uint64_t pa=ml_vtophys(address);
    if(pa<0xa600000 || pa>=0xa610000)return false;
    result=unsigned(pa-0xa600000);return true;
}
namespace {
void quarantineEnumeration(const char *reason,unsigned count) {
    if(__atomic_exchange_n(&gEnumQuarantined,true,__ATOMIC_SEQ_CST))return;
    IOLog("NABU USB: ENUM QUARANTINE reason=%s traces=%u - native XHCI IRQ masked, desktop protected\n",reason,count);
    usbQuiesceInterrupt();
    usbMask(true);
}
}
void drainTransfers() {
    nabu::UsbTraceRecord record;
    static unsigned guardAborts=0,guardHces=0,guardResets=0;
    for(unsigned i=0;i<64 && usbTransfers.take(record);++i) {
        IOLog("NABU USB: transfer-trace seq=%u kind=%u addr=%llx related=%llx tag=%x STS=%08x cache=%x valid=%x trb=%08x,%08x,%08x,%08x sample=%08x,%08x,%08x,%08x\n",
            record.sequence,unsigned(record.kind),record.address,record.related,record.tag,record.status,record.cache,record.valid,
            record.trb.word[0],record.trb.word[1],record.trb.word[2],record.trb.word[3],record.bytes[0],record.bytes[1],record.bytes[2],record.bytes[3]);
        if(__atomic_load_n(&gEnumGuardArmed,__ATOMIC_RELAXED) &&
           !__atomic_load_n(&gEnumQuarantined,__ATOMIC_RELAXED)) {
            if(record.kind==nabu::UsbTraceKind::Abort)++guardAborts;
            else if(record.kind==nabu::UsbTraceKind::Hce)++guardHces;
            else if(record.kind==nabu::UsbTraceKind::Power && (record.tag&2u))++guardResets;
            if(guardAborts>=8)quarantineEnumeration("abort",guardAborts);
            else if(guardHces>=8)quarantineEnumeration("hce",guardHces);
            else if(guardResets>=8)quarantineEnumeration("reset",guardResets);
        }
    }
    static unsigned previous=0;const unsigned lost=usbTransfers.dropped();
    if(lost!=previous){IOLog("NABU USB: transfer-trace dropped=%u (bounded nonblocking capture)\n",lost);previous=lost;}
    static unsigned changedBefore=0,failedBefore=0;
    const unsigned changed=__atomic_load_n(&usbRouteChanged,__ATOMIC_RELAXED),failed=__atomic_load_n(&usbRouteFailed,__ATOMIC_RELAXED);
    if(changedBefore!=changed || failedBefore!=failed) {
        if(changedBefore==0 || failedBefore!=failed || changed/128!=changedBefore/128)
            IOLog("NABU USB: event-route target=0 patched=%u failed=%u last_slot=%u last_ep=%u failed_pa=%llx\n",changed,failed,
                __atomic_load_n(&usbRouteSlot,__ATOMIC_RELAXED),__atomic_load_n(&usbRouteEndpoint,__ATOMIC_RELAXED),
                __atomic_load_n(&usbRouteFailedAddress,__ATOMIC_RELAXED));
        changedBefore=changed;failedBefore=failed;
    }
}
}
namespace {void reportRuntime(const nabu::UsbHostSnapshot &);}
class NabuUsbXhci : public AppleUSBXHCI {
    OSDeclareDefaultStructors(NabuUsbXhci)
public:
    bool configureDmaCache() {
        static_assert(sizeof(AppleUSBXHCI)==nabu::UsbControllerCachePolicy27::instanceBytes,"26C5035r cache fields");
        struct Fields {
            uint8_t *object;
            uint32_t read(unsigned off){uint32_t value;__builtin_memcpy(&value,object+off,sizeof(value));return value;}
            void write(unsigned off,uint32_t value){__builtin_memcpy(object+off,&value,sizeof(value));}
        } fields{reinterpret_cast<uint8_t *>(this)};
        nabu::UsbControllerCachePolicy27 policy;const bool ok=policy.install(fields);
        IOLog("NABU USB: controller-cache dma=%08x->%08x client=%08x->%08x CPU=Normal-NC SMMU=Normal-NC verified=%u\n",
            policy.oldDma,policy.dma,policy.oldClient,policy.client,ok);
        return ok;
    }
    uint32_t desiredPower() override {return 3;}
    uint32_t getBufferOptions(uint32_t options) const override {
        const auto result=nabu::usbBufferOptions(AppleUSBXHCI::getBufferOptions(options));
        static uint32_t reports=0;
        if(__atomic_fetch_add(&reports,1,__ATOMIC_RELAXED)<8)
            IOLog("NABU USB: client-cache requested=%08x effective=%08x policy=Normal-NC\n",options,result);
        return result;
    }
    IOBufferMemoryDescriptor *createIOBuffer(uint32_t options,uint64_t size) override {
        // Preserve native allocation address masks/alignment and capabilities.
        const uint32_t nc=nabu::usbBufferOptions(options);
        auto *buffer=AppleUSBXHCI::createIOBuffer(nc,size);
        static uint32_t reports=0;const auto sample=__atomic_fetch_add(&reports,1,__ATOMIC_RELAXED);
        if(sample<8 || !buffer) {
            uint64_t span=0;const uint64_t pa=buffer?buffer->getPhysicalSegment(0,&span,0):0;
            IOLog("NABU USB: buffer bytes=%llu options=%08x PA=%llx span=%llu cpu_cache=%x policy=Normal-NC allocated=%u\n",
                size,nc,pa,span,pa?pmap_cache_attributes(unsigned(pa>>PAGE_SHIFT)):~0u,buffer!=nullptr);
        }
        return buffer;
    }
    IODMACommand *getDMACommand(uint32_t,uint32_t) override {
        // Native 26C5035r uses OutputHost64 + alignedMapper for all caller
        // options, but hard-codes kMapped. kNonCoherent makes prepare/complete
        // clean/invalidate borrowed buffers as well as any bounce buffers.
        auto *command=nabu_usb_dma_with_service(kIODMACommandOutputHost64,
            nabu_usb_dma_aligned_mapper,this,IODMACommand::kNonCoherent,nullptr);
        static uint32_t reports=0;const auto sample=__atomic_fetch_add(&reports,1,__ATOMIC_RELAXED);
        if(sample<4 || !command)IOLog("NABU USB: DMACommand mapping=noncoherent prepare=clean complete=invalidate allocated=%u\n",command!=nullptr);
        return command;
    }
    IOReturn lowerOnePowerStateTo(unsigned long state) override {
        // Capture the actual transition, rather than inferring halt from a
        // 250ms poll after native recovery has already re-enabled RS.
        nabu::Usb2Core<Hardware> core(hardware);const auto before=core.snapshot();
        const auto result=AppleUSBXHCI::lowerOnePowerStateTo(state);const auto after=core.snapshot();
        static nabu::UsbPowerReportPolicy reports;
        if(reports.sample(unsigned(state),uint32_t(result),after.command,after.status)) {
            IOLog("NABU USB: power target=%lu result=%08x before_CMD=%08x before_STS=%08x after_CMD=%08x after_STS=%08x\n",
                state,result,before.command,before.status,after.command,after.status);
            if(result!=kIOReturnSuccess)reportRuntime(after);
        }
        return result;
    }
    uint32_t regRead32(void *base,uint32_t off) override {
        UsbRegisterIo io{reinterpret_cast<volatile uint32_t *>(base)};
        auto value=nabu::usbReadRegister32(io,off);
        unsigned location;
        if(off==4 && usbRegisterOffset(base,off,location)) {
            if(location==4) {
                // 26C5035r AppleUSBXHCI::start reads HCSPARAMS1.MaxIntrs from
                // instance+0x634 and rejects values <= 2 ("3 are required").
                // SM8150 DWC3 reports 3 hardware interrupters. Publish that
                // raw capability so native creates its three interrupter
                // objects; our TRB target translation still maps completions
                // onto the one GIC SPI exposed by this nub.
                static uint32_t reports=0;
                if(__atomic_fetch_add(&reports,1,__ATOMIC_RELAXED)<8)
                    IOLog("NABU USB: HCSPARAMS1=%08x slots=%u native_interrupters=%u published=raw native_min=3\n",
                        value,value&255u,(value>>8)&0x7ffu);
            } else if(location==(hardware.core.read(0)&255)+4) {
                UsbTraceIo trace;usbTransfers.status(trace,value);
            }
        }
        return value;
    }
    void regWrite32(void *base,uint32_t off,uint32_t value) override {
        UsbRegisterIo io{reinterpret_cast<volatile uint32_t *>(base)};
        unsigned location;
        if(usbRegisterOffset(base,off,location)) {
            io.writeBarrier();UsbTraceIo trace;
            const auto route=usbRouting.beforeWrite32(trace,location,value);
            __atomic_fetch_add(&usbRouteChanged,route.patched,__ATOMIC_RELAXED);
            if(!route.ok) {
                __atomic_fetch_add(&usbRouteFailed,1,__ATOMIC_RELAXED);
                __atomic_store_n(&usbRouteFailedAddress,route.failed,__ATOMIC_RELAXED);
                // Do not hand hardware a request still targeting an absent
                // event ring. Native timeout/error recovery remains active.
                return;
            }
            if(route.visited) {
                __atomic_store_n(&usbRouteSlot,route.slot,__ATOMIC_RELAXED);
                __atomic_store_n(&usbRouteEndpoint,route.endpoint,__ATOMIC_RELAXED);
            }
            usbTransfers.write32(trace,location,value);
        }
        nabu::usbWriteRegister32(io,off,value);
    }
    uint64_t regRead64(void *base,uint32_t off) override {
        UsbRegisterIo io{reinterpret_cast<volatile uint32_t *>(base)};
        return nabu::usbReadRegister64(io,off);
    }
    void regWrite64(void *base,uint32_t off,uint64_t value) override {
        UsbRegisterIo io{reinterpret_cast<volatile uint32_t *>(base)};
        unsigned location;
        if(usbRegisterOffset(base,off,location)) {
            io.writeBarrier();UsbTraceIo trace;usbRouting.write64(trace,location,value);usbTransfers.write64(trace,location,value);
        }
        nabu::usbWriteRegister64(io,off,value);
    }
};
OSDefineMetaClassAndStructors(NabuUsbXhci,AppleUSBXHCI)
namespace {
NabuUsbXhci *host=nullptr;NabuXhciNub *nub=nullptr;
// The one-time family load / preModLoad / static_init / postModLoad in
// publishHost() is not re-entrant. USB2 must not touch it concurrently.
static volatile bool gUsb1Published=false;
void reportRuntime(const nabu::UsbHostSnapshot &s) {
    auto count=[](const uint32_t *p){return __atomic_load_n(p,__ATOMIC_RELAXED);};
    IOLog("NABU USB: runtime CMD=%08x STS=%08x halt_pending=%u PORT0=%08x PORT1=%08x PLS=%u speed=%u\n",
        s.command,s.status,s.haltPending(),s.port[0],s.port[1],(s.port[0]>>5)&15,(s.port[0]>>10)&15);
    IOLog("NABU USB: rings CRCR=%08x:%08x DCBAA=%08x:%08x runtime_valid=%u IMAN=%08x ERSTSZ=%u ERST=%08x:%08x ERDP=%08x:%08x\n",
        s.crcrHi,s.crcrLo,s.dcbaaHi,s.dcbaaLo,s.runtimeValid,s.iman,s.erstSize,s.erstHi,s.erstLo,s.erdpHi,s.erdpLo);
    IOLog("NABU USB: irq arrivals=%u forwarded=%u inactive=%u mask=%u unmask=%u errors=%u last=%08x logical_enabled=%u in_flight=%u\n",
        count(&usbIrqs.arrivals),count(&usbIrqs.forwarded),count(&usbIrqs.inactive),
        count(&usbIrqs.masks),count(&usbIrqs.unmasks),count(&usbIrqs.errors),count(&usbIrqs.lastStatus),nub?nub->interruptEnabled():false,count(&usbIrqs.inFlight));
    IOLog("NABU USB: glue GCTL=%08x USB2=%08x GUCTL=%08x GUCTL1=%08x BUS0=%08x BUS1=%08x CGCTL=%08x MASTER=%08x CFG=%08x UTMI=%08x SLEEP=%08x\n",
        s.gctl,s.usb2,s.guctl,s.guctl1,s.bus0,s.bus1,s.cgctl,hardware.gcc.read(0xf010),hardware.gcc.read(0xf078),hardware.gcc.read(0xf018),hardware.gcc.read(0xf014));
    const uint64_t dcbaa=uint64_t(s.dcbaaHi)<<32|s.dcbaaLo,erst=uint64_t(s.erstHi)<<32|s.erstLo;
    IOLog("NABU USB: actual-ring-cache DCBAA=%x ERST=%x CPU_expected=6(Normal-NC) SMMU_MAIR_expected=44\n",
        dcbaa?pmap_cache_attributes(unsigned(dcbaa>>PAGE_SHIFT)):~0u,
        erst?pmap_cache_attributes(unsigned(erst>>PAGE_SHIFT)):~0u);
    if(hardware.dmaReady) {
        namespace sm=nabu_usb::smmu;const uint32_t cb=sm::context_offset(hardware.dmaGlobalPages,hardware.dmaBank);
        IOLog("NABU USB: dma SID=%x slot=%u CB=%u GFSR=%08x FSR=%08x FAR=%08x:%08x FSYNR0=%08x SCTLR=%08x TCR=%08x MAIR0=%08x route=%08x coherence=unverified\n",
            sid,hardware.dmaSlot,hardware.dmaBank,hardware.smmu.read(sm::kGfsr),hardware.smmu.read(cb+0x58),
            hardware.smmu.read(cb+0x64),hardware.smmu.read(cb+0x60),hardware.smmu.read(cb+0x68),hardware.smmu.read(cb),
            hardware.smmu.read(cb+0x30),hardware.smmu.read(cb+0x38),hardware.smmu.read(sm::kS2crBase+4*hardware.dmaSlot));
    }
}
bool publishHost(){
    // p172 desktop-protection gate: the native AppleUSBXHCI enumeration loop
    // spins forever (41x enumeration failed / 40x hardwareException recovery)
    // when a bad device is attached, which hangs WindowServer. Default OFF:
    // skip loading/starting the native XHCI driver, but return logical success
    // so worker() stays alive (VBUS role polling + gUsb1Published for USB2
    // keyboard are preserved). Opt back in with nabu-usb-enumerate=1.
    {
        int enumerate=0;
        PE_parse_boot_argn("nabu-usb-enumerate",&enumerate,sizeof(enumerate));
        if(enumerate!=1){
            IOLog("NABU USB: ENUM DISABLED (default) - native XHCI not published; desktop protected. Set nabu-usb-enumerate=1 to enable.\n");
            return true;
        }
        IOLog("NABU USB: ENUM ENABLED via nabu-usb-enumerate=1\n");
        __atomic_store_n(&gEnumGuardArmed,true,__ATOMIC_RELEASE);
        IOLog("NABU USB: ENUM GUARD armed threshold=8 (abort/hce/reset) - quarantine masks native IRQ on burst\n");
    }
    // p174: the pre-publish cable guard may have already quarantined this boot.
    if(__atomic_load_n(&gEnumQuarantined,__ATOMIC_ACQUIRE)){
        IOLog("NABU USB: publish skipped (CABLE GUARD quarantined before publish)\n");
        return true;
    }
    nabu::FamilyRegistration registration;if(!registration.valid())return false;
    auto load=OSKextLoadKextWithIdentifier("com.apple.driver.usb.AppleUSBXHCI");
    if(load!=KERN_SUCCESS){IOLog("NABU USB: XHCI family load=%x\n",load);return false;}
    const unsigned slots=hardware.core.read(4)&255;
    const unsigned maxInterrupters=(hardware.core.read(4)>>8)&0x7ff;
    if(!slots || !maxInterrupters) {
        IOLog("NABU USB: unsupported event routing HCSPARAMS1=%08x slots=%u interrupters=%u\n",hardware.core.read(4),slots,maxInterrupters);return false;
    }
    const unsigned cursorBytes=(slots+1)*32*sizeof(nabu::UsbSingleInterrupter::Cursor);
    usbRouteCursors=static_cast<nabu::UsbSingleInterrupter::Cursor *>(IOMalloc(cursorBytes));
    if(!usbRouteCursors)return false;
    __builtin_memset(usbRouteCursors,0,cursorBytes);
    if(!usbRouting.initialize(usbRouteCursors,slots))return false;
    IOLog("NABU USB: event-route HCSPARAMS1=%08x slots=%u hardware_interrupters=%u exposed_interrupters=1 native_io_target=1 mapped_target=0\n",
        hardware.core.read(4),slots,maxInterrupters);
    void *handle=OSMetaClass::preModLoad(g_kernel_kmod_info.name);if(!handle)return false;
    nabu_usb_static_init();if(OSMetaClass::postModLoad(handle)!=kOSReturnSuccess)return false;
    nub=OSTypeAlloc(NabuXhciNub);
    auto *range=IODeviceMemory::withRange(0xa600000,0x8000);
    const OSObject *objects[]={range};
    auto *ranges=range?OSArray::withObjects(objects,1):nullptr;
    auto *zero=OSData::withBytes("\0\0\0\0",4);
    bool ok=nub&&ranges&&zero&&nub->init();
    if(ok){nub->setDeviceMemory(ranges);nub->setName("usb-host0");nub->setProperty("bus-number",zero);
        nub->setProperty("AAPL,clock-id",0ull,32);ok=nub->attach(IOService::getPlatform());}
    if(ok){nub->registerService();IOLog("NABU USB: NabuXhciNub published regs=0a600000 IRQ=165\n");host=new NabuUsbXhci;ok=host&&host->init()&&host->configureDmaCache()&&host->attach(nub);}
    if(ok){ok=host->start(nub);if(!ok)host->detach(nub);}
    OSSafeReleaseNULL(zero);OSSafeReleaseNULL(ranges);OSSafeReleaseNULL(range);
    if(!ok){OSSafeReleaseNULL(host);if(nub){nub->terminate(kIOServiceSynchronous);nub->release();nub=nullptr;}
        IOFree(usbRouteCursors,cursorBytes);usbRouteCursors=nullptr;}
    IOLog("NABU USB: native AppleUSBXHCI start=%u IRQ=%u SID=%x\n",ok,irq,sid);return ok;
}
template<class Core> void reportFailure(const char *stage,const Core &core){
    for(unsigned attempt=0;attempt<2;++attempt){
        if(attempt)IOSleep(1000);
        IOLog("NABU USB: %s failed phase=%s block=%u off=%x value=%08x mask=%08x want=%08x\n",
            stage,core.lastPhase(),unsigned(core.failedBlock()),core.failedOffset(),core.failedValue(),core.failedMask(),core.failedExpected());
    }
}
void worker(void *,wait_result_t){
    if(!nabu::pmic().initialize()||!hardware.map()){IOLog("NABU USB: PMIC/map failed; worker stopped\n");return;}
    bool ok=hardware.rails();IOLog("NABU USB: stage=RPMh result=%u\n",ok);if(!ok)return;
    nabu::Usb2Core<Hardware> core(hardware);
    ok=core.clocksAndReset();
    IOLog("NABU USB: stage=clocks result=%u phase=%s\n",ok,core.lastPhase());
    // Delay one repeat on failure so early console contention cannot hide it.
    if(!ok){reportFailure("clocks",core);return;}
    IOLog("NABU USB: GDSC=%08x CFG_GDSC=%08x PLL=%08x vote=%08x\n",hardware.gcc.read(0xf004),hardware.gcc.read(0xf008),hardware.gcc.read(0),hardware.gcc.read(0x52000));
    IOLog("NABU USB: clocks MASTER=%08x CFG=%08x AGGR=%08x UTMI=%08x SLEEP=%08x\n",hardware.gcc.read(0xf010),hardware.gcc.read(0xf078),hardware.gcc.read(0xf07c),hardware.gcc.read(0xf018),hardware.gcc.read(0xf014));
    ok=core.femtoPhy(!(hardware.rcal.read(0)&0x1e00000));IOLog("NABU USB: stage=FEMTO result=%u CTRL=%08x POR=%08x\n",ok,hardware.phy.read(0x94),hardware.phy.read(0x50));if(!ok){reportFailure("FEMTO",core);return;}
    ok=core.selectUtmiHost();
    IOLog("NABU USB: IP GSNPSID=%08x revision=%08x phase=%s\n",core.coreId(),core.coreRevision(),core.lastPhase());
    IOLog("NABU USB: stage=UTMI-host result=%u SCRATCH=%08x GCTL=%08x USB2=%08x\n",ok,hardware.scratch.read(8),hardware.core.read(0xc110),hardware.core.read(0xc200));
    if(!ok){reportFailure("UTMI-host",core);return;}
    ok=core.resetXhci();IOLog("NABU USB: stage=HCRST result=%u\n",ok);if(!ok){reportFailure("HCRST",core);return;}
    ok=hardware.dma();IOLog("NABU USB: stage=SMMU result=%u\n",ok);if(!ok)return;
    nabu::UsbVbus<nabu::PmicBus> vbus(nabu::pmic());
    auto role=vbus.initializeRole();
    if(role!=nabu::InputError::Ok)IOLog("NABU USB: DRP setup error=%u; self-powered hub can supply VBUS\n",unsigned(role));
    // p174 CABLE GUARD (opt-in nabu-usb-cable-guard=1): p173 armed its guard only
    // around the transfer/recovery layer, and in the p173 run the guard never
    // fired at all - the machine hung BEFORE any Abort/HCE/HCRST trace existed.
    // §51.232 located the gap: the sample point sat inside the native xHCI MMIO
    // boundary, so a hang during AppleUSBXHCI::start()/IOUSBHostFamily matching
    // produced no evidence. This guard samples BEFORE publishing: if a cable or
    // device is already attached when we are about to publish the native driver,
    // skip publishing and keep only the VBUS/role polling loop. That protects the
    // desktop AND leaves the CC/plugin values in the log, which is the datum the
    // earlier rounds never captured.
    {
        int cableGuard=0;
        PE_parse_boot_argn("nabu-usb-cable-guard",&cableGuard,sizeof(cableGuard));
        if(cableGuard==1){
            uint8_t preCc=0,prePlugin=0,preCmd=0,preFault=0;
            auto pe=vbus.status(preCc,prePlugin,preCmd,preFault);
            const bool attached=(pe==nabu::InputError::Ok)&&((preCc&1)||(prePlugin&0x10));
            IOLog("NABU USB: CABLE GUARD prepublish err=%u cc=%02x plugin=%02x otg_cmd=%02x attached=%u\n",
                  unsigned(pe),preCc,prePlugin,preCmd,attached?1u:0u);
            if(attached){
                __atomic_store_n(&gEnumQuarantined,true,__ATOMIC_SEQ_CST);
                IOLog("NABU USB: CABLE GUARD skip native XHCI (device attached before publish); desktop protected, VBUS polling kept\n");
            }
        }
    }
    if(!publishHost())return;
    __atomic_store_n(&gUsb1Published,true,__ATOMIC_RELEASE); // release secondary publisher
    nabu::UsbHostReportPolicy reports;uint64_t diagnosticMs=0;
    uint32_t previous=~0u;bool source=false;unsigned errorRounds=0;
    for(;;){
        drainTransfers();
        const auto hostState=core.snapshot();
        uint32_t usbFault=0;
        if(hardware.dmaReady)usbFault=nabu::usbContextFaults(hardware.smmu.read(nabu_usb::smmu::context_offset(hardware.dmaGlobalPages,hardware.dmaBank)+0x58));
        if(reports.sample(diagnosticMs,hostState,usbFault || (hostState.status&0x1004) ||
            (hostState.runtimeValid && (hostState.iman&3)==1)))reportRuntime(hostState);
        uint8_t cc=0,plugin=0,cmd=0,fault=0;auto e=vbus.status(cc,plugin,cmd,fault);
        bool external=!source&&vbus.externallyPowered(plugin);
        bool wanted=e==nabu::InputError::Ok&&nabu::UsbVbus<nabu::PmicBus>::wantSource(cc,plugin,source);
        if(wanted!=source){
            e=wanted?vbus.enable():vbus.disable();
            if(e==nabu::InputError::Ok){source=wanted;e=vbus.status(cc,plugin,cmd,fault);}
        }
        uint32_t snapshot=uint32_t(cc)|uint32_t(plugin)<<8|uint32_t(cmd)<<16|uint32_t(fault)<<24;
        if(snapshot!=previous || (e!=nabu::InputError::Ok && errorRounds++%60==0)){
            IOLog("NABU USB: CC=%02x USBIN=%02x OTG_CMD=%02x OTG_RT=%02x source=%u external5V=%u error=%u\n",cc,plugin,cmd,fault,source,external,unsigned(e));previous=snapshot;
        }
        const unsigned sleepMs=e==nabu::InputError::Ok?250:1000;
        IOSleep(sleepMs);diagnosticMs+=sleepMs;
    }
}
}
// ---- secondary DWC3 (USB_2 side keyboard connector) -----------------------
class NabuXhciNub2; // global: OSMetaClass macros need external linkage
namespace {
constexpr uint32_t irq2=170; // GIC SPI 138 + 32
NabuXhciNub2 *active2=nullptr;bool line2Attached=false;
struct Usb2IrqCounters {uint32_t arrivals=0,forwarded=0,inactive=0,errors=0,lastStatus=0;} usb2Irqs;
int usb2Mask(bool masked) {
    const int status=armcpu_spi_mask(irq2,masked);
    __atomic_store_n(&usb2Irqs.lastStatus,uint32_t(status),__ATOMIC_RELAXED);
    if(status)__atomic_fetch_add(&usb2Irqs.errors,1,__ATOMIC_RELAXED);
    return status;
}
} // namespace (secondary IRQ helpers)
class NabuXhciNub2 : public IOService {
    OSDeclareDefaultStructors(NabuXhciNub2)
    IOInterruptAction action=nullptr;OSObject *target=nullptr;void *refcon=nullptr;uint32_t enabled=0;
    static void primary(void *) {
        __atomic_fetch_add(&usb2Irqs.arrivals,1,__ATOMIC_RELAXED);
        auto *self=__atomic_load_n(&active2,__ATOMIC_SEQ_CST);
        const auto handler=self?__atomic_load_n(&self->action,__ATOMIC_ACQUIRE):nullptr;
        if(!self || !__atomic_load_n(&self->enabled,__ATOMIC_ACQUIRE) || !handler) {
            __atomic_fetch_add(&usb2Irqs.inactive,1,__ATOMIC_RELAXED);usb2Mask(true);return;
        }
        __atomic_fetch_add(&usb2Irqs.forwarded,1,__ATOMIC_RELAXED);
        handler(self->target,self->refcon,self,0);
    }
public:
    bool interruptEnabled() const {return __atomic_load_n(&enabled,__ATOMIC_ACQUIRE)!=0;}
    IOReturn getInterruptType(int source,int *type) override {
        if(source || !type)return kIOReturnNoInterrupt;*type=kIOInterruptTypeLevel;return kIOReturnSuccess;
    }
    IOReturn registerInterrupt(int source,OSObject *owner,IOInterruptAction handler,void *context) override {
        if(source || !handler)return kIOReturnNoInterrupt;
        if(__atomic_load_n(&action,__ATOMIC_ACQUIRE))return kIOReturnNoResources;
        target=owner;refcon=context;__atomic_store_n(&enabled,0,__ATOMIC_RELEASE);
        __atomic_store_n(&action,handler,__ATOMIC_RELEASE);__atomic_store_n(&active2,this,__ATOMIC_SEQ_CST);
        if(!line2Attached){
            uint32_t config=0;uint64_t route=0;
            auto r=armcpu_spi_attach(irq2,false,primary,nullptr,&config,&route);
            if(r){__atomic_store_n(&active2,nullptr,__ATOMIC_SEQ_CST);__atomic_store_n(&action,nullptr,__ATOMIC_RELEASE);return r;}
            line2Attached=true;
            IOLog("[NABU USB2] GIC intid=%u config=%08x router=%llx level\n",irq2,config,route);
        }
        return usb2Mask(true);
    }
    IOReturn unregisterInterrupt(int source) override {
        if(source)return kIOReturnNoInterrupt;__atomic_store_n(&enabled,0,__ATOMIC_RELEASE);auto r=usb2Mask(true);
        __atomic_store_n(&active2,nullptr,__ATOMIC_SEQ_CST);__atomic_store_n(&action,nullptr,__ATOMIC_RELEASE);
        target=nullptr;refcon=nullptr;return r;
    }
    IOReturn enableInterrupt(int source) override {
        if(source||!__atomic_load_n(&action,__ATOMIC_ACQUIRE))return kIOReturnNoInterrupt;
        __atomic_store_n(&enabled,1,__ATOMIC_RELEASE);const auto status=usb2Mask(false);
        if(status)__atomic_store_n(&enabled,0,__ATOMIC_RELEASE);return status;
    }
    IOReturn disableInterrupt(int source) override {
        if(source)return kIOReturnNoInterrupt;__atomic_store_n(&enabled,0,__ATOMIC_RELEASE);return usb2Mask(true);
    }
};
OSDefineMetaClassAndStructors(NabuXhciNub2,IOService)
namespace {
static NabuUsbXhci *host2=nullptr;static NabuXhciNub2 *nub2=nullptr;
// TLMM tiles: SOUTH 0x03d00000 (gpio4/82), EAST 0x03500000 (gpio49).
// PINGROUP ctl bits: pull[1:0], func[3:2], drive[8:6], oe[9]; io bits in[0]/out[1].
bool keyboardPins(){
    nabu::RegisterWindow south,east;
    if(!south.map(0x03d00000,0x54000)||!east.map(0x03500000,0x32000)){
        IOLog("[NABU USB2] TLMM map failed\n");return false;
    }
    // gpio4: detect, active=pull-up/8mA input, suspend=pull-down/8mA input.
    south.write(0x4000,0xc2); // 0x4000+4*0x1000
    // gpio82: VBUS supply, active=pull-up/4mA output-high, suspend=pull-down/4mA.
    south.write(0x52000,0x242);   // 82*0x1000 = 0x52000
    south.write(0x52004,2);       // output value high
    // gpio49: reset, active=pull-up/4mA output-high.
    east.write(0x31000,0x242);    // 49*0x1000
    east.write(0x31004,2);
    IODelay(20000);
    const uint32_t ctl4=south.read(0x4000),ctl82=south.read(0x52000),ctl49=east.read(0x31000);
    IOLog("[NABU USB2] TLMM gpio4=%08x gpio49=%08x gpio82=%08x io49=%08x io82=%08x\n",
        ctl4,ctl49,ctl82,east.read(0x31004),south.read(0x52004));
    return (ctl4&0x3ff)==0xc2 && (ctl49&0x3ff)==0x242 && (ctl82&0x3ff)==0x242;
}
bool publishSecondary(){
    // Wait until USB1 has finished the ONE-TIME family/metaclass init.
    // Re-running FamilyRegistration/OSKextLoad/preModLoad/static_init here
    // deadlocks IOKit (p97 first boot hung with no AppleUSBXHCI start= line).
    for(unsigned i=0;i<400 && !__atomic_load_n(&gUsb1Published,__ATOMIC_ACQUIRE);++i)IOSleep(50);
    if(!__atomic_load_n(&gUsb1Published,__ATOMIC_ACQUIRE)){
        IOLog("[NABU USB2] USB1 publish gate not open; skip\n");return false;
    }
    IOLog("[NABU USB2] publish gate open (USB1 done)\n");
    nub2=OSTypeAlloc(NabuXhciNub2);
    auto *range=IODeviceMemory::withRange(0xa800000,0x8000);
    const OSObject *objects[]={range};
    auto *ranges=range?OSArray::withObjects(objects,1):nullptr;
    auto *zero=OSData::withBytes("\1\0\0\0",4);
    bool ok=nub2&&ranges&&zero&&nub2->init();
    if(ok){nub2->setDeviceMemory(ranges);nub2->setName("usb-host1");nub2->setProperty("bus-number",zero);
        nub2->setProperty("AAPL,clock-id",1ull,32);ok=nub2->attach(IOService::getPlatform());}
    if(ok){nub2->registerService();host2=new NabuUsbXhci;
        ok=host2&&host2->init()&&host2->configureDmaCache()&&host2->attach(nub2);}
    if(ok){ok=host2->start(nub2);if(!ok)host2->detach(nub2);}
    OSSafeReleaseNULL(zero);OSSafeReleaseNULL(ranges);OSSafeReleaseNULL(range);
    if(!ok){OSSafeReleaseNULL(host2);if(nub2){nub2->terminate(kIOServiceSynchronous);nub2->release();nub2=nullptr;}}
    IOLog("[NABU USB2] AppleUSBXHCI start=%u regs=a800000 IRQ=%u SID=%x\n",ok,irq2,SecondaryUsb::value.sid);
    return ok;
}
void workerSecondary(void *,wait_result_t){
    IOLog("[NABU USB2] worker start\n");
    // v25 fix: workerSecondary used to race USB1's early IOKit MMIO setup and
    // hardware2.map() failed instantly (identical windows map fine seconds later
    // in the USB1 worker). The USB1 publish gate proves the family and MMIO path
    // are live; wait for it (bounded 20 s) before keyboardPins/map.
    unsigned waited=0;
    for(unsigned i=0;i<400 && !__atomic_load_n(&gUsb1Published,__ATOMIC_ACQUIRE);++i){IOSleep(50);++waited;}
    IOLog("[NABU USB2] gate wait=%ums published=%d\n",waited*50,
        __atomic_load_n(&gUsb1Published,__ATOMIC_ACQUIRE)?1:0);
    if(!keyboardPins())return;
    if(!hardware2.map()){IOLog("[NABU USB2] map failed\n");return;}
    nabu::Usb2Core<SecondaryHardware> core(hardware2,SecondaryUsb::value.offsets);
    bool ok=core.clocksAndReset();
    IOLog("[NABU USB2] stage=clocks result=%u phase=%s\n",ok,core.lastPhase());
    if(!ok)goto fail;
    ok=core.femtoPhy(!(hardware2.rcal.read(0)&0x1e00000));
    IOLog("[NABU USB2] stage=FEMTO result=%u CTRL=%08x POR=%08x\n",ok,hardware2.phy.read(0x94),hardware2.phy.read(0x50));
    if(!ok)goto fail;
    ok=core.selectUtmiHost();
    IOLog("[NABU USB2] stage=UTMI result=%u GSNPSID=%08x\n",ok,core.coreId());
    if(!ok)goto fail;
    ok=core.resetXhci();IOLog("[NABU USB2] stage=HCRST result=%u\n",ok);
    if(!ok)goto fail;
    ok=hardware2.dma();IOLog("[NABU USB2] stage=SMMU result=%u\n",ok);
    if(!ok)return;
    IOSleep(2000);
    publishSecondary();
    for(;;){IOSleep(5000);
        const auto s=core.snapshot();
        IOLog("[NABU USB2] alive CMD=%08x STS=%08x PORT0=%08x irq=%u/%u/%u\n",
            s.command,s.status,s.port[0],usb2Irqs.arrivals,usb2Irqs.forwarded,usb2Irqs.inactive);
    }
fail:
    IOLog("[NABU USB2] failed phase=%s block=%u off=%x value=%08x mask=%08x want=%08x\n",
        core.lastPhase(),unsigned(core.failedBlock()),core.failedOffset(),core.failedValue(),core.failedMask(),core.failedExpected());
}
} // namespace

extern "C" bool nabu_usb_publish(IOService *platform){
    if(!platform)return false;thread_t t;
    if(kernel_thread_start(worker,nullptr,&t)!=KERN_SUCCESS)return false;thread_deallocate(t);
    uint32_t keyboard=0;
    if(PE_parse_boot_argn("nabu-usb-keyboard",&keyboard,sizeof(keyboard)) && keyboard==1) {
        thread_t t2;
        if(kernel_thread_start(workerSecondary,nullptr,&t2)==KERN_SUCCESS)thread_deallocate(t2);
        else IOLog("[NABU USB2] worker thread start failed\n");
    }
    return true;
}
