/* ============================================================================
 * power_mgr.c — 系统电源管理: 深睡/关机的唯一实现
 *
 * 从 components/ui/wallpapers/sleep.c 整体迁出 (2026-10-28, 第 5 阶段 Step 3)。
 * **代码与注释逐行照搬, 关闭顺序 / 延时 / 判断条件一字未改** —— 这条路径上每
 * 一条注释都是一次实测换来的, 迁移时不允许"顺手优化"。
 *
 * 本文件负责: 停射频 → 关音频 → GPS 停靠 → 卸 SD/关触摸/关屏 → 唤醒源与引脚
 * hold → 电源域 → 降频 → 屏 deinit → 引脚隔离 → 诊断汇总 → esp_deep_sleep_start()。
 * 不负责: 关机画面(UI 层刷白后调本模块) / 电池统计(power_stat 通过 pre_sleep 钩子)。
 * ==========================================================================*/
#include <stdbool.h>
#include <stdio.h>        /* printf/fflush: 断电前把关断证据挤出串口 */
#include "board_pins.h"   /* ★按键/功放引脚唯一真相源 */
/* 功放使能脚: 关机时无板型上下文(且可能在深睡前), 这里用常量兜底;
 * 与 board_pins 表里各板型的 pa_pin 保持一致。 */
#define PM_PA_EN_GPIO 46
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/rtc_io.h"
   /* rtc_gpio_pullup_en: RTC 域上拉(深睡期间数字域掉电, 数字上拉会失效) */
#include "esp_attr.h"
#include "esp_pm.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_log.h"

#include "nv.h"     /* 复位历史落 NVS (供 remcon rst 取证) */
#include "power_mgr.h"
#include "ltc2954.h"     /* ★ 2026-11-13: LTC2954 硬件关机 (GPIO42 KILL / GPIO44 INT) */
#include "svc_rtc.h"     /* ★ 2026-11-20: 关机前把系统时间写回 DS3231MZ+ */
#include "svc_log.h"     /* ★ 2026-11-29: 关机/深睡前日志落盘 (svc_log_flush_once) */
#include "st7305.h"
#include "bt_manager.h"
#include "wifi_manager.h"
#include "touch_panel.h"    /* touch_panel_power_down() / touch_panel_sleep() */
#include "audio_player.h"   /* audio_pa_force_off(): 进深睡前关功放并 hold 低电平 */
#include "gps.h"            /* gps_boot_park(): 进深睡前把 GPS 送进 backup 待机 */
#include "driver/usb_serial_jtag.h"   /* usb_serial_jtag_driver_uninstall(): 深睡前关 USB 控制台 */
#include "sd_scan.h"        /* sd_unmount(): 深睡卸卡, 卡进 idle */

#define TAG "PWR"

/* 物理键: PWR(GPIO1) / KEY 左(GPIO18) / BOOT 右(GPIO0), 低电平按下。 */
#define PWR_KEY     (board_pins_get()->btn_pwr)   /* ★ 按板型表 */
#define KEY_LEFT    (board_pins_get()->btn_left)
#define KEY_RIGHT   (board_pins_get()->btn_right)

#define PWR_MASK       (1ULL << PWR_KEY)
/* 唤醒掩码 = PWR(GPIO1) + KEY 左(GPIO18)。**故意不含 GPIO0(BOOT 键)**:
 * 实测(2026-09-19) GPIO0 作为 EXT1 唤醒源时, 深睡瞬间电平保不住(strapping 脚, 板上无外部上拉;
 * 关机前数字读=1, 深睡时变低), ext1_status=0x1 → 关机后立刻自我唤醒,
 * 现象正是"休眠自动关机后 1 秒又回桌面"。GPIO0 在正常按键扫描里仍照常作 BOOT 键使用。
 * ⚠ 本宏现在只用于"开机时配置按键上拉"; 真正进深睡用的掩码是 wake_key_mask()。 */
#define ANY_KEY_MASK   (PWR_MASK | (1ULL << KEY_LEFT))
#define WAKE_LEVEL     ESP_EXT1_WAKEUP_ANY_LOW

#define KEY_RELEASE_WAIT_MS  3000   /* 等按键松开的最长时间(防卡死) */

/* 关机来源: 高 24 位 magic(掉电后 RTC 内存乱码 → 校验不通过), 低 8 位存来源。 */
#define ORIGIN_MAGIC   0x57000000u
#define ORIGIN_MASK    0xFFFFFF00u

RTC_NOINIT_ATTR static uint32_t s_off_origin;   /* 跨深睡保留的关机来源 */
static st7305_handle_t *s_lcd = NULL;
static void (*s_pre_sleep_hook)(void) = NULL;

/* ═══ 分阶段功耗诊断掩码 (2026-10-28, 任务书第五步) ═══
 * 默认 0x7F = 全部关闭 ⇒ **正式关机流程行为完全不变**。
 * 位: 0x01 屏 / 0x02 音频 / 0x04 SD / 0x08 触摸 / 0x10 GPS / 0x20 震动 / 0x40 引脚隔离
 * 用法: remcon `sleepstage 0x13` ⇒ 只关屏+音频+GPS, 其余外设保持原状, 立刻深睡。
 *       配合外接电流表, 就能逐项对账"到底是谁在耗电"。
 * ⚠ 默认值不能改: 正式关机必须全关。
 *
 * ★★★ 2026-10-28 补齐 (审查发现 0x20/0x40 只写在注释里, 代码里没有判断) ★★★
 *   现在每一位**只控制该阶段的硬件动作**, 关掉就必须真跳过, 不是只少打一行日志:
 *     0x01 屏      : st7305_sleep_in() + st7305_deinit()
 *     0x02 音频    : audio_player_sleep_for_off_early() + audio_player_sleep_for_off()
 *     0x04 SD      : sd_unmount() ×2 + 卸载后 SD 总线引脚(CLK低/CMD高/D0高)hold
 *     0x08 触摸    : touch_panel_power_down() + touch_panel_sleep()
 *     0x10 GPS     : gps_boot_park()(含 2 次重试) + gps_tx_hold_high()
 *     0x20 震动    : 震动脚钉低 + hold(禁浮空)
 *     0x40 引脚隔离: 未用脚关上下拉 + rtc_gpio_isolate
 *
 * ⚠ 没有掩码位的固定动作(所以 `sleepstage 0` 并不等于"真的什么都不关"):
 *     · bt_manager_disable() / wifi_manager_disable() —— 原设计里就没有射频位,
 *       任何档位都会执行。要单独测射频, 得先加一位(本次不动)。
 *
 * ⛔ 以下属于**睡眠安全必需**, 任何掩码都不能跳过(写死, 不受 mask 控制):
 *     · wait_keys_released()   —— 键还按着就睡会立刻自唤醒("关不掉")
 *     · wake_src_set()         —— EXT1 唤醒源, 跳了就永远叫不醒
 *     · wake_pins_hold()       —— 锁住唤醒键上拉, 否则深睡浮空→秒醒
 *     · RTC_PERIPH 供电域 ON   —— EXT1 唤醒依赖 RTC 域上拉
 *     · 诊断汇总后 150ms 延时  —— 让最后几行日志发出去, 否则取证全丢
 *     · esp_deep_sleep_start() —— 没有它就没有"关机"
 *   诊断掩码只用来分项测电流; 它**不能**造出一个"睡下去就醒不来"的组合。 */
static uint32_t s_stage_mask = 0x7F;
void power_mgr_set_stage(uint32_t m) { s_stage_mask = m & 0x7F; }
uint32_t power_mgr_get_stage(void) { return s_stage_mask; }

void power_mgr_set_pre_sleep_hook(void (*cb)(void)) { s_pre_sleep_hook = cb; }

/* 并发的第二次关机请求: 不重复跑流程, 直接永久阻塞 (关机路径不返回, 没有"返回"语义)。
 * ★ 2026-10-28 审查结论:
 *   · 调用点只有一个(main.c 的 power_off_ui), 但上游有三条路径 —— 手动关机(对话框回调)、
 *     自动关机(main 主循环 / 屏保到点)、remcon `shutdown`(独立任务), **确实可能来自不同任务**。
 *   · 正常路径 esp_deep_sleep_start() 不返回 ⇒ 标志**不需要也不能清**(清了就等于允许第二次)。
 *   · 异常返回(理论不可达, 见文件末尾)走软重启, 标志保持 true —— 重启后 RAM 全清。
 *   · 被拦下的任务 vTaskDelay(portMAX_DELAY): 不占 CPU、不持锁, 深睡/重启时随系统一起消失。 */
static bool s_off_entered = false;

/* ---- 唤醒键(GPIO)配置: 普通数字输入 + 上拉 ---- */
static void keys_config(uint64_t mask)
{
    const gpio_config_t cfg = {
        .pin_bit_mask = mask,
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&cfg);
    /* gpio_config 配的是**数字域**上拉: 深睡时数字域掉电 → 上拉失效 → 引脚浮空,
     * EXT1(ANY_LOW) 会把浮空误判成"按下" → 关机瞬间自我唤醒(现象: 关一下又回桌面)。
     * 官方 ext_wakeup.c 在 SOC_RTCIO_INPUT_OUTPUT_SUPPORTED 的芯片上正是补 RTC 域上拉。
     * 注: 只开 RTC 上拉(rtc_gpio_pullup_en)不动 IO_MUX, 数字读键不受影响;
     *     不要在这里调 rtc_gpio_init() —— 那会把 pad 路由到 RTC 功能, 数字读就断了。 */
    /* ★ 2026-11-21: 只对 RTC 脚(0..21)开 RTC 上拉。电源键脚现在接的是 LTC2954 的
     *   /INT(开漏输出) —— **必须靠上拉才能读到高电平**, 而深睡时数字域上拉会失效,
     *   所以这里对 RTC 域的补上拉不只是"防浮空误唤醒", 也是让 /INT 有确定电平的前提。 */
    if ((mask & PWR_MASK) && PWR_KEY >= 0 && PWR_KEY <= 21) rtc_gpio_pullup_en(PWR_KEY);
    if (mask & (1ULL << KEY_LEFT))   rtc_gpio_pullup_en(KEY_LEFT);
    if (mask & (1ULL << KEY_RIGHT))  rtc_gpio_pullup_en(KEY_RIGHT);
}

