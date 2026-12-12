/*
 * j2me_emu.c — LinTOS host for the nano_j2me runtime.
 *
 * Owns the VM task, the 1bpp composition (RGB565 -> grayscale -> ST7305),
 * rotation, the reused standard virtual gamepad, the J2ME number pad, and
 * the mapping from LinTOS joypad/touch into MIDP key/pointer events.
 */
#include "j2me_internal.h"
#include "j2me_emu.h"

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <esp_log.h>
#include <esp_attr.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <math.h>        /* powf: 亮度曲线只在上电时算 256 次 */
#include <sys/stat.h>
#include <dirent.h>
#include <unistd.h>

#include "input.h"
#include "virtual_keys.h"
#include "j2me_quant.h"   /* Java 专用 RGB565 → 1bpp 量化链路 (亮度曲线 + 8x8 Bayer) */
#include "audio_player.h" /* audio_player_pcm_reserve: 进引擎先占 PCM 环形缓冲 */

/* 中文 fallback 字体 (j2me_font_cjk.c) */
const nj_font *const *j2me_font_cjk_slots(void);
#include "st7305.h"
#include "ui_common.h"
#include "svc_cfg.h"

#define TAG "J2ME"

/* VM task stack: PSRAM static allocation, mirroring the other LinTOS engines.
 * nano_j2me's interpreter has deeper C recursion than a GB core, so 48 KB. */
#define J2ME_VM_STACK   (48 * 1024)
#define J2ME_EVQ_DEPTH  64

static EXT_RAM_BSS_ATTR StackType_t s_vm_stack[J2ME_VM_STACK / sizeof(StackType_t)];
static StaticTask_t     s_vm_tcb;      /* TCB must be internal RAM */
static j2me_host_t      s_host;
static char             s_jar_path[256];
static nj_run_opts      s_opts;
static volatile int     s_vm_rc;

/* pointer/numpad edge state, host-task only */
static uint8_t s_prev_jp = 0xFF;
static int     s_prev_np = -1;
static bool    s_ptr_down = false;

/* ---------------- settings ---------------- */
#define CFG_NS "j2me_emu"
void j2me_cfg_load(j2me_cfg_t *out)
{
    if (!out) return;
    out->rot    = svc_cfg_get_u8(CFG_NS, "rot", J2ME_ROT_90);
    out->vk     = svc_cfg_get_u8(CFG_NS, "vk", 1);
    out->numpad = svc_cfg_get_u8(CFG_NS, "num", 1);
    out->scale  = svc_cfg_get_u8(CFG_NS, "scale", 0);
    if (out->rot > 3) out->rot = J2ME_ROT_90;
    if (out->vk > 2) out->vk = 1;
    if (out->numpad > 1) out->numpad = 1;
    if (out->scale > 1) out->scale = 0;
    /* 运行时字段的默认: 与 engine_ui 的编译期默认一致 (全屏 / 抗锯齿开 / 灰度开)。
     * 页面层 js_run 会用 eng_ui_* 覆盖, 这里兜住"不经页面直接 start"的路径。 */
    out->disp_mode = 1;
    out->aa        = 1;
    out->gray      = 1;
}

void j2me_cfg_save(const j2me_cfg_t *cfg)
{
    if (!cfg) return;
    svc_cfg_txn_t t;
    if (svc_cfg_begin(&t, CFG_NS) != ESP_OK) return;
    svc_cfg_put_u8(&t, "rot", cfg->rot);
    svc_cfg_put_u8(&t, "vk", cfg->vk);
    svc_cfg_put_u8(&t, "num", cfg->numpad);
    svc_cfg_put_u8(&t, "scale", cfg->scale);
    svc_cfg_commit(&t);
}

/* ---------------- input mapping ----------------
 * LinTOS GB joypad bits (active low):
 *   A B SEL STA RIGHT LEFT UP DOWN = bits 0..7
 * J2ME mapping (kept simple and predictable for classic 2D titles):
 *   D-pad -> NJ_KEY_UP/DOWN/LEFT/RIGHT
 *   A     -> NJ_KEY_5       (the classic "fire" / select key)
 *   B     -> NJ_KEY_SOFT_LEFT
 *   SEL   -> NJ_KEY_SOFT_RIGHT
 *   STA   -> NJ_KEY_CLEAR   (game-side back)
 *   numpad -> NJ_KEY_0..9 / STAR / POUND
 */
