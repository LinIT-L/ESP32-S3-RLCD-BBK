#ifndef BT_GTOUCH_PROTO_H
#define BT_GTOUCH_PROTO_H

#include <stdint.h>
#include <stdbool.h>
#include "bt_map.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 *  GameSir G-Touch 私有 BLE 协议 —— 数据层 (解密 + 帧过滤 + 字段解析)
 *  ===========================================================================
 *  职责边界: 只做"20 字节密文 → 一帧物理输入", 不碰 GATT、不碰连接、不碰映射。
 *    · 解密       : 群友提供的减法/查表算法 (见文件内 bt_gtouch_proto.c 注释)
 *    · 帧过滤     : 解密后只接受 A1 C4 输入帧; 状态包/无效帧一律丢弃
 *    · 字段解析   : 摇杆 / 方向码 / 按键掩码 / LT RT 折算
 *    · 物理按钮号 : 直接复用 bt_map 的按钮索引语义, 上层映射表不用区分来源
 *
 *  ⚠ 数据缺失 (必须知道):
 *    群友资料给出了**算法**, 但没有给出 512 字节查表 gtouch_tab 的内容。
 *    本仓库的 gtouch_tab 保持"全 0 + gtouch_tab_valid = false"的显式占位,
 *    解密函数在整个表缺失时直接返回 false —— 宁可不工作, 也不伪造一张表假装兼容。
 *    拿到真实表后只改 bt_gtouch_tab.c 一个文件即可 (并把 valid 置 true)。
 *
 *  ⚠ 协议未定义的部分 (按现有资料推断, 已在实现处逐条标注):
 *    · MAC 取 bda[4]/bda[5] 作为 m4/m5 ("MAC 后两字节");
 *    · 20 字节密文里前 16 字节参与解密, 后 4 字节仅用于推导 a/b;
 *    · 摇杆中立值 0x80、值域 0..255、死区 36 (资料参考 30~40), 按主轴出方向;
 *    · 方向码 1..8 为八向, 斜向沿用上一个正方向 (只输出四向, 供模拟器用);
 *    · 按键掩码是 24 位: byte8 = bit0..7, byte9 = bit8..15, byte11 = bit16..23
 *      (byte10 是方向码, 所以第三段后移一位)。
 */

/* 密文长度 / 明文长度 / 查表长度 (与群友资料一致) */
#define GTOUCH_CRYPT_LEN   20
#define GTOUCH_PLAIN_LEN   16
#define GTOUCH_TAB_LEN     512

/* 输入帧标记: 解密后 plain[0]==0xA1 && plain[1]==0xC4 才是按键帧 */
#define GTOUCH_FRAME_MARK0 0xA1
#define GTOUCH_FRAME_MARK1 0xC4

/*
 * 物理按钮索引 (bt_map 的按钮位图 bit 号, 也是 phys_t 的 P_BTN_(n+1))
 * 取值刻意与默认映射表对齐, 让 G-Touch 连上就能用, 不必先做一次映射:
 *   默认映射 确定=P_BTN_1(0) 返回=P_BTN_2(1) 退出=P_BTN_7(6)
 *            收藏=P_BTN_8(7) Select=P_BTN_9(8) Start=P_BTN_10(9)
 * L2/R2 不占按钮位 —— 它们走扳机通路 (bt_map 的 P_TRIG_L/R), 与 HID 手柄一致。
 */
enum {
    GTOUCH_IDX_A      = 0,   /* 0x000001 */
    GTOUCH_IDX_B      = 1,   /* 0x000002 */
    GTOUCH_IDX_L1     = 2,   /* 0x000200 */
    GTOUCH_IDX_R1     = 3,   /* 0x000800 */
    GTOUCH_IDX_HOME   = 6,   /* 0x000040 */
    GTOUCH_IDX_X      = 7,   /* 0x000080 */
    GTOUCH_IDX_SELECT = 8,   /* 0x000008 */
    GTOUCH_IDX_START  = 9,   /* 0x000010 */
    GTOUCH_IDX_Y      = 10,  /* 0x000100 */
};

/* 一帧解析结果 (物理语义) */
typedef struct {
    uint32_t buttons;    /* 物理按钮位图 (bit = GTOUCH_IDX_xxx) */
    uint8_t  dir_code;   /* 原始方向码 0..8 (0=松开), 仅诊断用 */
    bool     dpad_valid; /* 本帧方向码有效 (非 0) */
} gtouch_frame_t;

/* 512 字节查表 + 它是否可信 (真实表未到位时必须为 false) */
extern const uint8_t gtouch_tab[GTOUCH_TAB_LEN];
extern const bool    gtouch_tab_valid;

/* 查表是否可用 (缺表时整个解密通路关闭, 不会拿全 0 表当"能解") */
bool gtouch_proto_ready(void);

/*
 * 解密 + 过滤 + 解析。返回 true 表示这是一帧合法输入帧, *out / *pad 已填好。
 * 非 A1 C4 帧、长度不足、缺查表 ⇒ 返回 false (调用方静默丢弃即可, 不要当错误刷日志)。
 */
bool gtouch_proto_decode(const uint8_t *in, uint16_t len, const uint8_t mac[6],
                         gtouch_frame_t *out, bt_pad_frame_t *pad);

/* 断连 / 换设备时复位内部状态 (斜向沿用的"上一个正方向") */
void gtouch_proto_reset(void);

#ifdef __cplusplus
}
#endif

#endif /* BT_GTOUCH_PROTO_H */
