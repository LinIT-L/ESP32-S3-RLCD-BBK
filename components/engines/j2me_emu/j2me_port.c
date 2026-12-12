/*
 * j2me_port.c — the single nj_port implementation for LinTOS.
 *
 * Contract facts from upstream include/nj2me/nj_port.h:
 *   - mandatory: millis, display_init, display_present, input_poll
 *   - alloc/free must return 16-byte-aligned blocks (NJ_OBJ_ALIGN)
 *   - port state lives in `ud`; the port struct itself is caller-owned
 *   - display_init returns a linear RGB565 buffer + stride in BYTES
 *   - input_poll is non-blocking, called on the VM's own thread
 *
 * LinTOS specifics:
 *   - Java heap + framebuffer come from PSRAM (MALLOC_CAP_SPIRAM), with an
 *     internal-RAM fallback so a board without PSRAM still boots.
 *   - VFS (FAT via /sdcard) backs RMS and JAR reads.
 *   - The 1bpp conversion / rotation / virtual-key overlay lives in
 *     j2me_emu.c (display_present calls j2me_present()).
 */
#include "nj2me/nj.h"
#include "j2me_emu.h"
#include "j2me_internal.h"

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <esp_log.h>
#include <esp_attr.h>     /* EXT_RAM_BSS_ATTR */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>

#include "audio_player.h"
#include "tone_player.h"

#define TAG "J2MEPORT"

/* ---------------- allocator ----------------
 * NJ_OBJ_ALIGN is 16.  malloc/calloc on ESP-IDF return 8-byte alignment in
 * some paths (and heap_caps_aligned_alloc rounds up), so we over-allocate
 * and return a 16-aligned pointer explicitly.
 */
static void *jp_alloc(void *ud, nj_size n)
{
    (void)ud;
    if (n == 0) n = 16;
    /* Reserve 16 slack for alignment PLUS a pointer slot before the returned
     * address.  Starting the align search at raw+sizeof(void*) guarantees the
     * header write can never step before raw (which would corrupt heap
     * metadata when raw itself is already 16-byte aligned). */
    const size_t extra = 16u + sizeof(void *);
    void *raw = heap_caps_malloc(n + extra, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!raw) raw = heap_caps_malloc(n + extra, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!raw) return NULL;
    uintptr_t p = ((uintptr_t)raw + sizeof(void *) + 15u) & ~(uintptr_t)15u;
    *(void **)(p - sizeof(void *)) = raw;
    return (void *)p;
}

static void jp_free(void *ud, void *p)
{
    (void)ud;
    if (!p) return;
    void *raw = *(void **)((uintptr_t)p - sizeof(void *));
    heap_caps_free(raw);
}

/* ---------------- time ---------------- */
static nj_u4 jp_millis(void *ud)
{
    (void)ud;
    return (nj_u4)(esp_timer_get_time() / 1000LL);
}

static int jp_now(void *ud, nj_datetime *out)
{
    (void)ud;
    if (!out) return 0;
    time_t t = time(NULL);
    struct tm tm;
    if (t <= 0 || !localtime_r(&t, &tm)) return 0;
    memset(out, 0, sizeof(*out));
    out->year      = tm.tm_year + 1900;
    out->month     = tm.tm_mon;
    out->day       = tm.tm_mday;
    out->hour      = tm.tm_hour;
    out->minute    = tm.tm_min;
    out->second    = tm.tm_sec;
    out->weekday   = tm.tm_wday;
    out->tz_offset = 0;      /* localtime_r already applied the device TZ */
    return 1;
}

/* ---------------- framebuffer ---------------- */
static int jp_display_init(void *ud, int *w, int *h, int *stride, void **pixels)
{
    j2me_host_t *s = (j2me_host_t *)ud;
    *w = J2ME_FB_W;
    *h = J2ME_FB_H;
    *stride = J2ME_FB_W * 2;          /* RGB565, stride in bytes */
    *pixels = s->rgb_fb;
    return NJ_PIXFMT_RGB565;
}

