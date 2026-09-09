#pragma once

#include "pico.h"

#if !defined(PICOMEM2) || PICO_RP2350A
#error "The PicoMEM2 QMI driver requires the picomem2 SDK board"
#endif

#define RP2350_PSRAM_CS PICOMEM2_PSRAM_CS_PIN
#define PSRAM_HEAP 0
