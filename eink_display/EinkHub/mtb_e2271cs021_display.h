// Arduino replacement for Infineon's mtb_e2271cs021_display.h
// Pins are plain Arduino pin numbers instead of cyhal_gpio_t.
#pragma once

#include <stdint.h>
#include <stdbool.h>

#if defined(__cplusplus)
extern "C" {
#endif

#define MTB_E2271CS021_DISPLAY_SIZE_X     (264u)
#define MTB_E2271CS021_DISPLAY_SIZE_Y     (176u)
#define MTB_E2271CS021_DISPLAY_COLOR_BITS (1u)

typedef struct
{
    uint32_t spi_cs;
    uint32_t reset;
    uint32_t busy;
    uint32_t discharge;
    uint32_t enable;
    uint32_t border;
    uint32_t io_enable;
} mtb_e2271cs021_pins_t;

#if defined(__cplusplus)
}
#endif
