#define _GNU_SOURCE 1
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

static int g_checks = 0;
static int g_passed = 0;
static HWND g_a = 0;
static HWND g_b = 0;
static int g_a_setfocus = 0, g_a_killfocus = 0, g_b_setfocus = 0, g_b_killfocus = 0;
static HWND g_a_last_focus_peer = 0, g_b_last_focus_peer = 0;
static int g_a_capture_changed = 0, g_b_capture_changed = 0;
static HWND g_a_capture_new = 0, g_b_capture_new = 0;
static int g_a_activate = 0, g_a_inactivate = 0, g_b_activate = 0, g_b_inactivate = 0;
static HWND g_a_activate_peer = 0, g_b_activate_peer = 0;

static pthread_mutex_t g_thread_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_thread_cv = PTHREAD_COND_INITIALIZER;
static int g_worker_ready = 0;
static int g_worker_stop = 0;
static HWND g_worker = 0;
static DWORD g_worker_tid = 0;
static int g_worker_setfocus = 0;
static int g_worker_killfocus = 0;
static int g_worker_capture_changed = 0;


static void check(int cond, const char* what)
{
    ++g_checks;
    if (!cond) {
        fprintf(stderr, "FAIL[%d]: %s (GetLastError=%lu)\n", g_checks, what, (unsigned long)GetLastError());
        exit(1);
    }
    ++g_passed;
}

static LRESULT CALLBACK proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_SETFOCUS) {
        if (hwnd == g_a) { ++g_a_setfocus; g_a_last_focus_peer = (HWND)wp; }
        if (hwnd == g_b) { ++g_b_setfocus; g_b_last_focus_peer = (HWND)wp; }
        if (hwnd == g_worker) { ++g_worker_setfocus; }
    } else if (msg == WM_KILLFOCUS) {
        if (hwnd == g_a) { ++g_a_killfocus; g_a_last_focus_peer = (HWND)wp; }
        if (hwnd == g_b) { ++g_b_killfocus; g_b_last_focus_peer = (HWND)wp; }
        if (hwnd == g_worker) { ++g_worker_killfocus; }
    } else if (msg == WM_CAPTURECHANGED) {
        if (hwnd == g_a) { ++g_a_capture_changed; g_a_capture_new = (HWND)lp; }
        if (hwnd == g_b) { ++g_b_capture_changed; g_b_capture_new = (HWND)lp; }
        if (hwnd == g_worker) { ++g_worker_capture_changed; }
    } else if (msg == WM_ACTIVATE) {
        WORD state = LOWORD(wp);
        if (hwnd == g_a) {
            if (state == WA_INACTIVE) ++g_a_inactivate; else ++g_a_activate;
            g_a_activate_peer = (HWND)lp;
        }
        if (hwnd == g_b) {
            if (state == WA_INACTIVE) ++g_b_inactivate; else ++g_b_activate;
            g_b_activate_peer = (HWND)lp;
        }
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}


static void* worker_thread(void* arg)
{
    (void)arg;
    g_worker_tid = GetCurrentThreadId();
    g_worker = CreateWindowExA(0, "V1120.FocusCapture", "Worker", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                               80, 80, 120, 80, 0, 0, GetModuleHandleA(NULL), NULL);
    pthread_mutex_lock(&g_thread_mu);
    g_worker_ready = g_worker ? 1 : -1;
    pthread_cond_broadcast(&g_thread_cv);
    while (!g_worker_stop) pthread_cond_wait(&g_thread_cv, &g_thread_mu);
    pthread_mutex_unlock(&g_thread_mu);
    if (g_worker) DestroyWindow(g_worker);
    return NULL;
}

