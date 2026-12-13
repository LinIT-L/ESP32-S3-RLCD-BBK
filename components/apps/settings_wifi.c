/**
 * settings_wifi.c — 设置页「系统与连接」：蓝牙/WiFi 开关 + 连接 WiFi 全流程
 *
 * 2026-12-13 从 page_settings.c 抽出（原先近 860 行与时间滚轮/硬件自检挤在一个文件）。
 * 对外只暴露 4 个入口（settings_wifi.h）：
 *   settings_wifi_open_dlg()            设置页主菜单 → 系统与连接
 *   settings_wifi_connect_open()        任意页面「连接WiFi」（USB网卡/手柄/收藏/应用中心…）
 *   settings_wifi_connect_open_reuse()  同上，但原位复用当前弹窗层（应用中心用，不闪屏）
 *   settings_wifi_conn_poll()           连接结果全局轮询（设置页注册成 service tick）
 * 内部包含：蓝牙/WiFi 乐观开关、AP 扫描列表、42 键密码键盘、网络配置/已存网络/忘记网络。
 */
#include "settings_wifi.h"
#include "settings_menu.h"

#include "os.h"
#include "os_hw.h"
#include "ui_common.h"
#include "wifi_manager.h"
#include "bt_manager.h"
#include "vibrator.h"
#include "input.h"       /* input_touch_now(): 扫描列表拖动按下/按住判定 */
#include "kbd_c42.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_netif.h"

#include <stdio.h>
#include <string.h>

#define TAG "SWIFI"

/* ---- 无线连接弹窗: 蓝牙/WiFi 开关 + 连接WiFi (WiFi 开时显示) ---- */
static void open_wifi_scan(ui_ctx_t *ctx);
static int  s_wifi_idx_selfcheck = -1;
/* 乐观 UI (定义在后): 蓝牙/WiFi 开关的"在途"状态 + 后台执行入口 */
static volatile int s_bt_opt;
static volatile int s_wifi_opt;
/* ★ 2026-11-04: 在途操作的起始时刻。后台切换最坏会卡在初始化超时(20s),
 *   期间 s_bt_opt/s_wifi_opt 非 0 会吞掉所有点击 ⇒ 用户看到的就是"点了没反应/无法开关"。
 *   超过 HW_OPT_STALE_MS 视为该次已失效, 允许重新点。 */
static volatile uint32_t s_bt_opt_t0;
static volatile uint32_t s_wifi_opt_t0;
#define HW_OPT_STALE_MS 25000u
static void hw_opt_start(bool bt);

/* USB 网卡菜单"连接WiFi"入口: 复用以设置页同样的扫描→输密码 流程.
 * 需在设置页同编译单元内, 故放这里并导出让 page_usb_net 调用. */
/* 追踪"本次扫码是否由我们开 WiFi": 仅在真正为我们开启时才负责关闭,
 * 避免误关用户本来就在用的 WiFi (如局域网服务/已连状态). */
/* ★ 蓝牙/WiFi 的"当前是否开着"一律以**底层实际状态**为准 (2026-10-02 linit 实测)：
 *   手柄已经连上、蓝牙明明在跑，"网络与系统"却显示「蓝牙:关」—— 因为原来只看
 *   os_hw_is_active()，那只是资源管家的**引用计数视图**。一旦某处直接调
 *   bt_manager_enable()/wifi_manager_enable()（或计数曾错位），底层在跑而计数为 0：
 *   ① 菜单显示错误；② 按开关会再 os_hw_request 一次 → 引用计数 +1 → **关不掉**。
 *   所以这里显示与开关都改问底层。 */
static bool bt_is_on(void)   { return bt_manager_is_ready() || bt_manager_is_enabled(); }
static bool wifi_is_on(void) { return wifi_manager_is_enabled() || os_hw_is_active(OS_HW_WIFI); }

static bool s_wifi_conn_we_opened = false;
/* ★★★ 2026-11-01: 「从确认框直接转入扫描」时**原位改写当前弹窗层**。
 *   原来应用中心的做法是：os_dialog_pop 关确认框（这会连弹窗页一起 pop，露出下层页面）
 *   再 os_dialog_push 扫描弹窗 ⇒ 中间闪一帧底层页面。
 *   用户看到的就是"选 Wi-Fi 的二级弹窗是在主菜单上弹出来的"。
 *   改成复用当前层：确认框直接"变"成扫描弹窗，全程只有一层、不 pop 页面、不闪。
 *   只有主动要求复用的调用方走这条路，其余调用点（设置页/手柄页等）行为完全不变。 */
static bool s_scan_reuse_top = false;

void settings_wifi_connect_open_reuse(ui_ctx_t *ctx) {
    s_scan_reuse_top = true;
    settings_wifi_connect_open(ctx);
    s_scan_reuse_top = false;
}

void settings_wifi_connect_open(ui_ctx_t *ctx) {
    if (!wifi_is_on()) { os_hw_request(OS_HW_WIFI); s_wifi_conn_we_opened = true; }
    /* ★ 2026-11-04: 计数错位时 os_hw_request 只 ++ 不启动 ⇒ 扫描会跑在"WiFi 没开"上,
     *   表现为扫描列表永远空。这里兜底 ensure 一次 (幂等)。 */
    if (s_wifi_conn_we_opened && !wifi_manager_is_enabled()) wifi_manager_enable();
    open_wifi_scan(ctx);
}
static void open_wifi_netcfg(ui_ctx_t *ctx);   /* 网络配置二级弹窗 (定义在后) */
static void on_wifi_select(ui_ctx_t *ctx, int result, void *ud) {
    (void)ud;
    /* ★ 2026-10-16: 硬件自检 / 硬件配置 (位置动态, 用记录的下标判断) */
    if (result >= 0 && result == s_wifi_idx_selfcheck) { settings_menu_open_hw_selfcheck(ctx); return; }
    if (result == 0) {   /* 蓝牙开关 —— ★ 乐观 UI: 先改标签+震动, 后台真开/真关 */
        /* 上一个还在跑 → 忽略连点。但**卡超时必须解锁**: 初始化失败最坏等 20s,
         * 这期间吞掉所有点击 = 用户眼里"怎么点都没反应"。 */
        if (s_bt_opt) {
            if ((uint32_t)(esp_timer_get_time() / 1000) - s_bt_opt_t0 < HW_OPT_STALE_MS) return;
            ESP_LOGW(TAG, "蓝牙切换超时未收尾 ⇒ 强制解锁, 允许重新点");
            s_bt_opt = 0;
        }
        s_bt_opt = bt_is_on() ? 2 : 1;
        s_bt_opt_t0 = (uint32_t)(esp_timer_get_time() / 1000);
        vibrator_click();                           /* 立刻给触觉反馈 */
        os_dialog_pop(ctx);
        settings_wifi_open_dlg(ctx, result);                 /* 立刻重画: 标签变"开···"/"关···" */
        hw_opt_start(true);
    } else if (result == 1) {   /* WiFi 开关 —— 同上 */
        /* 同蓝牙: 卡超时必须解锁, 否则 WiFi 初始化(1~3s)失败时界面会长期点不动 */
        if (s_wifi_opt) {
            if ((uint32_t)(esp_timer_get_time() / 1000) - s_wifi_opt_t0 < HW_OPT_STALE_MS) return;
            ESP_LOGW(TAG, "WiFi 切换超时未收尾 ⇒ 强制解锁, 允许重新点");
            s_wifi_opt = 0;
        }
        s_wifi_opt = wifi_is_on() ? 2 : 1;
        s_wifi_opt_t0 = (uint32_t)(esp_timer_get_time() / 1000);
        vibrator_click();
        os_dialog_pop(ctx);
        settings_wifi_open_dlg(ctx, result);
        hw_opt_start(false);                        /* 意图(WiFi 重启是否自启)在任务里写 NVS */
    } else if (result == 2) {
        /* WiFi 开且已连接 → "网络配置"; 仅开未连 → 直接扫描; WiFi 关 → 系统信息 */
        if (wifi_is_on() && wifi_manager_is_connected()) open_wifi_netcfg(ctx);
        else if (wifi_is_on())                           open_wifi_scan(ctx);
        else                                             settings_menu_open_info(ctx);
    } else if (result == 3) {   /* WiFi 开时末项 = 系统信息 */
        settings_menu_open_info(ctx);
    }
}

