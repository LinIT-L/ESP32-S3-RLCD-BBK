/**
 * page_book.c — 电子书 页面模块.
 *
 * 书架双栏 (左分类 / 右书籍) 使用统一模板 os_pane + 阅读器模式 (book_reader 组件, 运行时全屏).
 * 私有 state 一律 static 留在本文件, 不放进 ui_ctx.
 */
#include "os.h"
#include "os_pane.h"
#include "ui_common.h"
#include "ui_scroll.h"   /* ★ 2026-10-24 统一跟手滚动 */
#include "book_reader.h"
#include "font_book.h"
#include "book_font_sel.h"   /* 字体选择模块: 扫描/字号表/同步应用/后台加载 */
#include "book_settings.h"   /* 阅读优化设置: 状态/NVS/右栏渲染/滚轮 (2026-12-13 抽出) */
#include "sd_scan.h"
#include "input.h"
#include "favorites.h"

#include "nv.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include <dirent.h>
#include <string.h>
#include <stdio.h>

#define TAG "PBOOK"

#define BOOK_ROOT "/sdcard/books"
#define BNS "os_book"

/* 书籍文件过滤: txt/epub/fb2 (损坏/0字节也列出, 打开时再提示损坏) */
static bool is_txt(const char *name) {
    size_t len = strlen(name);
    if (len < 5) return false;
    const char *e = name + len - 4;
    return (strcasecmp(e, ".txt") == 0) || (strcasecmp(e, ".epub") == 0) ||
           (strcasecmp(e, ".fb2") == 0);
}

/* ★ LINTOS 2026-10-25: 列表 pane(约 59KB) 原来静态常驻 PSRAM, 改为进页面才分配/退出即还 */
static os_pane_t *s_bp__p;
static os_pane_t *s_bp__get(void) { if (!s_bp__p) s_bp__p = os_pane_heap_new(); return s_bp__p; }
static inline void s_bp__free(void) { os_pane_heap_delete(&s_bp__p); }
#define s_bp (*s_bp__get())

/* 阅读器模式 (运行时全屏) */
static bool s_reader_open = false;

/* ==== 阅读优化设置 ====
 * 2026-12-13: 设置状态/NVS/应用/右栏渲染/滚轮弹窗/字体进度窗整块搬到 book_settings.c。
 * 本文件只把 s_bp.settings_render / on_settings_select 接到模块，并用 book_settings()->rot
 * 驱动书架旋转。 */
/* ==== 书架旋转 (自包含渲染, 触摸走全局 input 旋转) ====
 * 渲染: 竖屏(左2/右3) → st7305 pt 逻辑缓冲 300×400; 180°(下1) → st7305 flip;
 *       上(0) 原样.
 * 触摸: **统一由 input_set_screen_rotation(rot) 换算** (与阅读器同一套
 *       rotate_screen_coord), 页面/弹窗/手势层共享同一个逻辑坐标系。
 * ★ 2026-11-22 为什么不再用 ctx->map_touch:
 *   map_touch 只在 os_handle_touch() 分发那一刻生效, 而**底部上滑返回手势是在
 *   input.c 的触摸状态机里就已经判定完的**, 根本拿不到这次映射。于是竖屏时:
 *   手指"视觉向上滑"= 物理横向移动 → 手势层 up = gb_sy - sy ≈ 0 → 永远不返回。
 *   改走 input 旋转后, 手势层与页面/弹窗看到的都是同一套逻辑坐标, 上滑自动正确。
 *   ⚠ 代价/约束: 本页 touch / drag / poll 收到的坐标**已经是逻辑坐标**,
 *     一律直接使用, 不能再调任何映射函数 (会二次旋转)。 */
static uint8_t *s_book_pfb  = NULL;   /* 竖屏逻辑缓冲 40×400 */
static uint8_t *s_book_flip = NULL;   /* 180° 翻转缓冲 15000 */

static void book_rotation_off(ui_ctx_t *ctx) {
    if (ctx && ctx->lcd) st7305_set_rotation(ctx->lcd, 0, NULL);
    ui_set_portrait(false);
    if (ctx) ctx->map_touch = NULL;
    /* ⚠ 这里**不碰** input 旋转: 本函数每帧都在"阅读器已接管"的分支里被调用,
     *   若在此设 0 会把阅读器的竖屏触摸掰回横屏 (退出路径由 p_book_exit 显式复位)。 */
}