/* ---- 唤醒源设置(官方 ext_wakeup.c 写法): 先清空, 再注册 EXT1 掩码 ---- */
static void wake_src_set(uint64_t mask)
{
    keys_config(mask);
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    esp_err_t err = esp_sleep_enable_ext1_wakeup_io(mask, WAKE_LEVEL);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "EXT1 唤醒源设置失败: %s", esp_err_to_name(err));
    }
    /* EXT1 不在 IDF 的"自动保 RTC_PERIPH 供电"名单里(RTC_EXT0/RTC_GPIO 才自动开,
     * 见 sleep_modes.c), 不显式打开则该域掉电 → RTC 上拉失效 → 引脚浮空被误唤醒。
     * 代价是深睡电流略高, 对按键唤醒设备是必要开销。 */
    esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON);
}

/* ---- ★ 深睡期间"锁住唤醒键的当前配置" (2026-10-14 修"睡眠秒自醒") ----
 * 症状: 自动关机(掩码 GPIO1|GPIO4)一睡就醒; 手动关机(仅 GPIO1)能睡住。
 * 根因: `gpio_config()` 配的上拉属于**数字域**, 深睡时数字域掉电 → 上拉失效 → 引脚浮空;
 *       EXT1 是电平触发(ANY_LOW), 浮空脚被当成"按下" → 立刻自醒。
 *       GPIO1 浮空恰好落在高电平所以没事, GPIO4 浮空落在低电平 → 秒醒。
 *       (老板 LEFT=GPIO18 只是"运气好浮在高", 这坑一直在, 换到 GPIO4 才暴露。)
 * 官方手段 (IDF `driver/gpio.h`): `gpio_hold_en(pin)` 把该 pad 的**当前有效配置**(含上拉)锁存,
 *       再 `gpio_deep_sleep_hold_en()` 让锁存在**深睡期间**生效 ——
 *       原文: "the state of each pad holds is its active configuration (not pad's sleep configuration!)"。
 * ⛔ 不要用 `rtc_gpio_init()` 那条路: 它把 pad 切到 RTC 功能, 数字读键会失灵(0.7 踩过)。
 * 释放: 醒来后由 `app_board` 的 `gpio_hold_dis()` 统一解。 */
static void wake_pins_hold(uint64_t mask)
{
    if (mask & PWR_MASK)             gpio_hold_en(PWR_KEY);
    if (mask & (1ULL << KEY_LEFT))   gpio_hold_en(KEY_LEFT);
    if (mask & (1ULL << KEY_RIGHT))  gpio_hold_en(KEY_RIGHT);
    gpio_deep_sleep_hold_en();   /* 幂等; audio_pa_force_off() 也会调 */
}

/* ★ 深睡唤醒掩码（2026-11-20 linit，微雪专用「任意键唤醒」）
 *
 * 默认策略（2026-10-26 linit 定）：**只认 PWR**，其余键一律不作唤醒源。
 *
 * 微雪原版是唯一例外，原因是它的 PWR **不是 GPIO**（走电源锁存 IC U3/ECJ23001，
 * 长按断电由硬件完成），板子上可读的键只剩 KEY(GPIO18) 与 BOOT(GPIO0)。
 * 若仍只挂 PWR，实际只剩 GPIO18 能唤醒 ⇒ 按 BOOT 叫不醒，用户体感就是"有的键能开有的键不能"。
 * 所以微雪把两个键都加入掩码 ⇒ 任意键唤醒。
 *
 * ⚠ GPIO0 是 strapping 脚，历史踩过"深睡瞬间电平保不住 → 关机即自醒"（见 ANY_KEY_MASK 注释）。
 *   当时的现场没有 RTC 上拉/pad hold；现在 wake_src_set() 已补 rtc_gpio_pullup_en，
 *   wake_pins_hold() 已补 gpio_hold_en，隔离循环也把三个键列进白名单 —— 三重保护都在。
 *   仍有一个**硬件固有**限制：唤醒等于一次完整复位，复位瞬间若 BOOT 还按着，
 *   芯片会把 GPIO0=低 当成下载模式。用户侧"按一下即松"即可，固件无法代管。
 *
 * ⛔ 必须用运行时 board_pins_get()->id 判定（AGENTS §4：不许写 BOARD_IS_WEIXUE 编译期分支）。 */
/* ★ 2026-11-21 定案: 电源键(=LTC2954 的 /INT)接回 GPIO1, 是 RTC 脚, 唤醒正常。
 *   IS_RTC_PIN 不再是为了绕开"44 不能唤醒"的临时补丁, 而是**防御性过滤**:
 *   EXT1 只认 0~21, 万一以后某块板把按键放到非 RTC 脚, 宁可少一个唤醒源,
 *   也不能让 esp_sleep_enable_ext1_wakeup_io 返回错误(那会深睡后再也按不醒)。 */
#define IS_RTC_PIN(p)   ((p) >= 0 && (p) <= 21)

static uint64_t wake_key_mask(void)
{
    const board_pins_t *bp = board_pins_get();
    uint64_t m = 0;
    if (bp && IS_RTC_PIN(bp->btn_pwr)) m |= (1ULL << bp->btn_pwr);
    if (bp && bp->id == BOARD_ID_WEIXUE) {
        if (IS_RTC_PIN(bp->btn_left))  m |= (1ULL << bp->btn_left);
        if (IS_RTC_PIN(bp->btn_right)) m |= (1ULL << bp->btn_right);
    }
    if (m == 0 && bp) {          /* PWR 不在 RTC 脚 ⇒ 退到左右键, 至少能用物理键唤醒 */
        if (IS_RTC_PIN(bp->btn_left))  m |= (1ULL << bp->btn_left);
        if (IS_RTC_PIN(bp->btn_right)) m |= (1ULL << bp->btn_right);
    }
    return m;
}

/* 掩码内是否有键正被按住 */
static bool any_key_down(uint64_t mask)
{
    if ((mask & PWR_MASK)                && gpio_get_level(PWR_KEY)   == 0) return true;
    if ((mask & (1ULL << KEY_LEFT))      && gpio_get_level(KEY_LEFT)  == 0) return true;
    if ((mask & (1ULL << KEY_RIGHT))     && gpio_get_level(KEY_RIGHT) == 0) return true;
    return false;
}

/* 等唤醒键全部松开。EXT1 是电平触发: 键还按着就睡会立刻自醒 → 看起来"关不掉"。
 * 只在深睡**前**调用(此时 flash 缓存还在, 可以正常 vTaskDelay)。 */
