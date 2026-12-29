#include <windows.h>
#include <processthreadsapi.h>
#include <psapi.h>
#include <stdio.h>
#include <string.h>

static int g_pass = 0, g_total = 0;
#define CHECK(expr, msg) do { g_total++; if (expr) g_pass++; else { printf("FAIL: %s at line %d err=%lu\n", msg, __LINE__, (unsigned long)GetLastError()); return 1; } } while (0)

int main(void)
{
    MEMORYSTATUSEX ms;
    memset(&ms, 0, sizeof(ms));
    ms.dwLength = sizeof(ms);
    CHECK(GlobalMemoryStatusEx(&ms), "GlobalMemoryStatusEx succeeds");
    CHECK(ms.ullTotalPhys > 0 && ms.ullAvailPhys <= ms.ullTotalPhys, "memory totals sane");
    CHECK(ms.dwMemoryLoad <= 100, "memory load percentage sane");

    MEMORYSTATUS oldms;
    memset(&oldms, 0, sizeof(oldms));
    oldms.dwLength = sizeof(oldms);
    GlobalMemoryStatus(&oldms);
    CHECK(oldms.dwTotalPhys > 0, "GlobalMemoryStatus legacy struct filled");

    ULARGE_INTEGER freeb, totalb, totalfree;
    CHECK(GetDiskFreeSpaceExA(".", &freeb, &totalb, &totalfree), "GetDiskFreeSpaceExA succeeds");
    CHECK(totalb.QuadPart > 0 && totalfree.QuadPart <= totalb.QuadPart, "disk bytes sane");
    DWORD spc = 0, bps = 0, freec = 0, totalc = 0;
    CHECK(GetDiskFreeSpaceA(".", &spc, &bps, &freec, &totalc), "GetDiskFreeSpaceA succeeds");
    CHECK(spc >= 1 && bps >= 512 && totalc >= 1, "GetDiskFreeSpaceA fields sane");

    DWORD pids[512]; DWORD needed = 0;
    CHECK(EnumProcesses(pids, sizeof(pids), &needed), "EnumProcesses succeeds");
    CHECK(needed >= sizeof(DWORD), "EnumProcesses returns at least one pid");
    DWORD self = GetCurrentProcessId();
    BOOL saw_self = FALSE;
    for (DWORD i = 0; i < needed / sizeof(DWORD) && i < 512; ++i) if (pids[i] == self) saw_self = TRUE;
    CHECK(saw_self, "EnumProcesses contains current process");

    HANDLE proc = GetCurrentProcess();
    char image[MAX_PATH];
    DWORD n = GetProcessImageFileNameA(proc, image, sizeof(image));
    CHECK(n > 0 && image[0] != 0, "GetProcessImageFileNameA current process");
    WCHAR wimage[MAX_PATH];
    CHECK(GetProcessImageFileNameW(proc, wimage, MAX_PATH) > 0 && wimage[0] != 0, "GetProcessImageFileNameW current process");

    HMODULE mods[8]; DWORD modneeded = 0;
    CHECK(EnumProcessModules(proc, mods, sizeof(mods), &modneeded), "EnumProcessModules current process");
    CHECK(modneeded >= sizeof(HMODULE) && mods[0] != 0, "module handle returned");
    MODULEINFO mi;
    CHECK(GetModuleInformation(proc, mods[0], &mi, sizeof(mi)), "GetModuleInformation current module");
    CHECK(mi.lpBaseOfDll != NULL && mi.SizeOfImage > 0, "MODULEINFO fields sane");
    char module_path[MAX_PATH];
    CHECK(GetModuleFileNameExA(proc, mods[0], module_path, sizeof(module_path)) > 0, "GetModuleFileNameExA current module");
    char base[MAX_PATH];
    CHECK(GetModuleBaseNameA(proc, mods[0], base, sizeof(base)) > 0, "GetModuleBaseNameA current module");

    printf("PASS: v1060 PSAPI/memory/disk authority: %d/%d passed\n", g_pass, g_total);
    return 0;
}
