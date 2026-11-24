# Pearl 双系统启动方法：iOS / Android / Recovery

> 适用设备：Xiaomi Pearl（Redmi Note 12T Pro，MT6895，`pearl`）  
> 适用镜像：`pearl-usb-lk24` 及同一套 LK/XNU 代码  
> 启动槽：**slot A（唯一使用）**  
> 核心结论：**不是传统 A/B 双系统，也不是两套 boot 分区。`boot_a` 里放的是 LK；LK 在内存里选择启动 iOS 或 Android。切换系统不会重写 `userdata`、`super` 或 `iosroot`。**  
> 说明：代码路径来自当前 `application/` 源码；具体启动结果以设备屏幕和 LK/XNU 串口日志为准。

---

## 0. 先看结论：怎么按键

LK 主菜单只有 3 项，顺序固定：

```text
0  Android
1  iOS
2  Advanced
```

按键：

| 按键 | 功能 |
| --- | --- |
| 音量上 / 音量下 | 移动选择 |
| 电源 | 确认 / 启动 |
| 松开后再按 | 防止长按重复触发 |

日常操作：

| 目标 | 操作 |
| --- | --- |
| 启动 Android | 主菜单移到 **Android**，按电源 |
| 启动 iOS | 主菜单移到 **iOS**，按电源；当前 lk24 默认就是 iOS，10 秒后自动启动 |
| 进入 Recovery | 主菜单移到 **Advanced** → 电源 → 移到 **Recovery** → 电源 |
| 从 Advanced 返回 | 移到 **Back** → 电源 |
| 关机 | Advanced → **Power off** → 电源 |
| 从 Android 回 LK | `adb reboot`；或 `adb reboot bootloader` 后 `fastboot reboot` |
| 从 iOS 回 LK | 长按电源约 10–12 秒强制重启 |
| 从 Recovery 回 LK | 重启设备 |

> **当前代码的实际默认值是 iOS，不是 Android。**  
> `boot_menu.selected = 1`，对应 `iOS`。源码上方“Normal boot ... return to Android”的注释是旧的，和当前代码不一致。  
> 所以设备开机后如果不管它，10 秒后进 iOS。要进 Android，在倒计时结束前按一下 **音量上**：`selected=1` 向上回绕到 `0`，即 Android，再按电源。

### 0.1 想改成默认 Android

`application/main.c`：

```c
boot_entries[0] = (struct lk_memu_entry){.name = "Android", ...};
boot_entries[1] = (struct lk_memu_entry){.name = "iOS", ...};
boot_entries[2] = (struct lk_memu_entry){.name = "Advanced", ...};

/* 0 = Android, 1 = iOS, 2 = Advanced */
boot_menu.selected = 1;   // 改成 0 就是默认 Android
```

Advanced 返回主菜单时也会把选择设成 iOS：

```c
static void close_advanced(void *context)
{
    struct lk_memu *menu = context;
    menu->page = 0;
    menu->entries = boot_entries;
    menu->count = 3;
    menu->selected = 1;   // 改成 0：Back 后默认高亮 Android
}
```

---

## 1. 启动链总览

```text
ABL / stock bootloader
        |
        | 读取 boot_a（Android boot v4 格式）
        v
+------------------------------------------------------+
| boot_a                                               |
|  [Android boot header v4]                            |
|  [gzip 压缩的 LK kernel]                             |
|     LK 内部包含：                                     |
|       .xnu_payload     -> XNU Mach-O + cmdline       |
|       .android_image   -> 原始 Android arm64 Image   |
|       .wifi_payload    -> Wi-Fi 固件                 |
|       .gpu_csf         -> Mali CSF 固件              |
|  [boot image ramdisk] -> SukiSU/KSU ramdisk          |
+------------------------------------------------------+
        |
        | ABL 同时加载 vendor_boot_a 到 initrd 区域
        | live FDT 里写入 linux,initrd-start/end
        v
      LK 初始化，显示 MIUI 风格菜单
        |
        +--> Android   : 把 .android_image 复制到 0x40000000，跳转
        |
        +--> iOS       : 从 .xnu_payload 加载 XNU，挂载 iosroot
        |
        +--> Recovery  : 复用同一个 Android Image 和 live initrd，
                         只修改 bootargs 进入 Android recovery
```

关键点：

1. **`boot_a` 不是 stock Android boot image**，而是 LK。
2. stock Android kernel 被嵌在 LK 的 `.android_image` 段里。
3. `vendor_boot_a` 仍然是 stock vendor_boot；ABL 会把它的 vendor ramdisk 放进 live initrd。
4. LK 选择 Android 时，只把内嵌的 Android Image 复制到 `0x40000000`，不读 `boot_a` 里的第二个 kernel。
5. LK 选择 iOS 时，不经过 Android；直接加载内嵌 XNU，并从 UFS 的 `iosroot` 分区挂载 HFSX 根。
6. 菜单选择只发生在内存里，**不写分区**。

---

## 2. 分区和镜像布局

当前 lk24 的实际大小：

| 文件 | 大小 | 说明 |
| --- | ---: | --- |
| `out/pearl/candidates/pearl-usb-lk24/lk.bin` | 95,670,388 | 未压缩 LK |
| `out/pearl/candidates/pearl-usb-lk24/lk-boot-v4.img` | 59,572,224 | 最终 boot_a 镜像，< 64 MiB |
| `out/pearl/android-payload/Image` | 38,649,972 | 原始 Android arm64 Image |
| `out/pearl/payload/xnu-payload-pearl-usb-lk24.bin` | 50,175,472 | XNU payload |
| `out/pearl/android-payload/ksu-ramdisk.img` | 1,958,479 | KSU boot ramdisk |
| `out/pearl/inputs/stock-vendor_boot.img` | 67,108,864 | stock vendor_boot_a |

链接器把两个大 payload 都放进 LK：

```ld
/* application/arch/arm64/link.ld */
.xnu_payload : {
    __xnu_payload_start = .;
    KEEP(*(.xnu_payload))
    __xnu_payload_end = .;
} :data

.android_image : {
    . = ALIGN(0x1000);
    __android_image_start = .;
    KEEP(*(.android_image))
    __android_image_end = .;
} :data
```

`android-image.o` 由 `build/lk.mk` 生成：

```make
ifneq ($(strip $(ANDROID_IMAGE_BUNDLE)),)
OBJECTS += $(OUT)/android-image.o
.PHONY: force-android-image-bundle
$(OUT)/android-image.o: $(ANDROID_IMAGE_BUNDLE) force-android-image-bundle | toolchain
	@mkdir -p $(@D)
	$(OBJCOPY) -I binary -O elf64-littleaarch64 -B aarch64 \
		--rename-section .data=.android_image,alloc,load,readonly,data,contents "$<" "$@"
endif
```

