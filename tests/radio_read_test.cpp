// The real src/radio_read.cpp against a model of the radio chip: its memory, the
// 32 KB bus window, the ring of received packets and the interrupt.
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <random>
#include <vector>

#include "platform.h"
#include "radio_read.h"

using Packet = std::vector<uint8_t>;

cyw43_t cyw43_state{};
extern "C" {
struct {
    uint32_t host2bt_buf_addr, host2bt_in_addr, host2bt_out_addr;
    uint32_t bt2host_buf_addr, bt2host_in_addr, bt2host_out_addr;
} buf_info;
int __wrap_cyw43_btbus_read(uint8_t *buf, uint32_t max_buf_size, uint32_t *size);
void __wrap_cyw43_bluetooth_hci_process();
cybt_result_t __wrap_cybt_mem_write_idx(cybt_addr_idx_t, uint32_t, const uint8_t *, uint32_t);
}

constexpr uint32_t RING = 0x1000;
constexpr uint32_t MAX_PACKET = 1029; // what the SDK passes with HCI_ACL_PAYLOAD_SIZE 1021

// --- The chip ---
uint8_t ring[RING];
uint32_t pointers[2];          // in, out
uint32_t base;                 // of the shared memory
uint32_t window = 0x18000000;
uint32_t chip_out;             // the chip looks at our pointer when we toggle
bool interrupt, always_interrupts;
bool asleep;
std::deque<Packet> waiting;    // no room in the ring yet
std::vector<Packet> sent;
uint32_t transfers, toggles;
int bad_pointer_reads;         // so many of the next reads of the pointers go wrong
int nonsense_from;             // the pointers are nonsense from this read of them on, 0: never
uint8_t nonsense;              // each byte of them
int pointer_reads;
int bad_header_reads;          // the same for the start of a packet
uint32_t now_us;
uint32_t time_us_32() { return now_us; }
bool fail_payload;
uint8_t bad_header_bit;        // in the second byte of the length, or 0: all of it reads as zeros
std::function<void()> on_transfer;

uint8_t *memory(uint32_t addr, uint32_t len) {
    if (addr >= base + 0x1000 && addr + len <= base + 0x2000) return ring + (addr - base - 0x1000);
    assert(addr >= base + 0x2008 && addr + len <= base + 0x2010);
    return reinterpret_cast<uint8_t *>(pointers) + (addr - base - 0x2008);
}

void put(const uint8_t *data, uint32_t len) {
    for (uint32_t i = 0; i < len; i++) ring[(pointers[0] + i) % RING] = data[i];
    pointers[0] = (pointers[0] + len) % RING;
}

void deliver() {
    while (!waiting.empty()) {
        const Packet &p = waiting.front();
        const uint32_t used = (pointers[0] - chip_out) % RING;
        if (used + p.size() + 4 > RING) return;
        const bool was_empty = used == 0;
        put(p.data(), p.size());
        waiting.pop_front();
        if (always_interrupts || was_empty) interrupt = true;
    }
}

// A packet as it lies in the ring: length, type, data, padding.
Packet make(uint32_t length, uint8_t fill) {
    Packet p(4 + ((length + 3) & ~3u), 0xEE);
    p[0] = length & 0xFF, p[1] = length >> 8, p[2] = 0, p[3] = 2;
    for (uint32_t i = 0; i < length; i++) p[4 + i] = static_cast<uint8_t>(fill + i);
    return p;
}

void send(uint32_t length) {
    Packet p = make(length, static_cast<uint8_t>(sent.size() * 7));
    waiting.push_back(p);
    p.resize(4 + length);
    sent.push_back(p);
    deliver();
}

void transfer() {
    transfers++;
    if (on_transfer) on_transfer();
}

