/**
 * @file vibrator.c
 * @brief 震动马达驱动 (V1.4.x: TM6604 线性驱动, PWM 直驱 LRA)
 *
 * TM6604 为国产线性马达驱动 IC (SOT23-6, PWM 输入, 差动桥式输出).
 * 输入 PWM 频率应等于 LRA 谐振频率 (常见 150~250Hz), 占空比控制输出强度;
 * EN 高有效, 拉低即关断输出省电. 芯片无寄存器/无探测手段, 上电即用.
 *
 * 接线 (2026-10-04 分支 board/xiaozhi-s3-core, 小智 ESP32-S3-AI-2E 核心模块板):
 *   Pin1 OUT+ ──┐        ┌── Pin3 OUT-
 *   Pin2 GND  ── GND
 *   Pin4 VDD  ── 3.3V
 *   Pin5 PWM  ── **GPIO6**  (旧固件里彻底闲置 —— tone_player 改走 I2S 后释放; 原 42→48 两次都作废)
 *   Pin6 EN   ── (新板震动电源默认常开, 不再由 MCU 控制)
 *
 * V1.4.x: 触发分三档, 互斥仲裁 (后发起停前者):
 *   - 单次 tap  (vibrator_tap): 按键/菜单/拖动反馈
 *   - 预设花样 (vibrator_play_pattern): 段式序列定时器逐段推进
 *   - 随音乐震动 (vibrator_music_mode): 内部任务采样音频振幅表实时映射
 */
#include "vibrator.h"
#include "audio_player.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/timers.h"
#include "esp_log.h"
#include <stdlib.h>
#include <string.h>

#define TAG "VIB"

/* ============ 驱动方式 ============ */
typedef enum { VIB_NONE = 0, VIB_TM6604 = 1 } vib_mode_t;

/* ---- TM6604 PWM 直驱 LRA ---- */
/* ★★ 2026-10-04 (分支 board/xiaozhi-s3-core) —— 引脚来源已核准: **厂商规格书 v1.0**
 *
 * 模块 `ESP32-S3-AI-2E` 只有 **24 个可用 GPIO**:
 *   0,1,2,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,41,42,43,44
 * 另有 **12 个被模块内部占用, 一律不可用**:
 *   IO3=VOP(功放+)      IO21=VBAT            IO35=LGS4056_DONE   IO36=LGS4056_CHRG
 *   IO37=MIC1P          IO38=MIC1N+codec I2C_SDA                IO39=MIC2P
 *   IO40=MIC2N          IO45=VBUS_5V         IO46=VON(功放−)
 *   IO47=VSYS_IN+codec I2C_SCL                                  IO48=VSYS_OUT
 *
 * ⛔⛔ **上一版曾把 PWM 挪到 GPIO48 —— 那是错的**: 48 = `VSYS_OUT`, 是模块"电池→系统"
 *   的**电源通路输出脚**(不接开关时它和 VSYS_IN 要短接)。把它接到 LEDC 输出等于
 *   拿 PWM 去斩电源输入, 会直接把板子带进不稳定态。
 * ✅ 现用 **GPIO6** —— 旧固件里**彻底闲置**(`user_config.h`: tone_player 改走 I2S 后 GPIO6 释放;
 *   全仓无任何引用), 且在模块 24 个可用脚内。
 *   ⛔ 不要用 GPIO4: 它在旧固件里是**电池 ADC (ADC1_CH3)**(`board_battery.c`),
 *      拿 LEDC 去驱动会把电量采样搅成垃圾。
 * ⚠ 原 GPIO42 让给了 LCD 片选(42 同样在 24 个可用脚里 ✓)。 */
#include "board_pins.h"
/* ★★ 2026-10-18: 震动脚改成**运行时**从板型表取（小智=8 / 微雪=48 / 标准扩展=48）。
 *   原来是 `BOARD_IS_WEIXUE ? 48 : 8` —— 编译期常量，一个固件通吃三块板时
 *   换板不会变 ⇒ 微雪板上拿 GPIO8（= 微雪的 I2S DOUT）去斩 PWM，音频直接废。 */
