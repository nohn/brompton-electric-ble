/*
 * main.cpp — Brompton Electric BLE Battery Monitor
 *
 * Reads battery level, voltage, health metrics, and ride statistics
 * from a Brompton Electric Mk1 via BLE and publishes them to Home
 * Assistant via MQTT. Uses a keepalive strategy to maintain the BLE
 * connection and prevent the bike from sleeping during charging.
 *
 * Based on G21-Goose/Electric-Brompton-Controller (NimBLE-Arduino).
 * Extended with WiFi, MQTT, keepalive polling, NVS bond persistence,
 * HA MQTT Discovery, and full diagnostic readout.
 *
 * License: MIT
 */

#include <Arduino.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <WireGuard-ESP32.h>
#include <lwip/netif.h>
#include <lwip/ip4.h>
#include <lwip/ip4_addr.h>
#include <time.h>
#include "BromptonController.h"
#include "config.h"

// ---------------------------------------------------------------------------
// Globals
// ---------------------------------------------------------------------------

WiFiClient wifiClient;
PubSubClient mqtt(wifiClient);
BromptonController* gBC = nullptr;
WireGuard wireGuard;

unsigned long lastPoll      = 0;
unsigned long lastKeepalive = 0;
unsigned long lastDiag      = 0;
bool bikeConnected = false;
bool wireGuardStarted = false;

// ---------------------------------------------------------------------------
// Debug Helpers
// ---------------------------------------------------------------------------
String ipToString(const ip4_addr_t* addr) {
  char buffer[IP4ADDR_STRLEN_MAX];
  ip4addr_ntoa_r(addr, buffer, sizeof(buffer));
  return String(buffer);
}

void printRouteFor(const char* label, const IPAddress& destination) {
  ip4_addr_t dest;
  IP4_ADDR(&dest,
           destination[0],
           destination[1],
           destination[2],
           destination[3]);

  struct netif* route = ip4_route(&dest);

  Serial.printf("Route to %-16s %s: ",
                label,
                destination.toString().c_str());

  if (!route) {
    Serial.println("NONE");
    return;
  }

  String source  = ipToString(netif_ip4_addr(route));
  String gateway = ipToString(netif_ip4_gw(route));

  Serial.printf(
    "%c%c%u%s, src=%s, gateway=%s\n",
    route->name[0],
    route->name[1],
    route->num,
    route == netif_default ? " [default]" : "",
    source.c_str(),
    gateway.c_str()
  );
}

void dumpRoutes() {
  Serial.println("Network interfaces / routes:");

  for (struct netif* n = netif_list; n != nullptr; n = n->next) {
    String ip      = ipToString(netif_ip4_addr(n));
    String netmask = ipToString(netif_ip4_netmask(n));
    String gateway = ipToString(netif_ip4_gw(n));

    Serial.printf(
      "  %c%c%u%s\n"
      "    up       : %d\n"
      "    link     : %d\n"
      "    IP       : %s\n"
      "    netmask  : %s\n"
      "    gateway  : %s\n",
      n->name[0],
      n->name[1],
      n->num,
      n == netif_default ? " [default]" : "",
      netif_is_up(n),
      netif_is_link_up(n),
      ip.c_str(),
      netmask.c_str(),
      gateway.c_str()
    );
  }

  Serial.printf("netif_default: %p\n", netif_default);

  IPAddress brokerIP;
  if (WiFi.hostByName(MQTT_BROKER, brokerIP)) {
    printRouteFor("MQTT broker", brokerIP);
  } else {
    Serial.printf("Could not resolve MQTT broker: %s\n", MQTT_BROKER);
  }

  IPAddress endpointIP;
  if (WiFi.hostByName(WG_ENDPOINT_HOST, endpointIP)) {
    printRouteFor("WG endpoint", endpointIP);
  } else {
    Serial.printf("Could not resolve WG endpoint: %s\n", WG_ENDPOINT_HOST);
  }

  printRouteFor("public test", IPAddress(1, 1, 1, 1));
}


