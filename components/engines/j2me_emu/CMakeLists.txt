# j2me_emu — nano_j2me runtime adapted as a LinTOS engine component.
#
# Upstream: https://github.com/lucinhu/nano_j2me  (MIT — see LICENSE and
# docs/licenses/).  Everything under src/ and include/ is the verbatim
# upstream tree; only the j2me_*.c host layer is LinTOS code.
#
# The source list below is the upstream ESP32-S3 embedded list
# (tests/embedded/idf/components/nj2me/CMakeLists.txt) with the upstream
# Espressif LCD/GPIO port replaced by our host layer.  Keeping the full list
# avoids link errors from cross-module references; the NJ_ENABLE_* defines
# compile the optional heavy modules (M3G / Mascot / video / MP3 / AMR / MIDI /
# TTF / JIT) down to empty translation units, which suits a 400x300 1bpp 2D
# device without diverging from the upstream's build graph.
#
# All Java heap / framebuffer memory is allocated with MALLOC_CAP_SPIRAM and
# an internal-RAM fallback — see j2me_port.c.

set(NJ_ROOT "${CMAKE_CURRENT_LIST_DIR}")

idf_component_register(
    SRCS
        # ---- core (upstream embedded list) ----
        "${NJ_ROOT}/src/core/nj_heap.c"
        "${NJ_ROOT}/src/core/nj_cheat.c"
        "${NJ_ROOT}/src/core/nj_string.c"
        "${NJ_ROOT}/src/core/nj_class.c"
        "${NJ_ROOT}/src/core/nj_native.c"
        "${NJ_ROOT}/src/core/nj_vm.c"
        "${NJ_ROOT}/src/core/nj_thread.c"
        "${NJ_ROOT}/src/core/nj_interp.c"
        "${NJ_ROOT}/src/core/nj_engine.c"
        "${NJ_ROOT}/src/core/nj_avcodec.c"
        "${NJ_ROOT}/src/core/nj_jit.c"
        "${NJ_ROOT}/src/core/nj_jit_rv32.c"
        "${NJ_ROOT}/src/core/nj_jit_arm64.c"
        "${NJ_ROOT}/src/core/nj_app.c"
        "${NJ_ROOT}/src/core/nj_device.c"
        "${NJ_ROOT}/src/core/nj_builtins.c"
        "${NJ_ROOT}/src/core/nj_lib_object.c"
        "${NJ_ROOT}/src/core/nj_lib_string.c"
        "${NJ_ROOT}/src/core/nj_lib_system.c"
        "${NJ_ROOT}/src/core/nj_lib_math.c"
        "${NJ_ROOT}/src/core/nj_lib_thread.c"
        "${NJ_ROOT}/src/core/nj_lib_boxing.c"
        # nj_run.c references nj_vm_save_file/load_file unconditionally, so
        # nj_save.c must be linked even though this port does not use snapshots.
        "${NJ_ROOT}/src/core/nj_save.c"
        "${NJ_ROOT}/src/core/nj_detect.c"
        # ---- MIDP class library (upstream embedded list) ----
        "${NJ_ROOT}/src/midp/nj_lib_util.c"
        "${NJ_ROOT}/src/midp/nj_lib_io.c"
        "${NJ_ROOT}/src/midp/nj_lib_lcdui.c"
        "${NJ_ROOT}/src/midp/nj_hd_surfaces.c"
        "${NJ_ROOT}/src/midp/nj_lib_game.c"
        "${NJ_ROOT}/src/midp/nj_lib_rms.c"
        "${NJ_ROOT}/src/midp/nj_lib_midlet.c"
        "${NJ_ROOT}/src/midp/nj_lib_media.c"
        "${NJ_ROOT}/src/midp/nj_mp3.c"
        "${NJ_ROOT}/src/midp/nj_h263.c"
        "${NJ_ROOT}/src/midp/nj_m4v.c"
        "${NJ_ROOT}/src/midp/nj_mp4.c"
        "${NJ_ROOT}/src/midp/nj_amr.c"
        "${NJ_ROOT}/src/midp/nj_amr_mp4.c"
        "${NJ_ROOT}/src/midp/nj_midi.c"
        "${NJ_ROOT}/src/midp/nj_lib_sax.c"
        "${NJ_ROOT}/src/midp/nj_lib_http.c"
        "${NJ_ROOT}/src/midp/nj_lib_pim.c"
        "${NJ_ROOT}/src/midp/nj_lib_samsung.c"
        "${NJ_ROOT}/src/midp/nj_lib_siemens.c"
        "${NJ_ROOT}/src/midp/nj_lib_sprint.c"
        "${NJ_ROOT}/src/midp/nj_lib_immersion.c"
        "${NJ_ROOT}/src/midp/nj_lib_pki.c"
        "${NJ_ROOT}/src/midp/nj_lib_socket.c"
        "${NJ_ROOT}/src/midp/nj_lib_datagram.c"
        "${NJ_ROOT}/src/midp/nj_lib_sensor.c"
        "${NJ_ROOT}/src/midp/nj_lib_bt.c"
        "${NJ_ROOT}/src/midp/nj_lib_wireless.c"
        "${NJ_ROOT}/src/midp/nj_lib_m3g.c"
        "${NJ_ROOT}/src/midp/nj_lib_mascot.c"
        "${NJ_ROOT}/src/midp/nj_lib_location.c"
        "${NJ_ROOT}/src/midp/nj_mascot_model.c"
        "${NJ_ROOT}/src/midp/nj_mascot_anim.c"
        "${NJ_ROOT}/src/midp/nj_mascot_raster.c"
        "${NJ_ROOT}/src/midp/nj_lib_content.c"
        "${NJ_ROOT}/src/midp/nj_lib_nokia.c"
        "${NJ_ROOT}/src/midp/nj_lib_fc.c"
        # ---- gfx / codecs ----
        "${NJ_ROOT}/src/gfx/nj_gfx.c"
        "${NJ_ROOT}/src/gfx/nj_gfx_raster.c"
        "${NJ_ROOT}/src/gfx/nj_gfx_triangles.c"
        "${NJ_ROOT}/src/gfx/nj_text.c"
        "${NJ_ROOT}/src/gfx/nj_font.c"
        # nj_run.c always calls nj_vm_use_font_file()/…_data(); with
        # NJ_ENABLE_TTF=0 this TU is just the two stubs, but it must be linked.
        "${NJ_ROOT}/src/gfx/nj_font_ttf.c"
        "${NJ_ROOT}/src/gfx/nj_png.c"
        "${NJ_ROOT}/src/gfx/nj_jpeg.c"
        "${NJ_ROOT}/src/gfx/nj_gif.c"
        "${NJ_ROOT}/src/gfx/nj_codec.c"
        # ---- zip / runner ----
        "${NJ_ROOT}/src/zip/nj_inflate.c"
        "${NJ_ROOT}/src/zip/nj_zip.c"
        "${NJ_ROOT}/src/runner/nj_run.c"
        # ---- LinTOS host layer ----
        "j2me_port.c"
        "j2me_emu.c"
        "j2me_font_cjk.c"   # 2026-11-30: 中文用 LinTOS 16px 字库 (fallback 字体面)
    INCLUDE_DIRS
        "${NJ_ROOT}/include"
        "${NJ_ROOT}/src/core"
        "${NJ_ROOT}/src/midp"
        "${NJ_ROOT}/src/gfx"
        "${NJ_ROOT}/src/zip"
        "include"
    REQUIRES
        st7305 ui_common input svc_cfg nv esp_timer esp_system virtual_keys
        audio_player tone_player fonts
        # 2026-11-30 (第二轮): 不再借用 GBC 的灰阶量化 (board_shim) —— Java 是全彩
        # 连续色调, 4 档 GBC 量化正是"整屏过黑"的根因; 现由 j2me_emu.c 自带
        # 8bit 亮度 + 8x8 Bayer 链路, 也不再把 J2ME 的灰度设置写给 GBC 全局。
    PRIV_REQUIRES
        freertos heap driver
)

