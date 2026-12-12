/*
 *  bt_map.c - 通用 HID 解码层 (2026-11-30 重写)
 *  ---------------------------------------------------------------------------
 *  设计基线仍是 Bluepad32 的"纯描述符解码"路线 (不用差分基线, 不做品牌硬编码),
 *  但补掉了上一版四个真实缺陷:
 *
 *    ① 只吃第一份 report map  ⇒ 复合设备 (键盘+手柄、鼠标+手柄) 的手柄部分整体失效。
 *       现在: 多份 map 各占一个 slot, 逐份解析; 纯键盘 slot 被标记并拒绝喂帧。
 *    ② report_id==0 被当通配符 ⇒ 非合规描述符会读到别的报告的数据。
 *       现在: 每个 (slot, report_id) 记录**报告长度**, 喂帧先按 (长度, rid) 选 slot,
 *             只解码该 slot 的字段 —— 数据在结构上隔离, 不会串。
 *    ③ 右摇杆/模拟扳机解出来就丢 (frame 字段无人用) ⇒ LT/RT、RX/RY 等于不存在。
 *       现在: 轴角色由描述符裁决 (有符号=归中摇杆; 0..N 单向=行程轴), 归一化后
 *             进入 frame; 扳机另给数字折算, 可被映射捕获。
 *    ④ HAT 靠"取值个数 <=5 就 4 向"猜, 且 8 向阈值写死 8。
 *       现在: 按 Logical Min/Max 声明判断 4 向 / 8 向 / 空值, 越界值一律当"空"。
 *
 *  ⛔ 本层不做用户映射 (哪个键当"确定"在 bt_manager.c), 也不改任何菜单手感参数:
 *     左摇杆的校准阈值公式与物理门槛与上一版等价 (见 calibrate 段注释)。
 */

#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>

#ifndef BTMAP_HOST
#include "esp_log.h"
#endif
#include "bt_map.h"
#include "bt_hid_desc.h"

#ifdef BTMAP_HOST
#define BT_TAG "bt_map[host]"
#define BT_LOGI(...) printf(__VA_ARGS__); printf("\n")
#define BT_LOGE(...) fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n")
#define BT_LOGW(...) printf(__VA_ARGS__); printf("\n")
#else
static const char *TAG = "bt_map";
#define BT_LOGI(...) ESP_LOGI(TAG, __VA_ARGS__)
#define BT_LOGE(...) ESP_LOGD(TAG, __VA_ARGS__)
#define BT_LOGW(...) ESP_LOGD(TAG, __VA_ARGS__)
#endif

/* ========================================================================
 *  标准 HID Usage (权威常量)
 * ======================================================================== */
#define USAGE_PAGE_GENERIC_DESKTOP  0x01
#define USAGE_PAGE_BUTTON           0x09
#define USAGE_GEN_X                 0x30
#define USAGE_GEN_Y                 0x31
#define USAGE_GEN_Z                 0x32
#define USAGE_GEN_RX                0x33
#define USAGE_GEN_RY                0x34
#define USAGE_GEN_RZ                0x35
#define USAGE_GEN_HAT_SWITCH        0x39

/* 未定义 report id (描述符里没出现 ReportID 项) */
#define HID_RPTID_UNDEF 0xFFFF

/* ---- 容量上限 (全部放 PSRAM, 不占内部 SRAM) ----
 * 192 个字段: 覆盖"键盘(6 键+修饰+LED) + 消费类 + 手柄(轴/十字/20 键)"这类复合描述符;
 * 旧上限 128 会在这种设备上截断尾部按钮, 表现为"后面的键映射不到"。 */
#define MAP_MAX_CAPS   192
#define MAP_MAX_SLOTS  6      /* 一份设备最多几份 report map */
#define MAP_MAX_RPTS   20     /* (slot, report_id) 组合上限 */

/* 轴角色 (由描述符裁决, 不再靠"是否存在 RX/RY"这种单条规则) */
enum {
    ROLE_NONE = 0,
    ROLE_LX, ROLE_LY,     /* 左摇杆 */
    ROLE_RX, ROLE_RY,     /* 右摇杆 */
    ROLE_LT, ROLE_RT,     /* 左/右扳机 */
};

/* 描述符项统一用 bt_hid_desc.h 的 bt_hid_item_t / bt_hid_item_next()。
 * 之前这里有一份独立实现, 与 bt_hid_desc.c 的长项/扩展 Usage 处理各写各的 ——
 * 两处重复语法解析本身就是兼容性 bug 的来源。 */

/* 解析出的字段 */
typedef struct {
    uint8_t  slot;         /* 属于哪份 report map */
    uint8_t  report_id;
    uint16_t usage_page;
    uint16_t usage;
    uint16_t bit_pos;      /* 报告数据内的位偏移 (不含 Report ID 字节) */
    uint8_t  bit_size;
    int32_t  log_min;
    int32_t  log_max;
    uint8_t  type;         /* 0=other 1=axis 2=hat 3=button */
    uint8_t  role;         /* ROLE_* (仅 type==1 有意义) */
} map_cap_t;

/* (slot, report_id) → 报告数据长度(字节, 不含 Report ID) */
typedef struct {
    uint8_t  slot;
    uint8_t  rid;
    uint16_t len;
} map_rpt_t;

static EXT_RAM_BSS_ATTR map_cap_t s_caps[MAP_MAX_CAPS];
static int s_cap_count = 0;

static EXT_RAM_BSS_ATTR map_rpt_t s_rpt[MAP_MAX_RPTS];
static int s_rpt_n = 0;

/* 每份 map 里"每个 Report ID 的整份报告位宽" (含常量填充位)。
 * 报告长度必须按这个算, 不能只看数据字段的末尾: 很多描述符最后还有 1 字节
 * 常量填充 (95 01 75 08 81 01), 只看字段会少算一字节 ⇒ 长度匹配失败。 */
static EXT_RAM_BSS_ATTR uint8_t  s_tot_rid[MAP_MAX_SLOTS][8];
static EXT_RAM_BSS_ATTR uint16_t s_tot_bits[MAP_MAX_SLOTS][8];
static EXT_RAM_BSS_ATTR uint8_t  s_tot_n[MAP_MAX_SLOTS];

static uint8_t s_slot_n = 0;
static uint8_t s_slot_kbd[MAP_MAX_SLOTS];    /* 1 = 该 slot 是纯键盘 (手柄通路拒绝) */
static uint8_t s_slot_kbd_rid[MAP_MAX_SLOTS];/* 该 slot 的键盘报告 Report ID */
static uint8_t s_slot_kbd_len[MAP_MAX_SLOTS];/* 该 slot 的键盘报告长度 (0=未知) */
/* 纯鼠标 / 其它明确不是手柄的 map。旧实现会把鼠标 X/Y (0x30/0x31) 解成左摇杆,
 * 于是鼠标也被 report 成"已连接手柄"。这类 slot 在结构上拒绝, 不进解码。 */
static uint8_t s_slot_nonpad[MAP_MAX_SLOTS];
static bool    s_pad_slot_seen = false;      /* 至少有一份解出字段的手柄 map */
static bool    s_pad_kind_seen = false;      /* 描述符明确声明过手柄功能 (即使字段没解出来) */
static bool    s_maps_ready = false;
#define MAP_SHAPE_MAX 8

