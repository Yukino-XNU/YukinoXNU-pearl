# Pearl 双频 Wi-Fi 连接测试

2026-12-04，接续 `ses_dd7cb25a4ffezzLdlPPX2r2Zuy`。用户确认目标为同时扫描 2.4 GHz、5 GHz 并能选择连接。当前是单 STA 在两个频段之间切换。

## 本轮修改

保留已验证的 CONN/A-die 供电、NVRAM、国家码和双频扫描路径，将 `xnu_wifi_live.c` 中直接返回失败的连接入口接入共享认证、关联与 WPA2 引擎。新增 `pearl_station.c`，使用 MT6637 的 legacy/CONNAC2X 命令和 24 字节 RXD，分别申请 2.4 GHz 或 5 GHz 信道。管理帧按频段固定到 CCK 1M 或 OFDM 6M，要求真实 CNM grant 与 AP 回包后才推进连接。

SOC7 的配置命令按原厂 fire-and-forget 语义处理。主机 DMA 消费仅推进配置，不伪造成固件 ACK、信道许可或空中认证成功。密钥安装、WPA2 MIC、重放检查和重复 M3 不重装密钥的逻辑复用共享引擎。iOS 当前信道查询返回正确的频段标志，诊断使用 SOC7 AP5/BMC4 WTBL 索引。

TX0 采用 64 个独立固定缓冲区。TX DMA 消费后仍保留以太网载荷，直到 RX3 的匹配 MSDU report 才释放，覆盖原厂 v0–v3 报告布局。队列满返回背压。门铃写入结果不确定时禁止继续复用，直到原有 DMA 停止屏障完成。退出时清除主机密钥；清理失败阻止直接开始下一次关联。

当前扫描配置为 CN 工厂域的 2.4 GHz 1–13，以及 5 GHz 非 DFS 信道 36/40/44/48/149/153/157/161/165。初始连接范围为开放网络和 WPA2-PSK/CCMP。WPA3、企业认证、必须开启 PMF 的网络及长期 GTK 换钥还未验收。

## 来源

