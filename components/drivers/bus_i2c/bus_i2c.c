/**
 * bus_i2c.c — I2C 总线登记表 / 代次 / 探测会话。设计说明见 bus_i2c.h。
 *
 * 并发模型：所有对登记表的读写都在一把静态互斥量里完成（首次使用时创建）。
 * 长度都很短（只改内存），不会在锁内做 I2C 事务 —— 唯一例外是
 * bus_i2c_find_by_addr()：它要在已登记的总线上 probe，为保证"取到句柄与探测之间
 * 不被别的任务 unregister"，这里选择在锁内探测（probe 本身有驱动级超时，几十 ms）。
 */
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"

#include "bus_i2c.h"

#define TAG "BUS_I2C"

#define BUS_I2C_MAX_PORTS  2      /* ESP32-S3 只有 I2C_NUM_0/1 */
#define BUS_I2C_MAX_SLOTS  4      /* 两端口 + 余量（探测期可能瞬时多一条） */

typedef struct {
    bool                    used;
    i2c_port_num_t          port;
    int                     sda, scl;
    i2c_master_bus_handle_t bus;
} slot_t;

static slot_t             s_slot[BUS_I2C_MAX_SLOTS];
static uint32_t           s_port_gen[BUS_I2C_MAX_PORTS];
static SemaphoreHandle_t  s_lock;          /* 静态分配, 见 lock_init() */

/* 懒建锁：bus_i2c_register() 可能在任何任务上下文被首次调用。
 * ⚠ IDF 6 的 taskENTER_CRITICAL() 必须带 portMUX_TYPE* —— 无参写法是 v5 的旧接口,
 *   在这里会直接编译失败(too few arguments to 'vPortEnterCritical')。
 *   用 StaticSemaphore_t 而不是 xSemaphoreCreateMutex(): 建锁动作发生在临界区内,
 *   临界区里不能走堆分配(heap 自己还要拿锁)。静态缓冲纯内存写, 无堆、无阻塞。 */
static portMUX_TYPE       s_lock_mux = portMUX_INITIALIZER_UNLOCKED;
static StaticSemaphore_t  s_lock_buf;

static void lock_init(void)
{
    if (!s_lock) {
        portENTER_CRITICAL(&s_lock_mux);
        if (!s_lock) s_lock = xSemaphoreCreateMutexStatic(&s_lock_buf);
        portEXIT_CRITICAL(&s_lock_mux);
    }
}

static void lock(void)   { lock_init(); if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY); }
static void unlock(void) { if (s_lock) xSemaphoreGive(s_lock); }

static inline bool port_valid(int p) { return p >= 0 && p < BUS_I2C_MAX_PORTS; }

static slot_t *slot_find_port(i2c_port_num_t port)
{
    for (int i = 0; i < BUS_I2C_MAX_SLOTS; i++)
        if (s_slot[i].used && s_slot[i].port == port) return &s_slot[i];
    return NULL;
}

static slot_t *slot_find_pins(int sda, int scl)
{
    if (sda < 0 || scl < 0) return NULL;
    for (int i = 0; i < BUS_I2C_MAX_SLOTS; i++)
        if (s_slot[i].used && s_slot[i].sda == sda && s_slot[i].scl == scl) return &s_slot[i];
    return NULL;
}

static slot_t *slot_alloc(void)
{
    for (int i = 0; i < BUS_I2C_MAX_SLOTS; i++)
        if (!s_slot[i].used) return &s_slot[i];
    return NULL;
}

/* ==================== 登记表 ==================== */