static const nj_key s_dir_keys[4] = {
    NJ_KEY_RIGHT, NJ_KEY_LEFT, NJ_KEY_UP, NJ_KEY_DOWN
};
static const nj_key s_abc_keys[4] = {
    NJ_KEY_5, NJ_KEY_SOFT_LEFT, NJ_KEY_SOFT_RIGHT, NJ_KEY_CLEAR
};

static void emit_key(j2me_host_t *s, nj_key k, nj_event_type type)
{
    nj_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = (nj_u1)type;
    ev.key = (nj_u1)k;
    xQueueSend(s->evq, &ev, 0);
}

/* ---------------- numpad geometry ----------------
 * 3 columns x 4 rows on the right side, above the shared virtual gamepad.
 * This is a J2ME-specific input device (feature phones have a numeric
 * keypad); the D-pad/A/B/SEL/STA itself is the shared virtual_keys module. */
#define NP_X0   286
#define NP_Y0   8
#define NP_CW   36
#define NP_CH   27
#define NP_COLS 3
#define NP_ROWS 4
static const char s_np_labels[NP_ROWS][NP_COLS][3] = {
    { "1", "2", "3" }, { "4", "5", "6" },
    { "7", "8", "9" }, { "*", "0", "#" }
};
static const nj_key s_np_keys[NP_ROWS][NP_COLS] = {
    { NJ_KEY_1, NJ_KEY_2, NJ_KEY_3 },
    { NJ_KEY_4, NJ_KEY_5, NJ_KEY_6 },
    { NJ_KEY_7, NJ_KEY_8, NJ_KEY_9 },
    { NJ_KEY_STAR, NJ_KEY_0, NJ_KEY_POUND }
};

/* ★ 2026-11-30: 显示模式 (全局「引擎优化」的 显示模式), 与渲染/触控共用同一套几何。
 *   0=点对点: 1 游戏像素 = 1 屏像素, 居中, 不缩放;
 *   1=全屏  : 等比适应 (letterbox), 原 scale=0 行为;
 *   2=拉伸  : 非等比铺满整屏, 原 scale=1 的"填充"只是等比裁切, 这里是真正的拉伸。
 *   ⚠ 触控必须用同一个函数算 ox/oy/sc, 否则改了显示模式后点哪都不是那儿。 */
static void j2me_viewport(int rot, uint8_t mode, float *scx, float *scy,
                          int *ow, int *oh, int *ox, int *oy)
{
    int gw = J2ME_FB_W, gh = J2ME_FB_H;
    int dw = (rot == 1 || rot == 3) ? gh : gw;
    int dh = (rot == 1 || rot == 3) ? gw : gh;
    if (mode == 0) {                 /* 点对点 */
        *scx = *scy = 1.0f;
        *ow = dw; *oh = dh;
    } else if (mode == 2) {          /* 拉伸铺满 */
        *scx = (float)ST7305_WIDTH  / (float)dw;
        *scy = (float)ST7305_HEIGHT / (float)dh;
        *ow = ST7305_WIDTH; *oh = ST7305_HEIGHT;
    } else {                         /* 全屏 (等比适应) */
        float sc = (float)ST7305_WIDTH / (float)dw;
        float sc_fit = (float)ST7305_HEIGHT / (float)dh;
        if (sc_fit < sc) sc = sc_fit;
        *scx = *scy = sc;
        *ow = (int)(dw * sc); *oh = (int)(dh * sc);
    }
    *ox = (ST7305_WIDTH  - *ow) / 2;
    *oy = (ST7305_HEIGHT - *oh) / 2;
}

/* Physical screen -> game canvas (reverse rotation + viewport). */
static bool screen_to_game(int sx, int sy, int *gx, int *gy)
{
    j2me_host_t *s = &s_host;
    int rot = s->cfg.rot;
    int gw = J2ME_FB_W, gh = J2ME_FB_H;
    int dw = (rot == 1 || rot == 3) ? gh : gw;
    int dh = (rot == 1 || rot == 3) ? gw : gh;
    float scx, scy; int ow, oh, ox, oy;
    j2me_viewport(rot, s->cfg.disp_mode, &scx, &scy, &ow, &oh, &ox, &oy);
    float rx = (float)(sx - ox) / scx;
    float ry = (float)(sy - oy) / scy;
    if (rx < 0 || ry < 0 || rx >= dw || ry >= dh) return false;
    int x = (int)rx, y = (int)ry;
    switch (rot) {
    case J2ME_ROT_0:   *gx = x;       *gy = y;       break;
    case J2ME_ROT_90:  *gx = gh - 1 - y; *gy = x;    break;
    case J2ME_ROT_180: *gx = gw - 1 - x; *gy = gh - 1 - y; break;
    default:           *gx = y;       *gy = gw - 1 - x; break;
    }
    return true;
}

