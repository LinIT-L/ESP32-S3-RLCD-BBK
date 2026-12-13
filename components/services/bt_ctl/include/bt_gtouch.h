#ifndef BT_GTOUCH_H
#define BT_GTOUCH_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 *  GameSir G-Touch 私有 BLE 手柄 —— GATT 通道 + 唤醒状态机
 *  ===========================================================================
 *  为什么需要独立模块:
 *    G-Touch 在"私有模式"下不靠标准 HID 输入报告, 而是走厂商服务 + 加密帧。
 *    esp_hid 只认 HID 服务 (0x1812), 拿不到厂商服务的句柄, 所以这里自己开一个
 *    GATT 客户端, 挂在**同一条物理链路**上 (Bluedroid 允许一个链路多个 client_if)。
 *
 *  与现有框架的关系 (不重复造轮子):
 *    · 连接/重连/扫描/设备管理/映射/NVS 全部沿用 bt_manager, 本模块不碰;
 *    · 识别与唤醒只对"确认匹配"的设备执行 (发现 0x8650 / 0xAE00 厂商服务);
 *    · 解出的按键帧交给 bt_map 的统一输入通路 (bt_map_feed_external),
 *      继续走现有的 phys_t / 映射表 / 向导, 不新建输入框架;
 *    · 事件驱动型手柄的按键保持由本模块负责 (10s 长锁存), HID 连续上报型
 *      设备的短锁存逻辑 (bt_map) 一行未改。
 *
 *  状态机 (全部由 GATT 事件 + 一次性定时器驱动, 不阻塞、不起新任务):
 *      IDLE → OPEN (gattc_open) → DISCOVER (search_service)
 *           → SUB (逐个写 CCCD 0x2902 = 01 00, 等 WRITE_DESCR_EVT 确认)
 *           → WAKE (输出报告 → 0x865F → 0x8655 → 0xAE01, 间隔 80ms)
 *           → LIVE (只接受解密后 A1 C4 的输入帧)
 *    任一阶段失败/超时/断连 → 清理回 IDLE, 不影响 HID 通路。
 */

/* 由 bt_core 在 gattc 回调注册之后调用 (初始化 / 关射频后重建都会调, 幂等):
 * 安装 GATTC 回调分用器 + 注册本模块自己的 GATT 客户端。 */
void bt_gtouch_gattc_ensure(void);

/* HID 连接成功 / 断开 (bt_manager 的 on_connected_cb / on_disconnected_cb 调用)。
 * hidh_dev 传 esp_hidh_dev_t*: 唤醒序列要用它写 HID 输出报告 (Report ID 3)。 */
void bt_gtouch_on_hid_connected(void *hidh_dev, const uint8_t bda[6], uint8_t addr_type);
void bt_gtouch_on_hid_disconnected(void);

/* 私有帧是否已经接管该设备的输入 (bt_manager 据此跳过 HID 报告解码, 避免双份输入) */
bool bt_gtouch_input_active(void);

/* 关射频 / 拆栈前调用: 只清本地状态, 不再调任何 GATT API (底层即将失效) */
void bt_gtouch_reset(void);

/* 每收到一帧合法私有输入时回调 (bt_manager 用它复用功能键上升沿锁存) */
typedef void (*bt_gtouch_frame_cb_t)(void);
void bt_gtouch_set_frame_cb(bt_gtouch_frame_cb_t cb);

#ifdef __cplusplus
}
#endif

#endif /* BT_GTOUCH_H */
