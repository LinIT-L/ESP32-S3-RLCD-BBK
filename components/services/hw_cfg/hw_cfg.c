/* hw_cfg.c — 一块固件通吃四块板: 开机探测芯片指纹 ⇒ 自动定板型 + 自动启用硬件
 *
 * ★ 2026-10-18 定案: **每次开机都探测**（原来"首次探测后锁进 NVS 永不再探"，
 *   换板后固件仍按旧板型跑 ⇒ 触摸失灵 + 按键错位，等于没通吃）。
 *   探测命中 ⇒ 定板型并落盘；全不中 ⇒ 用上次板型兜底；再无 ⇒ 默认小智（不会变砖）。
 *
 * ⛔ 探测必须是**最早**的外设动作（在建屏/触摸/音频/SD 之前），且每组脚探完立刻释放总线。
 */
#include "hw_cfg.h"
#include "board_pins.h"
#include "esp_log.h"
#include "esp_err.h"
#include "driver/i2c_master.h"
#include "bus_i2c.h"       /* ★ 2026-11-29: 临时总线探测收拢到唯一实现（复用同脚已登记总线） */
#include "esp_system.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "svc_cfg.h"       /* 2026-11-29: NVS 读写统一走 svc_cfg（单键 + 批量事务） */
#include <string.h>

#define TAG "HW_CFG"
#define NS  "os_hw"

static int     s_board = HW_BOARD_XIAOZHI;
static uint8_t s_det   = 0;
static uint8_t s_en    = 0;
/* ★ 2026-12-13: 板型锁定 —— "已确认"就是"永不再自动换"。
 *   置位条件: NVS 里有合法 board_id + 非空 det_mask (即不是第一次开机)。
 *   置位后: 开机 0 次板型探测、`detect_board()` 直接拒绝、识别轮询的
 *   `hw_cfg_adapt_commit()` 一律拒绝 —— 只有用户显式「重新自检」(hw_cfg_rescan)
 *   才会解锁重探一次。这样"自检探错一次"不会在后续开机里越漂越远。 */
static bool    s_locked = false;

/* ---------- NVS ----------
 * ★ 2026-11-29 NVS 规范化: 原来这里各写一套 nvs_open/set/commit/close，
 *   与 svc_cfg 完全重复。现在读走 svc_cfg_get_u8，单键写走 svc_cfg_set_u8，
 *   需要"一次落多个键"时用 svc_cfg 批量事务（见 cfg_set_masks / cfg_set_gps_state）。 */
static uint8_t cfg_get_u8(const char *k, uint8_t def) {
    return svc_cfg_get_u8(NS, k, def);
}
static void cfg_set_u8(const char *k, uint8_t v) {
    svc_cfg_set_u8(NS, k, v);
}

/* det_mask / en_mask 永远成对变化 ⇒ 一次 open + 一次 commit（原来每个动作 2 次事务） */
static void cfg_set_masks(void) {
    svc_cfg_txn_t t;
    if (svc_cfg_begin(&t, NS) != ESP_OK) return;
    svc_cfg_put_u8(&t, "det_mask", s_det);
    svc_cfg_put_u8(&t, "en_mask",  s_en);
    svc_cfg_commit(&t);
}

/* GPS 识别结论一次性落盘: probed + gps_on + 两个掩码（原来 4 次事务）。
 * gps_on < 0 ⇒ 不改写 gps_on（"清除识别结果"不该动用户的开机恢复开关）。 */
static void cfg_set_gps_state(uint8_t probed, int gps_on) {
    svc_cfg_txn_t t;
    if (svc_cfg_begin(&t, NS) != ESP_OK) return;
    svc_cfg_put_u8(&t, "gps_probed", probed);
    if (gps_on >= 0) svc_cfg_put_u8(&t, "gps_on", (uint8_t)gps_on);
    svc_cfg_put_u8(&t, "det_mask", s_det);
    svc_cfg_put_u8(&t, "en_mask",  s_en);
    svc_cfg_commit(&t);
}

/* ---------- 单次 I2C 探测: 该总线上 addr 是否有应答 ----------
 * ★ 2026-11-29: 临时建/删总线这件事收进 drivers/bus_i2c（全机唯一允许临时建总线的地方）。
 *   · 同脚已有登记总线（触摸/音频已就绪）⇒ 直接复用，不再抢脚；
 *   · 没有 ⇒ 建临时总线，探完立刻释放（行为与改造前一致）。 */
static bool probe_addr(int sda, int scl, uint8_t addr) {
    if (sda < 0 || scl < 0) return false;
    bus_i2c_probe_t p;
    if (bus_i2c_probe_open(&p, sda, scl) != ESP_OK) return false;
    bool ok = bus_i2c_probe_addr(&p, addr, 50);   /* 50ms 超时 */
    bus_i2c_probe_close(&p);                       /* ★探完立刻释放, 防占脚 */
    return ok;
}
/* ---------- 触摸探测（★ 必须带 RST 上电时序）----------
 * 2026-10-22 linit: "只连屏幕、触摸不能用"的真凶在这里。
 *   原来是**裸 I2C 探测**：直接把总线拉起来问 0x15 在不在。
 *   但面板的 RST 脚上电后是浮空/低 ⇒ 触摸芯片一直处在复位态 ⇒ 不应答。
 *   正常的 touch_panel_init() 会先 gpio_set_level(rst,1) + 等 80ms 再探；
 *   板级扫描没这一步 ⇒ 首次开机必然判"无触摸"，而且这个结论被落盘后**永久不再探**。
 *   现在：先给 RST 一个 低→高 脉冲，等 120ms 就绪，再按常见地址逐个试。 */
static bool probe_touch_on(int sda, int scl, int rst, uint8_t *addr_out)
{
    static const uint8_t cand[] = { 0x15, 0x5D, 0x14, 0x38 };  /* CST816/836 · GT911×2 · FT6236 */
    if (sda < 0 || scl < 0) return false;

    bus_i2c_probe_t p;
    if (bus_i2c_probe_open(&p, sda, scl) != ESP_OK) return false;

    bool hit = false;
    for (size_t i = 0; i < sizeof(cand) / sizeof(cand[0]); i++) {
        if (bus_i2c_probe_addr(&p, cand[i], 50)) {
            if (addr_out) *addr_out = cand[i];
            hit = true;
            break;
        }
    }

    /* ★ 2026-10-22: **先裸探**。小智那块的触摸 RST 常常没接 (或接了也不用),
     *   有些面板上电就绪后不需要复位脉冲; 早期版本就是裸探认到的。
     *   裸探不通才走 RST 时序重探一次 (冷启动/掉电重启后芯片可能卡在复位态)。 */
    if (!hit && rst >= 0) {
        gpio_config_t g = {
            .pin_bit_mask = (1ULL << rst),
            .mode         = GPIO_MODE_OUTPUT,
            .pull_up_en   = false,
            .pull_down_en = false,
            .intr_type    = GPIO_INTR_DISABLE,
        };
        if (gpio_config(&g) == ESP_OK) {
            gpio_set_level(rst, 0);
            vTaskDelay(pdMS_TO_TICKS(12));
            gpio_set_level(rst, 1);
            vTaskDelay(pdMS_TO_TICKS(150));
            for (size_t i = 0; i < sizeof(cand) / sizeof(cand[0]); i++) {
                if (bus_i2c_probe_addr(&p, cand[i], 50)) {
                    if (addr_out) *addr_out = cand[i];
                    hit = true;
                    break;
                }
            }
        }
    }
    bus_i2c_probe_close(&p);                    /* ★探完立刻释放总线 */

    /* ★★★ 探测完把用过的引脚**全部归还**(gpio_reset_pin = 高阻输入/无上下拉):
     *   detect_board() 会拿"另一套板型"的触摸脚来试 —— 在小智板上
     *   GPIO15 = LTC2954 KILL、GPIO7 = LCD DC，在标准/微雪板上 GPIO5 = LCD DC。
     *   若把这些脚留在 I2C 模式(带上拉)或把 RST 留成输出高，就会干扰
     *   紧接着的 LCD / SD 初始化 ⇒ 必须探测完立刻放手。
     *   命中后不会再碰另一套引脚；真正用触摸时 touch_panel_init() 会重新配置。 */
    gpio_reset_pin((gpio_num_t)sda);
    gpio_reset_pin((gpio_num_t)scl);
    if (rst >= 0) gpio_reset_pin((gpio_num_t)rst);
    return hit;
}

