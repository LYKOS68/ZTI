/* myOS v1060 PSAPI compatibility floor.
   This is a source/link compatibility layer for common process/module probes.
   It intentionally uses host /proc snapshots today; it does not claim a full
   NT process-enumeration provider or cross-bitness module loader view. */
#include <windows.h>
#include <psapi.h>
#include <processthreadsapi.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int myps_is_numeric(const char* s)
{
    if (!s || !*s) return 0;
    for (; *s; ++s) if (!isdigit((unsigned char)*s)) return 0;
    return 1;
}

static DWORD myps_last_dword_in_line(const char* s, DWORD fallback)
{
    DWORD out = fallback;
    if (!s) return out;
    while (*s) {
        while (*s && !isdigit((unsigned char)*s)) ++s;
        if (!*s) break;
        unsigned long v = strtoul(s, (char**)&s, 10);
        if (v && v <= 0xfffffffful) out = (DWORD)v;
    }
    return out;
}

static DWORD myps_public_pid_from_host(DWORD hostPid)
{
    char status[64];
    snprintf(status, sizeof(status), "/proc/%lu/status", (unsigned long)hostPid);
    FILE* f = fopen(status, "r");
    if (!f) return hostPid;
    DWORD out = hostPid;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "NSpid:", 6) == 0) {
            out = myps_last_dword_in_line(line + 6, hostPid);
            break;
        }
    }
    fclose(f);
    return out ? out : hostPid;
}

static int myps_pid_seen(const DWORD* pids, DWORD count, DWORD pid)
{
    for (DWORD i = 0; i < count; ++i)
        if (pids[i] == pid) return 1;
    return 0;
}

static BOOL myps_proc_path_for_pid(DWORD pid, char* out, size_t cb)
{
    if (!pid || !out || cb == 0) return FALSE;
    if (pid == GetCurrentProcessId() || pid == (DWORD)getpid()) {
        snprintf(out, cb, "/proc/self");
        return TRUE;
    }
    char direct[64];
    snprintf(direct, sizeof(direct), "/proc/%lu/status", (unsigned long)pid);
    if (access(direct, R_OK) == 0 && myps_public_pid_from_host(pid) == pid) {
        snprintf(out, cb, "/proc/%lu", (unsigned long)pid);
        return TRUE;
    }
    DIR* d = opendir("/proc");
    if (!d) return FALSE;
    struct dirent* de;
    while ((de = readdir(d)) != NULL) {
        if (!myps_is_numeric(de->d_name)) continue;
        unsigned long host = strtoul(de->d_name, NULL, 10);
        if (!host || host > 0xfffffffful) continue;
        if (myps_public_pid_from_host((DWORD)host) == pid) {
            snprintf(out, cb, "/proc/%lu", host);
            closedir(d);
            return TRUE;
        }
    }
    closedir(d);
    return FALSE;
}

static DWORD myps_pid_from_process(HANDLE hProcess)
{
    uintptr_t hv = (uintptr_t)hProcess;
    if (!hProcess) return 0;
    /* myOS has historically used the Win32 pseudo-current-process value both
       as 32-bit 0xffffffff and pointer-sized -1 in different SDK lanes. Treat
       both as current so PSAPI callers do not trip over representation drift. */
    if (hv == (uintptr_t)0xffffffffu || hv == (uintptr_t)-1 || hProcess == GetCurrentProcess())
        return (DWORD)getpid();
    DWORD pid = GetProcessId(hProcess);
    if (!pid && GetLastError() == ERROR_INVALID_HANDLE && (hv & 0xffffffffu) == 0xffffffffu)
        pid = (DWORD)getpid();
    return pid;
}

static DWORD myps_copy_a(char* dst, DWORD nSize, const char* src)
{
    if (!dst || nSize == 0) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    if (!src) src = "";
    size_t n = strlen(src);
    if (n >= nSize) n = nSize - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
    return (DWORD)n;
}

static DWORD myps_copy_w(WCHAR* dst, DWORD nSize, const char* src)
{
    if (!dst || nSize == 0) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    if (!src) src = "";
    DWORD i = 0;
    for (; src[i] && i + 1 < nSize; ++i) dst[i] = (unsigned char)src[i];
    dst[i] = 0;
    return i;
}

