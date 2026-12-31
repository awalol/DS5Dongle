"""Exercise the firmware's audio report headers across speaker transitions."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r'''
#include <cassert>
#include <cstdint>
#include <cstring>

#define __not_in_flash_func(name) name
#define DISABLE_SPEAKER_PROC 0
struct Config_body {
    uint8_t mic_select = 0, speaker_select = 0, audio_buffer_length = 48;
};
Config_body get_config() { return {}; }
bool mic_active, plug_headset;
uint8_t packetCounter, reportSeqCounter, expected;
unsigned reports;

bool bt_write(const uint8_t *p, uint16_t) {
    assert(p[0] == 0x32 || p[0] == 0x36 || p[0] == 0x39);
    const unsigned offset = p[0] == 0x32 ? 7 : p[0] == 0x36 ? 10 : 9;
    assert(p[offset] == expected);
    ++reports;
    return true;
}
#include "senders.inc"

int main() {
    uint8_t haptics[2 * SAMPLE_SIZE]{}, speaker[2 * SPEAKER_OPUS_SIZE]{};
    for (unsigned frames = 1; frames <= 2; ++frames) {
        for (unsigned start = 0; start < 256; ++start) {
            packetCounter = expected = start;
            for (unsigned i = 0; i < 5; ++i) {
                if (i < 2 || i == 4) audio_send_haptics_only(haptics, frames == 2);
                else if (frames == 2) audio_send_double(haptics, speaker);
                else audio_send_single(haptics, speaker);
                expected += frames;
                assert(packetCounter == expected);
            }
        }
    }
    assert(reports == 2 * 256 * 5);
}
'''


class AudioCounterTests(unittest.TestCase):
    def test_speaker_transitions(self):
        source = (ROOT / "src/audio.cpp").read_text(encoding="utf-8")
        # Build only the three packet writers, without the Pico SDK or codecs.
        constants = source[source.index("#define SAMPLE_SIZE"):source.index("#define MIC_CHANNELS")]
        start = source.index("static void __not_in_flash_func(audio_send_single)")
        end = source.index("\n}", source.index("static void __not_in_flash_func(audio_send_haptics_only)"))
        with tempfile.TemporaryDirectory() as directory:
            tmp = Path(directory)
            (tmp / "senders.inc").write_text(constants + source[start:end + 2], encoding="utf-8")
            (tmp / "main.cpp").write_text(HARNESS, encoding="utf-8")
            exe = tmp / "test.exe"
            subprocess.run(["g++", "-std=c++17", str(tmp / "main.cpp"), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], cwd=tmp, check=True, timeout=5)


if __name__ == "__main__":
    unittest.main()
