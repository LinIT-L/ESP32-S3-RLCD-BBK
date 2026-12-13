/* board_pins.c — 四张板型表 + 运行时当前表（2026-10-18 定案, 2026-12-12 收敛版型）
 *
 * ★ 一个固件通吃四块板：本文件只是"引脚表"，**不做识别**。
 *   识别在 `services/hw_cfg`（开机探 I2C 指纹）→ 命中后调 `board_pins_set_id()` 切表。
 *   ⇒ 同一份固件换板即生效，不用重编；`BOARD_IS_WEIXUE` 只在"探测全失败"时兜底默认。
 *
 * ★ 2026-12-12: 旧「小智集成版」已删除，小智族只有开关版一档；
 *   BOARD_ID_XIAOZHI(0) 只是历史 NVS 值的别名，指向同一张开关版表。
 *
 * ⛔ 凡按板型不同的引脚，一律进这张表；任何 .c 不许写死 GPIO 号，也不许写
 *   `BOARD_IS_WEIXUE ? A : B`（编译期常量，运行时换板不变 —— 震动/触摸/GPS 都踩过）。
 */
#include "board_pins.h"
#include "esp_log.h"

#define TAG "BOARD"

/* ==================== ① 小智开关版 (Netlist_Schematic1_7_2026-12-12) ====================
 * 2026-12-12 起小智族**只有这一档**（旧“集成版”已删除, BOARD_ID_XIAOZHI=0 只是历史别名）。
 *   · LCD/触摸 21P 排线: DC7 CS11 SCK9 MOSI10 / SDA5 SCL13 INT12 RST6
 *     (屏 RST 只经 R10 10k 上拉, 不接 GPIO ⇒ lcd_rst = -1)
 *   · 电源 LTC2954(U5): SW1→/PB(U5.2) 纯硬件开机;
 *       /INT(U5.5)→**GPIO8** 按键状态输出(开漏, R16 4.7k 上拉) ⇒ btn_pwr;
 *       KILL(U5.8)→**GPIO15**(R8 100k 上拉, 固件不驱动 = 保电);
 *       /EN(U5.6)→Q1 栅极(PWR-GATE)
 *   · 按键: SW2→GPIO0(右), SW3→GPIO4(左/下); 电源键只经 /INT 到 GPIO8
 *   · 震动: U3.5(IN)=**GPIO44**(R3 10k 拉 VBAT, 低=停); GPIO43 只到排针
 *   · TF: CMD16 / CLK17 / D0-18 (SDMMC 1-bit)
 *   · 充电/插电: GPIO14 (R6/R7 100k 分压 +5V, 高有效)
 *   · 电池: 模组内部 ADC1_CH2 = GPIO3; 无 GPS
 * ⛔ GPIO15 是 KILL, 绝不能当 SD CMD 驱动 —— 拉低 512ms 会被 2954 断电。 */
