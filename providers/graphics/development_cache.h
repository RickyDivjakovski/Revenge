#pragma once

#include <windows.h>
#include <bcrypt.h>
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>
#include <new>

namespace revenge::development {
using Digest = std::array<unsigned char, 32>;

class CacheKey {
public:
    CacheKey() {
        valid = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0 &&
            BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) >= 0;
    }
    ~CacheKey() {
        if (hash) BCryptDestroyHash(hash);
        if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
    }
    CacheKey(const CacheKey&) = delete;
    CacheKey& operator=(const CacheKey&) = delete;

    void append(const void* data, size_t bytes) {
        if (!bytes || !valid) return;
        valid = bytes <= MAXDWORD && BCryptHashData(hash,
            const_cast<unsigned char*>(static_cast<const unsigned char*>(data)), static_cast<ULONG>(bytes), 0) >= 0;
    }

    template<class T> void value(const T& data) { append(&data, sizeof data); }

    void blob(const void* data, size_t bytes) {
        value(static_cast<uint64_t>(bytes));
        append(data, bytes);
    }

    std::optional<Digest> finish() {
        Digest digest{};
        if (!valid || BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0) < 0) return {};
        valid = false;
        return digest;
    }
private:
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    bool valid = false;
};

inline std::optional<Digest> digest_of(const void* data, size_t bytes) {
    CacheKey hash;
    hash.append(data, bytes);
    return hash.finish();
}

inline bool module_file_identity(HMODULE module, WIN32_FILE_ATTRIBUTE_DATA& info) {
    wchar_t path[1024]{};
    const DWORD length = module ? GetModuleFileNameW(module, path, 1024) : 0;
    return length && length < 1024 && GetFileAttributesExW(path, GetFileExInfoStandard, &info);
}

// Fixed indexed slots give the disk cache a hard limit even across concurrent
// launches and interrupted writes. A collision is a miss, never a cache hit.
class DevelopmentCache {
public:
    DevelopmentCache(const wchar_t* prefix, unsigned slots, DWORD max_blob)
        : prefix(prefix), slots(slots), max_blob(max_blob) {
        wchar_t disabled[2]{};
        if (GetEnvironmentVariableW(L"REVENGE_DISABLE_GRAPHICS_CACHE", disabled, 2) == 1 && disabled[0] == L'1') return;
        wchar_t path[1024]{};
        const DWORD length = GetEnvironmentVariableW(L"REVENGE_DEVELOPMENT_CACHE", path, 1024);
        if (!length || length >= 1024) return;
        const DWORD attributes = GetFileAttributesW(path);
        if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY) ||
            (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) return;
        try { directory.assign(path, length); } catch (const std::bad_alloc&) {}
        generation_length = GetEnvironmentVariableW(L"REVENGE_GRAPHICS_CACHE_GENERATION", generation.data(),
            static_cast<DWORD>(generation.size()));
        if (generation_length >= generation.size()) generation_length = 0;
    }

    bool enabled() const { return !directory.empty(); }
    void add_generation(CacheKey& key) const { key.blob(generation.data(), generation_length * sizeof(wchar_t)); }

    std::vector<unsigned char> read(const Digest& key) const {
        if (!enabled()) return {};
        try {
            const auto path = slot_path(key);
            File file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
            BY_HANDLE_FILE_INFORMATION info{};
            if (!regular_file(file.handle, info)) return {};
            Header header{};
            if (!read_bytes(file.handle, &header, sizeof header) || header.version != version || header.key != key ||
                !header.length || header.length > max_blob || info.nFileSizeHigh ||
                info.nFileSizeLow != sizeof header + header.length) return {};
            std::vector<unsigned char> data(header.length);
            if (!read_bytes(file.handle, data.data(), header.length) ||
                digest_of(data.data(), data.size()) != std::optional<Digest>(header.content)) return {};
            return data;
        } catch (const std::bad_alloc&) { return {}; }
    }

    bool write(const Digest& key, const void* bytes, size_t size) const {
        if (!enabled() || !size || size > max_blob) return false;
        const auto content = digest_of(bytes, size);
        if (!content) return false;
        try {
            const auto path = slot_path(key);
            const auto temporary = path + L".tmp";
            File file(CreateFileW(temporary.c_str(), GENERIC_WRITE | DELETE, FILE_SHARE_DELETE, nullptr,
                OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
            BY_HANDLE_FILE_INFORMATION info{};
            if (!regular_file(file.handle, info) || info.nNumberOfLinks != 1 || !SetEndOfFile(file.handle)) return false;
            const Header header{version, static_cast<DWORD>(size), key, *content};
            return write_bytes(file.handle, &header, sizeof header) && write_bytes(file.handle, bytes, header.length) &&
                MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
        } catch (const std::bad_alloc&) { return false; }
    }
private:
    struct File {
        HANDLE handle;
        explicit File(HANDLE handle) : handle(handle) {}
        ~File() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
        File(const File&) = delete;
        File& operator=(const File&) = delete;
    };
    struct Header { DWORD version, length; Digest key, content; };
    static constexpr DWORD version = 1;

    static bool regular_file(HANDLE handle, BY_HANDLE_FILE_INFORMATION& info) {
        return handle != INVALID_HANDLE_VALUE && GetFileInformationByHandle(handle, &info) &&
            !(info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY));
    }
    static bool read_bytes(HANDLE handle, void* data, DWORD bytes) {
        DWORD read = 0;
        return ReadFile(handle, data, bytes, &read, nullptr) && read == bytes;
    }
    static bool write_bytes(HANDLE handle, const void* data, DWORD bytes) {
        DWORD written = 0;
        return WriteFile(handle, data, bytes, &written, nullptr) && written == bytes;
    }
    std::wstring slot_path(const Digest& key) const {
        return directory + L"\\" + prefix + std::to_wstring(key[0] % slots) + L".bin";
    }

    std::wstring directory;
    const wchar_t* prefix;
    unsigned slots;
    DWORD max_blob;
    std::array<wchar_t, 65> generation{};
    DWORD generation_length = 0;
};
}