/* ---------------- display composition ----------------
 * ★★★ 2026-11-30 (第二轮) 画面过黑根因修复 ★★★
 *   上一轮把「灰阶量化」直接复用 GBC 的 board_rlcd_rgb565_to_shade + 2x2 图案,
 *   实机效果是"整屏黑、暗部全糊、只剩白点", 根因有三条, 都在**链路**上, 不在某一个阈值:
 *
 *   ① **值域/权重借错了对象**。GBC 的 gray = r5*38 + g6*75 + b5*15 是为 GB/GBC 的
 *      2bit 调色板标定的, 值域 0..6368, 4 档门限 {5572,3184,796} 也是按 4 档密度
 *      {0,1,3,4} 点反算的。Java 是**全彩 16bit**, 颜色连续分布, 硬塞进 4 档以后:
 *        · 亮度 < 12.5% (gray<796) → 第 3 档 = 100% 黑;
 *        · 12.5%..50% → 第 2 档 = **75% 黑**。
 *      实测《Cave Escape》标题画面最常见的颜色是 (72,52,40)/(24,16,8)/(0,8,8),
 *      亮度 2%~22%, 于是整屏被判成"75%~100% 黑" —— 这就是"整体过黑"。
 *   ② **2x2 图案只有 5 档灰度**(0/25/50/75/100%), 中间调没有过渡; 而 Java 画面
 *      暗部集中, 恰好全落在 50%/75% 这两档上, 暗部层次被压成两块。
 *   ③ 2x2 图案按屏幕奇偶取 cell: 缩小/放大后相邻屏幕像素常映射到同一源像素,
 *      图案周期(2px)与缩放比不对齐 ⇒ 平坦色块里出现规则噪点, 轮廓被淹没。
 *
 *   本轮改为**Java 专用**的一整条链路 (不再借用 GBC 的量化):
 *     RGB565 → 8bit 亮度(正确权重) → 亮度曲线(补 1bpp 抖动的"墨点增益",
 *     抬暗部、端点严格保持 0/255) → 8x8 有序 Bayer 抖动(64 级灰) → 1bpp 输出。
 *   · 端点死区: 亮度 ≤20 一律黑、≥235 一律白 ⇒ 纯黑背景**没有**白点噪声,
 *     纯白区域也没有黑点, 细线/文字不被抖动打散。
 *   · 8x8 图案周期 8px, 且按**屏幕坐标**取样, 静态画面图案固定不闪。
 *   · 全整数/查表实现: 每像素 3 次乘加 + 2 次查表, 比原来的 shade 判定还便宜。 */

/* 量化 LUT 与算法在 include/j2me_quant.h (主机测试与固件共用同一份实现) */
static j2me_quant_t s_quant;

static inline void put_dot(st7305_handle_t *lcd, int x, int y, int black)
{
    if ((unsigned)x >= ST7305_WIDTH || (unsigned)y >= ST7305_HEIGHT) return;
    int inv_y = ST7305_HEIGHT - 1 - y;
    uint32_t idx = (uint32_t)(x >> 1) * (ST7305_HEIGHT >> 2) + (uint32_t)(inv_y >> 2);
    uint8_t bit = (uint8_t)(7u - (((inv_y & 3) << 1) | (x & 1)));
    if (black) lcd->fb[idx] &= (uint8_t)~(1u << bit);
    else       lcd->fb[idx] |= (uint8_t)(1u << bit);
}

