/*
 *  GameSir G-Touch 私有 BLE 手柄 —— GATT 通道 + CCCD 订阅 + 唤醒序列 + 帧锁存
 *  ===========================================================================
 *  三条硬约束 (为什么这么写):
 *
 *  ① **不覆盖 esp_hid 的 GATTC 回调。**
 *     Bluedroid 的 gattc 回调是"每 profile 一个全局回调", esp_hid 在 init 时
 *     注册了 esp_hidh_gattc_event_handler。这里再注册会把它顶掉 ⇒ HID 手柄全废。
 *     做法: 保存原回调, 装一个分用器 —— 属于本模块 client_if 的事件自己处理,
 *     其余一律原样转发。注册事件 (REG_EVT) 按 app_id 认领, 因为那一刻还不知道
 *     自己的 client_if。
 *
 *  ② **另开一个 client_if, 复用同一条物理链路。**
 *     esp_hid 只发现 HID 服务, 拿不到厂商服务 (0x8650 / 0xAE00) 的句柄。
 *     Bluedroid 允许一个链路挂多个 GATT 客户端: 对已连接设备再 open 会返回
 *     ESP_GATT_ALREADY_OPEN (0x91) + 一个属于本 client_if 的 conn_id, 之后
 *     service discovery 直接命中共享缓存。关掉本客户端不会断 HID 的链路
 *     (栈里按 app_hold_link 计数, 只有最后一个客户端关闭才真断)。
 *
 *  ③ **识别只认服务特征, 不认名字。**
 *     发现 0x8650 或 0xAE00 ⇒ 才是 G-Touch, 才订阅/唤醒/解密;
 *     没有这两个服务 ⇒ 立刻关掉本客户端, HID 通路照旧, 一行都不影响。
 */

#include <string.h>
#include <stdbool.h>

#include "esp_log.h"
#include "esp_err.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_bt_defs.h"
#include "esp_gatt_defs.h"
#include "esp_gattc_api.h"
#include "esp_hidh.h"

#include "bt_gtouch.h"
#include "bt_gtouch_proto.h"
#include "bt_map.h"

static const char *TAG = "bt-gtouch";

/* ---------------- 协议常量 (全部来自群友资料, 没有任何写死的 handle) ---------------- */

#define GT_APP_ID        0x1234u   /* 本模块的 GATT 客户端 app_id (esp_hid 用 0)
                                     * 注意: esp_ble_gattc_app_register 要求 app_id ≤ 0x7FFF
                                     * (ESP_APP_ID_MAX), 且同时最多 4 个客户端 —— 这里用 1 个。 */
#define GT_SVC_MAIN      0x8650u   /* 厂商服务 A */
#define GT_SVC_ALT       0xAE00u   /* 厂商服务 B */
#define GT_CH_WAKE_A     0x865Fu   /* 唤醒第 2 步: 写 01 (NO_RSP) */
#define GT_CH_WAKE_B     0x8655u   /* 唤醒第 3 步: 写 01 (RSP) */
#define GT_CH_AE01       0xAE01u   /* 唤醒第 4 步: 写 01 (NO_RSP) */
#define GT_CCCD_UUID     0x2902u

#define GT_STEP_GAP_MS   80        /* 唤醒步间隔 (资料参考 60~120ms) */
#define GT_GUARD_MS      1200      /* 单步超时: 事件不来就继续/放弃, 不无限等 */
#define GT_LATCH_MS      10000     /* 事件驱动型按键保持 (10s 长锁存, 不用 60ms) */
#define GT_MAX_SUB       6         /* 最多同时订阅几个通知特征 */

/* ---------------- 状态 ---------------- */

typedef enum {
    GT_ST_IDLE = 0,
    GT_ST_OPEN,       /* 已发起 gattc_open, 等 OPEN_EVT */
    GT_ST_DISCOVER,   /* 已发起 search_service, 等 SEARCH_CMPL */
    GT_ST_SUB,        /* 逐个写 CCCD, 等 WRITE_DESCR_EVT 确认 */
    GT_ST_WAKE,       /* 唤醒序列 4 步 */
    GT_ST_LIVE,       /* 已唤醒, 只等 A1 C4 输入帧 */
} gt_state_t;

