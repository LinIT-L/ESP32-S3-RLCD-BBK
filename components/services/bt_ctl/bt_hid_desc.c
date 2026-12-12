/*
 *  bt_hid_desc.c - 通用 HID 描述符项解析 + 种类/报告形状扫描
 *  ---------------------------------------------------------------------------
 *  与 bt_map.c 的字段解码器**共用 bt_hid_item_next()** (唯一语法入口), 但本文件
 *  只关心三件事:
 *    ① 这台设备有哪些"功能种类" (键盘 / 手柄 / 鼠标 / 消费类);
 *    ② 键盘输入报告的 Report ID 与**整份报告长度** (之后只有形状匹配的报告才进
 *       键盘通路);
 *    ③ 手柄报告用的 Report ID。
 *
 *  ⚠ 长度必须按"该 Report ID 下**全部** Input 项"累加, 不能只算按键项:
 *    标准 Boot 键盘 = 8 bit 修饰键 + 8 bit 保留 + 6×8 bit 按键 = 8 字节。
 *    只累加按键会算成 6 字节, 之后真实 8 字节报告会被长度过滤挡掉 —— 键盘直接不工作。
 *
 *  ⛔ 不做字段值解码, 不判断按钮语义 —— 那些属于 bt_map.c。
 */
#include "bt_hid_desc.h"
#include <string.h>

/* HID 短项 data size 编码: 0,1,2,4 字节 */
static const uint8_t k_item_size[4] = { 0, 1, 2, 4 };

/* 唯一描述符项解析器 (短项 + 长项)。bt_map.c 也用这个。 */
int bt_hid_item_next(const uint8_t *d, uint16_t len, bt_hid_item_t *it)
{
    if (!it) return 0;
    it->value = 0;
    it->item_size = 0;
    it->data_size = 0;
    it->type = 0;
    it->tag = 0;
    it->is_long = false;
    if (!d || len < 1) return 0;

    uint16_t pos = 0;
    uint8_t hdr = d[pos++];
    it->data_size = k_item_size[hdr & 0x03];
    it->type = (uint8_t)((hdr >> 2) & 0x03);
    it->tag = (uint8_t)((hdr >> 4) & 0x0F);

    /* 长项: 前缀 0xFE (size=2, type=3, tag=0xF) → [前缀][长度][tag][数据...] */
    if (it->type == 3 && it->tag == 0x0F && it->data_size == 2) {
        if (len < 3) return 0;
        uint8_t dlen = d[pos++];
        pos++;                                  /* 长项 tag 字节: 不参与判定 */
        if ((uint16_t)(len - pos) < dlen) return 0;
        it->is_long = true;
        it->item_size = (uint16_t)(pos + dlen);
        return (int)it->item_size;
    }

    if ((uint16_t)(len - pos) < it->data_size) return 0;
    uint32_t raw = 0;
    for (uint8_t i = 0; i < it->data_size; i++)
        raw |= ((uint32_t)d[pos + i]) << (8 * i);
    it->item_size = (uint16_t)(pos + it->data_size);

    /* HID 规范: 只有 Global 的 Logical/Physical Min·Max 与 Unit Exponent 有符号。
     * 用 uint32 累加再显式转换, 避免 4 字节数据左移到符号位的实现定义行为。 */
    bool sx = (it->type == 1) && (it->tag >= 1) && (it->tag <= 4);
    if (sx && it->data_size > 0 && it->data_size < 4 &&
        (raw & (1u << (it->data_size * 8 - 1)))) {
        raw |= ~((1u << (it->data_size * 8)) - 1u);
    }
    it->value = (int32_t)raw;
    return (int)it->item_size;
}

/* ---- 每个 Report ID 的 Input 位宽累计 (最多 8 个 id) ---- */
#define HD_RID_MAX 8
/* 单份 HID 报告上限 64 字节 = 512 bit; 留一倍余量容纳厂商填充后再截断。 */
#define HD_BITS_CAP 1024u

static void rid_add(uint8_t ids[], uint16_t bits[], int *n, uint16_t rid, uint16_t add)
{
    for (int i = 0; i < *n; i++) {
        if (ids[i] == rid) {
            uint32_t sum = (uint32_t)bits[i] + add;
            bits[i] = (uint16_t)(sum > HD_BITS_CAP ? HD_BITS_CAP : sum);
            return;
        }
    }
    if (*n >= HD_RID_MAX) return;
    ids[*n]  = (uint8_t)rid;
    bits[*n] = (uint16_t)(add > HD_BITS_CAP ? HD_BITS_CAP : add);
    (*n)++;
}