// ---------------------------------------------------------------------------
// WireGuard
// ---------------------------------------------------------------------------
// WireGuard requires a reasonably correct clock for its handshake.
bool syncTime() {
  Serial.println("Synchronizing time...");

  configTime(0, 0,
             "pool.ntp.org",
             "time.cloudflare.com",
             "time.google.com");

  time_t now = time(nullptr);
  unsigned long started = millis();

  while (now < 1700000000 && millis() - started < 15000) {
    delay(250);
    Serial.print(".");
    now = time(nullptr);
  }

  Serial.println();

  if (now < 1700000000) {
    Serial.println("NTP synchronization failed");
    return false;
  }

  Serial.printf("Time synchronized: %s", ctime(&now));
  return true;
}

bool configureWireGuardInterface() {
  for (struct netif* n = netif_list; n != nullptr; n = n->next) {
    if (n->name[0] != 'w' || n->name[1] != 'g') {
      continue;
    }

    Serial.printf("Configuring WireGuard interface %c%c%u\n",
                  n->name[0], n->name[1], n->num);

    ip4_addr_t ip;
    ip4_addr_t netmask;
    ip4_addr_t gateway;

    IP4_ADDR(&ip,
             WG_LOCAL_IP[0],
             WG_LOCAL_IP[1],
             WG_LOCAL_IP[2],
             WG_LOCAL_IP[3]);

    IP4_ADDR(&netmask,
             WG_NETMASK[0],
             WG_NETMASK[1],
             WG_NETMASK[2],
             WG_NETMASK[3]);

    IP4_ADDR(&gateway, 0, 0, 0, 0);

    netif_set_addr(n, &ip, &netmask, &gateway);

    // Do not call netif_set_link_up().
    // WireGuard sets link-up after the peer handshake succeeds.
    netif_set_up(n);
    netif_set_default(n);

    Serial.printf(
      "WireGuard interface configured: up=%d link=%d default=%d "
      "IP=%s netmask=%s\n",
      netif_is_up(n),
      netif_is_link_up(n),
      n == netif_default,
      WG_LOCAL_IP.toString().c_str(),
      WG_NETMASK.toString().c_str()
    );

    return true;
  }

  Serial.println("ERROR: WireGuard interface not found");
  return false;
}

bool waitForWireGuard(unsigned long timeoutMs = 15000) {
  unsigned long started = millis();

  while (millis() - started < timeoutMs) {
    for (struct netif* n = netif_list; n != nullptr; n = n->next) {
      if (n->name[0] == 'w' && n->name[1] == 'g') {
        if (netif_is_link_up(n)) {
          Serial.printf("WireGuard peer connected after %lu ms\n",
                        millis() - started);
          return true;
        }
      }
    }

    Serial.print(".");
    delay(500);
  }

  Serial.println();
  Serial.println("ERROR: WireGuard handshake timed out");
  return false;
}

bool connectWireGuard() {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("WireGuard not started: WiFi is disconnected");
    return false;
  }

  if (wireGuardStarted) {
    return true;
  }

  Serial.println("Starting WireGuard...");

  if (!syncTime()) {
    Serial.println("WireGuard not started: system time unavailable");
    return false;
  }

  Serial.println("WireGuard configuration:");
  Serial.printf("  Local IP       : %s\n", WG_LOCAL_IP.toString().c_str());
  Serial.printf("  Netmask        : %s\n", WG_NETMASK.toString().c_str());
  Serial.printf("  Endpoint       : %s:%u\n",
                WG_ENDPOINT_HOST, WG_ENDPOINT_PORT);
  Serial.printf("  Private key len: %u\n",
                static_cast<unsigned>(strlen(WG_PRIVATE_KEY)));
  Serial.printf("  Peer key len   : %u\n",
                static_cast<unsigned>(strlen(WG_PEER_PUBLIC_KEY)));

  bool started = wireGuard.begin(
    WG_LOCAL_IP,
    WG_PRIVATE_KEY,
    WG_ENDPOINT_HOST,
    WG_PEER_PUBLIC_KEY,
    WG_ENDPOINT_PORT
  );

  if (!started) {
    Serial.println("WireGuard initialization failed");
    return false;
  }

  delay(100);

  if (!configureWireGuardInterface()) {
    wireGuard.end();
    return false;
  }

  Serial.print("Waiting for WireGuard handshake");

  if (!waitForWireGuard()) {
    dumpRoutes();
    wireGuard.end();
    return false;
  }

  wireGuardStarted = true;

  Serial.printf("WireGuard initialized, tunnel IP: %s\n",
                WG_LOCAL_IP.toString().c_str());

  dumpRoutes();

  return true;
}