int j2me_present(void *ud, int x, int y, int w, int h)
{
    (void)x; (void)y; (void)w; (void)h;
    j2me_host_t *s = (j2me_host_t *)ud;
    st7305_handle_t *lcd = s->lcd;
    if (!lcd || !lcd->fb) return 0;
    if (s->paused) return 0;   /* confirm dialog owns the panel right now */

    /* ★★★ 2026-11-30 (第三轮) 实机根因: 游戏自驱重绘把 VM 任务跑满 ★★★
     *   串口实测: `task_wdt: IDLE1 (CPU 1) 未被喂狗, 当前任务 j2me_vm`,
     *   回溯 nj_midp_frame → c_serviceRepaints → Canvas.paint → g_drawImage。
     *   这些游戏在 paint 里又请求重绘, 一帧接一帧不停; 每次 present 都要做
     *   整屏 12 万像素量化 + 15KB SPI 送屏(≈10ms) ⇒ CPU1 100%、IDLE1 饿死、
     *   每 5 秒一条看门狗(串口被刷满), 主界面/游戏全卡。
     *   运行时自己的 fps_cap 只在"帧循环"里生效, 管不到这种自驱重绘,
     *   所以在**送屏这一层**限流: 距上帧不足 33ms 就让出 CPU(真正的 vTaskDelay,
     *   不是空转), 既压到 ~30fps, 又把 CPU 让给 IDLE/音频任务。 */
    static int64_t s_next_us = 0;
    int64_t now_us = esp_timer_get_time();
    if (s_next_us == 0) s_next_us = now_us;
    if (now_us < s_next_us) {
        int64_t wait_ms = (s_next_us - now_us) / 1000;
        if (wait_ms > 0) vTaskDelay(pdMS_TO_TICKS((uint32_t)wait_ms));
    }
    s_next_us = esp_timer_get_time() + 33333;   /* 30 fps */

    st7305_clear(lcd, ST7305_COLOR_WHITE);
    int rot = s->cfg.rot;
    int gw = J2ME_FB_W, gh = J2ME_FB_H;
    int dw = (rot == 1 || rot == 3) ? gh : gw;
    int dh = (rot == 1 || rot == 3) ? gw : gh;
    float scx, scy; int ow, oh, ox, oy;
    j2me_viewport(rot, s->cfg.disp_mode, &scx, &scy, &ow, &oh, &ox, &oy);

    /* ★★★ 2026-11-30 (第二轮) 画面过黑根因修复 ★★★
     *   上一轮把「灰阶量化」直接复用 GBC 的 board_rlcd_rgb565_to_shade + 2x2 图案,
     *   实机效果是"整屏黑、暗部全糊、只剩白点", 根因有三条, 都在**链路**上:
     *     ① 值域/权重借错了对象: GBC 的 gray=r5*38+g6*75+b5*15 值域 0..6368、
     *        4 档门限 {5572,3184,796} 是按 2bit 调色板 4 档密度反算的; Java 是全彩
     *        连续色调, 硬塞进 4 档后亮度<12.5% 变纯黑、12.5%~50% 变 75% 黑 ——
     *        实测《Cave Escape》标题画面主色亮度只有 2%~22%, 于是整屏被判成
     *        "75%~100% 黑", 这就是"整体过黑"。
     *     ② 2x2 图案只有 5 档(0/25/50/75/100%), 没有中间过渡; Java 暗部密集,
     *        全落在 50%/75% 两档, 暗部层次被压成两块。
     *     ③ 图案按屏幕奇偶取 cell, 与缩放比不对齐 ⇒ 平坦色块出现规则噪点, 轮廓被淹没。
     *
     *   现在走 Java 专用链路: RGB565 → 8bit 亮度(正确权重) → 亮度曲线(补 1bpp
     *   抖动的墨点增益, 端点严格 0/255) → 8x8 有序 Bayer(64 级灰) → 1bpp。
     *   · 端点死区: 亮度 ≤20 恒黑、≥235 恒白 ⇒ 纯黑背景无白点, 纯白无黑点;
     *   · 图案周期 8px 且按屏幕坐标取样, 静态画面固定不闪。 */
    bool gray_on = s->cfg.gray != 0;
    j2me_quant_init(&s_quant);
    /* ★ 2026-11-30 性能: 原内层每像素两次 float 除法 (dx/scx, dy/scy),
     *   ESP32-S3 无硬件 FPU 除法 ⇒ 每帧 12 万次软件浮点除法, 是"Java 慢"的
     *   主要 CPU 开销之一。改成 16.16 定点步进: 每行/每列只算一次增量,
     *   内层用整数累加 + 移位, 彻底消除热循环里的除法。结果与原 (int)(d/sc) 一致。 */
    const int step_x = (scx > 0) ? (int)(0x10000u / scx) : 0x10000; /* 1/scx 定点 */
    const int step_y = (scy > 0) ? (int)(0x10000u / scy) : 0x10000; /* 1/scy 定点 */
    for (int dy = 0; dy < oh; dy++) {
        int acc_y = (int)((int64_t)dy * step_y);
        int gy_src = acc_y >> 16;
        if (gy_src >= dh) gy_src = dh - 1;
        int acc_x = 0;              /* dx=0 时源坐标 = 0 */
        for (int dx = 0; dx < ow; dx++, acc_x += step_x) {
            int gx_src = acc_x >> 16;
            if (gx_src >= dw) gx_src = dw - 1;
            int cx, cy;
            switch (rot) {
            case J2ME_ROT_0:   cx = gx_src;       cy = gy_src;       break;
            case J2ME_ROT_90:  cx = gh - 1 - gy_src; cy = gx_src;    break;
            case J2ME_ROT_180: cx = gw - 1 - gx_src; cy = gh - 1 - gy_src; break;
            default:           cx = gy_src;       cy = gw - 1 - gx_src; break;
            }
            uint16_t rgb = s->rgb_fb[cy * J2ME_FB_W + cx];
            put_dot(lcd, ox + dx, oy + dy,
                    j2me_px_black(&s_quant, rgb, ox + dx, oy + dy, gray_on ? 1 : 0));
        }
    }

    /* The page sets virtual_keys_set_enabled() from cfg (including the
     * "auto" mode that follows the BT pad) before the VM starts; the engine
     * only honours that shared state, exactly like every other engine. */
    if (virtual_keys_is_enabled()) virtual_keys_draw(lcd);

    if (s->cfg.numpad) {
        /* ★ 2026-11-30: 数字键盘与虚拟手柄共用旋转变换。旋转是 90° 倍数+等比缩放,
         *   矩形仍轴对齐: 只需把每格左上角/右下角做 map, 得到物理框后逐点填充。 */
        for (int r = 0; r < NP_ROWS; r++) {
            for (int c = 0; c < NP_COLS; c++) {
                int bx0 = NP_X0 + c * NP_CW, by0 = NP_Y0 + r * NP_CH;
                int px0, py0, px1, py1;
                virtual_keys_map_point(bx0, by0, &px0, &py0);
                virtual_keys_map_point(bx0 + NP_CW - 3, by0 + NP_CH - 3, &px1, &py1);
                if (px1 < px0) { int t = px0; px0 = px1; px1 = t; }
                if (py1 < py0) { int t = py0; py0 = py1; py1 = t; }
                for (int yy = py0; yy <= py1; yy++)
                    for (int xx = px0; xx <= px1; xx++)
                        put_dot(lcd, xx, yy, 0);
                /* 边框: 旋转后仍画矩形描边 */
                for (int xx = px0; xx <= px1; xx++) { put_dot(lcd, xx, py0, 1); put_dot(lcd, xx, py1, 1); }
                for (int yy = py0; yy <= py1; yy++) { put_dot(lcd, px0, yy, 1); put_dot(lcd, px1, yy, 1); }
                /* 数字字形保持水平可读, 锚点走 map */
                int tx, ty; virtual_keys_map_point(bx0 + 12, by0 + 7, &tx, &ty);
                draw_text(lcd, tx, ty, s_np_labels[r][c], false);
            }
        }
    }
    st7305_partial_invalidate_pub();
    st7305_flush(lcd);
    return 1;
}

