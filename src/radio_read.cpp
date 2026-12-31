//
// Wrap the SDK's cyw43_btbus_read() and cybt_mem_write_idx() (see CMakeLists.txt).
//
// The SDK reads a packet from the ring in the radio chip in two parts, asks for the ring
// pointers before both, and moves the bus window to the ring and back around every access.
// Here the window stays on the ring for the whole packet.
//

#include <algorithm>
#include <cstdint>
#include <cstring>

#include "pico.h"
#include "radio_read.h"

extern "C" {
#include "cybt_shared_bus_driver.h"
#include "cyw43.h"
#include "cyw43_internal.h"

// cybt_fw_membuf_info_t in cybt_shared_bus_driver.c of SDK 2.3.1. The SDK does not export it.
extern struct {
    uint32_t host2bt_buf_addr;
    uint32_t host2bt_in_addr;
    uint32_t host2bt_out_addr;
    uint32_t bt2host_buf_addr;
    uint32_t bt2host_in_addr;
    uint32_t bt2host_out_addr;
} buf_info;

int __wrap_cyw43_btbus_read(uint8_t *buf, uint32_t max_buf_size, uint32_t *size);
cybt_result_t __real_cybt_mem_write_idx(cybt_addr_idx_t, uint32_t, const uint8_t *, uint32_t);
cybt_result_t __wrap_cybt_mem_write_idx(cybt_addr_idx_t, uint32_t, const uint8_t *, uint32_t);
void __real_cyw43_bluetooth_hci_process();
void __wrap_cyw43_bluetooth_hci_process();
}

