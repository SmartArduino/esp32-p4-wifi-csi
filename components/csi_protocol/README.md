# csi_protocol

`csi_protocol` 组件用于集中维护 C5（SPI Slave）与 S3（SPI Master）之间的 CSI 传输线协议定义。

- 头文件：`include/csi_spi_protocol.h`
- 协议版本：`CSI_SPI_PROTOCOL_VERSION = 4`
- 主要内容：命令字、状态码、请求/响应头、数据帧头、CRC 规则

## 1. 通信模型

当前协议采用“主机轮询 + 从机响应”的事务模型：

1. S3 发送请求头（`csi_spi_req_hdr_t`）
2. C5 返回响应头（`csi_spi_resp_hdr_t`）及可选负载
3. 读帧场景下，响应负载为完整 CSI 帧（`csi_spi_frame_hdr_t + csi_data + crc32`）

典型轮询流程：

```text
GET_INFO -> GET_STATUS -> READ_FRAME -> ACK_FRAME -> GET_STATUS -> ...
```

若设备在 `GET_INFO.features` 中声明了 `CSI_SPI_FEATURE_BURST_READ`，
S3 会优先使用批量读帧流程：

```text
GET_INFO -> GET_STATUS -> READ_FRAMES_BURST -> ACK_FRAME_RANGE -> ...
```

若设备在 `GET_INFO.features` 中声明了 `CSI_SPI_FEATURE_RECEIVER_CONFIG`，
推荐启动流程调整为：

```text
GET_INFO -> SET_RECEIVER_CONFIG -> APPLY_RECEIVER_CONFIG -> START_CAPTURE
    -> GET_STATUS -> READ_FRAME -> ACK_FRAME -> ...
```

这样可以让 C5 上电后先停留在 `WAIT_CONFIG`，由 S3 统一下发接收端
信道/CSI 配置，再正式进入采集。改信道时同样应先 `STOP_CAPTURE`，
再重新 `SET_RECEIVER_CONFIG -> APPLY_RECEIVER_CONFIG`。

## 1.1 特性位（`GET_INFO.features`）

| 位 | 宏 | 说明 |
| --- | --- | --- |
| bit0 | `CSI_SPI_FEATURE_ACK_REQUIRED` | 主机读帧后需要显式发送 `ACK_FRAME` |
| bit1 | `CSI_SPI_FEATURE_FAKE_SOURCE` | 设备当前支持/使用假 CSI 数据源 |
| bit2 | `CSI_SPI_FEATURE_CAPTURE_CONTROL` | 支持 `START_CAPTURE` / `STOP_CAPTURE` 命令 |
| bit3 | `CSI_SPI_FEATURE_RECEIVER_CONFIG` | 支持 S3 下发 Receiver 运行期配置 |
| bit4 | `CSI_SPI_FEATURE_BURST_READ` | 支持 `READ_FRAMES_BURST` 与 `ACK_FRAME_RANGE` |

## 1.2 命令语义

| 命令 | 说明 |
| --- | --- |
| `GET_INFO` | 获取设备唯一身份 `board_uid`、设备能力、最大帧长、队列深度和特性位 |
| `GET_STATUS` | 获取当前 retention window 状态，包括 `retained_frames/bytes` 以及最老/最新保留帧信息 |
| `READ_FRAME` | 按 `frame_id` 读取完整 CSI 帧 |
| `ACK_FRAME` | 确认指定 `frame_id` 已被主机消费 |
| `READ_FRAMES_BURST` | 从指定 `frame_id` 开始批量读取连续完整 CSI 帧 |
| `ACK_FRAME_RANGE` | 确认一段连续 `frame_id` 已被主机消费 |
| `START_CAPTURE` | 允许 C5 开始向 SPI 帧缓冲发布 CSI 样本 |
| `STOP_CAPTURE` | 停止向 SPI 帧缓冲发布新 CSI 样本 |
| `RESET_STATS` | 重置统计计数（例如 `dropped_frames`） |
| `SET_RECEIVER_CONFIG` | 写入待应用 Receiver 配置，不立即重建 Wi-Fi/CSI |
| `APPLY_RECEIVER_CONFIG` | 应用待配置并重建 Wi-Fi/CSI 接收链路 |
| `GET_RECEIVER_CONFIG` | 读取当前 active 或 pending Receiver 配置 |

`READ_FRAMES_BURST` 的请求参数约定：

- `arg0`: 起始 `frame_id`，填 0 表示从当前最老保留帧开始
- `arg1`: 本次最多返回帧数

`ACK_FRAME_RANGE` 的请求参数约定：

- `arg0`: 起始 `frame_id`
- `arg1`: 结束 `frame_id`，包含该帧

