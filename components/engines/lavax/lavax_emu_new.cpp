/* lavax_emu_new.cpp — LinTOS 宿主层 (新版 LavaVM / MIT).
 *
 * 对外 API 与 lavax_emu.h 完全一致, 上层 page_engine.c / engine_manager.c
 * 零改动. 内部把 2015 老 lavaxvm 换成 EmberOS 2026 重写的 C++ LavaVM:
 *   - VM 核心纯 C++11, 显示/输入/文件走 Hal / FileBackend 虚类
 *   - 字体 100% 用 LinTOS 系统字库 (见 lavax_hal.cpp)
 *   - VM 数据区 / 双 1bpp 画布全部 PSRAM
 *
 * 本文件是新增文件; 老 lavax_emu.c 保持原样, 回滚只需改 CMakeLists.
 */
#include "lavax_emu.h"

#include "lava/lava_vm.h"
#include "lavax_hal.h"
#include "lavax_vfs.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "virtual_keys.h"
#include "input.h"
#include "vid_tune.h"
#include "cheater.h"
extern "C" {
#include "cheat_float.h"   /* 该头缺 extern "C" 保护, C++ 侧手动包装 */
}
#include "esp_heap_caps.h"
#include "esp_log.h"

#include <cstdio>
#include <cstring>
#include <vector>

#define TAG "LAVAX2"

/* 引擎速度: 与老引擎共用同名符号 (老文件不编译时由本文件提供).
 * 新 VM 用每帧 step 批次数控制速度, 8 = 默认 64 steps/frame. */
int lavax_game_speed = 8;

static st7305_handle_t *s_lcd = nullptr;
static LinTosHal        s_hal;
static lava::Vm        *s_vm = nullptr;
static bool             s_ready = false;
static bool             s_running = false;
static int              s_display_mode = 0;

static lavax_exit_check_fn s_exit_check = nullptr;
static void (*s_confirm_draw)(st7305_handle_t *lcd) = nullptr;

/* 修改机 region: 直接读写 VM 数据区 (通过公开 peekData/pokeData). */
static uint8_t cheat_peek(uint16_t off)
{
    return s_vm ? s_vm->peekData(off) : 0;
}
static void cheat_poke(uint16_t off, uint8_t v)
{
    if (s_vm) s_vm->pokeData(off, v);
}
static cheater_region_t s_cheat_region = {
    .base = 0,
    .size = 0xFC00,
    .peek = cheat_peek,
    .poke = cheat_poke,
};

/* ---- 对外 API (签名见 lavax_emu.h) ---- */
void lavax_set_exit_confirm_ui(void (*draw)(st7305_handle_t *lcd)) { s_confirm_draw = draw; }
void lavax_set_display_mode(int mode)
{
    s_display_mode = mode;
    s_hal.setDisplayMode(mode);
}
void lavax_draw_exit_confirm(st7305_handle_t *lcd)
{
    if (s_confirm_draw && lcd) s_confirm_draw(lcd);
}
void lavax_set_exit_check(lavax_exit_check_fn fn) { s_exit_check = fn; }
bool lavax_check_exit(void) { return s_exit_check ? s_exit_check() : false; }
bool lavax_emu_is_running(void) { return s_running; }
void lavax_emu_cheat_poll(void) { /* 浮标层独立处理 */ }

esp_err_t lavax_emu_background_init(st7305_handle_t *lcd)
{
    if (s_ready) return ESP_OK;
    if (!lcd) return ESP_ERR_INVALID_ARG;
    s_lcd = lcd;
    s_hal.bind(lcd);
    s_hal.setDisplayMode(s_display_mode);
    s_ready = true;
    ESP_LOGI(TAG, "LavaVM ready (MIT core, 系统字体, PSRAM 画布)");
    return ESP_OK;
}

void lavax_emu_unload(void)
{
    s_vm = nullptr;      /* VM 在 load_and_run 栈上, 此处仅清引用 */
    s_ready = false;
    s_running = false;
}

/* ---- 输入: GB 手柄位 -> LavaX 键码 ----
 * bit0=A bit1=B bit2=SEL bit3=STA bit4=右 bit5=左 bit6=上 bit7=下.
 * LavaX 键码: 上20 下21 右22 左23 Enter13 ESC27 空格32 TAB9 SHIFT26. */
