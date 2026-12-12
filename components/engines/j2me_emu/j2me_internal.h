#ifndef J2ME_INTERNAL_H
#define J2ME_INTERNAL_H

#include "nj2me/nj.h"
#include "j2me_emu.h"
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

#ifdef __cplusplus
extern "C" {
#endif

/* RGB565 logical canvas handed to nano_j2me.  240x320 is the classic QVGA
 * portrait handset size; 2 bytes/pixel => 150 KB, allocated in PSRAM. */
#define J2ME_FB_W   240
#define J2ME_FB_H   320

typedef struct {
    st7305_handle_t *lcd;
    uint16_t        *rgb_fb;      /* PSRAM: J2ME_FB_W*J2ME_FB_H RGB565 */
    QueueHandle_t    evq;         /* nj_event queue, VM task is the consumer */
    j2me_cfg_t       cfg;
    volatile bool    running;
    volatile bool    quit_req;
    TaskHandle_t     vm_task;
    nj_vm           *vm;          /* set in install_codecs hook, for speed/tuning */
    volatile bool    paused;      /* set while a blocking confirm dialog is up */
    int              pcm_rate;    /* negotiated in jp_pcm_open */
    int              pcm_ch;      /* 1=mono / 2=stereo, from jp_pcm_open */
    char             rms_dir[192];/* absolute per-game RMS directory */
} j2me_host_t;

/* Initialise the nj_port vtable (implemented in j2me_port.c). */
void j2me_port_init(nj_port *out, j2me_host_t *s);

/* Called by display_present on the VM task: convert RGB565 canvas to the
 * 400x300 1bpp panel with rotation, letterbox, virtual keys and numpad. */
int  j2me_present(void *ud, int x, int y, int w, int h);
/* Pump host joypad/touch into the event queue (UI task). */
void j2me_host_poll(void *ud);
/* Freeze display_present while a blocking confirm dialog is drawn over the
 * game frame; the VM keeps running internally but cannot overwrite the dialog. */
void j2me_set_paused(bool paused);

#ifdef __cplusplus
}
#endif
#endif
