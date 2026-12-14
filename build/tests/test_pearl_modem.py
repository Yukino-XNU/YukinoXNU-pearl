#!/usr/bin/env python3
"""Host ASan/UBSan tests for Pearl MT6895 modem FDT discovery & CCCI/DPMAIF protocol core."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
LIVE_DTB = ROOT / "out/pearl/android-display-reference/20261122-134415/live-dtb.dtb"

HARNESS = r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lk/fdt.h>
#include <lk/memory_map.h>
#include <lk/pearl_modem.h>
#include <lk/pearl_modem_proto.h>

int lk_device_memory_discover(const struct lk_fdt *tree,
                              const struct lk_memory_range *extra, lk_u32 extra_count,
                              struct lk_memory_map *map);

static void write_tag(unsigned char *buf, lk_u32 *hdr_off, lk_u32 *data_off,
                      const char *name, const void *data, lk_u32 dsz, int is_last)
{
    lk_u32 ho = *hdr_off;
    lk_u32 doff = (*data_off + 7U) & ~7U;
    memset(buf + ho, 0, 76U);
    strncpy((char *)(buf + ho), name, 63U);
    pmd_wr32(buf + ho + 64U, doff);
    pmd_wr32(buf + ho + 68U, dsz);
    pmd_wr32(buf + ho + 72U, is_last ? 0U : (ho + 76U));
    memcpy(buf + doff, data, dsz);
    *hdr_off = ho + 76U;
    *data_off = doff + dsz;
}

static void test_live_dtb(const char *dtb_path)
{
    FILE *f = fopen(dtb_path, "rb");
    if (!f) { printf("SKIP live-dtb (absent)\n"); return; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *raw = (unsigned char *)malloc((size_t)sz);
    assert(raw && fread(raw, 1, (size_t)sz, f) == (size_t)sz);
    fclose(f);

    struct lk_fdt tree;
    assert(lk_fdt_open(raw, (lk_u64)sz, &tree) == 0);

    struct lk_memory_map map;
    assert(lk_device_memory_discover(&tree, NULL, 0, &map) == 0);

    struct pearl_modem_config cfg;
    assert(pearl_modem_config_read(&tree, &cfg) == 0);
    assert(pearl_modem_config_owned(&map, &cfg) == 0);

    assert(cfg.tag.base == 0xbf6f0000ULL && cfg.tag.size == 0x10000ULL);
    assert(cfg.nc_smem.base == 0x8e000000ULL && cfg.nc_smem.size == 0x120000ULL);
    assert(cfg.c_smem.base == 0x8a000000ULL && cfg.c_smem.size == 0x2360000ULL);
    assert(cfg.md_mem_count == 4U);
    assert(cfg.md_mem[0].base == 0xd0000000ULL);
    assert(cfg.ccif_ap_base == 0x10209000ULL && cfg.ccif_md_base == 0x1020a000ULL);
    assert(cfg.ccif_sram_size == 0x200U);
    assert(cfg.dpmaif_ao_base == 0x10014000ULL && cfg.dpmaif_pd_base == 0x1022d000ULL);
    assert(cfg.dpmaif_ver == 3U && cfg.dpmaif_cap == 4U);
    assert(cfg.power_flow_config == 4U);
    assert(cfg.md_generation == 0x189aU);
    assert(cfg.md_enabled == 1U);
    assert(cfg.modem_info_bytes >= 32U);
    free(raw);
    printf("PASS live-dtb\n");
}

static void test_fs_compact(void)
{
    unsigned char descriptor[40] = {0};
    pmd_wr32(descriptor + 16U, 0x12345678U);
    pmd_wr32(descriptor + 20U, 160U);
    pmd_wr32(descriptor + 32U, 7001U);
    struct pmd_lv request = {sizeof(descriptor), descriptor};
    lk_u32 address, offset, want;
    assert(!pmd_fs_compact_read(&request, &address, &offset, &want));
    assert(address == 0x12345678U && offset == 160U && want == 7001U);
    request.len--;
    assert(pmd_fs_compact_read(&request, &address, &offset, &want));

    unsigned char data[7001], reply[sizeof(data) + 64], packet[PMD_FS_PKT_MAX - 16U];
    memset(data, 0x5a, sizeof(data));
    lk_u32 used, blocks, data0;
    struct pmd_lv lv[PMD_LV_MAX];
    pmd_wr32(reply, 4U);
    assert(!pmd_fs_compact_reply(reply + 4U, sizeof(reply) - 4U, &used,
                                 PMD_FS_CMPT_READ, 0U, 0U, address, data, sizeof(data)));
    assert(!pmd_lv_parse(reply, used + 4U, &blocks, lv) && blocks == 4U);
    assert(lv[0].len == 8U && pmd_rd32(lv[0].data) == 0x1dU && !pmd_rd32(lv[0].data + 4U));
    assert(lv[1].len == 4U && pmd_rd32(lv[1].data) == address);
    assert(lv[2].len == 4U && pmd_rd32(lv[2].data) == sizeof(data));
    assert(lv[3].len == sizeof(data) && !memcmp(lv[3].data, data, sizeof(data)));

    offset = 0;
    for (unsigned i = 0; i < 3U; ++i) {
        lk_u32 start = offset;
        lk_u32 len = pmd_fs_reply_fragment(PMD_FS_CMPT_READ, 4U, reply + 4U, used,
                                           &offset, &data0, packet);
        lk_u32 header = i ? 4U : 8U;
        assert(pmd_rd32(packet) == 0xffff1022U);
        if (!i) assert(pmd_rd32(packet + 4U) == 4U);
        assert(data0 == (i < 2U ? PMD_FS_MORE : 0U));
        assert(len == (i < 2U ? sizeof(packet) : header + used - start));
        assert(!memcmp(packet + header, reply + 4U + start, len - header));
    }
    assert(offset == used);

    pmd_wr32(reply, 3U);
    assert(!pmd_fs_compact_reply(reply + 4U, sizeof(reply) - 4U, &used,
                                 PMD_FS_CMPT_WRITE, 0x0fU, 0U, 0U, NULL, 44U));
    assert(!pmd_lv_parse(reply, used + 4U, &blocks, lv) && blocks == 3U);
    assert(lv[0].len == 8U && pmd_rd32(lv[0].data) == 0x0fU && !pmd_rd32(lv[0].data + 4U));
    assert(lv[1].len == 4U && pmd_rd32(lv[1].data) == 2U);
    assert(lv[2].len == 4U && pmd_rd32(lv[2].data) == 44U);
    offset = 0;
    assert(pmd_fs_reply_fragment(PMD_FS_CMPT_WRITE, 3U, reply + 4U, used,
                                 &offset, &data0, packet) == used + 8U);
    assert(pmd_rd32(packet) == 0xffff1024U && pmd_rd32(packet + 4U) == 3U);
    assert(!data0 && offset == used);

    static const unsigned char path[] = {'Z',0,':',0,'\\',0,'F',0,0,0};
    unsigned char write_descriptor[44] = {0};
    pmd_wr32(write_descriptor, 0x0fU);
    pmd_wr32(write_descriptor + 4U, 0x61U);
    pmd_wr32(write_descriptor + 16U, 160U);
    pmd_wr32(write_descriptor + 24U, 0x40010000U);
    pmd_wr32(write_descriptor + 28U, sizeof(data));
    used = 4U;
    assert(!pmd_lv_append(reply, sizeof(reply), &used, path, sizeof(path)));
    assert(!pmd_lv_append(reply, sizeof(reply), &used, write_descriptor, sizeof(write_descriptor)));
    lk_u32 data_len_word = used;
    assert(!pmd_lv_append(reply, sizeof(reply), &used, data, 100U));
    struct pmd_fs_write_head head;
    assert(!pmd_fs_parse_write_head(reply, used, 0, &head));
    assert(head.total == 100U && head.data.len == 100U);
    assert(!pmd_fs_parse_write_head(reply, used, 1, &head));
    assert(head.total == sizeof(data) && head.data.len == 100U);
    assert(head.steps == 0x0fU && head.state == 0x61U && head.offset == 160U);
    assert(head.source == 0x40010000U);
    assert(head.path.len == sizeof(path) && !memcmp(head.path.data, path, sizeof(path)));
    assert(!memcmp(head.data.data, data, head.data.len));

    /* Some heads declare total bytes in the last length word and carry only the first chunk. */
    pmd_wr32(reply + data_len_word, sizeof(data));
    assert(pmd_fs_parse_write_head(reply, used, 0, &head));
    assert(!pmd_fs_parse_write_head(reply, used, 1, &head));
    assert(head.total == sizeof(data) && head.data.len == 100U);
    assert(pmd_fs_parse_write_head(reply, data_len_word + 3U, 1, &head));
}

static void test_proto_and_rings(void)
{
    test_fs_compact();
    /* Expected values from Pearl live.dts and the vendor port_rpc ABI. Both
     * slots use LEVEL_LOW, a 10000 us debounce and sockettype=0. The MD sees
     * milliseconds and separate polarity/sensitivity queries. */
    const lk_u32 eint[2][7] = {{0,10,0,0,0,0,1}, {1,10,0,0,0,0,2}};
    lk_u32 eint_value = 99U;
    for (unsigned sim = 0; sim < 2U; ++sim) {
        for (unsigned query = 0; query < 7U; ++query) {
            assert(!pmd_sim_eint_attr(sim, query, &eint_value));
            assert(eint_value == eint[sim][query]);
        }
    }
    assert(pmd_sim_eint_attr(0, 7, &eint_value) == -12);
    assert(pmd_sim_eint_attr(2, 0, &eint_value) == -11);
    assert(pmd_sim_eint_attr(0, 0, NULL) == -13);
    struct pearl_modem_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.tag = (struct pearl_modem_range){ 0xbf6f0000ULL, 0x10000ULL };
    cfg.nc_smem = (struct pearl_modem_range){ 0x8e000000ULL, 0x120000ULL };
    cfg.c_smem  = (struct pearl_modem_range){ 0x8a000000ULL, 0x2360000ULL };
    cfg.md_mem[0] = (struct pearl_modem_range){ 0xd0000000ULL, 0x2640000ULL };
    cfg.md_mem_count = 1U;

    unsigned char tags[4096];
    memset(tags, 0, sizeof(tags));
    lk_u32 ho = 0, doff = 1024U;
    lk_u32 cache_off = 0x08000000U;
    unsigned char cinfo[24];
    memset(cinfo, 0, sizeof(cinfo));
    pmd_wr32(cinfo + 0, 0x8a000000U);
    pmd_wr32(cinfo + 12, 0x02360000U);
    pmd_wr32(cinfo + 16, 2U); /* 2 cache items */
    unsigned char clay[48];
    memset(clay, 0, sizeof(clay));
    /* Item 0: SMEM_USER_MD_NVRAM_CACHE (32) at +0x180000, size 0x180000 */
    pmd_wr32(clay + 8,  0x00180000U);
    pmd_wr32(clay + 12, 0x00180000U);
    pmd_wr32(clay + 16, PMD_SMEM_MD_NVRAM_CACHE);
    /* Item 1: SMEM_USER_CCB_DHL (1) at +0x300000, size 0x2000000 */
    pmd_wr32(clay + 24 + 8,  0x00300000U);
    pmd_wr32(clay + 24 + 12, 0x02000000U);
    pmd_wr32(clay + 24 + 16, PMD_SMEM_CCB_DHL);

    write_tag(tags, &ho, &doff, "md1_smem_cahce_offset", &cache_off, 4U, 0);
    write_tag(tags, &ho, &doff, "md1_bank4_cache_info", cinfo, sizeof(cinfo), 0);
    write_tag(tags, &ho, &doff, "md1_bank4_cache_layout", clay, sizeof(clay), 1);

    struct pmd_mem_plan plan;
    assert(pmd_build_mem_plan(&cfg, tags, sizeof(tags), &plan) == 0);
    assert(plan.tag_count == 3U);
    assert(plan.nc_md_base == 0x40000000U);
    assert(plan.c_md_base  == 0x48000000U);
    assert(plan.reg[PMD_SMEM_MD_NVRAM_CACHE].ap_phy == 0x8a180000ULL);
    assert(plan.reg[PMD_SMEM_MD_NVRAM_CACHE].size   == 0x00180000U);
    assert(plan.reg[PMD_SMEM_CCB_DHL].size == 2U * 1024U * 1024U);
    assert(plan.reg[PMD_SMEM_RAW_DHL].size == 0x02000000U - 2U * 1024U * 1024U);

    /* CCB control page */
    unsigned char ccb[PMD_CCB_CTRL_BYTES];
    pmd_init_ccb_ctrl_page(ccb, sizeof(ccb));
    for (unsigned i = 0; i < PMD_CCB_CONFIG_COUNT; ++i) {
        assert(pmd_rd32(ccb + i * 64U + 0x00U) == PMD_CCB_GUARD_MAGIC);
        assert(pmd_rd32(ccb + i * 64U + 0x1CU) == PMD_CCB_GUARD_MAGIC);
        assert(pmd_rd32(ccb + i * 64U + 0x20U) == PMD_CCB_GUARD_MAGIC);
        assert(pmd_rd32(ccb + i * 64U + 0x3CU) == PMD_CCB_GUARD_MAGIC);
    }
    assert(pmd_rd32(ccb + 0x14U) == 1024U && pmd_rd32(ccb + 0x18U) == 32768U);

    /* Gen98 CCIF rings + wraparound TX/RX test */
    unsigned char *nc = (unsigned char *)calloc(1, cfg.nc_smem.size);
    assert(nc != NULL);
    struct pmd_ring_desc qn[PMD_CCIF_Q_NUM], qe[PMD_CCIF_Q_NUM];
    assert(pmd_init_ccif_rings(nc, (lk_u32)cfg.nc_smem.size, &plan, qn, qe) == 0);
    assert(qn[5].rx_len == 20U * 1024U && qn[5].tx_len == 20U * 1024U);

    /* Point a synthetic RX ring at qn[5]'s TX buffer to exercise wraparound read/write */
    struct pmd_ring_desc loopback_rx = {
        .ctl_off = qn[5].ctl_off,
        .rx_len  = qn[5].tx_len,
        .tx_len  = 0
    };
    /* Write 50 packets of 1000B each across the 20 KiB ring (forces >2 full wraps) */
    for (unsigned i = 0; i < 50U; ++i) {
        unsigned char pl[1000];
        memset(pl, (int)(i + 1U), sizeof(pl));
        struct pmd_ccci_hdr h = { 0, 16U + sizeof(pl), PMD_CH_UART2_TX | (i << 16) | (1U << 31), i };
        assert(pmd_ring_write(nc, &qn[5], &h, pl, sizeof(pl)) == 0);
        /* Mirror TX control pointers into RX half of a separate scratch ring */
        unsigned char rx_pkt[1200];
        lk_u32 got = 0;
        /* Swap ctl_off pointers so pmd_ring_read reads TX buffer directly */
        struct pmd_ring_desc tx_as_rx = {
            .ctl_off = qn[5].ctl_off + 12U,
            .rx_len  = qn[5].tx_len,
            .tx_len  = 0
        };
        /* Note: tx buffer starts at qn[5].ctl_off + 24 + qn[5].rx_len, so test
         * standard RX directly by copying written bytes into rx half at same offsets. */
        lk_u32 tx_rd = pmd_rd32(nc + qn[5].ctl_off + 12U);
        lk_u32 tx_wr = pmd_rd32(nc + qn[5].ctl_off + 16U);
        memcpy(nc + qn[5].ctl_off + 24U,
               nc + qn[5].ctl_off + 24U + qn[5].rx_len, qn[5].tx_len);
        pmd_wr32(nc + qn[5].ctl_off + 0U, tx_rd);
        pmd_wr32(nc + qn[5].ctl_off + 4U, tx_wr);
        assert(pmd_ring_read(nc, &loopback_rx, rx_pkt, sizeof(rx_pkt), &got) == 1);
        assert(got == 16U + sizeof(pl));
        assert(pmd_rd32(rx_pkt + 12U) == i);
        assert(rx_pkt[16] == (unsigned char)(i + 1U) && rx_pkt[1015] == (unsigned char)(i + 1U));
        /* Advance tx_rd to match consumed packet */
        pmd_wr32(nc + qn[5].ctl_off + 12U, pmd_rd32(nc + qn[5].ctl_off + 0U));
        (void)tx_as_rx;
    }
    free(nc);

    /* Runtime data + ap_query_md_feature_v2_1 */
    unsigned char md_ft[64];
    memset(md_ft, 0, sizeof(md_ft));
    md_ft[0] = 2; md_ft[1] = 2; md_ft[2] = 2; md_ft[9] = 2; md_ft[10] = 2;
    md_ft[12] = 2; md_ft[15] = 2; md_ft[27] = 2; md_ft[36] = 2; md_ft[38] = 3; md_ft[45] = 2;
    unsigned char rt_buf[0x800], ap_q[156];
    lk_u32 rt_used = 0;
    assert(pmd_build_runtime_data(&plan, md_ft, 0x12345678U, 1796730000ULL,
                                  rt_buf, sizeof(rt_buf), &rt_used, ap_q) == 0);
    assert(rt_used > 200U && rt_used < 0x800U);
    assert(pmd_rd32(ap_q + 0x00U) == PMD_AP_QUERY_MAGIC);
    assert(pmd_rd32(ap_q + 0x44U) == 2U); /* MULTI_MD_MPU */
    assert(pmd_rd32(ap_q + 0x98U) == PMD_AP_QUERY_MAGIC);

    /* FS path decode & drive map + traversal rejection */
    const unsigned char u16[] = { 'Z',0, ':',0, '\\',0, 'N',0, 'V',0, 0,0 };
    char asc[64], rel[64];
    assert(pmd_fs_decode_path(u16, sizeof(u16), asc, sizeof(asc)) == 5);
    assert(strcmp(asc, "Z:\\NV") == 0);
    assert(pmd_fs_map_drive(asc, rel, sizeof(rel)) == 2);
    assert(strcmp(rel, "/md/NV") == 0);
    assert(pmd_fs_map_drive("Z:\\NVRAM\\NVD_DATA\\", rel, sizeof(rel)) == 2);
    assert(strcmp(rel, "/md/NVRAM/NVD_DATA") == 0);
    assert(pmd_fs_map_drive("Z:\\", rel, sizeof(rel)) == 2);
    assert(strcmp(rel, "/md") == 0);
    assert(pmd_fs_map_drive("Z:\\..\\etc", rel, sizeof(rel)) == -1);

    /* DPMAIF bank remap */
    lk_u32 remap[8];
    pmd_dpmaif_remap_words(0xd0000000ULL, remap);
    assert((remap[0] & ((1U << 20) | (1U << 10) | 1U)) == ((1U << 20) | (1U << 10) | 1U));
    assert((remap[5] & ((1U << 20) | (1U << 10) | 1U)) == 1U);
    assert((remap[6] & ((1U << 20) | (1U << 10) | 1U)) == 0U);
    printf("PASS proto-and-rings\n");
}

int main(int argc, char **argv)
{
    if (argc > 1) test_live_dtb(argv[1]);
    test_proto_and_rings();
    return 0;
}
'''


class PearlModemTests(unittest.TestCase):
    def test_fdt_and_protocol_core(self):
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "modem_test.c"
            exe = Path(tmp) / "modem_test"
            src.write_text(HARNESS)
            cmd = [
                "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-g",
                "-fsanitize=address,undefined",
                f"-I{ROOT / 'application/include'}",
                str(src),
                str(ROOT / "application/fdt/fdt.c"),
                str(ROOT / "application/memory/ranges.c"),
                str(ROOT / "devices/mediatek/xiaomi-pearl/memory_map.c"),
                str(ROOT / "devices/mediatek/xiaomi-pearl/modem_protocol.c"),
                str(ROOT / "application/modem/pearl_modem_proto.c"),
                "-o", str(exe),
            ]
            subprocess.run(cmd, check=True)
            args = [str(exe)]
            if LIVE_DTB.is_file():
                args.append(str(LIVE_DTB))
            out = subprocess.run(args, check=True, capture_output=True, text=True).stdout
            self.assertIn("PASS proto-and-rings", out)
            if LIVE_DTB.is_file():
                self.assertIn("PASS live-dtb", out)


if __name__ == "__main__":
    unittest.main()