static void jp_display_present(void *ud, int x, int y, int w, int h)
{
    (void)x; (void)y; (void)w; (void)h;
    j2me_present(ud, 0, 0, J2ME_FB_W, J2ME_FB_H);
}

/* ---------------- input ---------------- */
static int jp_input_poll(void *ud, nj_event *ev)
{
    j2me_host_t *s = (j2me_host_t *)ud;
    if (!s->evq) return 0;
    nj_event tmp;
    if (xQueueReceive(s->evq, &tmp, 0) != pdTRUE) return 0;
    *ev = tmp;
    return 1;
}

static int jp_input_push(void *ud, const nj_event *ev)
{
    j2me_host_t *s = (j2me_host_t *)ud;
    if (!s->evq || !ev) return 0;
    return xQueueSend(s->evq, ev, 0) == pdTRUE ? 1 : 0;
}

/* ---------------- persistence (POSIX VFS) ---------------- */
/* RMS names from the runtime are relative.  Keep them inside SAVE_ROOT:
 * reject any traversal, absolute path or backslash. */
static int jp_path(const char *name, char *out, size_t cap)
{
    if (!name || !out || cap < 16) return -1;
    /* Absolute paths (the per-game rms_dir) are already sandboxed by the
     * constructor; only relative names need the save-root prefix. */
    if (name[0] == '/') {
        if (strstr(name, "..") || strchr(name, ':')) return -1;
        snprintf(out, cap, "%s", name);
        return 0;
    }
    if (name[0] == '\\' || strstr(name, "..") || strchr(name, ':')) return -1;
    int n = snprintf(out, cap, "%s/%s", J2ME_SAVE_ROOT, name);
    return (n > 0 && (size_t)n < cap) ? 0 : -1;
}

static int jp_file_open(void *ud, const char *name, const char *mode, nj_file *out)
{
    (void)ud;
    if (!out) return NJ_ERR;
    char path[280];
    if (jp_path(name, path, sizeof(path)) != 0) { ESP_LOGW(TAG, "FILE 拒绝 '%s'", name ? name : "?"); return NJ_ERR; }
    FILE *f = fopen(path, mode);
    if (!f) { ESP_LOGW(TAG, "FILE 打不开 '%s' (mode=%s)", path, mode ? mode : "?"); return NJ_ERR; }
    ESP_LOGI(TAG, "FILE 打开 '%s'", path);
    memset(out, 0, sizeof(*out));
    out->handle = f;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    out->size = sz > 0 ? (nj_u4)sz : 0u;
    out->pos = 0;
    return NJ_OK;
}

static nj_s4 jp_file_read(void *ud, nj_file *f, void *buf, nj_u4 n)
{
    (void)ud;
    if (!f || !f->handle) return -1;
    size_t got = fread(buf, 1, (size_t)n, (FILE *)f->handle);
    f->pos += (nj_u4)got;
    return (nj_s4)got;
}

static nj_s4 jp_file_write(void *ud, nj_file *f, const void *buf, nj_u4 n)
{
    (void)ud;
    if (!f || !f->handle) return -1;
    size_t put = fwrite(buf, 1, (size_t)n, (FILE *)f->handle);
    f->pos += (nj_u4)put;
    if (put != (size_t)n) return (nj_s4)(put ? (nj_s4)put : -1);
    fflush((FILE *)f->handle);
    return (nj_s4)put;
}

static int jp_file_seek(void *ud, nj_file *f, nj_u4 pos)
{
    (void)ud;
    if (!f || !f->handle) return NJ_ERR;
    if (fseek((FILE *)f->handle, (long)pos, SEEK_SET) != 0) return NJ_ERR;
    f->pos = pos;
    return NJ_OK;
}

