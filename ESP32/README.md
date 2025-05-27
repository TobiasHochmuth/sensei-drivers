# csilogger

Project to extract CSI from the ESP32

## Building

1. Set target: `idf.py set-target esp32s3` (currently supported: esp32s3, esp32c6, esp32)
2. (should not be necessary, but check it is enabled): `menuconfig -> Component config -> Wi-Fi -> [*] WiFi CSI`
3. Connect ESP32, preferably via USB port marked "USB" (if port marked "UART" is used on S3/C6, adjust macro and baudrate in main.cc, refer to [table below](#Tested-Boards). For standard ESP32 no adjustment is needed.)
4. Build and flash: `idf.py flash`
5. Note down serial device file (unix) / port name (windows) for this device

### Operation Mode

The ESP32 can operate in four "modes". Modes can be switched at runtime via USB serial command.

1. *Passive*:
 The device collects CSI data from all suitable frames on the current wifi channel and sends the data over USB to the receiver (PC)
2. *ActiveFREE*:
 The device does not log CSI itself but transmits wifi frames on the current wifi channel, either continuously or N times when instructed to do so via USB serial command.
3. *ActiveSTA*:
 (not implemented)
4. *ActiveAP*:
(not implemented)

### Tested Boards

| Board | Controller | UART Bridge | Max Baudrate (datasheet) | USB benchmark result (CDC; UART) | WiFi Tx Benchmark result | Notes |
| ----------- | ----------- | ----------- | ----------- | ----------- | ----------- | ----------- |
| C6 DevKitC | esp32c6 | CP2102N | 3000000 | 3.15 Mbit/s; not tested | 6000 packets/s | CDC: only 1 Mbit/s on Windows, 802.11ax, max cpu clk 160MHz Important: the official esp-idf for C6 is broken and does not report L-LTF CSI data. It does report HT-LTF CSI data, but this is in the wrong order. An issue in the esp-idf has been opened |
| S3 DevKitC | esp32s3 | CP2102N | 3000000 | 3.15 Mbit/s; not tested | 3000 packets/s | CDC: only 2 Mbit/s on Windows, no 802.11ax, max cpu clk 240MHz |
| AZDelivery WROOM32 | esp32 | CP2102 | 921600 | n/a; not tested | 1000 packets/s | no 802.11ax, max cpu clk 240MHz, at 240MHz only 750 packets/s tx |

Note that CSI for 40 MHz is currently broken because of the official esp-idf.
