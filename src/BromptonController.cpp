/*
 * BromptonController.cpp
 *
 * BLE controller for Brompton Electric Mk1 e-bike.
 * Handles pairing, connection, and GATT characteristic reads/writes.
 *
 * Based on G21-Goose/Electric-Brompton-Controller, extended with:
 * - Debug callbacks for pairing diagnostics
 * - NVS bond persistence (CONFIG_BT_NIMBLE_NVS_PERSIST)
 * - Authentication state tracking
 * - Relaxed device name matching (substring instead of exact)
 *
 * License: MIT
 */

#include "Arduino.h"
#include "BromptonController.h"
#include "mbedtls/aes.h"

// ---------------------------------------------------------------------------
// GATT Service and Characteristic UUIDs
// ---------------------------------------------------------------------------

// Main service — battery, motor, lights, ride statistics
static const char* BROMPTON_SERVICE         = "105c6761-74bf-4ffe-94ea-f8ba79f20600";
static const char* BROMPTON_ASSIST_CHAR      = "105c6761-74bf-4ffe-94ea-f8ba79f20612";

// Sensor service — odometer, speed, torque, cadence
static const char* BROMPTON_ODOMETER_SVC     = "95f99abc-871d-4167-a032-7283d612bd00";
static const char* BROMPTON_ODOMETER_CHAR    = "95f99abc-871d-4167-a032-7283d612bd01";
static const char* BROMPTON_SPEED_CHAR      = "95f99abc-871d-4167-a032-7283d612bd02";
static const char* BROMPTON_TORQUE_CHAR      = "95f99abc-871d-4167-a032-7283d612bd03";
static const char* BROMPTON_CADENCE_CHAR     = "95f99abc-871d-4167-a032-7283d612bd04";

// Main service characteristics
static const char* BROMPTON_RIDE_DISTANCE_CHAR    = "105c6761-74bf-4ffe-94ea-f8ba79f20603";
static const char* BROMPTON_POWER_ON_TIME_CHAR    = "105c6761-74bf-4ffe-94ea-f8ba79f20602";
static const char* BROMPTON_AVG_RIDE_DISTANCE_CHAR = "105c6761-74bf-4ffe-94ea-f8ba79f20604";
static const char* BROMPTON_MOTOR_ON_TIME_CHAR    = "105c6761-74bf-4ffe-94ea-f8ba79f20605";
static const char* BROMPTON_LIGHTS_CHAR           = "105c6761-74bf-4ffe-94ea-f8ba79f20611";
static const char* BROMPTON_BATTERY_CHAR          = "105c6761-74bf-4ffe-94ea-f8ba79f20615";
static const char* BROMPTON_BATTERY_CYCLES_CHAR   = "105c6761-74bf-4ffe-94ea-f8ba79f20616";
static const char* BROMPTON_SOH_CHAR              = "105c6761-74bf-4ffe-94ea-f8ba79f20617";
static const char* BROMPTON_MOTOR_DISTANCE_CHAR   = "105c6761-74bf-4ffe-94ea-f8ba79f20619";
static const char* BROMPTON_AKKU_VOLTAGE_CHAR     = "105c6761-74bf-4ffe-94ea-f8ba79f2061a";

// ---------------------------------------------------------------------------
// Constructor — derives BLE passkey from frame number
// ---------------------------------------------------------------------------

BromptonController::BromptonController(const char* frameNumber)
  : frame(String(frameNumber)),
    svcUUID(NimBLEUUID(BROMPTON_SERVICE)),
    assistUUID(NimBLEUUID(BROMPTON_ASSIST_CHAR)),
    batteryUUID(NimBLEUUID(BROMPTON_BATTERY_CHAR)),
    lightsUUID(NimBLEUUID(BROMPTON_LIGHTS_CHAR))
{
  String pass = generate_passkey(frame.c_str());
  passkey = pass.toInt();
}

