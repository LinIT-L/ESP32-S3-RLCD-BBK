#ifndef OS_APP_API_H
#define OS_APP_API_H

/* ============================================================================
 * os_app_api — 应用层 API 汇总头 (L4 应用层的"能力清单")
 * ----------------------------------------------------------------------------
 * 目的: 应用 (C 内置 / Lua / 未来下载型) 需要的系统能力, 在这一处集中列出,
 *       页面不必各自去猜"这个能力该拉哪个组件的头".
 *
 * ⚠ 2026-11-29 更正 (原文字写错了, 这里改成本实):
 *   原抬头声称"铁律: apps 只允许 include os_app_api.h (+ 自身页面私有头);
 *   由 tools/check_deps.py 校验". **这两句都不成立** ——
 *     · 本文件只是 include 汇总, 不带任何约束能力 (宏/包装/断言都没有);
 *     · check_deps.py 原来只校验 REQUIRES 与 include 的层次方向, 从未校验"是否只用了本头";
 *     · 事实上 apps/pages 直接 include 各组件私有头的地方很多 (这是现状, 不是笔误)。
 *   把"已校验"写在抬头比不写更糟: 读的人会以为有保护。所以改为陈述事实。
 *
 * 现在**真正**被 check_deps.py 校验的规则 (见其 FACADE_RULES):
 *   · 原始 nvs_* 只允许出现在 libs/nv (唯一出口) 与 svc_cfg (它之上的一层);
 *   · driver/i2c.h 与 i2c_driver_install 那套旧 I2C 驱动全仓禁用;
 *   · sd_arb_enter 只允许 sd_scan 与 web_files 直调 (后者按"整段会话"占卡, 见其登记说明)。
 *   想新增"必须走某个门面"的约束, 就去 FACADE_RULES 加一条 —— 加在那里才真的会跑。
 *
 * 配套: 应用能力声明 (caps) —— 注册 os_app_t 时声明用到的能力位,
 *       运行期由 os 校验; 这是"权限职能分配"在应用侧的落点.
 *       位定义见 docs/模块地图.md 开头的分层表.
 * ==========================================================================*/

/* ---- 系统契约: 页面栈 / 模块 / 动作 / 弹窗 / 应用注册 ---- */
#include "os.h"
#include "os_internal.h"     /* 页契约: os_page_*_register / os_register */

/* ---- 绘制: 1bpp 原语 + 字体 + 图标 ---- */
#include "st7305.h"
#include "ui_common.h"
#include "font_zh.h"        /* 中文 24px 字库 (font_zh_count 等) */
#include "font_zh16.h"      /* 中文 16px 字库 */

/* ---- 输入: 按键/触摸/手柄动作 ---- */
#include "input.h"

/* ---- 存储: TF 卡 FAT + NVS 持久化 ---- */
#include "sd_scan.h"
#include "nv.h"
#include "svc_cfg.h"

/* ---- 安全凭据 (密码/密钥, 不自己明文存) ---- */
#include "keyvault.h"

/* ---- 网络: WiFi 连接状态 + MQTT/HTTP 出口 ---- */
#include "wifi_manager.h"

/* ---- 蓝牙: 手柄接入状态 ---- */
#include "bt_manager.h"

/* ---- USB 外设: 仿真键鼠 ---- */
#include "usb_hid.h"

/* ---- 音频 / 震动 / 电池 ---- */
#include "audio_player.h"
#include "tone_player.h"
#include "vibrator.h"
#include "board_battery.h"

/* ---- 引擎管家: 只在"应用中心"这类要启动引擎的页面用 ---- */
#include "engine_manager.h"

/* ---- 射频按需征用 + 频谱仪 ---- */
#include "os_hw.h"       /* os_hw_request/release: 应用按需征用射频 (管家引用计数) */
#include "espsdr.h"      /* ESP32-S3 原始 I/Q 采集 (频谱仪) */

#endif /* OS_APP_API_H */