/* 触摸探测结果缓存: 0=本次没探过 · 1=小智组(5/13)有 · 2=标准组(15/7)有 · 3=两组都无。
 * 由 detect_board() 写入, scan_peripherals() 复用 —— 同一次开机能省掉一次 130ms 时序探测。
 * ⚠ 详细的总线诊断(引脚电平 + 全地址 ACK)不在这里做: 那段要扫 78 个地址, 每次开机
 *   白花 1.5s。需要时用串口命令 `tpscan`。 */
static uint8_t s_tp_hit = 0;
/* 本次开机"硬件指纹全没命中" ⇒ main 会进识别轮询界面, 不进系统 */
static bool s_identify_failed = false;
/* 板型已固化, 但本次开机**实测触摸芯片没应答** ⇒ main 起后台补探任务 */
static bool s_touch_missing = false;

/* ---------- 跨板探测的"别把屏搞坏"保护 ----------
 * 在小智板上探标准触摸组 15/7 时, GPIO7 = **当前板 LCD DC**;
 * 在标准/微雪板上探小智触摸组 5/13 时, GPIO5 = **当前板 LCD DC**。
 *   · DC / CS / RST 是纯 GPIO 输出 ⇒ 探测前备份方向和电平, 探测完恢复即可;
 *   · SCK / MOSI 是 SPI 外设脚 ⇒ 一旦被改成 I2C/输入, SPI 驱动不会自动接管回来,
 *     这种冲突破例直接跳过该目标 (实测只有 DC 会撞, 所以不影响识别率)。 */
static bool pins_hit_spi(int a, int b, int c)
{
    const board_pins_t *bp = board_pins_get();
    int crit[2] = { bp->lcd_sck, bp->lcd_mosi };
    int pin[3]  = { a, b, c };
    for (int i = 0; i < 3; i++) {
        if (pin[i] < 0) continue;
        for (int k = 0; k < 2; k++)
            if (crit[k] >= 0 && pin[i] == crit[k]) return true;
    }
    return false;
}

/* DC/CS/RST 在 LCD 初始化后一定是推挽输出 ⇒ 只需记住电平, 探测完强制设回输出+电平。
 * (IDF 没有"读 GPIO 方向"的 API, 也不需要: 屏已经点亮了, 这几个脚必然是输出。) */
typedef struct { int pin; int level; } gpio_save_t;
static void gpio_save(gpio_save_t *s, int pin)
{
    s->pin   = pin;
    s->level = (pin >= 0) ? gpio_get_level((gpio_num_t)pin) : 0;
}
static void gpio_restore(const gpio_save_t *s)
{
    if (s->pin < 0) return;
    gpio_set_direction((gpio_num_t)s->pin, GPIO_MODE_OUTPUT);
    gpio_set_level((gpio_num_t)s->pin, s->level);
}

/* ES8311 的地址由 CE 脚决定 ⇒ 0x18 / 0x19 都要试 */
static bool probe_es8311(int sda, int scl) {
    return probe_addr(sda, scl, 0x18) || probe_addr(sda, scl, 0x19);
}

/* ---------- ★ 2026-12-13 指纹二次确认 ----------
 * 板型判错的代价是**黑屏**(① 与 ②③ 的 LCD 引脚完全不同), 而单次 I2C 应答可能来自
 * 上电毛刺/浮空脚/别的器件地址撞车。识别只在"第一次没存档"时跑一次, 多花 ~20ms 换掉
 * "一次误判定终身"的风险很划算: 同一组脚**连续两次**都 ACK 才算命中。 */
static bool probe_es8311_twice(int sda, int scl)
{
    if (!probe_es8311(sda, scl)) return false;
    vTaskDelay(pdMS_TO_TICKS(10));
    return probe_es8311(sda, scl);
}
static bool probe_touch_twice(int sda, int scl, int rst, uint8_t *addr_out)
{
    uint8_t a1 = 0, a2 = 0;
    if (!probe_touch_on(sda, scl, rst, &a1)) return false;
    vTaskDelay(pdMS_TO_TICKS(10));
    if (!probe_touch_on(sda, scl, rst, &a2)) return false;
    if (a1 != a2) {                     /* 两次报不同地址 ⇒ 至少一次是噪声 */
        ESP_LOGW(TAG, "触摸二次确认地址不一致(0x%02X/0x%02X) ⇒ 判为未命中", a1, a2);
        return false;
    }
    if (addr_out) *addr_out = a1;
    return true;
}