static const board_pins_t BP_XIAOZHI_SW = {
    .id = BOARD_ID_XIAOZHI_SW, .name = "小智开关版",
    .lcd_dc = 7, .lcd_cs = 11, .lcd_sck = 9, .lcd_mosi = 10, .lcd_rst = -1,
    .lcd_freq_mhz = 33,
    .tp_sda = 5, .tp_scl = 13, .tp_int = 12, .tp_rst = 6,
    /* ★ 2026-12-12 网表定案: 电源键只进 LTC2954 的 /PB(U5.2), 按键状态由
     *   /INT(U5.5)→GPIO8 输出(开漏, R16 4.7k 上拉, 空闲高/按下低)。
     *   ⛔ IO15 是 KILL(U5.8), 不是"锁存脚", 更不能当按键或 SD CMD。 */
    .btn_pwr = 8, .btn_right = 0, .btn_left = 4,
    /* ★ 2026-12-12 按网表启用 LTC2954 真断电: KILL=U5.8→GPIO15(R8 100k 上拉),
     *   /INT=U5.5→GPIO8(电源键, 由 input 层轮询)。
     *   固件只把 KILL 当"关机时拉低"用, 平时保持开漏释放(外部上拉=高) ⇒ 绝不断电。 */
    .pwr_kill = 15, .pwr_int = 8,
    .bat_adc_chan = 2,
    /* ★ 2026-12-12 网表: GPIO14 ← R6/R7 100k 分压(+5V→GND), 插 USB 读高。 */
    .chrg = 14, .chrg_active_high = true,
    .i2s_mclk = 40, .i2s_bclk = 39, .i2s_ws = 45, .i2s_dout = 48, .i2s_din = 21,
    .codec_sda = 38, .codec_scl = 47, .pa_pin = 46,
    /* ★ 2026-12-13 审核修正: 网表 U3.5(IN)=**GPIO44**(R3 10k 拉 VBAT ⇒ 低=停)才是马达;
     *   GPIO43 只到 U2.37, 板上没接器件。原来把 43 填在 .vib(主脚) ⇒ 关机前
     *   "震动脚钉低 + hold" 钉的是 43, 真正的 44 反而没被固定, 断电瞬间马达会抖一下。
     *   现在主脚=44; 43 不再驱动（没有第二个马达）。 */
    .vib = 44, .vib2 = -1,
    .gps_tx = -1, .gps_rx = -1, .gps_extint = -1,
    .cap_touch = true, .cap_gps = false, .cap_rtc = true, .rtc_addr = 0x68,
    .sd_bus = 0, .sd_clk = 17, .sd_cmd = 16, .sd_d0 = 18,
};

/* ==================== ② 微雪原版 ====================
 * ESP32-S3-RLCD-4.2 原板：无触摸；板载 ES8311(0x18) + ES7210(0x40/0x42) + SHTC3 + PCF85063A。
 * ★ 三个物理键，但**只有两个是 GPIO**（据官方原理图 + ESPHome 教程 + Zephyr 移植三处一致）：
 *     BOOT = GPIO0（可读）· KEY = GPIO18（可读）· **PWR 走电源锁存 IC U3/ECJ23001，不是 GPIO**
 *   ⇒ PWR 长按由**硬件直接断电**，固件既读不到也不该管；所以这里 `btn_pwr` 虽填 18，
 *      实际只用来做 **EXT1 唤醒掩码 / 唤醒门控**（EXT1 只能挂可读的 KEY），
 *      不是"固件电源键"—— input 层检测到与 KEY 同脚会自动禁用 PWR 语义。 */
static const board_pins_t BP_WEIXUE = {
    .id = BOARD_ID_WEIXUE, .name = "微雪版",
    .lcd_dc = 5, .lcd_cs = 40, .lcd_sck = 11, .lcd_mosi = 12, .lcd_rst = 41,   /* RST 必须驱动并拉高 */
    .lcd_freq_mhz = 33,          /* 同小智: 33MHz 请求 → 实际 80/3≈26.7MHz, 见上 */
    /* 触摸: 原板没有；这两个字段留给"微雪 + 自己加触摸"(见标准扩展版) */
    .tp_sda = 15, .tp_scl = 7, .tp_int = 17, .tp_rst = 2,
    .btn_pwr = 18, .btn_right = 0, .btn_left = 18,     /* PWR 非 GPIO（硬件锁存），18 = KEY，仅用于唤醒 */
    .pwr_kill = -1, .pwr_int = -1,         /* 微雪: PWR 走电源锁存 IC, 无 LTC2954 */
    .bat_adc_chan = 3,                     /* ADC1_CH3 = GPIO4 */
    .chrg = -1,                            /* 微雪原版: 无此信号 */
    .i2s_mclk = 16, .i2s_bclk = 9, .i2s_ws = 45, .i2s_dout = 8, .i2s_din = 10,
    .codec_sda = 13, .codec_scl = 14, .pa_pin = 46,
    .vib = 48, .vib2 = -1,
    .gps_tx = 43, .gps_rx = 44, .gps_extint = 47,
    /* ★ 2026-12-13: 原版**无触摸**（两键机）。tp_* 仍然填着 15/7，只为"用户自己加触摸"
     *   的场景留参考; 能力位 false ⇒ 开机扫描不碰这几个脚, 也不会判成"触摸缺失"。
     *   板载 RTC 是 PCF85063A(0x51), 与 ①③ 的 DS3231(0x68) 不同地址。 */
    .cap_touch = false, .cap_gps = true, .cap_rtc = true, .rtc_addr = 0x51,
    .sd_bus = 0, .sd_clk = 38, .sd_cmd = 21, .sd_d0 = 39,
};