static gpio_num_t s_vib_pin = GPIO_NUM_NC;
/* ★ 2026-12-02: 第二马达脚(小智开关版 43/44 双保险)。两个脚挂**同一个 LEDC 定时器**
 *   的两个通道, 占空比永远一起写 ⇒ 板子把马达接在哪个脚上都能震。 */
static gpio_num_t s_vib_pin2 = GPIO_NUM_NC;
#define VIB_CHANNEL2  (VIB_CHANNEL + 1)
#define VIB_TIMER     LEDC_TIMER_1
#define VIB_CHANNEL   LEDC_CHANNEL_1
#define VIB_RES       LEDC_TIMER_8_BIT
/* ★★ 2026-10-13 关键: 原来用 LEDC_LOW_SPEED_MODE。项目开了 esp_pm(电源管理),
 *   开机一段时间后进入省电(DFS/自动 light sleep) 时**低速 LEDC 的时钟源会被关**,
 *   ⇒ 表现为"ledc_set_duty 一直返回成功, 但引脚不再输出波形" ⇒ 震动"开机正常, 一会儿后失效"。
 *   高速模式(LEDC_LOW_SPEED_MODE)走 APB 时钟, 不受 DFS 影响 ⇒ 全程都有波形。 */
#define VIB_RES_MAX   255
/* PWM 频率 = LRA 谐振频率: 常见 150~250Hz, 不同马达按实际谐振点调整. */
#define VIB_RES_FREQ  190

static vib_mode_t s_mode = VIB_NONE;
static bool       s_enabled = true;   /* 硬件总开关: ui||game 任一开则开 */
static bool       s_vib_ui   = true;  /* ① UI 震动: 触摸点击 / 菜单导航 / 设置调整 (含原"触摸反馈") */
static bool       s_vib_game = true;  /* ② 游戏震动: 引擎内按键 (各引擎"引擎优化→触摸震动"可再细分) */
/* ③ 阅读页静音 (2026-11-22): 「书库 → 阅读优化 → 震动」关掉时置位.
 *    只挡 vibrator_click() —— 阅读器里点按/翻页不震, 其它页面的点击反馈不受影响.
 *    由 book_reader 在 开关变化/进入/退出 阅读器 时下发, 退出时必须复位. */
static bool       s_reader_mute = false;
static TimerHandle_t s_tap_timer = NULL;
static TimerHandle_t s_pat_timer = NULL;

/* V1.4.x 前向声明: 花样/音乐震动实现位于文件后部, init/set_enabled 先引用 */
static void pat_timer_cb(TimerHandle_t t);
static volatile bool s_music_on;

/* ================= PWM 输出 (LEDC) =================
 * ★ 2026-10-04: 原来这里还有一条 "EN 引脚(GPIO48) 随输出开关" 的省电路径。
 *   新板震动电源默认常开 + GPIO42 归了屏 CS ⇒ EN 与 PWM 合并到 GPIO48 一根线,
 *   drv_enable()/VIB_EN_PIN 整条删掉 (停止震动 = duty 归 0)。 */