int cyw43_read_bytes(cyw43_int_t *self, uint32_t fn, uint32_t addr, size_t len, uint8_t *buf) {
    assert(fn == BACKPLANE_FUNCTION && len > 0 && len <= CYW43_BUS_MAX_BLOCK_SIZE);
    assert((addr & 0x8000) && (addr & 0x7fff) + len <= 0x8000);
    assert(self->cur_backplane_window == window);
    transfer();
    if (fail_payload && window + (addr & 0x7fff) == base + 0x1040) return -1;
    memcpy(buf, memory(window + (addr & 0x7fff), len), len);
    if (len == 64 && bad_header_reads > 0) {
        bad_header_reads--;
        buf[1] ^= bad_header_bit;
        if (bad_header_bit == 0) memset(buf, 0, len);
    }
    if (window + (addr & 0x7fff) == base + 0x2008 && ++pointer_reads >= nonsense_from && nonsense_from > 0) {
        memset(buf, nonsense, len);
    }
    if (window + (addr & 0x7fff) == base + 0x2008 && bad_pointer_reads > 0) {
        bad_pointer_reads--;
        buf[bad_pointer_reads % 2 ? 1 : 5] |= 0x40; // out of the ring, once "in", once "out"
    }
    return 0;
}

int cyw43_write_reg_u32(cyw43_int_t *, uint32_t, uint32_t reg, uint32_t value) {
    transfer();
    assert(window + (reg & 0x7fff) == base + 0x200C && value < RING);
    pointers[1] = value;
    return 0;
}

int cyw43_write_reg_u8(cyw43_int_t *, uint32_t, uint32_t reg, uint32_t value) {
    transfer();
    assert(value <= 0xff && reg >= 0x1000a && reg <= 0x1000c);
    const uint32_t shift = (reg - 0x1000a + 1) * 8;
    window = (window & ~(0xffu << shift)) | (value << shift);
    return 0;
}

int cybt_set_bt_awake(int) { return 0; }
int cybt_awake() {
    assert(window == 0x18000000);
    transfer();
    return !asleep;
}
void cyw43_delay_ms(uint32_t) { asleep = false; }

int cybt_toggle_bt_intr() {
    assert(window == 0x18000000);
    transfer();
    toggles++;
    chip_out = pointers[1];
    deliver();
    return 0;
}

// --- The rest of the SDK ---
std::vector<Packet> received;
int last_result;
std::function<void()> on_packet;

// The SDK only marks the work as pending; the loop runs later in the same poll.
bool pending;
extern "C" void __real_cyw43_bluetooth_hci_process() { pending = true; }

void read_loop() {
    constexpr uint8_t GUARD = 0xA5;
    alignas(4) static uint8_t buffer[MAX_PACKET + 8];
    for (;;) {
        memset(buffer, GUARD, sizeof(buffer));
        uint32_t size = 99;
        last_result = __wrap_cyw43_btbus_read(buffer, MAX_PACKET, &size);
        for (uint32_t i = MAX_PACKET; i < sizeof(buffer); i++) assert(buffer[i] == GUARD);
        if (last_result != 0 || size == 0) return;
        received.emplace_back(buffer, buffer + size);
        if (on_packet) on_packet();
    }
}

void poll() {
    radio_retry_task();
    if (interrupt) {
        interrupt = false;
        __wrap_cyw43_bluetooth_hci_process();
    }
    if (!pending) return;
    pending = false;
    pointer_reads = 0;
    read_loop();
    assert(window == 0x18000000);
}

void reset(uint32_t at = 0, uint32_t memory_base = 0x00068000) {
    base = memory_base;
    buf_info = {base, base + 0x2000, base + 0x2004, base + 0x1000, base + 0x2008, base + 0x200C};
    pointers[0] = pointers[1] = chip_out = at;
    interrupt = asleep = pending = false;
    always_interrupts = true;
    waiting.clear(), sent.clear(), received.clear();
    transfers = toggles = 0;
    bad_pointer_reads = bad_header_reads = 0;
    on_transfer = on_packet = nullptr;
}