/* ---------- 探测顺序: 命中即止（小智只探一次, 微雪两次, 标准扩展三次） ---------- */
static int detect_board(void) {
    /* ★ 2026-12-13: 板型一旦确认就**绝不再自动识别** —— 这是"不自己切换版本"的硬闸。
     *   唯一解锁入口 hw_cfg_rescan()(设置→硬件管理→重新自检 / 串口 board auto)。 */
    if (s_locked) {
        ESP_LOGE(TAG, "板型已确认(%s) ⇒ 拒绝自动识别, 如需重探请「重新自检」",
                 hw_cfg_board_name());
        return s_board;
    }
    /* ★★★ 2026-10-22 linit 定: **音频优先**识别板型。
     *   ① 音频 38/47 有 codec → 小智一体版   (小智核心自带音频)
     *   ② 音频 13/14 有 codec → 微雪原版     (微雪板自带音频)
     *   ③ 都没有音频 → 触摸 15/7 有应答 → 标准扩展版 (标准版可以不接音频)
     *   ④ 全不中 → -1 (交给上层: 进识别轮询界面, 不启动系统)
     * 理由: 触摸排线最容易没接好/虚焊, 拿它当主判据会把"小智版"误判成微雪/标准,
     *   而 LCD 引脚一换就是黑屏。音频焊在核心板上, 可靠得多。 */
    s_tp_hit = 0;
    if (probe_es8311_twice(38, 47)) {
        /* ★★★ 2026-12-12 定案: 小智族**只有「小智开关版」一档**（旧集成版已删除）。
         *   原来这里靠 0x68 分两版, 但本函数跑在 T+76ms——触摸/时钟总线还没建好,
         *   0x68 首探常常不应答 ⇒ 掉回旧板型 ⇒ 电源键被读成错误的脚(只到排针),
         *   表现为「按键按了没反应」。小智族引脚本来只有一套(Netlist_Schematic1_7),
         *   时钟芯片在不在只影响"校时", 由 scan_peripherals() 单独探, 不再参与板型判定。 */
        ESP_LOGW(TAG, "音频命中 38/47 ⇒ 小智开关版 (LTC2954 /INT=GPIO8)");
        return HW_BOARD_XIAOZHI_SW;
    }
    if (probe_es8311_twice(13, 14)) {
        /* ★★★ 2026-12-06 微雪两版必须分清 (linit 明确要求) ★★★
         *   两版共用 13/14 上的 ES8311、也都有 PCF85063A(0x51) ⇒ **0x51 区分不了**。
         *   唯一可靠的硬件差别是 **触摸**: 4.2B 板载 CST836U(13/14 上的 0x15), 旧 4.2 没有。
         *   官方 BSP 注: TOUCH_RST/INT = GPIO_NUM_NC ⇒ 探测时 rst 传 -1, 只做地址应答。
         *   0x51 仅作日志佐证, 不参与判定。 */
        uint8_t ta = 0;
        bool has_tp = probe_touch_twice(13, 14, -1, &ta);
        /* ★★★ 2026-12-07 linit 修「普通微雪两键变触屏逻辑」★★★
         *   4.2B 板载触摸是 CST836U(**固定地址 0x15**); 候选表里的
         *   0x5D/0x14/0x38 是其他触摸芯片, 微雪两版总线上都不存在。
         *   任何误 ACK 命中它们 ⇒ 普通微雪被误判成触摸版 ⇒
         *   board_has_touch_by_design()=true ⇒ 两键被套上"小智触屏语义"
         *   (BOOT=返回/KEY=确认), 上游 BBK 微雪版逻辑(BOOT=右向/长按返回)失效。
         *   ⇒ 收紧: 只有 **0x15** 命中才判触摸版; 其余一律按无触摸走微雪版。 */
        if (has_tp && ta == 0x15) {
            ESP_LOGW(TAG, "音频 13/14 + 触摸 13/14(0x%02X) ⇒ **微雪触摸版**(4.2B)", ta);
            return HW_BOARD_WEIXUE_TP;
        }
        if (has_tp) {
            ESP_LOGW(TAG, "音频 13/14 命中非本板触摸地址 0x%02X ⇒ 按无触摸处理 ⇒ 微雪版", ta);
        }
        if (probe_addr(13, 14, 0x51)) {
            ESP_LOGW(TAG, "音频 13/14 + RTC 0x51, 但**无触摸** ⇒ 微雪版(4.2)");
            return HW_BOARD_WEIXUE;
        }
        ESP_LOGW(TAG, "音频命中: 13/14 有 codec, 无 0x51 ⇒ 微雪版");
        return HW_BOARD_WEIXUE;
    }

    uint8_t a = 0;
    if (probe_touch_twice(15, 7, 2, &a)) {
        s_tp_hit = 2;
        ESP_LOGW(TAG, "触摸命中: 15/7 有触摸(0x%02X) ⇒ 标准扩展版", a);
        return HW_BOARD_STD;
    }
    ESP_LOGW(TAG, "音频(38/47 · 13/14) 与标准触摸(15/7) 都没命中");
    return -1;
}

/* ---------- 逐项存在性检查(填 det_mask) ---------- */
static uint8_t scan_peripherals(int board) {
    (void)board;
    uint8_t m = 0;
    const board_pins_t *bp = board_pins_get();
    /* 音频: 四块板都有声音通路（① ② ②b = ES8311 解码 + I2S；
     *       标准扩展 = NS4168 I2S 数字功放（I2S 直入），无 I2C ⇒ 不能用 I2C 判断有无） */
    m |= (1u << HW_AUDIO);
    /* 触摸: **只探本板设计上有的** (能力位)。
     * ⛔ 微雪原版是两键机, 它的 tp_* 只是"自己加触摸"的参考脚; 以前无条件探,
     *   既可能误判成触摸版, 又会把这些脚临时改成 I2C 干扰 LCD/总线。 */
    if (bp->cap_touch) {
        uint8_t a = 0;
        if (bp->tp_sda >= 0 && bp->tp_scl >= 0 &&
            probe_touch_on(bp->tp_sda, bp->tp_scl, bp->tp_rst, &a)) {
            m |= (1u << HW_TOUCH);
            s_touch_missing = false;
            ESP_LOGW(TAG, "触摸存在: SDA=%d SCL=%d RST=%d (0x%02X)",
                     bp->tp_sda, bp->tp_scl, bp->tp_rst, a);
        } else {
            s_touch_missing = true;      /* ★ 让 main 起后台补探 (排线补焊后能自愈) */
            ESP_LOGW(TAG, "触摸未应答: SDA=%d SCL=%d RST=%d (触摸排线/供电?)",
                     bp->tp_sda, bp->tp_scl, bp->tp_rst);
        }
    } else {
        s_touch_missing = false;         /* ★ 没有触摸 ≠ 触摸坏了, 不许起补探任务 */
        ESP_LOGI(TAG, "%s: 设计上无触摸 ⇒ 不探测", bp->name);
    }
    /* SD / 电池 / 震动: 四块板都有(真正的"有无"由挂载/读值运行时判) */
    m |= (1u << HW_SD) | (1u << HW_BATTERY) | (1u << HW_VIB);
    /* GPS: 见 hw_cfg_gps_probed —— 选装件, 不在这里探; 无接口的板(app_board)直接跳过。 */
    /* 时间芯片: 只按**本板型号的地址**探(①③ DS3231 0x68 · ②②b PCF85063A 0x51)。
     *   ⛔ 不要读时间 —— 只探在不在; 读写由 svc_rtc 在触摸总线就绪后做。 */
    if (bp->cap_rtc && bp->rtc_addr > 0 && bp->tp_sda >= 0 && bp->tp_scl >= 0 &&
        probe_addr(bp->tp_sda, bp->tp_scl, (uint8_t)bp->rtc_addr)) {
        m |= (1u << HW_RTC);
        ESP_LOGW(TAG, "时间芯片存在: 0x%02X (SDA=%d SCL=%d)",
                 bp->rtc_addr, bp->tp_sda, bp->tp_scl);
    }
    return m;
}

/* ★ 2026-12-13: 按板型能力位裁掉"本板硬件上不存在"的项。
 *   旧固件的存档可能给微雪原版留下触摸位(当年无条件探 15/7)、给无 GPS 的板留下 GPS 位;
 *   这些位会让硬件管理显示"未检测到(开)"、并让驱动对不存在的器件空跑。
 *   返回 true = det 有变化(调用方负责落盘, apply_en_mask 会顺带重算 en)。 */
