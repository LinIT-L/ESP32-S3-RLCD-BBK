#ifndef BT_MAP_H
#define BT_MAP_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 *  bt_map - 通用 HID 解码层 (2026-11-30 重写: 多 report map / 多 report id / 双摇杆 / 扳机)
 *  ---------------------------------------------------------------------------
 *  职责边界 (只做"原始报告 → 物理输入", 不含任何用户映射):
 *    L1 描述符解析 : 逐项提取 (slot, report_id, usage_page, usage, bit_pos, bit_size,
 *                    logical_min/max), 支持**同一设备多份 report map** 与多 report id。
 *    L2 设备适配   : 轴角色裁决 (左摇杆/右摇杆/左扳机/右扳机)、十字键方向、
 *                    摇杆归一化与死区、扳机归一化。全部依据描述符声明, 不认型号。
 *    L3 帧输出     : 一帧 bt_pad_frame_t (物理按钮位图 + 归一化轴 + 扳机)。
 *  用户映射 (哪个按钮当"确定") 在 bt_manager.c, 不在本层。
 *
 *  ★ 多 map 隔离原则 (为什么不能简单合并):
 *    合并不加区分时, 键盘报告也会把摇杆/按钮状态清零, 手柄报告又会触发键盘按键。
 *    这里的做法是给每份 map 一个 slot, 并记录每个 (slot, report_id) 的**报告长度**;
 *    喂帧时先按 (长度, report_id) 选出一个 slot, 只解码该 slot 的字段。
 *    纯键盘 slot 直接拒绝, 于是"键盘报告污染手柄状态"在结构上不可能发生。
 */

/* 轴索引 (内部状态/查询用) */
enum {
    BT_AXIS_X = 0,   /* 左摇杆 X  (-512..511, 0=中) */
    BT_AXIS_Y,       /* 左摇杆 Y */
    BT_AXIS_RX,      /* 右摇杆 X */
    BT_AXIS_RY,      /* 右摇杆 Y */
    BT_AXIS_Z,       /* 左扳机   (0..255) */
    BT_AXIS_RZ,      /* 右扳机   (0..255) */
    BT_AXIS_MAX,
};

/* 扳机类型: 由描述符裁决, 认不出就是 NONE (只保留原始值, 不参与映射) */
typedef enum {
    BT_TRIG_NONE = 0,
    BT_TRIG_DIGITAL,   /* 声明为 1 bit / 0..1 的行程量 */
    BT_TRIG_ANALOG,    /* 模拟行程轴 (0..N 单向) */
} bt_trig_kind_t;

#define BT_TRIG_DIGITAL_THRESHOLD 128   /* 模拟扳机折算成"按下"的阈值 (0..255 的 50%) */

/* 一帧解码结果 (物理语义, 与用户映射无关) */
typedef struct {
    uint8_t  hat;            /* 8 向: 0上 1右上 2右 3右下 4下 5左下 6左 7左上 8=空 */
    int16_t  axis_x;         /* 归一化 -512..511 (0=中) */
    int16_t  axis_y;
    int16_t  axis_rx;        /* 右摇杆 (描述符可裁决时有效) */
    int16_t  axis_ry;
    uint8_t  trig_l;         /* 左扳机 0..255 */
    uint8_t  trig_r;         /* 右扳机 0..255 */
    uint8_t  trig_l_kind;    /* bt_trig_kind_t */
    uint8_t  trig_r_kind;
    int16_t  raw_z;          /* Z 轴的原始归一化值 (未能裁决角色时供诊断) */
    int16_t  raw_rz;         /* RZ 同上 */
    uint32_t buttons;        /* 物理按钮位: bit0 = 描述符里第 1 个按钮 usage ... bit31 */
    bool     have_axes;      /* 本帧有左摇杆数据 (校准用) */
    bool     have_right;     /* 本帧有右摇杆数据 */
} bt_pad_frame_t;

/* ------------------------------------------------------------------ 描述符 */

/*
 * 清空所有 slot / 字段 / 报告表 —— 连接新设备时先调一次, 再逐份 add。
 * (旧的单 map 接口 bt_map_set_report_map 内部就是 reset + add, 行为不变)
 */
void bt_map_maps_reset(void);

