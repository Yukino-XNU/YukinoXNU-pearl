#!/bin/bash
set -euo pipefail
if [[ "$EUID" != 0 ]]; then
    printf '%s\n' 'Run this setup once with sudo to grant Pearl control access.' >&2
    exit 1
fi
task_dir=$(cd -- "$(dirname -- "$0")" && pwd)
install -m 0644 "$task_dir/pearl-cdc-control.rules" /etc/udev/rules.d/71-pearl-cdc-control.rules
udevadm control --reload-rules
udevadm trigger --action=change --subsystem-match=usb \
    --attr-match=idVendor=1d6b --attr-match=idProduct=0104 \
    --attr-match=manufacturer=MediaTek --attr-match=product='Pearl XNU Serial' \
    --attr-match=serial=0001
udevadm settle --timeout=10
printf '%s\n' 'Pearl CDC control access configured for mytiantian.'