分区用途：

| 分区 | 内容 | 是否被切换系统改写 |
| --- | --- | --- |
| `boot_a` | LK + XNU + 内嵌 Android Image + KSU ramdisk | 否；只有刷 LK 时改写 |
| `vendor_boot_a` | stock vendor_boot（vendor ramdisk + DT table） | 否；刷 TWRP 时例外 |
| `iosroot` | HFSX iOS 根，约 264 GiB | 否 |
| `userdata` | Android 用户数据 | 否 |
| `super` | Android 动态分区 | 否 |
| `boot_b` / `vendor_boot_b` | 当前不用 | 不要切到 B 槽 |
| `misc` | Android BCB | LK 不依赖它做系统选择 |

---

## 3. LK 菜单代码

`application/main.c` 创建主菜单：

```c
boot_entries[0] = (struct lk_memu_entry){.name = "Android",
    .kernel_present = lk_pearl_android_present(),
    .boot = lk_pearl_android_enter, .context = (void *)boot_tree.data};
boot_entries[1] = (struct lk_memu_entry){.name = "iOS",
    .unavailable = xnu_boot.unavailable,
    .kernel_present = xnu_boot.status != LK_XNU_NO_KERNEL,
    .boot = boot_ios, .context = &xnu_boot};
boot_entries[2] = (struct lk_memu_entry){.name = "Advanced",
    .action = open_advanced, .context = &boot_menu};

advanced_entries[0] = (struct lk_memu_entry){.name = "USB mode",
    .action = cycle_usb_mode};
advanced_entries[1] = (struct lk_memu_entry){.name = "Android",
    .kernel_present = lk_pearl_android_present(),
    .boot = lk_pearl_android_enter, .context = (void *)boot_tree.data};
advanced_entries[2] = (struct lk_memu_entry){.name = "Recovery",
    .boot = lk_pearl_android_recovery_enter,
    .context = (void *)boot_tree.data};
advanced_entries[3] = (struct lk_memu_entry){.name = "Power off",
    .boot = lk_pearl_power_off};
advanced_entries[4] = (struct lk_memu_entry){.name = "Back",
    .action = close_advanced, .context = &boot_menu};

if (lk_memu_open(&boot_menu, boot_entries, 3)) lk_halt();
boot_menu.auto_boot_seconds = 10;
boot_menu.selected = 1;   /* 当前实际默认：iOS */
```

菜单状态机在 `application/memu/state.c`：

```c
if (key == LK_MEMU_UP || key == LK_MEMU_DOWN) {
    if (menu->count == 1) return LK_MEMU_IDLE;
    menu->selected = key == LK_MEMU_UP ?
        (menu->selected + menu->count - 1) % menu->count :
        (menu->selected + 1) % menu->count;
    return LK_MEMU_REDRAW;
}
if (key != LK_MEMU_CONFIRM) return LK_MEMU_IDLE;

const struct lk_memu_entry *entry = &menu->entries[menu->selected];
if (entry->action) return LK_MEMU_ACTION;
if (entry->unavailable || !entry->boot) return LK_MEMU_BLOCKED;
menu->committed = 1;
return LK_MEMU_BOOT;
```

自动启动逻辑在 `application/memu/console.c`：

```c
/* 任何按键都会永久取消倒计时；取消后必须按电源确认。 */
for (;;) {
    enum lk_memu_key key = lk_device_memu_poll();
    if (key != LK_MEMU_NONE && auto_boot) {
        auto_boot = 0;
        auto_boot_deadline = 0;
        menu->auto_boot_remaining = 0;
    }

    /* 只在主菜单 page=0 自动启动；Advanced 页面不会自动启动。 */
    if (auto_boot && menu->page == 0 && auto_boot_deadline) {
        lk_u64 now = lk_cpu_ticks();
        if (now >= auto_boot_deadline) {
            const struct lk_memu_entry *entry = &menu->entries[menu->selected];
            if (!entry->action && !entry->unavailable && entry->boot) {
                menu->committed = 1;
                boot_selected(menu);
            }
            auto_boot_deadline = 0;
        }
    }
}
```

按键映射在 `application/memu/keys.c`：

```c
return pressed == LK_KEY_UP   ? LK_MEMU_UP :
       pressed == LK_KEY_DOWN ? LK_MEMU_DOWN :
       pressed == LK_KEY_POWER ? LK_MEMU_CONFIRM :
       LK_MEMU_NONE;
```

Pearl 的实际按键来源在 `devices/mediatek/xiaomi-pearl/input.c`：

- 音量下：MT6895 KPD matrix
- 音量上 / 电源：MT6363 PMIC，SPMI slave 4
- 都是低有效；按键按下沿触发，长按需要松开后才会再次触发

---

## 4. Android 正常启动

### 4.1 进入路径

```text
LK 菜单 Android
  -> lk_pearl_android_enter(context)
  -> android_chainload(context, 0)
  -> 校验内嵌 Image 和 live FDT initrd
  -> 复制 chain stub 到 0x4A000000
  -> 关 MMU
  -> stub(FDT, 0x40000000, Image, size, entry)
  -> Android kernel
```

### 4.2 `android_chainload()` 核心代码

`application/memu/android.c`：