static bool ledc_init(void) {
    /* ★★★ 2026-11-21 linit「开机/关机一直震」: 这里**不再用 gpio_reset_pin**。
     *   gpio_reset_pin 会把脚切成"输入 + 上拉"再交给 LEDC —— 对 TM6604 这种
     *   EN 硬件常开、只看 PWM 电平的驱动, 上拉就等于"持续通电" ⇒ 初始化瞬间抖一下,
     *   极端情况(复位慢/被 hold)就是长震。改为**一开始就配成输出低**, 从"明确关断"起步。 */
    {
        gpio_config_t off = {
            .pin_bit_mask = 1ULL << s_vib_pin,
            .mode = GPIO_MODE_OUTPUT,
            .pull_up_en = 0, .pull_down_en = 0, .intr_type = GPIO_INTR_DISABLE,
        };
        gpio_config(&off);
        gpio_set_level(s_vib_pin, 0);
    }
    ledc_timer_config_t tc = {
        .speed_mode = LEDC_LOW_SPEED_MODE, .timer_num = VIB_TIMER,
        .duty_resolution = VIB_RES, .freq_hz = VIB_RES_FREQ, .clk_cfg = LEDC_AUTO_CLK,
    };
    /* ★ 2026-10-31: 原来失败走 ESP_LOGD，而 sdkconfig 的 CONFIG_LOG_MAXIMUM_LEVEL=3
     *   ⇒ 这句在编译期就被裁掉 ⇒ "震动初始化失败但没有任何错误日志"（正是排障时最难受的状态）。
     *   改成 WARN 并带上错误码与引脚号，启动日志一眼能看出卡在哪一步。 */
    esp_err_t e = ledc_timer_config(&tc);
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "LEDC timer 配置失败: %s (GPIO%d, %dHz, %dbit) ⇒ 震动不可用",
                 esp_err_to_name(e), (int)s_vib_pin, VIB_RES_FREQ, 8);
        return false;
    }
    ledc_channel_config_t ch = {
        .gpio_num = s_vib_pin, .speed_mode = LEDC_LOW_SPEED_MODE, .channel = VIB_CHANNEL,
        .timer_sel = VIB_TIMER, .duty = 0, .hpoint = 0,
    };
    e = ledc_channel_config(&ch);
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "LEDC channel 配置失败: %s (GPIO%d, ch%d) ⇒ 震动不可用",
                 esp_err_to_name(e), (int)s_vib_pin, (int)VIB_CHANNEL);
        return false;
    }
    ledc_update_duty(LEDC_LOW_SPEED_MODE, VIB_CHANNEL);
    /* ★ 2026-12-02: 第二脚(若配置)挂同一 timer 的下一通道, duty 一起写 */
    if (s_vib_pin2 != GPIO_NUM_NC) {
        ledc_channel_config_t ch2 = {
            .gpio_num = s_vib_pin2, .speed_mode = LEDC_LOW_SPEED_MODE, .channel = VIB_CHANNEL2,
            .timer_sel = VIB_TIMER, .duty = 0, .hpoint = 0,
        };
        if (ledc_channel_config(&ch2) == ESP_OK) {
            ledc_update_duty(LEDC_LOW_SPEED_MODE, VIB_CHANNEL2);
            ESP_LOGI(TAG, "第二马达脚已并联: GPIO%d (ch%d)", (int)s_vib_pin2, (int)VIB_CHANNEL2);
        } else {
            s_vib_pin2 = GPIO_NUM_NC;
            ESP_LOGW(TAG, "第二马达脚 GPIO 配置失败, 只用 GPIO%d", (int)s_vib_pin);
        }
    }
    return true;
}