static void wait_keys_released(uint64_t mask)
{
    uint32_t t0 = (uint32_t)(esp_timer_get_time() / 1000);
    while (any_key_down(mask)) {
        if ((uint32_t)(esp_timer_get_time() / 1000) - t0 > KEY_RELEASE_WAIT_MS) break;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * ★★★ 2026-11-23 根因修复: EXT1 唤醒源**只在真正要深睡时注册**, 不再开机常驻 ★★★
 *
 * 症状(两次现场一致): 屏保/空闲一段时间后, GPIO0(返回) 与 GPIO4(确认) **同时**恒读 0,
 *   两键状态机停 LONG_FIRED → 误发 BACK / BT_SEARCH / HOME; 重配 GPIO 后立刻恢复;
 *   期间 GPIO44(PWR) 一切正常。整组"只有 0/4 两根 RTC 域脚"一起坏 —— 这不是内存破坏
 *   能造成的形态(随机踩内存不会精确命中同一对 RTC 脚), 而是**这两根 pad 被整体搬走了**。
 *
 * 实际影响路径(逐环可查, 全部在 IDF 源码里):
 *   ① `wake_key_mask()` 在本板(小智, btn_pwr=GPIO44 不在 RTC 域)退化为 {GPIO0, GPIO4}
 *      ⇒ 这两个"按键"同时也是 EXT1 唤醒脚。
 *   ② 原来 `power_mgr_pin_init()` 在**开机**就 `wake_src_set()` ⇒
 *      `esp_sleep_enable_ext1_wakeup_io({0,4}, ANY_LOW)` 把 `RTC_EXT1_TRIG_EN` 写进
 *      `s_config.wakeup_triggers` 并**常驻整个运行期**。
 *   ③ 屏保档 `wallpapers.c` 无条件 `esp_pm_configure(light_sleep_enable=true)`,
 *      空闲时 tickless idle 真的会睡 ⇒ `esp_light_sleep_start()`
 *      → `esp_sleep_start()`(sleep_modes.c:997)
 *      → `if (wakeup_triggers & RTC_EXT1_TRIG_EN) ext1_wakeup_prepare();`
 *      ⇒ `ext1_wakeup_prepare()` 对掩码内 RTC pad 执行
 *            rtcio_hal_function_select(rtc_pin, RTCIO_LL_FUNC_RTC);   // 置 MUX_SEL
 *            rtcio_hal_iomux_func_sel(rtc_pin, RTCIO_LL_PIN_FUNC);
 *            rtcio_hal_input_enable(rtc_pin);
 *        IDF 源码原注释(esp_hal_gpio/esp32s3/rtc_io_ll.h):
 *            "0: GPIO connected to digital GPIO module. 1: GPIO connected to analog RTC module."
 *      ⇒ pad 被接到**模拟 RTC 模块**, 数字 GPIO 模块与它断开, `gpio_get_level()` 恒 0。
 *   ④ 醒来后 **没有任何代码把它切回数字域** ——
 *      `esp_light_sleep_inner()` 只恢复 vddsdio 与 flash 等待时间,
 *      `esp_sleep_start()` 只恢复 CPU 频率 / UART / misc 模块;
 *      把 pad 切回数字域的 `rtc_gpio_deinit()` 运行期**无人调用**。
 *   ⑤ 于是两键恒 0 直到按键自愈(内部 `gpio_config()` → IDF 的 `rtc_gpio_deinit()`)把它救回来
 *      —— 这正是现场"重配 GPIO 后两键恢复"的机理, 也说明自愈只是在替这一步收尾。
 *   ⚠ 与动态壁纸的因果关系就是 ③: **屏保是唯一会打开浅睡的档位**(桌面档 light_sleep=false),
 *     所以故障总在"锁屏后长时间放着不动、动态壁纸在跑"的窗口出现。
 *   ⚠ 2026-11-23 上一轮修的 `gpio_sleep_sel_dis()`(IO_MUX 的 SLP_SEL) 只挡住
 *     `CONFIG_PM_SLP_DISABLE_GPIO` 那套"睡时禁用+浮空"影子, **挡不住这条 RTC 域路由** ——
 *     两者是不同寄存器里的不同位(IO_MUX `SLP_SEL` vs RTC_IO `MUX_SEL`), 所以病还在。
 *
 * 修法: EXT1 只服务"深睡唤醒", 而深睡只剩 `power_mgr_off()` 一条路径, 它在
 *   `esp_deep_sleep_start()` 之前已经调过 `wake_src_set()`。所以开机这里不需要注册 EXT1; 去掉之后:
 *     · 运行期 `s_config.wakeup_triggers` 不含 EXT1 ⇒ 每次浅睡都不再执行
 *       `ext1_wakeup_prepare()` ⇒ 键脚永远留在数字域, 根因消失;
 *     · 深睡唤醒能力**完全不变**(注册就发生在入睡前那一刻)。
 *   ⛔ 不要"折中"成"注册 + 唤醒后再切回来": 那需要一个运行期钩子去补 `rtc_gpio_deinit()`,
 *     属于给症状收尾; 而且 `esp_light_sleep_start()` 由 IDF 空闲任务内部调用,
 *     固件没有可靠的醒来回调点。少注册一次, 比事后补救一处更彻底。
 *   ⛔ 也不要因此改成 `rtc_gpio_init()` 之类"显式接管" — 同样的 MUX_SEL, 同样的坑。
 *
 * 幂等性: 两个深睡路径都会重新 `wake_src_set()`, 不依赖这里的任何残留状态。
 * ═══════════════════════════════════════════════════════════════════════════ */
void power_mgr_pin_init(void)
{
    keys_config(ANY_KEY_MASK);
    /* RTC_PERIPH 保持供电的策略照旧下发给 IDF(与原来 wake_src_set() 内那句一致) ——
     * 深睡期间数字域掉电, 键脚的 RTC 上拉要靠这个域活着; 这里只是把"电源域策略"
     * 与"EXT1 唤醒源注册"解耦, **不改任何功耗行为**。 */
    esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON);
}

void power_mgr_init(st7305_handle_t *lcd)
{
    s_lcd = lcd;
    power_mgr_pin_init();
    /* ★ 2026-11-13: LTC2954 硬件关机控制器 —— 只初始化 GPIO2(KILL) / GPIO43(INT)。
     *   放在按键引脚配置之后: 两者互不相干，但保持"引脚类初始化集中在这里"的一致顺序。
     *   内部自带板型冲突检查: 微雪/标准扩展版把 2/43 分别用作 TP_RST / GPS_TX，
     *   冲突时本函数直接返回并不触碰那两个脚。 */
    ltc2954_init();
}

/* ---- 关机(不返回) ----
 * 顺序: 停射频 → 关音频(early) → GPS 停靠 → 关音频(hold) → 卸 SD/关触摸/关屏
 *       → 等键松开 → 设唤醒掩码并 hold → 电源域 → 降频 → 屏 deinit
 *       → 二次卸 SD/触摸复位 → SD 引脚 hold → 隔离未用脚 → 诊断 → 深睡。
 * 深睡瞬间禁用 flash/PSRAM 缓存, 屏保监督任务(PSRAM 栈刷屏)由调用方先挂起。 */
void power_mgr_off(int origin)
{
    /* ★ 并发防重: 第二个调用者永久阻塞。关机路径本来就不返回, 这里不能"返回后继续跑",
     *   否则会出现两套流程交叉关外设 / 两次 esp_deep_sleep_start()。 */
    if (__atomic_exchange_n(&s_off_entered, true, __ATOMIC_SEQ_CST)) {
        ESP_LOGW(TAG, "重复关机请求被拦下 (流程已在进行)");
        vTaskDelay(portMAX_DELAY);
    }

    /* ★ 2026-11-20: 断电/深睡前把系统时间写回 DS3231。
     *   放在最前面 —— 此刻 I2C 总线（与触摸共用）还活着，后面关外设的流程不会再碰它。
     *   断电后芯片靠 VBAT（主电池）继续走时，下次开机直接从这里取时间。 */
    svc_rtc_save_now();

    /* ★★★ 2026-11-21 linit「关机不需要检测任何其他, 直接强制关闭」★★★
     *   硬件断电可用时, 这一步就是**终点**: 停射频/GPS 停靠/关音频/卸 SD/落盘日志
     *   全都不做 —— KILL 拉低后整机彻底没电, 这些收尾没有任何意义,
     *   只会让用户按完电源键干等 20~30 秒(实测就是这段)。
     *   等价于直接拔电池: SD 卡若有正在写的块会丢, 这是"强制关闭"的固有代价。
     *   · power_cut 内部：拉低 GPIO42 → 等 512ms+ 让芯片断开 EN；
     *     真断电则永不返回；没断(未接硬件/KILL 线断)才继续往下走完整深睡兜底。 */
    const bool hw_cut = ltc2954_is_cut_requested() && ltc2954_is_hw_available();
    if (hw_cut) {
        /* ★★★ 2026-11-21 linit「该关闭的先关闭，然后直接断电，保证 1~3 秒内」★★★
         *
         *   不进深睡、不做 GPS 停靠、不关射频 —— 这三样在真断电面前毫无意义
         *   （断电后外设一起没电），却能把关机拖到 20~30 秒。
         *   只保留"断电前必须落地"的四件事，全部是毫秒~几百毫秒级：
         *     ① 音频 codec + 功放断电   —— 避免断电瞬间 POP，也顺手停 I2S
         *     ② 屏 sleep_in             —— 面板进休眠，避免残影/扫描电流
         *     ③ 日志落盘                —— 断电后 RAM 缓冲全丢，这是唯一机会
         *     ④ 卸 SD                   —— 让卡侧命令队列停干净再掉电
         *   然后拉低 KILL，等 800ms（> 芯片 512ms 内部定时）。
         *   实测总耗时见下面那行 "快速收尾耗时" 日志，目标 ≤ 3 秒。 */
        const int64_t t0 = esp_timer_get_time();
        ESP_LOGW(TAG, "硬件断电模式: 快速收尾 (音频/功放/屏/日志/SD) ⇒ 直接断电, 不进深睡");

        /* ① 音频: 关 codec(ES8311/ES7210) + 停 I2S，毫秒级 */
        if (s_stage_mask & 0x02) audio_player_sleep_for_off_early();

        /* ①b 功放 PA_EN 拉低（直接动脚，不依赖音频模块状态） */
        {
            gpio_config_t pa = {
                .pin_bit_mask = 1ULL << PM_PA_EN_GPIO,
                .mode = GPIO_MODE_OUTPUT,
                .pull_up_en = 0, .pull_down_en = 0, .intr_type = GPIO_INTR_DISABLE,
            };
            gpio_config(&pa);
            gpio_set_level(PM_PA_EN_GPIO, 0);
        }

        /* ①c 震动: 停掉在播的花样/音乐震动, 并把 PWM 脚**显式拉低**
         *   TM6604 的 EN 在本板是硬件常开, 只看 PWM 电平; 断电瞬间 GPIO 变高阻 ⇒
         *   马达会一直通电 (表现为"关机后/拆了固件还在震")。
         *   ⇒ 关机前拉低 + 靠硬件下拉兜住(见 PCB 建议)。
         *   ★ 2026-11-29 linit「删除关机震动一下」: 真断电前**还要钉住**(内部下拉 +
         *     gpio_hold_en)。只 set_level(0) 时, KILL 一拉低芯片主电先塌、pad 立刻回
         *     高阻, 马达靠残余电量抖一下 —— 听感就是"关机震一下"。hold 把"输出低 +
         *     下拉"冻结在 RTC 域, 撑过掉电过程; 下次开机 app_board_init 会 hold_dis 解开。 */
        {
            extern void vibrator_stop(void);
            vibrator_stop();
            const board_pins_t *bpv = board_pins_get();
            if (bpv->vib >= 0) {
                gpio_config_t vc = {
                    .pin_bit_mask = 1ULL << bpv->vib,
                    .mode = GPIO_MODE_OUTPUT,
                    .pull_up_en = 0, .pull_down_en = 0, .intr_type = GPIO_INTR_DISABLE,
                };
                gpio_config(&vc);
                gpio_set_level((gpio_num_t)bpv->vib, 0);
                gpio_pullup_dis((gpio_num_t)bpv->vib);
                gpio_pulldown_en((gpio_num_t)bpv->vib);
                gpio_hold_en((gpio_num_t)bpv->vib);
            }
        }

        /* ② 屏: Display OFF + Sleep In（面板待机 µA 级） */
        if (s_stage_mask & 0x01) {
            esp_err_t se = st7305_sleep_in(s_lcd);
            if (se != ESP_OK)
                ESP_LOGW(TAG, "屏 sleep_in 失败(%s), 不影响断电", esp_err_to_name(se));
        }

        /* ③ 日志落盘：必须在 ④ 卸 SD 之前 */
        {
            esp_err_t lr = svc_log_flush_once();
            if (lr != ESP_OK)
                ESP_LOGW(TAG, "关机前日志未落盘(%s), 这一段丢失", esp_err_to_name(lr));
        }

        /* ④ 卸 SD */
        if (s_stage_mask & 0x04) sd_unmount();

        /* ★ 收尾完成的证据必须先发到串口再断电 —— 断电视同拔电池，UART 缓冲直接丢。
         *   这里 40ms 只为把上面那行日志挤出去，不参与关断时序。 */
        printf("OFFDONE %lld ms\r\n", (long long)((esp_timer_get_time() - t0) / 1000));
        fflush(stdout);
        vTaskDelay(pdMS_TO_TICKS(40));

        ESP_LOGW(TAG, "快速收尾耗时 %lld ms ⇒ 拉低 KILL 断电",
                 (long long)((esp_timer_get_time() - t0) / 1000));
        ltc2954_power_cut();
        ESP_LOGW(TAG, "拉低 KILL 后仍未断电(未接硬件?) ⇒ 回落到完整深睡流程");
    }

    if (bt_manager_is_enabled())   bt_manager_disable();
    if (wifi_manager_is_enabled()) wifi_manager_disable();
    /* ★★★ 2026-11-07 linit「深睡 20mA」: 追加一次**无条件**收射频。
     *   wifi_manager_disable() 第一行是 `if (!s_enabled) return true;` ——
     *   而频谱仪会把模式切成 WIFI_MODE_NULL 并重新 esp_wifi_start(), 此时
     *   s_enabled 可能已经是 false, 射频却真的在工作 ⇒ 上面那条判断直接跳过,
     *   深睡期间射频整晚供着(20mA 量级)。这里不看标志, 只问驱动。 */
    wifi_manager_force_off();

    /* ★★★ 2026-10-28 linit「睡眠时候提前睡眠功放/麦克风驱动芯片/音频芯片」★★★
     *   必须放在 gps_boot_park() **之前**: GPS 停靠要 4~15 秒
     *   (装 UART → 等稳态 3s → PMREQ → 失败再走 PSMOO 等 MAXACQ 15s),
     *   而音频关断原来排在它后面 ⇒ 这十几秒里 ES8311(5~10mA)、ES7210(探到就跑, 20~30mA)、
     *   功放 全都还挂着。先关掉它们, 再做慢的 GPS。
     *   ⚠ early 版故意不做 gpio_deep_sleep_hold_en()(全局冻结 pad 会堵死随后的 GPS UBX),
     *     那次全局冻结仍由 GPS 之后的 audio_player_sleep_for_off() 补。 */
    if (s_stage_mask & 0x02) audio_player_sleep_for_off_early();

    /* ★ 功放使能必须显式关断并 hold 住低电平。
     *   深睡时 GPIO 默认变高阻, 若模块侧功放 SD 脚有外部上拉, 功放会在**整个睡眠
     *   期间保持工作**(几十 mA 级) —— "关机了还在耗电"的典型来源。
     *   必须在进深睡**之前**做 (esp_deep_sleep_start 之后没有代码会执行)。 */
    /* ★ 2026-10-09: GPS (MAX-M10S) 也必须显式送进"软件待机", 并把 ESP 侧 TX 钉住。
     *   为什么必须在这里做:
     *   ① 深睡期间**没有任何代码会执行** ⇒ 若此刻 GPS 还在连续跟踪, 它会整夜保持
     *      ~10mA(峰值 25mA); 而待机只要 46µA —— 差 200 倍。这是"关机还在掉电"的
     *      另一大来源 (此前只治了功放 GPIO46 那一路)。
     *   ② GPS 的唤醒源是 **UART RX**。深睡时 GPIO 变高阻, TX 浮空/拾噪会被 GPS 当成
     *      起始位把它唤醒 —— 醒后再没人让它睡回去。`gpio_hold_en` 把 TX 冻在 UART
     *      的空闲高电平上, 从根上不给它边沿。
     *   ⚠ 顺序: 先 gps_sleep() (要发 UBX, 需要 UART 还能工作) 再 hold。 */
    /* ★★★ 2026-10-27 linit 实测「关机还有 0.1W」根因修复 ★★★
     *   原来这里调 gps_sleep(), 而 gps_sleep() 第一行就是 `if (!s_ready) return;`
     *   —— GPS 是选装件, 平时根本没 init(s_ready=false) ⇒ **PMREQ 从来没发出去**,
     *   MAX-M10S 整夜按 10~25mA 连续跟踪。实测: 断电关掉 GPS 后 25mA → 3mA。
     *   改用 gps_boot_park(): 自带「装 UART → 听 300ms → 该发才发 PMREQ → 卸驱动」,
     *   不依赖 s_ready, 冷启动/热启动都能落到 backup(46µA)。 */
    /* ★★★ 2026-10-28 linit「休眠前也要让 GPS 睡眠」★★★
     *   原来这里只调一次 gps_boot_park(), **不看返回值** —— 而它内部只发 1 轮 PMREQ,
     *   冷启动/正在搜星的模块很可能把第一帧丢掉(实测过: 第 1 次被忽略, 37 秒后重试才成)。
     *   一旦失败, 深睡期间没有任何代码会执行 ⇒ GPS 整夜连续跟踪 10~25mA
     *   (实测: 深睡占比 96.8% 却 24h 掉 424mV ≈ 30mA, 就是这个)。
     *   现在失败补 2 次(每次约 4 秒)。代价: 关机最多多花 8 秒, 而屏幕此时已全白, 用户无感。 */
    /* ★ 2026-11-20: 硬件断电模式（LTC2954 KILL）下**不需要 GPS 停靠**。
     *   KILL 拉低后整机断电，GPS 的 VCC 也来自 VCC3V3（模组输出）⇒ 一起没电，
     *   发 PMREQ 让它进 46µA backup 纯属白等。这一段是关机能从"二十几秒"降到"一秒"的关键。
     *   深睡模式（开关关着）仍必须停靠 —— 否则深睡期间 GPS 连续跟踪 10~25mA。 */
    if (!hw_cut && (s_stage_mask & 0x10)) {
        esp_err_t pr = gps_boot_park();
        /* ★★★ 2026-10-29 (深睡 20mA 定位): BUSY 不是"失败", 是"另一个停靠正在跑"。
         *   最常见的就是 app_board 的开机停靠(实测 1.9~6.1 秒)。原来的做法是 800ms×3 次重试,
         *   在"开机 2 秒内关机"时三个窗口**全部撞在 BUSY 上** ⇒ 直接放弃 ⇒ GPS 电源常通
         *   (硬件文档: 只有 PMREQ 能省电), 带着 10~25mA 进深睡。
         *   现在: BUSY 时按 100ms 轮询等它跑完(上限 8 秒), 等到了再正常发 PMREQ。
         *   ⚠ 只对 NOT_FINISHED 等 —— "模块没就绪/没插"仍是 INVALID_STATE, 等也没用。 */
        for (int i = 0; i < 80 && pr == ESP_ERR_NOT_FINISHED; i++) {
            vTaskDelay(pdMS_TO_TICKS(100));
            pr = gps_boot_park();
        }
        if (pr == ESP_ERR_NOT_FINISHED)
            ESP_LOGW(TAG, "GPS 停靠等待 8s 仍被占用(开机停靠未结束)");

        /* ★ 2026-11-02 linit：不要那套"失败再重试 2 次 + verified 复核"。
         *   实测首次停靠就能落到 ESP_OK（撞 BUSY 时会等它做完，见上面的等待循环），
         *   额外两轮只是把关机拖长 1.6~8 秒。这里只记结果。 */
        if (pr != ESP_OK)
            ESP_LOGW(TAG, "GPS 停靠未成功(%s)", esp_err_to_name(pr));
        else
            ESP_LOGI(TAG, "GPS 已进入待机");
        /* TX 钉高交给驱动统一做(幂等): 软件待机的唤醒源是 UART RX, pad 浮空即被叫醒 */
        gps_tx_hold_high();
    } else {
        ESP_LOGW(TAG, "[stage] 跳过 GPS 停靠 (%s)",
                 hw_cut ? "硬件断电模式, 断电即无电" : "0x10 未置位");
    }

    /* ⚠ 必须放在 GPS 之后调用: 这行内部会 gpio_deep_sleep_hold_en() + hold 功放脚,
     *   把 pad 冻住。放在前面会把 UART TX 也冻上, 上面那条 UBX 就发不出去
     *   —— "GPS 送待机" 会静默失败, 深睡期间 GPS 继续 ~10mA。(2026-10-09 修顺序) */
    if (s_stage_mask & 0x02) audio_player_sleep_for_off();

    /* ★★★ 2026-10-29: 关机前**唯一一次**日志落盘 —— 位置必须在 sd_unmount() 之前。
     *   sd_unmount() 会把 s_mounted 置 false (sd_scan.c:690), 之后 sd_is_mounted()==false,
     *   日志再也写不进这张卡 —— 所以这里就是最后的机会。
     *   · 不重试、不阻塞: 失败只记录, 绝不影响关机流程。
     *   · 下面这几条提示本身是在刷新**之后**产生的, 所以**不会**进这次写出的文件
     *     (只会在串口上看到) —— 这是时序决定的, 不是 bug。
     *   · 触摸 / 屏 deinit / 引脚隔离 / 诊断汇总 全在 sd_unmount() 之后, 一律不落盘
     *     (已知且接受: 不挪动关断顺序)。 */
    {
        /* svc_log 已在 PRIV_REQUIRES 里 (2026-11-29), 直接用头文件声明 */
        esp_err_t lr = svc_log_flush_once();
        if (lr == ESP_OK)
            ESP_LOGI(TAG, "关机前日志已落盘 (/sdcard/data/log/bbk.log)");
        else if (lr == ESP_ERR_INVALID_STATE)
            ESP_LOGW(TAG, "关机前日志未落盘: SD 未挂载, 缓冲留在 RAM");
        else if (lr == ESP_ERR_INVALID_SIZE)
            ESP_LOGW(TAG, "关机前日志未落盘: 文件已达 1MB (旧日志保留未删)");
        else if (lr == ESP_ERR_TIMEOUT)
            ESP_LOGW(TAG, "关机前日志未落盘: 等锁超时, 缓冲留在 RAM");
        else
            ESP_LOGW(TAG, "关机前日志落盘失败(%s), 这一段可能丢失", esp_err_to_name(lr));
    }

    /* ================= 睡前"能关的全关" (2026-10-24) =================
     * 目标: 除 MCU 的 RTC 域外, 所有外设进各自最低功耗态。
     * 顺序有讲究: 必须在最后一帧刷完之后, 在 esp_deep_sleep_start 之前。 */
    /* ① TF 卡: 只声明没调用过 —— 卡在深睡里一直是待机态(0.5~2mA)。
     *    先卸载文件系统再断 VFS, 避免卡侧还挂着命令队列。 */
    if (s_stage_mask & 0x04) sd_unmount();
    /* ② 触摸 IC: RST 拉低 + hold。唤醒源是 EXT1 按键, 不靠触摸, 睡死没副作用。 */
    if (s_stage_mask & 0x08) touch_panel_power_down();
    /* ★ 2026-11-01 linit「能关全关」: 音频功放断电。
     *   PA_EN(GPIO46) 高=工作，拉低即关断；不关的话功放静态电流是 mA 级，
     *   比深睡本身大几个数量级。这里直接拉低，不依赖音频模块当前状态。 */
    {
        gpio_config_t pa = {
            .pin_bit_mask = 1ULL << PM_PA_EN_GPIO,
            .mode = GPIO_MODE_OUTPUT,
            .pull_up_en = 0, .pull_down_en = 0, .intr_type = GPIO_INTR_DISABLE,
        };
        gpio_config(&pa);
        gpio_set_level(PM_PA_EN_GPIO, 0);
        ESP_LOGI(TAG, "功放 PA_EN(GPIO%d) 已拉低断电", (int)PM_PA_EN_GPIO);
    }
    /* ③ 屏: **完全关闭** (st7305_sleep_in, 默认 mode 2 = 0x28 + 0x10)。
     *    ★ 2026-10-26 linit「深睡完全关闭屏幕」: Display OFF + Sleep In ⇒ 连内部升压
     *    VGH/VGL 一起断, 面板待机 ~1-5µA。
     *    ⚠ 代价已知: 本板 lcd_rst 没接, 万一面板锁死只能拔电池(重刷无效)。
     *    要回到"可恢复的关显示"用 `remcon slptest 4`(只发 0x28)。 */
    /* ★ 2026-10-29: sleep_in 的返回值原来直接被丢掉 —— lcd_lock 超时(120ms)时面板
     *   **根本没进 sleep**, 仍在扫描(50~100µA), 而汇总里照样写"已关"。
     *   现在接住结果, 汇总按真实状态输出。se 在下面汇总里用。 */
    esp_err_t se = ESP_OK;
    if (s_stage_mask & 0x01) {
        se = st7305_sleep_in(s_lcd);
        if (se != ESP_OK)
            ESP_LOGE(TAG, "屏 sleep_in 失败(%s) ⇒ 面板仍在扫描(50~100µA)", esp_err_to_name(se));
    } else {
        ESP_LOGW(TAG, "[stage] 跳过屏 sleep_in (0x01 未置位)");
    }
    /* ★ 2026-10-28: 不再写死"全部关断"—— 分阶段诊断时它会是假话。
     *   逐项真实状态统一由下面的"睡前诊断汇总"按掩码给出。 */
    ESP_LOGI(TAG, "外设关断阶段完成 (stage mask=0x%02X, 屏 sleep mode=%d) — 明细见睡前汇总",
             (unsigned)s_stage_mask, st7305_get_sleep_mode());

    /* ★ 2026-10-26 linit「深睡唤醒只要电源键, 其他通通屏蔽」:
     *   原来自动关机时用 ANY_KEY_MASK(PWR + LEFT) ⇒ 碰左键也会唤醒。
     *   现在普通板**固定只用 PWR**（自动/手动关机一致）。
     * ★ 2026-11-20 linit: **微雪例外** —— 它的 PWR 不是 GPIO（走电源锁存 IC），
     *   可读的只有 KEY(GPIO18)/BOOT(GPIO0) 两个键，要求「任意键唤醒」。
     *   掩码统一由 wake_key_mask() 按运行时板型给出，这里不再写死 PWR_MASK。 */
    const uint64_t mask = wake_key_mask();
    s_off_origin = ORIGIN_MAGIC | (uint32_t)((unsigned)origin & 0xFFu);

    /* 诊断: 关机前的三键电平(1=松开 0=按下)。某键恒 0 = 浮空/被外部拉低 → 会被 EXT1 误唤醒。 */
    ESP_LOGI(TAG, "关机前键电平: PWR(%d)=%d LEFT(%d)=%d RIGHT(%d)=%d",
             (int)PWR_KEY, gpio_get_level(PWR_KEY),
             (int)KEY_LEFT, gpio_get_level(KEY_LEFT),
             (int)KEY_RIGHT, gpio_get_level(KEY_RIGHT));

    wait_keys_released(mask);
    wake_src_set(mask);
    wake_pins_hold(mask);   /* ★ 锁住唤醒键的上拉配置, 否则深睡数字域掉电→浮空→秒醒 */

    ESP_LOGI(TAG, "关机: 进入深睡 (来源=%s, 唤醒=%s, 掩码=0x%llX)",
             (origin == POWER_OFF_AUTO) ? "休眠到点" : "手动",
             (board_pins_get()->id == BOARD_ID_WEIXUE) ? "任意键(KEY/BOOT)" : "PWR 键单击",
             (unsigned long long)mask);
    if (s_pre_sleep_hook) s_pre_sleep_hook();   /* 结账"醒着段", 记下入睡时刻 (电池信息页用) */

    /* ★★★ 2026-10-18 linit: **深睡省电加深** —— 把 IDF 里能关的电源域全关掉。
     *   这些是纯软件开关, 不占内存, 实测能省几十 µA 到 ~1mA:
     *   · RTC_SLOW_MEM / RTC_FAST_MEM: 深睡不用 RTC 内存(没开 ULP) ⇒ 断电 ✓
     *   · XTAL: 深睡用 RC32K 就够, 主晶振断电 ✓
     *   · VDDSDIO: flash/PSRAM 供电域断电(数据已在 flash 里, 醒来重新初始化) ✓
     *   · RTC_PERIPH 必须 ON —— EXT1 唤醒依赖 RTC 域里的上拉, 关了就叫不醒 ✗ */
    /* ★★★ 2026-10-29 (深睡 20mA 排查): 这 4 个返回值原来**全部丢弃** ——
     *   一旦某个域没关成功(尤其 MODEM), WiFi/BLE 射频会一直供着, 实测可到 20mA 级,
     *   而日志里一个字都看不出来, 等于把最大的嫌疑点做成了黑盒。
     *   现在逐项记录, 让"射频域到底断没断"变成可观测事实。 */
    {
        esp_err_t pd;
        pd = esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON);
        if (pd != ESP_OK)
            ESP_LOGE(TAG, "电源域 RTC_PERIPH 置 ON 失败(%s) ⇒ EXT1 唤醒可能失效!",
                     esp_err_to_name(pd));
        pd = esp_sleep_pd_config(ESP_PD_DOMAIN_XTAL, ESP_PD_OPTION_OFF);
        if (pd != ESP_OK)
            ESP_LOGW(TAG, "电源域 XTAL 断电失败(%s)", esp_err_to_name(pd));
        pd = esp_sleep_pd_config(ESP_PD_DOMAIN_VDDSDIO, ESP_PD_OPTION_OFF);
        if (pd != ESP_OK)
            ESP_LOGW(TAG, "电源域 VDDSDIO 断电失败(%s) ⇒ Flash/PSRAM 仍供电",
                     esp_err_to_name(pd));
        pd = esp_sleep_pd_config(ESP_PD_DOMAIN_MODEM, ESP_PD_OPTION_OFF);
        if (pd != ESP_OK)
            ESP_LOGE(TAG, "电源域 MODEM 断电失败(%s) ⇒ WiFi/BLE 射频可能仍供电(20mA 级!)",
                     esp_err_to_name(pd));
        /* ⚠ IDF 6.0 已移除 ESP_PD_DOMAIN_RTC_SLOW_MEM / RTC_FAST_MEM（S3 上不可单独断电），
         *   所以"RTC 内存也关"这条路走不通；能关的四个域已经全部 OFF 了。 */
        else
            ESP_LOGI(TAG, "电源域: RTC_PERIPH=ON, XTAL/VDDSDIO/MODEM=OFF 全部生效");
    }

    /* ⚠ IDF 6.0 未公开 esp_brownout_disable()（无公开 API，需改私有实现），
     *   这一项放弃；关机功耗主要靠关功放/外设，brownout 那 ~15µA 先留着。 */

    /* ★ 2026-10-24: 入睡前把 CPU 降到最低档。
     *   ⚠ 说清楚: **深睡期间 CPU 是断电的, 调频对深睡电流没有影响**。
     *   这里降频是为了 ①入睡前的收尾阶段少耗一点 ②万一这版被改成"浅睡"也已经是低频。
     *   真正有用的是屏保态降频(=醒着但没人在看), 那个在 wallpapers.c 的监督任务里。 */
    {
        esp_pm_config_t pm = { .max_freq_mhz = 80, .min_freq_mhz = 80, .light_sleep_enable = false };
        esp_pm_configure(&pm);
    }

    /* ★★★ 2026-10-18 linit: 微雪 LCD RST(GPIO41) 平时被强制拉高("释放"电平),
     *   深睡前把它**拉低**并保持 —— 屏已 deinit, RST 高会让面板复位电路持续耗电 ✓
     *   (其他板 lcd_rst 不接/不同, 不动)
     * ★ 2026-10-28: 属"屏(0x01)"阶段 —— 0x01 不给就跳过, 否则 `sleepstage 0` 仍会动屏。 */
    {
        const board_pins_t *bpw2 = board_pins_get();
        if ((s_stage_mask & 0x01) && bpw2->id == BOARD_ID_WEIXUE && bpw2->lcd_rst >= 0) {
            gpio_set_level((gpio_num_t)bpw2->lcd_rst, 0);
            gpio_hold_en((gpio_num_t)bpw2->lcd_rst);   /* 深睡期间保持低 */
            ESP_LOGI(TAG, "微雪: LCD RST(GPIO%d) 已拉低并 hold(省电)", bpw2->lcd_rst);
        }
    }

    /* ★ 屏幕进低功耗(SPI 停 + 面板待机): 原来只清屏没 deinit ⇒ 面板还在扫描,
     *   实测 ST7305 正常工作 ~50-100µA, 待机 ~1-5µA ✓ (清屏已由 UI 层在请求前做过)
     * ★ 2026-10-28: deinit 与 sleep_in 同属"屏(0x01)"阶段 —— 掩码不给 0x01 时两步都跳过,
     *   否则 `sleepstage 0` 会变成"面板没关但 SPI 已停"的半关状态, 测出来的电流没法用。 */
    if (!(s_stage_mask & 0x01)) {
        ESP_LOGW(TAG, "[stage] 跳过屏 deinit (0x01 未置位)");
    } else if (s_lcd) {
        st7305_deinit(s_lcd);
        ESP_LOGI(TAG, "屏已 deinit(面板待机)");
    }

    ESP_LOGI(TAG, "深睡电源域: RTC_PERIPH=ON(唤醒用), XTAL/VDDSDIO/MODEM=OFF");

    /* ★★★ 2026-10-18 linit: **TF 卡必须卸载** —— 否则卡在深睡期间仍保持"传输态",
     *   待机电流可达**几 mA**(来源: "SD 卡的待机电流可能很大(几十毫安!), 进入深睡前
     *   一定要正确卸载并切断电源")。卸载后卡进入 idle, 耗电降到 µA 级 ✓
     *   (深睡唤醒=完整重启 ⇒ 会重新 mount ✓) */
    /* ★ 2026-11-02 linit：SD 只卸载**一次**（上面 0x04 那块已经卸过），
     *   这里再卸是空操作，纯属把关机流程拖长，删掉。 */

    /* ★ 2026-10-20: 触摸 IC 按入复位态 + I2C 上拉关掉。
     *   CST836U 常温工作电流 ~1mA 级, 深睡期间没人复位它就一直扫屏。
     *   (tp_rst 已在 app_board 的开机 gpio_deep_sleep_hold_dis() 里有释放项)
     * ★ 2026-10-28: 同样受 0x08 控制(原先无条件, 0x13 下触摸照样被复位)。 */
    if (s_stage_mask & 0x08) touch_panel_sleep();
    else ESP_LOGW(TAG, "[stage] 跳过触摸进复位 (0x08 未置位)");
    /* ★ 2026-10-20: 卸载后 SD 总线闲着 —— 把 CLK 钉低、CMD/D0 钉高(卡的空闲态),
     *   避免引脚浮空被卡片当成时钟/命令噪声而反复醒来。
     * ★ 2026-10-28: 归入 SD(0x04) 阶段 —— 不卸卡就不该动 SD 的引脚, 否则 0x13 档
     *   仍然改动了 SD 总线电平, 测出来的"SD 原状"是假的。 */
    if (s_stage_mask & 0x04) {
        const board_pins_t *bps = board_pins_get();
        if (bps && bps->sd_clk >= 0) {
            gpio_set_level((gpio_num_t)bps->sd_clk, 0); gpio_hold_en((gpio_num_t)bps->sd_clk);
            if (bps->sd_cmd >= 0) { gpio_set_level((gpio_num_t)bps->sd_cmd, 1); gpio_hold_en((gpio_num_t)bps->sd_cmd); }
            if (bps->sd_d0  >= 0) { gpio_set_level((gpio_num_t)bps->sd_d0,  1); gpio_hold_en((gpio_num_t)bps->sd_d0);  }
        }
    } else {
        ESP_LOGW(TAG, "[stage] 跳过 SD 总线引脚 hold (0x04 未置位)");
    }

    /* ★★★ 2026-10-18 linit: **隔离所有不用的引脚** —— 官方文档明确推荐:
     *   "Some ESP32-S3 IOs have internal pullups/pulldowns, which are enabled by default.
     *    如果外部电路驱动这些脚, 电流会经过上下拉电阻 ⇒ 增加深睡电流。
     *    调 rtc_gpio_isolate() 可避免。"
     *   ⇒ 除了【唤醒键(必须有上拉)】【GPS TX(已 hold 高)】【功放脚(已 hold 低)】,
     *     其余全部隔离 ✓ 这一步通常是深睡电流从 mA 级压到 µA 级的关键。 */
    {
        const int keep[3] = { PWR_KEY, KEY_LEFT, KEY_RIGHT };
        const gps_config_t *gc2 = gps_default_config();
        /* GPS 没启用 ⇒ 它的脚按"普通未用脚"处理(隔离), 不要留在白名单里 */
        int gpstx = (gps_is_ready() && gc2 && gc2->pin_tx >= 0) ? gc2->pin_tx : -1;
        const board_pins_t *bp = board_pins_get();
        int papin = bp ? bp->pa_pin : -1;

        /* ★★★ 2026-10-28 震动马达控制脚必须**钉低 + hold**, 绝不能浮空 ★★★
         * docs/硬件与IO.md: "震动 TM6604 + 1508 线性马达, EN 靠电阻**常开**
         *   (R4/R16 10k→VBAT)。⛔ 禁 gpio_reset_pin()、**禁浮空**。"
         * 而下面这个"隔离未用脚"的循环对 vib 做了 关上下拉 + rtc_gpio_isolate
         * ⇒ 引脚完全悬空。TM6604 的使能是电阻常开的(固件管不着), 输入悬空就停在
         * 中间电平, 驱动级长期半导通 —— 这是"深睡后仍有 mA 级电流"的一条确定来源。
         * 静止态正确做法: 输出低 + hold(与功放脚 pa_pin 同一套处理)。
         * ⚠ 必须在 audio_player_sleep_for_off() 之后(它内部已调 gpio_deep_sleep_hold_en),
         *   否则 hold 不覆盖整个深睡期。 */
        int vibpin = bp ? bp->vib : -1;
        if (!(s_stage_mask & 0x20)) {
            /* 诊断档: 震动脚完全是原状 —— 不钉低、也不进下面隔离循环(白名单里仍排除它)。
             * 这样"震动脚这一项到底耗不耗电"才有对比意义。 */
            ESP_LOGW(TAG, "[stage] 跳过震动脚钉低 (0x20 未置位)");
        } else if (vibpin >= 0) {
            gpio_set_direction((gpio_num_t)vibpin, GPIO_MODE_OUTPUT);
            gpio_set_level((gpio_num_t)vibpin, 0);
            gpio_hold_en((gpio_num_t)vibpin);
            ESP_LOGI(TAG, "震动脚(GPIO%d) 已钉低并 hold(禁浮空)", vibpin);
        }

        /* ★★★★ 2026-10-18 linit **严重回归修复**: 之前对**所有**引脚去上下拉+隔离,
         *   把 I2C(触摸/编解码)、屏、SD、触摸 INT/RST 这些**功能脚**也动了 ✗
         *   ⇒ 深睡唤醒后 I2C 探测失败 ⇒ 板型识别回落到默认(小智) ⇒ 触摸失灵 + 按键错位 ✓✓
         *   ⇒ 现在**只处理真正未使用的脚**: board_pins 里定义过的功能脚全部跳过 ✓ */
        int fn[40]; int fn_n = 0;
        #define KEEP_PIN(x) do { int _v=(int)(x); if (_v >= 0) fn[fn_n++ < 40 ? fn_n : 39] = _v; } while (0)
        if (bp) {
            KEEP_PIN(bp->lcd_dc);  KEEP_PIN(bp->lcd_cs);  KEEP_PIN(bp->lcd_sck); KEEP_PIN(bp->lcd_mosi);
            KEEP_PIN(bp->lcd_rst);
            KEEP_PIN(bp->tp_sda);  KEEP_PIN(bp->tp_scl);  KEEP_PIN(bp->tp_int);  KEEP_PIN(bp->tp_rst);
            KEEP_PIN(bp->codec_sda); KEEP_PIN(bp->codec_scl);
            KEEP_PIN(bp->sd_clk);  KEEP_PIN(bp->sd_cmd);  KEEP_PIN(bp->sd_d0);
            KEEP_PIN(bp->sd_cs);   KEEP_PIN(bp->sd_sck);  KEEP_PIN(bp->sd_mosi); KEEP_PIN(bp->sd_miso);
            /* ★★★ 2026-11-13 LTC2954: 这两个脚必须留在白名单。
             *   ★ 2026-11-27 临时测试固件(Schematic1_4): KILL=GPIO44(>21)、INT=GPIO1(≤21)。
             *   KILL 现在 >21 不会被 isolate，但仍在白名单保证上拉不被关；
             *   INT=GPIO1 ≤21 会被 rtc_gpio_isolate 切断 → 必须在白名单(且本来就是 PWR_KEY)。
             *   ⚠ 语义不变: 少加任一脚可能让 KILL 断电失效或电源键读不到。
             *   ⚠ 冲突板型上这两个脚本来就在白名单里，重复加入无副作用。 */
            KEEP_PIN(ltc2954_kill_pin());   KEEP_PIN(ltc2954_int_pin());
        }
        int niso = 0;
        /* ★ 2026-10-28: 0x40(引脚隔离) 未置位 ⇒ 循环体一次都不执行(整段跳过)。
         *   写成循环条件而不是外面再套一层 if, 是为了不把这 18 行整体缩进一级 ——
         *   纯缩进会让 diff 更难审, 而这条路径最怕"看着像改了其实没改"。 */
        for (int g = 0; (s_stage_mask & 0x40) && g <= 48; g++) {
            if (g == keep[0] || g == keep[1] || g == keep[2]) continue;  /* 唤醒键: 必须留上拉 */
            if (g == gpstx || g == papin || g == vibpin) continue;       /* 已 hold 固定电平 */
            int skip = 0;
            for (int j = 0; j < fn_n && j < 40; j++) if (fn[j] == g) { skip = 1; break; }
            if (skip) continue;                                          /* ★ 功能脚一律不动 */
            /* ★★★ 关键(来源: "10 Things Draining Your ESP32 Battery"):
             *   "Each enabled internal pull-up/pull-down sources current through a ~45kΩ
             *    resistor — that's 10..50 µA PER PIN, and they stay enabled through deep
             *    sleep unless explicitly disabled."
             *   ⇒ **先关内部上下拉**(全部引脚, 包括非 RTC 脚) ✗ 之前只做 isolate
             *     (rtc_gpio_isolate 只对 RTC 引脚 0~21 生效, 22~48 是空操作) ✓
             *   ⇒ RTC 引脚再额外 isolate(切断数字域到 pad 的通路) */
            gpio_pullup_dis((gpio_num_t)g);
            gpio_pulldown_dis((gpio_num_t)g);
            if (g <= 21) rtc_gpio_isolate((gpio_num_t)g);
            niso++;
        }
        if (s_stage_mask & 0x40)
            ESP_LOGI(TAG, "已关上下拉+隔离 %d 个引脚(唤醒键/GPS_TX/PA 除外)", niso);
        else
            ESP_LOGW(TAG, "[stage] 跳过未用引脚隔离 (0x40 未置位)");
    }

    /* ═══════════════════════════════════════════════════════════════════════
     * 睡前诊断汇总 (2026-10-28, 任务书第四节)
     *   目的: 每次关机把"每个外设到底关没关"一次列清, 便于和电流测量逐项对账。
     *   ⚠ 这是**软件状态**, 不是电流证据。任务书明确要求: 不许用日志推断实际电流。
     *   ⚠ 必须在 esp_deep_sleep_start() 之前打完 —— 深睡期间没有任何代码会执行。
     * ═══════════════════════════════════════════════════════════════════════ */
    {
        const board_pins_t *bpz = board_pins_get();
        int pa_z  = bpz ? bpz->pa_pin : -1;
        int vib_z = bpz ? bpz->vib   : -1;
        ESP_LOGW(TAG, "═══ 睡前诊断汇总 (stage mask=0x%02X) ═══", (unsigned)s_stage_mask);
        ESP_LOGW(TAG, " BT      : %s", bt_manager_is_enabled()   ? "!! 仍开" : "已关");
        ESP_LOGW(TAG, " WiFi    : %s", wifi_manager_is_enabled() ? "!! 仍开" : "已关");
        ESP_LOGW(TAG, " GPS     : ready=%d verified=%d",
                 (int)gps_is_ready(), (int)gps_sleep_verified());
        ESP_LOGW(TAG, " 功放PA  : %s (GPIO%d)", audio_pa_is_on() ? "!! 仍开" : "已关", pa_z);
        ESP_LOGW(TAG, " 音频    : %s", (s_stage_mask & 0x02) ? "ES8311/ES7210/I2S 已关 (early + 全局 hold)"
                                                              : "[stage] 跳过 (0x02 未置位)");
        /* ★ 2026-10-28: 这几行必须跟着掩码说真话 —— 分项测电流时,
         *   日志说"已关"而实际跳过了, 会直接把测量结论带偏。 */
        ESP_LOGW(TAG, " SD卡    : %s", (s_stage_mask & 0x04) ? "已卸载 + SDMMC host 已 deinit, CLK低/CMD高/D0高"
                                                              : "[stage] 跳过 (0x04 未置位)");
        ESP_LOGW(TAG, " 触摸    : %s", (s_stage_mask & 0x08) ? "RST 已拉低 + 已进复位态"
                                                              : "[stage] 跳过 (0x08 未置位)");
        ESP_LOGW(TAG, " 屏      : %s mode=%d",
                 !(s_stage_mask & 0x01) ? "[stage] 跳过(0x01 未置位)"
                 : (se == ESP_OK ? "sleep_in + deinit" : "!! sleep_in 失败(面板仍在扫描)"),
                 st7305_get_sleep_mode());
        ESP_LOGW(TAG, " 震动    : %s GPIO%d", (s_stage_mask & 0x20) ? "已钉低 + hold" : "[stage] 跳过(0x20 未置位)", vib_z);
        ESP_LOGW(TAG, " 引脚    : %s", (s_stage_mask & 0x40) ? "非功能脚已关上下拉 + rtc_gpio_isolate"
                                                              : "[stage] 跳过 (0x40 未置位)");
        ESP_LOGW(TAG, " 电源域  : RTC_PERIPH=ON, XTAL / VDDSDIO / MODEM = OFF");
        ESP_LOGW(TAG, " 唤醒源  : EXT1 mask=0x%llX (ANY_LOW, 仅 PWR)",
                 (unsigned long long)mask);
        ESP_LOGW(TAG, " ⚠ 以上均为软件状态; 实际电流必须外接表测, 不得据此推断");
        ESP_LOGW(TAG, "═══════════════════");
    }
    /* ★ 深睡前必须让 UART 把日志真正发出去:
     *   esp_deep_sleep_start() 立刻断电, 缓冲里没发完的日志直接丢失 ——
     *   实测就出现过"诊断汇总一行都没抓到"。10 行 ≈ 600B, 115200bps ≈ 52ms, 给 150ms 余量。 */
    vTaskDelay(pdMS_TO_TICKS(150));

    /* ★★★ 2026-10-29 (极限省电, 用户明确授权): 深睡前关闭 USB Serial/JTAG。
     *   用户要求: "睡眠时关闭 USB Serial/JTAG、关闭 8MB/16MB 等全部, 开机时启动"。
     *
     *   实际能做到的层次(按 IDF 公开 API 的边界):
     *     ① 驱动层: usb_serial_jtag_driver_uninstall() —— 卸 VFS / 中断 / 收发环形缓冲,
     *        这是公开 API 能关的最深一层。
     *     ② PHY 层: API `usb_serial_jtag_driver_uninstall()` **故意不关** usb_pad_enable
     *        (IDF 原注释: "USJ stdout 可能还依赖它"), 关它需要 include HAL 私有头
     *        (hal/usb_serial_jtag_ll.h), 而该头依赖 `__DECLARE_RCC_ATOMIC_ENV` 私有宏,
     *        直接 include 编译不过 ⇒ **不硬来**。
     *        但这不是问题: PHY 的 pad 使能位在**深睡复位时归零**, 所以深睡期间 pad 本来
     *        就不工作; 我们只需要保证驱动层不残留中断/任务在跑。
     *
     *   "开机时启动"不需要任何代码: 深睡 = 完整复位 ⇒ ROM 在启动最开始重新枚举 USB,
     *   IDF 在 core init 阶段重新注册 VFS, app_main 的 svc_log_init() 再接管日志钩子。
     *   唤醒源是 EXT1(PWR), 与 USB 无关, 关掉不影响唤醒。
     *   位置必须在 150ms 日志延时**之后** —— 先让最后一帧日志发出去, 再断串口。 */
    /* ★ 返回值说明(2026-10-29): 这行之后串口立刻断, 所以"检查返回值并打日志"
     *   在物理上不成立 —— 日志通道已经被自己关掉了。显式 (void) 表示"接住但不上报",
     *   依据: IDF 对"未安装就卸载"返回 ESP_OK(只是打一条 E), 其余失败(中断释放失败等)
     *   也不影响随后的深睡 —— 深睡是完整复位, USB 外设会被 ROM 从头重配。 */
    /* ★★★ 2026-11-13 LTC2954 硬件断电 (最后一步, 顺序很关键):
     *   走到这里意味着"数据已落盘 / SD 已卸载 / 触摸·屏已关 / 引脚已隔离"全部完成,
     *   正是可以让硬件真断电的时刻。
     *   · 开关开启 → 拉低 GPIO2, LTC2954 内部定时到点后断开 EN → 整机断电(本行不返回)。
     *   · 开关关闭 → 只把 GPIO2 放回安全电平后立刻返回, 关机由下面的深睡完成(原行为)。
     *   ⚠ 必须放在 usb_serial_jtag_driver_uninstall() **之前**: 那行之后串口立断,
     *     断电触发的这条日志就再也看不到; 而"到底有没有拉 KILL"是现场排障的第一手证据。 */
    ltc2954_power_cut();

    (void)usb_serial_jtag_driver_uninstall();

    esp_deep_sleep_start();
    /* ⛔ 理论不可达: esp_sleep.h:638 把 esp_deep_sleep_start() 标了 __attribute__((noreturn))。
     *   万一它真的返回(深睡配置被破坏 / 芯片差异), 此刻**外设已全部关断、唤醒键已 hold、
     *   屏已 deinit** —— 绝不能清 s_off_entered 之后接着跑: 那是带着关掉的硬件继续运行,
     *   而且之后所有关机请求都会被防重入拦死。按项目既有兜底(esp_restart)重新初始化。 */
    ESP_LOGE(TAG, "esp_deep_sleep_start() 异常返回 ⇒ 软重启恢复 (防重入标志保持 true)");
    esp_restart();
    /* 不返回 */
}