```c
#define ANDROID_IMAGE_PA 0x40000000ULL
#define ANDROID_STUB_PA  0x4A000000ULL
#define ANDROID_ARM64_MAGIC 0x644D5241U

static _Noreturn void android_chainload(void *context, int recovery)
{
    const unsigned char *image = __android_image_start;
    lk_u64 image_bytes = (lk_u64)(__android_image_end - __android_image_start);
    lk_u64 stub_bytes  = (lk_u64)(__android_chain_stub_end - __android_chain_stub_start);
    lk_u64 declared, initrd_start = 0, initrd_end = 0;
    struct lk_fdt tree;

    if (!context) refuse("no live FDT");
    if (image_bytes < 64) refuse("empty Android Image");

    lk_u32 code0 = read_le32(image);
    lk_u32 code1 = read_le32(image + 4);
    if (!((code0 == 0x91005A4DU && (code1 & 0xFC000000U) == 0x14000000U) ||
          (code0 & 0xFC000000U) == 0x14000000U))
        refuse("Image entry is not an AArch64 branch");
    if (read_le32(image + 56) != ANDROID_ARM64_MAGIC)
        refuse("Image has no ARM64 magic");

    declared = read_le64(image + 16);
    if (declared < 0x100000ULL || declared > image_bytes)
        refuse("Image size is inconsistent");
    if (stub_bytes < 16 || stub_bytes > 0x1000)
        refuse("chain stub is not bounded");

    if (lk_fdt_open(context, LK_FDT_MAX_SIZE, &tree))
        refuse("live FDT is not readable");

    (void)lk_fdt_chosen_u64(&tree, "linux,initrd-start", &initrd_start);
    (void)lk_fdt_chosen_u64(&tree, "linux,initrd-end", &initrd_end);
    if (!initrd_start || initrd_end <= initrd_start)
        refuse("live FDT has no initrd");

    edit_android_bootargs(&tree, recovery);

    /* chain stub 必须高于 image 和 FDT，复制会覆盖整个 LK。 */
    volatile unsigned char *stub = (volatile unsigned char *)(lk_uptr)ANDROID_STUB_PA;
    for (lk_u64 i = 0; i < stub_bytes; ++i)
        stub[i] = __android_chain_stub_start[i];
    __asm__ volatile("dsb sy; ic iallu; dsb sy; isb" ::: "memory");

    lk_cpu_mmu_disable(lk_boot_status.exception_level);
    ((android_chain_fn)(lk_uptr)ANDROID_STUB_PA)(
        (lk_u64)(lk_uptr)context, ANDROID_IMAGE_PA,
        (lk_u64)(lk_uptr)image, image_bytes, ANDROID_IMAGE_PA);

    refuse("chain stub returned");
}
```

### 4.3 复制并跳转的汇编 stub

`application/arch/arm64/android_chain.S`：

```asm
/* x0 = live FDT
 * x1 = destination 0x40000000
 * x2 = source（LK 的 .android_image）
 * x3 = byte length
 * x4 = entry address
 */
__android_chain_stub_start:
    mov     x9, x0                  /* save FDT */
    mov     x10, x4                 /* save entry */

    lsr     x5, x3, #3
    lsl     x5, x5, #3              /* whole doublewords */
    cbz     x5, 2f
1:  ldr     x6, [x2], #8
    str     x6, [x1], #8
    subs    x5, x5, #8
    b.ne    1b

2:  and     x5, x3, #7              /* tail bytes */
    cbz     x5, 3f
4:  ldrb    w6, [x2], #1
    strb    w6, [x1], #1
    subs    x5, x5, #1
    b.ne    4b

3:  dsb     sy
    ic      iallu
    dsb     sy
    isb

    mov     x0, x9                  /* Linux arm64: x0 = FDT */
    mov     x1, xzr
    mov     x2, xzr
    mov     x3, xzr
    br      x10
__android_chain_stub_end:
```

为什么是正向复制：

- `dst = 0x40000000`
- `src = LK 内部 .android_image`，通常高于 `0x40000000`
- `dst < src`，从头向尾复制不会覆盖尚未读取的源数据
- stub 自己放在 `0x4A000000`，避免复制过程中被覆盖
- stub 不返回，因为返回地址所在的 LK 已经被覆盖

### 4.4 Android 正常启动时的 bootargs

正常 Android **不修改 bootargs**：

```c
static void edit_android_bootargs(struct lk_fdt *tree, int recovery)
{
    if (!recovery) return;
    ...
}
```

因此 Android 仍然收到 stock bootloader/vendor_boot 提供的：

- `androidboot.force_normal_boot=1`
- `androidboot.slot_suffix=_a`
- `androidboot.verifiedbootstate=orange`
- vendor_boot 的 bootconfig
- `linux,initrd-start/end`

Android kernel 从 live FDT 找到 initrd，里面包含：

- `boot_a` 的 KSU ramdisk
- `vendor_boot_a` 的 stock vendor ramdisk

KSU ramdisk 提供 root/overlay；Android 自己挂载 `super`、`userdata`，LK 不参与。

### 4.5 正常 Android 的串口日志

选择 Android 后，LK 会打印类似：

```text
YukinoXNU: Android Image bytes=38649972 declared=...
YukinoXNU: Android initrd=...-... bytes=...
YukinoXNU: Android chain dst=40000000 src=... entry=40000000 stub=4a000000
YukinoXNU: Android jumping
```

如果看到：

```text
YukinoXNU: Android chainload refused: ...
```

说明内嵌 Image 或 live FDT/initrd 不满足条件，不会跳到 Android。

---

## 5. Recovery 启动

### 5.1 进入路径

```text
LK 主菜单
  -> Advanced
  -> Recovery
  -> 电源
  -> lk_pearl_android_recovery_enter()
  -> android_chainload(context, 1)
```

Recovery **不是另一套 kernel**。它仍然使用：

- 同一个内嵌 Android Image
- 同一个 live initrd（boot ramdisk + vendor_boot ramdisk）
- 同一个入口地址 `0x40000000`

区别只有 **FDT bootargs**。

### 5.2 为什么必须改 bootargs

stock vendor_boot 的 bootconfig 含有：

```text
androidboot.force_normal_boot = "1"
```

如果原样传给 Android，init 会在内核命令行之后应用 bootconfig，强制正常启动，Recovery 就进不去。

所以 LK 在 recovery 模式下：

1. 删除所有 `androidboot.*`
2. 删除 `bootconfig`
3. 删除 Recovery 不需要的调试参数
4. 重新追加最小的 recovery 属性
5. 用空格填满 FDT property 的旧尾部

### 5.3 `edit_android_bootargs()` 代码

`application/memu/android.c`：

