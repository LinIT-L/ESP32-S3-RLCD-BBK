/**
 * engine_ui.c — 引擎页共用 UI: 双栏骨架 + 「引擎优化」设置块.
 * 实现从 page_engine.c 原样抽出 (行为不变), 供所有引擎页 (含 J2ME) 共用.
 */
#include "os.h"
#include "os_pane.h"
#include "engine_ui.h"
#include "ui_common.h"
#include "input.h"
#include "virtual_keys.h"
#include "vid_tune.h"       /* 画面优化器 */
#include "nv.h"
#include "svc_cfg.h"
#include "bt_manager.h"     /* bt_manager_is_connected: 虚拟按键"自动"档 */
#include "esp_log.h"
#include <string.h>
#include <stdio.h>

#define TAG "ENGUI"

/* ==== 引擎优化 (通用: 显示模式/虚拟按键/抗锯齿/灰度/按键声音/触摸震动/画面优化器) ====
 * 抗锯齿 与 灰度 是两个独立项:
 *  - 灰度(gr): 总开关. 开=按抗锯齿选 4/5 档灰度; 关=纯黑白. 默认开.
 *  - 抗锯齿(aa): 灰度详情档位, 仅在灰度开启时生效. 开=5档更平滑, 关=4档. 默认开. */
#define EGSET_NS "os_gset"
static uint8_t s_edm = 1, s_evk = 2, s_aaf = 1, s_gray = 1;   /* 显示模式 / vkey / 抗锯齿 / 灰度 */
/* 按键声音 / 触摸震动 (引擎优化)。★ 2026-11-23 linit「所有按键声音默认全部关闭」:
 *   按键声音默认由 开→**关**; 震动不在"按键声音"范围内, 保持默认开。 */
static uint8_t s_esnd = 0, s_evib = 1;

/* 页面追加的设置在标准行之后 */
static int                  s_extra_n = 0;
static eng_extra_render_cb  s_extra_render = NULL;
static eng_extra_select_cb  s_extra_select = NULL;
/* ★ 标准行隐藏掩码 + 由它算出的"追加行起始索引"。
 * 隐藏行不显示也不响应点选, 追加行紧跟着可见标准行排 (不留空洞)。 */
static uint16_t             s_std_mask = 0;
static int                  s_std_visible = ENG_SET_COUNT;

void eng_ui_set_std_mask(uint16_t mask)
{
    s_std_mask = mask;
    s_std_visible = 0;
    for (int i = 0; i < ENG_SET_COUNT; i++)
        if (!(mask & (1u << i))) s_std_visible++;
}
static bool std_hidden(int i) { return (i >= 0 && i < ENG_SET_COUNT) && (s_std_mask & (1u << i)); }
/* 可见显示位置 → 标准行号; 返回 -1 表示该位置属于页面追加行。 */
static int std_row_at(int vis)
{
    int seen = 0;
    for (int i = 0; i < ENG_SET_COUNT; i++) {
        if (std_hidden(i)) continue;
        if (seen == vis) return i;
        seen++;
    }
    return -1;
}

void eng_ui_set_extra(int count, eng_extra_render_cb r, eng_extra_select_cb s)
{
    s_extra_n = (count > 0) ? count : 0;
    s_extra_render = r;
    s_extra_select = s;
}

void eng_ui_load(void)
{
    nvs_handle_t h;
    if (nv_open(EGSET_NS, NVS_READONLY, &h) == ESP_OK) {
        uint8_t v;
        if (nv_get_u8(h, "dm", &v) == ESP_OK && v <= 2) s_edm = v;
        if (nv_get_u8(h, "vk", &v) == ESP_OK && v <= 2) s_evk = v;
        if (nv_get_u8(h, "aa", &v) == ESP_OK && v <= 1) s_aaf = v;   /* 抗锯齿 */
        if (nv_get_u8(h, "gr", &v) == ESP_OK && v <= 1) s_gray = v;  /* 灰度 */
        if (nv_get_u8(h, "esd", &v) == ESP_OK && v <= 1) s_esnd = v; /* 按键声音 */
        if (nv_get_u8(h, "evb", &v) == ESP_OK && v <= 1) s_evib = v; /* 触摸震动 */
        nv_close(h);
    }
    /* ★ 2026-11-23 linit「所有按键声音默认全部关闭」: 一次性迁移。
     *   历史默认是"开", 存量机器的 NVS 里已经写死了 esd=1 —— 只改编译期初值
     *   对这些机器完全无效。这里用一个标记键 esd0: 没标记 ⇒ 强制关并置标记;
     *   有标记 ⇒ 说明已迁移过, 之后用户在设置里手动打开也不再被覆盖。 */
    if (svc_cfg_get_u8(EGSET_NS, "esd0", 0) != 1) {
        s_esnd = 0;
        svc_cfg_set_u8(EGSET_NS, "esd", 0);
        svc_cfg_set_u8(EGSET_NS, "esd0", 1);
    }
    /* 应用到全局输入层 (引擎游戏模式按键点击音 / 震动) */
    input_set_engine_sound(s_esnd != 0);
    input_set_engine_vib(s_evib != 0);
}