/* ---- WiFi 输密码键盘弹窗: 选网后同一弹窗原位变为 (SSID + 密码框 + 经典键盘) ----
 * 键盘用自定义经典 5 排 (非 52 键): 与之前版本 wiFi 键盘一致, 无底返回行, 键贴弹窗框
 * (键不画边框, 以弹窗 2px 外框为界). 顶部: WiFi 名称 + 密码框. */
static char  s_wifi_pwd_ssid[33];
static char  s_wifi_pwd_pass[65];
static int   s_wifi_pwd_len = 0;
/* ★ 2026-11-22 linit: 连接失败后回到键盘时, 在密码框下方显示一行原因/引导
 *   ("密码错误，请重新输入"). 空串 = 正常输入模式, 不占位不画. */
static char  s_wifi_pwd_hint[32];
/* ★ 2026-11-24 键盘精简: 42 键键盘改用共享模块 ui/kbd_lib/kbd_c42 (同一份布局/命中/
 *   标签/字符)。本页只留"弹窗版"的几何预设 + 自己的一份输入状态。
 *   原来这里是一整套自绘实现 (行表 wp_abc/wp_symk + wp_disp + wp_row_cols + 逐键
 *   触摸区间 + 5 段绘制), 与网络检测页那份逐字节重复。 */
static kbd_c42_state_t s_wp_st;    /* 符号层 / 大写 */
static kbd_c42_geo_t   s_wp_geo;   /* 弹窗版几何 (wifi_pwd_open 里铺开) */
/* 手柄光标 (2026-10-02 linit): 用触屏时不需要选中态; **一旦按方向键**就出现黑块光标,
 * 方向键移动、确认键敲下当前键。触摸一下即隐藏光标 (回归纯触屏观感)。 */
static bool  s_wp_gp     = false;  /* 已用方向键 → 显示光标 */
static int   s_wp_sel_r  = 4, s_wp_sel_c = 2;   /* 默认停在"回车"(直接按确认就是连接) */

/* 弹窗式几何: 直接复用"搜索WiFi"同款 350×250 居中弹窗外框 (margins 25);
 * 顶部 SSID/密码框, 中部经典 5 排自定义键盘贴弹窗底部 (无返回行). */
#define WPW_MARGIN  25
#define WPW_W       (UI_SCREEN_W - 2 * WPW_MARGIN)   /* 350 */
#define WPW_H       250                              /* 与搜索WiFi弹窗同高 */
#define WKB_LX      (WPW_MARGIN + 4)                 /* 键盘左内边 x = 29 */
#define WKB_ROWH    25                               /* 键盘排高 (整体缩短 1/3: 原 38) */
#define WKB_TOP     (WPW_MARGIN + WPW_H - 2 - 5*WKB_ROWH)  /* 键盘顶 y = 148 (贴弹窗底) */

/* ---- 手柄光标下的 (行,列) → 42 键 id (行表在共享模块里) ----
 * 列数: r0/r1=10, r2=9, r3=10 (Shift + 8字母 + 删除), r4=3 (&123 + 空格 + 回车) */
static int wp_row_cols(int r) {
    return (r == 2) ? 9 : ((r == 4) ? 3 : 10);
}
static int wp_id_of(int r, int c) {
    if (r < 0 || r > 4) return -1;
    if (r < 3) return r * 10 + c;                       /* 0..28 */
    if (r == 3) return (c == 0) ? KBD_C42_SHIFT
                       : (c == 9) ? KBD_C42_DEL
                       : KBD_C42_LETTER0 + (c - 1);
    return (c == 0) ? KBD_C42_SYM : (c == 1) ? KBD_C42_SPACE : KBD_C42_ENTER;
}
static void wifi_pwd_connect(ui_ctx_t *ctx);   /* 定义在下方 (回车键要用) */
/* 敲下某个键 id: 与触摸命中后做的事**完全一致** */
static void wp_apply(ui_ctx_t *ctx, int id) {
    switch (kbd_c42_act(id)) {
    case KBD_C42_ACT_CHAR: {
        char ch = kbd_c42_char(&s_wp_st, id);
        if (ch && s_wifi_pwd_len < 63) s_wifi_pwd_pass[s_wifi_pwd_len++] = ch;
        break;
    }
    case KBD_C42_ACT_SHIFT:   /* 符号层里按首键 = 退出符号层 (沿用原行为) */
        if (s_wp_st.sym) s_wp_st.sym = false;
        else             s_wp_st.shift = !s_wp_st.shift;
        break;
    case KBD_C42_ACT_BKSP:
        if (s_wifi_pwd_len > 0) s_wifi_pwd_len--;
        break;
    case KBD_C42_ACT_SYM:
        s_wp_st.sym = !s_wp_st.sym;
        break;
    case KBD_C42_ACT_SPACE:
        if (s_wifi_pwd_len < 63) s_wifi_pwd_pass[s_wifi_pwd_len++] = ' ';
        break;
    case KBD_C42_ACT_ENTER:
        wifi_pwd_connect(ctx);
        break;
    default: break;
    }
    ctx->needs_redraw = true;
}

/* 密码页发起连接后, 后台轮询连接结果并 toast 提示 */
static bool s_wifi_conn_pending = false;
/* ★ 2026-11-22: 上次失败的原因 (判断在丢弃凭据之前做, 否则 status 已被改成"未连接") */
static bool s_wifi_fail_pwd_bad  = false;
static bool s_wifi_fail_notfound = false;
/* ★ 2026-11-01: 记下发起时刻 —— 用来给"连接失败"判定加握手宽限期(见下面 poll 的注释)。 */
static uint32_t s_wifi_conn_t0 = 0;

static void wifi_pwd_connect(ui_ctx_t *ctx) {
    s_wifi_pwd_pass[s_wifi_pwd_len] = '\0';
    s_wifi_pwd_hint[0] = 0;   /* 这次是用户主动发起的连接尝试: 先撤掉上一次的失败提示 */
    /* ★ 2026-11-01 linit: 「输完密码就全程后台, 出问题再弹窗」。
     *   原来这里 os_dialog_pop 关键盘后又 os_dialog_toast("正在连接...")，
     *   而 toast 在弹窗栈空时会**自己开一个弹窗页** ⇒ 用户看到一个框挡在那里等。
     *   现在：关掉键盘就彻底回列表，连接在后台跑；成功静默, 失败才弹窗(见 conn_poll)。 */
    os_dialog_pop(ctx);                        /* 关密码键盘(扫描层) → 回列表 */
    if (!os_hw_is_active(OS_HW_WIFI)) os_hw_request(OS_HW_WIFI);   /* 与入口一致, 避免双重引用计数 */
    s_wifi_conn_we_opened = false;   /* 已确认连接意图: 后续取消不再释放(用户要保留 WiFi) */
    if (wifi_manager_connect(s_wifi_pwd_ssid, s_wifi_pwd_pass)) {
        s_wifi_conn_pending = true;
        s_wifi_conn_t0 = (uint32_t)(esp_timer_get_time() / 1000);
    } else {
        /* ★ 2026-11-22: 原来这里**什么都不做** —— 用户按回车后键盘关掉、界面毫无反应,
         *   看起来就是"点了没响应"。实际是管理器拒绝发起(同一凭据正在连 / set_config 失败)。
         *   给一句提示, 至少让人知道系统收到了。 */
        os_dialog_toast(ctx, "\xe6\xad\xa3\xe5\x9c\xa8\xe8\xbf\x9e\xe6\x8e\xa5\xef\xbc\x8c\xe8\xaf\xb7\xe7\xa8\x8d\xe5\x80\x99"); /* 正在连接，请稍候 */
    }
    ESP_LOGI("APPSTORE", "connect_start ssid=%s dlg_depth=%d", s_wifi_pwd_ssid, os_dialog_depth());
}

