#pragma once
#include <Arduino.h>

// =============================================================================
// User Configuration
// =============================================================================
// Copy secrets.h.example to secrets.h and fill in your values!
#include "secrets.h"

// ---------------------------------------------------------------------------
// MQTT Topics
// ---------------------------------------------------------------------------

constexpr const char* MQTT_TOPIC_BATTERY           = "brompton/battery";
constexpr const char* MQTT_TOPIC_VOLTAGE           = "brompton/voltage";
constexpr const char* MQTT_TOPIC_STATUS            = "brompton/status";
constexpr const char* MQTT_TOPIC_BATTERY_CYCLES    = "brompton/battery_cycles";
constexpr const char* MQTT_TOPIC_SOH               = "brompton/health";
constexpr const char* MQTT_TOPIC_MOTOR_DISTANCE    = "brompton/motor_distance";
constexpr const char* MQTT_TOPIC_POWER_ON_TIME      = "brompton/power_on_time";
constexpr const char* MQTT_TOPIC_MOTOR_ON_TIME     = "brompton/motor_on_time";
constexpr const char* MQTT_TOPIC_RIDE_DISTANCE     = "brompton/ride_distance";
constexpr const char* MQTT_TOPIC_AVG_RIDE_DISTANCE = "brompton/avg_ride_distance";

// ---------------------------------------------------------------------------
// Polling Intervals
// ---------------------------------------------------------------------------

// How often to read battery/voltage and send keepalive (prevents bike sleep)
constexpr unsigned long READ_INTERVAL = 30000;   // 30s

// How often to retry connecting when the bike is offline
constexpr unsigned long POLL_INTERVAL = 60000;   // 60s

// How often to read diagnostic values (cycles, health, motor stats)
constexpr unsigned long DIAG_INTERVAL = 300000;  // 5 min