static void egs_save(void)
{
    /* ★ 2026-11-29 NVS 规范化: 6 个键一次批量事务（原来 6 次 open+commit+close）。 */
    svc_cfg_txn_t t;
    if (svc_cfg_begin(&t, EGSET_NS) != ESP_OK) return;
    svc_cfg_put_u8(&t, "dm", s_edm);   svc_cfg_put_u8(&t, "vk", s_evk);
    svc_cfg_put_u8(&t, "aa", s_aaf);   svc_cfg_put_u8(&t, "gr", s_gray);
    /* ⛔ 不再存 "vo": 音量统一由 audio_player 持久化 */
    svc_cfg_put_u8(&t, "esd", s_esnd); svc_cfg_put_u8(&t, "evb", s_evib);
    svc_cfg_commit(&t);
}

uint8_t eng_ui_edm(void)  { return s_edm; }
uint8_t eng_ui_evk(void)  { return s_evk; }
bool    eng_ui_aa(void)   { return s_aaf != 0; }
bool    eng_ui_gray(void) { return s_gray != 0; }

static const char *edm_name(void) { return s_edm == 0 ? "点对点" : (s_edm == 2 ? "拉伸" : "全屏"); }
static const char *evk_name(void) { return s_evk == 0 ? "关" : (s_evk == 1 ? "开" : "自动"); }
static const char *aaf_name(void) { return s_aaf ? "开" : "关"; }
static const char *gray_name(void){ return s_gray ? "开" : "关"; }
static const char *esnd_name(void){ return s_esnd ? "开" : "关"; }
static const char *evib_name(void){ return s_evib ? "开" : "关"; }

/* 与步步高一致的引擎优化排版: 全角空格补齐到 target 字宽, 使所有冒号竖直对齐 (左对齐) */
#define ENG_FULL_SPACE "　"
void eng_ui_pad_label(char *buf, size_t len, int target, const char *name, const char *val)
{
    int n = 0;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        if ((*p & 0xC0) != 0x80) n++;
    int pad = (n < target) ? target - n : 0;
    int pos = 0;
    for (int i = 0; i < pad && pos < (int)len; i++)
        pos += snprintf(buf + pos, len - (size_t)pos, "%s", ENG_FULL_SPACE);
    snprintf(buf + pos, len - (size_t)pos, "%s: %s", name, val);
}

void eng_ui_settings_render(ui_ctx_t *ctx, os_pane_t *p, int rx0, int rx1,
                            int list_y, int list_bottom, int top_row, int off_mod)
{
    (void)rx1; (void)list_bottom;
    st7305_handle_t *lcd = ctx->lcd;
    if (!lcd) return;
    char buf[48];
    for (int i = 0; i < p->settings_count; i++) {
        int vis = top_row + i;                 /* 可见位置 (隐藏行不占位) */
        if (vis >= p->settings_count) break;
        buf[0] = '\0';
        int row = std_row_at(vis);
        if (row >= 0) {
            switch (row) {
            case 0: eng_ui_pad_label(buf, sizeof(buf), 5, "显示模式", edm_name()); break;
            case 1: eng_ui_pad_label(buf, sizeof(buf), 5, "虚拟按键", evk_name()); break;
            case 2: eng_ui_pad_label(buf, sizeof(buf), 5, "抗锯齿", aaf_name()); break;
            case 3: eng_ui_pad_label(buf, sizeof(buf), 5, "灰度", gray_name()); break;
            /* 原「音量」项已删除: 全局音量统一由下拉快捷栏调 */
            case 4: eng_ui_pad_label(buf, sizeof(buf), 5, "按键声音", esnd_name()); break;
            case 5: eng_ui_pad_label(buf, sizeof(buf), 5, "触摸震动", evib_name()); break;
            case 6: eng_ui_pad_label(buf, sizeof(buf), 5, "画面优化器", vid_tune_enabled() ? "开" : "关"); break;
            default: break;
            }
        } else {
            int ei = vis - s_std_visible;      /* 追加行序号 */
            if (s_extra_render && ei >= 0 && ei < s_extra_n)
                s_extra_render(ctx, ei, buf, sizeof(buf));
        }
        if (!buf[0]) continue;
        int ry = list_y + i * 32 - off_mod;
        bool sel = (p->focus == 1 && vis == p->sel_item);
        if (sel) fill_rect(lcd, rx0, ry, rx1, ry + 30, ST7305_COLOR_BLACK);
        draw_text(lcd, rx0 + 8, ry + 4, buf, sel);
    }
}

