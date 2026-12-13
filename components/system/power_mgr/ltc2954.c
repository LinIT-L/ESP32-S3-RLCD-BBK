/* ltc2954.c — LTC2954 硬件电源开关控制器
 *
 * 职责很窄(故意的): 不关外设、不刷屏、不碰 SD/音频/GPS。安全关机唯一流程仍是
 *   power_mgr_off()(停射频 → 关音频 → GPS 停靠 → 卸 SD → 关屏), 本模块只在它末尾补真断电。
 *
 * 电气约定(数据手册): KILL 低有效 —— 拉低并保持超过芯片内部定时(-2 型 512ms)才断 EN。
 *   · 空闲/安全电平 = 高(开漏释放), 绝不主动驱动高电平(避免与外部上拉打架)
 *   · 触发断电     = 拉低并保持 CUT_HOLD_MS
 * ⛔ /INT(GPIO8) 归 input.c 当电源键轮询, 本模块不碰 —— 一个脚不能两个主人。
 */
#include "ltc2954.h"

#include <stdbool.h>
#include <stddef.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "esp_attr.h"
#include "esp_log.h"

#include "board_pins.h"
#include "svc_cfg.h"

#define TAG "LTC2954"

/* KILL 有效电平: 0 = 拉低断电（LTC2954 标准用法）。若将来换高有效的变体只改这一处。 */
#define KILL_ACTIVE_LEVEL   0
#define KILL_IDLE_LEVEL     (KILL_ACTIVE_LEVEL ? 0 : 1)

#define CUT_HOLD_MS         800     /* 拉低 KILL 后等待断电的时间（> 512ms 最长内部定时） */

static bool s_inited   = false;
static bool s_hw_ok    = false;   /* 引脚与当前板型不冲突 */
static bool s_pin_ok   = false;   /* 引脚不冲突（无 2954 的板也成立，但硬件不存在 ⇒ 与 s_hw_ok 区分） */
static bool s_enabled  = false;   /* 当前启用状态: 有 2954 的板 init 即 true (remcon 可临时改) */
static bool s_force    = false;   /* 本次关机强制真断电（确认框点的确认，不落盘） */

/* ---- 板型冲突检查 ----
 * 小智开关版: /INT=GPIO8(电源键) · KILL=GPIO15; 其余板 pwr_kill=-1 ⇒ 早退, 走不到这里。
 * 不能写死"永远可用": 换板后必须自动让位, 绝不能抢触摸复位脚或 GPS 的 TX。
 * 逐个比对 board_pins_t 所有功能脚字段, 命中即判冲突并整体禁用本模块。 */
static bool pin_used_by_board(const board_pins_t *bp, int pin)
{
    if (!bp || pin < 0) return false;
    const int v[] = {
        bp->lcd_dc, bp->lcd_cs, bp->lcd_sck, bp->lcd_mosi, bp->lcd_rst,
        bp->tp_sda, bp->tp_scl, bp->tp_int, bp->tp_rst,
        bp->btn_pwr, bp->btn_right, bp->btn_left, bp->chrg,
        bp->i2s_mclk, bp->i2s_bclk, bp->i2s_ws, bp->i2s_dout, bp->i2s_din,
        bp->codec_sda, bp->codec_scl, bp->pa_pin, bp->vib,
        bp->gps_tx, bp->gps_rx, bp->gps_extint,
        bp->sd_clk, bp->sd_cmd, bp->sd_d0,
        bp->sd_cs, bp->sd_sck, bp->sd_mosi, bp->sd_miso,
    };
    for (size_t i = 0; i < sizeof(v) / sizeof(v[0]); i++)
        if (v[i] == pin) return true;
    return false;
}