// ---------------------------------------------------------------------------
// Passkey generation
//
// The Brompton's BLE passkey is derived from the frame number:
//   1. Pad frame number to 16 bytes (ASCII, null-padded)
//   2. AES-128-ECB encrypt with key [0x01, 0x02, ..., 0x10]
//   3. Take first 2 bytes of ciphertext as big-endian uint16
//   4. Format as zero-padded 6-digit decimal string
//
// Example: frame "896922" -> passkey "006619"
// ---------------------------------------------------------------------------

String BromptonController::generate_passkey(const char* frame) {
  uint8_t key[16];
  for (int i = 0; i < 16; ++i) key[i] = i + 1;

  uint8_t input[16] = {0};
  size_t flen = strlen(frame);
  if (flen > 16) flen = 16;
  memcpy(input, frame, flen);

  uint8_t out[16];
  mbedtls_aes_context aes;
  mbedtls_aes_init(&aes);
  mbedtls_aes_setkey_enc(&aes, key, 128);
  mbedtls_aes_crypt_ecb(&aes, MBEDTLS_AES_ENCRYPT, input, out);
  mbedtls_aes_free(&aes);

  uint16_t v = ((uint16_t)out[0] << 8) | out[1];
  char buf[8];
  snprintf(buf, sizeof(buf), "%06u", (unsigned)v);
  return String(buf);
}

// ---------------------------------------------------------------------------
// BLE initialization
// ---------------------------------------------------------------------------

void BromptonController::begin() {
  // Set to true only for a one-time bond reset when pairing fails.
  // Leave false for normal operation — the bond is persisted in NVS flash.
  const bool CLEAR_BONDS = false;

  NimBLEDevice::init("");
  if (CLEAR_BONDS) NimBLEDevice::deleteAllBonds();

  // Brompton requires: bonding + MITM + secure connections
  NimBLEDevice::setSecurityAuth(true, true, true);  // bond, MITM, SC
  NimBLEDevice::setSecurityIOCap(BLE_HS_IO_KEYBOARD_ONLY);
  NimBLEDevice::setSecurityPasskey(passkey);
}

// ---------------------------------------------------------------------------
// Connect to the bike
// ---------------------------------------------------------------------------

bool BromptonController::connect(int scanMs, int connectTimeoutMs,
                                  int retryDelayMs, int maxRetries) {
  int attempts = 0;
  while (true) {
    attempts++;

    // Scan for the bike
    Serial.println("Scanning for Brompton...");
    NimBLEScan* pScan = NimBLEDevice::getScan();
    pScan->setActiveScan(true);
    pScan->start(scanMs);
    delay(scanMs + 50);

    NimBLEScanResults results = pScan->getResults();
    NimBLEAddress addr;
    bool found = false;

    for (int i = 0; i < results.getCount(); ++i) {
      const NimBLEAdvertisedDevice* adv = results.getDevice(i);
      if (adv && adv->haveName() &&
          adv->getName().find("Brompton") != std::string::npos) {
        addr = adv->getAddress();
        found = true;
        Serial.printf("Found bike: %s\n", addr.toString().c_str());
        break;
      }
    }

    if (!found) {
      if (maxRetries > 0 && attempts >= maxRetries) return false;
      delay(retryDelayMs);
      continue;
    }

    // Connect and wait for authentication
    client = NimBLEDevice::createClient();
    client->setClientCallbacks(new ClientCallbacks(this), true);
    client->setConnectTimeout(connectTimeoutMs);

    if (client->connect(addr)) {
      Serial.println("BLE connected, waiting for auth...");

      unsigned long authStart = millis();
      while (!authed && millis() - authStart < 10000) {
        delay(100);
      }
      Serial.printf("Auth done: authed=%d after %lums\n",
                     authed, millis() - authStart);

      if (!authed) {
        Serial.println("Auth timeout, disconnecting");
        client->disconnect();
        NimBLEDevice::deleteClient(client);
        client = nullptr;
        return false;
      }

      // Wait for service discovery to settle
      delay(3000);

      NimBLERemoteService* svc = client->getService(svcUUID);
      if (!svc) {
        NimBLEDevice::deleteClient(client);
        client = nullptr;
        return false;
      }

      assistCh  = svc->getCharacteristic(assistUUID);
      batteryCh = svc->getCharacteristic(batteryUUID);
      lightsCh  = svc->getCharacteristic(lightsUUID);
      return true;
    }

    NimBLEDevice::deleteClient(client);
    client = nullptr;
    if (maxRetries > 0 && attempts >= maxRetries) return false;
    delay(retryDelayMs);
  }
}

