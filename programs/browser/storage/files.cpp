#include "config.h"
#include "files.h"
#include <mbedtls/sha256.h>
#include <wtf/CryptographicallyRandomNumber.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>

namespace SOS2 {
std::string hex(uint64_t value) {
    char text[17];
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(value));
    return text;
}

std::vector<std::string> names(const std::string &directory) {
    std::vector<std::string> result;
    errno = ENOMEM; // of which opendir may not tell
    if (DIR *dir = opendir(directory.c_str())) {
        errno = 0;
        while (auto *entry = readdir(dir)) {
            std::string_view name = entry->d_name;
            if (name != "." && name != "..") result.emplace_back(name);
        }
        int error = errno;
        closedir(dir);
        errno = error;
    }
    return result;
}

bool makeDirectory(const std::string &directory) {
    return !mkdir(directory.c_str(), 0700) || errno == EEXIST;
}

bool removeTree(const std::string &path) {
    struct stat info;
    if (stat(path.c_str(), &info)) return errno == ENOENT;
    if (!S_ISDIR(info.st_mode)) return !unlink(path.c_str()) || errno == ENOENT;
    for (auto &name : names(path)) removeTree(path + '/' + name);
    return !rmdir(path.c_str()) || errno == ENOENT;
}

int64_t treeBytes(const std::string &directory) {
    int64_t total = 0;
    std::vector<std::string> pending{directory};
    while (!pending.empty()) {
        auto path = std::move(pending.back());
        pending.pop_back();
        for (auto &name : names(path)) {
            auto child = path + '/' + name;
            struct stat info;
            if (stat(child.c_str(), &info)) continue;
            if (S_ISDIR(info.st_mode)) pending.push_back(std::move(child));
            else total += info.st_size;
        }
    }
    return total;
}

bool readAll(int fd, std::span<uint8_t> data) {
    return ::read(fd, data.data(), data.size()) == ssize_t(data.size());
}

bool writeAll(int fd, std::span<const uint8_t> data) {
    // After a short write, the next one says why (ENOSPC).
    while (!data.empty()) {
        ssize_t n = ::write(fd, data.data(), data.size());
        if (n <= 0) return false;
        data = data.subspan(size_t(n));
    }
    return true;
}

bool copyInto(int fd, const char *path, uint64_t offset, uint64_t length) {
    int source = ::open(path, O_RDONLY);
    if (source < 0) return false;
    std::vector<uint8_t> buffer(std::min<uint64_t>(length, 65536));
    bool copied = lseek(source, off_t(offset), SEEK_SET) >= 0;
    errno = 0;
    while (copied && length) {
        auto part = std::span(buffer).first(std::min<uint64_t>(length, buffer.size()));
        copied = readAll(source, part) && writeAll(fd, part);
        length -= part.size();
    }
    int error = errno;
    ::close(source);
    errno = error;
    return copied;
}

bool replaceFile(const std::string &path, std::span<const uint8_t> data) {
    auto part = path + '.' + hex(cryptographicallyRandomNumber<uint64_t>());
    int fd = ::open(part.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return false;
    bool written = writeAll(fd, data);
    if (!::close(fd) && written && !::rename(part.c_str(), path.c_str())) return true;
    ::unlink(part.c_str());
    return false;
}

std::string hashedName(std::string_view text) {
    unsigned char digest[32];
    mbedtls_sha256(reinterpret_cast<const unsigned char *>(text.data()), text.size(), digest, 0);
    uint64_t start;
    memcpy(&start, digest, sizeof start);
    // 16 digits, which leave a name in the files a store keeps room within
    // USER_PATH_MAX (127 bytes): service workers nest two of them.
    return hex(__builtin_bswap64(start));
}
}