static void poll_lava_keys(std::vector<int32_t> &held)
{
    held.clear();
    const uint8_t jp = input_get_held_gb_joypad();
    if (jp & (1u << 4)) held.push_back(22);  /* 右 */
    if (jp & (1u << 5)) held.push_back(23);  /* 左 */
    if (jp & (1u << 6)) held.push_back(20);  /* 上 */
    if (jp & (1u << 7)) held.push_back(21);  /* 下 */
    if (jp & (1u << 0)) held.push_back(13);  /* A -> Enter */
    if (jp & (1u << 1)) held.push_back(27);  /* B -> ESC */
    if (jp & (1u << 2)) held.push_back(32);  /* SEL -> 空格 */
    if (jp & (1u << 3)) held.push_back(9);   /* STA -> TAB */
}

/* ---- 加载 .lav 到 PSRAM 并运行直到退出 ---- */
esp_err_t lavax_emu_load_and_run(const char *lav_path)
{
    vid_tune_attach("lavax");
    if (!s_ready || !lav_path) return ESP_ERR_INVALID_STATE;

    /* 读整个 .lav 到 PSRAM (loadView 零拷贝, 数据须比 VM 活得久). */
    FILE *f = std::fopen(lav_path, "rb");
    if (!f) {
        ESP_LOGW(TAG, "无法打开 %s", lav_path);
        return ESP_ERR_NOT_FOUND;
    }
    std::fseek(f, 0, SEEK_END);
    const long size = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (size <= 0 || size > 16 * 1024 * 1024) {
        std::fclose(f);
        return ESP_ERR_INVALID_ARG;
    }
    std::vector<uint8_t, LavaPsramAlloc<uint8_t>> program((size_t)size);
    if (program.size() != (size_t)size ||
        std::fread(program.data(), 1, (size_t)size, f) != (size_t)size) {
        std::fclose(f);
        return ESP_FAIL;
    }
    std::fclose(f);

    /* 重置 HAL 状态 (上一局可能改过 graph mode / 调色板). */
    s_hal.setDisplayMode(s_display_mode);
    s_hal.setGraphState(1, 0, 1);

    LinTosFileBackend vfs;
    lava::Vm vm(s_hal);
    vm.setFileBackend(&vfs);

    /* 工作目录 = 游戏所在目录, 使同目录 LavaData/ 存档可读写. */
    {
        const char *slash = std::strrchr(lav_path, '/');
        if (slash && slash != lav_path) {
            std::string dir(lav_path, (size_t)(slash - lav_path));
            const size_t p = dir.find_last_of('/');
            if (p != std::string::npos) {
                const std::string base = dir.substr(p + 1);
                if (base == "Lava" || base == "lava") dir.erase(p);
            }
            vm.setWorkingDirectory(dir);
        }
    }

    if (!vm.loadView(program.data(), program.size())) {
        ESP_LOGW(TAG, "LavaVM load 失败: %s", vm.error().c_str());
        return ESP_ERR_INVALID_STATE;
    }
    ESP_LOGI(TAG, "载入 %s: %ld B, ramBits=%u, status=%d",
             lav_path, size, vm.ramBits(), (int)vm.status());

    virtual_keys_set_layout(VK_LAYOUT_STANDARD);
    virtual_keys_set_enabled(true);
    cheat_float_attach(&s_cheat_region, CHEAT_BITS_8);

    s_vm = &vm;
    s_running = true;

    std::vector<int32_t> held;
    std::vector<int32_t> last_held;
    const int batch = (lavax_game_speed > 0) ? (8 * lavax_game_speed) : 32;
    bool presented_while_waiting = false;

    while (s_running) {
        /* 宿主退出检测 (内部会弹确认框, 期间 VM 冻结). */
        if (lavax_check_exit()) break;

        poll_lava_keys(held);
        if (held != last_held) { vm.setHeldKeys(held); last_held = held; }

        const lava::VmStatus st = vm.status();
        if (st == lava::VmStatus::kFinished || st == lava::VmStatus::kError) break;
        if (st == lava::VmStatus::kSuspended) break; /* 不移植端侧编译器/Exec */

        if (st == lava::VmStatus::kRunning) {
            for (int i = 0; i < batch && vm.status() == lava::VmStatus::kRunning; ++i)
                vm.step();
        } else if (st == lava::VmStatus::kWaitingForKey) {
            if (!presented_while_waiting) { s_hal.flush(); presented_while_waiting = true; }
        } else {
            presented_while_waiting = false;
        }

        if (st != lava::VmStatus::kWaitingForKey) presented_while_waiting = false;
        if (s_hal.needsPresent()) { s_hal.present(); s_hal.acknowledgePresent(); }

        vTaskDelay(1);
    }

    s_running = false;
    s_vm = nullptr;
    cheat_float_detach();
    virtual_keys_set_enabled(false);
    vm.requestExit(0);
    vm.unload();
    return ESP_OK;
}
