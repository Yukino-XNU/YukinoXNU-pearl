# xaga BGF/Bluetooth route for Pearl (2026-11-30)

Reference: `lizi600jin/hakios-xaga` `a534c17`, `c70065c`, `671a522` and
`tree/mtk/mt6895/drivers/net/hakios.mt6895_bt.c` + `hakios.mt6895_connsys.c`.

## Hardware facts that already match

- Pearl DT `btif@1100c000` is the same three windows as xaga:
  `0x1100c000/0x100`, `0x11300b00/0x80`, `0x11300b80/0x80`.
- Same MT6368 VCN33_1/VCN33_2 and MT6363 VRFIO18/VCN13 supplies.
- BT addresses, MT6637 A-die and BGF owner `0x18060030` are the same family.
- Pearl already reads the factory BD_ADDR from `nvdata:/APCFG/APRDEB/BT_Addr`
  and publishes it on `/chosen`.

## What xaga does, in order

1. Shared A-die full init: PART1/PART2, WT_SLP sleep-mode-1, AFE SW patch, WBG
   RC/TX calibration, subsys PLL 26M, `VCN33_1` 3.30 V, BT XO_BUF `0xB18=7`.
2. Copy two firmware payloads into `0x8E500000 + emi_offset`:
   `soc7_0_ram_mcu_1b_t_1_hdr.bin` (N10 ROM patch) and
   `soc7_0_ram_bt_1b_t_1_hdr.bin` (BT RAM code), stripping the 48-byte outer
   EMI header but keeping BT's internal 48-byte header.
3. `bgfsys_power_on()`: ten steps; milestones are BGF IP version
   `0x02060000`, `CONNINFRA_READY` (`0x18060c00` bit 15), MCU idle
   `0x1880016c == 0x1d1e`.
4. BTIF PIO init (FAKELCR, FIFO clear, TRI_LVL, handshake) and WMT
   `FUNC_CTRL` `01 6f fc 06 01 06 02 00 00 01` → `04 e4 05 02 06 01 00 00`.
5. HCI reset / read version / set BD_ADDR (0xFC1A then fallback 0xFC22).
6. Apple bluetoothd bridge: `/dev/btwake`, `/dev/btreset`, `/dev/btpoweroff`,
   Skywalk `NX_NEXUS_TYPE_KERNEL_PIPE`, kern_control sockets
   `com.apple.uart.bluetooth` and `com.apple.uart.sk.bluetooth`.
7. HCI shims: 0x1002 erroneous-data bit, clear extended advertising
   (0x2035..0x204A), intercept 0x204A locally, LE own-address random→public,
   BCM OGF 0x3F VSC status/echo.

## Blockers in the public repo

- `hakios_bt_sk_start/rx/connected/uuid`, `hakios_bt_uart_tx`, `hakios_net_attach`
  and `nx_kpipe_uart.c` are not in the public tree. The Apple transport half must
  be reconstructed or replaced.
- The current WiFi probe owns CONN exclusively. BT cannot be powered until the
  CONN lifetime is shared (or BT runs first and hands off).
- A2DP needs xaga `671a522`'s `init.c` HAL bind in addition to HCI pairing.

## Phased plan

1. BGF power + dual firmware + BTIF PIO + WMT, with no Apple bridge: verify
   BGF IP, CONNINFRA_READY, MCU idle, HCI version and a BLE scan over serial.
2. Add `/dev/bt*` stubs and a kern_control HCI bridge; make `bluetoothd` see a
   controller.
3. Add the HCI shims and verify pairing/reconnect.
4. A2DP only after the audio HAL bind is in place.

Do not power BGF while the WiFi firmware owns WFDMA/CONN; the shared lifetime is
a prerequisite, not an optimization.
