"""Host test of the ACL packet policy (requires g++ on PATH)."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class AclPacketPolicyTests(unittest.TestCase):
    def test_output_load(self):
        with tempfile.TemporaryDirectory() as directory:
            exe = Path(directory) / "test.exe"
            subprocess.run(["g++", "-std=c++20", "-Wall", "-Wextra", "-I", str(ROOT / "src"),
                            str(ROOT / "tests/acl_packet_policy_test.cpp"), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