/* 每帧: 连接成功→"连接成功"提示; 失败(重试结束)→"连接失败" (设置内连接不提示 IP) */
/* ★ 2026-11-01: 导出给应用中心调用。
 *   原因: 连接结果轮询原来只挂在**设置页的 tick** 上 —— 从应用中心进 Wi-Fi 流程时
 *   设置页根本没被 push, 所以 `got_ip / connect_failed` 永远没人处理,
 *   `s_wifi_conn_pending` 一直挂着; 等用户日后进设置页时才突然弹一个过期的结果提示。
 *   连接结果是**全局事件**, 不该绑在某一页的 tick 上。 */
static void conn_fail_notify(ui_ctx_t *ctx);
void settings_wifi_conn_poll(ui_ctx_t *ctx) {
    if (!s_wifi_conn_pending) return;
    if (wifi_manager_is_connected()) {
        s_wifi_conn_pending = false;
        { char ipb[24] = {0}; wifi_manager_get_ip(ipb, sizeof(ipb));
          ESP_LOGI("APPSTORE", "got_ip ip=%s （静默成功, 不弹窗）", ipb); }
        /* ★ 成功不弹任何东西 —— 用户要"全程后台"。列表会自动刷新, 那就是最好的反馈。 */
        return;
    }

    /* ★★★ 2026-11-01 修「一发起就报连接失败, 几秒后后台又连上了」★★★
     *
     *   根因是**竞态**，不是真的失败：
     *   wifi_manager_connect() 内部先 esp_wifi_disconnect()(换目标时)，这个断开是**异步**的，
     *   WIFI_EVENT_STA_DISCONNECTED 会在事件任务里把 s_connecting 清成 false
     *   （见 wifi_manager.c 的 DISCONNECTED 分支）。于是：
     *     主线程 s_connecting = true → 事件任务清成 false → 驱动其实正在握手
     *   ⇒ 下一帧这里看到"既没连上、也不在连接中" → 立刻误判失败、弹"连接失败"；
     *     而 2~3 秒后 IP_EVENT_STA_GOT_IP 到了，网络其实是通的。
     *
     *   修法：给"失败"判定加一个**握手宽限期**。前 4 秒无论 s_connecting 是什么都不判失败；
     *   4 秒后若仍在重试则继续等，最多等到 15 秒（真·连不上才报）。 */
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    uint32_t dt  = now - s_wifi_conn_t0;
    if (dt < 4000u) return;                                     /* 握手窗口内: 不判失败 */
    if (wifi_manager_is_connecting()) {
        if (dt < 15000u) return;                                /* 还在自愈重试: 继续等 */
    } else if (dt < 6000u) {
        /* 4~6 秒"不在连接中"再复核 2 秒 —— 断开事件把 s_connecting 清掉、
         * 但驱动其实还在握手的窗口通常就在这几秒内。 */
        return;
    }
    s_wifi_conn_pending = false;
    ESP_LOGW("APPSTORE", "connect_failed (dt=%ums connecting=%d)", (unsigned)dt,
             (int)wifi_manager_is_connecting());
    /* ★★★ 2026-11-22 linit「密码输错不要保存 + 失败直接重输」★★★
     *   ① 先把失败原因记下来 (丢弃凭据会把 status 改成"未连接", 之后就看不出是密码错);
     *   ② 丢弃这份没连上的凭据 (只清内存, NVS 里上次能用的那份保留);
     *   ③ 再弹失败提示, 用户一点"确定"就**原位变回密码键盘** (密码保留, 方便改错的那一位),
     *      并在密码框下面写一行"密码错误，请重新输入" —— 不用退回列表重新找网络。 */
    { const char *st = wifi_manager_get_status();
      s_wifi_fail_pwd_bad  = (st && (strstr(st, "密码") || strstr(st, "PASSWORD")));
      s_wifi_fail_notfound = (st && strstr(st, "没找到")); }
    wifi_manager_discard_pending();
    /* ★ 只有失败才打断用户, 并且用**确认框**(需要用户确认), 不是一闪而过的 toast。 */
    conn_fail_notify(ctx);
}

/* 连接失败提示: 单独抽出来, 避免在 poll 里直接弹窗造成重入。
 * 内容按实际原因给一句能看懂的(密码错/找不到网络/超时)。
 * ★ 2026-11-22 linit: 提示框的"确定"直接接回密码键盘 (原位变形, 见 wifi_pwd_retry_open)。 */
static void wifi_pwd_retry_open(ui_ctx_t *ctx);   /* 定义在密码键盘之后 */
static void wifi_fail_retry_cb(ui_ctx_t *ctx, int result, void *ud) {
    (void)result; (void)ud;
    wifi_pwd_retry_open(ctx);
}
static void conn_fail_notify(ui_ctx_t *ctx) {
    char msg[96];
    /* ★ 2026-11-22: 用 poll 里提前记下的原因 —— 凭据已被丢弃, 现在的 status 是"未连接" */
    if (s_wifi_fail_pwd_bad) {
        snprintf(msg, sizeof(msg), "\xe8\xbf\x9e\xe6\x8e\xa5\xe5\xa4\xb1\xe8\xb4\xa5\xef\xbc\x9a\xe5\xaf\x86\xe7\xa0\x81\xe5\x8f\xaf\xe8\x83\xbd\xe4\xb8\x8d\xe5\xaf\xb9"); /* 连接失败：密码可能不对 */
    } else if (s_wifi_fail_notfound) {
        snprintf(msg, sizeof(msg), "\xe8\xbf\x9e\xe6\x8e\xa5\xe5\xa4\xb1\xe8\xb4\xa5\xef\xbc\x9a\xe6\xb2\xa1\xe6\x89\xbe\xe5\x88\xb0\xe8\xaf\xa5\xe7\xbd\x91\xe7\xbb\x9c"); /* 连接失败：没找到该网络 */
    } else {
        snprintf(msg, sizeof(msg), "\xe8\xbf\x9e\xe6\x8e\xa5\xe5\xa4\xb1\xe8\xb4\xa5\xef\xbc\x9a\xe8\xb6\x85\xe6\x97\xb6\xe6\x88\x96\xe4\xbf\xa1\xe5\x8f\xb7\xe5\xa4\xaa\xe5\xbc\xb1"); /* 连接失败：超时或信号太弱 */
    }
    os_dialog_confirm_ex(ctx, msg, 0, -1, wifi_fail_retry_cb, NULL);
}

static bool wifi_pwd_render(ui_ctx_t *ctx, os_dlg_stack_t *d, void *ud);

static bool wifi_pwd_touch(ui_ctx_t *ctx, os_dlg_stack_t *d, int x, int y, void *ud) {
    (void)d; (void)ud;
    s_wp_gp = false;                    /* 一触摸就把手柄光标收掉 (不让触屏用户看到黑块) */
    if (s_wifi_pwd_len < 0) s_wifi_pwd_len = 0;
    if (s_wifi_pwd_len > 63) s_wifi_pwd_len = 63;
    int id = kbd_c42_hit(&s_wp_geo, x, y);   /* 键盘外的点不动作, 但仍然吞掉 */
    if (id >= 0) wp_apply(ctx, id);
    return true;
}

