# Brompton Electric BLE Monitor

This is a fork of https://github.com/Druidus/brompton-electric-ble that adds WireGuard support, which the original maintainer refuses to merge. I also changed to default to ESP32-dev instead of ESP32-C3.

An ESP32-based BLE monitor for the **Brompton Electric Mk1** e-bike. Reads battery level, voltage, health metrics, and ride statistics via Bluetooth Low Energy, then publishes them to **Home Assistant** via MQTT for dashboard display and charge automation. Only works when the battery is connected to the bike.

## Why this exists

The Brompton Electric Mk1 uses a proprietary BLE protocol with custom UUIDs and an AES-encrypted pairing passkey derived from the bike's frame number. Until now, the only open-source project addressing this was [G21-Goose/Electric-Brompton-Controller](https://github.com/G21-Goose/Electric-Brompton-Controller), which provides the BLE controller library but no home automation integration.

This project builds on G21-Goose's work and adds:

- **WiFi + MQTT connectivity** for Home Assistant integration
- **Home Assistant MQTT Discovery** — sensors appear automatically in HA
- **Keepalive polling** — prevents the bike from sleeping during charging
- **NVS bond persistence** — BLE pairing survives power cycles
- **Full diagnostic readout** — battery cycles, state of health, motor distance, power-on time, and more
- **Charge automation ready** — pair with a smart plug for automatic charge cutoff at 80%

## Hardware

| Component | Notes |
|-----------|-------|
| ESP32-dev | Any ESP32 with BLE 5 support works |
| USB-C cable | **Use a quality cable** — a loose USB connection causes the ESP32 to disconnect, which looks identical to a bike/BLE problem |
| Smart plug (optional) | For charge automation, e.g. Nous A1T with Tasmota |
| Brompton Electric Mk1 | The bike you want to monitor |

### Wiring