```c
static int token_is(const char *word, unsigned length, const char *text)
{
    unsigned i = 0;
    while (text[i] && i < length && word[i] == text[i]) ++i;
    return !text[i] && i == length;
}

static int token_prefix(const char *word, unsigned length, const char *prefix)
{
    unsigned i = 0;
    while (prefix[i] && i < length && word[i] == prefix[i]) ++i;
    return !prefix[i];
}

static int append_token(char *out, unsigned *used, unsigned capacity,
                        const char *word, unsigned length)
{
    if (*used && *used + 1 >= capacity) return -1;
    if (*used) out[(*used)++] = ' ';
    if (length >= capacity - *used) return -1;
    for (unsigned i = 0; i < length; ++i) out[(*used)++] = word[i];
    return 0;
}

static void edit_android_bootargs(struct lk_fdt *tree, int recovery)
{
    if (!recovery) return;

    const unsigned char *value = 0;
    lk_u32 size = 0;
    if (!tree || lk_fdt_chosen_property(tree, "bootargs", &value, &size) ||
        !value || !size) return;

    char out[2048];
    unsigned n = 0, seen_console = 0, seen_root = 0;
    const char *p = (const char *)value;

    while (*p && n + 1 < sizeof(out)) {
        while (*p == ' ') ++p;
        const char *word = p;
        while (*p && *p != ' ') ++p;
        unsigned length = (unsigned)(p - word);
        if (!length) break;

        if (token_is(word, length, "console=tty0")) {
            if (seen_console) continue;
            seen_console = 1;
        }
        if (token_is(word, length, "root=/dev/ram")) {
            if (seen_root) continue;
            seen_root = 1;
        }

        if (token_prefix(word, length, "androidboot.") ||
            token_is(word, length, "usb2jtag_mode=0") ||
            token_prefix(word, length, "panic_on_taint=") ||
            token_is(word, length, "arm64.nomte") ||
            token_prefix(word, length, "debug_ext.initrd_size=") ||
            token_prefix(word, length, "hwid.") ||
            token_prefix(word, length, "aee_aed.") ||
            token_is(word, length, "bootconfig"))
            continue;

        if (append_token(out, &n, sizeof(out), word, length)) return;
    }

    if (append_token(out, &n, sizeof(out), "androidboot.force_normal_boot=0",
                     sizeof("androidboot.force_normal_boot=0") - 1) ||
        append_token(out, &n, sizeof(out), "androidboot.mode=recovery",
                     sizeof("androidboot.mode=recovery") - 1) ||
        append_token(out, &n, sizeof(out), "androidboot.hardware=mt6895",
                     sizeof("androidboot.hardware=mt6895") - 1) ||
        append_token(out, &n, sizeof(out), "androidboot.slot_suffix=_a",
                     sizeof("androidboot.slot_suffix=_a") - 1) ||
        append_token(out, &n, sizeof(out), "androidboot.verifiedbootstate=orange",
                     sizeof("androidboot.verifiedbootstate=orange") - 1) ||
        append_token(out, &n, sizeof(out),
                     "androidboot.boot_devices=bootdevice,soc/112b0000.ufshci,112b0000.ufshci",
                     sizeof("androidboot.boot_devices=bootdevice,soc/112b0000.ufshci,112b0000.ufshci") - 1))
        return;

    out[n] = 0;
    if (n + 1 > size) {
        lk_puts("YukinoXNU: Android bootargs refuse: needs ");
        lk_putdec(n + 1); lk_puts(" bytes, property has ");
        lk_putdec(size); lk_puts("\n");
        return;
    }

    char *dst = (char *)(lk_uptr)value;
    for (unsigned i = 0; i <= n; ++i) dst[i] = out[i];

    /* FDT property 是按 size 消费的，不只是 strlen。
     * 旧尾部必须用空格覆盖，否则 NUL 后会重新出现旧参数。 */
    for (unsigned i = n + 1; i < size; ++i) dst[i] = ' ';

    lk_puts("YukinoXNU: Android bootargs patched bytes=");
    lk_putdec(n); lk_puts("/"); lk_putdec(size);
    lk_puts(" recovery=force_normal_boot=0 mode=recovery\n");
}
```

Recovery 最终追加的属性：

```text
androidboot.force_normal_boot=0
androidboot.mode=recovery
androidboot.hardware=mt6895
androidboot.slot_suffix=_a
androidboot.verifiedbootstate=orange
androidboot.boot_devices=bootdevice,soc/112b0000.ufshci,112b0000.ufshci
```

### 5.4 Recovery 日志

成功时 LK 会打印：

```text
YukinoXNU: Recovery: reading live FDT and bootloader initrd
YukinoXNU: Recovery: vendor_boot ramdisk is in the live initrd
YukinoXNU: Recovery: initrd=...-... bytes=...
YukinoXNU: Android bootargs patched bytes=.../... recovery=force_normal_boot=0 mode=recovery
YukinoXNU: Recovery: jumping to stock Android kernel
```

### 5.5 LK Recovery 和 TWRP 的区别

这是两个不同的东西：

| 名称 | 含义 | kernel/ramdisk |
| --- | --- | --- |
| **LK Advanced → Recovery** | 让 stock Android init 进入 recovery 模式 | 当前 live initrd；`androidboot.mode=recovery` |
| **TWRP** | 第三方 recovery 环境 | `vendor_boot_a` 必须换成 TWRP vendor_boot |

当前 `deploy-pearl-usb-lk24.py` 会把 `vendor_boot_a` 恢复成 **stock**，所以 lk24 的 Recovery 入口走的是 stock vendor_boot 提供的 recovery 路径，不是 TWRP。

> LK 的职责边界：它只把 live FDT 和 live initrd 交给 Android，并把 bootargs 切到 recovery。  
> 是否真正出现 Android recovery 界面，还取决于 stock `vendor_boot_a` 的 ramdisk 是否包含对应 recovery 组件。以 LK 日志和实际屏幕为准，不要只看菜单项。

如果要 TWRP，需要先把 `vendor_boot_a` 换成 TWRP 版本，例如仓库里的脚本：

```bash
# 只验证，不写入
python3 out/pearl/deploy-twrp-recovery.py

# 确认写入 boot_a(LK) + vendor_boot_a(TWRP)
python3 out/pearl/deploy-twrp-recovery.py --confirm
```

> TWRP 的 vendor_boot 有 57 MB 左右的 ramdisk；换回 stock 用 `out/pearl/inputs/stock-vendor_boot.img`。  
> 不要把 TWRP 和 stock vendor_boot 混用后期待同一种 Recovery 行为。

---

## 6. iOS 启动

### 6.1 进入路径

```text
LK 菜单 iOS
  -> boot_ios(context)
  -> lk_xnu_patch_options(&xnu_boot, lk_usb_mode)
  -> lk_xnu_enter(&xnu_boot)
  -> XNU
```

`application/main.c`：

```c
static void boot_ios(void *context)
{
    if (lk_xnu_patch_options(&xnu_boot, lk_usb_mode))
        lk_puts("YukinoXNU: XNU bootargs patch refused; using prepared args\n");
    lk_xnu_enter(context);
}
```

`application/xnu/enter.c`：

