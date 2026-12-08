import os
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import gro2_persistent_soak


class ProcessDiskIOTest(unittest.TestCase):
    def test_linux_io_parser_reads_kernel_byte_counters(self):
        self.assertEqual(
            gro2_persistent_soak.parse_linux_process_io(
                "rchar: 100\nwchar: 200\nread_bytes: 4096\nwrite_bytes: 8192\n"
            ),
            (4096, 8192),
        )

    def test_linux_io_parser_rejects_incomplete_counters(self):
        self.assertIsNone(
            gro2_persistent_soak.parse_linux_process_io("read_bytes: 12\n")
        )

    def test_current_process_has_disk_io_counters(self):
        counters = gro2_persistent_soak.process_disk_io_bytes(os.getpid())
        self.assertIsNotNone(counters)
        self.assertEqual(len(counters), 2)
        self.assertTrue(all(isinstance(value, int) and value >= 0
                            for value in counters))


if __name__ == "__main__":
    unittest.main()