static bool sanitize_det_by_caps(void)
{
    const board_pins_t *bp = board_pins_get();
    uint8_t d0 = s_det;
    if (!bp->cap_touch) s_det &= (uint8_t)~(1u << HW_TOUCH);
    if (!bp->cap_gps)   s_det &= (uint8_t)~(1u << HW_GPS);
    if (!bp->cap_rtc)   s_det &= (uint8_t)~(1u << HW_RTC);
    if (s_det == d0) return false;
    ESP_LOGW(TAG, "按板型能力裁剪 det: 0x%02X→0x%02X (%s)", d0, s_det, bp->name);
    return true;
}

/* ---------- 对外 ---------- */
int hw_cfg_board_id(void) { return s_board; }
const char *hw_cfg_board_name(void) {
    switch (s_board) {
        /* ★ 2026-12-12: 小智族只有开关版一档; 0 是旧「集成版」的历史 NVS 值, 显示同一名字。 */
        case HW_BOARD_XIAOZHI:
        case HW_BOARD_XIAOZHI_SW: return "小智开关版";
        case HW_BOARD_WEIXUE:    return "微雪版";
        case HW_BOARD_WEIXUE_TP: return "微雪触摸版";
        case HW_BOARD_STD:     return "标准模块版";
        default:               return "未知";
    }
}
uint8_t hw_cfg_det_mask(void) { return s_det; }
/* 2026-12-02: hw_cfg_has_ltc2954() 已删除(恒 false 的空接口只会误导后来者)。
 * 2026-12-12: 硬件事实以 Netlist_Schematic1_7 为准 —— 小智开关版**焊了** LTC2954(U5):
 *   /INT=GPIO8(电源键) / KILL=GPIO15。固件只把 /INT 当电源键读, 不驱动 KILL(保电);
 *   关机仍走深睡, 真断电尚未接入(见 ltc2954.c 的说明)。 */


/* 由 svc_rtc 在真正挂载成功(0x68 有应答)之后回填 (2026-11-20)
 *   为什么需要: 本文件的探测跑在 T+76ms, 那时触摸驱动还没建 I2C 总线,
 *   probe_addr 自建总线的 i2c_master_probe 必然失败 ⇒ det 位永远置不上,
 *   硬件管理显示"时钟:未检测到", 而 svc_rtc 明明在正常校时。
 *   ⇒ 谁真正挂上芯片, 谁说了算。
 * ⛔ 已记录过就立即返回: 用户在设置里关掉自动校时后, 不能被每次开机重新打开。 */
void hw_cfg_note_rtc(bool present)
{
    if (!present) return;
    /* ★ 2026-11-21 linit「设置过一次就默认开启, 断电也保持」:
     *   rtc_ever 是**永久印记**, 只要认到过 0x68 就落盘, 以后每次开机都把它并回 det。
     *   原因: scan_peripherals() 跑在 T+76ms, 触摸 I2C 总线那时还没建好, 探不到是常态;
     *   而 apply_en_mask 会拿 en_raw & det 重算 ⇒ 探不到那一次就把 RTC 的启用位**永久抹掉**,
     *   表现为"昨天还能用, 今天开机就没有时钟", 得再去设置里重新打开一次。 */
    cfg_set_u8("rtc_ever", 1);
    /* ★ 2026-12-12: 原来这里还有一段"集成版 ⇒ 升级为开关版"。集成版已删除
     *   (小智族只判开关版), 板型不会再因 0x68 变化, 这段随之删掉。 */
    if (s_det & (1u << HW_RTC)) return;
    s_det |= (1u << HW_RTC);
    s_en  |= (1u << HW_RTC);              /* 首次认出 ⇒ 默认启用 */
    cfg_set_masks();                      /* det+en 一次事务 */
    ESP_LOGW(TAG, "时间芯片: svc_rtc 回填检测位(0x68) ⇒ det=0x%02X en=0x%02X (硬件管理可见)",
             s_det, s_en);
}
bool hw_cfg_detected(hw_id_t id) { return (s_det >> id) & 1u; }
bool hw_cfg_enabled(hw_id_t id)  { return (s_en  >> id) & 1u; }

void hw_cfg_set_enabled(hw_id_t id, bool on) {
    if (id == HW_TOUCH && !on) return;          /* ★核心项不允许关闭 */
    if (on) s_en |=  (1u << id); else s_en &= ~(1u << id);
    /* GPS 的"开机恢复开关"和 en_mask 属于同一动作 ⇒ 一次事务落盘（原来 2 次） */
    svc_cfg_txn_t t;
    if (svc_cfg_begin(&t, NS) != ESP_OK) return;
    if (id == HW_GPS) svc_cfg_put_u8(&t, "gps_on", on ? 1 : 0);
    svc_cfg_put_u8(&t, "en_mask", s_en);
    svc_cfg_commit(&t);
}

/* ---------- GPS 选装件的一次性识别 ----------
 * linit 2026-10-20 定: **只在写完固件的第一次开机识别一次**, 不是每次重启都探。
 *   第一次(或换固件后): gps_probed=0 → 上层后台探一次 → 探到就开, 探不到就记"未识别";
 *   之后再开机: gps_probed=1 → 一次都不探(不占启动时间, 也不碰 UART);
 *   要再试: 设置→硬件 里点 GPS 那一行 / 重新自检 ⇒ invalidate 后重探。 */
bool hw_cfg_gps_probed(void) { return cfg_get_u8("gps_probed", 0) != 0; }

void hw_cfg_set_gps_present(bool present) {
    /* ★ 2026-12-13: 本板没有 GPS 接口(①②b) ⇒ 一律不接受"识别到"的结论。
     *   顺手把 gps_probed 记成 1, 让任何探测路径都不再尝试。 */
    if (!board_pins_get()->cap_gps) {
        if (!hw_cfg_gps_probed()) cfg_set_gps_state(1, 0);
        ESP_LOGI(TAG, "本板设计上无 GPS 接口 ⇒ 忽略 GPS 识别结果");
        return;
    }
    if (present) {
        s_det |=  (1u << HW_GPS);
        s_en  |=  (1u << HW_GPS);
    } else {
        s_det &= (uint8_t)~(1u << HW_GPS);
        s_en  &= (uint8_t)~(1u << HW_GPS);
    }
    cfg_set_gps_state(1, present ? 1 : 0);   /* probed + gps_on + det/en 一次事务 */
    ESP_LOGW(TAG, "GPS 识别结果: %s (det=0x%02X en=0x%02X)",
             present ? "识别到, 已启用" : "未识别, 以后不再自动尝试", s_det, s_en);
}

void hw_cfg_gps_invalidate(void) {
    if (!board_pins_get()->cap_gps) {         /* 无接口的板不许"重新识别" */
        ESP_LOGI(TAG, "本板设计上无 GPS 接口 ⇒ 忽略重新识别请求");
        return;
    }
    s_det &= (uint8_t)~(1u << HW_GPS);
    s_en  &= (uint8_t)~(1u << HW_GPS);
    cfg_set_gps_state(0, -1);                /* gps_on 不动; 三个键一次事务 */
    ESP_LOGW(TAG, "GPS 识别结果已清除 ⇒ 下次开机/手动点选时重新识别");
}

