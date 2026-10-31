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
         * Bring-up fallback so the kernel handoff has a seed at all: mix the
         * generic counter with sub-microsecond jitter. This is NOT
         * cryptographically secure and must be replaced by the real hardware
         * entropy source before anything relies on it. */
        lk_u64 first, second;
        __asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(first));
        for (volatile lk_u32 spin = 0; spin < 64; ++spin) __asm__ volatile("yield");
        __asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(second));
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(features));
        *value = (second - first) ^ (second << 17) ^ (features << 3) ^ 0x9e3779b97f4a7c15ULL;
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