```c
_Noreturn void lk_xnu_enter(void *context)
{
    const struct lk_xnu_boot *boot = context;

    if (!boot || !boot->ready || boot->status || boot->unavailable ||
        !lk_smp_quiesced()) {
        lk_puts("YukinoXNU: XNU handoff refused\n");
        for (;;) __asm__ volatile("wfe");
    }

    lk_boot_status.stage = LK_STAGE_XNU;

    lk_puts("YukinoXNU: XNU entry="); lk_puthex(boot->entry);
    lk_puts(" args="); lk_puthex(boot->args);
    lk_puts(" stack="); lk_puthex(boot->stack_top);
    lk_puts(" RAM_window_MiB="); lk_putdec(boot->memory_size >> 20);
    lk_puts("\n");

    lk_puts("YukinoXNU: entering XNU\n");
    lk_xnu_jump(boot->entry, boot->args, boot->stack_top);
}
```

### 6.2 XNU 来自哪里

`application/xnu/source.c`：

```c
extern unsigned char __xnu_payload_start[] __attribute__((visibility("hidden")));
extern unsigned char __xnu_payload_end[] __attribute__((visibility("hidden")));

struct lk_memory_range lk_xnu_embedded_payload(void)
{
    lk_uptr begin = (lk_uptr)__xnu_payload_start;
    lk_uptr end   = (lk_uptr)__xnu_payload_end;
    return end > begin ? (struct lk_memory_range){begin, end - begin} :
                         (struct lk_memory_range){0};
}
```

`main.c` 优先使用内嵌 payload，没有才退回 bootloader initrd：

```c
struct lk_memory_range source = lk_xnu_embedded_payload();
int embedded = source.size != 0;
if (!embedded) source = initrd;
lk_puts(embedded ? "YukinoXNU: XNU source=embedded bytes="
                 : "YukinoXNU: XNU source=initrd bytes=");
```

lk24 使用内嵌 payload：

```text
YukinoXNU: XNU source=embedded bytes=50175472
```

### 6.3 XNU payload 格式

payload 以 `YUKXNU01` 开头，包含：

```text
offset 0   8   magic "YUKXNU01"
offset 8   4   version = 1
offset 12  4   header size = 96
offset 16  8   total size
offset 24  8   kernel offset
offset 32  8   kernel size
offset 40  8   ramdisk offset
offset 48  8   ramdisk size
offset 56  8   command line offset
offset 64  8   command line size
offset 72  8   reserved (must be 0)
offset 80  8   reserved (must be 0)
offset 88  8   reserved (must be 0)
```

当前 lk24 payload：

- `kernel_size = 50,174,792`
- `ramdisk_size = 0`
- `cmdline_size = 576`
- 根文件系统不是 initrd，而是 UFS `iosroot`

`application/xnu/prepare.c` 负责：

1. 打开 payload
2. 检查 Mach-O
3. 在 RAM 里找 32 MiB 对齐的窗口
4. 复制 kernel segment，清零 BSS
5. 构建 Apple ADT
6. 构建 `boot_args`
7. 把 CPU 停到只剩 handoff CPU
8. 标记 `boot->ready = 1`

### 6.4 iOS 根分区

当前 lk24 bootargs 的关键部分：

```text
ufsrw=1
ufsroot=iosroot
yukino-root-partition=iosroot
rd=yukino0
yukino-ios-userland=1
yukino-desktop=1
```

含义：

| 参数 | 作用 |
| --- | --- |
| `ufsrw=1` | UFS 驱动允许读写 |
| `ufsroot=iosroot` | 从 GPT 分区 `iosroot` 找 HFSX 根 |
| `yukino-root-partition=iosroot` | 把根分区名传给 XNU/ADT |
| `rd=yukino0` | BSD root device 名 |
| `yukino-ios-userland=1` | 启用 iOS 用户态路径 |
| `yukino-desktop=1` | 开发桌面 profile |

完整 lk24 payload 命令行（575 字节）：

```text
-v debug=0x9 serial=1 cpus=8 keepsyms=1 yukino-panic-halt=1 yukino-unsealed-root=1 ufsrw=1 ufsroot=iosroot yukino-root-partition=iosroot rd=yukino0 yukino-test-init=1 yukino-ios-userland=1 ignition_level=1 launchd_unsecure_cache=1 yukino-no-rtc=1 yukino-gui=1 yukino-sandbox-test=1 yukino-crash-log=1 yukino-battery-fallback=1 yukino-desktop=1 yukino-usb=1 nvt-fw=1 yukino-gpu-probe=9 mali-metal=1 usb-mmio-posted=1 yukino-root-rw=1 yukino-ui-fit=1 pearl-ui-inject=1 fb-vblank=1 portrait-off=1 yukino-watchdog-test=1 nvt-display-reinit=1 mali-pool=128 mali-libs=1 mali-sync=1
```

`LK_XNU_COMMAND_LINE_SIZE` 是 **608 字节**，当前 575 字节，余量只有约 33 字节。加 USB 参数时很容易超限。

### 6.5 USB 参数重写

`application/xnu/boot_args.c` 只重写 USB 相关 token：

```c
int lk_xnu_patch_options(struct lk_xnu_boot *boot, int usb_mode)
{
    ...
    while (*p) {
        ...
        if ((length == 12 && prefix_word(word, length, "yukino-usb=2", 12)) ||
            (length == 14 && prefix_word(word, length, "-usb-highspeed", 14))) {
            usb_high_speed = 1;
            continue;
        }
        if ((length == 2 && prefix_word(word, length, "-v", 2)) ||
            (length == 9 && prefix_word(word, length, "debug=0x9", 9)) ||
            (length >= 11 && prefix_word(word, length, "yukino-usb=", 11)) ||
            (length == 10 && prefix_word(word, length, "-usb-apple", 10)) ||
            (length == 9 && prefix_word(word, length, "-usb-both", 9)) ||
            (length >= 18 && prefix_word(word, length, "yukino-wifi-probe=", 18)))
            continue;
        if (append_word(out, &used, word, length)) return -1;
    }

    if (append_word(out, &used, "-v", 2) ||
        append_word(out, &used, "debug=0x9", 9))
        return -1;

    if (usb_mode == 0) {
        append_word(out, &used, "yukino-usb=0", 12);
    } else {
        append_word(out, &used, usb_high_speed ? "yukino-usb=2" : "yukino-usb=1", 12);
        if (usb_mode == 2) append_word(out, &used, "-usb-apple", 10);
        if (usb_mode == 3) append_word(out, &used, "-usb-both", 9);
    }
    ...
}
```

USB mode 对应：