- [hakios-xaga 固定版本 23cee09c7fd6](https://github.com/lizi600jin/hakios-xaga/blob/23cee09c7fd6e93d788f6329bc45bc24c282b78a/tree/mtk/mt6895/drivers/net/hakios.mt6895_connsys.c)，参考关联次序、双频管理帧速率、legacy 命令与 TX0 append。原 MIT 许可随附在 `docs/third-party/hakios-xaga-LICENSE`，Copyright (c) 2026 the HakiOS authors。
- 本机保留的原厂 gen4m 源码 `db00f101a04d22028592dc90615d475887cb2d83`，核对 `wsys_cmd_handler_fw.h`、`nic_connac2x_rx.h`、`nic_rx.h`、`hal_pdma.c` 的命令、RXD 与 MSDU report 字段。
- WPA2 测试向量由独立 Python hashlib/hmac 与 cryptography AES key-wrap 生成，覆盖实际 C 引擎的 M2/M4、错误 MIC、重放及密钥生命周期。

## 构建与测试证据

候选只保留一份，目录为 `out/pearl/candidates/pearl-wifi-dualband-station/`。本轮没有重新生成或复制 HFSX 根镜像。

- `lk-boot-v4.img` 为 34,086,912 字节，SHA256 `0a7c409ac627808f9505b07cd3b232d36ef06ae999aee6c21a50b87c446f97dd`。
- kernel SHA256 `f9c18ab4d565ee1d4add8665c5d102a1a001f8046670e2941cf229997a9f43b3`。
- 原 KSU ramdisk 逐字相同，SHA256 `1eab03d1802741038afea48ec986ff9ce784e924339adb55bcda3840ea5fb2b5`。
- bootargs、CONN 电源和 GPU/显示关键源文件与上一份 `pearl-wifi-rcpi-readback` 相同，GPU completion hook 和新增连接入口均为真实强符号。当前源码与生成源码已逐字核对。
- 14 项相关 ASan/UBSan 测试通过，包括实际 native worker 的两频段连接路径、独立 WPA2 向量、RX 边界、TX0 环绕及缓冲区所有权。
- 6 个独立编译的故障对照均在运行时被拒绝，分别恢复仅 2.4 GHz、错误 CNM 频段、错误 5 GHz 管理速率、跳过 MIC、仅配置即宣告连接，以及提前复用 TX0 载荷。

记录在 `host-tests.log`、`negative-controls.json`、`validation.json`。这些属于主机验证，不能代替真机连接和 DHCP。

## 真机验收

已核对 Pearl `BUFEJF5X8TCQ9HZL`、product=pearl、slot=a、unlocked=yes、is-userspace=no、boot_a=64 MiB，刷入上述候选并接受 reboot。详细写入回执见 `flash-test.json`。当前整体硬件验收仍未完成。

1. 在本次新启动中确认扫描完成、GET11 成功读到两频段 BSS，设置页实际可见。
2. 由用户在手机输入密码，分别测试已知的 2.4 GHz 和 5 GHz 网络。
3. 每个频段分别核对 CNM grant、AP auth/assoc、WPA2 状态和真实数据收发。RUN 只代表链路阶段，仍需读取 IP/路由及实际网络通信。
4. 测试断开、2.4→5、5→2.4 切换与重连，确认没有 panic、固件挂起或缓冲区提前复用。

采集限定为本次新启动的 `YukinoXNU:` 实时行；排除 `WIFI t=` 历史回放。`live-wifi.log` 保存相关行，`live-state.json` 保存观察状态，结束时仅保留 512 KiB 原始日志尾部。

回退为 `pearl-wifi-rcpi-readback/lk-boot-v4.img`，SHA256 `8fc3d8ece18820c6afe6ae777f0e7a1e2f2b54e4b355f100741c16184ae9ed56`。它曾在设置页显示一个接入点，连接入口仍为空，不能作为可连接版本。

## 第一轮真机结果与能力位图修正

`0a7c409a…` 真机新 session `18446741874759917835` 连续观察 600 秒，未见 panic 或 USB 断开。实际 GET11 有 17 次成功 copyout，样本信道为 44、149、161；用户确认设置页只显示一个接入点。用户另开近距离 2.4 GHz 热点后仍未完成该频段验收。未尝试以其它人的开放网络代替用户自己的网络做连接验收。

比较 xaga 的 `hakios.apple80211.c` 后发现 GET12 能力结构错误。原实现输出 version=1 再加能力字节；本机 20H392 `Apple80211BindToInterfaceWithIOCTL` 在 `0x1d3ed5c88..0x1d3ed5cb8` 直接把 handle+0x50 作为 ioctl 数据指针，type=12、length=13，没有版本字段。原版把 WPA2 放到错误位置；也把 version 的最低位当成能力位。现在返回原始位图，仅声明已实现的 AES/AES-CCM/WPA2，字节0=0x0c、字节1=0x40。没有额外宣称休眠、WME 或 SGI 能力。

修正版 `pearl-wifi-capabilities/lk-boot-v4.img` 大小 34,086,912 字节，SHA256 `abeee1b628bcf9940395e3aae31ad80d0d61ff1a8a237e9222d546f59381f319`。14 项相关测试通过；增加恢复错误 version 与移动安全位的两个故障对照，总计8个故障对照均被运行时拒绝。证据和冻结反汇编位于该候选的 `ios-capability-abi/`、`host-tests.log`、`negative-controls.json`、`validation.json`。

同时增加每轮扫描的 2g/5g 和 open/protected 帧计数，位置在 iOS 频道、SSID、BSSID 过滤之前，不输出附近网络的标识。此次保留射频、供电和校准代码，先以真实分频统计区分射频缺失与系统过滤。该候选不能据此宣称 2.4 GHz 已修好。回退为第一轮 `0a7c409a…`。

2026-12-05，用户选择稍后再刷。能力位图修正版仍未部署；设备当前为第一轮 `0a7c409a…`。第一轮重复的 LK/payload/Android 中间产物已清理 271,365,312 字节左右，保留原始 boot、回执、冻结源码和日志。下一步核对新候选 SHA 后刷入，基于近距离已知 2.4 GHz 热点核对分频统计与加密列表，再验收两频段连接、IP 和通信。

## 笔记本对照与 RX2 入口修正（2026-12-05）

用户要求直接对照笔记本。通过 `nmcli` 对 wlan0 主动扫描得到14条 BSS，其中8条2.4GHz、6条5GHz。`OnePlus Ace 5`、`Xiaomi Civi 3` 均为信道6、信号100%，后者为 WPA2。完整分频记录位于 `pearl-wifi-capabilities/laptop-access-points.json`，未改变笔记本网络连接。观察到的6条5GHz BSS均为开放网络。因此不能将 Pearl 仍只显示一个网络归因于 WPA2 能力位图；已确认附近存在很强的2.4GHz热点。

能力位图版新 session `18446741874811360220` 在约592秒观察中没有 panic 或串口断开。126轮分频结果共解析1455帧5GHz、0帧2.4GHz。这个计数发生在驱动接收入口之后，不能直接视为 PHY 空口计数。

进一步检查找到两处主机丢帧问题，修正在 `pearl-wifi-rx-dispatch/`：

1. RX2 分派过去只识别 SW_FRAME，普通 `RX_PKT_TYPE_RX_DATA=2` 被当成 WIFI_EVENT。现在在事件解析前接纳两种合法帧类型，并分别记录 normal-data/software-frame 计数；保留现有帧长度与结构验证。
2. 扫描将 cipher-length mismatch 当成硬 RX 错误。按原厂 `nic_rxd_v2_sanity_check` 的非数据管理帧路径，仅对经过完整 Beacon/Probe Response 校验的明文管理帧接纳该状态。FCS、ICV、MIC、长度、分片、受保护/硬件解密、以太网翻译检查仍拒绝无效帧。

新增真实 native poll 回归同时注入 RX2 普通类型与软件类型的 Beacon，贯穿生产入口到 BSS 发布，证明两种类型都可到达缓存。CLM 正例与硬错误、加密、翻译和分片负例独立验证。恢复旧分派和恢复旧 CLM 丢弃的两个故障对照均编译成功、运行失败；相关14项测试和10个故障对照全部通过。

候选 boot 为34,086,912字节，SHA256 `f4fe5cf807f1bcd4ed7f04a662d28c00680da1681d95a4e271fe287d2dcae539`；kernel SHA256 `9e1112725f68726d410266da2b2786b58e065c63c422e6a1ca3af346f223c13c`。bootargs、扫描信道表、固件、NVRAM、RF供电/时钟与GPU均保留前版。新候选尚未部署，2.4GHz和双频连接仍未通过真机验收，等待用户进入 bootloader 后以两个已知热点和新增接收统计检验。

接收入口候选 `f4fe5cf8…` 已于2026-12-05核对设备后刷入 boot_a 并重启，新 XNU session 为 `18446741874777399347`。IO80211 frontend 已绑定，初始观察未见 panic 或USB断开；屏幕处于熄屏，尚无新的扫描结果。当前等待用户唤醒并打开 Wi-Fi 设置，因此两频段接收和连接仍未验收。后续先检查 `live-wifi.log`，不要重复执行已经有写入回执的 flash-only.py。

## 2026-12-05 固件统计与共享供电修正

工厂NVRAM测试版 `b173ed8a…` 已完成22个运行时NVRAM分片的DMA下发。固件 v4 SCAN_DONE 统计在126个样本中始终报告13个2.4GHz信道、9个5GHz信道；2.4GHz BSS/MDRDY均为零，而5GHz累计BSS=1696、MDRDY=7850。分片DMA消费不代表每项参数已经被固件正确应用；当前证据仅说明补下发并未改善此轮2.4GHz缺失。

检查原厂 `conninfra/platform/mt6895/mt6895_pmic.c:345` 发现Wi-Fi legacy模式同时启用VCN33_1和VCN33_2，`consys_pmic_vcn33_1_power_ctl_mt6895_lg`明确说明Wi-Fi或BT启用时均需要VCN33_1。现有实现曾误把VCN33_1作为蓝牙专用而省略。现加入MT6368 slave5的VOSEL=0x1db1（index0x0d/3.30V）、CON0=0x1cc0（EN=1、LP=0）和MON=0x1cc4，使用已有冷CONN所有权快照、窄掩码读回及恢复流程。新增7类该供电的读写/状态故障和预开启/低功耗恢复测试，并有省略该供电或跳过MON判定的独立负对照。

用户随后要求蓝牙也加入，最终仅部署合并候选 `pearl-wireless-bt-probe`，boot SHA256 `bd66f5eadfb04984bcd5c09afd3650ec71c1284277acf3e92ff41fbc68bffba4`，包含共享供电修正、现有wfnv=1和新增btp=1有界蓝牙诊断。单独的 `pearl-wifi-shared-vcn33` 构建通过但未刷入。蓝牙诊断先于WFSYS执行并恢复资源后退出；详见 `specs/bluetooth/xaga-bgf-route-20261130.md`。回退为已实际启动的工厂NVRAM测试版 `b173ed8a…`。

## 2026-12-05 共享供电双频扫描真机验收（`pearl-wireless-bt-remap`）

刷入修复 BGF EMI 映射并保留 `VCN33_1`/`VCN33_2` 共享供电的 `pearl-wireless-bt-remap`（boot SHA256 `265dae4f…`，session `18446741874774103160`）后，蓝牙 Phase 1 诊断全部通过并干净释放资源，WFSYS 顺利拉起：

- 四路供电 `monitor=03/03/03/03`（`RFIO18/VCN13/VCN33_1/VCN33_2`），22 段工厂 NVRAM 全部 DMA 消费（`DMA_rc=0`）；
- 2.4 GHz 接收彻底恢复：连续多轮扫描（`seq=112..123`）实测 `bss2g=19..39`、`mdrdy2g=52..192`，与 5 GHz（`bss5g=11..21`、`mdrdy5g=183..565`）同时收包；
- `Apple80211` GET11 实际向 iOS 返回了 2.4 GHz（如信道 `1/5/6/8/11/13`，RSSI 最强 `-29 dBm`）与 5 GHz（如信道 `44/149/161`）两频段 BSS。

当前 `capture-live.py` 仍在采集，下一步待用户在手机上实测 2.4 GHz 与 5 GHz 连接、WPA2 握手、DHCP/IP 与真实数据通信。
