"""Host test of the ring transfers to and from the radio chip.

Compiles the real radio_read.cpp against a model of the chip:
python3 tests/test_radio_read.py (requires g++ on PATH).
"""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

PLATFORM = r'''#pragma once
#include <cstddef>
#include <cstdint>
#define __not_in_flash_func(name) name
#define BTSDIO_FWBUF_SIZE 0x1000
#define CYW43_BUS_MAX_BLOCK_SIZE 64
#define BACKPLANE_FUNCTION 1
struct cyw43_int_t { uint32_t cur_backplane_window = 0x18000000; };
struct cyw43_t { cyw43_int_t cyw43_ll; };
extern cyw43_t cyw43_state;
enum cybt_addr_idx_t { H2B_BUF_ADDR_IDX, B2H_BUF_ADDR_IDX };
enum cybt_result_t { CYBT_SUCCESS, CYBT_ERR_BADARG };
int cyw43_write_bytes(cyw43_int_t *self, uint32_t fn, uint32_t addr, size_t len, const uint8_t *buf);
int cyw43_read_bytes(cyw43_int_t *self, uint32_t fn, uint32_t addr, size_t len, uint8_t *buf);
int cyw43_write_reg_u8(cyw43_int_t *self, uint32_t fn, uint32_t reg, uint32_t value);
int cyw43_write_reg_u32(cyw43_int_t *self, uint32_t fn, uint32_t reg, uint32_t value);
int cybt_set_bt_awake(int value);
int cybt_awake();
int cybt_toggle_bt_intr();
void cyw43_delay_ms(uint32_t ms);
uint32_t time_us_32();
'''

HEADERS = ("pico.h", "cybt_shared_bus_driver.h",
           "cyw43.h", "cyw43_internal.h")


class RadioReadTests(unittest.TestCase):
    def test_against_the_chip_model(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "platform.h").write_text(PLATFORM)
            for name in HEADERS:
                path = root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                # Some are included inside extern "C".
                path.write_text('#pragma once\nextern "C++" {\n#include "platform.h"\n}\n')
            exe = root / "test"
            built = subprocess.run(
                ["g++", "-std=c++20", "-g", "-O1", "-Wall", "-Wextra", "-fsanitize=address,undefined",
                 "-fno-sanitize-recover=all", "-I", str(root),
                 "-I", str(ROOT / "src"), str(ROOT / "src/radio_read.cpp"), str(ROOT / "tests/radio_read_test.cpp"),
                 "-o", str(exe)], capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stderr[-4000:])
            self.assertNotIn("warning:", built.stderr)
            ran = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr[-3000:])
            self.assertTrue(ran.stdout.endswith("ok\n"))


if __name__ == "__main__":
    unittest.main()