// ---------------------------------------------------------------------------
// WiFi
// ---------------------------------------------------------------------------

bool connectWiFi() {
  if (WiFi.status() == WL_CONNECTED)
    return true;

  Serial.printf("Connecting to WiFi %s", WIFI_SSID);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  int attempts = 0;
  while (WiFi.status() != WL_CONNECTED && attempts < 30) {
    delay(500);
    Serial.print(".");
    attempts++;
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf(" WiFi OK: %s\n", WiFi.localIP().toString().c_str());

    Serial.printf("  SSID    : %s\n", WiFi.SSID().c_str());
    Serial.printf("  RSSI    : %d dBm\n", WiFi.RSSI());
    Serial.printf("  IP      : %s\n", WiFi.localIP().toString().c_str());
    Serial.printf("  Gateway : %s\n", WiFi.gatewayIP().toString().c_str());
    Serial.printf("  DNS     : %s\n", WiFi.dnsIP().toString().c_str());

    return true;
  }
  Serial.println(" WiFi FAIL");
  return false;
}

void handleNetworkState() {
  if (WiFi.status() == WL_CONNECTED) {
    return;
  }

  if (mqtt.connected()) {
    Serial.println("WiFi lost; disconnecting MQTT");
    mqtt.disconnect();
  }

  if (WG_ENABLED && wireGuardStarted) {
    Serial.println("WiFi lost; stopping WireGuard");
    wireGuard.end();
    wireGuardStarted = false;
  }
}

// ---------------------------------------------------------------------------
// MQTT
// ---------------------------------------------------------------------------

bool connectMQTT() {
  if (mqtt.connected()) return true;
  mqtt.setServer(MQTT_BROKER, MQTT_PORT);
  int attempts = 0;
  // connect() with LWT: if ESP32 crashes, HA shows "offline" automatically
  while (!mqtt.connect("brompton-monitor", MQTT_USER, MQTT_PASSWORD,
                       MQTT_TOPIC_STATUS, 1, true, "offline") && attempts < 5) {
    Serial.printf("MQTT connection failed (attempt %d/5), state=%d\n",
                  attempts + 1, mqtt.state());
    delay(1000);
    attempts++;
  }
  if (mqtt.connected()) {
    Serial.println("MQTT connected");
    return true;
  }
  Serial.printf("MQTT connection failed after %d attempts, state=%d\n",
                attempts, mqtt.state());
  return false;
}

// Sensor values are published with retain=false so that stale values
// don't persist in the broker and trigger automations on reconnect.
// Only the status topic uses retain=true (via LWT and publishStatus).
void publishFloat(const char* topic, float value, int decimals) {
  if (!mqtt.connected()) return;
  char buf[20];
  dtostrf(value, 1, decimals, buf);
  Serial.printf("MQTT: %s = %s\n", topic, buf);
  mqtt.publish(topic, buf, false);
}

void publishInt(const char* topic, int32_t value) {
  if (!mqtt.connected()) return;
  char buf[16];
  snprintf(buf, sizeof(buf), "%ld", (long)value);
  Serial.printf("MQTT: %s = %s\n", topic, buf);
  mqtt.publish(topic, buf, false);
}

