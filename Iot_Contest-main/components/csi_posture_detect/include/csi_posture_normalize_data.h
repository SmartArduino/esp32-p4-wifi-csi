// Auto-generated from ESP-PPQ_test/csi_postureModel/FullData/stats.json.
// DO NOT EDIT BY HAND. Regenerate via the python snippet shown below.
//
//   import json
//   s = json.load(open('FullData/stats.json'))
//   print('static const float csi_posture_subcarrier_mean[57] = {'
//         + ','.join(f'{x:.6f}f' for x in s['mean']) + '};')
//   print('static const float csi_posture_subcarrier_std[57]  = {'
//         + ','.join(f'{x:.6f}f' for x in s['std'])  + '};')
//   print('static const float csi_posture_subcarrier_phase_mean[57] = {'
//         + ','.join(f'{x:.6f}f' for x in s['phase_mean']) + '};')
//   print('static const float csi_posture_subcarrier_phase_std[57]  = {'
//         + ','.join(f'{x:.6f}f' for x in s['phase_std'])  + '};')
//
// 与训练侧 preprocess.py 的 per-subcarrier Z-score 严格一致。
// 57 个子载波(HT20, 含 DC=0 占位和 -1/+1 边界处的 0 占位)。
//
// 双通道模型(8 通道 = 4 amp + 4 phase):
//   - csi_posture_subcarrier_mean/std        : 幅值通道归一化(0~36 范围)
//   - csi_posture_subcarrier_phase_mean/std  : 相位通道归一化(sanitize_phase 后残差,-3~3 范围)
//
// 若训练集变化, 必须重新生成该文件并重新量化模型, 否则归一化分布
// 与训练时不一致, 模型精度会显著下降。
//
// 更新日期: 2026-07-20
// 数据来源: ESP-PPQ_test/csi_postureModel/FullData/stats.json (new_raw 4-class dataset)
// 旧版来源: 基于原始 raw/ 数据集(2-class -> 4-class), mean[1]=16.132, 已过期
// 新版数据: 基于 new_raw/ 数据集, mean[1]=21.892, 与最新训练模型对齐

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CSI_POSTURE_NUM_SUBCARRIERS 57

/// 57 子载波训练集 per-subcarrier 幅值均值(与 preprocess.py 计算口径一致)。
/// 用于 8 通道模型的 channels [0:4](幅值通道)。
static const float csi_posture_subcarrier_mean[CSI_POSTURE_NUM_SUBCARRIERS] = {
    0.000000f, 21.892141f, 22.979336f, 22.497313f, 25.073473f, 24.374584f, 26.109421f, 24.142225f,
    27.564573f, 23.967838f, 26.338989f, 27.727236f, 29.352943f, 30.004108f, 28.687832f, 30.149246f,
    27.705933f, 34.163296f, 29.786551f, 32.519108f, 32.691872f, 34.846352f, 33.125504f, 33.120136f,
    36.017639f, 35.691814f, 35.195881f, 33.310501f, 0.000000f, 34.149895f, 35.924629f, 31.374971f,
    36.290504f, 32.356960f, 33.864555f, 30.998468f, 30.193058f, 28.887518f, 31.310129f, 29.752947f,
    26.817509f, 25.799940f, 22.469452f, 26.598833f, 22.694651f, 25.288887f, 24.472128f, 23.906904f,
    22.923990f, 23.046272f, 21.683599f, 22.744335f, 22.429956f, 21.554249f, 19.364431f, 19.535112f,
    18.281904f
};

/// 57 子载波训练集 per-subcarrier 幅值标准差。
static const float csi_posture_subcarrier_std[CSI_POSTURE_NUM_SUBCARRIERS] = {
    1.000000f, 9.759968f, 10.197288f, 10.093164f, 11.103244f, 10.895508f, 11.708692f, 10.557834f,
    11.861657f, 10.110187f, 10.977941f, 11.675014f, 11.927028f, 12.143850f, 11.518509f, 12.027887f,
    11.402977f, 13.828013f, 12.244742f, 13.625946f, 13.182005f, 14.163231f, 13.266648f, 13.327380f,
    14.847447f, 14.221107f, 13.886371f, 13.162319f, 1.000000f, 13.394179f, 14.073571f, 12.980247f,
    15.099213f, 12.559960f, 13.156760f, 12.156438f, 11.824790f, 11.494551f, 12.887802f, 11.678523f,
    10.524451f, 10.305325f, 9.535390f, 10.675035f, 9.042196f, 10.578293f, 9.381742f, 9.234184f,
    8.915393f, 8.993152f, 8.526984f, 9.548206f, 9.035120f, 8.630245f, 8.013154f, 8.227532f,
    7.488501f
};

/// 57 子载波训练集 per-subcarrier 相位均值(sanitize_phase 线性校正后)。
/// 用于 8 通道模型的 channels [4:8](相位通道)。
/// 值域接近 0(sanitize_phase 已去除线性分量)。
static const float csi_posture_subcarrier_phase_mean[CSI_POSTURE_NUM_SUBCARRIERS] = {
    0.000000f, 0.009540f, 0.002691f, 0.001162f, 0.009739f, 0.007344f, 0.004551f, -0.001991f,
    0.003564f, -0.000292f, -0.002712f, 0.006261f, -0.004908f, -0.008811f, -0.004170f, -0.005764f,
    -0.000507f, -0.004304f, -0.002583f, 0.004223f, -0.000032f, -0.000252f, -0.002631f, -0.003049f,
    -0.006827f, -0.003553f, 0.001496f, -0.002497f, -0.017567f, -0.005125f, -0.002375f, 0.003752f,
    -0.003554f, -0.000650f, -0.005235f, -0.002837f, -0.002694f, 0.003926f, -0.003922f, 0.000125f,
    0.002552f, 0.001806f, 0.002829f, 0.001363f, 0.007193f, -0.003047f, 0.005720f, 0.012493f,
    0.002608f, 0.000016f, -0.013234f, 0.000224f, -0.005735f, 0.008998f, 0.008244f, 0.001844f,
    0.002239f
};

/// 57 子载波训练集 per-subcarrier 相位标准差(sanitize_phase 线性校正后)。
/// 值域 0.7~1.3,远小于原始 atan2 相位标准差(校正已去除线性漂移)。
static const float csi_posture_subcarrier_phase_std[CSI_POSTURE_NUM_SUBCARRIERS] = {
    1.000000f, 1.025811f, 0.911272f, 0.835142f, 0.796733f, 0.738887f, 0.749095f, 0.720639f,
    0.717611f, 0.772891f, 0.832265f, 0.869626f, 0.831148f, 0.860870f, 0.860601f, 0.812392f,
    0.820810f, 0.844415f, 0.840521f, 0.881400f, 0.868545f, 0.898015f, 0.907678f, 0.993789f,
    0.966855f, 0.991472f, 1.013507f, 1.018732f, 1.321793f, 0.995233f, 0.999952f, 0.991849f,
    0.977518f, 0.956845f, 0.952875f, 0.940585f, 0.923865f, 0.927103f, 0.927266f, 0.891757f,
    0.898712f, 0.924998f, 0.866766f, 0.932129f, 0.944555f, 0.869300f, 0.812089f, 0.881292f,
    0.865470f, 0.901349f, 1.029458f, 0.877232f, 0.873254f, 0.908139f, 0.990251f, 1.162149f,
    1.224964f
};

#ifdef __cplusplus
}
#endif
