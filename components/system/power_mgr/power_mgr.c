/* ============================================================================
 * power_mgr.c — 系统电源管理: 深睡/关机的唯一实现
 *
 * 本文件负责: 停射频 → 关音频 → GPS 停靠 → 卸 SD/关触摸/关屏 → 唤醒源与引脚
 * hold → 电源域 → 降频 → 屏 deinit → 引脚隔离 → 诊断汇总 → esp_deep_sleep_start()。
 * 不负责: 关机画面(UI 层刷白后调本模块) / 电池统计(power_stat 通过 pre_sleep 钩子)。
 * ⛔ 顺序/延时/判断条件都是现场约束, 不允许"顺手优化": 每一步都对应一个会让机器
 *    关不掉 / 秒自醒 / 整夜耗电的坑。
 * ==========================================================================*/
#include <stdbool.h>
#include <stdio.h>        /* printf/fflush: 断电前把关断证据挤出串口 */
#include "board_pins.h"   /* 按键/功放引脚的唯一来源 */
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
#include "ltc2954.h"     /* LTC2954 硬件关机 (KILL 脚由板型表给出) */
#include "svc_rtc.h"     /* 关机前把系统时间写回 DS3231MZ+ */
#include "svc_log.h"     /* 关机/深睡前日志落盘 (svc_log_flush_once) */
#include "st7305.h"
#include "bt_manager.h"
#include "wifi_manager.h"
#include "touch_panel.h"    /* touch_panel_power_down() / touch_panel_sleep() */
#include "audio_player.h"   /* audio_pa_force_off(): 进深睡前关功放并 hold 低电平 */
#include "gps.h"            /* gps_boot_park(): 进深睡前把 GPS 送进 backup 待机 */
#include "sd_scan.h"        /* sd_unmount(): 深睡卸卡, 卡进 idle */

#define TAG "PWR"

/* 物理键: PWR(btn_pwr) / KEY 左(btn_left) / BOOT 右(btn_right)，低电平按下（全部按板型表）。 */
#define PWR_KEY     (board_pins_get()->btn_pwr)   /* 按板型表 */
#define KEY_LEFT    (board_pins_get()->btn_left)
#define KEY_RIGHT   (board_pins_get()->btn_right)

#define PWR_MASK       (1ULL << PWR_KEY)
/* 唤醒掩码 = PWR + KEY 左。**故意不含 BOOT(btn_right/GPIO0)**:
 * GPIO0 是 strapping 脚且板上无外部上拉, 作 EXT1 源时深睡瞬间电平保不住
 * (关机前数字读=1, 深睡时变低) ⇒ 关机后立刻自唤醒。正常按键扫描里仍作 BOOT 键。
 * ⚠ 本宏只用于"开机时配置按键上拉"; 真正进深睡用的掩码是 wake_key_mask()。 */
#define ANY_KEY_MASK   (PWR_MASK | (1ULL << KEY_LEFT))
#define WAKE_LEVEL     ESP_EXT1_WAKEUP_ANY_LOW

#define KEY_RELEASE_WAIT_MS  3000   /* 等按键松开的最长时间(防卡死) */

/* 关机来源: 高 24 位 magic(掉电后 RTC 内存乱码 → 校验不通过), 低 8 位存来源。 */
#define ORIGIN_MAGIC   0x57000000u
#define ORIGIN_MASK    0xFFFFFF00u

RTC_NOINIT_ATTR static uint32_t s_off_origin;   /* 跨深睡保留的关机来源 */
static st7305_handle_t *s_lcd = NULL;
static void (*s_pre_sleep_hook)(void) = NULL;

/* ═══ 分阶段功耗诊断掩码 ═══
 * 默认 0x7F = 全部关闭 ⇒ **正式关机流程行为完全不变**(默认值不能改: 必须全关)。
 * 位: 0x01 屏 / 0x02 音频 / 0x04 SD / 0x08 触摸 / 0x10 GPS / 0x20 震动 / 0x40 引脚隔离
 * 每一位**只控制该阶段的硬件动作**, 关掉就真跳过, 不是只少打一行日志:
 *   0x01 屏 sleep_in+deinit · 0x02 音频 early+hold · 0x04 sd_unmount×2 + 总线 hold
 *   0x08 触摸 power_down+sleep · 0x10 gps_boot_park + TX hold 高 · 0x20 震动脚钉低 hold
 *   0x40 未用脚关上下拉 + rtc_gpio_isolate
 * 无掩码位的固定动作: bt_manager_disable / wifi_manager_disable / wifi_manager_force_off
 *   —— 任何档位都会执行; 要单独测射频得先加一位。
 * ⛔ 睡眠安全必需, 任何掩码都不能跳过: wait_keys_released / wake_src_set /
 *   wake_pins_hold / RTC_PERIPH 供电域 ON / 诊断后 150ms 延时 / esp_deep_sleep_start()。
 *   掩码只用来分项测电流, 不能造出"睡下去就醒不来"的组合。
 * 用法: remcon `sleepstage 0x13` ⇒ 只关屏+音频+GPS, 其余保持原状, 立刻深睡。 */
static uint32_t s_stage_mask = 0x7F;
void power_mgr_set_stage(uint32_t m) { s_stage_mask = m & 0x7F; }
void power_mgr_set_pre_sleep_hook(void (*cb)(void)) { s_pre_sleep_hook = cb; }