/* 当前帧状态 */
static uint8_t  s_virtual_buttons[4] = {0};       /* 物理按钮位图 (32 位) */

/* 数字方向按键: 每位方向独立, 只在上升沿上报一次, 回中即全部解锁 */
static uint8_t  s_dir_down = 0;
static uint8_t  s_dir_prev = 0;

static uint8_t  s_pad_hat_state = 8;
static int      s_pad_axis_raw[BT_AXIS_MAX] = {0};

static bt_pad_frame_t s_last_frame;               /* 最近一帧 (统一输入层取用) */

/* 扳机数字边沿 (供映射捕获: 模拟扳机也能被当成一个"键") */
static uint8_t  s_trig_prev[2] = {0};

/* 按钮边沿探测 (32 位: 4 字节位图) */
static uint32_t s_prev_buttons = 0;
static uint8_t  s_prev_hat = 8;

/* hat 值 → 4 个方向位 (上/下/左/右) */
static uint8_t hat_to_dir_bits(uint8_t hat)
{
    uint8_t bits = 0;
    if (hat == 8) return 0;
    if (hat == 0 || hat == 1 || hat == 7) bits |= (1u << 0);   /* 上 */
    if (hat == 4 || hat == 3 || hat == 5) bits |= (1u << 2);   /* 下 */
    if (hat == 6 || hat == 7 || hat == 5) bits |= (1u << 3);   /* 左 */
    if (hat == 2 || hat == 1 || hat == 3) bits |= (1u << 1);   /* 右 */
    return bits;
}

/* 摇杆中心是否已采 */
static bool s_calibrated = false;

/* ---- 左摇杆自动校准 (只服务"方向合成", 不改原始轴值) ---- */
static bool  s_axis_cal_done = false;
static int   s_axis_center[2] = {0, 0};
static int   s_axis_thr = 40;             /* 归一化 -512..511 刻度下的死区阈值
                                           * ⚠ 与上一版**完全一致** (40 / 60..400 / 220):
                                           *   本层归一化刻度没有变 (旧版也是 centered*512/range),
                                           *   这些数值直接沿用, 菜单方向手感不受影响。 */
static int   s_cal_min[2], s_cal_max[2];
static int   s_cal_frames = 0;

/* 右摇杆"是否有动作"的固定死区 (纯数值输出, 不做方向合成)。
 * 旧版 bt_map_axis_active() 对**所有**轴统一用一个 120 的死区, 连 0..255 的扳机也被
 * 套上同一个数 (扳机永远算"有动作"); 这里按轴分开, 左摇杆走校准阈值, 右摇杆走这个,
 * 扳机走 BT_TRIG_DIGITAL_THRESHOLD。左摇杆的判定数值未变。 */
static const int k_axis_dead_r = 96;

/* ---------------- L1: 描述符字段解析 ---------------- */

/* HID LogicalMaximum 的符号位特例: min>=0 时 1 字节 0xFF = +255 而不是 -1。
 * 不能一概按有符号解释, 否则 0..255 的摇杆/扳机会被判成"负量程"。 */
static int32_t logical_max_value(const bt_hid_item_t *it, int32_t log_min)
{
    if (it->value >= 0 || log_min < 0 || it->data_size == 0 || it->data_size >= 4)
        return it->value;
    uint32_t mask = (1u << (it->data_size * 8)) - 1u;
    return (int32_t)((uint32_t)it->value & mask);
}

/* 记录某份 map 里 (report_id → 整份报告位宽) */
static void tot_update(uint8_t slot, uint8_t rid, uint16_t bits)
{
    uint8_t n = s_tot_n[slot];
    for (uint8_t i = 0; i < n; i++) {
        if (s_tot_rid[slot][i] == rid) {
            if (bits > s_tot_bits[slot][i]) s_tot_bits[slot][i] = bits;
            return;
        }
    }
    if (n < 8) {
        s_tot_rid[slot][n]  = rid;
        s_tot_bits[slot][n] = bits;
        s_tot_n[slot] = (uint8_t)(n + 1);
    }
}

/*
 * 解析一份 descriptor, **追加**到 s_caps. 语义对齐全仓既有实现 + BTstack:
 *  - 全局项: UsagePage / LogicalMin / Max / ReportSize / ReportID / ReportCount
 *  - 局部项: Usage / UsageMinimum / UsageMaximum (下一个主项前有效)
 *  - 主项 Input: 常量位只推进位游标; 变长数组按 count 逐字段生成, usage 用
 *    局部列表(逐元素)或范围(逐 k); report id 变化时位游标归零。
 */
