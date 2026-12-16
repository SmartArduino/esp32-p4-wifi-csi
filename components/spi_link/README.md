# spi_link

`spi_link` 是一个面向 ESP-IDF 的 SPI 通信壳层组件，用于统一 C5（Slave）与 S3（Master）之间的底层收发时序。

- 头文件：`include/spi_link.h`
- 实现文件：`spi_link.c`
- 设计定位：只负责“怎么收发”，不负责“协议内容解析”

## 1. 组件职责边界

`spi_link` 负责：

- 主机侧片选控制与两次 SPI 事务收发
- 发送/接收缓冲区管理
- 4 字节边界对齐（DMA/事务长度约束）
- 从机侧任务循环与请求回调调用

`spi_link` 不负责：

- 命令字定义、字段编码、CRC 规则
- 业务状态机（例如 CSI 队列管理）

这部分应由上层协议组件（如 `csi_protocol`）完成。

## 2. 通信模型（主从逻辑）

当前模型是固定“两阶段事务”（Two-phase exchange）：

1. **阶段 A：主机发送请求**
2. **阶段 B：主机再次发起事务读取响应**

从机内部也按相同相位工作：

- `WAIT_COMMAND`：接收请求，并调用 `on_request()` 生成响应缓存
- `SEND_RESPONSE`：在下一次主机事务中输出响应

时序图：

```text
Master(S3)                                  Slave(C5)
    |                                          |
    | -- CS拉低 + 事务1: request ----------->  |  WAIT_COMMAND
    | <-----------(可忽略回读数据)-----------  |
    | -- CS拉高                                |
    | -- 等待 response_gap_us                  |
    | -- CS拉低 + 事务2: dummy tx ---------->  |  SEND_RESPONSE
    | <----------- response bytes -----------  |
    | -- CS拉高                                |
```

说明：

- “事务2”里主机发送的是全零 dummy 数据，目的是时钟出响应。
- 默认间隔 `response_gap_us` 为 `100us`（可配置）。

## 3. 数据如何打包通信

`spi_link` 不定义具体业务帧，但定义了**收发打包规则**：

1. 上层给出 `request` 与 `response` 目标长度。
2. `spi_link` 将两者长度分别做 4 字节对齐：
   - `request_fetch_len = align4(request_len)`
   - `response_fetch_len = align4(response_len)`
3. 主机发送时把原始请求拷贝到 `tx_buffer` 前部，其余填零。
4. 主机读响应时发送全零 `tx_buffer`，再从 `rx_buffer` 前 `response_len` 字节拷贝到上层输出。

可视化示意：

```text
请求发送缓存（事务1）
+----------------------+----------------------+
| request_len有效数据  | 对齐补零(padding)    |
+----------------------+----------------------+
0                   request_len           align4(request_len)

响应读取缓存（事务2）
Master TX: 全零（dummy）
Master RX:
+----------------------+----------------------+
| response_len有效数据 | 其余对齐区域(忽略)   |
+----------------------+----------------------+
0                  response_len         align4(response_len)
```

## 4. 主机侧接口说明

### 4.1 初始化

`spi_link_master_init()` 要求上层提供三个函数指针：

- `select_device(context, device_id)`：选择目标从机（通常拉低对应 CS）

说明：

- 这里的 `device_id` 只是 `spi_link` 组件内部的“目标选择编号”
- 在当前 S3 多 C5 场景里，它通常对应主机侧的 `slot_id`
- 它不等同于 C5 物理板身份；真实物理板身份应以上层协议里的 `board_uid` 为准
- `deselect_all(context)`：释放片选
- `transfer_bytes(context, tx, rx, len)`：执行一次 SPI 全双工事务

并配置：

- `transfer_capacity`：允许的最大事务字节数（不超过 `SPI_LINK_MAX_TRANSFER_CAPACITY`）
- `response_gap_us`：两阶段间隔

若主机在第二阶段读到全 0 响应，优先使用
`spi_link_master_fetch_response()` 延迟后追加一次 dummy 读取，而不是
重新发送原请求。重新发送请求可能会在从机仍处于 `SEND_RESPONSE`
相位时打入一条新命令，导致旧响应被丢弃并触发相位重同步。

### 4.2 交换

`spi_link_master_exchange()` 完成完整两阶段请求-响应流程：

- 参数 `request_len` 和 `response_len` 是**上层真实长度**
- 内部会自动对齐并完成两次事务
- 返回 `ESP_OK` 仅表示链路收发成功；业务合法性需上层继续校验

## 5. 从机侧接口说明

### 5.1 启动

`spi_link_slave_start()` 完成总线初始化并创建静态任务。关键配置：

- `command_length`：阶段 A 固定接收长度（按该长度收请求）
- `transfer_capacity`：响应最大容量上限
- `host_id`、`mosi/miso/sclk/cs`、`quadwp/quadhd`

### 5.2 请求回调

回调原型：

```c
esp_err_t on_request(void *context,
                     const uint8_t *request,
                     size_t request_len,
                     uint8_t *response,
                     size_t response_capacity,
                     size_t *response_len);
```

行为约束：

- 正常情况下，回调在 `WAIT_COMMAND` 相位被调用。
- 若链路发生两阶段失步，而 `SEND_RESPONSE` 相位意外收到了非零字节流，组件会把该事务直接视为“下一条命令”并再次调用回调，以便自恢复到正确相位；该路径仅作为兜底，正常恢复应通过主机补读响应完成。
- 回调将响应写入 `response`，并给出 `response_len`。
- 若回调失败或长度非法，组件会回退到最小默认响应长度（4 字节）避免链路卡死。

## 6. 与上层协议的配合建议

建议上层协议（例如 `csi_protocol`）遵循：

- `command_length` 固定为“请求头长度”
- 响应长度由上层根据命令类型明确给出
- 在 `on_request()` 内完成：请求校验 -> 命令处理 -> 响应封装
- 业务 CRC、魔数、版本校验放在上层，不放在 `spi_link`

## 7. 限制与注意事项

- 当前从机上下文是单例静态对象（`s_slave_context`），同一进程不支持多实例并行启动。
- 从机任务为单队列串行处理（`queue_size = 1`），上层回调应避免长时间阻塞。
- 事务长度均按 4 字节对齐；上层缓冲区长度设计需预留对齐空间。
