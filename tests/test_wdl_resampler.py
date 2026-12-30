"""Host test of the firmware's WDL resampler wrapper and pinned WDL submodule."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
WDL = ROOT / "lib/WDL/WDL"


@unittest.skipUnless((WDL / "resample.cpp").is_file(), "run git submodule update --init lib/WDL")
class WdlResamplerTests(unittest.TestCase):
    def test_preallocation(self):
        with tempfile.TemporaryDirectory() as directory:
            exe = Path(directory) / "test.exe"
            subprocess.run(["g++", "-std=c++20", "-O2", "-DWDL_RESAMPLE_TYPE=float",
                            "-DWDL_RESAMPLE_NO_SSE", "-I", str(WDL),
                            str(ROOT / "tests/wdl_resampler_test.cpp"), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