static BOOL myps_process_exe(DWORD pid, char* out, size_t cb)
{
    if (!out || cb == 0) return FALSE;
    char proc[64], link[96];
    if (!myps_proc_path_for_pid(pid, proc, sizeof(proc))) return FALSE;
    snprintf(link, sizeof(link), "%s/exe", proc);
    ssize_t n = readlink(link, out, cb - 1);
    if (n < 0) {
        snprintf(link, sizeof(link), "%s/comm", proc);
        FILE* f = fopen(link, "r");
        if (!f) return FALSE;
        if (!fgets(out, (int)cb, f)) { fclose(f); return FALSE; }
        fclose(f);
        out[strcspn(out, "\r\n")] = 0;
        return TRUE;
    }
    out[n] = 0;
    return TRUE;
}

static BOOL myps_first_module(DWORD pid, uintptr_t* base, DWORD* size, char* path, size_t path_cb)
{
    char proc[64], maps[96];
    if (!myps_proc_path_for_pid(pid, proc, sizeof(proc))) return FALSE;
    snprintf(maps, sizeof(maps), "%s/maps", proc);
    FILE* f = fopen(maps, "r");
    if (!f) return FALSE;
    char line[1024];
    BOOL ok = FALSE;
    while (fgets(line, sizeof(line), f)) {
        unsigned long long lo = 0, hi = 0;
        char perm[8] = {0};
        char pbuf[768] = {0};
        int fields = sscanf(line, "%llx-%llx %7s %*s %*s %*s %767[^\n]", &lo, &hi, perm, pbuf);
        if (fields >= 3 && strchr(perm, 'x')) {
            if (base) *base = (uintptr_t)lo;
            if (size) *size = (hi > lo && hi - lo < 0xffffffffull) ? (DWORD)(hi - lo) : 0;
            if (path && path_cb) {
                const char* src = (fields >= 4 && pbuf[0]) ? pbuf : "";
                while (*src == ' ') src++;
                if (!*src) myps_process_exe(pid, path, path_cb);
                else { strncpy(path, src, path_cb-1); path[path_cb-1] = 0; }
            }
            ok = TRUE;
            break;
        }
    }
    fclose(f);
    if (!ok && path && path_cb) ok = myps_process_exe(pid, path, path_cb);
    return ok;
}