/* 由 NVS en_mask + det 算出最终 s_en (含触摸强制开、GPS 选装开关) —— 三处入口共用 */
static void apply_en_mask(uint8_t en_raw)
{
    /* ★★★ 2026-11-23 修正: 原来这里写 `s_det &= ~(1u << HW_GPS)`, 把 GPS 的存在位
     *   每次开机都抹掉 —— 后果是 set_gps_present(true) 刚落盘的 det 位活不过一次重启,
     *   hw_cfg_detected(HW_GPS) 恒为 0 ⇒ ① 硬件管理永远显示"未检测到"(哪怕模块好好睡着);
     *   ② main 每次都走"未探测/待识别"分支, GPS 永远在重探。
     *   现在 GPS 位的**唯一写入点**是 hw_cfg_set_gps_present()(探测结论), 这里必须保留;
     *   下面只按 gps_on 决定 en, 不动 det。旧档里"猜有"的 GPS 位已由 HWCFG_VER 升级清过一次,
     *   且 hw_cfg_gps_invalidate() 也会把两位一起清, 不存在历史脏位。 */
    /* ★ 2026-12-13: RTC 印记只在"本板有 RTC 能力"时生效 —— 否则又会把能力位裁掉的位加回来。 */
    if (board_pins_get()->cap_rtc && cfg_get_u8("rtc_ever", 0))
        s_det |= (1u << HW_RTC);   /* 时钟认到过一次就永久保留 */
    s_en = (en_raw == 0xFF) ? s_det : (uint8_t)(en_raw & s_det);
    if (s_det & (1u << HW_TOUCH)) s_en |= (1u << HW_TOUCH);   /* 触摸是核心项, 必开 */
    /* ★★★ 2026-10-25 linit「GPS 默认和其他模块一样, 第一次启动检测一次, 不要默认关闭」:
     *   原来 gps_on 默认 0 ⇒ 出厂/首次开机就是"关", 只有那次检测恰好成功才变开。
     *   现在改成: **没探过 ⇒ 先按"开"处理**(等那一次检测下结论);
     *   探过且未识别(gps_on 已被写成 0) ⇒ 保持关, 以后不再自动尝试。
     * ★ 2026-11-23: en 必须以 det 为前提 —— 没装/没探到时 gps_on 残留的 1 不能把 en 打开,
     *   否则硬件管理会出现 "GPS:未检测到(开)" 这种自相矛盾的行。 */
    uint8_t gps_def = hw_cfg_gps_probed() ? 0 : 1;
    if ((s_det & (1u << HW_GPS)) && cfg_get_u8("gps_on", gps_def))
        s_en |= (1u << HW_GPS);
    else
        s_en &= (uint8_t)~(1u << HW_GPS);

    /* ★ 2026-11-29 NVS 规范化: 这里原来**每次开机都写 2 个键(2 次 commit)**，
     *   而绝大多数开机 det/en 根本没变 —— 纯属白擦 flash 页。
     *   现在先比存档: 有变化才批量写(1 次 commit), 没变化 0 次事务。 */
    uint8_t det_prev = cfg_get_u8("det_mask", 0xFF);
    if (s_det != det_prev || s_en != en_raw) cfg_set_masks();
}

/* ==================== 触摸/音频 自适应轮询 ====================
 * linit 2026-10-22 定: 开机识别不到触摸 ⇒ **每 10 秒换一个目标**反复试,
 *   屏幕给出提示, 直到命中为止 (命中即落盘 + 重启, 重启后按新结果固定死)。
 *
 * ⛔ 只探"当前板型自己的引脚组", 绝不跨板探测 ——
 *   小智板上 GPIO7=LCD DC、GPIO11=LCD CS; 标准/微雪板上 GPIO5=LCD DC。
 *   跨板探测会把这些脚临时改成 I2C, 探测完 `gpio_reset_pin()` 归还成输入,
 *   LCD 驱动不会重配 ⇒ **屏幕直接花掉**。所以这里的目标只有:
 *     ① 本板触摸组 (bp->tp_sda/scl/rst)
 *     ② codec 38/47 (小智)
 *     ③ codec 13/14 (微雪)
 *   换到"另一种板型的屏"这种情形, 说明 LCD 引脚本来就不对(屏幕不亮),
 *   得靠设置里的"重新自检", 不在这里轮询。 */

int hw_cfg_probe_fingerprint(int which)
{
    uint8_t a = 0;
    switch (which) {
    case 0:   /* 小智一体版: 音频 codec ES8311 在 38/47 */
        return probe_es8311(38, 47) ? 1 : 0;
    case 1:   /* 微雪原版: 音频 codec ES8311 在 13/14 */
        return probe_es8311(13, 14) ? 1 : 0;
    case 2: { /* 标准扩展版: 没有音频 I2C, 只能靠触摸 15/7/2 */
        const board_pins_t *bp = board_pins_get();
        if (pins_hit_spi(15, 7, 2)) { ESP_LOGW(TAG, "目标2(15/7/2) 撞 LCD SPI 脚 ⇒ 跳过"); return 0; }
        gpio_save_t dc, cs, rst;
        gpio_save(&dc,  bp->lcd_dc);
        gpio_save(&cs,  bp->lcd_cs);
        gpio_save(&rst, bp->lcd_rst);
        int hit = probe_touch_twice(15, 7, 2, &a) ? 1 : 0;
        gpio_restore(&dc); gpio_restore(&cs); gpio_restore(&rst);   /* ★ 把 LCD 脚还回去 */
        return hit;
    }
    }
    return 0;
}

void hw_cfg_adapt_commit(int which)
{
    int nb;
    const char *desc;

    /* ★ 2026-12-13 硬闸: 板型已确认就不许被识别轮询改写。
     *   (正常流程下识别轮询只在"没存档"时启动, 这里是防御 —— 避免任何调用方
     *    在已确认的板子上把版本改错。) */
    if (s_locked) {
        ESP_LOGE(TAG, "板型已确认(%s) ⇒ 拒绝自适应提交(which=%d)",
                 hw_cfg_board_name(), which);
        return;
    }

    if (which == 0)      { nb = HW_BOARD_XIAOZHI_SW; desc = "音频 38/47"; }
    else if (which == 1) { nb = HW_BOARD_WEIXUE;  desc = "音频 13/14"; }
    else if (which == 2) { nb = HW_BOARD_STD;     desc = "触摸 15/7"; }
    else return;

    s_board = nb;
    hw_cfg_board_apply();                 /* 先应用板型, scan 才会用对的触摸引脚 */
    s_det = scan_peripherals(nb);         /* ★ 触摸位一律以**实测**为准 */
    sanitize_det_by_caps();
    s_locked = true;                      /* ★ 识别成功 = 板型确认, 从此不再自适应 */
    /* ⛔ 2026-10-22: 原来这里 `if (touch) s_det |= HW_TOUCH` 强行置位 ——
     *   which==2 时板型刚切成标准版, scan 探的就是 15/7, 刚探到才走到这里, 自然置位;
     *   强行置位只会在"探不到"时把假话写进存档, 下次开机就再也不实测了。删掉。 */

    /* ★ 2026-11-29: 三个键属于同一次"固化板型"动作 ⇒ 一次事务（原来 4 次） */
    {
        svc_cfg_txn_t t;
        if (svc_cfg_begin(&t, NS) == ESP_OK) {
            svc_cfg_put_u8(&t, "board_id", (uint8_t)nb);
            svc_cfg_put_u8(&t, "det_mask", s_det);
            svc_cfg_put_u8(&t, "en_mask",  0xFF);
            svc_cfg_commit(&t);
        }
    }
    ESP_LOGW(TAG, "识别命中: %s ⇒ 板型 %s det=0x%02X ⇒ 确认并锁定, 重启生效",
             desc, hw_cfg_board_name(), s_det);
    vTaskDelay(pdMS_TO_TICKS(400));
    esp_restart();                        /* 不返回 */
}