static void jp_file_close(void *ud, nj_file *f)
{
    (void)ud;
    if (f && f->handle) { fclose((FILE *)f->handle); f->handle = NULL; }
}

static int jp_file_remove(void *ud, const char *name)
{
    (void)ud;
    char path[280];
    if (jp_path(name, path, sizeof(path)) != 0) return NJ_ERR;
    return remove(path) == 0 ? NJ_OK : NJ_ERR;
}

static int jp_file_exists(void *ud, const char *name)
{
    (void)ud;
    char path[280];
    if (jp_path(name, path, sizeof(path)) != 0) return 0;
    struct stat st;
    return stat(path, &st) == 0 ? 1 : 0;
}

/* ---------------- device properties ----------------
 * Games probe these without null checks; answer the handset facts we emulate. */
static const char *jp_device_property(void *ud, const char *key)
{
    (void)ud;
    if (!key) return NULL;
    if (!strcmp(key, "microedition.platform"))  return "LinTOS-J2ME";
    if (!strcmp(key, "microedition.configuration")) return "CLDC-1.1";
    if (!strcmp(key, "microedition.profiles"))   return "MIDP-2.0";
    if (!strcmp(key, "microedition.encoding"))   return "UTF-8";
    if (!strcmp(key, "com.nokia.keyboard.type")) return "None";
    if (!strcmp(key, "wireless.messaging.sms.smsc")) return "";
    return NULL;
}

/* ---------------- audio / haptics ---------------- */
/* ★ 2026-11-30 修「Java 游戏没声音」:
 *   原实现两个硬伤:
 *     ① 循环里 tone_beep_async() 连续调用, 每个都立刻合成整段 PCM 灌进环形缓冲,
 *        N 个音符在同一瞬间全部排队 ⇒ 听起来是"噗"一声或干脆被覆盖, 节奏全丢;
 *        freq_hz==0 的休止符直接 continue, 连静音间隔都没有。
 *     ② 走的是临时方波 tone, 而 J2ME 游戏绝大多数音效是 Manager.createPlayer()
 *        的 WAV/MIDI ⇒ 那条路走 pcm_write, 与 tone 无关。
 *   改为: 单个音符交给 tone_beep_async(它按 duration_ms 合成正确时长);
 *   多音符序列用 tone_player 的旋律播放接口(非阻塞、按序、含休止符)。
 *   单音仍走 async 避免阻塞 VM 线程。 */
static int jp_tone_play(void *ud, const nj_audio_tone *tones, int count)
{
    (void)ud;
    if (!tone_player_ready() || !tones || count <= 0) return -1;
    if (count == 1) {
        if (tones[0].freq_hz > 0 && tones[0].duration_ms > 0)
            tone_beep_async(tones[0].freq_hz, tones[0].duration_ms, 0);
        return 0;
    }
    /* 多音序列: 用 tone_player 的旋律播放接口(后台任务非阻塞、按序、含休止符),
     * 不能在 VM 线程里逐个 tone_beep 阻塞 —— 那会把整个游戏循环按住几百 ms。
     * tone_play_melody 内部自带音符副本, 这里用栈上数组即可, 多次调用互不覆盖。 */
    {
        tone_note_t seq[8];
        int n = count > 8 ? 8 : count;
        for (int i = 0; i < n; i++) {
            seq[i].freq = tones[i].freq_hz;
            seq[i].ms   = tones[i].duration_ms > 0 ? tones[i].duration_ms : 30;
        }
        tone_play_melody(seq, n);
    }
    return 0;
}

static void jp_tone_stop(void *ud)
{
    (void)ud;
    tone_stop();
}