| `lk_usb_mode` | Advanced 显示 | XNU 参数 |
| ---: | --- | --- |
| 0 | Off | `yukino-usb=0` |
| 1 | CDC | `yukino-usb=1` |
| 2 | Apple | `yukino-usb=1 -usb-apple` |
| 3 | CDC+Apple | `yukino-usb=1 -usb-both` |

lk24 默认 `lk_usb_mode=3`（`lk_boot_options.cdc=1`），所以 iOS 启动后是 CDC+Apple 复合设备。

> `-usb-highspeed` 在当前 lk24 中不要加。lk24 是低速稳定版；高速需要单独实验镜像。

### 6.6 iOS 启动日志

成功时：

```text
YukinoXNU: XNU source=embedded bytes=50175472
YukinoXNU: xnu phys=... vbase=... size=... alloc=... mem=...
YukinoXNU: XNU entry=... args=... stack=... RAM_window_MiB=...
YukinoXNU: entering XNU
```

iOS 会在 `iosroot` 上挂载 HFSX：

```text
hfs: mounted YukinoRoot on device b(1, 0)
/dev/yukino0 on / (hfs, local, journaled, noatime)
```

### 6.7 关于 watchdog

`application/xnu/enter.c` 当前：

```c
#define LK_XNU_WATCHDOG_AUTORESET 0
```

交接时**不**重新武装 AP watchdog，避免内核还没开始喂狗就复位。XNU 侧由 `pearl_wdt_start()` 接管 MTK watchdog：

```c
/* devices/mediatek/xiaomi-pearl/xnu/source/bsd/dev/pearl_ufs.c */
#define WDT_PA          0x1c007000UL
#define WDT_MODE        0x00
#define WDT_RESTART     0x08
#define WDT_STATUS      0x0c

*(volatile uint32_t *)(pearl_wdt_base + WDT_MODE) = 0x22000000u;
*(volatile uint32_t *)(pearl_wdt_base + WDT_RESTART) = 1;
```

然后每 100 ms 左右写一次 `WDT_RESTART`。这是当前 iOS 能继续跑的前提之一。

---

## 7. 双系统切换：完整状态表

### 7.1 切换不写分区

| 操作 | 写 `boot_a` | 写 `vendor_boot_a` | 写 `userdata` | 写 `iosroot` |
| --- | --- | --- | --- | --- |
| LK 选 Android | 否 | 否 | 否 | 否 |
| LK 选 iOS | 否 | 否 | 否 | 否 |
| LK 选 Recovery | 否 | 否 | 否 | 否 |
| LK Power off | 否 | 否 | 否 | 否 |
| 刷 LK 镜像 | 是 | 通常同时恢复 stock | 否 | 否 |
| 刷 TWRP vendor_boot | 否 | 是 | 否 | 否 |

### 7.2 从 Android 切到 iOS

```text
Android 运行中
  -> adb reboot（或长按电源重启）
  -> ABL 重新加载 boot_a = LK
  -> LK 菜单默认高亮 iOS
  -> 按电源（或等 10 秒自动启动）
  -> iOS
```

如果默认值被改成 Android：

```text
  -> 音量下一下到 iOS
  -> 电源
```

### 7.3 从 iOS 切到 Android

```text
iOS 运行中
  -> 长按电源 10–12 秒强制重启
  -> LK 菜单默认高亮 iOS
  -> 音量上一下（1 -> 0，回绕到 Android）
  -> 电源
  -> Android
```

### 7.4 从 Android/iOS 进 Recovery

```text
重启到 LK
  -> 移到 Advanced
  -> 电源
  -> 移到 Recovery
  -> 电源
```

Recovery 里返回：

```text
重启设备
  -> LK 主菜单
```

### 7.5 从 Recovery 回 Android/iOS

Recovery 没有“切换到另一个系统”的持久化入口；直接重启回 LK，再选。

### 7.6 不要做的事

```text
# 不要切 B 槽：LK 只在 A 槽
fastboot --set-active=b

# 不要指望 Android OTA 后 LK 还在：OTA 可能重写 boot_a
# OTA 后需要重新刷 lk-boot-v4.img

# 不要刷 boot_b / vendor_boot_b 来“修双系统”
# 当前双系统只使用 A 槽
```

恢复 LK：

```bash
fastboot -s BUFEJF5X8TCQ9HZL flash boot_a \
  out/pearl/candidates/pearl-usb-lk24/lk-boot-v4.img
fastboot -s BUFEJF5X8TCQ9HZL reboot
```

恢复 stock Android（会失去 LK 菜单）：

```bash
# 使用你自己的 stock boot_a 备份；不要使用来源不明的镜像
fastboot -s BUFEJF5X8TCQ9HZL flash boot_a \
  out/pearl/cpu-frequency-diagnostic/hardware-20261119-123208/android-boot_a.img
fastboot -s BUFEJF5X8TCQ9HZL flash vendor_boot_a \
  out/pearl/inputs/stock-vendor_boot.img
```

---

## 8. 构建与刷入

### 8.1 本地需要的素材

这些文件不一定都在 git 里；不要把它们提交到共享包：

| 路径 | 用途 |
| --- | --- |
| `out/pearl/inputs/boot_a.img` | stock boot v4 header（只取第一页/元数据） |
| `out/pearl/inputs/stock-vendor_boot.img` | stock vendor_boot，包含 vendor ramdisk + DT table |
| `out/pearl/inputs/live.dtb` | 真机 live FDT，用于 vendor DTB 兼容性检查 |
| `out/pearl/android-payload/Image` | 原始 Android arm64 Image |
| `out/pearl/android-payload/ksu-ramdisk.img` | KSU boot ramdisk |
| `out/pearl/payload/xnu-payload-pearl-usb-lk24.bin` | XNU payload |
| `out/pearl/firmware/pearl-wifi.bin` | Wi-Fi 固件 |
| `out/pearl/firmware/mali_csffw.bin` | Mali CSF 固件 |

### 8.2 一条命令构建 lk24

在仓库根目录：

```bash
./build.sh xiaomi-pearl debug --target boot-v4 -j 8 \
  --diagnostic ramoops-watchdog \
  --xnu-bootstrap \
  --out out/pearl/candidates/pearl-usb-lk24 \
  --xnu-bundle out/pearl/payload/xnu-payload-pearl-usb-lk24.bin \
  --boot-header out/pearl/inputs/boot_a.img \
  --vendor-boot out/pearl/inputs/stock-vendor_boot.img \
  --fdt out/pearl/inputs/live.dtb \
  --set ANDROID_IMAGE_BUNDLE=out/pearl/android-payload/Image \
  --set WIFI_FIRMWARE_BUNDLE=out/pearl/firmware/pearl-wifi.bin \
  --set GPU_CSF_BUNDLE=out/pearl/firmware/mali_csffw.bin \
  --set XNU_PAYLOAD=out/pearl/android-payload/ksu-ramdisk.img \
  --set BOOT_PARTITION_SIZE=67108864
```

