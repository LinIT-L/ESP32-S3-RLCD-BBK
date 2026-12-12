/* V1.0.68: 游戏内屏幕虚拟按键 (触摸 -> joypad)
 * 布局仿 WiFi 网页手柄: 左侧十字方向键 + 右侧 A/B 斜排 + 底部 Select/Start.
 * 1bit 反射式 LCD 无真正透明, 用白色填充 + 黑色描边表示按键, 按下整键反色.
 *
 * 本模块不直接读触摸芯片 (触摸由 input.c 单点轮询, 避免 GT911 状态寄存器被
 * 两次读取互相偷走事件), 只消费输入层缓存的屏幕坐标 virtual_keys_poll().
 */
#include "virtual_keys.h"

#include <string.h>

/* joypad 位定义 (低电平有效) */
#define VK_BIT_A      0
#define VK_BIT_B      1
#define VK_BIT_SELECT 2
#define VK_BIT_START  3
#define VK_BIT_RIGHT  4
#define VK_BIT_LEFT   5
#define VK_BIT_UP     6
#define VK_BIT_DOWN   7

/* 摇杆 (中间圆圈): 按住中心圆圈后按偏移方向判定 上下左右 */
#define VK_STICK_CX      67
#define VK_STICK_CY      231
#define VK_STICK_R       20    /* 中心圆圈半径 */
#define VK_STICK_THRESH  8     /* 判定方向的最小偏移 */

static bool s_enabled = false;
static bool s_force_hidden = false;   /* 壁纸模式: 强制不显示虚拟按键 (设想显示由各引擎内部 re-enable) */
static volatile uint8_t s_joypad = 0xFF;   /* 跨任务 (模拟任务 poll, 刷新任务 draw) */
static bool s_stick_active = false;        /* 摇杆激活后拖出圆圈仍持续, 直到松手 */
static vk_layout_t s_layout = VK_LAYOUT_STANDARD;

/* ★ 2026-11-30: 手柄随画面旋转。所有按键几何都定义在"基础横屏坐标"(400x300),
 *   命中/绘制统一经过 vk_map() 变换到物理坐标, 保证"画在哪就点哪"。
 *   rot: 0/1/2/3 = 0/90/180/270°CW; 90/270 时缩放 0.75 适配 300 高的屏。 */
static int s_rot = 0;
#define VK_BASE_W 400
#define VK_BASE_H 300
#define VK_CX     (VK_BASE_W / 2)
#define VK_CY     (VK_BASE_H / 2)

static bool vk_rot_swapped(void) { return (s_rot & 1) != 0; }
static int  vk_rot_scale_x100(void) { return vk_rot_swapped() ? 75 : 100; }

/* 基础坐标 -> 物理坐标 (正向) */
static void vk_map(int x, int y, int *ox, int *oy)
{
    int dx = x - VK_CX, dy = y - VK_CY;
    switch (s_rot & 3) {
    case 0: *ox = VK_CX + dx;      *oy = VK_CY + dy;      break;
    case 1: *ox = VK_CX - dy;      *oy = VK_CY + dx;      break;
    case 2: *ox = VK_CX - dx;      *oy = VK_CY - dy;      break;
    default:*ox = VK_CX + dy;      *oy = VK_CY - dx;      break;
    }
    if (vk_rot_swapped()) {   /* 90/270: 缩放 0.75, 绕中心 */
        *ox = VK_CX + (*ox - VK_CX) * 3 / 4;
        *oy = VK_CY + (*oy - VK_CY) * 3 / 4;
    }
}

/* 物理坐标 -> 基础坐标 (逆变换, 命中检测用) */
static void vk_unmap(int x, int y, int *ox, int *oy)
{
    if (vk_rot_swapped()) {   /* 先逆缩放 */
        x = VK_CX + (x - VK_CX) * 4 / 3;
        y = VK_CY + (y - VK_CY) * 4 / 3;
    }
    int dx = x - VK_CX, dy = y - VK_CY;
    switch (s_rot & 3) {
    case 0: *ox = VK_CX + dx; *oy = VK_CY + dy; break;
    case 1: *ox = VK_CX + dy; *oy = VK_CY - dx; break;
    case 2: *ox = VK_CX - dx; *oy = VK_CY - dy; break;
    default:*ox = VK_CX - dy; *oy = VK_CY + dx; break;
    }
}

