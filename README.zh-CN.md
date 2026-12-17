# 用 ESP32-P4 和四路 Wi-Fi CSI 识别人体活动

[![Host tests](https://github.com/SmartArduino/esp32-p4-wifi-csi/actions/workflows/host-tests.yml/badge.svg)](https://github.com/SmartArduino/esp32-p4-wifi-csi/actions/workflows/host-tests.yml)

[English](README.md) · [观看实机演示](https://youtu.be/Ptpz9IlcO38) · [接线和烧录](docs/bring-up.md) · [USB 协议](Iot_Contest-main/components/uidesign/usb_host_csi/README.md)

**从行走到坐下，屏幕如何变化？** 在视频 [第 54 秒](https://youtu.be/Ptpz9IlcO38?t=54) 和 [第 71 秒](https://youtu.be/Ptpz9IlcO38?t=71) 对比屏幕左下角，“行走”切换为“坐姿”。模型使用的是四块接收板采集到的 Wi-Fi 信道状态信息（CSI）。拍摄演示的相机不参与推理。

![一块 C5 发包，四块 C5 接收，S3 经 SPI 汇总，P4 经 USB 接收后运行模型](docs/signal-path.svg)

## 硬件和工程

| 数量 | 工程 | 工作内容 |
| --- | --- | --- |
| 1 块 | [C5-Send](C5-Send) | 独立发送端，默认在 5 GHz 信道 36、HT20 下以 10 Hz 发送 ESP-NOW 计数包。 |
| 4 块 | [C5-Receiver](C5-Receiver) | 同一份固件烧到四块接收板，等待 S3 下发配置，分别采集来自发送端的 CSI。 |
| 1 块 | [S3-BaseBoard](S3-BaseBoard) | 管理四路片选，通过 SPI 取帧，使用原生 USB CDC 向上位机推流。 |
| 1 块 | [Iot_Contest-main](Iot_Contest-main) | **ESP32-P4 端**，运行 ESP-DL 推理、LVGL 显示和本地告警。工程使用 P4 Function EV Board BSP、16 MB Flash、PSRAM 和 1024 × 600 触控屏。 |

**整套需要五块 C5**，其中接收底板上装四块。另有一块独立发送端。原理图包括 [C5 采集核心板](CSI采集部分原理图/C5采集核心板原理图.pdf)、[C5 发送端烧录底板](CSI采集部分原理图/发送端C5烧录底板原理图.pdf) 和 [S3 接收底板](CSI采集部分原理图/接收端S3采集底板原理图.pdf)。

## 第一次运行

先克隆整个仓库，保留 [共享组件](components) 和四个工程的相对位置。

```sh
git clone https://github.com/SmartArduino/esp32-p4-wifi-csi.git
cd esp32-p4-wifi-csi
```

按照[构建和烧录步骤](docs/bring-up.md#build-and-flash)分别处理四个工程。C5、S3 使用 ESP-IDF v6.1.0，P4 使用 v5.5.4。

**首次上电需要单独启用 S3 采集和 USB 推流。** 先把 S3 原生 USB CDC 接到电脑，关闭占用串口的监视器。把下方的 `COM7` 换成实际端口。

```sh
python -m pip install pyserial
python tools/configure_s3.py --port COM7
python tools/configure_s3.py --port COM7 --enable-p4
```

第一条脚本命令只读配置。带 `--enable-p4` 的命令会保存三项设置，开启上电采集、开启 USB 推流、关闭 SD 卡写入。已有采集任务需要保留 SD 记录时，先检查当前配置。工具不会主动重启底板。

将 S3 的 USB CDC 口改接到 P4 的 USB Host 口，给发送端供电，复位 S3。在 P4 串口确认 USB 已打开、CSI 帧数递增，模型开始输出 `label=` 和四类分数。上电画面默认显示“空置”，仅看到它还无法确认有数据进入模型。

## 模型和演示范围

[预处理代码](Iot_Contest-main/components/uidesign/usb_host_csi/posture/csi_posture_integration.c)将每路复数 CSI 转成幅度和去趋势相位。四块板形成八个通道，[推理组件](Iot_Contest-main/components/csi_posture_detect)按 57 个子载波位置、20 个时间步构造 INT8 输入 `[1, 57, 20, 8]`，窗口每次滑动 3 步。

| 类别编号 | 输出 | 含义 |
| --- | --- | --- |
| 0 | `empty` | 空置或静态场景 |
| 1 | `falling` | 疑似跌倒，触发本地弹窗和声音 |
| 2 | `sitting` | 坐姿 |
| 3 | `walking` | 行走或移动 |

[公开视频](https://youtu.be/Ptpz9IlcO38)包含采集板讲解、P4 显示、行走和坐姿。仓库提供[已量化模型](Iot_Contest-main/components/csi_posture_detect/models/p4)，没有训练数据、跨房间准确率或多人骨骼坐标。[跌倒提醒](Iot_Contest-main/components/uidesign/fall_detection_alarm/fall_detection_alarm.c)按分类标签触发，低置信度也可能报警，仅适合原型演示。

## 本地运行和资料

公开版默认 Wi-Fi 凭据为空，停用云端请求及远程上报。ESP-NOW 计数包采用未加密广播。请在参与者知情同意的环境中使用。详见[联网、存储及测试说明](docs/bring-up.md#local-settings)。

相关项目包括 [RuView](https://github.com/ruvnet/RuView)、[ESPectre](https://github.com/francescopace/espectre) 和乐鑫 [esp-csi](https://github.com/espressif/esp-csi)。各部分保留原有署名和许可说明，详见[组件与资源说明](docs/notices.md)。

## 更多 ESP32-P4 项目

下面几个项目运行在 [ESPP4-A 开发板](https://github.com/SmartArduino/ESPP4-A) 上：模组内置双频 Wi-Fi 和 BLE，带 5 寸触摸屏和摄像头。本 CSI 项目基于乐鑫 Function EV Board，尚未移植到这块板子。

- [xiaozhi-esp32-p4-a](https://github.com/SmartArduino/xiaozhi-esp32-p4-a)：小智 AI 语音助手移植。
- [esp32-p4-home-hub](https://github.com/SmartArduino/esp32-p4-home-hub)：内置 MQTT 服务器和自动化的智能家居中枢。
- [esp32-p4-ha-panel](https://github.com/SmartArduino/esp32-p4-ha-panel)：Home Assistant 触摸中控屏，带摄像头推流。
- [esp32-p4-airscope](https://github.com/SmartArduino/esp32-p4-airscope)：双频 Wi-Fi 分析仪和 BLE 扫描。
- [awesome-esp32-p4](https://github.com/SmartArduino/awesome-esp32-p4)：130 多个 ESP32-P4 开源项目。
