# Wi-Fi CSI activity recognition on ESP32-P4

[![Host tests](https://github.com/SmartArduino/esp32-p4-wifi-csi/actions/workflows/host-tests.yml/badge.svg)](https://github.com/SmartArduino/esp32-p4-wifi-csi/actions/workflows/host-tests.yml)

[简体中文](README.zh-CN.md) · [Watch the hardware demo](https://youtu.be/Ptpz9IlcO38) · [Schematics](#hardware) · [First boot](#first-boot) · [USB protocol](Iot_Contest-main/components/uidesign/usb_host_csi/README.md)

**Can Wi-Fi tell walking from sitting?** [Watch the lower-left corner of the screen at 0:54](https://youtu.be/Ptpz9IlcO38?t=54), then [jump to 1:11](https://youtu.be/Ptpz9IlcO38?t=71). The label changes from 行走 (walking) to 坐姿 (sitting). An ESP32-P4 runs the classifier locally using Wi-Fi channel state information (CSI). The camera filming the demo supplies no input to the model.

![One ESP32-C5 transmitter, four ESP32-C5 receivers on an ESP32-S3 baseboard, and an ESP32-P4 running ESP-DL](docs/signal-path.svg)

The repository includes all four firmware projects, the [INT8 model](Iot_Contest-main/components/csi_posture_detect/models/p4), three schematic PDFs and a USB setup tool. A PC is useful for flashing and setup. The P4 handles inference and display on its own once configured.

## Hardware

| Quantity | Firmware | What the board does |
| --- | --- | --- |
| 1 | [C5-Send](C5-Send) | Transmits an ESP-NOW counter at 10 Hz on Wi-Fi channel 36, 5 GHz, HT20. |
| 4 | [C5-Receiver](C5-Receiver) | Each C5 captures CSI from the same sender. Flash the same image to all four. |
| 1 | [S3-BaseBoard](S3-BaseBoard) | Configures the receivers, polls four SPI chip selects and streams records over native USB CDC. |
| 1 | [Iot_Contest-main](Iot_Contest-main) | ESP32-P4 with PSRAM, 16 MB flash, USB host and a 1024 × 600 touch display. Uses the ESP32-P4 Function EV Board BSP. |

**Board drawings** · [C5 core board](CSI采集部分原理图/C5采集核心板原理图.pdf) · [C5 transmitter carrier](CSI采集部分原理图/发送端C5烧录底板原理图.pdf) · [S3 receiver baseboard](CSI采集部分原理图/接收端S3采集底板原理图.pdf)

The receiver baseboard has four C5 slots. The transmitter is a **fifth** C5, separate from the array. [Check GPIO assignments and USB roles](docs/bring-up.md) before substituting boards.

## First boot

Clone the entire repository. The receiver and S3 projects share [components](components) via relative paths.

```sh
git clone https://github.com/SmartArduino/esp32-p4-wifi-csi.git
cd esp32-p4-wifi-csi
```

Build and flash [each project](docs/bring-up.md#build-and-flash) in its own ESP-IDF environment. Use **v6.1.0 for C5/S3** and **v5.5.4 for P4**.

Connect the S3 **native USB CDC** port to your PC. Close serial monitors and replace `COM7` below with the actual CDC port.

```sh
python -m pip install pyserial
python tools/configure_s3.py --port COM7
python tools/configure_s3.py --port COM7 --enable-p4
```

The first tool call only reads settings. **The second saves a new startup configuration** with capture and USB streaming on and SD writes off. A fresh S3 otherwise boots with capture and streaming off. Skip the write if you need to preserve an existing recording setup.

Connect the S3 CDC port to the P4 USB **host** with a data cable. Power the transmitter and reset the S3. Look for `CDC device opened`, advancing CSI counts, then `label=` and four scores on the P4 console. The initial `empty` screen alone does not establish a working link.

## What the model sees

[Preprocessing](Iot_Contest-main/components/uidesign/usb_host_csi/posture/csi_posture_integration.c) converts complex CSI samples into amplitude and detrended phase. Four receivers give eight channels. The [inference component](Iot_Contest-main/components/csi_posture_detect) uses 57 subcarrier positions over a 20-step window and advances three steps between estimates. ESP-DL receives an INT8 tensor of shape `[1, 57, 20, 8]`.

| ID | Label | Display | Interpretation |
| --- | --- | --- | --- |
| 0 | `empty` | 空置 | Empty or static scene |
| 1 | `falling` | 跌倒 | Fall-like motion, triggers a local dialog and sound |
| 2 | `sitting` | 坐姿 | Seated person |
| 3 | `walking` | 行走 | Walking or moving |

The video covers hardware, walking and sitting. The four labels describe a scene, with no joint coordinates or individual tracking. This prototype comes without a training dataset or measured accuracy across rooms. The [alarm](Iot_Contest-main/components/uidesign/fall_detection_alarm/fall_detection_alarm.c) acts on the winning label even at low confidence. Treat it as a demonstration only.

## Local operation

The public build has empty Wi-Fi defaults. Cloud requests and remote alerts are disabled by default. The ESP-NOW counter is broadcast without encryption. Only use the setup in a space where people have agreed to sensing. [Bring-up notes](docs/bring-up.md#local-settings) cover optional networking, storage and testing.

## Related work and notices

[RuView](https://github.com/ruvnet/RuView) explores Wi-Fi sensing and edge inference. [ESPectre](https://github.com/francescopace/espectre) documents ESP32 CSI motion sensing and hardware setup. [Espressif esp-csi](https://github.com/espressif/esp-csi) covers CSI acquisition and examples. These projects are useful references for the signal path and experiments.

The P4 directory includes its [original license](Iot_Contest-main/LICENSE). The [model component manifest](Iot_Contest-main/components/csi_posture_detect/idf_component.yml) lists MIT. Generated UI files carry separate NXP notices. See [component and asset notes](docs/notices.md) for scope.

## More ESP32-P4 projects

These run on the [ESPP4-A dev board](https://github.com/SmartArduino/ESPP4-A), an ESP32-P4 board with dual-band Wi-Fi and BLE inside the module, a 5-inch touch screen and a camera. This CSI project targets the Espressif Function EV Board and has not been ported to it.

- [xiaozhi-esp32-p4-a](https://github.com/SmartArduino/xiaozhi-esp32-p4-a): port of the XiaoZhi AI voice assistant.
- [esp32-p4-home-hub](https://github.com/SmartArduino/esp32-p4-home-hub): smart-home hub with a built-in MQTT broker and automations.
- [esp32-p4-ha-panel](https://github.com/SmartArduino/esp32-p4-ha-panel): Home Assistant touch panel with a camera stream.
- [esp32-p4-airscope](https://github.com/SmartArduino/esp32-p4-airscope): dual-band Wi-Fi analyzer and BLE scanner.
- [awesome-esp32-p4](https://github.com/SmartArduino/awesome-esp32-p4): 130+ open-source projects for the ESP32-P4.