void virtual_keys_set_rotation(int rot)
{
    s_rot = rot & 3;
    s_stick_active = false;   /* 布局变了, 旧摇杆锚点作废 */
    s_joypad = 0xFF;
}

void virtual_keys_map_point(int bx, int by, int *ox, int *oy)   { vk_map(bx, by, ox, oy); }
void virtual_keys_unmap_point(int ox, int oy, int *bx, int *by) { vk_unmap(ox, oy, bx, by); }
/* 引擎定制 (步步高等): 隐藏 Select/Start 两个虚拟键 (不命中也不绘制) */
static bool s_hide_selsta = false;
/* 底部两颗药丸键的显示文字 (NULL 默认 "SEL"/"STA"; 步步高改成 "PgUp"/"PgDn") */
static const char *s_lbl_sel = "SEL";
static const char *s_lbl_sta = "STA";

void virtual_keys_set_hide_selsta(bool h) { s_hide_selsta = h; }

void virtual_keys_set_pill_labels(const char *sel, const char *sta)
{
    s_lbl_sel = sel ? sel : "SEL";
    s_lbl_sta = sta ? sta : "STA";
}

/* 按键几何: 命中框 (x0,y0)-(x1,y1), 圆心/文字由绘制函数按常量计算 */
typedef struct {
    int     x0, y0, x1, y1;
    uint8_t bit;
} vk_hit_t;

/* === 暴龙机布局: 左1个圆 + 右2个圆, 大按键, 不需要方向键/摇杆 ===
 * 右侧 B/C 复用标准手柄 A/B 斜排位置 (B右上, C左下), 左侧 A 对称放置于屏幕中线左侧.
 * A (确认): 左中, 中心 (64, 230), r=30 (对称于右侧两键中点 x=336)
 * B (取消): 右上, 中心 (360, 206), r=30 (同标准 A 键位置)
 * C (执行=Start): 右下, 中心 (312, 254), r=30 (同标准 B 键位置) */
#define VPET_A_CX  64
#define VPET_A_CY  230
#define VPET_B_CX  360
#define VPET_B_CY  206
#define VPET_C_CX  312
#define VPET_C_CY  254
#define VPET_KEY_R 30

static const vk_hit_t s_vpet_hits[] = {
    { VPET_A_CX - VPET_KEY_R, VPET_A_CY - VPET_KEY_R, VPET_A_CX + VPET_KEY_R, VPET_A_CY + VPET_KEY_R, VK_BIT_A     },
    { VPET_B_CX - VPET_KEY_R, VPET_B_CY - VPET_KEY_R, VPET_B_CX + VPET_KEY_R, VPET_B_CY + VPET_KEY_R, VK_BIT_B     },
    { VPET_C_CX - VPET_KEY_R, VPET_C_CY - VPET_KEY_R, VPET_C_CX + VPET_KEY_R, VPET_C_CY + VPET_KEY_R, VK_BIT_START },
};
#define VPET_HIT_COUNT (int)(sizeof(s_vpet_hits) / sizeof(s_vpet_hits[0]))

/* 方向键 (半径 20, 左移5 上移5) + A/B (半径 24, 下移10) + Select/Start 药丸 (贴屏幕下缘) */
static const vk_hit_t s_hits[] = {
    {  47, 167,  87, 207, VK_BIT_UP    },   /* 上 (中心 67,187) */
    {   3, 211,  43, 251, VK_BIT_LEFT  },   /* 左 (中心 23,231) */
    {  91, 211, 131, 251, VK_BIT_RIGHT },   /* 右 (中心 111,231) */
    {  47, 255,  87, 294, VK_BIT_DOWN  },   /* 下 (中心 67,275) */
    { 336, 182, 384, 230, VK_BIT_A     },   /* A (中心 360,206) */
    { 288, 230, 336, 278, VK_BIT_B     },   /* B (中心 312,254) */
    { 140, 278, 196, 298, VK_BIT_SELECT},   /* SELECT 贴下缘 */
    { 204, 278, 260, 298, VK_BIT_START },   /* START 贴下缘 */
};
#define VK_HIT_COUNT (int)(sizeof(s_hits) / sizeof(s_hits[0]))

void virtual_keys_set_enabled(bool en)
{
    s_enabled = en;
    if (!en) {
        s_joypad = 0xFF;
        s_stick_active = false;
    }
}

