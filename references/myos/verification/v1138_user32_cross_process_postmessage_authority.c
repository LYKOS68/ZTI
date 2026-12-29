#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include "v1229_index_shm_cleanup.h"

#define V1138_MSG_ONE  (WM_APP + 0x138)
#define V1138_MSG_TWO  (WM_APP + 0x139)
#define V1138_MSG_DONE (WM_APP + 0x13a)

static int g_checks, g_passed;
static int g_seen_one, g_seen_two, g_seen_done;
static WPARAM g_wp_one, g_wp_two;
static LPARAM g_lp_one, g_lp_two;

static void check(int cond, const char* what)
{
    ++g_checks;
    if (!cond) {
        fprintf(stderr, "FAIL[%d]: %s last=%lu\n", g_checks, what, (unsigned long)GetLastError());
        exit(1);
    }
    ++g_passed;
}

static LRESULT CALLBACK child_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == V1138_MSG_ONE) {
        ++g_seen_one;
        g_wp_one = wp;
        g_lp_one = lp;
        return 0x113801;
    }
    if (msg == V1138_MSG_TWO) {
        ++g_seen_two;
        g_wp_two = wp;
        g_lp_two = lp;
        return 0x113802;
    }
    if (msg == V1138_MSG_DONE) {
        ++g_seen_done;
        DestroyWindow(hwnd);
        return 0x113803;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

static void write_text(const char* path, const char* text)
{
    FILE* f = fopen(path, "w");
    if (!f) _exit(90);
    fputs(text, f);
    fclose(f);
}

static int read_file_text(const char* path, char* out, size_t cap, DWORD timeoutMs)
{
    DWORD start = GetTickCount();
    while (GetTickCount() - start < timeoutMs) {
        FILE* f = fopen(path, "r");
        if (f) {
            size_t n = fread(out, 1, cap - 1, f);
            out[n] = 0;
            fclose(f);
            return 1;
        }
        Sleep(10);
    }
    return 0;
}

static int child_main(const char* mode, const char* hwndPath, const char* resultPath)
{
    int other = strcmp(mode, "other") == 0;
    if (other) {
        setenv("SERVICE_CONTROLLER_CONNECTED", "1", 1);
        setenv("SERVICE_WINDOW_STATION", "WinSta0", 1);
        setenv("SERVICE_DESKTOP", "OtherDesktop1138", 1);
    }

    WNDCLASSEXA wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = child_proc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = other ? "V1138.Child.Other" : "V1138.Child.Default";
    if (!RegisterClassExA(&wc)) return 10;

    HWND h = CreateWindowExA(0, wc.lpszClassName, mode, WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                             20, 20, 120, 90, 0, 0, wc.hInstance, NULL);
    if (!h) return 11;
    char hwbuf[64];
    snprintf(hwbuf, sizeof(hwbuf), "%lx\n", (unsigned long)(uintptr_t)h);
    write_text(hwndPath, hwbuf);

    MSG msg;
    DWORD start = GetTickCount();
    while (GetTickCount() - start < (other ? 750u : 3000u)) {
        while (PeekMessageA(&msg, 0, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        if (!other && g_seen_done) break;
        Sleep(10);
    }

    char result[256];
    snprintf(result, sizeof(result), "one=%d two=%d done=%d wp1=%lx lp1=%lx wp2=%lx lp2=%lx\n",
             g_seen_one, g_seen_two, g_seen_done,
             (unsigned long)g_wp_one, (unsigned long)g_lp_one,
             (unsigned long)g_wp_two, (unsigned long)g_lp_two);
    write_text(resultPath, result);
    if (IsWindow(h)) DestroyWindow(h);
    UnregisterClassA(wc.lpszClassName, wc.hInstance);
    return other ? (g_seen_one || g_seen_two || g_seen_done ? 12 : 0)
                 : (g_seen_one == 1 && g_seen_two == 1 && g_seen_done == 1 ? 0 : 13);
}

static pid_t spawn_child(const char* self, const char* mode, const char* hwndPath, const char* resultPath)
{
    pid_t p = fork();
    check(p >= 0, "fork child");
    if (p == 0) {
        execl(self, self, "--child", mode, hwndPath, resultPath, (char*)0);
        _exit(127);
    }
    return p;
}

static HWND read_hwnd_from_file(const char* path)
{
    char buf[128];
    check(read_file_text(path, buf, sizeof(buf), 3000), "read child HWND file");
    unsigned long h = 0;
    check(sscanf(buf, "%lx", &h) == 1 && h != 0, "parse child HWND");
    return (HWND)(uintptr_t)h;
}

static void wait_child_ok(pid_t p)
{
    int st = 0;
    check(waitpid(p, &st, 0) == p, "waitpid child");
    check(WIFEXITED(st) && WEXITSTATUS(st) == 0, "child exited cleanly");
}

int main(int argc, char** argv)
{
    if (argc >= 5 && strcmp(argv[1], "--child") == 0)
        return child_main(argv[2], argv[3], argv[4]);

    char db[256], inboxDir[256], hwndPath[256], resultPath[256], otherHwnd[256], otherResult[256];
    snprintf(db, sizeof(db), "/tmp/v1138_window_handle_db_%ld.txt", (long)getpid());
    snprintf(inboxDir, sizeof(inboxDir), "/tmp");
    snprintf(hwndPath, sizeof(hwndPath), "/tmp/v1138_child_hwnd_%ld.txt", (long)getpid());
    snprintf(resultPath, sizeof(resultPath), "/tmp/v1138_child_result_%ld.txt", (long)getpid());
    snprintf(otherHwnd, sizeof(otherHwnd), "/tmp/v1138_other_hwnd_%ld.txt", (long)getpid());
    snprintf(otherResult, sizeof(otherResult), "/tmp/v1138_other_result_%ld.txt", (long)getpid());
    unlink(db); unlink(hwndPath); unlink(resultPath); unlink(otherHwnd); unlink(otherResult);
    setenv("WINDOW_HANDLE_DATABASE", db, 1);
    v1229_arm_index_cleanup();
    setenv("WINDOW_MESSAGE_INBOX_DIR", inboxDir, 1);

    pid_t child = spawn_child(argv[0], "default", hwndPath, resultPath);
    HWND foreign = read_hwnd_from_file(hwndPath);
    check(PostMessageA(foreign, V1138_MSG_ONE, 0x1111, 0x2222), "cross-process PostMessageA accepted");
    check(SendNotifyMessageA(foreign, V1138_MSG_TWO, 0x3333, 0x4444), "cross-process SendNotifyMessageA accepted");
    check(PostMessageA(foreign, V1138_MSG_DONE, 0, 0), "cross-process done PostMessageA accepted");
    wait_child_ok(child);

    char result[512];
    check(read_file_text(resultPath, result, sizeof(result), 1000), "read result file");
    check(strstr(result, "one=1") != NULL, "child received first cross-process message");
    check(strstr(result, "two=1") != NULL, "child received second cross-process message");
    check(strstr(result, "done=1") != NULL, "child received done message");
    check(strstr(result, "wp1=1111") != NULL && strstr(result, "lp1=2222") != NULL, "first message payload preserved");
    check(strstr(result, "wp2=3333") != NULL && strstr(result, "lp2=4444") != NULL, "second message payload preserved");
    SetLastError(0);
    check(!PostMessageA(foreign, V1138_MSG_ONE, 1, 2), "destroyed foreign HWND is unregistered");

    pid_t other = spawn_child(argv[0], "other", otherHwnd, otherResult);
    HWND otherForeign = read_hwnd_from_file(otherHwnd);
    SetLastError(0);
    check(!PostMessageA(otherForeign, V1138_MSG_ONE, 0xaa, 0xbb), "foreign HWND on different desktop is not addressable");
    wait_child_ok(other);
    check(read_file_text(otherResult, result, sizeof(result), 1000), "read other-desktop result file");
    check(strstr(result, "one=0") != NULL && strstr(result, "two=0") != NULL, "other desktop child received no messages");

    unlink(db); unlink(hwndPath); unlink(resultPath); unlink(otherHwnd); unlink(otherResult);
    printf("PASS: v1138 USER32 cross-process PostMessage authority: %d/%d passed\n", g_passed, g_checks);
    return 0;
}
