# ESP32 W5500 Ethernet-to-Wi-Fi Bridge

A firmware project that uses an **ESP32** and a **W5500 Ethernet controller** to forward network packets between a wired Ethernet connection and Wi-Fi stations connected to the ESP32 SoftAP.

The W5500 communicates with the ESP32 over SPI. When the Ethernet link comes up, the firmware starts a Wi-Fi access point. Packets received from Ethernet are queued and forwarded to Wi-Fi, while packets received from Wi-Fi are transmitted through the Ethernet interface.

> **Project status:** This README describes the implementation in the current source file. Hardware testing, supported ESP32 targets, and any additional project components should be documented as they are confirmed.

## Features

- W5500 Ethernet interface over SPI.
- Wi-Fi SoftAP interface.
- Packet forwarding in both directions:
  - Wi-Fi to Ethernet
  - Ethernet to Wi-Fi
- FreeRTOS queue and task for Ethernet-to-Wi-Fi forwarding, helping handle the throughput difference between Ethernet and Wi-Fi.
- Ethernet link events control the Wi-Fi interface:
  - Wi-Fi starts when the Ethernet link is connected.
  - Wi-Fi stops when the Ethernet link is disconnected.
- Supports up to four connected Wi-Fi stations, based on the current configuration.

## Hardware

### Required components

- ESP32 development board
- W5500 Ethernet module
- SPI wiring between the ESP32 and W5500
- Ethernet cable and an Ethernet network

### Pin configuration

The current source code uses the following GPIO assignments. Change these definitions in the source if your board uses different pins.

| W5500 signal | ESP32 GPIO |
|---|---:|
| CS | GPIO 5 |
| MOSI | GPIO 23 |
| MISO | GPIO 19 |
| SCLK | GPIO 18 |
| RESET | GPIO 17 |
| INT | GPIO 16 |

The SPI bus is configured to run at **20 MHz**.

## Wi-Fi configuration

The current source defines these SoftAP settings:

| Setting | Current value |
|---|---|
| SSID | `ESP Eth2-Wi-Fi Test` |
| Password | Open network (no password) |
| Authentication | `WIFI_AUTH_OPEN` |
| Channel | 1 |
| Maximum stations | 4 |

To change the SSID, edit `WIFI_SSID` in the source code.

**Security note:** The current access point is open and does not require a password. Do not use this configuration on a public or untrusted network. To protect access, configure a password and an appropriate WPA2/WPA3 authentication mode before deployment. The `WIFI_PSWD` macro is currently defined but is not applied to the Wi-Fi configuration.

## How it works

1. Initialize NVS and the default ESP event loop.
2. Create a FreeRTOS queue and the Ethernet-to-Wi-Fi forwarding task.
3. Initialize the Wi-Fi driver in SoftAP mode.
4. Reset the W5500 and initialize the SPI bus.
5. Create the W5500 MAC and PHY, then install and start the Ethernet driver.
6. When the Ethernet link is connected:
   - Read the Ethernet MAC address.
   - Apply that MAC address to the Wi-Fi SoftAP interface.
   - Start Wi-Fi.
7. Forward packets between the two interfaces:
   - **Wi-Fi to Ethernet:** transmit received Wi-Fi packets using `esp_eth_transmit()`.
   - **Ethernet to Wi-Fi:** enqueue received Ethernet packets and transmit them from a dedicated task using `esp_wifi_internal_tx()`.

The queue is used because Ethernet can receive packets faster than Wi-Fi can transmit them.

## Software requirements

- ESP-IDF
- A supported ESP-IDF target compatible with the selected ESP32 board
- The W5500 Ethernet MAC/PHY drivers available in the ESP-IDF environment

This source uses ESP-IDF Ethernet, Wi-Fi, SPI, GPIO, FreeRTOS, event, and NVS APIs. It also uses internal Wi-Fi APIs (`esp_wifi_internal_*`), which may be version-dependent.

## Build and flash

Open a terminal in the ESP-IDF project directory and make sure the ESP-IDF environment is active.

```bash
idf.py --version
idf.py set-target <your-esp32-target>
idf.py build
idf.py -p <serial-port> flash monitor
```

Replace:

- `<your-esp32-target>` with the target for your development board, such as `esp32` or `esp32s3`.
- `<serial-port>` with your board's serial device, such as `/dev/ttyUSB0` on Linux.

If the target has already been configured for this project, you do not need to run `idf.py set-target` again.

To leave the serial monitor, press `Ctrl+]`.

## Usage

1. Connect the ESP32 to the W5500 module using the pin mapping above.
2. Connect the W5500 Ethernet port to your network using an Ethernet cable.
3. Build and flash the firmware.
4. Open the serial monitor and check the log output.
5. Once the Ethernet link is detected, look for the configured Wi-Fi SSID.
6. Connect a Wi-Fi device to the ESP32 access point.

The current firmware starts the SoftAP only after the Ethernet link reports `ETHERNET_EVENT_CONNECTED`.

## Important notes and limitations

- This project forwards packets between Ethernet and Wi-Fi; it is not documented as a NAT router.
- The current SoftAP is open. Add authentication before using it outside a controlled test environment.
- The implementation uses internal ESP-IDF Wi-Fi APIs. Their availability and behavior can vary between ESP-IDF versions.
- The current source enables Ethernet promiscuous mode and uses a custom Ethernet input path. Review these settings if adapting the firmware to another network topology or ESP-IDF release.
- The source currently configures a maximum of four Wi-Fi stations.
- Confirm the exact ESP32 board, ESP-IDF version, wiring, and network topology before treating the firmware as production-ready.

## Troubleshooting

| Symptom | Things to check |
|---|---|
| W5500 is not detected or Ethernet does not start | Check SPI wiring, CS/RESET/INT pins, power, ground, and the Ethernet cable. |
| Wi-Fi SSID does not appear | Confirm that the Ethernet link is up; the firmware starts Wi-Fi after the Ethernet connected event. |
| Build errors involving `esp_wifi_internal_*` | Check compatibility with your ESP-IDF version and the internal API declarations available in that release. |
| No packets pass through | Check the Ethernet link, Wi-Fi station connection, network configuration, and serial logs. |

## License

No license has been specified yet. Add a `LICENSE` file before publishing if you want others to be able to reuse, modify, or distribute this project.