/* 设置页「重新自检」: 唯一可以重探的入口（用户改线/补焊硬件后才需要）。
 * ★ 2026-12-13: 这是**唯一**解锁板型的地方 —— 先解锁, 再探一次, 探完立即重新锁定。 */
void hw_cfg_rescan(void) {
    uint8_t old = (uint8_t)s_board;
    s_locked = false;                             /* 临时解锁: 允许这一次识别 */
    int b = detect_board();
    if (b < 0) b = s_board;                       /* 探不到 ⇒ 保持当前板型(不变砖) */
    bool board_changed = (b != old);
    if (board_changed) ESP_LOGW(TAG, "重新自检: 板型 %u→%d", old, b);
    s_board  = b;
    s_locked = true;                              /* 探完立刻锁定, 不许后续再自动换 */
    /* ★ 2026-11-29: 板型 + GPS 待识别一次落盘（换了板才重置 en_mask）。 */
    {
        svc_cfg_txn_t t;
        if (svc_cfg_begin(&t, NS) == ESP_OK) {
            svc_cfg_put_u8(&t, "board_id",   (uint8_t)s_board);
            svc_cfg_put_u8(&t, "gps_probed", 0);   /* GPS 选装件重探一次 */
            if (board_changed) svc_cfg_put_u8(&t, "en_mask", 0xFF);  /* 旧掩码无意义 */
            svc_cfg_commit(&t);
        }
    }
    hw_cfg_board_apply();                         /* 把新引脚表下发给 board_pins */
    s_det = scan_peripherals(s_board);
    sanitize_det_by_caps();
    cfg_set_masks();                              /* det 实测结果 + 当前 en 一次事务 */

    uint8_t en = cfg_get_u8("en_mask", 0xFF);
    apply_en_mask(en);
    ESP_LOGW(TAG, "重新自检: board=%s det=0x%02X en=0x%02X",
             hw_cfg_board_name(), s_det, s_en);
}

