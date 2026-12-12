/**
 * os_fs.c — TF 卡访问统一入口的实现。设计说明见 os_fs.h。
 *
 * 只依赖 libc + esp_heap_caps + os_file（同组件）。卡仲裁由 sd_scan 注入，
 * 本文件不认识 sd_arb，也不 include 任何 drivers 头 —— 保证 rank 0。
 */
#include <stdio.h>
#include <stdlib.h>      /* malloc/free (heap_caps_malloc 失败时的回退) */
#include <string.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "esp_log.h"

#include "os_fs.h"
#include "os_file.h"

#define TAG "OS_FS"

/* 目录辅助函数的路径暂存上限（与 os_file.c 的 OS_FILE_PATH_MAX 同量级）。 */
#define OS_FS_PATH_MAX 256

/* 闸门：默认直通（主机测试 / 未注入）。 */
static os_fs_gate_fn   s_gate_enter;
static os_fs_ungate_fn s_gate_leave;
static void           *s_gate_ctx;

/* enter/leave 一律 1:1 转给注入的闸门 —— 不再自己记嵌套深度。
 * 理由: 闸门的实现是 sd_arb_enter/leave, 它本来就用 inflight 计数处理嵌套
 * (sd_arb.c: s_inflight++)。在这里再维护一份全局 s_depth 反而有两个毛病:
 *   ① 跨任务会误判成"已在会话内", 于是在别人的会话里白蹭、别人先 leave 就把卡放了;
 *   ② 两处计数各说各话, 排查时看不出真实在途数。
 * 代价: 调用方必须保证 enter/leave 成对 —— 本文件的每个入口都是这么写的。 */
static bool s_gate_warned;

static bool gate_acquire(void)
{
    if (!s_gate_enter) {
        /* 未注入 ⇒ 直通（主机测试 / 极早启动）。设备上不该长期如此:
         * 没有闸门就等于绕过了 sd_arb, 交卡窗口里会去碰已经 free 的 VFS。
         * 报一次警告, 让"架构约束被静默绕过"变成看得见的事实。 */
        if (!s_gate_warned) {
            s_gate_warned = true;
            ESP_LOGW(TAG, "卡闸门未注入 ⇒ 文件访问不过 sd_arb (只应出现在主机测试/极早启动)");
        }
        return true;
    }
    return s_gate_enter(s_gate_ctx);
}

static void gate_release(void)
{
    if (!s_gate_enter || !s_gate_leave) return;   /* 与 acquire 对称: 没拿就不还 */
    s_gate_leave(s_gate_ctx);
}

/* 只有这个前缀下的路径才归 TF 卡。SPIFFS 挂在 "apps"、lua 沙箱另有卷，
 * 它们与 SDMMC 无关 —— 若不加过滤，卡不在手上时会连这些卷一起读失败。
 * 默认值与本机挂载点一致 (sd_scan.c: s_mount_point = "/sdcard")。 */
static const char *s_sd_prefix = "/sdcard";

void os_fs_set_gate(os_fs_gate_fn enter, os_fs_ungate_fn leave, void *ctx)
{
    s_gate_enter = enter;
    s_gate_leave = leave;
    s_gate_ctx   = ctx;
    ESP_LOGI(TAG, "卡闸门已%s", enter ? "安装" : "清除");
}

void os_fs_set_sd_prefix(const char *prefix)
{
    s_sd_prefix = (prefix && prefix[0]) ? prefix : "/sdcard";
    ESP_LOGI(TAG, "TF 卡路径前缀 = %s", s_sd_prefix);
}

/* 该路径是否需要过闸门。未注入 / 非卡路径 ⇒ 不需要。 */
static bool need_gate(const char *path)
{
    if (!s_gate_enter || !s_sd_prefix || !path) return false;
    size_t n = strlen(s_sd_prefix);
    return strncmp(path, s_sd_prefix, n) == 0 && (path[n] == '\0' || path[n] == '/');
}

bool os_fs_enter_path(const char *path)
{
    if (!need_gate(path)) return true;      /* 非卡路径 / 未注入 ⇒ 放行 */
    return gate_acquire();
}

void os_fs_leave_path(const char *path)
{
    if (!need_gate(path)) return;           /* 与 enter_path 对称: 没进就不出 */
    gate_release();
}

/* ---------------- 读 ---------------- */

int os_fs_read_text(const char *path, char *buf, size_t cap)
{
    if (!path || !buf || cap == 0) return -1;

    if (!os_fs_enter_path(path)) return -1;

    int ret = -1;
    FILE *f = fopen(path, "rb");
    if (f) {
        size_t n = fread(buf, 1, cap - 1, f);
        bool err = ferror(f) != 0;
        fclose(f);
        if (!err) {
            buf[n] = '\0';
            ret = (int)n;
            /* 文件比缓冲大 ⇒ 明确报错而不是悄悄截断 */
            if (n == cap - 1) {
                FILE *g = fopen(path, "rb");
                if (g) {
                    if (fseek(g, 0, SEEK_END) == 0 && (size_t)ftell(g) > cap - 1) ret = -2;
                    fclose(g);
                }
            }
        }
    }
    os_fs_leave_path(path);
    return ret;
}