/*
 * 追加一份 report map。返回 true 表示这份描述符解出了至少一个可用字段。
 * 纯键盘 map 会被接受但**不产生字段** (返回 false), 用来保证手柄通路不吃键盘报告。
 */
bool bt_map_add_report_map(const uint8_t *desc, uint16_t len);

/* 单份 map 的兼容入口 (= maps_reset + add + 打印) */
bool bt_map_set_report_map(const uint8_t *desc, uint16_t len);

/* 当前是否已经喂进过描述符 (device info / 诊断用) */
bool bt_map_ready(void);

/* 是否"明确识别出是纯键盘/纯鼠标设备" (至少一份能解码的手柄 map 都没找到)。
 * 仅在有描述符且全部 slot 都被排除时返回 true; 取不到描述符时不猜。 */
bool bt_map_is_nonpad_only(void);

/* 导出手柄报告的 (report_id, 长度) 形状, 供键盘通路做歧义判定。
 * 由 bt_manager 转交, bt_kbd 不直接依赖本模块。返回条数。 */
int bt_map_pad_report_shapes(uint8_t *rids, uint16_t *lens, int max);
#define BT_MAP_SHAPE_MAX 8

/* 诊断: 打印原始 report descriptor 十六进制 + 当前所有解析出的字段 */
void bt_map_dump_descriptor(const uint8_t *desc, uint16_t len);
void bt_map_dump_caps(void);

/* ------------------------------------------------------------------ 喂帧 */

/*
 * 喂入一帧 INPUT 报告 (data 已去掉 Report ID 字节, 与 esp_hidh 一致)。
 * 返回 true 表示成功解析出至少一个输入字段。
 * 报告长度/report id 与任何 slot 都不匹配时**不改动任何状态**, 直接返回 false。
 */
bool bt_map_feed(uint8_t report_id, const uint8_t *data, uint16_t len, bt_pad_frame_t *pad);

/* 取最近一帧解码结果 (只读快照, 供统一输入层组装) */
void bt_map_get_frame(bt_pad_frame_t *out);

/*
 * 喂入一帧**外部解码结果** (私有协议 G-Touch / 虚拟手柄): 不走描述符, 直接把
 * 已经解好的物理语义写进同一份帧状态, 于是上层 (映射表 / 向导 / pad_state /
 * 任意键唤醒) 完全不用区分数据来自 HID 报告还是私有协议。
 *   pad     : 物理语义帧 (hat 已是最终方向, 轴已是 -512..511 归一化值)
 *   buttons : 物理按钮位图 (bit = 按钮索引, 与 P_BTN_(n+1) 同一套编号)
 * ⚠ 不做方向合成/死区/校准 —— 这些属于"解码", 由调用方完成后才进来。
 */
void bt_map_feed_external(const bt_pad_frame_t *pad, uint32_t buttons);

/* ------------------------------------------------------------------ 查询 */

/* 查询第 n 个物理按钮 (0 起) 是否按下 */
bool bt_map_btn_pressed(uint8_t btn_code);
bool bt_map_hat_dir(int dir);          /* 0上1下2左3右 (兼容旧调用) */
uint8_t bt_map_dpad_bits(void);        /* bit0上 bit1右 bit2下 bit3左 */
bool bt_map_axis_active(int axis);     /* 该轴当前是否超死区 */
bool bt_map_trigger_down(int idx);     /* 0=左扳机 1=右扳机 (按阈值折算) */

/* 取一帧"尚未消费"的按键边沿, 供映射捕获. 返回一个新的 phys 码或 -1 */
int bt_map_poll_press(void);

/* 重置边沿缓存 (映射开始/取消时调用) */
void bt_map_poll_reset(void);

/* 当前是否有任意物理输入处于按下状态 (按钮 / 十字 / 摇杆 / 扳机).
 * 用于映射启动时等待所有按键松开, 防止把"进入映射用的确认键"误当第一个映射. */
bool bt_map_any_button_down(void);

/* ------------------------------------------------------------------ 校准 */

void bt_map_calibrate_start(void);     /* 连接后调用, 开始采集中性点 */
bool bt_map_is_calibrated(void);
uint8_t bt_map_neutral(void);

#ifdef __cplusplus
}
#endif

#endif /* BT_MAP_H */
