"""Dock event configuration and real TinyUSB HID descriptor combinations."""
import importlib.util
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch
from contextlib import redirect_stdout
from io import StringIO

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('config_tool', ROOT / 'tools/config_tool.py')
tool = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tool)
with patch.dict(sys.modules, config_tool=tool):
    spec = importlib.util.spec_from_file_location('dock_events', ROOT / 'tools/dock_events.py')
    reader = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(reader)


class DockEventsTests(unittest.TestCase):
    def test_listener(self):
        hid = Mock()
        hid.enumerate.return_value = [
            dict(product_id=0x0ce6, usage_page=1, usage=5, path=b'gamepad'),
            dict(product_id=0x0ce6, usage_page=0xff31, usage=0x74, path=b'dock'),
        ]
        device = hid.device.return_value
        device.get_input_report.side_effect = OSError('old firmware')
        dock = bytes.fromhex('fc 01 01 00 01 00 00 00')
        undock = bytes.fromhex('fc 01 00 00 02 01 00 00')
        device.read.side_effect = [dock, dock, [3] * 6, [1, 0, 0], undock[:-1],
                                   [0xfc, 2, *undock[2:]], undock, OSError()]
        output = StringIO()
        with redirect_stdout(output), self.assertRaises(OSError):
            reader.listen(hid)
        device.open_path.assert_called_once_with(b'dock')
        self.assertEqual(output.getvalue().splitlines(), ['1 DOCKED', '258 UNDOCKED'])
        device.close.assert_called_once()
        device.send_feature_report.assert_not_called()
        device.get_feature_report.assert_not_called()

    def test_reconnect_after_keyboard_profile(self):
        hid = Mock()
        dock = dict(product_id=0x0ce6, usage_page=0xff31, usage=0x74, path=b'dock')
        hid.enumerate.side_effect = [[], [dock], [], [dock]]
        device = hid.device.return_value
        event = bytes.fromhex('fc 01 02 00 01 00 00 00')
        device.get_input_report.side_effect = [event, bytes(8)]
        device.read.side_effect = [event, OSError(), event, event, KeyboardInterrupt()]
        output = StringIO()
        with patch.object(reader.time, 'sleep'), redirect_stdout(output), self.assertRaises(KeyboardInterrupt):
            reader.follow(hid)
        self.assertEqual(output.getvalue().splitlines(), ['1 RECONNECTED'] * 2)
        self.assertEqual(device.close.call_count, 2)
        self.assertIsNone(reader.decode(bytes.fromhex('fc 01 03 00 01 00 00 00')))
        self.assertIsNone(reader.decode(bytes.fromhex('fc 01 02 01 01 00 00 00')))
        self.assertIsNone(reader.recent_reconnect(object()))
        device.get_input_report.side_effect = [bytes.fromhex('fc 01 01 00 02 00 00 00')]
        self.assertIsNone(reader.recent_reconnect(device))

    def test_v5_body(self):
        cfg = tool.unpack_config(bytes(tool.BODY_SIZE))
        self.assertEqual(cfg['dock_events'], 0)
        cfg.update(config_version=5, haptics_gain=1.0, audio_buffer_length=48)
        self.assertEqual(tool.pack_config(cfg)[41:], b'\x00\x01')
        cfg['dock_events'] = 1
        body = tool.pack_config(cfg)
        self.assertEqual(body[41:], b'\x01\x01')
        self.assertEqual(tool.unpack_config(body), cfg)
        self.assertFalse(tool.unpack_config(body[:42] + b'\x00')['dock_events'])
        cfg['dock_events'] = 2
        with self.assertRaises(ValueError):
            tool.pack_config(cfg)

    def test_hid_profiles(self):
        sdk = Path(os.environ.get('PICO_SDK_PATH', ROOT / 'pico-sdk'))
        tinyusb = sdk / 'lib/tinyusb/src'
        if not (tinyusb / 'tusb.h').is_file():
            self.skipTest('Set PICO_SDK_PATH to test with TinyUSB headers')
        with tempfile.TemporaryDirectory() as directory:
            tmp = Path(directory)
            (tmp / 'bsp').mkdir()
            (tmp / 'bsp/board_api.h').write_text(
                '#include <cstdint>\ninline int board_usb_get_serial(uint16_t*, int) { return 0; }\n')
            for serial in (0, 1):
                with self.subTest(serial=serial):
                    exe = tmp / 'profiles.exe'
                    subprocess.run([
                        'g++', '-std=c++20', '-DENABLE_WAKE_HID', f'-DENABLE_SERIAL={serial}',
                        '-DCFG_TUSB_MCU=OPT_MCU_NONE', '-DTUP_DCD_ENDPOINT_MAX=16',
                        '-I', str(tmp), '-I', str(ROOT / 'src'), '-isystem', str(tinyusb),
                        str(ROOT / 'tests/usb_dock_test.cpp'), '-o', str(exe),
                    ], check=True)
                    subprocess.run([str(exe)], check=True, timeout=5)


if __name__ == '__main__':
    unittest.main()
