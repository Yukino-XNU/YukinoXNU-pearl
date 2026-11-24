# Third-party notices

This package contains source code used to read Apple APFS images and to
populate HFS+ images.  The source trees are kept in `vendor/` so the build can
be reproduced without downloading GitHub repositories.

## apfs-fuse

- Location: `vendor/apfs-fuse/`
- Upstream: https://github.com/sgan81/apfs-fuse
- Pinned commit: `66b86bd525e8cb90f9012543be89b1f092b75cf3`
- License: see `vendor/apfs-fuse/LICENSE`

## libdmg-hfsplus

- Location: `vendor/libdmg-hfsplus/`
- Upstream: https://github.com/planetbeing/libdmg-hfsplus
- Pinned commit: `7ac55ec64c96f7800d9818ce64c79670e7f02b67`
- Local patches: `patches/0001-utf8-paths.patch`,
  `patches/0002-large-volume-offsets.patch`
- License: see `vendor/libdmg-hfsplus/LICENSE`

## hfs-image / hfs-read

- Location: `src/hfs-image.c`, `src/hfs-read.c`
- License: GPL-3.0-or-later

## Apple IPSW

No Apple IPSW, DMG, DeviceTree, or other Apple binary is included in this
package.  The build script downloads or accepts an IPSW supplied by the user.
The resulting image contains Apple userland files; redistribution and use are
subject to your own legal review and Apple's terms.
