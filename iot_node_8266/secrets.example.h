#pragma once
// Copy to secrets.h (next to iot_node_8266.ino) and fill in. secrets.h is ignored by git.
// The same Wi-Fi and MQTT login as your ESP32 nodes.

#define WIFI_SSID     "your-wifi-name"
#define WIFI_PASS     "your-wifi-password"

#define MQTT_USER     "esp"
#define MQTT_PASS     "your-mqtt-password"

// Wi-Fi the Pi creates in Ethernet mode (setup-network.sh). Leave empty if unused.
#define AP_PASS       ""

// Optional fixed hub IP, used only if mDNS (iothub.local) and the gateway fail.
// #define MQTT_HOST  "192.168.1.50"

// Optional starting name instead of esp-<chip id> (a-z, 0-9, - and _).
// #define NODE_ID    "bedroom"

// DHT11 data pin (GPIO number). Default 4.
// #define SENSOR_PIN 4