No external components needed beyond the ESP32 itself. The ESP32 connects to the bike purely over BLE. Power via USB (from a PC, wall adapter, or a smart plug's USB port for autonomous operation).

## Setup

### 1. Find your frame number

The frame number is **engraved on the bike frame** — it is NOT the serial number printed on a sticker. It's typically a 6-digit number.

### 2. Configure secrets

```bash
cp src/secrets.h.example src/secrets.h
```

Edit `src/secrets.h` with your WiFi credentials, MQTT broker details, and the bike's frame number.

Optionally configure a WireGuard connection, for example in case you would like to use a mobile hotspot.

### 3. Flash the firmware

Install [PlatformIO](https://platformio.org/), then:

```bash
pio run --target upload
```

Connect the ESP32 via USB-C and specify the port if needed:

```bash
pio run --target upload --upload-port /dev/ttyACM0
```

### 4. Home Assistant

The ESP32 publishes MQTT Discovery messages on startup, so sensors appear in Home Assistant automatically (under Settings → Devices & Services → MQTT).

**Sensors created:**

| Sensor | MQTT Topic | Description |
|--------|-----------|-------------|
| Battery | `brompton/battery` | Battery charge level (%) |
| Voltage | `brompton/voltage` | Battery voltage (V) |
| Battery Cycles | `brompton/battery_cycles` | Number of charge cycles |
| Battery Health | `brompton/health` | State of Health (%) |
| Motor Distance | `brompton/motor_distance` | Motor-assisted distance (km) |
| Power On Time | `brompton/power_on_time` | Total power-on time (s) |
| Motor On Time | `brompton/motor_on_time` | Motor active time (s) |
| Ride Distance | `brompton/ride_distance` | Ride distance (km) |
| Avg Ride Distance | `brompton/avg_ride_distance` | Average ride distance (km) |
| Status | `brompton/status` | Connection status (online/offline/connecting) |

### 5. Charge automation (optional)

Create a Home Assistant automation to control a smart plug:

```yaml
alias: "Brompton charge limit 80%"
description: "Turn off charger at 80%, turn on below 20%"
triggers:
  - trigger: numeric_state
    entity_id: sensor.brompton_battery
    above: 80
    id: battery_high
  - trigger: numeric_state
    entity_id: sensor.brompton_battery
    below: 20
    id: battery_low
actions:
  - choose:
      - conditions:
          - condition: trigger
            id: battery_high
        sequence:
          - action: switch.turn_off
            target:
              entity_id: switch.your_smart_plug
      - conditions:
          - condition: trigger
            id: battery_low
        sequence:
          - action: switch.turn_on
            target:
              entity_id: switch.your_smart_plug
```

## BLE Protocol

The Brompton Electric Mk1 exposes two primary GATT services:

### Main service `105C6761-74BF-4FFE-94EA-F8BA79F20600`

| Characteristic suffix | Function | Type | Access |
|----------------------|----------|------|--------|
| `0602` | Power On Time | int32 | Read |
| `0603` | Ride Distance | float[] | Read |
| `0604` | Avg Ride Distance | float | Read |
| `0605` | Motor On Time | int32 | Read |
| `0611` | Lights | int32 | Read/Write |
| `0612` | Assistance Level | int32 | Read/Write |
| `0615` | Battery % | float (IEEE 754) | Read/Notify |
| `0616` | Battery Cycles | int32 | Read |
| `0617` | State of Health | int32 | Read |
| `0619` | Motor Distance | float[] | Read |
| `061A` | Battery Voltage | float | Read |

### Sensor service `95F99ABC-871D-4167-A032-7283D612BD00`

| Characteristic suffix | Function | Type | Access |
|----------------------|----------|------|--------|
| `BD01` | Odometer | float | Read/Notify |
| `BD02` | Speed | float | Read/Notify |
| `BD03` | Torque | float | Read/Notify |
| `BD04` | Cadence | float | Read/Notify |

### Pairing

The BLE passkey is derived from the bike's frame number:

1. Pad the frame number to 16 bytes (ASCII, null-padded)
2. AES-128-ECB encrypt with key `[0x01, 0x02, ..., 0x10]`
3. Take the first 2 bytes of the ciphertext as a big-endian 16-bit value
4. Format as a zero-padded 6-digit decimal number

Example: frame `123456` → passkey `042137`

The bond is stored in the ESP32's NVS flash and survives power cycles. Multiple bonds are possible — the ESP32 can connect even while the official app is paired. However, simultaneous active connections from two devices may cause interference.

### Keepalive

The bike disables BLE after ~2 minutes of inactivity. The firmware prevents this by writing to the lights characteristic (`0611`) every 30 seconds as a keepalive pulse. This keeps the connection alive during charging.

## Configuration

All user-configurable settings are in `src/config.h`:

| Setting | Default | Description |
|---------|---------|-------------|
| `READ_INTERVAL` | 30000 ms | How often to read battery/voltage (keepalive) |
| `POLL_INTERVAL` | 60000 ms | How often to retry connecting when bike is offline |
| `DIAG_INTERVAL` | 300000 ms | How often to read diagnostic values (cycles, health, etc.) |

## Known issues

- **Multiple bonds** — The Brompton can pair with multiple devices (ESP32 + official app). Simultaneous active connections may interfere with each other.
- **Battery read occasionally fails** — Voltage reads are more reliable than battery % reads. The firmware handles this gracefully.
- **Characteristics with no data** — The following characteristics are defined in the protocol but return no usable values on our test bike: `0603` (Ride Distance), `0604` (Avg Ride Distance), `0611` (Lights — read returns nothing useful, but write works as keepalive), `0619` (Motor Distance). These may require the bike to be in a specific mode or may not be populated on all firmware versions.
- **State of Health (`0617`) appears implausible** — The value returned (96) does not clearly correspond to a percentage or other expected unit. Further investigation is needed to determine the correct interpretation.
- **6 unassigned GATT services** — The bike exposes ~48 additional characteristics in 6 services that have not been reverse-engineered yet. A temperature characteristic may exist among them.
- **`led_control.cpp/h`** — These files are included from the original G21-Goose project for button/LED control on development boards. They are not used by the MQTT monitor firmware but are kept for reference and development.

## Credits

- **[G21-Goose/Electric-Brompton-Controller](https://github.com/G21-Goose/Electric-Brompton-Controller)** — The original BLE controller library and pairing algorithm. This project's `BromptonController.cpp/h` is based on their work, extended with debug callbacks and NVS persistence.
- **[NimBLE-Arduino](https://github.com/h2zero/NimBLE-Arduino)** — Lightweight BLE stack for ESP32, essential for the Brompton's custom pairing flow (ESP-IDF's built-in SMP stack does not work).

## License

MIT — see [LICENSE](LICENSE)