static void parse_descriptor(const uint8_t *desc, uint16_t len, uint8_t slot)
{
    uint16_t g_page = 0;
    int32_t  g_lmin = 0, g_lmax = 0;
    uint16_t g_size = 0, g_count = 0;
    uint16_t g_rptid = HID_RPTID_UNDEF;
    uint16_t rpt_bit = 0;

    /* HID Global Push/Pop (HID 1.11 §6.2.2.8). 旧实现直接忽略这两个主项,
     * 描述符一旦用 Push 临时改 Report Size/Usage Page 再 Pop 回来, 后面全部字段
     * 的位偏移和用途都会错 —— 表现为"部分按键映射不到"。 */
    struct {
        uint16_t page, size, count, rptid;
        int32_t lmin, lmax;
    } gstack[4];
    int gsp = 0;

    uint32_t loc_usages[96];
    int      loc_n = 0;
    uint32_t l_min = 0, l_max = 0;
    bool     l_has_min = false, l_has_max = false;

    /* 复合设备里鼠标 X/Y 也是 0x30/0x31、鼠标按钮也是 page 0x09。不区分集合
     * 就会把鼠标字段当手柄左摇杆 (尤其鼠标集合排在手柄集合前面时)。这里只记
     * "当前是否在鼠标应用集合内", 不复制完整的集合语义。 */
    uint8_t  coll_mouse[8];
    int      coll_sp = 0;

    uint16_t pos = 0;
    while (pos < len) {
        bt_hid_item_t it;
        int used = bt_hid_item_next(&desc[pos], (uint16_t)(len - pos), &it);
        if (used <= 0) break;
        pos = (uint16_t)(pos + used);
        if (it.is_long) continue;                /* 厂商长项: 整段跳过, 不影响字段解析 */

        if (it.type == 1) {                      /* global */
            switch (it.tag) {
            case 0: g_page = (uint16_t)it.value; break;
            case 1: g_lmin = it.value; break;
            case 2: g_lmax = logical_max_value(&it, g_lmin); break;
            case 7: g_size = (uint16_t)it.value; break;
            case 8:
                if (g_rptid != (uint16_t)(it.value & 0xFFu)) {
                    g_rptid = (uint16_t)(it.value & 0xFFu);
                    rpt_bit = 0;                 /* 换 report id: 位游标归零 */
                }
                break;
            case 9: g_count = (uint16_t)it.value; break;
            case 10:                             /* Push */
                if (gsp < 4) {
                    gstack[gsp].page = g_page; gstack[gsp].size = g_size;
                    gstack[gsp].count = g_count; gstack[gsp].rptid = g_rptid;
                    gstack[gsp].lmin = g_lmin; gstack[gsp].lmax = g_lmax;
                    gsp++;
                }
                break;
            case 11:                             /* Pop */
                if (gsp > 0) {
                    gsp--;
                    g_page = gstack[gsp].page; g_size = gstack[gsp].size;
                    g_count = gstack[gsp].count;
                    if (g_rptid != gstack[gsp].rptid) {
                        g_rptid = gstack[gsp].rptid;
                        rpt_bit = 0;
                    }
                    g_lmin = gstack[gsp].lmin; g_lmax = gstack[gsp].lmax;
                }
                break;
            default: break;                      /* Physical/Unit 等: 不用 */
            }
        } else if (it.type == 2) {               /* local */
            switch (it.tag) {
            case 0: if (loc_n < 96) loc_usages[loc_n++] = (uint32_t)it.value; break;
            case 1: l_min = (uint32_t)it.value; l_has_min = true; break;
            case 2: l_max = (uint32_t)it.value; l_has_max = true; break;
            default: break;
            }
        } else if (it.type == 0) {               /* main */
            if (it.tag == 0x0A) {                /* Collection: 记录是否在鼠标应用内 */
                bool app = ((it.value & 0xFFu) == 0x01u);
                uint16_t cp = g_page, cu = 0;
                if (loc_n > 0) {
                    uint32_t uv = (uint32_t)loc_usages[0];
                    cp = (uint16_t)(uv >> 16) ? (uint16_t)(uv >> 16) : g_page;
                    cu = (uint16_t)(uv & 0xFFFFu);
                }
                bool m = (coll_sp > 0 && coll_mouse[coll_sp - 1]) ||
                         (app && cp == USAGE_PAGE_GENERIC_DESKTOP && cu == 0x02);
                if (coll_sp < 8) coll_mouse[coll_sp++] = m ? 1 : 0;
            } else if (it.tag == 0x0C) {         /* EndCollection */
                if (coll_sp > 0) coll_sp--;
            } else if (it.tag == 8) {            /* Input */
                /* 畸形描述符防御: 旧代码把 uint16 的 size/count 强转 int16, 值 >32767
                 * 会变成负数, 再乘进 uint16 位游标就得到了完全错误的报告长度。 */
                uint32_t size  = g_size  ? g_size  : 8;
                uint32_t count = g_count ? g_count : 1;
                if (size  > 64)  size  = 64;      /* 超过 64 bit 的字段只占位不解 */
                if (count > 512) count = 512;
                uint32_t flags = (uint32_t)it.value;
                bool is_const = (flags & 0x01u) != 0;
                bool is_var   = (flags & 0x02u) != 0;

                if (!is_const && is_var && size > 0 && size <= 32) {
                    for (uint32_t k = 0; k < count; k++) {
                        if (s_cap_count >= MAP_MAX_CAPS) {
                            BT_LOGW("描述符字段超上限 %d, 尾部字段被丢", MAP_MAX_CAPS);
                            break;
                        }
                        uint32_t uv;
                        if (loc_n > 0) {
                            uv = loc_usages[(k < (uint32_t)loc_n) ? k : (uint32_t)(loc_n - 1)];
                        } else if (l_has_min && l_has_max) {
                            uv = l_min + k;
                        } else {
                            uv = 0;              /* 无 usage: type=0, 不参与任何解码 */
                        }
                        map_cap_t *c = &s_caps[s_cap_count++];
                        memset(c, 0, sizeof(*c));
                        c->slot = slot;
                        c->report_id = (uint8_t)(g_rptid == HID_RPTID_UNDEF ? 0 : g_rptid);
                        uint16_t ext_page = (uint16_t)(uv >> 16);
                        c->usage_page = ext_page ? ext_page : g_page;
                        c->usage   = (uint16_t)(uv & 0xFFFFu);
                        c->bit_pos = (uint16_t)(rpt_bit + (uint16_t)(k * size));
                        c->bit_size = (uint8_t)size;
                        c->log_min = g_lmin;
                        c->log_max = g_lmax;

                        bool in_mouse = (coll_sp > 0 && coll_mouse[coll_sp - 1]);
                        if (!in_mouse && c->usage_page == USAGE_PAGE_GENERIC_DESKTOP) {
                            if (c->usage >= USAGE_GEN_X && c->usage <= USAGE_GEN_HAT_SWITCH)
                                c->type = (c->usage == USAGE_GEN_HAT_SWITCH) ? 2 : 1;
                        } else if (!in_mouse && c->usage_page == USAGE_PAGE_BUTTON) {
                            c->type = 3;
                        }
                        /* 鼠标集合里的字段仍占报告位宽, 但 type=0 不参与任何手柄解码 */
                    }
                }
                /* 位游标推进: 常量填充 / 超宽字段也要占满真实位数, 否则后续字段全错位 */
                {
                    uint32_t add = size * count;
                    uint32_t next = (uint32_t)rpt_bit + add;
                    rpt_bit = (uint16_t)(next > 4096u ? 4096u : next);
                }
                /* 整份报告位宽 (含常量填充) 按 rid 记录, 供报告长度匹配用 */
                tot_update(slot, (uint8_t)(g_rptid == HID_RPTID_UNDEF ? 0 : g_rptid), rpt_bit);
                /* 局部项在下一个主项前失效 */
                loc_n = 0; l_has_min = l_has_max = false; l_min = l_max = 0;
            } else {
                /* Collection(10)/EndCollection(12)/Output(9)/Feature(11): 清局部项 */
                loc_n = 0; l_has_min = l_has_max = false; l_min = l_max = 0;
            }
        }
    }
}

/* ========================================================================
 *  L2: 轴角色裁决 (依据描述符声明, 不认型号)
 * ======================================================================== */

/*
 * 该轴是否"以中位为 0 的摇杆"?
 *   · Logical Min < 0  ⇒ 有符号轴, 天然归中 (绝大多数摇杆);
 *   · Min == 0 且 Max ≤ 255 ⇒ 8 位无符号归中轴 (0..255 / 0..127 等);
 *   · 其余 (0..1023 / 0..65535 这类单向满量程) ⇒ 视为行程轴 (扳机/油门)。
 * 这条判据只用到描述符自身声明, 因此对任何品牌都成立; 判不出来就不给角色,
 * 原始值仍留在 frame.raw_z / raw_rz 里供诊断, 不做猜测映射。
 */
static bool axis_is_centered(const map_cap_t *c)
{
    if (c->log_min < 0) return true;
    if (c->log_max <= 0) return false;
    return c->log_max <= 255;
}

/* 三态判据: 描述符没声明有效 LogicalMin/Max 时**不做任何角色裁决**。
 * 旧实现把 log_max<=0 一律判成"单向行程轴" ⇒ 未声明量程的 Z/RZ 会被当成扳机,
 * 这与"识别不出就保留原始信息"的要求相反。 */
static bool axis_logical_known(const map_cap_t *c)
{
    return c->log_max > c->log_min;
}