# Upstream embedded sizing.  Stack slots are 8 bytes each (nj_value), so
# 1024 = 8 KiB per Java thread — the desktop's 8192 (64 KiB) cannot fit here.
target_compile_definitions(${COMPONENT_LIB} PUBLIC
    NJ_MAX_STACK_SLOTS=1024
    NJ_MAX_FRAMES=96
    NJ_MAX_INTERNED=128
    NJ_MP4_SEPARATE
    NJ_ENABLE_TTF=0
    NJ_ENABLE_M3G=0
    NJ_ENABLE_MASCOT=0
    NJ_ENABLE_VIDEO=0
    NJ_ENABLE_H263=0
    NJ_ENABLE_M4V=0
    NJ_ENABLE_MP3=0
    NJ_ENABLE_AMR=0
    NJ_ENABLE_SYSTEM_AMR=0
    # ★★★ 2026-11-30 (第二轮): MIDI 必须打开 ★★★
    #   用户实测的《荒岛余生》整个 JAR 里**只有 .mid**(beach/title/cave/forest…),
    #   没有任何 WAV。这里的宏是 0 时 nj_lib_media.c 的整条 MIDI 渲染分支被编掉,
    #   Player 根本不产出 PCM —— 上一轮改采样率、改重采样自然一点用都没有。
    #   打开后由 nj_midi.c 软件合成 → pcm_write → I2S, 与 P4 项目"软件合成器喂
    #   audio_player_feed_pcm"是同一个思路(P4 用的是它自己那套 Nano-Java 合成器)。
    NJ_ENABLE_MIDI=1
    NJ_ENABLE_SAX=0
    NJ_ENABLE_FONT_CJK=0
    NJ_ENABLE_FONT_CJK_AA=0
    NJ_ENABLE_GFX_ACCEL=0
    NJ_SCREEN_WIDTH=240
    NJ_SCREEN_HEIGHT=320
    NJ_PIXFMT=NJ_PIXFMT_RGB565
    NJ_MAX_HEAP=4194304
)

target_compile_options(${COMPONENT_LIB} PRIVATE
    -std=gnu11
    # 与 sd_scan / os / apps 一致：snprintf 目标长度可能不足只作告警，不当错误
    -Wno-error=format-truncation
)
