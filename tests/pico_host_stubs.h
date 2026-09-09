#pragma once

// SDK boundary for host tests of the real bus dispatcher and QMI API wrapper.
// These stubs do not model electrical timing or the QMI controller.
#include <cassert>
#include <cstddef>
#include <cstdint>

using uint = unsigned;
#define __scratch_x(name)
#define __time_critical_func(name) name
#define __no_inline_not_in_flash_func(name) name
#define PICO_RP2350A 0
#define PICO_PIO_USE_GPIO_BASE 1
#define PICO_PIO_VERSION 1

struct pio_program {
    const uint16_t *instructions;
    uint8_t length;
    int8_t origin;
    uint8_t pio_version;
    uint8_t used_gpio_ranges;
};
struct pio_sm_config {};
using PIO = unsigned;
constexpr PIO pio0 = 0;
constexpr PIO pio1 = 1;
constexpr bool GPIO_OUT = true;
constexpr bool GPIO_IN = false;
constexpr int GPIO_SLEW_RATE_FAST = 1;
constexpr int GPIO_OVERRIDE_INVERT = 1;

void gpio_put(uint, bool);
uint32_t gpio_get_all();
void pio_sm_put(PIO, uint, uint32_t);
uint32_t pio_sm_get_blocking(PIO, uint);
inline void gpio_init(uint) {}
inline void gpio_set_dir(uint, bool) {}
inline void gpio_disable_pulls(uint) {}
inline void gpio_set_slew_rate(uint, int) {}
inline void gpio_set_inover(uint, int) {}
inline void pio_set_gpio_base(PIO, uint base) { assert(base == 16); }
inline uint pio_add_program(PIO, const pio_program *) { return 0; }
inline uint pio_claim_unused_sm(PIO, bool) { return 0; }
inline pio_sm_config pio_get_default_sm_config() { return {}; }
inline void sm_config_set_wrap(pio_sm_config *, uint, uint) {}
inline void sm_config_set_sideset(pio_sm_config *, uint, bool, bool) {}
inline void sm_config_set_in_shift(pio_sm_config *, bool, bool, uint) {}
inline void sm_config_set_out_shift(pio_sm_config *, bool, bool, uint) {}
inline void sm_config_set_in_pins(pio_sm_config *, uint) {}
inline void sm_config_set_out_pins(pio_sm_config *, uint, uint) {}
inline void sm_config_set_sideset_pins(pio_sm_config *, uint) {}
inline void pio_gpio_init(PIO, uint) {}
inline void pio_sm_set_consecutive_pindirs(PIO, uint, uint, uint, bool) {}
inline void pio_sm_init(PIO, uint, uint, const pio_sm_config *) {}
inline void pio_sm_set_enabled(PIO, uint, bool) {}
inline void tight_loop_contents() {}
inline void __mem_fence_acquire() {}
inline void __mem_fence_release() {}

struct spin_lock_t { bool held = false; };
inline spin_lock_t test_lock;
inline unsigned spin_lock_claim_unused(bool) { return 0; }
inline spin_lock_t *spin_lock_init(unsigned) { return &test_lock; }
inline uint32_t spin_lock_blocking(spin_lock_t *lock) {
    assert(lock && !lock->held);
    lock->held = true;
    return 0;
}
inline void spin_unlock(spin_lock_t *lock, uint32_t) {
    assert(lock && lock->held);
    lock->held = false;
}