static void classify_slot(uint8_t slot, int cap_from)
{
    map_cap_t *x = NULL, *y = NULL, *z = NULL;
    map_cap_t *rx = NULL, *ry = NULL, *rz = NULL;

    for (int i = cap_from; i < s_cap_count; i++) {
        map_cap_t *c = &s_caps[i];
        if (c->slot != slot || c->type != 1) continue;
        switch (c->usage) {
        case USAGE_GEN_X:  if (!x)  x  = c; break;
        case USAGE_GEN_Y:  if (!y)  y  = c; break;
        case USAGE_GEN_Z:  if (!z)  z  = c; break;
        case USAGE_GEN_RX: if (!rx) rx = c; break;
        case USAGE_GEN_RY: if (!ry) ry = c; break;
        case USAGE_GEN_RZ: if (!rz) rz = c; break;
        default: break;
        }
    }

    /* 左右摇杆的主副轴先定死 */
    if (x)  x->role  = ROLE_LX;
    if (y)  y->role  = ROLE_LY;

    if (rx && ry) {
        /* 已经有独立的右摇杆轴 ⇒ Z/RZ 是扳机 (Xbox 系布局), 但仍要求量程声明有效 */
        rx->role = ROLE_RX;
        ry->role = ROLE_RY;
        if (z  && axis_logical_known(z))  z->role  = ROLE_LT;
        if (rz && axis_logical_known(rz)) rz->role = ROLE_RT;
        return;
    }

    /* 没有 RX/RY: Z/RZ 只能是"右摇杆"或"扳机", 由归中性一对一裁决 */
    if (z && rz) {
        bool kz  = axis_logical_known(z);
        bool krz = axis_logical_known(rz);
        if (!kz || !krz) {
            /* 任一支量程未知 ⇒ 无法成对裁决, 两支都只留 raw_z/raw_rz */
            return;
        }
        bool cz  = axis_is_centered(z);
        bool crz = axis_is_centered(rz);
        if (cz && crz) {
            /* 两支都归中 ⇒ 右摇杆 (廉价手柄常见: X/Y/Z/RZ 四轴) */
            z->role  = ROLE_RX;
            rz->role = ROLE_RY;
        } else if (!cz && !crz) {
            /* 两支都单向 ⇒ 左右扳机 */
            z->role  = ROLE_LT;
            rz->role = ROLE_RT;
        } else {
            /* 一支归中一支单向: 只有单向那支能确定是扳机; 归中那支没有配对轴,
             * 不猜成"半个右摇杆" —— 只保留原始值。 */
            if (!cz) z->role  = ROLE_LT;
            if (!crz) rz->role = ROLE_RT;
        }
        return;
    }

    /* 只有一支: 单向且量程已知 ⇒ 扳机; 归中或未知 ⇒ 保留原始值不下结论 */
    if (z  && axis_logical_known(z)  && !axis_is_centered(z))  z->role  = ROLE_LT;
    if (rz && axis_logical_known(rz) && !axis_is_centered(rz)) rz->role = ROLE_RT;
}

/* 统计 (slot, report_id) → 报告长度 */
static void build_rpt_table(uint8_t slot, int cap_from, int cap_to)
{
    for (int c = cap_from; c < cap_to; c++) {
        const map_cap_t *cp = &s_caps[c];
        if (cp->slot != slot) continue;
        uint8_t rid = cp->report_id;
        uint16_t bits = (uint16_t)(cp->bit_pos + cp->bit_size);
        uint16_t bytes = (uint16_t)((bits + 7) / 8);

        int found = -1;
        for (int i = 0; i < s_rpt_n; i++) {
            if (s_rpt[i].slot == slot && s_rpt[i].rid == rid) { found = i; break; }
        }
        if (found < 0) {
            if (s_rpt_n >= MAP_MAX_RPTS) continue;
            found = s_rpt_n++;
            s_rpt[found].slot = slot;
            s_rpt[found].rid  = rid;
            s_rpt[found].len  = 0;
        }
        if (bytes > s_rpt[found].len) s_rpt[found].len = bytes;
    }

    /* 描述符声明的整份报告长度 (含尾部常量填充位): 取更长的那个 */
    for (uint8_t i = 0; i < s_tot_n[slot]; i++) {
        uint8_t  rid   = s_tot_rid[slot][i];
        uint16_t bytes = (uint16_t)((s_tot_bits[slot][i] + 7) / 8);
        int found = -1;
        for (int j = 0; j < s_rpt_n; j++) {
            if (s_rpt[j].slot == slot && s_rpt[j].rid == rid) { found = j; break; }
        }
        if (found < 0) {
            if (s_rpt_n >= MAP_MAX_RPTS) continue;
            found = s_rpt_n++;
            s_rpt[found].slot = slot;
            s_rpt[found].rid  = rid;
            s_rpt[found].len  = 0;
        }
        if (bytes > s_rpt[found].len) s_rpt[found].len = bytes;
    }
}

/* ========================================================================
 *  L3: 报告读取
 * ======================================================================== */

/*
 * 取 bit 段。旧实现最多读 4 字节, 于是"bit 非对齐 + 32 位字段"时高位被截断;
 * 这里读到 5 字节再整体右移, 覆盖 7+32=39 bit 的最坏情况。
 */
static uint32_t get_bits(const uint8_t *data, uint16_t bit_pos, uint8_t bit_size, uint16_t len)
{
    uint16_t byte = bit_pos >> 3;
    uint8_t bit = bit_pos & 7;
    if (byte >= len) return 0;
    uint64_t val = 0;
    for (int i = 0; i < 5 && (byte + i) < len; i++) {
        val |= ((uint64_t)data[byte + i]) << (8 * i);
    }
    val >>= bit;
    uint64_t mask = (bit_size >= 32) ? 0xFFFFFFFFull : ((1ull << bit_size) - 1ull);
    return (uint32_t)(val & mask);
}

/* 有符号轴: 逻辑范围声明为负时必须做符号扩展, 否则读到的 0..65535 会被当成
 * 全正区间 —— 这是上一版"归一化只有半量程"的根因。 */
static int32_t sign_extend(uint32_t v, uint8_t bits)
{
    if (bits == 0 || bits >= 32) return (int32_t)v;
    uint32_t sign = 1u << (bits - 1);
    if (v & sign) return (int32_t)(v | (~0u << bits));
    return (int32_t)v;
}

/* 轴归一化: 输出 -512..511 (中心 = 0) */
static int32_t process_axis(const map_cap_t *cp, uint32_t raw)
{
    int32_t max = cp->log_max;
    int32_t min = cp->log_min;
    if (max == -1 || max <= min) {                 /* 未声明/非法: 按位宽推无符号满量程 */
        max = (cp->bit_size >= 31) ? 0x7FFFFFFF : (int32_t)((1u << cp->bit_size) - 1u);
        min = 0;
    }
    int32_t val = (cp->log_min < 0) ? sign_extend(raw, cp->bit_size) : (int32_t)raw;
    if (val < min) val = min;
    if (val > max) val = max;

    int32_t range = max - min + 1;
    if (range <= 1) return 0;
    int32_t centered = val - min - range / 2;
    /* centered ∈ [-range/2, range/2] → 乘 1024 得到 -512..511 */
    int32_t out = (int32_t)(((int64_t)centered * 1024) / range);
    if (out < -512) out = -512;
    if (out > 511) out = 511;
    return out;
}