namespace {

constexpr uint32_t RING_SIZE = BTSDIO_FWBUF_SIZE;
constexpr uint32_t HEADER_SIZE = 4;

// From the SDK's cyw43_ll.c, which does not export them.
constexpr uint32_t WINDOW_LOW = 0x1000a;
constexpr uint32_t WINDOW_MID = 0x1000b;
constexpr uint32_t WINDOW_HIGH = 0x1000c;
constexpr uint32_t WINDOW_MASK = 0x7fff;
constexpr uint32_t ACCESS_32_BIT = 0x8000;
constexpr uint32_t CHIPCOMMON = 0x18000000;

constexpr int AWAKE_ATTEMPTS = 300;
constexpr int READ_ATTEMPTS = 8;

// The SDK calls read again after dispatching the packet. Save the
// acknowledged read position for that call. RING_SIZE is not a position.
uint32_t check_out = RING_SIZE;

// The chip may only interrupt on an empty-to-nonempty transition. Return
// control to USB between batches of reads, even if the bus stays faulty.
uint32_t failed_at_us, retry_delay_us;

int defer_read(int result = 0) {
    failed_at_us = time_us_32();
    retry_delay_us = retry_delay_us ? std::min(retry_delay_us * 2, uint32_t{16'000}) : 250;
    return result;
}

cyw43_int_t *bus() {
    return reinterpret_cast<cyw43_int_t *>(&cyw43_state.cyw43_ll);
}

void __not_in_flash_func(set_window)(uint32_t addr) {
    cyw43_int_t *self = bus();
    addr &= ~WINDOW_MASK;
    const uint32_t changed = addr ^ self->cur_backplane_window;
    if (changed & 0xff000000) cyw43_write_reg_u8(self, BACKPLANE_FUNCTION, WINDOW_HIGH, addr >> 24);
    if (changed & 0x00ff0000) cyw43_write_reg_u8(self, BACKPLANE_FUNCTION, WINDOW_MID, (addr >> 16) & 0xff);
    if (changed & 0x0000ff00) cyw43_write_reg_u8(self, BACKPLANE_FUNCTION, WINDOW_LOW, (addr >> 8) & 0xff);
    self->cur_backplane_window = addr;
}

bool __not_in_flash_func(read_memory)(uint32_t addr, uint8_t *dst, uint32_t len) {
    while (len > 0) {
        const uint32_t offset = addr & WINDOW_MASK;
        const uint32_t part = std::min({len, uint32_t{CYW43_BUS_MAX_BLOCK_SIZE}, WINDOW_MASK + 1 - offset});
        set_window(addr);
        if (cyw43_read_bytes(bus(), BACKPLANE_FUNCTION, offset | ACCESS_32_BIT, part, dst) != 0)
            return false;
        addr += part;
        dst += part;
        len -= part;
    }
    return true;
}

bool __not_in_flash_func(read_ring)(uint32_t at, uint8_t *dst, uint32_t len) {
    at %= RING_SIZE;
    const uint32_t part = std::min(len, RING_SIZE - at);
    return read_memory(buf_info.bt2host_buf_addr + at, dst, part) &&
           read_memory(buf_info.bt2host_buf_addr, dst + part, len - part);
}

struct Ring {
    uint32_t in;   // where the chip writes next
    uint32_t out;  // where we read next
};

Ring __not_in_flash_func(read_pointers)() {
    Ring ring;
    static_assert(sizeof(ring) == 8);
    if (!read_memory(buf_info.bt2host_in_addr, reinterpret_cast<uint8_t *>(&ring), sizeof(ring)))
        return {RING_SIZE, RING_SIZE};
    return ring;
}

// A wrong pointer that is written back would break the ring for good.
bool plausible(const Ring &ring) {
    return ring.in < RING_SIZE && ring.out < RING_SIZE;
}

void __not_in_flash_func(wait_awake)() {
    cybt_set_bt_awake(true);
    for (int i = 0; i < AWAKE_ATTEMPTS && !cybt_awake(); i++) cyw43_delay_ms(1);
}

} // namespace

void radio_retry_task() {
    if (retry_delay_us && time_us_32() - failed_at_us >= retry_delay_us) {
        failed_at_us = time_us_32();
        // Like an IRQ, only mark the SDK data source pending. Never dispatch
        // another packet recursively from inside the failed read.
        __wrap_cyw43_bluetooth_hci_process();
    }
}

// A speaker report takes nine blocking writes. Keep the bus window
// across the blocks of one contiguous span. The SDK still owns ring
// space, wrap, padding, the write pointer and the interrupt.
cybt_result_t __not_in_flash_func(__wrap_cybt_mem_write_idx)(
        cybt_addr_idx_t idx, uint32_t offset, const uint8_t *data, uint32_t len) {
    if (idx != H2B_BUF_ADDR_IDX || offset >= RING_SIZE || len == 0 || len > RING_SIZE - offset ||
        data == nullptr || (reinterpret_cast<uintptr_t>(data) & 3u)) return CYBT_ERR_BADARG;
    if (len <= CYW43_BUS_MAX_BLOCK_SIZE)
        return __real_cybt_mem_write_idx(idx, offset, data, len);

    uint32_t addr = buf_info.host2bt_buf_addr + offset;
    for (uint32_t done = 0; done < len;) {
        // Match cybt_mem_write's 4 KiB pages. This also splits at 32 KiB windows.
        const uint32_t part = std::min({len - done, uint32_t{CYW43_BUS_MAX_BLOCK_SIZE},
                                        0x1000u - (addr & 0xfffu)});
        set_window(addr);
        if (cyw43_write_bytes(bus(), BACKPLANE_FUNCTION, (addr & WINDOW_MASK) | ACCESS_32_BIT,
                              part, data + done) != 0) {
            // The caller advances the pointer even on error. Retry the
            // entire unpublished span through the SDK before returning.
            set_window(CHIPCOMMON);
            return __real_cybt_mem_write_idx(idx, offset, data, len);
        }
        addr += part;
        done += part;
    }
    set_window(CHIPCOMMON);
    return CYBT_SUCCESS;
}

int __not_in_flash_func(__wrap_cyw43_btbus_read)(uint8_t *buf, uint32_t max_buf_size, uint32_t *size) {
    *size = 0;
    if (check_out != RING_SIZE) {
        const bool empty = read_pointers().in == check_out;
        check_out = RING_SIZE;
        set_window(CHIPCOMMON);
        if (empty) return 0;
    }
    wait_awake();
    Ring ring = read_pointers();
    for (int i = 1; i < READ_ATTEMPTS && !plausible(ring); i++) ring = read_pointers();
    if (!plausible(ring)) {
        set_window(CHIPCOMMON);
        return defer_read(-1);
    }
    uint32_t available = (ring.in - ring.out) % RING_SIZE;
    if (available < HEADER_SIZE) {
        set_window(CHIPCOMMON);
        if (available) return defer_read();
        retry_delay_us = 0;
        cybt_toggle_bt_intr();
        return 0;
    }

    const uint32_t first = std::min({available, max_buf_size & ~3u, uint32_t{CYW43_BUS_MAX_BLOCK_SIZE}});
    uint32_t length = 0, total = 0;
    // A transfer can go wrong, so read an unlikely length again before giving up. A failed one
    // reads as zeros, and an empty packet would put this side out of step with the packets.
    for (int i = 0; i < READ_ATTEMPTS; i++) {
        if (!read_ring(ring.out, buf, first)) {
            set_window(CHIPCOMMON);
            return defer_read();
        }
        length = buf[0] | (buf[1] << 8) | (buf[2] << 16);
        total = HEADER_SIZE + ((length + 3) & ~3u);
        if (length > 0 && length <= max_buf_size - HEADER_SIZE && total <= available) break;
        // Or the rest of the packet was still on its way.
        const Ring now = read_pointers();
        if (plausible(now) && now.out == ring.out) available = (now.in - ring.out) % RING_SIZE;
    }
    if (length == 0 && buf[3] == 0) {
        // No length AND no HCI type. Never acknowledge these four bytes.
        set_window(CHIPCOMMON);
        return defer_read();
    }
    if (length > max_buf_size - HEADER_SIZE) {
        set_window(CHIPCOMMON);
        return defer_read(-1);
    }
    if (total > available) {
        // Not all of it is there yet, so leave it in the ring.
        set_window(CHIPCOMMON);
        return defer_read();
    }
    const uint32_t direct = std::min(total, max_buf_size & ~3u);
    if (direct > first && !read_ring(ring.out + first, buf + first, direct - first)) {
        set_window(CHIPCOMMON);
        return defer_read();
    }
    if (total > direct) {
        // The padding of the longest packet does not fit into the buffer.
        uint8_t last_word[4];
        if (!read_ring(ring.out + direct, last_word, sizeof(last_word))) {
            set_window(CHIPCOMMON);
            return defer_read();
        }
        memcpy(buf + direct, last_word, HEADER_SIZE + length - direct);
    }

    const uint32_t out = (ring.out + total) % RING_SIZE;
    retry_delay_us = 0;
    set_window(buf_info.bt2host_out_addr);
    cyw43_write_reg_u32(bus(), BACKPLANE_FUNCTION, (buf_info.bt2host_out_addr & WINDOW_MASK) | ACCESS_32_BIT, out);
    set_window(CHIPCOMMON);
    cybt_toggle_bt_intr();

    // Still check for arrivals after the toggle, but let the input
    // callback submit to USB before doing that last round trip.
    check_out = out;
    *size = HEADER_SIZE + length;
    return 0;
}

void __not_in_flash_func(__wrap_cyw43_bluetooth_hci_process)() {
    // A packet handler that polls while it waits runs this loop nested, with new packets in
    // the ring. It must not trust what the outer read has found.
    check_out = RING_SIZE;
    __real_cyw43_bluetooth_hci_process();
}
