#pragma once
#include <bcrypt.h>

// Pin a single, documented fixture pair. Hash and inspect the same bytes.
// No firmware data or filenames cross the driver boundary.
static BYTE *ReadPinned(const WCHAR *path, DWORD size, const char *expected)
{
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (file == INVALID_HANDLE_VALUE) return NULL;
    BY_HANDLE_FILE_INFORMATION info;
    BYTE *data = NULL;
    DWORD read = 0;
    if (GetFileType(file) == FILE_TYPE_DISK && GetFileInformationByHandle(file, &info) &&
        !(info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) &&
        !info.nFileSizeHigh && info.nFileSizeLow == size) {
        data = HeapAlloc(GetProcessHeap(), 0, size);
    }
    BOOL ok = data && ReadFile(file, data, size, &read, NULL) && read == size;
    CloseHandle(file);
    if (!data) return NULL;
    BYTE digest[32];
    if (ok && BCRYPT_SUCCESS(BCryptHash(BCRYPT_SHA256_ALG_HANDLE, NULL, 0, data, size,
                                      digest, sizeof(digest)))) {
        char hex[65];
        for (unsigned i = 0; i < sizeof(digest); ++i)
            sprintf_s(hex + 2 * i, sizeof(hex) - 2 * i, "%02X", (unsigned int)digest[i]);
        if (!strcmp(hex, expected)) return data;
    }
    HeapFree(GetProcessHeap(), 0, data);
    return NULL;
}
