/*
 * BromptonController.h
 *
 * BLE controller for Brompton Electric Mk1 e-bike.
 * Handles pairing, connection, and GATT characteristic reads/writes.
 *
 * Based on G21-Goose/Electric-Brompton-Controller, extended with
 * debug callbacks, NVS bond persistence, and auth state tracking.
 *
 * License: MIT
 */

#pragma once
#include <Arduino.h>
#include <NimBLEDevice.h>
#include <vector>
#include <limits>

class BromptonController {
public:
  BromptonController(const char* frameNumber);

  /// Initialize BLE stack with Brompton pairing settings.
  void begin();

  /// Scan for and connect to the bike. Returns true on success.
  bool connect(int scanMs = 5000, int connectTimeoutMs = 10000,
               int retryDelayMs = 5000, int maxRetries = 0);

  /// Disconnect and free the BLE client.
  void disconnect();

  /// Check if the BLE client is connected.
  bool isConnected();

  /// Check if authentication completed successfully.
  bool isAuthed() { return authed; }

  // --- Assistance level (0612) ---
  bool setAssistance(int32_t level);
  int32_t getAssistance();

  // --- Lights (0611) — also used as keepalive write ---
  bool setLights(int val);
  int32_t getLights();

  // --- Battery (0615, 0616, 0617, 061A) ---
  float getBattery();           // charge level (%)
  int32_t getBatteryCycles();   // charge cycle count
  int32_t getStateOfHealth();   // battery health (%)
  float getAkkuVoltage();       // battery voltage (V)

  // --- Motor and ride statistics (0602, 0603, 0604, 0605, 0619) ---
  int32_t getPowerOnTime();
  std::vector<float> getRideDistance();
  float getAverageRideDistance();
  int32_t getMotorOnTime();
  std::vector<float> getMotorDistance();

  // --- Sensor service (95F99ABC-...) ---
  float getOdometer();
  float getSpeed();
  float getTorque();
  float getCadence();

private:
  String frame;
  uint32_t passkey = 0;
  NimBLEClient* client = nullptr;
  NimBLERemoteCharacteristic* assistCh = nullptr;
  NimBLERemoteCharacteristic* batteryCh = nullptr;
  NimBLERemoteCharacteristic* lightsCh = nullptr;
  bool authed = false;

  NimBLEUUID svcUUID;
  NimBLEUUID assistUUID;
  NimBLEUUID batteryUUID;
  NimBLEUUID lightsUUID;

  /// Derive BLE passkey from frame number via AES-128-ECB.
  String generate_passkey(const char* frame);

  // --- Private read helpers (reduce boilerplate) ---
  int32_t readInt32(const char* charUUID);
  float readFloat(const char* charUUID);
  std::vector<float> readFloatArray(const char* charUUID);
  float readSensorFloat(const char* charUUID);

  // --- BLE event callbacks ---
  class ClientCallbacks : public NimBLEClientCallbacks {
  public:
    ClientCallbacks(BromptonController* parent) : parent(parent) {}

    void onConnect(NimBLEClient* pClient) override {
      Serial.println("[CB] onConnect");
    }

    void onDisconnect(NimBLEClient* pClient, int reason) override {
      Serial.printf("[CB] onDisconnect reason=%d\n", reason);
      parent->authed = false;
    }

    void onPassKeyEntry(NimBLEConnInfo& connInfo) override {
      Serial.printf("[CB] onPassKeyEntry -> injecting passkey %u\n", parent->passkey);
      NimBLEDevice::injectPassKey(connInfo, parent->passkey);
    }

    uint32_t onPassKeyDisplay(NimBLEConnInfo& connInfo) override {
      Serial.printf("[CB] onPassKeyDisplay -> returning %u\n", parent->passkey);
      return parent->passkey;
    }

    void onConfirmPasskey(NimBLEConnInfo& connInfo, uint32_t pin) override {
      Serial.printf("[CB] onConfirmPasskey pin=%u -> confirming\n", pin);
      NimBLEDevice::injectConfirmPasskey(connInfo, true);
    }

    void onAuthenticationComplete(NimBLEConnInfo& connInfo) override {
      Serial.printf("[CB] onAuthenticationComplete success=%d bonded=%d\n",
        connInfo.isEncrypted(), connInfo.isBonded());
      parent->authed = connInfo.isEncrypted();
    }

  private:
    BromptonController* parent;
  };
};