static const char *gt_state_name(gt_state_t st)
{
    switch (st) {
    case GT_ST_IDLE:     return "IDLE";
    case GT_ST_OPEN:     return "OPEN";
    case GT_ST_DISCOVER: return "DISCOVER";
    case GT_ST_SUB:      return "SUBSCRIBE";
    case GT_ST_WAKE:     return "WAKE";
    case GT_ST_LIVE:     return "LIVE";
    default:             return "?";
    }
}

static struct {
    gt_state_t st;

    /* GATT 客户端 */
    esp_gatt_if_t  if_;
    bool           reg;             /* 本 client_if 已注册 */
    bool           reg_pending;     /* 已发出注册请求, 等 REG_EVT */
    esp_gattc_cb_t hid_cb;          /* 被接管的原回调 (esp_hid) */

    /* 当前会话 */
    uint16_t conn;
    uint8_t  bda[6];
    uint8_t  addr_type;
    void    *dev;                   /* esp_hidh_dev_t*, 仅用于写 HID 输出报告 */
    bool     want;                  /* 有一台设备等着走私有协议流程 */

    /* 发现结果 */
    bool     has_main, has_alt;
    uint16_t main_s, main_e, alt_s, alt_e;
    uint16_t ch_wake_a, ch_wake_b, ch_ae01;
    uint8_t  pr_wake_a, pr_wake_b, pr_ae01;   /* 三个写入特征的属性 (决定 RSP/NO_RSP) */

    /* 订阅表 */
    struct {
        uint16_t val;      /* 特征值句柄 */
        uint16_t cccd;     /* 0x2902 句柄 */
        uint8_t  cccd_val[2];
    } sub[GT_MAX_SUB];
    int sub_n, sub_i;

    int  wake_step;

    /* 输入状态 */
    bool     owns_input;            /* 已解出过合法私有帧 ⇒ 屏蔽该设备的 HID 解码 */
    bool     holding;               /* 长锁存期间仍持有按键 */
    uint32_t log_btn;               /* 变化日志用 */
    int      log_hat;

    esp_timer_handle_t t_step;
    esp_timer_handle_t t_latch;

    bt_gtouch_frame_cb_t frame_cb;
} s = { .log_hat = 8 };

static SemaphoreHandle_t s_mux;

static bool gt_lock(void)
{
    return s_mux && xSemaphoreTake(s_mux, pdMS_TO_TICKS(200)) == pdTRUE;
}
static void gt_unlock(void)
{
    if (s_mux) xSemaphoreGive(s_mux);
}

/* ---------------- 定时器 ---------------- */

static void gt_step(void);
static void gt_cleanup(bool close_client);

static void gt_arm_step(uint32_t ms)
{
    if (!s.t_step) return;
    esp_timer_stop(s.t_step);
    esp_timer_start_once(s.t_step, (uint64_t)ms * 1000u);
}

static void gt_cancel_step(void)
{
    if (s.t_step) esp_timer_stop(s.t_step);
}

static void gt_arm_latch(void)
{
    if (!s.t_latch) return;
    esp_timer_stop(s.t_latch);
    esp_timer_start_once(s.t_latch, (uint64_t)GT_LATCH_MS * 1000u);
}

/* 把"全部松开"写进统一输入层 (断连/长锁存超时/清理时用, 防卡键) */
static void gt_release_all_locked(void)
{
    if (!s.holding) return;
    bt_pad_frame_t zero;
    memset(&zero, 0, sizeof(zero));
    zero.hat = 8;
    bt_map_feed_external(&zero, 0);
    if (s.frame_cb) s.frame_cb();
    s.holding = false;
    s.log_btn = 0;
    s.log_hat = 8;
}

static void gt_timer_latch_cb(void *arg)
{
    (void)arg;
    if (!gt_lock()) return;
    if (s.holding) {
        gt_release_all_locked();
        ESP_LOGW(TAG, "%d ms 内没有新的私有帧 ⇒ 释放全部按键 (事件驱动型防卡键)",
                 GT_LATCH_MS);
    }
    gt_unlock();
}

