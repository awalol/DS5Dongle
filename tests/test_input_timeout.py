"""Host test of releasing held inputs when controller reports stop (requires g++ on PATH)."""
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class InputTimeoutTests(unittest.TestCase):
    def test_firmware(self):
        with tempfile.TemporaryDirectory() as directory:
            tmp = Path(directory)
            (tmp / "pico/platform").mkdir(parents=True)
            (tmp / "pico/platform/sections.h").write_text("#define __not_in_flash(name)\n")
            opcodes = re.findall(r"case (HCI_OPCODE_\w+):", (ROOT / "src/utils.h").read_text(encoding="utf-8"))
            (tmp / "hci_cmd.h").write_text("enum { " + ", ".join(opcodes) + " };\n")
            exe = tmp / "test.exe"
            subprocess.run(["g++", "-std=c++20", "-Wall", "-I", str(tmp), "-I", str(ROOT / "src"),
                            str(ROOT / "tests/input_timeout_test.cpp"), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
