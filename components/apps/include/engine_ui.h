/**
 * engine_ui.h — 引擎页共用的 UI: 双栏骨架 (os_pane) + 「引擎优化」设置块.
 *
 * 背景 (2026-11-30 linit): GB/GBC/NES/MD/SMS/文曲星/暴龙机/ArduBoy 八个引擎页
 * 都在 page_engine.c 里共用同一批 static 实现; J2ME 页因为单独成文件, 又把
 * 这一整套抄了一遍 (还多出「导入JAR/删除JAR」这种只有它有的行), 等于同一份 UI
 * 维护两处. 现在抽成本模块, 谁都能调, 只有这一份实现.
 *
 * 两个部分:
 *   1) 「引擎优化」设置块 —— 7 个标准行, 存 os_gset 命名空间 (与 BBK 页共用):
 *        显示模式 / 虚拟按键 / 抗锯齿 / 灰度 / 按键声音 / 触摸震动 / 画面优化器
 *      页面可在标准行之后追加自己的行 (如 J2ME 的画面旋转/数字键盘).
 *   2) 双栏页面骨架 —— setup/render/action/touch/poll 五个函数, 与各引擎页行为一致.
 *
 * 私有 state 全部留在本模块, 页面通过 eng_ui_* 取值.
 */
#ifndef ENGINE_UI_H
#define ENGINE_UI_H

#include "os.h"
#include "os_pane.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 标准「引擎优化」行数 (显示模式..画面优化器) */
#define ENG_SET_COUNT 7

/* 页面自己的设置在标准行之后追加: idx 从 0 开始 (0 对应 item == ENG_SET_COUNT).
 * render 把这一行文本写进 buf (含 "名称: 值" 格式, 由页面自己排版);
 * select 处理确认动作 (改值 + 存 NVS), 框架不再做别的事. */
typedef void (*eng_extra_render_cb)(ui_ctx_t *ctx, int idx, char *buf, size_t n);
typedef void (*eng_extra_select_cb)(ui_ctx_t *ctx, int idx);
void eng_ui_set_extra(int count, eng_extra_render_cb r, eng_extra_select_cb s);

/* ★ 2026-11-30: 「引擎优化」标准行掩码。某些引擎根本不支持某行 (例: J2ME 不支持
 *   画面优化器 vid_tune), 与其显示一个按了没反应的选项, 不如整行不显示。
 *   bit i 对应标准行 i (0=显示模式 .. 6=画面优化器), 置 1 = 该行隐藏。
 *   隐藏行会从渲染/点选里跳过, 追加行的索引自动前移; 传 0 恢复全部 (其他引擎不受影响)。 */
void eng_ui_set_std_mask(uint16_t mask);

/* 读一次 NVS 并同步到全局输入层 (引擎按键音/震动). 每次进页面调一次. */
void eng_ui_load(void);

/* 当前设置值 (页面启动游戏时用) */
uint8_t eng_ui_edm(void);   /* 显示模式 0=点对点 1=全屏 2=拉伸 */
uint8_t eng_ui_evk(void);   /* 虚拟按键 0=关 1=开 2=自动 */
bool    eng_ui_aa(void);    /* 抗锯齿 */
bool    eng_ui_gray(void);  /* 灰度 */
/* 虚拟按键"自动"档每帧跟随: 手柄在线就隐藏 */
void eng_ui_auto_follow(void);

/* 标准 + 追加行 的绘制与点选 (直接赋给 os_pane.settings_render / on_settings_select) */
void eng_ui_settings_render(ui_ctx_t *ctx, os_pane_t *p, int rx0, int rx1,
                            int list_y, int list_bottom, int top_row, int off_mod);
void eng_ui_settings_select(ui_ctx_t *ctx, os_pane_t *p, int item);

/* 与标准行同款排版: 全角空格把 name 补到 target 字宽, 再拼 ": 值".
 * 页面追加自己的行时用它, 冒号才能和标准行竖直对齐. */
void eng_ui_pad_label(char *buf, size_t len, int target, const char *name, const char *val);

/* ==== 双栏页面骨架 ====
 * root/is_item/on_select 语义同 os_pane; settings_label 为 NULL 表示本页不要设置块.
 * 内部: 首次进入才 os_pane_reset (保留用户选中位置), 然后重建右栏. */
void eng_pane_setup(os_pane_t *p, const char *root,
                    bool (*is_item)(const char *name),
                    os_pane_select_cb on_select,
                    const char *settings_label, int settings_count,
                    void (*settings_render)(ui_ctx_t *, os_pane_t *, int, int, int, int, int, int),
                    os_pane_settings_cb on_settings_select);
void eng_pane_render(ui_ctx_t *ctx, os_pane_t *p);
void eng_pane_action(ui_ctx_t *ctx, os_pane_t *p, os_action_t a);
bool eng_pane_touch(ui_ctx_t *ctx, os_pane_t *p, int x, int y);
void eng_pane_poll(ui_ctx_t *ctx, os_pane_t *p);

#ifdef __cplusplus
}
#endif

#endif /* ENGINE_UI_H */