static bool wifi_pwd_key(ui_ctx_t *ctx, os_dlg_stack_t *d, os_action_t a, void *ud) {
    (void)d; (void)ud;
    if (a == OS_ACTION_BACK) {   /* 密码框返回 = 退出连接流程: 若我们开的且未连上则释放 WiFi */
        if (s_wifi_conn_we_opened && !wifi_manager_is_connected()) os_hw_release(OS_HW_WIFI);
        s_wifi_conn_we_opened = false;
        os_dialog_pop(ctx); return true;
    }
    /* 方向键 = 光标导航 (2026-10-02 linit: "用手柄按方向键的时候就要选中") */
    if (a == OS_ACTION_LEFT || a == OS_ACTION_RIGHT || a == OS_ACTION_UP || a == OS_ACTION_DOWN) {
        s_wp_gp = true;                                  /* 出现黑块光标 */
        if (a == OS_ACTION_UP || a == OS_ACTION_DOWN) {
            int r = s_wp_sel_r + (a == OS_ACTION_DOWN ? 1 : -1);
            if (r < 0) r = 4; else if (r > 4) r = 0;     /* 5 排循环 */
            s_wp_sel_r = r;
            if (s_wp_sel_c >= wp_row_cols(r)) s_wp_sel_c = wp_row_cols(r) - 1;
        } else {
            int n = wp_row_cols(s_wp_sel_r);
            int c = s_wp_sel_c + (a == OS_ACTION_RIGHT ? 1 : -1);
            if (c < 0) c = n - 1; else if (c >= n) c = 0;
            s_wp_sel_c = c;
        }
        ctx->needs_redraw = true;
        return true;
    }
    if (a == OS_ACTION_CONFIRM) {
        if (s_wp_gp) wp_apply(ctx, wp_id_of(s_wp_sel_r, s_wp_sel_c));   /* 光标可见 → 敲当前键 */
        else         wifi_pwd_connect(ctx);                   /* 纯触屏/未导航过 → 原行为: 直接连 */
        return true;
    }
    return true;
}

static bool wifi_pwd_render(ui_ctx_t *ctx, os_dlg_stack_t *d, void *ud) {
    (void)d; (void)ud;
    st7305_handle_t *lcd = ctx->lcd;
    if (!lcd) return true;
    /* 不整屏清屏: 保留弹窗外围已有内容 (父菜单), 仅重画本弹窗口框 */
    int dx = WPW_MARGIN, dy = WPW_MARGIN;
    fill_rect(lcd, dx, dy, dx + WPW_W - 1, dy + WPW_H - 1, ST7305_COLOR_WHITE);
    for (int k = 0; k < 2; k++) {
        draw_hline(lcd, dx + k, dx + WPW_W - 1 - k, dy + k, ST7305_COLOR_BLACK);
        draw_hline(lcd, dx + k, dx + WPW_W - 1 - k, dy + WPW_H - 1 - k, ST7305_COLOR_BLACK);
        draw_vline(lcd, dx + k, dy + k, dy + WPW_H - 1 - k, ST7305_COLOR_BLACK);
        draw_vline(lcd, dx + WPW_W - 1 - k, dy + k, dy + WPW_H - 1 - k, ST7305_COLOR_BLACK);
    }
    /* WiFi 名称 (居中, 超长只显示前 20英文/10中文 防溢出) */
    const char *nm = s_wifi_pwd_ssid[0] ? s_wifi_pwd_ssid : "...";
    nm = text_clip(nm, WPW_W - 24);
    draw_text_centered(lcd, dy + 6, nm, false);
    /* 密码框 (明文显示) */
    char pl[72];
    size_t p = 0;
    static const char pw_pfx[] = "\xe5\xaf\x86\xe7\xa0\x81: ";  /* "密码: " */
    for (size_t i = 0; i < sizeof(pw_pfx) - 1 && p < sizeof(pl) - 1; i++) pl[p++] = pw_pfx[i];
    int shown = (s_wifi_pwd_len > 16) ? 16 : s_wifi_pwd_len;
    for (int i = 0; i < shown; i++) {                 /* 明文: 直接显示密码字符 */
        char ch = s_wifi_pwd_pass[i];
        if (ch == ' ') ch = (char)0xB7;               /* 空格显示为 · 占位(单字节) */
        if (p < sizeof(pl) - 2) { pl[p++] = ch; }
    }
    pl[p] = '\0';
    draw_text_capped(lcd, dx + 8, dy + 39, pl, false, WPW_W - 20);   /* 密码下移 5px */
    /* ★ 2026-11-22: 失败后重输模式的提示行 (在密码框与键盘之间的空白区) */
    if (s_wifi_pwd_hint[0])
        draw_text_centered(lcd, dy + 70, s_wifi_pwd_hint, false);
    /* 数字行上方横杠: 画在键盘顶上方 (密码不再碰线) */
    draw_hline(lcd, dx + 4, dx + WPW_W - 4, WKB_TOP - 2, ST7305_COLOR_BLACK);

    /* 当前触点 (按住反黑): 用无副作用 input_touch_now (不受 main.c 已消费
     * input_get_touch_pos 的锁存竞态影响, 保证按下去即变黑、松手即恢复) */
    int tv = 0, tx = -1, ty = -1;
    if (input_touch_now(&tx, &ty)) tv = 1;

    /* 键盘: 共享 42 键模块一次性画完 (布局/标签/分割线都在 kbd_c42).
     * 按下高亮: 手柄光标优先, 其次实时触点 (都用同一个 hit, 保证"点哪黑哪")。 */
    int press = s_wp_gp ? wp_id_of(s_wp_sel_r, s_wp_sel_c) : -1;
    if (tv) { int tid = kbd_c42_hit(&s_wp_geo, tx, ty); if (tid >= 0) press = tid; }
    kbd_c42_draw(lcd, &s_wp_geo, &s_wp_st, press);

    /* 键盘贴弹窗底部 (无底返回行) */
    ctx->needs_redraw = true;
    return true;
}

/* 打开/回到密码键盘. keep_text=true: 保留已输入的密码 (失败重输时用,
 * 用户只需改错的那几个字符, 不用从头敲). */
static void wifi_pwd_open(ui_ctx_t *ctx, const char *ssid, bool keep_text) {
    if (ssid) snprintf(s_wifi_pwd_ssid, sizeof(s_wifi_pwd_ssid), "%s", ssid);
    else s_wifi_pwd_ssid[0] = '\0';
    if (!keep_text) { s_wifi_pwd_len = 0; s_wifi_pwd_pass[0] = '\0'; }
    if (s_wifi_pwd_len < 0) s_wifi_pwd_len = 0;
    if (s_wifi_pwd_len > 63) { s_wifi_pwd_len = 63; s_wifi_pwd_pass[63] = '\0'; }
    s_wp_st.sym = false; s_wp_st.shift = false;
    kbd_c42_geo_popup(&s_wp_geo, WKB_LX, WKB_TOP);      /* 弹窗版几何, 与本页框内位置对齐 */
    s_wp_gp = false; s_wp_sel_r = 4; s_wp_sel_c = 2;   /* 光标默认停"回车" */

    /* 原位改写当前弹窗 (扫描列表 / 失败提示 → 输密码键盘) */
    os_dlg_stack_t *d = os_dialog_top_mut(ctx);
    if (!d) {
        /* ★ 2026-11-22: 键盘上一步已经被 pop 掉时 (输完密码就关键盘去后台连),
         *   栈里没东西可改写 ⇒ 直接新开一层, 否则失败后没办法回到输入界面。 */
        os_dlg_stack_t nd = {0};
        nd.no_footer = true;
        nd.on_render = wifi_pwd_render;
        nd.on_touch  = wifi_pwd_touch;
        nd.on_key    = wifi_pwd_key;
        os_dialog_push(ctx, &nd);
        os_dialog_mark_handled(ctx);
        ctx->needs_redraw = true;
        return;
    }
    d->count = 0;
    d->on_render = wifi_pwd_render;
    d->on_touch = wifi_pwd_touch;
    d->on_key = wifi_pwd_key;
    d->on_poll = NULL;   /* 关键: 清除扫描轮询 — 否则它会把 count 又改回网络数、
                           * 替换 items, 导致 on_render/count==0 分流失效, 键盘触点收不到 */
    d->cb = NULL;
    d->no_footer = true;   /* 自定义渲染无底"返回"行 */
    os_dialog_mark_handled(ctx);
    ctx->needs_redraw = true;
}

