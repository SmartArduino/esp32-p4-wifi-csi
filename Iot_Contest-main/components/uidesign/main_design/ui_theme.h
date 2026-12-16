/*
 * ui_theme.h — 统一设计规范(Design Token)与样式封装
 *
 * 目标:消除界面代码中的硬编码颜色/间距/圆角/阴影,统一视觉风格。
 * 所有界面文件应优先使用此处定义的宏与封装函数。
 *
 * 色板参考 Tailwind CSS / Material Design 3,在 1024×600 RGB565 屏上验证。
 */

#ifndef UI_THEME_H
#define UI_THEME_H
#ifdef __cplusplus
extern "C" {
#endif

#include "lvgl.h"

/* =========================================================================
 * 1. 主色调(Primary)
 * ========================================================================= */
#define UI_COLOR_PRIMARY          0x3B82F6   /* 主蓝(替代旧 0x4A90D9) */
#define UI_COLOR_PRIMARY_DARK     0x2563EB   /* 深蓝(pressed / hover) */
#define UI_COLOR_PRIMARY_LIGHT    0x60A5FA   /* 浅蓝(辅助 / 选中态底) */
#define UI_COLOR_PRIMARY_BG       0xDBEAFE   /* 蓝色浅底(标签/选中背景) */

/* =========================================================================
 * 2. 语义色(Semantic)
 * ========================================================================= */
#define UI_COLOR_SUCCESS          0x10B981   /* 成功绿 */
#define UI_COLOR_WARNING          0xF59E0B   /* 警告橙 */
#define UI_COLOR_ERROR            0xEF4444   /* 错误红 */
#define UI_COLOR_DANGER           0xDC2626   /* 危险红(紧急按钮/恢复出厂) */
#define UI_COLOR_DANGER_DARK      0x991B1B   /* 深危险红(已触发态) */
#define UI_COLOR_INFO             0x3B82F6   /* 信息蓝 */

/* =========================================================================
 * 3. 中性色(Neutral / Background)
 * ========================================================================= */
#define UI_COLOR_BG_PAGE          0xF1F5F9   /* 页面底色 */
#define UI_COLOR_BG_PAGE_GRAD     0xE0E7FF   /* 页面渐变上端(可选) */
#define UI_COLOR_BG_CARD          0xFFFFFF   /* 卡片底色 */
#define UI_COLOR_BG_HEADER        0xFFFFFF   /* header 底色 */
#define UI_COLOR_BG_INSET         0xF8FAFC   /* 内嵌区域底色 */
#define UI_COLOR_BG_DANGER        0xFEF2F2   /* 危险卡片浅红底 */
#define UI_COLOR_BORDER           0xE2E8F0   /* 边框 */
#define UI_COLOR_BORDER_DANGER    0xFECACA   /* 危险边框 */
#define UI_COLOR_DIVIDER          0xF1F5F9   /* 分割线 */
#define UI_COLOR_OVERLAY          0x000000   /* 模态遮罩 */

/* =========================================================================
 * 4. 文字色
 * ========================================================================= */
#define UI_COLOR_TEXT_PRIMARY     0x0F172A   /* 主文字(标题) */
#define UI_COLOR_TEXT_REGULAR     0x334155   /* 常规文字(正文) */
#define UI_COLOR_TEXT_SECONDARY   0x64748B   /* 次要文字(说明) */
#define UI_COLOR_TEXT_DISABLED    0x94A3B8   /* 禁用文字 */
#define UI_COLOR_TEXT_ON_PRIMARY  0xFFFFFF   /* 主色上的文字 */
#define UI_COLOR_TEXT_DANGER      0x991B1B   /* 危险文字 */

/* =========================================================================
 * 5. 阴影 / 透明度
 * ========================================================================= */
#define UI_COLOR_SHADOW           0x1E293B   /* 阴影基色 */
#define UI_COLOR_SHADOW_DANGER    0xDC2626   /* 危险阴影(彩色) */

#define UI_SHADOW_OPA_CARD        35         /* 卡片阴影透明度 */
#define UI_SHADOW_OPA_FLOAT       55         /* 悬浮元素阴影 */
#define UI_SHADOW_OPA_MODAL       90         /* 模态阴影 */
#define UI_SHADOW_OPA_FOCUS       40         /* 焦点光环 */

#define UI_OPA_CARD               235        /* 卡片不透明度 */
#define UI_OPA_HEADER             245        /* header 不透明度 */
#define UI_OPA_OVERLAY            120        /* 模态遮罩透明度 */
#define UI_OPA_DISABLED           120        /* 禁用态透明度 */

/* =========================================================================
 * 6. 间距(Spacing Scale)  单位:px
 * ========================================================================= */
#define UI_SPACING_XS             4
#define UI_SPACING_SM             8
#define UI_SPACING_MD             12
#define UI_SPACING_LG             16
#define UI_SPACING_XL             24
#define UI_SPACING_2XL            32

/* =========================================================================
 * 7. 圆角(Radius Scale)  单位:px
 * ========================================================================= */
#define UI_RADIUS_SM              8         /* 输入框/小按钮/Toast */
#define UI_RADIUS_MD              12        /* 普通按钮/开关 */
#define UI_RADIUS_LG              16        /* 卡片/对话框/进度条 */
#define UI_RADIUS_FULL            999       /* 圆形/胶囊 */

/* =========================================================================
 * 8. 阴影宽度(Elevation Scale)  单位:px
 * ========================================================================= */
#define UI_SHADOW_WIDTH_CARD      6         /* e1 卡片轻浮 */
#define UI_SHADOW_WIDTH_FLOAT     12        /* e2 悬浮/header */
#define UI_SHADOW_WIDTH_MODAL     20        /* e3 模态/进度条 */
#define UI_SHADOW_WIDTH_DANGER    28        /* e4 紧急按钮强浮 */

/* =========================================================================
 * 9. 动画时长
 * ========================================================================= */
#define UI_ANIM_FAST              150       /* ms 快速过渡 */
#define UI_ANIM_NORMAL            300       /* ms 标准过渡 */
#define UI_ANIM_SLOW              500       /* ms 慢速过渡 */

/* =========================================================================
 * 10. 样式封装函数
 * ========================================================================= */

/* 卡片统一样式:白底圆角带阴影 + 分割线占位 */
void ui_apply_card_style(lv_obj_t *obj);

/* 危险卡片样式:淡红底 + 红边框(用于恢复出厂) */
void ui_apply_card_danger_style(lv_obj_t *obj);

/* 主色按钮样式:含 pressed 变深 + 缩放 + 过渡动画
 * bg_color: 主背景色(建议 UI_COLOR_PRIMARY / UI_COLOR_ERROR / UI_COLOR_SUCCESS) */
void ui_apply_btn_style(lv_obj_t *btn, uint32_t bg_color);

/* 次要按钮样式:透明背景 + 边框 */
void ui_apply_btn_outline_style(lv_obj_t *btn);

/* 输入框样式:含 focus 蓝边 + 蓝色光环 */
void ui_apply_input_style(lv_obj_t *ta);

/* 模态遮罩样式:半透明黑 */
void ui_apply_overlay_style(lv_obj_t *overlay);

/* 滑块统一样式:轨道灰 + 填充主色 + 白色旋钮 */
void ui_apply_slider_style(lv_obj_t *slider);

/* 卡片标题样式:18号字 + 主色 + 底部分割线间距 */
void ui_apply_card_title_style(lv_obj_t *label);

/* 数值小卡样式:内嵌底色 + 圆角(用于环境数据小卡) */
void ui_apply_value_card_style(lv_obj_t *obj);

/* 键盘统一样式:卡片底 + 主色按键 + 悬浮阴影(字体由调用方设置) */
void ui_apply_kb_style(lv_obj_t *kb);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* UI_THEME_H */