/* ★★★ 2026-11-30 (第二轮) 彻底修「Java 游戏完全没声音」★★★
 *
 * 上游端口契约 (src/port/posix/nj_port_sdl2.c 是参考实现, 也是唯一权威):
 *   · pcm_open(rate, channels) 只是"配置一台设备", 之后 pcm_write 收到的是
 *     **按该 rate/channels 交错的 nj_s2 帧**;
 *   · pcm_write 的返回值是"本次**真正吃下**的帧数", 吃不下就少返回, 运行时会把
 *     剩下的留在源缓冲、下一帧再喂;
 *   · pcm_free(ud) 报告设备还能吃多少帧 —— 运行时**只靠它**做实时限流
 *     (nj_media_frame 的 room = pcm_free ? pcm_free() : 1<<20);
 *   · pcm_queued(ud) 报告设备里还有多少帧没播, 供媒体时钟对齐。
 *
 * 旧实现四处都不符合契约, 叠加起来就是"完全没声音":
 *   ① 没有 pcm_free ⇒ room 恒为 1MB, 游戏 start() 时把整段 BGM (实测 4096 帧/次,
 *      共 100 万帧以上) 一口气全推过来; audio_player 的环形缓冲只有 65536 帧
 *      (≈1.5s), 其余全部被 feed_pcm 丢弃, 而端口却**谎报**全部收下 ⇒ 播放位置
 *      直接跳到结尾, 之后每一轮循环同样只入库 1.5 秒的零头。
 *   ② 没有 pcm_queued ⇒ 媒体时钟按"已推送"算, 与真实播放进度脱节。
 *   ③ 重采样分支把 ch 写死成 1, 而实测游戏 pcm_open 是 **22050Hz / 2 声道**
 *      ⇒ 立体声缓冲被当单声道读, 只取左声道前一半, 时长/音高全错。
 *   ④ 单声道源直接按"立体声帧"喂 feed_pcm (它只收 L/R 交错), 会越界读。
 *
 * 现在按契约重写: 统一重采样到 44100/立体声 (与 P4 项目 audio_p4.c 的做法一致:
 * 固定 44100 才不会每次换曲都重配 I2S/ES8311), 但**按环形缓冲余量限流**,
 * 并且只上报真正写进去的源帧数。 */
#define PCM_OUT_RATE 44100
#define PCM_CH_MAX   2
#define PCM_RS_BUF   1024                       /* 单块输出帧数 (≈23ms) */
static EXT_RAM_BSS_ATTR int16_t s_pcm_rs[PCM_RS_BUF * PCM_CH_MAX];  /* PSRAM: 4KB */
static uint32_t s_pcm_hdr_ms;                   /* 诊断: 首次出声时间 */
static uint32_t s_pcm_wr_calls, s_pcm_wr_frames, s_pcm_peak, s_pcm_starve;
static int s_pcm_reject;

static int jp_pcm_open(void *ud, int rate, int channels)
{
    j2me_host_t *s = (j2me_host_t *)ud;
    s->pcm_rate = (rate >= 8000 && rate <= 48000) ? rate : 22050;
    s->pcm_ch   = (channels == 2) ? 2 : 1;
    /* 让环形缓冲先就位: 否则第一次 pcm_free 返回 0, 运行时会判定"设备没空间"
     * 而一帧都不推 (旧实现在这里直接放行, 于是又变成一次性全灌)。 */
    (void)audio_player_pcm_free_frames();
    tone_player_init();
    s_pcm_hdr_ms = 0;
    s_pcm_wr_calls = s_pcm_wr_frames = s_pcm_peak = s_pcm_starve = 0;
    ESP_LOGW(TAG, "PCM 设备打开: %d Hz / %d ch → 输出固定 %d Hz 立体声",
             (int)rate, (int)channels, PCM_OUT_RATE);
    return 0;
}