/* ==================== ④ 微雪触摸版 (ESP32-S3-Touch-RLCD-4.2B) ====================
 * 依据: Waveshare ESP32-S3-Touch-RLCD-4.2B 官方 IO 表 + FactoryOnly 固件(2026-12-01)。
 *   · LCD RS/TE/SCL/SDA/CS/RST = 5/6/11/12/40/41  (同微雪版)
 *   · 触摸 SDA/SCL/INT/RST   = 13/14/7/42         ← 与原版最大差别(原版无触摸)
 *   · RTC 同总线 13/14, INT=15 · ES8311 I2C 也在 13/14
 *   · I2S MCLK/BCLK/LRCK/DSDIN/ASDOUT = 16/9/45/8/10, PA=46 (同微雪版)
 *   · TF 卡走 **SPI**: SCK=2 MOSI=1 MISO=3 (CS 常选中)  ← 原版是 SDMMC 38/21/39
 *   · 电池 ADC = GPIO4 · KEY=18 BOOT=0 · 无 GPS (43/44 是 U0TXD/U0RXD)
 */
static const board_pins_t BP_WEIXUE_TP = {
    .id = BOARD_ID_WEIXUE_TP, .name = "微雪触摸版",
    .lcd_dc = 5, .lcd_cs = 40, .lcd_sck = 11, .lcd_mosi = 12, .lcd_rst = 41,
    .lcd_freq_mhz = 33,
    .tp_sda = 13, .tp_scl = 14, .tp_int = -1, .tp_rst = -1,   /* ★ 官方 BSP: TOUCH_RST/INT = NC, 纯轮询 */
    .btn_pwr = 18, .btn_right = 0, .btn_left = 18,
    .pwr_kill = -1, .pwr_int = -1,
    .bat_adc_chan = 3,                     /* ADC1_CH3 = GPIO4 */
    .chrg = -1,
    .i2s_mclk = 16, .i2s_bclk = 9, .i2s_ws = 45, .i2s_dout = 8, .i2s_din = 10,
    .codec_sda = 13, .codec_scl = 14, .pa_pin = 46,
    .vib = 48, .vib2 = -1,
    .gps_tx = -1, .gps_rx = -1, .gps_extint = -1,
    /* ★ 42B 无 GPS 接口: 43/44 已作 U0TXD/U0RXD 送排针 ⇒ 能力位 false, 开机不探。 */
    .cap_touch = true, .cap_gps = false, .cap_rtc = true, .rtc_addr = 0x51,
    /* ★★★ 2026-12-06 修正(官方 BSP 头文件为准) ★★★
     *   BSP_SD_CLK=38 · BSP_SD_CMD=21 · BSP_SD_D0=39, 1-bit SDMMC。
     *   ⚠ 原理图上这三根网络名是 SCK/MOSI/MISO(1/2/3), 但**那不是 GPIO 号** ——
     *     我按网络名填 2/1/3 导致 10 张卡全部"无响应"; 官方注释原话:
     *     "Schematic MOSI/MISO are CMD/D0 in this mode"。 */
    .sd_bus = 0, .sd_clk = 38, .sd_cmd = 21, .sd_d0 = 39,
};

/* ==================== ③ 标准扩展版 ====================
 * 官方标准 ESP32-S3 模块 + 按需扩展：屏幕同微雪；有触摸(15/7/17/2)；
 * 音频走 **NS4168（ESOP8 I2S 数字功放，I2S 直入，无 MCLK / 无 I2C / 无录音）**；三个键各自独立（电源 1 / 返回 0 / 确认 18）。 */