/* ================= 实际输出 ================= */
static void out_set(uint8_t strength01) {   /* strength 0..100 */
    uint32_t duty = ((uint32_t)strength01 * VIB_RES_MAX) / 100;
    if (duty > VIB_RES_MAX) duty = VIB_RES_MAX;
    /* ★★ 2026-10-13 关键修复: 驱动芯片是 **TM6604 + 线性马达**, 它是**边沿触发**型 ——
     *   振动由输入信号的"上升沿"触发。原实现直接 out_set(255) 后 duty 一直是 255(恒高),
     *   第二次 tap 时电平**没有变化 ⇒ 没有新边沿 ⇒ 不触发** ⇒ 表现为"开机震一下, 之后再也不震"
     *   (串口实测: 每次 tap 都 out_set duty=255/255, LEDC 写入成功, 但马达不动)。
     *   ⇒ 现在每次输出前**先把 duty 清 0 产生下降沿, 短暂保持, 再拉起来产生新上升沿**。 */
    /* ★★★ 2026-10-13 关键防御: 一旦 `gpio_deep_sleep_hold_en()` 被调用过
     *   (audio_pa_force_off 里会调, 时间点正是"开机几秒后"), 处于 hold 状态的引脚
     *   会被**冻结在当前电平** ⇒ LEDC 写 duty 一切正常但**引脚不再变化** ——
     *   与实测现象完全一致("开机前几秒能震, 之后彻底没反馈")。
     *   ⇒ 每次输出前**显式解冻** GPIO8, 确保 LEDC 能真正驱动它。 */
    gpio_hold_dis(s_vib_pin);
    ledc_set_duty(LEDC_LOW_SPEED_MODE, VIB_CHANNEL, 0);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, VIB_CHANNEL);
    if (s_vib_pin2 != GPIO_NUM_NC) {
        ledc_set_duty(LEDC_LOW_SPEED_MODE, VIB_CHANNEL2, 0);
        ledc_update_duty(LEDC_LOW_SPEED_MODE, VIB_CHANNEL2);
    }
    esp_rom_delay_us(300);                       /* 保证下降沿被芯片看到 */
    ledc_set_duty(LEDC_LOW_SPEED_MODE, VIB_CHANNEL, duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, VIB_CHANNEL);
    if (s_vib_pin2 != GPIO_NUM_NC) {
        ledc_set_duty(LEDC_LOW_SPEED_MODE, VIB_CHANNEL2, duty);
        ledc_update_duty(LEDC_LOW_SPEED_MODE, VIB_CHANNEL2);
    }
}
static void out_off(void) {
    if (s_mode == VIB_NONE) return;
    ledc_set_duty(LEDC_LOW_SPEED_MODE, VIB_CHANNEL, 0);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, VIB_CHANNEL);
    if (s_vib_pin2 != GPIO_NUM_NC) {
        ledc_set_duty(LEDC_LOW_SPEED_MODE, VIB_CHANNEL2, 0);
        ledc_update_duty(LEDC_LOW_SPEED_MODE, VIB_CHANNEL2);
    }
}

/* 定时到点关闭震动 (非阻塞 tap 用) */
static void tap_timer_cb(TimerHandle_t t) { (void)t; out_off(); }

/* ================= 对外接口 ================= */
void vibrator_init(void) {
    if (s_mode != VIB_NONE) return;
    /* ★ 每次 init 都按当前板型表取脚（换板后 hw_cfg 已把表切好） */
    s_vib_pin = (gpio_num_t)board_pins_get()->vib;
    {   /* ★ 2026-12-02: 第二马达脚(-1 = 没有) */
        int v2 = board_pins_get()->vib2;
        s_vib_pin2 = (v2 >= 0) ? (gpio_num_t)v2 : GPIO_NUM_NC;
    }
    if ((int)s_vib_pin < 0) {
        ESP_LOGW(TAG, "本板无震动脚 (板型表 vib=-1), 震动不可用");
        return;
    }
    if (!ledc_init()) {
        ESP_LOGD(TAG, "LEDC PWM 配置失败 (GPIO%d), 震动不可用", (int)s_vib_pin);
        return;
    }
    s_mode = VIB_TM6604;
    s_tap_timer = xTimerCreate("vib_tap", pdMS_TO_TICKS(50), pdFALSE, NULL, tap_timer_cb);
    s_pat_timer = xTimerCreate("vib_pat", pdMS_TO_TICKS(50), pdFALSE, NULL, pat_timer_cb);
    ESP_LOGI(TAG, "震动驱动就绪: PWM=GPIO%d (%dHz), 电源默认常开 (无 EN 脚)",
             (int)s_vib_pin, VIB_RES_FREQ);

    /* ★★★ 2026-11-21 linit「默认不震动」: 删除原先那次开机短震 vibrator_tap_ui(70,100)。
     *   那是 2026-10-13 为了盖住"GPIO8 浮空被误触发"而有意补的反馈, 现在起点已经
     *   在 app_main / app_board / 本函数三处主动拉低, 不需要再用一次真震去掩盖。
     *   ⇒ 开机全程静默, 只有用户真的操作(按到"UI 震动"开着的场景)才震。 */
}

bool vibrator_ready(void) { return s_mode != VIB_NONE; }

/* ★ 2026-11-24: 马达独占闸门 (见头文件). 只挡"会起定时器/写占空比"的旧入口,
 *   不挡 vibrator_set/stop —— haptic 正是靠这两个输出。 */