/* 设备还能吃多少**源帧** (运行时按这个限流) */
static int jp_pcm_free(void *ud)
{
    j2me_host_t *s = (j2me_host_t *)ud;
    int rate = (s && s->pcm_rate) ? s->pcm_rate : 22050;
    size_t free_out = audio_player_pcm_free_frames();
    uint64_t src = (uint64_t)free_out * (uint32_t)rate / PCM_OUT_RATE;
    /* ★★★ 2026-11-30 (第二轮) 参考 P4 的音频任务节奏 ★★★
     *   P4 的 audio_p4.c 是**独立任务**每 6ms 只合成 512 帧 (≈12ms 音频);
     *   nano_j2me 的媒体泵却在 VM 线程里同步跑 —— 一次 pcm_free 给多少, 它就在
     *   这一帧里渲染多少。若直接返回环形缓冲余量 (可达 1.5 秒), 单个游戏帧要合成
     *   上万帧 32 复音 MIDI, 表现就是"卡"+掉帧。
     *   这里把每次的上限压到 rate/6 (22kHz ≈ 3675 帧 ≈ 120ms), 每次渲染代价可控,
     *   同时按 8~15fps 的游戏帧率 × 120ms 仍能覆盖 1.0~1.8 倍实时, 不会饿死。 */
    int cap = rate / 6;
    if (cap < 512) cap = 512;
    if (src > (uint64_t)cap) src = (uint64_t)cap;
    return (int)(src > 0x7FFFFFFF ? 0x7FFFFFFF : src);
}

static int jp_pcm_queued(void *ud)
{
    j2me_host_t *s = (j2me_host_t *)ud;
    int rate = (s && s->pcm_rate) ? s->pcm_rate : 22050;
    size_t q_out = audio_player_pcm_queued_frames();
    return (int)((uint64_t)q_out * (uint32_t)rate / PCM_OUT_RATE);
}

/* 取源帧 in_frames (ch 交错) → 输出 44100 立体声到 s_pcm_rs, 返回输出帧数。
 * 线性插值, 末尾用最后一样本收尾 (不越界)。 */
static int jp_rs_block(const nj_s2 *src, int in_frames, int ch, int rate,
                       int in_off, int out_n)
{
    int produced = 0;
    for (int i = 0; i < out_n; i++) {
        uint32_t pos = (uint32_t)(((uint64_t)(in_off + i) * (uint32_t)rate << 16) / PCM_OUT_RATE);
        int i0 = (int)(pos >> 16);
        int frac = (int)(pos & 0xFFFF);
        if (i0 >= in_frames) i0 = in_frames - 1;
        int i1 = i0 + 1; if (i1 >= in_frames) i1 = in_frames - 1;
        int v0 = src[(size_t)i0 * ch];
        int v1 = src[(size_t)i1 * ch];
        int l = v0 + (((v1 - v0) * frac) >> 16);
        int r = l;
        if (ch == 2) {
            int w0 = src[(size_t)i0 * ch + 1];
            int w1 = src[(size_t)i1 * ch + 1];
            r = w0 + (((w1 - w0) * frac) >> 16);
        }
        s_pcm_rs[(size_t)i * 2]     = (int16_t)l;
        s_pcm_rs[(size_t)i * 2 + 1] = (int16_t)r;
        produced++;
    }
    return produced;
}

/* 把 s_pcm_rs 前 n 帧喂给 I2S 环形缓冲, 返回写进去的帧数 */
static int jp_feed(const int16_t *stereo, int n)
{
    size_t took = audio_player_feed_pcm(stereo, (size_t)n, PCM_OUT_RATE);
    return (int)took;
}