static const board_pins_t BP_STD = {
    .id = BOARD_ID_STD, .name = "标准扩展版",
    .lcd_dc = 5, .lcd_cs = 40, .lcd_sck = 11, .lcd_mosi = 12, .lcd_rst = 41,
    .lcd_freq_mhz = 33,          /* 同小智: 33MHz 请求 → 实际 80/3≈26.7MHz, 见上 */
    .tp_sda = 15, .tp_scl = 7, .tp_int = 17, .tp_rst = 2,
    .btn_pwr = 1, .btn_right = 0, .btn_left = 18,     /* 电源 / 返回 / 确认（三脚独立, linit 2026-10-18 更正） */
    .pwr_kill = -1, .pwr_int = -1,                     /* 标准模块版无 LTC2954 */
    .bat_adc_chan = 3,                                 /* 同微雪: GPIO4 */
    .chrg = -1,                                        /* 标准扩展版: 按需自己加 */
    .i2s_mclk = -1, .i2s_bclk = 9, .i2s_ws = 45, .i2s_dout = 8, .i2s_din = -1,
    .codec_sda = -1, .codec_scl = -1, .pa_pin = 46,
    .vib = 48, .vib2 = -1,
    .gps_tx = 43, .gps_rx = 44, .gps_extint = 47,
    .cap_touch = true, .cap_gps = true, .cap_rtc = true, .rtc_addr = 0x68,
    .sd_bus = 0, .sd_clk = 38, .sd_cmd = 21, .sd_d0 = 39,
};

/* 当前生效的表：开机先用"探测全失败时的兜底默认"，hw_cfg 探到就覆盖 */
static const board_pins_t *s_cur = (BOARD_DEFAULT_ID == BOARD_ID_WEIXUE) ? &BP_WEIXUE : &BP_XIAOZHI_SW;

void board_pins_set_id(board_id_t id) { s_cur = board_pins_of(id); }

const board_pins_t *board_pins_of(board_id_t id) {
    switch (id) {
        /* 0 = 旧「集成版」的 NVS 历史值 ⇒ 与开关版同一张表(老设备不许变砖) */
        case BOARD_ID_XIAOZHI:
        case BOARD_ID_XIAOZHI_SW: return &BP_XIAOZHI_SW;
        case BOARD_ID_WEIXUE:  return &BP_WEIXUE;
        case BOARD_ID_WEIXUE_TP: return &BP_WEIXUE_TP;
        case BOARD_ID_STD:     return &BP_STD;
        default:               return s_cur ? s_cur : &BP_XIAOZHI_SW;
    }
}

/* ★ 2026-12-02: 启动最早期把"电源敏感脚"全部置高阻。
 *   只做一件事: 不让任何驱动(尤其 SD CMD / 震动 PWM)在板型确定前碰这些脚。
 *   板上有外部 10k/100k 上拉(R8/R16), 输入态即跟随硬件。 */
/* ★ 2026-12-12: 马达停驻 —— 44 = 小智开关版 U3.5(IN), R3 10k 拉 VBAT,
 *   必须**主动拉低**(而不是高阻)才是"停"; 43 在小智板上只到排针, 一并拉低无副作用。 */
void board_pins_motor_park(void)
{
    gpio_config_t vo = {
        .pin_bit_mask = (1ULL << 43) | (1ULL << 44),
        .mode = GPIO_MODE_OUTPUT, .pull_up_en = 0, .pull_down_en = 0,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&vo);
    gpio_set_level(GPIO_NUM_43, 0);
    gpio_set_level(GPIO_NUM_44, 0);
}

void board_pins_safe_boot(void)
{
    static const int pins[] = { 8, 15, 44 };
    gpio_config_t io = {
        .pin_bit_mask = 0, .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE, .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    for (unsigned i = 0; i < sizeof(pins) / sizeof(pins[0]); i++)
        io.pin_bit_mask |= (1ULL << pins[i]);
    gpio_config(&io);
    board_pins_motor_park();   /* 马达停(43/44 拉低), 唯一实现 */
    ESP_LOGW("BOARD", "安全启动: IO8/15/44 高阻; IO43 拉低(马达停, 该脚兼 UART0 TXD)");
}

const board_pins_t *board_pins_get(void) { return s_cur; }