static const char *pin_owner(const board_pins_t *bp, int pin)
{
    if (!bp) return "?";
    if (bp->lcd_dc == pin) return "LCD_DC";
    if (bp->lcd_cs == pin) return "LCD_CS";
    if (bp->lcd_sck == pin) return "LCD_SCK";
    if (bp->lcd_mosi == pin) return "LCD_MOSI";
    if (bp->lcd_rst == pin) return "LCD_RST";
    if (bp->tp_sda == pin) return "TP_SDA";
    if (bp->tp_scl == pin) return "TP_SCL";
    if (bp->tp_int == pin) return "TP_INT";
    if (bp->tp_rst == pin) return "TP_RST";
    if (bp->btn_pwr == pin) return "BTN_PWR";
    if (bp->btn_right == pin) return "BTN_RIGHT";
    if (bp->btn_left == pin) return "BTN_LEFT";
    if (bp->chrg == pin) return "CHRG";
    if (bp->i2s_mclk == pin) return "I2S_MCLK";
    if (bp->i2s_bclk == pin) return "I2S_BCLK";
    if (bp->i2s_ws == pin) return "I2S_WS";
    if (bp->i2s_dout == pin) return "I2S_DOUT";
    if (bp->i2s_din == pin) return "I2S_DIN";
    if (bp->codec_sda == pin) return "CODEC_SDA";
    if (bp->codec_scl == pin) return "CODEC_SCL";
    if (bp->pa_pin == pin) return "PA_EN";
    if (bp->vib == pin) return "VIB";
    if (bp->gps_tx == pin) return "GPS_TX";
    if (bp->gps_rx == pin) return "GPS_RX";
    if (bp->gps_extint == pin) return "GPS_EXTINT";
    if (bp->sd_clk == pin) return "SD_CLK";
    if (bp->sd_cmd == pin) return "SD_CMD";
    if (bp->sd_d0 == pin) return "SD_D0";
    if (bp->sd_cs == pin) return "SD_CS";
    if (bp->sd_sck == pin) return "SD_SCK";
    if (bp->sd_mosi == pin) return "SD_MOSI";
    if (bp->sd_miso == pin) return "SD_MISO";
    return "?";
}

/* KILL(板型表 pwr_kill; ①=GPIO15): 开漏输出 + 内部上拉 = 安全电平(高)。
 * ⚠ 两条都必须: 开漏(OD)释放时不主动驱动高, 不与 2954 的 KILL 输入结构对顶;
 *   **必须开内部上拉** —— 开漏释放=高阻, 浮空会被噪声拉低 ⇒ 偶发断电。
 * pwr_kill<0 的板不配置、不接管。 */
static esp_err_t kill_pin_setup(void)
{
    gpio_config_t kc = {
        .pin_bit_mask = 1ULL << ltc2954_kill_pin(),
        .mode         = GPIO_MODE_OUTPUT_OD,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&kc);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "GPIO%d(KILL) 配置失败: %s ⇒ 硬件关机禁用",
                 ltc2954_kill_pin(), esp_err_to_name(err));
        return err;
    }
    gpio_set_level((gpio_num_t)ltc2954_kill_pin(), KILL_IDLE_LEVEL);
    return ESP_OK;
}

esp_err_t ltc2954_init(void)
{
    if (s_inited) return s_hw_ok ? ESP_OK : ESP_ERR_NOT_SUPPORTED;
    s_inited = true;

    const board_pins_t *bp = board_pins_get();

    /* ---- ⓪ pwr_kill=-1 ⇒ 本板型无 2954: 一个寄存器都不碰 ---- */
    if (ltc2954_kill_pin() < 0) {
        s_hw_ok = false;
        s_enabled = false;
        ESP_LOGI(TAG, "本板型 pwr_kill=-1 ⇒ 无 LTC2954, 硬件关机禁用, 不碰任何引脚");
        return ESP_ERR_NOT_SUPPORTED;
    }

    /* ---- ① 冲突检查（先查再动脚，冲突时一个寄存器都不写） ---- */
    const bool c_kill = pin_used_by_board(bp, ltc2954_kill_pin());
    if (c_kill) {
        s_hw_ok = false;
        /* 只检查 KILL: /INT(GPIO8) 归 input.c, 本模块从不碰它, 无需判冲突 */
        ESP_LOGW(TAG, "GPIO%d 与当前板型[%s]冲突 (KILL:%s 占用=%s)"
                      " ⇒ 硬件关机功能禁用, 不触碰该引脚",
                 ltc2954_kill_pin(), bp ? bp->name : "?",
                 pin_owner(bp, ltc2954_kill_pin()), "是");
        /* 引脚冲突 ⇒ 本板没有可用的 2954 ⇒ 一律关闭, 不读 NVS(设置页已无此开关)。 */
        s_enabled = false;
        return ESP_ERR_NOT_SUPPORTED;
    }

    /* ---- ①.5 板型表 pwr_kill>=0 ⇒ 焊了 2954, 直接启用(无 2954 的板在 ⓪ 已早退) ----
     *   /INT → GPIO8(input 层轮询) · KILL → GPIO15(R8 100k 上拉)
     * ⛔ 不要用 0x68/停产 之类的判据关掉它: 关掉后关机只是深睡, 电池还挂着。 */
    s_pin_ok = true;

    /* ---- ② KILL 脚: 开漏输出 + 内部上拉 = 安全电平(高), 见 kill_pin_setup() ---- */
    esp_err_t err = kill_pin_setup();
    if (err != ESP_OK) return err;

    s_hw_ok   = true;
    /* 设置页无「硬件关机」开关: 板上有 2954 就**始终开启**, 不读 NVS hw_off。
     * 旧值 0 会让用户"关不了机"且无从恢复。 */
    s_enabled = true;

    ESP_LOGI(TAG, "初始化完成: KILL=GPIO%d(开漏, 安全电平=释放/高) | /INT=GPIO%d(归 input.c "
                  "当电源键, 本模块不接管) | 板型=%s | 硬件关机=%s",
             ltc2954_kill_pin(), ltc2954_int_pin(), bp ? bp->name : "?",
             s_enabled ? "开(始终开启)" : "关");
    return ESP_OK;
}