/* 扳机归一化: 0..255 (单向行程; 声明为 1 bit / 0..1 的直接给 0/255) */
static uint8_t process_trigger(const map_cap_t *cp, uint32_t raw)
{
    int32_t max = cp->log_max;
    int32_t min = cp->log_min;
    if (max == -1 || max <= min) {
        max = (cp->bit_size >= 31) ? 0x7FFFFFFF : (int32_t)((1u << cp->bit_size) - 1u);
        min = 0;
    }
    int32_t val = (int32_t)raw;
    if (val < min) val = min;
    if (val > max) val = max;
    int32_t span = max - min;
    if (span <= 0) return 0;
    int32_t out = (int32_t)(((int64_t)(val - min) * 255) / span);
    if (out < 0) out = 0;
    if (out > 255) out = 255;
    return (uint8_t)out;
}

/* ========================================================================
 *  对外接口: 描述符装配
 * ======================================================================== */

void bt_map_maps_reset(void)
{
    s_cap_count = 0;
    s_rpt_n = 0;
    s_slot_n = 0;
    s_maps_ready = false;
    memset(s_slot_kbd, 0, sizeof(s_slot_kbd));
    memset(s_slot_kbd_rid, 0, sizeof(s_slot_kbd_rid));
    memset(s_slot_kbd_len, 0, sizeof(s_slot_kbd_len));
    memset(s_slot_nonpad, 0, sizeof(s_slot_nonpad));
    memset(s_tot_n, 0, sizeof(s_tot_n));
    s_pad_slot_seen = false;
    s_pad_kind_seen = false;
    /* 换设备时把所有输入状态一并清空: 旧版只清字段表, 边沿/轴/扳机快照会残留到
     * 新设备第一帧, 表现为"刚连上就自己动一下"。 */
    s_prev_buttons = 0;
    s_prev_hat = 8;
    s_dir_down = s_dir_prev = 0;
    s_trig_prev[0] = s_trig_prev[1] = 0;
    memset(&s_last_frame, 0, sizeof(s_last_frame));
    s_last_frame.hat = 8;
}

bool bt_map_add_report_map(const uint8_t *desc, uint16_t len)
{
    if (!desc || len == 0) return false;
    if (s_slot_n >= MAP_MAX_SLOTS) {
        BT_LOGW("report map 超上限 %d 份, 忽略多出的描述符", MAP_MAX_SLOTS);
        return false;
    }

    bt_hid_desc_info_t info;
    bt_hid_desc_scan(desc, len, &info);

    uint8_t slot = s_slot_n++;
    /* 纯键盘 map: 标记后不解析字段 ⇒ 手柄通路永远不会吃到键盘报告 */
    bool kbd_only = info.has_keyboard && !info.has_gamepad;
    /* 纯鼠标 map: 鼠标 X/Y 也是 0x30/0x31, 不挡住就会被解成左摇杆 ⇒ 鼠标变成"手柄"。 */
    bool nonpad = info.has_mouse && !info.has_gamepad && !info.has_keyboard;
    s_slot_kbd[slot] = kbd_only ? 1 : 0;
    s_slot_nonpad[slot] = nonpad ? 1 : 0;
    s_slot_kbd_rid[slot] = info.kbd_report_id;
    s_slot_kbd_len[slot] = info.kbd_report_len;

    if (info.has_gamepad) s_pad_kind_seen = true;
    int cap_from = s_cap_count;
    if (!kbd_only && !nonpad) parse_descriptor(desc, len, slot);
    classify_slot(slot, cap_from);
    build_rpt_table(slot, cap_from, s_cap_count);
    if (!kbd_only && !nonpad && s_cap_count > cap_from) s_pad_slot_seen = true;
    s_maps_ready = true;

    BT_LOGI("map[%u]: %u 字段 (kbd=%d pad=%d mouse=%d btn=%u rid=%u kbd_rid=%u/%uB)%s",
            (unsigned)slot, (unsigned)(s_cap_count - cap_from),
            (int)info.has_keyboard, (int)info.has_gamepad, (int)info.has_mouse,
            (unsigned)info.button_count, (unsigned)info.gp_report_id,
            (unsigned)info.kbd_report_id, (unsigned)info.kbd_report_len,
            kbd_only ? " [纯键盘, 不参与手柄解码]" :
            (nonpad ? " [纯鼠标, 不参与手柄解码]" : ""));
    return (s_cap_count - cap_from) > 0;
}

bool bt_map_set_report_map(const uint8_t *desc, uint16_t len)
{
    bt_map_maps_reset();
    bool ok = bt_map_add_report_map(desc, len);
    bt_map_dump_descriptor(desc, len);
    bt_map_dump_caps();
    return ok;
}

bool bt_map_ready(void)
{
    return s_maps_ready;
}

/* 只有描述符**明确**声明为纯键盘/纯鼠标且完全没有手柄线索时才返回 true。
 * 描述符没取到、或字段没解出来但声明过手柄功能时都返回 false —— 不能把真手柄
 * 误判成"未连接"。 */
bool bt_map_is_nonpad_only(void)
{
    return s_slot_n > 0 && !s_pad_slot_seen && !s_pad_kind_seen;
}

/* 导出"手柄报告形状"给键盘通路做反向歧义判定 (由 bt_manager 转交,
 * 不让 bt_kbd 直接依赖 bt_map 的解析表)。返回条数。 */
int bt_map_pad_report_shapes(uint8_t *rids, uint16_t *lens, int max)
{
    int n = 0;
    for (int i = 0; i < s_rpt_n && n < max; i++) {
        if (s_slot_kbd[s_rpt[i].slot] || s_slot_nonpad[s_rpt[i].slot]) continue;
        if (rids)  rids[n]  = s_rpt[i].rid;
        if (lens)  lens[n]  = s_rpt[i].len;
        n++;
    }
    return n;
}

void bt_map_dump_descriptor(const uint8_t *desc, uint16_t len)
{
    if (!desc || len == 0) return;
    BT_LOGI("==== report descriptor hex (%u bytes) ====", len);
    for (uint16_t i = 0; i < len; i += 16) {
        char line[96];
        int o = 0;
        o += snprintf(line + o, sizeof(line) - o, "%04x: ", i);
        for (uint16_t j = 0; j < 16 && (i + j) < len; j++)
            o += snprintf(line + o, sizeof(line) - o, "%02x ", desc[i + j]);
        BT_LOGI("%s", line);
    }
}

void bt_map_dump_caps(void)
{
    BT_LOGI("==== parsed %d fields (%u slots) ====", s_cap_count, (unsigned)s_slot_n);
    for (int i = 0; i < s_cap_count; i++) {
        BT_LOGI("  [%d] slot=%u rid=%u page=0x%02x usage=0x%02x bit=%u sz=%u log[%d..%d] type=%u role=%u",
                i, s_caps[i].slot, s_caps[i].report_id, s_caps[i].usage_page, s_caps[i].usage,
                s_caps[i].bit_pos, s_caps[i].bit_size,
                s_caps[i].log_min, s_caps[i].log_max, s_caps[i].type, s_caps[i].role);
    }
    for (int i = 0; i < s_rpt_n; i++) {
        BT_LOGI("  rpt[%d] slot=%u rid=%u len=%u", i,
                s_rpt[i].slot, s_rpt[i].rid, s_rpt[i].len);
    }
}