static int jp_pcm_write(void *ud, const nj_s2 *samples, int frames)
{
    j2me_host_t *s = (j2me_host_t *)ud;
    if (!samples || frames <= 0) return 0;
    int rate = (s && s->pcm_rate) ? s->pcm_rate : 22050;
    int ch   = (s && s->pcm_ch)   ? s->pcm_ch   : 1;

    /* 本次最多能写多少输出帧 (按环形缓冲余量), 换算成源帧上限 */
    size_t free_out = audio_player_pcm_free_frames();
    if (free_out < 64) {                      /* 缓冲满: 让运行时下帧再来 */
        s_pcm_starve++;
        return 0;
    }

    int done_src = 0;
    int src_left = frames;
    while (src_left > 0) {
        /* 本块源帧数 (不超过 1024 输出帧对应的源帧数) */
        int block_src = (int)((int64_t)PCM_RS_BUF * rate / PCM_OUT_RATE);
        if (block_src < 1) block_src = 1;
        if (block_src > src_left) block_src = src_left;
        int out_n = (int)(((int64_t)block_src * PCM_OUT_RATE + rate / 2) / rate);
        if (out_n < 1) out_n = 1;
        if (out_n > PCM_RS_BUF) out_n = PCM_RS_BUF;

        int n;
        if (rate == PCM_OUT_RATE && ch == 2) {
            /* 同率同声道: 直接喂, 不拷贝 (最常见路径: 44100/2ch 的 WAV) */
            n = jp_feed((const int16_t *)samples + (size_t)done_src * 2, out_n);
        } else {
            jp_rs_block(samples + (size_t)done_src * ch, block_src, ch, rate, 0, out_n);
            n = jp_feed(s_pcm_rs, out_n);
        }
        if (n <= 0) {
            /* 连续被拒收 ⇒ 不是"缓冲满", 而是输出端没起来 (硬件初始化失败/被静音/
             * 环形缓冲没分配)。打一条 E 级日志, 否则现场只能看到"没声音"。
             * 允许缓冲满导致的偶发 0 返回, 所以要求连续 50 次。 */
            if (++s_pcm_reject >= 50) {
                s_pcm_reject = 0;
                ESP_LOGE(TAG, "PCM 连续拒收: feed_pcm 写入为 0 (查音频初始化/静音/环形缓冲)");
            }
            break;
        }
        s_pcm_reject = 0;

        /* 把"已写入的输出帧"换算回源帧 (向下取整, 剩下的下帧再喂) */
        int src_used = (int)(((int64_t)n * rate) / PCM_OUT_RATE);
        if (src_used > block_src) src_used = block_src;
        if (src_used <= 0) src_used = block_src;   /* 高速率源: 至少推进一块, 防死循环 */
        done_src  += src_used;
        src_left  -= src_used;

        /* 诊断: 记录源信号峰值 (证明数据真的有内容, 不是全零静音) */
        const int16_t *srcp = (const int16_t *)samples + (size_t)(done_src)*ch;
        for (int i = 0; i < block_src * ch; i += 4) {
            int a = srcp[i] < 0 ? -srcp[i] : srcp[i];
            if ((uint32_t)a > s_pcm_peak) s_pcm_peak = (uint32_t)a;
        }
        if (n < out_n) break;                     /* 缓冲又满了: 下帧继续 */
        free_out -= (size_t)n;
        if (free_out < 64) break;
    }

    s_pcm_wr_calls++;
    s_pcm_wr_frames += (uint32_t)done_src;
    if (!s_pcm_hdr_ms && done_src > 0) s_pcm_hdr_ms = (uint32_t)esp_log_timestamp();
    /* 每 ~200 次调用报一次: 有峰值说明 PCM 真的进了 I2S (排"无声"时先看这一行) */
    if (s_pcm_wr_calls % 200 == 0) {
        ESP_LOGI(TAG, "PCM 进度: 调用%u次 共%u帧 峰值%u%s",
                 (unsigned)s_pcm_wr_calls, (unsigned)s_pcm_wr_frames, (unsigned)s_pcm_peak,
                 s_pcm_peak ? "" : " (峰值为0: 源就是静音)");
    }
    return done_src;
}

static void jp_pcm_close(void *ud)
{
    (void)ud;
    ESP_LOGI(TAG, "PCM 关闭: 累计%u帧 峰值%u", (unsigned)s_pcm_wr_frames, (unsigned)s_pcm_peak);
}

