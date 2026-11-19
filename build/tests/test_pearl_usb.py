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
    return body.replace('__asm__ volatile("dmb sy" ::: "memory");',
                        'host_barrier();')


PROLOGUE = r'''
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
typedef void *vnode_t;
typedef uintptr_t vm_offset_t;
typedef uintptr_t lk_uptr;
struct lk_memory_range { uint64_t base, size; };
#define VM_WIMG_IO 0x7U
#define VM_WIMG_POSTED 0x27U
#define bzero(p,n) memset(p,0,n)
'''

MODEL = r'''
static struct usb_softc usb;
static uint32_t mac[0x3000/4];
static uint32_t ippc[0x200/4];
static _Alignas(64) uint8_t cpu_dma[DMA_SIZE], device_dma[DMA_SIZE];
static uint8_t input[512], output[1024];
static unsigned input_len,input_pos,output_len;
static unsigned raw_reads,raw_writes,tail16,tail8,reg_reads,reg_writes;
static unsigned starts,resumes,stops,tx_pkts,dataends,invalidates;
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
    if(off==U3D_EPISR || off==U3D_QISAR0 || off==U3D_TQERRIR0) {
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
static void reset_model(void) {
    memset(&usb,0,sizeof(usb));memset(mac,0,sizeof(mac));
    memset(ippc,0,sizeof(ippc));memset(cpu_dma,0,sizeof(cpu_dma));
    memset(device_dma,0,sizeof(device_dma));
    usb.mac=mac;usb.ippc=ippc;usb.dma=cpu_dma;usb.dma_pa=0x54548000;
    usb.phy=(void *)phy_page;
    usb.gpd=(void *)cpu_dma;usb.gpd_pa=usb.dma_pa;
    usb.txbuf=cpu_dma+0x1000;usb.txbuf_pa=usb.dma_pa+0x1000;
    mac[U3D_EPIER/4]=EP0ISR|SETUPENDISR;
    ippc[IPPC_PW_STS1/4]=IPPC_STS1_USB_CLOCKS;
    ippc[IPPC_PW_STS2/4]=IPPC_STS2_USB2_MAC;
    input_len=input_pos=output_len=0;
    raw_reads=raw_writes=tail16=tail8=reg_reads=reg_writes=0;
    starts=resumes=stops=tx_pkts=dataends=invalidates=0;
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
'''

TESTS = r'''
int main(void) {
    const uint8_t setup[]={0,5,7,0,0,0,0,0};
    const uint8_t descriptor[]={0x80,6,0,1,0,0,18,0};
    const uint8_t linecoding[]={0x21,0x20,0,0,0,0,7,0};
    const uint8_t seven[]={1,2,3,4,5,6,7};
    uint8_t buffer[128];for(unsigned i=0;i<sizeof(buffer);i++)buffer[i]=(uint8_t)i;
    assert(sizeof(struct qmu_gpd)==GPD_SIZE);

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
    reset_model();assert(!usb_tx_start());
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
            'usb_tx_resume', 'usb_tx_stop', 'usb_tx_start', 'usb_ep_config',
            'usb_fifo_layout', 'usb_ep_configure_all', 'usb_ep0_fifo_write',
            'usb_ep0_fifo_read', 'usb_ep0_abort', 'usb_ep0_snapshot',
            'usb_ep0_send', 'usb_ep0_stall',
            'usb_ep0_start_status', 'usb_ep0_status', 'usb_get_descriptor', 'usb_handle_setup',
            'usb_ep0_poll_tx', 'usb_ep0_poll_rx', 'usb_ep0_complete_status', 'usb_ep0_poll', 'usb_tx_poll',
            'usb_tx_queue', 'usb_ep0_arm', 'usb_poll_link', 'usb_poll_events',
            'usb_interrupt_enable', 'usb_hw_start', 'usb_map_registers',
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
                str(path / 'usb.c'), '-o', str(path / 'usb')], check=True)
            result = subprocess.run([str(path / 'usb')], timeout=20,
                                    capture_output=True, text=True,
                                    env={**os.environ, 'UBSAN_OPTIONS': 'halt_on_error=1'})
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn('Pearl USB real EP0/QMU helper model PASS', result.stdout)


if __name__ == '__main__':
    unittest.main()