static uint16_t rid_bits_of(const uint8_t ids[], const uint16_t bits[], int n, uint16_t rid)
{
    for (int i = 0; i < n; i++) {
        if (ids[i] == rid) return bits[i];
    }
    return 0;
}

/* 扩展 Usage (4 字节 Usage 项, 高 16 位即 Usage Page) 与普通 Usage 统一拆分 */
static void usage_split(uint32_t u, uint16_t def_page, uint16_t *page, uint16_t *usage)
{
    uint16_t p = (uint16_t)(u >> 16);
    *page = p ? p : def_page;
    *usage = (uint16_t)(u & 0xFFFFu);
}

/* 成组按钮算不算手柄特征: 只在应用集合确实是手柄/未声明时才算。
 * ⛔ 不能写成 app_usage != 0x02: 键盘应用集合(0x06)里也可能有 0x09 按钮,
 *    触摸板/数字化仪 (0x01/0x0D) 也有 —— 那样会把键盘/触摸板判成手柄。 */
static bool app_ok_for_pad(uint16_t app_page, uint16_t app_usage)
{
    return (app_usage == 0x00) ||
           (app_page == 0x01 && (app_usage == 0x04 || app_usage == 0x05));
}

void bt_hid_desc_scan(const uint8_t *desc, uint16_t len, bt_hid_desc_info_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!desc || len == 0) return;

    uint16_t page = 0, rptid = 0, rsize = 0, rcount = 0;

    uint32_t usages[32];
    int      nus = 0;
    uint32_t umin = 0, umax = 0;
    bool     has_umin = false, has_umax = false;

    /* 集合栈: 记录 depth 而不是只靠栈顶, EndCollection 后能找回仍有效的外层
     * Application collection (嵌套 Physical/Logical 集合时旧实现会把 app 清成 0,
     * 进而把键盘里的 0x09 按钮组误判成手柄)。 */
    struct { uint16_t page, usage; uint8_t type; uint16_t depth; } coll[8];
    int sp = 0;
    uint16_t depth = 0;
    uint16_t app_page = 0, app_usage = 0;

    /* Global Push/Pop 栈 (HID 1.11 §6.2.2.8) */
    struct { uint16_t page, rptid, rsize, rcount; } gstack[4];
    int gsp = 0;

    uint8_t  rid_id[HD_RID_MAX];
    uint16_t rid_bits[HD_RID_MAX];
    int      rid_n = 0;
    bool     kbd_rid_known = false;

    uint16_t pos = 0;
    while (pos < len) {
        bt_hid_item_t it;
        int used = bt_hid_item_next(&desc[pos], (uint16_t)(len - pos), &it);
        if (used <= 0) break;
        pos = (uint16_t)(pos + used);
        if (it.is_long) continue;                /* 厂商长项, 与字段无关 */

        if (it.type == 1) {                      /* Global */
            switch (it.tag) {
            case 0: page = (uint16_t)it.value; break;
            case 1: case 2: case 3: case 4: break; /* Logical/Physical/UnitExp: 本模块不用 */
            case 7: rsize = (uint16_t)it.value; break;
            case 8:
                rptid = (uint16_t)(it.value & 0xFFu);
                if (rptid > out->max_report_id) out->max_report_id = (uint8_t)rptid;
                break;
            case 9: rcount = (uint16_t)it.value; break;
            case 10:                             /* Push: 保存全部 Global 状态 */
                if (gsp < 4) {
                    gstack[gsp].page = page; gstack[gsp].rptid = rptid;
                    gstack[gsp].rsize = rsize; gstack[gsp].rcount = rcount;
                    gsp++;
                }
                break;
            case 11:                             /* Pop: 恢复 */
                if (gsp > 0) {
                    gsp--;
                    page = gstack[gsp].page; rptid = gstack[gsp].rptid;
                    rsize = gstack[gsp].rsize; rcount = gstack[gsp].rcount;
                }
                break;
            default: break;
            }
            continue;
        }
        if (it.type == 2) {                      /* Local */
            switch (it.tag) {
            case 0: if (nus < 32) usages[nus++] = (uint32_t)it.value; break;
            case 1: umin = (uint32_t)it.value; has_umin = true; break;
            case 2: umax = (uint32_t)it.value; has_umax = true; break;
            default: break;
            }
            continue;
        }
        if (it.type != 0) continue;              /* Reserved: 忽略 */

        switch (it.tag) {
        case 0x0A: {                             /* Collection */
            depth++;
            uint16_t cu = 0, cp = page;
            if (nus > 0) usage_split(usages[0], page, &cp, &cu);
            if (sp < 8) {
                coll[sp].page = cp; coll[sp].usage = cu;
                coll[sp].type = (uint8_t)(it.value & 0xFFu); coll[sp].depth = depth;
                sp++;
            }
            if ((it.value & 0xFFu) == 0x01) {    /* Application: 权威种类线索 */
                app_page = cp;
                app_usage = cu;
                if (cp == 0x01 && (cu == 0x04 || cu == 0x05)) out->has_gamepad = true;
                if (cp == 0x01 && cu == 0x02)                 out->has_mouse    = true;
                if (cp == 0x01 && (cu == 0x06 || cu == 0x07)) out->has_keyboard = true;
            }
            break;
        }
        case 0x0C:                               /* EndCollection */
            if (depth > 0) depth--;
            while (sp > 0 && coll[sp - 1].depth > depth) sp--;
            app_page = 0; app_usage = 0;
            for (int i = sp - 1; i >= 0; i--) {
                if (coll[i].type == 0x01) {
                    app_page = coll[i].page; app_usage = coll[i].usage;
                    break;
                }
            }
            break;
        case 0x08: {                             /* Input */
            uint32_t cnt = rcount ? rcount : 1;
            uint32_t sz  = rsize  ? rsize  : 8;
            if (cnt > 512) cnt = 512;            /* 畸形描述符不能让位宽/长度溢出 */
            if (sz  > 64)  sz  = 64;              /* 与 bt_map 的字段位游标上限一致 */
            uint16_t bits = (uint16_t)((sz * cnt > HD_BITS_CAP) ? HD_BITS_CAP : sz * cnt);
            rid_add(rid_id, rid_bits, &rid_n, rptid, bits);

            bool any_key = false, any_axis = false, any_mouse = false;
            for (int k = 0; k < nus; k++) {
                uint16_t up, uu;
                usage_split(usages[k], page, &up, &uu);
                if (up == 0x07 && uu >= 0x04 && uu <= 0xA4) any_key = true;
                /* 鼠标应用集合里的 X/Y 也是 0x30/0x31, 不能算手柄特征 */
                if (up == 0x01 && uu >= 0x30 && uu <= 0x39 && app_usage != 0x02) any_axis = true;
                if (up == 0x01 && (uu == 0x30 || uu == 0x31) && app_usage == 0x02) any_mouse = true;
            }
            /* UsageMinimum/Maximum 形式: 只在扩展页高 16 位为 0 或与当前页一致时采信 */
            if (has_umin && has_umax && (umin >> 16) == (umax >> 16) &&
                ((umin >> 16) == 0 || (uint16_t)(umin >> 16) == page)) {
                uint32_t lo = umin & 0xFFFFu, hi = umax & 0xFFFFu;
                if (page == 0x07 && lo <= 0xA4 && hi >= 0x04) any_key = true;
                if (page == 0x01 && lo <= 0x39 && hi >= 0x30 && app_usage != 0x02) any_axis = true;
            }
            if (page == 0x0C) out->has_consumer = true;
            if (any_key) {
                out->has_keyboard = true;
                if (!kbd_rid_known) { kbd_rid_known = true; out->kbd_report_id = (uint8_t)rptid; }
            }
            if (any_axis || (page == 0x09 && cnt >= 4 && app_ok_for_pad(app_page, app_usage))) {
                out->has_gamepad = true;
                out->gp_report_id = (uint8_t)rptid;
            }
            if (any_mouse) out->has_mouse = true;
            if (page == 0x09 && out->button_count < 0xFFF0)
                out->button_count = (uint16_t)(out->button_count + cnt);
            break;
        }
        default: break;                          /* Output/Feature 等: 不参与 */
        }

        /* 主项之后局部项失效 (HID 规范) */
        nus = 0;
        has_umin = has_umax = false;
        umin = umax = 0;
    }

    if (out->has_keyboard) {
        /* 只在 Application collection 上判出键盘 (没有具体键码用法) 时, 若整份描述符
         * 只有一个输入报告, 就用它的 Report ID —— 否则形状过滤会退化成"不过滤"。 */
        if (!kbd_rid_known && rid_n == 1) out->kbd_report_id = rid_id[0];
        uint16_t bits  = rid_bits_of(rid_id, rid_bits, rid_n, out->kbd_report_id);
        uint16_t bytes = (uint16_t)((bits + 7) / 8);
        /* 超过 64 字节属异常 (HID 报告上限) ⇒ 视为长度未知, 调用方放宽匹配 */
        out->kbd_report_len = (bytes > 0 && bytes <= 64) ? (uint8_t)bytes : 0;
    }
}
