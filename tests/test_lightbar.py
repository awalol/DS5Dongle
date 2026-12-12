import importlib.util
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('config_tool', ROOT / 'tools/config_tool.py')
tool = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tool)


class LightbarTests(unittest.TestCase):
    def test_legacy_and_explicit_black(self):
        cfg = tool.unpack_config(bytes(tool.BODY_SIZE))
        cfg.update(config_version=5, haptics_gain=1.0, audio_buffer_length=48)
        self.assertEqual(tool.pack_config(cfg)[31:37], bytes([255, 215, 0, 0, 0, 1]))
        cfg.update(lightbar_red=0, lightbar_green=0, reset_light_on_exit=1, lock_light=1)
        self.assertEqual(tool.pack_config(cfg)[31:37], bytes([0, 0, 0, 1, 1, 1]))
        self.assertEqual(tool.unpack_config(tool.pack_config(cfg)), cfg)

    def test_host_reports(self):
        with tempfile.TemporaryDirectory() as directory:
            tmp = Path(directory)
            shutil.copyfile(ROOT / 'src/lightbar.h', tmp / 'lightbar.h')
            (tmp / 'utils.h').write_text('''
struct SetStateData {
    uint8_t AllowLedColor, ResetLights, LedRed, LedGreen, LedBlue;
};
''')
            exe = tmp / 'test.exe'
            subprocess.run(['g++', '-std=c++17', '-Wall', '-I', str(tmp), '-I', str(ROOT / 'src'),
                            str(ROOT / 'tests/lightbar_test.cpp'), '-o', str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == '__main__':
    unittest.main()