/* ---------------- host input -> nj_queue ---------------- */
void j2me_host_poll(void *ud)
{
    j2me_host_t *s = (j2me_host_t *)ud;
    uint8_t jp = input_get_held_gb_joypad();
    uint8_t changed = jp ^ s_prev_jp;
    for (int b = 0; b < 4; b++) {
        if (changed & (1u << b))
            emit_key(s, s_abc_keys[b], (jp & (1u << b)) ? NJ_EV_KEY_DOWN : NJ_EV_KEY_UP);
        if (changed & (1u << (b + 4)))
            emit_key(s, s_dir_keys[b], (jp & (1u << (b + 4))) ? NJ_EV_KEY_DOWN : NJ_EV_KEY_UP);
    }
    s_prev_jp = jp;

    int tx, ty;
    bool down = input_get_touch_pos(&tx, &ty);
    int np = -1;
    if (s->cfg.numpad && down) {
        /* ★ 2026-11-30: 数字键盘与虚拟手柄共用同一套旋转变换 ——
         *   物理触点逆变换回基础坐标, 再与写死的网格框比对, 保证"画哪点哪"。 */
        int bx, by;
        virtual_keys_unmap_point(tx, ty, &bx, &by);
        for (int r = 0; r < NP_ROWS; r++) {
            for (int c = 0; c < NP_COLS; c++) {
                int x0 = NP_X0 + c * NP_CW, y0 = NP_Y0 + r * NP_CH;
                if (bx >= x0 && bx < x0 + NP_CW - 2 && by >= y0 && by < y0 + NP_CH - 2)
                    np = r * NP_COLS + c;
            }
        }
    }
    if (np != s_prev_np) {
        if (s_prev_np >= 0)
            emit_key(s, s_np_keys[s_prev_np / NP_COLS][s_prev_np % NP_COLS], NJ_EV_KEY_UP);
        if (np >= 0)
            emit_key(s, s_np_keys[np / NP_COLS][np % NP_COLS], NJ_EV_KEY_DOWN);
        s_prev_np = np;
    }
    if (np < 0) {
        int gx, gy;
        if (down && screen_to_game(tx, ty, &gx, &gy)) {
            nj_event ev; memset(&ev, 0, sizeof(ev));
            ev.type = (nj_u1)(s_ptr_down ? NJ_EV_POINTER_MOVE : NJ_EV_POINTER_DOWN);
            ev.x = (nj_s2)gx; ev.y = (nj_s2)gy;
            xQueueSend(s->evq, &ev, 0);
            s_ptr_down = true;
        } else if (s_ptr_down) {
            nj_event ev; memset(&ev, 0, sizeof(ev));
            ev.type = (nj_u1)NJ_EV_POINTER_UP;
            xQueueSend(s->evq, &ev, 0);
            s_ptr_down = false;
        }
    }
}