BOOL WINAPI EnumProcesses(DWORD *lpidProcess, DWORD cb, LPDWORD lpcbNeeded)
{
    if (!lpcbNeeded) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    *lpcbNeeded = 0;
    DIR* d = opendir("/proc");
    if (!d) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }
    DWORD cap = cb / sizeof(DWORD);
    DWORD seen = 0;
    DWORD written = 0;
    DWORD self = GetCurrentProcessId();
    if (self) {
        if (lpidProcess && written < cap) lpidProcess[written++] = self;
        seen++;
    }
    struct dirent* de;
    while ((de = readdir(d))) {
        if (!myps_is_numeric(de->d_name)) continue;
        unsigned long host = strtoul(de->d_name, NULL, 10);
        if (!host || host > 0xfffffffful) continue;
        DWORD publicPid = myps_public_pid_from_host((DWORD)host);
        if (!publicPid) continue;
        if (lpidProcess && myps_pid_seen(lpidProcess, written, publicPid)) continue;
        if (!lpidProcess && publicPid == self) continue;
        if (lpidProcess && written < cap) lpidProcess[written++] = publicPid;
        seen++;
    }
    closedir(d);
    *lpcbNeeded = (lpidProcess ? written : seen) * sizeof(DWORD);
    if (seen > cap && lpidProcess) SetLastError(ERROR_MORE_DATA); else SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI EnumProcessModules(HANDLE hProcess, HMODULE *lphModule, DWORD cb, LPDWORD lpcbNeeded)
{
    if (!lpcbNeeded) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    DWORD pid = myps_pid_from_process(hProcess);
    if (!pid) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    uintptr_t base = 0;
    if (!myps_first_module(pid, &base, NULL, NULL, 0)) { SetLastError(ERROR_PARTIAL_COPY); return FALSE; }
    *lpcbNeeded = sizeof(HMODULE);
    if (lphModule && cb >= sizeof(HMODULE)) lphModule[0] = (HMODULE)(uintptr_t)(base ? base : 1u);
    if (!lphModule || cb < sizeof(HMODULE)) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI EnumProcessModulesEx(HANDLE hProcess, HMODULE *lphModule, DWORD cb, LPDWORD lpcbNeeded, DWORD dwFilterFlag)
{
    (void)dwFilterFlag;
    return EnumProcessModules(hProcess, lphModule, cb, lpcbNeeded);
}

DWORD WINAPI GetProcessImageFileNameA(HANDLE hProcess, LPSTR lpImageFileName, DWORD nSize)
{
    DWORD pid = myps_pid_from_process(hProcess);
    if (!pid) { SetLastError(ERROR_INVALID_HANDLE); return 0; }
    char path[1024] = {0};
    if (!myps_process_exe(pid, path, sizeof(path))) { SetLastError(ERROR_FILE_NOT_FOUND); return 0; }
    SetLastError(ERROR_SUCCESS);
    return myps_copy_a(lpImageFileName, nSize, path);
}

DWORD WINAPI GetProcessImageFileNameW(HANDLE hProcess, LPWSTR lpImageFileName, DWORD nSize)
{
    char path[1024] = {0};
    DWORD pid = myps_pid_from_process(hProcess);
    if (!pid) { SetLastError(ERROR_INVALID_HANDLE); return 0; }
    if (!myps_process_exe(pid, path, sizeof(path))) { SetLastError(ERROR_FILE_NOT_FOUND); return 0; }
    SetLastError(ERROR_SUCCESS);
    return myps_copy_w(lpImageFileName, nSize, path);
}

DWORD WINAPI GetModuleFileNameExA(HANDLE hProcess, HMODULE hModule, LPSTR lpFilename, DWORD nSize)
{
    (void)hModule;
    DWORD pid = myps_pid_from_process(hProcess);
    if (!pid) { SetLastError(ERROR_INVALID_HANDLE); return 0; }
    char path[1024] = {0};
    if (!myps_first_module(pid, NULL, NULL, path, sizeof(path))) { SetLastError(ERROR_FILE_NOT_FOUND); return 0; }
    SetLastError(ERROR_SUCCESS);
    return myps_copy_a(lpFilename, nSize, path);
}

DWORD WINAPI GetModuleFileNameExW(HANDLE hProcess, HMODULE hModule, LPWSTR lpFilename, DWORD nSize)
{
    (void)hModule;
    DWORD pid = myps_pid_from_process(hProcess);
    if (!pid) { SetLastError(ERROR_INVALID_HANDLE); return 0; }
    char path[1024] = {0};
    if (!myps_first_module(pid, NULL, NULL, path, sizeof(path))) { SetLastError(ERROR_FILE_NOT_FOUND); return 0; }
    SetLastError(ERROR_SUCCESS);
    return myps_copy_w(lpFilename, nSize, path);
}

static const char* myps_basename(const char* s)
{
    const char* p = s ? strrchr(s, '/') : NULL;
    return p ? p + 1 : (s ? s : "");
}

DWORD WINAPI GetModuleBaseNameA(HANDLE hProcess, HMODULE hModule, LPSTR lpBaseName, DWORD nSize)
{
    char path[1024] = {0};
    DWORD n = GetModuleFileNameExA(hProcess, hModule, path, sizeof(path));
    if (!n) return 0;
    return myps_copy_a(lpBaseName, nSize, myps_basename(path));
}

DWORD WINAPI GetModuleBaseNameW(HANDLE hProcess, HMODULE hModule, LPWSTR lpBaseName, DWORD nSize)
{
    char path[1024] = {0};
    DWORD n = GetModuleFileNameExA(hProcess, hModule, path, sizeof(path));
    if (!n) return 0;
    return myps_copy_w(lpBaseName, nSize, myps_basename(path));
}

BOOL WINAPI GetModuleInformation(HANDLE hProcess, HMODULE hModule, LPMODULEINFO lpmodinfo, DWORD cb)
{
    (void)hModule;
    if (!lpmodinfo || cb < sizeof(MODULEINFO)) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    DWORD pid = myps_pid_from_process(hProcess);
    if (!pid) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    uintptr_t base = 0; DWORD size = 0;
    if (!myps_first_module(pid, &base, &size, NULL, 0)) { SetLastError(ERROR_FILE_NOT_FOUND); return FALSE; }
    memset(lpmodinfo, 0, sizeof(*lpmodinfo));
    lpmodinfo->lpBaseOfDll = (LPVOID)base;
    lpmodinfo->SizeOfImage = size ? size : 4096u;
    lpmodinfo->EntryPoint = (LPVOID)base;
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

static SIZE_T myps_kb_field_from_status(DWORD pid, const char* key)
{
    char proc[64], status[96];
    if (!myps_proc_path_for_pid(pid, proc, sizeof(proc))) return 0;
    snprintf(status, sizeof(status), "%s/status", proc);
    FILE* f = fopen(status, "r");
    if (!f) return 0;
    char line[256];
    SIZE_T value = 0;
    size_t key_len = strlen(key);
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, key, key_len) == 0) {
            unsigned long long kb = 0;
            if (sscanf(line + key_len, "%llu", &kb) == 1) value = (SIZE_T)(kb * 1024ull);
            break;
        }
    }
    fclose(f);
    return value;
}

