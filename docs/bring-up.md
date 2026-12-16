# From a fresh flash to the first label

[English overview](../README.md) · [中文首页](../README.zh-CN.md) · [SC v3 frames](../Iot_Contest-main/components/uidesign/usb_host_csi/README.md)

## Build and flash

Activate the full ESP-IDF environment for the version in the table with its export script. For P4, verify that the shell sets `ESP_IDF_VERSION` to `5.5`. The default ESP-Hosted configuration expects an ESP32-C6 companion over SDIO. Run the commands from the **project directory**, with the serial port of the board you intend to program. The first build downloads managed dependencies. Keep the directory layout intact. On Windows, a short ASCII-only checkout path helps keep generated paths manageable.

| Project | IDF | First configuration | Flash to |
| --- | --- | --- | --- |
| [C5-Send](../C5-Send) | 6.1.0 | `idf.py set-target esp32c5` | The separate transmitter |
| [C5-Receiver](../C5-Receiver) | 6.1.0 | `idf.py set-target esp32c5` | Each of the four receiver modules |
| [S3-BaseBoard](../S3-BaseBoard) | 6.1.0 | `idf.py set-target esp32s3` | The baseboard |
| [Iot_Contest-main](../Iot_Contest-main) | 5.5.4 | `idf.py set-target esp32p4` | The display board |

For example, in a v6.1.0 shell, with a receiver connected on COM5:

```sh
cd C5-Receiver
idf.py set-target esp32c5
idf.py build
idf.py -p COM5 flash
cd ..
```

Repeat the flash step on each receiver's programming port. For the other boards, repeat the sequence in the corresponding directory with the target from the table. Use `set-target` on a fresh checkout or when changing chips. It regenerates the project configuration. Use `idf.py -p COM5 monitor` on a console port and exit with Ctrl+]. The receiver console runs at 921600 baud.

The [P4 defaults](../Iot_Contest-main/sdkconfig.defaults) select pre-revision-3 silicon, 16 MB flash and PSRAM. Check chip revision and panel compatibility before flashing. [P4 dependencies](../Iot_Contest-main/main/idf_component.yml) select the Function EV Board BSP without its graphics library. The UI uses LVGL 8 and the model is embedded in flash. The included partition table has no separate model partition. Keep the default model location.

## Receiver wiring

The receiver carrier shares one SPI bus across all four C5s. [S3 GPIO definitions](../S3-BaseBoard/main/board_config.h) and [C5 GPIO definitions](../C5-Receiver/main/board_config.h) are the source for this map. Refer to the [S3 schematic](../CSI采集部分原理图/接收端S3采集底板原理图.pdf) for power, clocks and connector details.

| Signal | ESP32-S3 GPIO | ESP32-C5 GPIO |
| --- | --- | --- |
| SCLK | 12 | 6 |
| MOSI | 11 | 7 |
| MISO | 13 | 2 |
| HD | 9 | 4 |
| WP | 14 | 5 |
| CS for slots 0 / 1 / 2 / 3 | 10 / 3 / 8 / 18 | 10 on the corresponding module |

The S3 is the SPI master at 40 MHz. Each receiver waits in `WAIT_CONFIG` until the baseboard supplies its radio settings. Default capture uses channel 36, HT20 and a sender MAC filter. Check both [transmitter defaults](../C5-Send/main/csi_send_config.h) and [baseboard settings](../S3-BaseBoard/main/host_config.c) when changing radios. Saved settings can override the source defaults.

## Configure the S3 once

Use a USB **data** cable from the computer to the S3's native USB CDC port. The programming UART and the P4 console are different interfaces. Close anything holding the CDC port. From the repository root, replace `COM7` with the actual port, such as `/dev/ttyACM0` on Linux.

```sh
python -m pip install pyserial
python tools/configure_s3.py --port COM7
```

The first command below changes the S3's saved configuration. Use it only for the streaming profile. It leaves receiver settings and the slot mask unchanged.

```sh
python tools/configure_s3.py --port COM7 --enable-p4
python tools/configure_s3.py --port COM7
```

| Setting | Factory default | Streaming profile |
| --- | --- | --- |
| `capture_default_enabled` | false | true |
| `usb_push_enabled` | false | true |
| `sd_write_enabled` | true | false |

The tool checks the returned configuration, sends a partial `SET_CONFIG`, requests `SAVE_CONFIG` and reads back RAM. The firmware can already save during `SET_CONFIG`. If interrupted, read the current state before retrying. Reboot and read again to verify persistence. The tool does not send a start or reboot command. For four receivers, the default slot mask is `0x0F`.

## Verify the live path

Power the transmitter. Connect the S3 **device** port to the P4 **host** port and reset the S3. Use the P4 debug console for logs.

| Observation | What to check next |
| --- | --- |
| No `CDC device opened` | Confirm host/device roles and data cable. Defaults are VID `303A`, PID `4001`, CDC interface 0. |
| CDC opens but no `csi_progress` | Verify the three S3 settings above and reboot. If SD logging is enabled, check that the card mounted. Confirm the sender is running and that all four receivers got their settings. |
| Frames arrive but one slot is missing | Enable `USB_SC_BRIDGE_PRINT_CSI_RAW` temporarily in P4 menuconfig and check slot IDs 0–3, chip selects and board seating. |
| Only the initial empty state is visible | Look for `posture integration ready`, then `label=`, `score=` and four probabilities. The first estimate needs a full 20-step window. |
| Scores change but the label is unstable | Compare an empty room, walking and sitting without moving the antennas. Record placement and per-class results before making accuracy claims. |

With raw output off, the P4 logs progress every 256 CSI frames. A startup message alone does not confirm reception. The P4 groups receiver slots by arrival, with a 200 ms timeout checked when data arrives. It does not guarantee simultaneous RF sampling. The display refresh task runs every 500 ms.

## Local settings

- Wi-Fi credentials start empty on a fresh device. Stored NVS settings survive normal firmware updates. The optional network connection can synchronize the clock. An unset clock or a disconnected Wi-Fi indicator on the screen does not mean the separate C5s have stopped sampling.
- The public build disables the private backend. Temperature, humidity and other environmental fields can remain at their initial values. These fields are separate from CSI.
- For an existing compatible backend, the optional ignored file `Iot_Contest-main/components/uidesign/custom/csi_cloud_local.h` must define the string macros `CSI_CLOUD_BASE_URL`, `CSI_CLOUD_DEVICE_ID` and `CSI_CLOUD_PROJECT_KEY`. Use a trusted HTTPS endpoint. Creating this file enables the service calls. Rebuild the P4 and keep the header and resulting firmware private. No server is included.
- S3 recording can store CSI and source identifiers on the SD card. The streaming profile turns off those writes. Use consented test spaces and avoid publishing raw captures or private logs.

## Host tests

```sh
python -m unittest discover -s tools -v
```

The simulated port tests cover framing, CRC, response selection and settings readback. To exercise the P4 parser and decoder on a host with a C11 compiler, run these commands from the repository root in a POSIX shell.

```sh
src=Iot_Contest-main/components/uidesign/usb_host_csi
cc -std=c11 -Wall -Wextra -I"$src" tools/test_sc_stream.c "$src/sc_protocol.c" "$src/csi_push_decode.c" -o /tmp/test_sc_stream
/tmp/test_sc_stream
```

The C test sends four synthetic receiver records using four chunk sizes and two output capacities. It checks that every slot, timestamp and CSI payload survives fragmented and batched reads. Neither suite connects to boards or measures model accuracy.