void test_one_report() {
    reset();
    send(91);
    on_packet = [] {
        // Delivery follows the acknowledgement, before the final ring check.
        assert(toggles == 1 && window == 0x18000000 && pointer_reads == 1);
    };
    poll();
    assert(pointer_reads == 2);
    assert(received == sent && pointers[0] == pointers[1]);
    assert(toggles == 1 && !interrupt);
    printf("%u transfers for an input report\n", transfers);
    assert(transfers <= 20);

    // An interrupt without a packet.
    interrupt = true;
    poll();
    assert(received.size() == 1);
}

void test_every_length_and_position() {
    for (uint32_t length = 0; length <= 200; length++) {
        for (uint32_t at : {0u, 4u, 0xF00u, 0xFA0u, 0xFC0u, 0xFF8u, 0xFFCu}) {
            reset(at, length % 2 ? 0x00068000 : 0x0006E800); // the ring of the second one crosses a window
            send(length);
            send(length / 2 + 1);
            poll();
            assert(received == sent && pointers[0] == pointers[1]);
        }
    }
}

// The padding of the longest packet ends behind the buffer. It must not be written there, and
// the next packet has to start in the right place.
void test_longest_packets() {
    for (uint32_t length = MAX_PACKET - 12; length <= MAX_PACKET - 4; length++) {
        for (uint32_t at = 0; at < RING; at += 4) {
            reset(at, length % 2 ? 0x00068000 : 0x0006E800);
            send(length);
            send(91);
            poll();
            assert(received == sent && pointers[0] == pointers[1]);
        }
    }
}

void test_partial_packet() {
    reset();
    const Packet p = make(91, 1);
    put(p.data(), 40);
    interrupt = true;
    poll();
    assert(received.empty() && pointers[1] == 0);
    put(p.data() + 40, p.size() - 40);
    interrupt = true;
    poll();
    assert(received.size() == 1 && received[0].size() == 95 && memcmp(received[0].data(), p.data(), 95) == 0);
}

void test_impossible_length() {
    reset();
    const Packet p = make(MAX_PACKET - 3, 1);
    put(p.data(), 64);
    interrupt = true;
    poll();
    assert(last_result == -1 && received.empty());
}

void test_wrong_pointers() {
    // A few wrong answers from the bus: they are asked for again.
    for (const int wrong : {1, 2, 7}) {
        reset(0xF00);
        send(91);
        bad_pointer_reads = wrong;
        poll();
        assert(received == sent && pointers[0] == pointers[1]);
    }
    // The bus fails for longer: nothing is taken, nothing is written, and nothing is lost.
    reset(0xF00);
    send(91);
    bad_pointer_reads = 8;
    poll();
    assert(last_result == -1 && received.empty() && pointers[1] == 0xF00);
    send(20);
    poll();
    assert(received == sent && pointers[0] == pointers[1]);
}

// Without a retry the packet would stay in the ring, and a chip that raises an interrupt only
// for an empty ring would never call again.
void test_wrong_header() {
    for (const uint8_t bit : {0x40, 0x02, 0}) { // longer than the buffer, than what is there, or nothing
        reset();
        always_interrupts = false;
        send(91);
        bad_header_reads = 2;
        bad_header_bit = bit;
        poll();
        send(20);
        poll();
        assert(received == sent);
    }
}

