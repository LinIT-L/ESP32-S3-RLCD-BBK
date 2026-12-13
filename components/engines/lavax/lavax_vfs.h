/* lavax_vfs.h — lava::FileBackend 的 LinTOS POSIX VFS 实现 (内部头). */
#pragma once

#include "lava/lava_vm.h"
#include <cstdio>

/* 把 LavaX 的 GVM1 文件调用接到 FATFS VFS (/sdcard), 无 Arduino 依赖. */
class LinTosFileBackend final : public lava::FileBackend {
public:
    int32_t open(const std::string& path, const std::string& mode) override;
    int32_t read(int32_t handle, uint8_t *out, size_t count) override;
    int32_t write(int32_t handle, const uint8_t *in, size_t count) override;
    int32_t seek(int32_t handle, int32_t offset, int32_t whence) override;
    int32_t tell(int32_t handle) override;
    bool eof(int32_t handle) override;
    void close(int32_t handle) override;
    bool listDir(const std::string& path,
                 std::vector<lava::FileBackend::DirEntry>& out) override;
    bool statPath(const std::string& path, bool& directory, uint32_t& size) override;
    bool makeDir(const std::string& path) override;
    bool removeFile(const std::string& path) override;

private:
    struct Slot { FILE *f = nullptr; };
    Slot slots_[8]{};
    FILE *at(int32_t handle);
};
