// SPDX-License-Identifier: BSD-2-Clause-Patent
// nabu (SM8150 / PM8150B) battery: SOC-only read-only fuel-gauge probe.
//
// CONSERVATIVE VARIANT (2026-11-28, p170) + v38 deferred IOPM (2026-12-01):
//   The full variant registered an IOPMPowerSource (registerService/updateStatus)
//   synchronously and that registration made the kernel hang at very early boot
//   (proved by A/B: same kernel boots with nabu-battery=0, hangs with =1).
//   This file KEEPS the read-only diagnostic worker (SOC/MEMIF/voltage/current/
//   temperature + diagnostic slots + IOLog) with NO synchronous registration.
//   v38 adds an OPT-IN deferred path (`nabu-battery-iopm=1`, default off): a
//   separate thread waits until the GUI is up (default 90 s) before creating and
//   registering IOPMPowerSource, staying under autoreset=180 s for recovery.
//
// DESIGN — SAFETY FIRST:
//  * Opt-in only: boot-arg `nabu-battery=1`. Default off; nothing runs unless asked.
//  * READ-ONLY on SPMI for SOC. This file NEVER writes a PMIC register for SOC.
//  * v24 MEMIF extension (opt-in `nabu-battery-memif=1`): voltage/current live in
//    FG SRAM word 0x5cc (BATT_VOLTAGE_CURRENT). Reading it needs the MEMIF window:
//    we write ONLY the three MEMIF control registers below, never WR_DATA, never
//    set MEM_INTF_CTL.WR_EN, and release SRAM access on every exit path. Protocol
//    mirrors mainline qcom_fg.c gen4 (sdm845-mainline 5.19):
//      MEM_INTF_CFG  0x450  set/clear RIF_MEM_ACCESS_REQ (bit7) to request/release
//      MEM_INTF_STS  0x410  poll MEM_INTF_AVAIL (bit0), bounded timeout
//      MEM_INTF_CTL  0x451  ensure WR_EN (bit6) = 0 for reads
//      MEM_INTF_ADDR 0x461/0x462  SRAM word address
//      MEM_INTF_RD_DATA0..3 0x467..  little-endian 4-byte result
//    Decode: voltage = (raw15 & 0x7fff) * 244141 uV (fg_decode_voltage_15b);
//            current = int16(raw16) * 488282 uA (fg_decode_current_16b).
//    If any step times out or errors: release access, report zeros, count failure.
//    SOC-only on purpose: only MONOTONIC_SOC is a plain register.
//
// Register map (mainline qcom_fg.c, ops_fg_gen4 + qcom_fg_get_capacity):
//   FG SOC block base 0x4000; BATT_MONOTONIC_SOC = 0x009 -> absolute 0x4009
//     two equal bytes; percent = DIV_ROUND_CLOSEST((cap-1)*98, 253) + 1
//   design capacity: nabu stock 7150 mAh.
#include "NabuInputHardware.h"
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>

extern "C" {
// v38: the class initializer is exported by late_object() and must be invoked
// explicitly before the first OSTypeAlloc(NabuBattery) (same pattern as the USB
// kit). Without this the gMetaClass is never registered and allocation returns
// null.
extern kmod_info_t g_kernel_kmod_info;
void nabu_battery_static_init(void) __asm__("__GLOBAL__sub_I_NabuBattery.cpp");
}

extern "C" {
// Weak slots declared in BootLog.c. No strong definition on nabu, so references
// from this file must also be weak_import or the kernel link fails.
extern volatile int32_t native_battery_stats[16] __attribute__((weak_import));
extern volatile int32_t native_battery_raw[10] __attribute__((weak_import));
}
static inline volatile int32_t *stats() { return &native_battery_stats ? native_battery_stats : nullptr; }
static inline volatile int32_t *rawSlots() { return &native_battery_raw ? native_battery_raw : nullptr; }

