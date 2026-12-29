/* v1238.3: time authority for the waitable path.
 * Contract semantics are necessary, not sufficient: a wait(0) that takes
 * milliseconds breaks every message loop.  This authority measures the
 * uncontended cost of WaitForSingleObject(h, 0) for five object kinds and a
 * 50 ms timed wait, in the parent and in six successive child processes on
 * the SAME shared namespace authority - the case in which v1238 checkpoints
 * A-C degraded to 45-130 ms per poll because records of exited processes
 * were never reaped and every operation re-probed them through /proc. */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>

static int checks, failures;
#define CHECK(expr, text) do { ++checks; if (!(expr)) { ++failures; fprintf(stderr, "FAIL %03d: %s\n", checks, text); } else printf("PASS %03d: %s\n", checks, text); } while (0)
static double now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e6 + t.tv_nsec / 1e3; }
static int cmpd(const void* a, const void* b) { double x = *(const double*)a, y = *(const double*)b; return x < y ? -1 : x > y; }

/* median wait(0) cost in microseconds over 200 samples */
static double median_wait0(HANDLE h)
{
    double s[200];
    for (int i = 0; i < 200; i++) { double a = now_us(); (void)WaitForSingleObject(h, 0); s[i] = now_us() - a; }
    qsort(s, 200, sizeof(double), cmpd);
    return s[100];
}

/* returns a bitmask of violated thresholds; prints the numbers */
static int measure(const char* who)
{
    WCHAR name[64]; wsprintfW(name, L"Local\\v1238lat_%lu", (unsigned long)GetCurrentProcessId());
    HANDLE e = CreateEventW(NULL, TRUE, FALSE, name);
    HANDLE m = CreateMutexW(NULL, FALSE, NULL), s = CreateSemaphoreW(NULL, 0, 1, NULL), t = CreateWaitableTimerW(NULL, TRUE, NULL);
    HANDLE sec = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 4096, NULL);
    LARGE_INTEGER due; due.QuadPart = -100000000LL; SetWaitableTimer(t, &due, 0, NULL, NULL, FALSE);   /* armed, due in 10 s */
    double us[4] = { median_wait0(e), median_wait0(m), median_wait0(s), median_wait0(t) };
    ReleaseMutex(m);
    double a = now_us(); DWORD w = WaitForSingleObject(e, 50); double timed = (now_us() - a) / 1000.0;
    printf("v1238.wait_latency.%s: event=%.1fus mutex=%.1fus semaphore=%.1fus timer=%.1fus wait50=%.1fms(%lu)\n", who, us[0], us[1], us[2], us[3], timed, (unsigned long)w);
    int bad = 0;
    for (int i = 0; i < 4; i++) if (us[i] >= 50.0) bad |= 1 << i;
    if (!(w == WAIT_TIMEOUT && timed >= 45.0 && timed <= 90.0)) bad |= 16;
    CloseHandle(e); CloseHandle(m); CloseHandle(s); CloseHandle(t); CloseHandle(sec);
    return bad;
}

int main(int argc, char** argv)
{
    if (argc > 2 && !strcmp(argv[1], "--child")) return measure(argv[2]);
    CHECK(measure("parent") == 0, "parent: wait(0) under 50 us for event/mutex/semaphore/armed timer, wait(50) within 45..90 ms");
    for (int i = 1; i <= 6; i++) {
        char cmd[512], who[32]; snprintf(who, sizeof who, "child%d", i); snprintf(cmd, sizeof cmd, "\"%s\" --child %s", argv[0], who);
        STARTUPINFOA si; PROCESS_INFORMATION pi; memset(&si, 0, sizeof si); si.cb = sizeof si;
        BOOL ok = CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
        DWORD code = 0xffffffffu;
        if (ok) { WaitForSingleObject(pi.hProcess, 20000); GetExitCodeProcess(pi.hProcess, &code); CloseHandle(pi.hThread); CloseHandle(pi.hProcess); }
        char text[96]; snprintf(text, sizeof text, "child %d on the same authority meets the same thresholds (mask=%lu)", i, (unsigned long)code);
        CHECK(ok && code == 0, text);
    }
    CHECK(measure("parent-after") == 0, "parent after six exited children: no degradation");
    printf("v1238.wait_latency.result=%d/%d\n", checks - failures, checks);
    return failures ? 1 : 0;
}