static void open_wifi_pwd_dlg(ui_ctx_t *ctx, const char *ssid) {
    s_wifi_pwd_hint[0] = '\0';           /* 正常输入模式: 不带失败提示 */
    wifi_pwd_open(ctx, ssid, false);
}

/* ★ 2026-11-22 linit「连接失败直接重新输入」: 失败提示框点"确定"后走这里 ——
 *   同一个弹窗就地变回键盘, 密码保留, 密码框下方写一行原因。
 *   没有目标 SSID (不是输密码起来的连接) 就不强行弹键盘。 */
static void wifi_pwd_retry_open(ui_ctx_t *ctx) {
    if (!s_wifi_pwd_ssid[0]) return;
    if (s_wifi_fail_pwd_bad)
        snprintf(s_wifi_pwd_hint, sizeof(s_wifi_pwd_hint), "\xe5\xaf\x86\xe7\xa0\x81\xe9\x94\x99\xe8\xaf\xaf\xef\xbc\x8c\xe8\xaf\xb7\xe9\x87\x8d\xe6\x96\xb0\xe8\xbe\x93\xe5\x85\xa5"); /* 密码错误，请重新输入 */
    else
        snprintf(s_wifi_pwd_hint, sizeof(s_wifi_pwd_hint), "\xe8\xbf\x9e\xe6\x8e\xa5\xe5\xa4\xb1\xe8\xb4\xa5\xef\xbc\x8c\xe8\xaf\xb7\xe9\x87\x8d\xe6\x96\xb0\xe8\xbe\x93\xe5\x85\xa5"); /* 连接失败，请重新输入 */
    wifi_pwd_open(ctx, s_wifi_pwd_ssid, true);
}

/* ---- WiFi 扫描列表弹窗 (3.3: 同一列表模板扫描/选择, 选后再输密码) ---- */
/* ★★★ 2026-10-27 修两个真问题 (linit 报: "扫描特别慢 / 看不见网络名称 / 画面刷新很慢"):
 *   ① 填充判据原来是 `cnt != d->count`, 而 d->count 初值就是 1 (占位行 "正在扫描 WiFi...")
 *      ⇒ **只扫到 1 个网络时 cnt==d->count, 条件不成立, 列表永远不填充**, 界面一直停在
 *      "正在扫描 WiFi...", 一个名字都看不到。改成显式哨兵 s_scan_ui_cnt(-1=未填充)。
 *   ② wifi_manager_scan_start() 原来在 **UI 线程**里同步跑 (要 esp_wifi_start + 断开
 *      + 两次 vTaskDelay + 失败重试 200ms) ⇒ 射频启动那 1~2 秒整屏不刷新, 手感像卡死。
 *      改成: 弹窗立刻出现 → 后台任务开射频+扫描 → poll 只在结果变化时重绘。 */
static volatile int  s_scan_ui_cnt = -1;   /* -1=还没填充过; >=0=已填充的条数 */
static volatile bool s_scan_busy   = false;/* 后台 scan_start 正在跑 */
static volatile bool s_scan_failed = false;/* 本次 scan_start 失败 */
static volatile bool s_scan_cancel = false;/* 弹窗已关, 后台别再留扫描 */
static volatile bool s_scan_retried = false;/* ★ 2026-11-22: 本次弹窗已自动重扫过一次 */

static void wifi_scan_task(void *arg)
{
    (void)arg;
    bool ok = wifi_manager_scan_start();
    if (s_scan_cancel) wifi_manager_scan_stop();   /* 弹窗已关: 别让扫描空转/占驱动内存 */
    s_scan_failed = !ok;
    s_scan_busy   = false;
    vTaskDelete(NULL);
}