static volatile bool s_haptic_owns = false;
void vibrator_set_owner_haptic(bool on) { s_haptic_owns = on; }

/* ★ 2026-11-24: 语义钩子 (见头文件). 只在效果库成功起播时返回 true ⇒ 调用点不变,
 *   "丰富震动"关闭/被拒时自动落到下面的基础 tap, 行为与旧固件一致。 */
static vib_rich_hook_t s_rich_hook = NULL;
void vibrator_set_rich_hook(vib_rich_hook_t fn) { s_rich_hook = fn; }

/* 返回 true = 这次反馈已被效果库接管 */
static bool rich_take(vib_sem_t sem, uint16_t ms, uint8_t strength) {
    if (!s_rich_hook) return false;
    return s_rich_hook(sem, ms, strength);
}

/* 每类语义的**基础震动**档 (= 丰富震动关闭时的手感, 刻意保持与旧固件一致):
 *   tick 沿用快速栏的轻档(8ms/60), 其余沿用点击档(18ms/100), 游戏沿用 20ms/120。 */
static void sem_defaults(vib_sem_t sem, uint16_t *ms, uint8_t *str)
{
    switch (sem) {
    case VIB_SEM_TICK:     *ms = 8;  *str = 60;  break;
    case VIB_SEM_STEP:     *ms = 12; *str = 80;  break;   /* 调值一格: 明显强于列表滚动 */
    case VIB_SEM_ALERT:    *ms = 45; *str = 100; break;   /* 重提示: 比普通点击长一档 */
    case VIB_SEM_GAME:     *ms = 20; *str = 120; break;
    case VIB_SEM_CONFIRM:
    case VIB_SEM_BACK:
    case VIB_SEM_DELETE:
    case VIB_SEM_FAV:
    case VIB_SEM_BOUNDARY:
    default:               *ms = 18; *str = 100; break;
    }
}

/* 统一出口: 开关判定 → 独占闸门 → 效果库 → 基础 tap */
static void sem_fire(vib_sem_t sem, uint16_t ms, uint8_t strength)
{
    if (s_mode == VIB_NONE || !s_enabled) return;
    if (sem == VIB_SEM_GAME) {
        if (!s_vib_game) return;
    } else {
        if (!s_vib_ui) return;
        /* 阅读页静音 / 关机确认 期间不震 (只挡 UI 反馈, 不挡游戏) */
        if (s_reader_mute) return;
    }
    if (s_haptic_owns) return;                 /* 效果播放中: 让路, 免得半路清零 */
    if (rich_take(sem, ms, strength)) return;
    vibrator_tap(ms, strength);
}

void vibrator_sem(vib_sem_t sem)
{
    uint16_t ms; uint8_t str;
    sem_defaults(sem, &ms, &str);
    sem_fire(sem, ms, str);
}

/* V1.1.0: 总开关 (由「震动反馈」设置调用) */
void vibrator_set_enabled(bool en) {
    s_enabled = en;
    if (!en) {
        s_music_on = false;            /* 音乐震动任务下个循环退出 */
        vibrator_stop_pattern();
        out_off();                     /* 停震: duty 归 0 */
    } else {
        /* 开开关不立刻输出, 等首次震动时再设 duty (省电, 且避免上电就抖一下) */
    }
}

/* ★ 2026-10-24 linit 定: **只保留两个开关**
 *   ① UI 震动  = 触摸点击(原"触摸反馈"合并进来) + 菜单导航 + 设置调整
 *   ② 游戏震动  = 引擎/游戏内的按键
 *   关掉哪个, 对应那类就彻底不震 (不再"任一开就都震")。
 *   两个都关 → 硬件总开关关, duty 归 0 (新板电源常开, 无法靠 EN 断电). */
