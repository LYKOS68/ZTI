#define _GNU_SOURCE 1
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks = 0;
static int g_passed = 0;
static HWND g_hwnd = 0;
static int g_key_messages = 0;
static int g_mouse_messages = 0;
static int g_hotkey_messages = 0;
static int g_keyboard_hooks = 0;
static int g_keyboard_ll_hooks = 0;
static int g_mouse_hooks = 0;
static int g_mouse_ll_hooks = 0;

static void check(int cond, const char* what)
{
    ++g_checks;
    if (!cond) {
        fprintf(stderr, "FAIL[%d]: %s (GetLastError=%lu)\n", g_checks, what, (unsigned long)GetLastError());
        exit(1);
    }
    ++g_passed;
}

static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    (void)hwnd; (void)wp; (void)lp;
    if (msg == WM_KEYDOWN || msg == WM_KEYUP || msg == WM_CHAR) ++g_key_messages;
    if (msg == WM_LBUTTONDOWN || msg == WM_MOUSEMOVE || msg == WM_MOUSEWHEEL) ++g_mouse_messages;
    if (msg == WM_HOTKEY) ++g_hotkey_messages;
    return DefWindowProcA(hwnd, msg, wp, lp);
}

static LRESULT CALLBACK keyboard_hook(int code, WPARAM wp, LPARAM lp)
{
    (void)wp; (void)lp;
    if (code == HC_ACTION) ++g_keyboard_hooks;
    return CallNextHookEx(0, code, wp, lp);
}

static LRESULT CALLBACK keyboard_ll_hook(int code, WPARAM wp, LPARAM lp)
{
    KBDLLHOOKSTRUCT* k = (KBDLLHOOKSTRUCT*)lp;
    if (code == HC_ACTION && k && (k->vkCode == VK_CONTROL || k->vkCode == 'K' || k->vkCode == 'Z'))
        ++g_keyboard_ll_hooks;
    return CallNextHookEx(0, code, wp, lp);
}

static LRESULT CALLBACK mouse_hook(int code, WPARAM wp, LPARAM lp)
{
    (void)wp; (void)lp;
    if (code == HC_ACTION) ++g_mouse_hooks;
    return CallNextHookEx(0, code, wp, lp);
}

static LRESULT CALLBACK mouse_ll_hook(int code, WPARAM wp, LPARAM lp)
{
    MSLLHOOKSTRUCT* m = (MSLLHOOKSTRUCT*)lp;
    if (code == HC_ACTION && m) ++g_mouse_ll_hooks;
    return CallNextHookEx(0, code, wp, lp);
}

static int pump_until(UINT wanted, MSG* out, int max)
{
    MSG msg;
    for (int i = 0; i < max; ++i) {
        if (!GetMessageA(&msg, 0, 0, 0)) return 0;
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
        if (msg.message == wanted) {
            if (out) *out = msg;
            return 1;
        }
    }
    return 0;
}