// Clear a retained topic by publishing an empty payload with retain=true.
// This removes the stale value from the broker so HA shows the sensor
// as unavailable instead of a phantom old reading.
void clearRetainedTopic(const char* topic) {
  if (!mqtt.connected()) return;
  mqtt.publish(topic, "", true);
}

// Clear ALL sensor topics — used at startup to purge stale retained values
// from previous firmware versions that published with retain=true.
// This is a one-time migration cleanup; future publishes use retain=false.
void clearAllSensorTopics() {
  clearRetainedTopic(MQTT_TOPIC_BATTERY);
  clearRetainedTopic(MQTT_TOPIC_VOLTAGE);
  clearRetainedTopic(MQTT_TOPIC_BATTERY_CYCLES);
  clearRetainedTopic(MQTT_TOPIC_SOH);
  clearRetainedTopic(MQTT_TOPIC_MOTOR_DISTANCE);
  clearRetainedTopic(MQTT_TOPIC_POWER_ON_TIME);
  clearRetainedTopic(MQTT_TOPIC_MOTOR_ON_TIME);
  clearRetainedTopic(MQTT_TOPIC_RIDE_DISTANCE);
  clearRetainedTopic(MQTT_TOPIC_AVG_RIDE_DISTANCE);
  Serial.println("Cleared all stale sensor topics");
}

void publishStatus(const char* status) {
  if (!mqtt.connected()) return;
  Serial.printf("MQTT: %s = %s\n", MQTT_TOPIC_STATUS, status);
  mqtt.publish(MQTT_TOPIC_STATUS, status, true);
}

// ---------------------------------------------------------------------------
// Home Assistant MQTT Discovery
//
// Publishes discovery messages so sensors appear automatically in HA.
// Each sensor gets a unique_id (for UI customization) and state_class
// (for long-term statistics). All sensors are grouped under one device
// and share an availability_topic for offline detection.
// ---------------------------------------------------------------------------

void publishDiscovery(const char* sensorName, const char* stateTopic,
                      const char* unit, const char* deviceClass,
                      const char* icon, bool hasStateClass) {
  if (!mqtt.connected()) return;

  String discoveryTopic = String("homeassistant/sensor/") + sensorName + "/config";

  String json = "{";
  json += "\"name\":\"Brompton " + String(sensorName).substring(9) + "\",";
  json += "\"state_topic\":\"" + String(stateTopic) + "\",";
  if (unit)      json += "\"unit_of_measurement\":\"" + String(unit) + "\",";
  if (deviceClass) json += "\"device_class\":\"" + String(deviceClass) + "\",";
  if (icon)      json += "\"icon\":\"" + String(icon) + "\",";
  if (hasStateClass) json += "\"state_class\":\"measurement\",";
  json += "\"availability_topic\":\"" + String(MQTT_TOPIC_STATUS) + "\",";
  json += "\"payload_available\":\"online\",";
  json += "\"payload_not_available\":\"offline\",";
  json += "\"device\":{\"identifiers\":[\"brompton_ble_monitor\"],";
  json += "\"name\":\"Brompton Electric\",\"model\":\"Mk1\",";
  json += "\"manufacturer\":\"Brompton\"},";
  json += "\"unique_id\":\"" + String(sensorName) + "\"}";

  Serial.printf(
    "Publishing HA discovery: %s, payload=%u bytes, buffer=%u bytes\n",
    discoveryTopic.c_str(),
    static_cast<unsigned>(json.length()),
    static_cast<unsigned>(mqtt.getBufferSize())
  );
  Serial.println(json);

  bool ok = mqtt.publish(discoveryTopic.c_str(), json.c_str(), true);

  if (ok) {
    Serial.println("HA discovery publish OK");
  } else {
    Serial.printf("HA discovery publish FAILED (MQTT state=%d)\n", mqtt.state());
  }
}