namespace {

// v39: set once the deferred IOPMPowerSource has actually been published, so the
// diagnostic worker can report the REAL power-management state instead of the
// hard-coded "no IOPMPowerSource registration" text it printed in v37/v38 (that
// string was already false after the 90 s registration point).
static volatile int gIopmPublished = 0;

// v39: last good reading, published by the diagnostic worker and reused by the
// deferred IOPMPowerSource. Reusing it (instead of starting a second MEMIF
// session inside startBattery()) keeps the two threads from fighting over the
// FG SRAM access window at the 90 s registration point.
static volatile int32_t gLastPct   = -1;  // -1 = nothing read yet
static volatile int32_t gLastMv    = 0;
static volatile int32_t gLastMa    = 0;
static volatile int32_t gLastDeciC = 0;   // temperature in 0.1 C (Apple convention)

constexpr uint8_t  kFgSid = 2;
constexpr uint16_t rSoc = 0x4009;          // 0x4000 + BATT_MONOTONIC_SOC(0x009)
constexpr uint16_t rReady = 0x4010;        // neighbour-board ref, diagnostic only
constexpr uint16_t rEnable = 0x4046;       // neighbour-board ref, diagnostic only
constexpr unsigned kDesignMah = 7150;      // nabu stock (was wrongly 8720)

struct Reading {
    bool ok = false;                // SOC read succeeded and bytes agreed
    bool ready = false, enabled = false;   // optional diagnostics
    uint8_t socHi = 0, socLo = 0;
    unsigned percent = 0;
    unsigned failures = 0;          // only SOC-read failures count
};

// Read one byte, accumulate failures for mandatory reads. Never writes.
bool rd(uint16_t a, uint8_t &v, Reading &r, bool mandatory) {
    if (nabu::pmic().read(kFgSid, a, v) != nabu::InputError::Ok) {
        if (mandatory) ++r.failures;
        return false;
    }
    return true;
}

// SOC conversion, exactly the mainline formula:
//   DIV_ROUND_CLOSEST((cap-1)*98, 0xff-2) + 1
unsigned socPercent(uint8_t cap) {
    if (cap < 1) return 0;
    return unsigned((((unsigned(cap) - 1) * 98) + 126) / 253 + 1);
}

// Pure read; SOC is the only mandatory value. ready/enable are best-effort.
Reading readBattery() {
    Reading r;
    uint8_t v = 0;
    if (rd(rReady, v, r, false)) r.ready = (v & 0x02) != 0;
    if (rd(rEnable, v, r, false)) r.enabled = (v & 0x80) != 0;
    if (!rd(rSoc, r.socHi, r, true)) return r;
    if (!rd(uint16_t(rSoc + 1), r.socLo, r, true)) return r;
    r.ok = true;
    if (r.socHi == r.socLo) r.percent = socPercent(r.socHi);
    return r;
}

// ---- v29 MEMIF read-only voltage/current (opt-in nabu-battery-memif=1) ----
// v29 FIX: v24-v28 used peripheral 0x44 (that is GEN4_FG_DMA0, not MEMIF) and a
// bogus "STS 0x10 bit0" handshake. Real map (nabu DTB qcom,fg-memif@4300 +
// Xiaomi nabu-r-oss fg-reg.h): mem_if_base=0x4300, registers relative to it.
constexpr uint16_t kMemIntfCfg    = 0x4350;  // MEM_IF_MEM_INTF_CFG: bit7 MEM_ACCESS_REQ, bit5 IACS_SLCT
constexpr uint16_t kImaCtl        = 0x4351;  // MEM_IF_IMA_CTL: bit6 IMA_WR_EN (read keeps 0), bit7 BURST
constexpr uint16_t kImaCfg        = 0x4352;  // MEM_IF_IMA_CFG: bit2 IACS_CLR
constexpr uint16_t kImaOprSts     = 0x4354;  // MEM_IF_IMA_OPR_STS: bit1 IACS_RDY
constexpr uint16_t kImaExpSts     = 0x4355;  // MEM_IF_IMA_EXP_STS: error bits (0x07|0x08|0x10|0x20|0x80)
constexpr uint16_t kMemIntfAddrLo = 0x4361;  // MEM_IF_ADDR_LSB
constexpr uint16_t kMemIntfAddrHi = 0x4362;  // MEM_IF_ADDR_MSB
constexpr uint16_t kMemIntfRdData = 0x4367;  // MEM_IF_RD_DATA0, 4 bytes 0x67..0x6A
constexpr uint8_t  kMemAccessReq  = 0x80;    // INTF_CFG bit7 (inverted logic: set = someone else busy)
constexpr uint8_t  kIacsSlct      = 0x20;    // INTF_CFG bit5
constexpr uint8_t  kIacsRdy       = 0x02;    // IMA_OPR_STS bit1
constexpr uint8_t  kImaErrMask    = 0xBB;    // EXP_STS: IACS_ERR(0x01)|XCT_TYPE(0x02)|DATA_RD(0x08)|DATA_WR(0x10)|ADDR_BURST_WRAP(0x20)|ADDR_STABLE(0x80)
constexpr uint16_t kSramVbatCur   = 0x05cc;  // BATT_VOLTAGE_CURRENT word
constexpr unsigned kMemifTimeoutLoops = 250;  // ~5 ms per poll; bounded (matches upstream tries=250)

// MEMIF result: mv/mA plus a status mask for diagnostics.
struct MemifReading {
    bool accessed = false;   // SRAM access granted
    bool readOk = false;     // 4 data bytes read
    int32_t mv = 0, ma = 0;
    unsigned failures = 0;   // protocol failures (each released before return)
    unsigned stage = 0;      // v29 stage map, see below
    uint8_t ctl = 0, cfg = 0, sts = 0;  // snapshots: ctl=IMA_OPR_STS, cfg=INTF_CFG, sts=IMA_EXP_STS
    uint32_t rawI = 0, rawV = 0;        // v31: raw SRAM words 320/321
    static const unsigned kSweepN = 5;
    uint16_t s1[5] = {0}; unsigned n1 = 0;   // v35: [ibat320, vbat321, w416, temp328, msoc463]
    uint16_t s2[5] = {0}; unsigned n2 = 0;
};

// v29 stage map:
//  0 = INTF_CFG read err          1 = REQ held by firmware (cfg snapshot)
//  2 = REQ|SLCT set write failed  3 = IACS_RDY poll timeout (ctl=opr_sts, sts=exp_sts)
//  4 = IMA_CTL write failed       5 = addr write failed
//  6 = RD_DATA read failed        7 = EXP_STS error after read (sts snapshot)
//  9 = ok
// Read-only session per upstream fg-memif.c: never sets WR_EN (IMA_CTL bit6),
// never writes WR_DATA; release INTF_CFG bit7|bit5 unconditionally on exit.
bool memifReadWord(uint16_t sramAddr, uint32_t &out, MemifReading &m) {
    uint8_t v = 0;
    // 1) busy check: MEM_ACCESS_REQ set = firmware owns SRAM window. Inverting logic.
    if (nabu::pmic().read(kFgSid, kMemIntfCfg, v) != nabu::InputError::Ok) { m.stage = 0; ++m.failures; return false; }
    m.cfg = v;
    if (v & kMemAccessReq) { m.stage = 1; ++m.failures; return false; }
    // 2) request IMA access (upstream sets REQ|SLCT together)
    if (nabu::pmic().update(kFgSid, kMemIntfCfg, kMemAccessReq | kIacsSlct, kMemAccessReq | kIacsSlct) != nabu::InputError::Ok) {
        m.stage = 2; ++m.failures; return false;
    }
    m.accessed = true;
    // 3) wait IACS_RDY on IMA_OPR_STS bit1 (upstream: 30us then <=250 x 5-7ms)
    nabu::pmic().delayUs(35);
    bool granted = false;
    for (unsigned i = 0; i < kMemifTimeoutLoops; ++i) {
        if (nabu::pmic().read(kFgSid, kImaOprSts, v) != nabu::InputError::Ok) { ++m.failures; break; }
        m.ctl = v;
        if (v & kIacsRdy) { granted = true; break; }
        nabu::pmic().delayUs(5000);
    }
    if (!granted) {
        // capture exception state for diagnostics
        uint8_t e = 0;
        if (nabu::pmic().read(kFgSid, kImaExpSts, e) == nabu::InputError::Ok) m.sts = e;
        m.stage = 3; ++m.failures; return false;
    }
    // 4) single-mode read access config: IMA_CTL bits7:6 = 0 (read, non-burst)
    if (nabu::pmic().update(kFgSid, kImaCtl, 0xC0, 0) != nabu::InputError::Ok) { m.stage = 4; ++m.failures; return false; }
    // 5) set SRAM address (LSB then MSB) — pure writes: upstream fg_set_address
    //    never reads these registers; v29 update() failed here because its
    //    leading read() of the (likely write-only) ADDR regs errored out.
    // v35 CRITICAL FIX: LSB first, MSB last (exact upstream fg_set_address order).
    // v33/v34 wrote MSB first — the MSB write likely latches the address, so every
    // transaction read (old_LSB|new_MSB) and results tracked transaction INDEX, not
    // the requested word (cross-boot value-by-index consistency proved it).
    if (nabu::pmic().write(kFgSid, kMemIntfAddrLo, uint8_t(sramAddr & 0xff)) != nabu::InputError::Ok) {
        m.stage = 5; ++m.failures; return false;   // LSB write failed
    }
    if (nabu::pmic().write(kFgSid, kMemIntfAddrHi, uint8_t(sramAddr >> 8)) != nabu::InputError::Ok) {
        m.stage = 6; ++m.failures; return false;   // MSB write failed
    }
    // 5b) IACS_RDY recheck after address set (upstream checks twice)
    if (nabu::pmic().read(kFgSid, kImaOprSts, v) == nabu::InputError::Ok && !(v & kIacsRdy)) {
        m.stage = 5; ++m.failures; return false;   // RDY dropped after addr set
    }
    // 6) read exactly 2 bytes — GEN4 SRAM word = 2 bytes (fg-memif.c num_bytes_per_word)
    uint8_t d[2] = {0, 0};
    for (unsigned i = 0; i < 2; ++i) {
        if (nabu::pmic().read(kFgSid, uint16_t(kMemIntfRdData + i), d[i]) != nabu::InputError::Ok) {
            m.stage = 7; ++m.failures; return false;
        }
    }
    // 7) transaction error check
    if (nabu::pmic().read(kFgSid, kImaExpSts, v) == nabu::InputError::Ok) {
        m.sts = v;
        if (v & kImaErrMask) { m.stage = 8; ++m.failures; return false; }
    }
    out = uint32_t(d[0]) | (uint32_t(d[1]) << 8);   // 16-bit SRAM word, LE (fg_get_sram_prop)
    m.readOk = true;
    m.stage = 9;
    return true;
}

// v34 FINAL map — empirically calibrated on-device (v32/v33 two-round sweeps):
//   word 320 IBAT  (s16, 488.282uA/bit, live: 1357->40 between rounds)
//   word 416 VBAT  (15b, 244.141uV/bit -> 0x4529 = 4322.8 mV @ 99% SOC)  NOTE:
//          differs from nabu-r-oss driver's VBAT_FINAL=321 (reads ~0x0196 there,
//          not voltage); word 416 verified stable & plausible.
//   word 328 BATT_TEMP (raw/1000 = 18.05C, v32/v33 verified)
//   word 463 MONOTONIC_SOC (raw/100 = 99.84% @99% SOC, v32 verified)
static const uint16_t kSweepWords[5] = {320, 321, 416, 328, 463};

void memifSweepRound(uint16_t *out, unsigned &n, MemifReading &m) {
    for (unsigned k = 0; k < 5; ++k) {
        uint32_t raw = 0;
        bool ok = memifReadWord(kSweepWords[k], raw, m);
        if (m.accessed) {
            if (nabu::pmic().update(kFgSid, kMemIntfCfg, kMemAccessReq | kIacsSlct, 0) != nabu::InputError::Ok) ++m.failures;
            m.accessed = false;
        }
        if (ok) out[n++] = uint16_t(raw & 0xffff);
    }
}

void memifSweepAll(MemifReading &m) {
    memifSweepRound(m.s1, m.n1, m);
    for (unsigned i = 0; i < 300; ++i) nabu::pmic().delayUs(10000);  // ~3 s
    memifSweepRound(m.s2, m.n2, m);
    if (m.n1 >= 2) {
        const int16_t si = int16_t(m.s1[0]);
        m.ma = int32_t((int64_t(si) * 488282LL) / 1000000LL);
        m.mv = int32_t((uint64_t(m.s1[1] & 0x7fff) * 244141ULL) / 1000000ULL);
        m.rawI = m.s1[0]; m.rawV = m.s1[1];
    }
}
// ---- end v29 MEMIF ----

// CONSERVATIVE worker: read SOC + fill diagnostic slots + log. No IOPMPowerSource.
// v36: one round is extracted so opt-in `nabu-battery-periodic=1` can repeat it;
// default stays one-shot (v35 behaviour unchanged).
static void workerRound(unsigned round) {
    if (round) IOLog("NABU BATT: periodic round=%u\n", round);
    // NOTE: pmic().initialize() is already called by nabu_input_start() before
    // this worker is launched. If SPMI is not mapped, read() fails safe below.
    Reading r = readBattery();
    // v24: optional MEMIF voltage/current, strictly opt-in.
    int memif = 0;
    PE_parse_boot_argn("nabu-battery-memif", &memif, sizeof(memif));
    MemifReading mem{};
    // v37: word 328 is GEN4 FG BATT_TEMP_WORD (BATT_TEMP_OFFSET=0): 10-bit
    // signed, 0.25 C per LSB. Old /1000 decode printed 0.10 C and was wrong.
    int32_t tempMilliC = 0;
    if (memif == 1) {
        memifSweepAll(mem);
        // v38 SOC fix: word 463 is NOT a percentage. 0x0075 (=117) is not 1% SOC;
        // the old "raw/100 = 99.84%" note was taken during the v33/v34 MSB-first
        // address-latch bug (it read a transaction index, not the requested word).
        // The authoritative SOC is the 0x4009 register read in readBattery() above
        // (percentage=99). Keep word 463 as a raw diagnostic only, no percent.
        if (mem.readOk && mem.n1 >= 4) {
            int32_t raw10 = int32_t(mem.s1[3] & 0x3ff);
            if (raw10 & 0x200) raw10 -= 0x400;           // sign-extend bit 9
            tempMilliC = raw10 * 250;                    // 0.25 C / LSB
        }
        const uint32_t tempFrac = uint32_t(tempMilliC < 0 ? -tempMilliC : tempMilliC) % 1000u;
        IOLog("NABU BATT: MEMIF r1 ibat320=%04x(%dma) vbat321=%04x(%dmv) w416=%04x temp328=%04x(%d.%03uC) w463=%04x(raw) | r2 ibat=%04x vbat=%04x w416=%04x | fail=%u stage=%u ctl=%02x sts=%02x\n",
              mem.s1[0], mem.ma, mem.s1[1], mem.mv, mem.s1[2], mem.s1[3],
              tempMilliC / 1000, tempFrac, mem.s1[4],
              mem.s2[0], mem.s2[1], mem.s2[2],
              mem.failures, mem.stage, mem.ctl, mem.sts);
    }
    // Fill the shared diagnostic slots. BootLog.c already prints these as
    // [battery] and [battery-raw] rows — no change to BootLog.c is needed.
    if (volatile int32_t *rw = rawSlots()) {
        rw[0] = int32_t(r.percent * 100);              // percent*100
        rw[1] = r.socHi; rw[2] = r.socLo;
        rw[3] = int32_t(mem.mv & 0xffff); rw[4] = int32_t((mem.mv >> 16) & 0xffff);
        rw[5] = int32_t(mem.ma & 0xffff); rw[6] = int32_t((mem.ma >> 16) & 0xffff);
        rw[7] = (r.ready ? 1 : 0) | (r.enabled ? 2 : 0) | (r.ok ? 4 : 0) |
                (mem.readOk ? 8 : 0);
        rw[8] = int32_t(r.failures + mem.failures);
    }
    if (volatile int32_t *st = stats()) {
        st[0] = r.ok ? 1 : -1;                    // stage: 1 = read ok
        st[1] = int32_t(r.percent);
        st[2] = mem.readOk ? mem.mv : 0;          // voltage (v24 MEMIF, opt-in)
        st[3] = mem.readOk ? mem.ma : 0;          // current (v24 MEMIF, opt-in)
        st[4] = mem.readOk ? tempMilliC / 100 : 0; // temperature in deci-C (v37)
        st[5] = int32_t(r.ok ? 1 : 0);
        st[6] = mem.readOk ? 1 : 0;               // memif stage marker
        st[8] = int32_t(r.failures + mem.failures);
        st[11] = int32_t(kDesignMah);
        st[12] = int32_t(kDesignMah);
    }
    // v39: report the real PM state. In v37/v38 these two lines printed a
    // hard-coded "no IOPMPowerSource registration" / "no power service" even
    // after the deferred registration had succeeded, which was misleading.
    const char *pmState = gIopmPublished ? "IOPMPowerSource registered"
                                         : "no IOPMPowerSource registration";
    IOLog("NABU BATT: CONSERVATIVE SOC-only ok=%u ready=%u enabled=%u soc=%u/%u "
          "pct=%u fail=%u cap=%umAh mv=%d ma=%d (%s)\n",
          r.ok, r.ready, r.enabled, r.socHi, r.socLo, r.percent,
          r.failures + mem.failures, kDesignMah, mem.mv, mem.ma, pmState);
    // v39: publish the snapshot the deferred IOPMPowerSource will consume.
    if (r.ok && r.socHi == r.socLo) gLastPct = int32_t(r.percent);
    if (mem.readOk) {
        gLastMv = mem.mv;
        gLastMa = mem.ma;
        gLastDeciC = tempMilliC / 100;
    }
    if (!r.ok) {
        IOLog("NABU BATT: SOC read failed; no percentage published\n");
        return;
    }
    if (r.socHi != r.socLo) {
        IOLog("NABU BATT: SOC bytes disagree (%02x/%02x); refusing percentage\n",
              r.socHi, r.socLo);
        return;
    }
    IOLog("NABU BATT: percentage=%u (%s)\n", r.percent,
          gIopmPublished ? "published via IOPMPowerSource"
                         : "diagnostic slots only, no power service");
}

// v36: opt-in periodic reporting. Bounded to 8 rounds x 30 s so it covers the
// whole autoreset=180 s window and then stops; no IOService registration and
// no extra PMIC writes beyond the existing read-only MEMIF session.
void worker(void *context, wait_result_t) {
    (void)context;  // platform not needed: we do not attach any IOService
    int periodic = 0;
    PE_parse_boot_argn("nabu-battery-periodic", &periodic, sizeof(periodic));
    const unsigned rounds = (periodic == 1) ? 8 : 1;
    for (unsigned i = 0; i < rounds; ++i) {
        workerRound(i + 1);
        if (i + 1 < rounds) IOSleep(30000);
    }
}
// v38: opt-in DELAYED IOPMPowerSource registration (nabu-battery-iopm=1).
// The full variant registered IOPMPowerSource synchronously at very early boot
// and hung the kernel (A/B proven). Here we keep the read-only diagnostic worker
// unchanged and add a SEPARATE thread that waits until the GUI is up (default
// 90 s, well after WindowServer starts at ~40 s) before attach/register, and the
// wait stays below autoreset=180 s so the watchdog can still recover on a hang.
class NabuBattery : public IOPMPowerSource {
    OSDeclareDefaultStructors(NabuBattery)
public:
    bool init() override { return IOPMPowerSource::init(); }
    void numberProp(const char *key, unsigned long long v) {
        OSNumber *n = OSNumber::withNumber(v, 32);
        if (n) { setProperty(key, n); n->release(); }
    }
    bool startBattery() {
        // v39: use the diagnostic worker's last good reading instead of opening a
        // second MEMIF session here (avoids racing the worker over the FG SRAM
        // access window). Fall back to a direct register read only if the worker
        // has not produced anything yet.
        int32_t pct = gLastPct;
        if (pct < 0) {
            Reading r = readBattery();
            if (!r.ok || r.socHi != r.socLo) return false;
            pct = int32_t(r.percent);
        }
        if (pct > 100) pct = 100;
        if (pct < 0) pct = 0;
        // Properties MUST be set before registerService()/updateStatus().
        //
        // v39 BUG FIX: v38 published setMaxCapacity(7150 /* mAh */) together with
        // setCurrentCapacity(99 /* percent */). CurrentCapacity and MaxCapacity
        // are a ratio in ONE unit, so that pair reads as 99/7150 = 1.4 %, i.e. a
        // permanently flat battery. The reference nabu port publishes the percent
        // scale (MaxCapacity=100, CurrentCapacity=percent) and exposes the real
        // mAh figures through the raw capacity keys, which is what we do now.
        setBatteryInstalled(true);
        setMaxCapacity(100);
        setCurrentCapacity((unsigned)pct);
        setAtCriticalLevel(false);
        setExternalConnected(false);      // charger state is not read on this port yet
        setExternalChargeCapable(false);
        setIsCharging(false);
        setTimeRemaining(0xffff);         // unknown
        if (gLastMv > 0) setVoltage((unsigned)gLastMv);
        setAmperage((int)gLastMa);
        numberProp("Temperature", (unsigned long long)gLastDeciC);   // 0.1 C
        numberProp("DesignCapacity", kDesignMah);
        numberProp("AppleRawMaxCapacity", kDesignMah);
        numberProp("NominalChargeCapacity", kDesignMah);
        numberProp("AppleRawCurrentCapacity",
                   (unsigned long long)((uint64_t)kDesignMah * (uint64_t)pct / 100u));
        if (volatile int32_t *st = stats()) { st[0] = 4; st[1] = pct; }
        return true;
    }
    void publishBattery() { registerService(); updateStatus(); }
};
OSDefineMetaClassAndStructors(NabuBattery, IOPMPowerSource)

// v40 probe: v39 hung the machine (no USB enumeration, no autoreset return at
// +410 s). The only new kernel-side calls in v39 were the two registry scans
// (getMatchingServices / waitForService). IOService::getMatchingServices() drives
// the IOKit matching machinery, which is not safe to invoke from an arbitrary
// kernel thread - it can block on the service-plane lock or the matching thread.
// v40 keeps the property-unit fix (the real bug) and drops BOTH registry scans.
// What is left is pure dictionary/registry-state reading on our own object:
//   getProperty()        - plain OSDictionary lookup, cannot block
//   getRegistryEntryID() - non-zero proves we are in the registry
//   inPlane(gIOServicePlane) - proves we are attached and published
// The "does powerd consume it" question is answered by looking at the screen
// (battery icon / percentage), which is a far better oracle than a kernel probe.
static void iopmProbe(NabuBattery *b) {
    IOSleep(30000);  // let the notification settle; still far under autoreset=180s
    OSObject *installed = b->getProperty("BatteryInstalled");
    OSObject *cap = b->getProperty("CurrentCapacity");
    OSObject *maxcap = b->getProperty("MaxCapacity");
    OSObject *volt = b->getProperty("Voltage");
    OSObject *amp = b->getProperty("Amperage");
    OSObject *temp = b->getProperty("Temperature");
    OSNumber *ni = OSDynamicCast(OSNumber, installed);
    OSNumber *nc = OSDynamicCast(OSNumber, cap);
    OSNumber *nm = OSDynamicCast(OSNumber, maxcap);
    OSNumber *nv = OSDynamicCast(OSNumber, volt);
    OSNumber *na = OSDynamicCast(OSNumber, amp);
    OSNumber *nt = OSDynamicCast(OSNumber, temp);
    IOLog("NABU BATT: PROBE readback installed=%d cap=%d maxcap=%d mV=%d mA=%d deciC=%d\n",
          ni ? int(ni->unsigned32BitValue()) : -1,
          nc ? int(nc->unsigned32BitValue()) : -1,
          nm ? int(nm->unsigned32BitValue()) : -1,
          nv ? int(nv->unsigned32BitValue()) : -1,
          na ? int(int32_t(na->unsigned32BitValue())) : -1,
          nt ? int(nt->unsigned32BitValue()) : -1);
    IOLog("NABU BATT: PROBE registry id=%llu inPlane=%d\n",
          (unsigned long long)b->getRegistryEntryID(),
          b->inPlane(gIOServicePlane) ? 1 : 0);
    IOLog("NABU BATT: PROBE done\n");
}

void iopmWorker(void *context, wait_result_t) {
    IOService *platform = static_cast<IOService *>(context);
    int delayMs = 90000;
    PE_parse_boot_argn("nabu-battery-iopm-delay-ms", &delayMs, sizeof(delayMs));
    if (delayMs < 5000) delayMs = 5000;      // clamp low
    if (delayMs > 150000) delayMs = 150000;  // stay < autoreset 180s
    IOLog("NABU BATT: IOPM arm delay=%dms (deferred registration)\n", delayMs);
    IOSleep((unsigned)delayMs);
    IOLog("NABU BATT: IOPM attach begin\n");
    // v38: register the NabuBattery gMetaClass before the first allocation.
    // Serialize with other family registrations (USB/power) using the shared lock.
    {
        nabu::FamilyRegistration registration;
        if (!registration.valid()) { IOLog("NABU BATT: IOPM registration lock failed; disabled this boot\n"); if (platform) platform->release(); return; }
        void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (!handle) { IOLog("NABU BATT: IOPM preModLoad failed; disabled this boot\n"); if (platform) platform->release(); return; }
        nabu_battery_static_init();
        if (OSMetaClass::postModLoad(handle) != kOSReturnSuccess) {
            IOLog("NABU BATT: IOPM postModLoad failed; disabled this boot\n"); if (platform) platform->release(); return;
        }
        IOLog("NABU BATT: IOPM class registered\n");
    }
    NabuBattery *b = OSTypeAlloc(NabuBattery);
    if (!b) { IOLog("NABU BATT: IOPM alloc failed; disabled this boot\n"); if (platform) platform->release(); return; }
    if (!b->init()) { IOLog("NABU BATT: IOPM init failed; disabled this boot\n"); b->release(); if (platform) platform->release(); return; }
    if (!platform || !b->attach(platform)) {
        IOLog("NABU BATT: IOPM attach failed; disabled this boot\n");
        b->release(); if (platform) platform->release(); return;
    }
    IOLog("NABU BATT: IOPM attach ok\n");
    if (!b->startBattery()) {
        IOLog("NABU BATT: IOPM startBattery failed; detaching\n");
        b->detach(platform); b->release(); platform->release(); return;
    }
    IOLog("NABU BATT: IOPM registerService begin\n");
    b->publishBattery();
    IOLog("NABU BATT: IOPM registerService end (published percent=%u)\n",
          (unsigned)(stats() ? stats()[1] : 0));
    // v39: flip the diagnostic state, then probe. Probe BEFORE release so `b` is
    // guaranteed valid (we still hold the allocation reference here).
    gIopmPublished = 1;
    iopmProbe(b);
    b->release();        // registry keeps the service after registerService()
    platform->release(); // drop our retain
}
} // namespace

extern "C" bool nabu_battery_publish(IOService *platform) {
    // 1) Always start the read-only diagnostic worker (v35/v36/v37 behaviour).
    thread_t t;
    if (kernel_thread_start(worker, nullptr, &t) != KERN_SUCCESS) return false;
    thread_deallocate(t);
    // 2) Opt-in deferred IOPMPowerSource registration (v38). Default off.
    int iopm = 0;
    PE_parse_boot_argn("nabu-battery-iopm", &iopm, sizeof(iopm));
    if (iopm == 1 && platform) {
        platform->retain();
        thread_t t2;
        if (kernel_thread_start(iopmWorker, platform, &t2) == KERN_SUCCESS) {
            thread_deallocate(t2);
            IOLog("NABU BATT: IOPM thread started (deferred registration)\n");
        } else {
            platform->release();
            IOLog("NABU BATT: IOPM thread start failed\n");
        }
    }
    return true;
}
