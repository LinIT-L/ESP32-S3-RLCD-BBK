#ifndef ENGINE_API_H
#define ENGINE_API_H

/* ============================================================================
 * engine_api — 引擎层 API 汇总头 (引擎"能用什么"的清单)
 * ----------------------------------------------------------------------------
 * 目的: 引擎 (gam4980 / gb_emu / gbc_emu / nes_emu / md_emu / sms_emu /
 *       lavax / vpet / arduboy_avr / book_reader) 需要的显示/输入/音频/金手指
 *       能力在这一处集中列出, 免得每个引擎各拉一套头.
 *
 * ⚠ 2026-11-29 更正: 原抬头写"铁律: 引擎只允许 include engine_api.h; 不得直接
 *   include st7305.h / input.h / …; 由 tools/check_deps.py 校验".
 *   这些**都没有被校验**, 而且现状也不是这样 —— 多个引擎仍直接 include 输入/
 *   存档/蓝牙等组件头 (check_deps.py 里那批 ALLOW_INVERSIONS 就是它们的登记).
 *   本文件是自己 include 了下面这些头, 所以它连"阻止直接 include"都做不到.
 *   这里改成陈述事实, 不再声称有守卫.
 *
 * 现在**真正**被 check_deps.py 校验的是 (见其 FACADE_RULES):
 *   · 原始 nvs_* 只能出现在 libs/nv (唯一出口) 与 svc_cfg (它之上的一层);
 *   · driver/i2c.h 旧 I2C 驱动全仓禁用;
 *   · sd_arb_enter 只允许 sd_scan 与 web_files 直调 (后者按"整段会话"占卡, 见其登记说明)。
 *   要新增"引擎必须走 facade"之类的约束, 请写进 FACADE_RULES 才真的会跑。
 *
 * 仍然有效的**设计意图** (靠评审而非工具):
 *   · 引擎需要的"上层动作" (退出确认弹窗 / 游戏内状态栏 / 电源事件) 用**回调注入**
 *     (见各引擎的 set_*_cb), 不要反向 include os.h;
 *   · 新代码优先用本头, 而不是再拉一个组件头.
 * ==========================================================================*/

/* ---- 显示: 1bpp 帧缓冲直写 (st7305) ---- */
#include "st7305.h"
/* ---- 绘制原语 / 图标 / 中英文字体 (ui_common + fonts) ---- */
#include "ui_common.h"
/* ---- 输入: 原始按键/触摸/手柄事件 (input) ---- */
#include "input.h"
/* ---- 屏幕虚拟按键覆盖层 ---- */
#include "virtual_keys.h"
/* ---- 引擎共用硬件适配层 (帧缓冲双缓冲/缩放/时序) ---- */
#include "board_shim.h"
/* ---- 金手指 / 内存搜索修改 (cheater) ---- */
#include "cheater.h"
/* ---- 蓝牙手柄状态 (连接/按键) ---- */
#include "bt_manager.h"
/* ---- 网页手柄 (手机当手柄, HTTP 服务) ---- */
#include "web_gamepad.h"
/* ---- 音频输出 (PCM → I2S) ---- */
#include "audio_player.h"

#endif /* ENGINE_API_H */
