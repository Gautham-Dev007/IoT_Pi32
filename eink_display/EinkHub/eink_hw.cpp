// Arduino glue for the CY8CKIT-028-EPD e-ink panel driver.
#include <Arduino.h>
#include <SPI.h>
#include "mtb_e2271cs021_hw_interface.h"

// The panel's G2 COG takes SPI mode 0, MSB first. Infineon runs it at 20 MHz;
// 8 MHz is plenty fast for a 5.8 KB frame and more forgiving of jumper wires.
static const SPISettings EINK_SPI(8000000, MSBFIRST, SPI_MODE0);

extern "C" {

void eink_pin_write(uint32_t pin, uint8_t level) { digitalWrite(pin, level ? HIGH : LOW); }
uint8_t eink_pin_read(uint32_t pin)              { return digitalRead(pin) == HIGH ? 1 : 0; }
void eink_delay_us(uint32_t us)                  { delayMicroseconds(us); }
void eink_delay_ms(uint32_t ms)                  { delay(ms); }

int MTB_E2271CS021_WriteSPI(uint8_t data)
{
    SPI.beginTransaction(EINK_SPI);
    SPI.transfer(data);
    SPI.endTransaction();
    return 0;
}

int MTB_E2271CS021_ReadSPI(uint8_t* data)
{
    SPI.beginTransaction(EINK_SPI);
    *data = SPI.transfer(0xFF);
    SPI.endTransaction();
    return 0;
}

int MTB_E2271CS021_WriteReadSPI(uint8_t writeData, uint8_t* readData)
{
    // Mirrors the PSoC HAL exactly: cyhal_spi_send() clocks out writeData and
    // discards what comes back, then cyhal_spi_recv() clocks out its default
    // fill byte (0xFF) and returns the response.
    SPI.beginTransaction(EINK_SPI);
    SPI.transfer(writeData);
    *readData = SPI.transfer(0xFF);
    SPI.endTransaction();
    return 0;
}

int MTB_E2271CS021_WriteSPIBuffer(uint8_t* data, uint16_t dataLength)
{
    SPI.beginTransaction(EINK_SPI);
    while (dataLength--) SPI.transfer(*data++);
    SPI.endTransaction();
    return 0;
}

uint32_t MTB_E2271CS021_GetTimeTick(void) { return millis(); }
void MTB_E2271CS021_ScreenIsUpdating(bool updating) { (void)updating; }

} // extern "C"