static void wifi_scan_dlg_poll(ui_ctx_t *ctx, os_dlg_stack_t *d, void *ud) {
    (void)ud;
    int cnt = wifi_manager_get_scan_count();
    if (cnt > 24) cnt = 24;                    /* MAX_AP (wifi_manager.h) */
    if (cnt > 0) {
        if (cnt != s_scan_ui_cnt) {            /* 结果有变化才重建列表 */
            d->count = cnt;
            for (int i = 0; i < cnt; i++) {
                char ssid[33];
                if (wifi_manager_get_scan_ssid(i, ssid, sizeof(ssid)) && ssid[0])
                    snprintf(d->items[i], sizeof(d->items[i]), "%.*s", (int)sizeof(d->items[i]) - 1, ssid);
                else
                    snprintf(d->items[i], sizeof(d->items[i]), "??");
            }
            if (d->sel >= d->count) d->sel = d->count - 1;
            s_scan_ui_cnt = cnt;
            ctx->needs_redraw = true;
        }
        return;
    }
    /* cnt == 0: 结果还没到 / 真没有 / 起不来 */
    if (s_scan_ui_cnt < 0 && !s_scan_busy) {
        if (s_scan_failed) {
            snprintf(d->items[0], sizeof(d->items[0]),
                     "\xe6\x89\xab\xe6\x8f\x8f\xe5\xa4\xb1\xe8\xb4\xa5\xef\xbc\x8c\xe8\xaf\xb7\xe9\x87\x8d\xe8\xaf\x95"); /* 扫描失败，请重试 */
            d->count = 1; d->sel = 0; s_scan_ui_cnt = 0;
            ctx->needs_redraw = true;
        } else if (wifi_manager_is_scan_done()) {
            /* ★★★ 2026-11-22 linit「刚开 WiFi 第一次搜索提示没有网络, 再搜一次才行」★★★
             *   即使已经修掉"连接流程抢空口"(wifi_manager 里扫描前提前置
             *   s_suppress_reconnect), 仍有一种情况会真的返回 0 个 AP:
             *   射频刚起来那几个百毫秒, 主动扫描的 probe 还没换来任何回应。
             *   这时**自动再扫一次**, 不要用"未找到网络"打发用户 ——
             *   只重试一次, 第二次仍为空才认为附近确实没有 AP(不会无限循环)。 */
            if (!s_scan_retried) {
                s_scan_retried = true;
                s_scan_busy = true;
                if (xTaskCreate(wifi_scan_task, "wifi_scan", 5120, NULL, 4, NULL) == pdPASS) {
                    ESP_LOGI("APPSTORE", "首次扫描结果为空 → 自动重扫一次 (不算用户操作)");
                    ctx->needs_redraw = true;
                    return;                 /* 界面继续显示"正在扫描 WiFi..." */
                }
                s_scan_busy = false;
            }
            /* 扫描完成但没搜到任何网络 → 显示"未找到", 不卡在"正在扫描..." */
            snprintf(d->items[0], sizeof(d->items[0]),
                     "\xe6\x9c\xaa\xe6\x89\xbe\xe5\x88\xb0\xe7\xbd\x91\xe7\xbb\x9c"); /* 未找到网络 */
            d->count = 1; d->sel = 0; s_scan_ui_cnt = 0;
            ctx->needs_redraw = true;
        }
    }
}
static void wifi_scan_dlg_cb(ui_ctx_t *ctx, int result, void *ud) {
    (void)ud;
    s_scan_cancel = true;              /* 告诉后台任务: 弹窗已关, 起完扫描自行收尾 */
    wifi_manager_scan_stop();
    s_scan_ui_cnt = -1;                /* 下次进来重新填充 */
    if (result < 0) {   /* 返回/取消: 若本次仅为扫码而开 WiFi 且尚未连上 → 关掉, 避免射频常开 */
        if (s_wifi_conn_we_opened && !wifi_manager_is_connected()) os_hw_release(OS_HW_WIFI);
        s_wifi_conn_we_opened = false;
        return;
    }
    char ssid[33];
    if (!wifi_manager_get_scan_ssid(result, ssid, sizeof(ssid)) || !ssid[0]) return;
    ESP_LOGI("APPSTORE", "ap_selected idx=%d ssid=%s", result, ssid);

    /* ★ 2026-10-20 linit 定的三条规则 */
    char saved_ssid[33] = {0}, saved_pass[65] = {0};
    wifi_manager_get_saved(saved_ssid, sizeof(saved_ssid), saved_pass, sizeof(saved_pass));
    bool same = (saved_ssid[0] && strcmp(saved_ssid, ssid) == 0);

    /* ① 点的就是当前已连的那个 ⇒ 只看信息, **不要重连** */
    if (same && wifi_manager_is_connected()) {
        /* ★ 2026-10-30 linit: 不再显示 IP, 只提示"已连接 + SSID"。
         *   用户明确要求"连接成功不用显示 IP"; IP 在"网络检测"页仍可查。 */
        char msg[64];
        snprintf(msg, sizeof(msg), "%.20s  \xe5\xb7\xb2\xe8\xbf\x9e\xe6\x8e\xa5", ssid);  /* 已连接 */
        os_dialog_toast(ctx, msg);
        return;
    }
    /* ② 有保存密码的同名网络 ⇒ 直接用保存的密码连, 不弹键盘;
     *    连不上再说 (自愈任务会重试, 用户也可以再点一次, 这次会走③输密码) */
    if (same && saved_pass[0]) {
        /* ★ 2026-11-22: 记下目标网络 —— 保存的密码也可能过期/被改, 连不上时
         *   失败提示的"确定"要能直接把这个网络的密码键盘弹出来重输。 */
        snprintf(s_wifi_pwd_ssid, sizeof(s_wifi_pwd_ssid), "%s", ssid);
        s_wifi_pwd_len = 0;
        s_wifi_pwd_pass[0] = '\0';
        /* ★ 2026-10-20: 三种情况给三种提示, 不再"点了没反应" */
        if (!wifi_manager_connect(ssid, saved_pass)) {
            os_dialog_toast(ctx, "\xe6\xad\xa3\xe5\x9c\xa8\xe8\xbf\x9e\xe6\x8e\xa5\xef\xbc\x8c\xe8\xaf\xb7\xe7\xa8\x8d\xe5\x80\x99"); /* 正在连接，请稍候 */
            return;
        }
        /* ★ 2026-11-22: 这条路径原来**不进结果轮询** ⇒ 保存的密码过期时连不上也
         *   一声不响, 用户只看到列表里的网一直不出现"已连接"。现在和输密码路径一样
         *   等结果: 成功静默、失败弹提示并让用户重输。 */
        s_wifi_conn_pending = true;
        s_wifi_conn_t0 = (uint32_t)(esp_timer_get_time() / 1000);
        os_dialog_toast(ctx, "\xe7\x94\xa8\xe5\xb7\xb2\xe4\xbf\x9d\xe5\xad\x98\xe5\xaf\x86\xe7\xa0\x81\xe8\xbf\x9e\xe6\x8e\xa5\xe2\x80\xa6"); /* 用已保存密码连接… */
        return;
    }
    /* ③ 其余 (新网络 / 密码变了) → 输密码键盘 */
    ESP_LOGI("APPSTORE", "password_required ssid=%s dlg_depth=%d", ssid, os_dialog_depth());
    open_wifi_pwd_dlg(ctx, ssid);
}
/* ================= 网络配置 (二级) =================
 * 连接记录(可逐个忘记) + 扫描新网络 + 当前 Wi-Fi 信息(IP/网关/DNS/密码明文)。 */
static char s_netcfg_ssid[33];
#define WIFI_HIST_MAX_UI 6

static void wifi_info_dlg(ui_ctx_t *ctx)
{
    static char L[10][44];
    const char *ptrs[10];
    int n = 0;
    char ssid[33] = "", pass[65] = "";
    wifi_manager_get_saved(ssid, sizeof(ssid), pass, sizeof(pass));

    char ip[16] = "-", mask[16] = "-", gw[16] = "-", d1[16] = "-", d2[16] = "-";
    uint8_t ch = 0; int rssi = 0; int auth = -1;
    esp_netif_t *nif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (nif) {
        esp_netif_ip_info_t ii;
        if (esp_netif_get_ip_info(nif, &ii) == ESP_OK) {
            snprintf(ip,   sizeof(ip),   IPSTR, IP2STR(&ii.ip));
            snprintf(mask, sizeof(mask), IPSTR, IP2STR(&ii.netmask));
            snprintf(gw,   sizeof(gw),   IPSTR, IP2STR(&ii.gw));
        }
        esp_netif_dns_info_t d;
        if (esp_netif_get_dns_info(nif, ESP_NETIF_DNS_MAIN,   &d) == ESP_OK)
            snprintf(d1, sizeof(d1), IPSTR, IP2STR(&d.ip.u_addr.ip4));
        if (esp_netif_get_dns_info(nif, ESP_NETIF_DNS_BACKUP, &d) == ESP_OK &&
            d.ip.u_addr.ip4.addr != 0)
            snprintf(d2, sizeof(d2), IPSTR, IP2STR(&d.ip.u_addr.ip4));
    }
    /* ★ 2026-11-22: 统一走 wifi_manager 只读接口(RSSI/加密/信道), 不再直连驱动 */
    int _auth = -1;
    wifi_manager_get_ap_info(&rssi, &_auth, &ch);
    auth = _auth;

    const char *auths = (auth == WIFI_AUTH_OPEN) ? "开放"
                      : (auth == WIFI_AUTH_WEP)  ? "WEP"
                      : (auth >= WIFI_AUTH_WPA3_PSK) ? "WPA3"
                      : (auth >= WIFI_AUTH_WPA2_PSK) ? "WPA2" : "WPA";

    snprintf(L[n], 44, "\xe7\xbd\x91\xe7\xbb\x9c:%s", ssid);              n++;  /* 网络: */
    snprintf(L[n], 44, "\xe5\xaf\x86\xe7\xa0\x81:%s", pass[0] ? pass : "-"); n++; /* 密码: 明文 */
    snprintf(L[n], 44, "IP:%s", ip);                                      n++;
    snprintf(L[n], 44, "\xe6\x8e\xa9\xe7\xa0\x81:%s", mask);              n++;  /* 掩码: */
    snprintf(L[n], 44, "\xe7\xbd\x91\xe5\x85\xb3:%s", gw);                 n++;  /* 网关: */
    snprintf(L[n], 44, "DNS:%s", d1);                                     n++;
    snprintf(L[n], 44, "\xe5\xa4\x87\xe7\x94\xa8" "DNS:%s", d2);   /* 备用 + DNS (断开字符串, 免 \xa8D 被当成三字节转义) */             n++;  /* 备用DNS: */
    snprintf(L[n], 44, "\xe4\xbf\xa1\xe5\x8f\xb7:%d dBm", rssi);           n++;  /* 信号: */
    snprintf(L[n], 44, "\xe5\x8a\xa0\xe5\xaf\x86:%s  \xe4\xbf\xa1\xe9\x81\x93:%d", auths, ch); n++; /* 加密/信道 */
    for (int i = 0; i < n; i++) ptrs[i] = L[i];
    os_dialog_list(ctx, "", ptrs, n, 0, settings_menu_noop, NULL);
}