esp_err_t bus_i2c_register(i2c_port_num_t port, int sda, int scl, i2c_master_bus_handle_t bus)
{
    if (!bus || !port_valid(port)) return ESP_ERR_INVALID_ARG;
    lock();
    slot_t *s = slot_find_port(port);
    if (!s) s = slot_alloc();
    if (s) {
        s->used = true;
        s->port = port;
        s->sda  = sda;
        s->scl  = scl;
        s->bus  = bus;
    }
    s_port_gen[port]++;
    unlock();
    if (!s) {
        ESP_LOGW(TAG, "登记表已满 (%d 条) ⇒ port%d 未登记", BUS_I2C_MAX_SLOTS, (int)port);
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGD(TAG, "register port=%d sda=%d scl=%d gen=%u",
             (int)port, sda, scl, (unsigned)s_port_gen[port]);
    return ESP_OK;
}

void bus_i2c_unregister(i2c_port_num_t port)
{
    if (!port_valid(port)) return;
    lock();
    slot_t *s = slot_find_port(port);
    if (s) memset(s, 0, sizeof(*s));
    s_port_gen[port]++;
    uint32_t gen = s_port_gen[port];
    unlock();
    ESP_LOGD(TAG, "unregister port=%d gen=%u", (int)port, (unsigned)gen);
}

uint32_t bus_i2c_port_gen(i2c_port_num_t port)
{
    if (!port_valid(port)) return 0;
    lock();
    uint32_t g = s_port_gen[port];
    unlock();
    return g;
}

i2c_master_bus_handle_t bus_i2c_find(int sda, int scl)
{
    lock();
    slot_t *s = slot_find_pins(sda, scl);
    i2c_master_bus_handle_t bus = s ? s->bus : NULL;
    unlock();
    return bus;
}

i2c_master_bus_handle_t bus_i2c_find_by_addr(uint8_t addr, uint32_t timeout_ms,
                                             i2c_port_num_t *port_out)
{
    i2c_master_bus_handle_t hit = NULL;
    i2c_port_num_t hit_port = I2C_NUM_0;

    lock();
    for (int i = 0; i < BUS_I2C_MAX_SLOTS; i++) {
        slot_t *s = &s_slot[i];
        if (!s->used || !s->bus) continue;
        if (i2c_master_probe(s->bus, addr, timeout_ms) == ESP_OK) {
            hit = s->bus;
            hit_port = s->port;
            break;
        }
    }
    unlock();

    if (hit && port_out) *port_out = hit_port;
    return hit;
}

esp_err_t bus_i2c_acquire(int sda, int scl, i2c_port_num_t port, i2c_master_bus_handle_t *out)
{
    if (!out || sda < 0 || scl < 0) return ESP_ERR_INVALID_ARG;
    *out = NULL;

    lock();
    slot_t *by_pins = slot_find_pins(sda, scl);
    if (by_pins) {                       /* 同脚已有总线 ⇒ 复用，绝不重复建 */
        *out = by_pins->bus;
        unlock();
        return ESP_OK;
    }
    int busy_sda = -1, busy_scl = -1;
    if (port_valid(port)) {
        slot_t *by_port = slot_find_port(port);
        if (by_port && (by_port->sda != sda || by_port->scl != scl)) {
            busy_sda = by_port->sda;
            busy_scl = by_port->scl;
            unlock();                    /* 端口被别的引脚占用 ⇒ 明确报冲突，不抢 */
            ESP_LOGW(TAG, "port%d 已被 sda=%d scl=%d 占用 ⇒ 拒绝 %d/%d",
                     (int)port, busy_sda, busy_scl, sda, scl);
            return ESP_ERR_INVALID_STATE;
        }
    }
    unlock();

    i2c_master_bus_config_t bc = {
        .i2c_port    = (port_valid(port)) ? port : -1,
        .sda_io_num  = sda,
        .scl_io_num  = scl,
        .clk_source  = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    i2c_master_bus_handle_t bus = NULL;
    esp_err_t e = i2c_new_master_bus(&bc, &bus);
    if (e != ESP_OK) return e;

    /* 端口由 -1 自选时，从回来的总线反查实际端口不可行 ⇒ 让调用方显式给 port。
     * 这里给 -1 的情形只作"临时用"，不登记（也就没有代次语义）。 */
    if (port_valid(port)) {
        bus_i2c_register(port, sda, scl, bus);
    }
    *out = bus;
    return ESP_OK;
}

/* ==================== 探测会话 ==================== */

esp_err_t bus_i2c_probe_open(bus_i2c_probe_t *p, int sda, int scl)
{
    if (!p) return ESP_ERR_INVALID_ARG;
    memset(p, 0, sizeof(*p));
    p->sda = sda;
    p->scl = scl;
    if (sda < 0 || scl < 0) return ESP_ERR_INVALID_ARG;

    /* 同脚已有登记总线 ⇒ 复用它（旧实现会再建一条，等于抢脚） */
    i2c_master_bus_handle_t bus = bus_i2c_find(sda, scl);
    if (bus) {
        p->bus  = bus;
        p->temp = false;
        p->used = true;
        return ESP_OK;
    }

    i2c_master_bus_config_t bc = {
        .i2c_port    = -1,               /* 让 IDF 选空闲端口 */
        .sda_io_num  = sda,
        .scl_io_num  = scl,
        .clk_source  = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    i2c_master_bus_handle_t tmp = NULL;
    esp_err_t e = i2c_new_master_bus(&bc, &tmp);
    if (e != ESP_OK) return e;

    p->bus  = tmp;
    p->temp = true;
    p->used = true;
    return ESP_OK;
}

bool bus_i2c_probe_addr(bus_i2c_probe_t *p, uint8_t addr, uint32_t timeout_ms)
{
    if (!p || !p->used || !p->bus) return false;
    return i2c_master_probe(p->bus, addr, timeout_ms) == ESP_OK;
}

void bus_i2c_probe_close(bus_i2c_probe_t *p)
{
    if (!p || !p->used) return;
    if (p->temp && p->bus) i2c_del_master_bus(p->bus);
    memset(p, 0, sizeof(*p));
}

/* ==================== 从机句柄 ==================== */

esp_err_t bus_i2c_attach(i2c_master_bus_handle_t bus, uint8_t addr, uint32_t hz,
                         i2c_master_dev_handle_t *out)
{
    if (!bus || !out) return ESP_ERR_INVALID_ARG;
    *out = NULL;
    i2c_device_config_t dc = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = addr,
        .scl_speed_hz    = hz,
    };
    return i2c_master_bus_add_device(bus, &dc, out);
}

void bus_i2c_detach(i2c_master_dev_handle_t dev)
{
    if (dev) i2c_master_bus_rm_device(dev);
}