static void gt_timer_step_cb(void *arg)
{
    (void)arg;
    if (!gt_lock()) return;
    switch (s.st) {
    case GT_ST_OPEN:
    case GT_ST_DISCOVER:
        ESP_LOGW(TAG, "状态机超时 (state=%s) ⇒ 放弃本轮私有协议 (HID 通路不受影响)",
                 gt_state_name(s.st));
        gt_cleanup(true);
        break;
    case GT_ST_SUB:
        /* CCCD 写入确认没来: 跳过这一项继续, 别让一个特征拖死整条流程 */
        ESP_LOGW(TAG, "CCCD 写入确认超时 (handle=0x%04x) ⇒ 跳过该特征",
                 (unsigned)((s.sub_i < s.sub_n) ? s.sub[s.sub_i].val : 0));
        s.sub_i++;
        gt_step();
        break;
    case GT_ST_WAKE:
        gt_step();      /* 唤醒每一步本来就靠这个间隔推进 */
        break;
    default:
        break;
    }
    gt_unlock();
}

/* ---------------- GATT 小工具 ---------------- */

static void gt_write(uint16_t handle, const uint8_t *data, uint16_t len, bool rsp, const char *what)
{
    if (!s.if_ || !s.conn || !handle) {
        ESP_LOGW(TAG, "%s: 句柄缺失 (handle=0x%04x) ⇒ 跳过", what, (unsigned)handle);
        return;
    }
    esp_gatt_status_t st = esp_ble_gattc_write_char(
        s.if_, s.conn, handle, len, (uint8_t *)data,
        rsp ? ESP_GATT_WRITE_TYPE_RSP : ESP_GATT_WRITE_TYPE_NO_RSP,
        ESP_GATT_AUTH_REQ_NO_MITM);
    if (st != ESP_GATT_OK) {
        ESP_LOGW(TAG, "%s: 写入失败 (handle=0x%04x status=%d)", what, (unsigned)handle, (int)st);
    } else {
        ESP_LOGI(TAG, "%s: 已写入 handle=0x%04x (%u B, %s)", what, (unsigned)handle,
                 (unsigned)len, rsp ? "RSP" : "NO_RSP");
    }
}

/* 按特征**实际属性**决定用 RSP 还是 NO_RSP 写:
 *   资料给了每步"想用哪种", 但特征不支持时硬写必然失败 (0x0C/0x03),
 *   所以优先满足资料; 属性只支持另一种时改用属性支持的那种, 并打日志说明。 */
static void gt_write_prop(uint16_t handle, uint8_t props, bool want_rsp,
                          const uint8_t *data, uint16_t len, const char *what)
{
    bool can_rsp = (props & ESP_GATT_CHAR_PROP_BIT_WRITE) != 0;
    bool can_nr  = (props & ESP_GATT_CHAR_PROP_BIT_WRITE_NR) != 0;
    bool rsp = want_rsp;
    if (want_rsp && can_rsp)      rsp = true;
    else if (!want_rsp && can_nr) rsp = false;
    else if (can_rsp)             rsp = true;
    else if (can_nr)              rsp = false;
    if (rsp != want_rsp && (can_rsp || can_nr)) {
        ESP_LOGW(TAG, "%s: 特征属性不支持 %s 写 (props=0x%02x) ⇒ 改用 %s",
                 what, want_rsp ? "RSP" : "NO_RSP", (unsigned)props, rsp ? "RSP" : "NO_RSP");
    }
    gt_write(handle, data, len, rsp, what);
}

/* 唤醒第 1 步: HID 输出报告 03 00 00 00 00 00
 * 走 esp_hidh 的公开接口 (它自己知道输出报告句柄), 不重复解析 Report Reference。
 * 兼容两种声明方式: 报告值里含 Report ID (6B) 或 不含 (5B)。 */
static void gt_wake_output_report(void)
{
    static const uint8_t k_out[6] = { 0x03, 0x00, 0x00, 0x00, 0x00, 0x00 };
    if (!s.dev) {
        ESP_LOGW(TAG, "唤醒[1/4]: 无 HID 设备句柄 ⇒ 跳过输出报告 (设备可能没有 Report ID 3)");
        return;
    }
    esp_hidh_dev_t *dev = (esp_hidh_dev_t *)s.dev;
    esp_err_t e = esp_hidh_dev_output_set(dev, 0, 3, (uint8_t *)k_out, sizeof(k_out));
    if (e != ESP_OK) {
        e = esp_hidh_dev_output_set(dev, 0, 3, (uint8_t *)k_out + 1, sizeof(k_out) - 1);
    }
    if (e != ESP_OK) {
        e = esp_hidh_dev_output_set(dev, 1, 3, (uint8_t *)k_out, sizeof(k_out));
    }
    ESP_LOGI(TAG, "唤醒[1/4]: 输出报告 03 00 00 00 00 00 → %s",
             (e == ESP_OK) ? "已发送" : esp_err_to_name(e));
}

