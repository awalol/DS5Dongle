"""Host test of releasing held inputs when controller reports stop (requires g++ on PATH)."""
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class InputTimeoutTests(unittest.TestCase):
    def run_firmware(self, source):
        with tempfile.TemporaryDirectory() as directory:
            tmp = Path(directory)
            (tmp / "pico/platform").mkdir(parents=True)
            (tmp / "pico/platform/sections.h").write_text("#define __not_in_flash(name)\n")
            opcodes = re.findall(r"case (HCI_OPCODE_\w+):", (ROOT / "src/utils.h").read_text(encoding="utf-8"))
            (tmp / "hci_cmd.h").write_text("enum { " + ", ".join(opcodes) + " };\n")
            for name in ("bsp/board_api.h", "resample.h", "btstack_util.h", "hardware/clocks.h",
                         "hardware/vreg.h", "hardware/watchdog.h", "pico/cyw43_arch.h", "pico/time.h"):
                path = tmp / name
                path.parent.mkdir(exist_ok=True)
                path.touch()
            exe = tmp / "test.exe"
            # Drop unused USB control handlers in main.cpp and their SDK dependencies.
            subprocess.run(["g++", "-std=c++20", "-Wall", "-ffunction-sections", "-Wl,--gc-sections",
                            "-I", str(tmp), "-I", str(ROOT / "src"),
                            str(ROOT / "tests" / source), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True, timeout=5)

    def test_firmware(self):
        self.run_firmware("input_timeout_test.cpp")

    def test_busy_endpoint_at_timeout(self):
        self.run_firmware("input_retry_test.cpp")


if __name__ == "__main__":
    unittest.main()