/* 并发的第二次关机请求: 不重复跑流程, 直接永久阻塞 (关机路径不返回, 没有"返回"语义)。
 * · 调用点只有 main.c 的 power_off_ui, 但上游 手动/自动/remcon 确实可能来自不同任务。
 * · 正常路径 esp_deep_sleep_start() 不返回 ⇒ 标志**不需要也不能清**(清了就允许第二次)。
 * · 异常返回走软重启, 标志保持 true —— 重启后 RAM 全清。
 * · 被拦下的任务 vTaskDelay(portMAX_DELAY): 不占 CPU、不持锁, 深睡/重启时一起消失。 */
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
     * EXT1(ANY_LOW) 会把浮空误判成"按下" → 关机瞬间自唤醒。所以必须补齐 RTC 域上拉。
     * 注: 只开 RTC 上拉(rtc_gpio_pullup_en)不动 IO_MUX, 数字读键不受影响;
     *     不要在这里调 rtc_gpio_init() —— 那会把 pad 路由到 RTC 功能, 数字读就断了。 */
    /* 只对 RTC 脚(0..21)开 RTC 上拉。电源键接的是 LTC2954 的 /INT(开漏输出) ——
     * **必须靠上拉才能读到高电平**, 而深睡时数字域上拉失效 ⇒ RTC 上拉是 /INT 有确定
     * 电平的前提, 不只是"防浮空误唤醒"。 */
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

/* ---- 深睡期间"锁住唤醒键的当前配置" ----
 * gpio_config() 配的上拉属于**数字域**, 深睡时数字域掉电 → 上拉失效 → 引脚浮空;
 * EXT1 是电平触发(ANY_LOW), 浮空脚被当成"按下" ⇒ 立刻自醒。
 * 官方手段: gpio_hold_en(pin) 锁存该 pad 的**当前有效配置**(含上拉), 再
 *   gpio_deep_sleep_hold_en() 让锁存在深睡期间生效。
 * ⛔ 不要用 rtc_gpio_init() 那条路: 它把 pad 切到 RTC 功能, 数字读键会失灵。
 * 释放: 醒来后由 app_board 的 gpio_hold_dis() 统一解。 */
static void wake_pins_hold(uint64_t mask)
{
    if (mask & PWR_MASK)             gpio_hold_en(PWR_KEY);
    if (mask & (1ULL << KEY_LEFT))   gpio_hold_en(KEY_LEFT);
    if (mask & (1ULL << KEY_RIGHT))  gpio_hold_en(KEY_RIGHT);
    gpio_deep_sleep_hold_en();   /* 幂等; audio_pa_force_off() 也会调 */
}

/* 深睡唤醒掩码: 默认策略 **只认 PWR**(btn_pwr), 其余键一律不作唤醒源。
 *
 * 微雪原版是唯一例外: 它的 PWR **不是 GPIO**(走电源锁存 IC U3/ECJ23001, 长按断电
 * 由硬件完成), 板上可读的键只剩 KEY(GPIO18) 与 BOOT(GPIO0) ⇒ 两个都进掩码, 任意键唤醒。
 *
 * ⚠ GPIO0 是 strapping 脚: 唤醒等于一次完整复位, 复位瞬间若 BOOT 还按着, 芯片会把
 *   GPIO0=低 当成下载模式。用户侧"按一下即松"即可, 固件无法代管。
 *
 * ⛔ 必须用运行时 board_pins_get()->id 判定(不许写编译期板型分支)。
 * IS_RTC_PIN 是**防御性过滤**: EXT1 只认 0~21, 若某块板把按键放到非 RTC 脚, 宁可少
 *   一个唤醒源, 也不能让 esp_sleep_enable_ext1_wakeup_io 返回错误(那会深睡后按不醒)。 */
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
 * EXT1 唤醒源**只在真正要深睡时注册**(power_mgr_off 内), 不开机常驻。
 *
 * 坑: 开机就把键脚登记成 EXT1 源的话, 屏保档的 tickless 浅睡会走
 *   esp_sleep_start() → ext1_wakeup_prepare() → rtcio_hal_function_select(RTCIO_LL_FUNC_RTC),
 *   把 pad 接到**模拟 RTC 模块**(RTC_IO MUX_SEL=1); 醒来没有任何代码把它切回数字域
 *   (rtc_gpio_deinit 只在 gpio_config 内部顺带调) ⇒ 该脚 gpio_get_level() 恒读 0,
 *   状态机停在 LONG_FIRED 误发 BACK / BT_SEARCH / HOME。
 * ⛔ IO_MUX 的 SLP_SEL(gpio_sleep_sel_dis) 与 RTC_IO 的 MUX_SEL 是不同寄存器里的不同位,
 *   前者挡不住后者。
 * ⛔ 不要"折中"成"注册 + 唤醒后切回来": esp_light_sleep_start() 由 IDF 空闲任务内部调用,
 *   固件没有可靠的醒来回调点。也不要改成 rtc_gpio_init() —— 同样的 MUX_SEL, 同样的坑。
 * 深睡唤醒能力不变: 注册就发生在入睡前那一刻; 两个深睡路径都会重新 wake_src_set()。
 * ═══════════════════════════════════════════════════════════════════════════ */