int hw_cfg_init(void) {
    /* ★★★ 配置版本校验: 固件里的 HWCFG_VER 与 NVS 存的不一致 ⇒ 旧存档一律作废。
     *   这样"刷固件"绝不会再让触摸/按键行为变样(旧 en_mask 会被重置为默认)。 */
    uint8_t nvs_ver = cfg_get_u8("cfg_ver", 0);
    if (nvs_ver != HWCFG_VER) {
        /* ★ 2026-11-29: 三个键一次事务（原来 3 次 commit） */
        svc_cfg_txn_t t;
        if (svc_cfg_begin(&t, NS) == ESP_OK) {
            svc_cfg_put_u8(&t, "en_mask", 0xFF);   /* 清掉可能误关核心项的旧掩码 */
            svc_cfg_put_u8(&t, "cfg_ver", HWCFG_VER);
            /* ★ 换了固件 = "第一次写入固件" ⇒ GPS 允许重新识别一次 (见 hw_cfg_gps_probed) */
            svc_cfg_put_u8(&t, "gps_probed", 0);
            svc_cfg_commit(&t);
        }
        ESP_LOGW(TAG, "配置版本 %u→%u ⇒ 已重置旧存档(en_mask, GPS 待重新识别)", nvs_ver, HWCFG_VER);
    }

    /* ★★★ 板型识别 (linit 2026-10-22 定稿):
     *   识别链: 音频 38/47 → 小智 | 音频 13/14 → 微雪 | 触摸 15/7 → 标准
     *   ① 存档里已识别过 ⇒ **0 次 I2C 访问**, 直接固定死 (以后启动永不识别)
     *   ② 没存档 ⇒ 识别一次; 命中就把 board_id + det_mask **永久保存**
     *   ③ 全都没命中 ⇒ 不落盘、不进系统, 由 main 进"识别轮询界面" (3 轮后等断电重启) */
    uint8_t id_saved  = cfg_get_u8("board_id", 0xFF);
    uint8_t det_saved = cfg_get_u8("det_mask", 0xFF);
    /* ★ 2026-12-13 修: 原来是 `<= HW_BOARD_STD(2)`, 把 **微雪触摸版(4) 判成"没存过"**,
     *   于是每次开机都重新识别一遍(它和微雪原版共用 codec 13/14, 稍有抖动就会
     *   在 ②/②b 之间来回跳)。合法板型就是四个 0..4。 */
    bool have_id  = (id_saved <= HW_BOARD_WEIXUE_TP);
    bool have_det = ((det_saved & 0x7Fu) != 0);   /* 0/0xFF = 没存过 (det 恒含 SD|BAT|VIB) */

    if (have_id && have_det) {
        s_board  = (int)id_saved;
        s_det    = det_saved;
        s_locked = true;                 /* ★ 板型已确认 ⇒ 本次开机及以后都不再识别 */
        hw_cfg_board_apply();
        sanitize_det_by_caps();          /* 能力位裁剪 (无触摸/无 GPS 的板清掉历史脏位) */
        ESP_LOGW(TAG, "板型已确认: %s det=0x%02X ⇒ 锁定 (不再自动识别/切换)",
                 hw_cfg_board_name(), s_det);

        /* ★★★ 2026-10-22 linit: **板型固化 ≠ 触摸固化**。
         *   触摸位每次开机都必须实测, 不能拿存档当真 ——
         *   存档里的触摸位可能是"上一块屏探到过"留下的 (换屏/换线/虚焊后就变成假话),
         *   固件信了它就直接让触摸驱动去初始化 ⇒ 驱动对着不存在的芯片初始化失败,
         *   表现就是"触摸完全没反应", 而且**永远不会自愈** (下次开机还是信存档)。
         *   ⛔ 只探本板触摸组, 绝不跨板。 */
        {
            const board_pins_t *bp = board_pins_get();
            if (!bp->cap_touch) {
                /* ★ 2026-12-13: 无触摸的板(微雪原版)一个脚都不碰: 既不探, 也不判"缺失",
                 *   det 位已由 sanitize_det_by_caps() 裁掉。 */
                ESP_LOGI(TAG, "%s: 设计上无触摸 ⇒ 不探测", bp->name);
            } else if (s_det & (1u << HW_TOUCH)) {
                /* ★★★ 2026-10-27 linit: "第一次启动检测正常过后就没必要再检测"。
                 *   存档已记录有触摸 ⇒ **0 次 I2C 探测**, 每次开机省约 160ms。
                 *   存档不可信的风险交给下层兜底: 触摸驱动 init 失败时 main 会调
                 *   hw_cfg_touch_mark_missing() 起后台补探 —— 和原来一样能自愈,
                 *   但正常机器不再为"可能坏"付每次 160ms 的代价。 */
                ESP_LOGD(TAG, "触摸: 存档已记录 ⇒ 跳过开机探测 (省 ~160ms)");
            } else {
                /* 存档里没有触摸位: 可能真是"补焊/换屏后第一次开机", 实测一次 */
                uint8_t a = 0;
                bool tp_ok = (bp->tp_sda >= 0 && bp->tp_scl >= 0 &&
                              probe_touch_on(bp->tp_sda, bp->tp_scl, bp->tp_rst, &a));
                if (tp_ok) {
                    s_det |= (1u << HW_TOUCH);
                    cfg_set_u8("det_mask", s_det);
                    ESP_LOGW(TAG, "触摸检测: 命中 0x%02X (SDA=%d SCL=%d) ⇒ 启用触摸",
                             a, bp->tp_sda, bp->tp_scl);
                } else {
                    s_touch_missing = true;       /* ★ main 起后台补探任务 */
                    ESP_LOGW(TAG, "触摸检测: SDA=%d SCL=%d RST=%d 无应答 ⇒ 本次不启用, 后台继续重试",
                             bp->tp_sda, bp->tp_scl, bp->tp_rst);
                }
            }
        }
        /* 时间芯片: 老存档没有这一位(旧固件) 或 芯片是后焊的 ⇒ 补探一次(几 ms)。
         *   探到就把 det 位补上并落盘, 以后开机不再探。
         *   ★ 2026-12-13: 按板型选地址 —— ①③ 是 DS3231(0x68), ②②b 是 PCF85063A(0x51)。
         *   无 RTC 能力的板不探。 */
        const board_pins_t *bp_rtc = board_pins_get();
        if (bp_rtc->cap_rtc && bp_rtc->rtc_addr > 0 && !(s_det & (1u << HW_RTC))) {
            /* ★ 2026-12-02「只探一次」: 有 rtc_ever 印记 ⇒ 直接置位, 不再重复探测。
             *   没有印记时补探一次(后焊芯片 / 首开机总线未就绪的场景)。 */
            if (cfg_get_u8("rtc_ever", 0)) {
                s_det |= (1u << HW_RTC);
                cfg_set_u8("det_mask", s_det);
                ESP_LOGW(TAG, "%s 有 RTC 印记 ⇒ 直接启用时钟(不重复探测)", bp_rtc->name);
            } else if (bp_rtc->tp_sda >= 0 && bp_rtc->tp_scl >= 0 &&
                       probe_addr(bp_rtc->tp_sda, bp_rtc->tp_scl, (uint8_t)bp_rtc->rtc_addr)) {
                s_det |= (1u << HW_RTC);
                cfg_set_u8("det_mask", s_det);
                ESP_LOGW(TAG, "时间芯片检测: 命中 0x%02X ⇒ 启用自动校时", bp_rtc->rtc_addr);
            } else {
                /* ★ 2026-11-22 linit: **首次就没探到 ⇒ 关闭时钟**, 不再反复尝试。
                 *   det 位缺席 ⇒ en 位也算不出来 ⇒ svc_rtc 不启动、不校时、设置页显示未检测。
                 *   芯片若真的是后焊的: 先焊好再「设置→硬件→重新自检」即恢复。 */
                ESP_LOGW(TAG, "未检测到时钟芯片(0x%02X) ⇒ 时钟功能关闭 (后焊请重新自检)",
                         bp_rtc->rtc_addr);
            }
        }
    } else {
        int b = detect_board();
        if (b < 0) {
            s_board = have_id ? (int)id_saved : HW_BOARD_XIAOZHI;
            s_det   = 0;
            s_locked = false;                  /* ★ 没确认 ⇒ 允许识别轮询继续试 */
            hw_cfg_board_apply();
            s_identify_failed = true;          /* ★ 让 main 进识别轮询界面 */
            ESP_LOGW(TAG, "硬件指纹全部未命中 ⇒ 等待识别 (不进系统)");
        } else {
            s_board = b;
            hw_cfg_board_apply();              /* 先应用板型, scan 才会用对的触摸引脚 */
            s_det = scan_peripherals(b);
            sanitize_det_by_caps();
            s_locked = true;                   /* ★ 首次识别成功 ⇒ 从此锁定 */
            /* ★ 2026-11-29: 三个键一次事务（原来 3 次 commit，只在首次识别时发生） */
            svc_cfg_txn_t t;
            if (svc_cfg_begin(&t, NS) == ESP_OK) {
                svc_cfg_put_u8(&t, "board_id", (uint8_t)s_board);
                svc_cfg_put_u8(&t, "det_mask", s_det);
                svc_cfg_commit(&t);
            }
            ESP_LOGW(TAG, "首次识别并永久保存: %s det=0x%02X ⇒ 以后开机不再识别",
                     hw_cfg_board_name(), s_det);
        }
    }

    uint8_t en = cfg_get_u8("en_mask", 0xFF);
    apply_en_mask(en);
    ESP_LOGW(TAG, "HW: board=%s det=0x%02X en=0x%02X (触摸核心已保护, GPS=%s)",
             hw_cfg_board_name(), s_det, s_en,
             (s_en & (1u << HW_GPS)) ? "已启用" : "未识别/已关");

    /* ★★★ 2026-10-22 修 "首次开机触摸不能用, 重启一次才好":
     *   识别阶段用的是**新版 i2c_master** 驱动临时建总线 (i2c_new_master_bus)，
     *   而当时触摸驱动和 codec 用的是**旧版 i2c_driver_install**。新驱动的端口状态
     *   会让紧接着的旧式 install 失败 ⇒ 触摸 init 直接返回 NONE。
     *   重启时存档已有 det/板型, **不再走识别** ⇒ 端口干净 ⇒ 触摸正常。
     *   ★ 2026-11-29: 旧驱动已全部迁走（触摸/codec 都改新驱动，总线由 drivers/bus_i2c
     *   登记），这类"新旧驱动抢端口"的隐患从结构上消失；本段保留为历史记录。 */
    /* ★★★ 2026-10-27 根因修复 (删除原来的 i2c_driver_delete(I2C_NUM_0/1) 两行):
     *
     * 【症状】每次开机两条 `E i2c: i2c_driver_delete(484): i2c driver install error`
     * 【直接原因】该报错出自 IDF `i2c_driver_delete()` 里的
     *     ESP_RETURN_ON_FALSE(p_i2c_obj[port] != NULL, ...)
     *   ⇒ 意思是"这个端口**从没装过旧版 i2c 驱动**", 却去删它。
     * 【为什么装了却没东西可删】识别阶段探总线用的是**新版**驱动
     *   `i2c_new_master_bus()`/`i2c_del_master_bus()`, 端口的所有权由新版驱动自己管;
     *   旧版 `i2c_driver_delete()` 既看不到新版的残留, 也释放不了它 —— 调用必然失败。
     * 【为什么可以删掉】两条探测路径都已经在结尾用 `i2c_del_master_bus()` 释放端口:
     *     probe_addr()      → hw_cfg.c 顶部, 探完立刻 del
     *     probe_touch_on()  → 探完立刻 del
     *   端口本来就是干净的, 这里再"清残留"属于重复动作, 且动作本身无效。
     *   2026-10-22 当初加这两行, 是因为那次真凶(触摸驱动 install 失败)被误判成"端口有残留";
     *   实际真凶是 `probe_touch_on()` 少了 RST 上电时序(已在同一次提交里补上)。
     * 【验证】删掉后模拟器实测: 触摸驱动 809ms 正常认到 GT911、E 级日志 0 条。
     *   ⚠ 若将来新版总线某条路径漏了 i2c_del_master_bus(), 症状会是"触摸 init 失败",
     *     而不是这两条 E —— 到那时该修的是那条路径的释放, 不是在这里补删除。 */


    return s_board;
}