void eng_ui_settings_select(ui_ctx_t *ctx, os_pane_t *p, int item)
{
    (void)p;
    int row = std_row_at(item);
    if (row >= 0) {
        if      (row == 0) s_edm = (uint8_t)((s_edm + 1) % 3);
        else if (row == 1) s_evk = (uint8_t)((s_evk + 1) % 3);
        else if (row == 2) s_aaf ^= 1;                                          /* 抗锯齿 */
        else if (row == 3) s_gray ^= 1;                                         /* 灰度 */
        else if (row == 4) { s_esnd ^= 1; input_set_engine_sound(s_esnd != 0); } /* 按键声音 */
        else if (row == 5) { s_evib ^= 1; input_set_engine_vib(s_evib != 0); }   /* 触摸震动 */
        else if (row == 6) { vid_tune_set_enabled(!vid_tune_enabled()); }        /* 画面优化器 */
        egs_save();
    } else {
        int ei = item - s_std_visible;     /* 页面自己的行自己存 NVS, 不走 os_gset 事务 */
        if (s_extra_select && ei >= 0 && ei < s_extra_n) s_extra_select(ctx, ei);
    }
    ctx->needs_redraw = true;
}

/* ★ 2026-11-24 linit「开了虚拟手柄自动隐藏, 用手柄时虚拟手柄还显示」:
 *   虚拟按键"自动"档 = 没有实体手柄连接时才显示 —— 必须**每帧跟随**, 不能只在进游戏
 *   那一刻判一次: 进游戏时蓝牙往往还在握手(连接要 1~2s), 那一刻必然判成"未连接"
 *   ⇒ 虚拟手柄显示出来, 之后手柄连上了也没人再评估, 就一直挂着。
 *   只在 s_evk==2 生效: 手动开(1)即使接着手柄也照用户设置显示, 手动关(0)永不显示。 */
void eng_ui_auto_follow(void)
{
    if (s_evk == 2) virtual_keys_set_enabled(!bt_manager_any_connected());
}

/* ==== 双栏页面骨架 ==== */
void eng_pane_setup(os_pane_t *p, const char *root,
                    bool (*is_item)(const char *name),
                    os_pane_select_cb on_select,
                    const char *settings_label, int settings_count,
                    void (*settings_render)(ui_ctx_t *, os_pane_t *, int, int, int, int, int, int),
                    os_pane_settings_cb on_settings_select)
{
    if (!p) return;
    /* ★ 2026-11-22: 每次进页面都重读一次配置 (NVS 键与 BBK 页共用, 不重读会出现
     *   "这里改了那里不跟")。几个 NVS 读的代价可忽略。 */
    eng_ui_load();
    if (!p->loaded) {
        p->root = root;
        p->is_item = is_item;
        p->on_select = on_select;
        p->all_label = NULL;
        p->settings_label = settings_label;
        /* 用共享设置渲染时, 可见行数 = 未隐藏标准行 + 追加行; 隐藏行不占位 */
        p->settings_count = (settings_render == eng_ui_settings_render)
                          ? (s_std_visible + s_extra_n) : settings_count;
        p->settings_render = settings_render;
        p->on_settings_select = on_settings_select;
        p->list_y = OS_CONTENT_Y;   /* 统一: 状态栏下沿 */
        os_pane_reset(p);
    }
    os_pane_build_right(p);
}

void eng_pane_render(ui_ctx_t *ctx, os_pane_t *p)
{
    st7305_handle_t *lcd = ctx->lcd;
    if (!lcd) return;
    st7305_clear(lcd, ST7305_COLOR_WHITE);
    os_pane_render(ctx, p);
}

void eng_pane_action(ui_ctx_t *ctx, os_pane_t *p, os_action_t a)
{
    if (os_pane_action(ctx, p, a)) return;
    if (a == OS_ACTION_BACK) os_pop(ctx);
}

bool eng_pane_touch(ui_ctx_t *ctx, os_pane_t *p, int x, int y)
{
    return os_pane_touch(ctx, p, x, y);
}

void eng_pane_poll(ui_ctx_t *ctx, os_pane_t *p)
{
    os_pane_poll(ctx, p);
}