/* 壁纸/展示模式: 强制隐藏虚拟按键. 即使引擎在内部再次 virtual_keys_set_enabled(true),
 * 只要 force_hidden 为真, 实际仍不显示 (有效显示 = en && !force_hidden). */
void virtual_keys_set_force_hidden(bool fh)
{
    s_force_hidden = fh;
    if (fh) {
        s_enabled = false;
        s_joypad = 0xFF;
        s_stick_active = false;
    }
}

bool virtual_keys_is_enabled(void)
{
    return s_enabled && !s_force_hidden;
}

void virtual_keys_set_layout(vk_layout_t layout)
{
    s_layout = layout;
}

/* 单点 hit-test: 返回该点按下的按键掩码 (低电平, 返回掩码各 bit 0=按下).
 * only_keys=true 时不命中方向/摇杆区, 用于第二根手指"只控按键(A/B/SEL/STA)". */
static uint8_t vk_hit_point(int phys_x, int phys_y, bool only_keys) {
    int x, y;
    vk_unmap(phys_x, phys_y, &x, &y);   /* 物理触点 -> 基础坐标, 下面命中框不用改 */
    uint8_t j = 0xFF;
    /* 暴龙机布局: 只有3个圆形按键, 无方向键/摇杆 */
    if (s_layout == VK_LAYOUT_VPET) {
        for (int i = 0; i < VPET_HIT_COUNT; i++) {
            const vk_hit_t *h = &s_vpet_hits[i];
            if (x >= h->x0 && x <= h->x1 && y >= h->y0 && y <= h->y1)
                j &= (uint8_t)~(1u << h->bit);
        }
        return j;
    }
    if (!only_keys) {
        /* 摇杆: 中心圆圈内按下即激活, 激活后拖出圆圈范围仍持续判定方向, 直到松手 */
        int dx = x - VK_STICK_CX;
        int dy = y - VK_STICK_CY;
        if (s_stick_active ||
            (dx * dx + dy * dy <= VK_STICK_R * VK_STICK_R)) {
            s_stick_active = true;
            int adx = dx < 0 ? -dx : dx;
            int ady = dy < 0 ? -dy : dy;
            if (adx >= VK_STICK_THRESH || ady >= VK_STICK_THRESH) {
                if (adx > ady) {
                    if (dx < 0) j &= (uint8_t)~(1u << VK_BIT_LEFT);
                    else        j &= (uint8_t)~(1u << VK_BIT_RIGHT);
                } else {
                    if (dy < 0) j &= (uint8_t)~(1u << VK_BIT_UP);
                    else        j &= (uint8_t)~(1u << VK_BIT_DOWN);
                }
            }
        }
    }
    for (int i = 0; i < VK_HIT_COUNT; i++) {
        const vk_hit_t *h = &s_hits[i];
        /* 引擎定制: 隐藏 Select/Start 时跳过其命中 (如步步高无 SEL/STA) */
        if (s_hide_selsta &&
            (h->bit == VK_BIT_SELECT || h->bit == VK_BIT_START)) {
            continue;
        }
        bool is_dir = (h->bit == VK_BIT_UP || h->bit == VK_BIT_DOWN ||
                       h->bit == VK_BIT_LEFT || h->bit == VK_BIT_RIGHT);
        if (only_keys && is_dir) continue;          /* 第二指不命中方向键 */
        if (s_stick_active && is_dir) continue;     /* 摇杆激活时跳过方向键, 避免与摇杆重复 */
        if (x >= h->x0 && x <= h->x1 && y >= h->y0 && y <= h->y1)
            j &= (uint8_t)~(1u << h->bit);
    }
    return j;
}

uint8_t virtual_keys_poll(int touch_x, int touch_y, bool touch_down)
{
    return virtual_keys_poll_multi(touch_x, touch_y, touch_down, 0, 0, false);
}

/* V1.0.xx: 多点触控 — 左指控方向/摇杆 (第一点), 右指控 A/B/SEL/STA (第二点).
 * 两指可同时按下 (如格斗游戏拇指按方向同时另一指按 A/B). */
uint8_t virtual_keys_poll_multi(int x0, int y0, bool d0, int x1, int y1, bool d1)
{
    if (!s_enabled) {
        s_joypad = 0xFF;
        s_stick_active = false;
        return s_joypad;
    }
    uint8_t j = 0xFF;
    if (d0) {
        j &= vk_hit_point(x0, y0, false);   /* 第一指: 方向/摇杆 (也可按任意键) */
    } else {
        s_stick_active = false;             /* 第一指松开 → 摇杆复位 */
    }
    if (d1) {
        j &= vk_hit_point(x1, y1, true);    /* 第二指: 只控按键区 (不命中方向/摇杆) */
    }
    s_joypad = j;
    return j;
}

