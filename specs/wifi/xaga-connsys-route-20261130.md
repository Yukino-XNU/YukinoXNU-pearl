# xaga CONNSYS route for Pearl WiFi (2026-11-30)

Reference: `lizi600jin/hakios-xaga` `b730de2` (WiFi join / scan) and
`tree/mtk/mt6895/drivers/net/hakios.mt6895_connsys.c`.

## What is directly reusable

- CONNSYS power, POS Part 3, MT6637 A-die probe and full init.
- WFSYS power-on, WFDMA ring layout (TX0/TX15/TX16 + RX0..RX3), firmware
  download, PHY TLV, `FW_FINISH`/sync poll.
- Post-start order: CAP_V2 → BASIC_CONFIG → DOMAIN_INFO → BSS_ACTIVATE → SCAN.
- Scan parser and BSS cache.

## What the public repo does not contain

`connsys.c` calls `hakios_net_attach()`, `hakios_sta_attach()`, `lx_wpa_*` and
uses `sys/hakios.net.h`, `sys/hakios.sta.h`, `sys/hakios.wpa.h`. None of those
headers or their implementations are in the public tree. They are the Apple
IO80211 attach/station layer, not the MediaTek hardware layer.

Pearl already has that layer:

- `application/wifi/kernel_network.cpp` — IO80211 interface/BPF/event attach
- `application/wifi/kernel_stack.cpp` — Apple80211 request queue
- `application/wifi/scan.c`, `station_wire.c`, `ios.c` — scan/join wire format
- `application/include/lk/xnu_wifi.h` — the C ABI

Therefore the reset is: keep Pearl's IO80211 frontend, replace the hardware
owner behind it with xaga's CONNSYS sequence. Do not delete the frontend.

## Concrete differences already found

1. **TX0 ring missing.** xaga programs TX0 (AP DATA0), TX15 (CMD/MGMT) and TX16
   (FWDL). Pearl only had TX15. A TX0 ring plus 64×2 KiB buffers was added to
   `application/wifi/pearl_wfdma.c`; the live layout now ends at `0x238000`.
2. **A-die full init missing.** Pearl enables VRFIO18/VCN13/VCN33_2 and the WiFi
   XO_BUF, but not xaga's PART1/PART2, WT_SLP sleep-mode-1, AFE SW patch,
   WBG RC/TX calibration and subsys PLL 26M. This is the next hardware port.
3. **Firmware download differs.** xaga writes the RAM regions directly to EMI
   or through the AP2WF remap and sends `DYN_MEM_MAP_FW_FINISH (0x41)`; Pearl's
   `pearl_wfdma.c` does the same for the live path, but its PHY TLV is built from
   Pearl NVRAM rather than xaga's 444-byte NVRAM+FEM+LAA blob. Keep Pearl's
   factory NVRAM; do not copy xaga's calibration.

## Phased plan

1. Verify the TX0 image on hardware. If scan still stops at `0x00900fea`, add
   the A-die full init (xaga `connsys_bt_adie_and_pmic_prep`, shared parts only:
   PART1/2, WT_SLP, AFE, PLL 26M; skip the BT XO_BUF/VCN33_1 tail).
2. Replace Pearl's `xnu_wifi_power.c` / `xnu_wifi_live.c` hardware bodies with
   the xaga sequence, keeping the `yukino_wifi_runtime_*` ABI.
3. Build the `hakios.net/sta/wpa` compatibility layer on top of
   `application/wifi` only where the xaga driver needs it.
4. Bluetooth follows the same CONNSYS lifetime, see
   `specs/bluetooth/xaga-bgf-route-20261130.md`.
