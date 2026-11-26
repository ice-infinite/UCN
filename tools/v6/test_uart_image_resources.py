"""Exercise the ELF gate with independently constructed ELF32 headers."""
import struct
import unittest

from check_uart_image_resources import inspect_elf


def fixture(*flags: int, machine: int = 94) -> bytes:
    image = bytearray(0x210)
    ident = bytes.fromhex('7f454c46010101000000000000000000')
    struct.pack_into('<16sHHIIIIIHHHHHH', image, 0,
                     ident, 2, machine, 1, 0x42000000, 52, 0, 0, 52, 32, len(flags), 0, 0, 0)
    for i, access in enumerate(flags):
        address = 0x3FC80000 if access == 6 else 0x42000000
        struct.pack_into('<IIIIIIII', image, 52 + 32 * i,
                         1, 0x100 * (i + 1), address, address, 16, 32, access, 4)
    return bytes(image)


class ImageResourcesTest(unittest.TestCase):
    def test_targets_require_valid_segments_and_entry(self):
        report = inspect_elf(fixture(5, 6))
        self.assertEqual((report['load_file_bytes'], report['writable_load_mem_bytes']), (32, 32))
        self.assertEqual(report['rwx_load_segments'], 0)
        with self.assertRaises(ValueError):
            inspect_elf(fixture(5, 6, machine=62))
        with self.assertRaises(ValueError):
            inspect_elf(fixture(6))
        with self.assertRaises(ValueError):
            inspect_elf(fixture(5, 6)[:-1])

    def test_rwx_is_reported_even_if_budget_is_small(self):
        self.assertEqual(inspect_elf(fixture(7))['rwx_load_segments'], 1)


if __name__ == '__main__':
    unittest.main()
