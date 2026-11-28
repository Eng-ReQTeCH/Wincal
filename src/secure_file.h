#pragma once
#include <windows.h>
#include <objbase.h>
#include <filesystem>
#include <vector>

inline bool SafeDataPath(const std::filesystem::path& path) {
    const auto parent = GetFileAttributesW(path.parent_path().c_str());
    const auto attributes = GetFileAttributesW(path.c_str());
    return parent != INVALID_FILE_ATTRIBUTES && !(parent & FILE_ATTRIBUTE_REPARSE_POINT) &&
        (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)));
}

inline std::vector<BYTE> ReadDataFile(const std::filesystem::path& path, size_t maximum) {
    if (!SafeDataPath(path)) return {};
    const auto file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return {};
    struct Close { HANDLE handle; ~Close() { CloseHandle(handle); } } close{file};
    BY_HANDLE_FILE_INFORMATION info{};
    LARGE_INTEGER size{};
    if (!GetFileInformationByHandle(file, &info) || (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) ||
        !GetFileSizeEx(file, &size) || size.QuadPart <= 0 || static_cast<ULONGLONG>(size.QuadPart) > maximum) return {};
    std::vector<BYTE> bytes(static_cast<size_t>(size.QuadPart));
    DWORD read{};
    if (!ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr) || read != bytes.size()) return {};
    return bytes;
}

inline bool WriteDataFile(const std::filesystem::path& path, const BYTE* bytes, DWORD length) {
    if (!SafeDataPath(path)) return false;
    GUID nonce{};
    if (FAILED(CoCreateGuid(&nonce))) return false;
    wchar_t name[40]{};
    if (!StringFromGUID2(nonce, name, _countof(name))) return false;
    auto staging = path.parent_path() / (std::wstring(name) + L".tmp");
    const auto file = CreateFileW(staging.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written{};
    bool ok = WriteFile(file, bytes, length, &written, nullptr) && written == length && FlushFileBuffers(file);
    CloseHandle(file);
    if (ok && SafeDataPath(path)) ok = MoveFileExW(staging.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    else ok = false;
    if (!ok) DeleteFileW(staging.c_str());
    return ok;
}
