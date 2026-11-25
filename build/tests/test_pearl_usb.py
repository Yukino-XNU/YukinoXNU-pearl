#!/usr/bin/env python3
"""Run the real Pearl MTU3 EP0/QMU helpers against a side-effecting MMIO model.

Only kernel MMIO/cache primitives are replaced. FIFO reads pop words, W1C
registers clear written bits, and hardware descriptor writes remain invisible
to the CPU until its cache line is invalidated. This cannot prove silicon
timing, but catches protocol-state and DMA ownership regressions.
"""
from pathlib import Path
import os
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
DRIVER = ROOT / 'devices/mediatek/xiaomi-pearl/xnu/source/bsd/dev/pearl_usb.c'


def function(source, name):
    match = re.search(r'^static[\w \t*]+\n?' + re.escape(name)
                      + r'\([^;]*?\)\n\{', source, re.M)
    if not match:
        raise AssertionError('missing production function: ' + name)
    end = source.index('\n}', match.end()) + 2
    body = source[match.start():end]
    # The host cannot execute an ARM barrier. Its position still participates
    # in the descriptor-publication model below.
    return (body.replace('__asm__ volatile("dmb sy" ::: "memory");',
                         'host_barrier();')
                .replace('__asm__ volatile("dsb sy" ::: "memory");',
                         'host_barrier();')
                .replace(r'__asm__ volatile("dc ivac, %0\n\tdsb sy" :: "r"(line) : "memory");',
                         'usb_cache_invalidate((const void *)line, GPD_STRIDE);'))


PROLOGUE = r'''
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <lk/pearl_cdc_control.h>
typedef void *vnode_t;
typedef uintptr_t vm_offset_t;
typedef uintptr_t lk_uptr;
struct lk_memory_range { uint64_t base, size; };
#define VM_WIMG_IO 0x7U
#define VM_WIMG_POSTED 0x27U
#define bzero(p,n) memset(p,0,n)
'''