static void book_rotation_ensure(ui_ctx_t *ctx) {
    int rot = book_settings()->rot & 3;
    bool portrait = (rot == 2 || rot == 3);
    ui_set_rotation_mode(rot);   /* 宽高判据统一由 ui_common 推导, 本页不重复写 */
    if (portrait && !s_book_pfb)
        s_book_pfb = heap_caps_malloc(40 * 400, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (rot == 1 && !s_book_flip)
        s_book_flip = heap_caps_malloc(15000, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ctx && ctx->lcd)
        st7305_set_rotation(ctx->lcd, rot, portrait ? s_book_pfb : s_book_flip);
    s_bp.list_y = OS_CONTENT_Y;   /* 统一: 状态栏下沿 (竖屏/横屏一致) */
    /* ★ 2026-11-22: 触摸坐标换算交 input 层 (rotate_screen_coord 与本页旧
     *   book_touch_map 的 rot1/2/3 三态公式逐字一致 ⇒ 命中与弹窗坐标完全等价),
     *   这样**手势层也拿到同一套逻辑坐标**, 竖屏上滑返回才成立 (详见上文注释)。
     *   这里每帧都刷新一次, 覆盖"设置里改旋转方向"的即时生效路径。 */
    input_set_screen_rotation(rot);
    if (ctx) ctx->map_touch = NULL;
}

/* ==== 书架自包含渲染/触摸/拖动 (不再复用 os_pane 模板的渲染与触摸) ====
 * 保留 os_pane 仅做目录扫描与数据填充 (os_pane_reset/build_right), 
 * 渲染走 st7305 逻辑坐标 (横屏 400×300 / 竖屏 300×400, 与阅读器同源),
 * 触摸与拖动由 input 层按旋转映射为逻辑坐标后直接命中 (与渲染坐标系一致),
 * 底部上滑返回 zone 也随 input_set_screen_rotation 自动跟随显示方向. */
#define SL_ROW_H  32
#define SL_LEFT_W 100
#define SL_GAP    6

/* 左栏总项数 (同 os_pane.total) */
static int book_left_total(void) {
    int n = s_bp.folder_count;
    if (s_bp.settings_label) n++;
    if (s_bp.recent_label) n++;
    if (s_bp.fav_enabled) n++;
    if (!s_bp.hide_all) n++;
    return n;
}

/* 渲染双栏 (逻辑坐标; st7305 旋转在 flush 时按当前 target 完成) */
static void book_shelf_render(ui_ctx_t *ctx) {
    st7305_handle_t *lcd = ctx->lcd;
    if (!lcd) return;
    const int list_y = s_bp.list_y > 0 ? s_bp.list_y : 30;
    const int list_bot = ui_screen_h() - 4;
    const int sw = ui_screen_w();
    int lx0 = 2, lx1 = lx0 + SL_LEFT_W - 4;
    int rx0 = lx1 + SL_GAP + 4;
    const int right_edge = sw - 4;

    /* 左栏: 统一 os_pane 模板 (文字 + 水管分割线 + 选中框), 与游戏/密码机一致 */
    os_pane_draw_left(lcd, &s_bp);

    /* 右栏: 设置模式走自定义渲染 */
    if (s_bp.settings_mode) {
        int off2 = s_bp.item_off; if (off2 < 0) off2 = 0;
        int top2 = off2 / SL_ROW_H, mod2 = off2 % SL_ROW_H;
        if (s_bp.settings_render)
            s_bp.settings_render(ctx, &s_bp, rx0, right_edge, list_y, list_bot, top2, mod2);
        return;
    }
    /* 右栏: 内容, 选中整行反色, 平滑滚动 */
    int view_h = list_bot - list_y;
    int max_vis = view_h / SL_ROW_H;
    if (max_vis < 1) max_vis = 1;
    int off = s_bp.item_off; if (off < 0) off = 0;
    int top_row = off / SL_ROW_H, off_mod = off % SL_ROW_H;
    int n_vis = (s_bp.item_count - top_row) > (max_vis + 1) ? (max_vis + 1) : (s_bp.item_count - top_row);
    for (int i = 0; i < n_vis; i++) {
        int idx = top_row + i;
        bool sel = (s_bp.focus == 1 && idx == s_bp.sel_item);
        int py = list_y + i * SL_ROW_H - off_mod;
        if (sel && py + SL_ROW_H - 2 >= list_y && py < list_bot) {
            int fy = py < list_y ? list_y : py;
            int ty = py + SL_ROW_H - 2; if (ty > list_bot - 1) ty = list_bot - 1;
            fill_rect(lcd, rx0, fy, right_edge, ty, ST7305_COLOR_BLACK);
        }
        if (py + SL_ROW_H < list_y || py >= list_bot) continue;
        int tw = text_width(s_bp.items[idx]);
        int tx = rx0 + ((right_edge - rx0) - tw) / 2;
        if (tx < rx0) tx = rx0;
        draw_text(lcd, tx, py + 4, s_bp.items[idx], sel);
    }
    /* 收藏栏/最近阅读为空提示: 右栏内居中 */
    if (s_bp.fav_mode && s_bp.item_count == 0) {
        const char *tip = s_bp.fav_empty_tip ? s_bp.fav_empty_tip :
            "\xe9\x95\xbf\xe6\x8c\x89\xe7\xa1\xae\xe8\xae\xa4\xe6\xb8\xb8\xe6\x88\x8f\xe5\x8a\xa0\xe5\x85\xa5\xe6\x94\xb6\xe8\x97\x8f";
        int tyy = list_y + view_h / 2 - 12;
        int tw = text_width(tip);
        int tx = rx0 + ((right_edge - rx0) - tw) / 2; if (tx < rx0) tx = rx0;
        draw_text(lcd, tx, tyy, tip, false);
    }
    if (s_bp.recent_mode && s_bp.item_count == 0) {
        const char *tip = "\xe6\x9c\x80\xe8\xbf\x91\xe6\x97\xa0\xe9\x98\x85\xe8\xaf\xbb\xe8\xae\xb0\xe5\xbd\x95";
        int tyy = list_y + view_h / 2 - 12;
        int tw = text_width(tip);
        int tx = rx0 + ((right_edge - rx0) - tw) / 2; if (tx < rx0) tx = rx0;
        draw_text(lcd, tx, tyy, tip, false);
    }
}

/* 触摸命中 (坐标**已由 input 层按阅读旋转方向旋转成逻辑坐标**, 与渲染同系) */
static bool book_shelf_touch(ui_ctx_t *ctx, int x, int y) {
    const int list_y = s_bp.list_y > 0 ? s_bp.list_y : 30;
    if (y < list_y || y >= ui_screen_h() - 4) return false;
    if (x < SL_LEFT_W) {
        int idx = s_bp.folder_scroll + (y - list_y) / SL_ROW_H;
        if (idx < book_left_total()) {
            if (s_bp.sel_folder != idx) {
                s_bp.sel_folder = idx;
                s_bp.focus = 0;
                os_pane_build_right(&s_bp);
            }
            ctx->needs_redraw = true;
            return true;
        }
        return false;
    }
    if (s_bp.settings_mode) {
        int idx = (s_bp.item_off + (y - list_y)) / SL_ROW_H;
        if (idx >= s_bp.settings_count) return false;
        s_bp.sel_item = idx;
        s_bp.focus = 1;
        ctx->needs_redraw = true;
        if (s_bp.on_settings_select) s_bp.on_settings_select(ctx, &s_bp, idx);
        return true;
    }
    int idx = (s_bp.item_off + (y - list_y)) / SL_ROW_H;
    if (idx >= s_bp.item_count) return false;
    s_bp.sel_item = idx;
    s_bp.focus = 1;
    ctx->needs_redraw = true;
    if (s_bp.on_select) s_bp.on_select(ctx, &s_bp, s_bp.item_paths[idx], s_bp.items[idx]);
    return true;
}

/* 每帧: 右栏触摸拖动滚动 —— ★★★ 2026-10-24 统一交给 ui_scroll
 *   (1:1 跟手 + 惯性×0.86 + 越界回弹 + 松手吸附整行)。
 *   原来自己维护 s_last_y/s_start_off 做 1:1，但没有惯性也没有回弹。 */
static void book_shelf_drag(ui_ctx_t *ctx) {
    static ui_scroll_t sc;
    static bool ready = false, started_right = false;
    const int list_y = s_bp.list_y > 0 ? s_bp.list_y : 30;
    int tx, ty;
    bool down = input_get_touch_pos(&tx, &ty);
    /* 2026-11-22: 坐标已是 input 层旋转后的逻辑坐标, 不再页内映射 (见 book_rotation_ensure) */

    const int vh = ui_screen_h() - list_y - 4;
    /* ★ 2026-11-22: 设置模式的行数也要参与滚动 —— 阅读优化加到 9 项后
     *   横屏(可用 266px)放不下 288px, 原来 content 恒按 item_count 算 ⇒ 末项
     *   (旋转方向) 永远滚不到. */
    const int list_n = s_bp.settings_mode ? s_bp.settings_count : s_bp.item_count;
    const int content = list_n * SL_ROW_H;
    if (!ready) { ui_scroll_config(&sc, UI_SCROLL_LIST, 0); ready = true; }
    /* ★ 2026-11-22: 左右栏切换 (目录 ⇄ 阅读优化) 必须把滚动归零.
     *   ui_scroll_init 只夹取不清零 ⇒ 在目录里滚过的偏移会被带进设置页,
     *   top2/off_mod 按它算 ⇒ 阅读优化第一行被顶出上看不见. */
    static bool last_settings = false;
    if (s_bp.settings_mode != last_settings) {
        last_settings = s_bp.settings_mode;
        ui_scroll_to_top(&sc);
        s_bp.item_off = 0;
    }
    /* ★ 2026-11-23: 统一 ui_scroll_update —— 目录/设置项数量变化、视口变化都走它:
     *   内容变了只软更新(保留拖动/惯性/位置), 几何变了才重配。 */
    ui_scroll_update(&sc, SL_ROW_H, vh, content);

    if (down && !sc.pressed) {
        started_right = (tx >= SL_LEFT_W &&
                         ty >= list_y && ty < ui_screen_h() - 4);
        if (started_right) {
            /* 设置模式不做"按下即选中" (否则拖动第一行就被当成点选), 选中交给
             * book_shelf_touch 的点击判定 —— 那里本来就按行高换算 idx. */
            int hidx = (s_bp.item_off + (ty - list_y)) / SL_ROW_H;
            if (!s_bp.settings_mode && hidx >= 0 && hidx < s_bp.item_count) {
                if (s_bp.sel_item != hidx || s_bp.focus != 1) {
                    s_bp.sel_item = hidx;
                    s_bp.focus = 1;
                    if (ctx) ctx->needs_redraw = true;
                }
            }
        } else {
            /* 右栏外按下: 只登记 pressed, 不参与滚动 */
            ui_scroll_touch_xy(&sc, tx, ty, true);
        }
    }
    if (down && started_right) {
        if (ui_scroll_touch_xy(&sc, tx, ty, true) && ctx) ctx->needs_redraw = true;
    } else if (!down) {
        ui_scroll_touch_xy(&sc, 0, 0, false);
        started_right = false;
    }
    if (ui_scroll_poll(&sc) && ctx) ctx->needs_redraw = true;

    /* 写回渲染读的偏移量（外力改过 item_off 时也在这里对齐回来）*/
    int off = ui_scroll_offset(&sc);
    if (off < 0) off = 0;
    int mx = ui_scroll_max(&sc);
    if (off > mx) off = mx;
    if (s_bp.item_off != off) {
        s_bp.item_off = off;
        if (ctx) ctx->needs_redraw = true;
    }
}

/* 右栏确认: 打开书籍 */
static void on_book_select(ui_ctx_t *ctx, os_pane_t *p,
                           const char *path, const char *name) {
    (void)p; (void)name;
    book_settings_apply();
    if (book_reader_open(path)) {
        s_reader_open = true;
        ctx->fullscreen = true;
        ESP_LOGI(TAG, "打开: %s", path);
    } else {
        os_dialog_toast(ctx, "\xe6\x96\x87\xe4\xbb\xb6\xe6\x8d\x9f\xe5\x9d\x8f");   /* 文件损坏 */
    }
}

/* 最近阅读入口: 从 NVS 读最近打开的书 (TF 卡损坏/换卡后仍可回到最近一本) */
static void book_recent_load(void) {
    s_bp.recent_path[0] = 0;
    nvs_handle_t h;
    if (nv_open(BNS, NVS_READONLY, &h) == ESP_OK) {
        size_t sz = sizeof(s_bp.recent_path);
        if (nv_get_str(h, "last_path", s_bp.recent_path, &sz) != ESP_OK)
            s_bp.recent_path[0] = 0;
        nv_close(h);
    }
}

/* os_pane 的 settings 回调带 pane 参数，模块接口不带（它不需要 pane） */
static void book_settings_select_cb(ui_ctx_t *ctx, os_pane_t *p, int item) {
    (void)p;
    book_settings_select(ctx, item);
}

static void p_book_enter(ui_ctx_t *ctx) {
    int64_t t_enter0 = esp_timer_get_time();   /* 2026-10-31: 「进入书库耗时」实测打点 */
    book_font_invalidate();    /* 字体可能刚装/卸/拷过 → 下次列字体时重扫目录 */
    if (!s_bp.loaded) {
        s_bp.root = BOOK_ROOT;
        s_bp.is_item = is_txt;
        s_bp.on_select = on_book_select;
        s_bp.all_label = NULL;
        /* 侧栏首项「阅读优化」(3.3): 选中后右栏内联显示阅读设置 */
        s_bp.settings_label = "\xe9\x98\x85\xe8\xaf\xbb\xe4\xbc\x98\xe5\x8c\x96"; /* 阅读优化 */
        s_bp.settings_count = 9;   /* 字号/字体/显示进度/边距/行高/字距/段落缩进/震动/旋转方向 */
        s_bp.settings_render = book_settings_render;
        s_bp.on_settings_select = book_settings_select_cb;
        /* 侧栏「最近阅读」: 设备级兜底, 右栏显示最近打开的书 */
        s_bp.recent_label = "\xe6\x9c\x80\xe8\xbf\x91\xe9\x98\x85\xe8\xaf\xbb"; /* 最近阅读 */
        /* 侧栏「收藏栏」: 长按书加入收藏, 与游戏收藏同机制 (TF 卡持久化) */
        s_bp.fav_enabled = true;
        s_bp.fav_engine = FAV_ENGINE_BOOK;
        s_bp.fav_empty_tip = "\xe9\x95\xbf\xe6\x8c\x89\xe7\xa1\xae\xe8\xae\xa4\xe4\xb9\xa6\xe5\x8a\xa0\xe5\x85\xa5\xe6\x94\xb6\xe8\x97\x8f"; /* 长按确认书加入收藏 */
        s_bp.list_y = OS_CONTENT_Y;   /* 状态栏下沿 */
        book_settings_load();
        os_pane_reset(&s_bp);
    }
    book_recent_load();   /* 每次进入刷新最近阅读 (NVS 可能已被阅读器更新) */
    /* 2026-11-22: 触摸旋转由 book_rotation_ensure() 统一设成当前阅读旋转方向 ——
     *   不再先复位到 0 再页内自映射, 否则手势层(底部上滑返回)会按横屏判方向。 */
    book_rotation_ensure(ctx);   /* 进入书架即按旋转方向启用竖屏 + 触摸旋转 */
    os_pane_build_right(&s_bp);
    ESP_LOGI(TAG, "进入书库耗时 %lld ms (%d 本)",
             (long long)((esp_timer_get_time() - t_enter0) / 1000), s_bp.item_count);
}

static void p_book_exit(ui_ctx_t *ctx) {
    s_bp__free();   /* LINTOS: 页面退出归还列表 pane */
    /* 从阅读器直接 HOME/退出离开: 先收尾阅读器 (释放内存+复位), 再复位触摸旋转 */
    if (s_reader_open) {
        book_reader_close();
        s_reader_open = false;
        ctx->fullscreen = false;
    }
    book_rotation_off(ctx);   /* 卸载书架旋转 (含 map_touch), 阅读器自管全局旋转 */
    input_set_screen_rotation(0);

    /* ★ 2026-10-31: 字体整块映像（PSRAM，最大 1.23MB × 2 槽）在这里统一释放。
     *   关书不再释放 —— 同一会话里换书要复用，否则每本都要重新预加载 ~1.1s。
     *   离开书架页说明"不看了"，这时才把 PSRAM 还给游戏引擎等模块。 */
    /* ★ 2026-11-22: 退出页面时把"加载中"状态收掉（模块内部按代次作废在飞任务）。
     *   ⚠ 真正防止 use-after-free 的是 font_book 内部的锁, 代次只负责状态语义。 */
    book_font_load_cancel();
    font_book_release_all();
}

static void p_book_render(ui_ctx_t *ctx) {
    st7305_handle_t *lcd = ctx->lcd;
    if (!lcd) return;
    if (s_reader_open && book_reader_is_open()) {
        /* 阅读器自己管理旋转 (自带 pfb/portrait_rotate), 书架竖屏模式让位 */
        book_rotation_off(ctx);   /* 阅读器接管: 卸载书架 st7305 旋转与映射 */
        book_reader_render(lcd);
        ctx->fullscreen = true;
        return;
    }
    if (s_reader_open) {
        /* 阅读器已通过内部菜单关闭 (如"返回书库") → 收尾并刷新最近阅读 */
        s_reader_open = false;
        ctx->fullscreen = false;
        book_settings_load();   /* 同步阅读器内旋转方向 (book_rotate_next 已写 NVS) */
        book_recent_load();
        s_bp.built_folder = -1;
        os_pane_build_right(&s_bp);
    }
    book_rotation_ensure(ctx);   /* 书架按旋转方向渲染 (竖屏画进 pfb, flush 时旋转) */
    ctx->fullscreen = false;
    st7305_clear(lcd, ST7305_COLOR_WHITE);
    book_shelf_render(ctx);   /* 自包含渲染 (逻辑坐标, 与阅读器同一坐标系) */
}

static void p_book_action(ui_ctx_t *ctx, os_action_t a) {
    if (s_reader_open) {
        if (a == OS_ACTION_BACK) {
            book_reader_close();
            s_reader_open = false;
            ctx->fullscreen = false;
            /* 刚读完的书 → 刷新「最近阅读」右栏 + 同步阅读器内旋转方向 */
            book_settings_load();
            book_recent_load();
            s_bp.built_folder = -1;   /* 强制重建 (recent_path 可能已变) */
            os_pane_build_right(&s_bp);
            ctx->needs_redraw = true;
            return;
        }
        if (book_reader_handle_action((int)a)) ctx->needs_redraw = true;
        return;
    }
    if (os_pane_action(ctx, &s_bp, a)) return;
    if (a == OS_ACTION_BACK) os_request_exit_confirm(ctx);   /* 书架最外层: 确认后才退 */
}

static bool p_book_touch(ui_ctx_t *ctx, int x, int y) {
    if (s_reader_open) {
        if (book_reader_handle_touch(x, y)) ctx->needs_redraw = true;
        return true;   /* 阅读器内全部消费 */
    }
    return book_shelf_touch(ctx, x, y);   /* 自包含书架触摸 (页内映射逻辑坐标) */
}

static void p_book_poll(ui_ctx_t *ctx) {
    if (s_reader_open) {
        if (book_reader_poll()) ctx->needs_redraw = true;   /* 阅读器内: 目录/书签菜单拖动滚动 */
        return;
    }
    if (!s_reader_open) book_shelf_drag(ctx);   /* 自包含右栏拖动滚动 (页内映射) */
}

static const os_module_t s_mod_book = {
    .name       = "book",
    .page_id    = OS_PAGE_BOOK,
    .on_enter   = p_book_enter,
    .on_exit    = p_book_exit,
    .render     = p_book_render,
    .action     = p_book_action,
    .touch      = p_book_touch,
    .poll       = p_book_poll,
    .fullscreen = false,
};

void os_page_book_register(void) { os_register(&s_mod_book); }
