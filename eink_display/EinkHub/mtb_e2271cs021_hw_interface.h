// Arduino replacement for Infineon's mtb_e2271cs021_hw_interface.h
// The panel driver (mtb_e2271cs021_pervasive_hardware_driver.c) calls these;
// they are implemented in eink_hw.cpp using the Arduino API.
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include "mtb_e2271cs021_display.h"

#if defined(__cplusplus)
extern "C" {
#endif

typedef int16_t int16;   // PSoC type used by the original driver

#define MTB_E2271CS021_BYTE_SIZE  (uint8_t)(0x08u)
#define MTB_E2271CS021_PIN_LOW    (uint8_t)(0x00u)
#define MTB_E2271CS021_PIN_HIGH   (uint8_t)(0x01u)

void     eink_pin_write(uint32_t pin, uint8_t level);
uint8_t  eink_pin_read(uint32_t pin);
void     eink_delay_us(uint32_t us);
void     eink_delay_ms(uint32_t ms);

#define MTB_E2271CS021_CsHigh()         eink_pin_write(pins->spi_cs,    MTB_E2271CS021_PIN_HIGH)
#define MTB_E2271CS021_CsLow()          eink_pin_write(pins->spi_cs,    MTB_E2271CS021_PIN_LOW)
#define MTB_E2271CS021_RstHigh()        eink_pin_write(pins->reset,     MTB_E2271CS021_PIN_HIGH)
#define MTB_E2271CS021_RstLow()         eink_pin_write(pins->reset,     MTB_E2271CS021_PIN_LOW)
#define MTB_E2271CS021_DischargeHigh()  eink_pin_write(pins->discharge, MTB_E2271CS021_PIN_HIGH)
#define MTB_E2271CS021_DischargeLow()   eink_pin_write(pins->discharge, MTB_E2271CS021_PIN_LOW)
#define MTB_E2271CS021_TurnOnVcc()      eink_pin_write(pins->enable,    MTB_E2271CS021_PIN_HIGH)
#define MTB_E2271CS021_TurnOffVcc()     eink_pin_write(pins->enable,    MTB_E2271CS021_PIN_LOW)
#define MTB_E2271CS021_BorderHigh()     eink_pin_write(pins->border,    MTB_E2271CS021_PIN_HIGH)
#define MTB_E2271CS021_BorderLow()      eink_pin_write(pins->border,    MTB_E2271CS021_PIN_LOW)
#define MTB_E2271CS021_EnableIO()       eink_pin_write(pins->io_enable, MTB_E2271CS021_PIN_LOW)   /* active LOW */
#define MTB_E2271CS021_DisableIO()      eink_pin_write(pins->io_enable, MTB_E2271CS021_PIN_HIGH)
#define MTB_E2271CS021_IsBusy()         eink_pin_read(pins->busy)
#define MTB_E2271CS021_WaitUs(x)        eink_delay_us(x)
#define MTB_E2271CS021_WaitMs(x)        eink_delay_ms(x)

int      MTB_E2271CS021_WriteSPI(uint8_t data);
int      MTB_E2271CS021_ReadSPI(uint8_t* data);
int      MTB_E2271CS021_WriteReadSPI(uint8_t writeData, uint8_t* readData);
int      MTB_E2271CS021_WriteSPIBuffer(uint8_t* data, uint16_t dataLength);
uint32_t MTB_E2271CS021_GetTimeTick(void);
void     MTB_E2271CS021_ScreenIsUpdating(bool updating);

#if defined(__cplusplus)
}
#endif