变量说明：

| 变量 | 含义 |
| --- | --- |
| `XNU_BUNDLE` | 嵌入 LK 的 XNU payload |
| `ANDROID_IMAGE_BUNDLE` | 嵌入 LK 的原始 Android Image |
| `WIFI_FIRMWARE_BUNDLE` | 嵌入 LK 的 Wi-Fi 固件 |
| `GPU_CSF_BUNDLE` | 嵌入 LK 的 Mali CSF 固件 |
| `XNU_PAYLOAD` | **历史变量名**，实际是 boot v4 的 boot image ramdisk；lk24 用 KSU ramdisk |
| `BOOT_HEADER` | stock boot v4 header |
| `VENDOR_BOOT` | stock vendor_boot |
| `LIVE_FDT` | 真机 FDT，用于兼容性检查 |
| `BOOT_PARTITION_SIZE` | 64 MiB，用于检查镜像不超分区 |

输出：

```text
out/pearl/candidates/pearl-usb-lk24/lk.bin
out/pearl/candidates/pearl-usb-lk24/lk-boot-v4.img
out/pearl/candidates/pearl-usb-lk24/lk-boot-v4.json
```

> `out/pearl/android-payload/`、`out/pearl/inputs/`、`out/pearl/firmware/` 是本地采集/生成素材，不保证在共享仓库里存在。  
> 缺少素材时先按现有 bring-up 记录准备，不要用来源不明的 boot/vendor_boot 替代。

### 8.3 等价的 make 方式

如果不想用 `build.sh`：

```bash
make -j8 \
  DEVICE=xiaomi-pearl \
  DEVICE_CONFIG=devices/mediatek/xiaomi-pearl/device.mk \
  LK_DEBUG=1 TOOLCHAIN=gnu \
  DIAGNOSTIC=ramoops-watchdog LK_XNU_BOOTSTRAP=1 \
  OUT=out/pearl/candidates/pearl-usb-lk24 \
  XNU_BUNDLE=out/pearl/payload/xnu-payload-pearl-usb-lk24.bin \
  WIFI_FIRMWARE_BUNDLE=out/pearl/firmware/pearl-wifi.bin \
  GPU_CSF_BUNDLE=out/pearl/firmware/mali_csffw.bin \
  ANDROID_IMAGE_BUNDLE=out/pearl/android-payload/Image \
  BOOT_HEADER=out/pearl/inputs/boot_a.img \
  VENDOR_BOOT=out/pearl/inputs/stock-vendor_boot.img \
  LIVE_FDT=out/pearl/inputs/live.dtb \
  XNU_PAYLOAD=out/pearl/android-payload/ksu-ramdisk.img \
  BOOT_PARTITION_SIZE=67108864 \
  boot-v4
```

### 8.4 刷入

推荐使用仓库脚本，它会校验：

- 镜像 SHA256
- `boot_a` / `vendor_boot_a` 分区大小
- `product=pearl`
- `current-slot=a`
- `unlocked=yes`
- `is-userspace=no`

```bash
# 只验证，不写入
python3 out/pearl/deploy-pearl-usb-lk24.py

# 确认写入 boot_a + stock vendor_boot_a
python3 out/pearl/deploy-pearl-usb-lk24.py --confirm
```

等价手工命令：

```bash
SERIAL=BUFEJF5X8TCQ9HZL

fastboot -s "$SERIAL" getvar current-slot
fastboot -s "$SERIAL" getvar partition-size:boot_a
fastboot -s "$SERIAL" getvar partition-size:vendor_boot_a

fastboot -s "$SERIAL" flash vendor_boot_a \
  out/pearl/inputs/stock-vendor_boot.img

fastboot -s "$SERIAL" flash boot_a \
  out/pearl/candidates/pearl-usb-lk24/lk-boot-v4.img

fastboot -s "$SERIAL" reboot
```

刷完应该看到：

```text
pearl-usb-lk24 deployed
```

然后设备重启到 LK 菜单。

### 8.5 验证镜像

```bash
# 镜像大小和 SHA
ls -l out/pearl/candidates/pearl-usb-lk24/lk-boot-v4.img
sha256sum out/pearl/candidates/pearl-usb-lk24/lk-boot-v4.img

# lk24 期望值
# size   = 59572224
# sha256 = f306dad512d3602ec34da9de823df3b4949af6514849f5484fe8318045cc6b59
```

检查 boot v4 头部：

```bash
python3 - <<'PY'
from pathlib import Path
import struct
p = Path('out/pearl/candidates/pearl-usb-lk24/lk-boot-v4.img')
b = p.read_bytes()
print(b[:8])
print('header_version', struct.unpack_from('<I', b, 40)[0])
print('kernel_size', struct.unpack_from('<I', b, 8)[0])
print('ramdisk_size', struct.unpack_from('<I', b, 12)[0])
print('total', len(b))
PY
```

---

## 9. 运行时验证

### 9.1 Android

```bash
adb devices
adb shell getprop ro.boot.slot_suffix
adb shell getprop ro.boot.bootreason
adb shell getprop ro.boot.mode
adb shell getprop ro.boot.force_normal_boot
adb shell getprop sys.boot_completed
```

正常 Android 通常是：

```text
_a
HW_reboot / reboot
(空)
1
1
```

Recovery 下检查：

```bash
adb shell getprop ro.boot.mode
adb shell getprop ro.boot.force_normal_boot
```

应能看到 `recovery` 和 `0`（具体属性名以当前 Android 版本为准；LK 侧日志更直接）。

### 9.2 iOS

LCD 菜单进 iOS 后，CDC+Apple 正常时：

```bash
lsusb | grep -E '05ac:12a8|1d6b:0104'
ls -l /dev/ttyACM0
python3 build/pearl-cdc-control.py status
python3 build/pearl-cdc-control.py bootargs
```

`bootargs` 会返回 LK 实际写进 XNU 的命令行。重点看：

```text
ufsroot=iosroot
yukino-root-partition=iosroot
rd=yukino0
yukino-usb=1
-usb-both
```

USB 状态：

```bash
python3 build/pearl-tty-shell.py --port /dev/ttyACM0 cmd usbstat
```

低速稳定版期望：

```text
USB PHY spd=1 ... pm=000064c1
```

