/* lavax_vfs.cpp — lava::FileBackend 的 LinTOS 实现. 见 lavax_vfs.h. */
#include "lavax_vfs.h"

#include <cstdio>
#include <cstring>
#include <vector>
#include <dirent.h>
#include <sys/stat.h>

FILE *LinTosFileBackend::at(int32_t handle)
{
    if (handle <= 0 || handle > (int32_t)(sizeof(slots_) / sizeof(slots_[0]))) return nullptr;
    return slots_[handle - 1].f;
}

int32_t LinTosFileBackend::open(const std::string& path, const std::string& mode)
{
    for (int i = 0; i < (int)(sizeof(slots_) / sizeof(slots_[0])); ++i) {
        if (slots_[i].f) continue;
        FILE *f = std::fopen(path.c_str(), mode.c_str());
        if (!f) return 0;
        slots_[i].f = f;
        return i + 1;
    }
    return 0;
}

int32_t LinTosFileBackend::read(int32_t handle, uint8_t *out, size_t count)
{
    FILE *f = at(handle);
    return f ? (int32_t)std::fread(out, 1, count, f) : -1;
}

int32_t LinTosFileBackend::write(int32_t handle, const uint8_t *in, size_t count)
{
    FILE *f = at(handle);
    return f ? (int32_t)std::fwrite(in, 1, count, f) : -1;
}

int32_t LinTosFileBackend::seek(int32_t handle, int32_t offset, int32_t whence)
{
    FILE *f = at(handle);
    if (!f || whence < 0 || whence > 2) return -1;
    if (std::fseek(f, offset, whence) != 0) return -1;
    return (int32_t)std::ftell(f);
}

int32_t LinTosFileBackend::tell(int32_t handle)
{
    FILE *f = at(handle);
    return f ? (int32_t)std::ftell(f) : -1;
}

bool LinTosFileBackend::eof(int32_t handle)
{
    FILE *f = at(handle);
    return !f || std::feof(f) != 0;
}

void LinTosFileBackend::close(int32_t handle)
{
    FILE *f = at(handle);
    if (!f) return;
    std::fclose(f);
    slots_[handle - 1].f = nullptr;
}

bool LinTosFileBackend::listDir(const std::string& path,
                                std::vector<lava::FileBackend::DirEntry>& out)
{
    DIR *dir = opendir(path.c_str());
    if (!dir) return false;
    struct dirent *e;
    while ((e = readdir(dir)) != nullptr) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        lava::FileBackend::DirEntry item;
        item.name = e->d_name;
        const std::string full = path + "/" + e->d_name;
        struct stat st;
        const bool ok = (stat(full.c_str(), &st) == 0);
        item.directory = ok && S_ISDIR(st.st_mode);
        item.size = ok ? (uint32_t)st.st_size : 0;
        out.push_back(std::move(item));
    }
    closedir(dir);
    return true;
}

bool LinTosFileBackend::statPath(const std::string& path, bool& directory, uint32_t& size)
{
    struct stat st;
    if (stat(path.c_str(), &st) != 0) return false;
    directory = S_ISDIR(st.st_mode) != 0;
    size = (uint32_t)st.st_size;
    return true;
}

bool LinTosFileBackend::makeDir(const std::string& path)
{
    return mkdir(path.c_str(), 0755) == 0;
}

bool LinTosFileBackend::removeFile(const std::string& path)
{
    if (std::remove(path.c_str()) == 0) return true;
    return rmdir(path.c_str()) == 0;
}
