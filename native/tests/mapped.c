/* SPDX-License-Identifier: GPL-3.0-only */
/* Read only the disposable fixtures selected by Test-GuestMapped.ps1. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CRC_STATUS 0xc000003fu
#define REQUIRE(condition) do { if (!(condition)) { \
    fprintf(stderr, "Failed line %d: %s (Win32 %lu)\n", __LINE__, #condition, GetLastError()); \
    return 1; \
} } while (0)

/* The negative case must fail on the very first byte of the requested
 * view. An unrelated exception or an error from opening the file fails. */
static int PageError(const EXCEPTION_RECORD *record, const BYTE *address, DWORD *status)
{
    if (record->ExceptionCode != EXCEPTION_IN_PAGE_ERROR || record->NumberParameters < 3 ||
        record->ExceptionInformation[0] != 0 || record->ExceptionInformation[1] != (ULONG_PTR)address)
        return EXCEPTION_CONTINUE_SEARCH;
    *status = (DWORD)record->ExceptionInformation[2];
    return EXCEPTION_EXECUTE_HANDLER;
}

static BOOL RejectCorrupt(const BYTE *view)
{
    DWORD status = 0;
    __try {
        (void)*(const volatile BYTE *)view;
    } __except (PageError(GetExceptionInformation()->ExceptionRecord, view, &status)) {
        printf("In-page error 0x%08lx, status 0x%08lx\n", GetExceptionCode(), status);
        return status == CRC_STATUS;
    }
    return FALSE;
}

static int CheckData(const BYTE *view, const BYTE *tail, DWORD offset, DWORD size,
                     DWORD pageSize, const wchar_t *expected)
{
    BYTE *copy = malloc(size);
    REQUIRE(copy);
    /* Fault the last page first. Only inspect the committed remainder
     * of that page, never the page after a page-aligned file. */
    DWORD last = (size - 1) / pageSize * pageSize;
    MEMORY_BASIC_INFORMATION info;
    REQUIRE(VirtualQuery(view + last, &info, sizeof(info)) == sizeof(info));
    REQUIRE(info.State == MEM_COMMIT && info.Type == MEM_MAPPED && info.Protect == PAGE_READONLY);
    REQUIRE((const BYTE *)info.BaseAddress + info.RegionSize >= view + last + pageSize);
    for (DWORD i = size; i < last + pageSize; ++i)
        REQUIRE(view[i] == 0);
    for (DWORD end = size; end; ) {
        DWORD start = (end - 1) / pageSize * pageSize;
        memcpy(copy + start, view + start, end - start);
        end = start;
    }
    if (tail) REQUIRE(memcmp(tail, copy + offset, size - offset) == 0);

    BYTE hash[32];
    wchar_t hex[65];
    REQUIRE(BCryptHash(BCRYPT_SHA256_ALG_HANDLE, NULL, 0, copy, size, hash, sizeof(hash)) == 0);
    free(copy);
    for (DWORD i = 0; i < sizeof(hash); ++i)
        swprintf_s(hex + i * 2, 3, L"%02x", (unsigned)hash[i]);
    REQUIRE(!_wcsicmp(expected, hex));
    return 0;
}

int wmain(int argc, wchar_t **argv)
{
    REQUIRE(argc == 3);
    const wchar_t *path = argv[1];
    BOOL corrupt = !wcscmp(argv[2], L"corrupt");
    REQUIRE(corrupt || wcslen(argv[2]) == 64);
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    SYSTEM_INFO system;
    GetSystemInfo(&system);

    /* OPEN_EXISTING only. No test writes to a file or mapped page. */
    HANDLE write = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               NULL, OPEN_EXISTING, 0, NULL);
    DWORD denied = GetLastError();
    REQUIRE(write == INVALID_HANDLE_VALUE && (denied == ERROR_WRITE_PROTECT || denied == ERROR_ACCESS_DENIED));
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, NULL);
    REQUIRE(file != INVALID_HANDLE_VALUE);
    LARGE_INTEGER length;
    REQUIRE(GetFileSizeEx(file, &length) && length.QuadPart > 0 && length.QuadPart <= 16 * 1024 * 1024);
    DWORD size = length.LowPart;
    REQUIRE(!CreateFileMappingW(file, NULL, PAGE_READWRITE, 0, 0, NULL) && GetLastError() == ERROR_ACCESS_DENIED);
    HANDLE section = CreateFileMappingW(file, NULL, PAGE_READONLY, 0, 0, NULL);
    REQUIRE(section);
    REQUIRE(!MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, 0) && GetLastError() == ERROR_ACCESS_DENIED);
    const BYTE *view = MapViewOfFile(section, FILE_MAP_READ, 0, 0, 0);
    REQUIRE(view);
    DWORD offset = (size - 1) / system.dwAllocationGranularity * system.dwAllocationGranularity;
    const BYTE *tail = NULL;
    if (offset && !corrupt) {
        tail = MapViewOfFile(section, FILE_MAP_READ, 0, offset, 0);
        REQUIRE(tail);
    }
    REQUIRE(CloseHandle(section));
    REQUIRE(CloseHandle(file));

    if (corrupt) {
        REQUIRE(RejectCorrupt(view));
    } else {
        REQUIRE(!CheckData(view, tail, offset, size, system.dwPageSize, argv[2]));
    }
    if (tail) REQUIRE(UnmapViewOfFile(tail));
    REQUIRE(UnmapViewOfFile(view));

    /* Reopen independently and compare the ordinary read status at the
     * damaged byte or the logical EOF, even if the view was page rounded. */
    file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    REQUIRE(file != INVALID_HANDLE_VALUE);
    if (!corrupt) REQUIRE(SetFilePointerEx(file, length, NULL, FILE_BEGIN));
    BYTE value = 0xa5;
    DWORD transferred = 1;
    BOOL ok = ReadFile(file, &value, 1, &transferred, NULL);
    DWORD error = GetLastError();
    REQUIRE(corrupt ? (!ok && error == ERROR_CRC) : ok);
    REQUIRE(transferred == 0 && value == 0xa5);
    REQUIRE(CloseHandle(file));
    printf("PASS %ls %lu bytes, %s, write denied %lu\n", path, size,
           corrupt ? "CRC rejected twice" : "mapped SHA-256 and EOF", denied);
    return 0;
}