static void jp_vibrate(void *ud, int ms)
{
    (void)ud; (void)ms;
    /* Display.vibrate() is optional in the port contract.  LinTOS routes all
     * named haptics through haptic_play(); the runtime also calls this for
     * arbitrary durations that have no named effect, so stay a documented
     * no-op rather than fabricating a long PWM pulse. */
}

static void jp_idle(void *ud)
{
    (void)ud;
    taskYIELD();
}

static void jp_sleep_ms(void *ud, nj_u4 ms)
{
    (void)ud;
    vTaskDelay(pdMS_TO_TICKS(ms ? ms : 1));
}

static void jp_log(void *ud, int level, const char *msg)
{
    (void)ud;
    if (!msg) return;
    switch (level) {
    case 0: ESP_LOGE(TAG, "%s", msg); break;
    case 1: ESP_LOGW(TAG, "%s", msg); break;
    case 3: ESP_LOGD(TAG, "%s", msg); break;
    default: ESP_LOGI(TAG, "%s", msg); break;
    }
}

/* ---------------- constructor ---------------- */
void j2me_port_init(nj_port *out, j2me_host_t *s)
{
    memset(out, 0, sizeof(*out));
    out->name = "lintos";
    out->ud = s;
    out->millis = jp_millis;
    out->now = jp_now;
    out->display_init = jp_display_init;
    out->display_present = jp_display_present;
    out->input_poll = jp_input_poll;
    out->input_push = jp_input_push;
    out->alloc = jp_alloc;
    out->free = jp_free;
    out->idle = jp_idle;
    out->sleep_ms = jp_sleep_ms;
    out->log = jp_log;
    out->file_open = jp_file_open;
    out->file_read = jp_file_read;
    out->file_write = jp_file_write;
    out->file_seek = jp_file_seek;
    out->file_close = jp_file_close;
    out->file_remove = jp_file_remove;
    out->file_exists = jp_file_exists;
    /* Give RMS an absolute per-game directory.  Without this, nj_run derives
     * a relative "<game>.rms" (no HOME on ESP-IDF) and mkdir_p puts it in the
     * filesystem root instead of our sandbox. */
    if (s->rms_dir[0]) out->rms_dir = s->rms_dir;
    out->device_property = jp_device_property;
    out->tone_play = jp_tone_play;
    out->tone_stop = jp_tone_stop;
    out->pcm_open = jp_pcm_open;
    out->pcm_write = jp_pcm_write;
    out->pcm_close = jp_pcm_close;
    /* ★ 2026-11-30: 补上 pcm_free / pcm_queued —— 运行时的实时限流与媒体时钟都靠它们,
     *   缺了 pcm_free 会把整段 BGM 一次性倒进环形缓冲, 超出部分被静默丢弃(无声根因)。 */
    out->pcm_free = jp_pcm_free;
    out->pcm_queued = jp_pcm_queued;
    out->vibrate = jp_vibrate;
    /* ★★★ 2026-11-30 (第三轮) 实测根因: fps_cap=0 = **不限帧** ★★★
     *   实机串口抓到 `task_wdt: IDLE1 (CPU 1) 未被喂狗, 当前任务 j2me_vm`, 回溯落在
     *   nj_midp_frame → nj_midp_paint → Canvas.paint → g_drawImage: 游戏每画完一帧就
     *   立刻再画下一帧, VM 任务(绑核 1, prio 4)把 CPU1 跑满 ⇒ IDLE1 饿死 ⇒ 每 5 秒一条
     *   看门狗日志(占满串口) + 主界面/游戏都卡。
     *   上游的 ESP32 端口就是 30 (src/port/esp32/nj_port_esp32.c), 这里对齐。
     *   J2ME 游戏的逻辑按"帧"推进, 30fps 既流畅又能给 IDLE/音频任务留出时间。 */
    out->fps_cap = 30;
    out->first_paint_early = 1;
}
