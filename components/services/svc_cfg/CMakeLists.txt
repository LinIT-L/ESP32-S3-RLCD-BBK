# components/svc_cfg — 配置类 NVS 便捷入口 (namespace + key + 多键事务)
#
# ★ 2026-11-29: 底层实现下沉到 libs/nv (rank 0); 本组件只保留"命名空间语义"。
#   drivers/libs 层用 nv_*; services 及以上优先本组件。
idf_component_register(
    SRCS "svc_cfg.c"
    INCLUDE_DIRS "include"
    REQUIRES nv esp_common
)
