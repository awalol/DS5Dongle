import importlib.util
from pathlib import Path
import re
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

    def test_player_light_config(self):
        cfg = tool.unpack_config(bytes(tool.BODY_SIZE))
        self.assertEqual(cfg['player_light_battery'], 0)
        cfg.update(config_version=5, haptics_gain=1.0, audio_buffer_length=48, polling_rate_mode=3,
                   lightbar_red=23, player_light_battery=1)
        body = tool.pack_config(cfg)
        self.assertEqual(body[36:39], bytes([1, 1, 1]))
        self.assertEqual(tool.unpack_config(body), cfg)
        legacy = tool.unpack_config(body[:37].ljust(tool.BODY_SIZE, b'\x00'))
        self.assertEqual(legacy['player_light_battery'], 0)
        self.assertEqual(legacy['lightbar_red'], 23)
        cfg['player_light_battery'] = 2
        with self.assertRaises(ValueError):
            tool.pack_config(cfg)

    def test_host_reports(self):
        with tempfile.TemporaryDirectory() as directory:
            tmp = Path(directory)
            (tmp / 'pico/platform').mkdir(parents=True)
            (tmp / 'pico/platform/sections.h').write_text('#define __not_in_flash(name)\n')
            opcodes = re.findall(r'case (HCI_OPCODE_\w+):', (ROOT / 'src/utils.h').read_text(encoding='utf-8'))
            (tmp / 'hci_cmd.h').write_text('enum { ' + ', '.join(opcodes) + ' };\n')
            exe = tmp / 'test.exe'
            subprocess.run(['g++', '-std=c++20', '-Wall', '-I', str(tmp), '-I', str(ROOT / 'src'),
                            str(ROOT / 'tests/lightbar_test.cpp'), '-o', str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == '__main__':
    unittest.main()