MODEL = r'''
static unsigned ctl_requests,ctl_acks,ctl_resets,ctl_bytes;
static unsigned char ctl_reply[72];
static unsigned char shot_block[4096];
const unsigned char *pearl_cdc_control_shot_reply(unsigned block,unsigned *n){
    *n=block==0?4096:block==1?64:0;return *n?shot_block:NULL;
}
const unsigned char *pearl_cdc_control_reply(unsigned *n){*n=sizeof(ctl_reply);return ctl_reply;}
int pearl_cdc_control_request(const void *p,unsigned n){(void)p;++ctl_requests;ctl_bytes=n;return 0;}
void pearl_cdc_control_reply_complete(void){++ctl_acks;}
void pearl_cdc_control_reset(void){++ctl_resets;}
static struct usb_softc usb;
static uint32_t mac[0x3000/4];
static uint32_t ippc[0x200/4];
static _Alignas(64) uint8_t cpu_dma[DMA_SIZE], device_dma[DMA_SIZE];
static uint8_t input[512], output[8192];
static unsigned input_len,input_pos,output_len;
static unsigned raw_reads,raw_writes,tail16,tail8,reg_reads,reg_writes;
static unsigned starts,resumes,stops,tx_pkts,dataends,invalidates;
static unsigned secondary_stops, rx_stops;
static unsigned ru_reads;
static unsigned level_writes, access_order, first_level_read, first_ep_read;
static uint32_t staged_ep_event;
static struct lk_memory_range distributor;
static uint32_t gic[0x1000/4];
static unsigned soft_connects;
static int fail_gate;
uint64_t gDramBase=0x40000000, gDramSize=0x300000000;
static unsigned publishes,publish_barrier;
static int stop_stuck,resume_activates;
static _Alignas(64) uint8_t register_page[USB_MMIO_PAGE_SIZE], phy_page[USB_PHY_SIZE];
static uint32_t posted_bootarg,map_flags;
static uint64_t mapped_pa,mapped_size;
static unsigned controller_maps,phy_maps;
static int map_fail;
static void usb_ep0_poll(void);
static void usb_ep0_poll_tx(void);
static struct qmu_gpd *usb_gpd_at(unsigned index);
static uint32_t fifo_rd32(void);
static struct qmu_gpd *rx_gpd, *cdc_rx_gpd, *cdc_tx_gpd;
static uint64_t rx_gpd_pa, rxbuf_pa, cdc_rx_gpd_pa, cdc_rxbuf_pa;
static uint64_t cdc_tx_gpd_pa, cdc_txbuf_pa;
static uint8_t *rxbuf, *cdc_rxbuf, *cdc_txbuf;
static uint32_t rx_index, rx_ready, cdc_rx_index, cdc_rx_ready;
static uint32_t cdc_tx_busy, cdc_tx_enq, cdc_tx_index, cdc_tx_ready;
static uint32_t cdc_tx_wait, cdc_tx_diag, cdc_tx_packets, cdc_tx_errors;
static int usb_apple_mode, usb_composite_mode, usb_cdc_mode, usb_high_speed;
static uint8_t shell_rx[SHELL_RX_SIZE];
static volatile uint32_t shell_rx_head, shell_rx_tail;
static unsigned shell_line_len;
static int shell_started, shell_trace_on;
static unsigned apple_gpd_logged;
static int usb_control_lock;
static int usb_rx_start(void), usb_cdc_rx_start(void);
static int shell_rx_put(const uint8_t *data,uint32_t len);
static void apple_rx(const uint8_t *data,uint32_t len){(void)data;(void)len;}
static void lck_mtx_lock(int *lock){assert(!*lock);*lock=1;}
static void lck_mtx_unlock(int *lock){assert(*lock);*lock=0;}

static int PE_parse_boot_argn(const char *name,void *out,unsigned size) {
    assert(!strcmp(name,"usb-mmio-posted") && size==sizeof(uint32_t));
    *(uint32_t *)out=posted_bootarg;return posted_bootarg!=0;
}
static vm_offset_t ml_io_map_unmappable(uint64_t pa,uint64_t size,uint32_t flags) {
    controller_maps++;mapped_pa=pa;mapped_size=size;map_flags=flags;
    return map_fail==1 ? 0:(uintptr_t)register_page;
}
static vm_offset_t ml_io_map(uint64_t pa,uint64_t size) {
    assert(pa==USB_PHY_PA && size==USB_PHY_SIZE);phy_maps++;
    return map_fail==2 ? 0:(uintptr_t)phy_page;
}

static uint32_t rd(volatile uint32_t *base,uint32_t off) {
    reg_reads++;
    access_order++;
    if(base==mac && off==U3D_LV1ISR) {
        ru_reads++;
        if(!first_level_read)first_level_read=access_order;
        /* An abstract hierarchy model stages leaf visibility at the RU
         * read. This verifies ordering, not a silicon causality claim. */
        mac[U3D_EPISR/4]|=staged_ep_event;staged_ep_event=0;
    }
    if(base==mac && off==U3D_EPISR && !first_ep_read)first_ep_read=access_order;
    if(base==mac && off==U3D_FIFO0)return fifo_rd32();
    return base[off/4];
}
static void wr(volatile uint32_t *base,uint32_t off,uint32_t value) {
    reg_writes++;
    if(base!=mac){base[off/4]=value;return;}
    if(off==U3D_LV1ISR)level_writes++;
    if(off==U3D_EPISR || off==U3D_QISAR0 || off==U3D_TQERRIR0 ||
       off==U3D_RQERRIR0 || off==U3D_COMMON_USB_INTR || off==U3D_DEV_LINK_INTR) {
        base[off/4]&=~value;return;
    }
    if(off==U3D_EP0CSR) {
        uint32_t w1c=EP0_RXPKTRDY|EP0_SETUPPKTRDY|EP0_SENTSTALL;
        uint32_t full=base[off/4]&EP0_FIFOFULL;
        base[off/4]=(value&~(w1c|EP0_FIFOFULL))|
                    (base[off/4]&w1c&~value)|full;
        if(value&EP0_TXPKTRDY)tx_pkts++;
        if(value&EP0_DATAEND)dataends++;
        return;
    }
    if(off==U3D_TXQCSR(USB_EP_BULK_IN_NUM)) {
        if(value==QMU_Q_START){starts++;base[off/4]=QMU_Q_ACTIVE;}
        else if(value==QMU_Q_RESUME){resumes++;if(resume_activates)base[off/4]=QMU_Q_ACTIVE;}
        else if(value==QMU_Q_STOP){stops++;if(!stop_stuck)base[off/4]=0;}
        return;
    }
    if(off==U3D_TXQCSR(USB_EP_CDC_IN) || off==U3D_RXQCSR(USB_EP_CDC_OUT) ||
       off==U3D_RXQCSR(USB_EP_BULK_OUT)) {
        if(value==QMU_Q_START || (value==QMU_Q_RESUME && resume_activates))
            base[off/4]=QMU_Q_ACTIVE;
        else if(value==QMU_Q_STOP) {
            if(off==U3D_TXQCSR(USB_EP_CDC_IN))secondary_stops++;
            else rx_stops++;
            if(!stop_stuck)base[off/4]=0;
        }
        return;
    }
    if(off==U3D_QIESR0){base[U3D_QIER0/4]|=value;return;}
    if(off==U3D_LV1IESR){if(!fail_gate)base[U3D_LV1IER/4]|=value;return;}
    if(off==U3D_LV1IECR){base[U3D_LV1IER/4]&=~value;return;}
    if(off==U3D_EPIESR){base[U3D_EPIER/4]|=value;return;}
    if(off==U3D_EPIECR){base[U3D_EPIER/4]&=~value;return;}
    if(off==U3D_POWER_MANAGEMENT && (value&(1U<<6)))soft_connects++;
    base[off/4]=value;
}
static void append(uint32_t value,unsigned count) {
    assert(output_len+count<=sizeof(output));
    for(unsigned i=0;i<count;i++)output[output_len++]=(uint8_t)(value>>(i*8));
}
static uint32_t fifo_rd32(void) {
    assert(input_pos+4<=input_len);
    uint32_t v=0;
    for(unsigned i=0;i<4;i++)v|=(uint32_t)input[input_pos++]<<(i*8);
    raw_reads++;return v;
}
static void fifo_wr32(uint32_t v){raw_writes++;append(v,4);}
static void wr16(volatile uint32_t *b,uint32_t off,uint16_t v) {
    assert(b==mac && off==U3D_FIFO0);tail16++;append(v,2);
}
static void wr8(volatile uint32_t *b,uint32_t off,uint8_t v) {
    assert(b==mac && off==U3D_FIFO0);tail8++;append(v,1);
}
static void usb_setbits(volatile uint32_t *b,uint32_t off,uint32_t bits) {
    wr(b,off,rd(b,off)|bits);
}
static void usb_clrbits(volatile uint32_t *b,uint32_t off,uint32_t bits) {
    wr(b,off,rd(b,off)&~bits);
}
static void delay(unsigned usecs){(void)usecs;}
static void host_barrier(void){publish_barrier=1;}
static void CleanPoC_DcacheRegion_Force(vm_offset_t va,size_t len) {
    uintptr_t start=(uintptr_t)cpu_dma;
    assert(va>=start && va-start+len<=DMA_SIZE);
    uint32_t at=(uint32_t)(va-start);
    if(at<GPD_COUNT*GPD_STRIDE && len==GPD_STRIDE) {
        struct qmu_gpd *g=(void *)(cpu_dma+at);
        if(g->dw0_info&GPD_HWO){assert(publish_barrier);publishes++;}
    }
    memcpy(device_dma+at,cpu_dma+at,len);
}
static void usb_gpd_invalidate(unsigned index) {
    assert(index<GPD_COUNT);invalidates++;
    memcpy(cpu_dma+index*GPD_STRIDE,device_dma+index*GPD_STRIDE,GPD_STRIDE);
}
static void usb_cache_invalidate(const void *address,uint32_t count) {
    uintptr_t offset=(uintptr_t)address-(uintptr_t)cpu_dma;
    assert(offset+count<=DMA_SIZE);
    memcpy(cpu_dma+offset,device_dma+offset,count);
}
static void reset_model(void) {
    memset(&usb,0,sizeof(usb));memset(mac,0,sizeof(mac));
    memset(ippc,0,sizeof(ippc));memset(cpu_dma,0,sizeof(cpu_dma));
    memset(device_dma,0,sizeof(device_dma));
    usb.mac=mac;usb.ippc=ippc;usb.dma=cpu_dma;usb.dma_pa=0x54548000;
    usb.phy=(void *)phy_page;
    usb.gpd=(void *)cpu_dma;usb.gpd_pa=usb.dma_pa;
    usb.txbuf=cpu_dma+0x1000;usb.txbuf_pa=usb.dma_pa+0x1000;
    rx_gpd=(void *)(cpu_dma+0x3000);rx_gpd_pa=usb.dma_pa+0x3000;
    rxbuf=cpu_dma+0x4000;rxbuf_pa=usb.dma_pa+0x4000;
    cdc_tx_gpd=(void *)(cpu_dma+0x24000);cdc_tx_gpd_pa=usb.dma_pa+0x24000;
    cdc_txbuf=cpu_dma+0x25000;cdc_txbuf_pa=usb.dma_pa+0x25000;
    cdc_rx_gpd=(void *)(cpu_dma+0x27000);cdc_rx_gpd_pa=usb.dma_pa+0x27000;
    cdc_rxbuf=cpu_dma+0x28000;cdc_rxbuf_pa=usb.dma_pa+0x28000;
    rx_ready=cdc_rx_ready=cdc_tx_ready=0;
    rx_index=cdc_rx_index=cdc_tx_index=0;
    usb_apple_mode=usb_composite_mode=usb_high_speed=0;usb_cdc_mode=1;
    cdc_tx_busy=cdc_tx_enq=0;
    shell_rx_head=shell_rx_tail=shell_line_len=shell_started=0;
    usb_control_lock=0;
    mac[U3D_EPIER/4]=EP0ISR|SETUPENDISR;
    ippc[IPPC_PW_STS1/4]=IPPC_STS1_USB_CLOCKS;
    ippc[IPPC_PW_STS2/4]=IPPC_STS2_USB2_MAC;
    input_len=input_pos=output_len=0;
    raw_reads=raw_writes=tail16=tail8=reg_reads=reg_writes=0;
    starts=resumes=stops=tx_pkts=dataends=invalidates=0;
    secondary_stops=rx_stops=0;
    ru_reads=0;
    level_writes=access_order=first_level_read=first_ep_read=0;staged_ep_event=0;
    publishes=publish_barrier=0;stop_stuck=resume_activates=0;
    posted_bootarg=map_flags=controller_maps=phy_maps=0;
    mapped_pa=mapped_size=0;map_fail=0;
    memset(gic,0,sizeof(gic));memset(&distributor,0,sizeof(distributor));
    soft_connects=0;fail_gate=0;
}
static void known_gic(void) {
    distributor.base=(uintptr_t)gic;distributor.size=sizeof(gic);
}
static void load_setup(const uint8_t *s,uint32_t events) {
    memcpy(input,s,8);input_len=8;input_pos=0;
    mac[U3D_RXCOUNT0/4]=8;
    mac[U3D_EP0CSR/4]=USB_EP0_MAX_PACKET|EP0_SETUPPKTRDY;
    mac[U3D_EPISR/4]=events;
}
static void consume_packet(void) {
    mac[U3D_EP0CSR/4]&=~(EP0_TXPKTRDY|EP0_FIFOFULL);
    mac[U3D_EPISR/4]|=EP0ISR;
}
static void finish_status(void) {
    assert(usb.ep0_state==EP0_STATUS && (mac[U3D_EP0CSR/4]&EP0_DATAEND));
    mac[U3D_EP0CSR/4]&=~EP0_DATAEND;
    usb_ep0_poll();
    assert(usb.ep0_state==EP0_SETUP);
}
static void hardware_complete(unsigned index) {
    struct qmu_gpd *g=(void *)(device_dma+index*GPD_STRIDE);
    g->dw0_info&=~GPD_HWO;
    uint64_t next=usb.gpd_pa+((index+1)%GPD_COUNT)*GPD_STRIDE;
    mac[U3D_TXQCPR(USB_EP_BULK_IN_NUM)/4]=(uint32_t)next;
    mac[U3D_TXQHIAR(USB_EP_BULK_IN_NUM)/4]=
        (uint32_t)((next>>32)<<8)|(uint32_t)(usb.gpd_pa>>32);
    mac[U3D_QISAR0/4]|=QMU_TX_DONE_INT(USB_EP_BULK_IN_NUM);
}
static void hardware_complete_cdc(unsigned index) {
    struct qmu_gpd *g=(void *)(device_dma+0x24000+index*GPD_STRIDE);
    g->dw0_info&=~GPD_HWO;
    uint64_t next=cdc_tx_gpd_pa+((index+1)%GPD_COUNT)*GPD_STRIDE;
    mac[U3D_TXQCPR(USB_EP_CDC_IN)/4]=(uint32_t)next;
    mac[U3D_TXQHIAR(USB_EP_CDC_IN)/4]=
        (uint32_t)((next>>32)<<8)|(uint32_t)(cdc_tx_gpd_pa>>32);
    mac[U3D_QISAR0/4]|=QMU_TX_DONE_INT(USB_EP_CDC_IN);
}
typedef void *event_t;
#define THREAD_UNINT 0
#define THREAD_CONTINUE_NULL NULL
#define NSEC_PER_USEC 1000ULL
#define NSEC_PER_SEC 1000000000ULL
static int usb_started;
static uint64_t model_time, model_deadline;
static unsigned tx_waits;
static enum { TX_COMPLETES, TX_STALLS, TX_RESETS } tx_wait_behavior;
static uint64_t mach_absolute_time(void) { return model_time; }
static void clock_interval_to_deadline(unsigned interval, uint64_t scale, uint64_t *deadline) {
    *deadline = model_time + interval * scale;
}
static int assert_wait_deadline(event_t event, unsigned mode, uint64_t deadline) {
    assert(event == &usb_started && mode == THREAD_UNINT);
    assert(!usb_control_lock && deadline - model_time == CDC_TX_POLL_US * NSEC_PER_USEC);
    model_deadline = deadline;
    return 0;
}
static void thread_block(void *continuation) {
    assert(!continuation && !usb_control_lock);
    model_time = model_deadline;
    ++tx_waits;
    if(tx_wait_behavior == TX_COMPLETES) {
        hardware_complete(usb.tx_index);
    } else if(tx_wait_behavior == TX_RESETS) {
        ++usb.config_generation;
    } else {
        model_time += CDC_TX_TIMEOUT_SEC * NSEC_PER_SEC;
    }
}
'''

