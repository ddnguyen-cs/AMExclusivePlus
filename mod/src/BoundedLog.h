#pragma once

#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>

namespace ammod::logging {

inline std::filesystem::path BackupPath(const std::filesystem::path& path,
                                        unsigned index) {
    return std::filesystem::path(path.wstring() + L"." + std::to_wstring(index));
}

inline void RotateIfNeeded(const std::filesystem::path& path,
                           std::uintmax_t maxBytes,
                           unsigned backups) noexcept {
    if (maxBytes == 0 || backups == 0) return;
    try {
        std::error_code ec;
        if (!std::filesystem::exists(path, ec) || ec) return;
        const auto size = std::filesystem::file_size(path, ec);
        if (ec || size < maxBytes) return;

        for (unsigned index = backups; index > 0; --index) {
            const auto destination = BackupPath(path, index);
            std::filesystem::remove(destination, ec);
            ec.clear();
            const auto source = index == 1 ? path : BackupPath(path, index - 1);
            if (!std::filesystem::exists(source, ec) || ec) {
                ec.clear();
                continue;
            }
            std::filesystem::rename(source, destination, ec);
            ec.clear();
        }
    } catch (...) {
    }
}

inline std::string Utf8(std::wstring_view value) noexcept {
    if (value.empty() || value.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        return {};
    }
    try {
        const int sourceLength = static_cast<int>(value.size());
        const int bytes = WideCharToMultiByte(CP_UTF8, 0, value.data(), sourceLength,
                                              nullptr, 0, nullptr, nullptr);
        if (bytes <= 0) return {};
        std::string result(static_cast<std::size_t>(bytes), '\0');
        if (WideCharToMultiByte(CP_UTF8, 0, value.data(), sourceLength,
                                result.data(), bytes, nullptr, nullptr) != bytes) {
            return {};
        }
        return result;
    } catch (...) {
        return {};
    }
}

namespace detail {

struct OpenLogHandle final {
    HANDLE handle{INVALID_HANDLE_VALUE};
    std::uintmax_t sizeBytes{};

    ~OpenLogHandle() { Close(); }
    void Close() noexcept {
        if (handle != INVALID_HANDLE_VALUE) {
            CloseHandle(handle);
            handle = INVALID_HANDLE_VALUE;
        }
        sizeBytes = 0;
    }
};

inline HANDLE OpenAppendHandle(const std::filesystem::path& path,
                               std::uintmax_t& outSize) noexcept {
    outSize = 0;
    HANDLE h = CreateFileW(
        path.c_str(),
        FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;
    LARGE_INTEGER fileSize{};
    if (GetFileSizeEx(h, &fileSize) && fileSize.QuadPart > 0) {
        outSize = static_cast<std::uintmax_t>(fileSize.QuadPart);
    }
    return h;
}

} // namespace detail

inline void AppendWideLine(const std::filesystem::path& path,
                           std::mutex& mutex,
                           std::wstring_view line,
                           std::uintmax_t maxBytes,
                           unsigned backups = 2) noexcept {
    if (path.empty()) return;
    try {
        std::string utf8 = Utf8(line);
        if (utf8.empty() && !line.empty()) return;
        utf8.push_back('\n');

        std::lock_guard lock(mutex);
        static std::mutex handlesMutex;
        std::lock_guard handleLock(handlesMutex);
        // Keep one persistent handle per log path to avoid per-line open/stat/close
        // syscalls and antivirus close-scan stalls on hot paths.
        static std::unordered_map<std::wstring, detail::OpenLogHandle> handles;
        auto& entry = handles[path.wstring()];

        if (entry.handle != INVALID_HANDLE_VALUE && maxBytes != 0 && backups != 0 &&
            entry.sizeBytes + utf8.size() >= maxBytes) {
            entry.Close();
            RotateIfNeeded(path, maxBytes, backups);
        }
        if (entry.handle == INVALID_HANDLE_VALUE) {
            RotateIfNeeded(path, maxBytes, backups);
            entry.handle = detail::OpenAppendHandle(path, entry.sizeBytes);
            if (entry.handle == INVALID_HANDLE_VALUE) return;
        }

        DWORD written{};
        if (WriteFile(entry.handle, utf8.data(), static_cast<DWORD>(utf8.size()),
                      &written, nullptr)) {
            entry.sizeBytes += written;
        } else {
            // Handle became invalid (e.g., external deletion/move); reopen once.
            entry.Close();
            entry.handle = detail::OpenAppendHandle(path, entry.sizeBytes);
            if (entry.handle != INVALID_HANDLE_VALUE &&
                WriteFile(entry.handle, utf8.data(), static_cast<DWORD>(utf8.size()),
                          &written, nullptr)) {
                entry.sizeBytes += written;
            }
        }
    } catch (...) {
    }
}

} // namespace ammod::logging