void vibrator_set_ui_enabled(bool en) {
    s_vib_ui = en;
    vibrator_set_enabled(s_vib_ui || s_vib_game);
}
void vibrator_set_game_enabled(bool en) {
    s_vib_game = en;
    vibrator_set_enabled(s_vib_ui || s_vib_game);
}
void vibrator_tap_ui(uint16_t ms, uint8_t strength) {
    /* 旧入口: 按"分量"归语义 —— 强档(≥90%)算确认, 轻档算移动一格。
     * 这样不改任何调用点, 快速栏(8/60)自动变 tick, 菜单(18/100)变 confirm。 */
    sem_fire(strength >= 90 ? VIB_SEM_CONFIRM : VIB_SEM_TICK, ms, strength);
}
void vibrator_tap_game(uint16_t ms, uint8_t strength) {
    /* 只认"游戏震动"开关 —— 与 UI 震动彻底拆开(linit 2026-10-24): 关掉游戏震动后,
     * 游戏里就该完全不震, 不再借用 UI 通道. 各引擎还可用「引擎优化→触摸震动」再细分。 */
    sem_fire(VIB_SEM_GAME, ms, strength);
}

void vibrator_set(uint8_t strength) {
    if (s_mode == VIB_NONE || !s_enabled) return;
    out_set(strength);
}

void vibrator_stop(void) {
    if (s_mode == VIB_NONE) return;
    if (s_tap_timer) xTimerStop(s_tap_timer, 0);
    vibrator_stop_pattern();
    out_off();
}

void vibrator_buzz(uint16_t ms) {
    if (s_mode == VIB_NONE || !s_enabled) return;
    if (s_haptic_owns) return;              /* haptic 播放在独占马达 */
    if (ms == 0) { vibrator_stop(); return; }
    out_set(100);
    vTaskDelay(pdMS_TO_TICKS(ms));
    out_off();
}

/* V1.1.0: 非阻塞单次震动: ms 时长, strength 0~100 强度 */
void vibrator_tap(uint16_t ms, uint8_t strength) {
    if (s_mode == VIB_NONE || !s_enabled) return;
    /* ★ 2026-11-24: haptic 独占期间**连定时器都不许起** —— 旧实现的 tap 到点会 out_off(),
     *   正好把正在播的效果段清零, 表现为"点到别处, 效果半截没了"。 */
    if (s_haptic_owns) return;
    vibrator_stop_pattern();   /* 单次震动停掉在播花样 */
    out_set(strength);
    if (s_tap_timer) {
        /* ★★★ 2026-11-23: 三个调用原来都用 0 阻塞, 而 FreeRTOS 的命令队列满时
         *   它们**只返回 pdFAIL、不打任何日志**。一旦 xTimerChangePeriod 失败,
         *   定时器根本没启动 ⇒ 没人调 out_off() ⇒ duty 永久停在 255 = 震动不停。
         *   (与"点电子木鱼后震动持续不停"的现场一致; 应用崩溃只是它的另一种成因。)
         *   ⇒ 启动失败必须**同步兜底关断**, 宁可阻塞 ms(通常 ≤100)也不能让马达常振。 */
        /* ★★★ 2026-11-24 linit「连点震动跟不上」: 这里原来发 **3 条**定时器命令
         *   (xTimerStop + xTimerChangePeriod + xTimerStart)。每条都要进 FreeRTOS
         *   定时器守护任务的命令队列(默认深度 10), 而连点时 tap 间隔只有几十毫秒,
         *   队列一积压, "改周期"被推迟执行 ⇒ 震动比手指晚几十毫秒才起来, 主观就是
         *   "不跟手/连续快点没反应"。
         *   xTimerChangePeriod 的语义本身就是"重置到期时间, 未运行则启动" ⇒ 单条等价于
         *   停+改+启, 命令数 3→1。失败兜底(同步 delay + 关断)原样保留, 防止马达常振。 */
        if (xTimerChangePeriod(s_tap_timer, pdMS_TO_TICKS(ms), 0) != pdPASS) {
            ESP_LOGW(TAG, "tap 定时器启动失败(命令队列满) ⇒ 同步关断 %ums", (unsigned)ms);
            vTaskDelay(pdMS_TO_TICKS(ms));
            out_off();
            return;
        }
    } else {
        vTaskDelay(pdMS_TO_TICKS(ms));
        out_off();
    }
}

