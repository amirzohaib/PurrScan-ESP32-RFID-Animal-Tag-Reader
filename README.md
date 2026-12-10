# PurrScan

ESP32 firmware and a local web dashboard for a 134.2 kHz animal microchip reader.
The reader tested for this project is marked **WW-134K-SMD**.

> **Hardware safety:** The antenna terminals can carry high-voltage RF. Keep them insulated and do not connect them to the ESP32. The reader's LED output is not connected; GPIO 15 is reserved in firmware but disabled pending electrical verification.

| Reader module, front | Reader module, back |
| --- | --- |
| ![Front of the reader module](hardware/reader-module-front.jpeg) | ![Back of the reader module](hardware/reader-module-back.jpeg) |

## Features

- Validates Format A ASCII frames and their XOR checksum before displaying IDs.
- Supports selectable **Auto**, **Format A**, and experimental **Format B** input modes.
- Shows tag ID, status, animal ID, checksum, and a country name/flag when the code is in the built-in lookup.
- Copies the tag ID to the clipboard; light and dark themes are available.
- Stores up to 1,000 tag visits in ESP32 internal flash, with CSV export and browser print-to-PDF.
- Provides Wi-Fi setup and reader power controls in the hamburger menu.

## Hardware

### Required parts

- ESP32 DevKit with a classic ESP32-WROOM-32 (the firmware target is `esp32:esp32:esp32`).
- 134.2 kHz animal-tag reader module.
- Matching antenna coil and connecting wires.
- An FDX-B animal tag for testing.

### Buying the reader module

The tested board is marked `WW-134K-SMD`. I could not verify a canonical manufacturer or a consistently available seller for this exact board, so these are **marketplace search links, not endorsements**:

- [Search AliExpress for WW-134K-SMD](https://www.aliexpress.com/wholesale?SearchText=WW-134K-SMD)
- [Search eBay for WW-134K-SMD](https://www.ebay.com/sch/i.html?_nkw=WW-134K-SMD)

Before ordering, confirm the board marking, pinout, supply voltage, UART output format, and support for **134.2 kHz FDX-B**. Similar-looking 125 kHz or 13.56 MHz modules are not compatible. The supplied `EWL-134B` datasheet may describe a related product, but its relationship to the tested `WW-134K-SMD` board has not been verified. The third-party PDF is intentionally not included in this repository.

The tested antenna is approximately `97 × 97 mm`; its inductance was measured at `761 µH` (measurement frequency/settings were not recorded). Keep the antenna leads insulated and away from metal and GPIO wiring.

### Wiring

| Reader module pin | Label | ESP32 DevKit |
| ---: | --- | --- |
| 1 | LED | **Leave unconnected.** GPIO 15 monitoring is disabled; GPIO 15 is a boot-strapping pin. |
| 2 | RXD | GPIO 17 (UART2 TX) |
| 3 | TXD | GPIO 16 (UART2 RX) |
| 4 | GND | GND |
| 5 | VCC | 3V3 recommended |
| 6 | ON/OFF | GPIO 4 |
| 7–8 | Unlabeled | Leave unconnected |
| 9–10 | ANT | The two antenna coil leads only |

Use a clean 3.3 V supply where possible. Do not connect the module's LED output to an ESP32 pin until its voltage, polarity, and level during reset have been measured. GPIO 15 is a strapping pin; a non-strapping GPIO such as GPIO 27 may be a better choice after confirming the signal is safe for 3.3 V logic.

## Build and upload

### Arduino IDE

1. Install **ESP32 by Espressif Systems** using Boards Manager.
2. Open `firmware/PurrScan/PurrScan.ino`.
3. Select **ESP32 Dev Module** (`esp32:esp32:esp32`) and the connected serial port.
4. Click **Upload**. Open Serial Monitor at `115200` baud to see connection and IP messages.

### Arduino CLI

Install Arduino CLI and the ESP32 core, then run these commands from the repository root:

```sh
arduino-cli core update-index
arduino-cli core install esp32:esp32
arduino-cli compile --fqbn esp32:esp32:esp32 firmware/PurrScan
arduino-cli upload --fqbn esp32:esp32:esp32 --port COM17 firmware/PurrScan
```

Replace `COM17` with the ESP32's serial port on your computer (for example, `/dev/ttyUSB0` on many Linux systems or `/dev/cu.usbserial-*` on macOS).

## First-time Wi-Fi setup

If no saved network is available, the ESP32 starts an open setup network named **CatTag-RFID-Setup**. Connect to it and browse to `http://192.168.4.1`; use **Wi-Fi setup** in the menu to enter your home network credentials. After it connects, open `http://catrfid.local` or the IP address printed in Serial Monitor.

There are **no Wi-Fi passwords or home-network credentials in the firmware source**. Credentials entered through the web form are stored in the ESP32's NVS after a successful connection. The setup access point and web interface have no authentication; HTTP is unencrypted. Use only on a trusted network, and do not expose the device or forward its ports to the internet.

## Using PurrScan

- Keep the reader powered and bring an FDX-B tag near the coil. The landing page shows the ID and a small status below it.
- Use **Copy tag ID** to copy the displayed ID.
- Use **Reader protocol** in the menu to select Auto, Format A, or Format B. The selection persists in NVS.
- **Format A** (`$...#`) has been tested with this reader. The firmware checks frame length, tag type, digits, and XOR checksum.
- **Format B** (STX/ETX) is an experimental decoder based on the `EWL-134B` datasheet. It has not been verified with this board; compare it to a known tag before relying on its output. Auto mode accepts either valid format.
- Tag history, CSV export, browser print-to-PDF, theme, Wi-Fi setup, reader power, and About are in the hamburger menu.
- The latest 1,000 tag visits are retained in internal flash. Timestamps are UTC when the ESP32 has synchronized time; otherwise they are shown as unavailable.
- Country names and flags come from a limited built-in lookup. Unknown codes remain visible; FDX-B codes 900 and above are manufacturer codes.

## Troubleshooting

- **No reads:** Check common ground, module power, coil connection, and GPIO 4 / module pin 6. Module TXD (pin 3) must connect to ESP32 GPIO 16.
- **Wrong protocol selected:** Try Auto first. If the reader's output is known, select the matching format in the menu.
- **Format B gives an unexpected ID:** Format B is unverified on this board; capture its UART output and compare the result against a known tag.
- **Short read distance:** Keep the coil away from metal and noisy power supplies; check the coil orientation and connections.
- **History unavailable:** Check the serial log for LittleFS/NVS errors. A failed filesystem mount after initialization is not automatically reformatted, to avoid erasing saved history.
- **LED monitoring:** Keep module pin 1 disconnected until its logic level and reset behavior are verified. GPIO 15 is a strapping pin.

## Repository contents

```text
.
├── .gitignore
├── .vscode/
│   └── arduino.json
├── firmware/
│   └── PurrScan/
│       └── PurrScan.ino
├── hardware/
│   ├── reader-module-back.jpeg
│   └── reader-module-front.jpeg
├── LICENSE
└── README.md
```

Generated build output, local dashboard screenshots, and the third-party datasheet are excluded by `.gitignore`. The supplied screenshots contain private network information and tag IDs; do not force-add them to a public repository.

## License

This project is released under the [MIT License](LICENSE).
