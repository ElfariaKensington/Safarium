#pragma once

#if defined(_WIN32) && defined(SAFARIUM_SWIFT_BRIDGE)
#include <windows.h>
#include <filesystem>
#include <cstdio>

namespace safarium {
inline FARPROC swiftBridgeSymbol(const char* name) {
    // Keep the Swift runtime loaded until process exit.
    static HMODULE module = []() -> HMODULE {
        wchar_t path[32768];
        DWORD length = GetModuleFileNameW(nullptr, path, 32768);
        if (!length || length >= 32768) return nullptr;
        auto dll = std::filesystem::path(path).parent_path() / L"SafariumSwift.dll";
        HMODULE handle = LoadLibraryExW(dll.c_str(), nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (!handle)
            std::fprintf(stderr, "[Safarium] Swift bridge could not be loaded (error %lu)\n", GetLastError());
        return handle;
    }();
    return module ? GetProcAddress(module, name) : nullptr;
}
}
#endif