static uint16_t gt_find_cccd(uint16_t char_handle)
{
    uint16_t total = 0;
    if (esp_ble_gattc_get_all_descr(s.if_, s.conn, char_handle, NULL, &total, 0) != ESP_GATT_OK)
        return 0;
    for (uint16_t i = 0; i < total; i++) {
        esp_gattc_descr_elem_t e;
        uint16_t one = 1;
        if (esp_ble_gattc_get_all_descr(s.if_, s.conn, char_handle, &e, &one, i) != ESP_GATT_OK)
            break;
        if (e.uuid.len == ESP_UUID_LEN_16 && e.uuid.uuid.uuid16 == GT_CCCD_UUID) return e.handle;
    }
    return 0;
}

/* 枚举一个服务里的特征: 记下三个已知写入句柄 + 收集所有可通知特征及其 CCCD。
 * 逐个取 (offset=i) 而不是整块取, 避免在 BT 任务栈上放几十个 elem 的大数组。 */
static void gt_scan_service(uint16_t start, uint16_t end)
{
    uint16_t total = 0;
    if (esp_ble_gattc_get_all_char(s.if_, s.conn, start, end, NULL, &total, 0) != ESP_GATT_OK ||
        total == 0) {
        ESP_LOGW(TAG, "枚举特征失败 (0x%04x..0x%04x)", (unsigned)start, (unsigned)end);
        return;
    }
    ESP_LOGI(TAG, "服务 0x%04x..0x%04x 共 %u 个特征", (unsigned)start, (unsigned)end,
             (unsigned)total);

    for (uint16_t i = 0; i < total; i++) {
        esp_gattc_char_elem_t e;
        uint16_t one = 1;
        if (esp_ble_gattc_get_all_char(s.if_, s.conn, start, end, &e, &one, i) != ESP_GATT_OK)
            break;
        if (e.uuid.len != ESP_UUID_LEN_16) continue;

        uint16_t u = e.uuid.uuid.uuid16;
        if (u == GT_CH_WAKE_A)      { s.ch_wake_a = e.char_handle; s.pr_wake_a = (uint8_t)e.properties; }
        else if (u == GT_CH_WAKE_B) { s.ch_wake_b = e.char_handle; s.pr_wake_b = (uint8_t)e.properties; }
        else if (u == GT_CH_AE01)   { s.ch_ae01   = e.char_handle; s.pr_ae01   = (uint8_t)e.properties; }

        bool can_notify = (e.properties & ESP_GATT_CHAR_PROP_BIT_NOTIFY) != 0;
        bool can_ind    = (e.properties & ESP_GATT_CHAR_PROP_BIT_INDICATE) != 0;
        ESP_LOGI(TAG, "  特征 0x%04x handle=0x%04x props=0x%02x%s",
                 (unsigned)u, (unsigned)e.char_handle, (unsigned)e.properties,
                 can_notify ? " notify" : (can_ind ? " indicate" : ""));

        if (!can_notify && !can_ind) continue;
        if (s.sub_n >= GT_MAX_SUB) {
            ESP_LOGW(TAG, "  通知特征超过上限 %d ⇒ 忽略 0x%04x", GT_MAX_SUB, (unsigned)u);
            continue;
        }
        uint16_t cccd = gt_find_cccd(e.char_handle);
        if (!cccd) {
            ESP_LOGW(TAG, "  特征 0x%04x 没有 CCCD(0x2902) ⇒ 无法订阅", (unsigned)u);
            continue;
        }
        int n = s.sub_n++;
        s.sub[n].val  = e.char_handle;
        s.sub[n].cccd = cccd;
        /* Notify 写 01 00; Indicate 必须写 02 00, 否则对端不会推数据 */
        s.sub[n].cccd_val[0] = can_notify ? 0x01 : 0x02;
        s.sub[n].cccd_val[1] = 0x00;
    }
}