int main(void)
{
    WNDCLASSEXA wc; memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = proc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "V1120.FocusCapture";
    check(RegisterClassExA(&wc) != 0, "RegisterClassExA focus/capture class");

    g_a = CreateWindowExA(0, "V1120.FocusCapture", "A", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                          10, 10, 120, 80, 0, 0, wc.hInstance, NULL);
    g_b = CreateWindowExA(0, "V1120.FocusCapture", "B", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                          40, 40, 120, 80, 0, 0, wc.hInstance, NULL);
    check(g_a && g_b, "Create two local top-level windows");

    check(SetFocus(g_a) == 0, "SetFocus(A) returns previous NULL");
    check(GetFocus() == g_a, "GetFocus sees A");
    check(g_a_setfocus == 1 && g_a_last_focus_peer == 0, "A receives WM_SETFOCUS(NULL)");

    check(SetFocus(g_b) == g_a, "SetFocus(B) returns A");
    check(GetFocus() == g_b, "GetFocus sees B");
    check(g_a_killfocus == 1 && g_a_last_focus_peer == g_b, "A receives WM_KILLFOCUS(B)");
    check(g_b_setfocus == 1 && g_b_last_focus_peer == g_a, "B receives WM_SETFOCUS(A)");

    (void)EnableWindow(g_a, FALSE);
    check(!IsWindowEnabled(g_a), "Disable A makes A disabled");
    SetLastError(ERROR_SUCCESS);
    check(SetFocus(g_a) == 0, "SetFocus(disabled A) fails");
    check(GetFocus() == g_b, "Focus remains B after disabled SetFocus");
    check(EnableWindow(g_a, TRUE), "Re-enable A returns previous disabled state");
    check(IsWindowEnabled(g_a), "Re-enable A makes A enabled");
    check(IsWindowEnabled(g_a), "A is enabled again");

    check(SetCapture(g_a) == 0, "SetCapture(A) previous NULL");
    check(GetCapture() == g_a, "GetCapture sees A");
    check(SetCapture(g_b) == g_a, "SetCapture(B) returns old A");
    check(GetCapture() == g_b, "GetCapture sees B");
    check(g_a_capture_changed == 1 && g_a_capture_new == g_b, "A receives WM_CAPTURECHANGED(B)");
    check(ReleaseCapture(), "ReleaseCapture succeeds");
    check(GetCapture() == 0, "GetCapture NULL after release");
    check(g_b_capture_changed == 1 && g_b_capture_new == 0, "B receives WM_CAPTURECHANGED(NULL)");

    check(SetActiveWindow(g_a) == 0 || GetActiveWindow() == g_a, "SetActiveWindow(A) succeeds");
    check(GetActiveWindow() == g_a, "GetActiveWindow sees A");
    HWND oldActive = SetActiveWindow(g_b);
    check(oldActive == g_a || GetActiveWindow() == g_b, "SetActiveWindow(B) succeeds");
    check(GetActiveWindow() == g_b, "GetActiveWindow sees B");

    check(SetForegroundWindow(g_a), "SetForegroundWindow(A) succeeds");
    check(GetForegroundWindow() == g_a, "GetForegroundWindow sees A");
    check(GetActiveWindow() == g_a, "SetForegroundWindow also activates A");
    (void)SetFocus(g_a);
    check(GetFocus() == g_a, "Reset focus to A before cross-thread ownership checks");

    pthread_t th;
    check(pthread_create(&th, NULL, worker_thread, NULL) == 0, "pthread_create worker UI thread");
    pthread_mutex_lock(&g_thread_mu);
    while (g_worker_ready == 0) pthread_cond_wait(&g_thread_cv, &g_thread_mu);
    pthread_mutex_unlock(&g_thread_mu);
    check(g_worker_ready == 1 && g_worker && g_worker_tid && g_worker_tid != GetCurrentThreadId(), "worker created foreign-thread HWND");

    HWND focusBeforeForeign = GetFocus();
    SetLastError(ERROR_SUCCESS);
    check(SetFocus(g_worker) == 0 && GetLastError() == ERROR_ACCESS_DENIED, "SetFocus foreign-thread HWND denied before AttachThreadInput");
    check(GetFocus() == focusBeforeForeign, "focus remains unchanged after denied foreign SetFocus");
    SetLastError(ERROR_SUCCESS);
    check(SetCapture(g_worker) == 0 && GetLastError() == ERROR_ACCESS_DENIED, "SetCapture foreign-thread HWND denied before AttachThreadInput");
    SetLastError(ERROR_SUCCESS);
    check(SetActiveWindow(g_worker) == 0 && GetLastError() == ERROR_ACCESS_DENIED, "SetActiveWindow foreign-thread HWND denied before AttachThreadInput");

    check(AttachThreadInput(GetCurrentThreadId(), g_worker_tid, TRUE), "AttachThreadInput current<->worker succeeds");
    (void)SetFocus(g_worker);
    check(GetFocus() == g_worker, "attached input group focus moves to worker HWND");
    check(g_worker_setfocus >= 1, "attached SetFocus delivers WM_SETFOCUS to worker HWND");
    (void)SetCapture(g_worker);
    check(GetCapture() == g_worker, "attached input group capture moves to worker HWND");
    (void)SetActiveWindow(g_worker);
    check(GetActiveWindow() == g_worker, "attached input group active moves to worker HWND");
    check(AttachThreadInput(GetCurrentThreadId(), g_worker_tid, FALSE), "AttachThreadInput detach succeeds");
    SetLastError(ERROR_SUCCESS);
    check(SetFocus(g_worker) == 0 && GetLastError() == ERROR_ACCESS_DENIED, "SetFocus foreign-thread HWND denied again after detach");

    pthread_mutex_lock(&g_thread_mu);
    g_worker_stop = 1;
    pthread_cond_broadcast(&g_thread_cv);
    pthread_mutex_unlock(&g_thread_mu);
    check(pthread_join(th, NULL) == 0, "pthread_join worker UI thread");

    check(DestroyWindow(g_a), "Destroy A");
    check(DestroyWindow(g_b), "Destroy B");
    check(UnregisterClassA("V1120.FocusCapture", wc.hInstance), "UnregisterClassA v1120");

    printf("PASS: v1120 USER32 focus/capture/activation authority: %d/%d passed\n", g_passed, g_checks);
    return 0;
}