/* ---------------- VM task ---------------- */
static void vm_task(void *arg)
{
    (void)arg;
    nj_port port;
    j2me_port_init(&port, &s_host);
    s_vm_rc = nj_run(&port, &s_opts);
    s_host.running = false;
    vTaskDelete(NULL);
}

/* ---------------- public API ---------------- */

/* 逐级建目录 (FatFs 的 mkdir 不建父目录, 直接 mkdir 深层路径会失败) */
static void j2me_mkdir_p(const char *path)
{
    char tmp[128];
    size_t n = path ? strlen(path) : 0;
    if (n == 0 || n >= sizeof(tmp)) return;
    memcpy(tmp, path, n + 1);
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        (void)mkdir(tmp, 0755);
        *p = '/';
    }
    (void)mkdir(tmp, 0755);
}

/* ★ 2026-11-30: 旧库目录 /sdcard/roms/j2me 的内容整体并入 /sdcard/roms/java。
 *   只在 rename 目标不存在时移动, 同名一律保留新目录里那份 (不覆盖用户已放的游戏);
 *   全部搬完且旧目录空了就删掉, 免得左栏/文件浏览里永远挂着一个空壳。
 *   目录也能整项 rename (FatFs 同卡内支持), 所以子分类不用递归。 */
static void j2me_merge_legacy_root(void)
{
    struct stat st;
    if (stat(J2ME_ROM_ROOT_LEGACY, &st) != 0 || !S_ISDIR(st.st_mode)) return;
    DIR *d = opendir(J2ME_ROM_ROOT_LEGACY);
    if (!d) return;
    struct dirent *e;
    int moved = 0;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        char src[320], dst[320];
        int sn = snprintf(src, sizeof(src), "%s/%s", J2ME_ROM_ROOT_LEGACY, e->d_name);
        int dn = snprintf(dst, sizeof(dst), "%s/%s", J2ME_ROM_ROOT, e->d_name);
        if (sn < 0 || sn >= (int)sizeof(src) || dn < 0 || dn >= (int)sizeof(dst)) {
            ESP_LOGW(TAG, "旧库条目名过长, 跳过: %.64s", e->d_name);
            continue;
        }
        struct stat ds;
        if (stat(dst, &ds) == 0) continue;          /* 新目录已有同名: 以新的为准 */
        if (rename(src, dst) == 0) moved++;
        else ESP_LOGW(TAG, "旧库迁移失败(保留原处): %s", src);
    }
    closedir(d);
    bool empty = true;
    DIR *chk = opendir(J2ME_ROM_ROOT_LEGACY);
    if (chk) {
        struct dirent *x;
        while ((x = readdir(chk)) != NULL) {
            if (x->d_name[0] != '.') { empty = false; break; }
        }
        closedir(chk);
    }
    if (empty) {
        (void)rmdir(J2ME_ROM_ROOT_LEGACY);
        ESP_LOGI(TAG, "旧库已并入 %s (移 %d 项)", J2ME_ROM_ROOT, moved);
    } else {
        ESP_LOGW(TAG, "旧库尚有内容未迁移, 保留 %s", J2ME_ROM_ROOT_LEGACY);
    }
}