/* ---------------- 输入帧 ---------------- */

static bool gt_is_subscribed(uint16_t handle)
{
    for (int i = 0; i < s.sub_n; i++) {
        if (s.sub[i].val == handle) return true;
    }
    return false;
}

static void gt_handle_notify(uint16_t handle, const uint8_t *val, uint16_t len)
{
    if (s.st != GT_ST_WAKE && s.st != GT_ST_LIVE) return;   /* 未唤醒前不认输入 */
    if (!gt_is_subscribed(handle)) return;                  /* 只认自己订阅过的特征 */

    gtouch_frame_t fr;
    bt_pad_frame_t pad;
    /* 解密 + A1 C4 过滤 + 字段解析: 状态包/心跳包在这里被静默丢掉 */
    if (!gtouch_proto_decode(val, len, s.bda, &fr, &pad)) return;

    s.owns_input = true;
    s.holding = true;
    bt_map_feed_external(&pad, fr.buttons);
    if (s.frame_cb) s.frame_cb();          /* 复用功能键上升沿锁存 (与 HID 报告同一路径) */
    gt_arm_latch();                        /* 事件驱动: 10s 没有新帧就整体释放 */

    if (fr.buttons != s.log_btn || (int)pad.hat != s.log_hat) {
        s.log_btn = fr.buttons;
        s.log_hat = (int)pad.hat;
        ESP_LOGI(TAG, "私有帧: mask=0x%06lx dir=%u hat=%u lx=%d ly=%d rx=%d ry=%d LT=%u RT=%u",
                 (unsigned long)fr.buttons, (unsigned)fr.dir_code, (unsigned)pad.hat,
                 (int)pad.axis_x, (int)pad.axis_y, (int)pad.axis_rx, (int)pad.axis_ry,
                 (unsigned)pad.trig_l, (unsigned)pad.trig_r);
    }
}

/* ---------------- 状态机 ---------------- */

static void gt_cleanup(bool close_client)
{
    gt_cancel_step();
    if (s.t_latch) esp_timer_stop(s.t_latch);
    gt_release_all_locked();

    if (close_client && s.conn && s.if_) {
        /* 只关本客户端: 栈里按 app_hold_link 计数, HID 客户端还挂着 ⇒ 物理链路不断 */
        esp_ble_gattc_close(s.if_, s.conn);
    }

    s.conn = 0;
    s.st = GT_ST_IDLE;
    s.want = false;
    s.dev = NULL;
    s.has_main = s.has_alt = false;
    s.main_s = s.main_e = s.alt_s = s.alt_e = 0;
    s.ch_wake_a = s.ch_wake_b = s.ch_ae01 = 0;
    s.pr_wake_a = s.pr_wake_b = s.pr_ae01 = 0;
    s.sub_n = s.sub_i = 0;
    s.wake_step = 0;
    s.owns_input = false;
    s.log_btn = 0;
    s.log_hat = 8;
    gtouch_proto_reset();
}

static void gt_start(void)
{
    if (!s.want) return;
    if (!s.reg || !s.if_) {
        ESP_LOGW(TAG, "私有 GATT 客户端还没注册好 ⇒ 等注册完成后再探测");
        return;
    }
    if (s.st != GT_ST_IDLE) return;

    s.st = GT_ST_OPEN;
    esp_err_t e = esp_ble_gattc_open(s.if_, s.bda, (esp_ble_addr_type_t)s.addr_type, true);
    ESP_LOGI(TAG, "探测厂商服务: gattc_open(%02x:%02x:%02x:%02x:%02x:%02x type=%u) → %s",
             (unsigned)s.bda[0], (unsigned)s.bda[1], (unsigned)s.bda[2],
             (unsigned)s.bda[3], (unsigned)s.bda[4], (unsigned)s.bda[5],
             (unsigned)s.addr_type, esp_err_to_name(e));
    if (e != ESP_OK) {
        gt_cleanup(false);
        return;
    }
    gt_arm_step(GT_GUARD_MS);
}