以及 `lsusb -t` 显示 `12M`。

### 9.3 LK 菜单

如果 CDC 没起来，仍然可以通过屏幕看菜单。正常 LK 菜单应当显示：

- 上方 Android / iOS 两个卡片
- 下方 Advanced 齿轮
- 底部按键提示（4 秒后隐藏）
- 10 秒倒计时（只显示数字）

---

## 10. 常见问题

| 现象 | 原因 | 处理 |
| --- | --- | --- |
| Android 卡片标记缺失，选中后 refuse | 编译时没加 `ANDROID_IMAGE_BUNDLE`，或 Image magic 不对 | 加变量重编；检查 `read_le32(image+56)==0x644D5241` |
| 选 Android 后停住 | Image 不是 AArch64 branch，或 FDT 没有 initrd | 看 LK 串口 `Android chainload refused` |
| 选 Recovery 后还是正常 Android | bootconfig 的 `force_normal_boot=1` 没被清掉 | 确认 `edit_android_bootargs(tree, 1)` 执行；看 `bootargs patched` 日志 |
| Recovery 变成 TWRP | `vendor_boot_a` 是 TWRP | 刷回 `stock-vendor_boot.img` |
| TWRP 进不去 | `vendor_boot_a` 是 stock | 刷 TWRP vendor_boot，或使用对应部署脚本 |
| iOS 卡片灰色/不可选 | 没有 `XNU_BUNDLE`，或 XNU payload 校验失败 | 看 `xnu_boot.unavailable` / LK 日志 |
| iOS 启动后很快重启 | 当前已知 iOS 侧问题，不是菜单切换导致 | 见下方“已知问题” |
| 改 USB mode 后重启又变回默认 | 当前 `cycle_usb_mode()` 只改本次启动，没有调用 `lk_device_settings_save()` | 需要持久化时补保存逻辑 |
| 开机直接进 Android/iOS，看不到菜单 | 10 秒自动启动已超时 | 重启后立即按键；或把 `auto_boot_seconds` 设为 0 |
| `adb reboot recovery` / `fastboot reboot recovery` 后仍回 LK | ABL 只会加载 `boot_a` 的 LK；LK 不解析 Android `misc` BCB | 用 LK 的 Advanced → Recovery |
| `fastboot --set-active=b` 后没有 LK | LK 只在 A 槽 | 切回 A：`fastboot --set-active=a`，或重刷 boot_a |
| OTA 后菜单消失 | OTA 重写了 boot_a | 重新刷 `lk-boot-v4.img` |

### 10.1 当前已知问题

lk24 的 iOS 在约 43 秒左右可能自重启，和双系统菜单选择没有直接关系。排查方向：

- `/private/var/logs/yukino-boot.log` 最后一段
- `PEARL SHUTDOWN` / `PEARL CONTROL` 日志
- launchd boot task（`restore-datapartition` / `init-with-data-volume`）
- MTK watchdog（`0x1c007000`）
- Android 侧 AEE `HW_Reboot` dump

USB mode 的 RTC 持久化代码虽然存在：

```c
int lk_device_settings_load(struct lk_boot_options *options);
int lk_device_settings_save(const struct lk_boot_options *options);
```

但当前 `cycle_usb_mode()` 没有调用 `save`。现有 RTC spare 字段只保存 **CDC 开/关** 一位，不能完整保存 4 种模式：

```c
/* 现有接口只能持久化 CDC 位：
 *   1/3 -> cdc=1，重启后 load_settings 得到 3（CDC+Apple）
 *   0/2 -> cdc=0，重启后 load_settings 得到 0（Off）
 * 因此 Apple 单模式（2）无法原样恢复。
 */
static void cycle_usb_mode(void *context)
{
    (void)context;
    lk_usb_mode = ...;
    lk_boot_options.cdc = (lk_usb_mode == 1 || lk_usb_mode == 3);
    (void)lk_device_settings_save(&lk_boot_options);
}
```

> 这会把 CDC 位写进 MT6685 RTC spare 字段；如果 RTC/PMIC 读失败，`load_settings` 会退回默认值。  
> 若一定要完整保存 4 种模式，需要扩展 RTC spare 的编码，而不是只写 `cdc` 位。

---

## 11. 代码索引

| 文件 | 作用 |
| --- | --- |
| `application/main.c` | LK 主菜单、Advanced 菜单、`boot_ios`、USB mode |
| `application/memu/state.c` | 菜单选择状态机 |
| `application/memu/console.c` | 菜单主循环、10 秒自动启动、最终跳转 |
| `application/memu/keys.c` | 音量/电源按键边沿 |
| `application/memu/ui_miuix.c` | MIUI 风格菜单渲染、倒计时、USB mode 显示 |
| `application/memu/android.c` | Android/Recovery chainload、bootargs 修补 |
| `application/arch/arm64/android_chain.S` | 覆盖 LK 的复制/跳转 stub |
| `application/arch/arm64/link.ld` | `.xnu_payload` / `.android_image` 布局 |
| `application/xnu/source.c` | 内嵌 XNU payload 定位 |
| `application/xnu/prepare.c` | XNU 内存布局、ADT、boot_args、CPU quiesce |
| `application/xnu/boot_args.c` | XNU USB 参数重写、608 字节命令行上限 |
| `application/xnu/enter.c` | XNU 最终跳转 |
| `application/include/lk/xnu_abi.h` | `LK_XNU_COMMAND_LINE_SIZE=608` |
| `devices/mediatek/xiaomi-pearl/input.c` | Pearl 按键、RTC spare 设置 |
| `build/lk.mk` | `ANDROID_IMAGE_BUNDLE`、`XNU_BUNDLE`、`boot-v4` 目标 |
| `build/pack-boot-v4.py` | 生成 boot v4 镜像 |
| `out/pearl/deploy-pearl-usb-lk24.py` | lk24 校验 + 刷入 |
| `out/pearl/candidates/pearl-usb-lk24/` | 当前 lk24 构建产物 |
| `out/pearl/deploy-twrp-recovery.py` | TWRP vendor_boot 版本部署 |

---

## 12. 最短操作清单

```text
1. 正常开机 -> LK 菜单
2. Android：音量上/下移到 Android，按电源
3. iOS：默认高亮 iOS，按电源；或等 10 秒
4. Recovery：Advanced -> Recovery -> 电源
5. 回 LK：重启
6. 刷机：fastboot flash boot_a lk-boot-v4.img + stock vendor_boot_a
7. 不要切 B 槽，不要期待 OTA 保留 LK
```
