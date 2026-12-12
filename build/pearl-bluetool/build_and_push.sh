#!/usr/bin/env bash
set -euo pipefail
CAND="out/pearl/candidates/pearl-bt-bluetool-shim-20261212"
mkdir -p "$CAND"

echo "=== 1. Build & sign Pearl BlueTool XPC shim ==="
SDK="/home/mytiantian/theos/sdks/iPhoneOS16.5.sdk"
LDID="/home/mytiantian/theos/toolchain/linux/iphone/bin/ldid"
cat > "$CAND/bluetool-entitlements.plist" << 'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>com.apple.bluetooth.control</key>
	<true/>
</dict>
</plist>
EOF
/usr/bin/clang-23 -target arm64-apple-ios16.0 -isysroot "$SDK" \
  -O2 -g0 -Wall -Wextra -Werror -fuse-ld=lld -B/usr/bin -Wl,-adhoc_codesign \
  build/pearl-bluetool/bluetool_shim.c -o "$CAND/BlueTool"
"$LDID" -S"$CAND/bluetool-entitlements.plist" "$CAND/BlueTool"
file "$CAND/BlueTool"
sha256sum "$CAND/BlueTool"
ls -la "$CAND/BlueTool"

echo "=== 2. Push BlueTool shim to /private/var/pearl/BlueTool & clean bluetooth.plist ==="
python3 - "$CAND/BlueTool" << 'PYEOF'
import importlib.util, os, re, select, sys, termios, time, tty
from pathlib import Path

shim = Path(sys.argv[1]).read_bytes()
spec = importlib.util.spec_from_file_location("pearl_md_watch", Path("build/pearl-md-watch.py"))
watch = importlib.util.module_from_spec(spec)
spec.loader.exec_module(watch)

fd = os.open("/dev/ttyACM0", os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
saved = termios.tcgetattr(fd)
try:
    tty.setraw(fd, termios.TCSANOW)
    with Path("/dev/null").open("wb") as log:
        shell = watch.Shell(fd, log)
        shell.read(0.5)
        shell.command("quiet", timeout=8)
        r_mk = shell.command("mkdir /private/var/pearl", timeout=5)
        r_ch = shell.command("chmod /private/var/pearl 755", timeout=5)
        print("MKDIR:", [l for l in r_mk.decode("utf-8","replace").splitlines() if "OK" in l or "ERR" in l][-2:])
        cmd = f"put /private/var/pearl/BlueTool {len(shim)} 755\n".encode()
        os.write(fd, cmd)
        r1 = shell.read(5, until=re.compile(rf"READY {len(shim)}".encode()))
        off = 0
        while off < len(shim):
            _, w, _ = select.select([], [fd], [], 5.0)
            if not w:
                raise TimeoutError(f"write stall at {off}/{len(shim)}")
            try:
                n = os.write(fd, shim[off:off+256])
            except BlockingIOError:
                time.sleep(0.002)
                continue
            off += n
            time.sleep(0.001)
        r2 = shell.read(25, until=re.compile(rb"PEARL> "))
        r2_txt = r2.decode("utf-8", "replace")
        print("PUT_RESULT:", [l for l in r2_txt.splitlines() if "OK" in l or "ERR" in l][-3:])
        if "ERR" in r2_txt or f"OK {len(shim)}" not in r2_txt:
            raise RuntimeError(f"put failed: {r2_txt[-400:]}")
        r_own = shell.command("own /private/var/pearl/BlueTool", timeout=5)
        r_cm = shell.command("chmod /private/var/pearl/BlueTool 755", timeout=5)
        r_rm = shell.command("rm /private/var/mobile/Library/Preferences/com.apple.bluetooth.plist", timeout=5)
        shell.command("sync", timeout=5)
        print("OWN:", [l for l in r_own.decode("utf-8","replace").splitlines() if "OK" in l or "ERR" in l][-2:])
        print("CHMOD:", [l for l in r_cm.decode("utf-8","replace").splitlines() if "OK" in l or "ERR" in l][-2:])
        print("RM_PLIST:", [l for l in r_rm.decode("utf-8","replace").splitlines() if "OK" in l or "ERR" in l][-2:])
finally:
    try:
        termios.tcsetattr(fd, termios.TCSANOW, saved)
    except Exception:
        pass
    os.close(fd)
PYEOF

echo "=== 3. Host unit tests ==="
./out/tests/xnu_keybag_state_test
python3 build/tests/test_pearl_bt_bridge.py
python3 build/tests/test_pearl_bluetooth.py
python3 build/tests/test_pearl_bt_stream.py

echo "=== 4. Incremental XNU kernel build ==="
python3 build/xnu-linux.py kernel \
  --device-config devices/mediatek/xiaomi-pearl/device.mk \
  --out out/pearl/xnu/pearl-xaga-apfs-hfsx \
  --pearl-hfsx 2>&1 | tee "$CAND/kernel-build.log"

echo "=== 5. Pack payload & lk-boot-v4.img ==="
CMDLINE="serial=1 cpus=8 keepsyms=1 yukino-panic-halt=1 yukino-unsealed-root=1 yukino-root-partition=iosroot rd=yukino0 yukino-test-init=1 yukino-ios-userland=1 ignition_level=1 launchd_unsecure_cache=1 yukino-no-rtc=1 yukino-gui=1 yukino-sandbox-test=1 yukino-battery-fallback=1 yukino-desktop=1 nvt-fw=1 usb-mmio-posted=1 yukino-root-rw=1 yukino-ui-fit=1 fb-vblank=1 yukino-watchdog-test=1 nvt-display-reinit=1 yukino-aks-test=1 debug=0x88 yukino-usb=2 -usb-both yukino-crash-log=1 yukino-hfsx-gpu=1 phz=120 wfadie=3 wfxagamini=1 mali=6 mali_gpu=1 mali_opp=0 metal=1 gpu_low=1 vhfs=16384 wfnv=1 btp=2 mdauto=0"
python3 build/pack-xnu.py \
  --kernel out/pearl/xnu/pearl-xaga-apfs-hfsx/kernel \
  --command-line "$CMDLINE" \
  --out "$CAND/payload-test.bin" \
  --manifest "$CAND/payload-test.json"

make -f build/lk.mk \
  DEVICE_CONFIG=devices/mediatek/xiaomi-pearl/device.mk \
  BUILD_DIR="$CAND" \
  XNU_PAYLOAD="$CAND/payload-test.bin" \
  boot-v4 2>&1 | tee "$CAND/boot-build.log"

echo "=== 6. Artifacts summary ==="
ls -l "$CAND/BlueTool" out/pearl/xnu/pearl-xaga-apfs-hfsx/kernel "$CAND/payload-test.bin" "$CAND/lk-boot-v4.img"
sha256sum "$CAND/BlueTool" out/pearl/xnu/pearl-xaga-apfs-hfsx/kernel "$CAND/payload-test.bin" "$CAND/lk-boot-v4.img"
strings out/pearl/xnu/pearl-xaga-apfs-hfsx/kernel | grep -E "redirect /usr/sbin/BlueTool|/private/var/pearl/BlueTool" | head -n 5
