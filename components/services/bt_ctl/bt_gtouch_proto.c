/*
 *  GameSir G-Touch 私有协议 —— 解密 / 帧过滤 / 字段解析
 *  ===========================================================================
 *  群友给的算法 (逐字实现, 不做任何"优化"):
 *
 *      a = ((p[18] - m5) & 0xFF) ^ m4;
 *      b = ((p[19] - m5) & 0xFF) ^ m4;
 *      for (i = 0; i < 16; i++)
 *          plain[i] = ((p[i] - tab[(a + i) & 0xFF]) & 0xFF) ^ tab[(b + i) & 0xFF];
 *
 *  说明:
 *    · p 是通知特征收到的 20 字节密文, plain 是 16 字节明文;
 *    · m4 / m5 是"MAC 后两字节" ⇒ 这里取 bda[4] / bda[5];
 *    · 索引 (a+i)&0xFF 只能落在 0..255, 512 字节表的后一半按资料要求保留但取不到,
 *      这一点在本实现里如实保留 (不擅自改成 &0x1FF, 那会改变解密结果);
 *    · 只有 plain[0]==0xA1 && plain[1]==0xC4 才是按键输入帧, 其余全是状态包/无效帧。
 *
 *  ⚠ 表缺失时 (gtouch_tab_valid == false) 整个函数直接返回 false —— 不伪造。
 */

#include <string.h>
#include "esp_log.h"
#include "bt_gtouch_proto.h"

static const char *TAG = "gt-proto";

/* 摇杆: 中立 0x80, 值域 0..255, 死区 36 (群友资料参考 30~40) */
#define GT_STICK_CENTER   128
#define GT_STICK_DEAD     36
#define GT_STICK_MAX      127          /* 单侧最大偏移量 */
#define GT_HAT_MIN        96           /* 出方向所需的最小归一化幅度 (-512..511) */

/* 输出范围与 bt_map 的归一化刻度一致: -512..511, 0 = 中 */
#define GT_AXIS_FULL      512

/* 斜向沿用的"上一个正方向" (0上 2右 4下 6左; 8=无) */
static uint8_t s_last_cardinal = 8;

void gtouch_proto_reset(void)
{
    s_last_cardinal = 8;
}

bool gtouch_proto_ready(void)
{
    return gtouch_tab_valid;
}

/* 0..255 原始轴 → -512..511 (0 = 中) */
static int16_t stick_norm(uint8_t raw)
{
    int d = (int)raw - GT_STICK_CENTER;
    if (d > -GT_STICK_DEAD && d < GT_STICK_DEAD) return 0;
    /* 先去死区, 再把剩下的行程线性拉到满量程 —— 死区外的中点不会突然跳一大格 */
    d += (d > 0) ? -GT_STICK_DEAD : GT_STICK_DEAD;
    int v = d * GT_AXIS_FULL / (GT_STICK_MAX - GT_STICK_DEAD);
    if (v >  GT_AXIS_FULL - 1) v =  GT_AXIS_FULL - 1;
    if (v < -GT_AXIS_FULL)     v = -GT_AXIS_FULL;
    return (int16_t)v;
}

/* 方向码 (1上 2右上 3右 4右下 5下 6左下 7左 8左上 0松开) → 八向 hat
 * 斜向按"沿用上一个正方向"折算: 模拟器只认四向, 同时给两个方向会抖。 */
static uint8_t dir_code_to_hat(uint8_t code)
{
    static const uint8_t k_hat[9] = { 8, 0, 1, 2, 3, 4, 5, 6, 7 };
    if (code > 8) return 8;
    uint8_t h = k_hat[code];
    if (h == 8) return 8;
    if (h & 1) {                                  /* 斜向 (1/3/5/7) */
        uint8_t a = (uint8_t)((h + 7) & 7);        /* 逆时针侧正方向 */
        uint8_t b = (uint8_t)((h + 1) & 7);        /* 顺时针侧正方向 */
        if (s_last_cardinal == a || s_last_cardinal == b) return s_last_cardinal;
        return a;                                  /* 没有历史: 取逆时针侧, 行为确定可复现 */
    }
    s_last_cardinal = h;
    return h;
}

/* 左摇杆主轴向 → 四向 hat (与 HID 手柄"十字优先, 否则摇杆"的合成规则一致) */
static uint8_t stick_to_hat(int ax, int ay)
{
    int adx = ax < 0 ? -ax : ax;
    int ady = ay < 0 ? -ay : ay;
    if (adx < GT_HAT_MIN && ady < GT_HAT_MIN) return 8;
    if (adx >= ady) return (ax > 0) ? 2 : 6;      /* 右 / 左 */
    return (ay < 0) ? 0 : 4;                      /* 上 / 下 */
}

