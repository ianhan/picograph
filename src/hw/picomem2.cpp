#include "hw/picomem2.h"

#include "hardware/clocks.h"
#include "hardware/structs/qmi.h"
#include "hardware/vreg.h"
#include "pico/stdlib.h"

#if !defined(PICOMEM2) || PICO_RP2350A
#error "PICOMEM2 requires its RP2350B SDK board configuration"
#endif

namespace picograph {
namespace {

void output(uint pin, bool value) {
    gpio_init(pin);
    gpio_put(pin, value);
    gpio_set_dir(pin, GPIO_OUT);
}

}  // namespace

void picomem2_init_gpio() {
    // Inactive levels from ISA-PicoMEM's BOARD_Init_GPIO (02c6f5a).
    // Set the output latch before enabling each output driver.
    output(PICOMEM2_IORDY_PIN, false);
    output(PICOMEM2_AD_PIN, true);
    output(PICOMEM2_AS_PIN, true);  // Control signals and A19-A12.
    output(PICOMEM2_DRQ_PIN, true);
    gpio_init(PICOMEM2_DMAW_PIN);
    gpio_init(PICOMEM2_TC_PIN);
    output(PICO_DEFAULT_SPI_CSN_PIN, true);
    output(PICOMEM2_IRQ7_PIN, true);
    output(PICOMEM2_IRQ3_PIN, true);
    output(PICOMEM2_IRQ5_PIN, true);
    output(PICOMEM2_IRQ6_PIN, true);
    output(PICO_DEFAULT_LED_PIN, true);

    // PicoGraph does not start the CYW43 driver. Hold it disabled and deselected.
    output(PICOMEM2_WL_REG_ON_PIN, false);
    output(PICOMEM2_WL_CS_PIN, true);
}

void picomem2_configure_clock() {
    // Carried from BOARD_Init in ISA-PicoMEM 02c6f5a, src/picomem.cpp.
    // Only the clock macro's name/units have changed; keep the executed
    // voltage, flash timing and startup sequence together.
#if PICOGRAPH_SYS_CLK_KHZ > 280000
#if PICOGRAPH_SYS_CLK_KHZ > 380000
#define CLK_DIV 4
#define RX_DELAY 4
#define CPU_VOLTAGE VREG_VOLTAGE_1_30
#else
#define CLK_DIV 3
#define RX_DELAY 3
#define CPU_VOLTAGE VREG_VOLTAGE_1_30
#endif
    hw_write_masked(&qmi_hw->m[0].timing,
                    ((CLK_DIV << QMI_M0_TIMING_CLKDIV_LSB) & QMI_M0_TIMING_CLKDIV_BITS) |
                    ((RX_DELAY << QMI_M0_TIMING_RXDELAY_LSB) & QMI_M0_TIMING_RXDELAY_BITS),
                    QMI_M0_TIMING_CLKDIV_BITS | QMI_M0_TIMING_RXDELAY_BITS);
    vreg_disable_voltage_limit();
    vreg_set_voltage(CPU_VOLTAGE);
    busy_wait_ms(10);
    set_sys_clock_khz(PICOGRAPH_SYS_CLK_KHZ, true);
#undef CLK_DIV
#undef RX_DELAY
#undef CPU_VOLTAGE
#else
    vreg_set_voltage(VREG_VOLTAGE_1_15);
    set_sys_clock_khz(PICOGRAPH_SYS_CLK_KHZ, true);
#endif
}

}  // namespace picograph