void publishHADiscovery() {
  publishDiscovery("brompton_battery",           MQTT_TOPIC_BATTERY,           "%",     "battery", nullptr,                   true);
  publishDiscovery("brompton_voltage",           MQTT_TOPIC_VOLTAGE,           "V",     "voltage", nullptr,                   true);
  publishDiscovery("brompton_battery_cycles",    MQTT_TOPIC_BATTERY_CYCLES,    nullptr, nullptr,   "mdi:battery-sync",        false);
  publishDiscovery("brompton_health",            MQTT_TOPIC_SOH,               "%",     nullptr,   "mdi:heart-pulse",         true);
  publishDiscovery("brompton_motor_distance",    MQTT_TOPIC_MOTOR_DISTANCE,    "km",    nullptr,   "mdi:map-marker-distance", true);
  publishDiscovery("brompton_power_on_time",     MQTT_TOPIC_POWER_ON_TIME,     "s",     nullptr,   "mdi:timer",               true);
  publishDiscovery("brompton_motor_on_time",     MQTT_TOPIC_MOTOR_ON_TIME,     "s",     nullptr,   "mdi:timer-outline",       true);
  publishDiscovery("brompton_ride_distance",     MQTT_TOPIC_RIDE_DISTANCE,     "km",    nullptr,   "mdi:road-variant",        true);
  publishDiscovery("brompton_avg_ride_distance", MQTT_TOPIC_AVG_RIDE_DISTANCE, "km",    nullptr,   "mdi:chart-line",          true);
}

// ---------------------------------------------------------------------------
// Setup
// ---------------------------------------------------------------------------

void setup() {
  Serial.begin(115200);
  delay(1000);
  Serial.println("\n=== Brompton BLE Battery Monitor v2 ===");
  Serial.printf("Frame: %s\n", FRAME_NUMBER);

  if (!mqtt.setBufferSize(1024)) {
    Serial.println("ERROR: Could not allocate MQTT buffer");
  }

  while(!connectWiFi()) {
    delay(1000);
  }

  if (WG_ENABLED) {
    while (!connectWireGuard()) {
      delay(1000);
    }
  } else {
    Serial.println("WireGuard disabled");
  }

  while (!connectMQTT()) {
    delay(1000);
  }

  publishStatus("online");
  // Purge stale retained values from previous firmware versions
  // that published with retain=true. One-time migration cleanup.
  clearAllSensorTopics();
  publishHADiscovery();

  // Allocated once at startup, never freed — intentional for the lifetime of the device
  gBC = new BromptonController(FRAME_NUMBER);
  gBC->begin();

  Serial.println("Setup complete");
}

// ---------------------------------------------------------------------------
// Main loop
// ---------------------------------------------------------------------------

