// DHT11 check for the ESP8266: prints temperature and humidity every 2 s.
// DHT11 DATA on GPIO 4 (SDA on the Uno-shaped Wemos D1, D2 on a D1 mini / NodeMCU),
// VCC to 3V3, GND to GND, 10k from DATA to 3V3 if your DHT11 is not on a small module board.
#include <dhtnew.h>

#define SENSOR_PIN 4

DHTNEW dht(SENSOR_PIN);

void setup() {
  Serial.begin(115200);
  delay(300);
  dht.setType(11);
  dht.setDisableIRQ(true);
  Serial.println("\nDHT11 test on GPIO 4 - a reading every 2 s");
}

void loop() {
  int rc = dht.read();
  if (rc == DHTLIB_OK) {
    Serial.printf("OK    temperature %.1f C   humidity %.0f %%\n", dht.getTemperature(), dht.getHumidity());
  } else {
    const char* why = rc == DHTLIB_WAITING_FOR_READ ? "too soon, waiting"
                    : rc == DHTLIB_ERROR_TIMEOUT_A || rc == DHTLIB_ERROR_TIMEOUT_B || rc == DHTLIB_ERROR_TIMEOUT_C ||
                      rc == DHTLIB_ERROR_TIMEOUT_D ? "no answer: check the DATA wire is on GPIO 4, VCC and GND"
                    : rc == DHTLIB_ERROR_CHECKSUM ? "garbled data: loose wire, or add the 10k pull-up"
                    : rc == DHTLIB_ERROR_SENSOR_NOT_READY ? "sensor not ready"
                    : "unknown error";
    Serial.printf("FAIL  code %d - %s\n", rc, why);
  }
  delay(2000);
}
