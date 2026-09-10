#include "picograph/psram.h"

#include <stdio.h>
#include <string.h>

#include "hardware/sync.h"
#include "pico/platform.h"
#include "pico_psram.h"

namespace picograph {
namespace {

bool available;
uint8_t size_mb;
spin_lock_t *psram_lock;

// Keep PicoGraph's existing per-transaction locking and 16-byte read-cache
// contract. QMI controls the wire transaction length and refresh timing.
constexpr size_t kChunkBytes = 16;
volatile uint8_t *const psram = reinterpret_cast<volatile uint8_t *>(__psram_start__);

}  // namespace

uint8_t psram_start() {
    if (available) {
        return size_mb;
    }

    // QMI direct mode temporarily owns the flash bus. Initialization must
    // happen on core 0 before core 1 can fetch instructions from flash.
    setup_psram(false, 0);
    if (ps_size == 0) {
        return kPsramInitFailed;
    }

    // Exercise each detected MiB, as the SPI backend does at startup.
    for (size_t address = 0; address < ps_size; address += 1024u * 1024u) {
        psram[address] = 0xaa;
        if (psram[address] != 0xaa) {
            return kPsramInitFailed;
        }
        psram[address] = 0x55;
        if (psram[address] != 0x55) {
            return kPsramInitFailed;
        }
    }

    psram_lock = spin_lock_init(spin_lock_claim_unused(true));
    size_mb = static_cast<uint8_t>(ps_size / (1024u * 1024u));
    available = true;
    printf("psram: ok, %u MB QMI cs=0\n", size_mb);
    return size_mb;
}

bool psram_available() {
    return available;
}

uint8_t psram_size_mb() {
    return size_mb;
}

uint8_t __time_critical_func(psram_read8)(uint32_t address) {
    if (!available) {
        return 0xff;
    }
    uint32_t irq_state = spin_lock_blocking(psram_lock);
    uint8_t value = psram[address];
    spin_unlock(psram_lock, irq_state);
    return value;
}

void __time_critical_func(psram_write8)(uint32_t address, uint8_t value) {
    if (!available) {
        return;
    }
    uint32_t irq_state = spin_lock_blocking(psram_lock);
    psram[address] = value;
    spin_unlock(psram_lock, irq_state);
}

void __time_critical_func(psram_read)(uint32_t address, uint8_t *data, size_t length) {
    if (!available || data == nullptr || length == 0) {
        return;
    }
    while (length != 0) {
        size_t chunk = (length < kChunkBytes) ? length : kChunkBytes;
        uint32_t irq_state = spin_lock_blocking(psram_lock);
        size_t i = 0;
        for (; i < chunk && ((address + i) & 3u); ++i) {
            data[i] = psram[address + i];
        }
        for (; i + 4u <= chunk; i += 4u) {
            uint32_t word = *reinterpret_cast<volatile uint32_t *>(psram + address + i);
            memcpy(data + i, &word, sizeof(word));
        }
        for (; i < chunk; ++i) data[i] = psram[address + i];
        spin_unlock(psram_lock, irq_state);
        address += chunk;
        data += chunk;
        length -= chunk;
    }
}

void __time_critical_func(psram_write)(uint32_t address, const uint8_t *data, size_t length) {
    if (!available || data == nullptr || length == 0) {
        return;
    }
    while (length != 0) {
        size_t chunk = (length < kChunkBytes) ? length : kChunkBytes;
        uint32_t irq_state = spin_lock_blocking(psram_lock);
        size_t i = 0;
        for (; i < chunk && ((address + i) & 3u); ++i) {
            psram[address + i] = data[i];
        }
        // A byte store is a QMI transaction too. Use the native bus width
        // for the aligned body, retaining byte-accurate edges and the
        // existing 16-byte interrupt/lock bound for all callers.
        for (; i + 4u <= chunk; i += 4u) {
            uint32_t word;
            memcpy(&word, data + i, sizeof(word));
            *reinterpret_cast<volatile uint32_t *>(psram + address + i) = word;
        }
        for (; i < chunk; ++i) psram[address + i] = data[i];
        spin_unlock(psram_lock, irq_state);
        address += chunk;
        data += chunk;
        length -= chunk;
    }
}

}  // namespace picograph
