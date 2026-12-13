#ifndef BT_HID_DESC_H
#define BT_HID_DESC_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 *  bt_hid_desc - 通用 HID 描述符"种类判定 + 报告形状"扫描 (2026-11-30)
 *  ---------------------------------------------------------------------------
 *  存在原因 (旧实现的真实缺陷):
 *    bt_kbd.c 原来靠**字节序列扫描**判定键盘 —— 全文找 "05 07" 与 "09 06"。
 *    这是按字节猜, 有两类必错的情形:
 *      ① 复合设备 (键盘+手柄/鼠标同一份描述符): 只有一份描述符, 字节扫描命中键盘
 *         用法就把整台设备判成键盘 ⇒ bt_manager_is_connected() 恒 false ⇒ 手柄侧
 *         整体失效 (触屏高亮、虚拟键、导航全按"无手柄"走)。
 *      ② 两个字节恰好出现在别的上下文 (不是 Usage Page/Usage 项) 时误判。
 *    本模块用**真正的 HID 项解析** (Main/Global/Local 项 + 集合栈) 判定设备种类,
 *    并顺带取出"键盘输入报告"的 Report ID 与长度 —— 之后键盘通路只吃形状匹配的
 *    报告, 手柄报告不会被当成按键。
 *
 *  ⚠ 本头文件同时导出**唯一的 HID 项解析器** bt_hid_item_next()。
 *    bt_map.c 的字段解码器与 bt_hid_desc_scan() 共用它 —— 之前两份独立实现在
 *    长项 / 扩展 Usage / 符号扩展上各写各的, 一处修了另一处没修, 属于重复状态。
 *    任何描述符语法上的改动只能改这一处。
 *
 *  只做种类/形状判定与项解析, **不解析字段值与按钮语义** (那是 bt_map.c 的职责)。
 */

typedef struct {
    bool     has_keyboard;    /* 含键盘/小键盘页 (0x07) 的真实按键用法 */
    bool     has_gamepad;     /* 含手柄特征: 通用桌面页轴/十字, 或成组按钮 */
    bool     has_mouse;       /* 鼠标 (应用集合 0x01/0x02 或其中的 X/Y) */
    bool     has_consumer;    /* 消费类控制页 0x0C (音量/播放键等) */
    uint16_t button_count;    /* 按钮页 usage 累计数 (全部报告) */
    uint8_t  kbd_report_id;   /* 键盘输入报告 Report ID (0 = 描述符无 Report ID) */
    uint8_t  kbd_report_len;  /* 键盘输入报告长度(字节), 不含 Report ID 字节; 0=未知 */
    uint8_t  gp_report_id;    /* 手柄轴/按钮所在报告 Report ID (0 = 无) */
    uint8_t  max_report_id;   /* 描述符里出现过的最大 Report ID */
} bt_hid_desc_info_t;

/* 短项/长项解析结果。value 仅对短项有意义。 */
typedef struct {
    int32_t  value;      /* 小端读值; 仅 Global 的 Logical/Physical/UnitExponent 做符号扩展 */
    uint16_t item_size;  /* 整个项占用的字节数(含前缀), 长项可达 258 */
    uint8_t  data_size;  /* 短项数据字节数; 长项恒为 0 */
    uint8_t  type;       /* 0=Main 1=Global 2=Local 3=Reserved */
    uint8_t  tag;
    bool     is_long;
} bt_hid_item_t;

/*
 * 从 d[0] 解析一项, 返回该项总字节数; 0 = 截断/非法 (调用方应停止解析)。
 * 长项 [0xFE][len][tag][data...] 整段跳过 (is_long=true, value=0)。
 */
int bt_hid_item_next(const uint8_t *d, uint16_t len, bt_hid_item_t *it);

/*
 * 扫描一份 HID report descriptor (单份 report map)。
 * out 先被清零; 任何入参异常都安全返回 (out 保持"什么都没识别到")。
 */
void bt_hid_desc_scan(const uint8_t *desc, uint16_t len, bt_hid_desc_info_t *out);

#ifdef __cplusplus
}
#endif

#endif /* BT_HID_DESC_H */