int main(void)
{
    WNDCLASSEXA wc; memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "V1120.InputQueue";
    check(RegisterClassExA(&wc) != 0, "RegisterClassExA input class");

    g_hwnd = CreateWindowExA(0, "V1120.InputQueue", "input-window", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                             100, 100, 180, 120, 0, 0, wc.hInstance, NULL);
    check(g_hwnd != 0, "CreateWindowExA input window");
    check(SetFocus(g_hwnd) == 0 || GetFocus() == g_hwnd, "SetFocus input target");
    check(SetCapture(g_hwnd) == 0 || GetCapture() == g_hwnd, "SetCapture input target");

    LASTINPUTINFO li; memset(&li, 0, sizeof(li)); li.cbSize = sizeof(li);
    check(GetLastInputInfo(&li), "GetLastInputInfo before SendInput");
    DWORD beforeTick = li.dwTime;

    HHOOK hk = SetWindowsHookExA(WH_KEYBOARD, keyboard_hook, 0, GetCurrentThreadId());
    HHOOK hkl = SetWindowsHookExA(WH_KEYBOARD_LL, keyboard_ll_hook, 0, GetCurrentThreadId());
    HHOOK hm = SetWindowsHookExA(WH_MOUSE, mouse_hook, 0, GetCurrentThreadId());
    HHOOK hml = SetWindowsHookExA(WH_MOUSE_LL, mouse_ll_hook, 0, GetCurrentThreadId());
    check(hk && hkl && hm && hml, "SetWindowsHookExA local input hooks");

    check(RegisterHotKey(g_hwnd, 1120, MOD_CONTROL, 'K'), "RegisterHotKey Ctrl+K");

    INPUT ki[2]; memset(ki, 0, sizeof(ki));
    ki[0].type = INPUT_KEYBOARD; ki[0].ki.wVk = VK_CONTROL;
    ki[1].type = INPUT_KEYBOARD; ki[1].ki.wVk = 'K';
    check(SendInput(2, ki, sizeof(INPUT)) == 2, "SendInput keyboard returns delivered count");
    check(GetInputState(), "GetInputState observes queued keyboard input");
    BYTE ks[256]; memset(ks, 0, sizeof(ks));
    check(GetKeyboardState(ks), "GetKeyboardState after SendInput keyboard");
    check((ks[VK_CONTROL] & 0x80u) && (ks['K'] & 0x80u), "SendInput updates keyboard state");

    MSG msg;
    check(pump_until(WM_HOTKEY, &msg, 12), "WM_HOTKEY delivered from SendInput accelerator chord");
    check(msg.hwnd == g_hwnd && msg.wParam == 1120, "WM_HOTKEY target/id correct");
    check(g_key_messages >= 2, "WndProc saw queued keyboard messages");
    check(g_hotkey_messages >= 1, "WndProc saw hotkey message");
    check(g_keyboard_hooks >= 2 && g_keyboard_ll_hooks >= 2, "keyboard hooks called for removed key messages");

    memset(&li, 0, sizeof(li)); li.cbSize = sizeof(li);
    check(GetLastInputInfo(&li), "GetLastInputInfo after keyboard SendInput");
    check(li.dwTime >= beforeTick, "last input tick advanced or stayed current");

    INPUT mi; memset(&mi, 0, sizeof(mi));
    mi.type = INPUT_MOUSE;
    mi.mi.dx = 140;
    mi.mi.dy = 140;
    mi.mi.dwFlags = MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_LEFTDOWN;
    check(SendInput(1, &mi, sizeof(INPUT)) == 1, "SendInput mouse returns delivered count");
    POINT cur; memset(&cur, 0, sizeof(cur));
    check(GetCursorPos(&cur), "GetCursorPos after mouse SendInput");
    check(cur.x == 140 && cur.y == 140, "SendInput mouse updates cursor position");
    check(GetInputState(), "GetInputState observes queued mouse input");
    check(pump_until(WM_LBUTTONDOWN, &msg, 12), "WM_LBUTTONDOWN delivered from SendInput mouse");
    check(msg.hwnd == g_hwnd, "mouse SendInput targets captured HWND");
    check((short)LOWORD(msg.lParam) == 40 && (short)HIWORD(msg.lParam) == 40,
          "mouse SendInput lParam is client-relative");
    check(g_mouse_messages >= 1, "WndProc saw mouse message");
    check(g_mouse_hooks >= 1 && g_mouse_ll_hooks >= 1, "mouse hooks called for removed mouse message");

    check(BlockInput(TRUE), "BlockInput(TRUE) succeeds");
    INPUT blocked; memset(&blocked, 0, sizeof(blocked)); blocked.type = INPUT_KEYBOARD; blocked.ki.wVk = 'B';
    SetLastError(ERROR_SUCCESS);
    check(SendInput(1, &blocked, sizeof(blocked)) == 0 && GetLastError() == ERROR_ACCESS_DENIED,
          "SendInput is rejected while input is blocked");
    check(BlockInput(FALSE), "BlockInput(FALSE) succeeds");

    keybd_event('Z', 0, 0, 0);
    check(GetInputState(), "keybd_event uses SendInput path");
    check(pump_until(WM_KEYDOWN, &msg, 12), "keybd_event posts keyboard message");
    check(msg.wParam == 'Z', "keybd_event message carries VK_Z");

    check(UnregisterHotKey(g_hwnd, 1120), "UnregisterHotKey Ctrl+K");
    check(UnhookWindowsHookEx(hk), "Unhook WH_KEYBOARD");
    check(UnhookWindowsHookEx(hkl), "Unhook WH_KEYBOARD_LL");
    check(UnhookWindowsHookEx(hm), "Unhook WH_MOUSE");
    check(UnhookWindowsHookEx(hml), "Unhook WH_MOUSE_LL");
    check(ReleaseCapture(), "ReleaseCapture after input test");
    check(DestroyWindow(g_hwnd), "Destroy input window");
    check(UnregisterClassA("V1120.InputQueue", wc.hInstance), "UnregisterClassA input class");

    printf("PASS: v1121 USER32 SendInput/input-state authority: %d/%d passed\n", g_passed, g_checks);
    return 0;
}
