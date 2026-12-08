/* Probe: can Mesa's ir3 compiler be created for Adreno 640 (nabu / SM8150-AC)?
 *
 * This mirrors exactly what NativeMetal's nm_air_compiler_create() does
 * (cpp/air-to-nir/src/air_to_nir_cabi.cpp:221-292), minus the two chip gates
 * that upstream hard-coded for A740/A750.
 *
 * Pass criterion: a640 must yield dev_info with gen==6 AND a non-NULL
 * ir3_compiler. Control: a740 must still yield gen==7. If both succeed but
 * report identical gen, the chip_id plumbing is broken.
 */
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#include "freedreno/common/freedreno_dev_info.h"
#include "freedreno/ir3/ir3_compiler.h"

static int failures;

static void probe(const char *label, uint64_t chip_id, int expect_gen)
{
    struct fd_dev_id id;
    memset(&id, 0, sizeof(id));
    id.gpu_id = 0;
    id.chip_id = chip_id;

    printf("\n=== %s   chip_id=0x%08llx ===\n", label,
           (unsigned long long)chip_id);
    printf("  derived gpu_id    : %u\n", fd_dev_gpu_id(&id));

    const struct fd_dev_info *info = fd_dev_info_raw(&id);
    if (!info) {
        printf("  dev_info          : NULL  -> UNSUPPORTED CHIP\n");
        failures++;
        return;
    }

    int gen = (int)fd_dev_gen(&id);
    printf("  gen               : %d (expected %d) %s\n", gen, expect_gen,
           gen == expect_gen ? "OK" : "MISMATCH");
    if (gen != expect_gen)
        failures++;

    printf("  highest_bank_bit  : %u\n", info->highest_bank_bit);
    printf("  ubwc_swizzle      : %u\n", info->ubwc_swizzle);
    printf("  macrotile_mode    : %u\n", info->macrotile_mode);
    printf("  num_ccu           : %u\n", info->num_ccu);
    printf("  fibers_per_sp     : %u\n", info->fibers_per_sp);
    printf("  gmem_align        : %u x %u\n", info->gmem_align_w,
           info->gmem_align_h);
    printf("  has_scalar_alu    : %d\n", (int)info->props.has_scalar_alu);
    printf("  storage_16bit     : %d\n", (int)info->props.storage_16bit);
    printf("  has_early_preamble: %d\n", (int)info->props.has_early_preamble);

    /* Exactly NativeMetal's option set. */
    struct ir3_compiler_options opts;
    memset(&opts, 0, sizeof(opts));
    opts.disable_cache = true;
    opts.push_ubo_with_preamble = true;
    opts.bindless_fb_read_descriptor = -1;
    opts.bindless_fb_read_slot = -1;
    opts.storage_16bit = info->props.storage_16bit;
    opts.storage_8bit = false;
    opts.uche_trap_base = 0x0001fffffffff000ull;

    struct ir3_compiler *c = ir3_compiler_create(NULL, &id, info, &opts);
    printf("  ir3_compiler_create: %s\n", c ? "OK" : "NULL -> FAILED");
    if (!c) {
        failures++;
        return;
    }

    printf("  compiler->gen     : %u\n", c->gen);
    printf("  has_predication   : %d\n", (int)c->has_predication);
    printf("  num_predicates    : %u\n", c->num_predicates);
    printf("  max_const_compute : %u\n", c->max_const_compute);
    printf("  max_const_frag    : %u\n", c->max_const_frag);
    printf("  has_preamble      : %d\n", (int)c->has_preamble);

    if (c->gen != (uint32_t)expect_gen) {
        printf("  !! compiler gen does not match dev_info gen\n");
        failures++;
    }

    ir3_compiler_destroy(c);
}

int main(void)
{
    printf("Mesa ir3 A640 capability probe\n");

    probe("A640  nabu   ", 0x06040001ull, 6);
    probe("A740  sheng  ", 0x43050a01ull, 7);
    probe("A750         ", 0x43051401ull, 7);

    printf("\n=== RESULT: %s (%d failure%s) ===\n", failures ? "FAILED" : "ALL PASS",
           failures, failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