static void wifi_forget_cb(ui_ctx_t *ctx, int result, void *ud)
{
    (void)ud;
    if (result == 0) wifi_manager_forget(s_netcfg_ssid);
    os_dialog_pop(ctx);
    open_wifi_netcfg(ctx);          /* 重开刷新记录列表 */
}

/* 三级: 连接记录 (已连过的 Wi-Fi, 点一条 → 忘记?) */
static void wifi_hist_cb(ui_ctx_t *ctx, int result, void *ud)
{
    (void)ud;
    if (result < 0) return;
    if (wifi_manager_history_get(result, s_netcfg_ssid, sizeof(s_netcfg_ssid), NULL, 0))
        os_dialog_confirm_ex(ctx, "\xe5\xbf\x98\xe8\xae\xb0\xe8\xbf\x99\xe4\xb8\xaa\xe7\xbd\x91\xe7\xbb\x9c?",
                             0, -1, wifi_forget_cb, NULL);   /* 忘记这个网络? */
}

static void open_wifi_hist(ui_ctx_t *ctx)
{
    static char items[WIFI_HIST_MAX_UI][40];
    const char *ptrs[WIFI_HIST_MAX_UI];
    int n = 0, cnt = wifi_manager_history_count();
    for (int i = 0; i < cnt && n < WIFI_HIST_MAX_UI; i++) {
        char ssid[33];
        if (wifi_manager_history_get(i, ssid, sizeof(ssid), NULL, 0))
            snprintf(items[n], sizeof(items[n]), "%.*s", (int)sizeof(items[0]) - 1, ssid);
        else
            snprintf(items[n], sizeof(items[n]), "-");
        ptrs[n] = items[n]; n++;
    }
    if (n == 0) {                                     /* 一条都没有 */
        snprintf(items[0], sizeof(items[0]), "\xe6\x9a\x82\xe6\x97\xa0\xe8\xae\xb0\xe5\xbd\x95");  /* 暂无记录 */
        ptrs[0] = items[0]; n = 1;
    }
    os_dialog_list(ctx, "", ptrs, n, 0, wifi_hist_cb, NULL);
}

/* 二级: 三个固定入口 */
static void wifi_netcfg_cb(ui_ctx_t *ctx, int result, void *ud)
{
    (void)ud;
    if (result == 0)      open_wifi_hist(ctx);                                   /* 连接记录 */
    else if (result == 1) wifi_info_dlg(ctx);                                    /* 当前Wi-Fi信息 */
    else if (result == 2) { os_dialog_pop(ctx); open_wifi_scan(ctx); }           /* 扫描新网络 */
}

static void open_wifi_netcfg(ui_ctx_t *ctx)
{
    static char items[3][40];
    const char *ptrs[3];
    int n = 0;
    snprintf(items[n], sizeof(items[n]), "\xe8\xbf\x9e\xe6\x8e\xa5\xe8\xae\xb0\xe5\xbd\x95"); n++;              /* 连接记录 */
    snprintf(items[n], sizeof(items[n]), "\xe5\xbd\x93\xe5\x89\x8dWi-Fi\xe4\xbf\xa1\xe6\x81\xaf"); n++;         /* 当前Wi-Fi信息 */
    snprintf(items[n], sizeof(items[n]), "\xe6\x89\xab\xe6\x8f\x8f\xe6\x96\xb0\xe7\xbd\x91\xe7\xbb\x9c"); n++;  /* 扫描新网络 */
    for (int i = 0; i < n; i++) ptrs[i] = items[i];
    os_dialog_list(ctx, "", ptrs, n, 0, wifi_netcfg_cb, NULL);
}

static void open_wifi_scan(ui_ctx_t *ctx) {
    /* ★★★ 2026-10-27: 先把弹窗顶上去, 再后台开射频+扫描 —— 射频启动 1~2 秒不再冻住 UI。
     *   原来这里同步调 wifi_manager_scan_start(), 它会 esp_wifi_start() + 断开 + 两次
     *   vTaskDelay, 全程占着 UI 线程 ⇒ "扫描特别慢 / 画面刷新很慢" 的主因。 */
    s_scan_ui_cnt = -1;
    s_scan_failed = false;
    s_scan_cancel = false;
    s_scan_retried = false;   /* ★ 2026-11-22: 每次新开扫描弹窗都重新给一次自动重扫机会 */
    os_dlg_stack_t dlg;
    memset(&dlg, 0, sizeof(dlg));
    snprintf(dlg.items[0], sizeof(dlg.items[0]), "%s", "\xe6\xad\xa3\xe5\x9c\xa8\xe6\x89\xab\xe6\x8f\x8f WiFi..."); /* 正在扫描 WiFi... */
    dlg.count = 1;
    dlg.sel = 0;
    dlg.on_poll = wifi_scan_dlg_poll;
    dlg.cb = wifi_scan_dlg_cb;
    {
        /* 需要复用时：把当前弹窗(确认框)原位改写成扫描列表，不 pop 页面、不闪 */
        os_dlg_stack_t *cur = (s_scan_reuse_top && os_dialog_depth() > 0)
                              ? os_dialog_top_mut(ctx) : NULL;
        if (cur) {
            uint32_t keep = cur->open_ms;    /* 保留打开时刻, 不触发超时 */
            *cur = dlg;
            cur->open_ms = keep;
            os_dialog_mark_handled(ctx);     /* 回调返回后别把这一层自动关掉 */
            ESP_LOGI("APPSTORE", "scan_ui: 原位改写当前弹窗(不 pop 页面, 无闪烁)");
        } else {
            os_dialog_push(ctx, &dlg);
        }
    }
    ESP_LOGI("APPSTORE", "scan_start busy=%d wifi_en=%d conn=%d dlg_depth=%d",
             (int)s_scan_busy, (int)wifi_manager_is_enabled(),
             (int)wifi_manager_is_connected(), os_dialog_depth());
    if (!s_scan_busy) {
        s_scan_busy = true;
        if (xTaskCreate(wifi_scan_task, "wifi_scan", 5120, NULL, 4, NULL) != pdPASS) {
            s_scan_busy = false;
            s_scan_failed = true;
        }
    }
    ESP_LOGI(TAG, "WiFi 扫描开始(后台)");
}

/* ================= 乐观 UI: 蓝牙/WiFi 开关 (2026-10-25 linit) =================
 * 问题: 点"蓝牙/ WiFi 开关"要等 bt_manager_enable()/esp_wifi_start() 真正跑完
 *       (蓝牙 300ms~1s, WiFi 1~3s) 才重画列表 —— 这段时间界面是**死的**, 按键无反应。
 * 做法: 点击瞬间先改状态标签("开···"/"关···")+ 震动反馈 + 立即重画, 真正启用丢到
 *       后台任务里跑; 跑完由 wifi_dlg_poll 把标签刷新成最终值。
 *       ⇒ 手感上"点了就生效", 实际耗时被藏到后面。 */
/* s_bt_opt / s_wifi_opt 已在文件上方前置声明 (0=空闲 1=正在开 2=正在关) */