TESTS = r'''
int main(void) {
    const uint8_t setup[]={0,5,7,0,0,0,0,0};
    const uint8_t descriptor[]={0x80,6,0,1,0,0,18,0};
    const uint8_t linecoding[]={0x21,0x20,0,0,0,0,7,0};
    const uint8_t seven[]={1,2,3,4,5,6,7};
    uint8_t buffer[128];for(unsigned i=0;i<sizeof(buffer);i++)buffer[i]=(uint8_t)i;
    assert(sizeof(struct qmu_gpd)==GPD_SIZE);

    /* Vendor control uses EP0 and preserves CDC line coding. Requests are
     * delivered only after the OUT status completes; reboot ACK is delivered
     * only after the entire IN response and status complete. */
    const uint8_t ctl_send[]={0x40,0x51,0x4c,0x50,0,0,72,0};
    const uint8_t ctl_get[]={0xc0,0x50,0x4c,0x50,0,0,0,2};
    reset_model();ctl_requests=ctl_acks=0;usb_cdc_mode=0;
    load_setup(ctl_get,EP0ISR);usb_ep0_poll();
    assert(usb.ep0_state==EP0_SETUP&&!ctl_acks);
    load_setup(ctl_send,EP0ISR);usb_ep0_poll();
    assert(usb.ep0_state==EP0_SETUP&&!ctl_requests);
    reset_model();ctl_requests=ctl_acks=ctl_resets=0;
    load_setup(ctl_send,EP0ISR);usb_ep0_poll();
    assert(usb.ep0_state==EP0_RX&&usb.ep0_control==2);
    memcpy(input,buffer,64);input_len=64;input_pos=0;
    mac[U3D_RXCOUNT0/4]=64;mac[U3D_EP0CSR/4]|=EP0_RXPKTRDY;
    usb_ep0_poll_rx();assert(usb.ep0_sent==64&&!ctl_requests);
    memcpy(input,buffer+64,8);input_len=8;input_pos=0;
    mac[U3D_RXCOUNT0/4]=8;mac[U3D_EP0CSR/4]|=EP0_RXPKTRDY;
    usb_ep0_poll_rx();assert(usb.ep0_state==EP0_STATUS&&!ctl_requests);
    finish_status();assert(ctl_requests==1&&ctl_bytes==72&&!usb.line_coding_valid);
    load_setup(ctl_get,EP0ISR);usb_ep0_poll();assert(!ctl_acks);
    for(unsigned guard=0;usb.ep0_state!=EP0_STATUS;++guard){
        assert(guard<8);consume_packet();usb_ep0_poll();assert(!ctl_acks);
    }
    finish_status();assert(ctl_acks==1);
    load_setup(ctl_get,EP0ISR);usb_ep0_poll();usb_ep0_abort();assert(ctl_acks==1);
    load_setup(ctl_send,EP0ISR);usb_ep0_poll();
    memcpy(input,buffer,8);input_len=8;input_pos=0;
    mac[U3D_RXCOUNT0/4]=8;mac[U3D_EP0CSR/4]|=EP0_RXPKTRDY;
    usb_ep0_poll_rx();assert(usb.ep0_state==EP0_SETUP&&ctl_requests==1);

    /* Native screenshots use bounded binary EP0 blocks, independently of
     * the authenticated command reply. A partial final packet still gets
     * its short-transfer ZLP and cannot acknowledge a queued reboot. */
    for(unsigned i=0;i<sizeof(shot_block);++i)shot_block[i]=(unsigned char)i;
    uint8_t shot_get[]={0xc0,0x52,0x4c,0x50,0,0,0,0x10};
    reset_model();load_setup(shot_get,EP0ISR);usb_ep0_poll();
    assert(usb.ep0_len==4096&&!usb.ep0_control);
    for(unsigned guard=0;usb.ep0_state!=EP0_STATUS;++guard){assert(guard<80);consume_packet();usb_ep0_poll();}
    finish_status();assert(output_len==4096&&!memcmp(output,shot_block,4096)&&ctl_acks==1);
    reset_model();shot_get[4]=1;load_setup(shot_get,EP0ISR);usb_ep0_poll();
    assert(usb.ep0_len==64&&usb.ep0_zlp);
    for(unsigned guard=0;usb.ep0_state!=EP0_STATUS;++guard){assert(guard<8);consume_packet();usb_ep0_poll();}
    finish_status();assert(output_len==64&&ctl_acks==1);

    /* One physical controller page, equal addresses and independent PHY policy. */
    for(unsigned posted=0;posted<2;posted++) {
        reset_model();posted_bootarg=posted;
        assert(!usb_map_registers());
        assert(controller_maps==1 && phy_maps==1);
        assert(mapped_pa==0x11200000 && mapped_size==0x4000);
        assert(map_flags==(posted ? VM_WIMG_POSTED:VM_WIMG_IO));
        assert((uintptr_t)usb.mac==(uintptr_t)register_page+0x1000);
        assert((uintptr_t)usb.ippc==(uintptr_t)register_page+0x3e00);
        assert((uintptr_t)usb.phy==(uintptr_t)phy_page);
        assert(usb.mmio_posted==posted);
        assert(!reg_reads && !reg_writes && !raw_reads && !raw_writes);
    }
    reset_model();map_fail=1;assert(usb_map_registers()==-1 && !phy_maps);
    reset_model();map_fail=2;assert(usb_map_registers()==-1 && phy_maps==1);

    /* Exercise the actual kernel mask service: only SPI160's W1C bit changes. */
    reset_model();known_gic();
    for(unsigned i=0;i<sizeof(gic)/sizeof(gic[0]);i++)gic[i]=0x55555554;
    gic[0]=0;unsigned bank=USB_GIC_INTID/32*4;
    gic[(0x100+bank)/4]=0xfffffffe;
    uint32_t before[sizeof(gic)/sizeof(gic[0])];memcpy(before,gic,sizeof(gic));
    assert(!yukino_gic_mask_spi(USB_GIC_INTID));
    for(unsigned i=0;i<sizeof(gic)/sizeof(gic[0]);i++)
        assert(gic[i]==(i==(0x180+bank)/4 ? 1U:before[i]));
    assert(yukino_gic_mask_spi(31)==-1 && yukino_gic_mask_spi(1020)==-1);
    reset_model();assert(yukino_gic_mask_spi(USB_GIC_INTID)==-1);
    known_gic();distributor.size=0x100;
    assert(yukino_gic_mask_spi(USB_GIC_INTID)==-1);
    known_gic();gic[0]=0x80000000;
    assert(yukino_gic_mask_spi(USB_GIC_INTID)==-1); /* RWP never completed */

    /* Internal events require verified masking; failed enable readback rolls back. */
    reset_model();assert(usb_interrupt_enable()==-1 && !reg_writes);
    known_gic();gic[(0x100+bank)/4]=1;
    assert(usb_interrupt_enable()==-1 && !reg_writes); /* enable readback failed */
    gic[(0x100+bank)/4]=0;
    assert(!usb_interrupt_enable());
    assert(mac[U3D_LV1IER/4]==USB_POLL_LV1_MASK &&
           mac[U3D_COMMON_USB_INTR_ENABLE/4]==7 && mac[U3D_DEV_LINK_INTR_ENABLE/4]==1);
    assert(!(mac[U3D_LV1IER/4]&(1U<<2))); /* no U3 LTSSM events */
    reset_model();known_gic();fail_gate=1;
    assert(usb_interrupt_enable()==-1);
    assert(!mac[U3D_LV1IER/4] && !mac[U3D_COMMON_USB_INTR_ENABLE/4] &&
           !mac[U3D_DEV_LINK_INTR_ENABLE/4]);
    reset_model();mac[U3D_POWER_MANAGEMENT/4]=1U<<6;
    assert(usb_hw_start()==-1 && !usb.connected && !soft_connects);
    assert(!(mac[U3D_POWER_MANAGEMENT/4]&(1U<<6)));
    reset_model();known_gic();assert(!usb_hw_start());
    assert(usb.connected && soft_connects==1);
    assert(mac[U3D_USB2_TEST_MODE/4]==0);
    reset_model();known_gic();ippc[IPPC_PW_STS2/4]=0;
    assert(usb_hw_start()==-1 && !usb.connected && !soft_connects);
    reset_model();known_gic();((uint32_t *)(void *)phy_page)[PHY_U2PHYDTM0/4]=0xffffffffU;
    assert(!usb_hw_start());
    assert(((uint32_t *)(void *)phy_page)[PHY_U2PHYDTM0/4]==~0x04be3cf4U);

    /* Diagnostics neither pop FIFO, ACK interrupts, nor read LV1's RU status. */
    reset_model();usb.ep0_state=EP0_TX_END;
    mac[U3D_EPISR/4]=EP0ISR|SETUPENDISR;
    mac[U3D_COMMON_USB_INTR/4]=7;
    usb_ep0_snapshot("non-invasive");
    assert(!raw_reads && !raw_writes && !reg_writes && !ru_reads);
    assert(mac[U3D_EPISR/4]==(EP0ISR|SETUPENDISR));
    assert(mac[U3D_COMMON_USB_INTR/4]==7 && usb.ep0_state==EP0_TX_END);
    for(unsigned i=0;i<USB_EP0_DIAG_LIMIT+10;i++)usb_ep0_snapshot("budget");
    unsigned reads=reg_reads;usb_ep0_snapshot("budget-exhausted");
    assert(reg_reads==reads && usb.ep0_diag==USB_EP0_DIAG_LIMIT);

    /* Exact repeated FIFO semantics: no extra pop or ordered-register access. */
    reset_model();memcpy(input,setup,8);input_len=8;
    usb_ep0_fifo_read(buffer,8);
    assert(!memcmp(buffer,setup,8) && input_pos==8 && raw_reads==2);
    assert(!reg_reads && !reg_writes);
    usb_ep0_fifo_write(seven,7);
    assert(output_len==7 && !memcmp(output,seven,7));
    assert(raw_writes==1 && tail16==1 && tail8==1);

    /* New SETUP aborts both an unfinished IN and an unfinished OUT request. */
    for(unsigned state=EP0_TX;state<=EP0_TX_END;state++) {
        reset_model();usb.ep0_state=state;usb.ep0_len=128;usb.ep0_sent=64;
        usb.ep0_ptr=buffer;load_setup(setup,EP0ISR|SETUPENDISR);
        usb_ep0_poll();
        assert(usb.ep0_state==EP0_STATUS && !usb.ep0_len && !usb.ep0_ptr);
        assert(mac[U3D_DEVICE_CONF/4]==0x07000000 && dataends==1);
        assert(!(mac[U3D_EP0CSR/4]&EP0_TXPKTRDY) && !tx_pkts);
        assert(!mac[U3D_EPISR/4] && input_pos==8 && raw_reads==2);
        finish_status();
    }

    /* Corrupted SET_ADDRESS fields must not program a new address. */
    reset_model();const uint8_t corrupt[]={0,5,7,0,0,5,7,0};
    load_setup(corrupt,EP0ISR);usb_ep0_poll();
    assert(!mac[U3D_DEVICE_CONF/4] && (mac[U3D_EP0CSR/4]&EP0_SENDSTALL));
    mac[U3D_EP0CSR/4]|=EP0_SENTSTALL;usb_ep0_poll();
    assert(!(mac[U3D_EP0CSR/4]&(EP0_SENDSTALL|EP0_SENTSTALL)));

    /* EP0 descriptor fits one 64-byte packet, with exact-width tail writes. */
    reset_model();load_setup(descriptor,EP0ISR);usb_ep0_poll();
    assert(usb_device_desc[7]==USB_EP0_MAX_PACKET && output_len==18);
    assert(!memcmp(output,usb_device_desc,18) && tail16==1 && !tail8);
    assert(usb.ep0_state==EP0_TX_END && tx_pkts==1 && !dataends);
    usb_ep0_poll();assert(!dataends); /* packet is still owned by controller */
    mac[U3D_EP0CSR/4]&=~(EP0_TXPKTRDY|EP0_FIFOFULL);
    usb_ep0_poll();assert(!dataends); /* flag reads alone are not a TX event */
    consume_packet();usb_ep0_poll();
    assert(usb.ep0_state==EP0_STATUS && dataends==1);
    finish_status();

    /* Armed packet + drained FIFO completes even when EP0ISR is not retained. */
    reset_model();load_setup(descriptor,EP0ISR);usb_ep0_poll();
    assert(usb.ep0_state==EP0_TX_END && !dataends);
    usb.ep0_tx_armed=1;
    mac[U3D_EP0CSR/4]&=~(EP0_TXPKTRDY|EP0_FIFOFULL);
    usb_ep0_poll();
    assert(usb.ep0_state==EP0_STATUS && dataends==1);
    /* Without a previously armed packet, a drained-looking CSR is not an event. */
    reset_model();load_setup(descriptor,EP0ISR);usb_ep0_poll();
    assert(usb.ep0_state==EP0_TX_END && !dataends);
    usb.ep0_tx_armed=0;
    mac[U3D_EP0CSR/4]&=~(EP0_TXPKTRDY|EP0_FIFOFULL);
    usb_ep0_poll();
    assert(usb.ep0_state==EP0_TX_END && !dataends);

    /* Match mainline: don't discard the only completion event on a stale full bit. */
    reset_model();usb_ep0_send(buffer,18,64);
    mac[U3D_EP0CSR/4]&=~EP0_TXPKTRDY;
    mac[U3D_EP0CSR/4]|=EP0_FIFOFULL;mac[U3D_EPISR/4]|=EP0ISR;
    usb_ep0_poll();assert(usb.ep0_state==EP0_STATUS && dataends==1);

    /* Read the mainline hierarchy once before leaves; only a leaf event can finish. */
    reset_model();usb_ep0_send(buffer,18,64);
    mac[U3D_EP0CSR/4]=0x00200440; /* observed u12 drained-looking status */
    mac[U3D_LV1IER/4]=USB_POLL_LV1_MASK;
    mac[U3D_LV1ISR/4]=1U|(1U<<2); /* BMU plus a disabled U3 source */
    usb_ep0_poll();assert(!dataends && usb.ep0_state==EP0_TX_END);
    staged_ep_event=EP0ISR;
    access_order=first_level_read=first_ep_read=0;
    unsigned pops=raw_reads;usb_poll_events();
    assert(ru_reads==1 && !level_writes && raw_reads==pops);
    assert(first_level_read && first_ep_read>first_level_read);
    assert(usb.lv1_status==(1U|(1U<<2)) && usb.lv1_events==1U);
    assert(usb.ep0_state==EP0_STATUS && dataends==1);
    reset_model();usb_ep0_send(buffer,18,64);
    mac[U3D_EP0CSR/4]=0x00200440;mac[U3D_EPIER/4]=0;
    mac[U3D_LV1IER/4]=USB_POLL_LV1_MASK;mac[U3D_LV1ISR/4]=1;
    staged_ep_event=EP0ISR;usb_poll_events();
    assert(!dataends && usb.ep0_state==EP0_TX_END && mac[U3D_EPISR/4]==EP0ISR);
    reset_model();load_setup(setup,EP0ISR);mac[U3D_LV1IER/4]=USB_POLL_LV1_MASK;
    usb_poll_events(); /* a SETUP racing aggregate sampling is still serviced */
    assert(!usb.lv1_events && mac[U3D_DEVICE_CONF/4]==0x07000000);

    /* u10's actual GET_DESCRIPTOR(64) and SET_ADDRESS(9) control sequence. */
    reset_model();const uint8_t desc64[]={0x80,6,0,1,0,0,64,0};
    load_setup(desc64,EP0ISR|SETUPENDISR);usb_ep0_poll();
    assert(usb.ep0_len==18 && usb.ep0_sent==18 && usb.ep0_state==EP0_TX_END);
    assert(output_len==18 && !memcmp(output,usb_device_desc,18) && !dataends);
    consume_packet();usb_ep0_poll();assert(dataends==1);
    const uint8_t address9[]={0,5,9,0,0,0,0,0};
    load_setup(address9,EP0ISR|SETUPENDISR);usb_ep0_poll();
    assert(mac[U3D_DEVICE_CONF/4]==0x09000000 && dataends==2);
    assert(usb.ep0_state==EP0_STATUS && !usb.ep0_len && tx_pkts==1);
    finish_status();

    /* Short response ending on a full packet needs its final zero-length IN. */
    reset_model();usb_ep0_send(buffer,64,128);
    assert(usb.ep0_state==EP0_TX && tx_pkts==1 && output_len==64);
    consume_packet();usb_ep0_poll();
    assert(usb.ep0_state==EP0_TX_END && tx_pkts==2 && output_len==64);
    consume_packet();usb_ep0_poll();assert(dataends==1);
    /* Configuration spans multiple packets even if the completion IRQ is lost. */
    reset_model();usb_ep0_send(buffer,67,67);
    usb.ep0_tx_armed=1;
    mac[U3D_EP0CSR/4]&=~(EP0_TXPKTRDY|EP0_FIFOFULL);
    usb_ep0_poll();
    assert(usb.ep0_state==EP0_TX_END && tx_pkts==2 && output_len==67);
    reset_model();usb_ep0_send(buffer,64,64);
    assert(usb.ep0_state==EP0_TX_END && tx_pkts==1);

    /* CDC control-OUT phase follows the decoded length and terminates on 7B. */
    reset_model();load_setup(linecoding,EP0ISR);usb_ep0_poll();
    assert(usb.ep0_state==EP0_RX && usb.ep0_len==7);
    memcpy(input,seven,7);input[7]=0;input_len=8;input_pos=0;
    mac[U3D_RXCOUNT0/4]=7;mac[U3D_EP0CSR/4]|=EP0_RXPKTRDY;
    usb_ep0_poll();
    assert(usb.line_coding_valid && !memcmp(usb.line_coding,seven,7));
    assert(usb.ep0_state==EP0_STATUS && dataends==1);
    finish_status();

    const uint8_t dtr_on[]={0x21,0x22,1,0,0,0,0,0};
    const uint8_t dtr_off[]={0x21,0x22,0,0,0,0,0,0};
    reset_model();load_setup(dtr_on,EP0ISR);usb_ep0_poll();
    assert(!usb.dtr && usb.dtr_pending && usb.ep0_state==EP0_STATUS);
    usb_ep0_poll();assert(!usb.dtr);
    finish_status();assert(usb.dtr && !usb.dtr_pending);
    load_setup(dtr_off,EP0ISR);usb_ep0_poll();
    assert(usb.dtr && usb.dtr_pending);
    load_setup(descriptor,EP0ISR|SETUPENDISR);usb_ep0_poll();
    assert(usb.dtr && !usb.dtr_pending && usb.ep0_state==EP0_TX_END);
    load_setup(dtr_off,EP0ISR|SETUPENDISR);usb_ep0_poll();
    finish_status();assert(!usb.dtr);

    const uint8_t composite_linecoding[]={0x21,0x20,0,0,1,0,7,0};
    const uint8_t composite_get_linecoding[]={0xa1,0x21,0,0,1,0,7,0};
    const uint8_t composite_dtr_on[]={0x21,0x22,1,0,1,0,0,0};
    reset_model();usb_composite_mode=usb_apple_mode=1;
    load_setup(linecoding,EP0ISR);usb_ep0_poll();
    assert(usb.ep0_state==EP0_SETUP && (mac[U3D_EP0CSR/4]&EP0_SENDSTALL));
    load_setup(composite_linecoding,EP0ISR);usb_ep0_poll();
    assert(usb.ep0_state==EP0_RX && usb.ep0_len==7);
    memcpy(input,seven,7);input[7]=0;input_len=8;input_pos=0;
    mac[U3D_RXCOUNT0/4]=7;mac[U3D_EP0CSR/4]|=EP0_RXPKTRDY;
    usb_ep0_poll();finish_status();
    load_setup(composite_get_linecoding,EP0ISR);usb_ep0_poll();
    assert(output_len==7 && !memcmp(output,seven,7));
    load_setup(composite_dtr_on,EP0ISR|SETUPENDISR);usb_ep0_poll();
    assert(usb.dtr_pending && usb.ep0_state==EP0_STATUS);
    finish_status();assert(usb.dtr);
    reset_model();usb_apple_mode=1;usb_cdc_mode=0;
    load_setup(dtr_on,EP0ISR);usb_ep0_poll();
    assert(!usb.dtr_pending && (mac[U3D_EP0CSR/4]&EP0_SENDSTALL));

    /* Separate TX/RX memories and shared U2 memory reserve every FIFO slot. */
    struct usb_fifo_layout layout;
    assert(!usb_fifo_layout(8192,8192,1,&layout));
    assert(layout.interrupt_in==0 && layout.bulk_in==512 && layout.bulk_out==0);
    assert(layout.interrupt_in+512<=layout.bulk_in);
    assert(!usb_fifo_layout(8192,8192,0,&layout));
    assert(layout.interrupt_in==64 && layout.bulk_in==576 && layout.bulk_out==4160);
    assert(layout.bulk_in+1024<=layout.bulk_out);
    assert(usb_fifo_layout(1024,8192,1,&layout)==-1);
    assert(usb_fifo_layout(8192,512,1,&layout)==-1);
    assert(usb_fifo_layout(0,0,0,&layout)==-1);
    reset_model();usb.u3_ip=1;
    mac[U3D_CAP_EPNTXFFSZ/4]=mac[U3D_CAP_EPNRXFFSZ/4]=8192;
    assert(!usb_ep_configure_all());
    assert(usb.configured && usb.tx_ready && starts==1);
    assert(((mac[U3D_TX1CSR1/4]>>8)&63)==0); /* interrupt slot zero */
    assert(((mac[(U3D_TX1CSR1+32)/4]>>8)&63)==1); /* bulk two segments */
    assert((mac[(U3D_TX1CSR2+32)/4]&0x1fff)==512/16);

    /* The descriptor, endpoint hardware and TX completion use the same speed. */
    for (unsigned mode=1;mode<=3;mode++) {
        for (unsigned high=0;high<2;high++) {
            reset_model();
            usb_high_speed=1;usb_composite_mode=mode==3;usb_apple_mode=mode!=1;
            mac[U3D_DEVICE_CONF/4]=high ? USB_LINK_HIGH_SPEED : 1;
            for (unsigned other=0;other<2;other++) {
                unsigned type=other ? USB_DT_OTHER_SPEED_CONFIG : USB_DT_CONFIG;
                unsigned len,bulk=0,interrupt=0;
                int descriptor_high=high!=other;
                const uint8_t *conf=usb_config_descriptor(type,&len);
                assert(conf[1]==type && (unsigned)(conf[2]|conf[3]<<8)==len);
                for(unsigned i=0;i<len;i+=conf[i]) {
                    assert(conf[i]>=2 && i+conf[i]<=len);
                    if(conf[i+1]!=USB_DT_ENDPOINT)continue;
                    unsigned mps=conf[i+4]|conf[i+5]<<8;
                    if((conf[i+3]&3)==USB_ENDPOINT_XFER_BULK) {
                        assert(mps==(descriptor_high ? 512U : 64U) && !conf[i+6]);
                        bulk++;
                    } else {
                        assert((conf[i+3]&3)==USB_ENDPOINT_XFER_INT);
                        assert(mps==16 && conf[i+6]==(descriptor_high ? 7 : 10));
                        interrupt++;
                    }
                }
                assert(bulk==(mode==3 ? 4U : 2U) && interrupt==(mode!=2));
            }
        }
    }
    const uint8_t other_speed[]={0x80,6,0,USB_DT_OTHER_SPEED_CONFIG,0,0,9,0};
    reset_model();load_setup(other_speed,EP0ISR);usb_ep0_poll();
    assert(!output_len && (mac[U3D_EP0CSR/4]&EP0_SENDSTALL));
    reset_model();usb_high_speed=1;mac[U3D_DEVICE_CONF/4]=USB_LINK_HIGH_SPEED;
    load_setup(other_speed,EP0ISR);usb_ep0_poll();
    assert(output_len==9 && output[1]==USB_DT_OTHER_SPEED_CONFIG);
    reset_model();known_gic();usb_high_speed=1;assert(!usb_hw_start());
    assert(mac[U3D_POWER_MANAGEMENT/4]&(1U<<5));

    reset_model();usb.u3_ip=1;usb_composite_mode=usb_apple_mode=1;
    mac[U3D_DEVICE_CONF/4]=(9U<<24)|USB_LINK_HIGH_SPEED;
    mac[U3D_CAP_EPNTXFFSZ/4]=5*USB_FIFO_UNIT;
    mac[U3D_CAP_EPNRXFFSZ/4]=4*USB_FIFO_UNIT;
    assert(!usb_ep_configure_all());
    assert((mac[U3D_TX1CSR0/4]&0x7ff)==16);
    assert((mac[U3D_TX1CSR2/4]>>24)==7);
    assert((mac[(U3D_TX1CSR0+0x40)/4]&0x7ff)==512);
    assert((mac[(U3D_RX1CSR0+0x30)/4]&0x7ff)==512);
    assert(((mac[(U3D_TX1CSR1+0x40)/4]>>8)&63)==1);
    assert(((mac[(U3D_RX1CSR1+0x30)/4]>>8)&63)==1);

    /* A completed CDC OUT descriptor stays CPU-owned while its bytes cannot
     * fit. The same descriptor is delivered when the consumer makes room. */
    struct qmu_gpd *completed=(void *)(device_dma+0x27000);
    completed->dw0_info&=~GPD_HWO;
    completed->dw3_info=sizeof(seven);
    memcpy(device_dma+0x28000,seven,sizeof(seven));
    shell_rx_head=SHELL_RX_SIZE-3;
    assert(!usb_cdc_console_pump() && cdc_rx_index==0);
    assert(shell_rx_head==SHELL_RX_SIZE-3 && !(completed->dw0_info&GPD_HWO));
    shell_rx_tail=10;
    assert(!usb_cdc_console_pump() && cdc_rx_index==1);
    assert(shell_rx_head==SHELL_RX_SIZE+4 && (completed->dw0_info&GPD_HWO));
    assert(!memcmp(shell_rx+SHELL_RX_SIZE-3,seven,3) && !memcmp(shell_rx,seven+3,4));

    /* A reset stops both endpoint pairs and keeps the negotiated speed. */
    mac[U3D_COMMON_USB_INTR/4]=4;
    usb_poll_link();
    assert(!usb.configured && !usb.tx_ready && !rx_ready && !cdc_tx_ready && !cdc_rx_ready);
    assert(stops==1 && secondary_stops==1 && rx_stops==2);
    assert(mac[U3D_DEVICE_CONF/4]==USB_LINK_HIGH_SPEED);
    assert(usb_cdc_console_pump()==ENOTCONN);
    assert(!usb_ep_configure_all());
    stop_stuck=1;
    assert(usb_ep_configure_all()==-1 && starts==2);
    assert(!usb.configured && !usb.tx_ready && !rx_ready && !cdc_tx_ready && !cdc_rx_ready);

    /* START only initializes an inactive queue; it never rewinds on RESUME. */
    reset_model();mac[U3D_TXQCSR(USB_EP_BULK_IN_NUM)/4]=QMU_Q_ACTIVE;
    assert(usb_tx_start()==-1 && !starts);
    reset_model();mac[U3D_TXQHIAR(USB_EP_BULK_IN_NUM)/4]=0xa5a5;
    usb.gpd_pa=0x254548000ULL;usb.dma_pa=usb.gpd_pa;
    usb.txbuf_pa=usb.dma_pa+0x1000;
    assert(!usb_tx_start());
    assert(mac[U3D_TXQHIAR(USB_EP_BULK_IN_NUM)/4]==0xa5a2);
    mac[U3D_TXQCSR(USB_EP_BULK_IN_NUM)/4]=0;
    usb_tx_resume();assert(resumes==2 && starts==1);
    resumes=0;resume_activates=1;usb_tx_resume();assert(resumes==1 && starts==1);

    /* GPD address extension layout matches old and >=0x1003 formats. */
    usb.gen2cp=0;assert(usb_gpd_tx_ext(0xa00000000ULL,0xb00000000ULL)==0x00ba0000);
    usb.gen2cp=1;assert(usb_gpd_tx_ext(0xa00000000ULL,0xb00000000ULL)==0xba000000);

    /* A full log chunk must be visible across every device-side cache line. */
    reset_model();usb_apple_mode=1;assert(!usb_tx_start());
    uint8_t log_chunk[TX_BUF_SIZE];
    for(unsigned i=0;i<sizeof(log_chunk);i++)log_chunk[i]=(uint8_t)(1+i%251);
    assert(usb_tx_queue(log_chunk,sizeof(log_chunk))==1 && publishes==1);
    assert(!memcmp(device_dma+0x1000,log_chunk,sizeof(log_chunk)));
    hardware_complete(0);usb_tx_poll();assert(usb.tx_packets==1 && !usb.tx_busy);
    log_chunk[0]^=0xff;
    assert(usb_tx_queue(log_chunk,sizeof(log_chunk))==1 && publishes==2);
    assert(!memcmp(device_dma+0x1000+TX_BUF_SIZE,log_chunk,sizeof(log_chunk)));
    hardware_complete(1);usb_tx_poll();assert(usb.tx_packets==2 && !usb.tx_busy);

    /* Stale done IRQ and HWO-clear alone cannot release a live transfer. */
    reset_model();assert(!usb_tx_start());
    mac[U3D_TXQCSR(USB_EP_BULK_IN_NUM)/4]=0;
    assert(usb_tx_queue(seven,7)==1 && publishes==1);
    assert(usb.tx_busy && usb.tx_index==0 && usb.tx_enq==1);
    assert(usb_gpd_at(1)->dw0_info==0);
    struct qmu_gpd *hw=(void *)device_dma;
    assert(hw->next_gpd==(uint32_t)(usb.gpd_pa+GPD_STRIDE));
    assert((hw->dw0_info&(GPD_HWO|GPD_IOC))==(GPD_HWO|GPD_IOC));
    assert(!memcmp(device_dma+0x1000,seven,7));
    mac[U3D_QISAR0/4]=QMU_TX_DONE_INT(USB_EP_BULK_IN_NUM);
    usb_tx_poll();assert(usb.tx_busy && !usb.tx_packets);
    hw->dw0_info&=~GPD_HWO;usb_tx_poll();assert(usb.tx_busy && !usb.tx_packets);
    hw->dw0_info|=GPD_HWO;
    mac[U3D_TXQCPR(USB_EP_BULK_IN_NUM)/4]=(uint32_t)(usb.gpd_pa+GPD_STRIDE);
    usb_tx_poll();assert(usb.tx_busy && !usb.tx_packets);
    hardware_complete(0);usb_tx_poll();
    assert(!usb.tx_busy && usb.tx_packets==1 && invalidates==4);
    assert(usb_tx_queue(seven,7)==1 && usb.tx_index==1 && publishes==2);
    hardware_complete(1);usb_tx_poll();assert(usb.tx_packets==2);

    /* Terminate a full-packet log chunk using the format's own ZLP flag. */
    for(unsigned gen2=0;gen2<2;gen2++) {
        reset_model();usb.gen2cp=gen2;assert(!usb_tx_start());
        assert(usb_tx_queue(buffer,64)==1);
        hw=(void *)device_dma;
        if(gen2)assert((hw->dw0_info&GPD_ZLP) && hw->dw3_info==64);
        else assert(!(hw->dw0_info&GPD_ZLP) && hw->dw3_info==(64|GPD_OLD_ZLP));
    }
    uint8_t hs_packet[512]={0};
    reset_model();usb.gen2cp=1;mac[U3D_DEVICE_CONF/4]=USB_LINK_HIGH_SPEED;
    assert(!usb_tx_start() && usb_tx_queue(hs_packet,64));
    hw=(void *)device_dma;assert(!(hw->dw0_info&GPD_ZLP) && hw->dw3_info==64);
    hardware_complete(0);usb_tx_poll();
    assert(usb_tx_queue(hs_packet,sizeof(hs_packet)));
    hw=(void *)(device_dma+GPD_STRIDE);
    assert((hw->dw0_info&GPD_ZLP) && hw->dw3_info==512);

    /* CDC's shared staging area stays immutable until QMU retires the GPD.
     * A full 8 KiB reaches DMA on both CDC layouts, including after wrap. */
    uint8_t file_chunk[CDC_TX_BUF_SIZE];
    memset(file_chunk,0x5a,sizeof(file_chunk));
    for(unsigned composite=0;composite<2;composite++) {
        reset_model();usb.gen2cp=1;usb_apple_mode=usb_composite_mode=composite;
        mac[U3D_DEVICE_CONF/4]=USB_LINK_HIGH_SPEED;
        assert(!(composite ? usb_cdc_tx_start() : usb_tx_start()));
        size_t descriptor_offset=composite ? 0x24000 : 0;
        size_t buffer_offset=composite ? 0x25000 : 0x1000;
        for(unsigned i=0;i<=GPD_COUNT;i++) {
            unsigned index=i%GPD_COUNT;
            file_chunk[0]=(uint8_t)i;
            assert(usb_cdc_console_queue(file_chunk,sizeof(file_chunk)));
            hw=(void *)(device_dma+descriptor_offset+index*GPD_STRIDE);
            assert(hw->dw3_info==sizeof(file_chunk) && (hw->dw0_info&GPD_ZLP));
            assert(hw->buffer==(uint32_t)(usb.dma_pa+buffer_offset));
            assert(!usb_cdc_console_queue(seven,sizeof(seven)));
            assert(!memcmp(device_dma+buffer_offset,file_chunk,sizeof(file_chunk)));
            if(composite)hardware_complete_cdc(index);else hardware_complete(index);
            usb_cdc_console_poll();
            assert(!usb_cdc_console_busy());
        }
    }

    /* Avoid sleeping after a completed descriptor, and never send a pending
     * chunk across a reset or wait forever for an unread host transfer. */
    reset_model();assert(!usb_tx_start());usb.configured=1;
    const uint32_t transfer_generation=shell_console_generation();
    assert(!shell_write(file_chunk,sizeof(file_chunk),transfer_generation));
    hardware_complete(0);
    assert(!shell_write(seven,sizeof(seven),transfer_generation) && !tx_waits);
    assert(!shell_write(seven,sizeof(seven),transfer_generation) && tx_waits==1);
    tx_wait_behavior=TX_STALLS;
    assert(shell_write(seven,sizeof(seven),transfer_generation)==ETIMEDOUT && tx_waits==2);
    tx_wait_behavior=TX_RESETS;
    assert(shell_write(seven,sizeof(seven),transfer_generation)==ENOTCONN && tx_waits==3);
    assert(usb.tx_enq==3 && usb.tx_busy && !usb_control_lock);

    /* Reset blocks queue reuse; a failed hardware STOP leaves it unavailable. */
    reset_model();assert(!usb_tx_start());usb.configured=1;
    stop_stuck=1;assert(usb_tx_stop()==-1);
    assert(!usb.configured && !usb.tx_ready && starts==1);
    assert(!usb_tx_queue(seven,7));
    stop_stuck=0;assert(!usb_tx_stop());assert(stops==2);
    reset_model();assert(!usb_tx_start());usb.configured=1;usb.dtr=1;
    usb.ep0_state=EP0_TX;usb.ep0_len=128;usb.line_coding_valid=1;
    mac[U3D_COMMON_USB_INTR/4]=4;
    usb_poll_link();
    assert(!usb.configured && !usb.dtr && !usb.tx_ready && !usb.tx_busy && stops==1);
    assert(usb.ep0_state==EP0_SETUP && !usb.ep0_len && !usb.line_coding_valid);
    assert(usb.config_generation==1);
    puts("Pearl USB real EP0/QMU helper model PASS");
    return 0;
}
'''