bool ltc2954_is_hw_available(void) { return s_hw_ok; }

bool ltc2954_is_enabled(void) { return s_enabled; }

/* 确认框点"确认" ⇒ 本次关机走硬件断电 (不写 NVS)。 */
void ltc2954_force_cut_once(void) { s_force = true; }
bool ltc2954_is_cut_requested(void) { return s_enabled || s_force; }

void ltc2954_set_enabled(bool en)
{
    /* ⚠ KILL 一律先回安全电平: 关开关只让 power_cut 不再拉低, 绝不能顺手断电。 */
    if (s_hw_ok) {
        gpio_hold_dis((gpio_num_t)ltc2954_kill_pin());
        gpio_set_level((gpio_num_t)ltc2954_kill_pin(), KILL_IDLE_LEVEL);
    }
    s_enabled = en;
    svc_cfg_set_u8(LTC2954_CFG_NS, LTC2954_CFG_KEY, en ? 1 : 0);
    /* hw_off_manual: 判定不读; 仍写一次, 只为不留与旧固件相反的值。 */
    svc_cfg_set_u8(LTC2954_CFG_NS, LTC2954_CFG_MANUAL, en ? 0 : 1);
    if (!s_hw_ok) {
        ESP_LOGW(TAG, "硬件关机开关=%s (本板型无 LTC2954 硬件, 仅记录设置)", en ? "开" : "关");
        return;
    }
    ESP_LOGI(TAG, "硬件关机=%s (GPIO%d 保持安全电平, NVS %s.%s=%d)",
             en ? "开" : "关", ltc2954_kill_pin(),
             LTC2954_CFG_NS, LTC2954_CFG_KEY, en ? 1 : 0);
}

void ltc2954_power_cut(void)
{
    if (!s_hw_ok) return;      /* 板型冲突/未接入: 一个脚都不碰 */

    /* KILL 脚可能在前面的"引脚隔离 / hold"里被冻结，先解冻再驱动 */
    gpio_hold_dis((gpio_num_t)ltc2954_kill_pin());
    gpio_set_direction((gpio_num_t)ltc2954_kill_pin(), GPIO_MODE_OUTPUT_OD);

    if (!ltc2954_is_cut_requested()) {
        /* 开关关闭且本次没强制: 回到安全电平后直接返回 —— 关机仍由调用方的深睡完成 */
        gpio_set_level((gpio_num_t)ltc2954_kill_pin(), KILL_IDLE_LEVEL);
        ESP_LOGI(TAG, "硬件关机开关=关 ⇒ 不拉 KILL (GPIO%d 保持安全电平), 走原深睡流程",
                 ltc2954_kill_pin());
        return;
    }

    ESP_LOGW(TAG, "安全关机已完成 ⇒ 拉低 GPIO%d 触发 LTC2954 硬件断电%s", ltc2954_kill_pin(),
             s_enabled ? "" : " (本次由确认框强制)");
    gpio_set_level((gpio_num_t)ltc2954_kill_pin(), KILL_ACTIVE_LEVEL);
    gpio_hold_en((gpio_num_t)ltc2954_kill_pin());   /* 万一没立刻断电，电平也保持不变 */

    /* 等芯片内部定时器到点断开 EN。正常情况这里不会返回。 */
    vTaskDelay(pdMS_TO_TICKS(CUT_HOLD_MS));
    ESP_LOGW(TAG, "%dms 后仍未断电(未接硬件/开关刚关) ⇒ 交给 esp_deep_sleep_start 兜底",
             CUT_HOLD_MS);
}