static void hw_opt_task(void *arg)
{
    bool bt = (bool)(intptr_t)arg;
    if (bt) {
        int want = s_bt_opt;
        if (want == 1) {
            os_hw_request(OS_HW_BT);
            /* ★ 2026-11-04: 引用计数可能被历史路径漏 release 抬到 >0, 那时 os_hw_request
             *   只会 ++ 而**不启动底层** ⇒ 点了"开"什么都不发生(实测"经常无法开关")。
             *   这里再显式 ensure 一次: bt_manager_enable() 幂等, 已就绪时毫秒返回。 */
            if (!bt_manager_is_ready()) bt_manager_enable();
            /* ★ 2026-11-24: 不再写「用户主动关」标记 —— 该标记现在只表示
             *   **手柄页的「开机自动回连」开关**, 由用户在那里显式切换;
             *   设置页开/关蓝牙只作用于当前射频, 不应替用户改开机偏好。 */
        } else if (want == 2) {
            os_hw_reset(OS_HW_BT);   /* 先抹平错位计数, 否则下一次"开"仍然起不来 */
            /* ★ 2026-11-24 linit「关蓝牙要真还内存」: 原来调 bt_manager_disable()
             *   = bt_shutdown(false) = **只关射频, 栈结构全留着** (controller/Bluedroid/
             *   esp_hidh 约 71KB 内部 RAM 一直占着), 用户观察到的就是"关了蓝牙内存没恢复"。
             *   设置页手动关 = 最后一个使用者退出, 走 disable_release 深拆栈才对
             *   (与 os_hw 引用计数归零时的行为一致)。代价: 下次开要 1~2s 完整初始化,
             *   但这本来就在 hw_opt_task 后台跑, 界面显示"开···", 不卡主循环。 */
            bt_manager_disable_release();
            /* ★ 2026-11-24: 同上 —— 关蓝牙不等关开机回连。用户要"关了蓝牙也照常
             *   开机试回连" (linit 2026-11-24 明确要求), 所以这里也不写标记。 */
        }
        s_bt_opt = 0;
    } else {
        int want = s_wifi_opt;
        if (want == 1) {
            os_hw_request(OS_HW_WIFI);
            wifi_manager_set_want_on(true);
            /* ★ 2026-11-04: 同蓝牙 —— 引用计数若被历史路径抬到 >0, os_hw_request 只会 ++
             *   而不启动底层, 表现就是"点了开但 WiFi 一直起不来"。这里显式 ensure 一次
             *   (wifi_manager_enable 幂等, 已开时立即返回)。 */
            if (!wifi_manager_is_enabled() && !wifi_manager_enable())
                ESP_LOGW("SETTINGS", "WiFi 启动失败");
        } else if (want == 2) {
            os_hw_reset(OS_HW_WIFI);   /* 先抹平错位计数, 否则下一次"开"仍然起不来 */
            wifi_manager_disable();
            wifi_manager_set_want_on(false);
        }
        s_wifi_opt = 0;
    }
    ESP_LOGI("SETTINGS", "%s 后台切换完成 (bt_is_on=%d wifi_is_on=%d)",
             bt ? "蓝牙" : "WiFi", (int)bt_is_on(), (int)wifi_is_on());
    vTaskDelete(NULL);
}

static void hw_opt_start(bool bt)
{
    if (xTaskCreate(hw_opt_task, "hw_opt", 4096, (void *)(intptr_t)bt, 3, NULL) != pdPASS) {
        /* 任务建不出来 (内存极端紧张): 退回同步执行, 功能正确但不乐观 */
        if (bt) { int w = s_bt_opt; s_bt_opt = 0;
                  if (w == 1) { os_hw_request(OS_HW_BT);
                                if (!bt_manager_is_ready()) bt_manager_enable(); }
                  else if (w == 2) { os_hw_reset(OS_HW_BT); bt_manager_disable_release(); } }
        else    { int w = s_wifi_opt; s_wifi_opt = 0;
                  if (w == 1) { os_hw_request(OS_HW_WIFI); wifi_manager_set_want_on(true);
                                if (!wifi_manager_is_enabled()) wifi_manager_enable(); }
                  else if (w == 2) { os_hw_reset(OS_HW_WIFI); wifi_manager_disable();
                                     wifi_manager_set_want_on(false); } }
    }
}

/* 状态文字: 有在途操作时显示"开···/关···", 否则显示真实状态 */
/* ★ 2026-10-27 linit: 状态文字**只保留单个"开/关"** —— 原来在途时显示 "开···"/"关···",
 *   字数变多 ⇒ 这一行(居中/右对齐)整体往左挪一下, 观感像"抖了一下"。
 *   现在固定两字宽度, 点开关时只有文字本身变, 位置不动。 */
static const char *bt_state_str(void)
{
    return bt_is_on() ? "开" : "关";
}
static const char *wifi_state_str(void)
{
    return wifi_is_on() ? "开" : "关";
}

/* 按当前(乐观)状态生成菜单项. 返回条数. */
static int wifi_dlg_build(char items[][32], const char *ptrs[], int cap)
{
    int n = 0;
    if (n < cap) { snprintf(items[n], 32, "蓝牙:%s", bt_state_str());   ptrs[n] = items[n]; n++; }
    if (n < cap) { snprintf(items[n], 32, "WiFi:%s", wifi_state_str()); ptrs[n] = items[n]; n++; }
    if (wifi_is_on() && n < cap) {
        snprintf(items[n], 32, "%s",
                 wifi_manager_is_connected() ? "网络配置" : "连接WiFi");
        ptrs[n] = items[n]; n++;
    }
    if (n < cap) { snprintf(items[n], 32, "系统信息"); ptrs[n] = items[n]; n++; }
    s_wifi_idx_selfcheck = n;
    if (n < cap) { snprintf(items[n], 32, "硬件管理"); ptrs[n] = items[n]; n++; }
    /* 2026-11-03: 「性能监视」入口已删除 —— 它现在是独立应用
     * (应用中心 → 应用 → 系统), 不再藏在本页的二级菜单里。 */
    return n;
}

/* 在途操作跑完 / WiFi 连上 ⇒ 就地把标签刷新成最终值 (不重开弹窗, 不打断用户) */
static void wifi_dlg_poll(ui_ctx_t *ctx, os_dlg_stack_t *d, void *ud)
{
    (void)ud;
    static uint32_t last = 0;
    uint32_t now = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    if (now - last < 150) return;      /* 150ms 节流, 别每帧重排字符串 */
    last = now;

    char items[8][32];
    const char *ptrs[8];
    int n = wifi_dlg_build(items, ptrs, 8);
    bool changed = (n != d->count);
    for (int i = 0; i < n && !changed; i++)
        if (strcmp(d->items[i], items[i]) != 0) changed = true;
    if (!changed) return;

    for (int i = 0; i < n; i++)
        snprintf(d->items[i], sizeof(d->items[0]), "%.*s",
                 (int)(sizeof(d->items[0]) - 1), items[i]);
    d->count = n;
    if (d->sel >= n) d->sel = n - 1;
    if (d->sel < 0)  d->sel = 0;
    ctx->needs_redraw = true;
}

void settings_wifi_open_dlg(ui_ctx_t *ctx, int sel) {
    char items[8][32];
    const char *ptrs[8];
    int n = wifi_dlg_build(items, ptrs, 8);
    sel = (sel < 0) ? 0 : (sel >= n ? n - 1 : sel);
    os_dlg_stack_t dlg;
    memset(&dlg, 0, sizeof(dlg));
    dlg.count = n;
    for (int i = 0; i < n; i++) snprintf(dlg.items[i], sizeof(dlg.items[0]), "%s", ptrs[i]);
    dlg.sel = sel;
    dlg.cb  = on_wifi_select;
    /* ★ 乐观 UI 的"刷新"半边: 后台开关跑完 / WiFi 连上后自动更新标签 */
    dlg.on_poll = wifi_dlg_poll;
    os_dialog_push(ctx, &dlg);
}