## 1.3 `GET_INFO` 关键字段说明

- `board_uid`
  由 C5 侧实际 Wi-Fi STA MAC 派生的稳定唯一物理板标识，用于跨重启、跨插槽识别“这块板是谁”。
- `source_mode`
  当前数据来源模式，区分真实 Wi-Fi CSI 与假数据生成器。
- `queue_depth`
  当前设备 retention window 的容量上限。
- `features`
  能力位集合，例如是否需要 `ACK_FRAME`、是否支持显式采集控制。

## 2. 校验规则

- 请求头/响应头/帧头：使用 `CRC16-CCITT`（poly `0x1021`, init `0xFFFF`）
- 整帧数据：使用 `CRC32`（IEEE, poly `0xEDB88320`）

约定：

- `header_crc16` 仅覆盖帧头（不含 CSI 负载）
- 帧尾 `crc32` 覆盖“帧头 + CSI 负载”

## 3. 请求头格式（`csi_spi_req_hdr_t`）

固定长度：`20` 字节。

```text
+--------+--------+---------+-----+-------------+-------+------+----------+
| magic  | ver    | cmd     | len | seq / arg0  | arg1  | crc16| reserved |
+--------+--------+---------+-----+-------------+-------+------+----------+
  2B       1B       1B        2B      2B + 4B      4B      2B      2B
```

字段偏移表：

| 偏移 | 长度 | 字段 | 说明 |
| --- | --- | --- | --- |
| 0 | 2 | `magic` | 固定为 `CSI_SPI_REQ_MAGIC` |
| 2 | 1 | `version` | 协议版本 |
| 3 | 1 | `cmd` | 命令码（`csi_spi_cmd_t`） |
| 4 | 2 | `payload_len` | 常规命令为 `0`；配置命令可携带 payload |
| 6 | 2 | `seq` | 请求序号，主机递增 |
| 8 | 4 | `arg0` | 命令参数 0 |
| 12 | 4 | `arg1` | 命令参数 1 |
| 16 | 2 | `crc16` | 头部 CRC16 |
| 18 | 2 | `reserved` | 预留 |

## 4. 响应头格式（`csi_spi_resp_hdr_t`）

固定长度：`18` 字节。

```text
+--------+--------+--------+------+----------+--------+------+----------+
| magic  | ver    | status | len  | dev/flag | seq    | crc16| reserved |
+--------+--------+--------+------+----------+--------+------+----------+
  2B       1B       1B       2B      1B+1B      2B      2B      2B
```

字段偏移表：

| 偏移 | 长度 | 字段 | 说明 |
| --- | --- | --- | --- |
| 0 | 2 | `magic` | 固定为 `CSI_SPI_RESP_MAGIC` |
| 2 | 1 | `version` | 协议版本 |
| 3 | 1 | `status` | 状态码（`csi_spi_status_t`） |
| 4 | 2 | `payload_len` | 后续负载长度 |
| 6 | 1 | `device_id` | 兼容旧日志保留的轻量提示值，不应用于主机侧真实设备识别 |
| 7 | 1 | `flags` | 响应标志位 |
| 8 | 2 | `echoed_seq` | 回显请求序号 |
| 10 | 4 | `session_id` | 会话标识 |
| 14 | 2 | `crc16` | 头部 CRC16 |
| 16 | 2 | `reserved` | 预留 |

## 5. CSI 数据帧格式（`csi_spi_frame_hdr_t`）

整帧布局（READ_FRAME 返回）：

```text
+-------------------------+----------------------+------------------+
| csi_spi_frame_hdr_t     | CSI payload bytes    | frame_crc32      |
| (固定头)                | (长度=csi_data_len)  | (4 bytes)        |
+-------------------------+----------------------+------------------+
```

其中：

- 固定头长度：`sizeof(csi_spi_frame_hdr_t)`（当前实现为 `45` 字节）
- 帧尾 CRC 长度：`4` 字节
- 最大整帧长度：`CSI_SPI_MAX_FRAME_SIZE`

帧头字段图示（按字节顺序）：

```text
0               8               16              24              32
+---------------+---------------+---------------+---------------+
| magic(2)      | ver(1)|hlen(1)| total_len(2) | dev(1)|flag(1)|
+---------------+---------------+---------------+---------------+
| session_id(4)                 | frame_id(4)                   |
+---------------------------------------------------------------+
| tx_seq(4)                     | local_timestamp_us(4)          |
+---------------------------------------------------------------+
| source_mac[6]         | rssi | noise| rate | ch   | sig_len(2)|
+---------------------------------------------------------------+
| rx_state | fft_gain | agc_gain | fmt | csi_data_len(2) | rsv0 |
+---------------------------------------------------------------+
| header_crc16(2)                                              |
+---------------------------------------------------------------+
```