/* ★ 2026-11-24: IDF v6 起 `esp_sleep_get_wakeup_cause()` 已被标为废弃, 官方替代是
 *   `esp_sleep_get_wakeup_causes()` —— 它返回**唤醒源位图** (位号 = BIT(ESP_SLEEP_WAKEUP_xxx)),
 *   多个源同时唤醒时不再丢信息 (旧 API 只报其中一个)。
 *   本文件只关心"这次是不是 EXT1(RTC_IO 按键)唤醒", 用位测试即可, 语义与旧写法等价。
 *   ⛔ 不是行为改动: 只是换成不再废弃的取值方式, 判定结果完全一致。 */
static inline bool woke_by_ext1(void)
{
    return (esp_sleep_get_wakeup_causes() & (1u << ESP_SLEEP_WAKEUP_EXT1)) != 0;
}

/* 位图 → 单个原因 (仅用于日志可读性): 取最低置位; 多位同时成立时先显示一个。 */
static esp_sleep_wakeup_cause_t wake_cause_first(void)
{
    uint32_t bm = esp_sleep_get_wakeup_causes();
    for (int i = 0; i < 31; i++) {
        if (bm & (1u << i)) return (esp_sleep_wakeup_cause_t)i;
    }
    return ESP_SLEEP_WAKEUP_UNDEFINED;
}

