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

## Mainline reference (pearl, 7.2-mt6895-xiaomi-pearl)

The same device's mainline port carries the vendor conninfra tree, so the BGF
sequence can be read from source instead of inferred:

- `drivers/misc/mediatek/connectivity/conninfra/platform/consys_hw.c`
  POS part 3: `d_die_cfg` -> `spi_master_cfg` -> `a_die_cfg` -> `afe_patch` ->
  `wbg_cal` -> `pll` -> `low_power_setting`.
- `platform/mt6895/mt6895_pos_gen.c`
  - `connsys_wt_slp_top_ctrl_adie6637_mt6895_gen()`: 11 WT_SLP writes at
    `0x070..0x098` (`WB_*_ADDR`), required before `a_die_cfg`. Offsets from
    `include/CODA/conn_wt_slp_ctl_reg.h`.
  - BGF clock/OSC block: `CONN_CFG_ON` `RC_CTL_0/1` + `OSC_CTL_0/1` (clears
    legacy osc output, unmasks `conn_srcclkena_ack`, sets `conn_emi_bt_only_rc_en`).
  - `CONN_RGU_ON` `BGFYS_ON_TOP_PWR_CTL` = `0x42540000 / 0xFFFF0040`,
    `WFSYS_ON_TOP_PWR_CTL` = `0x57460000 / 0xFFFF0040`.
- `platform/mt6895/mt6895_pos.c`: `connsys_a_die_cfg_mt6895()` order,
  `connsys_spi_master_cfg_mt6895()` wrapper.
- `drivers/misc/mediatek/connectivity/bt/mt66xx/`: vendor BT driver (btmtk /
  BTIF / WMT), the Linux counterpart of xaga's `hakios.mt6895_bt.c`.

Local copies: `references/conninfra-mt6895/` (pos, pos_gen, WT_SLP header).

## BGF power-on, step by step (xaga `connsys_bgfsys_power_on`)

1. `HOST_CSR 0x1A8 |= 1`; poll `CONN_CFG 0x000 == 0x02050100`;
   poll `CFG_ON 0x210 bit16`.
2. Hold N10 in reset: `RGU 0x124 &= ~1`.
3. `RGU 0x020 = 0x42540080 | (old & ~0xFFFF0000 & ~(1<<7))`;
   poll `HOST_CSR 0xA10` bit18.
4. `CFG_ON 0x208 |= 1`; poll `RGU 0x424` bit24 then bit0.
5. Clear four GALS protections: `CFG_ON 0x450/0x460` bits 4/0,
   poll `0x454/0x464` bits 22/23.
6. Release N10 reset, poll MCU idle `0x1880016C == 0x1d1e`, BGF IP
   `0x18800000 == 0x02060000`, `CONNINFRA_READY` `0x18060C00` bit15.

Phase 1 stops here: BGF alive, MCU idle, no Apple transport yet.


## 2026-12-05 合并控制器诊断

用户要求在下一份 Wi-Fi 测试包中加入蓝牙。当前实现增加 `application/bluetooth/pearl_bt.c` 与 `xnu_bluetooth.c`，由 `btp=1` 在冷 CONN/A-die 初始化完成之后、WFSYS 启动之前调用。Wi-Fi 同时保留已修正的 VCN33_1/VCN33_2 双路供电，不能再把 VCN33_1 称为 BT 专用。

这是一段有界控制器诊断，尚未实现 Apple HCI transport/设置页配对。它先核验当前启动 EMI 所有权和本机双固件 SHA256，借用并校验 4KiB CMDBT、BT XO/OSC，复制 N10 与 BT payload、逐字回读，再验证 BGF IP/CONNINFRA_READY/MCU idle。BTIF 使用 polled PIO、显式 FIFO clear 脉冲、160us wake，匹配真实 WMT FUNC_CTRL ACK、HCI Reset 和 Read Local Version Command Complete，最后尝试短时被动 BLE 扫描，只统计报告数量。

诊断结束必须按原厂次序关断 BGF、校验 GALS 保护和隔离，恢复借用的 CMDBT、XO、OSC、BTIF 和 AP 时钟状态。只有恢复确定后才开始 WFSYS；关断不确定时保留 CONN 并阻止 Wi-Fi 启动。主机模型覆盖19种正常/错误场景，还执行生产外层所有权函数，确认 BT 清理失败确实阻止 WFSYS 和父域关断。

