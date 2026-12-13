# components/keyvault — 密钥管理器 加密存储
idf_component_register(
    SRCS "keyvault.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES nv svc_cfg osutil
    REQUIRES
        mbedtls esp_timer heap
    )