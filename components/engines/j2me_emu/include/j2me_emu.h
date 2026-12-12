/*
 * j2me_emu.h — nano_j2me as a LinTOS engine.
 *
 * Upstream runtime: https://github.com/lucinhu/nano_j2me (MIT).
 *
 * Usage (page layer):
 *   1. j2me_emu_settings_load(&cfg) on page enter.
 *   2. j2me_emu_start(path, lcd, &cfg) — starts the VM task (non-blocking).
 *   3. Each UI tick: j2me_emu_poll() pumps host input into the VM.
 *   4. On BACK: j2me_emu_request_quit() after the usual confirm dialog.
 *   5. j2me_emu_wait() — waits for the VM task to finish, releases memory.
 *
 * The game frame is composed entirely on the VM task inside display_present():
 * RGB565 -> 1bpp conversion, rotation, virtual keys overlay, st7305 flush.
 * The UI task never writes the framebuffer while a game is running.
 */
#ifndef J2ME_EMU_H
#define J2ME_EMU_H

#include <stdbool.h>
#include "esp_err.h"
#include "st7305.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 0=0° 1=90°CW 2=180° 3=270°CW — applied to the game canvas. */
#define J2ME_ROT_0   0
#define J2ME_ROT_90  1
#define J2ME_ROT_180 2
#define J2ME_ROT_270 3

typedef struct {
    uint8_t rot;       /* 0..3, persisted in NVS */
    uint8_t vk;        /* 0=off, 1=on, 2=auto (follow BT pad) */
    uint8_t numpad;    /* 0=off, 1=on — on-screen J2ME number keys */
    uint8_t scale;     /* legacy NVS 字段 (0=fit/1=fill): 保留兼容, 渲染已改由 disp_mode 控制 */
    /* ★ 2026-11-30: 以下 3 个是**运行时**字段, 由页面层从「引擎优化」的全局 os_gset
     *   灌进来 (eng_ui_edm/aa/gray), 不写 j2me 自己的 NVS —— 免得同一设置存两份、改了不跟。 */
    uint8_t disp_mode; /* 0=点对点(1:1 居中) 1=全屏(等比适应) 2=拉伸(非等比铺满) */
    uint8_t aa;        /* 抗锯齿: 1=16 级 Bayer 抖动, 0=4 级粗抖动 */
    uint8_t gray;      /* 灰度: 1=灰度抖动, 0=纯黑白阈值 */
} j2me_cfg_t;

void j2me_cfg_load(j2me_cfg_t *out);
void j2me_cfg_save(const j2me_cfg_t *cfg);

/* Idempotent, no allocation — kept for engine_manager symmetry. */
esp_err_t j2me_emu_background_init(st7305_handle_t *lcd);
void      j2me_emu_background_unload(void);

/* Start a JAR.  Non-blocking; the VM runs on its own FreeRTOS task. */
esp_err_t j2me_emu_start(const char *jar_path, st7305_handle_t *lcd,
                         const j2me_cfg_t *cfg);
/* Pump host input (GB joypad / touch / soft keys) into the VM event queue. */
void j2me_emu_poll(void);
/* Ask the MIDlet to stop cleanly (delivers NJ_EV_QUIT in the VM's own frame). */
void j2me_emu_request_quit(void);
/* Wait for the VM task to finish and release all VM-owned memory. */
void j2me_emu_wait(void);
bool j2me_emu_is_running(void);
/* Apply a runtime config change (rotation / virtual keys / numpad). */
void j2me_emu_apply_cfg(const j2me_cfg_t *cfg);
/* Freeze/restart game-frame presentation while a blocking dialog is up. */
void j2me_set_paused(bool paused);

/* JAR library helpers.  All paths live under /sdcard/roms/java.
 * ★ 2026-11-30: 目录名从 roms/j2me 改为 roms/java —— 应用显示名是「Java」,
 *   用户自然会把游戏放进 roms/java(实测反馈: 放进 roms/java 后引擎里看不到)。
 *   旧目录 roms/j2me 由 j2me_lib_ensure() 一次性并入新目录, 不丢文件。 */
#define J2ME_ROM_ROOT        "/sdcard/roms/java"
#define J2ME_ROM_ROOT_LEGACY "/sdcard/roms/j2me"
#define J2ME_SAVE_ROOT  "/sdcard/data/saves/j2me"
bool j2me_is_jar(const char *name);
/* 确保库目录存在 + 把旧的 roms/j2me 内容并入 (进入引擎页/启动游戏时调用, 幂等) */
esp_err_t j2me_lib_ensure(void);
/* Copy a JAR from anywhere on VFS into J2ME_ROM_ROOT. */
esp_err_t j2me_import_jar(const char *src_path);
/* Delete a JAR from the library (only inside J2ME_ROM_ROOT). */
esp_err_t j2me_delete_jar(const char *path);

#ifdef __cplusplus
}
#endif
#endif