BOOL WINAPI GetProcessMemoryInfo(HANDLE Process, PPROCESS_MEMORY_COUNTERS ppsmemCounters, DWORD cb)
{
    if (!ppsmemCounters || cb < sizeof(PROCESS_MEMORY_COUNTERS)) {
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    DWORD pid = myps_pid_from_process(Process);
    if (!pid) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }

    memset(ppsmemCounters, 0, sizeof(*ppsmemCounters));
    ppsmemCounters->cb = sizeof(PROCESS_MEMORY_COUNTERS);

    long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0) page_size = 4096;

    char proc[64], statm[96];
    if (!myps_proc_path_for_pid(pid, proc, sizeof(proc))) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    snprintf(statm, sizeof(statm), "%s/statm", proc);
    FILE* f = fopen(statm, "r");
    if (f) {
        unsigned long long size = 0, resident = 0, shared = 0, text = 0, lib = 0, data = 0, dt = 0;
        if (fscanf(f, "%llu %llu %llu %llu %llu %llu %llu", &size, &resident, &shared, &text, &lib, &data, &dt) >= 2) {
            ppsmemCounters->WorkingSetSize = (SIZE_T)(resident * (unsigned long long)page_size);
            ppsmemCounters->PeakWorkingSetSize = ppsmemCounters->WorkingSetSize;
            ppsmemCounters->PagefileUsage = (SIZE_T)(size * (unsigned long long)page_size);
            ppsmemCounters->PeakPagefileUsage = ppsmemCounters->PagefileUsage;
            ppsmemCounters->QuotaPagedPoolUsage = (SIZE_T)(data * (unsigned long long)page_size);
            ppsmemCounters->QuotaPeakPagedPoolUsage = ppsmemCounters->QuotaPagedPoolUsage;
            ppsmemCounters->QuotaNonPagedPoolUsage = (SIZE_T)(text * (unsigned long long)page_size);
            ppsmemCounters->QuotaPeakNonPagedPoolUsage = ppsmemCounters->QuotaNonPagedPoolUsage;
        }
        fclose(f);
    }

    SIZE_T rss = myps_kb_field_from_status(pid, "VmRSS:");
    SIZE_T hwm = myps_kb_field_from_status(pid, "VmHWM:");
    SIZE_T vms = myps_kb_field_from_status(pid, "VmSize:");
    if (rss) ppsmemCounters->WorkingSetSize = rss;
    if (hwm) ppsmemCounters->PeakWorkingSetSize = hwm;
    if (vms) ppsmemCounters->PagefileUsage = vms;
    if (!ppsmemCounters->WorkingSetSize) ppsmemCounters->WorkingSetSize = (SIZE_T)page_size;
    if (!ppsmemCounters->PeakWorkingSetSize) ppsmemCounters->PeakWorkingSetSize = ppsmemCounters->WorkingSetSize;
    if (!ppsmemCounters->PagefileUsage) ppsmemCounters->PagefileUsage = ppsmemCounters->WorkingSetSize;
    if (!ppsmemCounters->PeakPagefileUsage) ppsmemCounters->PeakPagefileUsage = ppsmemCounters->PagefileUsage;
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI EmptyWorkingSet(HANDLE hProcess)
{
    DWORD pid = myps_pid_from_process(hProcess);
    if (!pid) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}
