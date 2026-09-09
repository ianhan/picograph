// PicoMEM2, RP2350B, board revisions 2.0.1 and later.
// Pin assignments: ISA-PicoMEM 02c6f5a, src/pm_boards/pm20.h and src/CMakeLists.txt.
// This file is also read by the assembler and the Pico SDK's CMake parser.
#ifndef _BOARDS_PICOMEM2_H
#define _BOARDS_PICOMEM2_H

pico_board_cmake_set(PICO_PLATFORM, rp2350)
#define PICOMEM2 1
#define PICO_RP2350A 0
#define PICO_PIO_USE_GPIO_BASE 1

#define PICO_DEFAULT_UART 0
#define PICO_DEFAULT_UART_TX_PIN 12
#define PICO_DEFAULT_UART_RX_PIN 13
#define PICO_DEFAULT_LED_PIN 3

#define PICO_DEFAULT_I2C 1
#define PICO_DEFAULT_I2C_SDA_PIN 18
#define PICO_DEFAULT_I2C_SCL_PIN 19

#define PICO_DEFAULT_SPI 1
#define PICO_DEFAULT_SPI_RX_PIN 8
#define PICO_DEFAULT_SPI_CSN_PIN 9
#define PICO_DEFAULT_SPI_SCK_PIN 10
#define PICO_DEFAULT_SPI_TX_PIN 11

#define PICOMEM2_PSRAM_CS_PIN 0
#define PICOMEM2_WL_REG_ON_PIN 4
#define PICOMEM2_WL_CS_PIN 6
#define PICOMEM2_AD_PIN 32
#define PICOMEM2_AS_PIN 33
#define PICOMEM2_IORDY_PIN 34
#define PICOMEM2_IRQ3_PIN 35
#define PICOMEM2_TC_PIN 37
#define PICOMEM2_DRQ_PIN 38
#define PICOMEM2_DMAW_PIN 39
#define PICOMEM2_IRQ5_PIN 40
#define PICOMEM2_IRQ7_PIN 41
#define PICOMEM2_IRQ6_PIN 42

// Match the flash configuration used by ISA-PicoMEM for its RP2350B target.
#define PICO_BOOT_STAGE2_CHOOSE_W25Q080 1
#ifndef PICO_FLASH_SPI_CLKDIV
#define PICO_FLASH_SPI_CLKDIV 2
#endif
pico_board_cmake_set_default(PICO_FLASH_SIZE_BYTES, (16 * 1024 * 1024))
#ifndef PICO_FLASH_SIZE_BYTES
#define PICO_FLASH_SIZE_BYTES (16 * 1024 * 1024)
#endif
pico_board_cmake_set_default(PICO_RP2350_A2_SUPPORTED, 1)
#ifndef PICO_RP2350_A2_SUPPORTED
#define PICO_RP2350_A2_SUPPORTED 1
#endif

#endif