void loop() {
  if (!connectWiFi()) return;

  if (WG_ENABLED && !connectWireGuard()) {
    return;
  }

  if (!connectMQTT()) return;
  mqtt.loop();

  // --- Try to connect to bike if not connected ---
  if (!bikeConnected && (millis() - lastPoll > POLL_INTERVAL)) {
    lastPoll = millis();
    Serial.println("\n--- Connecting to bike ---");
    publishStatus("connecting");

    if (gBC->connect(2000, 15000, 2000, 10)) {
      Serial.println("Bike connected!");
      bikeConnected = true;
      publishStatus("bike_connected");
      delay(2000);  // Wait for service discovery
    } else {
      Serial.println("Bike not found");
      publishStatus("bike_offline");
      return;
    }
  }

  // --- Connected: read values on keepalive interval ---
  if (bikeConnected && gBC->isConnected()) {
    if (millis() - lastKeepalive > READ_INTERVAL) {
      lastKeepalive = millis();

      // Battery % — primary health indicator
      float battery = gBC->getBattery();
      if (!isnan(battery)) {
        Serial.printf("Battery: %.1f%%\n", battery);
        publishFloat(MQTT_TOPIC_BATTERY, battery, 1);
      } else {
        Serial.println("Battery read failed - disconnecting");
        bikeConnected = false;
        publishStatus("bike_offline");
        // Clear stale retained values so HA doesn't act on phantom data
        clearRetainedTopic(MQTT_TOPIC_BATTERY);
        clearRetainedTopic(MQTT_TOPIC_VOLTAGE);
        gBC->disconnect();
        return;
      }

      // Voltage
      float voltage = gBC->getAkkuVoltage();
      if (!isnan(voltage)) {
        Serial.printf("Voltage: %.2f V\n", voltage);
        publishFloat(MQTT_TOPIC_VOLTAGE, voltage, 2);
      }

      // Keepalive: write to lights characteristic to keep BLE alive
      // The bike disables BLE after ~2 min of inactivity; this prevents that.
      gBC->setLights(0);
    }

    // --- Diagnostic values on a slower interval ---
    if (millis() - lastDiag > DIAG_INTERVAL) {
      lastDiag = millis();
      Serial.println("--- Diagnostic read ---");

      // Battery Cycles (0616)
      int32_t cycles = gBC->getBatteryCycles();
      if (cycles != INT32_MIN) {
        Serial.printf("Battery Cycles: %ld\n", (long)cycles);
        publishInt(MQTT_TOPIC_BATTERY_CYCLES, cycles);
      }

      // State of Health (0617)
      int32_t soh = gBC->getStateOfHealth();
      if (soh != INT32_MIN) {
        Serial.printf("State of Health: %ld\n", (long)soh);
        publishInt(MQTT_TOPIC_SOH, soh);
      }

      // Motor Distance (0619) — float array, publish first value
      std::vector<float> mDist = gBC->getMotorDistance();
      if (!mDist.empty()) {
        Serial.printf("Motor Distance: %.1f km (first of %d values)\n",
                       mDist[0], (int)mDist.size());
        publishFloat(MQTT_TOPIC_MOTOR_DISTANCE, mDist[0], 1);
      }

      // Power On Time (0602)
      int32_t pot = gBC->getPowerOnTime();
      if (pot != INT32_MIN) {
        Serial.printf("Power On Time: %ld s\n", (long)pot);
        publishInt(MQTT_TOPIC_POWER_ON_TIME, pot);
      }

      // Motor On Time (0605)
      int32_t mot = gBC->getMotorOnTime();
      if (mot != INT32_MIN) {
        Serial.printf("Motor On Time: %ld s\n", (long)mot);
        publishInt(MQTT_TOPIC_MOTOR_ON_TIME, mot);
      }

      // Ride Distance (0603) — float array, publish first value
      std::vector<float> rDist = gBC->getRideDistance();
      if (!rDist.empty()) {
        Serial.printf("Ride Distance: %.1f km (first of %d values)\n",
                       rDist[0], (int)rDist.size());
        publishFloat(MQTT_TOPIC_RIDE_DISTANCE, rDist[0], 1);
      }

      // Avg Ride Distance (0604)
      float avgDist = gBC->getAverageRideDistance();
      if (!isnan(avgDist)) {
        Serial.printf("Avg Ride Distance: %.1f km\n", avgDist);
        publishFloat(MQTT_TOPIC_AVG_RIDE_DISTANCE, avgDist, 1);
      }
    }

  } else if (bikeConnected && !gBC->isConnected()) {
    // --- Bike disconnected unexpectedly ---
    Serial.println("Bike disconnected unexpectedly");
    bikeConnected = false;
    publishStatus("bike_offline");
    // Clear stale retained values so HA doesn't act on phantom data
    clearRetainedTopic(MQTT_TOPIC_BATTERY);
    clearRetainedTopic(MQTT_TOPIC_VOLTAGE);
    gBC->disconnect();
  }
}
