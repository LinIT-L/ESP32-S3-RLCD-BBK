/**
 * @file bus_i2c.h
 * @brief I2C 总线统一管理 —— 全机唯一的总线登记表、代次与探测入口（rank 0）
 *
 * 为什么需要它（2026-11-29 架构审计 P0-1）:
 *   改造前同一条 I2C 被 4 个模块以 4 种方式使用, 没有一处是"总线所有者"：
 *     · drivers/touch_panel  自己 new/del 总线, 并维护一份私有代次 s_bus_gen
 *     · services/svc_rtc     遍历 port 1→0 探测 0x68, 靠 touch_panel_bus_gen() 猜句柄是否失效
 *     · services/hw_cfg      用 i2c_port=-1 **临时新建同脚总线**做探测, 探完删
 *     · main/remcon          又写了一套同样的临时总线探测
 *   由此产生两类真实故障（代码注释里都记着）：
 *     ① 触摸恢复会 i2c_del_master_bus() 整条总线 ⇒ 同总线上 RTC 的 device 句柄失效,
 *        继续用就是 use-after-free（随机重启 / 读到乱码时间）;
 *     ② 谁先建总线谁赢, 端口被抢占时报错内容与"没装驱动"难以区分。
 *
 * 本模块给出一处真相：
 *   · **登记表**：port → {引脚, 句柄}。谁建总线谁 bus_i2c_register()，删之前 unregister()。
 *   · **代次**：每端口一个计数，register/unregister 时 +1。从机器件（RTC/音频）
 *     只要比对代次就知道自己的 device 句柄还在不在，不需要互相 include。
 *   · **探测**：bus_i2c_probe_open/addr/close 是唯一允许"临时建总线"的地方；
 *     若同脚已有登记总线就复用（不再新建），避免抢脚与端口冲突。
 *   · **从机句柄**：bus_i2c_attach/detach 统一封装，保证成对。
 *
 * 分层：放 drivers/ 是为了让 rank 0 的驱动（touch_panel / 音频 codec）也能用；
 *       services / system / apps 依赖 drivers 是允许的方向。
 *
 * ⛔ 本模块不碰任何具体芯片：不认识地址、不解析寄存器、不做时序。
 */
#ifndef LIN_TOS_BUS_I2C_H
#define LIN_TOS_BUS_I2C_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "driver/i2c_master.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- 登记表 ---------------- */

/* 登记一条已建好的总线（同 port 重复登记 ⇒ 覆盖并换代）。 */
esp_err_t bus_i2c_register(i2c_port_num_t port, int sda, int scl, i2c_master_bus_handle_t bus);
/* 注销（**必须在 i2c_del_master_bus 之前**调用；本函数不动总线本身）。 */
void      bus_i2c_unregister(i2c_port_num_t port);

/* 端口代次：该端口每次 register/unregister 都 +1。
 * 从机器件把自己的 device 句柄绑定到"挂载时的代次"，代次变了就必须丢弃句柄重挂
 * （**不能** rm_device —— 那是对已释放内存再操作一次）。 */
uint32_t  bus_i2c_port_gen(i2c_port_num_t port);

/* 同引脚已登记的总线（无则 NULL） */
i2c_master_bus_handle_t bus_i2c_find(int sda, int scl);

/* 在已登记的总线里找"该地址有应答"的那条；返回总线句柄，port_out 可空。 */
i2c_master_bus_handle_t bus_i2c_find_by_addr(uint8_t addr, uint32_t timeout_ms,
                                             i2c_port_num_t *port_out);

/* 取一条常驻总线：同引脚已登记 ⇒ 直接复用；否则新建并登记（含内部互斥）。
 * port 传 -1 让 IDF 自选端口；指定端口但已被别的引脚占用 ⇒ 返回 ESP_ERR_INVALID_STATE。
 * ⚠ 只给"长期持有总线"的设备用（音频 codec 这类）；一次性探测请用下面的 probe 会话。 */
esp_err_t bus_i2c_acquire(int sda, int scl, i2c_port_num_t port, i2c_master_bus_handle_t *out);

/* ---------------- 探测会话 ----------------
 * 用法（hw_cfg / remcon 的板级扫描）：
 *     bus_i2c_probe_t p;
 *     if (bus_i2c_probe_open(&p, sda, scl) == ESP_OK) {
 *         bool hit = bus_i2c_probe_addr(&p, 0x68, 50);
 *         ...
 *         bus_i2c_probe_close(&p);      // 临时总线在这里释放, 复用总线不动
 *     }
 * 好处：同一时刻只有一处会"临时建总线"，且同脚已有总线时不再新建（旧实现两者都做）。
 */
typedef struct {
    i2c_master_bus_handle_t bus;
    bool     temp;      /* true = 本会话临时创建，close 时删除 */
    int      sda, scl;
    bool     used;
} bus_i2c_probe_t;

esp_err_t bus_i2c_probe_open(bus_i2c_probe_t *p, int sda, int scl);
bool      bus_i2c_probe_addr(bus_i2c_probe_t *p, uint8_t addr, uint32_t timeout_ms);
void      bus_i2c_probe_close(bus_i2c_probe_t *p);

/* ---------------- 从机句柄 ---------------- */

esp_err_t bus_i2c_attach(i2c_master_bus_handle_t bus, uint8_t addr, uint32_t hz,
                         i2c_master_dev_handle_t *out);
void      bus_i2c_detach(i2c_master_dev_handle_t dev);

#ifdef __cplusplus
}
#endif

#endif /* LIN_TOS_BUS_I2C_H */