/* ================= V1.4.x: 预设花样 (段式序列) =================
 * 状态机: 播放时立即输出段[0], 软件定时器到时推进下一段; 播满 repeat 遍后停.
 * repeat=0 无限循环, 由调用方 vibrator_stop_pattern 显式停止 (闹铃用). */
static const vib_pattern_t *s_pat = NULL;
static uint8_t s_pat_idx = 0;
static uint8_t s_pat_rep = 0;

static void pat_apply_seg(void) {
    const vib_seg_t *seg = &s_pat->segs[s_pat_idx];
    if (seg->strength) out_set(seg->strength);
    else out_off();
}
static void pat_timer_cb(TimerHandle_t t) {
    (void)t;
    if (!s_pat) return;
    s_pat_idx++;                       /* 推进到下一段 */
    if (s_pat_idx >= s_pat->n) {
        s_pat_idx = 0;
        s_pat_rep++;
        if (s_pat->repeat != 0 && s_pat_rep >= s_pat->repeat) {
            s_pat = NULL;              /* 播放完成 */
            out_off();
            return;
        }
    }
    pat_apply_seg();
    xTimerChangePeriod(s_pat_timer, pdMS_TO_TICKS(s_pat->segs[s_pat_idx].ms), 0);
    xTimerStart(s_pat_timer, 0);
}

void vibrator_play_pattern(const vib_pattern_t *pat) {
    if (s_mode == VIB_NONE || !s_enabled) return;
    if (s_haptic_owns) return;              /* 效果库独占期间不接受花样 (否则两套定时器互踩) */
    if (!pat || pat->n == 0) return;
    vibrator_music_mode(false);        /* 花样优先于音乐震动 */
    if (s_tap_timer) xTimerStop(s_tap_timer, 0);   /* 停掉在途 tap */
    s_pat = pat; s_pat_idx = 0; s_pat_rep = 0;
    pat_apply_seg();
    if (s_pat_timer) {
        xTimerChangePeriod(s_pat_timer, pdMS_TO_TICKS(s_pat->segs[0].ms), 0);
        xTimerStart(s_pat_timer, 0);
    }
}

void vibrator_stop_pattern(void) {
    if (!s_pat) return;
    s_pat = NULL;
    if (s_pat_timer) xTimerStop(s_pat_timer, 0);
    out_off();
}

bool vibrator_pattern_active(void) { return s_pat != NULL; }

/* ================= V1.4.x: 随音乐震动 =================
 * 内部任务每 20ms 采样 audio_player 振幅表 (0..1000), 超过死区后
 * 线性映射到 PWM 强度 1..100; 振幅回落即停. 开启时停掉在播花样. */
#define VIB_MUSIC_DEADZONE  60    /* 振幅千分比死区: 低于此不震 (静音/低噪) */
#define VIB_MUSIC_PERIOD_MS 20
static TaskHandle_t s_music_task = NULL;
static volatile bool s_music_on = false;

static void music_task(void *arg) {
    (void)arg;
    int32_t last = -1;
    for (;;) {
        if (!s_music_on) break;
        int32_t m = audio_player_get_meter();
        int32_t s = 0;
        if (m > VIB_MUSIC_DEADZONE) {
            s = (m - VIB_MUSIC_DEADZONE) * 100 / (1000 - VIB_MUSIC_DEADZONE);
            if (s > 100) s = 100;
            if (s < 1)   s = 1;
        }
        if (s != last) {
            last = s;
            if (s > 0) out_set((uint8_t)s);
            else       out_off();
        }
        vTaskDelay(pdMS_TO_TICKS(VIB_MUSIC_PERIOD_MS));
    }
    s_music_task = NULL;
    vTaskDelete(NULL);
}

void vibrator_music_mode(bool en) {
    if (s_mode == VIB_NONE) return;
    if (en == (s_music_on && s_music_task != NULL)) return;
    s_music_on = en;
    if (en) {
        vibrator_stop_pattern();
        if (s_music_task == NULL) {
            if (xTaskCreate(music_task, "vib_music", 2048, NULL, 3, &s_music_task) != pdPASS) {
                s_music_on = false;
                ESP_LOGD(TAG, "音乐震动任务创建失败");
            }
        }
    } else {
        out_off();   /* 任务在下个循环自检 s_music_on=false 退出 */
    }
}