/* 手动指定板型 (飞线/无指纹时用): 落盘 + 立即下发引脚表, 外设需重启才完全生效 */
void hw_cfg_set_board(int id)
{
    if (id < HW_BOARD_XIAOZHI || id > HW_BOARD_WEIXUE_TP) return;
    bool changed = (id != s_board);
    s_board  = id;
    s_locked = true;          /* ★ 手动指定 = 板型确认, 以后开机不再自动识别 */
    /* ★ 2026-10-22: 手动指定 = 用户已经知道板型 ⇒ 以后开机**不要再自动轮询/改板型**,
     *   哪怕触摸探不到也直接启动 (否则会卡在适配界面出不来)。
     *   要恢复自动识别: 设置 → 硬件管理 → 重新自检 (hw_cfg_rescan 是唯一解锁入口)。 */
    hw_cfg_board_apply();
    s_det = scan_peripherals(s_board);
    sanitize_det_by_caps();

    /* ★ 2026-12-02 NVS 合并: 这四个键**同属一次"换板型"动作**, 一次事务落盘;
     *   换板才清 en_mask, 旧行为照旧。 */
    uint8_t en_raw = changed ? 0xFF : cfg_get_u8("en_mask", 0xFF);
    apply_en_mask(en_raw);                       /* 掩码随新板型重算 */
    svc_cfg_txn_t t;
    if (svc_cfg_begin(&t, NS) == ESP_OK) {
        if (changed) svc_cfg_put_u8(&t, "en_mask", 0xFF);   /* 换板: 旧逐项掩码作废 */
        svc_cfg_put_u8(&t, "board_id", (uint8_t)id);
        svc_cfg_put_u8(&t, "det_mask", s_det);
        svc_cfg_commit(&t);
    }
    ESP_LOGW(TAG, "手动指定板型: %s det=0x%02X en=0x%02X (确认并锁定, 重启后完全生效)",
             hw_cfg_board_name(), s_det, s_en);
}

bool hw_cfg_identify_failed(void) { return s_identify_failed; }
bool hw_cfg_touch_missing(void)   { return s_touch_missing; }

/* 后台补探的结果回写 (main 的补探任务调用):
 *   present=true  ⇒ 置触摸位 + 落盘 (触摸驱动由调用方 touch_panel_* 真正拉起)
 *   present=false ⇒ 什么都不做, 继续等下一轮 */
void hw_cfg_touch_commit(bool present)
{
    if (!present) return;
    if (!board_pins_get()->cap_touch) {       /* 无触摸的板不接受补探结论 */
        ESP_LOGI(TAG, "本板设计上无触摸 ⇒ 忽略补探结论");
        return;
    }
    s_touch_missing = false;
    s_det |=  (1u << HW_TOUCH);
    s_en  |=  (1u << HW_TOUCH);
    cfg_set_u8("det_mask", s_det);
    cfg_set_u8("en_mask",  s_en);
    ESP_LOGW(TAG, "触摸补探成功 ⇒ 已启用并落盘 (det=0x%02X en=0x%02X)", s_det, s_en);
}

/* ★ 2026-10-27: 开机不再靠 I2C 探测判触摸(存档即信), 改由**触摸驱动自己的 init 结果**
 *   兜底 —— 驱动 init 失败说明真没屏/排线断, 这里置 missing 让 main 起后台补探。
 *   不撤销存档位: 一次 init 失败可能只是上电时序抖动, 下次开机能自愈;
 *   真坏了补探也会一直失败, 行为和以前一致。 */
void hw_cfg_touch_mark_missing(void)
{
    s_touch_missing = true;
    ESP_LOGW(TAG, "触摸: 存档已记录但驱动 init 失败 ⇒ 起后台补探 (不撤销存档位)");
}

void hw_cfg_board_apply(void) {
    /* hw_cfg 的板型枚举与 board_id_t 数值一致（0/1/2/3）⇒ 直接映射 */
    board_id_t id = (s_board == HW_BOARD_WEIXUE)     ? BOARD_ID_WEIXUE
                  : (s_board == HW_BOARD_WEIXUE_TP)  ? BOARD_ID_WEIXUE_TP
                  : (s_board == HW_BOARD_STD)        ? BOARD_ID_STD
                  : (s_board == HW_BOARD_XIAOZHI_SW) ? BOARD_ID_XIAOZHI_SW
                                                     : BOARD_ID_XIAOZHI;
    board_pins_set_id(id);
    ESP_LOGW(TAG, "已应用板型到 board_pins: %s", board_pins_get()->name);
    /* ★ 2026-12-12: 小智开关版拿到的就是这一套脚(Netlist_Schematic1_7):
     *   IO8=/INT(电源键状态), IO15=KILL(2954 要求常态高), IO43 只到排针, IO44=马达 IN。
     *   这里把 8/15 当输入读一次只为现场取证(不驱动); 43/44 由 motor_park 拉低(停马达)。 */
    if (id == BOARD_ID_XIAOZHI_SW) {
        /* ★ 2026-12-02: 马达停驻收敛到 board_pins_motor_park() —— 原来这里和
         *   safe_boot 各写一份, 改一处漏一处就会"复位到进桌面一直震"。 */
        board_pins_motor_park();
        static const int pins[2] = { 8, 15 };
        gpio_config_t io = {
            .pin_bit_mask = 0, .mode = GPIO_MODE_INPUT, .pull_up_en = 0,
            .pull_down_en = 0, .intr_type = GPIO_INTR_DISABLE,
        };
        int lv[4];
        for (int i = 0; i < 2; i++) io.pin_bit_mask |= (1ULL << pins[i]);
        gpio_config(&io);
        for (int i = 0; i < 2; i++) lv[i] = gpio_get_level((gpio_num_t)pins[i]);
        ESP_LOGW(TAG, "电源脚电平: IO8=%d IO15=%d (43/44 已拉低=马达停)", lv[0], lv[1]);
    }
}