/* ---- 开机最早期门控 ----
 * ★ 2026-10-30 linit「单击开机」: **按一下 PWR 即开, 不再要求长按**。
 *   历史: 2026-10-27 曾把两条路径统一成"必须按住 ≥0.5s", 因为当时用
 *   `gpio_get_level` 读**当前电平**判断, 单击在醒来时往往已松手 → 会被误判成误触。
 *   现在改用 EXT1 唤醒状态(记录是哪个脚把芯片叫醒), 与松手与否无关。
 *   MANUAL / AUTO 两条路径行为一致: 按一下即开。
 *   非关机唤醒(上电/复位) 不带 s_off_origin 标记, 仍然直接放行。
 *
 *   ⚠ 硬件前提: 只有 PWR 是 GPIO 的板子(小智一体版 GPIO1 / 标准扩展版 GPIO1)
 *     才适用。微雪原版的 PWR 走电源锁存 IC U3/ECJ23001, **不是 GPIO**,
 *     长按断电由硬件完成, 固件侧只能影响"从深睡唤醒后是否放行"这一段。 */
void power_mgr_wake_gate(void)
{
    if (!woke_by_ext1()) return;
    if ((s_off_origin & ORIGIN_MASK) != ORIGIN_MAGIC) return;      /* 非本模块记录 → 放行 */

    /* ★ 2026-11-20: 掩码按运行时板型取 —— 微雪=任意键(KEY/BOOT)，其余板=仅 PWR。 */
    const uint64_t wmask = wake_key_mask();
    keys_config(wmask);

    /* ★★★ 2026-10-30 linit「单击开机」: 原来要求 PWR 按住 ≥500ms 才放行。
     *   为什么不能只把 500 改小 —— 唤醒本身要几十毫秒, 而单击(约 100ms)在醒来时
     *   往往已经松手; 旧逻辑用 gpio_get_level 读**当前电平**, 会把它判成误触打回深睡。
     *   改用 **EXT1 唤醒状态**判定: 它记录"哪个脚把芯片叫醒", 与当前电平无关 ——
     *   按一下就满足, 松没松手都算数。
     *   防误触三层照旧:
     *     ① 唤醒源只有 wmask 里那几个脚, 且带 RTC 上拉(wake_src_set / keys_config), 浮空不会触发;
     *     ② 仍是 EXT1 且仍是本模块记录的关机(magic 校验, 见上面两行 return);
     *     ③ 放行前 wait_keys_released, 避免残余按下在进系统后触发锁屏。
     *   MANUAL 与 AUTO(休眠到点) 至此行为一致: 按一下即开。
     *   ★ 2026-11-20 微雪: wmask = KEY|BOOT ⇒ 这两个键任意一个都能开机。 */
    if ((esp_sleep_get_ext1_wakeup_status() & wmask) == 0) {
        /* 唤醒源不在 wmask 内(浮空/别的脚) → 误触: 直接回深睡 */
        wait_keys_released(wmask);
        s_off_origin = ORIGIN_MAGIC | (s_off_origin & 0xFFu);   /* 保留原来源(自动/手动), 只重写 magic */
        wake_src_set(wmask);
        /* 进深睡前的统一不变量: 功放必须关断并 hold 低电平
         * (这条路径在 app_board_init 之前, 但同样不能漏 —— 睡眠期间功放耗电是
         *  "关机了还在掉电" 的典型来源)。 */
        /* ★ 2026-10-09: GPS (MAX-M10S) 也必须显式送进"软件待机", 并把 ESP 侧 TX 钉住。
         *   为什么必须在这里做:
         *   ① 深睡期间**没有任何代码会执行** ⇒ 若此刻 GPS 还在连续跟踪, 它会整夜保持
         *      ~10mA(峰值 25mA); 而待机只要 46µA —— 差 200 倍。这是"关机还在掉电"的
         *      另一大来源 (此前只治了功放 GPIO46 那一路)。
         *   ② GPS 的唤醒源是 **UART RX**。深睡时 GPIO 变高阻, TX 浮空/拾噪会被 GPS 当成
         *      起始位把它唤醒 —— 醒后再没人让它睡回去。`gpio_hold_en` 把 TX 冻在 UART
         *      的空闲高电平上, 从根上不给它边沿。
         *   ⚠ 顺序: 先 gps_sleep() (要发 UBX, 需要 UART 还能工作) 再 hold。 */
        gps_sleep();
        /* ★ 2026-10-20: GPS 是选装件(默认关) ⇒ 没开启就一个脚都别碰,
         *   免得去 hold 一个可能已被别的东西占用的引脚。 */
        if (gps_is_ready()) {
            const gps_config_t *gc = gps_default_config();
            if (gc && gc->pin_tx >= 0) {
                gpio_hold_en((gpio_num_t)gc->pin_tx);   /* 冻住当前电平 (UART 空闲 = 高) */
                ESP_LOGI(TAG, "GPS 已送待机, TX(GPIO%d) 已 hold 在高电平", gc->pin_tx);
            }
        }

        /* ⚠ 必须放在 GPS 之后调用: 这行内部会 gpio_deep_sleep_hold_en() + hold 功放脚,
         *   把 pad 冻住。放在前面会把 UART TX 也冻上, 上面那条 UBX 就发不出去
         *   —— "GPS 送待机" 会静默失败, 深睡期间 GPS 继续 ~10mA。(2026-10-09 修顺序) */
        audio_player_sleep_for_off();
        wake_pins_hold(wmask);   /* 同样要锁住唤醒键上拉, 否则浮空秒醒 */
        if (s_pre_sleep_hook) s_pre_sleep_hook();   /* 误触回睡也要结账 (醒着段不能白算) */
        esp_deep_sleep_start();   /* 不返回 */
        /* 同上: noreturn, 真返回了就走软重启, 而不是带着已关的外设继续开机 */
        ESP_LOGE(TAG, "误触回睡: esp_deep_sleep_start() 异常返回 ⇒ 软重启恢复");
        esp_restart();
        /* 不返回 */
    }
    /* 放行开机; 等松手, 避免残余按键事件连发 */
    wait_keys_released(wmask);
}