bool vibrator_music_active(void) { return s_music_on && s_music_task != NULL; }

/* ================= V1.4.x: 内置花样库 ================= */
static const vib_seg_t s_seg_tick[]   = { { 60, 80 } };
static const vib_seg_t s_seg_double[] = { { 50, 75 }, { 60, 0 }, { 50, 75 } };
static const vib_seg_t s_seg_heart[]  = { { 90, 60 }, { 60, 0 }, { 140, 95 } };
static const vib_seg_t s_seg_succ[]   = { { 80, 70 }, { 70, 0 }, { 80, 70 }, { 70, 0 }, { 90, 90 } };
static const vib_seg_t s_seg_err[]    = { { 160, 45 }, { 130, 0 }, { 160, 45 }, { 130, 0 }, { 300, 75 } };
static const vib_seg_t s_seg_sos[]    = {
    /* 3 短 */ { 120, 80 }, { 120, 0 }, { 120, 80 }, { 120, 0 }, { 120, 80 }, { 240, 0 },
    /* 3 长 */ { 420, 80 }, { 240, 0 }, { 420, 80 }, { 240, 0 }, { 420, 80 }, { 240, 0 },
    /* 3 短 */ { 120, 80 }, { 120, 0 }, { 120, 80 }, { 120, 0 }, { 120, 80 },
};
static const vib_seg_t s_seg_up[]     = { { 60, 15 }, { 60, 35 }, { 60, 55 }, { 60, 75 }, { 60, 95 } };
static const vib_seg_t s_seg_down[]   = { { 60, 95 }, { 60, 75 }, { 60, 55 }, { 60, 35 }, { 60, 15 } };
static const vib_seg_t s_seg_alarm[]  = { { 300, 100 }, { 180, 0 } };
static const vib_seg_t s_seg_click[]  = { { 18, 100 } };  /* V1.5.x: 单段短脉冲 (修复"震好多下") */

const vib_pattern_t VIB_PAT_TICK      = { s_seg_tick,   1, 1 };
const vib_pattern_t VIB_PAT_DOUBLE    = { s_seg_double, 3, 1 };
const vib_pattern_t VIB_PAT_HEARTBEAT = { s_seg_heart,  3, 2 };
const vib_pattern_t VIB_PAT_SUCCESS   = { s_seg_succ,   5, 1 };
const vib_pattern_t VIB_PAT_ERROR     = { s_seg_err,    5, 1 };
const vib_pattern_t VIB_PAT_SOS       = { s_seg_sos,   17, 1 };
const vib_pattern_t VIB_PAT_RAMP_UP   = { s_seg_up,     5, 1 };
const vib_pattern_t VIB_PAT_RAMP_DOWN = { s_seg_down,   5, 1 };
const vib_pattern_t VIB_PAT_ALARM     = { s_seg_alarm,  2, 0 };   /* 无限循环 */
const vib_pattern_t VIB_PAT_CLICK     = { s_seg_click,  1, 1 };   /* 按键模拟: 一次=一下短震 */

/* ================= 触摸点击反馈 (已并入 UI 震动) =================
 * 苹果触控板式: 单段 18ms 短脉冲模拟机械按键"哒"一下.
 * 长按(>0.5s)松手补震由 input.c 释放分支再调一次 (按下1次+弹起1次).
 * ★ 2026-10-24: 原来它归独立的"触摸反馈"开关(NVS vib_key)，现在**合并进 UI 震动**，
 *   只保留两个开关: UI 震动(含点击) / 游戏震动。 */

void vibrator_click(void) {
    /* 触摸点击 = "确认"语义. 开关/静音/闸门/效果库的判定都在 sem_fire 里, 不重复写。 */
    sem_fire(VIB_SEM_CONFIRM, 18, 100);
}

/* 阅读页静音闸门 (见头文件说明). */
void vibrator_set_reader_mute(bool mute) { s_reader_mute = mute; }
bool vibrator_reader_muted(void) { return s_reader_mute; }
