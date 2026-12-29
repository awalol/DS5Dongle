#pragma once

// Feed the two words that would go out on SPI into the same radio model
// as the SDK register writes. Check FIFO framing, CS, pin turn-around and
// the wait for the end of the last bit. This doesn't model electrical timing.
#include <cassert>

using uint = unsigned;
constexpr uint PIO_FDEBUG_TXSTALL_LSB = 24;
constexpr uint spi_gap01_sample0_offset_lp1_end = 2;
constexpr uint sm = 2, program = 11, stall_bit = 1u << (PIO_FDEBUG_TXSTALL_LSB + sm);
constexpr uint pio_pindirs = 4, pio_x = 1, pio_pins = 0, pio_null = 3, clk_sys = 5;

struct MockPio {
    struct {
        uint32_t bits = stall_bit;
        void operator=(uint32_t mask) { assert(mask == stall_bit); bits &= ~mask; }
        operator uint32_t() const { return bits; }
    } fdebug;
    bool selected, output, enabled, waiting, delay;
    bool wrapped, restarted, at_start, low; // redone for every write
    uint words, writes;
    uint32_t fifo[3];
};
using PIO = MockPio *;
inline MockPio spi{};

inline uint pio_encode_set(uint dst, uint v) { assert(dst == pio_pindirs); return 100 + v; }
inline uint pio_encode_out(uint dst, uint n) { assert(dst == pio_x && n == 32); return 102; }
inline uint pio_encode_mov(uint dst, uint src) { assert(dst == pio_pins && src == pio_null); return 103; }
inline uint pio_encode_jmp(uint offset) { assert(offset == program); return offset; }
inline void pio_sm_exec(PIO pio, uint index, uint instr) {
    assert(pio == &spi && index == sm && !spi.enabled && spi.selected);
    if (instr == 100 || instr == 101) spi.output = instr == 101;
    if (instr == 102) assert(spi.restarted && spi.words == 1 && spi.fifo[0] == 63);
    if (instr == 103) spi.low = true;
    if (instr == program) spi.at_start = true;
}
inline void pio_sm_set_wrap(PIO, uint, uint bottom, uint top) {
    assert(bottom == program && top == program + 1);
    spi.wrapped = true;
}
inline void pio_sm_clear_fifos(PIO, uint) { spi.words = 0; }
inline void pio_sm_restart(PIO, uint) { spi.restarted = true; }
inline void pio_sm_clkdiv_restart(PIO, uint) {}
inline void pio_sm_put(PIO, uint, uint32_t data) {
    assert(spi.words < 3 && !spi.enabled);
    spi.fifo[spi.words++] = data;
}
inline void pio_sm_set_enabled(PIO, uint, bool enabled) {
    assert(spi.selected && !spi.waiting);
    if (enabled) {
        assert(spi.output && spi.words == 3 && !(spi.fdebug & stall_bit));
        assert(spi.wrapped && spi.restarted && spi.at_start);
        spi.waiting = true;
    }
    spi.enabled = enabled;
}
inline void tight_loop_contents() {
    assert(spi.waiting && spi.enabled);
    spi.waiting = false;
    spi.fdebug.bits |= stall_bit;
}
inline void gpio_put(uint pin, bool high) {
    assert(pin == CYW43_PIN_WL_CS && spi.selected == high && !spi.delay);
    spi.selected = !high;
    if (!high) {
        spi.wrapped = spi.restarted = spi.at_start = spi.low = false;
        return;
    }
    assert(spi.low && !spi.enabled && !spi.waiting && !spi.output && (spi.fdebug & stall_bit));
    const uint32_t cmd = __builtin_bswap32(spi.fifo[1]);
    const uint32_t value = __builtin_bswap32(spi.fifo[2]);
    assert((cmd >> 28) == 0xd); // write, increment, backplane
    const uint32_t reg = (cmd >> 11) & 0x1ffff;
    auto *bus = &cyw43_state.cyw43_ll;
    if ((cmd & 0x7ff) == 1) cyw43_write_reg_u8(bus, BACKPLANE_FUNCTION, reg, value);
    else {
        assert((cmd & 0x7ff) == 4 && (reg & 0x8000));
        cyw43_write_reg_u32(bus, BACKPLANE_FUNCTION, reg, value);
    }
    ++spi.writes;
    spi.delay = true;
}
inline uint clock_get_hz(uint clock) { assert(clock == clk_sys); return 150'000'000; }
inline void busy_wait_at_least_cycles(uint cycles) {
    assert(spi.delay && cycles >= 15);
    spi.delay = false;
}