void power_mgr_pin_init(void)
{
    keys_config(ANY_KEY_MASK);
    /* RTC_PERIPH 保持供电: 深睡期间数字域掉电, 键脚的 RTC 上拉要靠这个域活着。
     * 与"EXT1 唤醒源注册"解耦, 不改功耗行为。 */
    esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON);
}

void power_mgr_init(st7305_handle_t *lcd)
{
    s_lcd = lcd;
    power_mgr_pin_init();
    /* LTC2954 硬件关机: 只配 KILL(板型表 pwr_kill, ①=GPIO15)这一脚。
     * 放在按键引脚配置之后, 保持"引脚类初始化集中在这里"的顺序。
     * 内部自带板型冲突检查: 冲突或无 2954 时直接返回、一个脚都不碰。 */
    ltc2954_init();
}

/* ---- 关机(不返回) ----
 * 顺序: 停射频 → 关音频(early) → GPS 停靠 → 关音频(hold) → 卸 SD/关触摸/关屏
 *       → 等键松开 → 设唤醒掩码并 hold → 电源域 → 降频 → 屏 deinit
 *       → 二次卸 SD/触摸复位 → SD 引脚 hold → 隔离未用脚 → 诊断 → 深睡。
 * 深睡瞬间禁用 flash/PSRAM 缓存, 屏保监督任务(PSRAM 栈刷屏)由调用方先挂起。 */
