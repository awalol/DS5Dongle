"""Exercise the firmware microphone interpolator with signed overflow checks."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class ElasticTests(unittest.TestCase):
    def test_interpolation(self):
        with tempfile.TemporaryDirectory() as directory:
            tmp = Path(directory)
            (tmp / "pico.h").write_text("#define __not_in_flash_func(name) name\n")
            exe = tmp / "test.exe"
            subprocess.run(["g++", "-std=c++20", "-O2", "-fsanitize=signed-integer-overflow",
                            "-fno-sanitize-recover=all", "-I", str(tmp),
                            str(ROOT / "tests/elastic_test.cpp"), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
