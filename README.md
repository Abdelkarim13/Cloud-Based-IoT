<div align="center">

# Cloud-Based IoT Monitoring and Remote Control System

**An ESP32 system that monitors temperature, humidity and motor speed, and controls a lamp, a fan and a DC motor from anywhere through ThingsBoard Cloud.**

![Platform](https://img.shields.io/badge/Platform-ESP32-E7352C?style=flat-square&logo=espressif&logoColor=white)
![ESP-IDF](https://img.shields.io/badge/ESP--IDF-v5.x-E7352C?style=flat-square&logo=espressif&logoColor=white)
![Language](https://img.shields.io/badge/Language-C-00599C?style=flat-square&logo=c&logoColor=white)
![FreeRTOS](https://img.shields.io/badge/RTOS-FreeRTOS-4CAF50?style=flat-square)
![MQTT](https://img.shields.io/badge/Protocol-MQTT-660066?style=flat-square&logo=mqtt&logoColor=white)
![TLS](https://img.shields.io/badge/Security-TLS-2E7D32?style=flat-square)
![ThingsBoard](https://img.shields.io/badge/Cloud-ThingsBoard-305680?style=flat-square)
![Wi-Fi](https://img.shields.io/badge/Wi--Fi-2.4_GHz-0078D4?style=flat-square&logo=wifi&logoColor=white)

</div>

---

## Table of Contents

- [Overview](#overview)
- [Dashboard](#dashboard)
- [Features](#features)
- [System Architecture](#system-architecture)
- [Hardware Components](#hardware-components)
- [Wiring](#wiring)
- [Project Structure](#project-structure)
- [Getting Started](#getting-started)
- [Cloud Interface](#cloud-interface)
- [Firmware Design](#firmware-design)
- [Safety](#safety)
- [Troubleshooting](#troubleshooting)

## Overview

This project connects an **ESP32-WROOM-32** to **ThingsBoard Cloud** over **MQTT secured with TLS**. The board publishes sensor readings and actuator states as telemetry, and accepts remote commands through ThingsBoard **server-side RPC**. The firmware is written in C with **ESP-IDF v5.x** and **FreeRTOS**.

## Dashboard

The **ESP32 Control Panel** on ThingsBoard Cloud shows live readings, controls the lamp, fan and motor speed, and plots the history of temperature, humidity and RPM.

![ThingsBoard dashboard with gauges, lamp and fan switches, motor speed slider and history charts](docs/Dashboard.png)

## Features

- **Environment monitoring:** temperature and humidity from a DHT11 sensor
- **Speed measurement:** motor RPM from an IR slotted sensor, counted by the ESP32 hardware pulse counter (PCNT)
- **Remote switching:** 220 VAC lamp and 12 V fan
- **Motor speed control:** 0–100 % using 20 kHz PWM, with a soft ramp to reduce inrush current
- **Secure communication:** MQTT over TLS with server certificate verification
- **Fail-safe:** the motor stops automatically if the connection stays lost
- **Automatic Wi-Fi reconnection**

## System Architecture

```mermaid
flowchart LR
    USER["User<br/>Web browser"] <--> TB["ThingsBoard Cloud<br/>Dashboard and RPC"]
    TB <-->|"MQTT over TLS :8883"| ESP["ESP32-WROOM-32"]

    DHT["DHT11"] -->|"GPIO4"| ESP
    IR["IR slotted sensor"] -->|"GPIO18"| ESP

    ESP -->|"GPIO32"| R1["Relay: lamp"] --> LAMP["220 VAC lamp"]
    ESP -->|"GPIO27"| R2["Relay: fan"] --> FAN["12 V fan"]
    ESP -->|"GPIO33 PWM, GPIO26"| DRV["L298N driver"] --> MOTOR["DC motor with disk"]
    MOTOR -.->|"slotted disk"| IR
```

## Hardware Components

### Controller

| Component | Qty | Role |
|---|:---:|---|
| ESP32-WROOM-32 DevKit | 1 | Main controller and Wi-Fi connectivity |

### Sensors

| Component | Qty | Role |
|---|:---:|---|
| DHT11 | 1 | Temperature and humidity measurement |
| IR slotted optical sensor module | 1 | Pulse detection for RPM measurement |
| Encoder disk (20 slots) | 1 | Mounted on the motor shaft, passes through the IR sensor |

### Actuators

| Component | Qty | Role |
|---|:---:|---|
| DC motor | 1 | Variable-speed load |
| DC fan, 12 V | 1 | On/off controlled load |
| Lamp, 220 VAC | 1 | On/off controlled load |

### Drivers and Switching

| Component | Qty | Role |
|---|:---:|---|
| L298N motor driver | 1 | Drives the DC motor with PWM speed control |
| 1-channel relay module (5 V coil, 250 VAC contacts) | 2 | Switches the lamp and the fan |

### Power Supply

| Source | Supplies |
|---|---|
| 12 V battery | L298N / DC motor and fan |
| 5 V battery | Relay modules |
| USB or regulated 5 V | ESP32 board |
| ESP32 3V3 pin | DHT11 and IR sensor module |
| 220 VAC mains | Lamp |

## Wiring

### Signal Connections

| ESP32 Pin | Connected To | Type | Notes |
|:---:|---|---|---|
| GPIO4 | DHT11 DATA | Bidirectional | Open-drain with pull-up |
| GPIO18 | IR sensor D0 | Input | Rising edges counted |
| GPIO32 | Lamp relay IN | Output | Level set by `LAMP_ACTIVE_LEVEL` |
| GPIO27 | Fan relay IN | Output | Level set by `FAN_ACTIVE_LEVEL` |
| GPIO33 | L298N ENB | PWM output | Remove the ENB jumper |
| GPIO26 | L298N IN4 | Output | Held HIGH |
| GND | L298N IN3 | Ground | Fixes the rotation direction |

### Load Connections

| Load | Connection |
|---|---|
| DC motor | L298N OUT3 and OUT4 |
| L298N power | 12 V (+) to the `12V` terminal, 12 V (−) to `GND` |
| 12 V fan | 12 V (+) → relay COM, relay NO → fan (+), fan (−) → 12 V (−) |
| 220 VAC lamp | Mains live → relay COM, relay NO → lamp, neutral → lamp |

### Important Notes

- Connect the grounds of the ESP32, L298N, 12 V battery, 5 V battery and sensors together.
- ESP32 inputs are **not 5 V tolerant**. Power the DHT11 and IR sensor module from **3.3 V**.
- Many relay modules are **active LOW**. If a relay behaves inversely, set its `*_ACTIVE_LEVEL` to `0`.

> [!WARNING]
> **High voltage.** The lamp runs on 220 VAC, which can cause serious injury or death. Disconnect mains power before wiring, insulate every exposed terminal, place the mains side in a closed enclosure, and ask a qualified person to check it.

## Project Structure

```text
.
├── CMakeLists.txt
├── docs/
│   └── Dashboard.png       # Dashboard screenshot
├── main/
│   ├── CMakeLists.txt
│   ├── main.c              # Application firmware
│   └── Certs/
│       └── cert.h          # ThingsBoard Cloud root CA certificates
└── README.md
```

## Getting Started

### Prerequisites

- [ESP-IDF v5.x](https://docs.espressif.com/projects/esp-idf/en/stable/esp32/get-started/index.html), installed and exported in your terminal
- A [ThingsBoard Cloud](https://thingsboard.cloud/) account
- A 2.4 GHz Wi-Fi network

### 1. Create the Device in ThingsBoard

1. Add a new device from the **Devices** page.
2. Copy its **access token**.

### 2. Clone the Repository

```bash
git clone <repository-url>
cd <repository-folder>
```

### 3. Configure the Firmware

Edit the user configuration section in `main/main.c`:

```c
#define WIFI_SSID           "your_ssid"
#define WIFI_PASSWORD       "password"

#define TB_BROKER_URI       "mqtts://mqtt.thingsboard.cloud:8883"
#define TB_ACCESS_TOKEN     "your_token"
```

For the EU cloud, use `mqtts://mqtt.eu.thingsboard.cloud:8883`.

> [!IMPORTANT]
> Never commit your real Wi-Fi password or device token to a public repository.

### 4. Build and Flash

```bash
idf.py set-target esp32
idf.py build
idf.py -p <PORT> flash monitor
```

Replace `<PORT>` with your serial port, for example `COM3` on Windows or `/dev/ttyUSB0` on Linux.

## Cloud Interface

### MQTT Topics

| Purpose | Topic | Direction |
|---|---|---|
| Telemetry | `v1/devices/me/telemetry` | Device → Cloud |
| RPC request | `v1/devices/me/rpc/request/{requestId}` | Cloud → Device |
| RPC response | `v1/devices/me/rpc/response/{requestId}` | Device → Cloud |

### Telemetry

Published every **5 seconds** with QoS 1.

| Key | Type | Unit | Description |
|---|---|---|---|
| `temperature` | number | °C | DHT11 temperature |
| `humidity` | number | %RH | DHT11 relative humidity |
| `rpm` | number | rev/min | Measured motor speed (last 1 s window) |
| `motorSpeed` | integer | % | Applied PWM duty |
| `lamp` | boolean | — | Lamp state |
| `fan` | boolean | — | Fan state |

```json
{"rpm":120,"lamp":true,"fan":false,"motorSpeed":60,"temperature":25.0,"humidity":48.0}
```

`temperature` and `humidity` are left out of a message if the sensor read fails.

### RPC Methods

| Method | Parameter | Response | Description |
|---|---|---|---|
| `setLamp` | `true` / `false` | `true` / `false` | Turn the lamp on or off |
| `getLamp` | — | `true` / `false` | Read the lamp state |
| `setFan` | `true` / `false` | `true` / `false` | Turn the fan on or off |
| `getFan` | — | `true` / `false` | Read the fan state |
| `setMotorSpeed` | `0`–`100` | `0`–`100` | Set motor speed (values are clamped) |
| `getMotorSpeed` | — | `0`–`100` | Read motor speed |

Example request:

```json
{"method": "setMotorSpeed", "params": 75}
```

### Dashboard Widgets

| Widget | Data Key or RPC Method |
|---|---|
| Temperature, humidity and RPM gauges | `temperature`, `humidity`, `rpm` |
| Lamp switch | `setLamp`, `getLamp` |
| Fan switch | `setFan`, `getFan` |
| Motor speed slider (0–100 %) | `setMotorSpeed`, `getMotorSpeed` |
| Temperature & Humidity chart | `temperature`, `humidity` |
| RPM chart | `rpm` |

## Firmware Design

### Execution Model

| Context | Priority | Responsibility |
|---|:---:|---|
| `offline_task` | 10 | Checks the connection every 100 ms and stops the motor when offline |
| `telemetry_task` | 5 | Measures RPM every 1 s, reads the DHT11 and publishes every 5 s |
| MQTT event handler | ESP-MQTT default | Handles connection events and RPC commands |

### Configurable Parameters

| Macro | Default | Description |
|---|:---:|---|
| `ENCODER_PPR` | `20` | Pulses per motor revolution |
| `OFFLINE_STOP_MS` | `10000` | Offline time before the motor stops |
| `SAMPLE_PERIOD_MS` | `1000` | RPM sampling period |
| `PUBLISH_EVERY_N` | `5` | Samples per telemetry message |
| `MOTOR_RAMP_STEPS` | `8` | Steps in a speed change |
| `MOTOR_RAMP_STEP_MS` | `25` | Delay between ramp steps |
| `LAMP_ACTIVE_LEVEL` | `1` | Lamp relay active level |
| `FAN_ACTIVE_LEVEL` | `1` | Fan relay active level |

## Safety

- All actuators are initialized **off** at startup.
- If Wi-Fi or MQTT stays disconnected for about **10 seconds**, the motor is stopped immediately, without a ramp.
- The countdown starts when the firmware **detects** the loss. A silent internet outage is detected through the MQTT keepalive (15 s), so the total delay is longer.
- The motor stays stopped after reconnection until a new command arrives.
- The lamp and fan **keep their last state** while offline.

## Troubleshooting

| Problem | What to Check |
|---|---|
| Cannot connect to ThingsBoard | Access token, broker region, and that port 8883 is not blocked |
| `DHT read failed` | DHT11 wiring on GPIO4, 3.3 V supply and common ground |
| RPM is always 0 | D0 on GPIO18, disk alignment inside the sensor slot, sensor power |
| Motor does not spin | 12 V supply, ENB jumper removed, IN3 to GND, common ground |
| Relay works inversely | Set `LAMP_ACTIVE_LEVEL` or `FAN_ACTIVE_LEVEL` to `0` |
| Motor stops by itself | Wi-Fi signal and MQTT connection (offline fail-safe) |

<div align="center">

</div>