#ifndef TEST_STUB_OS_FS_H
#define TEST_STUB_OS_FS_H
#include <stdbool.h>

/* 宿主机桩: 卡闸门直通（没有 SD 仲裁这回事）。
 * os_app.c 的 apath_exists() 只用这两个入口。 */
static inline bool os_fs_enter_path(const char *path) { (void)path; return true; }
static inline void os_fs_leave_path(const char *path) { (void)path; }

#endif
