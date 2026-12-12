/* ============================================================
 * 主菜单/应用管家 图标枚举 + 尺寸宏 —— 自动生成 (gen_main_icons_64.py)
 * 勿手工修改. 每个 ICON_* 的值 = 其在 main_icons[] 中的下标.
 * ============================================================
 */
#ifndef ICONS_MAIN_ENUM_H
#define ICONS_MAIN_ENUM_H

#define MAIN_ICON_W 64
#define MAIN_ICON_H 64
#define MAIN_ICON_BYTES ((64*64)/8)
#define MAIN_ICON_COUNT 42

typedef enum {
    ICON_APP_MGR = 0,
    ICON_USB_HID = 1,
    ICON_GAMEPAD = 2,
    ICON_STORAGE = 3,
    ICON_SETTINGS = 4,
    ICON_MP3 = 5,
    ICON_GB = 6,
    ICON_BOOK = 7,
    ICON_WALLPAPER = 8,
    ICON_POMODORO = 9,
    ICON_GBC = 10,
    ICON_NES = 11,
    ICON_ARDUBOY = 12,
    ICON_MINI_GAMES = 13,
    ICON_WQX = 14,
    ICON_VPET = 15,
    ICON_WHITEBOARD = 16,
    ICON_DIAG = 17,
    ICON_BBK = 18,
    ICON_TERMINAL = 19,
    ICON_USB_BT = 20,
    ICON_USB_NET = 21,
    ICON_WINASSIST = 22,
    ICON_MODTOOL = 23,
    ICON_LOGDIAG = 24,
    ICON_SECURE = 25,
    ICON_CALC = 26,
    ICON_NETDECT = 27,
    ICON_MORSE = 28,
    ICON_WIFIPROBE = 29,
    ICON_MD = 30,
    ICON_SMS = 31,
    ICON_FAV = 32,
    ICON_BIKE = 33,
    ICON_SDR = 34,
    ICON_BIOSSIM = 35,
    ICON_PLANERADAR = 36,
    ICON_BILI = 37,
    ICON_GITHUB = 38,
    ICON_PAL = 39,
    ICON_PERFMON = 40,   /* 性能监视器 (2026-11-02 独立应用) */          /* 仙剑奇侠传 (复用 NPE 空出的 39 号槽: NPE 引擎已删除) */
    ICON_JAVA = 41,      /* Java (J2ME 模拟器; 2026-11-30 从 ICON_MINI_GAMES 独立) */
} icon_id_t;

#endif /* ICONS_MAIN_ENUM_H */