uint8_t virtual_keys_get_joypad(void)
{
    return s_joypad;
}

/* ==================== 绘制 ==================== */

static void vk_fill_circle(st7305_handle_t *l, int cx, int cy, int r,
                           st7305_color_t c)
{
    int px, py; vk_map(cx, cy, &px, &py);
    int pr = (r * vk_rot_scale_x100() + 50) / 100;
    for (int y = -pr; y <= pr; y++)
        for (int x = -pr; x <= pr; x++)
            if (x * x + y * y <= pr * pr)
                st7305_draw_pixel(l, px + x, py + y, c);
}

/* 1 像素宽圆线 (Bresenham 中点圆) */
static void vk_draw_circle_outline(st7305_handle_t *l, int cx, int cy, int r,
                                   st7305_color_t c)
{
    int px, py; vk_map(cx, cy, &px, &py);
    int pr = (r * vk_rot_scale_x100() + 50) / 100;
    int x = 0, y = pr, d = 3 - 2 * pr;
    while (y >= x) {
        st7305_draw_pixel(l, px + x, py + y, c);
        st7305_draw_pixel(l, px + y, py + x, c);
        st7305_draw_pixel(l, px - x, py + y, c);
        st7305_draw_pixel(l, px - y, py + x, c);
        st7305_draw_pixel(l, px + x, py - y, c);
        st7305_draw_pixel(l, px + y, py - x, c);
        st7305_draw_pixel(l, px - x, py - y, c);
        st7305_draw_pixel(l, px - y, py - x, c);
        x++;
        if (d < 0) d += 4 * x + 6;
        else { d += 4 * (x - y) + 10; y--; }
    }
}

/* 带 1px 白描边的黑色圆线: 先在外圈画白 (r+1), 再画黑色实体圆线.
 * 用于叠在黑色游戏画面上仍能看清按键轮廓. */
static void vk_draw_circle_outline_white(st7305_handle_t *l, int cx, int cy, int r)
{
    if (r + 2 <= 400) vk_draw_circle_outline(l, cx, cy, r + 1, ST7305_COLOR_WHITE);
    vk_draw_circle_outline(l, cx, cy, r, ST7305_COLOR_BLACK);
}

/* 带 1px 白描边的黑色实心圆: 先画白圈 (r+1), 再画黑色实心. */
static void vk_fill_circle_white(st7305_handle_t *l, int cx, int cy, int r)
{
    vk_fill_circle(l, cx, cy, r + 1, ST7305_COLOR_WHITE);
    vk_fill_circle(l, cx, cy, r, ST7305_COLOR_BLACK);
}

/* 点 (px,py) 是否在三角形 (x0,y0)(x1,y1)(x2,y2) 内 */
static bool vk_pt_in_tri(int px, int py,
                         int x0, int y0, int x1, int y1, int x2, int y2)
{
    int d1 = (px - x2) * (y0 - y2) - (x0 - x2) * (py - y2);
    int d2 = (px - x0) * (y1 - y0) - (x1 - x0) * (py - y0);
    int d3 = (px - x1) * (y2 - y1) - (x2 - x1) * (py - y1);
    bool neg = (d1 < 0) || (d2 < 0) || (d3 < 0);
    bool pos = (d1 > 0) || (d2 > 0) || (d3 > 0);
    return !(neg && pos);
}

/* 方向随布局一起转: 基础方向 -> 物理方向 (顺时针 90°: 上→右→下→左→上) */
static int vk_rot_dir(int dir)
{
    static const int m[4][4] = {
        { 0, 1, 2, 3 },   /* 0°: 上 下 左 右 不变 */
        { 3, 2, 0, 1 },   /* 90°CW: 上→右, 下→左, 左→上, 右→下 */
        { 1, 0, 3, 2 },   /* 180°: 上下互换, 左右互换 */
        { 2, 3, 1, 0 },   /* 270°CW: 上→左, 下→右, 左→下, 右→上 */
    };
    if (dir < 0 || dir > 3) dir = 0;
    return m[s_rot & 3][dir];
}