int os_fs_read_all(const char *path, void *out, size_t *len)
{
    if (!path || !out || !len) return -1;

    if (!os_fs_enter_path(path)) return -1;

    int ret = -1;
    FILE *f = fopen(path, "rb");
    if (f) {
        size_t n = fread(out, 1, *len, f);
        if (!ferror(f)) { *len = n; ret = 0; }
        fclose(f);
    }
    os_fs_leave_path(path);
    return ret;
}

int os_fs_read_alloc(const char *path, void **out, size_t *len, size_t max_len)
{
    if (!path || !out || !len) return -1;
    *out = NULL;
    *len = 0;

    if (!os_fs_enter_path(path)) return -1;

    int ret = -1;
    FILE *f = fopen(path, "rb");
    if (f) {
        long sz = -1;
        if (fseek(f, 0, SEEK_END) == 0) sz = ftell(f);
        if (sz > 0 && (size_t)sz <= max_len && fseek(f, 0, SEEK_SET) == 0) {
            /* 大块优先放 PSRAM：本机的 /sdcard 读多写少，PSRAM 带宽足够 */
            void *p = heap_caps_malloc((size_t)sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!p) p = malloc((size_t)sz);
            if (p) {
                size_t got = fread(p, 1, (size_t)sz, f);
                if (got == (size_t)sz && !ferror(f)) {
                    *out = p;
                    *len = got;
                    ret = 0;
                } else {
                    free(p);
                }
            }
        }
        fclose(f);
    }
    os_fs_leave_path(path);
    return ret;
}

/* ---------------- 写 ---------------- */

int os_fs_write_atomic(const char *path, const void *hdr, size_t hdr_len,
                       const void *body, size_t body_len)
{
    if (!path) return -1;

    if (!os_fs_enter_path(path)) return -1;
    int rc = os_file_write_atomic(path, hdr, hdr_len, body, body_len);
    os_fs_leave_path(path);
    if (rc != 0) ESP_LOGW(TAG, "写入失败(%d): %s", rc, path);
    return rc;
}

int os_fs_recover(const char *path)
{
    if (!path) return OS_FS_REC_NONE;

    if (!os_fs_enter_path(path)) return OS_FS_REC_FAILED;
    os_fs_rec_t r = os_file_recover_auto(path);
    os_fs_leave_path(path);
    return (int)r;
}

/* ---------------- 元信息 ---------------- */

bool os_fs_exists(const char *path)
{
    if (!path) return false;

    if (!os_fs_enter_path(path)) return false;
    struct stat st;
    bool ok = (stat(path, &st) == 0);
    os_fs_leave_path(path);
    return ok;
}

size_t os_fs_size(const char *path)
{
    if (!path) return 0;

    if (!os_fs_enter_path(path)) return 0;
    struct stat st;
    size_t n = (stat(path, &st) == 0 && st.st_size > 0) ? (size_t)st.st_size : 0;
    os_fs_leave_path(path);
    return n;
}

/* ---------------- 目录与路径 ---------------- */

/* 逐级建目录。语义: "把 path 当成一个目录, 它的每一级都要存在"。
 *   · 从第 2 个字符起扫 '/'（跳过根 '/'），逐段 mkdir；
 *   · 末段也建；已存在时 mkdir 失败属正常，用 stat 复核一次结果；
 *   · 只在 TF 卡路径上过闸门（/store 这类 SPIFFS 卷直通）。 */
bool os_fs_mkdirs(const char *path)
{
    if (!path || !path[0]) return false;

    char buf[OS_FS_PATH_MAX];
    size_t n = strlen(path);
    if (n >= sizeof(buf)) return false;
    memcpy(buf, path, n + 1);

    if (!os_fs_enter_path(path)) return false;

    for (char *p = buf + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        (void)mkdir(buf, 0777);      /* 已存在 ⇒ EEXIST, 忽略 */
        *p = '/';
    }
    (void)mkdir(buf, 0777);

    struct stat st;
    bool ok = (stat(buf, &st) == 0 && S_ISDIR(st.st_mode));
    os_fs_leave_path(path);
    return ok;
}

char *os_fs_parent(const char *path, char *out, size_t cap)
{
    if (!out || cap == 0) return out;
    out[0] = '\0';
    if (!path) return out;

    const char *s = strrchr(path, '/');
    if (!s) return out;
    size_t n = (size_t)(s - path);
    if (n >= cap) n = cap - 1;
    memcpy(out, path, n);
    out[n] = '\0';
    return out;
}
