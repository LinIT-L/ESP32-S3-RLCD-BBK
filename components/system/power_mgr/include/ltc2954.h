/* ltc2954.h — LTC2954 硬件电源开关控制器
 *
 * 接线(仅小智开关版焊了 2954, 板型表 pwr_kill>=0 即有):
 *   /PB ← SW1 机械开机键(不进 MCU) · /INT → GPIO8(开漏 + R16 4.7k, 归 input.c 当电源键轮询)
 *   KILL → GPIO15(R8 100k 上拉; 固件拉低 >512ms ⇒ 芯片断 EN ⇒ 真断电)
 *   脚号一律从 board_pins 动态取, 不写死; 其余板型 pwr_kill=-1 ⇒ 本模块整体禁用。
 * ⛔ 本模块不接管 /INT: 一个脚不能两个主人, 且"按下即断电"体验等于重启。
 * 安全关机唯一流程是 power_mgr_off(), 本模块只在它末尾补一步真断电(幂等)。
 * 硬件自身的长按强制断电不受固件影响(LTC2954 内部定时器直连 EN)。
 */
#ifndef LTC2954_H
#define LTC2954_H

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 引脚: 按板型表动态取 ---- */
/* 小智开关版 KILL=GPIO15 / INT=GPIO8; 无 2954 的板表里为 -1。
 * ⚠ GPIO15 平时靠 R8 100k 上拉保持高, 只有关机那一刻才由固件主动拉低。 */
#include "board_pins.h"
static inline int ltc2954_kill_pin(void) {
    const board_pins_t *bp = board_pins_get();
    return bp ? bp->pwr_kill : -1;
}
static inline int ltc2954_int_pin(void) {
    const board_pins_t *bp = board_pins_get();
    return bp ? bp->pwr_int : -1;
}

/* /INT(GPIO8) 由 input.c 当电源键轮询; 本模块不配置/不读取, 一个脚不能两个主人。 */


/* ---- NVS（沿用设置页现有 namespace，不新建） ---- */
#define LTC2954_CFG_NS      "os_settings"
#define LTC2954_CFG_KEY     "hw_off"   /* 调试用: remcon set 写入; 开机不再读取(始终开启) */
#define LTC2954_CFG_MANUAL  "hw_off_manual"  /* 历史键: 仅 ltc2954_set_enabled() 写入, 判定不再读 */

/* 开机调用一次（幂等）。会做板型冲突检查；冲突时返回 ESP_ERR_NOT_SUPPORTED
 * 且**完全不碰** KILL 脚，避免破坏其他板型的 GPS/触摸。 */
esp_err_t ltc2954_init(void);

/* 硬件是否可用（引脚存在且与当前板型不冲突）。 */
bool ltc2954_is_hw_available(void);

/* 当前启用状态（有 LTC2954 的板开机即强制开启; remcon 可临时改, 不跨重启）。 */
bool ltc2954_is_enabled(void);
void ltc2954_set_enabled(bool en);

/* force_cut_once 只对**本次**关机生效(诊断/兜底用); 无芯片的板自然回落深睡。 */
void ltc2954_force_cut_once(void);
bool ltc2954_is_cut_requested(void);   /* enabled || 本次强制 */

/* 关机流程末尾(power_mgr_off 内)调用:
 *   有 2954 → 拉低 KILL 触发真断电并等 CUT_HOLD_MS; 无 2954 → 只把 KILL 放回安全电平。 */
void ltc2954_power_cut(void);

#ifdef __cplusplus
}
#endif

#endif /* LTC2954_H */
