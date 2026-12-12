# components/libs/nv — NVS 最底层封装 (rank 0)
#
# 分层: drivers(0) / libs(0) 都能直接依赖它 —— 这正是它从 services/nv 下沉出来的原因
#       (services 层的 nv / svc_cfg 现在建立在它之上, 见各自的 CMakeLists)。
# ⛔ 不要在这里加业务语义 (键名 / 默认值 / 数据格式): 那些仍归各模块自己。
idf_component_register(
    SRCS "nv.c"
    INCLUDE_DIRS "include"
    REQUIRES nvs_flash esp_common
)