候选 `out/pearl/candidates/pearl-wireless-bt-probe/` 已刷入 Pearl boot_a。boot SHA256 `bd66f5eadfb04984bcd5c09afd3650ec71c1284277acf3e92ff41fbc68bffba4`，34,521,088字节；16项相关测试与17个故障对照通过。双固件取自本机原厂保留目录，外层文件SHA与本文件前述冻结收据一致，仅剥离48字节 EMI 头。生成入口为 `build/prepare-pearl-bluetooth.py`，不生成新的根镜像。

CMDBT常量及事务次序对照 [hakios-xaga 23cee09c7fd6](https://github.com/lizi600jin/hakios-xaga/blob/23cee09c7fd6e93d788f6329bc45bc24c282b78a/tree/mtk/mt6895/drivers/net/hakios.mt6895_connsys.c)。509个显式初始化值加源1024元素数组的零尾部构成4KiB镜像，保留MIT归属与许可文件。BGF关断寄存器对照本机原厂 `bt/mt66xx/include/btif/platform_mt6895.h`。没有移植 xaga 的设备地址或校准数据。

硬件启动、HCI往返和BLE报告仍需本次新启动日志验收；构建成功不能代替这些结果。即使控制器诊断通过，也不能宣称蓝牙设置开关、配对、音频或与Wi-Fi同时运行已经完成。

### 首轮真机与 EMI 映射修正

`bd66f5ea…` 的新 session `18446741875209377863` 已观察到四路供电 `03/03/03/03`、747,016字节双固件复制并逐字回读、BGF IP `02060000`。随后 MCU idle 轮询停在 `0x1880016c`，尚无 WMT/HCI；清理未能确认，按门限保留 CONN 并阻止了后续Wi-Fi启动。不能将此前主机测试通过视为蓝牙已可用。

检查发现蓝牙诊断先于 Wi-Fi ROM bootstrap，而 EMI remap `0x1804b354` 原本到 Wi-Fi 的 `pearl_rom.c` 才设置。新版本在BGF释放复位前，按当前启动已验证的 `0x8e500000` EMI设置并回读低20位`0x8e50`，另配置BT peripheral remap `0x1804b368`低20位`0x1e00`；BGF确认关断后再恢复借用字段。

关断隔离状态改为与本轮启动前的 `HOST+0xa10[19:18]` 比较，避免假设合法的关断状态恒为零。借用寄存器按实际写入的mask恢复和验证，保留非本模块拥有的状态位。补充MCU实际值、PC与清理失败读回值。主机模型加入非零关断隔离基线、EMI映射读回失败，并要求N10运行前存在正确的EMI及BT映射；恢复旧行为的两个对照均被运行时拒绝。

候选 `pearl-wireless-bt-remap`，boot SHA256 `265dae4f77edf81e943121dace70cc8892bcdaaf51eab0f97d915bf9424e140d`，34,521,088字节；kernel SHA256 `3cae5847794e380f3e70c57e5563e2beff77e2d54080179e6dc108f3c8599977`。16项相关测试、19个故障对照通过。回退指定为已实际启动、仍能扫描5GHz的 `pearl-wifi-factory-nvram`（`b173ed8a…`），不使用卡在BGF清理的首轮BT镜像作为回退。

### 2026-12-05 EMI 映射修正版真机验收（Phase 1 通过）

`265dae4f…` 已刷入 Pearl `boot_a` 并进入 XNU，新 session `18446741874774103160`，未见 panic 或 USB 断开：

- 四路供电 `monitor=03/03/03/03`（`RFIO18/VCN13/VCN33_1/VCN33_2`）；
- `BT probe stage 1..9` 全部通过（`result=0 controller_error=0`）：
  - 双固件 `747016` 字节复制并回读通过；
  - `BGF=02060000`，`CONNINFRA_READY=00008000`；
  - `idle=00001d1e`（`pc=009028a6`），补齐 EMI/BT peripheral remap 后 N10 MCU 顺利启动；
  - `WMT=1`，`reset=1`，`version=1`（`HCI_version=13`、`manufacturer=70`、`subversion=9475`）；
  - `BLE_reports=9`，实际收到空中 BLE 广播报告；
  - `restored=1`，BGF 干净关断且借用寄存器恢复确认，顺利放行后续 WFSYS。
- 后续 Wi-Fi 同步恢复 2.4 GHz 与 5 GHz 双频扫描（见 `docs/pearl-wifi-dualband.md`）。

Phase 1 控制器诊断已实机验收完成；Phase 2/3（CONN 共享生命周期、`/dev/bt*`、`bluetoothd` HCI 传输桥接与设置页配对）仍待实现。