/* 方向箭头三角形: dir 0=上 1=下 2=左 3=右, half=半宽 */
static void vk_draw_arrow(st7305_handle_t *l, int cx, int cy, int half, int dir,
                          st7305_color_t c)
{
    dir = vk_rot_dir(dir);
    int px, py; vk_map(cx, cy, &px, &py);
    cx = px; cy = py;
    half = (half * vk_rot_scale_x100() + 50) / 100;
    int x0 = cx, y0 = cy, x1 = cx, y1 = cy, x2 = cx, y2 = cy;
    switch (dir) {
    case 0: x0 = cx - half; y0 = cy + half; x1 = cx + half; y1 = cy + half; x2 = cx; y2 = cy - half; break;
    case 1: x0 = cx - half; y0 = cy - half; x1 = cx + half; y1 = cy - half; x2 = cx; y2 = cy + half; break;
    case 2: x0 = cx + half; y0 = cy - half; x1 = cx + half; y1 = cy + half; x2 = cx - half; y2 = cy; break;
    default: x0 = cx - half; y0 = cy - half; x1 = cx - half; y1 = cy + half; x2 = cx + half; y2 = cy; break;
    }
    int minx = cx - half, maxx = cx + half, miny = cy - half, maxy = cy + half;
    for (int y = miny; y <= maxy; y++)
        for (int x = minx; x <= maxx; x++)
            if (vk_pt_in_tri(x, y, x0, y0, x1, y1, x2, y2))
                st7305_draw_pixel(l, x, y, c);
}

/* 带 1px 白描边的方向箭头: 先画外扩 1px 的白色三角, 再画黑色三角实体. */
static void vk_draw_arrow_white(st7305_handle_t *l, int cx, int cy, int half, int dir)
{
    vk_draw_arrow(l, cx, cy, half + 1, dir, ST7305_COLOR_WHITE);
    vk_draw_arrow(l, cx, cy, half, dir, ST7305_COLOR_BLACK);
}

/* 文字锚点变换: 字形本身不旋转(保持可读), 只把基础坐标的位置转到物理坐标 */
static void vk_map_text(st7305_handle_t *l, int bx, int by, const char *s, bool outlined)
{
    int px, py; vk_map(bx, by, &px, &py);
    if (outlined) st7305_draw_text_outlined(l, px, py, s);
    else          st7305_draw_text(l, px, py, s);
}

/* 药丸键文字: 8x8 字形放大 2 倍, 单字步进 12px, 字面 10px 宽 → 按实际字宽居中.
 * (原来写死 x=150/217 只够 3 个字符, 步步高的 "PgUp" 会顶到按键右边界) */
static void vk_draw_pill_label(st7305_handle_t *l, const char *s, int cx)
{
    if (!s || !s[0]) return;
    int n = (int)strlen(s);
    int w = (n - 1) * 12 + 10;
    /* 旋转时药丸文字也整体转位; 字形保持水平可读 */
    int px, py; vk_map(cx - w / 2, 281, &px, &py);
    st7305_draw_text_outlined(l, px, py, s);
}