static void gt_step(void)
{
    switch (s.st) {
    case GT_ST_SUB:
        if (s.sub_i >= s.sub_n) {
            s.st = GT_ST_WAKE;
            s.wake_step = 0;
            ESP_LOGI(TAG, "CCCD 订阅完成 (%d 个通知特征) ⇒ 开始唤醒序列", s.sub_n);
            gt_step();
            return;
        }
        {
            uint16_t cccd = s.sub[s.sub_i].cccd;
            /* register_for_notify 只解决"栈把通知投给本客户端"和缓存校验;
             * 真正打开对端通知的仍是下面这次显式 CCCD 写入 —— 两步都要做。 */
            esp_err_t e1 = esp_ble_gattc_register_for_notify(s.if_, s.bda, s.sub[s.sub_i].val);
            esp_gatt_status_t st = esp_ble_gattc_write_char_descr(
                s.if_, s.conn, cccd, 2, s.sub[s.sub_i].cccd_val,
                ESP_GATT_WRITE_TYPE_RSP, ESP_GATT_AUTH_REQ_NO_MITM);
            ESP_LOGI(TAG, "CCCD[%d/%d] char=0x%04x cccd=0x%04x ← %02x %02x (reg=%s write=%d)",
                     s.sub_i + 1, s.sub_n, (unsigned)s.sub[s.sub_i].val, (unsigned)cccd,
                     (unsigned)s.sub[s.sub_i].cccd_val[0],
                     (unsigned)s.sub[s.sub_i].cccd_val[1],
                     esp_err_to_name(e1), (int)st);
            if (st != ESP_GATT_OK) {
                s.sub_i++;          /* 同步就失败了: 不必等确认 */
                gt_step();
                return;
            }
            gt_arm_step(GT_GUARD_MS);   /* 等 WRITE_DESCR_EVT 确认已真正写入 */
        }
        return;

    case GT_ST_WAKE: {
        static const uint8_t k_one = 0x01;
        switch (s.wake_step) {
        case 0: gt_wake_output_report(); break;
        case 1: gt_write_prop(s.ch_wake_a, s.pr_wake_a, false, &k_one, 1,
                              "唤醒[2/4] 0x865F ← 01"); break;
        case 2: gt_write_prop(s.ch_wake_b, s.pr_wake_b, true,  &k_one, 1,
                              "唤醒[3/4] 0x8655 ← 01"); break;
        case 3: gt_write_prop(s.ch_ae01,   s.pr_ae01,   false, &k_one, 1,
                              "唤醒[4/4] 0xAE01 ← 01"); break;
        default:
            s.st = GT_ST_LIVE;
            gt_cancel_step();
            ESP_LOGI(TAG, "唤醒序列完成 ⇒ 进入 LIVE, 只接受解密后 A1 C4 输入帧");
            return;
        }
        s.wake_step++;
        gt_arm_step(GT_STEP_GAP_MS);
        return;
    }

    default:
        return;
    }
}

/* ---------------- 事件处理 ---------------- */

