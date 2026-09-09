// Run the actual dispatcher against scripted ISA cycles and the PicoMEM2
// FIFO protocol. Use the assembled firmware header for the pins/program.
#include <cstdio>
#include <tuple>
#include <vector>

#define PICOGRAPH_BOARD_PICOMEM2 1
#define PICOGRAPH_MUX_V2 1
#define PICOGRAPH_PIO_NEEDS_INVALID_CYCLE 0
#include "../src/hw/picograph_bus.cpp"

namespace {

struct Frame {
    uint32_t cycle;
    uint32_t address;
    uint8_t data;
    bool wait;
    bool early_wait;
    bool read = false;
    bool write = false;
    bool snoop = false;
    bool active = true;
    bool handled = true;
    bool ended = false;
    bool saw_read = false;
    bool saw_write = false;
    bool saw_active = false;
    bool saw_data = false;
};

enum class Phase { Delay, Go, Command, Data, Completion };
struct Finished {};
std::vector<Frame> frames;
size_t frame_index;
Phase phase = Phase::Delay;
bool wait_asserted;
bool address_read;
unsigned gpio_reads;
using Snoop = std::tuple<bool, uint32_t, uint8_t>;
std::vector<Snoop> snoops;

Frame &current() { return frames.at(frame_index); }

uint32_t control_snapshot() {
    return (current().cycle << 28) | (((current().address >> 12) & 0xffu) << 20);
}

void complete() {
    ++frame_index;
    phase = Phase::Delay;
}

void check_callback(uint32_t address) {
    assert(address == current().address);
    assert(wait_asserted == current().wait);
    assert(!current().ended);
}

bool io_read(uint16_t port, uint8_t *data) {
    check_callback(port);
    assert(current().read && !current().saw_read);
    current().saw_read = true;
    *data = current().data;
    return current().handled;
}

void io_write(uint16_t port, uint8_t data) {
    check_callback(port);
    assert(current().write && !current().saw_write);
    assert(data == current().data);
    current().saw_write = true;
}

bool mem_read(uint32_t address, uint8_t *data) {
    check_callback(address);
    assert(current().read && !current().saw_read);
    current().saw_read = true;
    *data = current().data;
    return current().handled;
}

void mem_write(uint32_t address, uint8_t data) {
    check_callback(address);
    assert(current().write && !current().saw_write);
    assert(data == current().data);
    current().saw_write = true;
}

bool mem_active(uint32_t address) {
    check_callback(address);
    current().saw_active = true;
    return current().active;
}

void io_snoop(uint16_t port, uint8_t data) { snoops.emplace_back(false, port, data); }
void mem_snoop(uint32_t address, uint8_t data) { snoops.emplace_back(true, address, data); }

}  // namespace

void gpio_put(uint pin, bool value) {
    if (pin == PIN_IORDY) {
        wait_asserted = value;
    }
}

uint32_t gpio_get_all() {
    if (phase == Phase::Go) {
        // An idle sample followed by the next cycle's asserted strobe.
        return gpio_reads++ == 0 ? 0u : control_snapshot();
    }
    assert(phase == Phase::Command && address_read);
    uint32_t cycle = current().ended ? 0u : current().cycle;
    return (cycle << 28) | (uint32_t(current().data) << 20);
}

void pio_sm_put(PIO pio, uint sm, uint32_t value) {
    assert(pio == pio0 && sm == 0);
    switch (phase) {
    case Phase::Delay:
        assert(!wait_asserted);
        assert(value == (PICOGRAPH_SYS_CLK_KHZ == 360000 ? 5u : 4u));
        if (frame_index == frames.size()) {
            throw Finished{};
        }
        address_read = false;
        gpio_reads = 0;
        phase = Phase::Go;
        break;
    case Phase::Go:
        assert(value == control_snapshot());
        phase = Phase::Command;
        break;
    case Phase::Command:
        assert(address_read);
        if (value == 0) {
            assert(!current().read || !current().handled);
            complete();
        } else {
            assert(current().read && current().handled);
            assert(value == (current().cycle == 1 ? 0x380cu : 0x380eu));
            phase = Phase::Data;
        }
        break;
    case Phase::Data:
        assert(!wait_asserted);
        assert(value == current().data);  // No old packed direction bits.
        current().saw_data = true;
        phase = Phase::Completion;
        break;
    default:
        assert(false && "Unexpected FIFO word");
    }
}

