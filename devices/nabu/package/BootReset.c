// SPDX-License-Identifier: MIT
// nabu autoreset v12: reboot reason via the locked PmicBus path proven in v11.
// EARLY_BOOT never touches hardware: the first probe call (made by boot_reset_arm)
// reports PSCI only. Later calls from the boot-log thread read PON 0x88f.
// autoreset-clean=0 is required: the cell is written immediately before PSCI
// SYSTEM_RESET in boot_reset_bootloader, after that round's log is committed.
#include <stdint.h>
#include <string.h>
#include <kern/thread.h>
#include <machine/machine_routines.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <kern/sched.h>
#include <pexpert/pexpert.h>

enum { PsciVersion = 0x84000000u, PsciSystemReset = 0x84000009u };

static uint64_t psci(uint64_t fid) {
  register uint64_t x0 __asm__("x0") = fid, x1 __asm__("x1") = 0, x2 __asm__("x2") = 0, x3 __asm__("x3") = 0;
  __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) :: "memory", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13",
                   "x14", "x15", "x16", "x17");
  return x0;
}

extern int nabu_boot_reset_read_pon(uint8_t *out, char *text, unsigned cap);
extern int nabu_boot_reset_write_pon(uint8_t value, char *text, unsigned cap);

int boot_reset_probe(char *text, unsigned cap) {
  static unsigned calls;
  const uint64_t ver = psci(PsciVersion);
  if (__atomic_fetch_add(&calls, 1, __ATOMIC_RELAXED) == 0) {
    snprintf(text, cap, "psci v%x | early-boot: hardware skipped", (unsigned)ver);
    return 0;
  }
  uint8_t cell = 0xff;
  char pon[200];
  nabu_boot_reset_read_pon(&cell, pon, sizeof pon);
  snprintf(text, cap, "psci v%x | %s", (unsigned)ver, pon);
  return 0;
}

int boot_reset_mark_bootloader(char *text, unsigned cap) {
  snprintf(text, cap, "mark deferred to reset (early-boot safe)");
  return 0;
}
int boot_reset_watchdog(uint32_t deadline, char *text, unsigned cap) {
  (void)deadline;
  snprintf(text, cap, "watchdog deferred to reset (early-boot safe)");
  return 1;
}
int boot_reset_bootloader(char *text, unsigned cap) {
  char wr[200];
  int rc = nabu_boot_reset_write_pon(0x04, wr, sizeof wr);  // bootloader magic 2 << 1
  snprintf(text, cap, "pon mark: %s (rc=%d); PSCI SYSTEM_RESET", wr, rc);
  if (rc != 0) return 90;  // refuse to reset if the cell was not written
  psci(PsciSystemReset);
  return 99;
}