// ---------------------------------------------------------------------------
// Disconnect
// ---------------------------------------------------------------------------

void BromptonController::disconnect() {
  if (client) {
    if (client->isConnected()) client->disconnect();
    NimBLEDevice::deleteClient(client);
    client = nullptr;
  }
}

bool BromptonController::isConnected() {
  return client && client->isConnected();
}

// ---------------------------------------------------------------------------
// Assistance level (0612) — read/write
// ---------------------------------------------------------------------------

bool BromptonController::setAssistance(int32_t level) {
  if (!client || !client->isConnected() || !assistCh) return false;
  uint8_t buf[4];
  buf[0] = level & 0xFF;
  buf[1] = (level >> 8) & 0xFF;
  buf[2] = (level >> 16) & 0xFF;
  buf[3] = (level >> 24) & 0xFF;
  assistCh->writeValue(buf, 4, true);
  return true;
}

int32_t BromptonController::getAssistance() {
  if (!client || !client->isConnected() || !assistCh) return INT32_MIN;
  std::string val = assistCh->readValue();
  if (val.size() < 4) return INT32_MIN;
  return (uint8_t)val[0] | ((uint8_t)val[1] << 8) |
         ((uint8_t)val[2] << 16) | ((uint8_t)val[3] << 24);
}

// ---------------------------------------------------------------------------
// Battery (0615) — float, IEEE 754
// ---------------------------------------------------------------------------

float BromptonController::getBattery() {
  if (!client || !client->isConnected()) return NAN;
  if (!batteryCh) {
    NimBLERemoteService* svc = client->getService(svcUUID);
    if (svc) batteryCh = svc->getCharacteristic(NimBLEUUID(BROMPTON_BATTERY_CHAR));
  }
  if (!batteryCh) return NAN;
  std::string val = batteryCh->readValue();
  if (val.size() < 4) return NAN;
  float f;
  memcpy(&f, val.data(), 4);
  return f;
}

// ---------------------------------------------------------------------------
// Lights (0611) — int32, read/write (also used as keepalive)
// ---------------------------------------------------------------------------

bool BromptonController::setLights(int val) {
  if (!client || !client->isConnected()) return false;
  if (!lightsCh) {
    NimBLERemoteService* svc = client->getService(svcUUID);
    if (svc) lightsCh = svc->getCharacteristic(NimBLEUUID(BROMPTON_LIGHTS_CHAR));
  }
  if (!lightsCh) return false;
  uint8_t buf[4];
  buf[0] = val & 0xFF;
  buf[1] = (val >> 8) & 0xFF;
  buf[2] = (val >> 16) & 0xFF;
  buf[3] = (val >> 24) & 0xFF;
  lightsCh->writeValue(buf, 4, true);
  return true;
}

int32_t BromptonController::getLights() {
  if (!client || !client->isConnected()) return INT32_MIN;
  if (!lightsCh) {
    NimBLERemoteService* svc = client->getService(svcUUID);
    if (svc) lightsCh = svc->getCharacteristic(NimBLEUUID(BROMPTON_LIGHTS_CHAR));
  }
  if (!lightsCh) return INT32_MIN;
  std::string v = lightsCh->readValue();
  if (v.size() < 4) return INT32_MIN;
  int32_t r;
  memcpy(&r, v.data(), 4);
  return r;
}

// ---------------------------------------------------------------------------
// Battery diagnostics
// ---------------------------------------------------------------------------

int32_t BromptonController::getBatteryCycles() {
  return readInt32(BROMPTON_BATTERY_CYCLES_CHAR);
}