/* ========================================================================
 *  对外接口: 状态/边沿
 * ======================================================================== */

void bt_map_poll_reset(void)
{
    s_prev_buttons = 0;
    s_prev_hat = 8;
    /* s_dir_down 必须一起清: 它只在新一帧解码时被覆盖, 若设备恰好在这期间没发报告,
     * 旧的"方向仍按着"配上新清空的 s_dir_prev ⇒ poll_press 会凭空报一个方向边沿,
     * 映射向导就捕获到一个谁也没按的键。 */
    s_dir_down = 0;
    s_dir_prev = 0;
    s_pad_hat_state = 8;
    memset(s_virtual_buttons, 0, sizeof(s_virtual_buttons));
    memset(s_pad_axis_raw, 0, sizeof(s_pad_axis_raw));
    s_trig_prev[0] = s_trig_prev[1] = 0;
    /* 扳机/轴的"按住"判定读的是 s_last_frame, 不清会让已松开的扳机继续算按下。 */
    memset(&s_last_frame, 0, sizeof(s_last_frame));
    s_last_frame.hat = 8;
}

bool bt_map_is_calibrated(void)
{
    return s_calibrated;
}

uint8_t bt_map_neutral(void)
{
    return (uint8_t)(s_pad_axis_raw[BT_AXIS_X] & 0xFF);
}

void bt_map_calibrate_start(void)
{
    s_calibrated = false;
    s_prev_buttons = 0;
    s_prev_hat = 8;
    s_dir_down = 0;
    s_dir_prev = 0;
    memset(s_virtual_buttons, 0, sizeof(s_virtual_buttons));
    s_pad_hat_state = 8;
    s_trig_prev[0] = s_trig_prev[1] = 0;
    s_axis_cal_done = false;
    s_axis_center[0] = s_axis_center[1] = 0;
    s_axis_thr = 40;
    s_cal_min[0] = s_cal_min[1] =  0x7FFFFFFF;
    s_cal_max[0] = s_cal_max[1] = -0x7FFFFFFF;
    s_cal_frames = 0;
    memset(&s_last_frame, 0, sizeof(s_last_frame));
    s_last_frame.hat = 8;
    BT_LOGI("calibration reset");
}

void bt_map_get_frame(bt_pad_frame_t *out)
{
    if (!out) return;
    *out = s_last_frame;
}

uint8_t bt_map_dpad_bits(void)
{
    return s_dir_down;
}

bool bt_map_trigger_down(int idx)
{
    if (idx == 0) {
        return s_last_frame.trig_l_kind != BT_TRIG_NONE &&
               s_last_frame.trig_l >= BT_TRIG_DIGITAL_THRESHOLD;
    }
    if (idx == 1) {
        return s_last_frame.trig_r_kind != BT_TRIG_NONE &&
               s_last_frame.trig_r >= BT_TRIG_DIGITAL_THRESHOLD;
    }
    return false;
}

int bt_map_poll_press(void)
{
    /* 统一按钮位图 -> 32 位便于逐按钮做上升沿 */
    uint32_t v32 = 0;
    for (int i = 0; i < 4; i++) v32 |= ((uint32_t)s_virtual_buttons[i]) << (8 * i);

    /* 1) 按钮: 每按钮独立上升沿 */
    for (int b = 0; b < 32; b++) {
        uint32_t bit = 1u << b;
        if ((v32 & bit) && !(s_prev_buttons & bit)) {
            s_prev_buttons |= bit;
            return b;                 /* 按钮 raw 码 = 索引 0..31 */
        }
    }
    s_prev_buttons &= v32;

    /* 2) 4 个独立方向: 各自上升沿上报一次, 各自锁, 互不影响 */
    for (int dir = 0; dir < 4; dir++) {
        uint8_t m = (uint8_t)(1u << dir);
        if ((s_dir_down & m) && !(s_dir_prev & m)) {
            s_dir_prev |= m;
            return 100 + dir * 2;     /* 100/102/104/106 = 上/右/下/左 */
        }
    }
    s_dir_prev &= s_dir_down;

    /* 3) 模拟扳机按阈值折算成数字键 (120=LT 122=RT), 让"扳机"也能被映射捕获 */
    for (int t = 0; t < 2; t++) {
        uint8_t d = bt_map_trigger_down(t) ? 1 : 0;
        if (d && !s_trig_prev[t]) {
            s_trig_prev[t] = 1;
            return 120 + t * 2;
        }
        s_trig_prev[t] = d;
    }
    return -1;
}

bool bt_map_btn_pressed(uint8_t btn_code)
{
    if (btn_code < 32) return (s_virtual_buttons[btn_code / 8] >> (btn_code & 7)) & 1;
    return false;
}

bool bt_map_any_button_down(void)
{
    for (int i = 0; i < 4; i++) {
        if (s_virtual_buttons[i]) return true;
    }
    if (s_dir_down) return true;
    return bt_map_trigger_down(0) || bt_map_trigger_down(1);
}

bool bt_map_hat_dir(int dir)
{
    switch (dir) {
    case 0: return (s_pad_hat_state == 0 || s_pad_hat_state == 1 || s_pad_hat_state == 7);
    case 1: return (s_pad_hat_state == 4 || s_pad_hat_state == 3 || s_pad_hat_state == 5);
    case 2: return (s_pad_hat_state == 6 || s_pad_hat_state == 7 || s_pad_hat_state == 5);
    case 3: return (s_pad_hat_state == 2 || s_pad_hat_state == 1 || s_pad_hat_state == 3);
    default: return false;
    }
}

bool bt_map_axis_active(int axis)
{
    if (axis < 0 || axis >= BT_AXIS_MAX) return false;
    int v = s_pad_axis_raw[axis];
    if (axis == BT_AXIS_X || axis == BT_AXIS_Y) {
        return (v > s_axis_thr || v < -s_axis_thr);
    }
    if (axis == BT_AXIS_RX || axis == BT_AXIS_RY) {
        return (v > k_axis_dead_r || v < -k_axis_dead_r);
    }
    return v >= BT_TRIG_DIGITAL_THRESHOLD;     /* 扳机: 0..255 */
}

/* ========================================================================
 *  选 slot: 报告隔离的核心
 * ======================================================================== */

/* 按 (长度, report_id) 精确匹配; 返回 s_rpt 下标或 -1 */
static int pick_report(uint8_t report_id, uint16_t len)
{
    int best = -1, best_score = -1;
    for (int i = 0; i < s_rpt_n; i++) {
        const map_rpt_t *r = &s_rpt[i];
        if (s_slot_kbd[r->slot] || s_slot_nonpad[r->slot]) continue;
        if (r->len != len) continue;
        if (r->rid && r->rid != report_id) continue;
        int score = 0;
        if (r->rid && r->rid == report_id) score += 4;   /* 精确 rid 优先 */
        if (!s_slot_kbd[r->slot])          score += 2;   /* 手柄 slot 优先 */
        if (r->rid == 0)                   score += 1;
        if (score > best_score) { best_score = score; best = i; }
        else if (score == best_score) { best = -1; }  /* 同分 = 无法确定归属, 不猜 */
    }
    return best;
}