static void gt_on_own_event(esp_gattc_cb_event_t event, esp_ble_gattc_cb_param_t *p)
{
    switch (event) {
    case ESP_GATTC_OPEN_EVT:
        if (p->open.status == ESP_GATT_OK || p->open.status == ESP_GATT_ALREADY_OPEN) {
            /* ALREADY_OPEN = HID 已经建好链路, 本客户端挂在同一条链上 (正常路径) */
            s.conn = p->open.conn_id;
            s.st = GT_ST_DISCOVER;
            ESP_LOGI(TAG, "GATT 会话就绪 (conn=%u status=%d%s) ⇒ 发现服务",
                     (unsigned)s.conn, (int)p->open.status,
                     (p->open.status == ESP_GATT_ALREADY_OPEN) ? " 复用 HID 链路" : "");
            if (esp_ble_gattc_search_service(s.if_, s.conn, NULL) != ESP_OK) {
                gt_cleanup(true);
                break;
            }
            gt_arm_step(GT_GUARD_MS);
        } else {
            ESP_LOGW(TAG, "GATT 打开失败 (status=0x%x) ⇒ 放弃私有通道", (unsigned)p->open.status);
            gt_cleanup(false);
        }
        break;

    case ESP_GATTC_SEARCH_RES_EVT:
        if (p->search_res.srvc_id.uuid.len != ESP_UUID_LEN_16) break;
        {
            uint16_t u = p->search_res.srvc_id.uuid.uuid.uuid16;
            if (u == GT_SVC_MAIN) {
                s.has_main = true;
                s.main_s = p->search_res.start_handle;
                s.main_e = p->search_res.end_handle;
            } else if (u == GT_SVC_ALT) {
                s.has_alt = true;
                s.alt_s = p->search_res.start_handle;
                s.alt_e = p->search_res.end_handle;
            }
        }
        break;

    case ESP_GATTC_SEARCH_CMPL_EVT:
        gt_cancel_step();
        ESP_LOGI(TAG, "服务发现完成: 0x8650=%d 0xAE00=%d", (int)s.has_main, (int)s.has_alt);
        if (!s.has_main && !s.has_alt) {
            /* 不是 G-Touch: 立刻关掉本客户端, 一行都不影响 HID 通路 */
            ESP_LOGI(TAG, "未发现厂商服务 ⇒ 非 G-Touch 设备, 关闭私有通道 (HID 照常)");
            gt_cleanup(true);
            break;
        }
        /* 重新发现时先清订阅表: 避免同一特征被订阅两次 (重复 CCCD 写入 / 重复收帧) */
        s.sub_n = 0;
        if (s.has_main) gt_scan_service(s.main_s, s.main_e);  /* 特征可能分散在两个服务里 */
        if (s.has_alt)  gt_scan_service(s.alt_s,  s.alt_e);
        if (s.sub_n == 0) ESP_LOGW(TAG, "没有可订阅的通知特征 ⇒ 可能收不到私有帧");
        s.sub_i = 0;
        s.st = GT_ST_SUB;
        gt_step();
        break;

    case ESP_GATTC_WRITE_DESCR_EVT:
        if (s.st == GT_ST_SUB && s.sub_i < s.sub_n &&
            p->write.handle == s.sub[s.sub_i].cccd) {
            gt_cancel_step();
            if (p->write.status != ESP_GATT_OK) {
                ESP_LOGW(TAG, "CCCD 写入被拒 (handle=0x%04x status=%d)",
                         (unsigned)p->write.handle, (int)p->write.status);
            } else {
                ESP_LOGI(TAG, "CCCD 已确认写入 (handle=0x%04x)", (unsigned)p->write.handle);
            }
            s.sub_i++;
            gt_step();
        }
        break;

    case ESP_GATTC_REG_FOR_NOTIFY_EVT:
        if (p->reg_for_notify.status != ESP_GATT_OK) {
            ESP_LOGW(TAG, "register_for_notify 失败 (handle=0x%04x status=%d) ⇒ "
                          "该特征的通知可能收不到", (unsigned)p->reg_for_notify.handle,
                     (int)p->reg_for_notify.status);
        }
        break;

    case ESP_GATTC_NOTIFY_EVT:
        gt_handle_notify(p->notify.handle, p->notify.value, p->notify.value_len);
        break;

    case ESP_GATTC_DISCONNECT_EVT:
        ESP_LOGW(TAG, "私有通道断开 (reason=0x%x)", (unsigned)p->disconnect.reason);
        gt_cleanup(false);
        break;

    case ESP_GATTC_CLOSE_EVT:
        gt_cleanup(false);
        break;

    default:
        break;
    }
}

/* 这个 gattc_if 是不是本模块的 (取锁判一次, 避免与注册/复位竞争) */
static bool gt_is_ours(esp_gatt_if_t iface)
{
    if (!s_mux) return false;
    if (!gt_lock()) return false;
    bool ours = s.reg && iface == s.if_;
    gt_unlock();
    return ours;
}

/* GATTC 分用器: 本模块 client_if 的事件自己处理, 其余原样转发给 esp_hid。
 * REG_EVT 那一刻还不知道自己的 client_if ⇒ 按 app_id 认领。 */