class PearlUsbTests(unittest.TestCase):
    def test_ep0_fifo_abort_termination_and_qmu_ownership(self):
        source = DRIVER.read_text()
        defines = '\n'.join(line for line in source.splitlines()
                            if line.startswith('#define '))
        structs = '\n'.join(re.search(r'struct ' + name
                                     + r' \{.*?\n\}[^;]*;', source, re.S).group()
                            for name in ('qmu_gpd', 'usb_softc', 'usb_fifo_layout'))
        descriptors = source[source.index('static const uint8_t usb_device_desc'):
                             source.index('/* GPD/endpoint helpers')]
        descriptors = descriptors.rsplit('/* ------------------------------------------------------------------ */', 1)[0]
        names = (
            'usb_cache_clean', 'usb_gpd_tx_ext', 'usb_gpd_at', 'usb_tx_current', 'usb_gpd_init_ring',
            'usb_tx_resume', 'usb_tx_stop', 'usb_tx_start',
            'usb_cdc_gpd_at', 'usb_cdc_tx_current', 'usb_cdc_gpd_init_ring',
            'usb_cdc_tx_resume', 'usb_cdc_tx_stop', 'usb_cdc_tx_start',
            'usb_link_is_high_speed', 'usb_bulk_max_packet', 'usb_rx_stop',
            'usb_stop_data_endpoints', 'usb_ep_config',
            'usb_fifo_layout', 'usb_ep_configure_all', 'usb_ep0_fifo_write',
            'usb_ep0_fifo_read', 'usb_ep0_abort', 'usb_ep0_snapshot',
            'usb_ep0_send', 'usb_ep0_stall',
            'usb_ep0_start_status', 'usb_ep0_status', 'usb_config_descriptor', 'usb_get_descriptor', 'usb_handle_setup',
            'usb_ep0_poll_tx', 'usb_ep0_poll_rx', 'usb_ep0_complete_status', 'usb_ep0_poll', 'usb_tx_poll',
            'usb_tx_queue', 'usb_cdc_tx_poll', 'usb_cdc_tx_queue', 'usb_rx_gpd_at',
            'usb_gpd_checksum', 'usb_rx_arm', 'usb_rx_start', 'usb_cdc_rx_gpd_at',
            'usb_cdc_rx_arm', 'usb_cdc_rx_start', 'shell_rx_put', 'shell_rx_get',
            'usb_cdc_rx_poll', 'usb_rx_poll', 'usb_cdc_console_rx_ready', 'usb_cdc_console_poll',
            'usb_cdc_console_ready', 'usb_cdc_console_busy', 'usb_cdc_console_queue',
            'shell_console_generation', 'shell_write',
            'usb_cdc_console_pump', 'usb_ep0_arm', 'usb_poll_link', 'usb_poll_events',
            'usb_interrupt_enable', 'usb_phy_hs_slew_cal', 'usb_hw_start', 'usb_map_registers',
        )
        irq = (ROOT / 'application/xnu/kernel_irq.c').read_text()
        start = irq.index('int yukino_gic_mask_spi(unsigned irq)\n{')
        mask = irq[start:irq.index('\n}', start) + 2]
        code = '\n'.join((PROLOGUE, defines, structs, MODEL, mask, descriptors,
                          *(function(source, name) for name in names), TESTS))
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)
            (path / 'usb.c').write_text(code)
            subprocess.run([
                os.environ.get('HOST_CC', 'cc'), '-std=c11', '-O2', '-g',
                '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                '-Wno-unused-variable', '-fsanitize=address,undefined',
                '-I'+str(ROOT/'application/include'),
                str(path / 'usb.c'), '-o', str(path / 'usb')], check=True)
            result = subprocess.run([str(path / 'usb')], timeout=20,
                                    capture_output=True, text=True,
                                    env={**os.environ, 'UBSAN_OPTIONS': 'halt_on_error=1'})
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn('Pearl USB real EP0/QMU helper model PASS', result.stdout)


if __name__ == '__main__':
    unittest.main()
