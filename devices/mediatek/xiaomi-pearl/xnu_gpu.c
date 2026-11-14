/*
 * Pearl G0: read-only MT6895 GPU power prerequisite snapshot.
 *
 * References: MediaTek gpufreq_mt6895.c/.h and mtk-scpsys-mt6895.c,
 * plus the staged dependency-probe approach in ios_plj110 patch 0218.
 * MT6993 RPC/GPR offsets and its mailbox ABI do not apply to MT6895:
 * command 7 here is COMMIT, not ACTIVE_SLEEP_CONTROL.
 *
 * Level 1 maps only the always-on SPM page. Even powered MFG domains do not
 * establish GPUEB firmware readiness or a usable GPU interconnect. No GPU,
 * RPC, GPUEB, mailbox or reserved-memory access is attempted in G0. Level 2
 * then runs the MT6895 GPUEB power/capability handshake. Level 3 also tests
 * the idle G610 soft reset and L2 cycle while holding our power reference.
 */
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <lk/xnu_console.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern kern_return_t thread_terminate(thread_t);

#define SPM_BASE             0x1c001000UL
#define SPM_SIZE             0x1000UL
#define SPM_MFG0_PWR_CON     0xeb8U
#define SPM_XPU_PWR_STATUS   0xf3cU
#define SPM_XPU_PWR_STATUS_2 0xf40U
#define MFG_PWR_ACK          0xc0000000U
#define MFG0_STATUS          (1U << 1)
#define MFG0_1_STATUS        0x6U
#define MFG_DOMAIN_COUNT    13U

static uint32_t probe_started;
static int probe_level;
static int wifi_level;

void pearl_gpu_probe_start(void);
extern void pearl_gpueb_probe(unsigned);
extern void pearl_wifi_power_probe(void);

static uint32_t
spm_read(vm_offset_t base, unsigned offset)
{
    return *(volatile uint32_t *)(base + offset);
}

static int
pearl_board(void)
{
    DTEntry node;
    const void *value;
    unsigned length;
    static const char compatible[] = "mediatek,mt6895-inherited-display";

    return SecureDTLookupEntry(NULL, "/yukino-framebuffer", &node) == kSuccess &&
        SecureDTGetProperty(node, "compatible", &value, &length) == kSuccess &&
        length == sizeof(compatible) && !memcmp(value, compatible, length);
}

static void
gpu_snapshot(void)
{
    uint32_t power[MFG_DOMAIN_COUNT], status, second, after, second_after;
    vm_offset_t spm;
    unsigned i;
    int valid = 1;

    printf("YukinoXNU: GPU G0 start; read-only MT6895 SPM snapshot\n");
    spm = ml_io_map(SPM_BASE, SPM_SIZE);
    if (!spm) {
        printf("YukinoXNU: GPU G0 SPM mapping failed\n");
        return;
    }
    status = spm_read(spm, SPM_XPU_PWR_STATUS);
    second = spm_read(spm, SPM_XPU_PWR_STATUS_2);
    for (i = 0; i < MFG_DOMAIN_COUNT; ++i) {
        power[i] = spm_read(spm, SPM_MFG0_PWR_CON + i * 4);
        if (power[i] == UINT32_MAX) valid = 0;
    }
    after = spm_read(spm, SPM_XPU_PWR_STATUS);
    second_after = spm_read(spm, SPM_XPU_PWR_STATUS_2);
    /* ml_io_map allocates a permanent I/O mapping. Keep this one-shot board
     * mapping; ml_io_unmap only accepts mappings from the unmappable API. */

    printf("YukinoXNU: GPU G0 XPU_PWR_STATUS=%08x/%08x second=%08x/%08x\n",
        status, after, second, second_after);
    for (i = 0; i < MFG_DOMAIN_COUNT; ++i)
        printf("YukinoXNU: GPU G0 SPM[%03x] MFG%u_PWR_CON=%08x\n",
            SPM_MFG0_PWR_CON + i * 4, i, power[i]);

    if (!valid || status == UINT32_MAX || second == UINT32_MAX ||
        status != after || second != second_after) {
        printf("YukinoXNU: GPU G0 invalid/unstable snapshot; power state unconfirmed\n");
    } else {
        int mfg0 = (status & second & MFG0_STATUS) == MFG0_STATUS &&
            (power[0] & MFG_PWR_ACK) == MFG_PWR_ACK;
        int mfg1 = mfg0 && (status & second & MFG0_1_STATUS) == MFG0_1_STATUS &&
            (power[1] & MFG_PWR_ACK) == MFG_PWR_ACK;
        printf("YukinoXNU: GPU G0 MFG0 power ACK=%u MFG0+1 power ACK=%u\n",
            mfg0, mfg1);
    }
    printf("YukinoXNU: GPU G0 done; GPUEB readiness unknown; GPU/RPC/GPUEB untouched\n");
}