static void test_deferred_reads() {
    for (int failures : {2, 7, 8, 9, 16}) {
        reset();
        now_us = 0xffffff80; // wrap during the first deferred retry
        always_interrupts = false;
        send(91);
        bad_header_reads = failures;
        bad_header_bit = 0;
        poll();
        if (failures >= 8) {
            assert(!interrupt && received.empty() && pointers[1] == 0 && toggles == 0);
            const auto before = transfers;
            for (int i = 0; i < 100; ++i) poll();
            assert(before == transfers);
        } else assert(received == sent);
        send(20);
        for (int i = 0; i < 10; ++i) {
            now_us += 250;
            poll();
        }
        assert(received == sent && pointers[0] == pointers[1] && toggles == 2);
    }
    reset();
    always_interrupts = false;
    send(91);
    bad_header_reads = 100000;
    for (int i = 0; i < 1000; ++i) {
        now_us += 100;
        poll();
    }
    assert(received.empty() && pointers[1] == 0 && toggles == 0 && !interrupt);
    assert(bad_header_reads >= 100000 - 16 * 8); // bounded work over 100 ms
    bad_header_reads = 0;
    now_us += 16000;
    poll();
    assert(received == sent && toggles == 1);
    reset();
    send(91);
    fail_payload = true;
    poll();
    assert(received.empty() && !toggles && !pointers[1]);
    fail_payload = false;
    now_us += 250;
    poll();
    assert(received == sent);
    reset();
    send(0); // zero length with a real HCI type is not a failed bus read
    poll();
    assert(received == sent && toggles == 1);
}

// The ring holds as much as the wrong length asks for, but the buffer does not.
void test_wrong_header_of_a_full_ring() {
    reset();
    always_interrupts = false;
    for (int i = 0; i < 12; i++) send(91);
    bad_header_reads = 2;
    bad_header_bit = 0x04;
    poll();
    send(20);
    poll();
    assert(received == sent);
}

// The rest of a packet arrives while its start is read: nobody has to call again. It is not
// taken before that, also at the end of the ring and with nonsense from the bus.
void test_rest_arrives_late() {
    const Packet p = make(91, 1);
    for (const uint32_t at : {0u, 0x800u, 0xFC0u, 0xFF0u}) {
        for (const int wrong : {-1, 0xFF, 0}) { // 0 is what a failed read gives
            for (uint32_t when = 1; when < 30; when++) {
                reset(at);
                memset(ring, 0xEE, sizeof(ring));
                put(p.data(), 40);
                interrupt = true;
                on_transfer = [&] {
                    if (transfers == when) put(p.data() + 40, p.size() - 40);
                };
                nonsense_from = wrong >= 0 ? 2 : 0;
                nonsense = static_cast<uint8_t>(wrong);
                poll();
                assert(received.size() == 1 || wrong >= 0 || when > 15);
                nonsense_from = 0;
                interrupt = true;
                poll();
                assert(received.size() == 1 && memcmp(received[0].data(), p.data(), 95) == 0);
            }
        }
    }
}

void test_waits_until_awake() {
    reset();
    send(91);
    asleep = true;
    poll();
    assert(received == sent);
}

// The packet handler may poll again while it waits for an answer from the radio.
void test_nested_poll() {
    reset();
    bool nested = false;
    on_packet = [&] {
        if (nested) return;
        nested = true;
        send(20);
        poll();
        assert(received.size() == 2);
    };
    send(91);
    poll();
    assert(received == sent);
}

// Packets arrive during any bus transfer. None may be lost or left behind, also
// when the chip raises an interrupt only for a ring it knows to be empty.
void test_arrivals_at_any_time(uint32_t seed) {
    std::mt19937 random(seed);
    reset((random() % (RING / 4)) * 4, random() % 2 ? 0x00068000 : 0x0006E800);
    always_interrupts = random() % 2;
    const uint32_t every = 1 + random() % 40;
    int left = 60;
    bool busy = false;
    on_transfer = [&] {
        if (busy || left == 0 || random() % every != 0) return;
        busy = true;
        left--;
        send(random() % 8 == 0 ? random() % 1000 : 91);
        busy = false;
    };
    send(91);
    for (int i = 0; i < 2000; i++) {
        poll();
        if (!interrupt && left > 0) {
            left--;
            send(91);
        }
    }
    assert(left == 0 && waiting.empty());
    assert(received == sent && pointers[0] == pointers[1]);
}

uint8_t outbound[RING];
unsigned blocks, sdk_writes;
int fail_block;

