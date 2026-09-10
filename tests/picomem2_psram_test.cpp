#include <array>
#include <cstdio>
#include <cstring>
#include <sys/mman.h>

#include "../src/hw/psram_qmi.cpp"

size_t ps_size;
size_t detected_size;
unsigned setups;
void setup_psram(bool heap, uint32_t start) {
    assert(!heap && start == 0);
    ++setups;
    ps_size = detected_size;
}

int main() {
    constexpr size_t capacity = 8u * 1024u * 1024u;
    void *memory = mmap(reinterpret_cast<void *>(__psram_start__), capacity,
                        PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    assert(memory != MAP_FAILED);
    auto *bytes = static_cast<uint8_t *>(memory);
    using namespace picograph;
    assert(!psram_available() && psram_size_mb() == 0);
    assert(psram_read8(0) == 0xff);
    psram_write8(0, 0xaa);
    assert(bytes[0] == 0);
    uint8_t unchanged = 0x42;
    psram_read(0, &unchanged, 1);
    psram_write(0, &unchanged, 1);
    assert(unchanged == 0x42 && bytes[0] == 0);
    assert(psram_start() == kPsramInitFailed);
    assert(!psram_available() && psram_size_mb() == 0);

    detected_size = capacity;
    assert(psram_start() == 8);
    assert(psram_available() && psram_size_mb() == 8);
    assert(setups == 2);
    assert(psram_start() == 8 && setups == 2);  // Successful init is idempotent.
    for (size_t offset = 0; offset < capacity; offset += 1024u * 1024u) {
        assert(bytes[offset] == 0x55);
    }

    // Full VRAM offsets, unaligned buffers, internal-tier boundary and the
    // last byte of PSRAM. The backend must not subtract the internal tier.
    std::array<uint8_t, 53> data;
    for (size_t i = 0; i < data.size(); ++i) data[i] = uint8_t(i * 7 + 3);
    constexpr uint32_t boundary = 256u * 1024u - 1u;
    psram_write(boundary, data.data(), data.size());
    assert(std::memcmp(bytes + boundary, data.data(), data.size()) == 0);
    assert(bytes[boundary - 1] == 0 && bytes[boundary + data.size()] == 0);
    std::array<uint8_t, 53> copy{};
    psram_read(boundary, copy.data(), copy.size());
    assert(copy == data);
    // Every source/destination alignment and short tail, including zero
    // length: wide QMI accesses may not touch either neighboring byte.
    for (unsigned address_offset = 0; address_offset < 4; ++address_offset)
        for (unsigned buffer_offset = 0; buffer_offset < 4; ++buffer_offset)
            for (unsigned length = 0; length < 45; ++length) {
                unsigned address = 1024u + address_offset;
                memset(bytes + 1023, 0xa5, 64);
                psram_write(address, data.data() + buffer_offset, length);
                assert(memcmp(bytes + address, data.data() + buffer_offset, length) == 0);
                assert(bytes[address - 1] == 0xa5 && bytes[address + length] == 0xa5);
                std::array<uint8_t, 53> result;
                result.fill(0x5a);
                psram_read(address, result.data() + buffer_offset, length);
                assert(memcmp(result.data() + buffer_offset, data.data() + buffer_offset, length) == 0);
                if (buffer_offset) assert(result[buffer_offset - 1] == 0x5a);
                assert(result[buffer_offset + length] == 0x5a);
            }
    psram_write8(capacity - 1, 0x9a);
    assert(bytes[capacity - 1] == 0x9a && psram_read8(capacity - 1) == 0x9a);
    psram_read(boundary, nullptr, 1);
    psram_write(boundary, nullptr, 1);
    psram_read(boundary, &unchanged, 0);
    psram_write(boundary, &unchanged, 0);
    assert(unchanged == 0x42 && !test_lock.held);
    assert(munmap(memory, capacity) == 0);
    puts("PicoMEM2 PSRAM API, failure fallback and VRAM offsets passed");
}