static void
gpu_worker(void *arg, wait_result_t result)
{
    uint64_t deadline;
    (void)arg;
    (void)result;

    /* Start after the root logger exists; sleep instead of spinning on the
     * single-core bring-up profile. Never block platform-expert start(). */
    clock_interval_to_deadline(5, NSEC_PER_SEC, &deadline);
    (void)assert_wait_deadline((event_t)&probe_started, THREAD_UNINT, deadline);
    thread_block(THREAD_CONTINUE_NULL);
    if(!probe_level){
        if(wifi_level>=5){
            unsigned seconds;
            for(seconds=0;seconds<60 && !yukino_console_graphics_active();++seconds){
                clock_interval_to_deadline(1,NSEC_PER_SEC,&deadline);
                (void)assert_wait_deadline((event_t)&probe_started,THREAD_UNINT,deadline);
                thread_block(THREAD_CONTINUE_NULL);
            }
            if(!yukino_console_graphics_active()){
                printf("YukinoXNU: WiFi W4 skipped: no graphical frame within60s; no power writes\n");
                (void)thread_terminate(current_thread());return;
            }
            /* Let display/touch/userland initialization finish. This is a
             * sleeping worker; it holds no IOKit, bus or filesystem lock. */
            printf("YukinoXNU: WiFi W4 first graphical frame seen; waiting10s before power test\n");
            clock_interval_to_deadline(10,NSEC_PER_SEC,&deadline);
            (void)assert_wait_deadline((event_t)&probe_started,THREAD_UNINT,deadline);
            thread_block(THREAD_CONTINUE_NULL);
        }
        pearl_wifi_power_probe();
        (void)thread_terminate(current_thread());
        return;
    }
    extern void yukino_physmap_log(void);
    yukino_physmap_log();
    gpu_snapshot();
    /* A native render service holds GPU power after this worker returns.
     * Finish the Wi-Fi ownership/power cycle before transferring that owner. */
    if (probe_level==9) pearl_wifi_power_probe();
    if (probe_level >= 2) pearl_gpueb_probe((unsigned)probe_level);
    if (probe_level!=9) pearl_wifi_power_probe();
    (void)thread_terminate(current_thread());
}

void
pearl_gpu_probe_start(void)
{
    int enabled = 0;
    thread_t thread;
    kern_return_t error;

    int wifi=0;
    PE_parse_boot_argn("yukino-gpu-probe", &enabled, sizeof(enabled));
    PE_parse_boot_argn("yukino-wifi-probe", &wifi, sizeof(wifi));
    if (enabled<0 || enabled>9 || (!enabled && (wifi<2 || wifi>10)) || !pearl_board()) return;
    if (__atomic_exchange_n(&probe_started, 1, __ATOMIC_ACQ_REL)) return;
    probe_level = enabled;
    wifi_level = wifi;
    error = kernel_thread_start(gpu_worker, NULL, &thread);
    if (error != KERN_SUCCESS) {
        __atomic_store_n(&probe_started, 0, __ATOMIC_RELEASE);
        printf("YukinoXNU: GPU G0 worker creation failed: %d\n", error);
        return;
    }
    thread_deallocate(thread);
    printf("YukinoXNU: board diagnostics scheduled after root logger startup GPU=%d WiFi=%d\n",enabled,wifi);
}