int cyw43_write_bytes(cyw43_int_t *self, uint32_t fn, uint32_t addr, size_t len, const uint8_t *buf) {
    assert(self->cur_backplane_window == window && fn == BACKPLANE_FUNCTION);
    assert(len > 0 && len <= CYW43_BUS_MAX_BLOCK_SIZE && (addr & 0x8000));
    assert((addr & 0xfff) + len <= 0x1000);
    const uint32_t physical = window + (addr & 0x7fff);
    assert(physical >= base && physical + len <= base + RING);
    transfer();
    if (static_cast<int>(++blocks) == fail_block) return -1;
    memcpy(outbound + (physical - base), buf, len);
    return 0;
}

extern "C" cybt_result_t __real_cybt_mem_write_idx(
        cybt_addr_idx_t idx, uint32_t offset, const uint8_t *buf, uint32_t len) {
    assert(window == 0x18000000 && idx == H2B_BUF_ADDR_IDX && offset + len <= RING);
    ++sdk_writes;
    memcpy(outbound + offset, buf, len);
    return CYBT_SUCCESS;
}

void test_writes() {
    alignas(4) uint8_t data[1032];
    for (unsigned i = 0; i < sizeof data; ++i) data[i] = static_cast<uint8_t>(i * 7);
    for (auto addr : {0x68000u, 0x6ff80u}) {
        reset(0, addr);
        // One 560-byte span should need only nine data blocks and
        // at most two changes of the three window registers.
        if (addr == 0x68000u) {
            assert(__wrap_cybt_mem_write_idx(H2B_BUF_ADDR_IDX, 0, data, 560) == CYBT_SUCCESS);
            assert(blocks == 9 && sdk_writes == 0 && transfers <= 15);
        }
        for (auto len : {4u, 64u, 68u, 92u, 156u, 412u, 560u, 1032u}) {
            for (unsigned off = 0; off + len <= RING; off += 4) {
                for (int fail : {0, 2}) {
                    memset(outbound, 0x55, sizeof outbound);
                    blocks = sdk_writes = 0;
                    fail_block = fail;
                    assert(__wrap_cybt_mem_write_idx(H2B_BUF_ADDR_IDX, off, data, len) == CYBT_SUCCESS);
                    assert(window == 0x18000000);
                    assert(sdk_writes == unsigned(len <= 64 || fail));
                    assert(memcmp(outbound + off, data, len) == 0);
                    if (off) assert(outbound[off - 1] == 0x55);
                    if (off + len < RING) assert(outbound[off + len] == 0x55);
                }
            }
        }
        assert(__wrap_cybt_mem_write_idx(H2B_BUF_ADDR_IDX, 0, nullptr, 68) == CYBT_ERR_BADARG);
        assert(__wrap_cybt_mem_write_idx(H2B_BUF_ADDR_IDX, 0, data, 0) == CYBT_ERR_BADARG);
        assert(__wrap_cybt_mem_write_idx(B2H_BUF_ADDR_IDX, 0, data, 68) == CYBT_ERR_BADARG);
        assert(__wrap_cybt_mem_write_idx(H2B_BUF_ADDR_IDX, RING - 4, data, 8) == CYBT_ERR_BADARG);
        assert(__wrap_cybt_mem_write_idx(H2B_BUF_ADDR_IDX, ~0u, data, 128) == CYBT_ERR_BADARG);
        assert(__wrap_cybt_mem_write_idx(H2B_BUF_ADDR_IDX, 0, data + 1, 4) == CYBT_ERR_BADARG);
    }
}

int main() {
    test_writes();
    test_one_report();
    test_every_length_and_position();
    test_longest_packets();
    test_partial_packet();
    test_impossible_length();
    test_wrong_pointers();
    test_wrong_header();
    test_deferred_reads();
    test_wrong_header_of_a_full_ring();
    test_rest_arrives_late();
    test_waits_until_awake();
    test_nested_poll();
    for (uint32_t seed = 0; seed < 3000; seed++) test_arrivals_at_any_time(seed);
    puts("ok");
}