帧头字段偏移表：

| 偏移 | 长度 | 字段 | 说明 |
| --- | --- | --- | --- |
| 0 | 2 | `magic` | 固定为 `CSI_SPI_FRAME_MAGIC` |
| 2 | 1 | `version` | 协议版本 |
| 3 | 1 | `header_len` | 帧头长度 |
| 4 | 2 | `total_len` | 整帧总长度（含帧尾 CRC） |
| 6 | 1 | `device_id` | 兼容提示值，不应用于主机侧真实设备识别 |
| 7 | 1 | `flags` | 帧标志（`CSI_SPI_FRAME_FLAG_*`） |
| 8 | 4 | `session_id` | 会话 ID |
| 12 | 4 | `frame_id` | 帧序号 |
| 16 | 4 | `tx_seq` | 上游业务序号 |
| 20 | 4 | `local_timestamp_us` | 本地时间戳（us） |
| 24 | 6 | `source_mac` | 数据源 MAC |
| 30 | 1 | `rssi` | RSSI |
| 31 | 1 | `noise_floor` | 噪声底 |
| 32 | 1 | `rate` | 速率信息 |
| 33 | 1 | `channel` | 信道 |
| 34 | 2 | `sig_len` | Wi-Fi 包长度 |
| 36 | 1 | `rx_state` | 接收状态 |
| 37 | 1 | `fft_gain` | FFT 增益 |
| 38 | 1 | `agc_gain` | AGC 增益 |
| 39 | 1 | `csi_format` | CSI 格式标识 |
| 40 | 2 | `csi_data_len` | CSI 字节长度 |
| 42 | 1 | `reserved0` | 预留 |
| 43 | 2 | `header_crc16` | 帧头 CRC16 |

当前实现中 `csi_format` 固定为 `0`，仅表示该字段已在线格式中预留；
帧头还没有自描述实际 bandwidth、secondary channel、PHY format、
STBC 状态、CSI 有效位或 `force_lltf` 快照。离线工具解析 `csi_data`
时必须结合当次 Receiver 配置、`csi_data_len` 和实验记录推断子载波
语义；如果后续要让单帧完全自描述，需要升级协议版本并扩展帧头字段。

## 6. 使用注意事项

- 本协议结构体通过 `__attribute__((packed))` 直接映射线格式，请勿随意调整字段顺序。
- 当前实现默认按 ESP32 小端内存布局收发；跨架构移植时需明确字节序处理策略。
- 变更任何字段、魔数、CRC 覆盖范围或长度定义时，必须同步升级协议版本并更新双端实现。

## 7. Receiver 配置 payload

`SET_RECEIVER_CONFIG` 的 payload 为 `csi_spi_receiver_config_payload_t`。
该结构用于描述 C5 接收端的 Wi-Fi/CSI 运行期配置，当前由 S3 统一下发，
C5 侧不持久化。

关键字段包括：

| 字段 | 说明 |
| --- | --- |
| `config_version` | S3 侧递增的配置版本，用于状态确认 |
| `source_mode` | 当前第一版使用 `CSI_SPI_SOURCE_MODE_WIFI` |
| `wifi_band` | `CSI_SPI_WIFI_BAND_2G` 或 `CSI_SPI_WIFI_BAND_5G` |
| `channel` | Wi-Fi 主信道 |
| `bandwidth` | `CSI_SPI_WIFI_BANDWIDTH_HT20` 或 `CSI_SPI_WIFI_BANDWIDTH_HT40` |
| `second_channel` | HT40 二级信道位置 |
| `protocol_flags` | 例如 `CSI_SPI_WIFI_PROTOCOL_11N` |
| `esp_now_phymode` | ESP-NOW PHY 模式 |
| `force_lltf` | 是否强制采 LLTF CSI |
| `acquire_ht20/acquire_ht40` | 是否采集对应 HT CSI |
| `gain_lock_after_frames` | 前多少帧用于 AGC/FFT 增益统计 |
| `source_mac` | Receiver 允许保留 CSI 的发送端 MAC |
| `payload_crc32` | 覆盖 payload 中除自身以外的字段 |

`APPLY_RECEIVER_CONFIG` 的响应只表示 C5 已受理配置应用请求并进入后台
重配置流程。主机必须继续轮询 `GET_STATUS`，直到 `receiver_state` 退出
`RECONFIGURING` 且 `active_config_version` 等于目标 `config_version`。
真正应用成功后，C5 会清空帧保留窗口、生成新的 `session_id`，并将
`frame_id` 从 1 重新开始。
