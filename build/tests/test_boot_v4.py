import struct
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import boot_image as boot


def fdt(compatible=b"mediatek,MT6895\0"):
    tree = struct.pack(">I", 1) + bytes(4)
    tree += struct.pack(">III", 3, len(compatible), 0) + compatible
    tree += bytes((-len(tree)) % 4) + struct.pack(">II", 2, 9)
    names = b"compatible\0"
    header = struct.pack(">10I", 0xd00dfeed, 56 + len(tree) + len(names),
                         56, 56 + len(tree), 40, 17, 16, 0, len(names), len(tree))
    return header + bytes(16) + tree + names


class BootV4Test(unittest.TestCase):
    def setUp(self):
        self.dtb = fdt()
        table = struct.pack(">8I", 0xd7b7ab1e, 64 + len(self.dtb), 32, 32, 1, 32, 2048, 0)
        table += struct.pack(">8I", len(self.dtb), 64, 123, 2, 4, 5, 6, 7) + self.dtb
        self.vendor = bytearray(8192 + len(table))
        self.vendor[:8] = b"VNDRBOOT"
        struct.pack_into("<5I", self.vendor, 8, 4, 4096, 0x40000000, 0x66f00000, 1)
        self.vendor[28:35] = b"board=1"
        struct.pack_into("<I", self.vendor, 2076, 0x47c80000)
        struct.pack_into("<IIQ", self.vendor, 2096, 2128, len(table), 0x47c80000)
        self.vendor[8192:] = table

        self.header = bytearray(4096)
        self.header[:8] = b"ANDROID!"
        struct.pack_into("<I", self.header, 8, 4096)       # stock kernel size
        struct.pack_into("<I", self.header, 12, 128)       # stock ramdisk size
        struct.pack_into("<I", self.header, 16, 0x18000199)
        struct.pack_into("<I", self.header, 20, 1584)
        struct.pack_into("<I", self.header, 40, 4)
        self.header[44:49] = b"log=1"
        struct.pack_into("<I", self.header, 1580, 4096)    # stock signature size

        self.kernel = bytearray(4096)
        struct.pack_into("<IIQQQQQQII", self.kernel, 0, 0x14000010, 0,
                         0x80000, len(self.kernel), 8, 0, 0, 0, 0x644d5241, 0)

    def pack(self, **kwargs):
        return boot.pack_v4(self.header, self.kernel, self.vendor, **kwargs)

    def stamped(self):
        # pack_v4 re-stamps the Image text_offset: the vendor LK enters the
        # kernel at kernel_addr + text_offset, and only 0 lands on the image.
        kernel = bytearray(self.kernel)
        struct.pack_into("<Q", kernel, 8, 0)
        return bytes(kernel)

    def test_layout_and_preserved_header(self):
        data, metadata = self.pack(live_fdt=self.dtb)
        packed = boot.gzip_payload(self.stamped())
        self.assertEqual(data[:8], b"ANDROID!")
        self.assertEqual(struct.unpack_from("<I", data, 8)[0], len(packed))
        ramdisk = boot.empty_ramdisk()
        self.assertEqual(struct.unpack_from("<I", data, 12)[0], len(ramdisk))
        self.assertEqual(struct.unpack_from("<I", data, 20)[0], 1584)
        self.assertEqual(struct.unpack_from("<I", data, 40)[0], 4)
        self.assertEqual(struct.unpack_from("<I", data, 1580)[0], 0)
        self.assertEqual(struct.unpack_from("<I", data, 16)[0], 0x18000199)
        self.assertEqual(data[44:49], b"log=1")
        self.assertEqual(data[4096:4096 + len(packed)], packed)
        self.assertEqual(struct.unpack_from("<Q", self.stamped(), 8)[0], 0)
        start = 4096 + boot.align(len(packed), 4096)
        self.assertEqual(data[start:start + len(ramdisk)], ramdisk)
        self.assertEqual(len(data) % 4096, 0)
        self.assertEqual(metadata["dtb"]["entries"][0]["compatible"], ["mediatek,MT6895"])

    def test_uncompressed_kernel_kept_raw(self):
        data, _ = self.pack(compression="none")
        kernel = self.stamped()
        self.assertEqual(struct.unpack_from("<I", data, 8)[0], len(kernel))
        self.assertEqual(data[4096:4096 + len(kernel)], kernel)

    def test_live_compatible_mismatch(self):
        with self.assertRaises(ValueError):
            self.pack(live_fdt=fdt(b"other,soc\0"))

    def test_reject_init_boot_header(self):
        struct.pack_into("<II", self.header, 8, 0, 128)
        with self.assertRaises(ValueError):
            self.pack()

    def test_reject_bad_kernel(self):
        struct.pack_into("<I", self.kernel, 0, 0x14000000)
        with self.assertRaises(ValueError):
            self.pack()
        struct.pack_into("<I", self.kernel, 0, 0x14000010)
        struct.pack_into("<Q", self.kernel, 16, len(self.kernel) - 1)
        with self.assertRaises(ValueError):
            self.pack()

    def test_partition_size(self):
        data, _ = self.pack(ramdisk=bytes(16384))
        self.assertEqual(self.pack(ramdisk=bytes(16384), partition_size=len(data))[0], data)
        for limit in (-1, 0, len(data) - 1):
            with self.assertRaises(ValueError):
                self.pack(ramdisk=bytes(16384), partition_size=limit)

    def test_pad_to_partition(self):
        data, _ = self.pack(partition_size=65536, pad_to_partition=True)
        self.assertEqual(len(data), 65536)
        self.assertEqual(data[-1], 0)
        with self.assertRaises(ValueError):
            self.pack(pad_to_partition=True)
        with self.assertRaises(ValueError):
            self.pack(partition_size=4096, pad_to_partition=True)

    def test_empty_ramdisk_rejected(self):
        with self.assertRaises(ValueError):
            self.pack(ramdisk=b"")


if __name__ == "__main__":
    unittest.main()