/* 长度对不上时(设备实际报告比描述符声明长/带厂商填充)的回退。
 * ⚠ 用户红线: "无法确定归属时禁止猜测解码"。旧版按"能放下的字段最多"挑一个 slot,
 *   在两份 map 字段数接近时就是猜。现在只有**唯一**候选 slot 才接受; 两个都能放下
 *   就明确返回 -1, 本帧不变状态。 */
static int pick_slot_loose(uint8_t report_id, uint16_t len)
{
    int only = -1, candidates = 0;
    for (int s = 0; s < s_slot_n; s++) {
        if (s_slot_kbd[s] || s_slot_nonpad[s]) continue;
        int n = 0;
        for (int c = 0; c < s_cap_count; c++) {
            const map_cap_t *cp = &s_caps[c];
            if (cp->slot != s) continue;
            if (cp->report_id && cp->report_id != report_id) continue;
            if ((uint32_t)cp->bit_pos + cp->bit_size > (uint32_t)len * 8) continue;
            n++;
        }
        if (n > 0) { only = s; candidates++; }
    }
    return (candidates == 1) ? only : -1;
}

/* ========================================================================
 *  喂帧
 * ======================================================================== */

bool bt_map_feed(uint8_t report_id, const uint8_t *data, uint16_t len, bt_pad_frame_t *pad)
{
    if (!data || len == 0 || s_cap_count == 0) return false;

    /* ① 键盘形状过滤: 与某份 map 的键盘报告 (长度+rid) 完全吻合, 且没有手柄 slot
     *    与之同形 ⇒ 这就是一份键盘报告, 不许它进手柄解码。
     *    (复合设备里键盘/手柄恰好同长同 rid 时无法区分, 此时宁可让手柄解码优先。) */
    for (int s = 0; s < s_slot_n; s++) {
        if (!s_slot_kbd_len[s] || len != s_slot_kbd_len[s]) continue;
        if (s_slot_kbd_rid[s] && report_id != s_slot_kbd_rid[s]) continue;
        bool ambiguous = false;
        for (int i = 0; i < s_rpt_n; i++) {
            if (s_rpt[i].len != len ||
                s_slot_kbd[s_rpt[i].slot] || s_slot_nonpad[s_rpt[i].slot]) continue;
            if (s_rpt[i].rid && s_rpt[i].rid != report_id) continue;
            ambiguous = true;
            break;
        }
        if (!ambiguous) return false;
    }

    int slot = -1;
    int hit = pick_report(report_id, len);
    if (hit >= 0) {
        slot = s_rpt[hit].slot;
        if (slot < 0 || slot >= MAP_MAX_SLOTS) return false;
        if (s_slot_kbd[slot]) return false;   /* 键盘报告: 不属于手柄输入, 状态一动不动 */
    } else {
        slot = pick_slot_loose(report_id, len);
        if (slot < 0) return false;
    }

    memset(s_virtual_buttons, 0, sizeof(s_virtual_buttons));
    memset(s_pad_axis_raw, 0, sizeof(s_pad_axis_raw));

    bt_pad_frame_t f;
    memset(&f, 0, sizeof(f));
    f.hat = 8;

    uint8_t hat = 8;
    bool have_hat = false;
    bool have_left = false;
    bool have_right = false;
    bool decoded = false;

    for (int c = 0; c < s_cap_count; c++) {
        const map_cap_t *cp = &s_caps[c];
        if (cp->slot != slot) continue;
        if (cp->report_id && cp->report_id != report_id) continue;
        /* 宽松模式下的越界字段直接跳过 */
        if ((uint32_t)cp->bit_pos + cp->bit_size > (uint32_t)len * 8) continue;

        uint32_t v = get_bits(data, cp->bit_pos, cp->bit_size, len);
        decoded = true;

        if (cp->type == 3) {                       /* 按钮: usage 1..32 → 位 0..31 */
            int bi = (int)cp->usage - 0x01;
            if (bi >= 0 && bi < 32 && v) s_virtual_buttons[bi / 8] |= (uint8_t)(1u << (bi & 7));
            continue;
        }
        if (cp->type == 2) {                       /* 十字键 */
            int32_t val = (int32_t)v;
            int32_t bit_max = (cp->bit_size >= 31) ? 0x7FFFFFFF
                                                   : (int32_t)((1u << cp->bit_size) - 1u);
            int32_t lo = cp->log_min;
            int32_t hi = cp->log_max;
            if (hi <= lo) hi = bit_max;            /* 未声明: 按位宽推 */
            if (val < lo || val > hi) {
                hat = 8;                           /* 越界 = 无效值, 绝不能折成方向 */
            } else {
                int32_t rel = val - lo;
                int32_t n = hi - lo + 1;
                static const uint8_t k_4to8[4] = {0, 2, 4, 6};   /* 上/右/下/左 */
                if (n <= 4) {
                    hat = k_4to8[rel & 3];          /* 4 向: 0..3 或 1..4 */
                } else if (n == 5) {
                    hat = (rel >= 4) ? 8 : k_4to8[rel];          /* 4 向 + 1 个空值 */
                } else {
                    hat = (rel > 7) ? 8 : (uint8_t)rel;          /* 8 向 (含 0..8 带空值) */
                }
            }
            have_hat = true;
            continue;
        }
        if (cp->type != 1) continue;               /* 其他 usage 不参与 */

        switch (cp->role) {
        case ROLE_LX:
            f.axis_x = (int16_t)process_axis(cp, v);
            s_pad_axis_raw[BT_AXIS_X] = f.axis_x;
            have_left = true;
            f.have_axes = true;
            break;
        case ROLE_LY:
            f.axis_y = (int16_t)process_axis(cp, v);
            s_pad_axis_raw[BT_AXIS_Y] = f.axis_y;
            have_left = true;
            f.have_axes = true;
            break;
        case ROLE_RX:
            f.axis_rx = (int16_t)process_axis(cp, v);
            s_pad_axis_raw[BT_AXIS_RX] = f.axis_rx;
            have_right = true;
            break;
        case ROLE_RY:
            f.axis_ry = (int16_t)process_axis(cp, v);
            s_pad_axis_raw[BT_AXIS_RY] = f.axis_ry;
            have_right = true;
            break;
        case ROLE_LT:
            f.trig_l = process_trigger(cp, v);
            f.trig_l_kind = BT_TRIG_ANALOG;
            s_pad_axis_raw[BT_AXIS_Z] = f.trig_l;
            break;
        case ROLE_RT:
            f.trig_r = process_trigger(cp, v);
            f.trig_r_kind = BT_TRIG_ANALOG;
            s_pad_axis_raw[BT_AXIS_RZ] = f.trig_r;
            break;
        default:
            /* 角色未裁决: 只保留原始值, 不参与方向/扳机 (避免错误映射) */
            if (cp->usage == USAGE_GEN_Z)  f.raw_z  = (int16_t)process_axis(cp, v);
            if (cp->usage == USAGE_GEN_RZ) f.raw_rz = (int16_t)process_axis(cp, v);
            break;
        }
    }

    if (!decoded) return false;

    f.have_right = have_right;

    /* 方向合成: 十字非空时优先, 否则回落到左摇杆 (右摇杆不参与方向, 避免误触导航) */
    uint8_t final_hat = 8;
    if (have_hat && hat != 8) {
        final_hat = hat;
    } else if (have_left) {
        /* 校准窗口: 连接/映射开始后的前 8 帧采集归零点与抖动幅度 */
        if (!s_axis_cal_done && s_cal_frames < 8) {
            int ax = f.axis_x, ay = f.axis_y;
            if (ax < s_cal_min[0]) s_cal_min[0] = ax;
            if (ax > s_cal_max[0]) s_cal_max[0] = ax;
            if (ay < s_cal_min[1]) s_cal_min[1] = ay;
            if (ay > s_cal_max[1]) s_cal_max[1] = ay;
            s_cal_frames++;
            if (s_cal_frames >= 8) {
                s_axis_center[0] = (s_cal_min[0] + s_cal_max[0]) / 2;
                s_axis_center[1] = (s_cal_min[1] + s_cal_max[1]) / 2;
                int spx = s_cal_max[0] - s_cal_min[0];
                int spy = s_cal_max[1] - s_cal_min[1];
                int span = spx > spy ? spx : spy;
                int thr;
                /* 采样期摇杆被推着 (span 接近满量程 1023) ⇒ span 不可信, 用保守阈值。
                 * ⚠ 这三个数值 (220 / span*3/2+24 / 60..400) 与上一版**一模一样** ——
                 *   归一化刻度没变, 换算就是改手感, 所以不做任何"等价换算"。 */
                if (span > 700) {
                    thr = 220;
                    BT_LOGI("axis cal: 采样期摇杆被推动(span=%d) → 改用保守阈值", span);
                } else {
                    thr = span * 3 / 2 + 24;
                }
                if (thr < 60) thr = 60;    /* 下限抬高: 抑制不同手柄的零点漂移 */
                if (thr > 400) thr = 400;
                s_axis_thr = thr;
                s_axis_cal_done = true;
                BT_LOGI("axis cal: center=%d,%d thr=%d", s_axis_center[0], s_axis_center[1], thr);
            }
        }
        int dx = f.axis_x - s_axis_center[0];
        int dy = f.axis_y - s_axis_center[1];
        int adx = dx < 0 ? -dx : dx, ady = dy < 0 ? -dy : dy;
        if (adx > s_axis_thr || ady > s_axis_thr) {
            if (adx >= ady) final_hat = dx > 0 ? 2 : 6;   /* 右 / 左 */
            else            final_hat = dy < 0 ? 0 : 4;   /* 上 / 下 */
        }
    }

    f.hat = final_hat;      /* 旧版忘了回填这格 (pad.hat 永远是 8), 统一输入层要用 */
    if (pad) *pad = f;

    s_pad_hat_state = final_hat;
    s_dir_down = hat_to_dir_bits(final_hat);
    s_calibrated = true;
    s_last_frame = f;

    /* 只在状态变化时打一条 (每帧打会把 115200 串口堵死, 旧版踩过) */
    {
        static bool     s_log_primed;
        static int      s_log_hat, s_log_lx, s_log_ly, s_log_rx, s_log_ry, s_log_lt, s_log_rt;
        static uint8_t  s_log_btn[4];
        bool changed = !s_log_primed ||
                       s_log_hat != (int)final_hat ||
                       s_log_lx  != (int)f.axis_x || s_log_ly != (int)f.axis_y ||
                       s_log_rx  != (int)f.axis_rx || s_log_ry != (int)f.axis_ry ||
                       s_log_lt  != (int)f.trig_l || s_log_rt != (int)f.trig_r ||
                       s_log_btn[0] != s_virtual_buttons[0] ||
                       s_log_btn[1] != s_virtual_buttons[1] ||
                       s_log_btn[2] != s_virtual_buttons[2] ||
                       s_log_btn[3] != s_virtual_buttons[3];
        if (changed) {
            s_log_primed = true;
            s_log_hat = (int)final_hat;
            s_log_lx = (int)f.axis_x;  s_log_ly = (int)f.axis_y;
            s_log_rx = (int)f.axis_rx; s_log_ry = (int)f.axis_ry;
            s_log_lt = (int)f.trig_l;  s_log_rt = (int)f.trig_r;
            s_log_btn[0] = s_virtual_buttons[0]; s_log_btn[1] = s_virtual_buttons[1];
            s_log_btn[2] = s_virtual_buttons[2]; s_log_btn[3] = s_virtual_buttons[3];
            BT_LOGI("feed slot=%d rid=%u hat=%u x=%d y=%d rx=%d ry=%d lt=%u rt=%u btns=%02x%02x%02x%02x",
                    slot, report_id, final_hat, f.axis_x, f.axis_y, f.axis_rx, f.axis_ry,
                    f.trig_l, f.trig_r,
                    s_virtual_buttons[3], s_virtual_buttons[2],
                    s_virtual_buttons[1], s_virtual_buttons[0]);
        }
    }
    return true;
}