bool power_mgr_woke_from_off(void)
{
    return woke_by_ext1();
}

int power_mgr_wake_origin(void)
{
    if (!woke_by_ext1()) return -1;
    if ((s_off_origin & ORIGIN_MASK) != ORIGIN_MAGIC) return -1;
    return (int)(s_off_origin & 0xFFu);
}

/* 复位/唤醒原因 → 人话 (参考 esp-mosaico 的 low_power_wakeup 做法:
 *   "开机能知道自己是怎么醒的" 是排查睡眠问题的第一手信息; 数字码要翻手册, 没人记) */
static const char *reset_reason_str(esp_reset_reason_t r)
{
    switch (r) {
        case ESP_RST_POWERON:  return "上电/换电池";
        case ESP_RST_EXT:      return "外部复位脚";
        case ESP_RST_SW:       return "软件重启(esp_restart)";
        case ESP_RST_PANIC:    return "异常panic";
        case ESP_RST_INT_WDT:  return "中断看门狗";
        case ESP_RST_TASK_WDT: return "任务看门狗";
        case ESP_RST_WDT:      return "其它看门狗";
        case ESP_RST_DEEPSLEEP:return "深睡唤醒(正常)";
        case ESP_RST_BROWNOUT: return "掉电/电压跌落(BROWNOUT)";
        case ESP_RST_SDIO:     return "SDIO";
        case ESP_RST_USB:      return "USB 复位(串口/烧录工具)";
        case ESP_RST_JTAG:     return "JTAG";
        case ESP_RST_EFUSE:    return "efuse 错误";
        case ESP_RST_PWR_GLITCH: return "电源毛刺";
        case ESP_RST_CPU_LOCKUP: return "CPU 锁死(双异常)";
        default:               return "未知";
    }
}
static const char *wake_cause_str(esp_sleep_wakeup_cause_t w)
{
    switch (w) {
        case ESP_SLEEP_WAKEUP_UNDEFINED: return "非深睡(上电/复位)";
        case ESP_SLEEP_WAKEUP_EXT1:      return "EXT1(按键)";
        case ESP_SLEEP_WAKEUP_TIMER:     return "定时器";
        case ESP_SLEEP_WAKEUP_GPIO:      return "GPIO";
        case ESP_SLEEP_WAKEUP_UART:      return "UART";
        case ESP_SLEEP_WAKEUP_TOUCHPAD:  return "触摸板";
        default:                         return "其它";
    }
}