static void gtouch_gattc_cb(esp_gattc_cb_event_t event, esp_gatt_if_t gattc_if,
                            esp_ble_gattc_cb_param_t *param)
{
    if (event == ESP_GATTC_REG_EVT && param && param->reg.app_id == GT_APP_ID) {
        s.reg_pending = false;
        if (param->reg.status == ESP_GATT_OK) {
            s.if_ = gattc_if;
            s.reg = true;
            ESP_LOGI(TAG, "私有 GATT 客户端已注册 (if=%u)", (unsigned)gattc_if);
        } else {
            ESP_LOGW(TAG, "私有 GATT 客户端注册失败 (status=%d) ⇒ G-Touch 通道不可用",
                     (int)param->reg.status);
        }
        if (gt_lock()) {
            if (s.reg && s.want && s.st == GT_ST_IDLE) gt_start();
            gt_unlock();
        }
        return;
    }

    if (gt_is_ours(gattc_if)) {
        if (!gt_lock()) return;
        gt_on_own_event(event, param);
        gt_unlock();
        return;
    }

    if (s.hid_cb) s.hid_cb(event, gattc_if, param);   /* esp_hid 的事件一律原样转发 */
}

/* ---------------- 对外接口 ---------------- */

void bt_gtouch_set_frame_cb(bt_gtouch_frame_cb_t cb)
{
    s.frame_cb = cb;
}

bool bt_gtouch_input_active(void)
{
    return s.owns_input;
}

void bt_gtouch_gattc_ensure(void)
{
    if (!s_mux) {
        s_mux = xSemaphoreCreateMutex();
        if (!s_mux) {
            ESP_LOGE(TAG, "互斥量创建失败 ⇒ G-Touch 通道不可用 (HID 不受影响)");
            return;
        }
        esp_timer_create_args_t a = { .callback = gt_timer_step_cb, .name = "gt_step" };
        if (esp_timer_create(&a, &s.t_step) != ESP_OK) s.t_step = NULL;
        a.callback = gt_timer_latch_cb;
        a.name = "gt_latch";
        if (esp_timer_create(&a, &s.t_latch) != ESP_OK) s.t_latch = NULL;
    }

    /* 接管 gattc 回调 (esp_hid 的那个保存下来转发)。
     * 关射频 → 重建 esp_hid 时会重新注册 esp_hidh 的回调, 所以这里每次都要检查。 */
    esp_gattc_cb_t cur = esp_ble_gattc_get_callback();
    if (cur && cur != gtouch_gattc_cb) {
        s.hid_cb = cur;
        if (esp_ble_gattc_register_callback(gtouch_gattc_cb) != ESP_OK) {
            ESP_LOGW(TAG, "安装 GATTC 分用回调失败 ⇒ G-Touch 通道不可用");
            return;
        }
        ESP_LOGI(TAG, "已接管 GATTC 回调 (原 esp_hid 回调保留并转发)");
    }

    /* 解密表是否就位 —— 缺表时只做识别/唤醒, 不解析输入 (绝不伪造表) */
    ESP_LOGI(TAG, "私有协议解密表: %s", gtouch_proto_ready() ? "已就绪"
                                                              : "缺失 (见 bt_gtouch_tab.c)");

    if (!s.reg && !s.reg_pending) {
        s.reg_pending = true;
        esp_err_t e = esp_ble_gattc_app_register(GT_APP_ID);
        if (e != ESP_OK) {
            s.reg_pending = false;
            ESP_LOGW(TAG, "注册私有 GATT 客户端失败 (%s)", esp_err_to_name(e));
        }
    }
}

void bt_gtouch_on_hid_connected(void *hidh_dev, const uint8_t bda[6], uint8_t addr_type)
{
    if (!s_mux) return;
    if (!gt_lock()) return;
    gt_cleanup(true);            /* 同一时刻只服务一台设备 */
    if (!bda) {
        gt_unlock();
        return;
    }
    memcpy(s.bda, bda, 6);
    s.addr_type = addr_type;
    s.dev = hidh_dev;
    s.want = true;
    gt_start();
    gt_unlock();
}

void bt_gtouch_on_hid_disconnected(void)
{
    if (!s_mux) return;
    if (!gt_lock()) return;
    gt_cleanup(true);
    gt_unlock();
}

void bt_gtouch_reset(void)
{
    if (!s_mux) return;
    if (!gt_lock()) return;
    /* 射频即将关闭: 只清状态, 不再调 GATT API (client_if 马上失效) */
    gt_cleanup(false);
    s.reg = false;
    s.reg_pending = false;
    s.if_ = 0;
    gt_unlock();
}