bool gtouch_proto_decode(const uint8_t *in, uint16_t len, const uint8_t mac[6],
                         gtouch_frame_t *out, bt_pad_frame_t *pad)
{
    static bool s_warned;
    if (!in || !mac || !out || !pad) return false;
    if (len < GTOUCH_CRYPT_LEN) return false;
    if (!gtouch_tab_valid) {
        /* 每台设备只提示一次: 这条日志本身就是"必须补齐表"的现场证据 */
        if (!s_warned) {
            s_warned = true;
            ESP_LOGW(TAG, "512 字节解密表缺失 (bt_gtouch_tab.c) ⇒ 私有帧无法解析, "
                          "G-Touch 输入通路保持关闭");
        }
        return false;
    }

    const uint8_t m4 = mac[4];
    const uint8_t m5 = mac[5];
    const uint8_t a = (uint8_t)(((in[18] - m5) & 0xFF) ^ m4);
    const uint8_t b = (uint8_t)(((in[19] - m5) & 0xFF) ^ m4);

    uint8_t plain[GTOUCH_PLAIN_LEN];
    for (int i = 0; i < GTOUCH_PLAIN_LEN; i++) {
        plain[i] = (uint8_t)(((in[i] - gtouch_tab[(a + i) & 0xFF]) & 0xFF) ^
                             gtouch_tab[(b + i) & 0xFF]);
    }

    /* 只认 A1 C4 输入帧: 状态包 / 心跳包在这里被挡掉, 不会变成"周期性误操作" */
    if (plain[0] != GTOUCH_FRAME_MARK0 || plain[1] != GTOUCH_FRAME_MARK1) return false;

    memset(out, 0, sizeof(*out));
    memset(pad, 0, sizeof(*pad));

    /* ---- 按键掩码: byte8 (bit0..7) + byte9 (bit8..15) + byte11 (bit16..23) ----
     * byte10 是方向码, 所以第三段从 byte11 起 (资料里写的就是 8/9/11)。 */
    const uint32_t mask = (uint32_t)plain[8] |
                          ((uint32_t)plain[9]  << 8) |
                          ((uint32_t)plain[11] << 16);

    uint32_t btns = 0;
    if (mask & 0x000001u) btns |= 1u << GTOUCH_IDX_A;
    if (mask & 0x000002u) btns |= 1u << GTOUCH_IDX_B;
    if (mask & 0x000008u) btns |= 1u << GTOUCH_IDX_SELECT;
    if (mask & 0x000010u) btns |= 1u << GTOUCH_IDX_START;
    if (mask & 0x000040u) btns |= 1u << GTOUCH_IDX_HOME;
    if (mask & 0x000080u) btns |= 1u << GTOUCH_IDX_X;
    if (mask & 0x000100u) btns |= 1u << GTOUCH_IDX_Y;
    if (mask & 0x000200u) btns |= 1u << GTOUCH_IDX_L1;
    if (mask & 0x000800u) btns |= 1u << GTOUCH_IDX_R1;
    out->buttons = btns;

    /* ---- 摇杆: byte2/3 = 左 Y/X, byte4/5 = 右 Y/X ----
     * 假设原始值 0 = 上/左 (HID 常规), 0x80 = 中。若实测上下反了,
     * 把 axis_y / axis_ry 的负号去掉即可 —— 除此之外不需要改任何逻辑。 */
    const int16_t lx =  stick_norm(plain[3]);
    const int16_t ly = (int16_t)-stick_norm(plain[2]);
    const int16_t rx =  stick_norm(plain[5]);
    const int16_t ry = (int16_t)-stick_norm(plain[4]);

    pad->axis_x  = lx;
    pad->axis_y  = ly;
    pad->axis_rx = rx;
    pad->axis_ry = ry;
    pad->have_axes  = true;      /* G-Touch 帧里两个摇杆永远存在 */
    pad->have_right = true;

    /* ---- 方向: 方向码优先, 没有方向码才回落到左摇杆 ----
     * (与 HID 手柄的合成规则一致: 十字键非空时不看摇杆) */
    out->dir_code  = plain[10];
    out->dpad_valid = (plain[10] != 0);
    uint8_t hat = dir_code_to_hat(plain[10]);
    if (hat == 8) hat = stick_to_hat(lx, ly);
    pad->hat = hat;

    /* ---- L2 / R2: 资料里只有数字位, 没有模拟行程 ⇒ 折成 0/255 ----
     * 走扳机通路而不是按钮位: 这样映射向导能捕到 LT/RT, 与 HID 手柄一致。 */
    pad->trig_l_kind = BT_TRIG_DIGITAL;
    pad->trig_r_kind = BT_TRIG_DIGITAL;
    pad->trig_l = (mask & 0x000400u) ? 255 : 0;
    pad->trig_r = (mask & 0x001000u) ? 255 : 0;

    return true;
}
