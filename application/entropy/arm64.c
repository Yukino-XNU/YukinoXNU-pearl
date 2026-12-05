#include <lk/entropy.h>
#include <lk/secure_rng.h>

int lk_entropy_word(lk_u64 *value)
{
    lk_u64 features, result;
    lk_u32 available;
    __asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(features));
    if (!value) return -2;
    if (lk_secure_rng_enabled()) return lk_secure_rng_word(value);
    if (((features >> 60) & 15) != 1) {
        /* No FEAT_RNG (Cortex-A55/A78 are ARMv8.2) and no secure-RNG service.
         * Bring-up fallback so early boot and Skywalk/BSD callers (e.g.
         * flowidns_allocate_flowid) never see repeated 32-bit values within a
         * single 13 MHz cntpct_el0 tick across 8 CPUs. Mix an atomic sequence
         * counter with cntpct_el0 and mpidr_el1 via SplitMix64 finalization.
         * This is NOT cryptographically secure; replace with verified hardware
         * entropy before any security-critical use. */
        static lk_u64 fallback_seq;
        lk_u64 ticks, cpu, sctlr, seq, z;
        __asm__ volatile("mrs %0, cntpct_el0" : "=r"(ticks));
        __asm__ volatile("mrs %0, mpidr_el1" : "=r"(cpu));
        __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
        if (sctlr & 1ULL) {
            lk_u32 status;
            lk_u64 step = 0x9e3779b97f4a7c15ULL;
            __asm__ volatile(
                "1:\n\t"
                "ldxr %0, [%2]\n\t"
                "add %0, %0, %3\n\t"
                "stxr %w1, %0, [%2]\n\t"
                "cbnz %w1, 1b\n"
                : "=&r"(seq), "=&r"(status)
                : "r"(&fallback_seq), "r"(step)
                : "memory");
        } else {
            fallback_seq += 0x9e3779b97f4a7c15ULL;
            seq = fallback_seq;
        }
        z = seq ^ (ticks * 0xbf58476d1ce4e5b9ULL) ^ (cpu * 0x94d049bb133111ebULL);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        *value = z ^ (z >> 31);
        return 0;
    }
    /* FEAT_RNG RNDRRS reseeds its DRBG before returning. Numeric sysreg syntax
     * permits the generic ARMv8 build; feature detection precedes execution. */
    /* Darwin's assembler treats ';' as a comment, unlike the ELF target. */
    __asm__ volatile("mrs %0, S3_3_C2_C4_1\n\tcset %w1, ne"
                     : "=r"(result), "=r"(available) : : "cc");
    if (!available) return -1;
    *value = result;
    return 0;
}
