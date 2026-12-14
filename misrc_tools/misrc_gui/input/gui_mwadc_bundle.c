/*
 * MISRC GUI - mwadc_ffi.dll bundled inside MISRC.exe (Windows), see gui_mwadc_bundle.h.
 * MISRC-owned (not part of the mwadc mirror). No raylib headers here: windows.h is safe.
 */

#include "gui_mwadc_bundle.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32) && defined(MWADC_BUNDLED_DLL)

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "../../../third_party/mwadc/ffi/include/mwadc.h" // MWADC_API_VERSION

#define BUNDLE_RES_NAME L"MWADC_FFI_DLL" // misrc_gui/assets/mwadc_bundle.rc.in
#define PATH_CAP 1024

static int s_state;      // 0 = not tried, 1 = loaded, 2 = nothing to do, -1 = failed
static HMODULE s_module;

static uint64_t fnv1a64(const unsigned char *p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

static bool sibling_dll_present(void) {
    wchar_t path[PATH_CAP];
    DWORD n = GetModuleFileNameW(NULL, path, PATH_CAP);
    if (!n || n >= PATH_CAP) return false;
    wchar_t *slash = wcsrchr(path, L'\\');
    if (!slash || (size_t)(slash - path) + 16 >= PATH_CAP) return false;
    wcscpy(slash + 1, L"mwadc_ffi.dll");
    return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

static bool ensure_dir(const wchar_t *dir) {
    return CreateDirectoryW(dir, NULL) || GetLastError() == ERROR_ALREADY_EXISTS;
}

static bool file_has_size(const wchar_t *path, DWORD size) {
    WIN32_FILE_ATTRIBUTE_DATA fa;
    return GetFileAttributesExW(path, GetFileExInfoStandard, &fa) && fa.nFileSizeHigh == 0 && fa.nFileSizeLow == size;
}

// %LOCALAPPDATA%\MISRC-GUI\mwadc\<hash>\mwadc_ffi.dll, written whole (temp file + rename) if absent.
static bool extract(const void *data, DWORD size, wchar_t *out) {
    wchar_t dir[PATH_CAP];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", dir, PATH_CAP);
    if (!n || n >= PATH_CAP - 96) {
        n = GetTempPathW(PATH_CAP, dir);
        if (!n || n >= PATH_CAP - 96) return false;
        if (dir[n - 1] == L'\\') dir[n - 1] = 0;
    }
    const uint64_t hash = fnv1a64(data, size);
    wcscat(dir, L"\\MISRC-GUI");
    if (!ensure_dir(dir)) return false;
    wcscat(dir, L"\\mwadc");
    if (!ensure_dir(dir)) return false;
    wchar_t leaf[32];
    swprintf(leaf, 32, L"\\%016llx", (unsigned long long)hash);
    wcscat(dir, leaf);
    if (!ensure_dir(dir)) return false;
    swprintf(out, PATH_CAP, L"%ls\\mwadc_ffi.dll", dir);
    if (file_has_size(out, size)) return true; // this build, extracted before (the folder is its hash)
    wchar_t tmp[PATH_CAP];
    swprintf(tmp, PATH_CAP, L"%ls\\mwadc_ffi.%lu.tmp", dir, (unsigned long)GetCurrentProcessId());
    HANDLE h = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const BOOL ok = WriteFile(h, data, size, &written, NULL) && written == size;
    CloseHandle(h);
    if (!ok || !MoveFileExW(tmp, out, MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmp);
        return file_has_size(out, size); // another instance may have put it there first
    }
    return true;
}

int gui_mwadc_bundle_preload(void) {
    if (s_state) return s_state == 1 ? 1 : s_state == 2 ? 0 : -1;
    s_state = -1;
    if (sibling_dll_present()) {
        s_state = 2;
        return 0;
    }
    HMODULE self = GetModuleHandleW(NULL);
    HRSRC res = FindResourceW(self, BUNDLE_RES_NAME, MAKEINTRESOURCEW(10) /* RT_RCDATA */);
    if (!res) {
        s_state = 2;
        return 0;
    }
    const DWORD size = SizeofResource(self, res);
    HGLOBAL g = LoadResource(self, res);
    const void *data = g ? LockResource(g) : NULL;
    if (!data || !size) {
        fprintf(stderr, "[MWADC] bundled mwadc_ffi.dll: resource unreadable\n");
        return -1;
    }
    wchar_t path[PATH_CAP];
    if (!extract(data, size, path)) {
        fprintf(stderr, "[MWADC] bundled mwadc_ffi.dll: could not extract it (error %lu)\n", (unsigned long)GetLastError());
        return -1;
    }
    s_module = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!s_module) {
        fprintf(stderr, "[MWADC] bundled mwadc_ffi.dll: LoadLibrary %ls failed (error %lu)\n", path, (unsigned long)GetLastError());
        return -1;
    }
    fprintf(stderr, "[MWADC] bundled mwadc_ffi.dll (%lu bytes) loaded from %ls\n", (unsigned long)size, path);
    s_state = 1;
    return 1;
}

int gui_mwadc_bundle_smoke_test(void) {
    const char *req = getenv("MISRC_SMOKE_REQUIRE_MWADC");
    const bool required = req && strcmp(req, "1") == 0;
    const int r = gui_mwadc_bundle_preload();
    if (r == 0) {
        fprintf(stderr, "[MWADC] smoke: no bundled mwadc_ffi.dll%s\n", required ? " (required)" : "");
        return required ? 1 : 0;
    }
    if (r < 0) return 1;
    FARPROC p = GetProcAddress(s_module, "mwadc_api_version");
    if (!p) {
        fprintf(stderr, "[MWADC] smoke: bundled mwadc_ffi.dll lacks mwadc_api_version\n");
        return 1;
    }
    uint32_t (*api)(void);
    memcpy(&api, &p, sizeof(api));
    const uint32_t v = api();
    if (v != MWADC_API_VERSION) {
        fprintf(stderr, "[MWADC] smoke: bundled mwadc_ffi.dll API %u, expected %u\n", v, MWADC_API_VERSION);
        return 1;
    }
    fprintf(stderr, "[MWADC] smoke: bundled mwadc_ffi.dll API %u OK\n", v);
    return 0;
}

#else /* no bundle in this build */

int gui_mwadc_bundle_preload(void) { return 0; }

int gui_mwadc_bundle_smoke_test(void) {
    // CI asks for the bundle: a build that lost -Dmwadc_dll must not pass.
    const char *req = getenv("MISRC_SMOKE_REQUIRE_MWADC");
    if (req && strcmp(req, "1") == 0) {
        fprintf(stderr, "[MWADC] smoke: this build has no bundled mwadc_ffi.dll (required)\n");
        return 1;
    }
    return 0;
}

#endif