void power_mgr_off(int origin)
{
    /* 并发防重: 第二个调用者永久阻塞 —— 关机路径本来就不返回, 不能"返回后继续跑",
     * 否则会两套流程交叉关外设 / 两次 esp_deep_sleep_start()。 */
    if (__atomic_exchange_n(&s_off_entered, true, __ATOMIC_SEQ_CST)) {
        ESP_LOGW(TAG, "重复关机请求被拦下 (流程已在进行)");
        vTaskDelay(portMAX_DELAY);
    }

    /* 断电/深睡前把系统时间写回 DS3231。放在最前面: 此刻 I2C 总线(与触摸共用)还活着,
     * 后面关外设的流程不会再碰它。断电后芯片靠 VBAT 继续走时, 下次开机直接取这个时间。 */
    svc_rtc_save_now();

    /* 硬件断电可用时, 这一步就是**终点**: 停射频/GPS 停靠/落盘日志 全都不做 ——
     * KILL 拉低后整机彻底没电, 这些收尾没有意义, 只会让用户按完电源键干等 20~30 秒。
     * 等价于直接拔电池: SD 卡若有正在写的块会丢, 这是"强制关闭"的固有代价。
     * power_cut 内部: 拉低 KILL → 等 512ms+ 让芯片断开 EN; 真断电则永不返回,
     * 没断(未接硬件/KILL 线断)才继续往下走最小深睡兜底。 */
    const bool hw_cut = ltc2954_is_cut_requested() && ltc2954_is_hw_available();
    if (hw_cut) {
        /* 只做"断电前必须落地"的四件事(毫秒~几百毫秒级), 不进深睡/GPS 停靠/关射频:
         *   ① 音频 codec + 功放断电 —— 避免断电瞬间 POP, 顺手停 I2S
         *   ② 屏 sleep_in           —— 面板进休眠, 避免残影/扫描电流
         *   ③ 日志落盘              —— 断电后 RAM 缓冲全丢, 这是唯一机会(必须在 ④ 之前)
         *   ④ 卸 SD                 —— 让卡侧命令队列停干净再掉电
         * 然后拉低 KILL, 等 800ms(> 芯片 512ms 内部定时)。目标总耗时 ≤ 3 秒。 */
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

        /* ①c 震动: 停掉在播的花样, 并把 PWM 脚**显式拉低 + 下拉 + hold**。
         *   TM6604 的 EN 是硬件常开, 只看 PWM 电平; 断电瞬间 GPIO 变高阻 ⇒ 马达靠
         *   残余电量抖一下(听感"关机震一下")。hold 把"输出低+下拉"冻结在 RTC 域撑过掉电;
         *   下次开机 app_board_init 会 hold_dis 解开。 */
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

        /* 证据必须先发到串口再断电 —— 断电视同拔电池, UART 缓冲直接丢。
         * 这里 40ms 只为把上面那行日志挤出去, 不参与关断时序。 */
        printf("OFFDONE %lld ms\r\n", (long long)((esp_timer_get_time() - t0) / 1000));
        fflush(stdout);
        vTaskDelay(pdMS_TO_TICKS(40));

        ESP_LOGW(TAG, "快速收尾耗时 %lld ms ⇒ 拉低 KILL 断电",
                 (long long)((esp_timer_get_time() - t0) / 1000));
        ltc2954_power_cut();
        /* 带 2954 的板**不需要深睡**: KILL 拉低后芯片内部定时(~512ms)断 EN, 1s 内没电。
         * 只等断电; 真的没断(硬件故障)才做**最小深睡兜底**(仅电源键唤醒),
         * 保证不会以亮屏/射频状态挂着耗电。 */
        vTaskDelay(pdMS_TO_TICKS(1500));
        ltc2954_power_cut();                  /* 再拉一次：外设已全关，无副作用 */
        vTaskDelay(pdMS_TO_TICKS(1500));
        ESP_LOGE(TAG, "KILL 已拉低仍未断电(硬件故障?) ⇒ 最小深睡兜底");
        wake_src_set(wake_key_mask());        /* 只保留电源键唤醒 */
        esp_deep_sleep_start();
        esp_restart();                        /* 深睡异常返回的终极兜底 */
    }

    if (bt_manager_is_enabled())   bt_manager_disable();
    if (wifi_manager_is_enabled()) wifi_manager_disable();
    /* 再**无条件**收一次射频: wifi_manager_disable() 首行 `if (!s_enabled) return true;`,
     * 而模式可能已被切成 WIFI_MODE_NULL 并重新 esp_wifi_start() ⇒ 标志 false 但射频
     * 真在工作, 深睡期间整晚供着(20mA 量级)。这里不看标志, 只问驱动。 */
    wifi_manager_force_off();

    /* 音频 early 关断 —— 必须放在 gps_boot_park() **之前**: GPS 停靠要 4~15 秒,
     * 这期间 ES8311(5~10mA)、ES7210(20~30mA)、功放都还挂着。先关掉它们再做慢的 GPS。
     * ⚠ early 版故意不做 gpio_deep_sleep_hold_en(): 全局冻结 pad 会堵死随后的 GPS UBX,
     *   那次全局冻结由 GPS 之后的 audio_player_sleep_for_off() 补。 */
    if (s_stage_mask & 0x02) audio_player_sleep_for_off_early();

    /* 功放使能必须显式关断并 hold 低: 深睡时 GPIO 变高阻, 模块侧 SD 脚若有外部上拉,
     * 功放会在整个睡眠期间工作(几十 mA)。必须在 esp_deep_sleep_start 之前做。 */
    /* GPS(MAX-M10S) 必须显式送进软件待机, 并把 ESP 侧 TX 钉住:
     * ① 深睡期间没有任何代码会执行 ⇒ 还在跟踪就整夜 10~25mA(峰值 25mA), 待机只要 46µA。
     * ② GPS 的唤醒源是 **UART RX**: TX 浮空/拾噪会被当成起始位叫醒它, 醒后没人让它睡回去
     *    ⇒ gpio_hold_en 把 TX 冻在 UART 空闲高电平上, 从根上不给它边沿。
     * ⚠ 顺序: 先送待机(要发 UBX, UART 得还能工作) 再 hold。 */
    /* 用 gps_boot_park() 而不是 gps_sleep(): 后者首行 `if (!s_ready) return`, 而 GPS 是
     * 选装件平时没 init ⇒ PMREQ 从未发出, 模块整夜 10~25mA 跟踪。
     * gps_boot_park 自带「装 UART → 听 300ms → 该发才发 PMREQ → 卸驱动」, 不依赖 s_ready。 */
    /* gps_boot_park 只发 1 轮 PMREQ, 冷启动/正在搜星的模块可能丢第一帧;
     * 一旦失败, 深睡期间没有代码再补救 ⇒ GPS 整夜跟踪 10~25mA。 */
    /* hw_cut 下不需要 GPS 停靠: KILL 一拉低整机断电, GPS 的 VCC 也随之没电, 发 PMREQ
     * 纯属白等 —— 这是关机能从"二十几秒"降到"一秒"的关键。
     * 深睡路径仍必须停靠, 否则深睡期间 GPS 连续跟踪 10~25mA。 */
    if (!hw_cut && (s_stage_mask & 0x10)) {
        esp_err_t pr = gps_boot_park();
        /* BUSY(NOT_FINISHED) 不是"失败", 是"另一个停靠正在跑"(常见是 app_board 的开机
         * 停靠)。直接放弃 ⇒ GPS 电源常通, 带着 10~25mA 进深睡 ⇒ 按 100ms 轮询等它
         * 跑完(上限 8 秒)再正常发 PMREQ。
         * ⚠ 只对 NOT_FINISHED 等 —— 模块没就绪/没插是 INVALID_STATE, 等也没用。 */
        for (int i = 0; i < 80 && pr == ESP_ERR_NOT_FINISHED; i++) {
            vTaskDelay(pdMS_TO_TICKS(100));
            pr = gps_boot_park();
        }
        if (pr == ESP_ERR_NOT_FINISHED)
            ESP_LOGW(TAG, "GPS 停靠等待 8s 仍被占用(开机停靠未结束)");

        /* 撞 BUSY 时上面的循环已等到它做完, 不再叠加"重试 + verified 复核"——只会拖长关机。 */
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
     *   —— "GPS 送待机" 会静默失败, 深睡期间 GPS 继续 ~10mA。 */
    if (s_stage_mask & 0x02) audio_player_sleep_for_off();

    /* 关机前**唯一一次**日志落盘 —— 必须在 sd_unmount() 之前: 卸载后 s_mounted=false,
     * sd_is_mounted() 恒 false, 日志再也写不进这张卡。
     * · 不重试、不阻塞: 失败只记录, 绝不影响关机流程。
     * · 下面的提示在本行之后才产生, 不会进这次写出的文件(只上串口) —— 时序如此, 非 bug。
     * · 触摸/屏 deinit/引脚隔离/诊断汇总全在 sd_unmount() 之后, 一律不落盘(已知且接受)。 */
    {
        /* svc_log 已在 PRIV_REQUIRES 里, 直接用头文件声明 */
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

    /* ================= 睡前"能关的全关" =================
     * 目标: 除 MCU 的 RTC 域外, 所有外设进各自最低功耗态。
     * 顺序: 必须在最后一帧刷完之后, esp_deep_sleep_start 之前。 */
    /* ① TF 卡: 只声明没调用过 —— 卡在深睡里一直是待机态(0.5~2mA)。
     *    先卸载文件系统再断 VFS, 避免卡侧还挂着命令队列。 */
    if (s_stage_mask & 0x04) sd_unmount();
    /* ② 触摸 IC: RST 拉低 + hold。唤醒源是 EXT1 按键, 不靠触摸, 睡死没副作用。 */
    if (s_stage_mask & 0x08) touch_panel_power_down();
    /* 音频功放断电: PA_EN(GPIO46) 高=工作, 拉低即关断。不关的话功放静态电流是 mA 级,
     * 比深睡本身大几个数量级。直接拉低, 不依赖音频模块当前状态。 */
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
    /* ③ 屏: **完全关闭** (st7305_sleep_in, mode 2 = 0x28 + 0x10): Display OFF + Sleep In
     *    ⇒ 连内部升压 VGH/VGL 一起断, 面板待机 ~1-5µA。
     *    ⚠ 本板 lcd_rst 没接, 万一面板锁死只能拔电池(重刷无效)。
     *    要"可恢复的关显示"用 `remcon slptest 4`(只发 0x28)。 */
    /* 必须接住 sleep_in 的返回值: lcd_lock 超时(120ms)时面板**根本没进 sleep**, 仍在
     * 扫描(50~100µA)。se 在下面汇总里用, 汇总按真实状态输出。 */
    esp_err_t se = ESP_OK;
    if (s_stage_mask & 0x01) {
        se = st7305_sleep_in(s_lcd);
        if (se != ESP_OK)
            ESP_LOGE(TAG, "屏 sleep_in 失败(%s) ⇒ 面板仍在扫描(50~100µA)", esp_err_to_name(se));
    } else {
        ESP_LOGW(TAG, "[stage] 跳过屏 sleep_in (0x01 未置位)");
    }
    /* 不写死"全部关断"(分阶段诊断时它会是假话); 逐项真实状态由下面的诊断汇总按掩码给出。 */
    ESP_LOGI(TAG, "外设关断阶段完成 (stage mask=0x%02X, 屏 sleep mode=%d) — 明细见睡前汇总",
             (unsigned)s_stage_mask, st7305_get_sleep_mode());

    /* 唤醒掩码统一由 wake_key_mask() 按运行时板型给出: 普通板**固定只用 PWR**
     * (自动/手动关机一致); 微雪例外 —— 它的 PWR 不是 GPIO, 任意键唤醒。
     * 这里不再写死 PWR_MASK。 */
    const uint64_t mask = wake_key_mask();
    s_off_origin = ORIGIN_MAGIC | (uint32_t)((unsigned)origin & 0xFFu);

    /* 诊断: 关机前的三键电平(1=松开 0=按下)。某键恒 0 = 浮空/被外部拉低 → 会被 EXT1 误唤醒。 */
    ESP_LOGI(TAG, "关机前键电平: PWR(%d)=%d LEFT(%d)=%d RIGHT(%d)=%d",
             (int)PWR_KEY, gpio_get_level(PWR_KEY),
             (int)KEY_LEFT, gpio_get_level(KEY_LEFT),
             (int)KEY_RIGHT, gpio_get_level(KEY_RIGHT));

    wait_keys_released(mask);
    wake_src_set(mask);
    wake_pins_hold(mask);   /* 锁住唤醒键的上拉配置, 否则深睡数字域掉电→浮空→秒醒 */

    ESP_LOGI(TAG, "关机: 进入深睡 (来源=%s, 唤醒=%s, 掩码=0x%llX)",
             (origin == POWER_OFF_AUTO) ? "休眠到点" : "手动",
             (board_pins_get()->id == BOARD_ID_WEIXUE) ? "任意键(KEY/BOOT)" : "PWR 键单击",
             (unsigned long long)mask);
    if (s_pre_sleep_hook) s_pre_sleep_hook();   /* 结账"醒着段", 记下入睡时刻 (电池信息页用) */

    /* 深睡电源域: 纯软件开关, 能省几十 µA 到 ~1mA。
     *   · XTAL 断电(深睡用 RC32K 就够) · VDDSDIO 断电(flash/PSRAM, 醒来重初始化)
     *   · MODEM 断电 · **RTC_PERIPH 必须 ON** —— EXT1 唤醒依赖 RTC 域里的上拉, 关了就叫不醒 */
    /* 逐项记录 4 个域的返回值: 某个域没关成功(尤其 MODEM)WiFi/BLE 会一直供着(20mA 级),
     * 必须让"射频域到底断没断"可观测。 */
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
        /* ⚠ IDF 6.0 已移除 ESP_PD_DOMAIN_RTC_SLOW_MEM/RTC_FAST_MEM(S3 上不可单独断电)。 */
        else
            ESP_LOGI(TAG, "电源域: RTC_PERIPH=ON, XTAL/VDDSDIO/MODEM=OFF 全部生效");
    }

    /* ⚠ IDF 6.0 未公开 esp_brownout_disable()(无公开 API), 这一项放弃;
     * 关机功耗主要靠关功放/外设, brownout 那 ~15µA 先留着。 */

    /* 入睡前把 CPU 降到最低档。⚠ **深睡期间 CPU 断电, 调频对深睡电流没有影响**;
     * 这里只为收尾阶段少耗一点。真正有用的是屏保态降频, 在 wallpapers.c 的监督任务里。 */
    {
        esp_pm_config_t pm = { .max_freq_mhz = 80, .min_freq_mhz = 80, .light_sleep_enable = false };
        esp_pm_configure(&pm);
    }

    /* 微雪 LCD RST(GPIO41) 平时被强制拉高("释放"电平), 深睡前把它**拉低**并保持 ——
     * 屏已 deinit, RST 高会让面板复位电路持续耗电(其他板 lcd_rst 不接/不同, 不动)。
     * 属"屏(0x01)"阶段 —— 0x01 不给就跳过, 否则 `sleepstage 0` 仍会动屏。 */
    {
        const board_pins_t *bpw2 = board_pins_get();
        if ((s_stage_mask & 0x01) && bpw2->id == BOARD_ID_WEIXUE && bpw2->lcd_rst >= 0) {
            gpio_set_level((gpio_num_t)bpw2->lcd_rst, 0);
            gpio_hold_en((gpio_num_t)bpw2->lcd_rst);   /* 深睡期间保持低 */
            ESP_LOGI(TAG, "微雪: LCD RST(GPIO%d) 已拉低并 hold(省电)", bpw2->lcd_rst);
        }
    }

    /* 屏进低功耗(SPI 停 + 面板待机): ST7305 工作 ~50-100µA, 待机 ~1-5µA
     * (清屏已由 UI 层在请求前做过)。
     * deinit 与 sleep_in 同属"屏(0x01)"阶段: 不给 0x01 时两步都跳过, 否则会变成
     * "面板没关但 SPI 已停"的半关状态, 测出来的电流没法用。 */
    if (!(s_stage_mask & 0x01)) {
        ESP_LOGW(TAG, "[stage] 跳过屏 deinit (0x01 未置位)");
    } else if (s_lcd) {
        st7305_deinit(s_lcd);
        ESP_LOGI(TAG, "屏已 deinit(面板待机)");
    }

    ESP_LOGI(TAG, "深睡电源域: RTC_PERIPH=ON(唤醒用), XTAL/VDDSDIO/MODEM=OFF");

    /* TF 卡只卸载**一次**(上面 0x04 那块已卸过), 这里再卸是空操作, 只会把关机流程拖长。
     * 卡在深睡期间若保持"传输态", 待机电流可达几 mA; 卸载后进入 idle(µA 级)。
     * (深睡唤醒=完整重启 ⇒ 会重新 mount) */

    /* 触摸 IC 按入复位态 + I2C 上拉关掉: CST836U 工作电流 ~1mA, 没人复位就一直扫屏。
     * (tp_rst 的释放项在 app_board 的开机 gpio_deep_sleep_hold_dis() 里)。受 0x08 控制。 */
    if (s_stage_mask & 0x08) touch_panel_sleep();
    else ESP_LOGW(TAG, "[stage] 跳过触摸进复位 (0x08 未置位)");
    /* 卸载后 SD 总线闲着: CLK 钉低、CMD/D0 钉高(卡的空闲态), 避免引脚浮空被卡片当成
     * 时钟/命令噪声而反复醒来。归入 SD(0x04) 阶段 —— 不卸卡就不该动 SD 的引脚,
     * 否则 0x13 档改动了总线电平, 测出来的"SD 原状"是假的。 */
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

    /* **隔离所有不用的引脚**: ESP32-S3 的 IO 默认带内部上下拉, 外部电路驱动时会经
     * 上下拉电阻产生电流 ⇒ 增加深睡电流。除【唤醒键(必须留上拉)】【GPS TX(已 hold 高)】
     * 【功放脚(已 hold 低)】外全部 关上下拉 + rtc_gpio_isolate。
     * 这一步通常是深睡电流从 mA 级压到 µA 级的关键。 */
    {
        const int keep[3] = { PWR_KEY, KEY_LEFT, KEY_RIGHT };
        const gps_config_t *gc2 = gps_default_config();
        /* GPS 没启用 ⇒ 它的脚按"普通未用脚"处理(隔离), 不要留在白名单里 */
        int gpstx = (gps_is_ready() && gc2 && gc2->pin_tx >= 0) ? gc2->pin_tx : -1;
        const board_pins_t *bp = board_pins_get();
        int papin = bp ? bp->pa_pin : -1;

        /* 震动马达脚必须**钉低 + hold**, 绝不能浮空 (docs/硬件与IO.md: "TM6604 + 1508,
         * EN 靠电阻常开(10k→VBAT), ⛔ 禁 gpio_reset_pin()、禁浮空")。
         * 悬空会停在中间电平、驱动级长期半导通 ⇒ 深睡后仍有 mA 级电流。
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

        /* ⛔ 只处理**真正未使用**的脚: board_pins 里定义过的功能脚全部跳过。
         * 动到 I2C(触摸/编解码)/屏/SD/触摸 INT/RST 这些脚 ⇒ 深睡唤醒后 I2C 探测失败
         * ⇒ 板型识别回落到默认 ⇒ 触摸失灵 + 按键错位。 */
        int fn[40]; int fn_n = 0;
        #define KEEP_PIN(x) do { int _v=(int)(x); if (_v >= 0) fn[fn_n++ < 40 ? fn_n : 39] = _v; } while (0)
        if (bp) {
            KEEP_PIN(bp->lcd_dc);  KEEP_PIN(bp->lcd_cs);  KEEP_PIN(bp->lcd_sck); KEEP_PIN(bp->lcd_mosi);
            KEEP_PIN(bp->lcd_rst);
            KEEP_PIN(bp->tp_sda);  KEEP_PIN(bp->tp_scl);  KEEP_PIN(bp->tp_int);  KEEP_PIN(bp->tp_rst);
            KEEP_PIN(bp->codec_sda); KEEP_PIN(bp->codec_scl);
            /* ★ 2026-12-13 深睡唤醒无声: I2S 的 MCLK/BCLK/WS/DOUT/DIN 也是功能脚。
             *   原来漏在隔离名单里 ⇒ 深睡时被 rtc_gpio_isolate, 唤醒后 I2S "已使能"
             *   但焊盘不出时钟/数据, codec 寄存器全对却完全没有声音。 */
            KEEP_PIN(bp->i2s_mclk); KEEP_PIN(bp->i2s_bclk); KEEP_PIN(bp->i2s_ws);
            KEEP_PIN(bp->i2s_dout); KEEP_PIN(bp->i2s_din);
            KEEP_PIN(bp->sd_clk);  KEEP_PIN(bp->sd_cmd);  KEEP_PIN(bp->sd_d0);
            KEEP_PIN(bp->sd_cs);   KEEP_PIN(bp->sd_sck);  KEEP_PIN(bp->sd_mosi); KEEP_PIN(bp->sd_miso);
            /* LTC2954 两个脚必须留在白名单: GPIO15(KILL) 被 rtc_gpio_isolate 会切断上拉,
             * GPIO8 是电源键。少加任一脚可能让 KILL 断电失效或电源键读不到。
             * ⚠ 无 2954 的板型这两个值是 -1, KEEP_PIN 会跳过。 */
            KEEP_PIN(ltc2954_kill_pin());   KEEP_PIN(ltc2954_int_pin());
        }
        int niso = 0;
        /* 0x40(引脚隔离) 未置位 ⇒ 循环体一次都不执行(整段跳过)。
         * 写成循环条件而不套一层 if, 是为了不把整段缩进一级(diff 更好审)。 */
        for (int g = 0; (s_stage_mask & 0x40) && g <= 48; g++) {
            if (g == keep[0] || g == keep[1] || g == keep[2]) continue;  /* 唤醒键: 必须留上拉 */
            if (g == gpstx || g == papin || g == vibpin) continue;       /* 已 hold 固定电平 */
            int skip = 0;
            for (int j = 0; j < fn_n && j < 40; j++) if (fn[j] == g) { skip = 1; break; }
            if (skip) continue;                                          /* 功能脚一律不动 */
            /* 内部上下拉经 ~45kΩ 供电流, 每脚 10..50µA 且深睡期间仍然生效 ⇒
             * **先关上下拉**(全部引脚; rtc_gpio_isolate 只对 0~21 生效, 22~48 是空操作),
             * RTC 引脚再额外 isolate(切断数字域到 pad 的通路)。 */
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
     * 睡前诊断汇总: 每次关机把"每个外设到底关没关"一次列清, 便于和电流测量对账。
     * ⚠ 这是**软件状态**, 不是电流证据 —— 不许用日志推断实际电流。
     * ⚠ 必须在 esp_deep_sleep_start() 之前打完 —— 深睡期间没有任何代码会执行。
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
        /* 这几行必须跟着掩码说真话: 分项测电流时日志说"已关"而实际跳过了, 会把结论带偏。 */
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
    /* 深睡前必须让 UART 把日志真正发出去: esp_deep_sleep_start() 立刻断电,
     * 缓冲里没发完的日志直接丢失。10 行 ≈ 600B, 115200bps ≈ 52ms, 给 150ms 余量。 */
    vTaskDelay(pdMS_TO_TICKS(150));

    /* ⛔ 不要在这里卸载控制台驱动(usb_serial_jtag_driver_uninstall): 它与 remcon 任务的
     * 阻塞 read(STDIN) 竞态 —— 卸载释放环形缓冲后 VFS 的 `assert(c != NONE)` 会 panic
     * (CRASH rst=4 task=remcon), 本该干净断电/深睡却先重启。
     * 对省电零贡献: 深睡=完整复位, USB 外设/中断/缓冲本来就会全部重来; 硬件断电路径
     * 下一秒整机没电。⛔ 不要为了"看起来更省电"把它加回来。 */
    /* LTC2954 硬件断电(最后一步, 顺序很关键): 走到这里意味着"数据已落盘 / SD 已卸载 /
     * 触摸·屏已关 / 引脚已隔离"全部完成, 正是可以让硬件真断电的时刻。
     * · 有芯片 → 拉低 KILL, 芯片内部定时到点后断开 EN → 整机断电(本行不返回)。
     * · 无芯片 → 只把 KILL 放回安全电平后立刻返回, 关机由下面的深睡完成。
     * ⚠ 必须在**所有日志打印完**之后: 拉低 KILL 后定时到点就断电, 后面的日志看不到。 */
    ltc2954_power_cut();

    esp_deep_sleep_start();
    /* ⛔ 理论不可达(esp_deep_sleep_start 标了 noreturn)。万一真返回: 外设已全关、
     * 唤醒键已 hold、屏已 deinit —— 绝不能清 s_off_entered 接着跑(那是带着关掉的硬件
     * 继续运行, 且之后所有关机请求都被防重入拦死)。走 esp_restart 重新初始化。 */
    ESP_LOGE(TAG, "esp_deep_sleep_start() 异常返回 ⇒ 软重启恢复 (防重入标志保持 true)");
    esp_restart();
    /* 不返回 */
}

/* IDF v6 起 esp_sleep_get_wakeup_cause() 已废弃, 用 esp_sleep_get_wakeup_causes():
 * 返回**唤醒源位图**(位号 = BIT(ESP_SLEEP_WAKEUP_xxx)), 多源同时唤醒不丢信息。
 * 本文件只关心"这次是不是 EXT1(RTC_IO 按键)唤醒", 位测试即可。 */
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
 * **按一下 PWR 即开, 不要求长按**。判定用 EXT1 唤醒状态(记录是哪个脚把芯片叫醒),
 * 与松手与否无关 —— 不能用 gpio_get_level 读当前电平: 唤醒本身要几十毫秒, 单击
 * (约 100ms)在醒来时往往已松手, 会被判成误触打回深睡。
 * MANUAL / AUTO 两条路径行为一致; 非关机唤醒(上电/复位)无 s_off_origin 标记, 直接放行。
 * ⚠ 硬件前提: 只有 PWR 是 GPIO 的板子才适用。微雪原版的 PWR 走电源锁存 IC
 *   U3/ECJ23001, 长按断电由硬件完成, 固件只能影响"从深睡唤醒后是否放行"这一段。 */
void power_mgr_wake_gate(void)
{
    if (!woke_by_ext1()) return;
    if ((s_off_origin & ORIGIN_MASK) != ORIGIN_MAGIC) return;      /* 非本模块记录 → 放行 */

    /* 掩码按运行时板型取: 微雪=任意键(KEY/BOOT), 其余板=仅 PWR。 */
    const uint64_t wmask = wake_key_mask();
    keys_config(wmask);

    /* 防误触三层:
     *   ① 唤醒源只有 wmask 里那几个脚, 且带 RTC 上拉(wake_src_set / keys_config), 浮空不触发;
     *   ② 仍是 EXT1 且仍是本模块记录的关机(magic 校验, 见上面两行 return);
     *   ③ 放行前 wait_keys_released, 避免残余按下在进系统后触发锁屏。
     * 微雪: wmask = KEY|BOOT ⇒ 这两个键任意一个都能开机。 */
    if ((esp_sleep_get_ext1_wakeup_status() & wmask) == 0) {
        /* 唤醒源不在 wmask 内(浮空/别的脚) → 误触: 直接回深睡 */
        wait_keys_released(wmask);
        s_off_origin = ORIGIN_MAGIC | (s_off_origin & 0xFFu);   /* 保留原来源(自动/手动), 只重写 magic */
        wake_src_set(wmask);
        /* 进深睡前的不变量: 功放必须关断并 hold 低(此路径在 app_board_init 之前, 不能漏)。
         * GPS 同理必须显式送进软件待机, 并把 ESP 侧 TX 钉住:
         * ① 深睡期间没有任何代码会执行 ⇒ 还在跟踪就整夜 10~25mA, 待机只要 46µA。
         * ② GPS 的唤醒源是 **UART RX**: TX 浮空/拾噪会被当成起始位叫醒它, 醒后没人让
         *    它睡回去 ⇒ gpio_hold_en 把 TX 冻在 UART 空闲高电平, 从根上不给它边沿。
         * ⚠ 顺序: 先送待机(要发 UBX, UART 得还能工作) 再 hold。 */
        gps_sleep();
        /* GPS 是选装件: 没开启就一个脚都别碰, 免得 hold 一个已被别的模块占用的引脚。 */
        if (gps_is_ready()) {
            const gps_config_t *gc = gps_default_config();
            if (gc && gc->pin_tx >= 0) {
                gpio_hold_en((gpio_num_t)gc->pin_tx);   /* 冻住当前电平 (UART 空闲 = 高) */
                ESP_LOGI(TAG, "GPS 已送待机, TX(GPIO%d) 已 hold 在高电平", gc->pin_tx);
            }
        }

        /* ⚠ 必须放在 GPS 之后调用: 这行内部会 gpio_deep_sleep_hold_en() + hold 功放脚,
         *   把 pad 冻住。放在前面会把 UART TX 也冻上, 上面那条 UBX 就发不出去。 */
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

int power_mgr_wake_origin(void)
{
    if (!woke_by_ext1()) return -1;
    if ((s_off_origin & ORIGIN_MASK) != ORIGIN_MAGIC) return -1;
    return (int)(s_off_origin & 0xFFu);
}

/* 复位/唤醒原因 → 人话: 数字码要翻手册, 日志里直接可读才算第一手信息。 */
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

/* 把"异常复位"记进 NVS, 只记非 USB 复位(USB 复位是烧录/开串口造成的, 会盖掉要查的
 * 那条)。开了 USB HID 后串口不可用, 崩了看不到 panic, 只能靠 `rst` 事后取证。 */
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
    esp_sleep_wakeup_cause_t w  = wake_cause_first();      /* 位图取首个原因(仅日志) */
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
