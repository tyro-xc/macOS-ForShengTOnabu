#include <string.h>
// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "NabuInputHardware.h"
namespace nabu {
static PmicBus bus;
PmicBus &pmic(){return bus;}
IOLock *familyRegistrationLock(){
    static IOLock *shared=nullptr;
    IOLock *value=__atomic_load_n(&shared,__ATOMIC_ACQUIRE);
    if(value)return value;
    IOLock *created=IOLockAlloc();if(!created)return nullptr;
    IOLock *expected=nullptr;
    if(!__atomic_compare_exchange_n(&shared,&expected,created,false,__ATOMIC_RELEASE,__ATOMIC_ACQUIRE)){
        IOLockFree(created);return expected;
    }
    return created;
}
bool PmicBus::initialize() {
    // Called once on the input worker before USB/power workers begin.
    static unsigned initializing=0;
    while (__atomic_exchange_n(&initializing,1,__ATOMIC_ACQUIRE)) IOSleep(1);
    if(mapped){__atomic_store_n(&initializing,0,__ATOMIC_RELEASE);return true;}
    if(!lock)lock=IOLockAlloc();
    if(!lock){__atomic_store_n(&initializing,0,__ATOMIC_RELEASE);return false;}
    IOLockLock(lock);
    bool ok=core.map(0x0c440000,0x1100) && owner.map(0x0c40a000,0x26000) &&
            observer.map(0x0e600000,0x100000) && channels.map(0x0c600000,0x2000000);
    if(ok){SpmiV5<PmicBus> arb(*this);ok=arb.geometry();}
    mapped=ok;IOLockUnlock(lock);
    IOLog("NABU INPUT: SPMI-v5 mapped=%u version=%08x\n",ok,core.words?core.read(0):0);
    __atomic_store_n(&initializing,0,__ATOMIC_RELEASE);
    return ok;
}
InputError PmicBus::read(uint8_t sid,uint16_t address,uint8_t &value) {
    if(!mapped)return InputError::Geometry;
    IOLockLock(lock);SpmiV5<PmicBus> arb(*this);auto e=arb.read(sid,address,value);IOLockUnlock(lock);return e;
}
InputError PmicBus::write(uint8_t sid,uint16_t address,uint8_t value) {
    if(!mapped)return InputError::Geometry;
    IOLockLock(lock);SpmiV5<PmicBus> arb(*this);auto e=arb.write(sid,address,value);IOLockUnlock(lock);return e;
}
InputError PmicBus::update(uint8_t sid,uint16_t address,uint8_t mask,uint8_t value) {
    if(!mapped)return InputError::Geometry;
    IOLockLock(lock);SpmiV5<PmicBus> arb(*this);auto e=arb.update(sid,address,mask,value);IOLockUnlock(lock);return e;
}
// Boot-reset probe entry: reuse this proven, locked PmicBus path instead of
// mapping the arbiter a second time from the boot-log thread.
extern "C" int nabu_boot_reset_read_pon(uint8_t *out, char *text, unsigned cap) {
    if (!pmic().initialize()) {
        snprintf(text, cap, "pon read refused: PmicBus init failed");
        return -1;
    }
    uint8_t value = 0;
    InputError e = pmic().read(0, 0x88f, value);  // SID0 PON@0x800 + PON_SOFT_RB_SPARE 0x8f
    if (e != InputError::Ok) {
        snprintf(text, cap, "pon read refused: locked v5 read err=%d", (int)e);
        return -2;
    }
    *out = value;
    snprintf(text, cap, "pon read ok: locked v5 arbiter ppid=008 addr=88f byte=%02x", value);
    return 0;
}

extern "C" int nabu_boot_reset_write_pon(uint8_t value, char *text, unsigned cap) {
    if (!pmic().initialize()) {
        snprintf(text, cap, "pon write refused: PmicBus init failed");
        return -1;
    }
    InputError e = pmic().update(0, 0x88f, 0xfe, value);  // bits[7:1], preserve bit0
    if (e != InputError::Ok) {
        snprintf(text, cap, "pon write refused: locked v5 update err=%d", (int)e);
        return -2;
    }
    uint8_t rb = 0;
    e = pmic().read(0, 0x88f, rb);
    snprintf(text, cap, "pon write done: locked v5 update err=%d readback=%02x", (int)e, rb);
    return e == InputError::Ok && rb == value ? 0 : -3;
}

}
