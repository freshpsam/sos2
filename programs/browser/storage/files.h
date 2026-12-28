#pragma once
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// The browser's files on /data (files.cpp).
namespace SOS2 {
// The most an SOS2 file holds (user_abi.h).
constexpr uint64_t fileLimit = 32 * 1024 * 1024;

// The names in a directory. errno tells why they are not all of them, or is 0.
std::vector<std::string> names(const std::string &directory);
// Whether the directory is there, made now if it was not.
bool makeDirectory(const std::string &directory);
// False if something is left.
bool removeTree(const std::string &path);
// The bytes the files under directory hold.
int64_t treeBytes(const std::string &directory);
// Bytes read or written whole, or false.
bool readAll(int fd, std::span<uint8_t>);
bool writeAll(int fd, std::span<const uint8_t>);
// Writes bytes of the file at a path to an open one.
bool copyInto(int fd, const char *path, uint64_t offset, uint64_t length);
// Replaces a file by one written beside it and renamed over it, so that
// another process reads the old file or the new, whole.
bool replaceFile(const std::string &path, std::span<const uint8_t>);
std::string hex(uint64_t);
// A file name for text: 16 hex digits of its SHA-256 hash, which two texts
// share once in 2^64.
std::string hashedName(std::string_view);

// The next values a persistent decoder holds, or false.
template <typename Decoder, typename... Values> bool next(Decoder &decoder, Values &...values) {
    auto one = [&]<typename T>(T &value) {
        std::optional<T> item;
        decoder >> item;
        if (item) value = std::move(*item);
        return !!item;
    };
    return (one(values) && ...);
}
}