int32_t BromptonController::getStateOfHealth() {
  return readInt32(BROMPTON_SOH_CHAR);
}

float BromptonController::getAkkuVoltage() {
  return readFloat(BROMPTON_AKKU_VOLTAGE_CHAR);
}

// ---------------------------------------------------------------------------
// Motor and ride statistics
// ---------------------------------------------------------------------------

int32_t BromptonController::getPowerOnTime() {
  return readInt32(BROMPTON_POWER_ON_TIME_CHAR);
}

int32_t BromptonController::getMotorOnTime() {
  return readInt32(BROMPTON_MOTOR_ON_TIME_CHAR);
}

float BromptonController::getAverageRideDistance() {
  return readFloat(BROMPTON_AVG_RIDE_DISTANCE_CHAR);
}

std::vector<float> BromptonController::getRideDistance() {
  return readFloatArray(BROMPTON_RIDE_DISTANCE_CHAR);
}

std::vector<float> BromptonController::getMotorDistance() {
  return readFloatArray(BROMPTON_MOTOR_DISTANCE_CHAR);
}

// ---------------------------------------------------------------------------
// Sensor service (95F99ABC-...) — odometer, speed, torque, cadence
// ---------------------------------------------------------------------------

float BromptonController::getOdometer() {
  return readSensorFloat(BROMPTON_ODOMETER_CHAR);
}

float BromptonController::getSpeed() {
  return readSensorFloat(BROMPTON_SPEED_CHAR);
}

float BromptonController::getTorque() {
  return readSensorFloat(BROMPTON_TORQUE_CHAR);
}

float BromptonController::getCadence() {
  return readSensorFloat(BROMPTON_CADENCE_CHAR);
}

// ---------------------------------------------------------------------------
// Private helpers — reduce boilerplate for characteristic reads
// ---------------------------------------------------------------------------

int32_t BromptonController::readInt32(const char* charUUID) {
  if (!client || !client->isConnected()) return INT32_MIN;
  NimBLERemoteService* svc = client->getService(svcUUID);
  if (!svc) return INT32_MIN;
  NimBLERemoteCharacteristic* ch = svc->getCharacteristic(NimBLEUUID(charUUID));
  if (!ch) return INT32_MIN;
  std::string v = ch->readValue();
  if (v.size() < 4) return INT32_MIN;
  int32_t r;
  memcpy(&r, v.data(), 4);
  return r;
}

float BromptonController::readFloat(const char* charUUID) {
  if (!client || !client->isConnected()) return NAN;
  NimBLERemoteService* svc = client->getService(svcUUID);
  if (!svc) return NAN;
  NimBLERemoteCharacteristic* ch = svc->getCharacteristic(NimBLEUUID(charUUID));
  if (!ch) return NAN;
  std::string v = ch->readValue();
  if (v.size() < 4) return NAN;
  float f;
  memcpy(&f, v.data(), 4);
  return f;
}

std::vector<float> BromptonController::readFloatArray(const char* charUUID) {
  std::vector<float> out;
  if (!client || !client->isConnected()) return out;
  NimBLERemoteService* svc = client->getService(svcUUID);
  if (!svc) return out;
  NimBLERemoteCharacteristic* ch = svc->getCharacteristic(NimBLEUUID(charUUID));
  if (!ch) return out;
  std::string v = ch->readValue();
  size_t count = v.size() / 4;
  out.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    float f;
    memcpy(&f, v.data() + i * 4, 4);
    out.push_back(f);
  }
  return out;
}

float BromptonController::readSensorFloat(const char* charUUID) {
  if (!client || !client->isConnected()) return NAN;
  NimBLERemoteService* svc = client->getService(NimBLEUUID(BROMPTON_ODOMETER_SVC));
  if (!svc) return NAN;
  NimBLERemoteCharacteristic* ch = svc->getCharacteristic(NimBLEUUID(charUUID));
  if (!ch) return NAN;
  std::string v = ch->readValue();
  if (v.size() < 4) return NAN;
  float f;
  memcpy(&f, v.data(), 4);
  return f;
}
