/* SPDX-License-Identifier: MIT */
/* W1: bounded MT6895 CONN digital power-domain cycle, using only AO MMIO.
 * Contracts: mt6895_pos_gen.c and MT6895 scpsys, not MT6639/MT6993.
 * W2 additionally checks CONN clocks and the read-only IP version.
 * No pins, PMIC/RF, EMI remap, firmware or DMA access. */
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <lk/pearl_wifi_checkpoint.h>
#include <lk/xnu_pmif.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern void ml_io_unmap(vm_offset_t, vm_size_t);
extern void delay(int);
void pearl_wifi_power_probe(void);
extern int pearl_wifi_stage_firmware(void *,int (*)(void *));
extern int pearl_wifi_start_rom(void *,int (*)(void *));
extern int pearl_wifi_start_rom_hif(void *,int (*)(void *));
extern int pearl_wifi_start_rom_hif_owned(void *,int (*)(void *));
extern int pearl_wifi_start_rom_n9(void *,int (*)(void *));
extern int pearl_wifi_start_rom_ring(void *,int (*)(void *));
extern int pearl_wifi_start_rom_scan(void *,int (*)(void *));
extern int pearl_wifi_start_rom_live(void *,int (*)(void *));

struct wifi_power {
    vm_offset_t spm,infra,top;
    uint32_t initial_power,initial_enable,initial_clock;
    int touched,clock_touched;
};
static unsigned wifi_power_started;
static int checkpoint_enabled;
static struct wifi_power live_power;
static vm_offset_t live_rgu,live_on,live_clk,live_host,live_sleep,live_cfg;
static uint32_t live_wfsys_power,live_wfsys_reset,live_coex0,live_coex1;
static int live_active;
static unsigned power_trace_budget;
void pearl_wifi_power_trace_begin(void){power_trace_budget=16;}
static int wifi_checkpoint(const char *step)
{
    if(!checkpoint_enabled)return 1;
    char line[160];
    snprintf(line,sizeof(line),"YukinoXNU: WiFi W4 checkpoint=%s\n",step);
    pearl_wifi_log("%s",line);
    if(!pearl_usb_log_checkpoint_line(line))return 1;
    pearl_wifi_log("YukinoXNU: WiFi W4 checkpoint failed; stopping at=%s\n",step);
    return 0;
}
static void wifi_barrier(void)
{
#if defined(__aarch64__)
    __asm__ volatile("dsb sy" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}
static uint32_t wifi_read(vm_offset_t base,unsigned off)
{
    unsigned trace=power_trace_budget,pa=0;
    if(trace){
        --power_trace_budget;
        if(base==live_power.spm)pa=0x1c001000;
        else if(base==live_power.infra)pa=0x10001000;
        else if(base==live_power.top)pa=0x10000000;
        else if(base==live_host)pa=0x18060000;
        else if(base==live_rgu)pa=0x18000000;
        else if(base==live_on)pa=0x18001000;
        pearl_wifi_log("YukinoXNU: WiFi AO read begin addr=%08x\n",pa+off);
    }
    if(trace)pearl_wifi_progress_mark(PEARL_WIFI_READ_BEGIN,pa+off);
    uint32_t value=*(volatile uint32_t *)(base+off);
    if(trace)pearl_wifi_progress_mark(PEARL_WIFI_READ_END,pa+off);
    if(trace)pearl_wifi_log("YukinoXNU: WiFi AO read end addr=%08x value=%08x\n",pa+off,value);
    return value;
}
static void wifi_write(vm_offset_t base,unsigned off,uint32_t value)
{
    *(volatile uint32_t *)(base+off)=value;wifi_barrier();
}
static int wifi_wait(vm_offset_t base,unsigned off,uint32_t mask,uint32_t wanted)
{
    uint64_t end;clock_interval_to_deadline(50,NSEC_PER_MSEC,&end);
    for (unsigned i=0;i<100;++i) {
        uint32_t v=wifi_read(base,off);
        if (v==UINT32_MAX) return 0;
        if ((v&mask)==wanted) return 1;
        if (mach_absolute_time()>=end) break;
        delay(500);
    }
    pearl_wifi_log("YukinoXNU: WiFi W1 wait failed off=%03x mask=%08x wanted=%08x actual=%08x\n",
        off,mask,wanted,wifi_read(base,off));return 0;
}
static int wifi_power_bits(struct wifi_power *p,unsigned clear,unsigned set)
{
    uint32_t value=wifi_read(p->spm,0xe04);
    if (value==UINT32_MAX) return 0;
    wifi_write(p->spm,0xe04,(value&~clear)|set);return 1;
}
static int wifi_protect(struct wifi_power *p,unsigned bank,uint32_t mask,int enable)
{
    /* SET/CLR aliases touch only CONN's bits; never RMW shared protection. */
    wifi_write(p->infra,bank+(enable?4:8),mask);
    /* EN reads are not an acknowledgement (xaga45 reads all three as0).
     * MT6895 scpsys set_bus_protection() polls only the RDY status. */
    if (!enable && ((bank==0xc90 && mask==2) || (bank==0xc40 && mask==(1U<<8)))) {
        /* MT6895 POS does not wait for CONN2AP clear RDY; scpsys uses
         * BUS_PROT_IGN. It may remain1 even after CLR (xaga47). Confirm the
         * request bit cleared; RDY remains diagnostic until next SET. */
        if (!wifi_wait(p->infra,bank,mask,0)) return 0;
        pearl_wifi_log("YukinoXNU: WiFi W1 CONN2AP CLR request confirmed bank=%03x mask=%08x RDY=%08x (no clear ACK in MT6895 ABI)\n",
            bank,mask,wifi_read(p->infra,bank+12));
        return 1;
    }
    return wifi_wait(p->infra,bank+12,mask,enable?mask:0);
}
static int wifi_clock(struct wifi_power *p,unsigned selection)
{
    wifi_write(p->top,0x158,15);wifi_write(p->top,0x154,selection);
    wifi_write(p->top,0x00c,1U<<18);
    return wifi_wait(p->top,0x150,15,selection);
}
static int wifi_hold_protection(struct wifi_power *p)
{
    return wifi_protect(p,0xc50,1U<<12,1) && wifi_protect(p,0xc90,1,1) &&
        wifi_protect(p,0xc90,2,1) && wifi_protect(p,0xc40,1U<<8,1);
}
static void wifi_request_protection(struct wifi_power *p)
{
    /* The off CONN block need not acknowledge RX protection (xaga46).
     * Stage all requests before power; confirm RDY only when its bus clock
     * and reset are available. No CONN MMIO is permitted in between. */
    wifi_write(p->infra,0xc54,1U<<12);wifi_write(p->infra,0xc94,1);
    wifi_write(p->infra,0xc94,2);wifi_write(p->infra,0xc44,1U<<8);
}
static void wifi_power_snapshot(struct wifi_power *p,const char *stage)
{
    pearl_wifi_log("YukinoXNU: WiFi W1 %s CONN=%08x MCU=%08x/%08x INFRA1=%08x/%08x INFRA0=%08x/%08x CLK20=%08x SPM_EN=%08x\n",
        stage,wifi_read(p->spm,0xe04),wifi_read(p->infra,0xc90),wifi_read(p->infra,0xc9c),
        wifi_read(p->infra,0xc50),wifi_read(p->infra,0xc5c),wifi_read(p->infra,0xc40),
        wifi_read(p->infra,0xc4c),wifi_read(p->top,0x150),wifi_read(p->spm,0));
}
/* W2 uses the MT6895 ON-domain protection gate before the clock detector.
 * Only after both detector clocks are present is the OFF-domain IP readable.
 * No firmware, EMI, RF, WFSYS or owner control is touched.
 */
static int wifi_conn_ready(struct wifi_power *p)
{
    return (wifi_read(p->spm,0xe04)&0xc000001fU)==0xc000000dU &&
        !(wifi_read(p->infra,0xc9c)&1) && !(wifi_read(p->infra,0xc5c)&(1U<<12)) &&
        (wifi_read(p->top,0x150)&15)==1;
}
static int wifi_identify(struct wifi_power *p)
{
    if (!wifi_conn_ready(p)) return 0;
    vm_offset_t debug=ml_io_map(0x18023000,4096);
    if (!debug) return 0;
    uint32_t clocks=0;
    for (unsigned i=0;i<4;++i) {
        if (!wifi_conn_ready(p)) return 0;
        uint32_t v=wifi_read(debug,0);
        if (v==UINT32_MAX) return 0;
        wifi_write(debug,0,v|1);delay(20);
        if (!wifi_conn_ready(p)) return 0;
        clocks=wifi_read(debug,0);
        if (clocks!=UINT32_MAX && (clocks&6)==6) break;
        delay(1000);
    }
    pearl_wifi_log("YukinoXNU: WiFi W2 clock detector=%08x bus=%u osc=%u\n",
        clocks,(clocks>>1)&1,(clocks>>2)&1);
    if (clocks==UINT32_MAX || (clocks&6)!=6) return 0;
    if (!wifi_conn_ready(p)) return 0;
    uint32_t irq=wifi_read(debug,0x400);
    if (irq==UINT32_MAX || (irq&7)) {
        pearl_wifi_log("YukinoXNU: WiFi W2 bus timeout IRQ=%08x; IP access skipped\n",irq);return 0;
    }
    /* Recheck AO ownership immediately before the OFF-domain mapping/read. */
    if (!wifi_conn_ready(p)) return 0;
    /* MT6895 CODA conn_cfg.h: IP_VERSION is at 0x18011000 + 0.
     * 0x18000000 is CONN_RGU_ON power control, not CONN_CFG (xaga50:72).
     */
    vm_offset_t cfg=ml_io_map(0x18011000,4096);
    if (!cfg) return 0;
    uint32_t ip=0;
    for (unsigned i=0;i<11;++i) {
        if (!wifi_conn_ready(p)) return 0;
        ip=wifi_read(cfg,0);
        if (ip==0x02050100U) break;
        if (ip==UINT32_MAX) break;
        delay(1000);
    }
    pearl_wifi_log("YukinoXNU: WiFi W2 CONN IP=%08x expected=02050100 %s at=18011000; no firmware/RF\n",
        ip,ip==0x02050100U?"PASS":"FAIL");
    return ip==0x02050100U;
}

/* MT6368 VCN33_2 supplies the MT6637 RF PA.  The WFSYS digital path can
 * reach ROM idle without it, but the first scan then spins in the firmware
 * radio path.  Keep this optional and log every readback so it can be
 * compared with the digital-only image. */
#define WF_ADIE_WT_SLP_PHYS   0x18003000ULL
#define WF_ADIE_RF_SPI_PHYS   0x18042000ULL
#define WF_ADIE_SYSRAM_PHYS   0x18050000ULL
#define WF_ADIE_SEMA_PHYS     0x18070000ULL
#define WF_ADIE_SEMA_RFSPI    12U
#define WF_ADIE_RADIO_OFS     0x3834U
#define WF_ADIE_SEMA_STA(idx) (0x2000U+((idx)*4U))
#define WF_ADIE_SEMA_REL(idx) (0x2200U+((idx)*4U))
#define MT6368_LDO_VCN33_2_VOSEL 0x1DB5U
#define MT6368_LDO_VCN33_2_CON0  0x1CCEU
#define MT6368_LDO_VCN33_2_MON   0x1CD2U
/* MT6363 (SPMI slave 4) RF supplies used by the MT6637 A-die.  xaga's
 * connsys_adie_probe_mt6637 enables both before any WiFi RF transaction;
 * without them the firmware boots but scan channel programming stalls. */
#define MT6363_LDO_VRFIO18_VOSEL 0x1F2CU
#define MT6363_LDO_VRFIO18_CON0  0x1BCDU
#define MT6363_LDO_VCN13_VOSEL   0x1B3FU
#define MT6363_LDO_VCN13_VOCAL   0x1F88U
#define MT6363_LDO_VCN13_CON0    0x1D07U
static unsigned wifi_adie_enabled;

static int wifi_rfspi_wait(vm_offset_t rfspi)
{
    for (unsigned i=0;i<100;++i) {
        uint32_t value=wifi_read(rfspi,0);
        if (value==UINT32_MAX) return 0;
        if (!(value&(1U<<5))) return 1;
        delay(50);
    }
    return 0;
}

static int wifi_rfspi_write(vm_offset_t rfspi,uint32_t address,uint32_t value)
{
    if (!wifi_rfspi_wait(rfspi)) return 0;
    wifi_write(rfspi,0x50,0x0000A000U|(address&0x0FFFU));
    wifi_write(rfspi,0x54,value);
    delay(1);
    return wifi_rfspi_wait(rfspi);
}

/* xaga's shared A-die full init, minus the BT-only VCN33_1/XO_BUF tail.
 * The MT6637 needs PART1/PART2, WT_SLP sleep-mode-1, the AFE SW patch and the
 * 26 MHz subsys PLL before the firmware can tune a scan channel.  Pearl had
 * only the WiFi XO_BUF and RF LDOs, which is enough for PHY calibration but
 * leaves the radio path idle at CMD_SCAN_REQ_V2. */
#define WF_ADIE_THERM_PHYS 0x18040000ULL
#define WF_ADIE_AFE_PHYS   0x18041000ULL

static int wifi_rfspi_read(vm_offset_t rfspi,uint32_t address,uint32_t *value)
{
    if (!wifi_rfspi_wait(rfspi)) return 0;
    wifi_write(rfspi,0x50,0x0000B000U|(address&0x0FFFU));
    wifi_write(rfspi,0x54,0);
    delay(1);
    if (!wifi_rfspi_wait(rfspi)) return 0;
    *value=wifi_read(rfspi,0x58);
    return 1;
}

static void wifi_rfspi_write_range(vm_offset_t rfspi,uint32_t address,
                                   uint32_t source,uint32_t reg_ofs,
                                   uint32_t value_ofs,uint32_t width)
{
    uint32_t current;
    if (!width||width>=32||!wifi_rfspi_read(rfspi,address,&current)) return;
    uint32_t mask=((1U<<width)-1U)<<reg_ofs;
    uint32_t field=((source>>value_ofs)&((1U<<width)-1U))<<reg_ofs;
    (void)wifi_rfspi_write(rfspi,address,(current&~mask)|field);
}

static void wifi_rmw(vm_offset_t base,unsigned off,uint32_t mask,uint32_t value)
{
    uint32_t current=wifi_read(base,off);
    wifi_write(base,off,(current&~mask)|(value&mask));
}

static int wifi_sema_take(vm_offset_t sem)
{
    for (unsigned i=0;i<1000;++i) {
        uint32_t value=wifi_read(sem,WF_ADIE_SEMA_STA(WF_ADIE_SEMA_RFSPI));
        if (value==UINT32_MAX) return 0;
        if (value&1U) return 1;
        delay(10);
    }
    return 0;
}

static void wifi_sema_give(vm_offset_t sem)
{
    wifi_write(sem,WF_ADIE_SEMA_REL(WF_ADIE_SEMA_RFSPI),1U);
    delay(2);
}

static int wifi_adie_full_init(vm_offset_t wt,vm_offset_t rf,vm_offset_t sr,
                               vm_offset_t sem,vm_offset_t therm,vm_offset_t afe)
{
    int ok=1;
    uint32_t adie_id=0;
    if (!wifi_sema_take(sem)) {
        pearl_wifi_log("YukinoXNU: WiFi ADIE full RFSPI sema timeout\n");
        return 0;
    }
    /* PART1 */
    ok&=wifi_rfspi_write(rf,0x064,0x00007700U);
    ok&=wifi_rfspi_write(rf,0x0BC,0x00000021U);
    wifi_rmw(rf,0x00C,0x000080FFU,0);
    wifi_write(therm,0x018,0x50305A00U);
    (void)wifi_rfspi_read(rf,0x02C,&adie_id);
    /* A-die efuse -> SYSRAM; failure keeps the firmware defaults. */
    uint32_t ctrl=0,efuse[4]={0,0,0,0};
    int efuse_valid=0;
    if (wifi_rfspi_read(rf,0x108,&ctrl)) {
        (void)wifi_rfspi_write(rf,0x108,ctrl&~(1U<<30));
        if (wifi_rfspi_read(rf,0x108,&ctrl)) {
            (void)wifi_rfspi_write(rf,0x108,(ctrl&~0x43FF00C0U)|0x40000000U);
            for (int r=0;r<70;++r) {
                if (!wifi_rfspi_read(rf,0x108,&ctrl)||!(ctrl&(1U<<30))) break;
                delay(30);
            }
            if (wifi_rfspi_read(rf,0x108,&ctrl)&&((ctrl>>29)&1U)) efuse_valid=1;
        }
    }
    if (efuse_valid) {
        for (unsigned i=0;i<4;++i) (void)wifi_rfspi_read(rf,0x130+i*4,&efuse[i]);
        wifi_write(sr,0x3804,efuse[0]);wifi_write(sr,0x3808,efuse[1]);
        wifi_write(sr,0x380C,efuse[2]);wifi_write(sr,0x3810,efuse[3]);
        if (efuse[1]&(1U<<7)) {
            wifi_rfspi_write_range(rf,0x034,efuse[1],12,3,4);
            wifi_rfspi_write_range(rf,0x038,efuse[1],23,0,3);
        }
        if (efuse[1]&(1U<<15))
            wifi_rfspi_write_range(rf,0x038,efuse[1],26,13,2);
    }
    /* PART2 */
    static const struct {uint32_t address,value;} part2[]={
        {0x380,0x000E8002U},{0x390,0x000E8002U},{0x384,0x00002008U},
        {0x394,0x00002008U},{0x358,0x000F000BU},{0xDF8,0x000C000CU},
        {0x304,0x00020003U},{0x308,0x0001000BU},{0x430,0x00010004U},
        {0x438,0x00020003U},{0xFFC,0x00150008U},{0xB04,0x88000000U},
        {0xB08,0x00000000U},{0xB18,0x00000000U},{0x070,0x00000005U},
        {0x160,0x00000035U},{0x00C,0xA6AAAA44U},{0x754,0x000E440AU},
        {0x758,0x000E401AU},
    };
    for (unsigned i=0;i<sizeof(part2)/sizeof(part2[0]);++i)
        ok&=wifi_rfspi_write(rf,part2[i].address,part2[i].value);
    if ((adie_id&0xFFFFU)==0x8A01U) {
        ok&=wifi_rfspi_write(rf,0x344,0x0000E008U);
        ok&=wifi_rfspi_write(rf,0x374,0x0000E008U);
    }
    wifi_sema_give(sem);
    /* WT_SLP sleep_mode_1 */
    wifi_rmw(wt,0x004,0x1FU,0x06U);
    wifi_write(wt,0x010,0x0000A03CU);wifi_write(wt,0x014,0x0000A03CU);
    wifi_write(wt,0x018,0x0000AB00U);wifi_write(wt,0x01C,0x0000AB00U);
    wifi_write(wt,0x020,0x0000AB00U);wifi_write(wt,0x024,0x0000A0C8U);
    wifi_write(wt,0x030,0);wifi_write(wt,0x034,0);
    wifi_write(wt,0x038,0xC0000000U);wifi_write(wt,0x03C,0xF8000000U);
    wifi_write(wt,0x040,0xFC000000U);wifi_write(wt,0x044,0);
    wifi_write(wt,0x050,0x57400000U);wifi_write(wt,0x054,0x57400000U);
    wifi_write(wt,0x058,0);wifi_write(wt,0x05C,0);
    wifi_write(wt,0x060,0xC4000000U);wifi_write(wt,0x064,1U);
    /* AFE SW patch */
    wifi_write(afe,0x040,0x21D9F417U);wifi_write(afe,0x044,0x0A9100A9U);
    wifi_write(afe,0x100,0x01D9F417U);wifi_write(afe,0x024,0x58200665U);
    wifi_write(afe,0x028,0x5504004CU);wifi_write(afe,0x02C,0x8A1E0465U);
    wifi_write(afe,0x030,0x5504004DU);wifi_write(afe,0x034,0xE0380409U);
    /* AFE WBG RC/TX calibration */
    if (wifi_sema_take(sem)) {
        ok&=wifi_rfspi_write(rf,0x070,0x80000000U);
        wifi_sema_give(sem);
    }
    wifi_write(afe,0x000,wifi_read(afe,0x000)|1U);delay(60);
    wifi_write(afe,0x000,wifi_read(afe,0x000)&~1U);
    wifi_rmw(afe,0x058,0x03C00000U,0);wifi_rmw(afe,0x078,0x03C00000U,0);
    wifi_rmw(afe,0x094,0x03C00000U,0);
    wifi_write(afe,0x008,wifi_read(afe,0x008)|(1U<<21));delay(30);
    wifi_write(afe,0x008,wifi_read(afe,0x008)|(1U<<20));delay(60);
    wifi_write(afe,0x000,wifi_read(afe,0x000)|(1U<<21)|(1U<<20)|(1U<<19));delay(800);
    wifi_write(afe,0x000,wifi_read(afe,0x000)&~((1U<<21)|(1U<<20)|(1U<<19)));
    wifi_write(afe,0x008,wifi_read(afe,0x008)&~((1U<<21)|(1U<<20)));
    wifi_rmw(afe,0x058,0x03C00000U,0x01000000U);
    wifi_rmw(afe,0x078,0x03C00000U,0x01000000U);
    wifi_rmw(afe,0x094,0x03C00000U,0x01000000U);
    if (wifi_sema_take(sem)) {
        ok&=wifi_rfspi_write(rf,0x070,0x00000005U);
        wifi_sema_give(sem);
    }
    /* subsys PLL 26M */
    wifi_rmw(afe,0x0F4,0x7FFF7FFFU,0x03140521U);
    wifi_rmw(afe,0x004,0x000300CFU,0x00030047U);
    wifi_rmw(afe,0x00C,0x00078000U,0x00068000U);
    pearl_wifi_log("YukinoXNU: WiFi ADIE full init id=%08x efuse=%d spi=%d\n",
        adie_id,efuse_valid,ok);
    return ok;
}

static int wifi_adie_prep(struct wifi_power *p)
{
    if (!wifi_conn_ready(p)) return 0;
    vm_offset_t wt=ml_io_map(WF_ADIE_WT_SLP_PHYS,4096);
    vm_offset_t rf=ml_io_map(WF_ADIE_RF_SPI_PHYS,4096);
    vm_offset_t sr=ml_io_map(WF_ADIE_SYSRAM_PHYS,4096);
    vm_offset_t sem=ml_io_map(WF_ADIE_SEMA_PHYS,4096);
    vm_offset_t therm=ml_io_map(WF_ADIE_THERM_PHYS,4096);
    vm_offset_t afe=ml_io_map(WF_ADIE_AFE_PHYS,4096);
    if (!wt||!rf||!sr||!sem||!therm||!afe) {
        pearl_wifi_log("YukinoXNU: WiFi ADIE map failed; no RF writes\n");
        return 0;
    }
    uint32_t radio=wifi_read(sr,WF_ADIE_RADIO_OFS);
    if (radio==UINT32_MAX) return 0;
    wifi_write(sr,WF_ADIE_RADIO_OFS,radio|(1U<<3));
    uint32_t ck=wifi_read(wt,0x120);
    if (ck==UINT32_MAX) return 0;
    wifi_write(wt,0x120,ck|1U);
    for (unsigned i=0;i<100;++i) {
        ck=wifi_read(wt,0x120);
        if (ck==UINT32_MAX) return 0;
        if (!(ck&2U)) break;
        delay(5);
    }
    if (ck&2U) {
        pearl_wifi_log("YukinoXNU: WiFi ADIE top_ck timeout ck=%08x\n",ck);
        return 0;
    }
    int acquired=0;
    for (unsigned i=0;i<1000;++i) {
        uint32_t value=wifi_read(sem,WF_ADIE_SEMA_STA(WF_ADIE_SEMA_RFSPI));
        if (value==UINT32_MAX) return 0;
        if (value&1U) { acquired=1; break; }
        delay(10);
    }
    if (!acquired) {
        pearl_wifi_log("YukinoXNU: WiFi ADIE RFSPI semaphore timeout\n");
        (void)wifi_rfspi_wait(rf);
        wifi_write(wt,0x120,wifi_read(wt,0x120)&~1U);
        return 0;
    }
    int spi=wifi_rfspi_write(rf,0xB04,0xFE000000U) &&
        wifi_rfspi_write(rf,0xB08,0xE0000000U);
    wifi_write(sem,WF_ADIE_SEMA_REL(WF_ADIE_SEMA_RFSPI),1U);
    unsigned char rf_vsel=0,rf_con0=0,cn_vsel=0,cn_vocal=0,cn_con0=0;
    (void)yukino_pmif_read(4,MT6363_LDO_VRFIO18_VOSEL,&rf_vsel);
    (void)yukino_pmif_read(4,MT6363_LDO_VRFIO18_CON0,&rf_con0);
    (void)yukino_pmif_read(4,MT6363_LDO_VCN13_VOSEL,&cn_vsel);
    (void)yukino_pmif_read(4,MT6363_LDO_VCN13_VOCAL,&cn_vocal);
    (void)yukino_pmif_read(4,MT6363_LDO_VCN13_CON0,&cn_con0);
    pearl_wifi_log("YukinoXNU: WiFi ADIE mt6363 before vrfio18 vsel=%02x con0=%02x vcn13 vsel=%02x vocal=%02x con0=%02x\n",
        rf_vsel,rf_con0,cn_vsel,cn_vocal,cn_con0);
    int rf_ldo=!yukino_pmif_update(4,MT6363_LDO_VRFIO18_VOSEL,0x0F,0x0B) &&
        !yukino_pmif_update(4,MT6363_LDO_VRFIO18_CON0,0x03,0x01);
    int cn_ldo=!yukino_pmif_update(4,MT6363_LDO_VCN13_VOSEL,0x0F,0x04) &&
        !yukino_pmif_update(4,MT6363_LDO_VCN13_VOCAL,0x0F,0x05) &&
        !yukino_pmif_update(4,MT6363_LDO_VCN13_CON0,0x03,0x01);
    delay(500);
    (void)yukino_pmif_read(4,MT6363_LDO_VRFIO18_VOSEL,&rf_vsel);
    (void)yukino_pmif_read(4,MT6363_LDO_VRFIO18_CON0,&rf_con0);
    (void)yukino_pmif_read(4,MT6363_LDO_VCN13_VOSEL,&cn_vsel);
    (void)yukino_pmif_read(4,MT6363_LDO_VCN13_VOCAL,&cn_vocal);
    (void)yukino_pmif_read(4,MT6363_LDO_VCN13_CON0,&cn_con0);
    pearl_wifi_log("YukinoXNU: WiFi ADIE mt6363 after vrfio18 vsel=%02x con0=%02x vcn13 vsel=%02x vocal=%02x con0=%02x ldo=%d/%d\n",
        rf_vsel,rf_con0,cn_vsel,cn_vocal,cn_con0,rf_ldo,cn_ldo);
    int full=wifi_adie_full_init(wt,rf,sr,sem,therm,afe);
    /* Re-apply the WiFi XO_BUF after the shared A-die init overwrote it. */
    if (wifi_sema_take(sem)) {
        spi&=wifi_rfspi_write(rf,0xB04,0xFE000000U)&&
             wifi_rfspi_write(rf,0xB08,0xE0000000U);
        wifi_sema_give(sem);
    }
    delay(2);
    wifi_write(wt,0x120,wifi_read(wt,0x120)&~1U);
    unsigned char vsel=0,con0=0,mon=0;
    (void)yukino_pmif_open(0x1c804000,0x1000);
    (void)yukino_pmif_read(5,MT6368_LDO_VCN33_2_VOSEL,&vsel);
    (void)yukino_pmif_read(5,MT6368_LDO_VCN33_2_CON0,&con0);
    (void)yukino_pmif_read(5,MT6368_LDO_VCN33_2_MON,&mon);
    pearl_wifi_log("YukinoXNU: WiFi ADIE radio=%08x spi=%d vcn33_2 before vsel=%02x con0=%02x mon=%02x\n",
        radio,spi,vsel,con0,mon);
    int pmic=!yukino_pmif_update(5,MT6368_LDO_VCN33_2_VOSEL,0x0F,0x0D) &&
        !yukino_pmif_update(5,MT6368_LDO_VCN33_2_CON0,0x03,0x01);
    delay(500);
    (void)yukino_pmif_read(5,MT6368_LDO_VCN33_2_VOSEL,&vsel);
    (void)yukino_pmif_read(5,MT6368_LDO_VCN33_2_CON0,&con0);
    (void)yukino_pmif_read(5,MT6368_LDO_VCN33_2_MON,&mon);
    pearl_wifi_log("YukinoXNU: WiFi ADIE vcn33_2 after vsel=%02x con0=%02x mon=%02x pmic=%d\n",
        vsel,con0,mon,pmic);
    return spi&&pmic&&mon&&rf_ldo&&cn_ldo&&full;
}

/* SOC7 WFSYS digital power test with its CPU held in reset throughout.
 * This validates the WLAN register path before any ROM/EMI/firmware launch.
 * Source: MT6895 gen4m soc7_0.c + its CODA register definitions.
 */
static int wifi_wfsys_wait(struct wifi_power *p,vm_offset_t base,unsigned off,
                           uint32_t mask,uint32_t wanted,unsigned polls)
{
    for (unsigned i=0;i<polls;++i) {
        if (!wifi_conn_ready(p)) return 0;
        uint32_t v=wifi_read(base,off);
        if (v==UINT32_MAX) return 0;
        if ((v&mask)==wanted) return 1;
        delay(500);
    }
    return 0;
}
struct wifi_stage_gate {struct wifi_power *p;vm_offset_t rgu,on,host,sleep,cfg;};
static struct wifi_stage_gate live_gate;
static int wifi_stage_runtime(void *arg)
{
    struct wifi_stage_gate *g=arg;
    if(!wifi_conn_ready(g->p))return 0;
    uint32_t state=wifi_read(g->host,0xa10);
    /* The second scan poll stalled on WF_SLP_STATUS before HIF wake.
     * Only check the parent domain and the host power ACK here. The
     * runtime WFDMA path wakes through LPCTL before reading RX indices. */
    return state!=UINT32_MAX && (state&(1U<<30));
}
static int wifi_stage_ready(void *arg)
{
    struct wifi_stage_gate *g=arg;
    return wifi_stage_runtime(arg) && !(wifi_read(g->on,0x444)&0xa0000000U);
}
static int wifi_stage_live(void *arg)
{
    struct wifi_stage_gate *g=arg;
    /* Deep MAC identity and DMA-idle checks apply only to staged/probe work.
     * Firmware can gate these windows or run DMA during normal scanning. */
    return wifi_stage_ready(arg) && wifi_read(g->rgu,0x120)!=UINT32_MAX &&
        !(wifi_read(g->sleep,0xc)&((1U<<23)|(1U<<21))) && wifi_read(g->cfg,0x10)==0x02040100;
}
static int wifi_wfsys_probe(struct wifi_power *p,int stage,int live_mode)
{
    if (!wifi_conn_ready(p)) return 0;
    vm_offset_t rgu=ml_io_map(0x18000000,4096),on=ml_io_map(0x18001000,4096);
    vm_offset_t clk=ml_io_map(0x18012000,4096),host=ml_io_map(0x18060000,4096);
    if (!rgu || !on || !clk || !host || !wifi_conn_ready(p)) return 0;
    uint32_t power=wifi_read(rgu,0x10),reset=wifi_read(rgu,0x120);
    uint32_t protect=wifi_read(on,0x440),state=wifi_read(host,0xa10);
    uint32_t coex0=wifi_read(clk,0x60),coex1=wifi_read(clk,0x70);
    pearl_wifi_log("YukinoXNU: WiFi W3 baseline power=%08x reset=%08x protect=%08x state=%08x coex=%08x/%08x\n",
        power,reset,protect,state,coex0,coex1);
    if (power==UINT32_MAX || reset==UINT32_MAX || protect==UINT32_MAX ||
        state==UINT32_MAX || coex0==UINT32_MAX || coex1==UINT32_MAX ||
        (power&128) || (reset&1) || (protect&0xa) || (state&(1U<<30))) {
        pearl_wifi_log("YukinoXNU: WiFi W3 ownership/reset gate rejected; no WFSYS writes\n");return 0;
    }
    int pass=0,power_touched=0;
    /* xaga52: WFSYS is off/reset but SW_EN=0. Stage protection while off;
     * only the local power ACK is required before releasing it. */
    wifi_write(on,0x440,protect|1U);
    wifi_write(clk,0x64,0x01010101);wifi_write(clk,0x74,0x00000101);
    if (!wifi_wfsys_wait(p,clk,0x60,0x01010101,0x01010101,4) ||
        !wifi_wfsys_wait(p,clk,0x70,0x101,0x101,4)) goto cleanup;
    power_touched=1;
    wifi_write(rgu,0x10,0x57460000U|(power&0xffffU)|128);
    if (!wifi_wfsys_wait(p,host,0xa10,1U<<30,1U<<30,12)) goto cleanup;
    wifi_write(on,0x440,wifi_read(on,0x440)&~1U);
    if (!wifi_wfsys_wait(p,on,0x444,0xa0000000U,0,102)) goto cleanup;
    if (!wifi_conn_ready(p)) goto retained;
    vm_offset_t sleep=ml_io_map(0x184c3000,4096);
    if (!sleep || !wifi_wfsys_wait(p,sleep,0xc,(1U<<23)|(1U<<21),0,102)) goto cleanup;
    if (!wifi_conn_ready(p)) goto retained;
    vm_offset_t cfg=ml_io_map(0x184b0000,4096);
    if (!cfg) goto cleanup;
    pass=wifi_wfsys_wait(p,cfg,0x10,UINT32_MAX,0x02040100U,12);
    pearl_wifi_log("YukinoXNU: WiFi W3 WFSYS IP=%08x expected=02040100 %s; CPU reset held, no firmware/RF\n",
        wifi_conn_ready(p)?wifi_read(cfg,0x10):UINT32_MAX,pass?"PASS":"FAIL");
    if(pass && stage>=5){
        struct wifi_stage_gate gate={p,rgu,on,host,sleep,cfg};
        struct wifi_stage_gate *owner=&gate;
        if(live_mode){
            live_power=*p;
            live_gate=gate;live_gate.p=&live_power;
            owner=&live_gate;
        }
        pass=pearl_wifi_stage_firmware(owner,wifi_stage_ready);
        if(!wifi_stage_ready(owner))goto retained;
        if(pass && stage>=6){
            if(live_mode){
                pass=pearl_wifi_start_rom_live(owner,wifi_stage_runtime);
                /* A successful live handoff deliberately releases CPU reset.
                 * Keep the callback owner and CONN reference beyond this stack. */
                if(pass==1){
                    if(!wifi_stage_runtime(owner))goto retained;
                    live_rgu=rgu;live_on=on;live_clk=clk;live_host=host;
                    live_sleep=sleep;live_cfg=cfg;
                    live_wfsys_power=power;live_wfsys_reset=reset;
                    live_coex0=coex0;live_coex1=coex1;live_active=1;
                    pearl_wifi_log("YukinoXNU: WiFi W3 live owner retained; CONN/WFSYS powered, CPU running\n");
                    return 1;
                }
                if(pass<0||!wifi_stage_ready(owner))goto retained;
                goto cleanup;
            }
            pass=stage>=11?pearl_wifi_start_rom_scan(&gate,wifi_stage_live):
                stage>=10?pearl_wifi_start_rom_n9(&gate,wifi_stage_live):
                stage>=9?pearl_wifi_start_rom_ring(&gate,wifi_stage_live):
                stage>=8?pearl_wifi_start_rom_hif_owned(&gate,wifi_stage_live):
                stage>=7?pearl_wifi_start_rom_hif(&gate,wifi_stage_live):
                pearl_wifi_start_rom(&gate,wifi_stage_live);
            if(pass<0||!wifi_stage_ready(&gate))goto retained;
        }
    }
cleanup:
    if (!wifi_conn_ready(p)) goto retained;
    if (!power_touched) goto restore_clocks;
    /* Protect the WLAN bus before removing its local power. A failed ACK
     * retains the outer CONN reference; never free or force-off live DMA. */
    wifi_write(on,0x440,wifi_read(on,0x440)|1);
    if (!wifi_wfsys_wait(p,on,0x444,0xa2000000U,0xa2000000U,102)) goto retained;
    wifi_write(rgu,0x10,0x57460000U|(power&0xffffU));
    if (!wifi_wfsys_wait(p,host,0xa10,1U<<30,0,12)) goto retained;
restore_clocks:
    wifi_write(clk,0x68,0x01010101U&~coex0);wifi_write(clk,0x78,0x101U&~coex1);
    if (!wifi_wfsys_wait(p,clk,0x60,UINT32_MAX,coex0,4) ||
        !wifi_wfsys_wait(p,clk,0x70,UINT32_MAX,coex1,4) ||
        wifi_read(rgu,0x120)!=reset || !(wifi_read(on,0x440)&1) ||
        (wifi_read(rgu,0x10)&0xffff)!=(power&0xffff)) goto retained;
    pearl_wifi_log("YukinoXNU: WiFi W3 result=%d; WFSYS off/protected, CPU held reset, clocks restored\n",pass);
    return pass;
retained:
    pearl_wifi_log("YukinoXNU: WiFi W3 result=-1; WFSYS/CONN retained after uncertain shutdown\n");
    return -1;
}
static int wifi_power_cleanup(struct wifi_power *p)
{
    if (!p->touched) return 1;
    /* Stock shutdown order: AP2CONN TX/RX, then CONN2AP TX/RX. Stop at
     * uncertain protection; never drop power with an unprotected bus. */
    if (!wifi_hold_protection(p) ||
        !wifi_power_bits(p,0,2) || !wifi_power_bits(p,1,0) || !wifi_power_bits(p,0,16)) return 0;
    delay(1);
    if (!wifi_power_bits(p,4,0) || !wifi_power_bits(p,8,0) ||
        !wifi_wait(p->spm,0xe04,0xc000001fU,0x12)) return 0;
    if (p->clock_touched && !wifi_clock(p,p->initial_clock&15)) return 0;
    uint32_t value=wifi_read(p->spm,0);
    if (value==UINT32_MAX) return 0;
    wifi_write(p->spm,0,0x0b160000U|((value&0xffffU)&~1U)|(p->initial_enable&1));
    return wifi_wait(p->spm,0,1,p->initial_enable&1) &&
        (wifi_read(p->spm,0xe04)&0xc000001fU)==(p->initial_power&0xc000001fU) &&
        wifi_read(p->top,0x150)==p->initial_clock &&
        wifi_wait(p->infra,0xc9c,3,3) && wifi_wait(p->infra,0xc5c,1U<<12,1U<<12) &&
        wifi_wait(p->infra,0xc4c,1U<<8,1U<<8);
}

/* A previous OS (or a WiFi watchdog reset) can leave CONN fully powered.
 * The normal path deliberately refuses to take over that state.  Quiesce it
 * with the same ordered sequence the live owner uses at shutdown, then let
 * the normal cold power-up run.  Every step is bounded; a failed ACK stops
 * before dropping the parent domain. */
static int wifi_power_recover(struct wifi_power *p)
{
    if ((p->initial_power & 0xc000001fU) != 0xc000000dU) return 0;
    vm_offset_t rgu=ml_io_map(0x18000000,4096),on=ml_io_map(0x18001000,4096);
    vm_offset_t clk=ml_io_map(0x18012000,4096),host=ml_io_map(0x18060000,4096);
    if(!rgu||!on||!clk||!host)return 0;
    uint32_t power=wifi_read(rgu,0x10),reset=wifi_read(rgu,0x120);
    uint32_t protect=wifi_read(on,0x440),state=wifi_read(host,0xa10);
    uint32_t coex0=wifi_read(clk,0x60),coex1=wifi_read(clk,0x70);
    if(power==UINT32_MAX||reset==UINT32_MAX||protect==UINT32_MAX||state==UINT32_MAX||
       coex0==UINT32_MAX||coex1==UINT32_MAX)return 0;
    pearl_wifi_log("YukinoXNU: WiFi recover powered state power=%08x reset=%08x protect=%08x state=%08x\n",
        power,reset,protect,state);
    wifi_write(rgu,0x120,reset&~1U);
    if(!wifi_wfsys_wait(p,rgu,0x120,UINT32_MAX,reset&~1U,12))goto failed;
    wifi_write(on,0x440,protect|1U);
    if(!wifi_wfsys_wait(p,on,0x444,0xa2000000U,0xa2000000U,102))goto failed;
    wifi_write(rgu,0x10,0x57460000U|((power&0xffffU)&~128U));
    if(!wifi_wfsys_wait(p,host,0xa10,1U<<30,0,12))goto failed;
    wifi_write(clk,0x68,0x01010101U&~coex0);
    wifi_write(clk,0x78,0x101U&~coex1);
    if(!wifi_wfsys_wait(p,clk,0x60,UINT32_MAX,coex0,4) ||
       !wifi_wfsys_wait(p,clk,0x70,UINT32_MAX,coex1,4))goto failed;
    p->touched=1;
    p->initial_power=0x12;
    p->initial_enable=0;
    if(!wifi_power_cleanup(p))goto failed;
    pearl_wifi_log("YukinoXNU: WiFi recover powered state complete; CONN off/protected\n");
    return 1;
failed:
    pearl_wifi_log("YukinoXNU: WiFi recover powered state stopped; hardware left untouched\n");
    return 0;
}

static int wifi_power_run(int enabled,int live)
{
    DTEntry node;const void *value;unsigned bytes;uint64_t banks[10];
    if (SecureDTLookupEntry(NULL,"/wlan",&node)!=kSuccess ||
        SecureDTGetProperty(node,"compatible",&value,&bytes)!=kSuccess ||
        bytes!=sizeof("xiaomi,pearl-soc7-wifi") || memcmp(value,"xiaomi,pearl-soc7-wifi",bytes) ||
        SecureDTGetProperty(node,"registers",&value,&bytes)!=kSuccess || bytes!=sizeof(banks)) return 0;
    memcpy(banks,value,sizeof(banks));
    if (banks[2]!=0x10001000 || banks[3]!=4096 || banks[6]!=0x1c001000 || banks[7]!=4096 ||
        __atomic_exchange_n(&wifi_power_started,1,__ATOMIC_ACQ_REL)) return 0;
    checkpoint_enabled=enabled>=5;
    struct wifi_power p={0};int pass=0;
    p.spm=ml_io_map(banks[6],4096);p.infra=ml_io_map(banks[2],4096);p.top=ml_io_map(0x10000000,4096);
    if (!p.spm || !p.infra || !p.top) {
        pearl_wifi_log("YukinoXNU: WiFi W1 AO map failed; no writes\n");return 0;
    }
    p.initial_power=wifi_read(p.spm,0xe04);p.initial_enable=wifi_read(p.spm,0);
    p.initial_clock=wifi_read(p.top,0x150);wifi_power_snapshot(&p,"baseline");
    const unsigned protection[]={0xc90,0xc9c,0xc50,0xc5c,0xc40,0xc4c};
    for (unsigned i=0;i<6;++i) if (wifi_read(p.infra,protection[i])==UINT32_MAX) {
        pearl_wifi_log("YukinoXNU: WiFi W1 invalid AO protection read; no writes\n");return 0;
    }
    /* CONN must be idle; the GPU may retain its independent MFG1 reference.
     * Initial CONN local ACKs/requests off, reset held, isolation/clock gated.
     * Protection requests are staged below. RX RDY may require the powered
     * block's bus clock, so it is verified after clock/reset and before release. */
    uint32_t mfg1=wifi_read(p.spm,0xebc);
    if (p.initial_power==UINT32_MAX || p.initial_enable==UINT32_MAX || p.initial_clock==UINT32_MAX) {
        pearl_wifi_log("YukinoXNU: WiFi W1 initial power read failed; no writes CONN=%08x MFG1=%08x EN=%08x CLK=%08x\n",
            p.initial_power,mfg1,p.initial_enable,p.initial_clock);return 0;
    }
    if ((p.initial_power&0xc000001fU)!=0x12) {
        pearl_wifi_log("YukinoXNU: WiFi W1 initial power ownership gate rejected; CONN=%08x MFG1=%08x EN=%08x CLK=%08x\n",
            p.initial_power,mfg1,p.initial_enable,p.initial_clock);
        if(!wifi_power_recover(&p))return 0;
        p.initial_power=wifi_read(p.spm,0xe04);
        p.initial_enable=wifi_read(p.spm,0);
        p.initial_clock=wifi_read(p.top,0x150);
        if (p.initial_power==UINT32_MAX || p.initial_enable==UINT32_MAX ||
            p.initial_clock==UINT32_MAX || (p.initial_power&0xc000001fU)!=0x12) {
            pearl_wifi_log("YukinoXNU: WiFi recover did not reach CONN idle; no retry CONN=%08x EN=%08x CLK=%08x\n",
                p.initial_power,p.initial_enable,p.initial_clock);return 0;
        }
    }
    if(mfg1&0xc0000000U)
        pearl_wifi_log("YukinoXNU: WiFi W1 persistent GPU owner MFG1=%08x; CONN is idle, continuing\n",mfg1);
    if(!wifi_checkpoint("before-protection"))return 0;
    wifi_request_protection(&p);
    wifi_power_snapshot(&p,"pre-power-protection-requested");
    if(!wifi_checkpoint("before-spm-enable"))return 0;
    p.touched=1;
    wifi_write(p.spm,0,0x0b160000U|(p.initial_enable&0xffffU)|1);
    if(!wifi_checkpoint("spm-enable-written") || !wifi_wait(p.spm,0,1,1))goto cleanup;
    if(!wifi_checkpoint("before-primary-power") || !wifi_power_bits(&p,0,4))goto cleanup;
    if(!wifi_checkpoint("primary-power-written") || !wifi_wait(p.spm,0xe04,1U<<30,1U<<30))goto cleanup;
    if(!wifi_checkpoint("before-secondary-power") || !wifi_power_bits(&p,0,8))goto cleanup;
    if(!wifi_checkpoint("secondary-power-written") || !wifi_wait(p.spm,0xe04,0xc0000000U,0xc0000000U) ||
       !wifi_power_bits(&p,16,0)) goto cleanup;
    delay(1);
    if (!wifi_power_bits(&p,2,0) || !wifi_power_bits(&p,0,1) ||
        !wifi_wait(p.spm,0xe04,0xc000001fU,0xc000000dU)) goto cleanup;
    delay(500);
    if (!wifi_hold_protection(&p)) goto cleanup;
    wifi_power_snapshot(&p,"powered-protected");
    if(!wifi_checkpoint("powered-protected"))goto cleanup;
    if (!wifi_protect(&p,0xc90,1,0) || !wifi_protect(&p,0xc50,1U<<12,0) ||
        !wifi_protect(&p,0xc40,1U<<8,0) || !wifi_protect(&p,0xc90,2,0)) goto cleanup;
    delay(5000);p.clock_touched=1;
    if (!wifi_clock(&p,1)) goto cleanup;
    wifi_power_snapshot(&p,"powered");
    if(!wifi_checkpoint("conn-powered"))goto cleanup;
    pass=(wifi_read(p.spm,0xe04)&0xc000001fU)==0xc000000dU;
    pearl_wifi_log("YukinoXNU: WiFi W1 power ACK/clock/reset/protection %s; no CONN MMIO/firmware/RF\n",pass?"PASS":"FAIL");
    if (enabled>=3 && pass) {
        int identified=wifi_identify(&p);
        pearl_wifi_log("YukinoXNU: WiFi W2 identify=%u; continuing protected shutdown\n",identified);
        pass=identified;
    }
    if (enabled>=4 && pass && live && wifi_adie_enabled) {
        if(!wifi_checkpoint("before-adie"))goto cleanup;
        int adie=wifi_adie_prep(&p);
        pearl_wifi_log("YukinoXNU: WiFi ADIE prep=%d\n",adie);
    }
    if (enabled>=4 && pass) {
        if(!wifi_checkpoint("before-wfsys"))goto cleanup;
        pass=wifi_wfsys_probe(&p,enabled,live);
        if (pass<0) return 0;
        if(live && pass==1 && live_active)return 1;
    }
cleanup:
    if (!wifi_power_cleanup(&p)) {
        wifi_power_snapshot(&p,"retained");
        pearl_wifi_log("YukinoXNU: WiFi W1 result=-1; cleanup uncertain, no force-off/retry; no CONN accesses\n");return 0;
    }
    wifi_power_snapshot(&p,"restored");
    pearl_wifi_log("YukinoXNU: WiFi W%u result=%u; CONN off/protected, AP clock and SPM enable restored\n",enabled-1,pass?1:0);
    (void)wifi_checkpoint("restored");
    return pass?1:0;
}
void pearl_wifi_power_probe(void)
{
    int enabled=0;
    if(!PE_parse_boot_argn("yukino-wifi-probe",&enabled,sizeof(enabled)) ||
       enabled<2 || enabled>11)return;
    (void)wifi_power_run(enabled,0);
}
int pearl_wifi_power_ready(void)
{
    /* ml_io_map returns a shared io_submap window; never unmap it here.
     * The diagnostic path keeps its AO mappings live for the same reason. */
    static vm_offset_t spm;
    if(!spm)spm=ml_io_map(0x1c001000,4096);
    if(!spm)return 0;
    uint32_t conn=wifi_read(spm,0xe04);
    return conn!=UINT32_MAX && (conn&0xc000001fU)==0x12;
}
int pearl_wifi_power_begin_live(void)
{
    if(live_active)return 0;
    int adie=0;
    wifi_adie_enabled=PE_parse_boot_argn("wfadie",&adie,sizeof(adie)) && adie;
    return wifi_power_run(12,1)>0?0:-1;
}
int pearl_wifi_power_end_live(void)
{
    if(!live_active)return 0;
    int error=0;
    /* The caller has stopped WFDMA. Hold the CPU in reset and protect/stop
     * WFSYS before dropping its parent CONN domain. */
    if(!wifi_conn_ready(&live_power))goto retained;
    wifi_write(live_rgu,0x120,live_wfsys_reset);
    if(!wifi_wfsys_wait(&live_power,live_rgu,0x120,UINT32_MAX,live_wfsys_reset,12))goto retained;
    wifi_write(live_on,0x440,wifi_read(live_on,0x440)|1);
    if(!wifi_wfsys_wait(&live_power,live_on,0x444,0xa2000000U,0xa2000000U,102))goto retained;
    wifi_write(live_rgu,0x10,0x57460000U|(live_wfsys_power&0xffffU));
    if(!wifi_wfsys_wait(&live_power,live_host,0xa10,1U<<30,0,12))goto retained;
    wifi_write(live_clk,0x68,0x01010101U&~live_coex0);
    wifi_write(live_clk,0x78,0x101U&~live_coex1);
    if(!wifi_wfsys_wait(&live_power,live_clk,0x60,UINT32_MAX,live_coex0,4) ||
       !wifi_wfsys_wait(&live_power,live_clk,0x70,UINT32_MAX,live_coex1,4))goto retained;
    if(!wifi_power_cleanup(&live_power)){
        goto retained;
    }
    live_active=0;
    wifi_power_snapshot(&live_power,"live-restored");
    /* AO/WFSYS windows came from the shared ml_io_map submap and must not be
     * returned individually.  The CONN lifetime is over; reboot rebuilds them. */
    live_rgu=live_on=live_clk=live_host=live_sleep=live_cfg=0;
    return error;
retained:
    pearl_wifi_log("YukinoXNU: WiFi live cleanup uncertain; CONN retained\n");return -1;
}