uint32_t pio_sm_get_blocking(PIO pio, uint sm) {
    assert(pio == pio0 && sm == 0);
    if (phase == Phase::Command) {
        assert(!address_read);
        assert(wait_asserted == current().early_wait);
        address_read = true;
        return current().address ^ 0x000f00u;
    }
    assert(phase == Phase::Completion);
    assert(!wait_asserted);
    complete();
    return 0;
}

int main() {
    using namespace picograph;
    picograph_bus_init();
    const IoTrap io{0x300, 8, true, io_read, io_write};
    const MemTrap mem{0xa0000, 0x20000, true, mem_read, mem_write, mem_active};
    const MemTrap rom{0xc0000, 0x2000, false, mem_read, nullptr, mem_active};
    const MemTrap high{0xfe000, 0x2000, true, mem_read, mem_write, mem_active};
    const IoSnoop ios{0x300, 8, io_snoop};
    const IoSnoop post{0x80, 8, io_snoop};
    const MemSnoop mems{0xa0000, 0x20000, mem_snoop};
    const MemSnoop passive{0xd0000, 0x2000, mem_snoop};
    assert(register_io_trap(io) == TrapResult::Ok);
    assert(register_mem_trap(mem) == TrapResult::Ok);
    assert(register_mem_trap(rom) == TrapResult::Ok);
    assert(register_mem_trap(high) == TrapResult::Ok);
    assert(register_io_snoop(ios) == TrapResult::Ok);
    assert(register_io_snoop(post) == TrapResult::Ok);
    assert(register_mem_snoop(mems) == TrapResult::Ok);
    assert(register_mem_snoop(passive) == TrapResult::Ok);
    frames = {
        // cycle, address, data, wait, early_wait, read, write, snoop,
        // active, handled, ended
        {2, 0xa1234, 0x55, true, true, false, true, true},
        {1, 0xaffff, 0xab, true, true, true},
        {4, 0x303, 0x33, true, false, true},
        {8, 0x305, 0x5a, true, false, false, true, true},
        {1, 0xc0100, 0x44, false, false, true},  // No-wait ROM.
        {2, 0xd0123, 0x88, false, false, false, false, true},
        {2, 0xa0010, 0x91, true, true, false, false, true, false},
        {1, 0xa0011, 0x00, true, true, false, false, false, false},
        {4, 0x301, 0x00, true, false, true, false, false, true, false},
        {1, 0xa0020, 0x00, true, true, true, false, false, true, false},
        {2, 0xa5555, 0xee, true, true, false, false, false, true, true, true},
        {3, 0xa5555, 0x00, false, false},  // Invalid combined strobes.
        {8, 0x80, 0x42, false, false, false, false, true},
        {4, 0x80, 0x00, false, false},
        {1, 0xd1000, 0x00, false, false},
        {1, 0xfffff, 0xfe, true, true, true},
    };
    // Exercise every low and high address bit in the video aperture.
    for (unsigned bit = 0; bit < 17; ++bit) {
        frames.push_back({1, 0xa0000u | (1u << bit), uint8_t(bit), true, true, true});
    }
    try {
        picograph_bus_loop();
    } catch (const Finished &) {
    }
    assert(frame_index == frames.size() && !wait_asserted);
    picograph_bus_task();
    std::vector<Snoop> expected;
    for (const Frame &frame : frames) {
        assert(frame.saw_read == frame.read);
        assert(frame.saw_write == frame.write);
        assert(frame.saw_data == (frame.read && frame.handled));
        const bool mapped_memory = (frame.address >= 0xa0000 && frame.address < 0xc2000) ||
                                   frame.address >= 0xfe000;
        assert(frame.saw_active == (!frame.ended && mapped_memory &&
                                    (frame.cycle == 1 || frame.cycle == 2)));
    }
    // PicoGraph drains the I/O queue first, then the memory queue. Preserve
    // order within each queue; there is no combined cross-queue ordering.
    for (bool memory : {false, true}) {
        for (const Frame &frame : frames) {
            if (frame.snoop && (frame.cycle == 2) == memory) {
                expected.emplace_back(memory, frame.address, frame.data);
            }
        }
    }
    assert(snoops == expected);
    puts("PicoMEM2 bus protocol, early waits, dispatch and snoops passed");
}
