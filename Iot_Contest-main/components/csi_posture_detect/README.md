# csi_posture_detect

CSI-based posture detection component for ESP32-P4.

## 概述

- 输入: 4 块接收板的 CSI **双通道**(幅值 + 相位,归一化到 int8),滑动窗口 8×57×T
- 模型: `csi_posture.espdl`(int8 量化,目标 ESP32-P4,8 通道输入)
- 输出: **4 分类** — `empty` / `falling` / `sitting` / `walking`
- 推理返回: 类别 ID + 类别名 + 该类 softmax 概率 + 4 类完整概率分布
  (供 UI 展示概率条, 与 PC 端 `test_tool` 的 `PostureResult.probs` 对齐)。

## 4 分类语义

| ID | label_name | 含义 |
|----|------------|------|
| 0  | empty      | 房间无人 / 静态空场景 |
| 1  | falling    | 跌倒事件(优先告警) |
| 2  | sitting    | 人员保持坐姿 |
| 3  | walking    | 人员行走 / 移动 |

顺序与训练侧 `FullData/stats.json` 的 `class_to_id` 严格一致;
切勿在固件代码里重排, 否则 PC / 设备推理会错位。

## 目录结构

```
csi_posture_detect/
├── CMakeLists.txt
├── Kconfig
├── idf_component.yml
├── pack_model.py
├── csi_posture_detect.cpp
├── include/csi_posture_detect.h
├── models/p4/csi_posture.espdl     # 4 类训练产物 (4-class INT8, target=esp32p4)
├── cmake/utilities.cmake
└── README.md
```

## 使用流程

```c
#include "csi_posture_detect.h"

void app_main(void)
{
    ESP_ERROR_CHECK(csi_posture_detect_init());

    while (1) {
        // 从 USB CDC 拿到 1 帧来自 1 个接收板的 CSI(前 114 字节按 imag/real 解析):
        int8_t amp_buf[57], phase_buf[57];
        // 调用方负责把 114 字节 → 57 amp + 57 phase(参考 csi_posture_integration.c)
        csi_posture_board_frame_t f = {
            .slot_id    = slot,
            .amp_data   = amp_buf,    // int8[57], min(幅值, 200) × 127 / 200
            .phase_data = phase_buf,  // int8[57], sanitize_phase×40, clip[-127,127]
        };
        csi_posture_detect_push_frame(&f);

        csi_posture_result_t r;
        if (csi_posture_detect_get_last_result(&r)) {
            // r.label / r.label_name / r.score (主类)
            // r.probs[0..3] 完整 4 类概率
            ESP_LOGI("app", "posture=%s score=%.2f "
                       "[e=%.2f f=%.2f s=%.2f w=%.2f]",
                       r.label_name, r.score,
                       r.probs[0], r.probs[1], r.probs[2], r.probs[3]);
        }
    }
}
```

## API 速查

| 函数 | 用途 |
|------|------|
| `csi_posture_detect_init` | 加载 .espdl + 分配 4 板窗口缓存 |
| `csi_posture_detect_deinit` | 释放模型 + 缓存 |
| `csi_posture_detect_is_ready` | 查询是否就绪 |
| `csi_posture_detect_set_window_size` | 在 init 之前改 window_size(默认 20) |
| `csi_posture_detect_set_normalize` | 注入 Z-score mean / std(默认 0 / 1) |
| `csi_posture_detect_push_frame` | 喂入 1 板 1 帧, 4 板齐一次推进窗口 |
| `csi_posture_detect_reset` | 清空窗口 + 板级时间戳 |
| `csi_posture_detect_get_last_result` | 拉取最近一次 4 类结果 |
| `csi_posture_detect_run_window` | 直接灌入 8×57×T 数据触发一次推理(用于离线回灌) |

`csi_posture_result_t.probs` 与 `csi_posture_label_names[]` 长度均为
`CSI_POSTURE_NUM_CLASSES = 4`, 直接下标访问即可。

## 四路拼帧与推理窗口

`csi_posture_detect_push_frame` 使用位掩码记录收到的槽位。四路收齐后推进一个时间步。若有槽位缺失，新数据到达时也会检查是否超过 200 ms，并允许窗口继续推进。时间戳来自 S3 入队时刻，四个槽位按到达情况组合。

窗口首次填满 20 步后运行一次推理，保留末尾 17 步，之后每新增 3 步再次推理。缓冲区按通道、时间步、子载波排列，送入模型前转换到 `[1, 57, 20, 8]`。前四个通道为幅度，后四个通道为相位。

## 模型部署与调试

使用默认的 `flash_rodata` 将模型嵌入应用。当前分区表没有独立的模型分区。请保留模型匹配的窗口长度 20 和输出类别数 4。低于 `CSI_POSTURE_DETECT_MIN_SCORE` 的分类仍会写入最近结果，本地告警按标签触发。

[USB 接入说明](../uidesign/usb_host_csi/README.md)介绍了采集配置和数据格式。在 P4 控制台查找 `posture_int`，输出包括类别、分数、耗时以及四类概率。本仓库未附带训练脚本、训练数据或原 PC 端 test_tool。
