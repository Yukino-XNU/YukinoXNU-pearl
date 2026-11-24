#!/usr/bin/env bash
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
work="$root/work/smoke"
rm -rf "$work"
mkdir -p "$work/tree/sub"
printf 'hello from the smoke test\n' > "$work/tree/hello"
printf 'nested\n' > "$work/tree/sub/nested"
ln -s hello "$work/tree/link"

python3 "$root/src/hfsimage.py" \
    --tree "$work/tree" --output "$work/root.hfs" --size-mib 64 --journaled
"$root/.tools/bin/hfs-read" "$work/root.hfs" /hello > "$work/read.out"
grep -q 'hello from the smoke test' "$work/read.out"

python3 "$root/src/sparse.py" "$work/root.hfs" "$work/root.rawsparse.img"
if command -v simg2img >/dev/null 2>&1; then
    simg2img "$work/root.rawsparse.img" "$work/expanded.raw"
    cmp "$work/root.hfs" "$work/expanded.raw"
    echo 'sparse round-trip: OK'
fi

"$root/.tools/bin/fsck.hfsplus" -q "$work/root.hfs" >/dev/null
echo 'smoke test: OK'