/* ★ 2026-10-20: 把"异常复位"记进 NVS(只记非 USB 复位 —— USB 复位是烧录/开串口造成的,
 *   会盖掉我们要查的那条)。收藏夹开了 USB HID 之后串口就没了, 崩了也看不到 panic,
 *   只能靠这条"事后取证": 重启完串口回来, 发 `rst` 就能看到上次是 PANIC 还是 WDT。 */
static void rst_hist_record(esp_reset_reason_t r)
{
    if (r == ESP_RST_USB || r == ESP_RST_POWERON) return;   /* 烧录/上电, 不算异常 */
    nvs_handle_t h;
    if (nv_open("pst", NVS_READWRITE, &h) != ESP_OK) return;
    uint8_t hist[8] = {0};
    size_t n = sizeof(hist);
    nv_get_blob(h, "rst", hist, &n);
    uint8_t idx = hist[0];
    if (idx >= 8) idx = 0;
    hist[1 + idx] = (uint8_t)r;
    hist[0] = (uint8_t)((idx + 1) % 8);
    nv_set_blob(h, "rst", hist, sizeof(hist));
    nv_commit(h);
    nv_close(h);
}

void power_mgr_boot_diag(void)
{
    esp_reset_reason_t r        = esp_reset_reason();
    esp_sleep_wakeup_cause_t w  = wake_cause_first();      /* 2026-11-24: 位图取首个原因(仅日志) */
    bool ext1_wake              = woke_by_ext1();          /* 真相判定: 位图里有没有 EXT1 */
    int o = power_mgr_wake_origin();
    rst_hist_record(r);
    /* ext1_status: 触发本次唤醒的键掩码(按 GPIO 号; 0 = 非 EXT1 唤醒)。 */
    uint64_t ws = ext1_wake ? esp_sleep_get_ext1_wakeup_status() : 0;
    const char *which = (ws & PWR_MASK) ? "PWR"
                      : (ws & (1ULL << KEY_LEFT))  ? "左键"
                      : (ws & (1ULL << KEY_RIGHT)) ? "右键"
                      : ext1_wake ? "(无键位, 疑似噪声误触!)" : "-";
    ESP_LOGI(TAG, "开机: %s (%d) | 唤醒=%s (%d) | 关机来源=%s | 唤醒键=%s status=0x%llX "
                  "(PWR%d=%d LEFT%d=%d RIGHT%d=%d)",
             reset_reason_str(r), (int)r,
             wake_cause_str(w), (int)w,
             (o == POWER_OFF_MANUAL) ? "手动" : (o == POWER_OFF_AUTO) ? "休眠到点" : "非关机唤醒",
             which, (unsigned long long)ws,
             (int)PWR_KEY,     (ws & PWR_MASK) ? 1 : 0,
             (int)KEY_LEFT,    (ws & (1ULL << KEY_LEFT)) ? 1 : 0,
             (int)KEY_RIGHT,   (ws & (1ULL << KEY_RIGHT)) ? 1 : 0);
}