esp_err_t j2me_lib_ensure(void)
{
    j2me_mkdir_p(J2ME_ROM_ROOT);
    struct stat st;
    if (stat(J2ME_ROM_ROOT, &st) != 0 || !S_ISDIR(st.st_mode)) {
        ESP_LOGW(TAG, "库目录不可用: %s (卡未挂载?)", J2ME_ROM_ROOT);
        return ESP_ERR_NOT_FOUND;
    }
    j2me_merge_legacy_root();
    return ESP_OK;
}

esp_err_t j2me_emu_background_init(st7305_handle_t *lcd) { (void)lcd; return ESP_OK; }
void j2me_emu_background_unload(void) { }

esp_err_t j2me_emu_start(const char *jar_path, st7305_handle_t *lcd, const j2me_cfg_t *cfg)
{
    if (!jar_path || !lcd || s_host.running) return ESP_ERR_INVALID_STATE;
    memset(&s_host, 0, sizeof(s_host));
    s_host.lcd = lcd;
    s_host.cfg = cfg ? *cfg : (j2me_cfg_t){ .rot = J2ME_ROT_90, .vk = 1, .numpad = 1, .scale = 0 };
    /* ★ 2026-11-30: PCM 环形缓冲在**进入 Java 引擎时**就拿下 (256KB PSRAM),
     *   必须早于下面的 Java 堆 (4MB) 分配 —— 等堆吃完再申请, 连续大块很可能失败,
     *   而失败是静默的 (feed_pcm 永远返回 0 ⇒ 完全没声音)。
     *   放这里而不是开机: 不进 Java 就不占这 256KB。 */
    audio_player_pcm_reserve();
    s_host.evq = xQueueCreate(J2ME_EVQ_DEPTH, sizeof(nj_event));
    if (!s_host.evq) return ESP_ERR_NO_MEM;
    s_host.rgb_fb = (uint16_t *)heap_caps_malloc(J2ME_FB_W * J2ME_FB_H * 2,
                                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_host.rgb_fb) s_host.rgb_fb = (uint16_t *)heap_caps_malloc(
        J2ME_FB_W * J2ME_FB_H * 2, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!s_host.rgb_fb) { vQueueDelete(s_host.evq); s_host.evq = NULL; return ESP_ERR_NO_MEM; }
    memset(s_host.rgb_fb, 0xFF, J2ME_FB_W * J2ME_FB_H * 2);

    /* Ensure RMS + library directories exist. */
    mkdir("/sdcard", 0755);
    mkdir("/sdcard/data", 0755);
    mkdir("/sdcard/data/saves", 0755);
    mkdir(J2ME_SAVE_ROOT, 0755);
    (void)j2me_lib_ensure();      /* 库目录 (含旧 roms/j2me 并入) */

    /* Per-game RMS directory: J2ME_SAVE_ROOT/<basename without .jar>. */
    {
        const char *base = strrchr(jar_path, '/');
        base = base ? base + 1 : jar_path;
        char game[96];
        size_t n = 0;
        while (*base && *base != '.' && n < sizeof(game) - 1) game[n++] = *base++;
        game[n] = '\0';
        if (n == 0) { strcpy(game, "game"); }
        snprintf(s_host.rms_dir, sizeof(s_host.rms_dir), "%s/%s", J2ME_SAVE_ROOT, game);
        mkdir(s_host.rms_dir, 0755);
    }

    snprintf(s_jar_path, sizeof(s_jar_path), "%s", jar_path);
    memset(&s_opts, 0, sizeof(s_opts));
    s_opts.jar_path = s_jar_path;
    s_opts.heap_bytes = 4u * 1024u * 1024u;
    /* ★ 2026-11-30: 中文用 LinTOS 现有 16px 点阵字库 (font_zh16) 当 J2ME 的
     *   fallback 字形源 —— 固件里 NJ_ENABLE_FONT_CJK=0 (3.7MB 装不下), 汉化游戏
     *   的所有中文因此是空白。这里通过运行时的正规扩展点安装, 不增加字库体积。 */
    s_opts.fallback_fonts = j2me_font_cjk_slots();
    s_opts.fallback_count = 6;

    s_prev_jp = 0xFF; s_prev_np = -1; s_ptr_down = false;
    s_vm_rc = 0;
    s_host.running = true;
    s_host.vm_task = xTaskCreateStaticPinnedToCore(vm_task, "j2me_vm",
        J2ME_VM_STACK / sizeof(StackType_t), NULL, 4, s_vm_stack, &s_vm_tcb, 1);
    if (!s_host.vm_task) {
        s_host.running = false;
        heap_caps_free(s_host.rgb_fb); s_host.rgb_fb = NULL;
        vQueueDelete(s_host.evq); s_host.evq = NULL;
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "VM started: %s (heap=%u)", s_jar_path, (unsigned)s_opts.heap_bytes);
    return ESP_OK;
}