/* ------------------------------------------------------------------ 外部帧 */
/* 私有协议 (G-Touch) / 虚拟手柄走这里: **不经过描述符**, 直接把已经解好的
 * 物理语义写进同一份帧状态。这样 bt_map 之上的一切 (phys_pressed / 映射表 /
 * 映射向导 / 统一输入层 pad_state / 任何键唤醒) 完全不用知道数据从哪来。
 *
 * ⚠ 这里不做方向合成、不做死区、不做校准 —— 那是"解码"的事, 已在协议层做完。
 *   本函数只负责"写状态", 与 bt_map_feed 末尾那段状态落盘保持同一口径。 */
void bt_map_feed_external(const bt_pad_frame_t *pad, uint32_t buttons)
{
    if (!pad) return;

    for (int i = 0; i < 4; i++) {
        s_virtual_buttons[i] = (uint8_t)((buttons >> (8 * i)) & 0xFFu);
    }
    memset(s_pad_axis_raw, 0, sizeof(s_pad_axis_raw));
    s_pad_axis_raw[BT_AXIS_X]  = pad->axis_x;
    s_pad_axis_raw[BT_AXIS_Y]  = pad->axis_y;
    s_pad_axis_raw[BT_AXIS_RX] = pad->axis_rx;
    s_pad_axis_raw[BT_AXIS_RY] = pad->axis_ry;
    s_pad_axis_raw[BT_AXIS_Z]  = pad->trig_l;
    s_pad_axis_raw[BT_AXIS_RZ] = pad->trig_r;

    s_pad_hat_state = pad->hat;
    s_dir_down      = hat_to_dir_bits(pad->hat);
    s_last_frame    = *pad;
    s_calibrated    = true;
}