void virtual_keys_draw(st7305_handle_t *lcd)
{
    if (!virtual_keys_is_enabled() || !lcd || !lcd->fb) return;
    uint8_t j = s_joypad;

    /* === 暴龙机布局: 3个大圆按键, 无方向键/摇杆 === */
    if (s_layout == VK_LAYOUT_VPET) {
        bool a_p = !(j & (1u << VK_BIT_A));
        bool b_p = !(j & (1u << VK_BIT_B));
        bool c_p = !(j & (1u << VK_BIT_START));

        /* 透明版本: 不再整块填白底, 保留下方游戏画面/黑图形+白描边 */
        /* A: 左侧大圆 (未按=白描边黑圆(透明), 按下=反色填充) */
        if (a_p) {
            vk_fill_circle_white(lcd, VPET_A_CX, VPET_A_CY, VPET_KEY_R);
            vk_map_text(lcd, VPET_A_CX - 4, VPET_A_CY - 5, "A", false);
        } else {
            vk_draw_circle_outline_white(lcd, VPET_A_CX, VPET_A_CY, VPET_KEY_R);
            vk_map_text(lcd, VPET_A_CX - 4, VPET_A_CY - 5, "A", true);
        }

        /* B: 右上 */
        if (b_p) {
            vk_fill_circle_white(lcd, VPET_B_CX, VPET_B_CY, VPET_KEY_R);
            vk_map_text(lcd, VPET_B_CX - 4, VPET_B_CY - 5, "B", false);
        } else {
            vk_draw_circle_outline_white(lcd, VPET_B_CX, VPET_B_CY, VPET_KEY_R);
            vk_map_text(lcd, VPET_B_CX - 4, VPET_B_CY - 5, "B", true);
        }

        /* C: 右下 (=Start/执行) */
        if (c_p) {
            vk_fill_circle_white(lcd, VPET_C_CX, VPET_C_CY, VPET_KEY_R);
            vk_map_text(lcd, VPET_C_CX - 4, VPET_C_CY - 5, "C", false);
        } else {
            vk_draw_circle_outline_white(lcd, VPET_C_CX, VPET_C_CY, VPET_KEY_R);
            vk_map_text(lcd, VPET_C_CX - 4, VPET_C_CY - 5, "C", true);
        }
        return;
    }

    /* === 标准布局 === */
    bool up_p    = !(j & (1u << VK_BIT_UP));
    bool down_p  = !(j & (1u << VK_BIT_DOWN));
    bool left_p  = !(j & (1u << VK_BIT_LEFT));
    bool right_p = !(j & (1u << VK_BIT_RIGHT));
    bool a_p     = !(j & (1u << VK_BIT_A));
    bool b_p     = !(j & (1u << VK_BIT_B));

    /* 透明版本: 不再整块填白底清除残留, 按键保持透明, 仅绘制白描边+黑图形 */

    /* 方向键: 不画圆框, 只画箭头; 按下时用实心圆作反白背景.
     * 黑色笔画(箭头/实心圆背景)均加 1px 白描边, 避免黑色游戏画面吞没按键. */
    if (up_p)    vk_fill_circle_white(lcd, 67, 187, 18);
    if (left_p)  vk_fill_circle_white(lcd, 23, 231, 18);
    if (right_p) vk_fill_circle_white(lcd, 111, 231, 18);
    if (down_p)  vk_fill_circle_white(lcd, 67, 275, 18);
    if (up_p)    vk_draw_arrow(lcd, 67, 187, 8, 0, ST7305_COLOR_WHITE);
    else         vk_draw_arrow_white(lcd, 67, 187, 8, 0);
    if (left_p)  vk_draw_arrow(lcd, 23, 231, 8, 2, ST7305_COLOR_WHITE);
    else         vk_draw_arrow_white(lcd, 23, 231, 8, 2);
    if (right_p) vk_draw_arrow(lcd, 111, 231, 8, 3, ST7305_COLOR_WHITE);
    else         vk_draw_arrow_white(lcd, 111, 231, 8, 3);
    if (down_p)  vk_draw_arrow(lcd, 67, 275, 8, 1, ST7305_COLOR_WHITE);
    else         vk_draw_arrow_white(lcd, 67, 275, 8, 1);

    /* 摇杆: 中心带白描边的圆线 + 旋钮 */
    vk_draw_circle_outline_white(lcd, VK_STICK_CX, VK_STICK_CY, VK_STICK_R);
    {
        int kx = VK_STICK_CX, ky = VK_STICK_CY;
        if (up_p)    ky -= 8;
        if (down_p)  ky += 8;
        if (left_p)  kx -= 8;
        if (right_p) kx += 8;
        vk_fill_circle_white(lcd, kx, ky, 6);
    }

    /* A/B: 带白描边的圆线 + 字母 (按下整圆填充) */
    vk_draw_circle_outline_white(lcd, 360, 206, 24);
    vk_draw_circle_outline_white(lcd, 312, 254, 24);
    if (a_p) vk_fill_circle_white(lcd, 360, 206, 24);
    if (b_p) vk_fill_circle_white(lcd, 312, 254, 24);
    if (!a_p) vk_map_text(lcd, 354, 199, "A", true);
    else      vk_map_text(lcd, 354, 199, "A", false);
    if (!b_p) vk_map_text(lcd, 306, 247, "B", true);
    else      vk_map_text(lcd, 306, 247, "B", false);

    /* Select/Start: 只画文字, 不画方框 (带白描边); 引擎定制隐藏时跳过.
     * 文字可换 (步步高 = 上翻/下翻), 所以按字宽居中而不是写死坐标. */
    if (!s_hide_selsta) {
        vk_draw_pill_label(lcd, s_lbl_sel, 168);
        vk_draw_pill_label(lcd, s_lbl_sta, 232);
    }
}