/* UI tick: pump host input into the VM's event queue.  The liveness guard
 * lives here rather than in the page, so a page that keeps ticking while the
 * VM is starting up or has already been reaped never touches a freed queue. */
void j2me_emu_poll(void)
{
    if (!s_host.running || !s_host.evq || s_host.paused) return;
    j2me_host_poll(&s_host);
}

void j2me_emu_request_quit(void)
{    if (!s_host.running || !s_host.evq) return;
    nj_event ev; memset(&ev, 0, sizeof(ev));
    ev.type = (nj_u1)NJ_EV_QUIT;
    xQueueSend(s_host.evq, &ev, 0);
    s_host.quit_req = true;
}

void j2me_emu_wait(void)
{
    if (!s_host.evq) return;
    while (s_host.running) vTaskDelay(pdMS_TO_TICKS(20));
    vTaskDelay(pdMS_TO_TICKS(20));   /* let the VM task finish vTaskDelete */
    s_host.vm_task = NULL;
    vQueueDelete(s_host.evq); s_host.evq = NULL;
    if (s_host.rgb_fb) { heap_caps_free(s_host.rgb_fb); s_host.rgb_fb = NULL; }
    ESP_LOGI(TAG, "VM ended, rc=%d, freed framebuffer+queue", s_vm_rc);
}

bool j2me_emu_is_running(void) { return s_host.running; }

void j2me_emu_apply_cfg(const j2me_cfg_t *cfg)
{
    if (!cfg) return;
    s_host.cfg = *cfg;
}

void j2me_set_paused(bool paused)
{
    s_host.paused = paused;
    if (!paused && s_host.lcd) st7305_partial_invalidate_pub();
}

/* ---------------- library helpers ---------------- */
bool j2me_is_jar(const char *name)
{
    if (!name) return false;
    size_t n = strlen(name);
    return n > 4 && strcasecmp(name + n - 4, ".jar") == 0;
}

esp_err_t j2me_import_jar(const char *src_path)
{
    if (!src_path) return ESP_ERR_INVALID_ARG;
    FILE *in = fopen(src_path, "rb");
    if (!in) return ESP_ERR_NOT_FOUND;
    const char *base = strrchr(src_path, '/');
    base = base ? base + 1 : src_path;
    if (!j2me_is_jar(base)) { fclose(in); return ESP_ERR_INVALID_ARG; }
    char dst[320];
    int dn = snprintf(dst, sizeof(dst), "%s/%s", J2ME_ROM_ROOT, base);
    if (dn < 0 || dn >= (int)sizeof(dst)) { fclose(in); return ESP_ERR_INVALID_ARG; }
    FILE *out = fopen(dst, "wb");
    if (!out) { fclose(in); return ESP_ERR_NOT_FOUND; }
    char buf[8192];
    size_t got;
    while ((got = fread(buf, 1, sizeof(buf), in)) > 0) fwrite(buf, 1, got, out);
    fclose(in); fclose(out);
    return ESP_OK;
}

esp_err_t j2me_delete_jar(const char *path)
{
    if (!path || strncmp(path, J2ME_ROM_ROOT, strlen(J2ME_ROM_ROOT)) != 0)
        return ESP_ERR_INVALID_ARG;
    if (!j2me_is_jar(path)) return ESP_ERR_INVALID_ARG;
    return remove(path) == 0 ? ESP_OK : ESP_ERR_NOT_FOUND;
}
