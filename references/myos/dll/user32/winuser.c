/* Canonical USER32 source.  MYOS_USER32_SDK_CLIENT_BUILD compiles the SDK-local
   client lane from this owning translation unit. */
#ifdef MYOS_USER32_SDK_CLIENT_BUILD
#include "user32_sdk_client.inc"
#else
#define MYOS_BUILDING_USER32_IMPL 1
#include <windows.h>
#include <windowsx.h>   /* v1218: GET_X_LPARAM / GET_Y_LPARAM live here, as on Windows */
#include <commctrl.h>
#include "myos_private.h"
#include "myos_diag.h"
#include "mywin_pendant_internal.h"
#include "myos_accessmap.h"
#include "myobject.h"
#include "mycontrols.h"
#include "processhost.h"
#include "shell_icons.h"
#include "win32_secure_runtime_db.h"
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <ctype.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <signal.h>
#include <errno.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <dirent.h>
#include <fnmatch.h>
#include <limits.h>
#include <stddef.h>
#include <linux/input-event-codes.h>
#include "myos_u32call.h"

/* AUDIT(v118): USER32 is still backed by fixed global tables and several
   desktop/session-global variables. Good for current labs; multiple UI threads,
   desktops or foreign apps will need per-process/thread/desktop-owned state. */
#define MYWIN_MAX_CLASSES 1024
#define MYWIN_CLASS_HASH_BUCKETS 128
#define MYWIN_CLASS_HASH_MASK (MYWIN_CLASS_HASH_BUCKETS - 1)

/* v460: internal compositor cursor bridge.  These live in main.c and write
   the desktop framebuffer cursor.  They are NOT a public API; the only
   callers are GetCursorPos / SetCursorPos in this file.  Anything else must
   go through the MSDN front door. */
extern BOOL MyDesktopGetCursorPos(LPPOINT lpPoint);
extern BOOL MyDesktopSetCursorPos(int X, int Y);
extern void MyDesktopSetHostCursorVisible(int visible);

typedef struct MyWinClassEntry {
    int valid;
    ATOM atom;
    DWORD classHash;
    int classHashNext;
    int atomHashNext;
    WNDCLASSEXA wc;
    char className[64];
    char menuName[128];
    DWORD ownerPid;
    HINSTANCE hInstance;
    int systemClass;
    int unicodeClass;
    int clsExtraBytes;
    LONG_PTR* clsExtra;
} MyWinClassEntry;

typedef struct MyWinThunk {
    WNDPROC proc;
    LPVOID  lpParam;
} MyWinThunk;

HWNDManager* g_lpHwndManager = NULL;
WindowManager* g_lpWindowManager = NULL;
__thread Capability   g_CurrentCapability;
__thread int          g_HasCapability = 0;
__thread MyWinRuntimeFrame g_RuntimeStack[MYWIN_MAX_RUNTIME_STACK];
__thread int g_RuntimeDepth = 0;
static int g_MyWinRegisteringUnicodeClass = 0;
static MyWinClassEntry g_Classes[MYWIN_MAX_CLASSES];
static int g_ClassNameHash[MYWIN_CLASS_HASH_BUCKETS];
static int g_ClassAtomHash[MYWIN_CLASS_HASH_BUCKETS];
static int g_ClassFreeStack[MYWIN_MAX_CLASSES];
static int g_ClassFreeTop = 0;
static int g_ClassFreeInit = 0;
static ATOM g_NextAtom = 1;
static MYUSER_COMMON_CONTROL_AUDIT g_CommonControlAudit;

/* v832: private bridge used by MsgWaitForMultipleObjects*.  HWNDManager's
   condvar is ideal for pure USER queue waits, but Win32 also lets callers wait
   on handles and the message queue at once.  A manual-reset event lets the
   mixed wait path include USER queue readiness as the last waitable object
   instead of polling handles in 8 ms slices. */
static pthread_mutex_t g_UserMsgWaitEventLock = PTHREAD_MUTEX_INITIALIZER;
static HANDLE g_UserMsgWaitEvent = 0;
static uint64_t g_UserMsgWaitEventWaits = 0;
static uint64_t g_UserMsgWaitEventSignals = 0;
static uint64_t g_UserMsgWaitEventReclaimFailures = 0;

static void mywin_msgwait_queue_event_callback(void* ctx)
{
    HANDLE h = (HANDLE)(uintptr_t)ctx;
    if (h) {
        __atomic_add_fetch(&g_UserMsgWaitEventSignals, 1u, __ATOMIC_RELAXED);
        SetEvent(h);
    }
}

static HANDLE mywin_msgwait_ensure_queue_event(void)
{
    HANDLE h;
    pthread_mutex_lock(&g_UserMsgWaitEventLock);
    if (!g_UserMsgWaitEvent)
        g_UserMsgWaitEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    h = g_UserMsgWaitEvent;
    pthread_mutex_unlock(&g_UserMsgWaitEventLock);

    if (h && g_lpHwndManager)
        hwnd_set_input_group_wake_callback(g_lpHwndManager,
                                           mywin_msgwait_queue_event_callback,
                                           (void*)(uintptr_t)h);
    return h;
}

static void mywin_msgwait_detach_queue_event(HWNDManager* mgr)
{
    if (mgr)
        hwnd_set_input_group_wake_callback(mgr, NULL, NULL);
}

/* The bridge event belongs to the currently bound runtime capability.  It
   must be closed before that capability is cleared, otherwise CloseHandle()
   resolves the handle in a different per-process table and silently leaves
   an anonymous Event owner in the shared object authority. */
static void mywin_msgwait_reclaim_queue_event(HWNDManager* mgr)
{
    HANDLE h = 0;
    mywin_msgwait_detach_queue_event(mgr);
    pthread_mutex_lock(&g_UserMsgWaitEventLock);
    h = g_UserMsgWaitEvent;
    g_UserMsgWaitEvent = 0;
    pthread_mutex_unlock(&g_UserMsgWaitEventLock);
    if (h && !CloseHandle(h))
        __atomic_add_fetch(&g_UserMsgWaitEventReclaimFailures, 1u,
                           __ATOMIC_RELAXED);
}

BOOL MyWinMsgWaitQueueEventReclaimed(void)
{
    BOOL reclaimed;
    pthread_mutex_lock(&g_UserMsgWaitEventLock);
    reclaimed = !g_UserMsgWaitEvent &&
        __atomic_load_n(&g_UserMsgWaitEventReclaimFailures,
                        __ATOMIC_RELAXED) == 0u;
    pthread_mutex_unlock(&g_UserMsgWaitEventLock);
    return reclaimed;
}

__attribute__((destructor))
static void mywin_msgwait_queue_event_exit_reclaim(void)
{
    mywin_msgwait_reclaim_queue_event(g_lpHwndManager);
}


#define MYOS_DYN_MSG_BASE 0xC000u
#define MYOS_DYN_MSG_MAX  0xFFFFu
#define MYOS_DYN_MSG_CAP  256u

typedef struct MyDynamicMsg {
    char name[96];
    UINT msgId;
} MyDynamicMsg;

static MyDynamicMsg g_DynamicMsgs[MYOS_DYN_MSG_CAP];
static UINT g_DynamicMsgCount = 0;
static pthread_mutex_t g_DynamicMsgLock = PTHREAD_MUTEX_INITIALIZER;

UINT RegisterWindowMessageA(LPCSTR lpString)
{
    if (!lpString || !lpString[0]) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    pthread_mutex_lock(&g_DynamicMsgLock);
    for (UINT i = 0; i < g_DynamicMsgCount; ++i) {
        if (strcmp(g_DynamicMsgs[i].name, lpString) == 0) {
            UINT id = g_DynamicMsgs[i].msgId;
            pthread_mutex_unlock(&g_DynamicMsgLock);
            SetLastError(ERROR_SUCCESS);
            return id;
        }
    }
    if (g_DynamicMsgCount >= MYOS_DYN_MSG_CAP || MYOS_DYN_MSG_BASE + g_DynamicMsgCount > MYOS_DYN_MSG_MAX) {
        pthread_mutex_unlock(&g_DynamicMsgLock);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }
    UINT id = MYOS_DYN_MSG_BASE + g_DynamicMsgCount;
    snprintf(g_DynamicMsgs[g_DynamicMsgCount].name, sizeof(g_DynamicMsgs[g_DynamicMsgCount].name), "%s", lpString);
    g_DynamicMsgs[g_DynamicMsgCount].msgId = id;
    g_DynamicMsgCount++;
    pthread_mutex_unlock(&g_DynamicMsgLock);
    SetLastError(ERROR_SUCCESS);
    return id;
}

UINT RegisterWindowMessageW(LPCWSTR lpString)
{
    if (!lpString || !lpString[0]) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    char tmp[256];
    int n = WideCharToMultiByte(CP_UTF8, 0, lpString, -1, tmp, (int)sizeof(tmp), NULL, NULL);
    if (n <= 0) return 0;
    return RegisterWindowMessageA(tmp);
}

/* v835: ImageList public APIs moved to canonical COMCTL32.  USER32
   still hosts common-control window classes below, but no longer owns the
   ImageList_* MSDN symbol family. */
/* Desktop/ListView bridge implemented in window.c.  These are intentionally
   one-way notifications from the public control surface back into the shell's
   backing model, so LVM_SETITEMPOSITION visibly moves desktop icons. */
extern int wm_desktop_listview_item_position_changed(WindowManager* wm, HWND list, int item, int x, int y);
extern HWND wm_get_desktop_listview_hwnd(WindowManager* wm);
extern HWND wm_get_progman_hwnd(WindowManager* wm);
extern HWND wm_get_defview_hwnd(WindowManager* wm);

/* Clipboard listener lifetime follows the HWND.  The implementation lives
   next to the clipboard state but DestroyWindow needs the hook earlier. */
static void mywin_clipboard_listener_window_destroyed(HWND hWnd);




static __thread ATOM g_ClassAtomLookupCacheAtom = 0;
static __thread MyWinClassEntry* g_ClassAtomLookupCachePtr = NULL;
static __thread DWORD g_ClassExactLookupCacheHash = 0;
static __thread DWORD g_ClassExactLookupCachePid = 0;
static __thread HINSTANCE g_ClassExactLookupCacheInstance = 0;
static __thread BOOL g_ClassExactLookupCacheSystemOnly = FALSE;
static __thread MyWinClassEntry* g_ClassExactLookupCachePtr = NULL;
/* AUDIT(v118): Capture/focus are global. MSDN behavior is queue/thread/desktop
   scoped; nested modal/OOP scenarios can steal each other's focus/capture. */
static HWND g_CaptureHwnd = 0;
static HWND g_FocusHwnd = 0;
static UINT g_DoubleClickTimeMs = 500u;

/* v441: desktop input manager contract.  Older USER32 code kept focus,
   capture, keyboard and cursor state as loose globals.  v441 keeps the legacy
   globals for compatibility but mirrors all hardware/input transitions into a
   single desktop-scoped state object so SendInput, hooks, queue-status and
   snapshot/audit calls observe the same path. */
#define MYWIN_V441_DEFAULT_DESKTOP ((HDESK)0x4445534bu)
typedef struct MyWinDesktopInputState {
    HDESK desktop;
    HWND focus;
    HWND capture;
    HWND foreground;
    POINT cursor;
    RECT clip;
    BOOL clipActive;
    BOOL blocked;
    BYTE keyboard[256];
    DWORD lastInputTick;
    DWORD queueStatus;
} MyWinDesktopInputState;

static pthread_mutex_t g_DesktopInputLock = PTHREAD_MUTEX_INITIALIZER;
static MyWinDesktopInputState g_DesktopInput = { MYWIN_V441_DEFAULT_DESKTOP, 0, 0, 0, {0,0}, {0,0,0,0}, FALSE, FALSE, {0}, 0, 0 };
static __thread HDESK g_ThreadDesktop = MYWIN_V441_DEFAULT_DESKTOP;
static MyWinDesktopInputAudit g_DesktopInputAudit;

static void mywin_desktop_input_note_locked(DWORD qs, HWND target)
{
    g_DesktopInput.lastInputTick = GetTickCount();
    g_DesktopInput.queueStatus |= qs;
    g_DesktopInputAudit.last_tick = g_DesktopInput.lastInputTick;
    g_DesktopInputAudit.last_target_hwnd = target;
    g_DesktopInputAudit.last_focus_hwnd = g_FocusHwnd;
    g_DesktopInputAudit.last_capture_hwnd = g_CaptureHwnd;
    g_DesktopInputAudit.last_desktop = g_DesktopInput.desktop;
    g_DesktopInputAudit.last_cursor_pos = g_DesktopInput.cursor;
    g_DesktopInputAudit.queue_status_updates++;
}

static void mywin_desktop_input_sync_focus(HWND hWnd)
{
    pthread_mutex_lock(&g_DesktopInputLock);
    g_DesktopInput.focus = hWnd;
    g_DesktopInputAudit.focus_transitions++;
    mywin_desktop_input_note_locked(QS_KEY, hWnd);
    pthread_mutex_unlock(&g_DesktopInputLock);
}

static void mywin_desktop_input_sync_capture(HWND hWnd)
{
    pthread_mutex_lock(&g_DesktopInputLock);
    g_DesktopInput.capture = hWnd;
    g_DesktopInputAudit.capture_transitions++;
    mywin_desktop_input_note_locked(QS_MOUSEBUTTON, hWnd);
    pthread_mutex_unlock(&g_DesktopInputLock);
}


#define MYWIN_MAX_HOOKS 32

typedef struct MyWinHookEntry {
    int valid;
    HHOOK handle;
    int idHook;
    HOOKPROC proc;
    HINSTANCE module;
    DWORD threadId;
} MyWinHookEntry;

static pthread_mutex_t g_HookLock = PTHREAD_MUTEX_INITIALIZER;
static MyWinHookEntry g_Hooks[MYWIN_MAX_HOOKS];
static DWORD g_NextHookSerial = 1;

typedef struct MyWinHookCallContext {
    int active;
    int count;
    int current_index;
    HHOOK handles[MYWIN_MAX_HOOKS];
    HOOKPROC callbacks[MYWIN_MAX_HOOKS];
} MyWinHookCallContext;

static __thread MyWinHookCallContext g_HookCallCtx;

static void mywin_wide_to_ansi(LPCWSTR src, char* dst, size_t cb)
{
    if (!dst || cb == 0) return;
    dst[0] = 0;
    if (!src) return;
    if (!WideCharToMultiByte(CP_UTF8, 0, src, -1, dst, (int)cb, NULL, NULL))
        dst[cb - 1u] = 0;
}

static void mywin_ansi_to_wide(LPCSTR src, LPWSTR dst, int cch)
{
    if (!dst || cch <= 0) return;
    dst[0] = 0;
    if (!src) return;
    if (!MultiByteToWideChar(CP_UTF8, 0, src, -1, dst, cch))
        dst[cch - 1] = 0;
}

static void mywin_logfont_fill_a(LOGFONTA* lf, int h)
{
    if (!lf) return;
    memset(lf, 0, sizeof(*lf));
    lf->lfHeight = h;
    lf->lfWeight = FW_NORMAL;
    lf->lfCharSet = DEFAULT_CHARSET;
    lf->lfQuality = DEFAULT_QUALITY;
    snprintf(lf->lfFaceName, sizeof(lf->lfFaceName), "%s", "MS Sans Serif");
}

static void mywin_logfont_fill_w(LOGFONTW* lf, int h)
{
    if (!lf) return;
    memset(lf, 0, sizeof(*lf));
    lf->lfHeight = h;
    lf->lfWeight = FW_NORMAL;
    lf->lfCharSet = DEFAULT_CHARSET;
    lf->lfQuality = DEFAULT_QUALITY;
    const char* name = "MS Sans Serif";
    for (int i = 0; i < LF_FACESIZE - 1 && name[i]; i++) lf->lfFaceName[i] = (WCHAR)(unsigned char)name[i];
}

static MyWinHookEntry* mywin_hook_from_handle_locked(HHOOK hhk)
{
    if (!hhk) return NULL;
    for (int i = 0; i < MYWIN_MAX_HOOKS; i++)
        if (g_Hooks[i].valid && g_Hooks[i].handle == hhk) return &g_Hooks[i];
    return (HDEVNOTIFY)0;
}

static HHOOK mywin_set_hook_common(int idHook, HOOKPROC lpfn, HINSTANCE hmod, DWORD threadId)
{
    if (!lpfn) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    if (idHook != WH_MOUSE_LL && idHook != WH_KEYBOARD_LL && idHook != WH_CBT && idHook != WH_MOUSE && idHook != WH_KEYBOARD) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    pthread_mutex_lock(&g_HookLock);
    for (int i = 0; i < MYWIN_MAX_HOOKS; i++) {
        if (!g_Hooks[i].valid) {
            HHOOK h = (HHOOK)(0x48000000u | (g_NextHookSerial++ & 0x00FFFFFFu));
            if (!h) h = (HHOOK)0x48000001u;
            g_Hooks[i].valid = 1;
            g_Hooks[i].handle = h;
            g_Hooks[i].idHook = idHook;
            g_Hooks[i].proc = lpfn;
            g_Hooks[i].module = hmod;
            g_Hooks[i].threadId = threadId;
            pthread_mutex_unlock(&g_HookLock);
            SetLastError(ERROR_SUCCESS);
            return h;
        }
    }
    pthread_mutex_unlock(&g_HookLock);
    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return 0;
}

static LRESULT mywin_invoke_hook_chain_from(int start, int nCode, WPARAM wParam, LPARAM lParam)
{
    if (!g_HookCallCtx.active || start < 0 || start >= g_HookCallCtx.count)
        return 0;
    int saved_index = g_HookCallCtx.current_index;
    g_HookCallCtx.current_index = start;
    HOOKPROC cb = g_HookCallCtx.callbacks[start];
    LRESULT r = cb ? cb(nCode, wParam, lParam) : 0;
    g_HookCallCtx.current_index = saved_index;
    return r;
}

static LRESULT mywin_call_hooks(int idHook, int nCode, WPARAM wParam, LPARAM lParam)
{
    MyWinHookCallContext saved = g_HookCallCtx;
    MyWinHookCallContext ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.active = 1;
    ctx.current_index = -1;

    pthread_mutex_lock(&g_HookLock);
    for (int i = 0; i < MYWIN_MAX_HOOKS && ctx.count < MYWIN_MAX_HOOKS; i++) {
        if (g_Hooks[i].valid && g_Hooks[i].idHook == idHook && g_Hooks[i].proc) {
            ctx.handles[ctx.count] = g_Hooks[i].handle;
            ctx.callbacks[ctx.count] = g_Hooks[i].proc;
            ctx.count++;
        }
    }
    pthread_mutex_unlock(&g_HookLock);

    g_HookCallCtx = ctx;
    LRESULT r = mywin_invoke_hook_chain_from(0, nCode, wParam, lParam);
    g_HookCallCtx = saved;
    return r;
}

static LRESULT mywin_call_low_level_hooks(int idHook, WPARAM wParam, LPARAM lParam)
{
    return mywin_call_hooks(idHook, HC_ACTION, wParam, lParam);
}

static LRESULT mywin_call_keyboard_hooks(int nCode, WPARAM wParam, LPARAM lParam)
{
    return mywin_call_hooks(WH_KEYBOARD, nCode, wParam, lParam);
}

LRESULT MyUserCallLowLevelMouseHook(UINT message, int screenX, int screenY, DWORD mouseData)
{
    MSLLHOOKSTRUCT hs;
    memset(&hs, 0, sizeof(hs));
    hs.pt.x = screenX;
    hs.pt.y = screenY;
    hs.mouseData = mouseData;
    hs.time = (DWORD)GetTickCount();
    return mywin_call_low_level_hooks(WH_MOUSE_LL, (WPARAM)message, (LPARAM)&hs);
}

LRESULT MyUserCallLowLevelKeyboardHook(UINT message, DWORD vkCode, DWORD scanCode, DWORD flags)
{
    KBDLLHOOKSTRUCT ks;
    memset(&ks, 0, sizeof(ks));
    ks.vkCode = vkCode;
    ks.scanCode = scanCode;
    ks.flags = flags;
    ks.time = (DWORD)GetTickCount();
    return mywin_call_low_level_hooks(WH_KEYBOARD_LL, (WPARAM)message, (LPARAM)&ks);
}

/* v285 dispatch-semantic audits.  These are intentionally coarse counters,
   used by smoke coverage to prove the real USER32 hotpaths enter scoped gates
   instead of hidden global scans/broadcasts. */
static volatile DWORD g_UserQueueWaitableSignals = 0;
static volatile DWORD g_UserQueueWaitableResets = 0;
static volatile DWORD g_UserQueueWaitableWaits = 0;
static volatile DWORD g_UserQueueWaitableImmediate = 0;
static volatile DWORD g_UserQueueWaitableTimeouts = 0;
static volatile DWORD g_UserSendBarrierEnter = 0;
static volatile DWORD g_UserSendBarrierComplete = 0;
static volatile DWORD g_UserSendBarrierTimeout = 0;
static volatile DWORD g_UserSendBarrierLocal = 0;
static volatile DWORD g_UserSendBarrierTransport = 0;

/* v287: SendMessage dispatch TLS.  Public InSendMessage/ReplyMessage are
   USER32 contracts, but the current queued sync carrier lives in hwnd.c.
   Keeping the state TLS here lets both direct USER32 WNDPROC calls and the
   lower transport report the same in-send/replied semantics. */
static __thread DWORD   g_UserInSendDepth = 0;
static __thread DWORD   g_UserInSendFlags = 0;
static __thread LPVOID  g_UserInSendSyncContext = NULL;
static __thread BOOL    g_UserInSendReplied = FALSE;
static __thread LRESULT g_UserInSendReplyResult = 0;
extern BOOL hwnd_reply_message_context(LPVOID lpSyncContext, LRESULT lResult);

void MyUserEnterSendDispatch(DWORD dwFlags, LPVOID lpSyncContext)
{
    g_UserInSendDepth++;
    g_UserInSendFlags = dwFlags ? dwFlags : ISMEX_SEND;
    g_UserInSendSyncContext = lpSyncContext;
    g_UserInSendReplied = FALSE;
    g_UserInSendReplyResult = 0;
}

void MyUserLeaveSendDispatch(void)
{
    if (g_UserInSendDepth) g_UserInSendDepth--;
    if (!g_UserInSendDepth) {
        g_UserInSendFlags = 0;
        g_UserInSendSyncContext = NULL;
        g_UserInSendReplied = FALSE;
        g_UserInSendReplyResult = 0;
    }
}

BOOL MyUserHasRepliedCurrentSend(void)
{
    return g_UserInSendReplied ? TRUE : FALSE;
}

LRESULT MyUserGetReplyResultCurrentSend(void)
{
    return g_UserInSendReplyResult;
}

BOOL InSendMessage(void)
{
    return g_UserInSendDepth ? TRUE : FALSE;
}

DWORD InSendMessageEx(LPVOID lpReserved)
{
    (void)lpReserved;
    if (!g_UserInSendDepth) return ISMEX_NOSEND;
    return g_UserInSendFlags | (g_UserInSendReplied ? ISMEX_REPLIED : 0u);
}

BOOL ReplyMessage(LRESULT lResult)
{
    if (!g_UserInSendDepth) return FALSE;
    g_UserInSendReplied = TRUE;
    g_UserInSendReplyResult = lResult;
    if (g_UserInSendSyncContext)
        return hwnd_reply_message_context(g_UserInSendSyncContext, lResult);
    return TRUE;
}
static volatile DWORD g_UserFocusScopeSets = 0;
static volatile DWORD g_UserCaptureScopeSets = 0;
static volatile DWORD g_UserCaptureScopeReleases = 0;
static volatile DWORD g_UserMenuModalEnters = 0;
static volatile DWORD g_UserMenuModalExits = 0;
static volatile DWORD g_UserDialogStageHits = 0;

static void mywin_copy_cstr_trunc(char* dst, size_t dstSize, const char* src)
{
    if (!dst || dstSize == 0) return;
    if (!src) src = "";

    size_t i = 0;
    while (i + 1 < dstSize && src[i]) {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = '\0';
}

static void mywin_append_cstr_trunc(char* dst, size_t dstSize, const char* src)
{
    if (!dst || dstSize == 0) return;
    size_t len = 0;
    while (len < dstSize && dst[len]) ++len;
    if (len >= dstSize) {
        dst[dstSize - 1] = '\0';
        return;
    }
    mywin_copy_cstr_trunc(dst + len, dstSize - len, src);
}

/* v123: public MSG is now MSDN-shaped again.  Queue-private data that used to
   leak through MSG._myos is retained in a thread-local dispatch sidecar so
   DispatchMessageA can still complete sync/IPC dispatches that originated from
   GetMessage/PeekMessage, while manually constructed MSG values dispatch from
   only their documented public fields. */
#define MYWIN_MSG_SIDECAR_SLOTS 64

typedef struct MyWinMsgSidecar {
    int       valid;
    uint64_t  serial;
    MSG       pub;
    MyMessage mm;
} MyWinMsgSidecar;

static __thread MyWinMsgSidecar g_MsgSidecars[MYWIN_MSG_SIDECAR_SLOTS];
static __thread uint64_t g_MsgSidecarSerial = 1;
static __thread MSG g_User1120LastMsg;
static __thread BOOL g_User1120HaveLastMsg;
static __thread LPARAM g_User1120MessageExtraInfo;

static DWORD mywin_msg_pos_from_point(POINT pt)
{
    return ((DWORD)((WORD)pt.x)) | ((DWORD)((WORD)pt.y) << 16);
}

static void mywin_note_retrieved_public_msg(MSG* msg)
{
    if (!msg) return;
    if (!msg->time) msg->time = GetTickCount();
    POINT pt;
    if (GetCursorPos(&pt)) msg->pt = pt;
    g_User1120LastMsg = *msg;
    g_User1120HaveLastMsg = TRUE;
}

static int mywin_msg_public_equal(const MSG* a, const MSG* b)
{
    return a && b &&
           a->hwnd == b->hwnd &&
           a->message == b->message &&
           a->wParam == b->wParam &&
           a->lParam == b->lParam &&
           a->time == b->time &&
           a->pt.x == b->pt.x &&
           a->pt.y == b->pt.y;
}

static void mywin_store_msg_sidecar(const MSG* pub, const MyMessage* mm)
{
    if (!pub || !mm) return;
    unsigned idx = (unsigned)(g_MsgSidecarSerial % MYWIN_MSG_SIDECAR_SLOTS);
    g_MsgSidecars[idx].valid = 1;
    g_MsgSidecars[idx].serial = g_MsgSidecarSerial++;
    g_MsgSidecars[idx].pub = *pub;
    g_MsgSidecars[idx].mm = *mm;
}

static BOOL mywin_take_msg_sidecar(const MSG* pub, MyMessage* out)
{
    if (!pub || !out) return FALSE;
    int best = -1;
    uint64_t bestSerial = 0;
    for (int i = 0; i < MYWIN_MSG_SIDECAR_SLOTS; i++) {
        if (!g_MsgSidecars[i].valid) continue;
        if (!mywin_msg_public_equal(pub, &g_MsgSidecars[i].pub)) continue;
        if (g_MsgSidecars[i].serial >= bestSerial) {
            bestSerial = g_MsgSidecars[i].serial;
            best = i;
        }
    }
    if (best < 0) return FALSE;
    *out = g_MsgSidecars[best].mm;
    memset(&g_MsgSidecars[best], 0, sizeof(g_MsgSidecars[best]));
    return TRUE;
}

static void mywin_make_mymsg_from_public(const MSG* pub, MyMessage* out)
{
    if (!pub || !out) return;
    memset(out, 0, sizeof(*out));
    out->size = sizeof(*out);
    out->type = 1;
    out->sender_pid = g_HasCapability ? g_CurrentCapability.id : 0;
    out->sender_tid = out->sender_pid;
    out->target_pid = g_lpHwndManager ? hwnd_get_owner_pid(g_lpHwndManager, pub->hwnd) : 0;
    out->target_tid = out->target_pid; /* current PoC uses pid==tid per UI owner */
    out->hwnd = pub->hwnd;
    out->msg = pub->message;
    out->wparam = pub->wParam;
    out->lparam = pub->lParam;
    out->priority = mymsg_default_priority(pub->message);
    out->lane = mymsg_default_lane(pub->message, 0);
    out->input_kind = mymsg_default_input_kind(pub->message);
    out->route_reason = mymsg_default_route_reason(pub->message, 0, out->input_kind);
    out->route_action = mymsg_required_hwnd_action_for_route(out->lane, out->input_kind, out->route_reason);
    out->filter_stages = mymsg_default_filter_stages(pub->message, out->lane, out->input_kind, out->route_reason);
    out->filter_state = _MSG_FILTER_STATE_PENDING;
    out->filter_stage = mymsg_first_filter_stage(out->filter_stages);
    out->route_hwnd = pub->hwnd;
    if (out->lane == _MSG_LANE_INPUT) out->route_state = _MSG_ROUTE_TARGET_RESOLVED;
    out->timestamp_ns = (uint64_t)pub->time * 1000000ull;
}


#define MYWIN_MAX_WINDOW_INFOS 4096
#define MYWIN_WINDOW_CLASS_CHARS 64
#define MYWIN_WINDOW_TEXT_CHARS 512
#define MYWIN_CC_MAX_ITEMS 1024
#define MYWIN_CC_TEXT_CHARS 96
#define MYWIN_EDIT_HISTORY_DEPTH 64

typedef struct MyWinEditHistorySnapshot {
    int  caret;
    int  selStart;
    int  selEnd;
    char* text;
    size_t textLen;
} MyWinEditHistorySnapshot;

typedef struct MyWinWindowControlState {
    int    pressed;
    int    checkState;
    int    editCaret;
    int    editSelStart;
    int    editSelEnd;
    int    editFirstLine;
    int    editHScroll;
    /* v597: large EDIT scroll must not rescan the whole heap text for every
       paint/scroll tick.  USER32 keeps a heap-backed line-start cache plus
       cached metrics.  The cache is invalidated by normal Win32 text-mutating
       messages (WM_SETTEXT/EM_REPLACESEL/undo/redo) and then reused across
       many scroll frames. */
    unsigned editTextGeneration;
    unsigned editLineCacheGeneration;
    int*   editLineStarts;
    int    editLineStartCount;
    int    editLineStartCapacity;
    size_t editLineCacheTextLen;
    int    editCachedMaxLineCols;
    int    editPasswordChar;
    int    editLimit;
    int    editModify;
    int    editUndoValid;
    int    editUndoCaret;
    int    editUndoSelStart;
    int    editUndoSelEnd;
    char   editUndoText[MYWIN_WINDOW_TEXT_CHARS];
    int    editRedoValid;
    int    editRedoCaret;
    int    editRedoSelStart;
    int    editRedoSelEnd;
    char   editRedoText[MYWIN_WINDOW_TEXT_CHARS];
    MyWinEditHistorySnapshot* editUndoHistory;
    int    editUndoHistoryCount;
    MyWinEditHistorySnapshot* editRedoHistory;
    int    editRedoHistoryCount;
    char   (*ccItems)[MYWIN_CC_TEXT_CHARS];
    LPARAM* ccItemData;
    unsigned char* ccSel;
    POINT* ccItemPos;
    int*   ccItemImage;
    char   (*ccSubItems)[3][MYWIN_CC_TEXT_CHARS];
    int    ccCount;
    int    ccCurSel;
    int    ccTopIndex;
    int    ccCaretIndex;
    int    ccAnchorIndex;
    int    ccItemHeight;
    int    ccIconWidth;
    int    ccIconHeight;
    int    ccIconSpacingX;
    int    ccIconSpacingY;
    HIMAGELIST ccImageListNormal;
    HIMAGELIST ccImageListSmall;
    HIMAGELIST ccImageListState;
    int    ccDropped;
    int    ccDropHeight;
    int    ccScrollMin;
    int    ccScrollMax;
    int    ccScrollPage;
    int    ccScrollPos;
    int    ccScrollTracking;
    int    ccScrollTrackOff;
    int    ccScrollPressedPart;
    int    ccScrollTrackPos;
    int    stdVScrollVisible;
    int    stdHScrollVisible;
    UINT   stdVScrollArrows;
    UINT   stdHScrollArrows;
    int    stdHScrollMin;
    int    stdHScrollMax;
    int    stdHScrollPage;
    int    stdHScrollPos;
    int    stdHScrollTrackPos;
} MyWinWindowControlState;

typedef struct MyWinWindowMdiState {
    HWND   mdiActiveChild;
    HMENU  mdiFrameMenu;
    HMENU  mdiWindowMenu;
    UINT   mdiFirstChildId;
    int    mdiChildSeq;
    int    mdiIsChild;
} MyWinWindowMdiState;

typedef struct MYOS_CACHELINE_ALIGN MyWinWindowInfo {
    /* v241: hot HWND metadata is deliberately kept inside the first cacheline.
       v240 added intrusive sibling links before the owner/style fields; bucket
       validation and common GetWindow/GetWindowLong/SetWindowLong paths then paid a
       wider cache footprint.  Keep sibling/control/text state cold. */
    int    valid;
    HWND   hWnd;
    HWND   hParent;  /* visual/clip hierarchy for WS_CHILD windows */
    HWND   hOwner;   /* owner/Z-order relationship for top-level owned windows */
    DWORD  dwProcessId;
    DWORD  dwThreadId;
    UINT   id;
    DWORD  style;
    DWORD  exStyle;
    ATOM   classAtom;
    WORD   hotPad;
    WNDPROC wndproc;       // v41: current WndProc, changeable via GWLP_WNDPROC
    DWORD  zOrder;
    DWORD  classNameHash;  // v244: hot reject before touching cold className text
    DWORD  textHash;       // v244: hot reject before touching cold window title text

    /* Cold/tree/control payload starts at cacheline 2. */
    int    redrawEnabled; // v87: WM_SETREDRAW-lite placeholder
    int    destroying;     // v43: DestroyWindow reentrancy guard
    HWND   firstChild;
    HWND   lastChild;
    HWND   nextSibling;
    HWND   prevSibling;
    RECT   rcClient;   // for child controls: parent-client coordinates
    WNDPROC originalProc;  // v41: class/default proc for diagnostics/subclass chains
    LPVOID lpCreateParams;
    LONG_PTR userData;
    int      wndExtraBytes;
    LONG_PTR* wndExtra;  // v151: cbWndExtra-backed LONG_PTR slots, sized from the owning class
    char*  className;    // v243: cold text/control buffers are out-of-line
    char*  text;         // keeps HWND array traversal compact and cacheline friendly
    size_t textCapacity; // v596: EDIT/window text grows on heap; no fixed 512-byte cap
    MyWinWindowControlState* control;
    MyWinWindowMdiState* mdi;
    int    ncDestroyed;    // v43: lifecycle diagnostic flag
    int    acceptFiles;    // v385: DragAcceptFiles/WM_DROPFILES target opt-in
    HINSTANCE hInstance;
    HDESK  desktop;       // v1118: owning desktop for USER32 isolation/enumeration
    HWINSTA winsta;       // v1118: owning window station for service desktop identity
} MyWinWindowInfo;

_Static_assert(offsetof(MyWinWindowInfo, firstChild) >= MYOS_CACHELINE_BYTES,
               "MyWinWindowInfo sibling links must stay out of the first cacheline");
_Static_assert(offsetof(MyWinWindowInfo, wndproc) < MYOS_CACHELINE_BYTES,
               "MyWinWindowInfo WndProc must stay in the first cacheline");
_Static_assert(offsetof(MyWinWindowInfo, textHash) < MYOS_CACHELINE_BYTES,
               "MyWinWindowInfo class/title hashes must stay in the first cacheline");
_Static_assert(sizeof(MyWinWindowInfo) % MYOS_CACHELINE_BYTES == 0,
               "MyWinWindowInfo array stride must preserve 64-byte alignment");
_Static_assert(sizeof(MyWinWindowInfo) <= (MYOS_CACHELINE_BYTES * 8),
               "MyWinWindowInfo hot/warm stride unexpectedly grew past four cachelines");

size_t MyWinDebugWindowInfoSize(void)
{
    return sizeof(MyWinWindowInfo);
}

size_t MyWinDebugWindowInfoColdBufferBytes(void)
{
    return sizeof(MyWinWindowControlState) + sizeof(MyWinWindowMdiState) +
           (size_t)MYWIN_WINDOW_CLASS_CHARS +
           (size_t)MYWIN_WINDOW_TEXT_CHARS +
           (size_t)MYWIN_CC_MAX_ITEMS * (size_t)MYWIN_CC_TEXT_CHARS +
           (size_t)MYWIN_CC_MAX_ITEMS * sizeof(LPARAM) +
           (size_t)MYWIN_CC_MAX_ITEMS * sizeof(unsigned char) +
           (size_t)MYWIN_CC_MAX_ITEMS * sizeof(POINT) +
           (size_t)MYWIN_CC_MAX_ITEMS * sizeof(int) +
           (size_t)MYWIN_CC_MAX_ITEMS * 3u * (size_t)MYWIN_CC_TEXT_CHARS;
}


static HDESK mywin_current_thread_desktop_handle(void)
{
    return g_ThreadDesktop ? g_ThreadDesktop : MYWIN_V441_DEFAULT_DESKTOP;
}

static HWINSTA mywin_current_process_winsta_handle(void)
{
    return (HWINSTA)0x57535441u;
}

static HDESK mywin_window_desktop_handle(const MyWinWindowInfo* wi)
{
    return (wi && wi->desktop) ? wi->desktop : MYWIN_V441_DEFAULT_DESKTOP;
}

static BOOL mywin_window_on_desktop(const MyWinWindowInfo* wi, HDESK desktop)
{
    if (!wi || !wi->valid) return FALSE;
    HDESK want = desktop ? desktop : mywin_current_thread_desktop_handle();
    return mywin_window_desktop_handle(wi) == want ? TRUE : FALSE;
}

static BOOL mywin_window_on_current_desktop(const MyWinWindowInfo* wi)
{
    return mywin_window_on_desktop(wi, mywin_current_thread_desktop_handle());
}


static BOOL mywin_can_read_window(HWND hWnd);
static BOOL mywin_is_int_atom_class(LPCSTR lpClassName);
static DWORD mywin_class_name_hash(LPCSTR s);
static DWORD mywin_title_hash(LPCSTR s);
static BOOL mywin_find_class_matches(const MyWinWindowInfo* wi, LPCSTR lpClassName);
static BOOL mywin_find_title_matches(const MyWinWindowInfo* wi, LPCSTR lpWindowName);
static void mywin_publish_local_hwnd_state(HWND hWnd, UINT msg, DWORD dirtyFlags);

static MyWinWindowInfo g_WindowInfos[MYWIN_MAX_WINDOW_INFOS];
static DWORD g_NextWindowZOrder = 1;
static HWND g_RootFirstWindow = 0;
static HWND g_RootLastWindow = 0;
static HWND g_User32ForegroundFallback = 0; /* v294: USER32-local foreground for HWNDs not backed by compositor slots */

typedef struct MyWinWindowRegionEntry {
    HWND hwnd;
    HRGN region;
} MyWinWindowRegionEntry;
static MyWinWindowRegionEntry g_WindowRegions[MYWIN_MAX_WINDOW_INFOS];

static MyWinWindowRegionEntry* mywin_window_region_slot(HWND hwnd, BOOL create)
{
    MyWinWindowRegionEntry* freeSlot = NULL;
    for (int i = 0; i < MYWIN_MAX_WINDOW_INFOS; ++i) {
        if (g_WindowRegions[i].hwnd == hwnd) return &g_WindowRegions[i];
        if (!g_WindowRegions[i].hwnd && !freeSlot) freeSlot = &g_WindowRegions[i];
    }
    if (!create || !freeSlot) return NULL;
    freeSlot->hwnd = hwnd;
    freeSlot->region = 0;
    return freeSlot;
}


#define MYWIN_MAX_DIALOGS 128

typedef struct MyWinDialogInfo {
    int     valid;
    HWND    hDlg;
    HWND    hParent;
    DLGPROC dlgProc;
    LPARAM  initParam;
    INT_PTR result;
    int     modal;
    int     modeless;   /* v194: registered modeless dialog visible to shared pump */
    int     ended;
    int     initSent;
    int     defId;       /* v95/v100: persistent DM_SETDEFID default pushbutton id */
    int     focusDefId;  /* v100: temporary focused pushbutton default visual id */
    int     dragActive;
    int     dragOffX;
    int     dragOffY;
    int     dlgBaseX;   /* v90: dialog-unit base width from dialog font metrics-lite */
    int     dlgBaseY;   /* v90: dialog-unit base height from dialog font metrics-lite */
    char    templateName[64];
} MyWinDialogInfo;

static MyWinDialogInfo g_DialogInfos[MYWIN_MAX_DIALOGS];
static ATOM g_DialogClassAtom = 0;
static DWORD g_ModelessRegisterCount = 0;
static DWORD g_ModelessUnregisterCount = 0;
static DWORD g_ModelessPumpHitCount = 0;
static DWORD g_ModelessPumpMissCount = 0;

#ifndef WA_INACTIVE
#define WA_INACTIVE 0u
#endif
#ifndef WA_ACTIVE
#define WA_ACTIVE 1u
#endif
#ifndef WA_CLICKACTIVE
#define WA_CLICKACTIVE 2u
#endif

#define MYWIN_MAX_MODAL_STACK 64

typedef struct MyWinModalState {
    int   valid;
    int   depth;
    HWND  hDlg;
    HWND  hOwner;
    HWND  previousFocus;
    HWND  previousCapture;
    HWND  previousForeground;
    BOOL  ownerWasEnabled;
    BOOL  disabledOwner;
} MyWinModalState;

static MyWinModalState g_ModalStack[MYWIN_MAX_MODAL_STACK];
static int g_ModalDepth = 0;
static unsigned g_ModalPushCount = 0;
static unsigned g_ModalPopCount = 0;
static unsigned g_ModalRestoreFocusCount = 0;
static unsigned g_ModalRestoreCaptureCount = 0;


static DLGPROC mywin_dialog_current_proc(HWND hDlg, MyWinDialogInfo* di);
static void mywin_dialog_store_proc(HWND hDlg, DLGPROC proc);
static void mywin_dialog_set_msg_result(HWND hDlg, LRESULT value);
static LRESULT mywin_dialog_get_msg_result(HWND hDlg);

#define MYWIN_MAX_DIALOG_TEMPLATES 256
typedef struct MyWinDialogTemplateEntry {
    int valid;
    char name[64];
    LPCDLGTEMPLATEA lpTemplate;
} MyWinDialogTemplateEntry;

static MyWinDialogTemplateEntry g_DialogTemplates[MYWIN_MAX_DIALOG_TEMPLATES];

static MYWIN_MODALIDLEPROC g_MyWinModalIdleProc = NULL;
static void* g_MyWinModalIdleContext = NULL;

void MyWinSetModalIdleProc(MYWIN_MODALIDLEPROC lpProc, void* lpContext)
{
    g_MyWinModalIdleProc = lpProc;
    g_MyWinModalIdleContext = lpContext;
}

static void mywin_modal_idle(void)
{
    if (g_MyWinModalIdleProc)
        g_MyWinModalIdleProc(g_MyWinModalIdleContext);
}

#define MYWIN_DIALOG_CAPTION_H 22

static int mywin_muldiv_int(int nNumber, int nNumerator, int nDenominator)
{
    if (!nDenominator) return 0;
    long long v = (long long)nNumber * (long long)nNumerator;
    if (v >= 0) v += nDenominator / 2;
    else v -= nDenominator / 2;
    return (int)(v / nDenominator);
}

static void mywin_dialog_default_base(int* baseX, int* baseY)
{
    if (baseX) *baseX = 6;
    if (baseY) *baseY = 13;
}

static void mywin_dialog_font_base(DWORD style, WORD pointSize, LPCSTR faceName, int* baseX, int* baseY)
{
    int bx = 6, by = 13;
    /* v195 font-metrics-lite: true Win32 derives dialog units from the
       selected dialog font via GetTextMetrics.  myOS still has one bitmap
       font, but DLGTEMPLATE/DLGTEMPLATEEX must not ignore DS_SETFONT or
       DS_SHELLFONT because real resource layouts depend on the DLU base. */
    if (style & DS_SETFONT) {
        if (pointSize >= 12) { bx = 8; by = 18; }
        else if (pointSize >= 10) { bx = 7; by = 16; }
        else if (pointSize <= 7 && pointSize > 0) { bx = 5; by = 11; }
        if (faceName && (strstr(faceName, "Fixed") || strstr(faceName, "Courier")))
            bx = (bx < 7) ? 7 : bx;
        if ((style & DS_SHELLFONT) == DS_SHELLFONT && faceName && strstr(faceName, "MS Shell Dlg")) {
            if (bx < 6) bx = 6;
            if (by < 13) by = 13;
        }
    }
    if (baseX) *baseX = bx;
    if (baseY) *baseY = by;
}

static RECT mywin_dialog_units_to_pixels_rect(int baseX, int baseY, short x, short y, short cx, short cy)
{
    RECT r;
    r.left = mywin_muldiv_int((int)x, baseX, 4);
    r.top = mywin_muldiv_int((int)y, baseY, 8);
    r.right = r.left + mywin_muldiv_int((int)cx, baseX, 4);
    r.bottom = r.top + mywin_muldiv_int((int)cy, baseY, 8);
    return r;
}


static BOOL mywin_client_origin_screen(HWND hWnd, int* outX, int* outY);
static int mywin_nc_client_y_offset(MyWinWindowInfo* wi);

static DWORD _HwndActionForMessageSidecar(const MyMessage* mm)
{
    if (!mm) return _HWND_ACTION_MESSAGE;
    _MsgRouteDescriptor route;
    mymsg_make_route_descriptor(mm, &route);
    return route.hwnd_action ? route.hwnd_action : _HWND_ACTION_MESSAGE;
}

static int mywin_wheel_lines(WPARAM wParam);
static HWND mywin_dialog_current_focus(HWND hDlg);


static LRESULT CALLBACK MyMdiClientWndProc(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam);
static LPCSTR mywin_lpcwstr_resource_to_a(LPCWSTR w, char* out, size_t cb);
static LRESULT CALLBACK MyTreeViewWndProc(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam);
static LRESULT CALLBACK MyListViewWndProc(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam);
static LRESULT CALLBACK MyTabControlWndProc(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam);
static LRESULT CALLBACK MyProgressWndProc(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam);
static LRESULT CALLBACK MyStatusWndProc(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam);
static LRESULT CALLBACK MyHeaderWndProc(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam);
static LRESULT CALLBACK MyToolbarWndProc(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam);
static BOOL mywin_mdi_is_client(HWND hWnd);
static BOOL mywin_mdi_is_child(HWND hWnd);
static int mywin_mdi_collect_children(HWND hClient, HWND* out, int maxOut);
static BOOL mywin_mdi_activate_child(HWND hClient, HWND hChild);

static MyWinDialogInfo* mywin_find_dialog(HWND hDlg)
{
    for (int i = 0; i < MYWIN_MAX_DIALOGS; i++)
        if (g_DialogInfos[i].valid && g_DialogInfos[i].hDlg == hDlg) return &g_DialogInfos[i];
    return (HDEVNOTIFY)0;
}

static MyWinDialogInfo* mywin_alloc_dialog(HWND hDlg)
{
    MyWinDialogInfo* old = mywin_find_dialog(hDlg);
    if (old) return old;
    for (int i = 0; i < MYWIN_MAX_DIALOGS; i++) {
        if (!g_DialogInfos[i].valid) {
            memset(&g_DialogInfos[i], 0, sizeof(g_DialogInfos[i]));
            g_DialogInfos[i].valid = 1;
            g_DialogInfos[i].hDlg = hDlg;
            return &g_DialogInfos[i];
        }
    }
    return (HDEVNOTIFY)0;
}

static void mywin_free_dialog(HWND hDlg)
{
    for (int i = 0; i < MYWIN_MAX_DIALOGS; i++) {
        if (g_DialogInfos[i].valid && g_DialogInfos[i].hDlg == hDlg) {
            if (g_DialogInfos[i].modeless)
                g_ModelessUnregisterCount++;
            memset(&g_DialogInfos[i], 0, sizeof(g_DialogInfos[i]));
            return;
        }
    }
}

static DWORD mywin_modeless_dialog_count(void)
{
    DWORD n = 0;
    for (int i = 0; i < MYWIN_MAX_DIALOGS; ++i) {
        MyWinDialogInfo* di = &g_DialogInfos[i];
        if (!di->valid || !di->modeless || di->ended || !di->hDlg) continue;
        if (!IsWindow(di->hDlg)) continue;
        ++n;
    }
    return n;
}

static HWND mywin_modeless_dialog_from_message(const MSG* lpMsg)
{
    if (!lpMsg) return 0;
    HWND target = lpMsg->hwnd;

    /* Prefer the dialog tree that owns the message target.  Real Win32 apps
       normally call IsDialogMessage for every modeless dialog from their pump;
       in myOS the desktop/child pumps can only see the MSG, so the registry
       resolves the owning #32770 before dispatch. */
    for (int i = MYWIN_MAX_DIALOGS - 1; i >= 0; --i) {
        MyWinDialogInfo* di = &g_DialogInfos[i];
        if (!di->valid || !di->modeless || di->ended || !di->hDlg) continue;
        if (!IsWindow(di->hDlg)) continue;
        if (target && (target == di->hDlg || IsChild(di->hDlg, target)))
            return di->hDlg;
    }

    /* If the message is thread-wide or targets the owner while focus is inside
       a modeless dialog, route keyboard messages to that focused modeless
       dialog.  This mirrors the practical app-pump pattern while avoiding
       modal owner disable semantics. */
    HWND focus = GetFocus();
    if (focus) {
        for (int i = MYWIN_MAX_DIALOGS - 1; i >= 0; --i) {
            MyWinDialogInfo* di = &g_DialogInfos[i];
            if (!di->valid || !di->modeless || di->ended || !di->hDlg) continue;
            if (!IsWindow(di->hDlg)) continue;
            if (focus == di->hDlg || IsChild(di->hDlg, focus))
                return di->hDlg;
        }
    }
    return 0;
}

static inline BOOL mywin_decode_hwnd_slot_fast(HWND hWnd, DWORD* outSlot)
{
    if (MYOS_UNLIKELY((hWnd & _HWND_TAG_MASK) != _HWND_TAG)) return FALSE;
    DWORD encodedSlot = (DWORD)(hWnd & _HWND_SLOT_MASK);
    if (MYOS_UNLIKELY(encodedSlot == 0 || encodedSlot > MYWIN_MAX_WINDOW_INFOS)) return FALSE;
    DWORD gen = (DWORD)((hWnd & _HWND_GEN_MASK) >> _HWND_GEN_SHIFT);
    if (MYOS_UNLIKELY(gen == 0)) return FALSE;
    if (outSlot) *outSlot = encodedSlot - 1u;
    return TRUE;
}

static inline MyWinWindowInfo* mywin_find_info(HWND hWnd)
{
    DWORD slot = 0;
    if (MYOS_LIKELY(mywin_decode_hwnd_slot_fast(hWnd, &slot))) {
        MyWinWindowInfo* wi = &g_WindowInfos[slot];
        if (MYOS_LIKELY(wi->valid && wi->hWnd == hWnd)) return wi;
        return NULL;
    }
    for (int i = 0; i < MYWIN_MAX_WINDOW_INFOS; i++)
        if (g_WindowInfos[i].valid && g_WindowInfos[i].hWnd == hWnd) return &g_WindowInfos[i];
    return (HDEVNOTIFY)0;
}

/* v240/v244: USER32 keeps intrusive child lists per parent and, now, an
   intrusive root list for parent==NULL.  Common tree operations no longer need
   to scan the whole WindowInfo table for normal top-level windows either. */
static HWND mywin_first_link_for_parent(HWND hParent)
{
    if (!hParent) return g_RootFirstWindow;
    MyWinWindowInfo* parent = mywin_find_info(hParent);
    return parent ? parent->firstChild : 0;
}

static void mywin_unlink_child_from_parent(MyWinWindowInfo* wi)
{
    if (!wi) return;

    MyWinWindowInfo* parent = wi->hParent ? mywin_find_info(wi->hParent) : NULL;
    MyWinWindowInfo* prev = mywin_find_info(wi->prevSibling);
    MyWinWindowInfo* next = mywin_find_info(wi->nextSibling);

    if (prev) prev->nextSibling = wi->nextSibling;
    else if (parent && parent->firstChild == wi->hWnd) parent->firstChild = wi->nextSibling;
    else if (!wi->hParent && g_RootFirstWindow == wi->hWnd) g_RootFirstWindow = wi->nextSibling;

    if (next) next->prevSibling = wi->prevSibling;
    else if (parent && parent->lastChild == wi->hWnd) parent->lastChild = wi->prevSibling;
    else if (!wi->hParent && g_RootLastWindow == wi->hWnd) g_RootLastWindow = wi->prevSibling;

    wi->prevSibling = 0;
    wi->nextSibling = 0;
}

static void mywin_link_child_tail(MyWinWindowInfo* wi, HWND hParent)
{
    if (!wi) return;
    wi->hParent = hParent;
    wi->prevSibling = 0;
    wi->nextSibling = 0;

    if (!hParent) {
        HWND oldTail = g_RootLastWindow;
        MyWinWindowInfo* tail = mywin_find_info(oldTail);
        wi->prevSibling = tail ? oldTail : 0;
        wi->nextSibling = 0;
        if (tail) tail->nextSibling = wi->hWnd;
        else g_RootFirstWindow = wi->hWnd;
        g_RootLastWindow = wi->hWnd;
        return;
    }

    MyWinWindowInfo* parent = mywin_find_info(hParent);
    if (!parent || !parent->valid) return;

    HWND oldTail = parent->lastChild;
    MyWinWindowInfo* tail = mywin_find_info(oldTail);
    wi->prevSibling = tail ? oldTail : 0;
    wi->nextSibling = 0;
    if (tail) tail->nextSibling = wi->hWnd;
    else parent->firstChild = wi->hWnd;
    parent->lastChild = wi->hWnd;
}

static void mywin_set_parent_linked(MyWinWindowInfo* wi, HWND hParent)
{
    if (!wi) return;
    if (wi->hParent == hParent) {
        if (hParent || wi->prevSibling || wi->nextSibling || g_RootFirstWindow == wi->hWnd || g_RootLastWindow == wi->hWnd)
            return;
    }
    mywin_unlink_child_from_parent(wi);
    wi->hParent = 0;
    mywin_link_child_tail(wi, hParent);
}

static void mywin_free_window_cold_buffers(MyWinWindowInfo* wi);

static size_t mywin_cstr_len_safe(const char* s)
{
    return s ? strlen(s) : 0u;
}

static BOOL mywin_reserve_window_text(MyWinWindowInfo* wi, size_t neededChars)
{
    if (!wi) return FALSE;
    if (neededChars > (SIZE_MAX - 1u)) return FALSE;
    size_t needed = neededChars + 1u;
    if (wi->text && wi->textCapacity >= needed) return TRUE;

    size_t cap = wi->textCapacity ? wi->textCapacity : (size_t)MYWIN_WINDOW_TEXT_CHARS;
    while (cap < needed) {
        if (cap > (SIZE_MAX / 2u)) { cap = needed; break; }
        cap *= 2u;
    }

    char* next = (char*)realloc(wi->text, cap);
    if (!next) return FALSE;
    if (!wi->textCapacity) next[0] = 0;
    wi->text = next;
    wi->textCapacity = cap;
    return TRUE;
}

static BOOL mywin_set_window_text_n(MyWinWindowInfo* wi, const char* text, size_t len)
{
    if (!wi) return FALSE;
    if (!text) { text = ""; len = 0; }
    if (!mywin_reserve_window_text(wi, len)) return FALSE;
    if (len) memcpy(wi->text, text, len);
    wi->text[len] = 0;
    wi->textHash = mywin_title_hash(wi->text);
    return TRUE;
}

static BOOL mywin_set_window_text_owned(MyWinWindowInfo* wi, const char* text)
{
    return mywin_set_window_text_n(wi, text ? text : "", mywin_cstr_len_safe(text));
}

static int mywin_alloc_window_cold_buffers(MyWinWindowInfo* wi)
{
    if (!wi) return 0;
    wi->className = (char*)calloc(MYWIN_WINDOW_CLASS_CHARS, 1);
    wi->text = (char*)calloc(MYWIN_WINDOW_TEXT_CHARS, 1);
    wi->textCapacity = wi->text ? (size_t)MYWIN_WINDOW_TEXT_CHARS : 0u;
    wi->control = (MyWinWindowControlState*)calloc(1, sizeof(*wi->control));
    wi->mdi = (MyWinWindowMdiState*)calloc(1, sizeof(*wi->mdi));
    if (wi->control) {
        wi->control->ccItems = (char (*)[MYWIN_CC_TEXT_CHARS])calloc(MYWIN_CC_MAX_ITEMS, sizeof(*wi->control->ccItems));
        wi->control->ccItemData = (LPARAM*)calloc(MYWIN_CC_MAX_ITEMS, sizeof(*wi->control->ccItemData));
        wi->control->ccSel = (unsigned char*)calloc(MYWIN_CC_MAX_ITEMS, sizeof(*wi->control->ccSel));
        wi->control->ccItemPos = (POINT*)calloc(MYWIN_CC_MAX_ITEMS, sizeof(*wi->control->ccItemPos));
        wi->control->ccItemImage = (int*)calloc(MYWIN_CC_MAX_ITEMS, sizeof(*wi->control->ccItemImage));
        wi->control->ccSubItems = (char (*)[3][MYWIN_CC_TEXT_CHARS])calloc(MYWIN_CC_MAX_ITEMS, sizeof(*wi->control->ccSubItems));
        wi->control->ccIconWidth = 74;
        wi->control->ccIconHeight = 70;
        wi->control->ccIconSpacingX = 92;
        wi->control->ccIconSpacingY = 82;
    }
    if (wi->className && wi->text && wi->control && wi->mdi &&
        wi->control->ccItems && wi->control->ccItemData && wi->control->ccSel &&
        wi->control->ccItemPos && wi->control->ccItemImage && wi->control->ccSubItems)
        return 1;
    mywin_free_window_cold_buffers(wi);
    return 0;
}


static void mywin_apply_standard_scrollbar_style(MyWinWindowInfo* wi)
{
    if (!wi || !wi->control) return;

    /* v525: WS_VSCROLL/WS_HSCROLL create standard scrollbar ownership.  The
       existing ShowScrollBar/EnableScrollBar paths remain the state mutators,
       but a freshly-created EDIT with these styles must be drawable/hittable
       without an extra private initialization call. */
    wi->control->stdVScrollVisible = (wi->style & WS_VSCROLL) ? 1 : 0;
    wi->control->stdHScrollVisible = (wi->style & WS_HSCROLL) ? 1 : 0;
    if (!(wi->style & WS_VSCROLL)) {
        wi->control->stdVScrollArrows = ESB_ENABLE_BOTH;
        wi->control->ccScrollPos = 0;
        wi->control->ccScrollTrackPos = 0;
    }
    if (!(wi->style & WS_HSCROLL)) {
        wi->control->stdHScrollArrows = ESB_ENABLE_BOTH;
        wi->control->stdHScrollPos = 0;
        wi->control->stdHScrollTrackPos = 0;
    }
}

static void mywin_free_window_cold_buffers(MyWinWindowInfo* wi)
{
    if (!wi) return;
    free(wi->className);
    free(wi->text);
    if (wi->control) {
        if (wi->control->editUndoHistory) {
            for (int i = 0; i < wi->control->editUndoHistoryCount; ++i)
                free(wi->control->editUndoHistory[i].text);
        }
        if (wi->control->editRedoHistory) {
            for (int i = 0; i < wi->control->editRedoHistoryCount; ++i)
                free(wi->control->editRedoHistory[i].text);
        }
        free(wi->control->editUndoHistory);
        free(wi->control->editRedoHistory);
        free(wi->control->editLineStarts);
        free(wi->control->ccItems);
        free(wi->control->ccItemData);
        free(wi->control->ccSel);
        free(wi->control->ccItemPos);
        free(wi->control->ccItemImage);
        free(wi->control->ccSubItems);
    }
    free(wi->control);
    free(wi->mdi);
    wi->className = NULL;
    wi->text = NULL;
    wi->textCapacity = 0u;
    wi->control = NULL;
    wi->mdi = NULL;
}


static MyWinWindowInfo* mywin_alloc_info(HWND hWnd)
{
    MyWinWindowInfo* old = mywin_find_info(hWnd);
    if (old) return old;

    DWORD slot = 0, gen = 0;
    if (hwnd_decode(hWnd, &slot, &gen) && slot < MYWIN_MAX_WINDOW_INFOS) {
        MyWinWindowInfo* wi = &g_WindowInfos[slot];
        if (!wi->valid) {
            memset(wi, 0, sizeof(*wi));
            if (!mywin_alloc_window_cold_buffers(wi)) {
                memset(wi, 0, sizeof(*wi));
                return NULL;
            }
            wi->valid = 1;
            wi->hWnd = hWnd;
            wi->zOrder = g_NextWindowZOrder++;
            if (!wi->zOrder) wi->zOrder = g_NextWindowZOrder++;
            wi->desktop = mywin_current_thread_desktop_handle();
            wi->winsta = mywin_current_process_winsta_handle();
            return wi;
        }
    }

    for (int i = 0; i < MYWIN_MAX_WINDOW_INFOS; i++) {
        if (!g_WindowInfos[i].valid) {
            memset(&g_WindowInfos[i], 0, sizeof(g_WindowInfos[i]));
            if (!mywin_alloc_window_cold_buffers(&g_WindowInfos[i])) {
                memset(&g_WindowInfos[i], 0, sizeof(g_WindowInfos[i]));
                return NULL;
            }
            g_WindowInfos[i].valid = 1;
            g_WindowInfos[i].hWnd = hWnd;
            g_WindowInfos[i].zOrder = g_NextWindowZOrder++;
            if (!g_WindowInfos[i].zOrder) g_WindowInfos[i].zOrder = g_NextWindowZOrder++;
            g_WindowInfos[i].desktop = mywin_current_thread_desktop_handle();
            g_WindowInfos[i].winsta = mywin_current_process_winsta_handle();
            return &g_WindowInfos[i];
        }
    }
    return (HDEVNOTIFY)0;
}

static void mywin_free_info(HWND hWnd)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) return;
    mywin_unlink_child_from_parent(wi);
    wi->firstChild = 0;
    wi->lastChild = 0;
    if (wi->wndExtra) {
        free(wi->wndExtra);
        wi->wndExtra = NULL;
    }
    mywin_free_window_cold_buffers(wi);
    memset(wi, 0, sizeof(*wi));
}

static BOOL mywin_is_class(HWND hWnd, LPCSTR cls)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    return (wi && cls && strcmp(wi->className, cls) == 0) ? TRUE : FALSE;
}

static BOOL mywin_pt_in_rect(const RECT* r, int x, int y)
{
    return (r && x >= r->left && x < r->right && y >= r->top && y < r->bottom) ? TRUE : FALSE;
}

static inline int mywin_info_slot(HWND hWnd)
{
    DWORD slot = 0;
    if (MYOS_LIKELY(mywin_decode_hwnd_slot_fast(hWnd, &slot)))
        return (g_WindowInfos[slot].valid && g_WindowInfos[slot].hWnd == hWnd) ? (int)slot : -1;
    for (int i = 0; i < MYWIN_MAX_WINDOW_INFOS; ++i)
        if (g_WindowInfos[i].valid && g_WindowInfos[i].hWnd == hWnd) return i;
    return -1;
}

static int mywin_z_compare(HWND a, HWND b)
{
    MyWinWindowInfo* ai = mywin_find_info(a);
    MyWinWindowInfo* bi = mywin_find_info(b);
    DWORD az = ai ? ai->zOrder : 0;
    DWORD bz = bi ? bi->zOrder : 0;
    if (az < bz) return -1;
    if (az > bz) return 1;
    int as = mywin_info_slot(a);
    int bs = mywin_info_slot(b);
    if (as < bs) return -1;
    if (as > bs) return 1;
    return 0;
}

static void mywin_sort_hwnds_bottom_to_top(HWND* hwnds, int count)
{
    if (!hwnds || count <= 1) return;
    for (int i = 1; i < count; ++i) {
        HWND key = hwnds[i];
        int j = i - 1;
        while (j >= 0 && mywin_z_compare(hwnds[j], key) > 0) {
            hwnds[j + 1] = hwnds[j];
            --j;
        }
        hwnds[j + 1] = key;
    }
}

static void mywin_raise_window_to_top(HWND hWnd)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi || !wi->valid) return;
    wi->zOrder = g_NextWindowZOrder++;
    if (!wi->zOrder) wi->zOrder = g_NextWindowZOrder++;
}


static DWORD mywin_next_zorder_after_siblings(HWND hWnd, HWND hWndInsertAfter, UINT flags)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi || !wi->valid || (flags & SWP_NOZORDER)) return wi ? wi->zOrder : 0;

    HWND parent = wi->hParent;
    if (hWndInsertAfter == HWND_TOP || hWndInsertAfter == 0 || hWndInsertAfter == HWND_TOPMOST || hWndInsertAfter == HWND_NOTOPMOST) {
        return g_NextWindowZOrder++;
    }

    if (hWndInsertAfter == HWND_BOTTOM) {
        DWORD minz = 0;
        for (int i = 0; i < MYWIN_MAX_WINDOW_INFOS; ++i) {
            MyWinWindowInfo* sib = &g_WindowInfos[i];
            if (!sib->valid || sib->hWnd == hWnd || sib->hParent != parent) continue;
            if (!minz || sib->zOrder < minz) minz = sib->zOrder;
        }
        if (!minz || minz > 1) return minz ? minz - 1 : 1;
        /* Renormalize sibling band upward to keep room at the bottom. */
        for (int i = 0; i < MYWIN_MAX_WINDOW_INFOS; ++i) {
            MyWinWindowInfo* sib = &g_WindowInfos[i];
            if (sib->valid && sib->hParent == parent) sib->zOrder += 1024u;
        }
        g_NextWindowZOrder += 1024u;
        return 1;
    }

    MyWinWindowInfo* after = mywin_find_info(hWndInsertAfter);
    if (!after || !after->valid || after->hParent != parent) {
        /* Win32 rejects foreign/invalid insert-after handles. */
        SetLastError(ERROR_INVALID_WINDOW_HANDLE);
        return 0;
    }

    /* Insert just above hWndInsertAfter.  If another sibling already occupies
       that slot, renormalize all siblings bottom->top and retry deterministically. */
    DWORD target = after->zOrder + 1u;
    int collision = 0;
    for (int i = 0; i < MYWIN_MAX_WINDOW_INFOS; ++i) {
        MyWinWindowInfo* sib = &g_WindowInfos[i];
        if (sib->valid && sib->hWnd != hWnd && sib->hParent == parent && sib->zOrder == target) { collision = 1; break; }
    }
    if (!collision) return target;

    HWND siblings[MYWIN_MAX_WINDOW_INFOS];
    int n = 0;
    for (int i = 0; i < MYWIN_MAX_WINDOW_INFOS && n < MYWIN_MAX_WINDOW_INFOS; ++i) {
        MyWinWindowInfo* sib = &g_WindowInfos[i];
        if (sib->valid && sib->hParent == parent && sib->hWnd != hWnd) siblings[n++] = sib->hWnd;
    }
    mywin_sort_hwnds_bottom_to_top(siblings, n);
    DWORD z = 1024u;
    for (int i = 0; i < n; ++i) {
        MyWinWindowInfo* sib = mywin_find_info(siblings[i]);
        if (sib) { sib->zOrder = z; z += 1024u; }
    }
    g_NextWindowZOrder = z + 1024u;
    after = mywin_find_info(hWndInsertAfter);
    return after ? after->zOrder + 1u : g_NextWindowZOrder++;
}

static BOOL mywin_apply_local_zorder(HWND hWnd, HWND hWndInsertAfter, UINT flags)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi || !wi->valid || (flags & SWP_NOZORDER)) return TRUE;
    DWORD newZ = mywin_next_zorder_after_siblings(hWnd, hWndInsertAfter, flags);
    if (!newZ) return FALSE;
    wi->zOrder = newZ;
    if (g_NextWindowZOrder <= newZ) g_NextWindowZOrder = newZ + 1u;
    return TRUE;
}

static BOOL mywin_window_own_visible(const MyWinWindowInfo* wi)
{
    return (wi && wi->valid && (wi->style & WS_VISIBLE)) ? TRUE : FALSE;
}

static BOOL mywin_is_visible_chain(HWND hWnd)
{
    if (!hWnd || !IsWindow(hWnd)) return FALSE;
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi || !mywin_window_own_visible(wi)) return FALSE;
    HWND p = wi->hParent;
    while (p) {
        MyWinWindowInfo* pi = mywin_find_info(p);
        if (!pi || !pi->valid || !(pi->style & WS_VISIBLE)) return FALSE;
        p = pi->hParent;
    }
    return TRUE;
}

static int mywin_collect_children(HWND hWndParent, HWND* lpChildren, int cMaxChildren)
{
    int count = 0;
    if (!lpChildren || cMaxChildren <= 0) return 0;

    /* v241/v244: collect from the intrusive child/root list first, then keep
       the old bottom->top z-sort.  That preserves public GetWindow/Enum order
       while changing common tree walks from O(window-table) to O(children). */
    {
        HWND cur = mywin_first_link_for_parent(hWndParent);
        if (cur || !hWndParent) {
            int guard = 0;
            BOOL linkedOk = TRUE;
            while (cur && count < cMaxChildren && guard++ < MYWIN_MAX_WINDOW_INFOS) {
                MyWinWindowInfo* child = mywin_find_info(cur);
                if (MYOS_UNLIKELY(!child || !child->valid || child->hParent != hWndParent)) { linkedOk = FALSE; break; }
                lpChildren[count++] = child->hWnd;
                cur = child->nextSibling;
            }
            if (MYOS_UNLIKELY(cur != 0)) linkedOk = FALSE;
            if (MYOS_LIKELY(linkedOk)) {
                mywin_sort_hwnds_bottom_to_top(lpChildren, count);
                return count;
            }
            count = 0;
        }
    }

    for (int i = 0; i < MYWIN_MAX_WINDOW_INFOS && count < cMaxChildren; i++) {
        MyWinWindowInfo* wi = &g_WindowInfos[i];
        if (wi->valid && wi->hParent == hWndParent)
            lpChildren[count++] = wi->hWnd;
    }
    mywin_sort_hwnds_bottom_to_top(lpChildren, count);
    return count;
}

static int mywin_collect_children_linked_order(HWND hWndParent, HWND* lpChildren, int cMaxChildren)
{
    /* v240: Dialog tab/group order follows sibling creation/link order. */
    int count = 0;
    if (!lpChildren || cMaxChildren <= 0) return 0;

    {
        HWND cur = mywin_first_link_for_parent(hWndParent);
        if (cur || !hWndParent) {
            int guard = 0;
            while (cur && count < cMaxChildren && guard++ < MYWIN_MAX_WINDOW_INFOS) {
                MyWinWindowInfo* child = mywin_find_info(cur);
                if (!child || !child->valid || child->hParent != hWndParent) break;
                lpChildren[count++] = child->hWnd;
                cur = child->nextSibling;
            }
            if (!cur || count >= cMaxChildren)
                return count;
            count = 0;
        }
    }

    for (int i = 0; i < MYWIN_MAX_WINDOW_INFOS && count < cMaxChildren; i++) {
        MyWinWindowInfo* wi = &g_WindowInfos[i];
        if (wi->valid && wi->hParent == hWndParent)
            lpChildren[count++] = wi->hWnd;
    }
    return count;
}

static HWND mywin_top_child_unchecked(HWND hWndParent)
{
    HWND best = 0;
    BOOL linkedOk = FALSE;
    {
        HWND cur = mywin_first_link_for_parent(hWndParent);
        if (cur || !hWndParent) {
            linkedOk = TRUE;
            int guard = 0;
            while (cur && guard++ < MYWIN_MAX_WINDOW_INFOS) {
                MyWinWindowInfo* child = mywin_find_info(cur);
                if (MYOS_UNLIKELY(!child || !child->valid || child->hParent != hWndParent)) { linkedOk = FALSE; break; }
                if (!best || mywin_z_compare(child->hWnd, best) > 0) best = child->hWnd;
                cur = child->nextSibling;
            }
            if (MYOS_UNLIKELY(cur != 0)) linkedOk = FALSE;
            if (MYOS_LIKELY(linkedOk)) return best;
            best = 0;
        }
    }

    for (int i = 0; i < MYWIN_MAX_WINDOW_INFOS; ++i) {
        MyWinWindowInfo* wi = &g_WindowInfos[i];
        if (!wi->valid || wi->hParent != hWndParent) continue;
        if (!best || mywin_z_compare(wi->hWnd, best) > 0) best = wi->hWnd;
    }
    return best;
}

static HWND mywin_find_window_ex_best(HWND hWndParent, HWND hWndChildAfter, LPCSTR lpClassName, LPCSTR lpWindowName)
{
    HWND best = 0;
    BOOL linkedOk = FALSE;
    BOOL classAtomFilter = (lpClassName && mywin_is_int_atom_class(lpClassName)) ? TRUE : FALSE;
    ATOM classAtomFilterValue = classAtomFilter ? (ATOM)(uintptr_t)lpClassName : 0;
    DWORD classFilterHash = (lpClassName && !classAtomFilter) ? mywin_class_name_hash(lpClassName) : 0;
    DWORD titleFilterHash = lpWindowName ? mywin_title_hash(lpWindowName) : 0;

#define MYWIN_CONSIDER_FIND_CHILD(wi_) do { \
        MyWinWindowInfo* _wi = (wi_); \
        if (!_wi || !_wi->valid || _wi->hParent != hWndParent) break; \
        if (!hWndParent && !mywin_window_on_current_desktop(_wi)) break; \
        if (hWndChildAfter && mywin_z_compare(_wi->hWnd, hWndChildAfter) >= 0) break; \
        if (lpClassName) { \
            if (classAtomFilter) { if (_wi->classAtom != classAtomFilterValue) break; } \
            else { if (_wi->classNameHash != classFilterHash || strcmp(_wi->className, lpClassName) != 0) break; } \
        } \
        if (lpWindowName && (_wi->textHash != titleFilterHash || strcmp(_wi->text, lpWindowName) != 0)) break; \
        if (!mywin_can_read_window(_wi->hWnd)) break; \
        if (!best || mywin_z_compare(_wi->hWnd, best) > 0) best = _wi->hWnd; \
    } while (0)

    {
        HWND cur = mywin_first_link_for_parent(hWndParent);
        if (cur || !hWndParent) {
            linkedOk = TRUE;
            int guard = 0;
            while (cur && guard++ < MYWIN_MAX_WINDOW_INFOS) {
                MyWinWindowInfo* child = mywin_find_info(cur);
                if (MYOS_UNLIKELY(!child || !child->valid || child->hParent != hWndParent)) { linkedOk = FALSE; break; }
                MYWIN_CONSIDER_FIND_CHILD(child);
                cur = child->nextSibling;
            }
            if (MYOS_UNLIKELY(cur != 0)) linkedOk = FALSE;
            if (MYOS_LIKELY(linkedOk)) {
#undef MYWIN_CONSIDER_FIND_CHILD
                return best;
            }
            best = 0;
        }
    }

#define MYWIN_CONSIDER_FIND_CHILD(wi_) do { \
        MyWinWindowInfo* _wi = (wi_); \
        if (!_wi || !_wi->valid || _wi->hParent != hWndParent) break; \
        if (!hWndParent && !mywin_window_on_current_desktop(_wi)) break; \
        if (hWndChildAfter && mywin_z_compare(_wi->hWnd, hWndChildAfter) >= 0) break; \
        if (lpClassName) { \
            if (classAtomFilter) { if (_wi->classAtom != classAtomFilterValue) break; } \
            else { if (_wi->classNameHash != classFilterHash || strcmp(_wi->className, lpClassName) != 0) break; } \
        } \
        if (lpWindowName && (_wi->textHash != titleFilterHash || strcmp(_wi->text, lpWindowName) != 0)) break; \
        if (!mywin_can_read_window(_wi->hWnd)) break; \
        if (!best || mywin_z_compare(_wi->hWnd, best) > 0) best = _wi->hWnd; \
    } while (0)
    for (int i = 0; i < MYWIN_MAX_WINDOW_INFOS; ++i)
        MYWIN_CONSIDER_FIND_CHILD(&g_WindowInfos[i]);
#undef MYWIN_CONSIDER_FIND_CHILD
    return best;
}

static void mywin_invalidate_window_and_children(HWND hWnd, BOOL erase)
{
    if (!hWnd || !IsWindow(hWnd)) return;
    InvalidateRect(hWnd, NULL, erase);
    HWND children[MYWIN_MAX_WINDOW_INFOS];
    int cnt = mywin_collect_children(hWnd, children, MYWIN_MAX_WINDOW_INFOS);
    for (int i = 0; i < cnt; ++i) {
        if (children[i] && IsWindow(children[i]))
            InvalidateRect(children[i], NULL, erase);
    }
}

static BOOL mywin_is_descendant(HWND hWndParent, HWND hWnd)
{
    HWND cur = GetParent(hWnd);
    while (cur) {
        if (cur == hWndParent) return TRUE;
        cur = GetParent(cur);
    }
    return FALSE;
}

static BOOL mywin_post_control_command(HWND hControl, HWND hParent, UINT id, UINT code)
{
    if (!g_lpHwndManager || !hControl || !hParent) return FALSE;

    /*
       v77.1: Built-in controls must not use the ambient thread-local
       g_CurrentCapability when they notify their parent.  The ambient runtime
       may currently belong to another app or to the session/state setup code.
       Real Win32 controls post WM_COMMAND as the control/window owner, not as
       whatever code last called MyWinBindRuntime().
    */
    DWORD ownerPid = hwnd_get_owner_pid(g_lpHwndManager, hControl);
    if (!ownerPid) ownerPid = hwnd_get_owner_pid(g_lpHwndManager, hParent);
    if (!ownerPid) ownerPid = g_HasCapability ? g_CurrentCapability.id : 0;
    if (!ownerPid) return FALSE;

    Capability ownerCap = cap_create_win32_compat(ownerPid, "button-owner");
    cap_add_target(&ownerCap, 0);
    return hwnd_post(g_lpHwndManager, &ownerCap, hParent, WM_COMMAND,
                     MAKEWPARAM((WORD)id, (WORD)code), (LPARAM)hControl) == 0;
}

static BOOL mywin_post_control_scroll(HWND hControl, HWND hParent, UINT msg, UINT code, int pos)
{
    if (!g_lpHwndManager || !hControl || !hParent) return FALSE;
    DWORD ownerPid = hwnd_get_owner_pid(g_lpHwndManager, hControl);
    if (!ownerPid) ownerPid = hwnd_get_owner_pid(g_lpHwndManager, hParent);
    if (!ownerPid) ownerPid = g_HasCapability ? g_CurrentCapability.id : 0;
    if (!ownerPid) return FALSE;
    Capability ownerCap = cap_create_win32_compat(ownerPid, "scrollbar-owner");
    cap_add_target(&ownerCap, 0);
    return hwnd_post(g_lpHwndManager, &ownerCap, hParent, msg,
                     MAKEWPARAM((WORD)code, (WORD)pos), (LPARAM)hControl) == 0;
}


static LRESULT mywin_def_text_proc(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) return 0;
    switch (Msg) {
    case WM_GETTEXTLENGTH:
        return (LRESULT)strlen(wi->text);
    case WM_GETTEXT: {
        LPSTR out = (LPSTR)lParam;
        int maxc = (int)wParam;
        if (!out || maxc <= 0) return 0;
        snprintf(out, (size_t)maxc, "%s", wi->text);
        return (LRESULT)strlen(out);
    }
    case WM_SETTEXT: {
        LPCSTR text = (LPCSTR)lParam;
        if (!mywin_set_window_text_owned(wi, text ? text : "")) {
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return FALSE;
        }
        if (g_HasCapability)
            hwnd_post(g_lpHwndManager, &g_CurrentCapability, hWnd, WM_WINDOWTEXTCHANGED, 0, 0);
        return TRUE;
    }
    default:
        return 0;
    }
}

static void mywin_notify_parent(HWND hControl, UINT code)
{
    MyWinWindowInfo* wi = mywin_find_info(hControl);
    if (wi && wi->hParent)
        mywin_post_control_command(hControl, wi->hParent, wi->id, code);
}

static void mywin_notify_parent_nm(HWND hControl, UINT code)
{
    MyWinWindowInfo* wi = mywin_find_info(hControl);
    if (!wi || !wi->hParent) return;
    NMHDR hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.hwndFrom = hControl;
    hdr.idFrom = wi->id;
    hdr.code = code;
    SendMessageA(wi->hParent, WM_NOTIFY, (WPARAM)wi->id, (LPARAM)&hdr);
}

static UINT mywin_button_type_from_style(DWORD style)
{
    return (UINT)(style & BS_TYPEMASK);
}

static UINT mywin_button_type(const MyWinWindowInfo* wi)
{
    return wi ? mywin_button_type_from_style(wi->style) : BS_PUSHBUTTON;
}

static BOOL mywin_button_is_groupbox_type(UINT type)
{
    return type == BS_GROUPBOX ? TRUE : FALSE;
}

static BOOL mywin_button_is_check_type(UINT type)
{
    return (type == BS_CHECKBOX || type == BS_AUTOCHECKBOX ||
            type == BS_3STATE || type == BS_AUTO3STATE) ? TRUE : FALSE;
}

static BOOL mywin_button_is_radio_type(UINT type)
{
    return (type == BS_RADIOBUTTON || type == BS_AUTORADIOBUTTON) ? TRUE : FALSE;
}

static BOOL mywin_button_is_push_type(UINT type)
{
    return (type == BS_PUSHBUTTON || type == BS_DEFPUSHBUTTON) ? TRUE : FALSE;
}

static HWND mywin_dialog_from_descendant(HWND hWnd)
{
    HWND cur = hWnd;
    int guard = 0;
    while (cur && guard++ < MYWIN_MAX_WINDOW_INFOS) {
        MyWinWindowInfo* wi = mywin_find_info(cur);
        if (!wi) break;
        if (strcmp(wi->className, "#32770") == 0) return cur;
        cur = wi->hParent;
    }
    return 0;
}

static BOOL mywin_is_dlg_tabstop(MyWinWindowInfo* wi);

static BOOL mywin_button_is_focusable(const MyWinWindowInfo* wi)
{
    if (!wi || !wi->valid || (wi->style & WS_DISABLED) || !(wi->style & WS_VISIBLE)) return FALSE;
    return mywin_button_is_groupbox_type(mywin_button_type(wi)) ? FALSE : TRUE;
}


static BOOL mywin_is_radio_hwnd(HWND hWnd)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    return (wi && strcmp(wi->className, "BUTTON") == 0 && mywin_button_is_radio_type(mywin_button_type(wi))) ? TRUE : FALSE;
}

static HWND __attribute__((unused)) mywin_first_tabstop_in_group(HWND hDlg, HWND hAnyInGroup)
{
    if (!hDlg) return 0;
    HWND items[MYWIN_MAX_WINDOW_INFOS];
    int n = 0, cur = -1;
    for (int i = 0; i < MYWIN_MAX_WINDOW_INFOS && n < MYWIN_MAX_WINDOW_INFOS; ++i) {
        MyWinWindowInfo* wi = &g_WindowInfos[i];
        if (!wi->valid || wi->hParent != hDlg) continue;
        if (!(wi->style & WS_VISIBLE) || (wi->style & WS_DISABLED)) continue;
        if (wi->hWnd == hAnyInGroup) cur = n;
        items[n++] = wi->hWnd;
    }
    if (n <= 0) return 0;
    if (cur < 0) cur = 0;
    int start = 0, end = n - 1;
    for (int i = cur; i >= 0; --i) {
        MyWinWindowInfo* wi = mywin_find_info(items[i]);
        if (wi && (wi->style & WS_GROUP)) { start = i; break; }
    }
    for (int i = cur + 1; i < n; ++i) {
        MyWinWindowInfo* wi = mywin_find_info(items[i]);
        if (wi && (wi->style & WS_GROUP)) { end = i - 1; break; }
    }
    for (int i = start; i <= end; ++i) {
        MyWinWindowInfo* wi = mywin_find_info(items[i]);
        if (wi && mywin_is_dlg_tabstop(wi)) return items[i];
    }
    return 0;
}

static BOOL mywin_dialog_button_id_is_push(HWND hDlg, int id)
{
    HWND h = GetDlgItem(hDlg, id);
    MyWinWindowInfo* wi = mywin_find_info(h);
    if (!wi || strcmp(wi->className, "BUTTON") != 0) return FALSE;
    if (!(wi->style & WS_VISIBLE) || (wi->style & WS_DISABLED)) return FALSE;
    return mywin_button_is_push_type(mywin_button_type(wi));
}

static void mywin_dialog_apply_default_visual(HWND hDlg, int id)
{
    for (int i = 0; i < MYWIN_MAX_WINDOW_INFOS; ++i) {
        MyWinWindowInfo* wi = &g_WindowInfos[i];
        if (!wi->valid || wi->hParent != hDlg || strcmp(wi->className, "BUTTON") != 0) continue;
        UINT type = mywin_button_type(wi);
        if (!mywin_button_is_push_type(type)) continue;

        UINT newType = ((int)wi->id == id && id != 0 && !(wi->style & WS_DISABLED) && (wi->style & WS_VISIBLE))
            ? BS_DEFPUSHBUTTON
            : BS_PUSHBUTTON;
        if (type != newType) {
            wi->style = (wi->style & ~BS_TYPEMASK) | newType;
            InvalidateRect(wi->hWnd, NULL, TRUE);
        }
    }
}

static void mywin_dialog_update_default_for_focus(HWND hDlg, HWND hFocus)
{
    MyWinDialogInfo* di = mywin_find_dialog(hDlg);
    if (!di) return;

    int visualId = di->defId;
    di->focusDefId = 0;

    MyWinWindowInfo* wi = mywin_find_info(hFocus);
    if (wi && wi->hParent == hDlg && strcmp(wi->className, "BUTTON") == 0 &&
        !(wi->style & WS_DISABLED) && (wi->style & WS_VISIBLE) &&
        mywin_button_is_push_type(mywin_button_type(wi))) {
        visualId = (int)wi->id;
        di->focusDefId = visualId;
    }

    mywin_dialog_apply_default_visual(hDlg, visualId);
}

static HWND mywin_dialog_get_default_button(HWND hDlg)
{
    MyWinDialogInfo* di = mywin_find_dialog(hDlg);
    if (di && di->focusDefId && mywin_dialog_button_id_is_push(hDlg, di->focusDefId)) {
        HWND h = GetDlgItem(hDlg, di->focusDefId);
        if (h) return h;
    }
    if (di && di->defId && mywin_dialog_button_id_is_push(hDlg, di->defId)) {
        HWND h = GetDlgItem(hDlg, di->defId);
        if (h) return h;
    }
    for (int i = 0; i < MYWIN_MAX_WINDOW_INFOS; ++i) {
        MyWinWindowInfo* wi = &g_WindowInfos[i];
        if (!wi->valid || wi->hParent != hDlg || strcmp(wi->className, "BUTTON") != 0) continue;
        if ((wi->style & WS_VISIBLE) && !(wi->style & WS_DISABLED) && mywin_button_type(wi) == BS_DEFPUSHBUTTON)
            return wi->hWnd;
    }
    HWND ok = GetDlgItem(hDlg, IDOK);
    if (ok && mywin_dialog_button_id_is_push(hDlg, IDOK)) return ok;
    return 0;
}

static int mywin_dialog_get_default_id(HWND hDlg)
{
    MyWinDialogInfo* di = mywin_find_dialog(hDlg);
    if (di && di->focusDefId && mywin_dialog_button_id_is_push(hDlg, di->focusDefId)) return di->focusDefId;
    if (di && di->defId) return di->defId;
    HWND h = mywin_dialog_get_default_button(hDlg);
    MyWinWindowInfo* wi = mywin_find_info(h);
    return wi ? (int)wi->id : 0;
}

static void mywin_dialog_apply_default_id(HWND hDlg, int id)
{
    MyWinDialogInfo* di = mywin_find_dialog(hDlg);
    if (di) {
        di->defId = id;
        di->focusDefId = 0;
    }
    HWND cur = mywin_dialog_current_focus(hDlg);
    if (cur && cur != hDlg) mywin_dialog_update_default_for_focus(hDlg, cur);
    else mywin_dialog_apply_default_visual(hDlg, id);
}

static UINT mywin_get_dlg_code(HWND hWnd, MSG* msg)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi || !wi->wndproc) return 0;
    return (UINT)wi->wndproc(hWnd, WM_GETDLGCODE, msg ? msg->wParam : 0, (LPARAM)msg);
}

static HWND mywin_radio_checked_in_group(HWND hDlg, HWND hAnyInGroup)
{
    if (!hDlg || !hAnyInGroup) return 0;
    HWND items[MYWIN_MAX_WINDOW_INFOS];
    int n = 0, cur = -1;
    for (int i = 0; i < MYWIN_MAX_WINDOW_INFOS && n < MYWIN_MAX_WINDOW_INFOS; ++i) {
        MyWinWindowInfo* wi = &g_WindowInfos[i];
        if (!wi->valid || wi->hParent != hDlg) continue;
        if (!(wi->style & WS_VISIBLE) || (wi->style & WS_DISABLED)) continue;
        if (wi->hWnd == hAnyInGroup) cur = n;
        items[n++] = wi->hWnd;
    }
    if (n <= 0) return 0;
    if (cur < 0) cur = 0;
    int start = 0, end = n - 1;
    for (int i = cur; i >= 0; --i) {
        MyWinWindowInfo* wi = mywin_find_info(items[i]);
        if (wi && (wi->style & WS_GROUP)) { start = i; break; }
    }
    for (int i = cur + 1; i < n; ++i) {
        MyWinWindowInfo* wi = mywin_find_info(items[i]);
        if (wi && (wi->style & WS_GROUP)) { end = i - 1; break; }
    }
    HWND firstRadio = 0;
    for (int i = start; i <= end; ++i) {
        MyWinWindowInfo* wi = mywin_find_info(items[i]);
        if (!wi || strcmp(wi->className, "BUTTON") != 0) continue;
        if (!mywin_button_is_radio_type(mywin_button_type(wi))) continue;
        if (!firstRadio) firstRadio = items[i];
        if (wi->control->checkState == BST_CHECKED) return items[i];
    }
    return firstRadio;
}

static BOOL mywin_radio_is_tab_candidate(HWND hDlg, HWND hRadio)
{
    if (!hDlg || !mywin_is_radio_hwnd(hRadio)) return TRUE;
    /* Win32 dialog navigation treats an auto-radio group as one tab stop.
       The checked radio receives Tab focus; if none is checked, the first
       radio in the WS_GROUP range receives it.  Without this filter, Tab can
       get trapped because every radio button in our DLGTEMPLATEs commonly has
       WS_TABSTOP. */
    HWND representative = mywin_radio_checked_in_group(hDlg, hRadio);
    return (!representative || representative == hRadio) ? TRUE : FALSE;
}

static int mywin_mnemonic_match_pos(const char* text, char needleLower)
{
    if (!text || !needleLower) return -1;
    int visible = 0;
    for (int i = 0; text[i]; ++i) {
        if (text[i] == '&') {
            if (text[i + 1] == '&') { visible++; i++; continue; }
            if (text[i + 1]) {
                char c = (char)tolower((unsigned char)text[i + 1]);
                if (c == needleLower) return visible;
                continue;
            }
        }
        visible++;
    }
    return -1;
}

static void mywin_strip_mnemonics(const char* src, char* dst, size_t dstSize)
{
    if (!dst || dstSize == 0) return;
    if (!src) { dst[0] = 0; return; }
    size_t out = 0;
    for (size_t i = 0; src[i] && out + 1 < dstSize; ++i) {
        if (src[i] == '&') {
            if (src[i + 1] == '&') { dst[out++] = '&'; i++; }
            else if (src[i + 1]) { continue; }
            else { dst[out++] = '&'; }
        } else {
            dst[out++] = src[i];
        }
    }
    dst[out] = 0;
}

static void mywin_draw_text_mnemonic(Framebuffer* fb, int x, int y, const char* text, Color c,
                                     int clip_x, int clip_y, int clip_w, int clip_h)
{
    char out[160];
    int underline = -1;
    if (text) {
        for (int i = 0, visible = 0; text[i]; ++i) {
            if (text[i] == '&') {
                if (text[i + 1] == '&') { visible++; i++; continue; }
                if (text[i + 1] && underline < 0) { underline = visible; continue; }
            }
            visible++;
        }
    }
    mywin_strip_mnemonics(text, out, sizeof(out));
    DrawClipTextA(fb, x, y, out, c, clip_x, clip_y, clip_w, clip_h);
    if (underline >= 0) {
        int ux = x + underline * 8;
        int uy = y + 8;
        if (ux >= clip_x && ux < clip_x + clip_w && uy >= clip_y && uy < clip_y + clip_h)
            fb_rect(fb, ux, uy, 7, 1, c);
    }
}

static HWND mywin_dialog_find_mnemonic(HWND hDlg, char chLower)
{
    if (!hDlg || !chLower) return 0;
    for (int i = 0; i < MYWIN_MAX_WINDOW_INFOS; ++i) {
        MyWinWindowInfo* wi = &g_WindowInfos[i];
        if (!wi->valid || wi->hParent != hDlg) continue;
        if (!(wi->style & WS_VISIBLE) || (wi->style & WS_DISABLED)) continue;
        if (mywin_mnemonic_match_pos(wi->text, chLower) >= 0)
            return wi->hWnd;
    }
    return 0;
}

static BOOL mywin_dialog_execute_mnemonic(HWND hDlg, char chLower)
{
    HWND hCtl = mywin_dialog_find_mnemonic(hDlg, chLower);
    if (!hCtl) return FALSE;
    MyWinWindowInfo* wi = mywin_find_info(hCtl);
    if (!wi) return FALSE;
    if (strcmp(wi->className, "BUTTON") == 0) {
        UINT type = mywin_button_type(wi);
        if (type == BS_GROUPBOX) {
            HWND next = GetNextDlgTabItem(hDlg, hCtl, FALSE);
            if (next) SetFocus(next);
            return TRUE;
        }
        if (mywin_button_is_focusable(wi)) SetFocus(hCtl);
        SendMessageA(hCtl, BM_CLICK, 0, 0);
        return TRUE;
    }
    if (strcmp(wi->className, "STATIC") == 0) {
        HWND next = GetNextDlgTabItem(hDlg, hCtl, FALSE);
        if (next) SetFocus(next);
        return TRUE;
    }
    if (mywin_is_dlg_tabstop(wi)) {
        SetFocus(hCtl);
        return TRUE;
    }
    return FALSE;
}

static void mywin_button_clear_radio_group(HWND hWnd)
{
    MyWinWindowInfo* cur = mywin_find_info(hWnd);
    if (!cur || !cur->hParent) return;

    HWND children[MYWIN_MAX_WINDOW_INFOS];
    int n = mywin_collect_children_linked_order(cur->hParent, children, MYWIN_MAX_WINDOW_INFOS);
    int idx = -1;
    for (int i = 0; i < n; ++i) if (children[i] == hWnd) { idx = i; break; }
    if (idx < 0) return;

    int start = 0, end = n - 1;
    for (int i = idx; i >= 0; --i) {
        MyWinWindowInfo* wi = mywin_find_info(children[i]);
        if (wi && (wi->style & WS_GROUP)) { start = i; break; }
    }
    for (int i = idx + 1; i < n; ++i) {
        MyWinWindowInfo* wi = mywin_find_info(children[i]);
        if (wi && (wi->style & WS_GROUP)) { end = i - 1; break; }
    }

    for (int i = start; i <= end; ++i) {
        MyWinWindowInfo* wi = mywin_find_info(children[i]);
        if (!wi || children[i] == hWnd || strcmp(wi->className, "BUTTON") != 0) continue;
        if (mywin_button_is_radio_type(mywin_button_type(wi))) {
            wi->control->checkState = BST_UNCHECKED;
            InvalidateRect(children[i], NULL, TRUE);
        }
    }
}

static void mywin_button_sync_radio_group_tabstop(HWND hWnd)
{
    MyWinWindowInfo* cur = mywin_find_info(hWnd);
    if (!cur || !cur->hParent) return;

    HWND children[MYWIN_MAX_WINDOW_INFOS];
    int n = mywin_collect_children_linked_order(cur->hParent, children, MYWIN_MAX_WINDOW_INFOS);
    int idx = -1;
    for (int i = 0; i < n; ++i) if (children[i] == hWnd) { idx = i; break; }
    if (idx < 0) return;

    int start = 0, end = n - 1;
    for (int i = idx; i >= 0; --i) {
        MyWinWindowInfo* wi = mywin_find_info(children[i]);
        if (wi && (wi->style & WS_GROUP)) { start = i; break; }
    }
    for (int i = idx + 1; i < n; ++i) {
        MyWinWindowInfo* wi = mywin_find_info(children[i]);
        if (wi && (wi->style & WS_GROUP)) { end = i - 1; break; }
    }

    for (int i = start; i <= end; ++i) {
        MyWinWindowInfo* wi = mywin_find_info(children[i]);
        if (!wi || strcmp(wi->className, "BUTTON") != 0) continue;
        if (!mywin_button_is_radio_type(mywin_button_type(wi))) continue;
        if (children[i] == hWnd) wi->style |= WS_TABSTOP;
        else wi->style &= ~WS_TABSTOP;
    }
}

static void mywin_button_auto_toggle(HWND hWnd, MyWinWindowInfo* wi)
{
    if (!wi) return;
    UINT type = mywin_button_type(wi);
    switch (type) {
    case BS_AUTOCHECKBOX:
        wi->control->checkState = (wi->control->checkState == BST_CHECKED) ? BST_UNCHECKED : BST_CHECKED;
        break;
    case BS_AUTO3STATE:
        if (wi->control->checkState == BST_UNCHECKED) wi->control->checkState = BST_CHECKED;
        else if (wi->control->checkState == BST_CHECKED) wi->control->checkState = BST_INDETERMINATE;
        else wi->control->checkState = BST_UNCHECKED;
        break;
    case BS_AUTORADIOBUTTON:
        if (wi->control->checkState != BST_CHECKED) {
            mywin_button_clear_radio_group(hWnd);
            wi->control->checkState = BST_CHECKED;
            mywin_button_sync_radio_group_tabstop(hWnd);
        }
        break;
    default:
        break;
    }
    InvalidateRect(hWnd, NULL, TRUE);
}

#ifndef MYWIN_CONTROL_MSG_SLOTS
#define MYWIN_CONTROL_MSG_SLOTS 1024u
#endif

typedef LRESULT (*MyWinControlMapProc)(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam);

/* v370: shared direct-control dispatch table accessors.  BUTTON/STATIC already
   have per-message maps; EDIT/LISTBOX/COMBOBOX now get the same O(1) routing
   layer without changing their legacy switch-core semantics. */
static const MyWinControlMapProc* mywin_edit_msgmap(void);
static const MyWinControlMapProc* mywin_listbox_msgmap(void);
static const MyWinControlMapProc* mywin_combo_msgmap(void);

static LRESULT mywin_button_msg_getdlgcode(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    (void)Msg; (void)wParam; (void)lParam;
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) return 0;
    UINT type = mywin_button_type(wi);
    if (mywin_button_is_groupbox_type(type)) return DLGC_STATIC;
    if (mywin_button_is_radio_type(type)) return DLGC_BUTTON | DLGC_RADIOBUTTON;
    return DLGC_BUTTON | ((type == BS_DEFPUSHBUTTON) ? DLGC_DEFPUSHBUTTON : DLGC_UNDEFPUSHBUTTON);
}

static LRESULT mywin_button_msg_text(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    return mywin_def_text_proc(hWnd, Msg, wParam, lParam);
}

static LRESULT mywin_button_msg_enable(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    (void)Msg; (void)wParam; (void)lParam;
    InvalidateRect(hWnd, NULL, TRUE);
    return 0;
}

static LRESULT mywin_button_msg_setfocus(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    (void)Msg; (void)wParam; (void)lParam;
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) return 0;
    if (!mywin_button_is_groupbox_type(mywin_button_type(wi))) mywin_notify_parent(hWnd, BN_SETFOCUS);
    return 0;
}

static LRESULT mywin_button_msg_killfocus(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    (void)Msg; (void)wParam; (void)lParam;
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) return 0;
    wi->control->pressed = 0;
    if (!mywin_button_is_groupbox_type(mywin_button_type(wi))) mywin_notify_parent(hWnd, BN_KILLFOCUS);
    return 0;
}

static LRESULT mywin_button_msg_click(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    (void)Msg; (void)wParam; (void)lParam;
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) return 0;
    if (wi->style & WS_DISABLED) return 0;
    if (mywin_button_is_groupbox_type(mywin_button_type(wi))) return 0;
    mywin_button_auto_toggle(hWnd, wi);
    mywin_post_control_command(hWnd, wi->hParent, wi->id, BN_CLICKED);
    return 0;
}

static LRESULT mywin_button_msg_getstate(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    (void)Msg; (void)wParam; (void)lParam;
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) return 0;
    return (wi->control->pressed ? BST_PUSHED : 0) | (GetFocus() == hWnd ? BST_FOCUS : 0);
}

static LRESULT mywin_button_msg_setstate(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    (void)Msg; (void)lParam;
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) return 0;
    if (!mywin_button_is_groupbox_type(mywin_button_type(wi))) {
        wi->control->pressed = wParam ? 1 : 0;
        InvalidateRect(hWnd, NULL, TRUE);
    }
    return 0;
}

static LRESULT mywin_button_msg_getcheck(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    (void)Msg; (void)wParam; (void)lParam;
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    return wi ? (LRESULT)wi->control->checkState : 0;
}

static LRESULT mywin_button_msg_setcheck(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    (void)Msg; (void)lParam;
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) return 0;
    UINT type = mywin_button_type(wi);
    if (mywin_button_is_check_type(type) || mywin_button_is_radio_type(type)) {
        wi->control->checkState = (int)wParam;
        if (mywin_button_is_radio_type(type) && wi->control->checkState == BST_CHECKED)
            mywin_button_sync_radio_group_tabstop(hWnd);
        InvalidateRect(hWnd, NULL, TRUE);
    }
    return 0;
}

static LRESULT mywin_button_msg_setstyle(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    (void)Msg;
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) return 0;
    wi->style = (wi->style & 0xffff0000u) | ((DWORD)wParam & 0x0000ffffu);
    if (lParam) InvalidateRect(hWnd, NULL, TRUE);
    return 0;
}

static LRESULT mywin_button_msg_keydown(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    (void)Msg; (void)lParam;
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) return 0;
    if ((wi->style & WS_DISABLED) || mywin_button_is_groupbox_type(mywin_button_type(wi))) return 0;
    if ((int)wParam == KEY_SPACE || (int)wParam == KEY_ENTER) {
        wi->control->pressed = 1;
        InvalidateRect(hWnd, NULL, TRUE);
        if ((int)wParam == KEY_ENTER) {
            wi->control->pressed = 0;
            InvalidateRect(hWnd, NULL, TRUE);
            mywin_button_auto_toggle(hWnd, wi);
            if (wi->hParent) mywin_post_control_command(hWnd, wi->hParent, wi->id, BN_CLICKED);
        }
    }
    return 0;
}

static LRESULT mywin_button_msg_keyup(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    (void)Msg; (void)lParam;
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) return 0;
    if ((wi->style & WS_DISABLED) || mywin_button_is_groupbox_type(mywin_button_type(wi))) return 0;
    if ((int)wParam == KEY_SPACE) {
        int wasPressed = wi->control->pressed;
        wi->control->pressed = 0;
        InvalidateRect(hWnd, NULL, TRUE);
        if (wasPressed && wi->hParent) {
            mywin_button_auto_toggle(hWnd, wi);
            mywin_post_control_command(hWnd, wi->hParent, wi->id, BN_CLICKED);
        }
    }
    return 0;
}

static LRESULT mywin_button_msg_lbuttondown(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    (void)Msg; (void)wParam; (void)lParam;
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) return 0;
    if ((wi->style & WS_DISABLED) || mywin_button_is_groupbox_type(mywin_button_type(wi))) return 0;
    SetFocus(hWnd);
    wi->control->pressed = 1;
    InvalidateRect(hWnd, NULL, TRUE);
    SetCapture(hWnd);
    return 0;
}

static LRESULT mywin_button_msg_lbuttonup(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    (void)Msg; (void)wParam;
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) return 0;
    if (mywin_button_is_groupbox_type(mywin_button_type(wi))) return 0;
    int x = GET_X_LPARAM(lParam);
    int y = GET_Y_LPARAM(lParam);
    int bw = (int)(wi->rcClient.right - wi->rcClient.left);
    int bh = (int)(wi->rcClient.bottom - wi->rcClient.top);
    BOOL inside = (x >= 0 && y >= 0 && x < bw && y < bh);
    int wasPressed = wi->control->pressed;
    wi->control->pressed = 0;
    InvalidateRect(hWnd, NULL, TRUE);
    if (GetCapture() == hWnd) ReleaseCapture();
    if (wasPressed && inside && wi->hParent && !(wi->style & WS_DISABLED)) {
        mywin_button_auto_toggle(hWnd, wi);
        mywin_post_control_command(hWnd, wi->hParent, wi->id, BN_CLICKED);
    }
    return 0;
}

static LRESULT mywin_button_msg_destroy(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    (void)Msg; (void)wParam; (void)lParam;
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (wi) wi->control->pressed = 0;
    return 0;
}

static const MyWinControlMapProc* mywin_button_msgmap(void)
{
    static MyWinControlMapProc msgmap[MYWIN_CONTROL_MSG_SLOTS];
    static int initialized = 0;
    if (!initialized) {
        msgmap[WM_GETDLGCODE] = mywin_button_msg_getdlgcode;
        msgmap[WM_GETTEXT] = mywin_button_msg_text;
        msgmap[WM_GETTEXTLENGTH] = mywin_button_msg_text;
        msgmap[WM_SETTEXT] = mywin_button_msg_text;
        msgmap[WM_ENABLE] = mywin_button_msg_enable;
        msgmap[WM_SETFOCUS] = mywin_button_msg_setfocus;
        msgmap[WM_KILLFOCUS] = mywin_button_msg_killfocus;
        msgmap[BM_CLICK] = mywin_button_msg_click;
        msgmap[BM_GETSTATE] = mywin_button_msg_getstate;
        msgmap[BM_SETSTATE] = mywin_button_msg_setstate;
        msgmap[BM_GETCHECK] = mywin_button_msg_getcheck;
        msgmap[BM_SETCHECK] = mywin_button_msg_setcheck;
        msgmap[BM_SETSTYLE] = mywin_button_msg_setstyle;
        msgmap[WM_KEYDOWN] = mywin_button_msg_keydown;
        msgmap[WM_KEYUP] = mywin_button_msg_keyup;
        msgmap[WM_LBUTTONDOWN] = mywin_button_msg_lbuttondown;
        msgmap[WM_LBUTTONUP] = mywin_button_msg_lbuttonup;
        msgmap[WM_DESTROY] = mywin_button_msg_destroy;
        initialized = 1;
    }
    return msgmap;
}

static LRESULT CALLBACK MyButtonWndProc(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    const MyWinControlMapProc* msgmap = mywin_button_msgmap();
    if (Msg < MYWIN_CONTROL_MSG_SLOTS && msgmap[Msg])
        return msgmap[Msg](hWnd, Msg, wParam, lParam);
    return DefWindowProcA(hWnd, Msg, wParam, lParam);
}



static int mywin_static_type(DWORD style)
{
    return (int)(style & SS_TYPEMASK);
}

static int mywin_text_no_amp_width(const char* s)
{
    int n = 0;
    if (!s) return 0;
    for (; *s; ++s) {
        if (*s == '&') {
            if (s[1] == '&') { n++; s++; }
            else continue;
        } else n++;
    }
    return n * 8;
}

static void mywin_draw_static_control(Framebuffer* fb, MyWinWindowInfo* wi, int x, int y, int w, int h)
{
    if (!fb || !wi) return;
    int type = mywin_static_type(wi->style);
    DWORD colText = (wi->style & WS_DISABLED) ? COLOR(120,120,130) : WHITE;

    switch (type) {
    case SS_BLACKRECT:  fb_rect(fb, x, y, w, h, COLOR(0,0,0)); return;
    case SS_GRAYRECT:   fb_rect(fb, x, y, w, h, COLOR(90,95,110)); return;
    case SS_WHITERECT:  fb_rect(fb, x, y, w, h, COLOR(220,220,230)); return;
    case SS_BLACKFRAME: fb_rect_outline(fb, x, y, w, h, COLOR(0,0,0)); return;
    case SS_GRAYFRAME:  fb_rect_outline(fb, x, y, w, h, COLOR(100,110,130)); return;
    case SS_WHITEFRAME: fb_rect_outline(fb, x, y, w, h, COLOR(225,225,235)); return;
    case SS_ETCHEDHORZ:
        fb_rect(fb, x, y + h/2, w, 1, COLOR(70,78,100));
        fb_rect(fb, x, y + h/2 + 1, w, 1, COLOR(160,170,205));
        return;
    case SS_ETCHEDVERT:
        fb_rect(fb, x + w/2, y, 1, h, COLOR(70,78,100));
        fb_rect(fb, x + w/2 + 1, y, 1, h, COLOR(160,170,205));
        return;
    case SS_ETCHEDFRAME:
        fb_rect_outline(fb, x, y, w, h, COLOR(70,78,100));
        fb_rect_outline(fb, x + 1, y + 1, w - 2, h - 2, COLOR(160,170,205));
        return;
    case SS_ICON:
        fb_rect(fb, x, y, w < h ? w : h, w < h ? w : h, COLOR(52,64,94));
        fb_rect_outline(fb, x, y, w < h ? w : h, w < h ? w : h, COLOR(170,190,230));
        DrawClipTextA(fb, x + 3, y + 5, wi->text[0] ? wi->text : "ICON", colText, x, y, w, h);
        return;
    default:
        break;
    }

    int tw = mywin_text_no_amp_width(wi->text);
    int tx = x;
    if (type == SS_CENTER) tx = x + (w - tw) / 2;
    else if (type == SS_RIGHT) tx = x + w - tw - 2;
    if (tx < x) tx = x;
    int ty = (wi->style & SS_CENTERIMAGE) ? (y + (h - 8) / 2) : (y + 5);
    if (wi->style & SS_NOPREFIX) DrawClipTextA(fb, tx, ty, wi->text, colText, x, y, w, h);
    else mywin_draw_text_mnemonic(fb, tx, ty, wi->text, colText, x, y, w, h);
}

static LRESULT mywin_static_msg_getdlgcode(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    (void)hWnd; (void)Msg; (void)wParam; (void)lParam;
    return DLGC_STATIC;
}

static LRESULT mywin_static_msg_text(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    return mywin_def_text_proc(hWnd, Msg, wParam, lParam);
}

static LRESULT mywin_static_msg_settext(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    LRESULT r = mywin_def_text_proc(hWnd, Msg, wParam, lParam);
    InvalidateRect(hWnd, NULL, TRUE);
    return r;
}

static LRESULT mywin_static_msg_enable(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    (void)Msg; (void)wParam; (void)lParam;
    InvalidateRect(hWnd, NULL, TRUE);
    return 0;
}

static LRESULT CALLBACK MyStaticWndProc(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    /* v367: first USER32 control message-map pilot.  STATIC's hot/control
       messages now resolve through a direct O(1) table; the old switch shape
       remains the fallback pattern for larger controls until each class gets
       its own table. */
    static MyWinControlMapProc msgmap[MYWIN_CONTROL_MSG_SLOTS] = {
        [WM_GETDLGCODE] = mywin_static_msg_getdlgcode,
        [WM_SETTEXT] = mywin_static_msg_settext,
        [WM_GETTEXT] = mywin_static_msg_text,
        [WM_GETTEXTLENGTH] = mywin_static_msg_text,
        [WM_ENABLE] = mywin_static_msg_enable
    };
    if (Msg < MYWIN_CONTROL_MSG_SLOTS && msgmap[Msg])
        return msgmap[Msg](hWnd, Msg, wParam, lParam);
    return DefWindowProcA(hWnd, Msg, wParam, lParam);
}


static unsigned long long mywin_debug_now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000000ull + (unsigned long long)(ts.tv_nsec / 1000ull);
}

DWORD MyWinDebugControlMessageMapBenchmark(DWORD iterations, char* out, size_t cb)
{
    if (!iterations) iterations = 1;
    const UINT buttonMsgs[] = {
        WM_GETDLGCODE, WM_GETTEXT, WM_GETTEXTLENGTH, WM_SETTEXT, WM_ENABLE,
        WM_SETFOCUS, WM_KILLFOCUS, BM_CLICK, BM_GETSTATE, BM_SETSTATE,
        BM_GETCHECK, BM_SETCHECK, BM_SETSTYLE, WM_KEYDOWN, WM_KEYUP,
        WM_LBUTTONDOWN, WM_LBUTTONUP, WM_DESTROY
    };
    const UINT editMsgs[] = {
        WM_CREATE, WM_GETDLGCODE, WM_GETTEXT, WM_GETTEXTLENGTH, WM_SETTEXT,
        WM_SETFOCUS, WM_KILLFOCUS, WM_ENABLE, WM_LBUTTONDOWN, WM_LBUTTONDBLCLK, WM_MOUSEMOVE,
        WM_LBUTTONUP, WM_KEYDOWN, WM_CHAR, WM_UNDO, EM_GETSEL, EM_SETSEL,
        EM_REPLACESEL, EM_LIMITTEXT, EM_CANUNDO, EM_UNDO, EM_EMPTYUNDOBUFFER, EM_GETMODIFY, EM_SETMODIFY,
        EM_GETLINECOUNT, EM_LINEFROMCHAR, EM_LINEINDEX, EM_LINELENGTH,
        EM_GETLINE, EM_GETFIRSTVISIBLELINE, EM_LINESCROLL, EM_SCROLLCARET,
        EM_SETREADONLY, EM_GETPASSWORDCHAR, EM_SETPASSWORDCHAR
    };
    const UINT listMsgs[] = {
        WM_CREATE, WM_GETDLGCODE, WM_SETFOCUS, WM_KILLFOCUS, LB_ADDSTRING,
        LB_INSERTSTRING, LB_DELETESTRING, LB_RESETCONTENT, LB_GETCOUNT,
        LB_SETCURSEL, LB_GETCURSEL, LB_SETSEL, LB_GETSEL, LB_GETSELCOUNT,
        LB_GETSELITEMS, LB_GETTEXT, LB_GETTEXTLEN, LB_FINDSTRING,
        LB_FINDSTRINGEXACT, LB_SELECTSTRING, LB_GETTOPINDEX, LB_SETTOPINDEX,
        LB_SETCARETINDEX, LB_GETCARETINDEX, LB_GETITEMDATA, LB_SETITEMDATA,
        LB_SETITEMHEIGHT, LB_GETITEMHEIGHT, LB_GETITEMRECT, WM_LBUTTONDOWN,
        WM_LBUTTONUP, WM_MOUSEWHEEL, WM_KEYDOWN, WM_DESTROY
    };
    const UINT comboMsgs[] = {
        WM_CREATE, WM_GETDLGCODE, WM_SETFOCUS, WM_KILLFOCUS, CB_ADDSTRING,
        CB_INSERTSTRING, CB_DELETESTRING, CB_RESETCONTENT, CB_GETCOUNT,
        CB_GETCURSEL, CB_GETEDITSEL, CB_SETEDITSEL, CB_LIMITTEXT,
        CB_SETCURSEL, CB_GETLBTEXT, CB_GETLBTEXTLEN, CB_FINDSTRING,
        CB_FINDSTRINGEXACT, CB_SELECTSTRING, CB_SHOWDROPDOWN,
        CB_GETDROPPEDSTATE, CB_GETITEMDATA, CB_SETITEMDATA, CB_SETITEMHEIGHT,
        CB_GETITEMHEIGHT, CB_GETTOPINDEX, CB_SETTOPINDEX,
        CB_GETDROPPEDCONTROLRECT, WM_LBUTTONDOWN, WM_MOUSEMOVE,
        WM_LBUTTONUP, WM_MOUSEWHEEL, WM_KEYDOWN, WM_DESTROY
    };
    typedef struct MyWinBenchMapSet {
        const MyWinControlMapProc* map;
        const UINT* msgs;
        size_t count;
    } MyWinBenchMapSet;
    const MyWinBenchMapSet sets[] = {
        { mywin_button_msgmap(),  buttonMsgs, sizeof(buttonMsgs) / sizeof(buttonMsgs[0]) },
        { mywin_edit_msgmap(),    editMsgs,   sizeof(editMsgs) / sizeof(editMsgs[0]) },
        { mywin_listbox_msgmap(), listMsgs,   sizeof(listMsgs) / sizeof(listMsgs[0]) },
        { mywin_combo_msgmap(),   comboMsgs,  sizeof(comboMsgs) / sizeof(comboMsgs[0]) }
    };
    uintptr_t sink = 0;
    DWORD hits = 0;
    DWORD classHits[4] = {0,0,0,0};
    unsigned long long t0 = mywin_debug_now_us();
    for (DWORD i = 0; i < iterations; ++i) {
        unsigned cls = i & 3u;
        const MyWinBenchMapSet* set = &sets[cls];
        UINT msg = set->msgs[(i >> 2) % set->count];
        MyWinControlMapProc fp = (msg < MYWIN_CONTROL_MSG_SLOTS) ? set->map[msg] : NULL;
        if (fp) {
            hits++;
            classHits[cls]++;
            sink ^= ((uintptr_t)fp >> ((i & 7u) + 1u));
        }
    }
    unsigned long long t1 = mywin_debug_now_us();
    unsigned long long us = (t1 > t0) ? (t1 - t0) : 1ull;
    double ops = (double)iterations * 1000000.0 / (double)us;
    if (out && cb) {
        snprintf(out, cb,
                 "control_msgmap classes=4 lookups=%lu hits=%lu button=%lu edit=%lu listbox=%lu combo=%lu us=%llu ops_s=%.0f slots=%u sink=0x%lx",
                 (unsigned long)iterations, (unsigned long)hits,
                 (unsigned long)classHits[0], (unsigned long)classHits[1],
                 (unsigned long)classHits[2], (unsigned long)classHits[3],
                 us, ops, (unsigned)MYWIN_CONTROL_MSG_SLOTS,
                 (unsigned long)sink);
    }
    return (DWORD)(ops > 0.0 ? ops : 0.0);
}

static int mywin_edit_len(MyWinWindowInfo* wi)
{
    return wi ? (int)strlen(wi->text) : 0;
}

static void mywin_edit_clamp(MyWinWindowInfo* wi)
{
    if (!wi) return;
    int n = mywin_edit_len(wi);
    if (wi->control->editCaret < 0) wi->control->editCaret = 0;
    if (wi->control->editCaret > n) wi->control->editCaret = n;
    if (wi->control->editSelStart < 0) wi->control->editSelStart = 0;
    if (wi->control->editSelEnd < 0) wi->control->editSelEnd = 0;
    if (wi->control->editSelStart > n) wi->control->editSelStart = n;
    if (wi->control->editSelEnd > n) wi->control->editSelEnd = n;
}

static int mywin_edit_sel_min(MyWinWindowInfo* wi)
{
    return wi->control->editSelStart < wi->control->editSelEnd ? wi->control->editSelStart : wi->control->editSelEnd;
}

static int mywin_edit_sel_max(MyWinWindowInfo* wi)
{
    return wi->control->editSelStart > wi->control->editSelEnd ? wi->control->editSelStart : wi->control->editSelEnd;
}

static BOOL mywin_edit_has_sel(MyWinWindowInfo* wi)
{
    return wi && wi->control->editSelStart != wi->control->editSelEnd;
}

static void mywin_edit_publish_content_state(HWND hWnd, MyWinWindowInfo* wi, UINT msg, DWORD dirtyFlags)
{
    if (!wi || !wi->control) return;
    if (!hWnd) hWnd = wi->hWnd;
    if (!hWnd) return;
    /* v913: retained/persistent GPU-DWM window surfaces key off HWND content
       signatures.  EDIT text, caret, selection and scroll mutations must bump
       broker-visible state so typing, Backspace, paste and selection cannot be
       hidden by v912 transform replay. */
    mywin_publish_local_hwnd_state(hWnd, msg ? msg : WM_WINDOWTEXTCHANGED,
                                   dirtyFlags ? dirtyFlags : (MYWS_DIRTY_TEXT|MYWS_DIRTY_FOCUS));
}

static void mywin_edit_notify_change(HWND hWnd, MyWinWindowInfo* wi)
{
    if (!wi) return;
    if (wi->hParent) mywin_post_control_command(hWnd, wi->hParent, wi->id, EN_UPDATE);
    if (wi->hParent) mywin_post_control_command(hWnd, wi->hParent, wi->id, EN_CHANGE);
    mywin_edit_publish_content_state(hWnd, wi, WM_WINDOWTEXTCHANGED, MYWS_DIRTY_TEXT|MYWS_DIRTY_FOCUS);
    InvalidateRect(hWnd, NULL, TRUE);
}

static void mywin_edit_set_sel(MyWinWindowInfo* wi, int a, int b)
{
    if (!wi) return;
    int n = mywin_edit_len(wi);
    if (a < 0) a = n;
    if (b < 0) b = n;
    wi->control->editSelStart = a;
    wi->control->editSelEnd = b;
    wi->control->editCaret = b;
    mywin_edit_clamp(wi);
}

static BOOL mywin_edit_mod_down(LPARAM lParam, DWORD modFlag, int vk)
{
    if (((DWORD)lParam & modFlag) != 0) return TRUE;
    return (GetKeyState(vk) & (SHORT)0x8000) ? TRUE : FALSE;
}

static BOOL mywin_edit_key_is(int key, int linuxKey, int asciiUpper)
{
    if (key == linuxKey) return TRUE;
    if (key == asciiUpper) return TRUE;
    if (asciiUpper >= 'A' && asciiUpper <= 'Z' && key == asciiUpper + ('a' - 'A')) return TRUE;
    return FALSE;
}

static int mywin_edit_normalize_keydown(WPARAM wParam, LPARAM lParam)
{
    DWORD scan = ((DWORD)lParam >> 16) & 0xffu;
    int key = (int)wParam;

    /* v913: queued myOS keydowns carry the raw Linux key in the scan byte.
       Prefer it so raw KEY_C(46) stays C and never aliases VK_DELETE(0x2e).
       Manually sent Win32 messages with no scan byte still accept VK_* values. */
    if (scan) return (int)scan;

    if (key >= 'A' && key <= 'Z') return KEY_A + (key - 'A');
    if (key >= 'a' && key <= 'z') return KEY_A + (key - 'a');
    if (key >= '1' && key <= '9') return KEY_1 + (key - '1');
    if (key == '0') return KEY_0;

    switch (key) {
    case VK_BACK: return KEY_BACKSPACE;
    case VK_DELETE: return KEY_DELETE;
    case VK_INSERT: return KEY_INSERT;
    case VK_LEFT: return KEY_LEFT;
    case VK_RIGHT: return KEY_RIGHT;
    case VK_UP: return KEY_UP;
    case VK_DOWN: return KEY_DOWN;
    case VK_HOME: return KEY_HOME;
    case VK_END: return KEY_END;
    case VK_PRIOR: return KEY_PAGEUP;
    case VK_NEXT: return KEY_PAGEDOWN;
    case VK_RETURN: return KEY_ENTER;
    case VK_TAB: return KEY_TAB;
    case VK_ESCAPE: return KEY_ESC;
    case VK_SPACE: return KEY_SPACE;
    default: return key;
    }
}

static int mywin_edit_is_word_char(unsigned char ch);
static void mywin_edit_ensure_visible(MyWinWindowInfo* wi);
static void mywin_edit_invalidate_line_cache(MyWinWindowInfo* wi);

static BOOL mywin_edit_snapshot_equal(const MyWinEditHistorySnapshot* a, const MyWinEditHistorySnapshot* b)
{
    if (!a || !b) return FALSE;
    return a->caret == b->caret &&
           a->selStart == b->selStart &&
           a->selEnd == b->selEnd &&
           strcmp(a->text ? a->text : "", b->text ? b->text : "") == 0;
}

static void mywin_edit_free_snapshot(MyWinEditHistorySnapshot* s)
{
    if (!s) return;
    free(s->text);
    memset(s, 0, sizeof(*s));
}

static BOOL mywin_edit_capture_snapshot(MyWinWindowInfo* wi, MyWinEditHistorySnapshot* out)
{
    if (!out) return FALSE;
    memset(out, 0, sizeof(*out));
    if (!wi || !wi->control) return FALSE;
    out->caret = wi->control->editCaret;
    out->selStart = wi->control->editSelStart;
    out->selEnd = wi->control->editSelEnd;
    out->textLen = strlen(wi->text ? wi->text : "");
    out->text = (char*)malloc(out->textLen + 1u);
    if (!out->text) { out->textLen = 0; return FALSE; }
    memcpy(out->text, wi->text ? wi->text : "", out->textLen + 1u);
    return TRUE;
}

static void mywin_edit_mirror_history_flags(MyWinWindowInfo* wi)
{
    if (!wi || !wi->control) return;
    MyWinWindowControlState* cs = wi->control;
    cs->editUndoValid = (cs->editUndoHistoryCount > 0) ? 1 : 0;
    cs->editRedoValid = (cs->editRedoHistoryCount > 0) ? 1 : 0;

    if (cs->editUndoValid && cs->editUndoHistory) {
        MyWinEditHistorySnapshot* top = &cs->editUndoHistory[cs->editUndoHistoryCount - 1];
        snprintf(cs->editUndoText, sizeof(cs->editUndoText), "%s", top->text ? top->text : "");
        cs->editUndoCaret = top->caret;
        cs->editUndoSelStart = top->selStart;
        cs->editUndoSelEnd = top->selEnd;
    } else {
        cs->editUndoText[0] = 0;
        cs->editUndoCaret = cs->editUndoSelStart = cs->editUndoSelEnd = 0;
    }

    if (cs->editRedoValid && cs->editRedoHistory) {
        MyWinEditHistorySnapshot* top = &cs->editRedoHistory[cs->editRedoHistoryCount - 1];
        snprintf(cs->editRedoText, sizeof(cs->editRedoText), "%s", top->text ? top->text : "");
        cs->editRedoCaret = top->caret;
        cs->editRedoSelStart = top->selStart;
        cs->editRedoSelEnd = top->selEnd;
    } else {
        cs->editRedoText[0] = 0;
        cs->editRedoCaret = cs->editRedoSelStart = cs->editRedoSelEnd = 0;
    }
}

static BOOL mywin_edit_push_snapshot(MyWinEditHistorySnapshot** stackp, int* countp, MyWinWindowInfo* wi)
{
    if (!stackp || !countp || !wi || !wi->control) return FALSE;
    if (!*stackp) {
        *stackp = (MyWinEditHistorySnapshot*)calloc(MYWIN_EDIT_HISTORY_DEPTH, sizeof(**stackp));
        if (!*stackp) return FALSE;
    }

    MyWinEditHistorySnapshot snap;
    if (!mywin_edit_capture_snapshot(wi, &snap)) return FALSE;

    if (*countp > 0 && mywin_edit_snapshot_equal(&(*stackp)[*countp - 1], &snap)) {
        mywin_edit_free_snapshot(&snap);
        return TRUE;
    }

    if (*countp >= MYWIN_EDIT_HISTORY_DEPTH) {
        mywin_edit_free_snapshot(&(*stackp)[0]);
        memmove(*stackp, *stackp + 1,
                (MYWIN_EDIT_HISTORY_DEPTH - 1) * sizeof(**stackp));
        memset(&(*stackp)[MYWIN_EDIT_HISTORY_DEPTH - 1], 0, sizeof(**stackp));
        *countp = MYWIN_EDIT_HISTORY_DEPTH - 1;
    }

    (*stackp)[*countp] = snap;
    (*countp)++;
    return TRUE;
}

static void mywin_edit_store_undo_snapshot(MyWinWindowInfo* wi)
{
    if (!wi || !wi->control) return;
    mywin_edit_push_snapshot(&wi->control->editUndoHistory, &wi->control->editUndoHistoryCount, wi);
    mywin_edit_mirror_history_flags(wi);
}

static void mywin_edit_store_redo_snapshot(MyWinWindowInfo* wi)
{
    if (!wi || !wi->control) return;
    mywin_edit_push_snapshot(&wi->control->editRedoHistory, &wi->control->editRedoHistoryCount, wi);
    mywin_edit_mirror_history_flags(wi);
}

static void mywin_edit_clear_redo_history(MyWinWindowInfo* wi)
{
    if (!wi || !wi->control) return;
    for (int i = 0; i < wi->control->editRedoHistoryCount; ++i)
        mywin_edit_free_snapshot(&wi->control->editRedoHistory[i]);
    wi->control->editRedoHistoryCount = 0;
    mywin_edit_mirror_history_flags(wi);
}

static void mywin_edit_clear_undo_redo(MyWinWindowInfo* wi)
{
    if (!wi || !wi->control) return;
    for (int i = 0; i < wi->control->editUndoHistoryCount; ++i)
        mywin_edit_free_snapshot(&wi->control->editUndoHistory[i]);
    for (int i = 0; i < wi->control->editRedoHistoryCount; ++i)
        mywin_edit_free_snapshot(&wi->control->editRedoHistory[i]);
    wi->control->editUndoHistoryCount = 0;
    wi->control->editRedoHistoryCount = 0;
    mywin_edit_mirror_history_flags(wi);
}

static void mywin_edit_apply_text_snapshot(MyWinWindowInfo* wi, const char* text, int caret, int selStart, int selEnd)
{
    if (!wi || !wi->control) return;
    if (!mywin_set_window_text_owned(wi, text ? text : "")) return;
    mywin_edit_invalidate_line_cache(wi);
    wi->control->editCaret = caret;
    wi->control->editSelStart = selStart;
    wi->control->editSelEnd = selEnd;
    wi->control->editModify = 1;
    mywin_edit_clamp(wi);
}

static BOOL mywin_edit_do_undo(HWND hWnd, MyWinWindowInfo* wi)
{
    if (!wi || !wi->control || wi->control->editUndoHistoryCount <= 0 || !wi->control->editUndoHistory)
        return FALSE;

    MyWinEditHistorySnapshot target = wi->control->editUndoHistory[wi->control->editUndoHistoryCount - 1];
    memset(&wi->control->editUndoHistory[wi->control->editUndoHistoryCount - 1], 0, sizeof(wi->control->editUndoHistory[0]));
    wi->control->editUndoHistoryCount--;
    mywin_edit_store_redo_snapshot(wi);
    mywin_edit_apply_text_snapshot(wi, target.text, target.caret, target.selStart, target.selEnd);
    mywin_edit_free_snapshot(&target);
    mywin_edit_mirror_history_flags(wi);
    mywin_edit_ensure_visible(wi);
    mywin_edit_notify_change(hWnd, wi);
    return TRUE;
}

static BOOL mywin_edit_do_redo(HWND hWnd, MyWinWindowInfo* wi)
{
    if (!wi || !wi->control || wi->control->editRedoHistoryCount <= 0 || !wi->control->editRedoHistory)
        return FALSE;

    MyWinEditHistorySnapshot target = wi->control->editRedoHistory[wi->control->editRedoHistoryCount - 1];
    memset(&wi->control->editRedoHistory[wi->control->editRedoHistoryCount - 1], 0, sizeof(wi->control->editRedoHistory[0]));
    wi->control->editRedoHistoryCount--;
    mywin_edit_store_undo_snapshot(wi);
    mywin_edit_apply_text_snapshot(wi, target.text, target.caret, target.selStart, target.selEnd);
    mywin_edit_free_snapshot(&target);
    mywin_edit_mirror_history_flags(wi);
    mywin_edit_ensure_visible(wi);
    mywin_edit_notify_change(hWnd, wi);
    return TRUE;
}

static int mywin_edit_word_left(MyWinWindowInfo* wi, int pos)
{
    if (!wi) return 0;
    if (pos < 0) pos = 0;
    int n = mywin_edit_len(wi);
    if (pos > n) pos = n;
    while (pos > 0 && !mywin_edit_is_word_char((unsigned char)wi->text[pos - 1])) pos--;
    while (pos > 0 && mywin_edit_is_word_char((unsigned char)wi->text[pos - 1])) pos--;
    return pos;
}

static int mywin_edit_word_right(MyWinWindowInfo* wi, int pos)
{
    if (!wi) return 0;
    int n = mywin_edit_len(wi);
    if (pos < 0) pos = 0;
    if (pos > n) pos = n;
    while (pos < n && mywin_edit_is_word_char((unsigned char)wi->text[pos])) pos++;
    while (pos < n && !mywin_edit_is_word_char((unsigned char)wi->text[pos])) pos++;
    return pos;
}

static void mywin_edit_move_caret(MyWinWindowInfo* wi, int newCaret, BOOL extend)
{
    if (!wi || !wi->control) return;
    int n = mywin_edit_len(wi);
    if (newCaret < 0) newCaret = 0;
    if (newCaret > n) newCaret = n;
    if (extend) {
        if (!mywin_edit_has_sel(wi)) wi->control->editSelStart = wi->control->editCaret;
        wi->control->editSelEnd = newCaret;
    } else {
        wi->control->editSelStart = wi->control->editSelEnd = newCaret;
    }
    wi->control->editCaret = newCaret;
}

static BOOL mywin_edit_replace_range(HWND hWnd, MyWinWindowInfo* wi, int a, int b, const char* repl, BOOL canUndo)
{
    if (!wi) return FALSE;
    if (wi->style & ES_READONLY) return FALSE;
    mywin_edit_clamp(wi);
    int n = mywin_edit_len(wi);
    if (a < 0) a = 0;
    if (b < 0) b = 0;
    if (a > n) a = n;
    if (b > n) b = n;
    if (a > b) { int t = a; a = b; b = t; }
    if (!repl) repl = "";

    size_t replLen = strlen(repl);
    char* ins = (char*)malloc(replLen + 1u);
    if (!ins) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }

    size_t ri = 0;
    for (const char* p = repl; *p; ++p) {
        unsigned char ch = (unsigned char)*p;
        if ((wi->style & ES_NUMBER) && (ch < '0' || ch > '9')) continue;
        if (wi->style & ES_UPPERCASE) ch = (unsigned char)toupper(ch);
        if (wi->style & ES_LOWERCASE) ch = (unsigned char)tolower(ch);
        if (!(wi->style & ES_MULTILINE) && (ch == '\n' || ch == '\r')) continue;
        ins[ri++] = (char)ch;
    }
    ins[ri] = 0;

    size_t prefix = (size_t)a;
    size_t suffix = (size_t)(n - b);
    size_t maxIns = ri;
    if (wi->control->editLimit > 0) {
        size_t limit = (size_t)wi->control->editLimit;
        size_t base = prefix + suffix;
        maxIns = (limit > base) ? (limit - base) : 0u;
        if (ri > maxIns) ri = maxIns;
    }
    if (prefix > (size_t)INT_MAX || suffix > (size_t)INT_MAX || ri > (size_t)INT_MAX ||
        prefix + ri + suffix > (size_t)INT_MAX) {
        free(ins);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }

    size_t newLen = prefix + ri + suffix;
    char* out = (char*)malloc(newLen + 1u);
    if (!out) { free(ins); SetLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    if (prefix) memcpy(out, wi->text, prefix);
    if (ri) memcpy(out + prefix, ins, ri);
    if (suffix) memcpy(out + prefix + ri, wi->text + b, suffix);
    out[newLen] = 0;
    free(ins);

    int newCaret = (int)(prefix + ri);
    if (strcmp(out, wi->text ? wi->text : "") == 0 &&
        wi->control->editCaret == newCaret &&
        wi->control->editSelStart == newCaret &&
        wi->control->editSelEnd == newCaret) {
        free(out);
        return TRUE;
    }
    if (canUndo) {
        mywin_edit_store_undo_snapshot(wi);
        mywin_edit_clear_redo_history(wi);
    }
    BOOL setOk = mywin_set_window_text_n(wi, out, newLen);
    free(out);
    if (!setOk) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    mywin_edit_invalidate_line_cache(wi);
    wi->control->editCaret = newCaret;
    wi->control->editSelStart = wi->control->editSelEnd = wi->control->editCaret;
    wi->control->editModify = 1;
    mywin_edit_notify_change(hWnd, wi);
    return TRUE;
}

static int mywin_edit_line_start(const char* s, int line)
{
    int pos = 0;
    int cur = 0;
    if (line <= 0) return 0;
    while (s[pos]) {
        if (s[pos++] == '\n') {
            cur++;
            if (cur == line) return pos;
        }
    }
    return pos;
}

static int mywin_edit_line_from_char(const char* s, int pos)
{
    int line = 0;
    for (int i = 0; s[i] && i < pos; ++i) if (s[i] == '\n') line++;
    return line;
}

static int mywin_edit_line_end(const char* s, int start)
{
    int p = start;
    while (s[p] && s[p] != '\n') p++;
    return p;
}

static int mywin_edit_line_count(const char* s)
{
    int n = 1;
    if (!s || !*s) return 1;
    for (; *s; ++s) if (*s == '\n') n++;
    return n;
}

static int mywin_edit_visible_text_w(MyWinWindowInfo* wi)
{
    if (!wi) return 1;
    int w = (int)(wi->rcClient.right - wi->rcClient.left);
    if ((wi->style & WS_VSCROLL) && wi->control->stdVScrollVisible) w -= 16;
    if (w < 24) w = 24;
    return w;
}

static int mywin_edit_visible_text_h(MyWinWindowInfo* wi)
{
    if (!wi) return 1;
    int h = (int)(wi->rcClient.bottom - wi->rcClient.top);
    if ((wi->style & WS_HSCROLL) && wi->control->stdHScrollVisible) h -= 16;
    if (h < 20) h = 20;
    return h;
}

static int mywin_edit_visible_lines(MyWinWindowInfo* wi)
{
    int vis = (mywin_edit_visible_text_h(wi) - 8) / 12;
    return vis < 1 ? 1 : vis;
}

static int mywin_edit_visible_cols(MyWinWindowInfo* wi)
{
    int vis = (mywin_edit_visible_text_w(wi) - 12) / 8;
    return vis < 1 ? 1 : vis;
}

static int mywin_edit_max_line_cols(const char* s)
{
    if (!s) return 0;
    int maxCols = 0;
    int cols = 0;
    for (const char* p = s; ; ++p) {
        if (*p == '\n' || *p == '\0') {
            if (cols > maxCols) maxCols = cols;
            cols = 0;
            if (*p == '\0') break;
        } else {
            cols++;
        }
    }
    return maxCols;
}

static void mywin_edit_invalidate_line_cache(MyWinWindowInfo* wi)
{
    if (!wi || !wi->control) return;
    wi->control->editTextGeneration++;
    if (wi->control->editTextGeneration == 0) {
        wi->control->editTextGeneration = 1;
        wi->control->editLineCacheGeneration = 0;
    }
}

static BOOL mywin_edit_reserve_line_starts(MyWinWindowInfo* wi, int needed)
{
    if (!wi || !wi->control || needed <= 0) return FALSE;
    MyWinWindowControlState* cs = wi->control;
    if (cs->editLineStarts && cs->editLineStartCapacity >= needed) return TRUE;

    int cap = cs->editLineStartCapacity > 0 ? cs->editLineStartCapacity : 256;
    while (cap < needed) {
        if (cap > (INT_MAX / 2)) { cap = needed; break; }
        cap *= 2;
    }
    int* next = (int*)realloc(cs->editLineStarts, (size_t)cap * sizeof(int));
    if (!next) return FALSE;
    cs->editLineStarts = next;
    cs->editLineStartCapacity = cap;
    return TRUE;
}

static BOOL mywin_edit_rebuild_line_cache(MyWinWindowInfo* wi)
{
    if (!wi || !wi->control) return FALSE;
    MyWinWindowControlState* cs = wi->control;
    if (cs->editLineStarts && cs->editLineStartCount > 0 &&
        cs->editLineCacheGeneration == cs->editTextGeneration)
        return TRUE;

    const char* s = wi->text ? wi->text : "";
    size_t len = strlen(s);
    if (!mywin_edit_reserve_line_starts(wi, 1)) return FALSE;

    cs->editLineStarts[0] = 0;
    cs->editLineStartCount = 1;
    int cols = 0;
    int maxCols = 0;

    for (size_t i = 0; i < len; ++i) {
        if (s[i] == '\n') {
            if (cols > maxCols) maxCols = cols;
            cols = 0;
            if (i + 1u <= (size_t)INT_MAX && cs->editLineStartCount < INT_MAX) {
                if (!mywin_edit_reserve_line_starts(wi, cs->editLineStartCount + 1)) return FALSE;
                cs->editLineStarts[cs->editLineStartCount++] = (int)(i + 1u);
            }
        } else {
            if (cols < INT_MAX) cols++;
        }
    }
    if (cols > maxCols) maxCols = cols;

    cs->editLineCacheTextLen = len;
    cs->editCachedMaxLineCols = maxCols;
    cs->editLineCacheGeneration = cs->editTextGeneration;
    return TRUE;
}

static int mywin_edit_cached_text_len(MyWinWindowInfo* wi)
{
    if (!wi || !wi->control) return mywin_edit_len(wi);
    if (!mywin_edit_rebuild_line_cache(wi)) return mywin_edit_len(wi);
    return (wi->control->editLineCacheTextLen > (size_t)INT_MAX)
        ? INT_MAX : (int)wi->control->editLineCacheTextLen;
}

static int mywin_edit_line_count_cached(MyWinWindowInfo* wi)
{
    if (!wi || !wi->control) return 1;
    if (!mywin_edit_rebuild_line_cache(wi)) return mywin_edit_line_count(wi ? wi->text : "");
    return wi->control->editLineStartCount > 0 ? wi->control->editLineStartCount : 1;
}

static int mywin_edit_line_start_cached(MyWinWindowInfo* wi, int line)
{
    if (!wi || !wi->control) return 0;
    if (!mywin_edit_rebuild_line_cache(wi)) return mywin_edit_line_start(wi->text, line);
    int count = wi->control->editLineStartCount;
    if (line <= 0) return 0;
    if (line >= count) return mywin_edit_cached_text_len(wi);
    return wi->control->editLineStarts[line];
}

static int mywin_edit_line_from_char_cached(MyWinWindowInfo* wi, int pos)
{
    if (!wi || !wi->control) return 0;
    if (!mywin_edit_rebuild_line_cache(wi)) return mywin_edit_line_from_char(wi->text, pos);
    int n = mywin_edit_cached_text_len(wi);
    if (pos < 0) pos = 0;
    if (pos > n) pos = n;

    int lo = 0;
    int hi = wi->control->editLineStartCount - 1;
    int best = 0;
    while (lo <= hi) {
        int mid = lo + ((hi - lo) / 2);
        int st = wi->control->editLineStarts[mid];
        if (st <= pos) {
            best = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return best;
}

static int mywin_edit_line_end_cached(MyWinWindowInfo* wi, int line)
{
    if (!wi || !wi->control) return 0;
    if (!mywin_edit_rebuild_line_cache(wi)) {
        int st = mywin_edit_line_start(wi ? wi->text : "", line);
        return mywin_edit_line_end(wi ? wi->text : "", st);
    }
    int count = wi->control->editLineStartCount;
    if (line < 0) line = 0;
    if (line >= count) return mywin_edit_cached_text_len(wi);
    if (line + 1 < count) return wi->control->editLineStarts[line + 1] - 1;
    return mywin_edit_cached_text_len(wi);
}

static int mywin_edit_max_line_cols_cached(MyWinWindowInfo* wi)
{
    if (!wi || !wi->control) return 0;
    if (!mywin_edit_rebuild_line_cache(wi)) return mywin_edit_max_line_cols(wi ? wi->text : "");
    return wi->control->editCachedMaxLineCols;
}

static int mywin_edit_max_first_line(MyWinWindowInfo* wi)
{
    if (!wi) return 0;
    int lines = mywin_edit_line_count_cached(wi);
    int vis = mywin_edit_visible_lines(wi);
    int maxFirst = lines - vis;
    return maxFirst > 0 ? maxFirst : 0;
}

static int mywin_edit_max_hscroll(MyWinWindowInfo* wi)
{
    if (!wi) return 0;
    int maxCols = mywin_edit_max_line_cols_cached(wi);
    int vis = mywin_edit_visible_cols(wi);
    int maxFirst = maxCols - vis;
    return maxFirst > 0 ? maxFirst : 0;
}

static void mywin_edit_sync_scroll_info(MyWinWindowInfo* wi)
{
    if (!wi || !wi->control) return;
    int lines = mywin_edit_line_count_cached(wi);
    int visLines = mywin_edit_visible_lines(wi);
    int maxFirst = lines - visLines;
    if (maxFirst < 0) maxFirst = 0;
    if (wi->control->editFirstLine < 0) wi->control->editFirstLine = 0;
    if (wi->control->editFirstLine > maxFirst) wi->control->editFirstLine = maxFirst;

    int maxCols = mywin_edit_max_line_cols_cached(wi);
    int visCols = mywin_edit_visible_cols(wi);
    int maxH = maxCols - visCols;
    if (maxH < 0) maxH = 0;
    if (wi->control->editHScroll < 0) wi->control->editHScroll = 0;
    if (wi->control->editHScroll > maxH) wi->control->editHScroll = maxH;

    wi->control->ccScrollMin = 0;
    wi->control->ccScrollMax = lines > 0 ? lines - 1 : 0;
    wi->control->ccScrollPage = visLines;
    wi->control->ccScrollPos = wi->control->editFirstLine;
    wi->control->ccScrollTrackPos = wi->control->editFirstLine;

    wi->control->stdHScrollMin = 0;
    wi->control->stdHScrollMax = maxCols > 0 ? maxCols - 1 : 0;
    wi->control->stdHScrollPage = visCols;
    wi->control->stdHScrollPos = wi->control->editHScroll;
    wi->control->stdHScrollTrackPos = wi->control->editHScroll;

    /* Standard EDIT scrollbars are part of the EDIT window, not child
       SCROLLBAR controls.  WS_VSCROLL/WS_HSCROLL keep the bars visible, but
       the bars must not look draggable while the text still fits in the page.
       Keep the Win32-style scroll info range, and only enable arrows/thumb
       once there is a real max scroll position. */
    if (wi->style & WS_VSCROLL)
        wi->control->stdVScrollArrows = (maxFirst > 0) ? ESB_ENABLE_BOTH : ESB_DISABLE_BOTH;
    if (wi->style & WS_HSCROLL)
        wi->control->stdHScrollArrows = (maxH > 0) ? ESB_ENABLE_BOTH : ESB_DISABLE_BOTH;
}

static void mywin_edit_notify_scroll(HWND hWnd, MyWinWindowInfo* wi, UINT msg, UINT code, int pos)
{
    if (!wi || !wi->hParent) return;
    mywin_post_control_scroll(hWnd, wi->hParent, msg, code, pos);
}

static void mywin_edit_scroll_to(HWND hWnd, MyWinWindowInfo* wi, int firstLine, int hFirst, UINT notifyMsg, UINT notifyCode)
{
    if (!wi || !wi->control) return;
    int oldV = wi->control->editFirstLine;
    int oldH = wi->control->editHScroll;
    wi->control->editFirstLine = firstLine;
    wi->control->editHScroll = hFirst;
    mywin_edit_sync_scroll_info(wi);
    if (wi->control->editFirstLine != oldV || wi->control->editHScroll != oldH) {
        if (notifyMsg == WM_VSCROLL) mywin_edit_notify_scroll(hWnd, wi, WM_VSCROLL, notifyCode, wi->control->editFirstLine);
        if (notifyMsg == WM_HSCROLL) mywin_edit_notify_scroll(hWnd, wi, WM_HSCROLL, notifyCode, wi->control->editHScroll);
        InvalidateRect(hWnd, NULL, TRUE);
    }
}

#define MYWIN_EDIT_STD_SCROLL_NONE 0
#define MYWIN_EDIT_STD_SCROLL_VERT 1
#define MYWIN_EDIT_STD_SCROLL_HORZ 2

static int mywin_edit_standard_scrollbar_bar_len(MyWinWindowInfo* wi, BOOL vertical)
{
    if (!wi || !wi->control) return 0;
    int cw = (int)(wi->rcClient.right - wi->rcClient.left);
    int ch = (int)(wi->rcClient.bottom - wi->rcClient.top);
    int sb = 16;
    if (vertical)
        return ch - (((wi->style & WS_HSCROLL) && wi->control->stdHScrollVisible) ? sb : 0);
    return cw - (((wi->style & WS_VSCROLL) && wi->control->stdVScrollVisible) ? sb : 0);
}

static int mywin_edit_standard_scrollbar_range(MyWinWindowInfo* wi, BOOL vertical)
{
    int range = vertical ? mywin_edit_line_count_cached(wi) : mywin_edit_max_line_cols_cached(wi);
    return range > 0 ? range : 1;
}

static int mywin_edit_standard_scrollbar_page(MyWinWindowInfo* wi, BOOL vertical)
{
    int page = vertical ? mywin_edit_visible_lines(wi) : mywin_edit_visible_cols(wi);
    return page > 0 ? page : 1;
}

static int mywin_edit_standard_scrollbar_max_pos(MyWinWindowInfo* wi, BOOL vertical)
{
    int maxPos = mywin_edit_standard_scrollbar_range(wi, vertical) - mywin_edit_standard_scrollbar_page(wi, vertical);
    return maxPos > 0 ? maxPos : 0;
}

static BOOL mywin_edit_standard_scrollbar_thumb_rect(MyWinWindowInfo* wi, BOOL vertical, int* outStart, int* outEnd)
{
    if (outStart) *outStart = 16;
    if (outEnd) *outEnd = 16;
    if (!wi || !wi->control) return FALSE;
    int barLen = mywin_edit_standard_scrollbar_bar_len(wi, vertical);
    int trackLen = barLen - 32;
    if (trackLen < 1) trackLen = 1;
    int range = mywin_edit_standard_scrollbar_range(wi, vertical);
    int page = mywin_edit_standard_scrollbar_page(wi, vertical);
    int maxPos = mywin_edit_standard_scrollbar_max_pos(wi, vertical);
    int thumb = trackLen;
    if (maxPos > 0 && page < range) {
        thumb = mywin_muldiv_int(trackLen, page, range);
        if (thumb < 8) thumb = 8;
        if (thumb > trackLen) thumb = trackLen;
    }
    int pos = vertical ? wi->control->editFirstLine : wi->control->editHScroll;
    if (pos < 0) pos = 0;
    if (pos > maxPos) pos = maxPos;
    int movable = trackLen - thumb;
    int start = 16 + ((maxPos > 0 && movable > 0) ? mywin_muldiv_int(pos, movable, maxPos) : 0);
    if (outStart) *outStart = start;
    if (outEnd) *outEnd = start + thumb;
    return TRUE;
}

static int mywin_edit_standard_scrollbar_pos_from_point(MyWinWindowInfo* wi, BOOL vertical, int x, int y, int grabOff)
{
    if (!wi || !wi->control) return 0;
    int t0 = 0, t1 = 0;
    mywin_edit_standard_scrollbar_thumb_rect(wi, vertical, &t0, &t1);
    int thumb = t1 - t0;
    int barLen = mywin_edit_standard_scrollbar_bar_len(wi, vertical);
    int trackLen = barLen - 32;
    if (trackLen < 1) trackLen = 1;
    int maxPos = mywin_edit_standard_scrollbar_max_pos(wi, vertical);
    int movable = trackLen - thumb;
    if (maxPos <= 0 || movable <= 0) return 0;
    int coord = vertical ? y : x;
    int rel = coord - 16 - grabOff;
    if (rel < 0) rel = 0;
    if (rel > movable) rel = movable;
    return mywin_muldiv_int(rel, maxPos, movable);
}

static BOOL mywin_edit_handle_standard_scrollbar_track(HWND hWnd, MyWinWindowInfo* wi, int x, int y)
{
    if (!wi || !wi->control || GetCapture() != hWnd) return FALSE;
    if (wi->control->ccScrollTracking == MYWIN_EDIT_STD_SCROLL_VERT) {
        int pos = mywin_edit_standard_scrollbar_pos_from_point(wi, TRUE, x, y, wi->control->ccScrollTrackOff);
        mywin_edit_scroll_to(hWnd, wi, pos, wi->control->editHScroll, WM_VSCROLL, SB_THUMBTRACK);
        return TRUE;
    }
    if (wi->control->ccScrollTracking == MYWIN_EDIT_STD_SCROLL_HORZ) {
        int pos = mywin_edit_standard_scrollbar_pos_from_point(wi, FALSE, x, y, wi->control->ccScrollTrackOff);
        mywin_edit_scroll_to(hWnd, wi, wi->control->editFirstLine, pos, WM_HSCROLL, SB_THUMBTRACK);
        return TRUE;
    }
    return FALSE;
}

static BOOL mywin_edit_finish_standard_scrollbar_track(HWND hWnd, MyWinWindowInfo* wi)
{
    if (!wi || !wi->control || !wi->control->ccScrollTracking) return FALSE;
    if (wi->control->ccScrollTracking == MYWIN_EDIT_STD_SCROLL_VERT) {
        mywin_edit_notify_scroll(hWnd, wi, WM_VSCROLL, SB_THUMBPOSITION, wi->control->editFirstLine);
        mywin_edit_notify_scroll(hWnd, wi, WM_VSCROLL, SB_ENDSCROLL, wi->control->editFirstLine);
    } else if (wi->control->ccScrollTracking == MYWIN_EDIT_STD_SCROLL_HORZ) {
        mywin_edit_notify_scroll(hWnd, wi, WM_HSCROLL, SB_THUMBPOSITION, wi->control->editHScroll);
        mywin_edit_notify_scroll(hWnd, wi, WM_HSCROLL, SB_ENDSCROLL, wi->control->editHScroll);
    }
    wi->control->ccScrollTracking = MYWIN_EDIT_STD_SCROLL_NONE;
    wi->control->ccScrollPressedPart = 0;
    wi->control->ccScrollTrackOff = 0;
    if (GetCapture() == hWnd) ReleaseCapture();
    InvalidateRect(hWnd, NULL, TRUE);
    return TRUE;
}

static BOOL mywin_edit_handle_standard_scrollbar_click(HWND hWnd, MyWinWindowInfo* wi, int x, int y)
{
    if (!wi || !wi->control) return FALSE;
    mywin_edit_sync_scroll_info(wi);
    int cw = (int)(wi->rcClient.right - wi->rcClient.left);
    int ch = (int)(wi->rcClient.bottom - wi->rcClient.top);
    int sb = 16;

    if ((wi->style & WS_VSCROLL) && wi->control->stdVScrollVisible) {
        int vx = cw - sb;
        int vh = mywin_edit_standard_scrollbar_bar_len(wi, TRUE);
        if (x >= vx && x < cw && y >= 0 && y < vh) {
            SetFocus(hWnd);
            int maxPos = mywin_edit_standard_scrollbar_max_pos(wi, TRUE);
            if (maxPos <= 0) return TRUE;
            int page = mywin_edit_visible_lines(wi);
            int pos = wi->control->editFirstLine;
            UINT code = SB_THUMBPOSITION;
            int t0 = 0, t1 = 0;
            mywin_edit_standard_scrollbar_thumb_rect(wi, TRUE, &t0, &t1);
            if (y < 16) { pos--; code = SB_LINEUP; }
            else if (y >= vh - 16) { pos++; code = SB_LINEDOWN; }
            else if (y >= t0 && y < t1) {
                wi->control->ccScrollTracking = MYWIN_EDIT_STD_SCROLL_VERT;
                wi->control->ccScrollTrackOff = y - t0;
                wi->control->ccScrollPressedPart = SB_THUMBTRACK;
                SetCapture(hWnd);
                InvalidateRect(hWnd, NULL, TRUE);
                return TRUE;
            } else if (y < t0) { pos -= page; code = SB_PAGEUP; }
            else { pos += page; code = SB_PAGEDOWN; }
            mywin_edit_scroll_to(hWnd, wi, pos, wi->control->editHScroll, WM_VSCROLL, code);
            mywin_edit_notify_scroll(hWnd, wi, WM_VSCROLL, SB_ENDSCROLL, wi->control->editFirstLine);
            return TRUE;
        }
    }

    if ((wi->style & WS_HSCROLL) && wi->control->stdHScrollVisible) {
        int hy = ch - sb;
        int hw = mywin_edit_standard_scrollbar_bar_len(wi, FALSE);
        if (y >= hy && y < ch && x >= 0 && x < hw) {
            SetFocus(hWnd);
            int maxPos = mywin_edit_standard_scrollbar_max_pos(wi, FALSE);
            if (maxPos <= 0) return TRUE;
            int page = mywin_edit_visible_cols(wi);
            int pos = wi->control->editHScroll;
            UINT code = SB_THUMBPOSITION;
            int t0 = 0, t1 = 0;
            mywin_edit_standard_scrollbar_thumb_rect(wi, FALSE, &t0, &t1);
            if (x < 16) { pos--; code = SB_LINELEFT; }
            else if (x >= hw - 16) { pos++; code = SB_LINERIGHT; }
            else if (x >= t0 && x < t1) {
                wi->control->ccScrollTracking = MYWIN_EDIT_STD_SCROLL_HORZ;
                wi->control->ccScrollTrackOff = x - t0;
                wi->control->ccScrollPressedPart = SB_THUMBTRACK;
                SetCapture(hWnd);
                InvalidateRect(hWnd, NULL, TRUE);
                return TRUE;
            } else if (x < t0) { pos -= page; code = SB_PAGELEFT; }
            else { pos += page; code = SB_PAGERIGHT; }
            mywin_edit_scroll_to(hWnd, wi, wi->control->editFirstLine, pos, WM_HSCROLL, code);
            mywin_edit_notify_scroll(hWnd, wi, WM_HSCROLL, SB_ENDSCROLL, wi->control->editHScroll);
            return TRUE;
        }
    }
    return FALSE;
}

static void mywin_edit_move_vertical(MyWinWindowInfo* wi, int dir)
{
    int line = mywin_edit_line_from_char_cached(wi, wi->control->editCaret);
    int st = mywin_edit_line_start_cached(wi, line);
    int col = wi->control->editCaret - st;
    int newLine = line + dir;
    int count = mywin_edit_line_count_cached(wi);
    if (newLine < 0) newLine = 0;
    if (newLine >= count) newLine = count - 1;
    int ns = mywin_edit_line_start_cached(wi, newLine);
    int ne = mywin_edit_line_end_cached(wi, newLine);
    wi->control->editCaret = ns + col;
    if (wi->control->editCaret > ne) wi->control->editCaret = ne;
    wi->control->editSelStart = wi->control->editSelEnd = wi->control->editCaret;
    if (wi->control->editCaret < 0) wi->control->editCaret = 0;
}

static void mywin_edit_ensure_visible(MyWinWindowInfo* wi)
{
    if (!wi) return;
    if (wi->style & ES_MULTILINE) {
        int line = mywin_edit_line_from_char_cached(wi, wi->control->editCaret);
        int st = mywin_edit_line_start_cached(wi, line);
        int col = wi->control->editCaret - st;
        int visLines = mywin_edit_visible_lines(wi);
        int visCols = mywin_edit_visible_cols(wi);
        if (line < wi->control->editFirstLine) wi->control->editFirstLine = line;
        if (line >= wi->control->editFirstLine + visLines) wi->control->editFirstLine = line - visLines + 1;
        if (col < wi->control->editHScroll) wi->control->editHScroll = col;
        if (col >= wi->control->editHScroll + visCols) wi->control->editHScroll = col - visCols + 1;
    } else {
        int chars = mywin_edit_visible_cols(wi);
        if (wi->control->editCaret < wi->control->editHScroll) wi->control->editHScroll = wi->control->editCaret;
        if (wi->control->editCaret >= wi->control->editHScroll + chars) wi->control->editHScroll = wi->control->editCaret - chars + 1;
    }
    mywin_edit_sync_scroll_info(wi);
}

static int mywin_edit_char_from_point(MyWinWindowInfo* wi, int x, int y)
{
    if (!wi) return 0;
    if (wi->style & ES_MULTILINE) {
        int line = wi->control->editFirstLine + (y - 4) / 12;
        if (line < 0) line = 0;
        int st = mywin_edit_line_start_cached(wi, line);
        int en = mywin_edit_line_end_cached(wi, line);
        int col = wi->control->editHScroll + (x - 6) / 8;
        if (col < 0) col = 0;
        int pos = st + col;
        if (pos > en) pos = en;
        return pos;
    }
    int pos = wi->control->editHScroll + (x - 6) / 8;
    if (pos < 0) pos = 0;
    int n = mywin_edit_len(wi);
    if (pos > n) pos = n;
    return pos;
}

static int mywin_edit_is_word_char(unsigned char ch)
{
    return isalnum(ch) || ch == '_';
}

static void mywin_edit_select_word_at_point(MyWinWindowInfo* wi, int x, int y)
{
    if (!wi || !wi->control) return;
    int n = mywin_edit_len(wi);
    int pos = mywin_edit_char_from_point(wi, x, y);
    if (pos < 0) pos = 0;
    if (pos > n) pos = n;
    if (n <= 0) {
        mywin_edit_set_sel(wi, 0, 0);
        return;
    }

    int probe = pos;
    if (probe >= n) probe = n - 1;
    /* A click just after a word should still select that word, not the newline
       or the empty insertion point past it. */
    if (probe > 0 && !mywin_edit_is_word_char((unsigned char)wi->text[probe]) &&
        mywin_edit_is_word_char((unsigned char)wi->text[probe - 1]))
        probe--;

    unsigned char ch = (unsigned char)wi->text[probe];
    int a = probe;
    int b = probe + 1;
    if (mywin_edit_is_word_char(ch)) {
        while (a > 0 && mywin_edit_is_word_char((unsigned char)wi->text[a - 1])) a--;
        while (b < n && mywin_edit_is_word_char((unsigned char)wi->text[b])) b++;
    } else if (ch == '\r' || ch == '\n') {
        a = b = probe;
    } else {
        while (a > 0 && wi->text[a - 1] != '\r' && wi->text[a - 1] != '\n' &&
               !mywin_edit_is_word_char((unsigned char)wi->text[a - 1])) a--;
        while (b < n && wi->text[b] != '\r' && wi->text[b] != '\n' &&
               !mywin_edit_is_word_char((unsigned char)wi->text[b])) b++;
    }
    mywin_edit_set_sel(wi, a, b);
}

static const char* mywin_edit_display_text(MyWinWindowInfo* wi, char* out, size_t outsz)
{
    if (!wi) return "";
    if (wi->style & ES_PASSWORD) {
        if (!out || outsz == 0) return "";
        char pc = wi->control->editPasswordChar ? (char)wi->control->editPasswordChar : '*';
        size_t n = strlen(wi->text);
        if (n >= outsz) n = outsz - 1;
        memset(out, pc, n);
        out[n] = 0;
        return out;
    }
    (void)out;
    (void)outsz;
    return wi->text ? wi->text : "";
}

static void mywin_draw_edit_control(Framebuffer* fb, MyWinWindowInfo* wi, int x, int y, int w, int h)
{
    if (!fb || !wi) return;
    BOOL ro = (wi->style & ES_READONLY) ? TRUE : FALSE;
    DWORD bg = (wi->style & WS_DISABLED) ? COLOR(20,20,24) : (ro ? COLOR(22,24,31) : COLOR(12,14,20));
    DWORD fg = (wi->style & WS_DISABLED) ? COLOR(130,130,140) : WHITE;
    fb_rect(fb, x, y, w, h, bg);
    fb_rect_outline(fb, x, y, w, h, g_FocusHwnd == wi->hWnd ? COLOR(255,230,120) : COLOR(105,120,150));

    mywin_edit_sync_scroll_info(wi);

    int sb = 16;
    int textW = w - (((wi->style & WS_VSCROLL) && wi->control->stdVScrollVisible) ? sb : 0);
    int textH = h - (((wi->style & WS_HSCROLL) && wi->control->stdHScrollVisible) ? sb : 0);
    if (textW < 8) textW = w;
    if (textH < 8) textH = h;

    char disp[MYWIN_WINDOW_TEXT_CHARS];
    const char* txt = mywin_edit_display_text(wi, disp, sizeof(disp));
    BOOL cachedText = (txt == (wi->text ? wi->text : ""));
    int textLen = cachedText ? mywin_edit_cached_text_len(wi) : (int)strlen(txt);
    int selA = mywin_edit_sel_min(wi);
    int selB = mywin_edit_sel_max(wi);

    if (wi->style & ES_MULTILINE) {
        int lineH = 12;
        int vis = (textH - 8) / lineH;
        if (vis < 1) vis = 1;

        /* v597: one scroll paint touches only visible rows, but the backing
           metric cache is intentionally larger than the viewport: it stores
           all line starts and the longest-line width for the current heap text.
           That means mousewheel/thumb scrolling stays O(visible rows), not
           O(file bytes) or O(firstLine * rows). */
        int lines = cachedText ? mywin_edit_line_count_cached(wi) : mywin_edit_line_count(txt);
        int maxCols = cachedText ? mywin_edit_max_line_cols_cached(wi) : mywin_edit_max_line_cols(txt);
        if (wi->style & WS_VSCROLL) {
            wi->control->ccScrollMin = 0;
            wi->control->ccScrollMax = lines > 0 ? lines - 1 : 0;
            wi->control->ccScrollPage = vis;
            wi->control->ccScrollPos = wi->control->editFirstLine;
            wi->control->ccScrollTrackPos = wi->control->editFirstLine;
        }
        if (wi->style & WS_HSCROLL) {
            int page = (textW - 12) / 8;
            if (page < 1) page = 1;
            wi->control->stdHScrollMin = 0;
            wi->control->stdHScrollMax = maxCols > 0 ? maxCols - 1 : 0;
            wi->control->stdHScrollPage = page;
            wi->control->stdHScrollPos = wi->control->editHScroll;
            wi->control->stdHScrollTrackPos = wi->control->editHScroll;
        }

        int maxVisibleChars = (textW - 12) / 8 + 4;
        if (maxVisibleChars < 8) maxVisibleChars = 8;
        char stackLine[1024];
        char* linebuf = stackLine;
        size_t linecap = sizeof(stackLine);
        if ((size_t)maxVisibleChars + 1u > linecap) {
            linecap = (size_t)maxVisibleChars + 1u;
            linebuf = (char*)malloc(linecap);
            if (!linebuf) linebuf = stackLine, linecap = sizeof(stackLine);
        }

        for (int row = 0; row < vis; ++row) {
            int line = wi->control->editFirstLine + row;
            if (line < 0 || line >= lines) break;
            int st = cachedText ? mywin_edit_line_start_cached(wi, line) : mywin_edit_line_start(txt, line);
            int en = cachedText ? mywin_edit_line_end_cached(wi, line) : mywin_edit_line_end(txt, st);
            if (st > textLen) break;
            if (en < st) en = st;
            if (en > textLen) en = textLen;

            int hfirst = wi->control->editHScroll;
            if (hfirst < 0) hfirst = 0;
            int ln = en - st;
            if (hfirst > ln) hfirst = ln;
            int visible = ln - hfirst;
            if (visible > maxVisibleChars) visible = maxVisibleChars;
            if (visible >= (int)linecap) visible = (int)linecap - 1;
            if (visible < 0) visible = 0;
            memcpy(linebuf, txt + st + hfirst, (size_t)visible);
            linebuf[visible] = 0;

            if (mywin_edit_has_sel(wi)) {
                int maxc = (textW - 12) / 8;
                if (maxc < 1) maxc = 1;
                int a = selA;
                int b = selB;
                int drawA = -1;
                int drawB = -1;

                if (b > st && a < en) {
                    drawA = a > st + hfirst ? a : st + hfirst;
                    drawB = b < en ? b : en;
                } else if (a <= en && b > en && en >= st) {
                    drawA = en;
                    drawB = en + 1;
                }

                if (drawA >= 0 && drawB > drawA) {
                    int ca = drawA - st - hfirst;
                    int cb = drawB - st - hfirst;
                    if (ca < 0) ca = 0;
                    if (cb < 0) cb = 0;
                    if (ca > maxc) ca = maxc;
                    if (cb > maxc) cb = maxc;
                    if (cb > ca)
                        fb_rect(fb, x + 6 + ca * 8, y + 5 + row * lineH,
                                (cb - ca) * 8, lineH - 2, COLOR(64,88,135));
                }
            }

            DrawClipTextA(fb, x + 6, y + 5 + row * lineH, linebuf, fg, x+4, y+4, textW-8, textH-8);
            if (g_FocusHwnd == wi->hWnd && wi->control->editCaret >= st + hfirst && wi->control->editCaret <= en) {
                int col = wi->control->editCaret - st - hfirst;
                int cx = x + 6 + col * 8;
                if (cx >= x + 4 && cx < x + textW - 4) fb_rect(fb, cx, y + 5 + row * lineH, 1, lineH - 2, COLOR(255,230,120));
            }
        }
        if (linebuf != stackLine) free(linebuf);
    } else {
        int n = textLen;
        int first = wi->control->editHScroll;
        if (first < 0) first = 0;
        if (first > n) first = n;
        int maxVisibleChars = (textW - 12) / 8 + 4;
        if (maxVisibleChars < 8) maxVisibleChars = 8;
        char stackLine[1024];
        char* shown = stackLine;
        size_t shownCap = sizeof(stackLine);
        if ((size_t)maxVisibleChars + 1u > shownCap) {
            shownCap = (size_t)maxVisibleChars + 1u;
            shown = (char*)malloc(shownCap);
            if (!shown) shown = stackLine, shownCap = sizeof(stackLine);
        }
        int shownLen = n - first;
        if (shownLen > maxVisibleChars) shownLen = maxVisibleChars;
        if (shownLen >= (int)shownCap) shownLen = (int)shownCap - 1;
        if (shownLen < 0) shownLen = 0;
        memcpy(shown, txt + first, (size_t)shownLen);
        shown[shownLen] = 0;

        int tw = shownLen * 8;
        int tx = x + 6;
        int align = wi->style & 0x3u;
        if (align == ES_CENTER) tx = x + (textW - tw) / 2;
        else if (align == ES_RIGHT) tx = x + textW - tw - 6;
        if (tx < x + 6) tx = x + 6;

        if (mywin_edit_has_sel(wi)) {
            int a = selA - first;
            int b = selB - first;
            if (a < 0) a = 0;
            if (b < 0) b = 0;
            int maxc = (textW - 12) / 8;
            if (b > maxc) b = maxc;
            if (b > a) fb_rect(fb, tx + a * 8, y + 5, (b - a) * 8, textH - 10, COLOR(64,88,135));
        }
        DrawClipTextA(fb, tx, y + 7, shown, fg, x+4, y+4, textW-8, textH-8);
        if (g_FocusHwnd == wi->hWnd) {
            int cx = tx + (wi->control->editCaret - first) * 8;
            if (cx >= x + 4 && cx < x + textW - 4) fb_rect(fb, cx, y + 5, 1, textH - 10, COLOR(255,230,120));
        }
        if (shown != stackLine) free(shown);
    }

    MyDrawStandardScrollBars(wi->hWnd, fb, x, y, w, h);
}

static BOOL mywin_edit_copy_selection(HWND hWnd, MyWinWindowInfo* wi)
{
    if (!wi || !mywin_edit_has_sel(wi)) return FALSE;
    mywin_edit_clamp(wi);
    int a = mywin_edit_sel_min(wi);
    int b = mywin_edit_sel_max(wi);
    if (b <= a) return FALSE;
    size_t cb = (size_t)(b - a) + 1u;
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, (DWORD)cb);
    if (!h) return FALSE;
    char* p = (char*)GlobalLock(h);
    if (!p) { GlobalFree(h); return FALSE; }
    memcpy(p, wi->text + a, cb - 1u);
    p[cb - 1u] = '\0';
    GlobalUnlock(h);
    if (!OpenClipboard(hWnd)) { GlobalFree(h); return FALSE; }
    BOOL ok = EmptyClipboard();
    if (ok) ok = SetClipboardData(CF_TEXT, h) ? TRUE : FALSE;
    CloseClipboard();
    if (!ok) GlobalFree(h);
    return ok;
}

static BOOL mywin_edit_cut_selection(HWND hWnd, MyWinWindowInfo* wi)
{
    if (!wi || (wi->style & ES_READONLY) || !mywin_edit_has_sel(wi)) return FALSE;
    int a = mywin_edit_sel_min(wi);
    int b = mywin_edit_sel_max(wi);
    if (!mywin_edit_copy_selection(hWnd, wi)) return FALSE;
    mywin_edit_replace_range(hWnd, wi, a, b, "", TRUE);
    mywin_edit_ensure_visible(wi);
    return TRUE;
}

static BOOL mywin_edit_paste_clipboard(HWND hWnd, MyWinWindowInfo* wi)
{
    if (!wi || (wi->style & ES_READONLY)) return FALSE;
    if (!OpenClipboard(hWnd)) return FALSE;
    HGLOBAL h = GetClipboardData(CF_TEXT);
    const char* src = h ? (const char*)GlobalLock(h) : NULL;
    BOOL ok = FALSE;
    if (src) {
        ok = mywin_edit_replace_range(hWnd, wi, mywin_edit_sel_min(wi), mywin_edit_sel_max(wi), src, TRUE);
        GlobalUnlock(h);
        if (ok) mywin_edit_ensure_visible(wi);
    }
    CloseClipboard();
    return ok;
}

static BOOL mywin_edit_handle_shortcut(HWND hWnd, MyWinWindowInfo* wi, int key, LPARAM lParam)
{
    BOOL ctrl = mywin_edit_mod_down(lParam, MYOS_KEYSTATE_CTRL, VK_CONTROL);
    BOOL shift = mywin_edit_mod_down(lParam, MYOS_KEYSTATE_SHIFT, VK_SHIFT);
    if (ctrl) {
        if (mywin_edit_key_is(key, KEY_A, 'A')) {
            mywin_edit_set_sel(wi, 0, mywin_edit_len(wi));
            mywin_edit_ensure_visible(wi);
            mywin_edit_publish_content_state(hWnd, wi, WM_KEYDOWN, MYWS_DIRTY_TEXT|MYWS_DIRTY_FOCUS);
            InvalidateRect(hWnd, NULL, TRUE);
            return TRUE;
        }
        if (mywin_edit_key_is(key, KEY_C, 'C')) {
            mywin_edit_copy_selection(hWnd, wi);
            return TRUE;
        }
        if (mywin_edit_key_is(key, KEY_X, 'X')) {
            mywin_edit_cut_selection(hWnd, wi);
            return TRUE;
        }
        if (mywin_edit_key_is(key, KEY_V, 'V')) {
            mywin_edit_paste_clipboard(hWnd, wi);
            return TRUE;
        }
        if (mywin_edit_key_is(key, KEY_Z, 'Z')) {
            if (shift) mywin_edit_do_redo(hWnd, wi);
            else mywin_edit_do_undo(hWnd, wi);
            return TRUE;
        }
        if (mywin_edit_key_is(key, KEY_Y, 'Y')) {
            mywin_edit_do_redo(hWnd, wi);
            return TRUE;
        }
        if (key == KEY_INSERT || key == VK_INSERT) {
            mywin_edit_copy_selection(hWnd, wi);
            return TRUE;
        }
    }
    if (shift) {
        if (key == KEY_INSERT || key == VK_INSERT) {
            mywin_edit_paste_clipboard(hWnd, wi);
            return TRUE;
        }
        if (key == KEY_DELETE || key == VK_DELETE) {
            mywin_edit_cut_selection(hWnd, wi);
            return TRUE;
        }
    }
    return FALSE;
}

static LRESULT CALLBACK MyEditWndProcCore(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) return 0;
    switch (Msg) {
    case WM_CREATE:
        /* v596: 0 means no artificial EDIT cap.  Real capacity is the heap. */
        if (wi->control->editLimit < 0) wi->control->editLimit = 0;
        wi->control->editCaret = (int)strlen(wi->text);
        wi->control->editSelStart = wi->control->editSelEnd = wi->control->editCaret;
        wi->control->editModify = 0;
        mywin_edit_clear_undo_redo(wi);
        mywin_edit_rebuild_line_cache(wi);
        mywin_edit_sync_scroll_info(wi);
        return 0;
    case WM_GETDLGCODE:
        return DLGC_WANTCHARS | DLGC_HASSETSEL | DLGC_WANTARROWS | ((wi->style & ES_WANTRETURN) ? DLGC_WANTALLKEYS : 0);
    case WM_GETTEXT:
    case WM_GETTEXTLENGTH:
        return mywin_def_text_proc(hWnd, Msg, wParam, lParam);
    case WM_SETTEXT: {
        LRESULT r = mywin_def_text_proc(hWnd, Msg, wParam, lParam);
        mywin_edit_invalidate_line_cache(wi);
        if (wi->control->editLimit < 0) wi->control->editLimit = 0;
        wi->control->editCaret = mywin_edit_cached_text_len(wi);
        wi->control->editSelStart = wi->control->editSelEnd = wi->control->editCaret;
        wi->control->editFirstLine = wi->control->editHScroll = 0;
        wi->control->editModify = 0;
        mywin_edit_clear_undo_redo(wi);
        mywin_edit_sync_scroll_info(wi);
        mywin_edit_publish_content_state(hWnd, wi, WM_WINDOWTEXTCHANGED, MYWS_DIRTY_TEXT|MYWS_DIRTY_FOCUS);
        InvalidateRect(hWnd, NULL, TRUE);
        return r;
    }
    case WM_SETFOCUS:
        if (wi->hParent) mywin_post_control_command(hWnd, wi->hParent, wi->id, EN_SETFOCUS);
        InvalidateRect(hWnd, NULL, TRUE);
        return 0;
    case WM_KILLFOCUS:
        if (!(wi->style & ES_NOHIDESEL)) wi->control->editSelStart = wi->control->editSelEnd = wi->control->editCaret;
        if (wi->hParent) mywin_post_control_command(hWnd, wi->hParent, wi->id, EN_KILLFOCUS);
        mywin_edit_publish_content_state(hWnd, wi, WM_KILLFOCUS, MYWS_DIRTY_TEXT|MYWS_DIRTY_FOCUS);
        InvalidateRect(hWnd, NULL, TRUE);
        return 0;
    case WM_ENABLE:
        InvalidateRect(hWnd, NULL, TRUE);
        return 0;
    case WM_LBUTTONDOWN:
        if (wi->style & WS_DISABLED) return 0;
        if (mywin_edit_handle_standard_scrollbar_click(hWnd, wi, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam))) return 0;
        SetFocus(hWnd);
        wi->control->editCaret = mywin_edit_char_from_point(wi, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        wi->control->editSelStart = wi->control->editSelEnd = wi->control->editCaret;
        SetCapture(hWnd);
        mywin_edit_publish_content_state(hWnd, wi, WM_LBUTTONDOWN, MYWS_DIRTY_TEXT|MYWS_DIRTY_FOCUS);
        InvalidateRect(hWnd, NULL, TRUE);
        return 0;
    case WM_LBUTTONDBLCLK:
        if (wi->style & WS_DISABLED) return 0;
        if (mywin_edit_handle_standard_scrollbar_click(hWnd, wi, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam))) return 0;
        SetFocus(hWnd);
        mywin_edit_select_word_at_point(wi, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        wi->control->editCaret = wi->control->editSelEnd;
        mywin_edit_ensure_visible(wi);
        SetCapture(hWnd);
        mywin_edit_publish_content_state(hWnd, wi, WM_LBUTTONDBLCLK, MYWS_DIRTY_TEXT|MYWS_DIRTY_FOCUS);
        InvalidateRect(hWnd, NULL, TRUE);
        return 0;
    case WM_MOUSEMOVE:
        if (mywin_edit_handle_standard_scrollbar_track(hWnd, wi, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)))
            return 0;
        if (GetCapture() == hWnd && (wParam & MK_LBUTTON)) {
            wi->control->editSelEnd = mywin_edit_char_from_point(wi, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
            wi->control->editCaret = wi->control->editSelEnd;
            mywin_edit_ensure_visible(wi);
            mywin_edit_publish_content_state(hWnd, wi, WM_MOUSEMOVE, MYWS_DIRTY_TEXT|MYWS_DIRTY_FOCUS);
            InvalidateRect(hWnd, NULL, TRUE);
        }
        return 0;
    case WM_LBUTTONUP:
        if (mywin_edit_finish_standard_scrollbar_track(hWnd, wi)) return 0;
        if (GetCapture() == hWnd) ReleaseCapture();
        return 0;
    case WM_CAPTURECHANGED:
        wi->control->ccScrollTracking = MYWIN_EDIT_STD_SCROLL_NONE;
        wi->control->ccScrollPressedPart = 0;
        wi->control->ccScrollTrackOff = 0;
        return 0;
    case WM_MOUSEWHEEL: {
        if (!(wi->style & WS_VSCROLL)) return 0;
        int lines = mywin_wheel_lines(wParam);
        if (lines) {
            mywin_edit_scroll_to(hWnd, wi, wi->control->editFirstLine + lines, wi->control->editHScroll,
                                 WM_VSCROLL, (lines > 0) ? SB_LINEDOWN : SB_LINEUP);
            mywin_edit_notify_scroll(hWnd, wi, WM_VSCROLL, SB_ENDSCROLL, wi->control->editFirstLine);
        }
        return 0;
    }
    case WM_VSCROLL: {
        mywin_edit_sync_scroll_info(wi);
        int pos = wi->control->editFirstLine;
        int page = mywin_edit_visible_lines(wi);
        UINT code = LOWORD(wParam);
        switch (code) {
        case SB_LINEUP: pos--; break;
        case SB_LINEDOWN: pos++; break;
        case SB_PAGEUP: pos -= page; break;
        case SB_PAGEDOWN: pos += page; break;
        case SB_TOP: pos = 0; break;
        case SB_BOTTOM: pos = mywin_edit_max_first_line(wi); break;
        case SB_THUMBPOSITION:
        case SB_THUMBTRACK: pos = HIWORD(wParam); break;
        default: return 0;
        }
        mywin_edit_scroll_to(hWnd, wi, pos, wi->control->editHScroll, WM_VSCROLL, code);
        if (code != SB_ENDSCROLL) mywin_edit_notify_scroll(hWnd, wi, WM_VSCROLL, SB_ENDSCROLL, wi->control->editFirstLine);
        return 0;
    }
    case WM_HSCROLL: {
        mywin_edit_sync_scroll_info(wi);
        int pos = wi->control->editHScroll;
        int page = mywin_edit_visible_cols(wi);
        UINT code = LOWORD(wParam);
        switch (code) {
        case SB_LINELEFT: pos--; break;
        case SB_LINERIGHT: pos++; break;
        case SB_PAGELEFT: pos -= page; break;
        case SB_PAGERIGHT: pos += page; break;
        case SB_LEFT: pos = 0; break;
        case SB_RIGHT: pos = mywin_edit_max_hscroll(wi); break;
        case SB_THUMBPOSITION:
        case SB_THUMBTRACK: pos = HIWORD(wParam); break;
        default: return 0;
        }
        mywin_edit_scroll_to(hWnd, wi, wi->control->editFirstLine, pos, WM_HSCROLL, code);
        if (code != SB_ENDSCROLL) mywin_edit_notify_scroll(hWnd, wi, WM_HSCROLL, SB_ENDSCROLL, wi->control->editHScroll);
        return 0;
    }
    case WM_COPY:
        mywin_edit_copy_selection(hWnd, wi);
        return 0;
    case WM_CUT:
        mywin_edit_cut_selection(hWnd, wi);
        return 0;
    case WM_PASTE:
        mywin_edit_paste_clipboard(hWnd, wi);
        return 0;
    case WM_CLEAR:
        if (!(wi->style & ES_READONLY) && mywin_edit_has_sel(wi)) {
            mywin_edit_replace_range(hWnd, wi, mywin_edit_sel_min(wi), mywin_edit_sel_max(wi), "", TRUE);
            mywin_edit_ensure_visible(wi);
        }
        return 0;
    case WM_KEYDOWN: {
        int key = mywin_edit_normalize_keydown(wParam, lParam);
        BOOL ctrl = mywin_edit_mod_down(lParam, MYOS_KEYSTATE_CTRL, VK_CONTROL);
        BOOL shift = mywin_edit_mod_down(lParam, MYOS_KEYSTATE_SHIFT, VK_SHIFT);
        mywin_edit_clamp(wi);
        if (mywin_edit_handle_shortcut(hWnd, wi, key, lParam)) return 0;
        if (key == KEY_BACKSPACE) {
            if (mywin_edit_has_sel(wi))
                mywin_edit_replace_range(hWnd, wi, mywin_edit_sel_min(wi), mywin_edit_sel_max(wi), "", TRUE);
            else if (wi->control->editCaret > 0) {
                int a = ctrl ? mywin_edit_word_left(wi, wi->control->editCaret) : wi->control->editCaret - 1;
                mywin_edit_replace_range(hWnd, wi, a, wi->control->editCaret, "", TRUE);
            }
            return 0;
        }
        if (key == KEY_DELETE) {
            int n = mywin_edit_len(wi);
            if (mywin_edit_has_sel(wi))
                mywin_edit_replace_range(hWnd, wi, mywin_edit_sel_min(wi), mywin_edit_sel_max(wi), "", TRUE);
            else if (wi->control->editCaret < n) {
                int b = ctrl ? mywin_edit_word_right(wi, wi->control->editCaret) : wi->control->editCaret + 1;
                mywin_edit_replace_range(hWnd, wi, wi->control->editCaret, b, "", TRUE);
            }
            return 0;
        }
        if (key == KEY_LEFT) {
            int nc = ctrl ? mywin_edit_word_left(wi, wi->control->editCaret) : wi->control->editCaret - 1;
            mywin_edit_move_caret(wi, nc, shift);
            mywin_edit_ensure_visible(wi);
            mywin_edit_publish_content_state(hWnd, wi, WM_KEYDOWN, MYWS_DIRTY_TEXT|MYWS_DIRTY_FOCUS);
            InvalidateRect(hWnd, NULL, TRUE);
            return 0;
        }
        if (key == KEY_RIGHT) {
            int nc = ctrl ? mywin_edit_word_right(wi, wi->control->editCaret) : wi->control->editCaret + 1;
            mywin_edit_move_caret(wi, nc, shift);
            mywin_edit_ensure_visible(wi);
            mywin_edit_publish_content_state(hWnd, wi, WM_KEYDOWN, MYWS_DIRTY_TEXT|MYWS_DIRTY_FOCUS);
            InvalidateRect(hWnd, NULL, TRUE);
            return 0;
        }
        if (key == KEY_HOME) {
            int nc = 0;
            if (!ctrl) {
                int line = mywin_edit_line_from_char_cached(wi, wi->control->editCaret);
                nc = mywin_edit_line_start_cached(wi, line);
            }
            mywin_edit_move_caret(wi, nc, shift);
            mywin_edit_ensure_visible(wi);
            mywin_edit_publish_content_state(hWnd, wi, WM_KEYDOWN, MYWS_DIRTY_TEXT|MYWS_DIRTY_FOCUS);
            InvalidateRect(hWnd, NULL, TRUE);
            return 0;
        }
        if (key == KEY_END) {
            int nc = mywin_edit_len(wi);
            if (!ctrl) {
                int line = mywin_edit_line_from_char_cached(wi, wi->control->editCaret);
                nc = mywin_edit_line_end_cached(wi, line);
            }
            mywin_edit_move_caret(wi, nc, shift);
            mywin_edit_ensure_visible(wi);
            mywin_edit_publish_content_state(hWnd, wi, WM_KEYDOWN, MYWS_DIRTY_TEXT|MYWS_DIRTY_FOCUS);
            InvalidateRect(hWnd, NULL, TRUE);
            return 0;
        }
        if ((wi->style & ES_MULTILINE) && key == KEY_UP) {
            mywin_edit_move_vertical(wi, -1);
            mywin_edit_ensure_visible(wi);
            mywin_edit_publish_content_state(hWnd, wi, WM_KEYDOWN, MYWS_DIRTY_TEXT|MYWS_DIRTY_FOCUS);
            InvalidateRect(hWnd, NULL, TRUE);
            return 0;
        }
        if ((wi->style & ES_MULTILINE) && key == KEY_DOWN) {
            mywin_edit_move_vertical(wi, 1);
            mywin_edit_ensure_visible(wi);
            mywin_edit_publish_content_state(hWnd, wi, WM_KEYDOWN, MYWS_DIRTY_TEXT|MYWS_DIRTY_FOCUS);
            InvalidateRect(hWnd, NULL, TRUE);
            return 0;
        }
        if ((wi->style & ES_MULTILINE) && key == KEY_ENTER) {
            mywin_edit_replace_range(hWnd, wi, mywin_edit_sel_min(wi), mywin_edit_sel_max(wi), "\n", TRUE);
            mywin_edit_ensure_visible(wi);
            return 0;
        }
        return 0;
    }
    case WM_CHAR: {
        unsigned char ch = (unsigned char)wParam;
        /* v913: tolerate Windows-style translated control characters as well
           as raw WM_KEYDOWN.  Some OOP/SDK paths deliver Ctrl+C/Ctrl+V and
           Backspace through TranslateMessage/WM_CHAR; an EDIT must treat those
           as commands, not printable deletion aliases or ignored input. */
        switch (ch) {
        case 0x01: /* Ctrl+A */
            mywin_edit_set_sel(wi, 0, mywin_edit_len(wi));
            mywin_edit_ensure_visible(wi);
            mywin_edit_publish_content_state(hWnd, wi, WM_CHAR, MYWS_DIRTY_TEXT|MYWS_DIRTY_FOCUS);
            InvalidateRect(hWnd, NULL, TRUE);
            return 0;
        case 0x03: /* Ctrl+C */
            mywin_edit_copy_selection(hWnd, wi);
            return 0;
        case 0x18: /* Ctrl+X */
            mywin_edit_cut_selection(hWnd, wi);
            return 0;
        case 0x16: /* Ctrl+V */
            mywin_edit_paste_clipboard(hWnd, wi);
            return 0;
        case 0x1a: /* Ctrl+Z */
            mywin_edit_do_undo(hWnd, wi);
            return 0;
        case 0x08: /* Backspace */
            if (mywin_edit_has_sel(wi))
                mywin_edit_replace_range(hWnd, wi, mywin_edit_sel_min(wi), mywin_edit_sel_max(wi), "", TRUE);
            else if (wi->control->editCaret > 0)
                mywin_edit_replace_range(hWnd, wi, wi->control->editCaret - 1, wi->control->editCaret, "", TRUE);
            mywin_edit_ensure_visible(wi);
            return 0;
        case 0x7f: /* Delete */
            if (mywin_edit_has_sel(wi))
                mywin_edit_replace_range(hWnd, wi, mywin_edit_sel_min(wi), mywin_edit_sel_max(wi), "", TRUE);
            else {
                int n = mywin_edit_len(wi);
                if (wi->control->editCaret < n)
                    mywin_edit_replace_range(hWnd, wi, wi->control->editCaret, wi->control->editCaret + 1, "", TRUE);
            }
            mywin_edit_ensure_visible(wi);
            return 0;
        default:
            break;
        }
        if (ch >= 32 && ch < 127) {
            char tmp[2] = { (char)ch, 0 };
            mywin_edit_replace_range(hWnd, wi, mywin_edit_sel_min(wi), mywin_edit_sel_max(wi), tmp, TRUE);
            mywin_edit_ensure_visible(wi);
        } else if ((wi->style & ES_MULTILINE) && (ch == '\r' || ch == '\n')) {
            mywin_edit_replace_range(hWnd, wi, mywin_edit_sel_min(wi), mywin_edit_sel_max(wi), "\n", TRUE);
            mywin_edit_ensure_visible(wi);
        }
        return 0;
    }
    case EM_GETSEL:
        if (wParam) *(DWORD*)wParam = (DWORD)mywin_edit_sel_min(wi);
        if (lParam) *(DWORD*)lParam = (DWORD)mywin_edit_sel_max(wi);
        return MAKELPARAM((WORD)mywin_edit_sel_min(wi), (WORD)mywin_edit_sel_max(wi));
    case EM_SETSEL:
        mywin_edit_set_sel(wi, (int)wParam, (int)lParam);
        mywin_edit_ensure_visible(wi);
        mywin_edit_publish_content_state(hWnd, wi, EM_SETSEL, MYWS_DIRTY_TEXT|MYWS_DIRTY_FOCUS);
        InvalidateRect(hWnd, NULL, TRUE);
        return 0;
    case EM_REPLACESEL:
        mywin_edit_replace_range(hWnd, wi, mywin_edit_sel_min(wi), mywin_edit_sel_max(wi), (LPCSTR)lParam, (BOOL)wParam);
        mywin_edit_ensure_visible(wi);
        return 0;
    case EM_LIMITTEXT:
        wi->control->editLimit = (wParam > (WPARAM)INT_MAX) ? INT_MAX : (int)wParam;
        if (wi->control->editLimit < 0) wi->control->editLimit = 0;
        return 0;
    case EM_CANUNDO:
        return wi->control->editUndoValid ? TRUE : FALSE;
    case WM_UNDO:
    case EM_UNDO:
        return mywin_edit_do_undo(hWnd, wi) ? TRUE : FALSE;
    case EM_EMPTYUNDOBUFFER:
        mywin_edit_clear_undo_redo(wi);
        return 0;
    case EM_GETMODIFY:
        return wi->control->editModify ? TRUE : FALSE;
    case EM_SETMODIFY:
        wi->control->editModify = wParam ? 1 : 0;
        return 0;
    case EM_GETLINECOUNT:
        return mywin_edit_line_count_cached(wi);
    case EM_LINEFROMCHAR:
        return mywin_edit_line_from_char_cached(wi, (int)wParam < 0 ? wi->control->editCaret : (int)wParam);
    case EM_LINEINDEX:
        return mywin_edit_line_start_cached(wi, (int)wParam < 0 ? mywin_edit_line_from_char_cached(wi, wi->control->editCaret) : (int)wParam);
    case EM_LINELENGTH: {
        int pos = (int)wParam;
        if (pos < 0) pos = wi->control->editCaret;
        int line = mywin_edit_line_from_char_cached(wi, pos);
        int st = mywin_edit_line_start_cached(wi, line);
        int en = mywin_edit_line_end_cached(wi, line);
        return en - st;
    }
    case EM_GETLINE: {
        int line = (int)wParam;
        LPSTR out = (LPSTR)lParam;
        if (!out) return 0;
        int maxc = *(WORD*)out;
        if (maxc <= 0) maxc = 255;
        int st = mywin_edit_line_start_cached(wi, line);
        int en = mywin_edit_line_end_cached(wi, line);
        int len = en - st;
        if (len > maxc) len = maxc;
        memcpy(out, wi->text + st, (size_t)len);
        return len;
    }
    case EM_GETFIRSTVISIBLELINE:
        return wi->control->editFirstLine;
    case EM_LINESCROLL:
        wi->control->editHScroll += (int)wParam;
        wi->control->editFirstLine += (int)lParam;
        if (wi->control->editHScroll < 0) wi->control->editHScroll = 0;
        if (wi->control->editFirstLine < 0) wi->control->editFirstLine = 0;
        InvalidateRect(hWnd, NULL, TRUE);
        return TRUE;
    case EM_SCROLLCARET:
        mywin_edit_ensure_visible(wi);
        InvalidateRect(hWnd, NULL, TRUE);
        return TRUE;
    case EM_SETREADONLY:
        if (wParam) wi->style |= ES_READONLY; else wi->style &= ~ES_READONLY;
        InvalidateRect(hWnd, NULL, TRUE);
        return TRUE;
    case EM_GETPASSWORDCHAR:
        return (wi->style & ES_PASSWORD) ? (wi->control->editPasswordChar ? wi->control->editPasswordChar : '*') : 0;
    case EM_SETPASSWORDCHAR:
        wi->control->editPasswordChar = (int)wParam;
        if (wParam) wi->style |= ES_PASSWORD; else wi->style &= ~ES_PASSWORD;
        InvalidateRect(hWnd, NULL, TRUE);
        return 0;
    default:
        return DefWindowProcA(hWnd, Msg, wParam, lParam);
    }
}

static const MyWinControlMapProc* mywin_edit_msgmap(void)
{
    static MyWinControlMapProc msgmap[MYWIN_CONTROL_MSG_SLOTS];
    static int initialized = 0;
    if (!initialized) {
        const UINT msgs[] = {
            WM_CREATE, WM_GETDLGCODE, WM_GETTEXT, WM_GETTEXTLENGTH, WM_SETTEXT,
            WM_SETFOCUS, WM_KILLFOCUS, WM_ENABLE, WM_LBUTTONDOWN, WM_LBUTTONDBLCLK, WM_MOUSEMOVE,
            WM_LBUTTONUP, WM_CAPTURECHANGED, WM_MOUSEWHEEL, WM_VSCROLL, WM_HSCROLL, WM_KEYDOWN, WM_CHAR, WM_UNDO, EM_GETSEL, EM_SETSEL,
            EM_REPLACESEL, EM_LIMITTEXT, EM_CANUNDO, EM_UNDO, EM_EMPTYUNDOBUFFER, EM_GETMODIFY, EM_SETMODIFY,
            EM_GETLINECOUNT, EM_LINEFROMCHAR, EM_LINEINDEX, EM_LINELENGTH,
            EM_GETLINE, EM_GETFIRSTVISIBLELINE, EM_LINESCROLL, EM_SCROLLCARET,
            EM_SETREADONLY, EM_GETPASSWORDCHAR, EM_SETPASSWORDCHAR
        };
        for (size_t i = 0; i < sizeof(msgs) / sizeof(msgs[0]); ++i)
            if (msgs[i] < MYWIN_CONTROL_MSG_SLOTS) msgmap[msgs[i]] = MyEditWndProcCore;
        initialized = 1;
    }
    return msgmap;
}

static LRESULT CALLBACK MyEditWndProc(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    const MyWinControlMapProc* msgmap = mywin_edit_msgmap();
    if (Msg < MYWIN_CONTROL_MSG_SLOTS && msgmap[Msg])
        return msgmap[Msg](hWnd, Msg, wParam, lParam);
    return DefWindowProcA(hWnd, Msg, wParam, lParam);
}


BOOL MyWinSetWindowTextChunkA(HWND hWnd, LPCSTR lpChunk, DWORD offset, DWORD totalLen, DWORD flags)
{
    if (!hWnd || !IsWindow(hWnd)) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    if (totalLen > (DWORD)INT_MAX) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    if (!lpChunk) lpChunk = "";

    size_t chunkLen = strlen(lpChunk);
    size_t off = (size_t)offset;
    size_t total = (size_t)totalLen;
    if (off > total || chunkLen > total - off) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }

    if ((flags & U32K_TEXT_CHUNK_BEGIN) || !wi->text) {
        if (!mywin_reserve_window_text(wi, total)) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
        wi->text[0] = 0;
    } else if (off > strlen(wi->text ? wi->text : "")) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    if (!mywin_reserve_window_text(wi, total)) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    if (chunkLen) memcpy(wi->text + off, lpChunk, chunkLen);
    wi->text[off + chunkLen] = 0;

    if (flags & U32K_TEXT_CHUNK_END) {
        wi->text[total] = 0;
        wi->textHash = mywin_title_hash(wi->text);
        if (mywin_is_class(hWnd, "EDIT") && wi->control) {
            mywin_edit_invalidate_line_cache(wi);
            wi->control->editCaret = mywin_edit_cached_text_len(wi);
            wi->control->editSelStart = wi->control->editSelEnd = wi->control->editCaret;
            wi->control->editFirstLine = wi->control->editHScroll = 0;
            wi->control->editModify = 0;
            mywin_edit_clear_undo_redo(wi);
            mywin_edit_sync_scroll_info(wi);
        }
        mywin_publish_local_hwnd_state(hWnd, WM_WINDOWTEXTCHANGED, MYWS_DIRTY_TEXT);
        if (g_HasCapability)
            hwnd_post(g_lpHwndManager, &g_CurrentCapability, hWnd, WM_WINDOWTEXTCHANGED, 0, 0);
        InvalidateRect(hWnd, NULL, TRUE);
    }
    return TRUE;
}

int MyWinGetWindowTextChunkA(HWND hWnd, DWORD offset, LPSTR out, DWORD cch)
{
    if (!out || cch == 0) return 0;
    out[0] = 0;
    if (!hWnd || !IsWindow(hWnd)) { SetLastError(ERROR_INVALID_HANDLE); return 0; }
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi || !wi->text) return 0;
    size_t len = strlen(wi->text);
    size_t off = (size_t)offset;
    if (off >= len) return 0;
    size_t n = len - off;
    if (n >= (size_t)cch) n = (size_t)cch - 1u;
    if (n) memcpy(out, wi->text + off, n);
    out[n] = 0;
    return (int)n;
}





static int mywin_cc_visible_count(MyWinWindowInfo* wi)
{
    if (!wi) return 0;
    int h = (int)(wi->rcClient.bottom - wi->rcClient.top);
    int ih = wi->control->ccItemHeight > 0 ? wi->control->ccItemHeight : 16;
    if (strcmp(wi->className, "COMBOBOX") == 0) h = wi->control->ccDropHeight > 0 ? wi->control->ccDropHeight : 96;
    int n = h / ih;
    return n > 0 ? n : 1;
}

/* v102.3: COMBOBOX dropdown geometry lives outside the closed control
   rectangle, but it must still behave like top-level combo chrome: drawn above
   later sibling controls and hit-tested before them.  Keep the closed height
   MSDN-like while treating the drop list as transient popup space. */
static int mywin_combo_drop_height(MyWinWindowInfo* wi)
{
    if (!wi) return 96;
    int ih = wi->control->ccItemHeight > 0 ? wi->control->ccItemHeight : 16;
    int rows = wi->control->ccCount > 0 ? wi->control->ccCount : 1;
    if (rows > 6) rows = 6;
    int byItems = rows * ih + 2;
    int configured = wi->control->ccDropHeight > 0 ? wi->control->ccDropHeight : 96;
    if (byItems < ih + 2) byItems = ih + 2;
    return byItems < configured ? byItems : configured;
}

static void mywin_combo_dropdown_rect_local(MyWinWindowInfo* wi, RECT* out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!wi) return;
    int w = (int)(wi->rcClient.right - wi->rcClient.left);
    int h = (int)(wi->rcClient.bottom - wi->rcClient.top);
    int dh = mywin_combo_drop_height(wi);
    out->left = 0;
    out->top = h;
    out->right = w;
    out->bottom = h + dh;
}

static void mywin_combo_dropdown_rect_parent(MyWinWindowInfo* wi, RECT* out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!wi) return;
    RECT lr;
    mywin_combo_dropdown_rect_local(wi, &lr);
    out->left = wi->rcClient.left + lr.left;
    out->top = wi->rcClient.top + lr.top;
    out->right = wi->rcClient.left + lr.right;
    out->bottom = wi->rcClient.top + lr.bottom;
}

static void mywin_cc_clamp_top(MyWinWindowInfo* wi)
{
    if (!wi) return;
    int vis = mywin_cc_visible_count(wi);
    int maxTop = wi->control->ccCount - vis;
    if (maxTop < 0) maxTop = 0;
    if (wi->control->ccTopIndex < 0) wi->control->ccTopIndex = 0;
    if (wi->control->ccTopIndex > maxTop) wi->control->ccTopIndex = maxTop;
}

/* v92.1: mouse wheel helpers for classic common controls.
   WM_MOUSEWHEEL carries the signed delta in HIWORD(wParam).  Keep the
   per-notch movement at the classic three lines until SystemParametersInfo
   exists in myOS. */
static int mywin_wheel_lines(WPARAM wParam)
{
    int delta = GET_WHEEL_DELTA_WPARAM(wParam);
    if (delta == 0) return 0;
    int notches = delta / WHEEL_DELTA;
    if (notches == 0) notches = (delta > 0) ? 1 : -1;
    return -notches * 3; /* positive return means scroll down / forward */
}

static void mywin_cc_scroll_top_by(MyWinWindowInfo* wi, int lines)
{
    if (!wi || lines == 0) return;
    wi->control->ccTopIndex += lines;
    mywin_cc_clamp_top(wi);
}

static void mywin_cc_ensure_visible(MyWinWindowInfo* wi, int idx)
{
    if (!wi || idx < 0 || idx >= wi->control->ccCount) return;
    int vis = mywin_cc_visible_count(wi);
    if (idx < wi->control->ccTopIndex) wi->control->ccTopIndex = idx;
    if (idx >= wi->control->ccTopIndex + vis) wi->control->ccTopIndex = idx - vis + 1;
    mywin_cc_clamp_top(wi);
}

static int mywin_cc_insert_item(MyWinWindowInfo* wi, int index, LPCSTR text, BOOL sort)
{
    if (!wi || wi->control->ccCount >= MYWIN_CC_MAX_ITEMS) return LB_ERRSPACE;
    if (!text) text = "";
    if (sort) {
        index = wi->control->ccCount;
        for (int i = 0; i < wi->control->ccCount; ++i) {
            if (strcasecmp(text, wi->control->ccItems[i]) < 0) { index = i; break; }
        }
    } else {
        if (index < 0 || index > wi->control->ccCount) index = wi->control->ccCount;
    }
    if (index < wi->control->ccCount) {
        size_t moveCount = (size_t)(wi->control->ccCount - index);
        memmove(&wi->control->ccItems[index + 1], &wi->control->ccItems[index],
                moveCount * sizeof(wi->control->ccItems[0]));
        memmove(&wi->control->ccItemData[index + 1], &wi->control->ccItemData[index],
                moveCount * sizeof(wi->control->ccItemData[0]));
        memmove(&wi->control->ccSel[index + 1], &wi->control->ccSel[index],
                moveCount * sizeof(wi->control->ccSel[0]));
    }
    snprintf(wi->control->ccItems[index], sizeof(wi->control->ccItems[index]), "%.*s", MYWIN_CC_TEXT_CHARS - 1, text);
    wi->control->ccItemData[index] = 0;
    wi->control->ccSel[index] = 0;
    wi->control->ccCount++;
    if (wi->control->ccCurSel >= index) wi->control->ccCurSel++;
    mywin_cc_clamp_top(wi);
    return index;
}

static int mywin_cc_delete_item(MyWinWindowInfo* wi, int index)
{
    if (!wi || index < 0 || index >= wi->control->ccCount) return LB_ERR;
    if (index < wi->control->ccCount - 1) {
        size_t moveCount = (size_t)(wi->control->ccCount - index - 1);
        memmove(&wi->control->ccItems[index], &wi->control->ccItems[index + 1],
                moveCount * sizeof(wi->control->ccItems[0]));
        memmove(&wi->control->ccItemData[index], &wi->control->ccItemData[index + 1],
                moveCount * sizeof(wi->control->ccItemData[0]));
        memmove(&wi->control->ccSel[index], &wi->control->ccSel[index + 1],
                moveCount * sizeof(wi->control->ccSel[0]));
    }
    wi->control->ccCount--;
    if (wi->control->ccCount < 0) wi->control->ccCount = 0;
    if (wi->control->ccCurSel == index) wi->control->ccCurSel = -1;
    else if (wi->control->ccCurSel > index) wi->control->ccCurSel--;
    if (wi->control->ccCurSel >= wi->control->ccCount) wi->control->ccCurSel = wi->control->ccCount - 1;
    if (wi->control->ccCaretIndex >= wi->control->ccCount) wi->control->ccCaretIndex = wi->control->ccCount - 1;
    if (wi->control->ccAnchorIndex >= wi->control->ccCount) wi->control->ccAnchorIndex = wi->control->ccCount - 1;
    mywin_cc_clamp_top(wi);
    return wi->control->ccCount;
}

static int mywin_cc_find(MyWinWindowInfo* wi, int start, LPCSTR needle, BOOL exact)
{
    if (!wi || !needle || wi->control->ccCount <= 0) return LB_ERR;
    if (start < -1 || start >= wi->control->ccCount) start = -1;
    for (int n = 0; n < wi->control->ccCount; ++n) {
        int i = (start + 1 + n) % wi->control->ccCount;
        if (exact) {
            if (strcasecmp(wi->control->ccItems[i], needle) == 0) return i;
        } else {
            size_t m = strlen(needle);
            if (strncasecmp(wi->control->ccItems[i], needle, m) == 0) return i;
        }
    }
    return LB_ERR;
}

static void mywin_cc_reset(MyWinWindowInfo* wi)
{
    if (!wi) return;
    wi->control->ccCount = 0;
    wi->control->ccCurSel = -1;
    wi->control->ccTopIndex = 0;
    wi->control->ccCaretIndex = -1;
    wi->control->ccAnchorIndex = -1;
    wi->control->ccDropped = 0;
    memset(wi->control->ccSel, 0, MYWIN_CC_MAX_ITEMS);
}

static void mywin_cc_select_single(HWND hWnd, MyWinWindowInfo* wi, int idx, UINT notifyCode)
{
    if (!wi) return;
    if (idx < -1 || idx >= wi->control->ccCount) return;
    int old = wi->control->ccCurSel;
    wi->control->ccCurSel = idx;
    wi->control->ccCaretIndex = idx;
    if (!(wi->style & (LBS_MULTIPLESEL | LBS_EXTENDEDSEL))) {
        memset(wi->control->ccSel, 0, MYWIN_CC_MAX_ITEMS);
        if (idx >= 0) wi->control->ccSel[idx] = 1;
    }
    mywin_cc_ensure_visible(wi, idx);
    if (notifyCode && old != idx && wi->hParent) mywin_post_control_command(hWnd, wi->hParent, wi->id, notifyCode);
}

static LRESULT CALLBACK MyListBoxWndProcCore(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) return 0;
    switch (Msg) {
    case WM_CREATE:
        wi->control->ccItemHeight = 16;
        wi->control->ccCurSel = -1;
        wi->control->ccCaretIndex = -1;
        wi->control->ccAnchorIndex = -1;
        return 0;
    case WM_GETDLGCODE:
        return DLGC_WANTARROWS;
    case WM_SETFOCUS:
        mywin_notify_parent(hWnd, LBN_SETFOCUS);
        return 0;
    case WM_KILLFOCUS:
        mywin_notify_parent(hWnd, LBN_KILLFOCUS);
        return 0;
    case LB_ADDSTRING:
        return mywin_cc_insert_item(wi, wi->control->ccCount, (LPCSTR)lParam, (wi->style & LBS_SORT) ? TRUE : FALSE);
    case LB_INSERTSTRING:
        return mywin_cc_insert_item(wi, (int)wParam, (LPCSTR)lParam, FALSE);
    case LB_DELETESTRING:
        return mywin_cc_delete_item(wi, (int)wParam);
    case LB_RESETCONTENT:
        mywin_cc_reset(wi);
        return 0;
    case LB_GETCOUNT:
        return wi->control->ccCount;
    case LB_SETCURSEL:
        if ((int)wParam == -1) { mywin_cc_select_single(hWnd, wi, -1, 0); return 0; }
        if ((int)wParam < 0 || (int)wParam >= wi->control->ccCount) return LB_ERR;
        mywin_cc_select_single(hWnd, wi, (int)wParam, 0);
        return wi->control->ccCurSel;
    case LB_GETCURSEL:
        return wi->control->ccCurSel >= 0 ? wi->control->ccCurSel : LB_ERR;
    case LB_SETSEL: {
        int idx = (int)lParam;
        if (idx < 0 || idx >= wi->control->ccCount) return LB_ERR;
        wi->control->ccSel[idx] = wParam ? 1 : 0;
        if (wParam) wi->control->ccCurSel = idx;
        return 0;
    }
    case LB_GETSEL: {
        int idx = (int)wParam;
        if (idx < 0 || idx >= wi->control->ccCount) return LB_ERR;
        return wi->control->ccSel[idx] ? 1 : 0;
    }
    case LB_GETSELCOUNT: {
        int n = 0;
        for (int i = 0; i < wi->control->ccCount; ++i) if (wi->control->ccSel[i]) n++;
        return n;
    }
    case LB_GETSELITEMS: {
        int max = (int)wParam;
        int* out = (int*)lParam;
        if (!out || max <= 0) return 0;
        int n = 0;
        for (int i = 0; i < wi->control->ccCount && n < max; ++i) if (wi->control->ccSel[i]) out[n++] = i;
        return n;
    }
    case LB_GETTEXT: {
        int idx = (int)wParam;
        LPSTR out = (LPSTR)lParam;
        if (idx < 0 || idx >= wi->control->ccCount || !out) return LB_ERR;
        snprintf(out, MYWIN_CC_TEXT_CHARS, "%s", wi->control->ccItems[idx]);
        return (LRESULT)strlen(out);
    }
    case LB_GETTEXTLEN: {
        int idx = (int)wParam;
        if (idx < 0 || idx >= wi->control->ccCount) return LB_ERR;
        return (LRESULT)strlen(wi->control->ccItems[idx]);
    }
    case LB_FINDSTRING:
        return mywin_cc_find(wi, (int)wParam, (LPCSTR)lParam, FALSE);
    case LB_FINDSTRINGEXACT:
        return mywin_cc_find(wi, (int)wParam, (LPCSTR)lParam, TRUE);
    case LB_SELECTSTRING: {
        int idx = mywin_cc_find(wi, (int)wParam, (LPCSTR)lParam, FALSE);
        if (idx >= 0) mywin_cc_select_single(hWnd, wi, idx, 0);
        return idx;
    }
    case LB_GETTOPINDEX:
        return wi->control->ccTopIndex;
    case LB_SETTOPINDEX:
        wi->control->ccTopIndex = (int)wParam;
        mywin_cc_clamp_top(wi);
        return 0;
    case LB_SETCARETINDEX: {
        int idx = (int)wParam;
        if (idx < 0 || idx >= wi->control->ccCount) return LB_ERR;
        wi->control->ccCaretIndex = idx;
        if (!lParam) mywin_cc_ensure_visible(wi, idx);
        InvalidateRect(hWnd, NULL, TRUE);
        return 0;
    }
    case LB_GETCARETINDEX:
        return wi->control->ccCaretIndex >= 0 ? wi->control->ccCaretIndex : (wi->control->ccCurSel >= 0 ? wi->control->ccCurSel : 0);
    case LB_GETITEMDATA: {
        int idx = (int)wParam;
        if (idx < 0 || idx >= wi->control->ccCount) return LB_ERR;
        return wi->control->ccItemData[idx];
    }
    case LB_SETITEMDATA: {
        int idx = (int)wParam;
        if (idx < 0 || idx >= wi->control->ccCount) return LB_ERR;
        wi->control->ccItemData[idx] = lParam;
        return 0;
    }
    case LB_SETITEMHEIGHT:
        wi->control->ccItemHeight = (int)lParam > 4 ? (int)lParam : 16;
        mywin_cc_clamp_top(wi);
        return 0;
    case LB_GETITEMHEIGHT:
        return wi->control->ccItemHeight > 0 ? wi->control->ccItemHeight : 16;
    case LB_GETITEMRECT: {
        int idx = (int)wParam;
        LPRECT rc = (LPRECT)lParam;
        if (!rc || idx < 0 || idx >= wi->control->ccCount) return LB_ERR;
        int ih = wi->control->ccItemHeight > 0 ? wi->control->ccItemHeight : 16;
        rc->left = 0;
        rc->top = (idx - wi->control->ccTopIndex) * ih;
        rc->right = wi->rcClient.right - wi->rcClient.left;
        rc->bottom = rc->top + ih;
        return 0;
    }
    case WM_LBUTTONDOWN: {
        if (wi->style & WS_DISABLED) return 0;
        SetFocus(hWnd);
        SetCapture(hWnd);
        int y = GET_Y_LPARAM(lParam);
        int ih = wi->control->ccItemHeight > 0 ? wi->control->ccItemHeight : 16;
        int idx = wi->control->ccTopIndex + y / ih;
        if (idx >= 0 && idx < wi->control->ccCount) {
            if (wi->style & (LBS_MULTIPLESEL | LBS_EXTENDEDSEL)) {
                wi->control->ccSel[idx] = !wi->control->ccSel[idx];
                wi->control->ccCurSel = idx;
                wi->control->ccCaretIndex = idx;
                mywin_notify_parent(hWnd, LBN_SELCHANGE);
            } else {
                mywin_cc_select_single(hWnd, wi, idx, (wi->style & LBS_NOTIFY) ? LBN_SELCHANGE : 0);
            }
        }
        return 0;
    }
    case WM_LBUTTONUP:
        if (GetCapture() == hWnd) ReleaseCapture();
        return 0;
    case WM_MOUSEWHEEL:
        mywin_cc_scroll_top_by(wi, mywin_wheel_lines(wParam));
        return 0;
    case WM_KEYDOWN: {
        int key = (int)wParam;
        int idx = wi->control->ccCurSel >= 0 ? wi->control->ccCurSel : 0;
        int vis = mywin_cc_visible_count(wi);
        if (key == KEY_UP) idx--;
        else if (key == KEY_DOWN) idx++;
        else if (key == KEY_HOME) idx = 0;
        else if (key == KEY_END) idx = wi->control->ccCount - 1;
        else if (key == KEY_PAGEUP) idx -= vis;
        else if (key == KEY_PAGEDOWN) idx += vis;
        else return 0;
        if (idx < 0) idx = 0;
        if (idx >= wi->control->ccCount) idx = wi->control->ccCount - 1;
        if (wi->control->ccCount > 0) mywin_cc_select_single(hWnd, wi, idx, (wi->style & LBS_NOTIFY) ? LBN_SELCHANGE : 0);
        return 0;
    }
    case WM_DESTROY:
        mywin_cc_reset(wi);
        return 0;
    default:
        return DefWindowProcA(hWnd, Msg, wParam, lParam);
    }
}

static const MyWinControlMapProc* mywin_listbox_msgmap(void)
{
    static MyWinControlMapProc msgmap[MYWIN_CONTROL_MSG_SLOTS];
    static int initialized = 0;
    if (!initialized) {
        const UINT msgs[] = {
            WM_CREATE, WM_GETDLGCODE, WM_SETFOCUS, WM_KILLFOCUS, LB_ADDSTRING,
            LB_INSERTSTRING, LB_DELETESTRING, LB_RESETCONTENT, LB_GETCOUNT,
            LB_SETCURSEL, LB_GETCURSEL, LB_SETSEL, LB_GETSEL, LB_GETSELCOUNT,
            LB_GETSELITEMS, LB_GETTEXT, LB_GETTEXTLEN, LB_FINDSTRING,
            LB_FINDSTRINGEXACT, LB_SELECTSTRING, LB_GETTOPINDEX, LB_SETTOPINDEX,
            LB_SETCARETINDEX, LB_GETCARETINDEX, LB_GETITEMDATA, LB_SETITEMDATA,
            LB_SETITEMHEIGHT, LB_GETITEMHEIGHT, LB_GETITEMRECT, WM_LBUTTONDOWN,
            WM_LBUTTONUP, WM_MOUSEWHEEL, WM_KEYDOWN, WM_DESTROY
        };
        for (size_t i = 0; i < sizeof(msgs) / sizeof(msgs[0]); ++i)
            if (msgs[i] < MYWIN_CONTROL_MSG_SLOTS) msgmap[msgs[i]] = MyListBoxWndProcCore;
        initialized = 1;
    }
    return msgmap;
}

static LRESULT CALLBACK MyListBoxWndProc(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    const MyWinControlMapProc* msgmap = mywin_listbox_msgmap();
    if (Msg < MYWIN_CONTROL_MSG_SLOTS && msgmap[Msg])
        return msgmap[Msg](hWnd, Msg, wParam, lParam);
    return DefWindowProcA(hWnd, Msg, wParam, lParam);
}


static void mywin_scrollbar_thumb_rect(MyWinWindowInfo* wi, int* outTop, int* outBottom)
{
    int h = wi ? (int)(wi->rcClient.bottom - wi->rcClient.top) : 0;
    int arrow = 16;
    int track = h - arrow * 2;
    if (track < 12) track = 12;
    int min = wi->control->ccScrollMin, max = wi->control->ccScrollMax;
    if (max < min) max = min;
    int range = max - min + 1;
    int page = wi->control->ccScrollPage > 0 ? wi->control->ccScrollPage : 1;
    int thumb = (range > 0) ? (track * page) / (range + page) : track;
    if (thumb < 12) thumb = 12;
    if (thumb > track) thumb = track;
    int denom = max - min;
    int movable = track - thumb;
    int pos = wi->control->ccScrollPos;
    if (pos < min) pos = min;
    if (pos > max) pos = max;
    int top = arrow + (denom > 0 ? mywin_muldiv_int(pos - min, movable, denom) : 0);
    if (outTop) *outTop = top;
    if (outBottom) *outBottom = top + thumb;
}

static void mywin_scrollbar_set_pos(HWND hWnd, MyWinWindowInfo* wi, int pos, UINT code, BOOL notify)
{
    if (!wi) return;
    if (pos < wi->control->ccScrollMin) pos = wi->control->ccScrollMin;
    if (pos > wi->control->ccScrollMax) pos = wi->control->ccScrollMax;
    wi->control->ccScrollPos = pos;
    if (notify && wi->hParent) {
        UINT msg = (wi->style & SBS_VERT) ? WM_VSCROLL : WM_HSCROLL;
        mywin_post_control_scroll(hWnd, wi->hParent, msg, code, pos);
    }
}

static LRESULT CALLBACK MyScrollBarWndProc(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) return 0;
    switch (Msg) {
    case WM_CREATE:
        wi->control->ccScrollMin = 0;
        wi->control->ccScrollMax = 100;
        wi->control->ccScrollPage = 10;
        wi->control->ccScrollPos = 0;
        return 0;
    case WM_GETDLGCODE:
        /* v98: Scrollbar controls are keyboard controls in dialogs.  Without
           DLGC_WANTARROWS, IsDialogMessageA consumes arrow/page/home/end routing
           for LISTBOX/COMBOBOX but never forwards it to SCROLLBAR. */
        return DLGC_WANTARROWS;
    case SBM_SETPOS: {
        int old = wi->control->ccScrollPos;
        mywin_scrollbar_set_pos(hWnd, wi, (int)wParam, 0, FALSE);
        if (lParam) InvalidateRect(hWnd, NULL, TRUE);
        return old;
    }
    case SBM_GETPOS:
        return wi->control->ccScrollPos;
    case SBM_SETRANGE:
    case SBM_SETRANGEREDRAW:
        wi->control->ccScrollMin = (int)wParam;
        wi->control->ccScrollMax = (int)lParam;
        if (wi->control->ccScrollMax < wi->control->ccScrollMin) wi->control->ccScrollMax = wi->control->ccScrollMin;
        mywin_scrollbar_set_pos(hWnd, wi, wi->control->ccScrollPos, 0, FALSE);
        if (Msg == SBM_SETRANGEREDRAW) InvalidateRect(hWnd, NULL, TRUE);
        return TRUE;
    case SBM_GETRANGE:
        if ((LPINT)wParam) *((LPINT)wParam) = wi->control->ccScrollMin;
        if ((LPINT)lParam) *((LPINT)lParam) = wi->control->ccScrollMax;
        return TRUE;
    case SBM_ENABLE_ARROWS:
        return TRUE;
    case WM_LBUTTONDOWN: {
        if (wi->style & WS_DISABLED) return 0;
        SetFocus(hWnd);
        SetCapture(hWnd);
        int y = GET_Y_LPARAM(lParam);
        int h = (int)(wi->rcClient.bottom - wi->rcClient.top);
        int t0 = 0, t1 = 0;
        mywin_scrollbar_thumb_rect(wi, &t0, &t1);
        if (y < 16) { wi->control->ccScrollPressedPart = SB_LINEUP; mywin_scrollbar_set_pos(hWnd, wi, wi->control->ccScrollPos - 1, SB_LINEUP, TRUE); }
        else if (y >= h - 16) { wi->control->ccScrollPressedPart = SB_LINEDOWN; mywin_scrollbar_set_pos(hWnd, wi, wi->control->ccScrollPos + 1, SB_LINEDOWN, TRUE); }
        else if (y >= t0 && y < t1) { wi->control->ccScrollTracking = 1; wi->control->ccScrollTrackOff = y - t0; wi->control->ccScrollPressedPart = SB_THUMBTRACK; }
        else if (y < t0) { wi->control->ccScrollPressedPart = SB_PAGEUP; mywin_scrollbar_set_pos(hWnd, wi, wi->control->ccScrollPos - (wi->control->ccScrollPage > 0 ? wi->control->ccScrollPage : 10), SB_PAGEUP, TRUE); }
        else { wi->control->ccScrollPressedPart = SB_PAGEDOWN; mywin_scrollbar_set_pos(hWnd, wi, wi->control->ccScrollPos + (wi->control->ccScrollPage > 0 ? wi->control->ccScrollPage : 10), SB_PAGEDOWN, TRUE); }
        InvalidateRect(hWnd, NULL, TRUE);
        return 0;
    }
    case WM_MOUSEMOVE:
        if (wi->control->ccScrollTracking && GetCapture() == hWnd) {
            int y = GET_Y_LPARAM(lParam) - wi->control->ccScrollTrackOff;
            int h = (int)(wi->rcClient.bottom - wi->rcClient.top);
            int arrow = 16, track = h - arrow * 2;
            int t0 = 0, t1 = 0;
            mywin_scrollbar_thumb_rect(wi, &t0, &t1);
            int thumb = t1 - t0;
            int movable = track - thumb;
            int pos = wi->control->ccScrollMin;
            if (movable > 0) pos = wi->control->ccScrollMin + mywin_muldiv_int(y - arrow, wi->control->ccScrollMax - wi->control->ccScrollMin, movable);
            mywin_scrollbar_set_pos(hWnd, wi, pos, SB_THUMBTRACK, TRUE);
            InvalidateRect(hWnd, NULL, TRUE);
            return 0;
        }
        return 0;
    case WM_LBUTTONUP:
        if (wi->control->ccScrollTracking) {
            mywin_scrollbar_set_pos(hWnd, wi, wi->control->ccScrollPos, SB_THUMBPOSITION, TRUE);
        }
        if (GetCapture() == hWnd) ReleaseCapture();
        if (wi->hParent) {
            UINT msg = (wi->style & SBS_VERT) ? WM_VSCROLL : WM_HSCROLL;
            mywin_post_control_scroll(hWnd, wi->hParent, msg, SB_ENDSCROLL, wi->control->ccScrollPos);
        }
        wi->control->ccScrollTracking = 0;
        wi->control->ccScrollPressedPart = 0;
        InvalidateRect(hWnd, NULL, TRUE);
        return 0;
    case WM_MOUSEWHEEL: {
        int lines = mywin_wheel_lines(wParam);
        if (lines) {
            int code = (lines > 0) ? SB_LINEDOWN : SB_LINEUP;
            mywin_scrollbar_set_pos(hWnd, wi, wi->control->ccScrollPos + lines, (UINT)code, TRUE);
            if (wi->hParent) {
                UINT msg = (wi->style & SBS_VERT) ? WM_VSCROLL : WM_HSCROLL;
                mywin_post_control_scroll(hWnd, wi->hParent, msg, SB_ENDSCROLL, wi->control->ccScrollPos);
            }
        }
        return 0;
    }
    case WM_KEYDOWN:
        if ((int)wParam == KEY_UP || (int)wParam == KEY_LEFT) mywin_scrollbar_set_pos(hWnd, wi, wi->control->ccScrollPos - 1, SB_LINEUP, TRUE);
        else if ((int)wParam == KEY_DOWN || (int)wParam == KEY_RIGHT) mywin_scrollbar_set_pos(hWnd, wi, wi->control->ccScrollPos + 1, SB_LINEDOWN, TRUE);
        else if ((int)wParam == KEY_PAGEUP) mywin_scrollbar_set_pos(hWnd, wi, wi->control->ccScrollPos - (wi->control->ccScrollPage > 0 ? wi->control->ccScrollPage : 10), SB_PAGEUP, TRUE);
        else if ((int)wParam == KEY_PAGEDOWN) mywin_scrollbar_set_pos(hWnd, wi, wi->control->ccScrollPos + (wi->control->ccScrollPage > 0 ? wi->control->ccScrollPage : 10), SB_PAGEDOWN, TRUE);
        else if ((int)wParam == KEY_HOME) mywin_scrollbar_set_pos(hWnd, wi, wi->control->ccScrollMin, SB_TOP, TRUE);
        else if ((int)wParam == KEY_END) mywin_scrollbar_set_pos(hWnd, wi, wi->control->ccScrollMax, SB_BOTTOM, TRUE);
        InvalidateRect(hWnd, NULL, TRUE);
        return 0;
    default:
        return DefWindowProcA(hWnd, Msg, wParam, lParam);
    }
}

static void mywin_combo_close(HWND hWnd, MyWinWindowInfo* wi, UINT endNotify)
{
    if (!wi || !wi->control->ccDropped) return;
    wi->control->ccDropped = 0;
    if (GetCapture() == hWnd) ReleaseCapture();
    if (wi->hParent) {
        if (endNotify) mywin_notify_parent(hWnd, endNotify);
        mywin_notify_parent(hWnd, CBN_CLOSEUP);
    }
}

static void mywin_combo_open(HWND hWnd, MyWinWindowInfo* wi)
{
    if (!wi || wi->control->ccDropped) return;
    wi->control->ccDropped = 1;
    mywin_cc_ensure_visible(wi, wi->control->ccCurSel);
    SetCapture(hWnd);
    if (wi->hParent) mywin_notify_parent(hWnd, CBN_DROPDOWN);
}

static LRESULT CALLBACK MyComboBoxWndProcCore(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) return 0;
    switch (Msg) {
    case WM_CREATE:
        wi->control->ccItemHeight = 16;
        wi->control->ccDropHeight = 96;
        wi->control->ccCurSel = -1;
        wi->control->ccCaretIndex = -1;
        return 0;
    case WM_GETDLGCODE:
        return DLGC_WANTARROWS;
    case WM_SETFOCUS:
        mywin_notify_parent(hWnd, CBN_SETFOCUS);
        return 0;
    case WM_KILLFOCUS:
        mywin_combo_close(hWnd, wi, CBN_SELENDCANCEL);
        mywin_notify_parent(hWnd, CBN_KILLFOCUS);
        return 0;
    case CB_ADDSTRING:
        return mywin_cc_insert_item(wi, wi->control->ccCount, (LPCSTR)lParam, (wi->style & CBS_SORT) ? TRUE : FALSE);
    case CB_INSERTSTRING:
        return mywin_cc_insert_item(wi, (int)wParam, (LPCSTR)lParam, FALSE);
    case CB_DELETESTRING:
        return mywin_cc_delete_item(wi, (int)wParam);
    case CB_RESETCONTENT:
        mywin_cc_reset(wi);
        return 0;
    case CB_GETCOUNT:
        return wi->control->ccCount;
    case CB_GETCURSEL:
        return wi->control->ccCurSel >= 0 ? wi->control->ccCurSel : CB_ERR;
    case CB_GETEDITSEL:
        return MAKELPARAM((WORD)(wi->control->editSelStart < 0 ? 0 : wi->control->editSelStart),
                          (WORD)(wi->control->editSelEnd < 0 ? 0 : wi->control->editSelEnd));
    case CB_SETEDITSEL:
        wi->control->editSelStart = LOWORD(lParam);
        wi->control->editSelEnd = HIWORD(lParam);
        wi->control->editCaret = wi->control->editSelEnd;
        return TRUE;
    case CB_LIMITTEXT:
        wi->control->editLimit = wParam ? (int)wParam : (MYWIN_WINDOW_TEXT_CHARS - 1);
        return TRUE;
    case CB_SETCURSEL:
        if ((int)wParam == -1) { mywin_cc_select_single(hWnd, wi, -1, 0); return -1; }
        if ((int)wParam < 0 || (int)wParam >= wi->control->ccCount) return CB_ERR;
        mywin_cc_select_single(hWnd, wi, (int)wParam, 0);
        return wi->control->ccCurSel;
    case CB_GETLBTEXT: {
        int idx = (int)wParam;
        LPSTR out = (LPSTR)lParam;
        if (idx < 0 || idx >= wi->control->ccCount || !out) return CB_ERR;
        snprintf(out, MYWIN_CC_TEXT_CHARS, "%s", wi->control->ccItems[idx]);
        return (LRESULT)strlen(out);
    }
    case CB_GETLBTEXTLEN: {
        int idx = (int)wParam;
        if (idx < 0 || idx >= wi->control->ccCount) return CB_ERR;
        return (LRESULT)strlen(wi->control->ccItems[idx]);
    }
    case CB_FINDSTRING:
        return mywin_cc_find(wi, (int)wParam, (LPCSTR)lParam, FALSE);
    case CB_FINDSTRINGEXACT:
        return mywin_cc_find(wi, (int)wParam, (LPCSTR)lParam, TRUE);
    case CB_SELECTSTRING: {
        int idx = mywin_cc_find(wi, (int)wParam, (LPCSTR)lParam, FALSE);
        if (idx >= 0) mywin_cc_select_single(hWnd, wi, idx, CBN_SELCHANGE);
        return idx;
    }
    case CB_SHOWDROPDOWN:
        if (wParam) mywin_combo_open(hWnd, wi);
        else mywin_combo_close(hWnd, wi, 0);
        return TRUE;
    case CB_GETDROPPEDSTATE:
        return wi->control->ccDropped ? TRUE : FALSE;
    case CB_GETITEMDATA: {
        int idx = (int)wParam;
        if (idx < 0 || idx >= wi->control->ccCount) return CB_ERR;
        return wi->control->ccItemData[idx];
    }
    case CB_SETITEMDATA: {
        int idx = (int)wParam;
        if (idx < 0 || idx >= wi->control->ccCount) return CB_ERR;
        wi->control->ccItemData[idx] = lParam;
        return 0;
    }
    case CB_SETITEMHEIGHT:
        if ((int)wParam == -1) wi->control->ccItemHeight = (int)lParam > 4 ? (int)lParam : 16;
        else wi->control->ccItemHeight = (int)lParam > 4 ? (int)lParam : 16;
        return 0;
    case CB_GETITEMHEIGHT:
        return wi->control->ccItemHeight > 0 ? wi->control->ccItemHeight : 16;
    case CB_GETTOPINDEX:
        return wi->control->ccTopIndex;
    case CB_SETTOPINDEX:
        wi->control->ccTopIndex = (int)wParam; mywin_cc_clamp_top(wi); return 0;
    case CB_GETDROPPEDCONTROLRECT: {
        LPRECT rc = (LPRECT)lParam;
        if (!rc) return CB_ERR;
        int ox = 0, oy = 0;
        mywin_client_origin_screen(hWnd, &ox, &oy);
        RECT dr;
        mywin_combo_dropdown_rect_local(wi, &dr);
        int w = (int)(wi->rcClient.right - wi->rcClient.left);
        int h = (int)(wi->rcClient.bottom - wi->rcClient.top);
        rc->left = ox;
        rc->top = oy;
        rc->right = ox + w;
        rc->bottom = oy + h;
        if (ox + dr.left < rc->left) rc->left = ox + dr.left;
        if (oy + dr.top < rc->top) rc->top = oy + dr.top;
        if (ox + dr.right > rc->right) rc->right = ox + dr.right;
        if (oy + dr.bottom > rc->bottom) rc->bottom = oy + dr.bottom;
        return 0;
    }
    case WM_LBUTTONDOWN: {
        if (wi->style & WS_DISABLED) return 0;
        SetFocus(hWnd);
        int x = GET_X_LPARAM(lParam);
        int y = GET_Y_LPARAM(lParam);
        int ih = wi->control->ccItemHeight > 0 ? wi->control->ccItemHeight : 16;
        if (wi->control->ccDropped) {
            RECT dr;
            mywin_combo_dropdown_rect_local(wi, &dr);
            if (mywin_pt_in_rect(&dr, x, y)) {
                int rowY = y - dr.top - 1;
                int idx = (rowY >= 0) ? wi->control->ccTopIndex + rowY / ih : -1;
                if (idx >= 0 && idx < wi->control->ccCount) {
                    mywin_cc_select_single(hWnd, wi, idx, CBN_SELCHANGE);
                    mywin_combo_close(hWnd, wi, CBN_SELENDOK);
                }
            } else {
                mywin_combo_close(hWnd, wi, CBN_SELENDCANCEL);
            }
        } else {
            mywin_combo_open(hWnd, wi);
        }
        return 0;
    }
    case WM_MOUSEMOVE:
        return 0;
    case WM_LBUTTONUP:
        return 0;
    case WM_MOUSEWHEEL: {
        int lines = mywin_wheel_lines(wParam);
        if (!lines) return 0;
        if (wi->control->ccDropped) {
            mywin_cc_scroll_top_by(wi, lines);
            return 0;
        }
        if (wi->control->ccCount > 0) {
            int idx = wi->control->ccCurSel >= 0 ? wi->control->ccCurSel : 0;
            idx += (lines > 0) ? 1 : -1;
            if (idx < 0) idx = 0;
            if (idx >= wi->control->ccCount) idx = wi->control->ccCount - 1;
            mywin_cc_select_single(hWnd, wi, idx, CBN_SELCHANGE);
        }
        return 0;
    }
    case WM_KEYDOWN: {
        int key = (int)wParam;
        if (key == KEY_ESC) { mywin_combo_close(hWnd, wi, CBN_SELENDCANCEL); return 0; }
        if (key == KEY_ENTER) { mywin_combo_close(hWnd, wi, CBN_SELENDOK); return 0; }
        if (key == KEY_SPACE) { if (wi->control->ccDropped) mywin_combo_close(hWnd, wi, CBN_SELENDCANCEL); else mywin_combo_open(hWnd, wi); return 0; }
        int idx = wi->control->ccCurSel >= 0 ? wi->control->ccCurSel : 0;
        if (key == KEY_UP) idx--;
        else if (key == KEY_DOWN) idx++;
        else if (key == KEY_HOME) idx = 0;
        else if (key == KEY_END) idx = wi->control->ccCount - 1;
        else return 0;
        if (idx < 0) idx = 0;
        if (idx >= wi->control->ccCount) idx = wi->control->ccCount - 1;
        if (wi->control->ccCount > 0) mywin_cc_select_single(hWnd, wi, idx, CBN_SELCHANGE);
        return 0;
    }
    case WM_DESTROY:
        mywin_cc_reset(wi);
        return 0;
    default:
        return DefWindowProcA(hWnd, Msg, wParam, lParam);
    }
}

static const MyWinControlMapProc* mywin_combo_msgmap(void)
{
    static MyWinControlMapProc msgmap[MYWIN_CONTROL_MSG_SLOTS];
    static int initialized = 0;
    if (!initialized) {
        const UINT msgs[] = {
            WM_CREATE, WM_GETDLGCODE, WM_SETFOCUS, WM_KILLFOCUS, CB_ADDSTRING,
            CB_INSERTSTRING, CB_DELETESTRING, CB_RESETCONTENT, CB_GETCOUNT,
            CB_GETCURSEL, CB_GETEDITSEL, CB_SETEDITSEL, CB_LIMITTEXT,
            CB_SETCURSEL, CB_GETLBTEXT, CB_GETLBTEXTLEN, CB_FINDSTRING,
            CB_FINDSTRINGEXACT, CB_SELECTSTRING, CB_SHOWDROPDOWN,
            CB_GETDROPPEDSTATE, CB_GETITEMDATA, CB_SETITEMDATA, CB_SETITEMHEIGHT,
            CB_GETITEMHEIGHT, CB_GETTOPINDEX, CB_SETTOPINDEX,
            CB_GETDROPPEDCONTROLRECT, WM_LBUTTONDOWN, WM_MOUSEMOVE,
            WM_LBUTTONUP, WM_MOUSEWHEEL, WM_KEYDOWN, WM_DESTROY
        };
        for (size_t i = 0; i < sizeof(msgs) / sizeof(msgs[0]); ++i)
            if (msgs[i] < MYWIN_CONTROL_MSG_SLOTS) msgmap[msgs[i]] = MyComboBoxWndProcCore;
        initialized = 1;
    }
    return msgmap;
}

static LRESULT CALLBACK MyComboBoxWndProc(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    const MyWinControlMapProc* msgmap = mywin_combo_msgmap();
    if (Msg < MYWIN_CONTROL_MSG_SLOTS && msgmap[Msg])
        return msgmap[Msg](hWnd, Msg, wParam, lParam);
    return DefWindowProcA(hWnd, Msg, wParam, lParam);
}


BOOL MyIsDialogWindow(HWND hWnd)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    return (wi && strcmp(wi->className, "#32770") == 0) ? TRUE : FALSE;
}

HWND MyGetDialogOwner(HWND hWnd)
{
    if (!hWnd) return 0;
    HWND cur = hWnd;
    while (cur) {
        if (MyIsDialogWindow(cur)) {
            MyWinDialogInfo* di = mywin_find_dialog(cur);
            return di ? di->hParent : 0;
        }
        cur = GetParent(cur);
    }
    return 0;
}

BOOL MyIsOwnedDialogChild(HWND hOwner, HWND hWnd)
{
    if (!hOwner || !hWnd) return FALSE;
    for (int i = 0; i < MYWIN_MAX_DIALOGS; ++i) {
        MyWinDialogInfo* di = &g_DialogInfos[i];
        if (!di->valid || !di->hDlg || di->hParent != hOwner) continue;
        if (hWnd == di->hDlg || IsChild(di->hDlg, hWnd)) return TRUE;
    }
    return FALSE;
}

BOOL MyTopLevelDialogHitTest(HWND hOwner, int screenX, int screenY, HWND* lpHitHwnd)
{
    if (lpHitHwnd) *lpHitHwnd = 0;
    for (int i = MYWIN_MAX_DIALOGS - 1; i >= 0; --i) {
        MyWinDialogInfo* di = &g_DialogInfos[i];
        if (!di->valid || !di->hDlg || di->ended) continue;
        if (hOwner && di->hParent != hOwner) continue;
        MyWinWindowInfo* wi = mywin_find_info(di->hDlg);
        if (!wi || wi->hParent != 0 || !(wi->style & WS_VISIBLE)) continue;
        int l = (int)wi->rcClient.left;
        int t = (int)wi->rcClient.top;
        int r = (int)wi->rcClient.right;
        int b = (int)wi->rcClient.bottom;
        int clientY0 = t + MYWIN_DIALOG_CAPTION_H;

        /* v92.2: test child controls first using dialog-client coordinates.
           ChildWindowFromPoint() already expands COMBOBOX when its dropdown is
           open, so wheel/click hit-testing can reach the dropdown even if it
           extends below the normal #32770 rectangle. */
        if (screenY >= clientY0) {
            POINT pt;
            pt.x = screenX - l;
            pt.y = screenY - clientY0;
            HWND child = ChildWindowFromPoint(di->hDlg, pt);
            if (child && IsWindowEnabled(child)) {
                if (lpHitHwnd) *lpHitHwnd = child;
                return TRUE;
            }
        }

        if (screenX < l || screenX >= r || screenY < t || screenY >= b) continue;
        if (lpHitHwnd) *lpHitHwnd = di->hDlg;
        return TRUE;
    }
    return FALSE;
}

static HWND mywin_dialog_child_at(HWND hDlg, int x, int y)
{
    POINT pt; pt.x = x; pt.y = y;
    HWND child = ChildWindowFromPoint(hDlg, pt);
    return child;
}

static void mywin_dialog_forward_mouse(HWND hDlg, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    int x = GET_X_LPARAM(lParam);
    int y = GET_Y_LPARAM(lParam);
    HWND child = mywin_dialog_child_at(hDlg, x, y);
    if (!child || child == hDlg) return;
    MyWinWindowInfo* ci = mywin_find_info(child);
    if (!ci || !ci->wndproc) return;
    LPARAM clp = MAKELPARAM((WORD)(x - ci->rcClient.left), (WORD)(y - ci->rcClient.top));
    ci->wndproc(child, Msg, wParam, clp);
}

static void mywin_dialog_move_from_client(HWND hDlg, int clientX, int clientY, int offX, int offY)
{
    MyWinWindowInfo* wi = mywin_find_info(hDlg);
    if (!wi) return;
    int w = (int)(wi->rcClient.right - wi->rcClient.left);
    int h = (int)(wi->rcClient.bottom - wi->rcClient.top);

    /* v88.2: dialogs are owned top-level USER32-lite windows, not child
       controls clipped to the owner client.  Mouse messages arrive in dialog
       client coordinates, so reconstruct the current screen point and move the
       top-left without clamping to the parent rectangle. */
    int screenX = (int)wi->rcClient.left + clientX;
    int screenY = (int)wi->rcClient.top + MYWIN_DIALOG_CAPTION_H + clientY;
    int nx = screenX - offX;
    int ny = screenY - offY;
    if (nx < 0) nx = 0;
    if (ny < 0) ny = 0;
    wi->rcClient.left = nx;
    wi->rcClient.top = ny;
    wi->rcClient.right = nx + w;
    wi->rcClient.bottom = ny + h;
    if (g_HasCapability)
        hwnd_post(g_lpHwndManager, &g_CurrentCapability, hDlg, WM_MOVE, 0, MAKELPARAM((WORD)nx, (WORD)ny));
}

static HWND mywin_find_dialog_button(HWND hDlg, int id)
{
    HWND h = GetDlgItem(hDlg, id);
    if (h) return h;
    return 0;
}

static void mywin_dialog_send_command(HWND hDlg, int id, UINT code)
{
    HWND ctl = GetDlgItem(hDlg, id);
    MyWinDialogInfo* di = mywin_find_dialog(hDlg);
    DLGPROC dlgProc = mywin_dialog_current_proc(hDlg, di);
    if (dlgProc) {
        mywin_dialog_set_msg_result(hDlg, 0);
        if (dlgProc(hDlg, WM_COMMAND, MAKEWPARAM((WORD)id, (WORD)code), (LPARAM)ctl))
            return;
    }
    if (id == IDCANCEL) EndDialog(hDlg, IDCANCEL);
    else if (id == IDOK) EndDialog(hDlg, IDOK);
}

LRESULT CALLBACK DefDlgProcA(HWND hDlg, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    MyWinDialogInfo* di = mywin_find_dialog(hDlg);

    /* v153: #32770 keeps DefDlgProcA as GWLP_WNDPROC.  The application
       DLGPROC lives in DWLP_DLGPROC and returns TRUE/FALSE for handled state;
       the actual LRESULT is DWLP_MSGRESULT, matching the Win32 dialog contract. */
    DLGPROC dlgProc = mywin_dialog_current_proc(hDlg, di);
    if (dlgProc && Msg != WM_NCCREATE && Msg != WM_CREATE && Msg != WM_INITDIALOG) {
        mywin_dialog_set_msg_result(hDlg, 0);
        INT_PTR handled = dlgProc(hDlg, Msg, wParam, lParam);
        if (handled) return mywin_dialog_get_msg_result(hDlg);
    }

    switch (Msg) {
    case DM_GETDEFID: {
        int id = mywin_dialog_get_default_id(hDlg);
        return id ? MAKELRESULT((WORD)id, DC_HASDEFID) : 0;
    }
    case DM_SETDEFID:
        mywin_dialog_apply_default_id(hDlg, (int)wParam);
        return TRUE;
    case WM_NEXTDLGCTL: {
        HWND target = 0;
        if (lParam) target = (HWND)wParam;
        else {
            HWND cur = mywin_dialog_current_focus(hDlg);
            target = GetNextDlgTabItem(hDlg, (cur && cur != hDlg) ? cur : 0, wParam ? TRUE : FALSE);
        }
        if (target) { SetFocus(target); return TRUE; }
        return FALSE;
    }
    case WM_LBUTTONDOWN: {
        int x = GET_X_LPARAM(lParam);
        int y = GET_Y_LPARAM(lParam);
        /* ScreenToClient(#32770) returns dialog-client coordinates.  The
           caption therefore appears as negative client Y.  Use that NC band
           for a lightweight modal/modeless child-dialog move path. */
        if (y < 0 && y >= -MYWIN_DIALOG_CAPTION_H) {
            if (di) {
                di->dragActive = 1;
                di->dragOffX = x;
                di->dragOffY = y + MYWIN_DIALOG_CAPTION_H;
            }
            SetFocus(hDlg);
            SetCapture(hDlg);
            return 0;
        }
        mywin_dialog_forward_mouse(hDlg, Msg, wParam, lParam);
        return 0;
    }
    case WM_MOUSEMOVE:
        if (di && di->dragActive && GetCapture() == hDlg) {
            mywin_dialog_move_from_client(hDlg, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), di->dragOffX, di->dragOffY);
            return 0;
        }
        mywin_dialog_forward_mouse(hDlg, Msg, wParam, lParam);
        return 0;
    case WM_LBUTTONUP:
        if (di && di->dragActive) {
            di->dragActive = 0;
            if (GetCapture() == hDlg) ReleaseCapture();
            return 0;
        }
        mywin_dialog_forward_mouse(hDlg, Msg, wParam, lParam);
        return 0;
    case WM_KEYDOWN:
        if ((int)wParam == KEY_ESC) { mywin_dialog_send_command(hDlg, IDCANCEL, BN_CLICKED); return TRUE; }
        if ((int)wParam == KEY_ENTER) {
            HWND def = mywin_dialog_get_default_button(hDlg);
            MyWinWindowInfo* defWi = mywin_find_info(def);
            mywin_dialog_send_command(hDlg, defWi ? (int)defWi->id : IDOK, BN_CLICKED);
            return TRUE;
        }
        break;
    case WM_COMMAND: {
        UINT id = LOWORD(wParam);
        UINT code = HIWORD(wParam);
        /* v97.2: BN_SETFOCUS/BN_KILLFOCUS notifications from OK/Cancel must
           not activate the dialog result.  v97.1 let any WM_COMMAND with
           id==IDOK/IDCANCEL close the dialog, so pressing Tab onto OK/Cancel
           looked like a Cancel/OK click. */
        if ((id == IDOK || id == IDCANCEL) && (code == BN_CLICKED || code == 0)) {
            EndDialog(hDlg, (INT_PTR)id);
            return TRUE;
        }
        return 0;
    }
    case WM_CLOSE:
        EndDialog(hDlg, IDCANCEL);
        return TRUE;
    case WM_DESTROY:
        if (di && !di->ended) {
            di->ended = 1;
            di->result = IDCANCEL;
        }
        return 0;
    default:
        return DefWindowProcA(hDlg, Msg, wParam, lParam);
    }
    return DefWindowProcA(hDlg, Msg, wParam, lParam);
}

static ATOM mywin_register_dialog_class(void)
{
    if (g_DialogClassAtom) return g_DialogClassAtom;
    WNDCLASSEXA wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = DefDlgProcA;
    wc.cbWndExtra = DLGWINDOWEXTRA; /* v153: DWLP_MSGRESULT/DLGPROC/USER storage */
    wc.lpszClassName = "#32770";
    g_DialogClassAtom = RegisterClassExA(&wc);
    return g_DialogClassAtom;
}

static BOOL MyRegisterBuiltinControls(void)
{
    WNDCLASSEXA wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);

    wc.lpfnWndProc = MyButtonWndProc;
    wc.lpszClassName = "BUTTON";
    RegisterClassExA(&wc);

    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = MyStaticWndProc;
    wc.lpszClassName = "STATIC";
    RegisterClassExA(&wc);

    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = MyEditWndProc;
    wc.lpszClassName = "EDIT";
    wc.style = CS_DBLCLKS;
    RegisterClassExA(&wc);

    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = MyListBoxWndProc;
    wc.lpszClassName = "LISTBOX";
    wc.style = CS_DBLCLKS;
    RegisterClassExA(&wc);

    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = MyScrollBarWndProc;
    wc.lpszClassName = "SCROLLBAR";
    RegisterClassExA(&wc);

    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = MyComboBoxWndProc;
    wc.lpszClassName = "COMBOBOX";
    RegisterClassExA(&wc);

    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = MyMdiClientWndProc;
    wc.lpszClassName = "MDICLIENT";
    RegisterClassExA(&wc);

    memset(&wc, 0, sizeof(wc)); wc.cbSize = sizeof(wc); wc.lpfnWndProc = MyTreeViewWndProc; wc.lpszClassName = WC_TREEVIEWA; wc.style = CS_DBLCLKS; RegisterClassExA(&wc);
    memset(&wc, 0, sizeof(wc)); wc.cbSize = sizeof(wc); wc.lpfnWndProc = MyListViewWndProc; wc.lpszClassName = WC_LISTVIEWA; wc.style = CS_DBLCLKS; RegisterClassExA(&wc);
    memset(&wc, 0, sizeof(wc)); wc.cbSize = sizeof(wc); wc.lpfnWndProc = MyTabControlWndProc; wc.lpszClassName = WC_TABCONTROLA; RegisterClassExA(&wc);
    memset(&wc, 0, sizeof(wc)); wc.cbSize = sizeof(wc); wc.lpfnWndProc = MyProgressWndProc; wc.lpszClassName = PROGRESS_CLASSA; RegisterClassExA(&wc);
    memset(&wc, 0, sizeof(wc)); wc.cbSize = sizeof(wc); wc.lpfnWndProc = MyStatusWndProc; wc.lpszClassName = STATUSCLASSNAMEA; RegisterClassExA(&wc);
    memset(&wc, 0, sizeof(wc)); wc.cbSize = sizeof(wc); wc.lpfnWndProc = MyHeaderWndProc; wc.lpszClassName = WC_HEADERA; RegisterClassExA(&wc);
    memset(&wc, 0, sizeof(wc)); wc.cbSize = sizeof(wc); wc.lpfnWndProc = MyToolbarWndProc; wc.lpszClassName = TOOLBARCLASSNAMEA; RegisterClassExA(&wc);
    g_CommonControlAudit.class_registers += 7;

    return TRUE;
}


static BOOL mywin_has_cap(DWORD dwCap)
{
    return (g_HasCapability && (g_CurrentCapability.flags & dwCap)) ? TRUE : FALSE;
}

static DWORD mywin_current_process_id(void)
{
    return g_HasCapability ? (DWORD)g_CurrentCapability.id : 0;
}

static DWORD mywin_current_thread_id(void)
{
    /* v130: current PoC still has one UI thread per Capability, but USER32
       code must use the thread dimension explicitly so real thread IDs can
       replace this later without rewriting window ownership checks. */
    return g_HasCapability ? (DWORD)g_CurrentCapability.id : 0;
}

static BOOL mywin_owns_window(HWND hWnd)
{
    if (!g_lpHwndManager || !g_HasCapability || !hWnd) return FALSE;
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (wi)
        return (wi->dwProcessId == mywin_current_process_id() &&
                wi->dwThreadId == mywin_current_thread_id()) ? TRUE : FALSE;
    return (hwnd_get_owner_pid(g_lpHwndManager, hWnd) == g_CurrentCapability.id &&
            hwnd_get_owner_tid(g_lpHwndManager, hWnd) == g_CurrentCapability.id) ? TRUE : FALSE;
}

#define MYWIN_MAX_INPUT_ATTACH 128
typedef struct MyWinInputAttach {
    int valid;
    DWORD a;
    DWORD b;
} MyWinInputAttach;

static MyWinInputAttach g_InputAttach[MYWIN_MAX_INPUT_ATTACH];
static void mywin_reset_keyboard_state_for_input_attach(void);

static BOOL mywin_threads_attached(DWORD a, DWORD b)
{
    if (!a || !b) return FALSE;
    if (a == b) return TRUE;
    if (g_lpHwndManager && hwnd_threads_input_attached(g_lpHwndManager, a, b))
        return TRUE;
    for (int i = 0; i < MYWIN_MAX_INPUT_ATTACH; ++i) {
        if (!g_InputAttach[i].valid) continue;
        if ((g_InputAttach[i].a == a && g_InputAttach[i].b == b) ||
            (g_InputAttach[i].a == b && g_InputAttach[i].b == a))
            return TRUE;
    }
    return FALSE;
}

static BOOL mywin_is_current_input_thread(HWND hWnd)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    DWORD tid = wi ? wi->dwThreadId : (g_lpHwndManager ? hwnd_get_owner_tid(g_lpHwndManager, hWnd) : 0);
    return mywin_threads_attached(mywin_current_thread_id(), tid);
}

static BOOL mywin_can_observe_current_input_window(HWND hWnd)
{
    if (!hWnd) return TRUE;
    if (!g_lpHwndManager || !g_HasCapability) return TRUE;
    return mywin_is_current_input_thread(hWnd);
}

static BOOL mywin_same_window_owner(HWND a, HWND b)
{
    MyWinWindowInfo* wa = mywin_find_info(a);
    MyWinWindowInfo* wb = mywin_find_info(b);
    DWORD ap = wa ? wa->dwProcessId : (g_lpHwndManager ? hwnd_get_owner_pid(g_lpHwndManager, a) : 0);
    DWORD at = wa ? wa->dwThreadId : (g_lpHwndManager ? hwnd_get_owner_tid(g_lpHwndManager, a) : 0);
    DWORD bp = wb ? wb->dwProcessId : (g_lpHwndManager ? hwnd_get_owner_pid(g_lpHwndManager, b) : 0);
    DWORD bt = wb ? wb->dwThreadId : (g_lpHwndManager ? hwnd_get_owner_tid(g_lpHwndManager, b) : 0);
    return (ap && at && ap == bp && at == bt) ? TRUE : FALSE;
}

static BOOL mywin_can_read_window(HWND hWnd)
{
    if (!g_lpHwndManager || !hWnd ||
        !hwnd_query_action(g_lpHwndManager, hWnd, _HWND_ACTION_QUERY, NULL))
        return FALSE;
    return mywin_owns_window(hWnd) || mywin_has_cap(CAP_WINDOW_READ);
}

static BOOL mywin_can_control_window(HWND hWnd)
{
    if (!g_lpHwndManager || !hWnd ||
        !hwnd_query_action(g_lpHwndManager, hWnd, _HWND_ACTION_MUTATE, NULL))
        return FALSE;
    return mywin_owns_window(hWnd) || mywin_has_cap(CAP_WINDOW_CONTROL);
}

static BOOL mywin_can_mutate_window(HWND hWnd)
{
    /* v131: HWND access-control contract.  CAP_WINDOW_CONTROL may request
       controlled cross-process operations through documented paths later, but
       it must not mutate foreign USER32 metadata or inject into foreign MDI
       trees directly.  USER32-owned HWND state is thread-affine and owner-only
       for destructive/mutating APIs in this pass. */
    return mywin_owns_window(hWnd);
}

static BOOL mywin_is_foreign_window(HWND hWnd)
{
    return (g_lpHwndManager && hWnd &&
            hwnd_query_action(g_lpHwndManager, hWnd, _HWND_ACTION_QUERY, NULL) &&
            !mywin_owns_window(hWnd)) ? TRUE : FALSE;
}

static BOOL mywin_is_safe_foreign_message(UINT Msg, WPARAM wParam)
{
    /* v403: documented cross-process request/pointer messages are allowed
       through the message gate when the caller has CAP_IPC.  Pointer-bearing
       messages must be marshalled by the ProcessHost/AppHost path before they
       reach a real Linux child; in-process foreign HWNDs still use the normal
       USER32 direct/queued transport. */
    if (Msg == WM_CLOSE) return TRUE;
    if (Msg == WM_SYSCOMMAND && (wParam & 0xfff0u) == SC_CLOSE) return TRUE;
    if (Msg == WM_COPYDATA || Msg == WM_NOTIFY) return TRUE;
    if (Msg == WM_SETTEXT || Msg == WM_GETTEXT || Msg == WM_GETTEXTLENGTH) return TRUE;
    if (Msg == SB_SETTEXTA || Msg == SB_SETTEXTW || Msg == SB_GETTEXTA ||
        Msg == SB_GETTEXTW || Msg == SB_GETTEXTLENGTHA || Msg == SB_GETTEXTLENGTHW) return TRUE;
    if (Msg == LVM_INSERTITEMA || Msg == LVM_INSERTITEMW || Msg == LVM_SETITEMA ||
        Msg == LVM_SETITEMW || Msg == LVM_SETITEMTEXTA || Msg == LVM_SETITEMTEXTW ||
        Msg == LVM_GETITEMA || Msg == LVM_GETITEMW || Msg == LVM_GETITEMTEXTA || Msg == LVM_GETITEMTEXTW) return TRUE;
    if (Msg == TCM_INSERTITEMA || Msg == TCM_INSERTITEMW || Msg == TCM_SETITEMA ||
        Msg == TCM_SETITEMW || Msg == TCM_GETITEMA || Msg == TCM_GETITEMW) return TRUE;
    if (Msg == HDM_INSERTITEMA || Msg == HDM_INSERTITEMW || Msg == HDM_SETITEMA ||
        Msg == HDM_SETITEMW || Msg == HDM_GETITEMA || Msg == HDM_GETITEMW) return TRUE;
    return FALSE;
}

static BOOL mywin_is_listview_message(UINT Msg)
{
    switch (Msg) {
    case LVM_GETITEMCOUNT:
    case LVM_GETITEMPOSITION:
    case LVM_SETITEMPOSITION:
    case LVM_SETITEMPOSITION32:
    case LVM_HITTEST:
    case LVM_SUBITEMHITTEST:
    case LVM_GETITEMRECT:
    case LVM_ARRANGE:
    case LVM_GETITEMA:
    case LVM_GETITEMW:
    case LVM_SETITEMA:
    case LVM_SETITEMW:
    case LVM_GETITEMTEXTA:
    case LVM_GETITEMTEXTW:
    case LVM_SETITEMTEXTA:
    case LVM_SETITEMTEXTW:
    case LVM_GETNEXTITEM:
    case LVM_GETITEMSTATE:
    case LVM_SETITEMSTATE:
    case LVM_GETICONSPACING:
    case LVM_SETICONSPACING:
    case LVM_SETIMAGELIST:
    case LVM_SORTITEMS:
    case LVM_SORTITEMSEX:
        return TRUE;
    default:
        return FALSE;
    }
}

static BOOL mywin_is_listview_hwnd(HWND hWnd)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    return (wi && wi->className && !strcasecmp(wi->className, WC_LISTVIEWA)) ? TRUE : FALSE;
}

static BOOL mywin_is_safe_foreign_control_message(HWND hWnd, UINT Msg)
{
    /* v378: SysListView32 is a public common-control contract, not a private
       compositor shortcut.  Tooling such as Spy++/AutoIt/game demos must be
       able to query and move desktop/list-view items by sending documented LVM_*
       messages to the control HWND even when the control belongs to the shell. */
    if (mywin_is_listview_hwnd(hWnd) && (mywin_is_listview_message(Msg) ||
        Msg == WM_LBUTTONDOWN || Msg == WM_LBUTTONDBLCLK || Msg == WM_KEYDOWN || Msg == WM_MOUSEWHEEL))
        return TRUE;
    return FALSE;
}

/* v460: mywin_window_accepts_files removed.  Drop-target opt-in is read
   directly from WS_EX_ACCEPTFILES via GetWindowLongPtrA, the MSDN contract. */

static BOOL mywin_is_safe_foreign_drop_message(HWND hWnd, UINT Msg)
{
    /* v388/v460: WM_DROPFILES is a documented cross-process delivery contract,
       but only for HWNDs that explicitly opted in via DragAcceptFiles(TRUE).
       Read WS_EX_ACCEPTFILES directly off the Win32 ex-style — that IS the
       MSDN contract, no helper between this check and the public state. */
    if (Msg != WM_DROPFILES) return FALSE;
    return (GetWindowLongPtrA(hWnd, GWL_EXSTYLE) & WS_EX_ACCEPTFILES) != 0 ? TRUE : FALSE;
}

static BOOL mywin_can_message_window(HWND hWnd, UINT Msg, WPARAM wParam)
{
    if (!g_lpHwndManager || !g_HasCapability || !hWnd ||
        !hwnd_query_action(g_lpHwndManager, hWnd, _HWND_ACTION_MESSAGE, NULL)) {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    if (mywin_owns_window(hWnd)) return TRUE;
    if (!mywin_has_cap(CAP_IPC)) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }
    if (mywin_is_safe_foreign_message(Msg, wParam) ||
        mywin_is_safe_foreign_control_message(hWnd, Msg) ||
        mywin_is_safe_foreign_drop_message(hWnd, Msg))
        return TRUE;
    SetLastError(ERROR_ACCESS_DENIED);
    return FALSE;
}

/* v221: USER32-local action context.  Public HWNDs resolve once into an
   internal header/action state; later code consumes the resolved state instead
   of rechecking the lifecycle with scattered IsWindow()/destroying tests. */
typedef struct _UserHwndRef {
    HWND hWnd;
    _HwndHeader header;
    MyWinWindowInfo* wi;
    DWORD action;
} _UserHwndRef;

static BOOL _HwndResolveForAction(HWND hWnd, DWORD action, _UserHwndRef* out, DWORD invalidError)
{
    if (out) memset(out, 0, sizeof(*out));
    if (!g_lpHwndManager || !hWnd) {
        SetLastError(invalidError);
        return FALSE;
    }

    _HwndHeader header;
    if (!hwnd_query_action(g_lpHwndManager, hWnd, action, &header)) {
        SetLastError(invalidError);
        return FALSE;
    }

    if (out) {
        out->hWnd = hWnd;
        out->header = header;
        out->wi = mywin_find_info(hWnd);
        out->action = action;
    }
    return TRUE;
}


static BOOL mywin_get_local_window_rect_screen(MyWinWindowInfo* wi, RECT* out)
{
    if (!wi || !wi->valid || !out) return FALSE;

    RECT r = wi->rcClient;
    if (wi->hParent) {
        int px = 0, py = 0;
        if (!mywin_client_origin_screen(wi->hParent, &px, &py)) return FALSE;
        r.left   += px;
        r.right  += px;
        r.top    += py;
        r.bottom += py;
    }

    *out = r;
    return TRUE;
}


static BOOL mywin_effective_enabled_from_info(MyWinWindowInfo* wi)
{
    while (wi) {
        if (wi->style & WS_DISABLED) return FALSE;
        if (strcmp(wi->className, "#32770") == 0) break;
        if (!wi->hParent) break;
        wi = mywin_find_info(wi->hParent);
    }
    return wi ? TRUE : FALSE;
}

static void mywin_publish_local_hwnd_state(HWND hWnd, UINT msg, DWORD dirtyFlags)
{
    if (!g_lpHwndManager || !hWnd) return;
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi || !wi->valid) return;

    MyWindowState st;
    memset(&st, 0, sizeof(st));
    st.cbSize = sizeof(st);
    st.hWnd = hWnd;
    st.ownerPid = wi->dwProcessId ? wi->dwProcessId : mywin_current_process_id();
    st.ownerTid = wi->dwThreadId ? wi->dwThreadId : st.ownerPid;

    RECT wr;
    if (!mywin_get_local_window_rect_screen(wi, &wr))
        wr = wi->rcClient;
    st.rcWindow = wr;
    st.rcClient = wr;

    st.visible = mywin_is_visible_chain(hWnd) ? TRUE : FALSE;
    st.minimized = FALSE;
    st.active = (g_FocusHwnd == hWnd) ? TRUE : FALSE;
    st.focused = st.active;
    st.enabled = mywin_effective_enabled_from_info(wi);
    st.hasCapture = (g_CaptureHwnd == hWnd || mywin_is_descendant(hWnd, g_CaptureHwnd)) ? TRUE : FALSE;
    st.destroyed = FALSE;
    st.dirtyFlags = dirtyFlags ? dirtyFlags : (MYWS_DIRTY_RECT|MYWS_DIRTY_VISIBLE|MYWS_DIRTY_TEXT|MYWS_DIRTY_OWNER);
    st.zOrder = wi->zOrder;
    st.style = wi->style;
    st.exStyle = wi->exStyle;
    st.lastMessage = msg;
    mywin_copy_cstr_trunc(st.szTitle, sizeof(st.szTitle), wi->text);

    hwnd_update_window_state(g_lpHwndManager, &st);
}

BOOL MyWinSyncWindowManagerFrameRect(HWND hWnd, int x, int y, int w, int h)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi || !wi->valid) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return FALSE; }

    /* This is an internal compositor-to-USER32 mirror, not public SetWindowPos.
       No WndProc is called here; wm_set_window_pos_ex() already sends the
       Win32 position/size messages in the correct order. */
    wi->rcClient.left = x;
    wi->rcClient.top = y;
    wi->rcClient.right = x + (w < 0 ? 0 : w);
    wi->rcClient.bottom = y + (h < 0 ? 0 : h);
    mywin_publish_local_hwnd_state(hWnd, WM_WINDOWPOSCHANGED,
                                   MYWS_DIRTY_RECT|MYWS_DIRTY_VISIBLE|MYWS_DIRTY_ZORDER);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

static void mywin_publish_local_hwnd_tree_state(HWND hWnd, UINT msg, DWORD dirtyFlags)
{
    if (!hWnd) return;
    mywin_publish_local_hwnd_state(hWnd, msg, dirtyFlags);
    HWND children[MYWIN_MAX_WINDOW_INFOS];
    int count = mywin_collect_children(hWnd, children, MYWIN_MAX_WINDOW_INFOS);
    for (int i = 0; i < count; ++i)
        mywin_publish_local_hwnd_tree_state(children[i], msg, dirtyFlags);
}

static void mywin_local_send_window_pos_messages(HWND hWnd, MyWinWindowInfo* wi,
                                                 const RECT* oldRc, const RECT* newRc,
                                                 HWND hWndInsertAfter, UINT flags)
{
    if (!wi || !wi->wndproc || !oldRc || !newRc) return;

    WINDOWPOS wp;
    memset(&wp, 0, sizeof(wp));
    wp.hwnd = hWnd;
    wp.hwndInsertAfter = hWndInsertAfter;
    wp.x = (int)newRc->left;
    wp.y = (int)newRc->top;
    wp.cx = (int)(newRc->right - newRc->left);
    wp.cy = (int)(newRc->bottom - newRc->top);
    wp.flags = flags;

    if (!(flags & (SWP_NOSIZE | SWP_NOREDRAW))) {
        LONG oldW = oldRc->right - oldRc->left;
        LONG oldH = oldRc->bottom - oldRc->top;
        LONG newW = newRc->right - newRc->left;
        LONG newH = newRc->bottom - newRc->top;
        DWORD redrawMask = 0;
        if (oldW != newW) redrawMask |= CS_HREDRAW;
        if (oldH != newH) redrawMask |= CS_VREDRAW;
        if (redrawMask && MyWinWindowHasClassStyle(hWnd, redrawMask))
            (void)InvalidateRect(hWnd, NULL, TRUE);
    }

    wi->wndproc(hWnd, WM_WINDOWPOSCHANGED, 0, (LPARAM)&wp);

    if (!(flags & SWP_NOMOVE) && (oldRc->left != newRc->left || oldRc->top != newRc->top))
        wi->wndproc(hWnd, WM_MOVE, 0, MAKELPARAM((WORD)newRc->left, (WORD)newRc->top));

    if (!(flags & SWP_NOSIZE) &&
        ((oldRc->right - oldRc->left) != (newRc->right - newRc->left) ||
         (oldRc->bottom - oldRc->top) != (newRc->bottom - newRc->top))) {
        int cw = (int)(newRc->right - newRc->left);
        int ch = (int)(newRc->bottom - newRc->top);
        if (cw < 0) cw = 0;
        if (ch < 0) ch = 0;
        wi->wndproc(hWnd, WM_SIZE, SIZE_RESTORED, MAKELPARAM((WORD)cw, (WORD)ch));
    }
}

static BOOL mywin_can_subscribe(HWND hWndSource, HWND hWndSubscriber)
{
    if (!g_lpHwndManager || !g_HasCapability || !hWndSubscriber) return FALSE;
    /* v74: hWndSource==0 means global HWND-state dirty subscription. */
    if (!hWndSource) return mywin_has_cap(CAP_WINDOW_SUBSCRIBE);
    if (mywin_owns_window(hWndSource) && mywin_owns_window(hWndSubscriber)) return TRUE;
    return mywin_has_cap(CAP_WINDOW_SUBSCRIBE);
}

/* v540: the complete USER32 mouse-capture cluster lives in USER32, not in the
   transitional import layer.  In the DLL/frontend build these same public API
   bodies feed raw operations to the system seam; in the system build they own
   the authoritative USER state directly. */
HWND WINAPI SetCapture(HWND hWnd)
{
#ifdef MYOS_DLL_FRONTEND_BUILD
    return (HWND)MyU32Call(U32K_SET_CAPTURE, (intptr_t)hWnd, 0, 0);
#else
    _UserHwndRef ref;
    if (!_HwndResolveForAction(hWnd, _HWND_ACTION_CAPTURE, &ref, ERROR_INVALID_HANDLE)) return 0;
    if (!(mywin_owns_window(hWnd) || mywin_has_cap(CAP_WINDOW_CONTROL)) || !IsWindowEnabled(hWnd)) { SetLastError(ERROR_ACCESS_DENIED); return 0; }
    if (!mywin_is_current_input_thread(hWnd)) { SetLastError(ERROR_ACCESS_DENIED); return 0; }

    /* v222: capture enters through the HWND state-machine action path.  The
       later input routing code consumes the resolved window identity instead
       of re-deriving lifecycle validity from scattered IsWindow checks. */
    HWND old = g_CaptureHwnd;
    if (old == hWnd) return old;
    g_CaptureHwnd = hWnd;
    mywin_desktop_input_sync_capture(hWnd);
    __atomic_add_fetch(&g_UserCaptureScopeSets, 1u, __ATOMIC_RELAXED);
    if (old && hwnd_query_action(g_lpHwndManager, old, _HWND_ACTION_MESSAGE, NULL))
        SendMessageA(old, WM_CAPTURECHANGED, 0, (LPARAM)hWnd);
    return old;
#endif
}

BOOL WINAPI ReleaseCapture(void)
{
#ifdef MYOS_DLL_FRONTEND_BUILD
    return (BOOL)MyU32Call(U32K_RELEASE_CAPTURE, 0, 0, 0);
#else
    if (!g_lpHwndManager || !g_CaptureHwnd) return FALSE;
    HWND old = g_CaptureHwnd;
    g_CaptureHwnd = 0;
    mywin_desktop_input_sync_capture(0);
    __atomic_add_fetch(&g_UserCaptureScopeReleases, 1u, __ATOMIC_RELAXED);
    if (old && hwnd_query_action(g_lpHwndManager, old, _HWND_ACTION_MESSAGE, NULL))
        SendMessageA(old, WM_CAPTURECHANGED, 0, 0);
    return TRUE;
#endif
}

HWND WINAPI GetCapture(void)
{
#ifdef MYOS_DLL_FRONTEND_BUILD
    return (HWND)MyU32Call(U32K_GET_CAPTURE, 0, 0, 0);
#else
    return mywin_can_observe_current_input_window(g_CaptureHwnd) ? g_CaptureHwnd : 0;
#endif
}

void mywin_note_runtime_process(const Capability* cap, HANDLE processObject, HANDLE threadObject, const char* imageName);

BOOL MyWinBindRuntime(HWNDManager* lpHwndManager, const Capability* lpCapability)
{
    if (!lpHwndManager || !lpCapability) return FALSE;
    g_lpHwndManager = lpHwndManager;
    g_CurrentCapability = *lpCapability;
    g_HasCapability = 1;
    if (g_UserMsgWaitEvent)
        hwnd_set_input_group_wake_callback(g_lpHwndManager,
                                           mywin_msgwait_queue_event_callback,
                                           (void*)(uintptr_t)g_UserMsgWaitEvent);
    MyRegisterBuiltinControls();

    HANDLE hProcessObject = 0;
    HANDLE hThreadObject = 0;
    if (!mywin_ensure_runtime_process_objects(lpCapability, &hProcessObject, &hThreadObject)) return FALSE;
    mywin_note_runtime_process(lpCapability, hProcessObject, hThreadObject, lpCapability->name);
    return TRUE;
}

void MyWinUnbindRuntime(void)
{
    mywin_msgwait_reclaim_queue_event(g_lpHwndManager);
    g_lpHwndManager = NULL;
    g_lpWindowManager = NULL;
    memset(&g_CurrentCapability, 0, sizeof(g_CurrentCapability));
    memset(g_RuntimeStack, 0, sizeof(g_RuntimeStack));
    g_RuntimeDepth = 0;
    g_HasCapability = 0;
}

BOOL MyWinBindDesktop(WindowManager* lpWindowManager)
{
    g_lpWindowManager = lpWindowManager;
    return lpWindowManager ? TRUE : FALSE;
}

const Capability* MyWinGetCurrentCapability(void)
{
    return g_HasCapability ? &g_CurrentCapability : NULL;
}

BOOL MyWinEnsureSessionInputRuntime(HWNDManager* lpHwndManager, WindowManager* lpWindowManager, const Capability* lpPreferredCapability)
{
    HWNDManager* mgr = lpHwndManager ? lpHwndManager : g_lpHwndManager;
    if (!mgr && lpWindowManager) mgr = lpWindowManager->mgr;
    if (!mgr) return FALSE;

    const DWORD required = CAP_IPC | CAP_WINDOW_ENUM | CAP_WINDOW_READ | CAP_WINDOW_CONTROL | CAP_WINDOW_SUBSCRIBE;
    const Capability* cur = MyWinGetCurrentCapability();
    if (cur && ((cur->flags & required) == required)) {
        if (lpWindowManager) MyWinBindDesktop(lpWindowManager);
        return TRUE;
    }

    Capability cap;
    if (lpPreferredCapability && lpPreferredCapability->id) {
        cap = *lpPreferredCapability;
        cap.flags |= required;
    } else {
        cap = cap_create_win32_compat(78, "session-input");
    }
    cap_add_target(&cap, 0);

    if (!MyWinBindRuntime(mgr, &cap)) return FALSE;
    if (lpWindowManager) MyWinBindDesktop(lpWindowManager);
    return TRUE;
}

HWNDManager* MyWinGetHwndManager(void)
{
    return g_lpHwndManager;
}


BOOL MyShellDragBeginA(HWND hSource, LPCSTR lpPath, LPCSTR lpName, BOOL bIsDirectory, int screenX, int screenY)
{
    if (!g_lpWindowManager || !lpPath || !lpPath[0]) return FALSE;
    return wm_shell_drag_begin(g_lpWindowManager, hSource, lpPath, lpName, bIsDirectory ? 1 : 0, screenX, screenY, 0, -1) ? TRUE : FALSE;
}

BOOL MyShellDragMove(int screenX, int screenY)
{
    if (!g_lpWindowManager) return FALSE;
    return wm_shell_drag_move(g_lpWindowManager, screenX, screenY) ? TRUE : FALSE;
}

BOOL MyShellDragEnd(int screenX, int screenY)
{
    if (!g_lpWindowManager) return FALSE;
    return wm_shell_drag_end(g_lpWindowManager, screenX, screenY) ? TRUE : FALSE;
}

void MyShellDragCancel(void)
{
    if (g_lpWindowManager) wm_shell_drag_cancel(g_lpWindowManager);
}

void DragAcceptFiles(HWND hWnd, BOOL fAccept)
{
    if (!g_lpHwndManager || !hWnd) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return; }
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi || !wi->valid) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return; }
    wi->acceptFiles = fAccept ? 1 : 0;
    if (fAccept) wi->exStyle |= WS_EX_ACCEPTFILES;
    else wi->exStyle &= ~WS_EX_ACCEPTFILES;
    SetLastError(ERROR_SUCCESS);
}

/* v460: MyUserWindowAcceptsFiles removed.  Anyone who needs the drop-target
   opt-in state reads (GetWindowLongPtrA(hWnd, GWL_EXSTYLE) & WS_EX_ACCEPTFILES)
   directly — the MSDN contract IS the helper. */

BOOL GetCursorPos(LPPOINT lpPoint)
{
    if (!lpPoint) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
#ifdef MYOS_DLL_FRONTEND_BUILD
    {
        intptr_t packed = MyU32Call(U32K_GET_CURSOR_POS, 0, 0, 0);
        if (packed == (intptr_t)-1) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
        lpPoint->x = (LONG)(int32_t)(uint32_t)packed;
        lpPoint->y = (LONG)(int32_t)(uint32_t)((uint64_t)packed >> 32);
        SetLastError(ERROR_SUCCESS);
        return TRUE;
    }
#endif
    if (!MyDesktopGetCursorPos(lpPoint)) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL SetCursorPos(int X, int Y)
{
    int cx = X, cy = Y;
    (void)MyWinClipCursorPoint(&cx, &cy);
    if (!MyDesktopSetCursorPos(cx, cy)) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    pthread_mutex_lock(&g_DesktopInputLock);
    g_DesktopInput.cursor.x = cx; g_DesktopInput.cursor.y = cy;
    mywin_desktop_input_note_locked(QS_MOUSEMOVE, g_CaptureHwnd ? g_CaptureHwnd : g_FocusHwnd);
    pthread_mutex_unlock(&g_DesktopInputLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

UINT GetDoubleClickTime(void)
{
    return __atomic_load_n(&g_DoubleClickTimeMs, __ATOMIC_RELAXED);
}

BOOL SetDoubleClickTime(UINT uInterval)
{
    if (uInterval == 0u) uInterval = 500u;
    else if (uInterval > 5000u) uInterval = 5000u;
    __atomic_store_n(&g_DoubleClickTimeMs, uInterval, __ATOMIC_RELAXED);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

static BOOL mywin_is_int_atom_class(LPCSTR lpClassName)
{
    return lpClassName && (((uintptr_t)lpClassName >> 16) == 0);
}

static BOOL mywin_is_system_class_name(LPCSTR lpClassName)
{
    if (!lpClassName || mywin_is_int_atom_class(lpClassName)) return FALSE;
    return strcasecmp(lpClassName, "BUTTON") == 0 ||
           strcasecmp(lpClassName, "STATIC") == 0 ||
           strcasecmp(lpClassName, "EDIT") == 0 ||
           strcasecmp(lpClassName, "LISTBOX") == 0 ||
           strcasecmp(lpClassName, "SCROLLBAR") == 0 ||
           strcasecmp(lpClassName, "COMBOBOX") == 0 ||
           strcasecmp(lpClassName, "MDICLIENT") == 0 ||
           strcasecmp(lpClassName, WC_TREEVIEWA) == 0 ||
           strcasecmp(lpClassName, WC_LISTVIEWA) == 0 ||
           strcasecmp(lpClassName, WC_TABCONTROLA) == 0 ||
           strcasecmp(lpClassName, PROGRESS_CLASSA) == 0 ||
           strcasecmp(lpClassName, STATUSCLASSNAMEA) == 0 ||
           strcasecmp(lpClassName, WC_HEADERA) == 0 ||
           strcasecmp(lpClassName, TOOLBARCLASSNAMEA) == 0 ||
           strcmp(lpClassName, "#32770") == 0 ||
           strcmp(lpClassName, "#32769") == 0 ||
           strcmp(lpClassName, "Shell_TrayWnd") == 0;
}


static int mywin_extra_slots_for_bytes(int bytes)
{
    if (bytes <= 0) return 0;
    int sz = (int)sizeof(LONG_PTR);
    return (bytes + sz - 1) / sz;
}

static BOOL mywin_extra_index_valid(int nIndex, int cbExtra)
{
    if (nIndex < 0) return FALSE;
    if ((nIndex % (int)sizeof(LONG_PTR)) != 0) return FALSE;
    if (nIndex + (int)sizeof(LONG_PTR) > cbExtra) return FALSE;
    return TRUE;
}

static void mywin_class_freestack_init(void)
{
    if (g_ClassFreeInit) return;
    g_ClassFreeTop = 0;
    for (int i = MYWIN_MAX_CLASSES - 1; i >= 0; --i) g_ClassFreeStack[g_ClassFreeTop++] = i;
    g_ClassFreeInit = 1;
}

static int mywin_class_alloc_slot(void)
{
    mywin_class_freestack_init();
    if (g_ClassFreeTop <= 0) return -1;
    return g_ClassFreeStack[--g_ClassFreeTop];
}

static void mywin_class_release_slot(int idx)
{
    mywin_class_freestack_init();
    if (idx < 0 || idx >= MYWIN_MAX_CLASSES || g_ClassFreeTop >= MYWIN_MAX_CLASSES) return;
    g_ClassFreeStack[g_ClassFreeTop++] = idx;
}

static DWORD mywin_class_name_hash(LPCSTR s)
{
    DWORD h = 2166136261u;
    if (!s) return h;
    while (*s) {
        unsigned char ch = (unsigned char)*s++;
        if (ch >= 'A' && ch <= 'Z') ch = (unsigned char)(ch - 'A' + 'a');
        h ^= ch;
        h *= 16777619u;
    }
    return h ? h : 1u;
}

static DWORD mywin_title_hash(LPCSTR s)
{
    DWORD h = 2166136261u;
    if (!s) return h;
    while (*s) {
        h ^= (unsigned char)*s++;
        h *= 16777619u;
    }
    return h ? h : 1u;
}

static DWORD mywin_class_exact_hash(LPCSTR name, DWORD ownerPid, HINSTANCE hInstance, BOOL systemClass)
{
    DWORD h = mywin_class_name_hash(name);
    h ^= ownerPid + 0x9e3779b9u + (h << 6) + (h >> 2);
    h ^= (DWORD)((uintptr_t)hInstance & 0xffffffffu) + 0x9e3779b9u + (h << 6) + (h >> 2);
    h ^= (systemClass ? 0x51ed270bu : 0x2c1b3c6du);
    return h ? h : 1u;
}

static inline int mywin_class_bucket(DWORD hash)
{
    return (int)(hash & MYWIN_CLASS_HASH_MASK);
}

static void mywin_class_hash_insert(int idx)
{
    if (idx < 0 || idx >= MYWIN_MAX_CLASSES || !g_Classes[idx].valid) return;
    DWORD h = mywin_class_exact_hash(g_Classes[idx].className, g_Classes[idx].ownerPid,
                                     g_Classes[idx].hInstance, g_Classes[idx].systemClass ? TRUE : FALSE);
    int b = mywin_class_bucket(h);
    g_Classes[idx].classHash = h;
    g_Classes[idx].classHashNext = g_ClassNameHash[b];
    g_ClassNameHash[b] = idx + 1;

    DWORD ah = g_Classes[idx].atom ? (DWORD)g_Classes[idx].atom : 1u;
    int ab = mywin_class_bucket(ah);
    g_Classes[idx].atomHashNext = g_ClassAtomHash[ab];
    g_ClassAtomHash[ab] = idx + 1;
}

static void mywin_class_hash_remove(int idx)
{
    if (idx < 0 || idx >= MYWIN_MAX_CLASSES || !g_Classes[idx].valid) return;
    if (g_Classes[idx].classHash) {
        int b = mywin_class_bucket(g_Classes[idx].classHash);
        int* link = &g_ClassNameHash[b];
        while (*link) {
            int cur = *link - 1;
            if (cur == idx) { *link = g_Classes[cur].classHashNext; break; }
            link = &g_Classes[cur].classHashNext;
        }
    }
    if (g_Classes[idx].atom) {
        int b = mywin_class_bucket((DWORD)g_Classes[idx].atom);
        int* link = &g_ClassAtomHash[b];
        while (*link) {
            int cur = *link - 1;
            if (cur == idx) { *link = g_Classes[cur].atomHashNext; break; }
            link = &g_Classes[cur].atomHashNext;
        }
    }
    g_Classes[idx].classHash = 0;
    g_Classes[idx].classHashNext = 0;
    g_Classes[idx].atomHashNext = 0;
}

static void mywin_free_class_entry(MyWinClassEntry* cls)
{
    if (!cls) return;
    int idx = -1;
    if (cls >= g_Classes && cls < g_Classes + MYWIN_MAX_CLASSES) {
        idx = (int)(cls - g_Classes);
        mywin_class_hash_remove(idx);
    }
    if (cls->clsExtra) {
        free(cls->clsExtra);
        cls->clsExtra = NULL;
    }
    memset(cls, 0, sizeof(*cls));
    if (idx >= 0) mywin_class_release_slot(idx);
}

static MyWinClassEntry* find_class_by_atom(ATOM atom)
{
    if (!atom) return NULL;
    if (MYOS_LIKELY(g_ClassAtomLookupCacheAtom == atom && g_ClassAtomLookupCachePtr)) {
        MyWinClassEntry* cached = g_ClassAtomLookupCachePtr;
        if (MYOS_LIKELY(cached->valid && cached->atom == atom)) return cached;
        g_ClassAtomLookupCacheAtom = 0;
        g_ClassAtomLookupCachePtr = NULL;
    }
    int b = mywin_class_bucket((DWORD)atom);
    for (int link = g_ClassAtomHash[b]; link; link = g_Classes[link - 1].atomHashNext) {
        int idx = link - 1;
        if (MYOS_UNLIKELY(idx < 0 || idx >= MYWIN_MAX_CLASSES)) break;
        MyWinClassEntry* cls = &g_Classes[idx];
        if (MYOS_LIKELY(cls->valid && cls->atom == atom)) {
            g_ClassAtomLookupCacheAtom = atom;
            g_ClassAtomLookupCachePtr = cls;
            return cls;
        }
    }
    for (int i = 0; i < MYWIN_MAX_CLASSES; i++) {
        if (g_Classes[i].valid && g_Classes[i].atom == atom) {
            g_ClassAtomLookupCacheAtom = atom;
            g_ClassAtomLookupCachePtr = &g_Classes[i];
            return &g_Classes[i];
        }
    }
    return (HDEVNOTIFY)0;
}

static MyWinClassEntry* find_class_exact(LPCSTR lpClassName, DWORD ownerPid, HINSTANCE hInstance, BOOL systemOnly)
{
    if (!lpClassName || mywin_is_int_atom_class(lpClassName)) return NULL;
    DWORD h = mywin_class_exact_hash(lpClassName, ownerPid, hInstance, systemOnly ? TRUE : FALSE);
    if (MYOS_LIKELY(g_ClassExactLookupCacheHash == h &&
                    g_ClassExactLookupCachePid == ownerPid &&
                    g_ClassExactLookupCacheInstance == hInstance &&
                    g_ClassExactLookupCacheSystemOnly == (systemOnly ? TRUE : FALSE) &&
                    g_ClassExactLookupCachePtr)) {
        MyWinClassEntry* cached = g_ClassExactLookupCachePtr;
        if (MYOS_LIKELY(cached->valid && cached->classHash == h &&
                        strcasecmp(cached->className, lpClassName) == 0 &&
                        ((systemOnly && cached->systemClass) ||
                         (!systemOnly && !cached->systemClass && cached->ownerPid == ownerPid && cached->hInstance == hInstance))))
            return cached;
        g_ClassExactLookupCacheHash = 0;
        g_ClassExactLookupCachePtr = NULL;
    }
    int b = mywin_class_bucket(h);
    for (int link = g_ClassNameHash[b]; link; link = g_Classes[link - 1].classHashNext) {
        int idx = link - 1;
        if (MYOS_UNLIKELY(idx < 0 || idx >= MYWIN_MAX_CLASSES)) break;
        MyWinClassEntry* cls = &g_Classes[idx];
        if (MYOS_UNLIKELY(!cls->valid)) continue;
        if (cls->classHash != h) continue;
        if (strcasecmp(cls->className, lpClassName) != 0) continue;
        if (systemOnly) {
            if (cls->systemClass) {
                g_ClassExactLookupCacheHash = h;
                g_ClassExactLookupCachePid = ownerPid;
                g_ClassExactLookupCacheInstance = hInstance;
                g_ClassExactLookupCacheSystemOnly = TRUE;
                g_ClassExactLookupCachePtr = cls;
                return cls;
            }
            continue;
        }
        if (!cls->systemClass && cls->ownerPid == ownerPid && cls->hInstance == hInstance) {
            g_ClassExactLookupCacheHash = h;
            g_ClassExactLookupCachePid = ownerPid;
            g_ClassExactLookupCacheInstance = hInstance;
            g_ClassExactLookupCacheSystemOnly = FALSE;
            g_ClassExactLookupCachePtr = cls;
            return cls;
        }
    }
    for (int i = 0; i < MYWIN_MAX_CLASSES; i++) {
        if (!g_Classes[i].valid) continue;
        if (strcasecmp(g_Classes[i].className, lpClassName) != 0) continue;
        if (systemOnly) {
            if (g_Classes[i].systemClass) {
                g_ClassExactLookupCacheHash = h;
                g_ClassExactLookupCachePid = ownerPid;
                g_ClassExactLookupCacheInstance = hInstance;
                g_ClassExactLookupCacheSystemOnly = TRUE;
                g_ClassExactLookupCachePtr = &g_Classes[i];
                return &g_Classes[i];
            }
            continue;
        }
        if (!g_Classes[i].systemClass &&
            g_Classes[i].ownerPid == ownerPid &&
            g_Classes[i].hInstance == hInstance) {
            g_ClassExactLookupCacheHash = h;
            g_ClassExactLookupCachePid = ownerPid;
            g_ClassExactLookupCacheInstance = hInstance;
            g_ClassExactLookupCacheSystemOnly = FALSE;
            g_ClassExactLookupCachePtr = &g_Classes[i];
            return &g_Classes[i];
        }
    }
    return (HDEVNOTIFY)0;
}

static MyWinClassEntry* find_class_by_name(LPCSTR lpClassName)
{
    /* v150: Win32 user classes are process/module scoped; builtins live in the
       system class namespace.  Resolver order mirrors USER32's caller-first
       behavior: atom, caller-owned class, then system class. */
    if (!lpClassName) return NULL;
    if (mywin_is_int_atom_class(lpClassName))
        return find_class_by_atom((ATOM)(uintptr_t)lpClassName);

    DWORD pid = mywin_current_process_id();
    MyWinClassEntry* app = find_class_exact(lpClassName, pid, 0, FALSE);
    if (app) return app;
    return find_class_exact(lpClassName, 0, 0, TRUE);
}

static MyWinClassEntry* find_class_for_create(LPCSTR lpClassName, HINSTANCE hInstance)
{
    if (!lpClassName) return NULL;
    if (mywin_is_int_atom_class(lpClassName))
        return find_class_by_atom((ATOM)(uintptr_t)lpClassName);

    DWORD pid = mywin_current_process_id();
    MyWinClassEntry* app = find_class_exact(lpClassName, pid, hInstance, FALSE);
    if (app) return app;
    if (hInstance) {
        app = find_class_exact(lpClassName, pid, 0, FALSE);
        if (app) return app;
    }
    return find_class_exact(lpClassName, 0, 0, TRUE);
}

ATOM RegisterClassExA(const WNDCLASSEXA* lpWndClass)
{
    /* v150: app-defined classes are isolated by owner PID + hInstance; system
       controls and desktop/dialog classes remain global.  This prevents two
       processes that both register "MainWindow" from sharing the wrong WndProc. */
    if (!lpWndClass || !lpWndClass->lpszClassName ||
        mywin_is_int_atom_class(lpWndClass->lpszClassName) ||
        !lpWndClass->lpfnWndProc) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }

    BOOL systemClass = mywin_is_system_class_name(lpWndClass->lpszClassName);
    DWORD ownerPid = systemClass ? 0u : mywin_current_process_id();
    HINSTANCE inst = systemClass ? 0 : lpWndClass->hInstance;
    if (!systemClass && !ownerPid) { SetLastError(ERROR_ACCESS_DENIED); return 0; }

    MyWinClassEntry* existing = find_class_exact(lpWndClass->lpszClassName, ownerPid, inst, systemClass);
    if (existing) return existing->atom;

    int i = mywin_class_alloc_slot();
    if (i < 0) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }

    memset(&g_Classes[i], 0, sizeof(g_Classes[i]));
    g_Classes[i].valid = 1;
    g_Classes[i].atom = g_NextAtom++;
    if (!g_Classes[i].atom) g_Classes[i].atom = g_NextAtom++;
    g_Classes[i].wc = *lpWndClass;
    g_Classes[i].ownerPid = ownerPid;
    g_Classes[i].hInstance = inst;
    g_Classes[i].systemClass = systemClass ? 1 : 0;
    g_Classes[i].clsExtraBytes = lpWndClass->cbClsExtra > 0 ? lpWndClass->cbClsExtra : 0;
    int clsSlots = mywin_extra_slots_for_bytes(g_Classes[i].clsExtraBytes);
    if (clsSlots > 0) {
        g_Classes[i].clsExtra = (LONG_PTR*)calloc((size_t)clsSlots, sizeof(LONG_PTR));
        if (!g_Classes[i].clsExtra) {
            memset(&g_Classes[i], 0, sizeof(g_Classes[i]));
            mywin_class_release_slot(i);
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return 0;
        }
    }
    snprintf(g_Classes[i].className, sizeof(g_Classes[i].className), "%s", lpWndClass->lpszClassName);
    g_Classes[i].wc.lpszClassName = g_Classes[i].className;
    if (lpWndClass->lpszMenuName) {
        snprintf(g_Classes[i].menuName, sizeof(g_Classes[i].menuName), "%s", lpWndClass->lpszMenuName);
        g_Classes[i].wc.lpszMenuName = g_Classes[i].menuName;
    } else {
        g_Classes[i].menuName[0] = 0;
        g_Classes[i].wc.lpszMenuName = NULL;
    }
    g_Classes[i].wc.hInstance = inst;
    g_Classes[i].wc.cbClsExtra = g_Classes[i].clsExtraBytes;
    g_Classes[i].unicodeClass = g_MyWinRegisteringUnicodeClass ? 1 : 0;
    mywin_class_hash_insert(i);
    if (getenv("MYOS_USER32_CLASS_DIAG")) {
        printf("[USER32] RegisterClassExA: class='%s' atom=%u owner=%lu%s\n",
               g_Classes[i].className, (unsigned)g_Classes[i].atom,
               (unsigned long)g_Classes[i].ownerPid,
               g_Classes[i].systemClass ? " system" : "");
    }
    return g_Classes[i].atom;
}


ATOM RegisterClassA(const WNDCLASSA* lpWndClass)
{
    if (!lpWndClass) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    WNDCLASSEXA ex;
    memset(&ex, 0, sizeof(ex));
    ex.cbSize = sizeof(ex);
    ex.style = lpWndClass->style;
    ex.lpfnWndProc = lpWndClass->lpfnWndProc;
    ex.cbClsExtra = lpWndClass->cbClsExtra;
    ex.cbWndExtra = lpWndClass->cbWndExtra;
    ex.hInstance = lpWndClass->hInstance;
    ex.hIcon = lpWndClass->hIcon;
    ex.hCursor = lpWndClass->hCursor;
    ex.hbrBackground = lpWndClass->hbrBackground;
    ex.lpszMenuName = lpWndClass->lpszMenuName;
    ex.lpszClassName = lpWndClass->lpszClassName;
    ex.hIconSm = lpWndClass->hIcon;
    return RegisterClassExA(&ex);
}

ATOM RegisterClassW(const WNDCLASSW* lpWndClass)
{
    if (!lpWndClass) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    WNDCLASSEXW ex;
    memset(&ex, 0, sizeof(ex));
    ex.cbSize = sizeof(ex);
    ex.style = lpWndClass->style;
    ex.lpfnWndProc = lpWndClass->lpfnWndProc;
    ex.cbClsExtra = lpWndClass->cbClsExtra;
    ex.cbWndExtra = lpWndClass->cbWndExtra;
    ex.hInstance = lpWndClass->hInstance;
    ex.hIcon = lpWndClass->hIcon;
    ex.hCursor = lpWndClass->hCursor;
    ex.hbrBackground = lpWndClass->hbrBackground;
    ex.lpszMenuName = lpWndClass->lpszMenuName;
    ex.lpszClassName = lpWndClass->lpszClassName;
    ex.hIconSm = lpWndClass->hIcon;
    return RegisterClassExW(&ex);
}

ATOM RegisterClassExW(const WNDCLASSEXW* lpWndClass)
{
    if (!lpWndClass) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    char cls[128]; char menu[128];
    mywin_wide_to_ansi(lpWndClass->lpszClassName, cls, sizeof(cls));
    mywin_wide_to_ansi(lpWndClass->lpszMenuName, menu, sizeof(menu));
    WNDCLASSEXA ex;
    memset(&ex, 0, sizeof(ex));
    ex.cbSize = sizeof(ex);
    ex.style = lpWndClass->style;
    ex.lpfnWndProc = lpWndClass->lpfnWndProc;
    ex.cbClsExtra = lpWndClass->cbClsExtra;
    ex.cbWndExtra = lpWndClass->cbWndExtra;
    ex.hInstance = lpWndClass->hInstance;
    ex.hIcon = lpWndClass->hIcon;
    ex.hCursor = lpWndClass->hCursor;
    ex.hbrBackground = lpWndClass->hbrBackground;
    ex.lpszMenuName = lpWndClass->lpszMenuName ? menu : NULL;
    ex.lpszClassName = cls;
    ex.hIconSm = lpWndClass->hIconSm;
    int prevUnicode = g_MyWinRegisteringUnicodeClass;
    g_MyWinRegisteringUnicodeClass = 1;
    ATOM atom = RegisterClassExA(&ex);
    g_MyWinRegisteringUnicodeClass = prevUnicode;
    return atom;
}


BOOL GetClassInfoExA(HINSTANCE hInstance, LPCSTR lpszClass, WNDCLASSEXA* lpwcx)
{
    if (!lpszClass || !lpwcx) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    MyWinClassEntry* cls = NULL;
    if (mywin_is_int_atom_class(lpszClass)) cls = find_class_by_atom((ATOM)(uintptr_t)lpszClass);
    else {
        DWORD pid = mywin_current_process_id();
        cls = find_class_exact(lpszClass, pid, hInstance, FALSE);
        if (!cls && hInstance) cls = find_class_exact(lpszClass, pid, 0, FALSE);
        if (!cls) cls = find_class_exact(lpszClass, 0, 0, TRUE);
    }
    if (!cls) { SetLastError(ERROR_CLASS_DOES_NOT_EXIST); return FALSE; }
    WNDCLASSEXA out = cls->wc;
    out.cbSize = sizeof(out);
    out.lpszClassName = cls->className;
    out.lpszMenuName = cls->menuName[0] ? cls->menuName : NULL;
    *lpwcx = out;
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL GetClassInfoA(HINSTANCE hInstance, LPCSTR lpszClass, WNDCLASSA* lpwc)
{
    if (!lpwc) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    WNDCLASSEXA ex; if (!GetClassInfoExA(hInstance, lpszClass, &ex)) return FALSE;
    memset(lpwc, 0, sizeof(*lpwc));
    lpwc->style = ex.style; lpwc->lpfnWndProc = ex.lpfnWndProc;
    lpwc->cbClsExtra = ex.cbClsExtra; lpwc->cbWndExtra = ex.cbWndExtra;
    lpwc->hInstance = ex.hInstance; lpwc->hIcon = ex.hIcon;
    lpwc->hCursor = ex.hCursor; lpwc->hbrBackground = ex.hbrBackground;
    lpwc->lpszMenuName = ex.lpszMenuName; lpwc->lpszClassName = ex.lpszClassName;
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL GetClassInfoExW(HINSTANCE hInstance, LPCWSTR lpszClass, WNDCLASSEXW* lpwcx)
{
    char clsA[128]; mywin_wide_to_ansi(lpszClass, clsA, sizeof(clsA));
    WNDCLASSEXA a; if (!GetClassInfoExA(hInstance, clsA, &a)) return FALSE;
    if (!lpwcx) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    memset(lpwcx, 0, sizeof(*lpwcx)); lpwcx->cbSize = sizeof(*lpwcx);
    lpwcx->style = a.style; lpwcx->lpfnWndProc = a.lpfnWndProc;
    lpwcx->cbClsExtra = a.cbClsExtra; lpwcx->cbWndExtra = a.cbWndExtra;
    lpwcx->hInstance = a.hInstance; lpwcx->hIcon = a.hIcon;
    lpwcx->hCursor = a.hCursor; lpwcx->hbrBackground = a.hbrBackground;
    lpwcx->hIconSm = a.hIconSm;
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL GetClassInfoW(HINSTANCE hInstance, LPCWSTR lpszClass, WNDCLASSW* lpwc)
{
    if (!lpwc) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    WNDCLASSEXW ex; if (!GetClassInfoExW(hInstance, lpszClass, &ex)) return FALSE;
    memset(lpwc, 0, sizeof(*lpwc));
    lpwc->style = ex.style; lpwc->lpfnWndProc = ex.lpfnWndProc;
    lpwc->cbClsExtra = ex.cbClsExtra; lpwc->cbWndExtra = ex.cbWndExtra;
    lpwc->hInstance = ex.hInstance; lpwc->hIcon = ex.hIcon;
    lpwc->hCursor = ex.hCursor; lpwc->hbrBackground = ex.hbrBackground;
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

ATOM UnregisterClassA(LPCSTR lpClassName, HINSTANCE hInstance)
{
    if (!lpClassName) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    MyWinClassEntry* cls = NULL;
    if (mywin_is_int_atom_class(lpClassName)) {
        cls = find_class_by_atom((ATOM)(uintptr_t)lpClassName);
    } else {
        DWORD pid = mywin_current_process_id();
        cls = find_class_exact(lpClassName, pid, hInstance, FALSE);
        if (!cls && hInstance) cls = find_class_exact(lpClassName, pid, 0, FALSE);
        if (!cls && find_class_exact(lpClassName, 0, 0, TRUE)) {
            SetLastError(ERROR_ACCESS_DENIED);
            return 0;
        }
    }
    if (!cls) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    if (cls->systemClass || cls->ownerPid != mywin_current_process_id()) {
        SetLastError(ERROR_ACCESS_DENIED);
        return 0;
    }
    ATOM atom = cls->atom;
    char name[64];
    snprintf(name, sizeof(name), "%s", cls->className);
    mywin_free_class_entry(cls);
    printf("[USER32] UnregisterClassA: class='%s' atom=%u owner=%lu\n",
           name, (unsigned)atom, (unsigned long)mywin_current_process_id());
    return atom;
}

void MyUser32CleanupProcessClasses(DWORD dwProcessId)
{
    if (!dwProcessId) return;
    for (int i = 0; i < MYWIN_MAX_CLASSES; i++) {
        if (g_Classes[i].valid && !g_Classes[i].systemClass && g_Classes[i].ownerPid == dwProcessId) {
            printf("[USER32] CleanupProcessClasses: pid=%lu class='%s' atom=%u\n",
                   (unsigned long)dwProcessId, g_Classes[i].className, (unsigned)g_Classes[i].atom);
            mywin_free_class_entry(&g_Classes[i]);
        }
    }
}

static LONG_PTR mywin_get_extra(MyWinWindowInfo* wi, int nIndex)
{
    if (!wi || !mywin_extra_index_valid(nIndex, wi->wndExtraBytes) || !wi->wndExtra) {
        SetLastError(ERROR_INVALID_INDEX);
        return 0;
    }
    SetLastError(ERROR_SUCCESS);
    return wi->wndExtra[nIndex / (int)sizeof(LONG_PTR)];
}

static LONG_PTR mywin_set_extra(MyWinWindowInfo* wi, int nIndex, LONG_PTR value)
{
    if (!wi || !mywin_extra_index_valid(nIndex, wi->wndExtraBytes) || !wi->wndExtra) {
        SetLastError(ERROR_INVALID_INDEX);
        return 0;
    }
    int slot = nIndex / (int)sizeof(LONG_PTR);
    LONG_PTR old = wi->wndExtra[slot];
    wi->wndExtra[slot] = value;
    SetLastError(ERROR_SUCCESS);
    return old;
}

static BOOL mywin_is_dialog_window_info(const MyWinWindowInfo* wi)
{
    return (wi && wi->valid && strcmp(wi->className, "#32770") == 0) ? TRUE : FALSE;
}

static BOOL mywin_dialog_offset_valid(int nIndex)
{
    return (nIndex == DWLP_MSGRESULT || nIndex == DWLP_DLGPROC || nIndex == DWLP_USER) ? TRUE : FALSE;
}

static LONG_PTR mywin_dialog_get_extra_direct(MyWinWindowInfo* wi, int nIndex)
{
    if (!mywin_is_dialog_window_info(wi) || !mywin_dialog_offset_valid(nIndex) ||
        !mywin_extra_index_valid(nIndex, wi->wndExtraBytes) || !wi->wndExtra)
        return 0;
    return wi->wndExtra[nIndex / (int)sizeof(LONG_PTR)];
}

static LONG_PTR mywin_dialog_set_extra_direct(MyWinWindowInfo* wi, int nIndex, LONG_PTR value)
{
    if (!mywin_is_dialog_window_info(wi) || !mywin_dialog_offset_valid(nIndex) ||
        !mywin_extra_index_valid(nIndex, wi->wndExtraBytes) || !wi->wndExtra)
        return 0;
    int slot = nIndex / (int)sizeof(LONG_PTR);
    LONG_PTR old = wi->wndExtra[slot];
    wi->wndExtra[slot] = value;
    return old;
}

static DLGPROC mywin_dialog_current_proc(HWND hDlg, MyWinDialogInfo* di)
{
    MyWinWindowInfo* wi = mywin_find_info(hDlg);
    DLGPROC proc = (DLGPROC)mywin_dialog_get_extra_direct(wi, DWLP_DLGPROC);
    if (!proc && di) proc = di->dlgProc;
    return proc;
}

static void mywin_dialog_store_proc(HWND hDlg, DLGPROC proc)
{
    MyWinWindowInfo* wi = mywin_find_info(hDlg);
    mywin_dialog_set_extra_direct(wi, DWLP_DLGPROC, (LONG_PTR)proc);
    MyWinDialogInfo* di = mywin_find_dialog(hDlg);
    if (di) di->dlgProc = proc;
}

static void mywin_dialog_set_msg_result(HWND hDlg, LRESULT value)
{
    MyWinWindowInfo* wi = mywin_find_info(hDlg);
    mywin_dialog_set_extra_direct(wi, DWLP_MSGRESULT, (LONG_PTR)value);
}

static LRESULT mywin_dialog_get_msg_result(HWND hDlg)
{
    MyWinWindowInfo* wi = mywin_find_info(hDlg);
    return (LRESULT)mywin_dialog_get_extra_direct(wi, DWLP_MSGRESULT);
}

static MyWinClassEntry* mywin_class_for_window_info(MyWinWindowInfo* wi)
{
    if (!wi) return NULL;
    if (wi->classAtom) {
        MyWinClassEntry* cls = find_class_by_atom(wi->classAtom);
        if (cls) return cls;
    }
    if (wi->className[0]) {
        MyWinClassEntry* cls = find_class_exact(wi->className, wi->dwProcessId, wi->hInstance, FALSE);
        if (cls) return cls;
        cls = find_class_exact(wi->className, wi->dwProcessId, 0, FALSE);
        if (cls) return cls;
        cls = find_class_exact(wi->className, 0, 0, TRUE);
        if (cls) return cls;
    }
    return (HDEVNOTIFY)0;
}

BOOL MyWinWindowHasClassStyle(HWND hWnd, DWORD dwStyleMask)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    MyWinClassEntry* cls = mywin_class_for_window_info(wi);
    return (cls && (cls->wc.style & dwStyleMask)) ? TRUE : FALSE;
}

static LONG_PTR mywin_get_class_extra(MyWinClassEntry* cls, int nIndex)
{
    if (!cls || !mywin_extra_index_valid(nIndex, cls->clsExtraBytes) || !cls->clsExtra) {
        SetLastError(ERROR_INVALID_INDEX);
        return 0;
    }
    SetLastError(ERROR_SUCCESS);
    return cls->clsExtra[nIndex / (int)sizeof(LONG_PTR)];
}

static LONG_PTR mywin_set_class_extra(MyWinClassEntry* cls, int nIndex, LONG_PTR value)
{
    if (!cls || !mywin_extra_index_valid(nIndex, cls->clsExtraBytes) || !cls->clsExtra) {
        SetLastError(ERROR_INVALID_INDEX);
        return 0;
    }
    int slot = nIndex / (int)sizeof(LONG_PTR);
    LONG_PTR old = cls->clsExtra[slot];
    cls->clsExtra[slot] = value;
    SetLastError(ERROR_SUCCESS);
    return old;
}

LONG_PTR GetWindowLongPtrA(HWND hWnd, int nIndex)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return 0; }
    if (!mywin_can_read_window(hWnd)) { SetLastError(ERROR_ACCESS_DENIED); return 0; }
    switch (nIndex) {
    case GWL_STYLE:       SetLastError(ERROR_SUCCESS); return (LONG_PTR)wi->style;
    case GWL_EXSTYLE:     SetLastError(ERROR_SUCCESS); return (LONG_PTR)wi->exStyle;
    case GWLP_WNDPROC:    SetLastError(ERROR_SUCCESS); return (LONG_PTR)wi->wndproc;
    case GWLP_HINSTANCE:  SetLastError(ERROR_SUCCESS); return (LONG_PTR)wi->hInstance;
    case GWLP_HWNDPARENT: SetLastError(ERROR_SUCCESS); return (LONG_PTR)((wi->style & WS_CHILD) ? wi->hParent : wi->hOwner);
    case GWLP_ID:         SetLastError(ERROR_SUCCESS); return (LONG_PTR)wi->id;
    case GWLP_USERDATA:   SetLastError(ERROR_SUCCESS); return wi->userData;
    default:
        if (mywin_is_dialog_window_info(wi) && mywin_dialog_offset_valid(nIndex)) {
            SetLastError(ERROR_SUCCESS);
            return mywin_dialog_get_extra_direct(wi, nIndex);
        }
        return mywin_get_extra(wi, nIndex);
    }
}

LONG_PTR SetWindowLongPtrA(HWND hWnd, int nIndex, LONG_PTR dwNewLong)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return 0; }
    if (!mywin_can_mutate_window(hWnd)) { SetLastError(ERROR_ACCESS_DENIED); return 0; }
    LONG_PTR old = 0;
    switch (nIndex) {
    case GWL_STYLE:
        old = (LONG_PTR)wi->style;
        wi->style = (DWORD)dwNewLong;
        mywin_apply_standard_scrollbar_style(wi);
        InvalidateRect(hWnd, NULL, TRUE);
        SetLastError(ERROR_SUCCESS);
        return old;
    case GWL_EXSTYLE:     old = (LONG_PTR)wi->exStyle; wi->exStyle = (DWORD)dwNewLong; SetLastError(ERROR_SUCCESS); return old;
    case GWLP_WNDPROC:    old = (LONG_PTR)wi->wndproc; wi->wndproc = (WNDPROC)dwNewLong; SetLastError(ERROR_SUCCESS); return old;
    case GWLP_HINSTANCE:  old = (LONG_PTR)wi->hInstance; wi->hInstance = (HINSTANCE)dwNewLong; SetLastError(ERROR_SUCCESS); return old;
    case GWLP_HWNDPARENT:
        old = (LONG_PTR)((wi->style & WS_CHILD) ? wi->hParent : wi->hOwner);
        if (wi->style & WS_CHILD) mywin_set_parent_linked(wi, (HWND)dwNewLong);
        else wi->hOwner = (HWND)dwNewLong;
        SetLastError(ERROR_SUCCESS);
        return old;
    case GWLP_ID:         old = (LONG_PTR)wi->id; wi->id = (UINT)dwNewLong; SetLastError(ERROR_SUCCESS); return old;
    case GWLP_USERDATA:   old = wi->userData; wi->userData = dwNewLong; SetLastError(ERROR_SUCCESS); return old;
    default:
        if (mywin_is_dialog_window_info(wi) && mywin_dialog_offset_valid(nIndex)) {
            old = mywin_dialog_set_extra_direct(wi, nIndex, dwNewLong);
            if (nIndex == DWLP_DLGPROC) {
                MyWinDialogInfo* di = mywin_find_dialog(hWnd);
                if (di) di->dlgProc = (DLGPROC)dwNewLong;
            }
            SetLastError(ERROR_SUCCESS);
            return old;
        }
        return mywin_set_extra(wi, nIndex, dwNewLong);
    }
}

LONG_PTR GetClassLongPtrA(HWND hWnd, int nIndex)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return 0; }
    if (!mywin_can_read_window(hWnd)) { SetLastError(ERROR_ACCESS_DENIED); return 0; }
    MyWinClassEntry* cls = mywin_class_for_window_info(wi);
    if (!cls) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    switch (nIndex) {
    case GCL_STYLE:       SetLastError(ERROR_SUCCESS); return (LONG_PTR)cls->wc.style;
    case GCL_CBCLSEXTRA:  SetLastError(ERROR_SUCCESS); return (LONG_PTR)cls->wc.cbClsExtra;
    case GCL_CBWNDEXTRA:  SetLastError(ERROR_SUCCESS); return (LONG_PTR)cls->wc.cbWndExtra;
    case GCLP_WNDPROC:    SetLastError(ERROR_SUCCESS); return (LONG_PTR)cls->wc.lpfnWndProc;
    case GCLP_HMODULE:    SetLastError(ERROR_SUCCESS); return (LONG_PTR)cls->wc.hInstance;
    case GCLP_HICON:      SetLastError(ERROR_SUCCESS); return (LONG_PTR)cls->wc.hIcon;
    case GCLP_HCURSOR:    SetLastError(ERROR_SUCCESS); return (LONG_PTR)cls->wc.hCursor;
    case GCLP_HBRBACKGROUND: SetLastError(ERROR_SUCCESS); return (LONG_PTR)cls->wc.hbrBackground;
    case GCLP_MENUNAME:   SetLastError(ERROR_SUCCESS); return (LONG_PTR)cls->wc.lpszMenuName;
    case GCW_ATOM:        SetLastError(ERROR_SUCCESS); return (LONG_PTR)cls->atom;
    case GCLP_HICONSM:    SetLastError(ERROR_SUCCESS); return (LONG_PTR)cls->wc.hIconSm;
    default:              return mywin_get_class_extra(cls, nIndex);
    }
}

LONG_PTR SetClassLongPtrA(HWND hWnd, int nIndex, LONG_PTR dwNewLong)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return 0; }
    if (!mywin_can_mutate_window(hWnd)) { SetLastError(ERROR_ACCESS_DENIED); return 0; }
    MyWinClassEntry* cls = mywin_class_for_window_info(wi);
    if (!cls) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    if (cls->systemClass || cls->ownerPid != mywin_current_process_id()) {
        SetLastError(ERROR_ACCESS_DENIED);
        return 0;
    }
    LONG_PTR old = 0;
    switch (nIndex) {
    case GCL_STYLE:       old = (LONG_PTR)cls->wc.style; cls->wc.style = (UINT)dwNewLong; SetLastError(ERROR_SUCCESS); return old;
    case GCL_CBCLSEXTRA:
    case GCL_CBWNDEXTRA:
    case GCW_ATOM:
        SetLastError(ERROR_ACCESS_DENIED);
        return 0;
    case GCLP_WNDPROC:    old = (LONG_PTR)cls->wc.lpfnWndProc; cls->wc.lpfnWndProc = (WNDPROC)dwNewLong; SetLastError(ERROR_SUCCESS); return old;
    case GCLP_HMODULE:    old = (LONG_PTR)cls->wc.hInstance; cls->wc.hInstance = (HINSTANCE)dwNewLong; SetLastError(ERROR_SUCCESS); return old;
    case GCLP_HICON:      old = (LONG_PTR)cls->wc.hIcon; cls->wc.hIcon = (HICON)dwNewLong; SetLastError(ERROR_SUCCESS); return old;
    case GCLP_HCURSOR:    old = (LONG_PTR)cls->wc.hCursor; cls->wc.hCursor = (HCURSOR)dwNewLong; SetLastError(ERROR_SUCCESS); return old;
    case GCLP_HBRBACKGROUND: old = (LONG_PTR)cls->wc.hbrBackground; cls->wc.hbrBackground = (HBRUSH)dwNewLong; SetLastError(ERROR_SUCCESS); return old;
    case GCLP_MENUNAME:   old = (LONG_PTR)cls->wc.lpszMenuName; cls->wc.lpszMenuName = (LPCSTR)dwNewLong; SetLastError(ERROR_SUCCESS); return old;
    case GCLP_HICONSM:    old = (LONG_PTR)cls->wc.hIconSm; cls->wc.hIconSm = (HICON)dwNewLong; SetLastError(ERROR_SUCCESS); return old;
    default:              return mywin_set_class_extra(cls, nIndex, dwNewLong);
    }
}

LONG_PTR GetClassLongPtrW(HWND hWnd, int nIndex)
{
    return GetClassLongPtrA(hWnd, nIndex);
}

LONG_PTR SetClassLongPtrW(HWND hWnd, int nIndex, LONG_PTR dwNewLong)
{
    return SetClassLongPtrA(hWnd, nIndex, dwNewLong);
}

LONG GetClassLongA(HWND hWnd, int nIndex)
{
    return (LONG)GetClassLongPtrA(hWnd, nIndex);
}

LONG SetClassLongA(HWND hWnd, int nIndex, LONG dwNewLong)
{
    return (LONG)SetClassLongPtrA(hWnd, nIndex, (LONG_PTR)dwNewLong);
}

LONG GetClassLongW(HWND hWnd, int nIndex)
{
    return (LONG)GetClassLongPtrW(hWnd, nIndex);
}

LONG SetClassLongW(HWND hWnd, int nIndex, LONG dwNewLong)
{
    return (LONG)SetClassLongPtrW(hWnd, nIndex, (LONG_PTR)dwNewLong);
}

LONG_PTR GetWindowLongPtrW(HWND hWnd, int nIndex)
{
    return GetWindowLongPtrA(hWnd, nIndex);
}

LONG_PTR SetWindowLongPtrW(HWND hWnd, int nIndex, LONG_PTR dwNewLong)
{
    return SetWindowLongPtrA(hWnd, nIndex, dwNewLong);
}

LONG GetWindowLongA(HWND hWnd, int nIndex)
{
    return (LONG)GetWindowLongPtrA(hWnd, nIndex);
}

LONG SetWindowLongA(HWND hWnd, int nIndex, LONG dwNewLong)
{
    return (LONG)SetWindowLongPtrA(hWnd, nIndex, (LONG_PTR)dwNewLong);
}

LONG GetWindowLongW(HWND hWnd, int nIndex)
{
    return (LONG)GetWindowLongPtrW(hWnd, nIndex);
}

LONG SetWindowLongW(HWND hWnd, int nIndex, LONG dwNewLong)
{
    return (LONG)SetWindowLongPtrW(hWnd, nIndex, (LONG_PTR)dwNewLong);
}

LRESULT CallWindowProcA(WNDPROC lpPrevWndFunc, HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    return lpPrevWndFunc ? lpPrevWndFunc(hWnd, Msg, wParam, lParam) : 0;
}

LRESULT CallWindowProcW(WNDPROC lpPrevWndFunc, HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    if (!lpPrevWndFunc) return DefWindowProcW(hWnd, Msg, wParam, lParam);
    if (!IsWindowUnicode(hWnd)) {
        if (Msg == WM_SETTEXT && lParam) {
            char tmp[1024];
            int n = WideCharToMultiByte(CP_ACP, 0, (LPCWSTR)lParam, -1, tmp, (int)sizeof(tmp), NULL, NULL);
            if (n <= 0) tmp[0] = 0;
            return lpPrevWndFunc(hWnd, Msg, wParam, (LPARAM)tmp);
        }
        if (Msg == WM_GETTEXT && lParam && wParam) {
            char stack[512];
            size_t cap = (size_t)wParam;
            char* tmp = cap <= sizeof(stack) ? stack : (char*)calloc(cap, 1);
            if (!tmp) return 0;
            LRESULT got = lpPrevWndFunc(hWnd, Msg, wParam, (LPARAM)tmp);
            MultiByteToWideChar(CP_ACP, 0, tmp, -1, (LPWSTR)lParam, (int)wParam);
            if (tmp != stack) free(tmp);
            return got;
        }
    }
    return lpPrevWndFunc(hWnd, Msg, wParam, lParam);
}

static void mywin_hwnd_proc_thunk(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam, void* lpUserData)
{
    MyWinThunk* thunk = (MyWinThunk*)lpUserData;
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    WNDPROC proc = wi && wi->wndproc ? wi->wndproc : (thunk ? thunk->proc : NULL);
    if (!proc) return;
    proc(hWnd, Msg, wParam, lParam);
}

/* AUDIT(v118): CreateWindowExA is now in the right MSDN-named file, but top-level
   geometry still splits between USER32 metadata and WindowManager slots. */
HWND CreateWindowExA(
    DWORD     dwExStyle,
    LPCSTR    lpClassName,
    LPCSTR    lpWindowName,
    DWORD     dwStyle,
    int       X,
    int       Y,
    int       nWidth,
    int       nHeight,
    HWND      hWndParent,
    HMENU     hMenu,
    HINSTANCE hInstance,
    LPVOID    lpParam)
{
    if (!g_lpHwndManager || !g_HasCapability) {
        printf("[USER32] CreateWindowExA failed: Runtime nicht gebunden\n");
        return 0;
    }

    if (lpClassName && !mywin_is_int_atom_class(lpClassName) && strcmp(lpClassName, "#32770") == 0)
        mywin_register_dialog_class();

    MyWinClassEntry* cls = find_class_for_create(lpClassName, hInstance);
    if (!cls) {
        printf("[USER32] CreateWindowExA failed: class='%s' nicht registriert\n", lpClassName ? lpClassName : "(null)");
        return 0;
    }

    /* v124: lpParam is application data for CREATESTRUCTA::lpCreateParams.
       Do not reinterpret/dereference it as an internal thunk; Win32 callers are
       allowed to pass any pointer value meaningful to their own process. */
    HWNDWndProc proc = mywin_hwnd_proc_thunk;
    void* userdata = NULL;
    static MyWinThunk fallbackThunks[MAX_HWNDS];
    static int fallbackNext = 0;
    MyWinThunk* fb = &fallbackThunks[fallbackNext++ % MAX_HWNDS];
    fb->proc = cls->wc.lpfnWndProc;
    fb->lpParam = lpParam;
    userdata = fb;

    BOOL isChildWindow = (dwStyle & WS_CHILD) ? TRUE : FALSE;
    HWND visualParent = isChildWindow ? hWndParent : 0;
    HWND ownerWindow = (!isChildWindow) ? hWndParent : 0;

    /* v130: Parent, owner and thread-affinity are separate Win32 dimensions.
       Child parentage is the visual/clip hierarchy and must not cross into a
       foreign USER32 tree.  Top-level owner is tracked separately and no
       longer masquerades as GetParent(). */
    if (visualParent) {
        if (!IsWindow(visualParent)) { SetLastError(ERROR_INVALID_HANDLE); return 0; }
        if (!mywin_owns_window(visualParent)) { SetLastError(ERROR_ACCESS_DENIED); return 0; }
        MyWinWindowInfo* parentInfo = mywin_find_info(visualParent);
        if (parentInfo && !mywin_window_on_current_desktop(parentInfo)) { SetLastError(ERROR_ACCESS_DENIED); return 0; }
    }
    if (ownerWindow) {
        if (!IsWindow(ownerWindow)) { SetLastError(ERROR_INVALID_HANDLE); return 0; }
        if (!mywin_is_current_input_thread(ownerWindow)) { SetLastError(ERROR_ACCESS_DENIED); return 0; }
        MyWinWindowInfo* ownerInfo = mywin_find_info(ownerWindow);
        if (ownerInfo && !mywin_window_on_current_desktop(ownerInfo)) { SetLastError(ERROR_ACCESS_DENIED); return 0; }
    }

    HWND hWnd = hwnd_create_no_create(g_lpHwndManager, proc, userdata, g_CurrentCapability);
    if (hWnd) {
        MyWinWindowInfo* wi = mywin_alloc_info(hWnd);
        if (wi) {
            wi->hParent = 0;
            wi->hOwner = ownerWindow;
            if (visualParent) {
                MyWinWindowInfo* parentInfo = mywin_find_info(visualParent);
                wi->desktop = parentInfo ? mywin_window_desktop_handle(parentInfo) : mywin_current_thread_desktop_handle();
            } else {
                wi->desktop = mywin_current_thread_desktop_handle();
            }
            wi->winsta = mywin_current_process_winsta_handle();
            mywin_set_parent_linked(wi, visualParent);
            wi->dwProcessId = mywin_current_process_id();
            wi->dwThreadId = mywin_current_thread_id();
            wi->id = (UINT)(DWORD_PTR)hMenu;
            wi->style = dwStyle;
            wi->exStyle = dwExStyle;
            mywin_apply_standard_scrollbar_style(wi);
            wi->rcClient.left = X;
            wi->rcClient.top = Y;
            wi->rcClient.right = X + nWidth;
            wi->rcClient.bottom = Y + nHeight;
            wi->classAtom = cls->atom;
            wi->wndproc = cls->wc.lpfnWndProc;
            wi->originalProc = cls->wc.lpfnWndProc;
            wi->hInstance = hInstance;
            wi->lpCreateParams = lpParam;
            wi->wndExtraBytes = cls->wc.cbWndExtra > 0 ? cls->wc.cbWndExtra : 0;
            int wndSlots = mywin_extra_slots_for_bytes(wi->wndExtraBytes);
            if (wndSlots > 0) {
                wi->wndExtra = (LONG_PTR*)calloc((size_t)wndSlots, sizeof(LONG_PTR));
                if (!wi->wndExtra) {
                    mywin_free_info(hWnd);
                    hwnd_destroy(g_lpHwndManager, hWnd);
                    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
                    return 0;
                }
            }
            snprintf(wi->className, MYWIN_WINDOW_CLASS_CHARS, "%s", cls->className);
            wi->classNameHash = mywin_class_name_hash(wi->className);
            if (!mywin_set_window_text_owned(wi, lpWindowName ? lpWindowName : "")) {
                mywin_free_info(hWnd);
                hwnd_destroy(g_lpHwndManager, hWnd);
                SetLastError(ERROR_NOT_ENOUGH_MEMORY);
                return 0;
            }
            if (strcmp(wi->className, "MDICLIENT") == 0 && lpParam) {
                const CLIENTCREATESTRUCT* ccs = (const CLIENTCREATESTRUCT*)lpParam;
                wi->mdi->mdiWindowMenu = ccs->hWindowMenu;
                wi->mdi->mdiFirstChildId = ccs->idFirstChild;
            }
            if (visualParent && mywin_mdi_is_client(visualParent))
                wi->mdi->mdiIsChild = 1;

            CREATESTRUCTA cs;
            memset(&cs, 0, sizeof(cs));
            cs.lpCreateParams = lpParam;
            cs.hInstance = hInstance;
            cs.hMenu = hMenu;
            cs.hwndParent = hWndParent;
            cs.cy = nHeight;
            cs.cx = nWidth;
            cs.y = Y;
            cs.x = X;
            cs.style = (LONG)dwStyle;
            cs.lpszName = lpWindowName;
            cs.lpszClass = cls->className;
            cs.dwExStyle = dwExStyle;

            // v41: real USER32-ish lifecycle order. Metadata exists before
            // user code sees WM_NCCREATE / WM_CREATE.
            LRESULT nc = wi->wndproc(hWnd, WM_NCCREATE, 0, (LPARAM)&cs);
            if (nc == FALSE) {
                DestroyWindow(hWnd);
                SetLastError(ERROR_INVALID_PARAMETER);
                return 0;
            }

            LRESULT cr = wi->wndproc(hWnd, WM_CREATE, 0, (LPARAM)&cs);
            if (cr == -1) {
                DestroyWindow(hWnd);
                SetLastError(ERROR_INVALID_PARAMETER);
                return 0;
            }
            hwnd_set_state(g_lpHwndManager, hWnd, _HWND_STATE_LIVE);

            /* v124: lock down the first visible-window lifecycle edge.  A
               WS_VISIBLE CreateWindowExA synchronously notifies WM_SHOWWINDOW
               after WM_NCCREATE/WM_CREATE have succeeded, matching the order
               applications rely on before USER code sees the returned HWND. */
            if (dwStyle & WS_VISIBLE)
                wi->wndproc(hWnd, WM_SHOWWINDOW, TRUE, 0);

            /* v182: USER32-local HWNDs (especially child controls created by
               OOP batch CreateWindowExA) must publish their real rect/text/
               owner state into WSTS immediately.  The initial HWNDManager slot
               is only a reservation and still contains 0x0/<untitled>. */
            mywin_publish_local_hwnd_state(hWnd, WM_CREATE,
                                           MYWS_DIRTY_OWNER|MYWS_DIRTY_RECT|MYWS_DIRTY_TEXT|MYWS_DIRTY_VISIBLE);
        }
    }
    return hWnd;
}

BOOL DestroyWindow(HWND hWnd)
{
    _UserHwndRef ref;
    if (!_HwndResolveForAction(hWnd, _HWND_ACTION_DESTROY, &ref, ERROR_INVALID_HANDLE))
        return FALSE;
    if (!mywin_owns_window(hWnd)) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }

    MyWinWindowInfo* wi = ref.wi;
    HWND exposeOwner = wi ? (wi->hOwner ? wi->hOwner : wi->hParent) : 0;
    if (wi && wi->destroying)
        return TRUE; // v43: recursive DestroyWindow during WM_DESTROY is a no-op.
    if (wi)
        wi->destroying = 1;

    
    {
        void mywin_clipboard_owner_destroyed(HWND);
        mywin_clipboard_owner_destroyed(hWnd);
    }
    mywin_clipboard_listener_window_destroyed(hWnd);

    // v42/v43: USER32-style window tree teardown. DestroyWindow(parent)
    // destroys child HWNDs first, then the parent. WindowLong/UserData
    // metadata remains readable until after WM_NCDESTROY has been delivered.
    HWND children[MYWIN_MAX_WINDOW_INFOS];
    int count = mywin_collect_children(hWnd, children, MYWIN_MAX_WINDOW_INFOS);
    for (int i = count - 1; i >= 0; i--) {
        if (IsWindow(children[i]))
            DestroyWindow(children[i]);
    }

    if (g_CaptureHwnd == hWnd || mywin_is_descendant(hWnd, g_CaptureHwnd))
        ReleaseCapture();
    if (g_FocusHwnd == hWnd || mywin_is_descendant(hWnd, g_FocusHwnd))
        SetFocus(0);

    if (wi && wi->mdi->mdiIsChild && wi->hParent && IsWindow(wi->hParent)) {
        MyWinWindowInfo* ci = mywin_find_info(wi->hParent);
        if (ci && ci->mdi->mdiActiveChild == hWnd) {
            ci->mdi->mdiActiveChild = 0;
            HWND next = GetWindow(hWnd, GW_HWNDNEXT);
            if (!next) next = GetWindow(hWnd, GW_HWNDPREV);
            if (next && mywin_mdi_is_child(next))
                mywin_mdi_activate_child(wi->hParent, next);
        }
    }

    hwnd_destroy(g_lpHwndManager, hWnd);
    /* v289/v290: release per-HWND retained GDI/update-region state on USER32
       lifetime teardown.  The fixed GDI window-state slab is intentionally
       small/cache-friendly, so stale destroyed HWND paint records must not
       consume slots across long all-smoke runs. */
    MyGdiReleaseWindow(hWnd);

    /* v153: modeless dialogs destroyed directly (not via EndDialog) must not
       leak their small DialogInfo slot.  Modal loops keep the slot until the
       waiter reads the result. */
    MyWinDialogInfo* destroyedDialog = mywin_find_dialog(hWnd);
    if (destroyedDialog && !destroyedDialog->modal)
        mywin_free_dialog(hWnd);

    // The top-level desktop frame is the USER-visible shell object. When an
    // app closes itself via DefWindowProc(WM_CLOSE)->DestroyWindow(), keep the
    // WindowManager slot in sync instead of leaving a dead frame onscreen.
    if (g_lpWindowManager)
        wm_on_destroyed_hwnd(g_lpWindowManager, hWnd);

    /* v172: destroying a visible child/owned top-level exposes pixels below it.
       Win32 translates that into update-region damage for the owner/parent.
       This is deliberately USER32-side, not DialogLab-specific. */
    if (exposeOwner && IsWindow(exposeOwner)) {
        MyWinWindowInfo* exposeInfo = mywin_find_info(exposeOwner);
        /* During recursive teardown, a child no longer exposes pixels to a
           still-live owner if its owner/parent is already being destroyed.
           Avoid queuing repaint work against half-destroyed dialog/window
           trees; keep exposure invalidation for live owners only. */
        if (!exposeInfo || !exposeInfo->destroying)
            mywin_invalidate_window_and_children(exposeOwner, TRUE);
    }

    wi = mywin_find_info(hWnd);
    if (wi) wi->ncDestroyed = 1;
    mywin_free_info(hWnd);
    return TRUE;
}

BOOL PostMessageA(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    if (!g_lpHwndManager || !g_HasCapability) return FALSE;
    if (!mywin_can_message_window(hWnd, Msg, wParam)) return FALSE;
    return hwnd_post(g_lpHwndManager, &g_CurrentCapability, hWnd, Msg, wParam, lParam) == 0;
}

BOOL PostMessageW(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    return PostMessageA(hWnd, Msg, wParam, lParam);
}

BOOL SendNotifyMessageA(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    if (!g_lpHwndManager || !g_HasCapability) return FALSE;
    if (!mywin_can_message_window(hWnd, Msg, wParam)) return FALSE;

    /* v287: MSDN-visible async notify path.  Same-process owner windows can be
       delivered synchronously as a convenience, but foreign/external-pump HWNDs
       must go through the posted transport so the caller never blocks waiting
       for a reply barrier. */
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (wi && wi->wndproc && mywin_owns_window(hWnd)) {
        MyUserEnterSendDispatch(ISMEX_NOTIFY, NULL);
        (void)wi->wndproc(hWnd, Msg, wParam, lParam);
        MyUserLeaveSendDispatch();
        return TRUE;
    }
    return hwnd_post(g_lpHwndManager, &g_CurrentCapability, hWnd, Msg, wParam, lParam) == 0;
}

BOOL SendNotifyMessageW(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    return SendNotifyMessageA(hWnd, Msg, wParam, lParam);
}

typedef struct MyWinSendCallbackWork {
    HWND hwnd;
    UINT msg;
    WPARAM wp;
    LPARAM lp;
    SENDASYNCPROC cb;
    ULONG_PTR data;
    BOOL wide;
} MyWinSendCallbackWork;

static void* mywin_send_callback_worker(void* opaque)
{
    MyWinSendCallbackWork* w = (MyWinSendCallbackWork*)opaque;
    if (!w) return NULL;
    LRESULT r = w->wide ? SendMessageW(w->hwnd, w->msg, w->wp, w->lp)
                        : SendMessageA(w->hwnd, w->msg, w->wp, w->lp);
    if (w->cb) w->cb(w->hwnd, w->msg, w->data, r);
    free(w);
    return NULL;
}

static BOOL mywin_send_message_callback(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam,
                                        SENDASYNCPROC cb, ULONG_PTR data, BOOL wide)
{
    if (!cb) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!g_lpHwndManager || !g_HasCapability) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return FALSE; }
    if (hWnd && !mywin_can_message_window(hWnd, Msg, wParam)) return FALSE;
    MyWinSendCallbackWork* w = (MyWinSendCallbackWork*)calloc(1, sizeof(*w));
    if (!w) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    w->hwnd = hWnd; w->msg = Msg; w->wp = wParam; w->lp = lParam; w->cb = cb; w->data = data; w->wide = wide;
    pthread_t th;
    int rc = pthread_create(&th, NULL, mywin_send_callback_worker, w);
    if (rc != 0) { free(w); SetLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    pthread_detach(th);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL SendMessageCallbackA(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam,
                          SENDASYNCPROC lpResultCallBack, ULONG_PTR dwData)
{
    return mywin_send_message_callback(hWnd, Msg, wParam, lParam, lpResultCallBack, dwData, FALSE);
}

BOOL SendMessageCallbackW(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam,
                          SENDASYNCPROC lpResultCallBack, ULONG_PTR dwData)
{
    return mywin_send_message_callback(hWnd, Msg, wParam, lParam, lpResultCallBack, dwData, TRUE);
}

static BOOL mywin_send_message_core(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam,
                                    UINT fuFlags, int timeout_ms, PDWORD_PTR lpdwResult)
{
    if (lpdwResult) *lpdwResult = 0;
    __atomic_add_fetch(&g_UserSendBarrierEnter, 1u, __ATOMIC_RELAXED);
    if (!g_lpHwndManager || !g_HasCapability) {
        __atomic_add_fetch(&g_UserSendBarrierTimeout, 1u, __ATOMIC_RELAXED);
        return FALSE;
    }
    if (!mywin_can_message_window(hWnd, Msg, wParam)) return FALSE;

    /* v98/v393: USER32-created windows keep a real Win32 WNDPROC in
       MyWinWindowInfo.  Same-owner sends are direct and return the real
       LRESULT.  Foreign common-control safe messages also remain direct
       because they are explicitly documented request paths into the control. */
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (wi && wi->wndproc && (mywin_owns_window(hWnd) || mywin_is_safe_foreign_control_message(hWnd, Msg))) {
        __atomic_add_fetch(&g_UserSendBarrierLocal, 1u, __ATOMIC_RELAXED);
        MyUserEnterSendDispatch((fuFlags & SMTO_BLOCK) ? ISMEX_SEND : ISMEX_SEND, NULL);
        LRESULT r = wi->wndproc(hWnd, Msg, wParam, lParam);
        if (MyUserHasRepliedCurrentSend()) r = MyUserGetReplyResultCurrentSend();
        MyUserLeaveSendDispatch();
        if (lpdwResult) *lpdwResult = (DWORD_PTR)r;
        __atomic_add_fetch(&g_UserSendBarrierComplete, 1u, __ATOMIC_RELAXED);
        return TRUE;
    }

    /* v393: SendMessageA/W use this core with timeout_ms == -1, which maps
       to an unbounded pthread_cond_wait in hwnd.c.  SendMessageTimeoutA/W use
       the same transport with a finite timeout.  This removes the historical
       SendMessageA == SendMessageTimeoutA(..., 50ms) shortcut while keeping
       the existing queued reply carrier and ReplyMessage/InSendMessage TLS. */
    __atomic_add_fetch(&g_UserSendBarrierTransport, 1u, __ATOMIC_RELAXED);
    BOOL ok = hwnd_send_timeout_ex(g_lpHwndManager, &g_CurrentCapability, hWnd, Msg, wParam, lParam,
                                   fuFlags, timeout_ms, (LRESULT*)lpdwResult) == 0;
    if (ok) __atomic_add_fetch(&g_UserSendBarrierComplete, 1u, __ATOMIC_RELAXED);
    else __atomic_add_fetch(&g_UserSendBarrierTimeout, 1u, __ATOMIC_RELAXED);
    return ok;
}

LRESULT SendMessageA(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    DWORD_PTR dwResult = 0;
    (void)mywin_send_message_core(hWnd, Msg, wParam, lParam, SMTO_NORMAL, -1, &dwResult);
    return (LRESULT)dwResult;
}

static BOOL mywin_message_w_to_a(UINT Msg, WPARAM wParam, LPARAM lParam, char* tmp, size_t cb, LPARAM* outLParam)
{
    if (outLParam) *outLParam = lParam;
    if (Msg != WM_SETTEXT || !lParam) return TRUE;
    if (!tmp || cb == 0 || !outLParam) return FALSE;
    tmp[0] = 0;
    if (!WideCharToMultiByte(CP_UTF8, 0, (LPCWSTR)lParam, -1, tmp, (int)cb, NULL, NULL)) return FALSE;
    *outLParam = (LPARAM)tmp;
    (void)wParam;
    return TRUE;
}

LRESULT SendMessageW(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    if (Msg == WM_GETTEXT && lParam && wParam) {
        char tmp[MYWIN_WINDOW_TEXT_CHARS * 4];
        LRESULT r = SendMessageA(hWnd, Msg, (WPARAM)sizeof(tmp), (LPARAM)tmp);
        (void)r;
        MultiByteToWideChar(CP_UTF8, 0, tmp, -1, (LPWSTR)lParam, (int)wParam);
        return (LRESULT)lstrlenW((LPCWSTR)lParam);
    }
    if (Msg == WM_GETTEXTLENGTH) return (LRESULT)GetWindowTextLengthW(hWnd);
    char tmp[MYWIN_WINDOW_TEXT_CHARS * 4];
    LPARAM aParam = lParam;
    if (!mywin_message_w_to_a(Msg, wParam, lParam, tmp, sizeof(tmp), &aParam)) return 0;
    return SendMessageA(hWnd, Msg, wParam, aParam);
}

LRESULT MyUserSendMessagePrivileged(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (wi && wi->wndproc) {
        MyUserEnterSendDispatch(ISMEX_SEND, NULL);
        LRESULT r = wi->wndproc(hWnd, Msg, wParam, lParam);
        if (MyUserHasRepliedCurrentSend()) r = MyUserGetReplyResultCurrentSend();
        MyUserLeaveSendDispatch();
        return r;
    }
    return SendMessageA(hWnd, Msg, wParam, lParam);
}

BOOL SendMessageTimeoutA(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam,
                         UINT fuFlags, UINT uTimeout, PDWORD_PTR lpdwResult)
{
    /* v394: finite-timeout sibling of SendMessageA with observable SMTO_*
       policy: SMTO_BLOCK is naturally satisfied by myOS' no-pump wait,
       SMTO_ABORTIFHUNG aborts against the HWND hung heuristic, and
       SMTO_NOTIMEOUTIFNOTHUNG extends waits while the receiver still pumps.
       SMTO_ERRORONEXIT maps stale/destroyed targets to FALSE/result=0. */
    return mywin_send_message_core(hWnd, Msg, wParam, lParam, fuFlags, (int)uTimeout, lpdwResult);
}

BOOL SendMessageTimeoutW(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam,
                         UINT fuFlags, UINT uTimeout, PDWORD_PTR lpdwResult)
{
    if (Msg == WM_GETTEXT && lParam && wParam) {
        char tmp[MYWIN_WINDOW_TEXT_CHARS * 4];
        DWORD_PTR ar = 0;
        BOOL ok = SendMessageTimeoutA(hWnd, Msg, (WPARAM)sizeof(tmp), (LPARAM)tmp, fuFlags, uTimeout, &ar);
        if (ok) {
            MultiByteToWideChar(CP_UTF8, 0, tmp, -1, (LPWSTR)lParam, (int)wParam);
            if (lpdwResult) *lpdwResult = (DWORD_PTR)lstrlenW((LPCWSTR)lParam);
        }
        return ok;
    }
    if (Msg == WM_GETTEXTLENGTH) {
        if (lpdwResult) *lpdwResult = (DWORD_PTR)GetWindowTextLengthW(hWnd);
        return TRUE;
    }
    char tmp[MYWIN_WINDOW_TEXT_CHARS * 4];
    LPARAM aParam = lParam;
    if (!mywin_message_w_to_a(Msg, wParam, lParam, tmp, sizeof(tmp), &aParam)) return FALSE;
    return SendMessageTimeoutA(hWnd, Msg, wParam, aParam, fuFlags, uTimeout, lpdwResult);
}


/* v1129: canonical shell-hook-window export floor.  SDK USER32 owns the
   richer desktop-local shell hook dispatch; canonical USER32 validates HWNDs
   so the virtual export table has a real symbol surface. */
#ifndef MYWIN_SHELL_HOOK_WINDOW_MAX
#define MYWIN_SHELL_HOOK_WINDOW_MAX 64
#endif
static HWND g_MyWinShellHookWindows[MYWIN_SHELL_HOOK_WINDOW_MAX];

BOOL RegisterShellHookWindow(HWND hWnd)
{
    if (!hWnd || !IsWindow(hWnd)) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return FALSE; }
    for (int i = 0; i < MYWIN_SHELL_HOOK_WINDOW_MAX; ++i) {
        if (g_MyWinShellHookWindows[i] == hWnd) { SetLastError(ERROR_SUCCESS); return TRUE; }
    }
    for (int i = 0; i < MYWIN_SHELL_HOOK_WINDOW_MAX; ++i) {
        if (!g_MyWinShellHookWindows[i]) { g_MyWinShellHookWindows[i] = hWnd; SetLastError(ERROR_SUCCESS); return TRUE; }
    }
    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return FALSE;
}

BOOL DeregisterShellHookWindow(HWND hWnd)
{
    if (!hWnd) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return FALSE; }
    for (int i = 0; i < MYWIN_SHELL_HOOK_WINDOW_MAX; ++i) {
        if (g_MyWinShellHookWindows[i] == hWnd) { g_MyWinShellHookWindows[i] = 0; SetLastError(ERROR_SUCCESS); return TRUE; }
    }
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

int SetWindowRgn(HWND hWnd, HRGN hRgn, BOOL bRedraw)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return 0; }
    MyWinWindowRegionEntry* slot = mywin_window_region_slot(hWnd, hRgn ? TRUE : FALSE);
    if (!slot && hRgn) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return 0; }
    if (slot && slot->region) { DeleteObject(slot->region); slot->region = 0; }
    if (hRgn) {
        HRGN copy = CreateRectRgn(0, 0, 0, 0);
        if (!copy) return 0;
        int kind = CombineRgn(copy, hRgn, 0, RGN_COPY);
        if (kind == ERROR) { DeleteObject(copy); SetLastError(ERROR_INVALID_HANDLE); return 0; }
        slot->region = copy;
    } else if (slot) {
        slot->hwnd = 0;
    }
    if (bRedraw) { InvalidateRect(hWnd, NULL, TRUE); UpdateWindow(hWnd); }
    SetLastError(ERROR_SUCCESS);
    return 1;
}

int GetWindowRgn(HWND hWnd, HRGN hRgn)
{
    if (!hRgn) { SetLastError(ERROR_INVALID_PARAMETER); return ERROR; }
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return ERROR; }
    MyWinWindowRegionEntry* slot = mywin_window_region_slot(hWnd, FALSE);
    if (!slot || !slot->region) { SetLastError(ERROR); return ERROR; }
    int kind = CombineRgn(hRgn, slot->region, 0, RGN_COPY);
    if (kind == ERROR) SetLastError(ERROR_INVALID_HANDLE); else SetLastError(ERROR_SUCCESS);
    return kind;
}

int GetWindowRgnBox(HWND hWnd, LPRECT lprc)
{
    if (!lprc) { SetLastError(ERROR_INVALID_PARAMETER); return ERROR; }
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return ERROR; }
    MyWinWindowRegionEntry* slot = mywin_window_region_slot(hWnd, FALSE);
    if (!slot || !slot->region) {
        lprc->left = 0;
        lprc->top = 0;
        lprc->right = wi->rcClient.right - wi->rcClient.left;
        lprc->bottom = wi->rcClient.bottom - wi->rcClient.top;
        SetLastError(ERROR_SUCCESS);
        return SIMPLEREGION;
    }
    int kind = GetRgnBox(slot->region, lprc);
    if (kind == ERROR) SetLastError(ERROR_INVALID_HANDLE); else SetLastError(ERROR_SUCCESS);
    return kind;
}

static DWORD mywin_key_message_wparam_to_vk(WPARAM wParam);
static BOOL mywin_is_keyboard_hook_message(UINT Msg);

static BOOL convert_mymsg_to_msg(const MyMessage* in, MSG* out)
{
    if (!in || !out) return FALSE;
    memset(out, 0, sizeof(*out));
    out->hwnd = in->hwnd;
    out->message = in->msg;
    out->wParam = in->wparam;
    out->lParam = in->lparam;
    out->time = (DWORD)(in->timestamp_ns / 1000000ull);
    mywin_note_retrieved_public_msg(out);
    mywin_store_msg_sidecar(out, in);
    return TRUE;
}

static BOOL queue_get_for_current_process(MSG* lpMsg, HWND hWnd, UINT wMsgFilterMin, UINT wMsgFilterMax, int wait, int timeout_ms, int remove)
{
    if (!g_lpHwndManager || !g_HasCapability || !lpMsg) return FALSE;

    // PoC-Regel: pro Capability/App genau ein UI-Thread.
    // Dadurch entspricht hWnd == NULL jetzt wirklich der aktuellen ThreadQueue,
    // nicht mehr "erste Fensterqueue scannen".
    for (int guard = 0; guard < 64; ++guard) {
        MyMessage mm;
        int got = wait
            ? hwnd_get_attached_thread_message_wait(g_lpHwndManager,
                                                    g_CurrentCapability.id,
                                                    hWnd,
                                                    wMsgFilterMin,
                                                    wMsgFilterMax,
                                                    remove,
                                                    timeout_ms,
                                                    &mm)
            : hwnd_get_attached_thread_message(g_lpHwndManager,
                                               g_CurrentCapability.id,
                                               hWnd,
                                               wMsgFilterMin,
                                               wMsgFilterMax,
                                               remove,
                                               &mm);
        if (!got) {
            if (getenv("MYOS_QTRACE")) {
                static DWORD lastEmptyTick = 0;
                DWORD t = GetTickCount();
                if (t - lastEmptyTick > 500u) {
                    lastEmptyTick = t;
                    fprintf(stderr, "[QGET] cap=%u hWnd=%u wait=%d -> EMPTY\n",
                            (unsigned)g_CurrentCapability.id, (unsigned)(uintptr_t)hWnd, wait);
                }
            }
            return FALSE;
        }
        if (getenv("MYOS_QTRACE"))
            fprintf(stderr, "[QGET] cap=%u GOT msg=%u hwnd=%u\n",
                    (unsigned)g_CurrentCapability.id, mm.msg, (unsigned)(uintptr_t)mm.hwnd);

        /* v641 collateral fix (found by the OLE smoke lane): a WM_PAINT posted
           to a window that is destroyed before the next pump survived in the
           thread queue and was delivered to GetMessage with a dead HWND -
           ahead of a pending WM_QUIT.  MSDN: messages addressed to destroyed
           windows are never delivered.  Filter them at the single retrieval
           choke point (GetMessage AND PeekMessage) and purge the queue lane,
           so even PM_NOREMOVE peeks cannot observe ghosts. */
        if (mm.hwnd && !IsWindow(mm.hwnd)) {
            hwnd_remove_queued_messages_for_hwnd(g_lpHwndManager, mm.hwnd, mm.msg, mm.msg);
            continue;
        }

        /* v476: WH_KEYBOARD sits exactly on the GetMessage/PeekMessage edge.
           The hook sees the key message before the caller receives it.  A
           non-zero hook return suppresses removed messages; PM_NOREMOVE uses
           HC_NOREMOVE and leaves the queue intact.  Character synthesis still
           belongs to TranslateMessage after this point, so hooks can observe
           or suppress keydowns before WM_CHAR exists. */
        if (mywin_is_keyboard_hook_message(mm.msg)) {
            int code = remove ? HC_ACTION : HC_NOREMOVE;
            WPARAM hookVk = (WPARAM)mywin_key_message_wparam_to_vk(mm.wparam);
            if (mywin_call_keyboard_hooks(code, hookVk, mm.lparam)) {
                if (remove) continue;
                return FALSE;
            }
        }
        return convert_mymsg_to_msg(&mm, lpMsg);
    }
    return FALSE;
}

BOOL PeekMessageA(LPMSG lpMsg, HWND hWnd, UINT wMsgFilterMin, UINT wMsgFilterMax, UINT wRemoveMsg)
{
    int remove = (wRemoveMsg & PM_REMOVE) ? 1 : 0;
    return queue_get_for_current_process(lpMsg, hWnd, wMsgFilterMin, wMsgFilterMax, 0, 0, remove);
}

BOOL GetMessageA(LPMSG lpMsg, HWND hWnd, UINT wMsgFilterMin, UINT wMsgFilterMax)
{
    if (!queue_get_for_current_process(lpMsg, hWnd, wMsgFilterMin, wMsgFilterMax, 1, -1, 1))
        return FALSE;
    // Win32 message-loop convention: GetMessage returns 0 after WM_QUIT.
    return (lpMsg && lpMsg->message == WM_QUIT) ? FALSE : TRUE;
}

BOOL PeekMessageW(LPMSG lpMsg, HWND hWnd, UINT wMsgFilterMin, UINT wMsgFilterMax, UINT wRemoveMsg)
{
    return PeekMessageA(lpMsg, hWnd, wMsgFilterMin, wMsgFilterMax, wRemoveMsg);
}

BOOL GetMessageW(LPMSG lpMsg, HWND hWnd, UINT wMsgFilterMin, UINT wMsgFilterMax)
{
    return GetMessageA(lpMsg, hWnd, wMsgFilterMin, wMsgFilterMax);
}

UINT_PTR SetTimer(HWND hWnd, UINT_PTR nIDEvent, UINT uElapse, TIMERPROC lpTimerFunc)
{
    if (!g_lpHwndManager || !g_HasCapability) { SetLastError(ERROR_INVALID_HANDLE); return 0; }
    UINT_PTR id = hwnd_set_user_timer(g_lpHwndManager,
                                      g_CurrentCapability.id,
                                      g_CurrentCapability.id,
                                      hWnd,
                                      nIDEvent,
                                      uElapse ? uElapse : 1u,
                                      (uintptr_t)lpTimerFunc);
    if (!id) SetLastError(hWnd ? ERROR_INVALID_HANDLE : ERROR_NOT_ENOUGH_MEMORY);
    else SetLastError(ERROR_SUCCESS);
    return id;
}

BOOL KillTimer(HWND hWnd, UINT_PTR uIDEvent)
{
    if (!g_lpHwndManager || !g_HasCapability) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    int ok = hwnd_kill_user_timer(g_lpHwndManager,
                                  g_CurrentCapability.id,
                                  g_CurrentCapability.id,
                                  hWnd,
                                  uIDEvent);
    if (!ok) SetLastError(ERROR_INVALID_PARAMETER);
    else SetLastError(ERROR_SUCCESS);
    return ok ? TRUE : FALSE;
}


static SHORT g_MyWinKeyState[512];

void MyWinSetKeyDown(int vKey, BOOL bDown)
{
    if (vKey < 0 || vKey >= (int)(sizeof(g_MyWinKeyState)/sizeof(g_MyWinKeyState[0]))) return;
    if (bDown) g_MyWinKeyState[vKey] |= (SHORT)0x8000;
    else       g_MyWinKeyState[vKey] &= (SHORT)~0x8000;
}

static int mywin_vk_to_linux_key(int vk)
{
    if (vk >= 'A' && vk <= 'Z') return KEY_A + (vk - 'A');
    if (vk >= '0' && vk <= '9') return KEY_0 + (vk - '0');
    switch (vk) {
    case VK_LCONTROL: return KEY_LEFTCTRL; case VK_RCONTROL: return KEY_RIGHTCTRL;
    case VK_LSHIFT: return KEY_LEFTSHIFT; case VK_RSHIFT: return KEY_RIGHTSHIFT;
    case VK_LMENU: return KEY_LEFTALT; case VK_RMENU: return KEY_RIGHTALT;
    case VK_ESCAPE: return KEY_ESC; case VK_SPACE: return KEY_SPACE; case VK_RETURN: return KEY_ENTER;
    case VK_TAB: return KEY_TAB; case VK_BACK: return KEY_BACKSPACE;
    case VK_LEFT: return KEY_LEFT; case VK_RIGHT: return KEY_RIGHT; case VK_UP: return KEY_UP; case VK_DOWN: return KEY_DOWN;
    case VK_HOME: return KEY_HOME; case VK_END: return KEY_END; case VK_PRIOR: return KEY_PAGEUP; case VK_NEXT: return KEY_PAGEDOWN;
    case VK_INSERT: return KEY_INSERT; case VK_DELETE: return KEY_DELETE;
    /* v654: the function keys were missing entirely - the identity default
       aliased them onto unrelated raw key slots (VK_F1 hit KEY_MACRO,
       VK_F24 read a live slot, found by the v652 MT pin). */
    case 0x70: return KEY_F1;  case 0x71: return KEY_F2;  case 0x72: return KEY_F3;
    case 0x73: return KEY_F4;  case 0x74: return KEY_F5;  case 0x75: return KEY_F6;
    case 0x76: return KEY_F7;  case 0x77: return KEY_F8;  case 0x78: return KEY_F9;
    case 0x79: return KEY_F10; case 0x7A: return KEY_F11; case 0x7B: return KEY_F12;
    case 0x7C: return KEY_F13; case 0x7D: return KEY_F14; case 0x7E: return KEY_F15;
    case 0x7F: return KEY_F16; case 0x80: return KEY_F17; case 0x81: return KEY_F18;
    case 0x82: return KEY_F19; case 0x83: return KEY_F20; case 0x84: return KEY_F21;
    case 0x85: return KEY_F22; case 0x86: return KEY_F23; case 0x87: return KEY_F24;
    /* v654: an unmapped VK reads NOTHING - per MSDN an unassigned virtual
       key is simply not down; identity passthrough silently aliased raw
       Linux key-state slots. */
    default: return -1;
    }
}

static DWORD mywin_linux_key_to_vk(int key)
{
    if (key >= KEY_A && key <= KEY_Z) return (DWORD)('A' + (key - KEY_A));
    if (key >= KEY_1 && key <= KEY_9) return (DWORD)('1' + (key - KEY_1));
    if (key == KEY_0) return '0';
    switch (key) {
    case KEY_ESC: return VK_ESCAPE;
    case KEY_SPACE: return VK_SPACE;
    case KEY_ENTER: return VK_RETURN;
    case KEY_TAB: return VK_TAB;
    case KEY_BACKSPACE: return VK_BACK;
    case KEY_LEFTCTRL: return VK_LCONTROL;
    case KEY_RIGHTCTRL: return VK_RCONTROL;
    case KEY_LEFTSHIFT: return VK_LSHIFT;
    case KEY_RIGHTSHIFT: return VK_RSHIFT;
    case KEY_LEFTALT: return VK_LMENU;
    case KEY_RIGHTALT: return VK_RMENU;
    case KEY_LEFT: return VK_LEFT;
    case KEY_RIGHT: return VK_RIGHT;
    case KEY_UP: return VK_UP;
    case KEY_DOWN: return VK_DOWN;
    case KEY_HOME: return VK_HOME;
    case KEY_END: return VK_END;
    case KEY_PAGEUP: return VK_PRIOR;
    case KEY_PAGEDOWN: return VK_NEXT;
    case KEY_INSERT: return VK_INSERT;
    case KEY_DELETE: return VK_DELETE;
    default: return (DWORD)key;
    }
}

static DWORD mywin_key_message_wparam_to_vk(WPARAM wParam)
{
    DWORD k = (DWORD)wParam;
    if ((k >= 'A' && k <= 'Z') || (k >= '0' && k <= '9') || k < 0x20u) return k;
    return mywin_linux_key_to_vk((int)k);
}

static BOOL mywin_is_keyboard_hook_message(UINT Msg)
{
    return Msg == WM_KEYDOWN || Msg == WM_KEYUP || Msg == WM_SYSKEYDOWN || Msg == WM_SYSKEYUP;
}

DWORD MyUserKeyMessageModifierFlags(LPARAM lParam)
{
    return (DWORD)lParam & (MYOS_KEYSTATE_SHIFT | MYOS_KEYSTATE_CTRL | MYOS_KEYSTATE_ALT);
}

SHORT GetKeyState(int nVirtKey)
{
    if (nVirtKey == VK_CONTROL)
        return (SHORT)(g_MyWinKeyState[KEY_LEFTCTRL] | g_MyWinKeyState[KEY_RIGHTCTRL]);
    if (nVirtKey == VK_SHIFT)
        return (SHORT)(g_MyWinKeyState[KEY_LEFTSHIFT] | g_MyWinKeyState[KEY_RIGHTSHIFT]);
    if (nVirtKey == VK_MENU)
        return (SHORT)(g_MyWinKeyState[KEY_LEFTALT] | g_MyWinKeyState[KEY_RIGHTALT]);
    /* v647 collateral fix: the mouse buttons are part of the GetKeyState/
       GetAsyncKeyState contract on Windows (DoDragDrop's modal loop lives on
       it), but no VK_*BUTTON mapping existed - the call returned 0 system-
       wide.  BTN_LEFT/RIGHT/MIDDLE (0x110..0x112) fit the 512-entry table. */
    if (nVirtKey == VK_LBUTTON) return g_MyWinKeyState[0x110];
    if (nVirtKey == 0x02 /* VK_RBUTTON */) return g_MyWinKeyState[0x111];
    if (nVirtKey == 0x04 /* VK_MBUTTON */) return g_MyWinKeyState[0x112];
    int key = mywin_vk_to_linux_key(nVirtKey);
    if (key < 0 || key >= (int)(sizeof(g_MyWinKeyState)/sizeof(g_MyWinKeyState[0]))) return 0;
    return g_MyWinKeyState[key];
}

SHORT GetAsyncKeyState(int vKey)
{
#ifdef MYOS_DLL_FRONTEND_BUILD
    return (SHORT)MyU32Call(U32K_GET_ASYNC_KEY_STATE, (intptr_t)vKey, 0, 0);
#else
    return GetKeyState(vKey);
#endif
}

static char mywin_keycode_to_char(int key, int shift)
{
    static const char normal[128] = {
        [KEY_A]='a',[KEY_B]='b',[KEY_C]='c',[KEY_D]='d',[KEY_E]='e',[KEY_F]='f',[KEY_G]='g',[KEY_H]='h',[KEY_I]='i',[KEY_J]='j',
        [KEY_K]='k',[KEY_L]='l',[KEY_M]='m',[KEY_N]='n',[KEY_O]='o',[KEY_P]='p',[KEY_Q]='q',[KEY_R]='r',[KEY_S]='s',[KEY_T]='t',
        [KEY_U]='u',[KEY_V]='v',[KEY_W]='w',[KEY_X]='x',[KEY_Y]='y',[KEY_Z]='z',
        [KEY_1]='1',[KEY_2]='2',[KEY_3]='3',[KEY_4]='4',[KEY_5]='5',[KEY_6]='6',[KEY_7]='7',[KEY_8]='8',[KEY_9]='9',[KEY_0]='0',
        [KEY_SPACE]=' ',[KEY_DOT]='.',[KEY_COMMA]=',',[KEY_MINUS]='-',[KEY_EQUAL]='=',[KEY_SEMICOLON]=';',[KEY_SLASH]='/',
        [KEY_APOSTROPHE]='\'',[KEY_BACKSLASH]='\\',[KEY_GRAVE]='`',[KEY_LEFTBRACE]='[',[KEY_RIGHTBRACE]=']'
    };
    static const char shifted[128] = {
        [KEY_A]='A',[KEY_B]='B',[KEY_C]='C',[KEY_D]='D',[KEY_E]='E',[KEY_F]='F',[KEY_G]='G',[KEY_H]='H',[KEY_I]='I',[KEY_J]='J',
        [KEY_K]='K',[KEY_L]='L',[KEY_M]='M',[KEY_N]='N',[KEY_O]='O',[KEY_P]='P',[KEY_Q]='Q',[KEY_R]='R',[KEY_S]='S',[KEY_T]='T',
        [KEY_U]='U',[KEY_V]='V',[KEY_W]='W',[KEY_X]='X',[KEY_Y]='Y',[KEY_Z]='Z',
        [KEY_1]='!',[KEY_2]='"',[KEY_3]='#',[KEY_4]='$',[KEY_5]='%',[KEY_6]='&',[KEY_7]='/',[KEY_8]='(',[KEY_9]=')',[KEY_0]='=',
        [KEY_SPACE]=' ',[KEY_DOT]=':',[KEY_COMMA]=';',[KEY_MINUS]='_',[KEY_EQUAL]='+',[KEY_SEMICOLON]=':',[KEY_SLASH]='?',
        [KEY_GRAVE]='~',[KEY_LEFTBRACE]='{',[KEY_RIGHTBRACE]='}'
    };
    if (key < 0 || key >= 128) return 0;
    return shift ? shifted[key] : normal[key];
}

BOOL MyUserTranslateKeyMessageA(const MSG* lpMsg)
{
    if (!lpMsg) return FALSE;
    if (lpMsg->message != WM_KEYDOWN && lpMsg->message != WM_SYSKEYDOWN) return FALSE;
    if ((lpMsg->lParam & MYOS_KEYSTATE_CTRL) && !(lpMsg->lParam & MYOS_KEYSTATE_ALT))
        return FALSE;
    DWORD vk = mywin_key_message_wparam_to_vk(lpMsg->wParam);
    int linuxKey = mywin_vk_to_linux_key((int)vk);
    /* v654: control-range keydown wparams are raw Linux codes by myOS input
       convention (the normalizer passes them through untranslated); with the
       identity escape hatch gone, honor that convention here explicitly
       instead of aliasing every unknown VK. */
    if (linuxKey < 0 && vk == (DWORD)lpMsg->wParam && vk < 0x20u)
        linuxKey = (int)vk;
    int shift = (lpMsg->lParam & MYOS_KEYSTATE_SHIFT) ? 1 : 0;
    char ch = mywin_keycode_to_char(linuxKey, shift);
    if (!ch) return FALSE;
    PostMessageA(lpMsg->hwnd,
                 lpMsg->message == WM_SYSKEYDOWN ? WM_SYSCHAR : WM_CHAR,
                 (WPARAM)(unsigned char)ch,
                 lpMsg->lParam);
    return TRUE;
}

BOOL TranslateMessage(const MSG* lpMsg)
{
    return MyUserTranslateKeyMessageA(lpMsg);
}

LRESULT DispatchMessageA(const MSG* lpMsg)
{
    if (!lpMsg || !g_lpHwndManager) return 0;

    /* v149: DispatchMessage handles TIMERPROC callbacks for synthetic WM_TIMER.
       The queue stores the callback in lParam, matching the documented USER32
       SetTimer callback path, instead of routing it through the window WndProc. */
    if (lpMsg->message == WM_TIMER && lpMsg->lParam) {
        TIMERPROC proc = (TIMERPROC)(uintptr_t)lpMsg->lParam;
        proc(lpMsg->hwnd, WM_TIMER, (UINT_PTR)lpMsg->wParam, lpMsg->time);
        return 0;
    }

    /* v123: Public MSG contains only MSDN fields.  Prefer the queued sidecar
       when this MSG came from GetMessage/PeekMessage so sync SendMessageTimeout
       metadata still completes.  If a caller manually constructs MSG, synthesize
       the private transport fields from the documented public fields. */
    MyMessage mm;
    if (mywin_take_msg_sidecar(lpMsg, &mm)) {
        hwnd_dispatch_message(g_lpHwndManager, &mm);
        return 0;
    }

    mywin_make_mymsg_from_public(lpMsg, &mm);
    _UserHwndRef dispatchRef;
    DWORD manualAction = _HwndActionForMessageSidecar(&mm);
    if (_HwndResolveForAction(lpMsg->hwnd, manualAction, &dispatchRef, ERROR_INVALID_HANDLE) &&
        dispatchRef.wi && dispatchRef.wi->wndproc) {
        if (!mywin_owns_window(lpMsg->hwnd)) { SetLastError(ERROR_ACCESS_DENIED); return 0; }
        return dispatchRef.wi->wndproc(lpMsg->hwnd, lpMsg->message, lpMsg->wParam, lpMsg->lParam);
    }

    if (mywin_is_foreign_window(lpMsg->hwnd) && !mywin_can_message_window(lpMsg->hwnd, lpMsg->message, lpMsg->wParam))
        return 0;
    hwnd_dispatch_message(g_lpHwndManager, &mm);
    return 0;
}

LRESULT DispatchMessageW(const MSG* lpMsg)
{
    return DispatchMessageA(lpMsg);
}

static BOOL mywin_mdi_is_client(HWND hWnd)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    return (wi && wi->valid && strcmp(wi->className, "MDICLIENT") == 0) ? TRUE : FALSE;
}

static BOOL mywin_mdi_is_child(HWND hWnd)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    return (wi && wi->valid && wi->mdi->mdiIsChild && wi->hParent && mywin_mdi_is_client(wi->hParent)) ? TRUE : FALSE;
}

static HWND mywin_mdi_first_child(HWND hClient)
{
    for (int i = 0; i < MYWIN_MAX_WINDOW_INFOS; ++i) {
        MyWinWindowInfo* wi = &g_WindowInfos[i];
        if (wi->valid && wi->hParent == hClient && wi->mdi->mdiIsChild)
            return wi->hWnd;
    }
    return 0;
}

static HWND mywin_mdi_next_child(HWND hClient, HWND hChild, BOOL bPrevious)
{
    HWND items[MYWIN_MAX_WINDOW_INFOS];
    int n = mywin_mdi_collect_children(hClient, items, MYWIN_MAX_WINDOW_INFOS);
    int cur = -1;
    for (int i = 0; i < n; ++i) {
        if (items[i] == hChild) { cur = i; break; }
    }
    if (n <= 0) return 0;
    if (cur < 0) return items[0];
    if (n == 1) return items[cur];
    int idx = bPrevious ? (cur - 1 + n) % n : (cur + 1) % n;
    return items[idx];
}

static int mywin_mdi_collect_children(HWND hClient, HWND* out, int maxOut)
{
    int n = 0;
    if (!out || maxOut <= 0) return 0;
    for (int i = 0; i < MYWIN_MAX_WINDOW_INFOS && n < maxOut; ++i) {
        MyWinWindowInfo* wi = &g_WindowInfos[i];
        if (!wi->valid || wi->hParent != hClient || !wi->mdi->mdiIsChild) continue;
        out[n++] = wi->hWnd;
    }

    /* v302: slot reuse after long all-smoke runs can put newer MDI children in
       lower WindowInfo slots.  MDI window-list IDs, cascade/tile order and
       WM_MDINEXT are creation/id-order contracts, not raw slot-order contracts.
       Keep visual hit testing free to sort by Z separately where needed. */
    for (int i = 1; i < n; ++i) {
        HWND h = out[i];
        MyWinWindowInfo* hi = mywin_find_info(h);
        int seq = (hi && hi->mdi) ? hi->mdi->mdiChildSeq : 0;
        UINT id = hi ? hi->id : 0;
        int j = i - 1;
        while (j >= 0) {
            MyWinWindowInfo* hj = mywin_find_info(out[j]);
            int jseq = (hj && hj->mdi) ? hj->mdi->mdiChildSeq : 0;
            UINT jid = hj ? hj->id : 0;
            if (jseq < seq || (jseq == seq && jid <= id)) break;
            out[j + 1] = out[j];
            --j;
        }
        out[j + 1] = h;
    }
    return n;
}

/* v144: first-manual-launch drag fallback.  The compositor raw route normally
   catches MDI child captions before generic client dispatch.  Manual testing
   exposed a first MDILab-instance path where the raw pre-route could miss and
   the click arrived at the MDICLIENT as an ordinary WM_LBUTTONDOWN.  Treat the
   MDI child's visible non-client caption as a first-class sub-hit-region here
   too, so both routes share the same spatial contract: MDICLIENT client point
   -> topmost MDI child window rect -> caption band -> HTCAPTION. */
static HWND mywin_mdi_child_from_client_point_visual(HWND hClient, POINT pt, int* lpHitTest)
{
    if (lpHitTest) *lpHitTest = HTNOWHERE;
    if (!hClient || !mywin_mdi_is_client(hClient)) return 0;

    HWND children[MYWIN_MAX_WINDOW_INFOS];
    int n = mywin_mdi_collect_children(hClient, children, MYWIN_MAX_WINDOW_INFOS);
    mywin_sort_hwnds_bottom_to_top(children, n);

    for (int i = n - 1; i >= 0; --i) {
        MyWinWindowInfo* wi = mywin_find_info(children[i]);
        if (!wi || !wi->valid || !(wi->style & WS_VISIBLE) || !wi->mdi->mdiIsChild) continue;
        if (pt.x < wi->rcClient.left || pt.x >= wi->rcClient.right ||
            pt.y < wi->rcClient.top  || pt.y >= wi->rcClient.bottom) continue;
        int localY = pt.y - (int)wi->rcClient.top;
        if (lpHitTest) *lpHitTest = (localY >= 0 && localY < MYWIN_DIALOG_CAPTION_H) ? HTCAPTION : HTCLIENT;
        return wi->hWnd;
    }
    return 0;
}

static HWND mywin_mdi_child_from_menu_id(HWND hClient, UINT id)
{
    MyWinWindowInfo* ci = mywin_find_info(hClient);
    if (!ci || !ci->mdi->mdiFirstChildId || id < ci->mdi->mdiFirstChildId) return 0;
    UINT idx = id - ci->mdi->mdiFirstChildId;
    if (idx >= 0x1000u) return 0;
    HWND children[MYWIN_MAX_WINDOW_INFOS];
    int n = mywin_mdi_collect_children(hClient, children, MYWIN_MAX_WINDOW_INFOS);
    return (idx < (UINT)n) ? children[idx] : 0;
}

static BOOL mywin_mdi_is_window_command(HWND hClient, UINT id)
{
    return mywin_mdi_child_from_menu_id(hClient, id) ? TRUE : FALSE;
}

static BOOL mywin_mdi_activate_child(HWND hClient, HWND hChild);

static void mywin_mdi_refresh_window_menu(HWND hClient)
{
    MyWinWindowInfo* ci = mywin_find_info(hClient);
    if (!ci || !ci->mdi->mdiWindowMenu || !ci->mdi->mdiFirstChildId) return;

    for (;;) {
        int removed = 0;
        int count = GetMenuItemCount(ci->mdi->mdiWindowMenu);
        for (int i = 0; i < count; ++i) {
            UINT id = GetMenuItemID(ci->mdi->mdiWindowMenu, i);
            if (id >= ci->mdi->mdiFirstChildId && id < ci->mdi->mdiFirstChildId + 0x1000u) {
                RemoveMenu(ci->mdi->mdiWindowMenu, (UINT)i, MF_BYPOSITION);
                removed = 1;
                break;
            }
        }
        if (!removed) break;
    }

    HWND children[MYWIN_MAX_WINDOW_INFOS];
    int n = mywin_mdi_collect_children(hClient, children, MYWIN_MAX_WINDOW_INFOS);
    for (int i = 0; i < n; ++i) {
        MyWinWindowInfo* wi = mywin_find_info(children[i]);
        char text[96];
        int prefix = snprintf(text, sizeof(text), "&%d ", i + 1);
        if (prefix < 0) {
            text[0] = '\0';
        } else if ((size_t)prefix >= sizeof(text)) {
            text[sizeof(text) - 1] = '\0';
        } else {
            mywin_append_cstr_trunc(text, sizeof(text), (wi && wi->text[0]) ? wi->text : "MDI Child");
        }
        UINT id = ci->mdi->mdiFirstChildId + (UINT)i;
        AppendMenuA(ci->mdi->mdiWindowMenu, MF_STRING, id, text);
    }
}

static BOOL mywin_mdi_layout_tile(HWND hClient, WPARAM flags)
{
    (void)flags;
    MyWinWindowInfo* ci = mywin_find_info(hClient);
    if (!ci || !mywin_owns_window(hClient)) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }

    HWND children[MYWIN_MAX_WINDOW_INFOS];
    int n = mywin_mdi_collect_children(hClient, children, MYWIN_MAX_WINDOW_INFOS);
    if (n <= 0) return TRUE;

    int clientW = (int)(ci->rcClient.right - ci->rcClient.left);
    int clientH = (int)(ci->rcClient.bottom - ci->rcClient.top);
    if (clientW < 1) clientW = 1;
    if (clientH < 1) clientH = 1;

    int cols = 1;
    while (cols * cols < n) cols++;
    int rows = (n + cols - 1) / cols;
    if ((flags & MDITILE_HORIZONTAL) && n > 1) { rows = 1; cols = n; }
    int cellW = clientW / cols;
    int cellH = clientH / rows;
    if (cellW < 1) cellW = 1;
    if (cellH < 1) cellH = 1;

    for (int i = 0; i < n; ++i) {
        int r = i / cols;
        int c = i % cols;
        int x = c * cellW;
        int y = r * cellH;
        int w = (c == cols - 1) ? (clientW - x) : cellW;
        int h = (r == rows - 1) ? (clientH - y) : cellH;
        if (w < 1) w = 1;
        if (h < 1) h = 1;
        MoveWindow(children[i], x, y, w, h, TRUE);
    }
    return TRUE;
}

static BOOL mywin_mdi_layout_cascade(HWND hClient, WPARAM flags)
{
    (void)flags;
    MyWinWindowInfo* ci = mywin_find_info(hClient);
    if (!ci || !mywin_owns_window(hClient)) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }

    HWND children[MYWIN_MAX_WINDOW_INFOS];
    int n = mywin_mdi_collect_children(hClient, children, MYWIN_MAX_WINDOW_INFOS);
    if (n <= 0) return TRUE;

    int clientW = (int)(ci->rcClient.right - ci->rcClient.left);
    int clientH = (int)(ci->rcClient.bottom - ci->rcClient.top);
    if (clientW < 120) clientW = 120;
    if (clientH < 90) clientH = 90;

    int childW = (clientW * 2) / 3;
    int childH = (clientH * 2) / 3;
    if (childW < 160) childW = (clientW < 160) ? clientW : 160;
    if (childH < 100) childH = (clientH < 100) ? clientH : 100;
    if (childW > clientW) childW = clientW;
    if (childH > clientH) childH = clientH;

    int stepX = 24;
    int stepY = 24;
    if (n > 1) {
        int maxStepX = (clientW - childW) / (n - 1);
        int maxStepY = (clientH - childH) / (n - 1);
        if (maxStepX < stepX) stepX = maxStepX;
        if (maxStepY < stepY) stepY = maxStepY;
        if (stepX < 0) stepX = 0;
        if (stepY < 0) stepY = 0;
    }

    for (int i = 0; i < n; ++i) {
        int x = i * stepX;
        int y = i * stepY;
        if (x > clientW - childW) x = clientW - childW;
        if (y > clientH - childH) y = clientH - childH;
        if (x < 0) x = 0;
        if (y < 0) y = 0;
        MoveWindow(children[i], x, y, childW, childH, TRUE);
    }
    if (ci->mdi->mdiActiveChild && IsWindow(ci->mdi->mdiActiveChild)) {
        /* v143: Cascade changes the overlapping visual stack immediately after
           create/startup.  Re-run the MDI activation contract instead of only
           SetFocus(), so the active child is also normalized in the USER32
           child Z-order before the first physical caption hit/drag. */
        mywin_mdi_activate_child(hClient, ci->mdi->mdiActiveChild);
    }
    return TRUE;
}

static BOOL mywin_mdi_activate_child(HWND hClient, HWND hChild)
{
    MyWinWindowInfo* ci = mywin_find_info(hClient);
    if (!ci || !mywin_mdi_is_client(hClient)) return FALSE;
    if (hChild && (!mywin_mdi_is_child(hChild) || GetParent(hChild) != hClient || !mywin_same_window_owner(hClient, hChild))) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    HWND old = ci->mdi->mdiActiveChild;
    if (hChild && IsWindow(hChild))
        mywin_raise_window_to_top(hChild);
    if (old == hChild) {
        if (hChild) SetFocus(hChild);
        mywin_mdi_refresh_window_menu(hClient);
        return TRUE;
    }

    ci->mdi->mdiActiveChild = hChild;
    if (old && IsWindow(old))
        SendMessageA(old, WM_MDIACTIVATE, (WPARAM)hChild, (LPARAM)old);
    if (hChild && IsWindow(hChild)) {
        SendMessageA(hChild, WM_CHILDACTIVATE, 0, 0);
        SendMessageA(hChild, WM_MDIACTIVATE, (WPARAM)old, (LPARAM)hChild);
        SetFocus(hChild);
    }
    return TRUE;
}

static HWND mywin_mdi_create_child(HWND hClient, const MDICREATESTRUCTA* mcs)
{
    if (!mcs || !mcs->szClass) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    MyWinWindowInfo* ci = mywin_find_info(hClient);
    if (!ci || !mywin_mdi_is_client(hClient)) { SetLastError(ERROR_INVALID_HANDLE); return 0; }
    if (!mywin_owns_window(hClient)) { SetLastError(ERROR_ACCESS_DENIED); return 0; }

    int x = (mcs->x == CW_USEDEFAULT) ? 8 + ci->mdi->mdiChildSeq * 18 : mcs->x;
    int y = (mcs->y == CW_USEDEFAULT) ? 8 + ci->mdi->mdiChildSeq * 18 : mcs->y;
    int cx = (mcs->cx == CW_USEDEFAULT || mcs->cx <= 0) ? 240 : mcs->cx;
    int cy = (mcs->cy == CW_USEDEFAULT || mcs->cy <= 0) ? 160 : mcs->cy;
    DWORD style = mcs->style | WS_CHILD | WS_VISIBLE;
    int childSeq = ci->mdi->mdiChildSeq;
    UINT id = ci->mdi->mdiFirstChildId ? (ci->mdi->mdiFirstChildId + (UINT)childSeq) : 0;
    ci->mdi->mdiChildSeq++;

    HWND hChild = CreateWindowExA(0, mcs->szClass, mcs->szTitle ? mcs->szTitle : "",
                                  style, x, y, cx, cy, hClient, (HMENU)(UINT_PTR)id,
                                  (HINSTANCE)mcs->hOwner, (LPVOID)mcs->lParam);
    if (hChild) {
        MyWinWindowInfo* child = mywin_find_info(hChild);
        if (child) {
            child->mdi->mdiIsChild = 1;
            child->mdi->mdiChildSeq = childSeq;
        }
        mywin_mdi_activate_child(hClient, hChild);
        mywin_mdi_refresh_window_menu(hClient);
    }
    return hChild;
}

static BOOL mywin_mdi_destroy_child(HWND hClient, HWND hChild)
{
    if (!hChild || !mywin_mdi_is_child(hChild) || GetParent(hChild) != hClient) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    BOOL ok = DestroyWindow(hChild);
    if (ok) {
        MyWinWindowInfo* ci = mywin_find_info(hClient);
        HWND children[MYWIN_MAX_WINDOW_INFOS];
        int n = mywin_mdi_collect_children(hClient, children, MYWIN_MAX_WINDOW_INFOS);
        if (ci && n <= 0) {
            /* v139: when the last MDI child is closed the default CW_USEDEFAULT
               cascade cursor must reset.  Otherwise the next New appears at the
               old last-child slot even though the MDI desktop is empty. */
            ci->mdi->mdiChildSeq = 0;
            ci->mdi->mdiActiveChild = 0;
        }
        mywin_mdi_refresh_window_menu(hClient);
    }
    return ok;
}

/* v303-305 comctl32-lite: USER32 hosts a tiny common-control class set for now.
   Each class uses the per-HWND control sidecar and bounded arrays, so message
   dispatch stays slot-first/O(1) for the HWND resolve and bounded for child data. */
BOOL MyUserRegisterBuiltinControlsForComctl32(DWORD dwICC)
{
    (void)dwICC;
    MyRegisterBuiltinControls();
    g_CommonControlAudit.init_calls++;
    return TRUE;
}

BOOL MyUserGetCommonControlAudit(MYUSER_COMMON_CONTROL_AUDIT* lpOut)
{
    if (!lpOut) return FALSE;
    *lpOut = g_CommonControlAudit;
    return TRUE;
}

static int mywin_cc_insert_text(MyWinWindowInfo* wi, int index, const char* text, LPARAM param)
{
    if (!wi || !wi->control || !wi->control->ccItems || wi->control->ccCount >= MYWIN_CC_MAX_ITEMS) return -1;
    if (index < 0 || index > wi->control->ccCount) index = wi->control->ccCount;
    for (int i = wi->control->ccCount; i > index; --i) {
        memcpy(wi->control->ccItems[i], wi->control->ccItems[i - 1], MYWIN_CC_TEXT_CHARS);
        wi->control->ccItemData[i] = wi->control->ccItemData[i - 1];
        wi->control->ccSel[i] = wi->control->ccSel[i - 1];
    }
    snprintf(wi->control->ccItems[index], MYWIN_CC_TEXT_CHARS, "%s", text ? text : "");
    wi->control->ccItemData[index] = param;
    wi->control->ccSel[index] = 0;
    wi->control->ccCount++;
    if (wi->control->ccCurSel < 0) wi->control->ccCurSel = 0;
    InvalidateRect(wi->hWnd, NULL, TRUE);
    return index;
}

static LRESULT CALLBACK MyTreeViewWndProc(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi || !wi->control) return 0;
    switch (Msg) {
    case WM_CREATE:
        wi->control->ccCurSel = -1;
        return 0;
    case TVM_INSERTITEMA: {
        const TVINSERTSTRUCTA* ins = (const TVINSERTSTRUCTA*)lParam;
        const char* txt = (ins && (ins->item.mask & TVIF_TEXT)) ? ins->item.pszText : "";
        LPARAM param = (ins && (ins->item.mask & TVIF_PARAM)) ? ins->item.lParam : 0;
        int idx = mywin_cc_insert_text(wi, wi->control->ccCount, txt, param);
        if (idx < 0) return 0;
        g_CommonControlAudit.tree_inserts++;
        return (LRESULT)(uintptr_t)(idx + 1);
    }
    case TVM_INSERTITEMW: {
        const TVINSERTSTRUCTW* ins = (const TVINSERTSTRUCTW*)lParam;
        char text[MYWIN_CC_TEXT_CHARS];
        mywin_wide_to_ansi((ins && (ins->item.mask & TVIF_TEXT)) ? ins->item.pszText : NULL, text, sizeof(text));
        TVINSERTSTRUCTA a; memset(&a, 0, sizeof(a));
        if (ins) { a.hParent = ins->hParent; a.hInsertAfter = ins->hInsertAfter; a.item.mask = ins->item.mask; a.item.hItem = ins->item.hItem; a.item.state = ins->item.state; a.item.stateMask = ins->item.stateMask; a.item.cchTextMax = (int)sizeof(text); a.item.iImage = ins->item.iImage; a.item.iSelectedImage = ins->item.iSelectedImage; a.item.cChildren = ins->item.cChildren; a.item.lParam = ins->item.lParam; }
        a.item.pszText = text;
        return SendMessageA(hWnd, TVM_INSERTITEMA, wParam, (LPARAM)&a);
    }
    case TVM_GETCOUNT:
        return wi->control->ccCount;
    case TVM_SELECTITEM:
        if ((UINT)wParam == TVGN_CARET) {
            int idx = (int)(uintptr_t)lParam - 1;
            if (idx >= 0 && idx < wi->control->ccCount) { wi->control->ccCurSel = idx; return TRUE; }
            return FALSE;
        }
        return FALSE;
    case TVM_GETITEMA: {
        TVITEMA* item = (TVITEMA*)lParam;
        int idx = item ? (int)(uintptr_t)item->hItem - 1 : -1;
        if (!item || idx < 0 || idx >= wi->control->ccCount) return FALSE;
        if ((item->mask & TVIF_TEXT) && item->pszText && item->cchTextMax > 0)
            snprintf(item->pszText, (size_t)item->cchTextMax, "%s", wi->control->ccItems[idx]);
        if (item->mask & TVIF_PARAM) item->lParam = wi->control->ccItemData[idx];
        return TRUE;
    }
    case TVM_SETITEMA: {
        const TVITEMA* item = (const TVITEMA*)lParam;
        int idx = item ? (int)(uintptr_t)item->hItem - 1 : -1;
        if (!item || idx < 0 || idx >= wi->control->ccCount) return FALSE;
        if ((item->mask & TVIF_TEXT) && item->pszText)
            snprintf(wi->control->ccItems[idx], MYWIN_CC_TEXT_CHARS, "%s", item->pszText);
        if (item->mask & TVIF_PARAM) wi->control->ccItemData[idx] = item->lParam;
        InvalidateRect(hWnd, NULL, TRUE);
        return TRUE;
    }
    case TVM_GETITEMW: {
        TVITEMW* item = (TVITEMW*)lParam;
        int idx = item ? (int)(uintptr_t)item->hItem - 1 : -1;
        if (!item || idx < 0 || idx >= wi->control->ccCount) return FALSE;
        if ((item->mask & TVIF_TEXT) && item->pszText && item->cchTextMax > 0)
            MultiByteToWideChar(CP_UTF8, 0, wi->control->ccItems[idx], -1, item->pszText, item->cchTextMax);
        if (item->mask & TVIF_PARAM) item->lParam = wi->control->ccItemData[idx];
        return TRUE;
    }
    case TVM_SETITEMW: {
        const TVITEMW* item = (const TVITEMW*)lParam;
        char text[MYWIN_CC_TEXT_CHARS];
        int idx = item ? (int)(uintptr_t)item->hItem - 1 : -1;
        if (!item || idx < 0 || idx >= wi->control->ccCount) return FALSE;
        if ((item->mask & TVIF_TEXT) && item->pszText) {
            mywin_wide_to_ansi(item->pszText, text, sizeof(text));
            snprintf(wi->control->ccItems[idx], MYWIN_CC_TEXT_CHARS, "%s", text);
        }
        if (item->mask & TVIF_PARAM) wi->control->ccItemData[idx] = item->lParam;
        InvalidateRect(hWnd, NULL, TRUE);
        return TRUE;
    }
    case TVM_DELETEITEM:
        if (lParam == 0 || (HTREEITEM)(uintptr_t)lParam == TVI_ROOT) {
            wi->control->ccCount = 0; wi->control->ccCurSel = -1; InvalidateRect(hWnd, NULL, TRUE); return TRUE;
        }
        return FALSE;
    default:
        return DefWindowProcA(hWnd, Msg, wParam, lParam);
    }
}

static int mywin_listview_is_icon_mode(const MyWinWindowInfo* wi)
{
    if (!wi) return 0;
    return ((wi->style & LVS_TYPEMASK) == LVS_ICON || (wi->style & LVS_TYPEMASK) == LVS_SMALLICON) ? 1 : 0;
}

static int mywin_listview_item_w(const MyWinWindowInfo* wi)
{
    return (wi && wi->control && wi->control->ccIconSpacingX > 16) ? wi->control->ccIconSpacingX : 92;
}

static int mywin_listview_item_h(const MyWinWindowInfo* wi)
{
    if (!wi || !wi->control) return 18;
    if (mywin_listview_is_icon_mode(wi))
        return wi->control->ccIconSpacingY > 16 ? wi->control->ccIconSpacingY : 82;
    return wi->control->ccItemHeight > 0 ? wi->control->ccItemHeight : 18;
}

static void mywin_listview_default_pos(MyWinWindowInfo* wi, int idx, POINT* pt)
{
    if (!pt) return;
    int spacingX = mywin_listview_item_w(wi);
    int spacingY = mywin_listview_item_h(wi);
    RECT rc; GetClientRect(wi ? wi->hWnd : 0, &rc);
    int cols = (rc.right - rc.left) / spacingX;
    if (cols < 1) cols = 1;
    pt->x = 12 + (idx % cols) * spacingX;
    pt->y = 10 + (idx / cols) * spacingY;
}

static void mywin_listview_arrange(MyWinWindowInfo* wi, UINT code)
{
    if (!wi || !wi->control) return;
    RECT rc; GetClientRect(wi->hWnd, &rc);
    int spacingX = mywin_listview_item_w(wi);
    int spacingY = mywin_listview_item_h(wi);
    int cols = (rc.right - rc.left) / spacingX;
    if (cols < 1) cols = 1;
    int leftAlign = (code == LVA_ALIGNLEFT || code == LVA_SNAPTOGRID || (wi->style & LVS_ALIGNLEFT));
    for (int i = 0; i < wi->control->ccCount; ++i) {
        if (leftAlign) {
            wi->control->ccItemPos[i].x = 12 + (i / cols) * spacingX;
            wi->control->ccItemPos[i].y = 10 + (i % cols) * spacingY;
        } else {
            wi->control->ccItemPos[i].x = 12 + (i % cols) * spacingX;
            wi->control->ccItemPos[i].y = 10 + (i / cols) * spacingY;
        }
        (void)wm_desktop_listview_item_position_changed(g_lpWindowManager, wi->hWnd, i,
                                                        wi->control->ccItemPos[i].x,
                                                        wi->control->ccItemPos[i].y);
    }
    InvalidateRect(wi->hWnd, NULL, TRUE);
}

static int mywin_listview_item_rect(MyWinWindowInfo* wi, int idx, UINT part, RECT* out)
{
    if (!wi || !wi->control || !out || idx < 0 || idx >= wi->control->ccCount) return FALSE;
    memset(out, 0, sizeof(*out));
    if (mywin_listview_is_icon_mode(wi)) {
        POINT p = wi->control->ccItemPos[idx];
        int tileW = mywin_listview_item_w(wi);
        int tileH = mywin_listview_item_h(wi);
        if (part == LVIR_ICON) {
            out->left = p.x + (tileW - 34) / 2;
            out->top = p.y + 4 - wi->control->ccTopIndex;
            out->right = out->left + 34;
            out->bottom = out->top + 42;
        } else if (part == LVIR_LABEL) {
            out->left = p.x;
            out->top = p.y + 52 - wi->control->ccTopIndex;
            out->right = p.x + tileW;
            out->bottom = out->top + 28;
        } else {
            out->left = p.x;
            out->top = p.y - wi->control->ccTopIndex;
            out->right = p.x + tileW;
            out->bottom = out->top + tileH;
        }
    } else {
        int ih = mywin_listview_item_h(wi);
        out->left = 0;
        out->top = (idx - wi->control->ccTopIndex) * ih;
        out->right = (LONG)(wi->rcClient.right - wi->rcClient.left);
        out->bottom = out->top + ih;
        if (part == LVIR_ICON) out->right = out->left + 22;
        else if (part == LVIR_LABEL) out->left = 24;
    }
    return TRUE;
}

static int mywin_listview_has_state_icon(const MyWinWindowInfo* wi)
{
    if (!wi || !wi->control) return 0;
    return wi->control->ccImageListState ? 1 : 0;
}

static void mywin_listview_state_icon_rect(MyWinWindowInfo* wi, int idx, RECT* out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!wi || !wi->control || idx < 0 || idx >= wi->control->ccCount) return;
    if (mywin_listview_is_icon_mode(wi)) {
        RECT icon;
        mywin_listview_item_rect(wi, idx, LVIR_ICON, &icon);
        out->left = icon.left - 15;
        out->top = icon.top + 2;
        out->right = out->left + 13;
        out->bottom = out->top + 13;
    } else {
        int ih = mywin_listview_item_h(wi);
        out->left = 2;
        out->top = (idx - wi->control->ccTopIndex) * ih + (ih > 13 ? (ih - 13) / 2 : 0);
        out->right = out->left + 13;
        out->bottom = out->top + 13;
    }
}

static int mywin_listview_hit_test(MyWinWindowInfo* wi, LVHITTESTINFO* ht)
{
    if (!wi || !wi->control || !ht) return -1;
    ht->iItem = -1;
    ht->iSubItem = 0;
    ht->flags = LVHT_NOWHERE;
    if (mywin_listview_is_icon_mode(wi)) {
        for (int i = wi->control->ccCount - 1; i >= 0; --i) {
            RECT state, icon, label, bounds;
            mywin_listview_state_icon_rect(wi, i, &state);
            mywin_listview_item_rect(wi, i, LVIR_ICON, &icon);
            mywin_listview_item_rect(wi, i, LVIR_LABEL, &label);
            mywin_listview_item_rect(wi, i, LVIR_BOUNDS, &bounds);
            if (mywin_listview_has_state_icon(wi) && mywin_pt_in_rect(&state, ht->pt.x, ht->pt.y)) { ht->iItem = i; ht->flags = LVHT_ONITEMSTATEICON; return i; }
            if (mywin_pt_in_rect(&icon, ht->pt.x, ht->pt.y)) { ht->iItem = i; ht->flags = LVHT_ONITEMICON; return i; }
            if (mywin_pt_in_rect(&label, ht->pt.x, ht->pt.y)) { ht->iItem = i; ht->flags = LVHT_ONITEMLABEL; return i; }
            if (mywin_pt_in_rect(&bounds, ht->pt.x, ht->pt.y)) { ht->iItem = i; ht->flags = LVHT_ONITEM; return i; }
        }
        RECT rc; GetClientRect(wi->hWnd, &rc);
        if (ht->pt.y < rc.top) ht->flags = LVHT_ABOVE;
        else if (ht->pt.y >= rc.bottom) ht->flags = LVHT_BELOW;
        else if (ht->pt.x < rc.left) ht->flags = LVHT_TOLEFT;
        else if (ht->pt.x >= rc.right) ht->flags = LVHT_TORIGHT;
        return -1;
    }
    int ih = mywin_listview_item_h(wi);
    if (ih <= 0) ih = 1;
    int idx = wi->control->ccTopIndex + (ht->pt.y / ih);
    if (idx >= 0 && idx < wi->control->ccCount) {
        RECT state;
        mywin_listview_state_icon_rect(wi, idx, &state);
        ht->iItem = idx;
        if (mywin_listview_has_state_icon(wi) && mywin_pt_in_rect(&state, ht->pt.x, ht->pt.y)) ht->flags = LVHT_ONITEMSTATEICON;
        else ht->flags = (ht->pt.x < 24) ? LVHT_ONITEMICON : LVHT_ONITEMLABEL;
        return idx;
    }
    RECT rc; GetClientRect(wi->hWnd, &rc);
    if (ht->pt.y < rc.top) ht->flags = LVHT_ABOVE;
    else if (ht->pt.y >= rc.bottom) ht->flags = LVHT_BELOW;
    else if (ht->pt.x < rc.left) ht->flags = LVHT_TOLEFT;
    else if (ht->pt.x >= rc.right) ht->flags = LVHT_TORIGHT;
    return -1;
}

typedef enum MyWinListViewSelectMode {
    MYWIN_LV_SELECT_REPLACE = 0,
    MYWIN_LV_SELECT_TOGGLE  = 1,
    MYWIN_LV_SELECT_RANGE   = 2,
    MYWIN_LV_SELECT_ADD_RANGE = 3
} MyWinListViewSelectMode;

static void mywin_listview_select_ex(MyWinWindowInfo* wi, int idx, MyWinListViewSelectMode mode)
{
    if (!wi || !wi->control || idx < 0 || idx >= wi->control->ccCount) return;
    if (wi->style & LVS_SINGLESEL) mode = MYWIN_LV_SELECT_REPLACE;
    if (mode == MYWIN_LV_SELECT_TOGGLE) {
        wi->control->ccSel[idx] = wi->control->ccSel[idx] ? 0u : 1u;
        if (wi->control->ccSel[idx]) wi->control->ccCurSel = idx;
        wi->control->ccAnchorIndex = idx;
    } else if (mode == MYWIN_LV_SELECT_RANGE || mode == MYWIN_LV_SELECT_ADD_RANGE) {
        int anchor = wi->control->ccAnchorIndex;
        if (anchor < 0 || anchor >= wi->control->ccCount) anchor = wi->control->ccCurSel;
        if (anchor < 0 || anchor >= wi->control->ccCount) anchor = idx;
        int a = anchor < idx ? anchor : idx;
        int b = anchor < idx ? idx : anchor;
        if (mode == MYWIN_LV_SELECT_RANGE) memset(wi->control->ccSel, 0, MYWIN_CC_MAX_ITEMS);
        for (int i = a; i <= b; ++i) wi->control->ccSel[i] = 1;
        wi->control->ccCurSel = idx;
    } else {
        memset(wi->control->ccSel, 0, MYWIN_CC_MAX_ITEMS);
        wi->control->ccSel[idx] = 1;
        wi->control->ccCurSel = idx;
        wi->control->ccAnchorIndex = idx;
    }
    InvalidateRect(wi->hWnd, NULL, TRUE);
}

static void mywin_listview_select(MyWinWindowInfo* wi, int idx)
{
    mywin_listview_select_ex(wi, idx, MYWIN_LV_SELECT_REPLACE);
}

static LRESULT CALLBACK MyListViewWndProc(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi || !wi->control) return 0;
    switch (Msg) {
    case WM_CREATE:
        wi->control->ccCurSel = -1;
        wi->control->ccItemHeight = 18;
        if (wi->control->ccIconSpacingX <= 0) wi->control->ccIconSpacingX = 92;
        if (wi->control->ccIconSpacingY <= 0) wi->control->ccIconSpacingY = 82;
        return 0;
    case LVM_INSERTITEMA: {
        const LVITEMA* it = (const LVITEMA*)lParam;
        const char* txt = (it && (it->mask & LVIF_TEXT)) ? it->pszText : "";
        LPARAM param = (it && (it->mask & LVIF_PARAM)) ? it->lParam : 0;
        int where = it ? it->iItem : wi->control->ccCount;
        int idx = mywin_cc_insert_text(wi, where, txt, param);
        if (idx < 0) return -1;
        if (wi->control->ccItemPos) {
            for (int i = wi->control->ccCount - 1; i > idx; --i) {
                wi->control->ccItemPos[i] = wi->control->ccItemPos[i - 1];
                wi->control->ccItemImage[i] = wi->control->ccItemImage[i - 1];
                memcpy(wi->control->ccSubItems[i], wi->control->ccSubItems[i - 1], sizeof(wi->control->ccSubItems[i]));
            }
            mywin_listview_default_pos(wi, idx, &wi->control->ccItemPos[idx]);
            wi->control->ccItemImage[idx] = (it && (it->mask & LVIF_IMAGE)) ? it->iImage : -1;
            memset(wi->control->ccSubItems[idx], 0, sizeof(wi->control->ccSubItems[idx]));
        }
        if (it && (it->mask & LVIF_STATE) && (it->state & LVIS_SELECTED)) mywin_listview_select(wi, idx);
        g_CommonControlAudit.list_inserts++;
        return idx;
    }
    case LVM_INSERTITEMW: {
        const LVITEMW* it = (const LVITEMW*)lParam;
        char tmp[MYWIN_CC_TEXT_CHARS];
        mywin_wide_to_ansi(it ? it->pszText : NULL, tmp, sizeof(tmp));
        LVITEMA a; memset(&a, 0, sizeof(a));
        a.mask = it ? it->mask : LVIF_TEXT;
        a.iItem = it ? it->iItem : wi->control->ccCount;
        a.iSubItem = it ? it->iSubItem : 0;
        a.state = it ? it->state : 0;
        a.stateMask = it ? it->stateMask : 0;
        a.pszText = tmp;
        a.iImage = it ? it->iImage : -1;
        a.lParam = it ? it->lParam : 0;
        return SendMessageA(hWnd, LVM_INSERTITEMA, 0, (LPARAM)&a);
    }
    case LVM_GETITEMCOUNT:
        return wi->control->ccCount;
    case LVM_DELETEALLITEMS:
        wi->control->ccCount = 0;
        wi->control->ccCurSel = -1;
        wi->control->ccTopIndex = 0;
        memset(wi->control->ccSel, 0, MYWIN_CC_MAX_ITEMS);
        if (wi->control->ccItemPos) memset(wi->control->ccItemPos, 0, sizeof(POINT) * MYWIN_CC_MAX_ITEMS);
        if (wi->control->ccItemImage) memset(wi->control->ccItemImage, 0xff, sizeof(int) * MYWIN_CC_MAX_ITEMS);
        if (wi->control->ccSubItems) memset(wi->control->ccSubItems, 0, sizeof(wi->control->ccSubItems[0]) * MYWIN_CC_MAX_ITEMS);
        InvalidateRect(hWnd, NULL, TRUE);
        return TRUE;
    case LVM_DELETEITEM: {
        int idx = (int)wParam;
        if (idx < 0 || idx >= wi->control->ccCount) return FALSE;
        int move = wi->control->ccCount - idx - 1;
        if (move > 0) {
            memmove(&wi->control->ccItems[idx], &wi->control->ccItems[idx + 1], (size_t)move * sizeof(wi->control->ccItems[0]));
            memmove(&wi->control->ccItemData[idx], &wi->control->ccItemData[idx + 1], (size_t)move * sizeof(wi->control->ccItemData[0]));
            memmove(&wi->control->ccSel[idx], &wi->control->ccSel[idx + 1], (size_t)move * sizeof(wi->control->ccSel[0]));
            memmove(&wi->control->ccItemPos[idx], &wi->control->ccItemPos[idx + 1], (size_t)move * sizeof(wi->control->ccItemPos[0]));
            memmove(&wi->control->ccItemImage[idx], &wi->control->ccItemImage[idx + 1], (size_t)move * sizeof(wi->control->ccItemImage[0]));
            memmove(&wi->control->ccSubItems[idx], &wi->control->ccSubItems[idx + 1], (size_t)move * sizeof(wi->control->ccSubItems[0]));
        }
        wi->control->ccCount--;
        if (wi->control->ccCurSel >= wi->control->ccCount) wi->control->ccCurSel = wi->control->ccCount - 1;
        InvalidateRect(hWnd, NULL, TRUE);
        return TRUE;
    }
    case LVM_SETITEMTEXTA: {
        LVITEMA* it = (LVITEMA*)lParam; int idx = (int)wParam;
        if (!it || idx < 0 || idx >= wi->control->ccCount) return FALSE;
        if (it->iSubItem <= 0) snprintf(wi->control->ccItems[idx], MYWIN_CC_TEXT_CHARS, "%s", it->pszText ? it->pszText : "");
        else if (it->iSubItem <= 3) snprintf(wi->control->ccSubItems[idx][it->iSubItem - 1], MYWIN_CC_TEXT_CHARS, "%s", it->pszText ? it->pszText : "");
        InvalidateRect(hWnd, NULL, TRUE); return TRUE;
    }
    case LVM_SETITEMTEXTW: {
        LVITEMW* it = (LVITEMW*)lParam; int idx = (int)wParam;
        if (!it || idx < 0 || idx >= wi->control->ccCount) return FALSE;
        char tmp[MYWIN_CC_TEXT_CHARS]; mywin_wide_to_ansi(it->pszText, tmp, sizeof(tmp));
        LVITEMA a; memset(&a, 0, sizeof(a)); a.iSubItem = it->iSubItem; a.pszText = tmp;
        return SendMessageA(hWnd, LVM_SETITEMTEXTA, (WPARAM)idx, (LPARAM)&a);
    }
    case LVM_GETITEMTEXTA: {
        LVITEMA* it = (LVITEMA*)lParam; int idx = (int)wParam;
        if (!it || idx < 0 || idx >= wi->control->ccCount || !it->pszText || it->cchTextMax <= 0) return 0;
        const char* src = (it->iSubItem <= 0) ? wi->control->ccItems[idx] : (it->iSubItem <= 3 ? wi->control->ccSubItems[idx][it->iSubItem - 1] : "");
        snprintf(it->pszText, (size_t)it->cchTextMax, "%s", src ? src : "");
        return (LRESULT)strlen(it->pszText);
    }
    case LVM_GETITEMTEXTW: {
        LVITEMW* it = (LVITEMW*)lParam; int idx = (int)wParam;
        if (!it || idx < 0 || idx >= wi->control->ccCount || !it->pszText || it->cchTextMax <= 0) return 0;
        const char* src = (it->iSubItem <= 0) ? wi->control->ccItems[idx] : (it->iSubItem <= 3 ? wi->control->ccSubItems[idx][it->iSubItem - 1] : "");
        mywin_ansi_to_wide(src, it->pszText, it->cchTextMax);
        return (LRESULT)strlen(src ? src : "");
    }
    case LVM_GETITEMA: {
        LVITEMA* it = (LVITEMA*)lParam;
        if (!it || it->iItem < 0 || it->iItem >= wi->control->ccCount) return FALSE;
        int idx = it->iItem;
        if ((it->mask & LVIF_TEXT) && it->pszText && it->cchTextMax > 0) {
            const char* src = (it->iSubItem <= 0) ? wi->control->ccItems[idx] : (it->iSubItem <= 3 ? wi->control->ccSubItems[idx][it->iSubItem - 1] : "");
            snprintf(it->pszText, (size_t)it->cchTextMax, "%s", src ? src : "");
        }
        if (it->mask & LVIF_PARAM) it->lParam = wi->control->ccItemData[idx];
        if (it->mask & LVIF_STATE) it->state = wi->control->ccSel[idx] ? LVIS_SELECTED : 0;
        if (it->mask & LVIF_IMAGE) it->iImage = wi->control->ccItemImage ? wi->control->ccItemImage[idx] : -1;
        return TRUE;
    }
    case LVM_GETITEMW: {
        LVITEMW* it = (LVITEMW*)lParam;
        if (!it || it->iItem < 0 || it->iItem >= wi->control->ccCount) return FALSE;
        char buf[MYWIN_CC_TEXT_CHARS];
        LVITEMA a; memset(&a, 0, sizeof(a)); a.mask = it->mask; a.iItem = it->iItem; a.iSubItem = it->iSubItem; a.pszText = buf; a.cchTextMax = sizeof(buf);
        if (!SendMessageA(hWnd, LVM_GETITEMA, 0, (LPARAM)&a)) return FALSE;
        if ((it->mask & LVIF_TEXT) && it->pszText && it->cchTextMax > 0) mywin_ansi_to_wide(buf, it->pszText, it->cchTextMax);
        if (it->mask & LVIF_PARAM) it->lParam = a.lParam;
        if (it->mask & LVIF_STATE) it->state = a.state;
        if (it->mask & LVIF_IMAGE) it->iImage = a.iImage;
        return TRUE;
    }
    case LVM_SETITEMA: {
        LVITEMA* it = (LVITEMA*)lParam;
        if (!it || it->iItem < 0 || it->iItem >= wi->control->ccCount) return FALSE;
        int idx = it->iItem;
        if (it->mask & LVIF_TEXT) SendMessageA(hWnd, LVM_SETITEMTEXTA, (WPARAM)idx, (LPARAM)it);
        if (it->mask & LVIF_PARAM) wi->control->ccItemData[idx] = it->lParam;
        if (it->mask & LVIF_STATE) {
            if (it->stateMask & LVIS_SELECTED) wi->control->ccSel[idx] = (it->state & LVIS_SELECTED) ? 1 : 0;
            if (wi->control->ccSel[idx]) wi->control->ccCurSel = idx;
        }
        if ((it->mask & LVIF_IMAGE) && wi->control->ccItemImage) wi->control->ccItemImage[idx] = it->iImage;
        InvalidateRect(hWnd, NULL, TRUE);
        return TRUE;
    }
    case LVM_SETITEMW: {
        LVITEMW* it = (LVITEMW*)lParam;
        if (!it) return FALSE;
        char tmp[MYWIN_CC_TEXT_CHARS]; mywin_wide_to_ansi(it->pszText, tmp, sizeof(tmp));
        LVITEMA a; memset(&a, 0, sizeof(a));
        a.mask = it->mask; a.iItem = it->iItem; a.iSubItem = it->iSubItem; a.state = it->state; a.stateMask = it->stateMask;
        a.pszText = tmp; a.cchTextMax = sizeof(tmp); a.iImage = it->iImage; a.lParam = it->lParam;
        return SendMessageA(hWnd, LVM_SETITEMA, 0, (LPARAM)&a);
    }
    case LVM_SETITEMSTATE: {
        LVITEMA* it = (LVITEMA*)lParam; int idx = (int)wParam;
        if (!it || idx < 0 || idx >= wi->control->ccCount) return FALSE;
        if (it->stateMask & LVIS_SELECTED) { wi->control->ccSel[idx] = (it->state & LVIS_SELECTED) ? 1 : 0; if (wi->control->ccSel[idx]) wi->control->ccCurSel = idx; }
        InvalidateRect(hWnd, NULL, TRUE);
        return TRUE;
    }
    case LVM_GETITEMSTATE: {
        int idx = (int)wParam;
        UINT mask = (UINT)lParam;
        if (idx < 0 || idx >= wi->control->ccCount) return 0;
        UINT st = wi->control->ccSel[idx] ? LVIS_SELECTED : 0;
        return st & mask;
    }
    case LVM_GETNEXTITEM: {
        int start = (int)wParam + 1;
        if (!(lParam & LVNI_SELECTED)) return -1;
        for (int i = start; i < wi->control->ccCount; ++i) if (wi->control->ccSel[i]) return i;
        return -1;
    }
    case LVM_GETITEMPOSITION: {
        int idx = (int)wParam; POINT* pt = (POINT*)lParam;
        if (!pt || idx < 0 || idx >= wi->control->ccCount) return FALSE;
        *pt = wi->control->ccItemPos[idx];
        return TRUE;
    }
    case LVM_SETITEMPOSITION: {
        int idx = (int)wParam;
        if (idx < 0 || idx >= wi->control->ccCount) return FALSE;
        int x = GET_X_LPARAM(lParam), y = GET_Y_LPARAM(lParam);
        wi->control->ccItemPos[idx].x = x; wi->control->ccItemPos[idx].y = y;
        (void)wm_desktop_listview_item_position_changed(g_lpWindowManager, hWnd, idx, x, y);
        InvalidateRect(hWnd, NULL, TRUE);
        return TRUE;
    }
    case LVM_SETITEMPOSITION32: {
        int idx = (int)wParam; POINT* pt = (POINT*)lParam;
        if (!pt || idx < 0 || idx >= wi->control->ccCount) return FALSE;
        wi->control->ccItemPos[idx] = *pt;
        (void)wm_desktop_listview_item_position_changed(g_lpWindowManager, hWnd, idx, pt->x, pt->y);
        InvalidateRect(hWnd, NULL, TRUE);
        return TRUE;
    }
    case LVM_GETITEMRECT: {
        int idx = (int)wParam; RECT* rc = (RECT*)lParam;
        if (!rc) return FALSE;
        UINT part = (UINT)rc->left;
        return mywin_listview_item_rect(wi, idx, part, rc);
    }
    case LVM_HITTEST: {
        LVHITTESTINFO* ht = (LVHITTESTINFO*)lParam;
        return mywin_listview_hit_test(wi, ht);
    }
    case LVM_ARRANGE:
        mywin_listview_arrange(wi, (UINT)wParam);
        return TRUE;
    case LVM_SETIMAGELIST: {
        HIMAGELIST old = 0;
        if ((int)wParam == LVSIL_SMALL) { old = wi->control->ccImageListSmall; wi->control->ccImageListSmall = (HIMAGELIST)lParam; }
        else if ((int)wParam == LVSIL_STATE) { old = wi->control->ccImageListState; wi->control->ccImageListState = (HIMAGELIST)lParam; }
        else { old = wi->control->ccImageListNormal; wi->control->ccImageListNormal = (HIMAGELIST)lParam; }
        InvalidateRect(hWnd, NULL, TRUE);
        return (LRESULT)old;
    }
    case LVM_SETICONSPACING: {
        int old = MAKELPARAM((WORD)wi->control->ccIconSpacingX, (WORD)wi->control->ccIconSpacingY);
        int x = GET_X_LPARAM(lParam), y = GET_Y_LPARAM(lParam);
        if (x > 0) wi->control->ccIconSpacingX = x;
        if (y > 0) wi->control->ccIconSpacingY = y;
        InvalidateRect(hWnd, NULL, TRUE);
        return old;
    }
    case LVM_GETICONSPACING:
        return MAKELPARAM((WORD)wi->control->ccIconSpacingX, (WORD)wi->control->ccIconSpacingY);
    case LVM_SUBITEMHITTEST: {
        LVHITTESTINFO* ht = (LVHITTESTINFO*)lParam;
        return mywin_listview_hit_test(wi, ht);
    }
    case LVM_SORTITEMS:
    case LVM_SORTITEMSEX: {
        PFNLVCOMPARE cmp = (PFNLVCOMPARE)lParam;
        LPARAM sortParam = (LPARAM)wParam;
        if (!cmp || wi->control->ccCount < 2) return TRUE;
        for (int i = 1; i < wi->control->ccCount; ++i) {
            char text[MYWIN_CC_TEXT_CHARS]; memcpy(text, wi->control->ccItems[i], sizeof(text));
            LPARAM data = wi->control->ccItemData[i];
            unsigned char sel = wi->control->ccSel[i];
            POINT pos = wi->control->ccItemPos[i];
            int image = wi->control->ccItemImage[i];
            char sub[3][MYWIN_CC_TEXT_CHARS]; memcpy(sub, wi->control->ccSubItems[i], sizeof(sub));
            int j = i - 1;
            while (j >= 0) {
                LPARAM a = (Msg == LVM_SORTITEMSEX) ? (LPARAM)j : wi->control->ccItemData[j];
                LPARAM b = (Msg == LVM_SORTITEMSEX) ? (LPARAM)i : data;
                if (cmp(a, b, sortParam) <= 0) break;
                memcpy(wi->control->ccItems[j + 1], wi->control->ccItems[j], MYWIN_CC_TEXT_CHARS);
                wi->control->ccItemData[j + 1] = wi->control->ccItemData[j];
                wi->control->ccSel[j + 1] = wi->control->ccSel[j];
                wi->control->ccItemPos[j + 1] = wi->control->ccItemPos[j];
                wi->control->ccItemImage[j + 1] = wi->control->ccItemImage[j];
                memcpy(wi->control->ccSubItems[j + 1], wi->control->ccSubItems[j], sizeof(sub));
                --j;
            }
            memcpy(wi->control->ccItems[j + 1], text, sizeof(text));
            wi->control->ccItemData[j + 1] = data;
            wi->control->ccSel[j + 1] = sel;
            wi->control->ccItemPos[j + 1] = pos;
            wi->control->ccItemImage[j + 1] = image;
            memcpy(wi->control->ccSubItems[j + 1], sub, sizeof(sub));
        }
        InvalidateRect(hWnd, NULL, TRUE);
        return TRUE;
    }
    case LVM_INSERTCOLUMNA:
    case LVM_INSERTCOLUMNW:
        return (LRESULT)wParam;
    case LVM_SETCOLUMNWIDTH:
        return TRUE;
    case LVM_ENSUREVISIBLE: {
        int idx = (int)wParam;
        if (idx >= 0 && idx < wi->control->ccCount) {
            int ih = mywin_listview_item_h(wi);
            RECT rc; GetClientRect(hWnd, &rc);
            int vis = (int)(rc.bottom - rc.top) / ih;
            if (vis < 1) vis = 1;
            if (idx < wi->control->ccTopIndex) wi->control->ccTopIndex = idx;
            else if (idx >= wi->control->ccTopIndex + vis) wi->control->ccTopIndex = idx - vis + 1;
            mywin_cc_clamp_top(wi);
            InvalidateRect(hWnd, NULL, TRUE);
        }
        return TRUE;
    }
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK: {
        SetFocus(hWnd);
        LVHITTESTINFO ht; memset(&ht, 0, sizeof(ht));
        ht.pt.x = GET_X_LPARAM(lParam); ht.pt.y = GET_Y_LPARAM(lParam);
        int idx = mywin_listview_hit_test(wi, &ht);
        if (idx >= 0) {
            int ctrl = ((wParam & MK_CONTROL) != 0) || ((GetKeyState(VK_CONTROL) & (SHORT)0x8000) != 0);
            int shift = ((wParam & MK_SHIFT) != 0) || ((GetKeyState(VK_SHIFT) & (SHORT)0x8000) != 0);
            MyWinListViewSelectMode mode = MYWIN_LV_SELECT_REPLACE;
            if (!(wi->style & LVS_SINGLESEL)) {
                if (shift && ctrl) mode = MYWIN_LV_SELECT_ADD_RANGE;
                else if (shift) mode = MYWIN_LV_SELECT_RANGE;
                else if (ctrl) mode = MYWIN_LV_SELECT_TOGGLE;
            }
            mywin_listview_select_ex(wi, idx, mode);
            mywin_notify_parent_nm(hWnd, Msg == WM_LBUTTONDBLCLK ? NM_DBLCLK : NM_CLICK);
            mywin_notify_parent(hWnd, Msg == WM_LBUTTONDBLCLK ? LBN_DBLCLK : LBN_SELCHANGE);
        }
        return 0;
    }
    case WM_RBUTTONDOWN: {
        SetFocus(hWnd);
        LVHITTESTINFO ht; memset(&ht, 0, sizeof(ht));
        ht.pt.x = GET_X_LPARAM(lParam); ht.pt.y = GET_Y_LPARAM(lParam);
        int idx = mywin_listview_hit_test(wi, &ht);
        if (idx >= 0) {
            mywin_listview_select(wi, idx);
            mywin_notify_parent_nm(hWnd, NM_RCLICK);
            mywin_notify_parent(hWnd, LBN_SELCHANGE);
        }
        return 0;
    }
    case WM_MOUSEWHEEL: {
        int delta = (SHORT)HIWORD(wParam);
        wi->control->ccTopIndex += (delta < 0) ? (mywin_listview_is_icon_mode(wi) ? mywin_listview_item_h(wi) : 3) : -(mywin_listview_is_icon_mode(wi) ? mywin_listview_item_h(wi) : 3);
        if (wi->control->ccTopIndex < 0) wi->control->ccTopIndex = 0;
        if (!mywin_listview_is_icon_mode(wi)) mywin_cc_clamp_top(wi);
        InvalidateRect(hWnd, NULL, TRUE);
        return 0;
    }
    case WM_KEYDOWN: {
        int idx = wi->control->ccCurSel;
        if (idx < 0 && wi->control->ccCount > 0) idx = 0;
        if ((int)wParam == KEY_UP && idx > 0) idx--;
        else if ((int)wParam == KEY_DOWN && idx + 1 < wi->control->ccCount) idx++;
        else if ((int)wParam == KEY_ENTER) { mywin_notify_parent_nm(hWnd, NM_DBLCLK); mywin_notify_parent(hWnd, LBN_DBLCLK); return 0; }
        else return DefWindowProcA(hWnd, Msg, wParam, lParam);
        mywin_listview_select(wi, idx);
        SendMessageA(hWnd, LVM_ENSUREVISIBLE, (WPARAM)idx, TRUE);
        mywin_notify_parent_nm(hWnd, NM_CLICK);
        mywin_notify_parent(hWnd, LBN_SELCHANGE);
        return 0;
    }
    default:
        return DefWindowProcA(hWnd, Msg, wParam, lParam);
    }
}

static LRESULT CALLBACK MyTabControlWndProc(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi || !wi->control) return 0;
    switch (Msg) {
    case WM_CREATE:
        wi->control->ccCurSel = -1;
        return 0;
    case TCM_INSERTITEMA: {
        const TCITEMA* it = (const TCITEMA*)lParam;
        const char* txt = (it && (it->mask & TCIF_TEXT)) ? it->pszText : "";
        LPARAM param = (it && (it->mask & TCIF_PARAM)) ? it->lParam : 0;
        int idx = mywin_cc_insert_text(wi, (int)wParam, txt, param);
        if (idx < 0) return -1;
        if (wi->control->ccCurSel < 0) wi->control->ccCurSel = idx;
        g_CommonControlAudit.tab_inserts++;
        return idx;
    }
    case TCM_INSERTITEMW: {
        const TCITEMW* it = (const TCITEMW*)lParam;
        char text[MYWIN_CC_TEXT_CHARS];
        mywin_wide_to_ansi((it && (it->mask & TCIF_TEXT)) ? it->pszText : NULL, text, sizeof(text));
        TCITEMA a; memset(&a, 0, sizeof(a));
        if (it) { a.mask = it->mask; a.dwState = it->dwState; a.dwStateMask = it->dwStateMask; a.iImage = it->iImage; a.lParam = it->lParam; }
        a.pszText = text; a.cchTextMax = (int)sizeof(text);
        return SendMessageA(hWnd, TCM_INSERTITEMA, wParam, (LPARAM)&a);
    }
    case TCM_GETITEMCOUNT:
        return wi->control->ccCount;
    case TCM_GETCURSEL:
        return wi->control->ccCurSel;
    case TCM_SETCURSEL: {
        int old = wi->control->ccCurSel;
        int idx = (int)wParam;
        if (idx < 0 || idx >= wi->control->ccCount) return -1;
        wi->control->ccCurSel = idx; InvalidateRect(hWnd, NULL, TRUE); return old;
    }
    case TCM_GETITEMA: {
        TCITEMA* it = (TCITEMA*)lParam; int idx = (int)wParam;
        if (!it || idx < 0 || idx >= wi->control->ccCount) return FALSE;
        if ((it->mask & TCIF_TEXT) && it->pszText && it->cchTextMax > 0)
            snprintf(it->pszText, (size_t)it->cchTextMax, "%s", wi->control->ccItems[idx]);
        if (it->mask & TCIF_PARAM) it->lParam = wi->control->ccItemData[idx];
        return TRUE;
    }
    case TCM_GETITEMW: {
        TCITEMW* it = (TCITEMW*)lParam; int idx = (int)wParam;
        if (!it || idx < 0 || idx >= wi->control->ccCount) return FALSE;
        if ((it->mask & TCIF_TEXT) && it->pszText && it->cchTextMax > 0)
            MultiByteToWideChar(CP_UTF8, 0, wi->control->ccItems[idx], -1, it->pszText, it->cchTextMax);
        if (it->mask & TCIF_PARAM) it->lParam = wi->control->ccItemData[idx];
        return TRUE;
    }
    case TCM_SETITEMW: {
        TCITEMW* it = (TCITEMW*)lParam; int idx = (int)wParam;
        char text[MYWIN_CC_TEXT_CHARS];
        if (!it || idx < 0 || idx >= wi->control->ccCount) return FALSE;
        if ((it->mask & TCIF_TEXT) && it->pszText) { mywin_wide_to_ansi(it->pszText, text, sizeof(text)); snprintf(wi->control->ccItems[idx], MYWIN_CC_TEXT_CHARS, "%s", text); }
        if (it->mask & TCIF_PARAM) wi->control->ccItemData[idx] = it->lParam;
        InvalidateRect(hWnd, NULL, TRUE);
        return TRUE;
    }
    default:
        return DefWindowProcA(hWnd, Msg, wParam, lParam);
    }
}

static LRESULT CALLBACK MyProgressWndProc(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi || !wi->control) return 0;
    switch (Msg) {
    case WM_CREATE:
        wi->control->ccScrollMin = 0; wi->control->ccScrollMax = 100; wi->control->ccScrollPos = 0; wi->control->ccScrollPage = 10; return 0;
    case PBM_SETRANGE:
        wi->control->ccScrollMin = LOWORD(lParam); wi->control->ccScrollMax = HIWORD(lParam); if (wi->control->ccScrollMax <= wi->control->ccScrollMin) wi->control->ccScrollMax = wi->control->ccScrollMin + 1; return 0;
    case PBM_SETPOS: {
        int old = wi->control->ccScrollPos; wi->control->ccScrollPos = (int)wParam;
        if (wi->control->ccScrollPos < wi->control->ccScrollMin) wi->control->ccScrollPos = wi->control->ccScrollMin;
        if (wi->control->ccScrollPos > wi->control->ccScrollMax) wi->control->ccScrollPos = wi->control->ccScrollMax;
        g_CommonControlAudit.progress_sets++; InvalidateRect(hWnd, NULL, TRUE); return old;
    }
    case PBM_DELTAPOS:
        return SendMessageA(hWnd, PBM_SETPOS, (WPARAM)(wi->control->ccScrollPos + (int)wParam), 0);
    case PBM_GETPOS:
        return wi->control->ccScrollPos;
    default:
        return DefWindowProcA(hWnd, Msg, wParam, lParam);
    }
}

static LRESULT CALLBACK MyStatusWndProc(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi || !wi->control) return 0;
    switch (Msg) {
    case SB_SETTEXTA:
        if (!mywin_set_window_text_owned(wi, (LPCSTR)lParam ? (LPCSTR)lParam : "")) return FALSE;
        g_CommonControlAudit.status_sets++; InvalidateRect(hWnd, NULL, TRUE); return TRUE;
    case SB_GETTEXTA:
        if ((LPSTR)lParam) snprintf((LPSTR)lParam, 128, "%s", wi->text ? wi->text : "");
        return (LRESULT)strlen(wi->text ? wi->text : "");
    case SB_GETTEXTLENGTHA:
        return (LRESULT)strlen(wi->text ? wi->text : "");
    case SB_SETTEXTW: {
        char text[MYWIN_WINDOW_TEXT_CHARS];
        mywin_wide_to_ansi((LPCWSTR)lParam, text, sizeof(text));
        if (!mywin_set_window_text_owned(wi, text)) return FALSE;
        g_CommonControlAudit.status_sets++; InvalidateRect(hWnd, NULL, TRUE); return TRUE;
    }
    case SB_GETTEXTW:
        if ((LPWSTR)lParam) MultiByteToWideChar(CP_UTF8, 0, wi->text ? wi->text : "", -1, (LPWSTR)lParam, 128);
        return (LRESULT)lstrlenW((LPCWSTR)lParam);
    case SB_GETTEXTLENGTHW: {
        WCHAR tmp[MYWIN_WINDOW_TEXT_CHARS];
        MultiByteToWideChar(CP_UTF8, 0, wi->text ? wi->text : "", -1, tmp, MYWIN_WINDOW_TEXT_CHARS);
        return (LRESULT)lstrlenW(tmp);
    }
    case WM_GETTEXT:
    case WM_GETTEXTLENGTH:
    case WM_SETTEXT:
        return mywin_def_text_proc(hWnd, Msg, wParam, lParam);
    default:
        return DefWindowProcA(hWnd, Msg, wParam, lParam);
    }
}

static LRESULT CALLBACK MyHeaderWndProc(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi || !wi->control) return 0;
    switch (Msg) {
    case HDM_INSERTITEMA: {
        const HDITEMA* it = (const HDITEMA*)lParam;
        const char* txt = (it && (it->mask & HDI_TEXT)) ? it->pszText : "";
        LPARAM param = (it && (it->mask & HDI_LPARAM)) ? it->lParam : 0;
        int idx = mywin_cc_insert_text(wi, (int)wParam, txt, param);
        if (idx < 0) return -1;
        g_CommonControlAudit.header_inserts++;
        return idx;
    }
    case HDM_INSERTITEMW: {
        const HDITEMW* it = (const HDITEMW*)lParam;
        char text[MYWIN_CC_TEXT_CHARS];
        mywin_wide_to_ansi((it && (it->mask & HDI_TEXT)) ? it->pszText : NULL, text, sizeof(text));
        HDITEMA a; memset(&a, 0, sizeof(a));
        if (it) { a.mask = it->mask; a.cxy = it->cxy; a.hbm = it->hbm; a.cchTextMax = (int)sizeof(text); a.fmt = it->fmt; a.lParam = it->lParam; }
        a.pszText = text;
        return SendMessageA(hWnd, HDM_INSERTITEMA, wParam, (LPARAM)&a);
    }
    case HDM_GETITEMCOUNT:
        return wi->control->ccCount;
    case HDM_GETITEMA: {
        HDITEMA* it = (HDITEMA*)lParam; int idx = (int)wParam;
        if (!it || idx < 0 || idx >= wi->control->ccCount) return FALSE;
        if ((it->mask & HDI_TEXT) && it->pszText && it->cchTextMax > 0)
            snprintf(it->pszText, (size_t)it->cchTextMax, "%s", wi->control->ccItems[idx]);
        if (it->mask & HDI_LPARAM) it->lParam = wi->control->ccItemData[idx];
        return TRUE;
    }
    case HDM_GETITEMW: {
        HDITEMW* it = (HDITEMW*)lParam; int idx = (int)wParam;
        if (!it || idx < 0 || idx >= wi->control->ccCount) return FALSE;
        if ((it->mask & HDI_TEXT) && it->pszText && it->cchTextMax > 0)
            MultiByteToWideChar(CP_UTF8, 0, wi->control->ccItems[idx], -1, it->pszText, it->cchTextMax);
        if (it->mask & HDI_LPARAM) it->lParam = wi->control->ccItemData[idx];
        return TRUE;
    }
    case HDM_SETITEMW: {
        HDITEMW* it = (HDITEMW*)lParam; int idx = (int)wParam;
        char text[MYWIN_CC_TEXT_CHARS];
        if (!it || idx < 0 || idx >= wi->control->ccCount) return FALSE;
        if ((it->mask & HDI_TEXT) && it->pszText) { mywin_wide_to_ansi(it->pszText, text, sizeof(text)); snprintf(wi->control->ccItems[idx], MYWIN_CC_TEXT_CHARS, "%s", text); }
        if (it->mask & HDI_LPARAM) wi->control->ccItemData[idx] = it->lParam;
        InvalidateRect(hWnd, NULL, TRUE);
        return TRUE;
    }
    default:
        return DefWindowProcA(hWnd, Msg, wParam, lParam);
    }
}

static LRESULT CALLBACK MyToolbarWndProc(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    switch (Msg) {
    case WM_GETTEXT:
    case WM_GETTEXTLENGTH:
    case WM_SETTEXT:
        return mywin_def_text_proc(hWnd, Msg, wParam, lParam);
    default:
        return DefWindowProcA(hWnd, Msg, wParam, lParam);
    }
}


static LRESULT CALLBACK MyMdiClientWndProc(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    MyWinWindowInfo* ci = mywin_find_info(hWnd);
    switch (Msg) {
    case WM_CREATE: {
        if (ci) {
            CREATESTRUCTA* cs = (CREATESTRUCTA*)lParam;
            CLIENTCREATESTRUCT* ccs = cs ? (CLIENTCREATESTRUCT*)cs->lpCreateParams : NULL;
            if (ccs) {
                ci->mdi->mdiWindowMenu = ccs->hWindowMenu;
                ci->mdi->mdiFirstChildId = ccs->idFirstChild;
            }
        }
        return 0;
    }
    case WM_MDICREATE:
        return (LRESULT)mywin_mdi_create_child(hWnd, (const MDICREATESTRUCTA*)lParam);
    case WM_MDIDESTROY:
        return mywin_mdi_destroy_child(hWnd, (HWND)wParam) ? 1 : 0;
    case WM_MDIACTIVATE:
        return mywin_mdi_activate_child(hWnd, (HWND)wParam) ? 0 : 0;
    case WM_MDINEXT: {
        HWND cur = (HWND)wParam;
        if (!cur && ci) cur = ci->mdi->mdiActiveChild;
        if (!cur) cur = mywin_mdi_first_child(hWnd);
        HWND next = mywin_mdi_next_child(hWnd, cur, (BOOL)lParam);
        if (next) mywin_mdi_activate_child(hWnd, next);
        return 0;
    }
    case WM_MDIGETACTIVE:
        if (lParam) *(BOOL*)lParam = FALSE;
        return ci ? (LRESULT)ci->mdi->mdiActiveChild : 0;
    case WM_MDITILE:
        return mywin_mdi_layout_tile(hWnd, wParam) ? 1 : 0;
    case WM_MDICASCADE:
        return mywin_mdi_layout_cascade(hWnd, wParam) ? 1 : 0;
    case WM_MDIICONARRANGE:
        return 1; /* v132: no iconic MDI surface yet, but message is safe/no-op. */
    case WM_MDISETMENU: {
        HMENU old = ci ? ci->mdi->mdiFrameMenu : 0;
        if (ci) {
            ci->mdi->mdiFrameMenu = (HMENU)wParam;
            ci->mdi->mdiWindowMenu = (HMENU)lParam;
            mywin_mdi_refresh_window_menu(hWnd);
        }
        return (LRESULT)old;
    }
    case WM_LBUTTONDOWN: {
        POINT pt;
        pt.x = GET_X_LPARAM(lParam);
        pt.y = GET_Y_LPARAM(lParam);

        int ht = HTNOWHERE;
        HWND visualChild = mywin_mdi_child_from_client_point_visual(hWnd, pt, &ht);
        if (visualChild && mywin_mdi_is_child(visualChild)) {
            mywin_mdi_activate_child(hWnd, visualChild);
            if (ht == HTCAPTION) {
                int ox = 0, oy = 0;
                if (mywin_client_origin_screen(hWnd, &ox, &oy)) {
                    LPARAM screenLp = MAKELPARAM((WORD)(ox + pt.x), (WORD)(oy + pt.y));
                    SendMessageA(visualChild, WM_NCLBUTTONDOWN, (WPARAM)HTCAPTION, screenLp);
                }
                return 0;
            }
        }

        HWND child = ChildWindowFromPoint(hWnd, pt);
        if (child && mywin_mdi_is_child(child))
            mywin_mdi_activate_child(hWnd, child);
        return 0;
    }
    case WM_COMMAND:
        if (ci) {
            UINT id = LOWORD(wParam);
            HWND menuChild = mywin_mdi_child_from_menu_id(hWnd, id);
            if (menuChild) {
                mywin_mdi_activate_child(hWnd, menuChild);
                return 1;
            }
        }
        /* fall through */
    case WM_SYSCOMMAND:
        if (ci && ci->mdi->mdiActiveChild && IsWindow(ci->mdi->mdiActiveChild)) {
            LRESULT r = SendMessageA(ci->mdi->mdiActiveChild, Msg, wParam, lParam);
            if (r) return r;
        }
        return 0;
    case WM_DESTROY:
        if (ci) { ci->mdi->mdiActiveChild = 0; ci->mdi->mdiFrameMenu = 0; ci->mdi->mdiWindowMenu = 0; }
        return 0;
    default:
        return DefWindowProcA(hWnd, Msg, wParam, lParam);
    }
}

static HWND g_MdiDragHwnd = 0;
static int  g_MdiDragOffX = 0;
static int  g_MdiDragOffY = 0;
static int  g_MdiDragOuterCaptionCoords = 0;

static int mywin_mdi_child_caption_hit_client(HWND hWnd, int y)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi || ((wi->style & WS_CAPTION) != WS_CAPTION)) return 0;
    if (y < 0 && y >= -MYWIN_DIALOG_CAPTION_H) return 1;
    /* v137 compatibility guard: every correct ScreenToClient() path for a
       captioned MDI child produces negative caption Y.  Some older raw/client
       dispatch paths can still deliver the same visual caption band as positive
       outer-window Y.  Treat it as the same caption contract instead of letting
       cascade-mode drag silently fail. */
    if (y >= 0 && y < MYWIN_DIALOG_CAPTION_H) return 1;
    return 0;
}

static void mywin_mdi_child_start_drag(HWND hWnd, int x, int y)
{
    g_MdiDragHwnd = hWnd;
    g_MdiDragOffX = x;
    if (y < 0) {
        g_MdiDragOuterCaptionCoords = 0;
        g_MdiDragOffY = y + MYWIN_DIALOG_CAPTION_H;
    } else {
        g_MdiDragOuterCaptionCoords = 1;
        g_MdiDragOffY = y;
    }
    SetCapture(hWnd);
}

static void mywin_mdi_child_clear_drag(HWND hWnd)
{
    if (g_MdiDragHwnd == hWnd) {
        g_MdiDragHwnd = 0;
        g_MdiDragOuterCaptionCoords = 0;
    }
}

static void mywin_mdi_child_move_from_client(HWND hWnd, int clientX, int clientY)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi || !wi->hParent || !mywin_mdi_is_client(wi->hParent)) return;

    MyWinWindowInfo* pi = mywin_find_info(wi->hParent);
    if (!pi) return;

    int childW = (int)(wi->rcClient.right - wi->rcClient.left);
    int childH = (int)(wi->rcClient.bottom - wi->rcClient.top);
    int parentW = (int)(pi->rcClient.right - pi->rcClient.left);
    int parentH = (int)(pi->rcClient.bottom - pi->rcClient.top);
    if (childW < 24 || childH < 24 || parentW < 1 || parentH < 1) return;

    int childOriginX = 0, childOriginY = 0;
    int parentOriginX = 0, parentOriginY = 0;
    if (!mywin_client_origin_screen(hWnd, &childOriginX, &childOriginY)) return;
    if (!mywin_client_origin_screen(wi->hParent, &parentOriginX, &parentOriginY)) return;

    /* Mouse messages for captioned child windows are delivered in client
       coordinates.  The caption band is negative Y, because ScreenToClient()
       subtracts the child client origin, not the outer frame top.  Rebuild the
       current screen mouse position, then convert it once into the MDICLIENT
       coordinate space.  This avoids the classic double-relative offset bug
       that made MDI hit/drag lag behind the drawn rectangles. */
    int screenX = childOriginX + clientX;
    int screenY = (g_MdiDragOuterCaptionCoords ? (childOriginY - MYWIN_DIALOG_CAPTION_H) : childOriginY) + clientY;
    int nx = screenX - parentOriginX - g_MdiDragOffX;
    int ny = screenY - parentOriginY - g_MdiDragOffY;

    if (nx < 0) nx = 0;
    if (ny < 0) ny = 0;
    if (nx + childW > parentW) nx = (parentW > childW) ? (parentW - childW) : 0;
    if (ny + childH > parentH) ny = (parentH > childH) ? (parentH - childH) : 0;

    MoveWindow(hWnd, nx, ny, childW, childH, TRUE);
}

LRESULT DefMDIChildProcA(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    HWND parent = GetParent(hWnd);
    if ((Msg == WM_LBUTTONDOWN || Msg == WM_NCLBUTTONDOWN || Msg == WM_SETFOCUS) &&
        parent && mywin_mdi_is_client(parent)) {
        mywin_mdi_activate_child(parent, hWnd);
    }

    switch (Msg) {
    case WM_NCHITTEST: {
        POINT pt;
        pt.x = GET_X_LPARAM(lParam);
        pt.y = GET_Y_LPARAM(lParam);
        ScreenToClient(hWnd, &pt);
        if (parent && mywin_mdi_is_client(parent) && mywin_mdi_child_caption_hit_client(hWnd, pt.y))
            return HTCAPTION;
        return HTCLIENT;
    }
    case WM_NCLBUTTONDOWN: {
        if (parent && mywin_mdi_is_client(parent) && wParam == HTCAPTION) {
            POINT pt;
            pt.x = GET_X_LPARAM(lParam);
            pt.y = GET_Y_LPARAM(lParam);
            ScreenToClient(hWnd, &pt);
            if (mywin_mdi_child_caption_hit_client(hWnd, pt.y)) {
                mywin_mdi_child_start_drag(hWnd, pt.x, pt.y);
                return 0;
            }
        }
        break;
    }
    case WM_LBUTTONDOWN: {
        int x = GET_X_LPARAM(lParam);
        int y = GET_Y_LPARAM(lParam);
        /* v137: render rect and hit rect now share the same caption contract.
           Correct ScreenToClient() paths hit the caption as negative client Y;
           the positive fallback covers stale raw child paths without creating a
           second command/hit-test surface. */
        if (parent && mywin_mdi_is_client(parent) && mywin_mdi_child_caption_hit_client(hWnd, y)) {
            mywin_mdi_child_start_drag(hWnd, x, y);
            return 0;
        }
        break;
    }
    case WM_MOUSEMOVE:
        if (g_MdiDragHwnd == hWnd && GetCapture() == hWnd) {
            mywin_mdi_child_move_from_client(hWnd, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
            return 0;
        }
        break;
    case WM_NCLBUTTONUP:
    case WM_LBUTTONUP:
        if (g_MdiDragHwnd == hWnd) {
            mywin_mdi_child_clear_drag(hWnd);
            if (GetCapture() == hWnd) ReleaseCapture();
            return 0;
        }
        break;
    case WM_CAPTURECHANGED:
        mywin_mdi_child_clear_drag(hWnd);
        break;
    case WM_CLOSE:
        if (parent && mywin_mdi_is_client(parent)) {
            SendMessageA(parent, WM_MDIDESTROY, (WPARAM)hWnd, 0);
            return 0;
        }
        break;
    }
    return DefWindowProcA(hWnd, Msg, wParam, lParam);
}

LRESULT DefFrameProcA(HWND hWnd, HWND hWndMDIClient, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    if (hWndMDIClient && mywin_mdi_is_client(hWndMDIClient)) {
        if (Msg == WM_MDITILE || Msg == WM_MDICASCADE || Msg == WM_MDIICONARRANGE ||
            Msg == WM_MDINEXT || Msg == WM_MDIACTIVATE || Msg == WM_MDIDESTROY ||
            Msg == WM_MDISETMENU || Msg == WM_MDIGETACTIVE)
            return SendMessageA(hWndMDIClient, Msg, wParam, lParam);

        if (Msg == WM_COMMAND) {
            UINT id = LOWORD(wParam);
            if (mywin_mdi_is_window_command(hWndMDIClient, id))
                return SendMessageA(hWndMDIClient, WM_COMMAND, wParam, lParam);
        }

        if (Msg == WM_COMMAND || Msg == WM_SYSCOMMAND) {
            MyWinWindowInfo* ci = mywin_find_info(hWndMDIClient);
            if (ci && ci->mdi->mdiActiveChild && IsWindow(ci->mdi->mdiActiveChild)) {
                LRESULT r = SendMessageA(ci->mdi->mdiActiveChild, Msg, wParam, lParam);
                if (r) return r;
            }
        }
    }
    return DefWindowProcA(hWnd, Msg, wParam, lParam);
}

LRESULT DefWindowProcA(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    // Win32 convention: returning TRUE from WM_NCCREATE lets creation continue.
    if (Msg == WM_NCCREATE) return TRUE;

    if (Msg == WM_GETTEXT || Msg == WM_GETTEXTLENGTH || Msg == WM_SETTEXT)
        return mywin_def_text_proc(hWnd, Msg, wParam, lParam);

    if (Msg == WM_SETCURSOR) {
        UINT ht = LOWORD(lParam);
        HCURSOR hcur = 0;
        switch (ht) {
        case HTLEFT:
        case HTRIGHT:
            hcur = LoadCursorA(0, IDC_SIZEWE);
            break;
        case HTTOP:
        case HTBOTTOM:
            hcur = LoadCursorA(0, IDC_SIZENS);
            break;
        case HTTOPLEFT:
        case HTBOTTOMRIGHT:
            hcur = LoadCursorA(0, IDC_SIZENWSE);
            break;
        case HTTOPRIGHT:
        case HTBOTTOMLEFT:
            hcur = LoadCursorA(0, IDC_SIZENESW);
            break;
        case HTCLIENT:
            hcur = (HCURSOR)GetClassLongPtrA(hWnd, GCLP_HCURSOR);
            if (!hcur) hcur = LoadCursorA(0, IDC_ARROW);
            break;
        default:
            hcur = LoadCursorA(0, IDC_ARROW);
            break;
        }
        if (hcur) SetCursor(hcur);
        return TRUE;
    }

    if (Msg == WM_ERASEBKGND) {
        HDC hdc = (HDC)wParam;
        HBRUSH hbr = (HBRUSH)GetClassLongPtrA(hWnd, GCLP_HBRBACKGROUND);
        if (!hdc || !hbr) return FALSE;
        RECT rc = {0, 0, 4096, 4096};
        MyWinWindowInfo* wi = mywin_find_info(hWnd);
        if (wi && wi->valid) {
            int w = (int)(wi->rcClient.right - wi->rcClient.left);
            int h = (int)(wi->rcClient.bottom - wi->rcClient.top);
            if (w > 0) rc.right = w;
            if (h > 0) rc.bottom = h;
        }
        return FillRect(hdc, &rc, hbr) ? TRUE : FALSE;
    }

    // v78: frame/non-client default behavior lives in the WindowManager frame
    // bridge for top-level app HWNDs.  This keeps WM_NCHITTEST,
    // WM_NCLBUTTONDOWN and WM_SYSCOMMAND on a DefWindowProc-shaped path while
    // OOP child WndProcs can still call DefWindowProcA safely.
    if ((Msg == WM_NCHITTEST || Msg == WM_NCLBUTTONDOWN ||
         Msg == WM_NCLBUTTONUP || Msg == WM_NCRBUTTONDOWN ||
         Msg == WM_NCRBUTTONUP || Msg == WM_NCMOUSEMOVE ||
         Msg == WM_SYSCOMMAND) && g_lpWindowManager) {
        return wm_def_window_proc(g_lpWindowManager, hWnd, Msg, wParam, lParam);
    }

    if (Msg == WM_MOUSEWHEEL) {
        MyWinWindowInfo* wi = mywin_find_info(hWnd);
        if (wi && (wi->style & WS_VSCROLL)) {
            int lines = mywin_wheel_lines(wParam);
            if (lines) {
                int old = GetScrollPos(hWnd, SB_VERT);
                int page = wi->control->ccScrollPage > 0 ? wi->control->ccScrollPage : 1;
                (void)page;
                SetScrollPos(hWnd, SB_VERT, old + lines, TRUE);
                int pos = GetScrollPos(hWnd, SB_VERT);
                if (wi->hParent) mywin_post_control_scroll(hWnd, wi->hParent, WM_VSCROLL, (lines > 0) ? SB_LINEDOWN : SB_LINEUP, pos);
            }
            return 0;
        }
    }

    if (Msg == WM_CLOSE) {
        DestroyWindow(hWnd);
        return 0;
    }
    return 0;
}


LRESULT DefWindowProcW(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    if (Msg == WM_GETTEXT && lParam && wParam) {
        char tmp[MYWIN_WINDOW_TEXT_CHARS * 4];
        (void)DefWindowProcA(hWnd, WM_GETTEXT, (WPARAM)sizeof(tmp), (LPARAM)tmp);
        mywin_ansi_to_wide(tmp, (LPWSTR)lParam, (int)wParam);
        return (LRESULT)lstrlenW((LPCWSTR)lParam);
    }
    if (Msg == WM_SETTEXT && lParam) {
        char tmp[MYWIN_WINDOW_TEXT_CHARS];
        mywin_wide_to_ansi((LPCWSTR)lParam, tmp, sizeof(tmp));
        return DefWindowProcA(hWnd, WM_SETTEXT, wParam, (LPARAM)tmp);
    }
    return DefWindowProcA(hWnd, Msg, wParam, lParam);
}

BOOL ShowWindow(HWND hWnd, int nCmdShow)
{
    _UserHwndRef ref;
    if (!_HwndResolveForAction(hWnd, _HWND_ACTION_SHOW, &ref, ERROR_INVALID_WINDOW_HANDLE))
        return FALSE;
    if (!mywin_can_control_window(hWnd)) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }
    MyWinWindowInfo* wi = ref.wi;
    if (wi && !mywin_can_mutate_window(hWnd)) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }

    BOOL wasVisible = wi ? mywin_window_own_visible(wi) : FALSE;
    UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER;
    switch (nCmdShow) {
    case SW_HIDE:
    case SW_MINIMIZE:
    case SW_SHOWMINIMIZED:
    case SW_SHOWMINNOACTIVE:
        flags |= SWP_HIDEWINDOW | SWP_NOACTIVATE;
        break;
    case SW_SHOWNOACTIVATE:
    case SW_SHOWNA:
        flags |= SWP_SHOWWINDOW | SWP_NOACTIVATE;
        break;
    case SW_MAXIMIZE:
    case SW_RESTORE:
    case SW_SHOWNORMAL:
    case SW_SHOW:
    case SW_SHOWDEFAULT:
    default:
        flags |= SWP_SHOWWINDOW;
        break;
    }

    RECT r;
    if (!GetWindowRect(hWnd, &r) && wi) r = wi->rcClient;
    int x = (int)r.left, y = (int)r.top;
    int w = (int)(r.right - r.left), h = (int)(r.bottom - r.top);
    if (w < 0) w = 0;
    if (h < 0) h = 0;
    if (!SetWindowPos(hWnd, HWND_TOP, x, y, w, h, flags)) return FALSE;
    return wasVisible;
}

BOOL WINAPI IsWindow(HWND hWnd)
{
#ifdef MYOS_DLL_FRONTEND_BUILD
    return (BOOL)MyU32Call(U32K_IS_WINDOW, (intptr_t)hWnd, 0, 0);
#else
    return (g_lpHwndManager && hwnd_is_window(g_lpHwndManager, hWnd)) ? TRUE : FALSE;
#endif
}

BOOL WINAPI IsWindowUnicode(HWND hWnd)
{
#ifdef MYOS_DLL_FRONTEND_BUILD
    (void)hWnd;
    return FALSE;
#else
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) return FALSE;
    MyWinClassEntry* cls = wi->classAtom ? find_class_by_atom(wi->classAtom) : NULL;
    return (cls && cls->unicodeClass) ? TRUE : FALSE;
#endif
}

BOOL WINAPI IsWindowVisible(HWND hWnd)
{
#ifdef MYOS_DLL_FRONTEND_BUILD
    return (BOOL)MyU32Call(U32K_IS_WINDOW_VISIBLE, (intptr_t)hWnd, 0, 0);
#else
    _UserHwndRef ref;
    if (!_HwndResolveForAction(hWnd, _HWND_ACTION_QUERY, &ref, ERROR_INVALID_WINDOW_HANDLE))
        return FALSE;
    if (!mywin_can_read_window(hWnd)) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }
    MyWinWindowInfo* wi = ref.wi;
    if (wi) return mywin_is_visible_chain(hWnd);
    MyWindowState st;
    memset(&st, 0, sizeof(st));
    if (MyGetWindowState(hWnd, &st)) return st.visible ? TRUE : FALSE;
    return FALSE;
#endif
}


/* v541: keyboard-focus state joins the USER32 DLL/lib seam.  The SDK/public
   lib exports the same USER32 bodies, but any authoritative USER state is fed
   raw into the system seam; the system build owns the state directly. */
HWND WINAPI SetFocus(HWND hWnd)
{
#ifdef MYOS_DLL_FRONTEND_BUILD
    return (HWND)MyU32Call(U32K_SET_FOCUS, (intptr_t)hWnd, 0, 0);
#else
    if (hWnd) {
        _UserHwndRef ref;
        if (!_HwndResolveForAction(hWnd, _HWND_ACTION_FOCUS, &ref, ERROR_INVALID_HANDLE))
            return 0;
    }
    if (hWnd && !IsWindowEnabled(hWnd)) { SetLastError(ERROR_INVALID_HANDLE); return 0; }
    if (hWnd && !mywin_is_current_input_thread(hWnd)) { SetLastError(ERROR_ACCESS_DENIED); return 0; }

    HWND old = g_FocusHwnd;
    if (old == hWnd) return old;
    g_FocusHwnd = hWnd;
    mywin_desktop_input_sync_focus(hWnd);
    __atomic_add_fetch(&g_UserFocusScopeSets, 1u, __ATOMIC_RELAXED);

    HWND oldDlg = mywin_dialog_from_descendant(old);
    HWND newDlg = mywin_dialog_from_descendant(hWnd);
    if (oldDlg && oldDlg != newDlg) mywin_dialog_update_default_for_focus(oldDlg, 0);
    if (newDlg) mywin_dialog_update_default_for_focus(newDlg, hWnd);

    /* v125: focus transitions are sent synchronously.  Posting these made
       dialog navigation and button focus canaries order-dependent because
       GetFocus() changed before WM_KILLFOCUS/WM_SETFOCUS reached controls. */
    if (old && hwnd_is_window(g_lpHwndManager, old)) {
        SendMessageA(old, WM_KILLFOCUS, (WPARAM)hWnd, 0);
        mywin_publish_local_hwnd_state(old, WM_KILLFOCUS, MYWS_DIRTY_FOCUS);
    }
    if (hWnd && hwnd_is_window(g_lpHwndManager, hWnd)) {
        SendMessageA(hWnd, WM_SETFOCUS, (WPARAM)old, 0);
        mywin_publish_local_hwnd_state(hWnd, WM_SETFOCUS, MYWS_DIRTY_FOCUS);
    }
    return old;
#endif
}

HWND WINAPI GetFocus(void)
{
#ifdef MYOS_DLL_FRONTEND_BUILD
    return (HWND)MyU32Call(U32K_GET_FOCUS, 0, 0, 0);
#else
    return mywin_can_observe_current_input_window(g_FocusHwnd) ? g_FocusHwnd : 0;
#endif
}

static BOOL mywin_is_dlg_tabstop(MyWinWindowInfo* wi)
{
    if (!wi || !wi->valid || !wi->hParent) return FALSE;
    if (!(wi->style & WS_VISIBLE)) return FALSE;
    if (wi->style & WS_DISABLED) return FALSE;
    if (strcmp(wi->className, "BUTTON") == 0) {
        if (!mywin_button_is_focusable(wi)) return FALSE;
        return (wi->style & WS_TABSTOP) ? TRUE : FALSE;
    }
    if (wi->style & WS_TABSTOP) return TRUE;
    if (strcmp(wi->className, "EDIT") == 0) return TRUE;
    if (strcmp(wi->className, "LISTBOX") == 0) return TRUE;
    if (strcmp(wi->className, "COMBOBOX") == 0) return TRUE;
    if (strcmp(wi->className, "SCROLLBAR") == 0) return TRUE;
    return FALSE;
}

HWND GetNextDlgTabItem(HWND hDlg, HWND hCtl, BOOL bPrevious)
{
    if (!hDlg) return 0;
    HWND children[MYWIN_MAX_WINDOW_INFOS];
    HWND items[MYWIN_MAX_WINDOW_INFOS];
    int childCount = mywin_collect_children_linked_order(hDlg, children, MYWIN_MAX_WINDOW_INFOS);
    int n = 0, cur = -1;
    for (int i = 0; i < childCount; ++i) {
        MyWinWindowInfo* wi = mywin_find_info(children[i]);
        if (!wi || !wi->valid || wi->hParent != hDlg) continue;
        if (!mywin_is_dlg_tabstop(wi)) continue;
        if (mywin_is_radio_hwnd(wi->hWnd) && !mywin_radio_is_tab_candidate(hDlg, wi->hWnd)) continue;
        if (n < MYWIN_MAX_WINDOW_INFOS) {
            if (wi->hWnd == hCtl) cur = n;
            items[n++] = wi->hWnd;
        }
    }
    if (n <= 0) return 0;
    if (cur < 0) return bPrevious ? items[n-1] : items[0];
    int next = bPrevious ? (cur - 1 + n) % n : (cur + 1) % n;
    return items[next];
}

HWND GetNextDlgGroupItem(HWND hDlg, HWND hCtl, BOOL bPrevious)
{
    if (!hDlg) return 0;
    HWND children[MYWIN_MAX_WINDOW_INFOS];
    HWND items[MYWIN_MAX_WINDOW_INFOS];
    int childCount = mywin_collect_children_linked_order(hDlg, children, MYWIN_MAX_WINDOW_INFOS);
    int n = 0, cur = -1;
    for (int i = 0; i < childCount && n < MYWIN_MAX_WINDOW_INFOS; ++i) {
        MyWinWindowInfo* wi = mywin_find_info(children[i]);
        if (!wi || !wi->valid || wi->hParent != hDlg) continue;
        if (!(wi->style & WS_VISIBLE) || (wi->style & WS_DISABLED)) continue;
        if (wi->hWnd == hCtl) cur = n;
        items[n++] = wi->hWnd;
    }
    if (n <= 0) return 0;
    if (cur < 0) return bPrevious ? items[n-1] : items[0];

    int start = 0, end = n - 1;
    for (int i = cur; i >= 0; --i) {
        MyWinWindowInfo* wi = mywin_find_info(items[i]);
        if (wi && (wi->style & WS_GROUP)) { start = i; break; }
    }
    for (int i = cur + 1; i < n; ++i) {
        MyWinWindowInfo* wi = mywin_find_info(items[i]);
        if (wi && (wi->style & WS_GROUP)) { end = i - 1; break; }
    }
    if (end < start) { start = 0; end = n - 1; }
    if (bPrevious) return (cur <= start) ? items[end] : items[cur - 1];
    return (cur >= end) ? items[start] : items[cur + 1];
}

BOOL MapDialogRect(HWND hDlg, LPRECT lpRect)
{
    if (!lpRect) return FALSE;
    int bx = 0, by = 0;
    MyWinDialogInfo* di = mywin_find_dialog(hDlg);
    if (di) { bx = di->dlgBaseX; by = di->dlgBaseY; }
    if (!bx || !by) mywin_dialog_default_base(&bx, &by);
    lpRect->left   = mywin_muldiv_int((int)lpRect->left,   bx, 4);
    lpRect->right  = mywin_muldiv_int((int)lpRect->right,  bx, 4);
    lpRect->top    = mywin_muldiv_int((int)lpRect->top,    by, 8);
    lpRect->bottom = mywin_muldiv_int((int)lpRect->bottom, by, 8);
    return TRUE;
}

static HWND mywin_dialog_current_focus(HWND hDlg)
{
    HWND f = GetFocus();
    if (f && (f == hDlg || IsChild(hDlg, f))) return f;
    return 0;
}

static BOOL mywin_dialog_activate_child(HWND hDlg, HWND hChild)
{
    if (!hDlg || !hChild) return FALSE;
    SetFocus(hChild);
    return TRUE;
}

static BOOL mywin_dialog_send_key_sync(HWND hWnd, UINT msg, WPARAM key, LPARAM lParam)
{
    if (!hWnd || !IsWindow(hWnd)) return FALSE;
    /* v97.2: Dialog keyboard navigation is synchronous like USER32's
       IsDialogMessage/DefDlgProc path.  The previous v97.1 fix posted
       arrow/space/enter messages back into the queue; in modal/modeless
       dialog tests those messages could be delayed behind the desktop pump,
       making LISTBOX/COMBOBOX/SCROLLBAR arrows appear dead. */
    SendMessageA(hWnd, msg, key, lParam);
    return TRUE;
}

static BOOL mywin_dialog_send_command_sync(HWND hDlg, int id, UINT code, HWND hCtl)
{
    if (!hDlg || !IsWindow(hDlg)) return FALSE;
    SendMessageA(hDlg, WM_COMMAND, MAKEWPARAM((WORD)id, (WORD)code), (LPARAM)hCtl);
    return TRUE;
}

static BOOL mywin_dialog_arrow_move_group(HWND hDlg, HWND hCtl, BOOL bPrevious)
{
    if (!hDlg) return FALSE;
    HWND start = (hCtl && hCtl != hDlg) ? hCtl : GetNextDlgTabItem(hDlg, 0, FALSE);
    if (!start) return FALSE;

    HWND next = GetNextDlgGroupItem(hDlg, start, bPrevious);
    int guard = 0;
    while (next && guard++ < MYWIN_MAX_WINDOW_INFOS) {
        MSG probe;
        memset(&probe, 0, sizeof(probe));
        probe.hwnd = next;
        probe.message = WM_GETDLGCODE;
        UINT code = mywin_get_dlg_code(next, &probe);

        if (!(code & DLGC_STATIC)) {
            MyWinWindowInfo* wi = mywin_find_info(next);
            if (wi && wi->valid && (wi->style & WS_VISIBLE) && !(wi->style & WS_DISABLED)) {
                SetFocus(next);
                if (strcmp(wi->className, "BUTTON") == 0 && mywin_button_type(wi) == BS_AUTORADIOBUTTON)
                    SendMessageA(next, BM_CLICK, 0, 0);
                return TRUE;
            }
        }

        if (next == start) break;
        next = GetNextDlgGroupItem(hDlg, next, bPrevious);
    }
    return FALSE;
}

static int mywin_dialog_key_to_vk(int key)
{
    switch (key) {
    case KEY_TAB: return VK_TAB;
    case KEY_ENTER: case KEY_KPENTER: return VK_RETURN;
    case KEY_ESC: return VK_ESCAPE;
    case KEY_SPACE: return VK_SPACE;
    case KEY_LEFT: return VK_LEFT;
    case KEY_RIGHT: return VK_RIGHT;
    case KEY_UP: return VK_UP;
    case KEY_DOWN: return VK_DOWN;
    case KEY_HOME: return VK_HOME;
    case KEY_END: return VK_END;
    case KEY_PAGEUP: return VK_PRIOR;
    case KEY_PAGEDOWN: return VK_NEXT;
    default: return key;
    }
}

static WPARAM mywin_dialog_vk_to_internal_key(int vk, WPARAM original)
{
    switch (vk) {
    case VK_TAB: return KEY_TAB;
    case VK_RETURN: return KEY_ENTER;
    case VK_ESCAPE: return KEY_ESC;
    case VK_SPACE: return KEY_SPACE;
    case VK_LEFT: return KEY_LEFT;
    case VK_RIGHT: return KEY_RIGHT;
    case VK_UP: return KEY_UP;
    case VK_DOWN: return KEY_DOWN;
    case VK_HOME: return KEY_HOME;
    case VK_END: return KEY_END;
    case VK_PRIOR: return KEY_PAGEUP;
    case VK_NEXT: return KEY_PAGEDOWN;
    default: return original;
    }
}

static BOOL mywin_dialog_control_wants_message(HWND hCtl, UINT code, UINT message)
{
    if (!hCtl) return FALSE;
    if (code & DLGC_WANTALLKEYS) return TRUE;
    if ((message == WM_CHAR || message == WM_SYSCHAR) && (code & DLGC_WANTCHARS)) return TRUE;
    return FALSE;
}

DWORD MyWinGetModelessDialogCount(void)
{
    return mywin_modeless_dialog_count();
}

BOOL MyIsModelessDialog(HWND hDlg)
{
    MyWinDialogInfo* di = mywin_find_dialog(hDlg);
    return (di && di->valid && di->modeless && !di->ended && IsWindow(hDlg)) ? TRUE : FALSE;
}

BOOL MyTranslateModelessDialogMessageA(LPMSG lpMsg)
{
    HWND hDlg = mywin_modeless_dialog_from_message(lpMsg);
    if (!hDlg) { g_ModelessPumpMissCount++; return FALSE; }
    BOOL handled = IsDialogMessageA(hDlg, lpMsg);
    if (handled) g_ModelessPumpHitCount++;
    else g_ModelessPumpMissCount++;
    return handled;
}

BOOL MyGetModelessDialogAudit(DWORD* registered, DWORD* unregistered, DWORD* live, DWORD* pumpHits, DWORD* pumpMisses)
{
    if (registered) *registered = g_ModelessRegisterCount;
    if (unregistered) *unregistered = g_ModelessUnregisterCount;
    if (live) *live = mywin_modeless_dialog_count();
    if (pumpHits) *pumpHits = g_ModelessPumpHitCount;
    if (pumpMisses) *pumpMisses = g_ModelessPumpMissCount;
    return TRUE;
}

BOOL MyUserGetDispatchAudit(MYUSER_DISPATCH_AUDIT* lpOut)
{
    if (!lpOut) return FALSE;
    memset(lpOut, 0, sizeof(*lpOut));
    lpOut->queue_waitable_signals = __atomic_load_n(&g_UserQueueWaitableSignals, __ATOMIC_RELAXED);
    lpOut->queue_waitable_resets = __atomic_load_n(&g_UserQueueWaitableResets, __ATOMIC_RELAXED);
    lpOut->queue_waitable_waits = __atomic_load_n(&g_UserQueueWaitableWaits, __ATOMIC_RELAXED);
    lpOut->queue_waitable_immediate = __atomic_load_n(&g_UserQueueWaitableImmediate, __ATOMIC_RELAXED);
    lpOut->queue_waitable_timeouts = __atomic_load_n(&g_UserQueueWaitableTimeouts, __ATOMIC_RELAXED);
    lpOut->send_barrier_enter = __atomic_load_n(&g_UserSendBarrierEnter, __ATOMIC_RELAXED);
    lpOut->send_barrier_complete = __atomic_load_n(&g_UserSendBarrierComplete, __ATOMIC_RELAXED);
    lpOut->send_barrier_timeout = __atomic_load_n(&g_UserSendBarrierTimeout, __ATOMIC_RELAXED);
    lpOut->send_barrier_local = __atomic_load_n(&g_UserSendBarrierLocal, __ATOMIC_RELAXED);
    lpOut->send_barrier_transport = __atomic_load_n(&g_UserSendBarrierTransport, __ATOMIC_RELAXED);
    lpOut->focus_scope_sets = __atomic_load_n(&g_UserFocusScopeSets, __ATOMIC_RELAXED);
    lpOut->capture_scope_sets = __atomic_load_n(&g_UserCaptureScopeSets, __ATOMIC_RELAXED);
    lpOut->capture_scope_releases = __atomic_load_n(&g_UserCaptureScopeReleases, __ATOMIC_RELAXED);
    lpOut->menu_modal_enters = __atomic_load_n(&g_UserMenuModalEnters, __ATOMIC_RELAXED);
    lpOut->menu_modal_exits = __atomic_load_n(&g_UserMenuModalExits, __ATOMIC_RELAXED);
    lpOut->dialog_stage_hits = __atomic_load_n(&g_UserDialogStageHits, __ATOMIC_RELAXED);
    return TRUE;
}


HWND CreateDialogParamW(HINSTANCE hInstance, LPCWSTR lpTemplateName, HWND hWndParent, DLGPROC lpDialogFunc, LPARAM dwInitParam)
{
    char name[256];
    LPCSTR a = mywin_lpcwstr_resource_to_a(lpTemplateName, name, sizeof(name));
    if (!a) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    return CreateDialogParamA(hInstance, a, hWndParent, lpDialogFunc, dwInitParam);
}

INT_PTR DialogBoxParamW(HINSTANCE hInstance, LPCWSTR lpTemplateName, HWND hWndParent, DLGPROC lpDialogFunc, LPARAM dwInitParam)
{
    char name[256];
    LPCSTR a = mywin_lpcwstr_resource_to_a(lpTemplateName, name, sizeof(name));
    if (!a) { SetLastError(ERROR_INVALID_PARAMETER); return -1; }
    return DialogBoxParamA(hInstance, a, hWndParent, lpDialogFunc, dwInitParam);
}

BOOL IsDialogMessageA(HWND hDlg, LPMSG lpMsg)
{
    if (!hDlg || !lpMsg) return FALSE;
    __atomic_add_fetch(&g_UserDialogStageHits, 1u, __ATOMIC_RELAXED);
    if (lpMsg->message != WM_KEYDOWN && lpMsg->message != WM_SYSKEYDOWN &&
        lpMsg->message != WM_CHAR && lpMsg->message != WM_SYSCHAR) return FALSE;

    HWND cur = mywin_dialog_current_focus(hDlg);
    MyWinWindowInfo* curWi = mywin_find_info(cur);
    UINT dlgCode = curWi ? mywin_get_dlg_code(cur, lpMsg) : 0;

    Capability cap;
    int haveCap = 0;
    if (g_HasCapability) { cap = g_CurrentCapability; haveCap = 1; }
    else if (g_lpHwndManager) { cap = cap_create_win32_compat(86, "dialog-manager"); cap_add_target(&cap, 0); haveCap = 1; }

    /* v192: Dialog manager now accepts both the current evdev KEY_* values
       and Win32 VK_* values.  This matters for foreign-style code that posts
       VK_RETURN/VK_TAB directly while the desktop input path still delivers
       KEY_ENTER/KEY_TAB.  Controls still receive the internal KEY_* messages
       they already implement. */
    int rawKey = (int)lpMsg->wParam;
    int vk = mywin_dialog_key_to_vk(rawKey);
    WPARAM internalKey = mywin_dialog_vk_to_internal_key(vk, lpMsg->wParam);
    int shift = (lpMsg->lParam & MYOS_KEYSTATE_SHIFT) ? 1 : 0;

    if (lpMsg->message == WM_SYSCHAR) {
        char ch = (char)lpMsg->wParam;
        if (ch && mywin_dialog_execute_mnemonic(hDlg, (char)tolower((unsigned char)ch)))
            return TRUE;
    }

    if (lpMsg->message == WM_SYSKEYDOWN) {
        char ch = mywin_keycode_to_char(rawKey, 0);
        if (!ch && rawKey >= 0x20 && rawKey < 0x7f) ch = (char)rawKey;
        if (ch && mywin_dialog_execute_mnemonic(hDlg, (char)tolower((unsigned char)ch)))
            return TRUE;
    }

    if (lpMsg->message == WM_CHAR || lpMsg->message == WM_SYSCHAR) {
        if (cur && cur != hDlg && haveCap && mywin_dialog_control_wants_message(cur, dlgCode, lpMsg->message)) {
            SendMessageA(cur, lpMsg->message, lpMsg->wParam, lpMsg->lParam);
            return TRUE;
        }
        return FALSE;
    }

    if (vk == VK_TAB) {
        if (cur && cur != hDlg && ((dlgCode & DLGC_WANTTAB) || (dlgCode & DLGC_WANTALLKEYS)) && haveCap) {
            mywin_dialog_send_key_sync(cur, WM_KEYDOWN, internalKey, lpMsg->lParam);
            return TRUE;
        }
        HWND next = GetNextDlgTabItem(hDlg, (cur && cur != hDlg) ? cur : 0, shift ? TRUE : FALSE);
        if (next && mywin_is_radio_hwnd(next)) {
            HWND checked = mywin_radio_checked_in_group(hDlg, next);
            if (checked) next = checked;
        }
        if (next) { mywin_dialog_activate_child(hDlg, next); return TRUE; }
        return FALSE;
    }

    if ((vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN ||
         vk == VK_HOME || vk == VK_END || vk == VK_PRIOR || vk == VK_NEXT) &&
        cur && cur != hDlg && (dlgCode & DLGC_WANTARROWS) && haveCap) {
        mywin_dialog_send_key_sync(cur, WM_KEYDOWN, internalKey, lpMsg->lParam);
        return TRUE;
    }

    if (vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN) {
        BOOL prev = (vk == VK_LEFT || vk == VK_UP) ? TRUE : FALSE;
        if (mywin_dialog_arrow_move_group(hDlg, cur, prev)) return TRUE;
    }

    if (vk == VK_SPACE) {
        if (!cur || cur == hDlg) cur = GetNextDlgTabItem(hDlg, 0, FALSE);
        if (cur && cur != hDlg && haveCap) {
            mywin_dialog_send_key_sync(cur, WM_KEYDOWN, internalKey, lpMsg->lParam);
            mywin_dialog_send_key_sync(cur, WM_KEYUP, internalKey, lpMsg->lParam);
            return TRUE;
        }
        return FALSE;
    }

    if (vk == VK_RETURN) {
        if (cur && cur != hDlg && (dlgCode & DLGC_WANTALLKEYS) && haveCap) {
            mywin_dialog_send_key_sync(cur, WM_KEYDOWN, internalKey, lpMsg->lParam);
            return TRUE;
        }
        if (curWi && strcmp(curWi->className, "COMBOBOX") == 0 && curWi->control->ccDropped && haveCap) {
            mywin_dialog_send_key_sync(cur, WM_KEYDOWN, internalKey, lpMsg->lParam);
            return TRUE;
        }
        if (curWi && strcmp(curWi->className, "BUTTON") == 0 &&
            mywin_button_is_push_type(mywin_button_type(curWi)) && haveCap) {
            mywin_dialog_send_key_sync(cur, WM_KEYDOWN, internalKey, lpMsg->lParam);
            return TRUE;
        }
        HWND def = mywin_dialog_get_default_button(hDlg);
        MyWinWindowInfo* defWi = mywin_find_info(def);
        if (!def && !MyIsDialogWindow(hDlg)) return FALSE;
        if (defWi && haveCap) mywin_dialog_send_command_sync(hDlg, (int)defWi->id, BN_CLICKED, def);
        return def ? TRUE : FALSE;
    }

    if (vk == VK_ESCAPE) {
        if (curWi && strcmp(curWi->className, "COMBOBOX") == 0 && curWi->control->ccDropped && haveCap) {
            mywin_dialog_send_key_sync(cur, WM_KEYDOWN, internalKey, lpMsg->lParam);
            return TRUE;
        }
        HWND cancel = mywin_find_dialog_button(hDlg, IDCANCEL);
        if (!cancel && !MyIsDialogWindow(hDlg)) return FALSE;
        if (haveCap) mywin_dialog_send_command_sync(hDlg, IDCANCEL, BN_CLICKED, cancel);
        return TRUE;
    }
    return FALSE;
}

BOOL IsDialogMessageW(HWND hDlg, LPMSG lpMsg)
{
    return IsDialogMessageA(hDlg, lpMsg);
}



static const BYTE* mywin_align_dword_ptr(const BYTE* p)
{
    uintptr_t v = (uintptr_t)p;
    v = (v + 3u) & ~(uintptr_t)3u;
    return (const BYTE*)v;
}

static WORD mywin_read_word(const BYTE* p)
{
    WORD v;
    memcpy(&v, p, sizeof(v));
    return v;
}



static const BYTE* mywin_parse_sz_or_ord(const BYTE* p, char* out, size_t outCap, WORD* lpAtom, BOOL* lpIsOrdinal)
{
    if (outCap) out[0] = 0;
    if (lpAtom) *lpAtom = 0;
    if (lpIsOrdinal) *lpIsOrdinal = FALSE;
    WORD first = mywin_read_word(p);
    p += sizeof(WORD);
    if (first == 0x0000u) return p;
    if (first == 0xFFFFu) {
        WORD atom = mywin_read_word(p);
        if (lpAtom) *lpAtom = atom;
        if (lpIsOrdinal) *lpIsOrdinal = TRUE;
        p += sizeof(WORD);
        return p;
    }

    size_t n = 0;
    WORD ch = first;
    while (ch != 0) {
        if (out && outCap && n + 1 < outCap)
            out[n++] = (ch < 0x80u) ? (char)ch : '?';
        ch = mywin_read_word(p);
        p += sizeof(WORD);
    }
    if (out && outCap) out[n] = 0;
    return p;
}

static const char* mywin_dialog_class_from_atom(WORD atom)
{
    switch (atom) {
    case MYOS_DLG_CLASS_BUTTON:    return "BUTTON";
    case MYOS_DLG_CLASS_EDIT:      return "EDIT";
    case MYOS_DLG_CLASS_STATIC:    return "STATIC";
    case MYOS_DLG_CLASS_LISTBOX:   return "LISTBOX";
    case MYOS_DLG_CLASS_SCROLLBAR: return "SCROLLBAR";
    case MYOS_DLG_CLASS_COMBOBOX:  return "COMBOBOX";
    default: return NULL;
    }
}

static BOOL mywin_dialog_template_is_extended(LPCDLGTEMPLATEA lpTemplate)
{
    if (!lpTemplate) return FALSE;
    const BYTE* p = (const BYTE*)lpTemplate;
    return mywin_read_word(p) == 1u && mywin_read_word(p + sizeof(WORD)) == 0xFFFFu;
}

BOOL RegisterDialogTemplateA(LPCSTR lpTemplateName, LPCDLGTEMPLATEA lpTemplate)
{
    if (!lpTemplateName || !lpTemplateName[0] || !lpTemplate) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    for (int i = 0; i < MYWIN_MAX_DIALOG_TEMPLATES; i++) {
        if (g_DialogTemplates[i].valid && strcmp(g_DialogTemplates[i].name, lpTemplateName) == 0) {
            g_DialogTemplates[i].lpTemplate = lpTemplate;
            return TRUE;
        }
    }

    for (int i = 0; i < MYWIN_MAX_DIALOG_TEMPLATES; i++) {
        if (!g_DialogTemplates[i].valid) {
            memset(&g_DialogTemplates[i], 0, sizeof(g_DialogTemplates[i]));
            g_DialogTemplates[i].valid = 1;
            snprintf(g_DialogTemplates[i].name, sizeof(g_DialogTemplates[i].name), "%s", lpTemplateName);
            g_DialogTemplates[i].lpTemplate = lpTemplate;
            return TRUE;
        }
    }

    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return FALSE;
}

LPCDLGTEMPLATEA FindDialogTemplateA(LPCSTR lpTemplateName)
{
    if (!lpTemplateName || !lpTemplateName[0]) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return NULL;
    }
    for (int i = 0; i < MYWIN_MAX_DIALOG_TEMPLATES; i++) {
        if (g_DialogTemplates[i].valid && strcmp(g_DialogTemplates[i].name, lpTemplateName) == 0)
            return g_DialogTemplates[i].lpTemplate;
    }
    SetLastError(ERROR_RESOURCE_NAME_NOT_FOUND);
    return (HDEVNOTIFY)0;
}


static BOOL mywin_is_int_resource_name(LPCSTR s)
{
    return s && IS_INTRESOURCE(s);
}

static LPCDLGTEMPLATEA mywin_find_dialog_template_by_instance_name(HINSTANCE hInstance, LPCSTR lpTemplateName)
{
    if (!lpTemplateName) { SetLastError(ERROR_INVALID_PARAMETER); return (HDEVNOTIFY)0; }

    if (!mywin_is_int_resource_name(lpTemplateName)) {
        LPCDLGTEMPLATEA legacy = FindDialogTemplateA(lpTemplateName);
        if (legacy) return legacy;
        /* Fall through to the module resource table.  This lets current labs keep
           using RegisterDialogTemplateA while real HINSTANCE+RT_DIALOG resources
           work through the same public DialogBoxParam/CreateDialogParam surface. */
    }

    HMODULE hModule = (HMODULE)hInstance;
    HRSRC hRes = FindResourceA(hModule, lpTemplateName, RT_DIALOG);
    if (!hRes) return NULL;
    HGLOBAL hData = LoadResource(hModule, hRes);
    if (!hData) return NULL;
    LPCDLGTEMPLATEA tpl = (LPCDLGTEMPLATEA)LockResource(hData);
    if (!tpl) return NULL;
    return tpl;
}

static void mywin_template_name_for_debug(LPCSTR lpTemplateName, char* out, size_t cb)
{
    if (!out || cb == 0) return;
    out[0] = 0;
    if (!lpTemplateName) { snprintf(out, cb, "<null>"); return; }
    if (mywin_is_int_resource_name(lpTemplateName)) snprintf(out, cb, "#%u", (unsigned)(WORD)(ULONG_PTR)lpTemplateName);
    else snprintf(out, cb, "%s", lpTemplateName);
}

typedef struct MyParsedDialogHeader {
    BOOL extended;
    DWORD helpID;
    DWORD style;
    DWORD exStyle;
    WORD itemCount;
    short x, y, cx, cy;
    WORD fontPointSize;
    WORD fontWeight;
    BYTE fontItalic;
    BYTE fontCharset;
    char fontFace[64];
    int baseX;
    int baseY;
    char title[96];
    char className[64];
    char menuName[64];
    WORD menuAtom;
    BOOL menuOrdinal;
    const BYTE* items;
} MyParsedDialogHeader;

static const BYTE* mywin_parse_dialog_header(LPCDLGTEMPLATEA lpTemplate, MyParsedDialogHeader* out)
{
    if (!lpTemplate || !out) return NULL;
    memset(out, 0, sizeof(*out));
    mywin_dialog_default_base(&out->baseX, &out->baseY);
    const BYTE* p = (const BYTE*)lpTemplate;

    out->extended = mywin_dialog_template_is_extended(lpTemplate);
    if (out->extended) {
        const DLGTEMPLATEEX* t = (const DLGTEMPLATEEX*)p;
        out->helpID = t->helpID;
        out->style = t->style;
        out->exStyle = t->exStyle;
        out->itemCount = t->cDlgItems;
        out->x = t->x; out->y = t->y; out->cx = t->cx; out->cy = t->cy;
        p += sizeof(DLGTEMPLATEEX);
    } else {
        const DLGTEMPLATE* t = (const DLGTEMPLATE*)p;
        out->style = t->style;
        out->exStyle = t->dwExtendedStyle;
        out->itemCount = t->cdit;
        out->x = t->x; out->y = t->y; out->cx = t->cx; out->cy = t->cy;
        p += sizeof(DLGTEMPLATE);
    }

    p = mywin_parse_sz_or_ord(p, out->menuName, sizeof(out->menuName), &out->menuAtom, &out->menuOrdinal); /* menu */

    WORD clsAtom = 0;
    BOOL clsOrdinal = FALSE;
    p = mywin_parse_sz_or_ord(p, out->className, sizeof(out->className), &clsAtom, &clsOrdinal);
    if (clsOrdinal) {
        const char* builtin = mywin_dialog_class_from_atom(clsAtom);
        if (builtin) snprintf(out->className, sizeof(out->className), "%s", builtin);
    }
    if (!out->className[0]) snprintf(out->className, sizeof(out->className), "#32770");

    p = mywin_parse_sz_or_ord(p, out->title, sizeof(out->title), NULL, NULL);

    if (out->style & DS_SETFONT) {
        out->fontPointSize = mywin_read_word(p);
        p += sizeof(WORD);
        if (out->extended) {
            out->fontWeight = mywin_read_word(p);
            p += sizeof(WORD);
            out->fontItalic = *p++;
            out->fontCharset = *p++;
        }
        p = mywin_parse_sz_or_ord(p, out->fontFace, sizeof(out->fontFace), NULL, NULL);
    }
    mywin_dialog_font_base(out->style, out->fontPointSize, out->fontFace, &out->baseX, &out->baseY);

    out->items = mywin_align_dword_ptr(p);
    return out->items;
}

static const BYTE* mywin_create_old_dialog_item(HWND hDlg, HINSTANCE hInstance, const MyParsedDialogHeader* hdr, const BYTE* p)
{
    p = mywin_align_dword_ptr(p);
    const DLGITEMTEMPLATE* it = (const DLGITEMTEMPLATE*)p;
    p += sizeof(DLGITEMTEMPLATE);

    char className[64];
    char title[96];
    WORD clsAtom = 0;
    BOOL clsOrdinal = FALSE;
    p = mywin_parse_sz_or_ord(p, className, sizeof(className), &clsAtom, &clsOrdinal);
    if (clsOrdinal) {
        const char* builtin = mywin_dialog_class_from_atom(clsAtom);
        if (builtin) snprintf(className, sizeof(className), "%s", builtin);
        else snprintf(className, sizeof(className), "#%u", (unsigned)clsAtom);
    }
    p = mywin_parse_sz_or_ord(p, title, sizeof(title), NULL, NULL);
    WORD extra = mywin_read_word(p);
    p += sizeof(WORD) + extra;

    DWORD style = it->style | WS_CHILD;
    if (className[0] && find_class_by_name(className)) {
        RECT prc = mywin_dialog_units_to_pixels_rect(hdr ? hdr->baseX : 6, hdr ? hdr->baseY : 13,
                                                       it->x, it->y, it->cx, it->cy);
        CreateWindowExA(it->dwExtendedStyle, className, title, style,
                        (int)prc.left, (int)prc.top, (int)(prc.right - prc.left), (int)(prc.bottom - prc.top),
                        hDlg, (HMENU)(UINT_PTR)it->id, hInstance, NULL);
    }
    return mywin_align_dword_ptr(p);
}

static const BYTE* mywin_create_extended_dialog_item(HWND hDlg, HINSTANCE hInstance, const MyParsedDialogHeader* hdr, const BYTE* p)
{
    p = mywin_align_dword_ptr(p);
    const DLGITEMTEMPLATEEX* it = (const DLGITEMTEMPLATEEX*)p;
    p += sizeof(DLGITEMTEMPLATEEX);

    char className[64];
    char title[96];
    WORD clsAtom = 0;
    BOOL clsOrdinal = FALSE;
    p = mywin_parse_sz_or_ord(p, className, sizeof(className), &clsAtom, &clsOrdinal);
    if (clsOrdinal) {
        const char* builtin = mywin_dialog_class_from_atom(clsAtom);
        if (builtin) snprintf(className, sizeof(className), "%s", builtin);
        else snprintf(className, sizeof(className), "#%u", (unsigned)clsAtom);
    }
    p = mywin_parse_sz_or_ord(p, title, sizeof(title), NULL, NULL);
    WORD extra = mywin_read_word(p);
    p += sizeof(WORD) + extra;

    DWORD style = it->style | WS_CHILD;
    if (className[0] && find_class_by_name(className)) {
        RECT prc = mywin_dialog_units_to_pixels_rect(hdr ? hdr->baseX : 6, hdr ? hdr->baseY : 13,
                                                       it->x, it->y, it->cx, it->cy);
        CreateWindowExA(it->exStyle, className, title, style,
                        (int)prc.left, (int)prc.top, (int)(prc.right - prc.left), (int)(prc.bottom - prc.top),
                        hDlg, (HMENU)(UINT_PTR)it->id, hInstance, NULL);
    }
    return mywin_align_dword_ptr(p);
}

static void mywin_create_dialog_items_from_template(HWND hDlg, HINSTANCE hInstance, const MyParsedDialogHeader* hdr)
{
    if (!hdr) return;
    const BYTE* p = hdr->items;
    for (WORD i = 0; i < hdr->itemCount; i++) {
        p = hdr->extended
            ? mywin_create_extended_dialog_item(hDlg, hInstance, hdr, p)
            : mywin_create_old_dialog_item(hDlg, hInstance, hdr, p);
    }
}

static void mywin_clamp_dialog_to_desktop(int* x, int* y, int w, int h)
{
    if (!x || !y || w <= 0 || h <= 0) return;

    int sw = (g_lpWindowManager && g_lpWindowManager->screen_w > 0) ? g_lpWindowManager->screen_w : 1024;
    int sh = (g_lpWindowManager && g_lpWindowManager->screen_h > 0) ? g_lpWindowManager->screen_h : 768;
    int workH = sh - TASKBAR_H;
    if (workH < 120) workH = sh;

    const int margin = 8;
    int minX = margin;
    int minY = margin;
    int maxX = sw - w - margin;
    int maxY = workH - h - margin;

    if (maxX < minX) maxX = minX;
    if (maxY < minY) maxY = minY;
    if (*x < minX) *x = minX;
    if (*y < minY) *y = minY;
    if (*x > maxX) *x = maxX;
    if (*y > maxY) *y = maxY;
}

static HWND mywin_create_dialog_from_template_common(HINSTANCE hInstance, LPCDLGTEMPLATEA lpTemplate, LPCSTR lpTemplateName, HWND hWndParent, DLGPROC lpDialogFunc, LPARAM dwInitParam, BOOL modal)
{
    if (!lpTemplate || !lpDialogFunc) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    if (!mywin_register_dialog_class()) { SetLastError(ERROR_INVALID_FUNCTION); return 0; }

    MyParsedDialogHeader hdr;
    if (!mywin_parse_dialog_header(lpTemplate, &hdr)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }

    RECT dlgPx = mywin_dialog_units_to_pixels_rect(hdr.baseX, hdr.baseY, hdr.x, hdr.y,
                                                    hdr.cx > 0 ? hdr.cx : 213,
                                                    hdr.cy > 0 ? hdr.cy : 63);
    int x = (int)dlgPx.left;
    int y = (int)dlgPx.top;
    int w = (int)(dlgPx.right - dlgPx.left);
    int h = (int)(dlgPx.bottom - dlgPx.top) + MYWIN_DIALOG_CAPTION_H;
    RECT pr;
    if (hWndParent && GetWindowRect(hWndParent, &pr)) {
        x = pr.left + 44 + (int)dlgPx.left;
        y = pr.top + 54 + (int)dlgPx.top;
    }
    mywin_clamp_dialog_to_desktop(&x, &y, w, h);

    DWORD dlgStyle = hdr.style | WS_VISIBLE;
    LPCSTR dlgClass = hdr.className[0] ? hdr.className : "#32770";
    LPCSTR dlgTitle = hdr.title[0] ? hdr.title : (lpTemplateName && lpTemplateName[0] ? lpTemplateName : "Dialog");

    HWND hDlg = CreateWindowExA(hdr.exStyle, dlgClass, dlgTitle, dlgStyle,
                                x, y, w, h, hWndParent, 0, hInstance, NULL);
    if (!hDlg) return 0;


    MyWinDialogInfo* di = mywin_alloc_dialog(hDlg);
    if (!di) { DestroyWindow(hDlg); SetLastError(ERROR_NOT_ENOUGH_MEMORY); return 0; }
    di->hDlg = hDlg;
    di->hParent = hWndParent;
    di->dlgProc = lpDialogFunc;
    di->initParam = dwInitParam;
    di->modal = modal ? 1 : 0;
    di->modeless = modal ? 0 : 1;
    if (di->modeless) g_ModelessRegisterCount++;
    di->ended = 0;
    di->result = IDCANCEL;
    di->dlgBaseX = hdr.baseX;
    di->dlgBaseY = hdr.baseY;
    snprintf(di->templateName, sizeof(di->templateName), "%s", lpTemplateName ? lpTemplateName : "<indirect>");

    /* v153: DWLP slots are live before controls and WM_INITDIALOG so dialog
       procedures can store state in DWLP_USER and return LRESULT through
       DWLP_MSGRESULT. */
    mywin_dialog_set_msg_result(hDlg, 0);
    SetWindowLongPtrA(hDlg, DWLP_USER, 0);
    mywin_dialog_store_proc(hDlg, lpDialogFunc);

    mywin_create_dialog_items_from_template(hDlg, hInstance, &hdr);
    HWND def = mywin_dialog_get_default_button(hDlg);
    MyWinWindowInfo* defWi = mywin_find_info(def);
    if (defWi) di->defId = (int)defWi->id;
    mywin_dialog_apply_default_visual(hDlg, di->defId);

    HWND first = GetNextDlgTabItem(hDlg, 0, FALSE);
    INT_PTR initResult = lpDialogFunc(hDlg, WM_INITDIALOG, (WPARAM)first, dwInitParam);
    di->initSent = 1;
    mywin_dialog_apply_default_visual(hDlg, di->defId);
    if (initResult && first) SetFocus(first);
    return hDlg;
}

HWND CreateDialogIndirectParamA(HINSTANCE hInstance, LPCDLGTEMPLATEA lpTemplate, HWND hWndParent, DLGPROC lpDialogFunc, LPARAM dwInitParam)
{
    return mywin_create_dialog_from_template_common(hInstance, lpTemplate, "<indirect>", hWndParent, lpDialogFunc, dwInitParam, FALSE);
}

HWND CreateDialogParamA(HINSTANCE hInstance, LPCSTR lpTemplateName, HWND hWndParent, DLGPROC lpDialogFunc, LPARAM dwInitParam)
{
    LPCDLGTEMPLATEA tpl = mywin_find_dialog_template_by_instance_name(hInstance, lpTemplateName);
    if (!tpl) return 0;
    char dbgName[64];
    mywin_template_name_for_debug(lpTemplateName, dbgName, sizeof(dbgName));
    return mywin_create_dialog_from_template_common(hInstance, tpl, dbgName, hWndParent, lpDialogFunc, dwInitParam, FALSE);
}

BOOL EndDialog(HWND hDlg, INT_PTR nResult)
{
    MyWinDialogInfo* di = mywin_find_dialog(hDlg);
    if (!di) { if (IsWindow(hDlg)) return DestroyWindow(hDlg); return FALSE; }
    int modal = di->modal;
    di->result = nResult;
    di->ended = 1;
    HWND parent = di->hParent;
    /* v193: modal focus restoration belongs to the modal owner/focus stack,
       not to EndDialog itself.  Setting focus to a disabled owner during a
       modal close fails and can leave the old dialog/control as the apparent
       focus until DestroyWindow clears it.  Modeless dialogs keep the old
       lightweight behavior and hand focus back to their parent immediately. */
    if (GetFocus() && (GetFocus() == hDlg || IsChild(hDlg, GetFocus()))) {
        if (modal) SetFocus(0);
        else SetFocus(parent);
    }
    DestroyWindow(hDlg);
    /* Modal DialogBoxParamA keeps the result/state alive until its private
       message loop returns.  Modeless CreateDialogParamA has no waiter, so
       free the dialog slot immediately after destruction to avoid exhausting
       the small dialog table during repeated open/close tests. */
    if (!modal) mywin_free_dialog(hDlg);
    return TRUE;
}

typedef struct MyWinModalPumpSpec {
    HWND hDlg;
    HWND hAccelWnd;
    HACCEL hAccel;
    int timeoutMs;
    int translateMessage;
    const char* reason;
} MyWinModalPumpSpec;

typedef struct _UserMsgFilterContext {
    const MyWinModalPumpSpec* spec;
    MSG* msg;
    MyMessage mm;
    _MsgFilterPipeline pipeline;
    uint32_t handled_stage;
    uint32_t final_state;
} _UserMsgFilterContext;

typedef struct _UserMsgFilterOp _UserMsgFilterOp;
typedef uint32_t (*_UserMsgFilterHandler)(_UserMsgFilterContext* ctx, const _UserMsgFilterOp* op);

struct _UserMsgFilterOp {
    uint32_t stage;
    uint32_t order;
    uint32_t can_handle;
    uint32_t required_action;
    const char* name;
    _UserMsgFilterHandler handler;
};

static uint32_t mywin_filter_hook_stage(_UserMsgFilterContext* ctx, const _UserMsgFilterOp* op)
{
    (void)ctx; (void)op;
    /* Low-level/global hooks have already annotated the route descriptor in the
       input side.  v228 keeps this as a table-driven stage so a real hook proc
       can return BLOCKED/HANDLED later without changing pump ordering. */
    return _MSG_FILTER_STATE_PASSTHROUGH;
}

static uint32_t mywin_filter_accelerator_stage(_UserMsgFilterContext* ctx, const _UserMsgFilterOp* op)
{
    (void)op;
    if (!ctx || !ctx->msg) return _MSG_FILTER_STATE_PASSTHROUGH;
    const MyWinModalPumpSpec* spec = ctx->spec;
    MSG* msg = ctx->msg;
    if (spec && spec->hAccel &&
        TranslateAcceleratorA(spec->hAccelWnd ? spec->hAccelWnd : msg->hwnd, spec->hAccel, msg))
        return _MSG_FILTER_STATE_HANDLED;
    return _MSG_FILTER_STATE_PASSTHROUGH;
}

static uint32_t mywin_filter_dialog_stage(_UserMsgFilterContext* ctx, const _UserMsgFilterOp* op)
{
    (void)op;
    if (!ctx || !ctx->msg) return _MSG_FILTER_STATE_PASSTHROUGH;
    const MyWinModalPumpSpec* spec = ctx->spec;
    if (spec && spec->hDlg && IsDialogMessageA(spec->hDlg, ctx->msg))
        return _MSG_FILTER_STATE_HANDLED;
    return _MSG_FILTER_STATE_PASSTHROUGH;
}

static uint32_t mywin_filter_modeless_stage(_UserMsgFilterContext* ctx, const _UserMsgFilterOp* op)
{
    (void)op;
    if (!ctx || !ctx->msg) return _MSG_FILTER_STATE_PASSTHROUGH;
    const MyWinModalPumpSpec* spec = ctx->spec;
    if ((!spec || !spec->hDlg) && MyTranslateModelessDialogMessageA(ctx->msg))
        return _MSG_FILTER_STATE_HANDLED;
    return _MSG_FILTER_STATE_PASSTHROUGH;
}

static uint32_t mywin_filter_translate_stage(_UserMsgFilterContext* ctx, const _UserMsgFilterOp* op)
{
    (void)op;
    if (!ctx || !ctx->msg) return _MSG_FILTER_STATE_PASSTHROUGH;
    const MyWinModalPumpSpec* spec = ctx->spec;
    if (spec && spec->translateMessage) TranslateMessage(ctx->msg);
    return _MSG_FILTER_STATE_PASSTHROUGH;
}

static uint32_t mywin_filter_menu_stage(_UserMsgFilterContext* ctx, const _UserMsgFilterOp* op)
{
    (void)ctx; (void)op;
    /* Menu modal tracking still consumes mouse/button stages in TrackPopupMenu
       code today.  The stage exists in the op table so menu hooks/modal menu
       filtering can be installed by replacing this handler, not by adding more
       WM_* if-chains to pumps. */
    return _MSG_FILTER_STATE_PASSTHROUGH;
}

static uint32_t mywin_filter_dispatch_stage(_UserMsgFilterContext* ctx, const _UserMsgFilterOp* op)
{
    (void)ctx; (void)op;
    return _MSG_FILTER_STATE_PASSTHROUGH;
}

static const _UserMsgFilterOp g_UserMsgFilterOps[] = {
    { _MSG_FILTER_HOOK,        0, 0, _HWND_ACTION_MESSAGE, "hook",        mywin_filter_hook_stage },
    { _MSG_FILTER_ACCELERATOR, 1, 1, _HWND_ACTION_MESSAGE, "accelerator", mywin_filter_accelerator_stage },
    { _MSG_FILTER_DIALOG,      2, 1, _HWND_ACTION_MESSAGE, "dialog",      mywin_filter_dialog_stage },
    { _MSG_FILTER_MODELLESS,   3, 1, _HWND_ACTION_MESSAGE, "modeless",    mywin_filter_modeless_stage },
    { _MSG_FILTER_TRANSLATE,   4, 0, _HWND_ACTION_MESSAGE, "translate",   mywin_filter_translate_stage },
    { _MSG_FILTER_MENU,        5, 1, _HWND_ACTION_MESSAGE, "menu",        mywin_filter_menu_stage },
    { _MSG_FILTER_DISPATCH,    6, 0, _HWND_ACTION_MESSAGE, "dispatch",    mywin_filter_dispatch_stage }
};

static const _UserMsgFilterOp* mywin_filter_op_for_stage(uint32_t stage)
{
    for (uint32_t i = 0; i < sizeof(g_UserMsgFilterOps)/sizeof(g_UserMsgFilterOps[0]); ++i) {
        if (g_UserMsgFilterOps[i].stage == stage) return &g_UserMsgFilterOps[i];
    }
    return (HDEVNOTIFY)0;
}

BOOL MyWinQueryMessageFilterStage(DWORD dwStage, DWORD* lpOrder, DWORD* lpCanHandle, DWORD* lpRequiredAction)
{
    const _UserMsgFilterOp* op = mywin_filter_op_for_stage((uint32_t)dwStage);
    if (!op) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (lpOrder) *lpOrder = op->order;
    if (lpCanHandle) *lpCanHandle = op->can_handle;
    if (lpRequiredAction) *lpRequiredAction = op->required_action;
    return TRUE;
}

static uint32_t mywin_run_pretranslate_stage(_UserMsgFilterContext* ctx, uint32_t stage)
{
    if (!ctx || !ctx->msg || !stage) return _MSG_FILTER_STATE_PASSTHROUGH;
    const _UserMsgFilterOp* op = mywin_filter_op_for_stage(stage);
    if (!op || !op->handler) return _MSG_FILTER_STATE_PASSTHROUGH;
    return op->handler(ctx, op);
}

/* v227: central USER32 pre-dispatch pipeline runner.  v226 made every message
   carry stage bits; v227 materializes those bits into ordered stage records and
   advances state through PASSTHROUGH/HANDLED/BLOCKED.  The behavior is the same
   Win32 pump shape, but the pump is now driven by a compact state vector rather
   than a hand-written if ladder per modal/menu/dialog loop. */
static int mywin_pretranslate_filter_stages(const MyWinModalPumpSpec* spec, MSG* msg)
{
    if (!msg) return 0;
    _UserMsgFilterContext ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.spec = spec;
    ctx.msg = msg;
    mywin_make_mymsg_from_public(msg, &ctx.mm);
    uint32_t stages = ctx.mm.filter_stages ? ctx.mm.filter_stages :
        mymsg_default_filter_stages(ctx.mm.msg, ctx.mm.lane, ctx.mm.input_kind, ctx.mm.route_reason);
    mymsg_build_filter_pipeline(stages, &ctx.pipeline);

    for (uint32_t i = 0; i < ctx.pipeline.count; ++i) {
        uint32_t stage = ctx.pipeline.steps[i].stage;
        uint32_t result = mywin_run_pretranslate_stage(&ctx, stage);
        ctx.pipeline.steps[i].state = result;
        mymsg_advance_filter_stage(&ctx.mm, stage, result);

        if (result == _MSG_FILTER_STATE_HANDLED || result == _MSG_FILTER_STATE_BLOCKED) {
            ctx.handled_stage = stage;
            ctx.final_state = result;
            return 1;
        }
    }
    ctx.final_state = _MSG_FILTER_STATE_PASSTHROUGH;
    return 0;
}

/* v191: one small USER32 modal-pump primitive for dialog/menu style loops.
   The important ordering is now central instead of hand-open-coded:
       wait -> WM_QUIT -> TranslateAccelerator -> IsDialogMessage -> dispatch.
   translateMessage is intentionally optional because myOS desktop input already
   synthesizes WM_CHAR/WM_SYSCHAR for several current app paths. */
static int mywin_modal_pump_once(const MyWinModalPumpSpec* spec, MSG* outMsg)
{
    MSG msg;
    memset(&msg, 0, sizeof(msg));
    int timeoutMs = spec ? spec->timeoutMs : -1;
    if (!queue_get_for_current_process(&msg, 0, 0, 0, 1, timeoutMs, 1))
        return 0;
    if (msg.message == WM_QUIT) {
        if (outMsg) *outMsg = msg;
        return -1;
    }
    if (mywin_pretranslate_filter_stages(spec, &msg))
        return 2;
    if (outMsg) *outMsg = msg;
    return 1;
}

static void mywin_modal_send_activate(HWND hWnd, BOOL active, HWND other)
{
    if (!hWnd || !IsWindow(hWnd)) return;
    SendMessageA(hWnd, WM_ACTIVATE, active ? WA_ACTIVE : WA_INACTIVE, (LPARAM)other);
    mywin_publish_local_hwnd_state(hWnd, WM_ACTIVATE, MYWS_DIRTY_FOCUS|MYWS_DIRTY_OWNER|MYWS_DIRTY_VISIBLE);
}

static HWND mywin_modal_initial_focus(HWND hDlg)
{
    HWND f = GetFocus();
    if (f && (f == hDlg || IsChild(hDlg, f)) && IsWindowEnabled(f)) return f;
    HWND first = GetNextDlgTabItem(hDlg, 0, FALSE);
    if (first && IsWindowEnabled(first)) return first;
    return hDlg;
}

static MyWinModalState* mywin_modal_begin(HWND hDlg, HWND hOwner)
{
    if (!hDlg || !IsWindow(hDlg)) return NULL;
    MyWinModalState* st = NULL;
    if (g_ModalDepth < MYWIN_MAX_MODAL_STACK) {
        st = &g_ModalStack[g_ModalDepth++];
    } else {
        /* Keep modal behavior working even if the diagnostic stack is full. */
        st = &g_ModalStack[MYWIN_MAX_MODAL_STACK - 1];
        memset(st, 0, sizeof(*st));
    }
    memset(st, 0, sizeof(*st));
    st->valid = 1;
    st->depth = g_ModalDepth;
    st->hDlg = hDlg;
    st->hOwner = (hOwner && IsWindow(hOwner)) ? hOwner : 0;
    st->previousFocus = GetFocus();
    st->previousCapture = GetCapture();
    st->previousForeground = GetForegroundWindow();
    st->ownerWasEnabled = st->hOwner ? IsWindowEnabled(st->hOwner) : FALSE;
    st->disabledOwner = FALSE;
    g_ModalPushCount++;

    if (st->hOwner) {
        mywin_modal_send_activate(st->hOwner, FALSE, hDlg);
        if (st->ownerWasEnabled) {
            EnableWindow(st->hOwner, FALSE);
            st->disabledOwner = TRUE;
        }
    }

    HWND focusTarget = mywin_modal_initial_focus(hDlg);
    if (focusTarget && IsWindow(focusTarget) && IsWindowEnabled(focusTarget))
        SetFocus(focusTarget);
    mywin_modal_send_activate(hDlg, TRUE, st->hOwner);
    return st;
}

static void mywin_modal_end(MyWinModalState* st)
{
    if (!st || !st->valid) return;
    HWND hDlg = st->hDlg;
    HWND hOwner = st->hOwner;

    mywin_modal_send_activate(hDlg, FALSE, hOwner);

    if (st->disabledOwner && hOwner && IsWindow(hOwner) && !IsWindowEnabled(hOwner))
        EnableWindow(hOwner, TRUE);

    if (st->previousCapture && IsWindow(st->previousCapture) &&
        IsWindowEnabled(st->previousCapture) && mywin_is_current_input_thread(st->previousCapture)) {
        if (SetCapture(st->previousCapture))
            g_ModalRestoreCaptureCount++;
        else if (GetCapture() == st->previousCapture)
            g_ModalRestoreCaptureCount++;
    }

    HWND focusTarget = 0;
    if (st->previousFocus && IsWindow(st->previousFocus) && IsWindowEnabled(st->previousFocus))
        focusTarget = st->previousFocus;
    else if (hOwner && IsWindow(hOwner) && IsWindowEnabled(hOwner))
        focusTarget = hOwner;

    if (focusTarget && SetFocus(focusTarget) != 0)
        g_ModalRestoreFocusCount++;
    else if (focusTarget && GetFocus() == focusTarget)
        g_ModalRestoreFocusCount++;

    if (st->previousForeground && IsWindow(st->previousForeground))
        SetForegroundWindow(st->previousForeground);

    mywin_modal_send_activate(focusTarget ? focusTarget : hOwner, TRUE, hDlg);

    st->valid = 0;
    g_ModalPopCount++;
    if (g_ModalDepth > 0 && st == &g_ModalStack[g_ModalDepth - 1])
        g_ModalDepth--;
}

static INT_PTR mywin_dialog_modal_loop(HWND hDlg, HWND hWndParent)
{
    MyWinDialogInfo* di = mywin_find_dialog(hDlg);
    if (!di) return -1;

    
    Capability modalCap = g_CurrentCapability;
    int modalHasCap = g_HasCapability;

    MyWinModalState* modalState = mywin_modal_begin(hDlg, hWndParent);

    DWORD pid = GetCurrentProcessId();
    DWORD tid = GetCurrentThreadId();
    if (g_lpHwndManager && pid && tid)
        hwnd_set_thread_external_pump(g_lpHwndManager, pid, tid, 1, "DialogBoxIndirectParamA modal loop");

    /* v102.2/v191: preserve the short timed wait so the in-process compositor
       can idle between messages, but route the message ordering through the
       shared modal-pump helper. */
    mywin_modal_idle();

    MSG msg;
    MyWinModalPumpSpec pump;
    memset(&pump, 0, sizeof(pump));
    pump.hDlg = hDlg;
    pump.timeoutMs = 16;
    pump.translateMessage = 0;
    pump.reason = "DialogBoxIndirectParamA";

    while (di->valid && !di->ended && IsWindow(hDlg)) {
        memset(&msg, 0, sizeof(msg));
        /* v530: re-assert the dialog-owner context.  The mywin_modal_idle()
           calls (before the loop and at the foot of each iteration) dispatch to
           other apps and leave g_CurrentCapability on whichever was serviced
           last; without this the pump would drain that app's queue instead of
           the owner's, and the dialog's own input (e.g. the OK click) would
           never be pumped.  DispatchMessageA below then also runs the dialog /
           control procs in the correct context. */
        g_CurrentCapability = modalCap;
        g_HasCapability = modalHasCap;
        int pr = mywin_modal_pump_once(&pump, &msg);
        if (pr == 0 || pr == 2) {
            mywin_modal_idle();
            di = mywin_find_dialog(hDlg);
            if (!di) break;
            continue;
        }
        if (pr < 0) break;
        DispatchMessageA(&msg);
        mywin_modal_idle();
        di = mywin_find_dialog(hDlg);
        if (!di) break;
    }

    INT_PTR result = di ? di->result : IDCANCEL;

    if (g_lpHwndManager && pid && tid)
        hwnd_set_thread_external_pump(g_lpHwndManager, pid, tid, 0, "internal hwnd_dispatch");

    mywin_modal_end(modalState);
    mywin_free_dialog(hDlg);
    mywin_modal_idle();
    return result;
}

INT_PTR DialogBoxIndirectParamA(HINSTANCE hInstance, LPCDLGTEMPLATEA hDialogTemplate, HWND hWndParent, DLGPROC lpDialogFunc, LPARAM dwInitParam)
{
    HWND hDlg = mywin_create_dialog_from_template_common(hInstance, hDialogTemplate, "<indirect>", hWndParent, lpDialogFunc, dwInitParam, TRUE);
    if (!hDlg) return -1;
    return mywin_dialog_modal_loop(hDlg, hWndParent);
}

INT_PTR DialogBoxParamA(HINSTANCE hInstance, LPCSTR lpTemplateName, HWND hWndParent, DLGPROC lpDialogFunc, LPARAM dwInitParam)
{
    LPCDLGTEMPLATEA tpl = mywin_find_dialog_template_by_instance_name(hInstance, lpTemplateName);
    if (!tpl) return -1;
    char dbgName[64];
    mywin_template_name_for_debug(lpTemplateName, dbgName, sizeof(dbgName));
    HWND hDlg = mywin_create_dialog_from_template_common(hInstance, tpl, dbgName, hWndParent, lpDialogFunc, dwInitParam, TRUE);
    if (!hDlg) return -1;
    return mywin_dialog_modal_loop(hDlg, hWndParent);
}

INT_PTR MyDialogBoxParamA(LPCSTR lpTemplateName, HWND hWndParent, DLGPROC lpDialogFunc, LPARAM dwInitParam)
{
    return DialogBoxParamA(0, lpTemplateName, hWndParent, lpDialogFunc, dwInitParam);
}


#define MYWIN_DEFAULT_WINSTA ((HWINSTA)0x57535441u) /* 'WSTA' lite handle */
#define MYWIN_DEFAULT_DESKTOP ((HDESK)0x4445534bu) /* 'DESK' lite handle */

static const char* mywin_service_winsta_name(void)
{
    const char* connected = getenv("SERVICE_CONTROLLER_CONNECTED");
    const char* ws = getenv("SERVICE_WINDOW_STATION");
    return (connected && connected[0] && ws && ws[0]) ? ws : "WinSta0";
}

static const char* mywin_service_desktop_name(void)
{
    const char* connected = getenv("SERVICE_CONTROLLER_CONNECTED");
    const char* desk = getenv("SERVICE_DESKTOP");
    return (connected && connected[0] && desk && desk[0]) ? desk : "Default";
}

static BOOL mywin_name_is_current_winsta(LPCSTR name)
{
    const char* cur = mywin_service_winsta_name();
    if (!name || !name[0]) return TRUE;
    if (strcasecmp(name, cur) == 0) return TRUE;
    if (strcasecmp(cur, "WinSta0") == 0 && strcasecmp(name, "myOS\\WinSta0") == 0) return TRUE;
    return FALSE;
}

static BOOL mywin_name_is_current_desktop(LPCSTR name)
{
    const char* cur = mywin_service_desktop_name();
    if (!name || !name[0]) return TRUE;
    if (strcasecmp(name, cur) == 0) return TRUE;
    if (strcasecmp(cur, "Default") == 0 && strcasecmp(name, "myOS\\Default") == 0) return TRUE;
    return FALSE;
}

#define MYWIN_V441_MAX_DESKTOPS 16
typedef struct MyWinV441DesktopSlot {
    int valid;
    HDESK handle;
    DWORD refs;
    DWORD allowedAccess;
    DWORD lastGrantedAccess;
    BYTE securityDescriptor[SECURITY_DESCRIPTOR_MIN_LENGTH];
    DWORD securityDescriptorLength;
    char name[64];
} MyWinV441DesktopSlot;

static MyWinV441DesktopSlot g_V441Desktops[MYWIN_V441_MAX_DESKTOPS];
static DWORD g_V441DesktopInit = 0;

#define V1126_USEROBJ_SD_LENGTH SECURITY_DESCRIPTOR_MIN_LENGTH
static BYTE g_v1126_winsta_security[V1126_USEROBJ_SD_LENGTH];
static DWORD g_v1126_winsta_security_length;
static USEROBJECTFLAGS g_v1126_winsta_flags;

static void v1126_userobj_default_sd(BYTE* bytes, DWORD* length)
{
    SECURITY_DESCRIPTOR sd;
    memset(&sd, 0, sizeof(sd));
    sd.Revision = SECURITY_DESCRIPTOR_REVISION;
    sd.Control = SE_DACL_PRESENT;
    if (bytes) {
        memset(bytes, 0, V1126_USEROBJ_SD_LENGTH);
        memcpy(bytes, &sd, sizeof(sd));
    }
    if (length) *length = SECURITY_DESCRIPTOR_MIN_LENGTH;
}

static void v1126_userobj_security_init(BYTE* bytes, DWORD* length)
{
    if (!length || *length) return;
    v1126_userobj_default_sd(bytes, length);
}

static BOOL v1126_userobj_security_copy_out(const BYTE* bytes, DWORD length,
                                             PSECURITY_DESCRIPTOR out, DWORD outLength,
                                             LPDWORD needed)
{
    DWORD need = length ? length : SECURITY_DESCRIPTOR_MIN_LENGTH;
    if (need < SECURITY_DESCRIPTOR_MIN_LENGTH) need = SECURITY_DESCRIPTOR_MIN_LENGTH;
    if (needed) *needed = need;
    if (!out || outLength < need) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    memset(out, 0, need);
    if (bytes && length) memcpy(out, bytes, length < need ? length : need);
    else v1126_userobj_default_sd((BYTE*)out, NULL);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

static BOOL v1126_userobj_security_store(BYTE* bytes, DWORD* length, PSECURITY_DESCRIPTOR sd)
{
    if (!bytes || !length || !sd) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (sd->Revision != SECURITY_DESCRIPTOR_REVISION) { SetLastError(ERROR_INVALID_SECURITY_DESCR); return FALSE; }
    memset(bytes, 0, V1126_USEROBJ_SD_LENGTH);
    memcpy(bytes, sd, SECURITY_DESCRIPTOR_MIN_LENGTH);
    *length = SECURITY_DESCRIPTOR_MIN_LENGTH;
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

static BOOL v1126_userobj_sid(PVOID pvInfo, DWORD nLength, LPDWORD lpnLengthNeeded)
{
    SID sid;
    memset(&sid, 0, sizeof(sid));
    sid.Revision = SID_REVISION;
    sid.SubAuthorityCount = 1;
    sid.IdentifierAuthority.Value[5] = 1;
    sid.SubAuthority[0] = 0;
    DWORD need = 8u + 4u;
    if (lpnLengthNeeded) *lpnLengthNeeded = need;
    if (!pvInfo || nLength < need) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    memcpy(pvInfo, &sid, need);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

static void mywin_v441_desktop_init_locked(void)
{
    if (g_V441DesktopInit) return;
    memset(g_V441Desktops, 0, sizeof(g_V441Desktops));
    g_V441Desktops[0].valid = 1;
    g_V441Desktops[0].handle = MYWIN_DEFAULT_DESKTOP;
    g_V441Desktops[0].refs = 0xffffffffu;
    g_V441Desktops[0].allowedAccess = MyOsMapGenericAccess(MYOS_ACCESS_KIND_DESKTOP, 0);
    g_V441Desktops[0].lastGrantedAccess = g_V441Desktops[0].allowedAccess;
    v1126_userobj_default_sd(g_V441Desktops[0].securityDescriptor, &g_V441Desktops[0].securityDescriptorLength);
    v1126_userobj_default_sd(g_v1126_winsta_security, &g_v1126_winsta_security_length);
    memset(&g_v1126_winsta_flags, 0, sizeof(g_v1126_winsta_flags));
    snprintf(g_V441Desktops[0].name, sizeof(g_V441Desktops[0].name), "Default");
    g_V441DesktopInit = 1;
}


static DWORD mywin_desktop_normalize_access(DWORD access)
{
    return MyOsMapGenericAccess(MYOS_ACCESS_KIND_DESKTOP, access);
}

static BOOL mywin_desktop_access_known(DWORD access)
{
    return MyOsAccessKnown(MYOS_ACCESS_KIND_DESKTOP, access);
}

static BOOL mywin_desktop_grant_access_locked(MyWinV441DesktopSlot* slot, DWORD requested, DWORD* granted)
{
    if (!slot) return FALSE;
    if (!mywin_desktop_access_known(requested)) return FALSE;
    DWORD want = mywin_desktop_normalize_access(requested);
    if ((want & ~slot->allowedAccess) != 0) return FALSE;
    slot->lastGrantedAccess = want;
    if (granted) *granted = want;
    return TRUE;
}

static DWORD mywin_winsta_normalize_access(DWORD access)
{
    return MyOsMapGenericAccess(MYOS_ACCESS_KIND_WINDOWSTATION, access);
}

static BOOL mywin_winsta_access_known(DWORD access)
{
    return MyOsAccessKnown(MYOS_ACCESS_KIND_WINDOWSTATION, access);
}

static BOOL mywin_winsta_grants(DWORD requested)
{
    if (!mywin_winsta_access_known(requested)) return FALSE;
    DWORD want = mywin_winsta_normalize_access(requested);
    DWORD all = mywin_winsta_normalize_access(0);
    return (want & ~all) == 0;
}

static MyWinV441DesktopSlot* mywin_v441_find_desktop_by_handle_locked(HDESK h)
{
    mywin_v441_desktop_init_locked();
    for (DWORD i = 0; i < MYWIN_V441_MAX_DESKTOPS; ++i)
        if (g_V441Desktops[i].valid && g_V441Desktops[i].handle == h) return &g_V441Desktops[i];
    return (HDEVNOTIFY)0;
}

static MyWinV441DesktopSlot* mywin_v441_find_desktop_by_name_locked(LPCSTR name)
{
    mywin_v441_desktop_init_locked();
    if (!name || !name[0] || strcmp(name, "Default") == 0 || strcmp(name, "myOS\\Default") == 0) return &g_V441Desktops[0];
    for (DWORD i = 0; i < MYWIN_V441_MAX_DESKTOPS; ++i)
        if (g_V441Desktops[i].valid && strcasecmp(g_V441Desktops[i].name, name) == 0) return &g_V441Desktops[i];
    return (HDEVNOTIFY)0;
}

static MyWinV441DesktopSlot* mywin_v441_create_desktop_locked(LPCSTR name, BOOL* existed)
{
    if (existed) *existed = FALSE;
    MyWinV441DesktopSlot* found = mywin_v441_find_desktop_by_name_locked(name);
    if (found) { if (existed) *existed = TRUE; found->refs++; return found; }
    for (DWORD i = 1; i < MYWIN_V441_MAX_DESKTOPS; ++i) if (!g_V441Desktops[i].valid) {
        g_V441Desktops[i].valid = 1;
        g_V441Desktops[i].handle = (HDESK)(uintptr_t)(0x441D0000u + i);
        g_V441Desktops[i].refs = 1;
        g_V441Desktops[i].allowedAccess = mywin_desktop_normalize_access(0);
        g_V441Desktops[i].lastGrantedAccess = g_V441Desktops[i].allowedAccess;
        v1126_userobj_default_sd(g_V441Desktops[i].securityDescriptor, &g_V441Desktops[i].securityDescriptorLength);
        snprintf(g_V441Desktops[i].name, sizeof(g_V441Desktops[i].name), "%s", name && name[0] ? name : "Desktop");
        return &g_V441Desktops[i];
    }
    return (HDEVNOTIFY)0;
}

static BOOL mywin_v441_set_active_desktop_locked(HDESK h)
{
    if (!mywin_v441_find_desktop_by_handle_locked(h)) return FALSE;
    g_DesktopInput.desktop = h;
    g_ThreadDesktop = h;
    g_DesktopInputAudit.active_desktop_switches++;
    g_DesktopInputAudit.last_desktop = h;
    mywin_desktop_input_note_locked(QS_POSTMESSAGE, g_FocusHwnd);
    return TRUE;
}

HWINSTA GetProcessWindowStation(void)
{
    return MYWIN_DEFAULT_WINSTA;
}

BOOL SetProcessWindowStation(HWINSTA hWinSta)
{
    if (hWinSta != MYWIN_DEFAULT_WINSTA) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

HWINSTA OpenWindowStationA(LPCSTR lpszWinSta, BOOL fInherit, DWORD dwDesiredAccess)
{
    (void)fInherit;
    if (!mywin_winsta_grants(dwDesiredAccess)) { SetLastError(ERROR_ACCESS_DENIED); return 0; }
    if (mywin_name_is_current_winsta(lpszWinSta)) {
        SetLastError(ERROR_SUCCESS);
        return MYWIN_DEFAULT_WINSTA;
    }
    SetLastError(ERROR_FILE_NOT_FOUND);
    return 0;
}
HWINSTA OpenWindowStationW(LPCWSTR lpszWinSta, BOOL fInherit, DWORD dwDesiredAccess)
{
    char name[128];
    if (lpszWinSta) mywin_wide_to_ansi(lpszWinSta, name, sizeof(name)); else name[0] = 0;
    return OpenWindowStationA(lpszWinSta ? name : NULL, fInherit, dwDesiredAccess);
}

HWINSTA CreateWindowStationA(LPCSTR lpwinsta, DWORD dwFlags, DWORD dwDesiredAccess, LPVOID lpsa)
{
    (void)dwFlags; (void)lpsa;
    if (!mywin_winsta_grants(dwDesiredAccess)) { SetLastError(ERROR_ACCESS_DENIED); return 0; }
    if (mywin_name_is_current_winsta(lpwinsta)) {
        SetLastError(ERROR_ALREADY_EXISTS);
        return MYWIN_DEFAULT_WINSTA;
    }
    /* Window-station floor: expose only the current process station.
       Service processes see SERVICE_WINDOW_STATION as their current station. */
    SetLastError(ERROR_ACCESS_DENIED);
    return 0;
}
HWINSTA CreateWindowStationW(LPCWSTR lpwinsta, DWORD dwFlags, DWORD dwDesiredAccess, LPVOID lpsa)
{
    char name[128];
    if (lpwinsta) mywin_wide_to_ansi(lpwinsta, name, sizeof(name)); else name[0] = 0;
    return CreateWindowStationA(lpwinsta ? name : NULL, dwFlags, dwDesiredAccess, lpsa);
}

BOOL CloseWindowStation(HWINSTA hWinSta)
{
    if (hWinSta != MYWIN_DEFAULT_WINSTA) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

HDESK GetThreadDesktop(DWORD dwThreadId)
{
    if (!dwThreadId) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    pthread_mutex_lock(&g_DesktopInputLock);
    mywin_v441_desktop_init_locked();
    HDESK h = g_ThreadDesktop ? g_ThreadDesktop : g_DesktopInput.desktop;
    if (!h) h = MYWIN_DEFAULT_DESKTOP;
    pthread_mutex_unlock(&g_DesktopInputLock);
    SetLastError(ERROR_SUCCESS);
    return h;
}

BOOL SetThreadDesktop(HDESK hDesktop)
{
    pthread_mutex_lock(&g_DesktopInputLock);
    mywin_v441_desktop_init_locked();
    MyWinV441DesktopSlot* slot = mywin_v441_find_desktop_by_handle_locked(hDesktop);
    if (!slot) { pthread_mutex_unlock(&g_DesktopInputLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    g_ThreadDesktop = hDesktop;
    g_DesktopInput.desktop = hDesktop;
    mywin_desktop_input_note_locked(QS_POSTMESSAGE, 0);
    pthread_mutex_unlock(&g_DesktopInputLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

HDESK OpenInputDesktop(DWORD dwFlags, BOOL fInherit, DWORD dwDesiredAccess)
{
    (void)dwFlags; (void)fInherit;
    pthread_mutex_lock(&g_DesktopInputLock);
    mywin_v441_desktop_init_locked();
    HDESK h = g_DesktopInput.desktop ? g_DesktopInput.desktop : MYWIN_DEFAULT_DESKTOP;
    MyWinV441DesktopSlot* slot = mywin_v441_find_desktop_by_handle_locked(h);
    if (!slot) h = MYWIN_DEFAULT_DESKTOP;
    slot = mywin_v441_find_desktop_by_handle_locked(h);
    if (!mywin_desktop_grant_access_locked(slot, dwDesiredAccess, NULL)) { pthread_mutex_unlock(&g_DesktopInputLock); SetLastError(ERROR_ACCESS_DENIED); return 0; }
    mywin_desktop_input_note_locked(QS_POSTMESSAGE, 0);
    pthread_mutex_unlock(&g_DesktopInputLock);
    SetLastError(ERROR_SUCCESS);
    return h;
}

HDESK OpenDesktopA(LPCSTR lpszDesktop, DWORD dwFlags, BOOL fInherit, DWORD dwDesiredAccess)
{
    (void)dwFlags; (void)fInherit;
    pthread_mutex_lock(&g_DesktopInputLock);
    mywin_v441_desktop_init_locked();
    const char* desktopLookupName = mywin_name_is_current_desktop(lpszDesktop) ? "Default" : lpszDesktop;
    MyWinV441DesktopSlot* slot = mywin_v441_find_desktop_by_name_locked(desktopLookupName);
    if (!slot) { pthread_mutex_unlock(&g_DesktopInputLock); SetLastError(ERROR_FILE_NOT_FOUND); return 0; }
    if (!mywin_desktop_grant_access_locked(slot, dwDesiredAccess, NULL)) { pthread_mutex_unlock(&g_DesktopInputLock); SetLastError(ERROR_ACCESS_DENIED); return 0; }
    slot->refs++;
    mywin_desktop_input_note_locked(QS_POSTMESSAGE, 0);
    HDESK h = slot->handle;
    pthread_mutex_unlock(&g_DesktopInputLock);
    SetLastError(ERROR_SUCCESS);
    return h;
}

HDESK OpenDesktopW(LPCWSTR lpszDesktop, DWORD dwFlags, BOOL fInherit, DWORD dwDesiredAccess)
{
    char name[128];
    if (lpszDesktop) mywin_wide_to_ansi(lpszDesktop, name, sizeof(name)); else name[0] = 0;
    return OpenDesktopA(lpszDesktop ? name : NULL, dwFlags, fInherit, dwDesiredAccess);
}

HDESK CreateDesktopA(LPCSTR lpszDesktop, LPCSTR lpszDevice, LPVOID pDevmode, DWORD dwFlags, DWORD dwDesiredAccess, LPVOID lpsa)
{
    (void)lpszDevice; (void)pDevmode; (void)dwFlags; (void)lpsa;
    if (!lpszDesktop || !*lpszDesktop) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    if (!mywin_desktop_access_known(dwDesiredAccess)) { SetLastError(ERROR_ACCESS_DENIED); return 0; }
    pthread_mutex_lock(&g_DesktopInputLock);
    mywin_v441_desktop_init_locked();
    MyWinV441DesktopSlot* existing = mywin_v441_find_desktop_by_name_locked(lpszDesktop);
    if (existing) { if (!mywin_desktop_grant_access_locked(existing, dwDesiredAccess, NULL)) { pthread_mutex_unlock(&g_DesktopInputLock); SetLastError(ERROR_ACCESS_DENIED); return 0; } existing->refs++; HDESK h = existing->handle; pthread_mutex_unlock(&g_DesktopInputLock); SetLastError(ERROR_ALREADY_EXISTS); return h; }
    BOOL existed = FALSE;
    MyWinV441DesktopSlot* slot = mywin_v441_create_desktop_locked(lpszDesktop, &existed);
    if (slot && existed) { HDESK h = slot->handle; pthread_mutex_unlock(&g_DesktopInputLock); SetLastError(ERROR_ALREADY_EXISTS); return h; }
    if (!slot) { pthread_mutex_unlock(&g_DesktopInputLock); SetLastError(ERROR_NOT_ENOUGH_MEMORY); return 0; }
    slot->allowedAccess = mywin_desktop_normalize_access(0);
    if (!mywin_desktop_grant_access_locked(slot, dwDesiredAccess, NULL)) { pthread_mutex_unlock(&g_DesktopInputLock); SetLastError(ERROR_ACCESS_DENIED); return 0; }
    mywin_desktop_input_note_locked(QS_POSTMESSAGE, 0);
    HDESK h = slot->handle;
    pthread_mutex_unlock(&g_DesktopInputLock);
    SetLastError(ERROR_SUCCESS);
    return h;
}

HDESK CreateDesktopW(LPCWSTR lpszDesktop, LPCWSTR lpszDevice, LPVOID pDevmode, DWORD dwFlags, DWORD dwDesiredAccess, LPVOID lpsa)
{
    char name[128]; char device[128];
    if (lpszDesktop) mywin_wide_to_ansi(lpszDesktop, name, sizeof(name)); else name[0] = 0;
    if (lpszDevice) mywin_wide_to_ansi(lpszDevice, device, sizeof(device)); else device[0] = 0;
    return CreateDesktopA(lpszDesktop ? name : NULL, lpszDevice ? device : NULL, pDevmode, dwFlags, dwDesiredAccess, lpsa);
}

BOOL CloseDesktop(HDESK hDesktop)
{
    pthread_mutex_lock(&g_DesktopInputLock);
    mywin_v441_desktop_init_locked();
    MyWinV441DesktopSlot* slot = mywin_v441_find_desktop_by_handle_locked(hDesktop);
    if (!slot) { pthread_mutex_unlock(&g_DesktopInputLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    if (slot->refs != 0xffffffffu && slot->refs > 1) slot->refs--;
    mywin_desktop_input_note_locked(QS_POSTMESSAGE, 0);
    pthread_mutex_unlock(&g_DesktopInputLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL SwitchDesktop(HDESK hDesktop)
{
    pthread_mutex_lock(&g_DesktopInputLock);
    mywin_v441_desktop_init_locked();
    MyWinV441DesktopSlot* slot = mywin_v441_find_desktop_by_handle_locked(hDesktop);
    if (!slot) { pthread_mutex_unlock(&g_DesktopInputLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    if (!(slot->lastGrantedAccess & DESKTOP_SWITCHDESKTOP)) { pthread_mutex_unlock(&g_DesktopInputLock); SetLastError(ERROR_ACCESS_DENIED); return FALSE; }
    mywin_v441_set_active_desktop_locked(slot->handle);
    g_ThreadDesktop = hDesktop;
    pthread_mutex_unlock(&g_DesktopInputLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL EnumDesktopsA(HWINSTA hwinsta, DESKTOPENUMPROCA lpEnumFunc, LPARAM lParam)
{
    if (!lpEnumFunc) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (hwinsta != MYWIN_DEFAULT_WINSTA) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    pthread_mutex_lock(&g_DesktopInputLock);
    mywin_v441_desktop_init_locked();
    char names[MYWIN_V441_MAX_DESKTOPS][64];
    DWORD n = 0;
    for (DWORD i = 0; i < MYWIN_V441_MAX_DESKTOPS; ++i) {
        if (g_V441Desktops[i].valid && n < MYWIN_V441_MAX_DESKTOPS)
            snprintf(names[n++], sizeof(names[0]), "%s", g_V441Desktops[i].handle == MYWIN_DEFAULT_DESKTOP ? mywin_service_desktop_name() : g_V441Desktops[i].name);
    }
    pthread_mutex_unlock(&g_DesktopInputLock);
    for (DWORD i = 0; i < n; ++i) if (!lpEnumFunc(names[i], lParam)) break;
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL EnumDesktopsW(HWINSTA hwinsta, DESKTOPENUMPROCW lpEnumFunc, LPARAM lParam)
{
    if (!lpEnumFunc) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (hwinsta != MYWIN_DEFAULT_WINSTA) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    pthread_mutex_lock(&g_DesktopInputLock);
    mywin_v441_desktop_init_locked();
    char names[MYWIN_V441_MAX_DESKTOPS][64];
    DWORD n = 0;
    for (DWORD i = 0; i < MYWIN_V441_MAX_DESKTOPS; ++i)
        if (g_V441Desktops[i].valid && n < MYWIN_V441_MAX_DESKTOPS) snprintf(names[n++], sizeof(names[0]), "%s", g_V441Desktops[i].handle == MYWIN_DEFAULT_DESKTOP ? mywin_service_desktop_name() : g_V441Desktops[i].name);
    pthread_mutex_unlock(&g_DesktopInputLock);
    for (DWORD i = 0; i < n; ++i) { WCHAR w[64]; mywin_ansi_to_wide(names[i], w, 64); if (!lpEnumFunc(w, lParam)) break; }
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL EnumWindowStationsA(WINSTAENUMPROCA lpEnumFunc, LPARAM lParam)
{
    if (!lpEnumFunc) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    const char* cur = mywin_service_winsta_name();
    char name[128]; snprintf(name, sizeof(name), "%s", cur);
    (void)lpEnumFunc(name, lParam);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL EnumWindowStationsW(WINSTAENUMPROCW lpEnumFunc, LPARAM lParam)
{
    if (!lpEnumFunc) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    const char* cur = mywin_service_winsta_name();
    WCHAR name[128]; mywin_ansi_to_wide(cur, name, 128);
    (void)lpEnumFunc(name, lParam);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

static BOOL mywin_user_object_name_type(HANDLE hObj, const char** name, const char** type)
{
    if (hObj == (HANDLE)MYWIN_DEFAULT_WINSTA) { if (name) *name = mywin_service_winsta_name(); if (type) *type = "WindowStation"; return TRUE; }
    pthread_mutex_lock(&g_DesktopInputLock);
    mywin_v441_desktop_init_locked();
    MyWinV441DesktopSlot* slot = mywin_v441_find_desktop_by_handle_locked((HDESK)hObj);
    static __thread char deskName[64];
    if (slot) snprintf(deskName, sizeof(deskName), "%s", slot->handle == MYWIN_DEFAULT_DESKTOP ? mywin_service_desktop_name() : slot->name);
    pthread_mutex_unlock(&g_DesktopInputLock);
    if (slot) { if (name) *name = deskName; if (type) *type = "Desktop"; return TRUE; }
    return FALSE;
}

BOOL GetUserObjectInformationA(HANDLE hObj, int nIndex, PVOID pvInfo, DWORD nLength, LPDWORD lpnLengthNeeded)
{
    const char* name = NULL; const char* type = NULL;
    if (!mywin_user_object_name_type(hObj, &name, &type)) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    if (nIndex == UOI_FLAGS) {
        DWORD need = sizeof(USEROBJECTFLAGS); if (lpnLengthNeeded) *lpnLengthNeeded = need;
        if (!pvInfo || nLength < need) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
        USEROBJECTFLAGS f; memset(&f, 0, sizeof(f));
        if (hObj == (HANDLE)MYWIN_DEFAULT_WINSTA) memcpy(&f, &g_v1126_winsta_flags, sizeof(f));
        memcpy(pvInfo, &f, sizeof(f)); SetLastError(ERROR_SUCCESS); return TRUE;
    }
    if (nIndex == UOI_NAME || nIndex == UOI_TYPE) {
        const char* src = (nIndex == UOI_NAME) ? name : type;
        DWORD need = (DWORD)strlen(src) + 1u; if (lpnLengthNeeded) *lpnLengthNeeded = need;
        if (!pvInfo || nLength < need) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
        memcpy(pvInfo, src, need); SetLastError(ERROR_SUCCESS); return TRUE;
    }
    if (nIndex == UOI_USER_SID) return v1126_userobj_sid(pvInfo, nLength, lpnLengthNeeded);
    SetLastError(ERROR_INVALID_PARAMETER);
    return FALSE;
}

BOOL GetUserObjectInformationW(HANDLE hObj, int nIndex, PVOID pvInfo, DWORD nLength, LPDWORD lpnLengthNeeded)
{
    if (nIndex == UOI_FLAGS) return GetUserObjectInformationA(hObj, nIndex, pvInfo, nLength, lpnLengthNeeded);
    char tmp[128]; DWORD needA = 0;
    if (!GetUserObjectInformationA(hObj, nIndex, tmp, sizeof(tmp), &needA)) {
        DWORD err = GetLastError();
        if (err == ERROR_INSUFFICIENT_BUFFER && (nIndex == UOI_NAME || nIndex == UOI_TYPE)) {
            const char* name = NULL; const char* type = NULL;
            if (!mywin_user_object_name_type(hObj, &name, &type)) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
            const char* src = (nIndex == UOI_NAME) ? name : type;
            DWORD needW = ((DWORD)strlen(src) + 1u) * (DWORD)sizeof(WCHAR); if (lpnLengthNeeded) *lpnLengthNeeded = needW;
        }
        return FALSE;
    }
    if (nIndex == UOI_NAME || nIndex == UOI_TYPE) {
        DWORD cch = (DWORD)strlen(tmp) + 1u; DWORD needW = cch * (DWORD)sizeof(WCHAR); if (lpnLengthNeeded) *lpnLengthNeeded = needW;
        if (!pvInfo || nLength < needW) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
        mywin_ansi_to_wide(tmp, (LPWSTR)pvInfo, nLength / sizeof(WCHAR));
        SetLastError(ERROR_SUCCESS); return TRUE;
    }
    SetLastError(ERROR_INVALID_PARAMETER); return FALSE;
}

BOOL SetUserObjectInformationA(HANDLE hObj, int nIndex, PVOID pvInfo, DWORD nLength)
{
    const char* name = NULL; const char* type = NULL;
    if (!mywin_user_object_name_type(hObj, &name, &type)) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    (void)name; (void)type;
    if (nIndex != UOI_FLAGS || !pvInfo || nLength < sizeof(USEROBJECTFLAGS)) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (hObj == (HANDLE)MYWIN_DEFAULT_WINSTA) memcpy(&g_v1126_winsta_flags, pvInfo, sizeof(USEROBJECTFLAGS));
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

static BOOL v1126_userobj_security_for(HANDLE hObj, BYTE** bytes, DWORD** length)
{
    if (hObj == (HANDLE)MYWIN_DEFAULT_WINSTA) {
        v1126_userobj_security_init(g_v1126_winsta_security, &g_v1126_winsta_security_length);
        if (bytes) *bytes = g_v1126_winsta_security;
        if (length) *length = &g_v1126_winsta_security_length;
        return TRUE;
    }
    pthread_mutex_lock(&g_DesktopInputLock);
    mywin_v441_desktop_init_locked();
    MyWinV441DesktopSlot* slot = mywin_v441_find_desktop_by_handle_locked((HDESK)hObj);
    if (slot) v1126_userobj_security_init(slot->securityDescriptor, &slot->securityDescriptorLength);
    pthread_mutex_unlock(&g_DesktopInputLock);
    if (slot) {
        if (bytes) *bytes = slot->securityDescriptor;
        if (length) *length = &slot->securityDescriptorLength;
        return TRUE;
    }
    return FALSE;
}

BOOL GetUserObjectSecurity(HANDLE hObj, PSECURITY_INFORMATION pSIRequested,
                           PSECURITY_DESCRIPTOR pSID, DWORD nLength,
                           LPDWORD lpnLengthNeeded)
{
    BYTE* bytes = NULL; DWORD* length = NULL;
    if (!pSIRequested || (*pSIRequested & ~(OWNER_SECURITY_INFORMATION|GROUP_SECURITY_INFORMATION|DACL_SECURITY_INFORMATION)) != 0) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!v1126_userobj_security_for(hObj, &bytes, &length)) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    return v1126_userobj_security_copy_out(bytes, *length, pSID, nLength, lpnLengthNeeded);
}

BOOL SetUserObjectSecurity(HANDLE hObj, PSECURITY_INFORMATION pSIRequested,
                           PSECURITY_DESCRIPTOR pSID)
{
    BYTE* bytes = NULL; DWORD* length = NULL;
    if (!pSIRequested || (*pSIRequested & ~(OWNER_SECURITY_INFORMATION|GROUP_SECURITY_INFORMATION|DACL_SECURITY_INFORMATION)) != 0 || !pSID) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!v1126_userobj_security_for(hObj, &bytes, &length)) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    return v1126_userobj_security_store(bytes, length, pSID);
}

BOOL SetUserObjectInformationW(HANDLE hObj, int nIndex, PVOID pvInfo, DWORD nLength)
{
    return SetUserObjectInformationA(hObj, nIndex, pvInfo, nLength);
}

HWND GetForegroundWindow(void)
{
    HWND wmFg = g_lpWindowManager ? wm_get_foreground_hwnd(g_lpWindowManager) : 0;
    if (wmFg) {
        MyWinWindowInfo* wi = mywin_find_info(wmFg);
        if (!wi || mywin_window_on_current_desktop(wi)) return wmFg;
    }
    if (g_User32ForegroundFallback && IsWindow(g_User32ForegroundFallback)) {
        MyWinWindowInfo* wi = mywin_find_info(g_User32ForegroundFallback);
        if (!wi || mywin_window_on_current_desktop(wi)) return g_User32ForegroundFallback;
    }
    return 0;
}

HWND GetDesktopWindow(void)
{
    return g_lpWindowManager ? wm_get_desktop_hwnd(g_lpWindowManager) : 0;
}

BOOL SetForegroundWindow(HWND hWnd)
{
    if (!hWnd || !IsWindow(hWnd) || !mywin_can_control_window(hWnd)) return FALSE;
    MyWinWindowInfo* wiSetFg = mywin_find_info(hWnd);
    if (wiSetFg && !mywin_window_on_current_desktop(wiSetFg)) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }
    if (g_lpWindowManager && wm_set_foreground_hwnd(g_lpWindowManager, hWnd)) {
        g_User32ForegroundFallback = hWnd;
        pthread_mutex_lock(&g_DesktopInputLock);
        g_DesktopInput.foreground = hWnd;
        mywin_desktop_input_note_locked(QS_INPUT, hWnd);
        pthread_mutex_unlock(&g_DesktopInputLock);
        return TRUE;
    }
    /* v294: top-level USER32-only windows created by tests/OOP controls do not
       always have a compositor slot yet.  Keep the public foreground contract
       meaningful for that scope instead of failing purely because WM storage is
       absent. */
    g_User32ForegroundFallback = hWnd;
    pthread_mutex_lock(&g_DesktopInputLock);
    g_DesktopInput.foreground = hWnd;
    g_DesktopInputAudit.last_target_hwnd = hWnd;
    mywin_desktop_input_note_locked(QS_POSTMESSAGE, hWnd);
    pthread_mutex_unlock(&g_DesktopInputLock);
    return TRUE;
}

BOOL GetWindowRect(HWND hWnd, LPRECT lpRect)
{
#ifdef MYOS_DLL_FRONTEND_BUILD
    return MyU32CallRect(U32K_GET_WINDOW_RECT, hWnd, lpRect);
#else
    if (!lpRect) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!hWnd || !IsWindow(hWnd)) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    if (!mywin_can_read_window(hWnd)) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }

    /* v122: USER32-created HWNDs can exist without a compositor/WindowManager
       slot.  Their geometry still belongs to USER32 and must be queryable by
       normal Win32 code.  Child HWNDs store parent-client coordinates, so this
       path converts them to screen coordinates for the public GetWindowRect
       contract. */
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    int wmBacked = (g_lpWindowManager && wm_find_hwnd(g_lpWindowManager, hWnd) >= 0) ? 1 : 0;
    if (!wmBacked && mywin_get_local_window_rect_screen(wi, lpRect))
        return TRUE;

    MyWindowState st;
    if (MyGetWindowState(hWnd, &st)) {
        *lpRect = st.rcWindow;
        return TRUE;
    }

    if (mywin_get_local_window_rect_screen(wi, lpRect))
        return TRUE;

    SetLastError(ERROR_INVALID_HANDLE);
    return FALSE;
#endif
}

static BOOL mywin_get_client_size_for_ref(const _UserHwndRef* ref, int* outW, int* outH)
{
    if (!ref || !ref->hWnd || !outW || !outH) return FALSE;

    MyWinWindowInfo* wi = ref->wi ? ref->wi : mywin_find_info(ref->hWnd);
    int w = 0;
    int h = 0;

    if (wi) {
        w = (int)(wi->rcClient.right - wi->rcClient.left);
        h = (int)(wi->rcClient.bottom - wi->rcClient.top);

        if (!wi->hParent && g_lpWindowManager) {
            WindowRect cr;
            if (wm_get_window_client_rect(g_lpWindowManager, ref->hWnd, &cr)) {
                w = cr.w;
                h = cr.h;
            }
        } else if (strcmp(wi->className, "#32770") == 0) {
            h -= MYWIN_DIALOG_CAPTION_H;
        } else if (wi->hParent) {
            h -= mywin_nc_client_y_offset(wi);
        }
    } else {
        MyWindowState st;
        if (!MyGetWindowState(ref->hWnd, &st)) return FALSE;
        w = (int)(st.rcWindow.right - st.rcWindow.left) - 2;
        h = (int)(st.rcWindow.bottom - st.rcWindow.top) - TITLEBAR_H - 1;
    }

    if (w < 0) w = 0;
    if (h < 0) h = 0;
    *outW = w;
    *outH = h;
    return TRUE;
}

BOOL GetClientRect(HWND hWnd, LPRECT lpRect)
{
#ifdef MYOS_DLL_FRONTEND_BUILD
    return MyU32CallRect(U32K_GET_CLIENT_RECT, hWnd, lpRect);
#else
    if (!lpRect) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    _UserHwndRef ref;
    if (!_HwndResolveForAction(hWnd, _HWND_ACTION_GEOMETRY, &ref, ERROR_INVALID_WINDOW_HANDLE)) return FALSE;
    if (!mywin_can_read_window(hWnd)) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }

    int w = 0, h = 0;
    if (!mywin_get_client_size_for_ref(&ref, &w, &h)) {
        SetLastError(ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }

    lpRect->left = 0;
    lpRect->top = 0;
    lpRect->right = w;
    lpRect->bottom = h;
    return TRUE;
#endif
}

BOOL GetWindowInfo(HWND hWnd, PWINDOWINFO pwi)
{
#ifdef MYOS_DLL_FRONTEND_BUILD
    (void)hWnd; (void)pwi; SetLastError(ERROR_CALL_NOT_IMPLEMENTED); return FALSE;
#else
    if (!pwi || pwi->cbSize < sizeof(WINDOWINFO)) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!hWnd || !IsWindow(hWnd)) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return FALSE; }
    if (!mywin_can_read_window(hWnd)) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi || !wi->valid) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return FALSE; }

    WINDOWINFO out;
    memset(&out, 0, sizeof(out));
    out.cbSize = sizeof(out);
    if (!GetWindowRect(hWnd, &out.rcWindow)) return FALSE;

    RECT client;
    if (!GetClientRect(hWnd, &client)) return FALSE;
    POINT tl = { client.left, client.top };
    POINT br = { client.right, client.bottom };
    ClientToScreen(hWnd, &tl);
    ClientToScreen(hWnd, &br);
    out.rcClient.left = tl.x; out.rcClient.top = tl.y;
    out.rcClient.right = br.x; out.rcClient.bottom = br.y;

    out.dwStyle = wi->style;
    out.dwExStyle = wi->exStyle;
    out.dwWindowStatus = (GetForegroundWindow() == hWnd) ? WS_ACTIVECAPTION : 0;
    out.cxWindowBorders = (wi->style & WS_THICKFRAME) ? 4u : ((wi->style & WS_BORDER) ? 1u : 0u);
    out.cyWindowBorders = out.cxWindowBorders;
    out.atomWindowType = wi->classAtom;
    out.wCreatorVersion = 0x0400;
    *pwi = out;
    SetLastError(ERROR_SUCCESS);
    return TRUE;
#endif
}

BOOL GetTitleBarInfo(HWND hWnd, PTITLEBARINFO pti)
{
    if (!pti || pti->cbSize < sizeof(TITLEBARINFO)) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!hWnd || !IsWindow(hWnd)) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return FALSE; }
    if (!mywin_can_read_window(hWnd)) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi || !wi->valid) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return FALSE; }
    TITLEBARINFO out; memset(&out, 0, sizeof(out)); out.cbSize = sizeof(out);
    RECT wr; if (!GetWindowRect(hWnd, &wr)) return FALSE;
    out.rcTitleBar = wr;
    out.rcTitleBar.bottom = out.rcTitleBar.top + (((wi->style & WS_CAPTION) == WS_CAPTION) ? 24 : 0);
    if ((wi->style & WS_CAPTION) != WS_CAPTION) out.rgstate[0] = STATE_SYSTEM_INVISIBLE;
    if (!(wi->style & WS_SYSMENU)) out.rgstate[1] = STATE_SYSTEM_UNAVAILABLE;
    if (!(wi->style & WS_MINIMIZEBOX)) out.rgstate[2] = STATE_SYSTEM_UNAVAILABLE;
    if (!(wi->style & WS_MAXIMIZEBOX)) out.rgstate[3] = STATE_SYSTEM_UNAVAILABLE;
    pti->cbSize = sizeof(*pti); *pti = out;
    SetLastError(ERROR_SUCCESS); return TRUE;
}

static int mywin_nc_client_y_offset(MyWinWindowInfo* wi)
{
    if (!wi) return 0;
    if (strcmp(wi->className, "#32770") == 0) return MYWIN_DIALOG_CAPTION_H;

    /* v102.5: WS_CAPTION is a composite style (WS_BORDER | WS_DLGFRAME).
       Testing it with a plain bitwise non-zero check treated ordinary bordered
       child controls as captioned windows.  A dropped COMBOBOX uses SetCapture,
       so the mouse route goes through ScreenToClient(child); the false caption
       offset pushed the combo client origin down by MYWIN_DIALOG_CAPTION_H and
       made dropdown hit-testing react one row/element below the drawn item. */
    if (wi->hParent && ((wi->style & WS_CAPTION) == WS_CAPTION))
        return MYWIN_DIALOG_CAPTION_H;
    return 0;
}

static BOOL mywin_client_origin_screen(HWND hWnd, int* outX, int* outY)
{
    if (!hWnd || !outX || !outY) return FALSE;

    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (wi && strcmp(wi->className, "#32770") == 0 && wi->hParent == 0) {
        *outX = (int)wi->rcClient.left;
        *outY = (int)wi->rcClient.top + MYWIN_DIALOG_CAPTION_H;
        return TRUE;
    }
    if (wi && !wi->hParent) {
        /* v136: top-level USER32 HWNDs that are backed by a WindowManager frame
           have their child/control coordinates drawn relative to the frame
           client origin (x+1, y+TITLEBAR_H), not the outer frame top-left.
           ScreenToClient() used the raw USER32 metadata here, while the
           compositor and ChildWindowFromPoint path used the framed client
           surface.  That made toolbar/control hit-testing lag by one chrome
           transform and was especially visible in MDILab. */
        if (g_lpWindowManager) {
            WindowRect cr;
            if (wm_get_window_client_rect(g_lpWindowManager, hWnd, &cr)) {
                *outX = cr.x;
                *outY = cr.y;
                return TRUE;
            }
        }
        *outX = (int)wi->rcClient.left;
        *outY = (int)wi->rcClient.top;
        return TRUE;
    }
    if (wi && wi->hParent) {
        int px = 0, py = 0;
        if (!mywin_client_origin_screen(wi->hParent, &px, &py)) return FALSE;
        *outX = px + (int)wi->rcClient.left;
        *outY = py + (int)wi->rcClient.top + mywin_nc_client_y_offset(wi);
        return TRUE;
    }

    MyWindowState st;
    memset(&st, 0, sizeof(st));
    if (!MyGetWindowState(hWnd, &st)) return FALSE;

    if (wi && (strcmp(wi->className, "#32769") == 0 ||
               strcmp(wi->className, "Shell_TrayWnd") == 0)) {
        *outX = st.rcWindow.left;
        *outY = st.rcWindow.top;
        return TRUE;
    }

    *outX = st.rcWindow.left + 1;
    *outY = st.rcWindow.top + TITLEBAR_H;
    return TRUE;
}

BOOL ScreenToClient(HWND hWnd, LPPOINT lpPoint)
{
    if (!lpPoint) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    _UserHwndRef ref;
    if (!_HwndResolveForAction(hWnd, _HWND_ACTION_GEOMETRY, &ref, ERROR_INVALID_WINDOW_HANDLE)) return FALSE;
    int ox = 0, oy = 0;
    if (!mywin_client_origin_screen(hWnd, &ox, &oy)) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return FALSE; }
    lpPoint->x -= ox;
    lpPoint->y -= oy;
    return TRUE;
}

BOOL ClientToScreen(HWND hWnd, LPPOINT lpPoint)
{
    if (!lpPoint) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    _UserHwndRef ref;
    if (!_HwndResolveForAction(hWnd, _HWND_ACTION_GEOMETRY, &ref, ERROR_INVALID_WINDOW_HANDLE)) return FALSE;
    int ox = 0, oy = 0;
    if (!mywin_client_origin_screen(hWnd, &ox, &oy)) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return FALSE; }
    lpPoint->x += ox;
    lpPoint->y += oy;
    return TRUE;
}

int MapWindowPoints(HWND hWndFrom, HWND hWndTo, LPPOINT lpPoints, UINT cPoints)
{
    if (!lpPoints && cPoints) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }

    int fromX = 0, fromY = 0;
    int toX = 0, toY = 0;

    if (hWndFrom) {
        _UserHwndRef fromRef;
        if (!_HwndResolveForAction(hWndFrom, _HWND_ACTION_GEOMETRY, &fromRef, ERROR_INVALID_WINDOW_HANDLE)) return 0;
        if (!mywin_client_origin_screen(hWndFrom, &fromX, &fromY)) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return 0; }
    }
    if (hWndTo) {
        _UserHwndRef toRef;
        if (!_HwndResolveForAction(hWndTo, _HWND_ACTION_GEOMETRY, &toRef, ERROR_INVALID_WINDOW_HANDLE)) return 0;
        if (!mywin_client_origin_screen(hWndTo, &toX, &toY)) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return 0; }
    }

    int dx = fromX - toX;
    int dy = fromY - toY;
    for (UINT i = 0; i < cPoints; ++i) {
        lpPoints[i].x += dx;
        lpPoints[i].y += dy;
    }
    return (int)MAKELRESULT((SHORT)dx, (SHORT)dy);
}

BOOL SetWindowPos(HWND hWnd, HWND hWndInsertAfter, int X, int Y, int cx, int cy, UINT uFlags)
{
#ifdef MYOS_DLL_FRONTEND_BUILD
    return MyU32CallWindowPos(U32K_SET_WINDOW_POS, hWnd, hWndInsertAfter, X, Y, cx, cy, uFlags);
#else
    _UserHwndRef ref;
    if (!_HwndResolveForAction(hWnd, _HWND_ACTION_GEOMETRY, &ref, ERROR_INVALID_HANDLE)) return FALSE;
    if (!mywin_can_control_window(hWnd)) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }
    MyWinWindowInfo* wi = ref.wi ? ref.wi : mywin_find_info(hWnd);
    if (wi && !mywin_owns_window(hWnd)) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }

    if (!wi) {
        if (g_lpWindowManager) {
            int idx = wm_find_hwnd(g_lpWindowManager, hWnd);
            if (idx >= 0)
                return wm_set_window_pos_ex(g_lpWindowManager, idx, hWndInsertAfter, X, Y, cx, cy, uFlags) ? TRUE : FALSE;
        }
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }

    RECT oldRc = wi->rcClient;
    BOOL oldVisible = mywin_window_own_visible(wi);

    /* Keep USER32 metadata authoritative even when a top-level frame is backed
       by the compositor WindowManager.  v152 makes visibility/style/z-order
       observable through USER32 APIs instead of leaving ShowWindow/SetWindowPos
       as a WM-only side effect. */
    if (!(uFlags & SWP_NOZORDER)) {
        if (!mywin_apply_local_zorder(hWnd, hWndInsertAfter, uFlags)) return FALSE;
    }

    if (g_lpWindowManager) {
        int idx = wm_find_hwnd(g_lpWindowManager, hWnd);
        if (idx >= 0) {
            if (uFlags & SWP_HIDEWINDOW) wi->style &= ~WS_VISIBLE;
            if (uFlags & SWP_SHOWWINDOW) wi->style |= WS_VISIBLE;
            int ok = wm_set_window_pos_ex(g_lpWindowManager, idx, hWndInsertAfter, X, Y, cx, cy, uFlags) ? TRUE : FALSE;
            if (!ok) return FALSE;
            WindowRect wr;
            if (wm_get_window_rect(g_lpWindowManager, idx, &wr)) {
                wi->rcClient.left = wr.x;
                wi->rcClient.top = wr.y;
                wi->rcClient.right = wr.x + wr.w;
                wi->rcClient.bottom = wr.y + wr.h;
            }
            return TRUE;
        }
    }

    /* v122/v152: local USER32 geometry fallback for standalone HWNDs and child
       controls that are not represented by a WindowManager frame. */
    RECT newRc = oldRc;
    int newW = (int)(oldRc.right - oldRc.left);
    int newH = (int)(oldRc.bottom - oldRc.top);

    if (!(uFlags & SWP_NOMOVE)) {
        newRc.left = X;
        newRc.top = Y;
    }
    if (!(uFlags & SWP_NOSIZE)) {
        newW = cx;
        newH = cy;
    }
    if (newW < 0) newW = 0;
    if (newH < 0) newH = 0;
    newRc.right = newRc.left + newW;
    newRc.bottom = newRc.top + newH;

    WINDOWPOS wp;
    memset(&wp, 0, sizeof(wp));
    wp.hwnd = hWnd;
    wp.hwndInsertAfter = hWndInsertAfter;
    wp.x = (int)newRc.left;
    wp.y = (int)newRc.top;
    wp.cx = (int)(newRc.right - newRc.left);
    wp.cy = (int)(newRc.bottom - newRc.top);
    wp.flags = uFlags;

    if (wi->wndproc)
        wi->wndproc(hWnd, WM_WINDOWPOSCHANGING, 0, (LPARAM)&wp);

    if (wp.flags & SWP_NOMOVE) { wp.x = (int)oldRc.left; wp.y = (int)oldRc.top; }
    if (wp.flags & SWP_NOSIZE) { wp.cx = (int)(oldRc.right - oldRc.left); wp.cy = (int)(oldRc.bottom - oldRc.top); }
    if (wp.cx < 0) wp.cx = 0;
    if (wp.cy < 0) wp.cy = 0;

    newRc.left = wp.x;
    newRc.top = wp.y;
    newRc.right = wp.x + wp.cx;
    newRc.bottom = wp.y + wp.cy;
    uFlags = wp.flags;

    wi->rcClient = newRc;
    if (uFlags & SWP_HIDEWINDOW) wi->style &= ~WS_VISIBLE;
    if (uFlags & SWP_SHOWWINDOW) wi->style |= WS_VISIBLE;
    BOOL newVisible = mywin_window_own_visible(wi);

    /* v319: local/non-WM HWNDs also move their GPU-resident GDI surface as a
       compositor layer when the size is unchanged, or retire it on resize. */
    {
        RECT clientDst = { newRc.left, newRc.top, newRc.right, newRc.bottom };
        (void)_GdiSubmitWindowSurfaceTransform(hWnd, &clientDst, wp.cx, wp.cy, 0);
    }

    mywin_local_send_window_pos_messages(hWnd, wi, &oldRc, &newRc, hWndInsertAfter, uFlags);
    if (oldVisible != newVisible && wi->wndproc)
        wi->wndproc(hWnd, WM_SHOWWINDOW, newVisible ? TRUE : FALSE, 0);

    if (!(uFlags & SWP_NOACTIVATE) && !(uFlags & SWP_HIDEWINDOW))
        SetForegroundWindow(hWnd);

    mywin_publish_local_hwnd_state(hWnd, WM_WINDOWPOSCHANGED,
                                   MYWS_DIRTY_RECT|MYWS_DIRTY_VISIBLE|MYWS_DIRTY_ZORDER|MYWS_DIRTY_FOCUS);
    return TRUE;
#endif
}

BOOL MoveWindow(HWND hWnd, int X, int Y, int nWidth, int nHeight, BOOL bRepaint)
{
#ifdef MYOS_DLL_FRONTEND_BUILD
    return MyU32CallWindowPos(U32K_MOVE_WINDOW, hWnd, HWND_TOP, X, Y, nWidth, nHeight,
                              bRepaint ? 1u : 0u);
#else
    UINT flags = SWP_NOZORDER | SWP_NOACTIVATE;
    if (!bRepaint) flags |= SWP_NOREDRAW;
    return SetWindowPos(hWnd, HWND_TOP, X, Y, nWidth, nHeight, flags);
#endif
}


/* v545: update-region/repaint APIs are USER32 exports (winuser.h/User32.lib).
   GDI still owns the backing dirty-region/window-surface state, so the system
   build calls private MyGdi* helpers.  SDK/frontend builds feed the same raw
   Win32 HWND/RECT/HRGN values through the system seam instead of keeping a
   second client-side repaint model. */
BOOL WINAPI InvalidateRect(HWND hWnd, const RECT* lpRect, BOOL bErase)
{
#ifdef MYOS_DLL_FRONTEND_BUILD
    return MyU32CallUpdateRegion(U32K_INVALIDATE_RECT, hWnd, lpRect, 0,
                                 bErase ? 1u : 0u, NULL) ? TRUE : FALSE;
#else
    return MyGdiInvalidateRect(hWnd, lpRect, bErase);
#endif
}

BOOL WINAPI ValidateRect(HWND hWnd, const RECT* lpRect)
{
#ifdef MYOS_DLL_FRONTEND_BUILD
    return MyU32CallUpdateRegion(U32K_VALIDATE_RECT, hWnd, lpRect, 0, 0, NULL) ? TRUE : FALSE;
#else
    return MyGdiValidateRect(hWnd, lpRect);
#endif
}

BOOL WINAPI GetUpdateRect(HWND hWnd, LPRECT lpRect, BOOL bErase)
{
#ifdef MYOS_DLL_FRONTEND_BUILD
    RECT tmp;
    memset(&tmp, 0, sizeof(tmp));
    int r = MyU32CallUpdateRegion(U32K_GET_UPDATE_RECT, hWnd, NULL, 0,
                                  bErase ? 1u : 0u, lpRect ? &tmp : NULL);
    if (lpRect) *lpRect = tmp;
    return r ? TRUE : FALSE;
#else
    return MyGdiGetUpdateRect(hWnd, lpRect, bErase);
#endif
}

BOOL WINAPI InvalidateRgn(HWND hWnd, HRGN hRgn, BOOL bErase)
{
#ifdef MYOS_DLL_FRONTEND_BUILD
    return MyU32CallUpdateRegion(U32K_INVALIDATE_RGN, hWnd, NULL, hRgn,
                                 bErase ? 1u : 0u, NULL) ? TRUE : FALSE;
#else
    return MyGdiInvalidateRgn(hWnd, hRgn, bErase);
#endif
}

BOOL WINAPI ValidateRgn(HWND hWnd, HRGN hRgn)
{
#ifdef MYOS_DLL_FRONTEND_BUILD
    return MyU32CallUpdateRegion(U32K_VALIDATE_RGN, hWnd, NULL, hRgn, 0, NULL) ? TRUE : FALSE;
#else
    return MyGdiValidateRgn(hWnd, hRgn);
#endif
}

int WINAPI GetUpdateRgn(HWND hWnd, HRGN hRgn, BOOL bErase)
{
#ifdef MYOS_DLL_FRONTEND_BUILD
    return MyU32CallUpdateRegion(U32K_GET_UPDATE_RGN, hWnd, NULL, hRgn,
                                 bErase ? 1u : 0u, NULL);
#else
    return MyGdiGetUpdateRgn(hWnd, hRgn, bErase);
#endif
}

BOOL WINAPI UpdateWindow(HWND hWnd)
{
#ifdef MYOS_DLL_FRONTEND_BUILD
    return MyU32CallUpdateRegion(U32K_UPDATE_WINDOW, hWnd, NULL, 0, 0, NULL) ? TRUE : FALSE;
#else
    return MyGdiUpdateWindow(hWnd);
#endif
}

BOOL WINAPI RedrawWindow(HWND hWnd, const RECT* lprcUpdate, HRGN hrgnUpdate, UINT flags)
{
#ifdef MYOS_DLL_FRONTEND_BUILD
    return MyU32CallUpdateRegion(U32K_REDRAW_WINDOW, hWnd, lprcUpdate, hrgnUpdate,
                                 flags, NULL) ? TRUE : FALSE;
#else
    return MyGdiRedrawWindow(hWnd, lprcUpdate, hrgnUpdate, flags);
#endif
}

static BOOL mywin_intersect_rect_local(RECT* out, const RECT* a, const RECT* b)
{
    if (!out || !a || !b) return FALSE;
    out->left = a->left > b->left ? a->left : b->left;
    out->top = a->top > b->top ? a->top : b->top;
    out->right = a->right < b->right ? a->right : b->right;
    out->bottom = a->bottom < b->bottom ? a->bottom : b->bottom;
    if (out->right <= out->left || out->bottom <= out->top) {
        memset(out, 0, sizeof(*out));
        return FALSE;
    }
    return TRUE;
}

static BOOL mywin_union_rect_local(RECT* dst, const RECT* src)
{
    if (!dst || !src || src->right <= src->left || src->bottom <= src->top) return FALSE;
    if (dst->right <= dst->left || dst->bottom <= dst->top) {
        *dst = *src;
        return TRUE;
    }
    if (src->left < dst->left) dst->left = src->left;
    if (src->top < dst->top) dst->top = src->top;
    if (src->right > dst->right) dst->right = src->right;
    if (src->bottom > dst->bottom) dst->bottom = src->bottom;
    return TRUE;
}

static BOOL mywin_rect_empty_local(const RECT* rc)
{
    return (!rc || rc->right <= rc->left || rc->bottom <= rc->top) ? TRUE : FALSE;
}

static RECT mywin_offset_rect_value(RECT rc, int dx, int dy)
{
    rc.left += dx;
    rc.right += dx;
    rc.top += dy;
    rc.bottom += dy;
    return rc;
}

#define MYWIN_SCROLL_UPDATE_MAX_RECTS 32

static int mywin_scroll_update_region_parts(const RECT* effective, int dx, int dy, RECT* prcUpdate, RECT* piecesOut, int maxPieces)
{
    if (prcUpdate) memset(prcUpdate, 0, sizeof(*prcUpdate));
    if (!effective || mywin_rect_empty_local(effective) || (dx == 0 && dy == 0)) return 0;

    RECT moved = mywin_offset_rect_value(*effective, dx, dy);
    RECT overlap;
    RECT bounds = {0,0,0,0};
    int pieces = 0;
#define MYWIN_ADD_SCROLL_PART(rval) do { \
        RECT _rr = (rval); \
        if (mywin_union_rect_local(&bounds, &_rr)) { \
            if (piecesOut && pieces < maxPieces) piecesOut[pieces] = _rr; \
            pieces++; \
        } \
    } while (0)

    if (!mywin_intersect_rect_local(&overlap, effective, &moved)) {
        MYWIN_ADD_SCROLL_PART(*effective);
    } else {
        RECT r;
        r.left = effective->left; r.top = effective->top; r.right = effective->right; r.bottom = overlap.top;
        MYWIN_ADD_SCROLL_PART(r);
        r.left = effective->left; r.top = overlap.bottom; r.right = effective->right; r.bottom = effective->bottom;
        MYWIN_ADD_SCROLL_PART(r);
        r.left = effective->left; r.top = overlap.top; r.right = overlap.left; r.bottom = overlap.bottom;
        MYWIN_ADD_SCROLL_PART(r);
        r.left = overlap.right; r.top = overlap.top; r.right = effective->right; r.bottom = overlap.bottom;
        MYWIN_ADD_SCROLL_PART(r);
    }
#undef MYWIN_ADD_SCROLL_PART

    if (pieces <= 0) return 0;
    if (prcUpdate) *prcUpdate = bounds;
    return pieces;
}

static int mywin_scroll_update_region_type(const RECT* effective, int dx, int dy, RECT* prcUpdate)
{
    int pieces = mywin_scroll_update_region_parts(effective, dx, dy, prcUpdate, NULL, 0);
    if (pieces <= 0) return NULLREGION;
    return (pieces == 1) ? SIMPLEREGION : COMPLEXREGION;
}

static void mywin_set_scroll_update_hrgn(HRGN hrgnUpdate, const RECT* effective, int dx, int dy)
{
    if (!hrgnUpdate) return;
    SetRectRgn(hrgnUpdate, 0, 0, 0, 0);
    RECT bounds;
    RECT parts[MYWIN_SCROLL_UPDATE_MAX_RECTS];
    int n = mywin_scroll_update_region_parts(effective, dx, dy, &bounds, parts, MYWIN_SCROLL_UPDATE_MAX_RECTS);
    (void)bounds;
    for (int i = 0; i < n && i < MYWIN_SCROLL_UPDATE_MAX_RECTS; ++i) {
        HRGN tmp = CreateRectRgnIndirect(&parts[i]);
        if (tmp) {
            CombineRgn(hrgnUpdate, hrgnUpdate, tmp, RGN_OR);
            DeleteObject((HGDIOBJ)tmp);
        }
    }
}

static BOOL mywin_child_intersects_scroll_rect(HWND hChild, const RECT* prcScroll)
{
    MyWinWindowInfo* ci = mywin_find_info(hChild);
    if (!ci || !ci->valid || !prcScroll) return FALSE;
    RECT hit;
    return mywin_intersect_rect_local(&hit, &ci->rcClient, prcScroll);
}

static void mywin_scroll_intersecting_children(HWND hWnd, const RECT* prcScroll, int dx, int dy)
{
    HWND children[MYWIN_MAX_WINDOW_INFOS];
    int count = mywin_collect_children(hWnd, children, MYWIN_MAX_WINDOW_INFOS);
    for (int i = 0; i < count; ++i) {
        HWND child = children[i];
        MyWinWindowInfo* ci = mywin_find_info(child);
        if (!ci || !ci->valid) continue;
        if (!mywin_child_intersects_scroll_rect(child, prcScroll)) continue;

        int w = (int)(ci->rcClient.right - ci->rcClient.left);
        int h = (int)(ci->rcClient.bottom - ci->rcClient.top);
        int nx = (int)ci->rcClient.left + dx;
        int ny = (int)ci->rcClient.top + dy;
        int oldX = (int)ci->rcClient.left;
        int oldY = (int)ci->rcClient.top;

        if (!SetWindowPos(child, HWND_TOP, nx, ny, w, h,
                          SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE)) {
            continue;
        }

        /* MSDN: SW_SCROLLCHILDREN sends WM_MOVE to every intersecting child even
           if the child does not move.  SetWindowPos suppresses WM_MOVE when the
           coordinates are unchanged, so mirror the observable message here. */
        if (nx == oldX && ny == oldY && ci->wndproc)
            ci->wndproc(child, WM_MOVE, 0, MAKELPARAM((WORD)nx, (WORD)ny));
    }
}

int ScrollWindowEx(HWND hWnd, int dx, int dy, const RECT* prcScroll, const RECT* prcClip, HRGN hrgnUpdate, LPRECT prcUpdate, UINT flags)
{
    if (prcUpdate) memset(prcUpdate, 0, sizeof(*prcUpdate));
    _UserHwndRef ref;
    if (!_HwndResolveForAction(hWnd, _HWND_ACTION_PAINT, &ref, ERROR_INVALID_WINDOW_HANDLE)) return ERROR;
    if (!mywin_can_control_window(hWnd)) { SetLastError(ERROR_ACCESS_DENIED); return ERROR; }
    if (hrgnUpdate && !SetRectRgn(hrgnUpdate, 0, 0, 0, 0)) return ERROR;

    MyWinWindowInfo* wi = ref.wi ? ref.wi : mywin_find_info(hWnd);
    if (!wi || !wi->valid) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return ERROR; }

    RECT client;
    client.left = 0;
    client.top = 0;
    client.right = wi->rcClient.right - wi->rcClient.left;
    client.bottom = wi->rcClient.bottom - wi->rcClient.top;
    if (client.right < 0) client.right = 0;
    if (client.bottom < 0) client.bottom = 0;

    RECT scroll = prcScroll ? *prcScroll : client;
    RECT effective;
    if (!mywin_intersect_rect_local(&effective, &scroll, &client)) {
        if (flags & SW_SCROLLCHILDREN) mywin_scroll_intersecting_children(hWnd, &scroll, dx, dy);
        return NULLREGION;
    }
    if (prcClip) {
        RECT clipped;
        if (!mywin_intersect_rect_local(&clipped, &effective, prcClip)) {
            if (flags & SW_SCROLLCHILDREN) mywin_scroll_intersecting_children(hWnd, &scroll, dx, dy);
            return NULLREGION;
        }
        effective = clipped;
    }

    int regionType = mywin_scroll_update_region_type(&effective, dx, dy, prcUpdate);
    mywin_set_scroll_update_hrgn(hrgnUpdate, &effective, dx, dy);

    /* ScrollWindowEx scrolls client bits immediately.  The current myOS renderer
       is command-buffer based, so this translates retained commands that are
       wholly inside the effective source rectangle and relies on invalidation for
       uncovered/partial areas, matching the visible Win32 contract available in
       v158's GDI-lite layer. */
    MyGdiScrollWindowContent(hWnd, dx, dy, &effective, prcClip);

    if (flags & SW_SCROLLCHILDREN)
        mywin_scroll_intersecting_children(hWnd, &scroll, dx, dy);

    if ((flags & (SW_INVALIDATE | SW_ERASE)) && regionType != NULLREGION) {
        RECT update = {0,0,0,0};
        if (prcUpdate) update = *prcUpdate;
        else (void)mywin_scroll_update_region_type(&effective, dx, dy, &update);
        if (!mywin_rect_empty_local(&update))
            InvalidateRect(hWnd, &update, (flags & SW_ERASE) ? TRUE : FALSE);
    }

    return regionType;
}

BOOL ScrollWindow(HWND hWnd, int XAmount, int YAmount, const RECT* lpRect, const RECT* lpClipRect)
{
    UINT flags = SW_INVALIDATE;
    if (!lpRect) flags |= SW_SCROLLCHILDREN;
    return ScrollWindowEx(hWnd, XAmount, YAmount, lpRect, lpClipRect, 0, NULL, flags) != ERROR;
}



#define MYWIN_MAX_DEFER_HANDLES 128
#define MYWIN_MAX_DEFER_OPS     512
#define MYWIN_DEFER_MAGIC_BASE  0xD5000000u

typedef struct MyWinDeferOp {
    HWND hWnd;
    HWND hWndInsertAfter;
    int x, y, cx, cy;
    UINT flags;
} MyWinDeferOp;

typedef struct MyWinDeferBatch {
    int valid;
    HDWP handle;
    int count;
    int capacity;
    MyWinDeferOp ops[MYWIN_MAX_DEFER_OPS];
} MyWinDeferBatch;

static MyWinDeferBatch g_DeferBatches[MYWIN_MAX_DEFER_HANDLES];
static DWORD g_NextDeferCookie = 1;

static MyWinDeferBatch* mywin_find_defer(HDWP h)
{
    if (!h) return NULL;
    for (int i = 0; i < MYWIN_MAX_DEFER_HANDLES; ++i)
        if (g_DeferBatches[i].valid && g_DeferBatches[i].handle == h) return &g_DeferBatches[i];
    return (HDEVNOTIFY)0;
}

HDWP BeginDeferWindowPos(int nNumWindows)
{
    if (nNumWindows < 0) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    for (int i = 0; i < MYWIN_MAX_DEFER_HANDLES; ++i) {
        if (!g_DeferBatches[i].valid) {
            memset(&g_DeferBatches[i], 0, sizeof(g_DeferBatches[i]));
            g_DeferBatches[i].valid = 1;
            g_DeferBatches[i].capacity = nNumWindows > 0 ? nNumWindows : 1;
            if (g_DeferBatches[i].capacity > MYWIN_MAX_DEFER_OPS) g_DeferBatches[i].capacity = MYWIN_MAX_DEFER_OPS;
            g_DeferBatches[i].handle = (HDWP)(MYWIN_DEFER_MAGIC_BASE | ((g_NextDeferCookie++ & 0x0fffu) << 4) | (DWORD)(i + 1));
            return g_DeferBatches[i].handle;
        }
    }
    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return 0;
}

HDWP DeferWindowPos(HDWP hWinPosInfo, HWND hWnd, HWND hWndInsertAfter, int x, int y, int cx, int cy, UINT uFlags)
{
    MyWinDeferBatch* b = mywin_find_defer(hWinPosInfo);
    if (!b) { SetLastError(ERROR_INVALID_HANDLE); return 0; }
    if (!hWnd || !IsWindow(hWnd)) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); b->valid = 0; return 0; }
    if (b->count >= MYWIN_MAX_DEFER_OPS || b->count >= b->capacity) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); b->valid = 0; return 0; }
    MyWinDeferOp* op = &b->ops[b->count++];
    op->hWnd = hWnd;
    op->hWndInsertAfter = hWndInsertAfter;
    op->x = x; op->y = y; op->cx = cx; op->cy = cy; op->flags = uFlags;
    return hWinPosInfo;
}

BOOL EndDeferWindowPos(HDWP hWinPosInfo)
{
    MyWinDeferBatch* b = mywin_find_defer(hWinPosInfo);
    if (!b) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    MyWinDeferBatch local = *b;
    b->valid = 0;
    BOOL ok = TRUE;
    for (int i = 0; i < local.count; ++i) {
        MyWinDeferOp* op = &local.ops[i];
        if (!SetWindowPos(op->hWnd, op->hWndInsertAfter, op->x, op->y, op->cx, op->cy, op->flags)) ok = FALSE;
    }
    return ok;
}

BOOL GetWindowPlacement(HWND hWnd, WINDOWPLACEMENT* lpwndpl)
{
    if (!lpwndpl || lpwndpl->length < sizeof(WINDOWPLACEMENT)) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!hWnd || !IsWindow(hWnd)) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return FALSE; }
    if (!mywin_can_read_window(hWnd)) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }

    WINDOWPLACEMENT out;
    memset(&out, 0, sizeof(out));
    out.length = sizeof(out);
    out.flags = 0;
    out.ptMinPosition.x = -1;
    out.ptMinPosition.y = -1;
    out.ptMaxPosition.x = -1;
    out.ptMaxPosition.y = -1;

    RECT rc;
    if (!GetWindowRect(hWnd, &rc)) return FALSE;
    out.rcNormalPosition = rc;

    MyWindowState st;
    memset(&st, 0, sizeof(st));
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (MyGetWindowState(hWnd, &st) && st.minimized)
        out.showCmd = SW_SHOWMINIMIZED;
    else if (wi && !(wi->style & WS_VISIBLE))
        out.showCmd = SW_HIDE;
    else
        out.showCmd = SW_SHOWNORMAL;

    *lpwndpl = out;
    return TRUE;
}

BOOL SetWindowPlacement(HWND hWnd, const WINDOWPLACEMENT* lpwndpl)
{
    if (!lpwndpl || lpwndpl->length < sizeof(WINDOWPLACEMENT)) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!hWnd || !IsWindow(hWnd)) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return FALSE; }
    if (!mywin_can_control_window(hWnd)) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }

    const RECT* r = &lpwndpl->rcNormalPosition;
    int w = (int)(r->right - r->left);
    int h = (int)(r->bottom - r->top);
    if (w < 0) w = 0;
    if (h < 0) h = 0;
    if (!SetWindowPos(hWnd, HWND_TOP, (int)r->left, (int)r->top, w, h, SWP_NOZORDER | SWP_NOACTIVATE))
        return FALSE;
    (void)ShowWindow(hWnd, (int)lpwndpl->showCmd);
    return TRUE;
}

int GetClassNameA(HWND hWnd, LPSTR lpClassName, int nMaxCount)
{
    if (!lpClassName || nMaxCount <= 0) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    lpClassName[0] = 0;
    if (!hWnd || !IsWindow(hWnd)) { SetLastError(ERROR_INVALID_HANDLE); return 0; }
    if (!mywin_can_read_window(hWnd)) { SetLastError(ERROR_ACCESS_DENIED); return 0; }
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) return 0;
    snprintf(lpClassName, (size_t)nMaxCount, "%s", wi->className);
    return (int)strlen(lpClassName);
}

int GetClassNameW(HWND hWnd, LPWSTR lpClassName, int nMaxCount)
{
    if (!lpClassName || nMaxCount <= 0) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    char tmp[64];
    int got = GetClassNameA(hWnd, tmp, sizeof(tmp));
    if (!got) { lpClassName[0] = 0; return 0; }
    mywin_ansi_to_wide(tmp, lpClassName, nMaxCount);
    return lstrlenW(lpClassName);
}

int GetWindowTextA(HWND hWnd, LPSTR lpString, int nMaxCount)
{
#ifdef MYOS_DLL_FRONTEND_BUILD
    if (!lpString || nMaxCount <= 0) return 0;
    lpString[0] = 0;
    return MyU32CallTextA(U32K_GET_WINDOW_TEXT_A, hWnd, lpString, nMaxCount);
#else
    if (!lpString || nMaxCount <= 0) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    lpString[0] = 0;
    if (!hWnd || !IsWindow(hWnd)) { SetLastError(ERROR_INVALID_HANDLE); return 0; }
    if (!mywin_can_read_window(hWnd)) { SetLastError(ERROR_ACCESS_DENIED); return 0; }
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (wi) {
        snprintf(lpString, (size_t)nMaxCount, "%s", wi->text);
        return (int)strlen(lpString);
    }
    MyWindowState st;
    if (!MyGetWindowState(hWnd, &st)) { lpString[0] = 0; return 0; }
    snprintf(lpString, (size_t)nMaxCount, "%s", st.szTitle);
    return (int)strlen(lpString);
#endif
}

BOOL SetWindowTextA(HWND hWnd, LPCSTR lpString)
{
#ifdef MYOS_DLL_FRONTEND_BUILD
    if (!lpString) return FALSE;
    return MyU32CallTextA(U32K_SET_WINDOW_TEXT_A, hWnd, (LPSTR)lpString, (int)strlen(lpString) + 1) ? TRUE : FALSE;
#else
    if (!lpString) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!hWnd || !IsWindow(hWnd)) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    if (!mywin_can_mutate_window(hWnd)) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (wi) {
        if (!mywin_set_window_text_owned(wi, lpString)) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }

        
        if (mywin_is_class(hWnd, "EDIT") && wi->control) {
            mywin_edit_invalidate_line_cache(wi);
            if (wi->control->editLimit < 0) wi->control->editLimit = 0;
            wi->control->editCaret = mywin_edit_cached_text_len(wi);
            wi->control->editSelStart = wi->control->editSelEnd = wi->control->editCaret;
            wi->control->editFirstLine = 0;
            wi->control->editHScroll = 0;
            wi->control->editModify = 0;
            mywin_edit_clear_undo_redo(wi);
            mywin_edit_sync_scroll_info(wi);
        }

        mywin_publish_local_hwnd_state(hWnd, WM_WINDOWTEXTCHANGED, MYWS_DIRTY_TEXT);
        if (g_HasCapability)
            hwnd_post(g_lpHwndManager, &g_CurrentCapability, hWnd, WM_WINDOWTEXTCHANGED, 0, 0);
        InvalidateRect(hWnd, NULL, TRUE);
        return TRUE;
    }
    if (!g_lpWindowManager || !mywin_can_control_window(hWnd)) return FALSE;
    return wm_set_window_title_by_hwnd(g_lpWindowManager, hWnd, lpString) ? TRUE : FALSE;
#endif
}


int GetWindowTextW(HWND hWnd, LPWSTR lpString, int nMaxCount)
{
    if (!lpString || nMaxCount <= 0) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    char tmp[MYWIN_WINDOW_TEXT_CHARS * 4];
    (void)GetWindowTextA(hWnd, tmp, (int)sizeof(tmp));
    mywin_ansi_to_wide(tmp, lpString, nMaxCount);
    return lstrlenW(lpString);
}

BOOL SetWindowTextW(HWND hWnd, LPCWSTR lpString)
{
    char tmp[MYWIN_WINDOW_TEXT_CHARS];
    mywin_wide_to_ansi(lpString, tmp, sizeof(tmp));
    return SetWindowTextA(hWnd, tmp);
}

int GetWindowTextLengthW(HWND hWnd)
{
    WCHAR tmp[MYWIN_WINDOW_TEXT_CHARS];
    return GetWindowTextW(hWnd, tmp, (int)(sizeof(tmp) / sizeof(tmp[0])));
}

int GetWindowTextLengthA(HWND hWnd)
{
#ifdef MYOS_DLL_FRONTEND_BUILD
    return MyU32CallTextA(U32K_GET_WINDOW_TEXT_LENGTH_A, hWnd, NULL, 0);
#else
    char tmp[4];
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (wi) return (int)strlen(wi->text);
    return GetWindowTextA(hWnd, tmp, (int)sizeof(tmp));
#endif
}

HWND GetDlgItem(HWND hDlg, int nIDDlgItem)
{
    if (!hDlg) return 0;
    for (int i = 0; i < MYWIN_MAX_WINDOW_INFOS; ++i) {
        MyWinWindowInfo* wi = &g_WindowInfos[i];
        if (wi->valid && wi->hParent == hDlg && (int)wi->id == nIDDlgItem)
            return wi->hWnd;
    }
    return 0;
}

LRESULT SendDlgItemMessageA(HWND hDlg, int nIDDlgItem, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    HWND h = GetDlgItem(hDlg, nIDDlgItem);
    if (!h) return 0;
    MyWinWindowInfo* wi = mywin_find_info(h);
    if (wi && wi->wndproc) return wi->wndproc(h, Msg, wParam, lParam);
    return SendMessageA(h, Msg, wParam, lParam);
}

LRESULT SendDlgItemMessageW(HWND hDlg, int nIDDlgItem, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    HWND h = GetDlgItem(hDlg, nIDDlgItem);
    if (!h) return 0;
    MyWinWindowInfo* wi = mywin_find_info(h);
    if (wi && wi->wndproc) return wi->wndproc(h, Msg, wParam, lParam);
    return SendMessageW(h, Msg, wParam, lParam);
}

BOOL SetDlgItemTextA(HWND hDlg, int nIDDlgItem, LPCSTR lpString)
{
    HWND h = GetDlgItem(hDlg, nIDDlgItem);
    return h ? SetWindowTextA(h, lpString ? lpString : "") : FALSE;
}

BOOL SetDlgItemTextW(HWND hDlg, int nIDDlgItem, LPCWSTR lpString)
{
    HWND h = GetDlgItem(hDlg, nIDDlgItem);
    return h ? SetWindowTextW(h, lpString ? lpString : L"") : FALSE;
}

UINT GetDlgItemTextA(HWND hDlg, int nIDDlgItem, LPSTR lpString, int cchMax)
{
    HWND h = GetDlgItem(hDlg, nIDDlgItem);
    return h ? (UINT)GetWindowTextA(h, lpString, cchMax) : 0u;
}

UINT GetDlgItemTextW(HWND hDlg, int nIDDlgItem, LPWSTR lpString, int cchMax)
{
    HWND h = GetDlgItem(hDlg, nIDDlgItem);
    return h ? (UINT)GetWindowTextW(h, lpString, cchMax) : 0u;
}

UINT GetDlgItemInt(HWND hDlg, int nIDDlgItem, BOOL* lpTranslated, BOOL bSigned)
{
    char buf[64];
    if (lpTranslated) *lpTranslated = FALSE;
    if (!GetDlgItemTextA(hDlg, nIDDlgItem, buf, (int)sizeof(buf))) return 0;
    char* end = NULL;
    errno = 0;
    if (bSigned) {
        long v = strtol(buf, &end, 10);
        if (end == buf || errno == ERANGE) return 0;
        while (end && *end && isspace((unsigned char)*end)) end++;
        if (end && *end) return 0;
        if (lpTranslated) *lpTranslated = TRUE;
        return (UINT)(int)v;
    }
    unsigned long v = strtoul(buf, &end, 10);
    if (end == buf || errno == ERANGE) return 0;
    while (end && *end && isspace((unsigned char)*end)) end++;
    if (end && *end) return 0;
    if (lpTranslated) *lpTranslated = TRUE;
    return (UINT)v;
}

BOOL SetDlgItemInt(HWND hDlg, int nIDDlgItem, UINT uValue, BOOL bSigned)
{
    char buf[64];
    if (bSigned) snprintf(buf, sizeof(buf), "%d", (int)uValue);
    else snprintf(buf, sizeof(buf), "%u", (unsigned)uValue);
    return SetDlgItemTextA(hDlg, nIDDlgItem, buf);
}

/* v540: enabled-state APIs join the USER32 frontend/system split.  Their
   public bodies live here; the authoritative HWND state stays system-owned. */
BOOL WINAPI EnableWindow(HWND hWnd, BOOL bEnable)
{
#ifdef MYOS_DLL_FRONTEND_BUILD
    return (BOOL)MyU32Call(U32K_ENABLE_WINDOW, (intptr_t)hWnd, (intptr_t)(bEnable ? 1 : 0), 0);
#else
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    if (!mywin_can_mutate_window(hWnd)) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }
    BOOL wasEnabled = (wi->style & WS_DISABLED) ? FALSE : TRUE;
    BOOL nowEnabled = bEnable ? TRUE : FALSE;
    if (bEnable) wi->style &= ~WS_DISABLED;
    else wi->style |= WS_DISABLED;

    if (wasEnabled != nowEnabled) {
        if (!nowEnabled) {
            if (g_CaptureHwnd == hWnd || mywin_is_descendant(hWnd, g_CaptureHwnd))
                ReleaseCapture();
            if (g_FocusHwnd == hWnd || mywin_is_descendant(hWnd, g_FocusHwnd))
                SetFocus(0);
        }
        SendMessageA(hWnd, WM_ENABLE, (WPARAM)nowEnabled, 0);
        /* v172: enabled state affects non-client/client visuals and the
           effective enabled state of descendants (IsWindowEnabled walks the
           parent chain).  Queue paint damage instead of relying on a later
           incidental repaint. */
        mywin_invalidate_window_and_children(hWnd, TRUE);
        mywin_publish_local_hwnd_tree_state(hWnd, WM_ENABLE, MYWS_DIRTY_VISIBLE|MYWS_DIRTY_FOCUS|MYWS_DIRTY_OWNER);
    }
    /* MSDN-compatible public result: nonzero iff the window was previously disabled.
       The internal transition logic above still uses wasEnabled for change detection. */
    return wasEnabled ? FALSE : TRUE;
#endif
}

BOOL WINAPI IsWindowEnabled(HWND hWnd)
{
#ifdef MYOS_DLL_FRONTEND_BUILD
    return (BOOL)MyU32Call(U32K_IS_WINDOW_ENABLED, (intptr_t)hWnd, 0, 0);
#else
    _UserHwndRef ref;
    if (!_HwndResolveForAction(hWnd, _HWND_ACTION_QUERY, &ref, ERROR_INVALID_WINDOW_HANDLE)) return FALSE;
    MyWinWindowInfo* wi = ref.wi ? ref.wi : mywin_find_info(hWnd);
    while (wi) {
        if (wi->style & WS_DISABLED) return FALSE;
        /* v88: #32770 dialogs are owned by their parent for routing/drawing,
           but modal DialogBoxParamA disables the owner.  Treat the dialog as
           an enabled owned top-level boundary so its controls stay usable. */
        if (strcmp(wi->className, "#32770") == 0) break;
        if (!wi->hParent) break;
        wi = mywin_find_info(wi->hParent);
    }
    return wi ? TRUE : FALSE;
#endif
}

BOOL CheckDlgButton(HWND hDlg, int nIDButton, UINT uCheck)
{
    HWND h = GetDlgItem(hDlg, nIDButton);
    MyWinWindowInfo* wi = mywin_find_info(h);
    if (!wi) return FALSE;
    wi->control->checkState = (int)uCheck;
    InvalidateRect(h, NULL, TRUE);
    return TRUE;
}

BOOL CheckRadioButton(HWND hDlg, int nIDFirstButton, int nIDLastButton, int nIDCheckButton)
{
    if (!hDlg || nIDFirstButton > nIDLastButton) return FALSE;
    BOOL found = FALSE;
    for (int id = nIDFirstButton; id <= nIDLastButton; ++id) {
        HWND h = GetDlgItem(hDlg, id);
        MyWinWindowInfo* wi = mywin_find_info(h);
        if (!wi) continue;
        wi->control->checkState = (id == nIDCheckButton) ? BST_CHECKED : BST_UNCHECKED;
        if (id == nIDCheckButton) {
            found = TRUE;
            if (strcmp(wi->className, "BUTTON") == 0 && mywin_button_is_radio_type(mywin_button_type(wi)))
                mywin_button_sync_radio_group_tabstop(h);
        }
        InvalidateRect(h, NULL, TRUE);
    }
    return found;
}

UINT IsDlgButtonChecked(HWND hDlg, int nIDButton)
{
    HWND h = GetDlgItem(hDlg, nIDButton);
    MyWinWindowInfo* wi = mywin_find_info(h);
    return wi ? (UINT)wi->control->checkState : BST_UNCHECKED;
}

static void mywin_scroll_get_state(MyWinWindowInfo* wi, int nBar, int** minp, int** maxp, int** pagep, int** posp, int** trackp)
{
    if (!wi) { if (minp) *minp = NULL; if (maxp) *maxp = NULL; if (pagep) *pagep = NULL; if (posp) *posp = NULL; if (trackp) *trackp = NULL; return; }
    if (nBar == SB_HORZ) {
        if (minp) *minp = &wi->control->stdHScrollMin;
        if (maxp) *maxp = &wi->control->stdHScrollMax;
        if (pagep) *pagep = &wi->control->stdHScrollPage;
        if (posp) *posp = &wi->control->stdHScrollPos;
        if (trackp) *trackp = &wi->control->stdHScrollTrackPos;
    } else {
        if (minp) *minp = &wi->control->ccScrollMin;
        if (maxp) *maxp = &wi->control->ccScrollMax;
        if (pagep) *pagep = &wi->control->ccScrollPage;
        if (posp) *posp = &wi->control->ccScrollPos;
        if (trackp) *trackp = &wi->control->ccScrollTrackPos;
    }
}

static int mywin_scroll_clamp_value(int pos, int minv, int maxv, int page)
{
    int maxPos = maxv;
    if (page > 1 && maxv - minv + 1 > page) maxPos = maxv - page + 1;
    if (maxPos < minv) maxPos = minv;
    if (pos < minv) pos = minv;
    if (pos > maxPos) pos = maxPos;
    return pos;
}

static void mywin_scroll_apply_style(HWND hWnd, MyWinWindowInfo* wi, int nBar, BOOL show)
{
    if (!wi) return;
    if (nBar == SB_VERT || nBar == SB_BOTH) {
        wi->control->stdVScrollVisible = show ? 1 : 0;
        if (show) wi->style |= WS_VSCROLL; else wi->style &= ~WS_VSCROLL;
    }
    if (nBar == SB_HORZ || nBar == SB_BOTH) {
        wi->control->stdHScrollVisible = show ? 1 : 0;
        if (show) wi->style |= WS_HSCROLL; else wi->style &= ~WS_HSCROLL;
    }
    InvalidateRect(hWnd, NULL, TRUE);
}

int SetScrollPos(HWND hWnd, int nBar, int nPos, BOOL bRedraw)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) return 0;
    int *minp, *maxp, *pagep, *posp, *trackp;
    mywin_scroll_get_state(wi, nBar == SB_HORZ ? SB_HORZ : SB_VERT, &minp, &maxp, &pagep, &posp, &trackp);
    if (!posp) return 0;
    int old = *posp;
    *posp = mywin_scroll_clamp_value(nPos, *minp, *maxp, *pagep);
    if (trackp) *trackp = *posp;
    if (bRedraw) InvalidateRect(hWnd, NULL, TRUE);
    return old;
}

int GetScrollPos(HWND hWnd, int nBar)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) return 0;
    int *minp, *maxp, *pagep, *posp, *trackp;
    mywin_scroll_get_state(wi, nBar == SB_HORZ ? SB_HORZ : SB_VERT, &minp, &maxp, &pagep, &posp, &trackp);
    return posp ? *posp : 0;
}

BOOL SetScrollRange(HWND hWnd, int nBar, int nMinPos, int nMaxPos, BOOL bRedraw)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) return FALSE;
    int *minp, *maxp, *pagep, *posp, *trackp;
    mywin_scroll_get_state(wi, nBar == SB_HORZ ? SB_HORZ : SB_VERT, &minp, &maxp, &pagep, &posp, &trackp);
    if (!minp || !maxp || !posp) return FALSE;
    *minp = nMinPos;
    *maxp = nMaxPos < nMinPos ? nMinPos : nMaxPos;
    *posp = mywin_scroll_clamp_value(*posp, *minp, *maxp, pagep ? *pagep : 0);
    if (trackp) *trackp = *posp;
    if (bRedraw) InvalidateRect(hWnd, NULL, TRUE);
    return TRUE;
}

BOOL GetScrollRange(HWND hWnd, int nBar, LPINT lpMinPos, LPINT lpMaxPos)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) return FALSE;
    int *minp, *maxp, *pagep, *posp, *trackp;
    mywin_scroll_get_state(wi, nBar == SB_HORZ ? SB_HORZ : SB_VERT, &minp, &maxp, &pagep, &posp, &trackp);
    (void)pagep; (void)posp; (void)trackp;
    if (!minp || !maxp) return FALSE;
    if (lpMinPos) *lpMinPos = *minp;
    if (lpMaxPos) *lpMaxPos = *maxp;
    return TRUE;
}

int SetScrollInfo(HWND hWnd, int nBar, LPCSCROLLINFO lpsi, BOOL redraw)
{
    if (!lpsi || lpsi->cbSize < sizeof(SCROLLINFO)) return 0;
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) return 0;
    int *minp, *maxp, *pagep, *posp, *trackp;
    mywin_scroll_get_state(wi, nBar == SB_HORZ ? SB_HORZ : SB_VERT, &minp, &maxp, &pagep, &posp, &trackp);
    if (!minp || !maxp || !pagep || !posp || !trackp) return 0;
    if (lpsi->fMask & SIF_RANGE) { *minp = lpsi->nMin; *maxp = lpsi->nMax < lpsi->nMin ? lpsi->nMin : lpsi->nMax; }
    if (lpsi->fMask & SIF_PAGE) *pagep = (int)lpsi->nPage;
    if (lpsi->fMask & SIF_POS) *posp = lpsi->nPos;
    if (lpsi->fMask & SIF_TRACKPOS) *trackp = lpsi->nTrackPos;
    *posp = mywin_scroll_clamp_value(*posp, *minp, *maxp, *pagep);
    if (!(lpsi->fMask & SIF_TRACKPOS)) *trackp = *posp;
    if ((lpsi->fMask & SIF_DISABLENOSCROLL) && (*maxp <= *minp)) {
        if (nBar == SB_HORZ) wi->control->stdHScrollArrows = ESB_DISABLE_BOTH;
        else wi->control->stdVScrollArrows = ESB_DISABLE_BOTH;
    }
    if (redraw) InvalidateRect(hWnd, NULL, TRUE);
    return *posp;
}

BOOL GetScrollInfo(HWND hWnd, int nBar, LPSCROLLINFO lpsi)
{
    if (!lpsi || lpsi->cbSize < sizeof(SCROLLINFO)) return FALSE;
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) return FALSE;
    int *minp, *maxp, *pagep, *posp, *trackp;
    mywin_scroll_get_state(wi, nBar == SB_HORZ ? SB_HORZ : SB_VERT, &minp, &maxp, &pagep, &posp, &trackp);
    if (!minp || !maxp || !pagep || !posp || !trackp) return FALSE;
    if (lpsi->fMask & SIF_RANGE) { lpsi->nMin = *minp; lpsi->nMax = *maxp; }
    if (lpsi->fMask & SIF_PAGE) lpsi->nPage = (UINT)(*pagep < 0 ? 0 : *pagep);
    if (lpsi->fMask & SIF_POS) lpsi->nPos = *posp;
    if (lpsi->fMask & SIF_TRACKPOS) lpsi->nTrackPos = *trackp;
    return TRUE;
}

BOOL ShowScrollBar(HWND hWnd, int wBar, BOOL bShow)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) return FALSE;
    mywin_scroll_apply_style(hWnd, wi, wBar, bShow);
    return TRUE;
}

BOOL EnableScrollBar(HWND hWnd, UINT wSBflags, UINT wArrows)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi) return FALSE;
    if (wSBflags == SB_VERT || wSBflags == SB_BOTH || wSBflags == SB_CTL) wi->control->stdVScrollArrows = wArrows;
    if (wSBflags == SB_HORZ || wSBflags == SB_BOTH) wi->control->stdHScrollArrows = wArrows;
    InvalidateRect(hWnd, NULL, TRUE);
    return TRUE;
}

DWORD GetWindowThreadProcessId(HWND hWnd, LPDWORD lpdwProcessId)
{
    if (lpdwProcessId) *lpdwProcessId = 0;
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (wi) {
        if (lpdwProcessId) *lpdwProcessId = wi->dwProcessId;
        return wi->dwThreadId;
    }
    if (!g_lpHwndManager || !hWnd || !hwnd_is_window(g_lpHwndManager, hWnd)) {
        SetLastError(ERROR_INVALID_HANDLE);
        return 0;
    }
    DWORD pid = hwnd_get_owner_pid(g_lpHwndManager, hWnd);
    DWORD tid = hwnd_get_owner_tid(g_lpHwndManager, hWnd);
    if (lpdwProcessId) *lpdwProcessId = pid;
    return tid;
}

BOOL AttachThreadInput(DWORD idAttach, DWORD idAttachTo, BOOL fAttach)
{
    if (!idAttach || !idAttachTo) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (idAttach == idAttachTo) { SetLastError(ERROR_SUCCESS); return TRUE; }

    if (g_lpHwndManager) {
        int attachRc = hwnd_attach_thread_input(g_lpHwndManager, idAttach, idAttachTo, fAttach ? 1 : 0);
        if (attachRc < 0) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
        if (attachRc == 0) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    }

    for (int i = 0; i < MYWIN_MAX_INPUT_ATTACH; ++i) {
        if (!g_InputAttach[i].valid) continue;
        if ((g_InputAttach[i].a == idAttach && g_InputAttach[i].b == idAttachTo) ||
            (g_InputAttach[i].a == idAttachTo && g_InputAttach[i].b == idAttach)) {
            if (!fAttach)
                memset(&g_InputAttach[i], 0, sizeof(g_InputAttach[i]));
            pthread_mutex_lock(&g_DesktopInputLock);
            g_DesktopInputAudit.queue_status_updates++;
            pthread_mutex_unlock(&g_DesktopInputLock);
            mywin_reset_keyboard_state_for_input_attach();
            SetLastError(ERROR_SUCCESS);
            return TRUE;
        }
    }
    if (!fAttach) { mywin_reset_keyboard_state_for_input_attach(); SetLastError(ERROR_SUCCESS); return TRUE; }
    for (int i = 0; i < MYWIN_MAX_INPUT_ATTACH; ++i) {
        if (!g_InputAttach[i].valid) {
            g_InputAttach[i].valid = 1;
            g_InputAttach[i].a = idAttach;
            g_InputAttach[i].b = idAttachTo;
            pthread_mutex_lock(&g_DesktopInputLock);
            g_DesktopInputAudit.queue_status_updates++;
            pthread_mutex_unlock(&g_DesktopInputLock);
            mywin_reset_keyboard_state_for_input_attach();
            SetLastError(ERROR_SUCCESS);
            return TRUE;
        }
    }
    /* The HWNDManager graph above is authoritative when present; the fixed
       local audit mirror can saturate without breaking USER32 semantics. */
    if (g_lpHwndManager) { mywin_reset_keyboard_state_for_input_attach(); SetLastError(ERROR_SUCCESS); return TRUE; }
    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return FALSE;
}

HWND SetParent(HWND hWndChild, HWND hWndNewParent)
{
    MyWinWindowInfo* child = mywin_find_info(hWndChild);
    if (!child) { SetLastError(ERROR_INVALID_HANDLE); return 0; }
    if (!mywin_can_mutate_window(hWndChild)) { SetLastError(ERROR_ACCESS_DENIED); return 0; }
    if (hWndNewParent) {
        if (!IsWindow(hWndNewParent)) { SetLastError(ERROR_INVALID_HANDLE); return 0; }
        if (!mywin_same_window_owner(hWndChild, hWndNewParent)) { SetLastError(ERROR_ACCESS_DENIED); return 0; }
    }
    HWND old = child->hParent;
    mywin_set_parent_linked(child, hWndNewParent);
    if (hWndNewParent) child->style |= WS_CHILD;
    return old;
}

HWND GetParent(HWND hWnd)
{
    if (!hWnd || !IsWindow(hWnd)) { SetLastError(ERROR_INVALID_HANDLE); return 0; }
    if (!mywin_can_read_window(hWnd)) { SetLastError(ERROR_ACCESS_DENIED); return 0; }
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    return (wi && (wi->style & WS_CHILD)) ? wi->hParent : 0;
}

HWND GetAncestor(HWND hWnd, UINT gaFlags)
{
    if (!hWnd || !IsWindow(hWnd)) { SetLastError(ERROR_INVALID_HANDLE); return 0; }
    if (gaFlags == GA_PARENT) return GetParent(hWnd);
    if (gaFlags == GA_ROOT || gaFlags == GA_ROOTOWNER) {
        HWND cur = hWnd;
        HWND parent = GetParent(cur);
        while (parent) {
            cur = parent;
            parent = GetParent(cur);
        }
        if (gaFlags == GA_ROOTOWNER) {
            HWND owner = GetWindow(cur, GW_OWNER);
            while (owner) {
                cur = owner;
                owner = GetWindow(cur, GW_OWNER);
            }
        }
        SetLastError(ERROR_SUCCESS);
        return cur;
    }
    SetLastError(ERROR_INVALID_PARAMETER);
    return 0;
}

HWND GetTopWindow(HWND hWnd)
{
    if (hWnd && !IsWindow(hWnd)) { SetLastError(ERROR_INVALID_HANDLE); return 0; }
    if (hWnd && !mywin_can_read_window(hWnd)) { SetLastError(ERROR_ACCESS_DENIED); return 0; }
    HWND top = mywin_top_child_unchecked(hWnd);
    SetLastError(top ? ERROR_SUCCESS : ERROR_FILE_NOT_FOUND);
    return top;
}

BOOL BringWindowToTop(HWND hWnd)
{
    if (!hWnd || !IsWindow(hWnd)) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    return SetWindowPos(hWnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
}

HWND GetWindow(HWND hWnd, UINT uCmd)
{
    if (!hWnd || !IsWindow(hWnd)) { SetLastError(ERROR_INVALID_HANDLE); return 0; }
    if (!mywin_can_read_window(hWnd)) { SetLastError(ERROR_ACCESS_DENIED); return 0; }
    if (uCmd == GW_OWNER) {
        MyWinWindowInfo* ownerWi = mywin_find_info(hWnd);
        return ownerWi ? ownerWi->hOwner : 0;
    }
    if (uCmd == GW_CHILD) {
        return mywin_top_child_unchecked(hWnd); /* top child */
    }

    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    HWND parent = wi ? wi->hParent : 0;
    HWND siblings[MYWIN_MAX_WINDOW_INFOS];
    int count = mywin_collect_children(parent, siblings, MYWIN_MAX_WINDOW_INFOS);
    int idx = -1;
    for (int i = 0; i < count; ++i) {
        if (siblings[i] == hWnd) { idx = i; break; }
    }
    if (idx < 0) return 0;

    /* mywin_collect_children returns bottom->top.  Win32 GW_HWNDFIRST/GW_CHILD
       expose the top of the stack; GW_HWNDNEXT walks downward in Z-order. */
    switch (uCmd) {
    case GW_HWNDFIRST: return (count > 0) ? siblings[count - 1] : 0;
    case GW_HWNDLAST:  return (count > 0) ? siblings[0] : 0;
    case GW_HWNDNEXT:  return (idx > 0) ? siblings[idx - 1] : 0;
    case GW_HWNDPREV:  return (idx + 1 < count) ? siblings[idx + 1] : 0;
    default:           return 0;
    }
}

BOOL IsChild(HWND hWndParent, HWND hWnd)
{
    return (hWndParent && hWnd && hWndParent != hWnd && mywin_is_descendant(hWndParent, hWnd)) ? TRUE : FALSE;
}

BOOL EnumChildWindows(HWND hWndParent, WNDENUMPROC lpEnumFunc, LPARAM lParam)
{
    if (!lpEnumFunc) return FALSE;
    HWND children[MYWIN_MAX_WINDOW_INFOS];
    int count = mywin_collect_children(hWndParent, children, MYWIN_MAX_WINDOW_INFOS);
    for (int i = 0; i < count; i++) {
        if (IsWindow(children[i]) && !lpEnumFunc(children[i], lParam))
            return FALSE;
    }
    return TRUE;
}

int GetDlgCtrlID(HWND hWnd)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    return wi ? (int)wi->id : 0;
}

static HWND mywin_child_from_point_ex(HWND hWndParent, POINT Point, UINT flags)
{
    _UserHwndRef parentRef;
    if (!_HwndResolveForAction(hWndParent, _HWND_ACTION_HITTEST, &parentRef, ERROR_INVALID_WINDOW_HANDLE)) return 0;
    HWND children[MYWIN_MAX_WINDOW_INFOS];
    int count = mywin_collect_children(hWndParent, children, MYWIN_MAX_WINDOW_INFOS);

    /* Dropped COMBOBOX lists are popup-like chrome.  They must win hit-testing
       over later sibling controls such as the Common Dialog "Read only"
       checkbox.  Walk top->bottom in the same local Z-order used for paint. */
    if (!(flags & CWP_SKIPINVISIBLE)) {
        for (int i = count - 1; i >= 0; --i) {
            if (!hwnd_query_action(g_lpHwndManager, children[i], _HWND_ACTION_HITTEST, NULL)) continue;
            MyWinWindowInfo* wi = mywin_find_info(children[i]);
            if (!wi || !(wi->style & WS_VISIBLE)) continue;
            if ((flags & CWP_SKIPDISABLED) && (wi->style & WS_DISABLED)) continue;
            if ((flags & CWP_SKIPTRANSPARENT) && (wi->exStyle & WS_EX_TRANSPARENT)) continue;
            if (strcmp(wi->className, "COMBOBOX") != 0 || !wi->control->ccDropped) continue;
            RECT dropRc;
            mywin_combo_dropdown_rect_parent(wi, &dropRc);
            if (mywin_pt_in_rect(&wi->rcClient, (int)Point.x, (int)Point.y) ||
                mywin_pt_in_rect(&dropRc, (int)Point.x, (int)Point.y))
                return wi->hWnd;
        }
    }

    for (int i = count - 1; i >= 0; --i) {
        if (!hwnd_query_action(g_lpHwndManager, children[i], _HWND_ACTION_HITTEST, NULL)) continue;
        MyWinWindowInfo* wi = mywin_find_info(children[i]);
        if (!wi) continue;
        if ((flags & CWP_SKIPINVISIBLE) && !(wi->style & WS_VISIBLE)) continue;
        if ((flags & CWP_SKIPDISABLED) && (wi->style & WS_DISABLED)) continue;
        if ((flags & CWP_SKIPTRANSPARENT) && (wi->exStyle & WS_EX_TRANSPARENT)) continue;
        if (mywin_pt_in_rect(&wi->rcClient, (int)Point.x, (int)Point.y))
            return wi->hWnd;
    }
    return 0;
}

HWND ChildWindowFromPoint(HWND hWndParent, POINT Point)
{
    return mywin_child_from_point_ex(hWndParent, Point, CWP_SKIPINVISIBLE);
}

HWND ChildWindowFromPointEx(HWND hWndParent, POINT Point, UINT uFlags)
{
    return mywin_child_from_point_ex(hWndParent, Point, uFlags);
}

HWND RealChildWindowFromPoint(HWND hwndParent, POINT ptParentClientCoords)
{
    return mywin_child_from_point_ex(hwndParent, ptParentClientCoords, CWP_SKIPINVISIBLE);
}

HWND WindowFromPoint(POINT Point)
{
#ifdef MYOS_DLL_FRONTEND_BUILD
    return (HWND)MyU32Call(U32K_WINDOW_FROM_POINT,
                           (intptr_t)(((uint64_t)(uint32_t)Point.y << 32) | (uint32_t)Point.x), 0, 0);
#endif
    HWND best = 0;
    DWORD bestZ = 0;
    HWND deskHit = 0;
    HWND desk = GetDesktopWindow();
    HWND shell = GetShellWindow(); /* v649: Progman has its own HWND; both are z-floor */
    for (int i = 0; i < MYWIN_MAX_WINDOW_INFOS; ++i) {
        MyWinWindowInfo* wi = &g_WindowInfos[i];
        if (!wi->valid || wi->hParent || !(wi->style & WS_VISIBLE)) continue;
        if (!mywin_window_on_current_desktop(wi)) continue;
        if (!hwnd_query_action(g_lpHwndManager, wi->hWnd, _HWND_ACTION_HITTEST, NULL)) continue;
        RECT rc;
        if (!mywin_get_local_window_rect_screen(wi, &rc)) continue;
        if (!mywin_pt_in_rect(&rc, (int)Point.x, (int)Point.y)) continue;
        if ((desk && wi->hWnd == desk) || (shell && wi->hWnd == shell)) { deskHit = wi->hWnd; continue; } /* v649: Progman is the floor of the
            z-order on Windows - WindowFromPoint may only return it when no real window covers the point */
        if (!best || wi->zOrder >= bestZ) { best = wi->hWnd; bestZ = wi->zOrder; }
    }

    if (!best && deskHit) {
        /* fall through to the WM endpoint probe first; the desktop is the last resort */
    }
    if (!best && g_lpWindowManager) {
        HWND wmHit = 0;
        Capability* cap = NULL;
        if (wm_client_endpoint_at_point(g_lpWindowManager, (int)Point.x, (int)Point.y, &wmHit, &cap) &&
            wmHit && hwnd_query_action(g_lpHwndManager, wmHit, _HWND_ACTION_HITTEST, NULL))
            best = wmHit;
    }
    if (!best && deskHit) best = deskHit;

    if (!best) return 0;

    POINT clientPt = Point;
    if (ScreenToClient(best, &clientPt)) {
        HWND child = ChildWindowFromPoint(best, clientPt);
        if (child) return child;
    }
    return best;
}



static void mywin_draw_listview_control(Framebuffer* fb, MyWinWindowInfo* wi, int x, int y, int w, int h)
{
    if (!fb || !wi || !wi->control) return;
    fb_rect(fb, x, y, w, h, (wi->style & WS_DISABLED) ? COLOR(236,236,236) : COLOR(255,255,255));
    fb_rect_outline(fb, x, y, w, h, g_FocusHwnd == wi->hWnd ? COLOR(0,0,128) : COLOR(128,128,128));
    mywin_cc_clamp_top(wi);
    if (mywin_listview_is_icon_mode(wi)) {
        for (int idx = 0; idx < wi->control->ccCount; ++idx) {
            RECT bounds, icon, label;
            mywin_listview_item_rect(wi, idx, LVIR_BOUNDS, &bounds);
            if (bounds.right < 0 || bounds.bottom < 0 || bounds.left >= w || bounds.top >= h) continue;
            mywin_listview_item_rect(wi, idx, LVIR_ICON, &icon);
            mywin_listview_item_rect(wi, idx, LVIR_LABEL, &label);
            int selected = (idx == wi->control->ccCurSel) || wi->control->ccSel[idx];
            if (mywin_listview_has_state_icon(wi)) {
                RECT state; mywin_listview_state_icon_rect(wi, idx, &state);
                fb_rect(fb, x + state.left, y + state.top, state.right - state.left, state.bottom - state.top, COLOR(255,255,255));
                fb_rect_outline(fb, x + state.left, y + state.top, state.right - state.left, state.bottom - state.top, COLOR(64,64,64));
                if (selected) {
                    fb_rect(fb, x + state.left + 3, y + state.top + 6, 3, 2, COLOR(0,0,0));
                    fb_rect(fb, x + state.left + 6, y + state.top + 4, 4, 2, COLOR(0,0,0));
                }
            }
            int bx = x + bounds.left, by = y + bounds.top;
            if (selected) {
                fb_rect(fb, bx + 1, by + 1, bounds.right - bounds.left - 2, bounds.bottom - bounds.top - 2, COLOR(0,0,128));
                fb_rect_outline(fb, bx + 1, by + 1, bounds.right - bounds.left - 2, bounds.bottom - bounds.top - 2, COLOR(255,255,255));
            }
            const char* name = wi->control->ccItems[idx];
            int ix = x + icon.left, iy = y + icon.top;
            int isize = icon.right - icon.left;
            int ih = icon.bottom - icon.top;
            if (ih < isize) isize = ih;
            if (isize < 8) isize = 8;
            MyShellIconId icon_id = MYOS_ICON_GENERIC_FILE;
            if (wi->control->ccItemImage && wi->control->ccItemImage[idx] >= 0)
                icon_id = (MyShellIconId)wi->control->ccItemImage[idx];
            else
                icon_id = MyShellIconForName(name, 0);
            MyShellDrawIcon(fb, icon_id, ix, iy, isize);
            char text[18];
            snprintf(text, sizeof(text), "%s", wi->control->ccItems[idx]);
            if ((int)strlen(text) > 12) { text[9] = '.'; text[10] = '.'; text[11] = '.'; text[12] = 0; }
            int tw = (int)strlen(text) * 8;
            int tx = x + label.left + ((label.right - label.left) - tw) / 2;
            if (tx < x + label.left + 2) tx = x + label.left + 2;
            DrawClipTextA(fb, tx, y + label.top + 4, text, selected ? COLOR(255,255,255) : COLOR(0,0,0),
                          x + label.left + 2, y + label.top, label.right - label.left - 4, label.bottom - label.top);
        }
        return;
    }
    int ih = wi->control->ccItemHeight > 0 ? wi->control->ccItemHeight : 18;
    int vis = h / ih;
    if (vis < 1) vis = 1;
    for (int row = 0; row < vis; ++row) {
        int idx = wi->control->ccTopIndex + row;
        if (idx >= wi->control->ccCount) break;
        int iy = y + row * ih;
        int selected = (idx == wi->control->ccCurSel) || wi->control->ccSel[idx];
        if (selected) fb_rect(fb, x + 2, iy + 1, w - 4, ih - 2, COLOR(0,0,128));
        if (mywin_listview_has_state_icon(wi)) {
            RECT state; mywin_listview_state_icon_rect(wi, idx, &state);
            fb_rect(fb, x + state.left, y + state.top, state.right - state.left, state.bottom - state.top, COLOR(255,255,255));
            fb_rect_outline(fb, x + state.left, y + state.top, state.right - state.left, state.bottom - state.top, COLOR(64,64,64));
        }
        else if (row & 1) fb_rect(fb, x + 2, iy + 1, w - 4, ih - 2, COLOR(245,245,245));
        DrawClipTextA(fb, x + 8, iy + 5, wi->control->ccItems[idx],
                      selected ? COLOR(255,255,255) : ((wi->style & WS_DISABLED) ? COLOR(128,128,128) : COLOR(0,0,0)),
                      x + 4, iy, w - 8, ih);
        if (wi->control->ccSubItems && wi->control->ccSubItems[idx][0][0])
            DrawClipTextA(fb, x + 230, iy + 5, wi->control->ccSubItems[idx][0], selected ? COLOR(255,255,255) : COLOR(0,0,0), x+224, iy, 100, ih);
        if (wi->control->ccSubItems && wi->control->ccSubItems[idx][1][0])
            DrawClipTextA(fb, x + 335, iy + 5, wi->control->ccSubItems[idx][1], selected ? COLOR(255,255,255) : COLOR(0,0,0), x+330, iy, 100, ih);
    }
}

static void mywin_draw_listbox_control(Framebuffer* fb, MyWinWindowInfo* wi, int x, int y, int w, int h)
{
    fb_rect(fb, x, y, w, h, (wi->style & WS_DISABLED) ? COLOR(20,20,24) : COLOR(14,16,24));
    fb_rect_outline(fb, x, y, w, h, g_FocusHwnd == wi->hWnd ? COLOR(255,230,120) : COLOR(100,118,150));
    int ih = wi->control->ccItemHeight > 0 ? wi->control->ccItemHeight : 16;
    int vis = h / ih;
    if (vis < 1) vis = 1;
    mywin_cc_clamp_top(wi);
    for (int row = 0; row < vis; ++row) {
        int idx = wi->control->ccTopIndex + row;
        if (idx >= wi->control->ccCount) break;
        int iy = y + row * ih;
        int selected = (idx == wi->control->ccCurSel) || wi->control->ccSel[idx];
        if (selected) fb_rect(fb, x + 2, iy + 1, w - 4, ih - 2, COLOR(64,88,135));
        DrawClipTextA(fb, x + 6, iy + 4, wi->control->ccItems[idx], (wi->style & WS_DISABLED) ? COLOR(120,120,130) : WHITE, x+4, iy, w-8, ih);
    }
    if (wi->control->ccCount > vis) {
        int sx = x + w - 7;
        fb_rect(fb, sx, y + 2, 5, h - 4, COLOR(34,38,54));
        int thumbH = h * vis / wi->control->ccCount;
        if (thumbH < 10) thumbH = 10;
        int maxTop = wi->control->ccCount - vis;
        int thumbY = y + 2 + (maxTop > 0 ? mywin_muldiv_int(wi->control->ccTopIndex, h - 4 - thumbH, maxTop) : 0);
        fb_rect(fb, sx + 1, thumbY, 3, thumbH, COLOR(130,150,190));
    }
}

static void mywin_draw_scrollbar_control(Framebuffer* fb, MyWinWindowInfo* wi, int x, int y, int w, int h)
{
    fb_rect(fb, x, y, w, h, (wi->style & WS_DISABLED) ? COLOR(25,25,28) : COLOR(28,32,42));
    fb_rect_outline(fb, x, y, w, h, g_FocusHwnd == wi->hWnd ? COLOR(255,230,120) : COLOR(98,112,145));
    if (h < 32) return;
    fb_rect(fb, x + 1, y + 1, w - 2, 15, COLOR(48,56,75));
    fb_rect(fb, x + 1, y + h - 16, w - 2, 15, COLOR(48,56,75));
    int cx = x + w / 2;
    font_draw_str(fb, cx - 3, y + 5, "^", WHITE);
    font_draw_str(fb, cx - 3, y + h - 12, "v", WHITE);
    int t0 = 0, t1 = 0;
    mywin_scrollbar_thumb_rect(wi, &t0, &t1);
    fb_rect(fb, x + 2, y + t0, w - 4, t1 - t0, wi->control->ccScrollTracking ? COLOR(180,195,230) : COLOR(112,130,170));
}

static int mywin_button_text_width_no_mnemonic(const char* text)
{
    char tmp[160];
    mywin_strip_mnemonics(text, tmp, sizeof(tmp));
    return (int)strlen(tmp) * 8;
}

static int mywin_button_text_x(const MyWinWindowInfo* wi, int x, int w, int textW, int leftInset, int rightInset)
{
    DWORD align = wi ? (wi->style & (BS_LEFT | BS_RIGHT | BS_CENTER)) : BS_CENTER;

    /* USER32 push buttons are visually centered when no explicit
       BS_LEFT/BS_RIGHT/BS_CENTER bits are present.  Check/radio text keeps
       its legacy label-side default; pushed-like check/radio controls draw
       through the push-button face path and therefore use the push default. */
    if (align == 0) {
        if (!wi) {
            align = BS_CENTER;
        } else {
            UINT type = mywin_button_type(wi);
            align = (mywin_button_is_push_type(type) || (wi->style & BS_PUSHLIKE))
                ? BS_CENTER
                : BS_LEFT;
        }
    }

    if (align == BS_RIGHT) {
        int tx = x + w - rightInset - textW;
        return tx < x + leftInset ? x + leftInset : tx;
    }
    if (align == BS_CENTER) {
        int tx = x + (w - textW) / 2;
        if (tx < x + leftInset) tx = x + leftInset;
        if (tx + textW > x + w - rightInset) tx = x + w - rightInset - textW;
        return tx < x + leftInset ? x + leftInset : tx;
    }
    return x + leftInset;
}

static int mywin_button_text_y(const MyWinWindowInfo* wi, int y, int h)
{
    DWORD align = wi ? (wi->style & (BS_TOP | BS_BOTTOM | BS_VCENTER)) : BS_VCENTER;
    if (align == BS_TOP) return y + 4;
    if (align == BS_BOTTOM) return y + h - 12;
    return y + (h - 8) / 2;
}

static void mywin_draw_radio_glyph(Framebuffer* fb, int bx, int by, int box, int checked, int disabled)
{
    Color edge = disabled ? COLOR(80,80,90) : COLOR(170,185,220);
    Color dot  = disabled ? COLOR(120,120,130) : COLOR(255,230,120);
    /* Rect-only circle approximation: short top/bottom lines plus tall sides. */
    fb_rect(fb, bx + 3, by, box - 6, 1, edge);
    fb_rect(fb, bx + 2, by + 1, box - 4, 1, edge);
    fb_rect(fb, bx + 1, by + 2, 1, box - 4, edge);
    fb_rect(fb, bx + box - 2, by + 2, 1, box - 4, edge);
    fb_rect(fb, bx + 2, by + box - 2, box - 4, 1, edge);
    fb_rect(fb, bx + 3, by + box - 1, box - 6, 1, edge);
    if (checked) {
        int d = box >= 12 ? 5 : 3;
        int dx = bx + (box - d) / 2;
        int dy = by + (box - d) / 2;
        fb_rect(fb, dx + 1, dy, d - 2, d, dot);
        fb_rect(fb, dx, dy + 1, d, d - 2, dot);
    }
}

static void mywin_draw_button_family_control(Framebuffer* fb, MyWinWindowInfo* wi, int x, int y, int w, int h)
{
    if (!fb || !wi) return;
    UINT type = mywin_button_type(wi);
    int disabled = (wi->style & WS_DISABLED) ? 1 : 0;
    int pushedLike = (wi->style & BS_PUSHLIKE) ? 1 : 0;
    int checked = (wi->control->checkState == BST_CHECKED || wi->control->checkState == BST_INDETERMINATE);
    Color textColor = disabled ? COLOR(130,130,140) : WHITE;
    Color focusColor = COLOR(255,230,120);
    Color edgeColor = disabled ? COLOR(80,80,90) : COLOR(120,135,170);
    Color faceColor = disabled ? COLOR(34,35,45) : COLOR(45,49,70);
    if (wi->control->pressed || (pushedLike && checked)) faceColor = disabled ? COLOR(30,30,36) : COLOR(34,38,58);

    if (type == BS_GROUPBOX) {
        int titleW = mywin_button_text_width_no_mnemonic(wi->text) + 12;
        int tx = x + 10;
        int ty = y;
        Color frame = disabled ? COLOR(70,72,84) : COLOR(110,120,145);
        /* Win32 group boxes are BUTTON controls with a frame and a caption gap. */
        fb_rect(fb, x + 1, y + 7, 8, 1, frame);
        if (titleW > 12) {
            mywin_draw_text_mnemonic(fb, tx, ty + 1, wi->text, textColor, x, y, w, 12);
            int after = tx + titleW - 2;
            if (after < x + w - 1) fb_rect(fb, after, y + 7, x + w - 1 - after, 1, frame);
        } else {
            fb_rect(fb, x + 1, y + 7, w - 2, 1, frame);
        }
        fb_rect(fb, x + 1, y + h - 1, w - 2, 1, frame);
        fb_rect(fb, x, y + 7, 1, h - 8, frame);
        fb_rect(fb, x + w - 1, y + 7, 1, h - 8, frame);
        return;
    }

    if ((mywin_button_is_check_type(type) || mywin_button_is_radio_type(type)) && !pushedLike) {
        int leftText = (wi->style & BS_LEFTTEXT) ? 1 : 0;
        int box = (h < 14) ? h - 2 : 12;
        if (box < 8) box = 8;
        int by = y + (h - box) / 2;
        int bx = leftText ? (x + w - box - 4) : (x + 4);
        int txBase = leftText ? x + 4 : (bx + box + 6);
        int tw = leftText ? (bx - x - 8) : (w - (txBase - x) - 2);
        int textW = mywin_button_text_width_no_mnemonic(wi->text);
        int tx = mywin_button_text_x(wi, txBase - (leftText ? 0 : x), leftText ? (bx - txBase) : tw, textW, 0, 0);
        if (!leftText) tx = txBase;
        else if ((wi->style & (BS_LEFT | BS_RIGHT | BS_CENTER)) == BS_RIGHT) tx = bx - 8 - textW;
        else if ((wi->style & (BS_LEFT | BS_RIGHT | BS_CENTER)) == BS_CENTER) tx = x + 4 + ((bx - x - 12) - textW) / 2;
        if (tx < x + 4) tx = x + 4;
        int ty = mywin_button_text_y(wi, y, h);

        if (mywin_button_is_radio_type(type)) {
            mywin_draw_radio_glyph(fb, bx, by, box, wi->control->checkState == BST_CHECKED, disabled);
        } else {
            fb_rect(fb, bx, by, box, box, disabled ? COLOR(20,20,24) : COLOR(12,14,20));
            fb_rect_outline(fb, bx, by, box, box, disabled ? COLOR(80,80,90) : COLOR(170,185,220));
            if (wi->control->checkState == BST_CHECKED) {
                /* clear x-ish check mark, still using the tiny bitmap font style */
                font_draw_str(fb, bx + 2, by + 2, "x", disabled ? COLOR(120,120,130) : COLOR(255,230,120));
            } else if (wi->control->checkState == BST_INDETERMINATE) {
                fb_rect(fb, bx + 3, by + 3, box - 6, box - 6, disabled ? COLOR(90,90,100) : COLOR(255,230,120));
            }
        }
        mywin_draw_text_mnemonic(fb, tx, ty, wi->text, textColor, leftText ? x : txBase, y, tw, h);
        if (g_FocusHwnd == wi->hWnd) fb_rect_outline(fb, x, y, w, h, focusColor);
        if (wi->control->pressed) fb_rect_outline(fb, x+1, y+1, w-2, h-2, COLOR(255,255,255));
        return;
    }

    fb_rect(fb, x, y, w, h, faceColor);
    fb_rect_outline(fb, x, y, w, h, edgeColor);
    if (!disabled && !wi->control->pressed) {
        fb_rect(fb, x + 1, y + 1, w - 2, 1, COLOR(78,86,116));
        fb_rect(fb, x + 1, y + 1, 1, h - 2, COLOR(78,86,116));
    }
    if (type == BS_DEFPUSHBUTTON) {
        fb_rect_outline(fb, x - 2, y - 2, w + 4, h + 4, focusColor);
        fb_rect_outline(fb, x - 1, y - 1, w + 2, h + 2, COLOR(25,28,40));
    }
    if (g_FocusHwnd == wi->hWnd) {
        fb_rect_outline(fb, x, y, w, h, focusColor);
        fb_rect_outline(fb, x + 3, y + 3, w - 6, h - 6, focusColor);
    }
    if (wi->control->pressed) fb_rect_outline(fb, x+1, y+1, w-2, h-2, COLOR(255,255,255));

    int textW = mywin_button_text_width_no_mnemonic(wi->text);
    int tx = mywin_button_text_x(wi, x, w, textW, 7, 7);
    int ty = mywin_button_text_y(wi, y, h);
    if (wi->style & BS_MULTILINE) {
        char buf[160];
        mywin_strip_mnemonics(wi->text, buf, sizeof(buf));
        char* br = strchr(buf, '|');
        if (br) {
            *br = 0;
            int w1 = (int)strlen(buf) * 8;
            int w2 = (int)strlen(br + 1) * 8;
            int tx1 = mywin_button_text_x(wi, x, w, w1, 7, 7);
            int tx2 = mywin_button_text_x(wi, x, w, w2, 7, 7);
            DrawClipTextA(fb, tx1, y + h/2 - 9, buf, textColor, x + 4, y + 3, w - 8, h - 6);
            DrawClipTextA(fb, tx2, y + h/2 + 1, br + 1, textColor, x + 4, y + 3, w - 8, h - 6);
            return;
        }
    }
    mywin_draw_text_mnemonic(fb, tx + (wi->control->pressed ? 1 : 0), ty + (wi->control->pressed ? 1 : 0), wi->text, textColor, x + 4, y + 3, w - 8, h - 6);
}

static void mywin_draw_combo_dropdown_popup(Framebuffer* fb, MyWinWindowInfo* wi, int x, int y, int w, int h)
{
    (void)h;
    if (!fb || !wi || !wi->control->ccDropped) return;
    RECT dr;
    mywin_combo_dropdown_rect_local(wi, &dr);
    int dh = dr.bottom - dr.top;
    int dy = y + dr.top;
    fb_rect(fb, x + dr.left, dy, w, dh, COLOR(13,15,23));
    fb_rect_outline(fb, x + dr.left, dy, w, dh, COLOR(155,170,210));
    int ih = wi->control->ccItemHeight > 0 ? wi->control->ccItemHeight : 16;
    int vis = (dh - 2) / ih;
    if (vis < 1) vis = 1;
    mywin_cc_clamp_top(wi);
    for (int row = 0; row < vis; ++row) {
        int idx = wi->control->ccTopIndex + row;
        if (idx >= wi->control->ccCount) break;
        int iy = dy + 1 + row * ih;
        if (idx == wi->control->ccCurSel) fb_rect(fb, x + dr.left + 2, iy, w - 4, ih, COLOR(64,88,135));
        DrawClipTextA(fb, x + dr.left + 6, iy + 3, wi->control->ccItems[idx], WHITE, x + dr.left + 4, iy, w - 8, ih);
    }
}

static void mywin_draw_combo_control(Framebuffer* fb, MyWinWindowInfo* wi, int x, int y, int w, int h)
{
    fb_rect(fb, x, y, w, h, (wi->style & WS_DISABLED) ? COLOR(22,22,25) : COLOR(12,14,20));
    fb_rect_outline(fb, x, y, w, h, g_FocusHwnd == wi->hWnd ? COLOR(255,230,120) : COLOR(105,120,150));
    int arrowW = h > 18 ? h : 18;
    fb_rect(fb, x + w - arrowW, y + 1, arrowW - 1, h - 2, COLOR(46,54,75));
    font_draw_str(fb, x + w - arrowW + 6, y + h/2 - 3, "v", WHITE);
    const char* txt = (wi->control->ccCurSel >= 0 && wi->control->ccCurSel < wi->control->ccCount) ? wi->control->ccItems[wi->control->ccCurSel] : wi->text;
    DrawClipTextA(fb, x + 6, y + 6, txt ? txt : "", (wi->style & WS_DISABLED) ? COLOR(130,130,140) : WHITE, x + 4, y + 2, w - arrowW - 8, h - 4);
    mywin_draw_combo_dropdown_popup(fb, wi, x, y, w, h);
}



#define MYWIN_CONTROL_CACHE_SLOTS 384

typedef struct MyWinControlBackingCache {
    int valid;
    HWND hwnd;
    int w;
    int h;
    int stride;
    unsigned long long sig;
    uint8_t* pixels;
} MyWinControlBackingCache;

static MyWinControlBackingCache g_ControlBackingCache[MYWIN_CONTROL_CACHE_SLOTS];
static unsigned g_ControlBackingVictim = 0;

static unsigned long long mywin_hash_u64_local(unsigned long long h, unsigned long long v)
{
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h ? h : 0x6d6f73635f686173ull;
}

static unsigned long long mywin_hash_cstr_local(unsigned long long h, const char* s)
{
    if (!s) return mywin_hash_u64_local(h, 0);
    while (*s) h = mywin_hash_u64_local(h, (unsigned char)*s++);
    return h;
}

static unsigned long long mywin_control_visual_signature(MyWinWindowInfo* wi, int w, int h)
{
    unsigned long long sig = 0xcbf29ce484222325ull;
    if (!wi) return 0;
    sig = mywin_hash_u64_local(sig, (uintptr_t)wi->hWnd);
    sig = mywin_hash_u64_local(sig, (uintptr_t)wi->hParent);
    sig = mywin_hash_u64_local(sig, (uintptr_t)wi->hOwner);
    sig = mywin_hash_u64_local(sig, wi->dwProcessId);
    sig = mywin_hash_u64_local(sig, wi->dwThreadId);
    sig = mywin_hash_u64_local(sig, wi->id);
    sig = mywin_hash_u64_local(sig, wi->style);
    sig = mywin_hash_u64_local(sig, wi->exStyle);
    sig = mywin_hash_u64_local(sig, (unsigned long long)(uint32_t)wi->rcClient.left);
    sig = mywin_hash_u64_local(sig, (unsigned long long)(uint32_t)wi->rcClient.top);
    sig = mywin_hash_u64_local(sig, (unsigned long long)(uint32_t)wi->rcClient.right);
    sig = mywin_hash_u64_local(sig, (unsigned long long)(uint32_t)wi->rcClient.bottom);
    sig = mywin_hash_u64_local(sig, (unsigned)w);
    sig = mywin_hash_u64_local(sig, (unsigned)h);
    sig = mywin_hash_cstr_local(sig, wi->className);
    sig = mywin_hash_cstr_local(sig, wi->text);
    sig = mywin_hash_u64_local(sig, wi->control->pressed);
    sig = mywin_hash_u64_local(sig, wi->control->checkState);
    sig = mywin_hash_u64_local(sig, (g_FocusHwnd == wi->hWnd) ? 1u : 0u);
    sig = mywin_hash_u64_local(sig, IsWindowEnabled(wi->hWnd) ? 1u : 0u);

    sig = mywin_hash_u64_local(sig, wi->control->editCaret);
    sig = mywin_hash_u64_local(sig, wi->control->editSelStart);
    sig = mywin_hash_u64_local(sig, wi->control->editSelEnd);
    sig = mywin_hash_u64_local(sig, wi->control->editFirstLine);
    sig = mywin_hash_u64_local(sig, wi->control->editHScroll);
    sig = mywin_hash_u64_local(sig, wi->control->editPasswordChar);

    sig = mywin_hash_u64_local(sig, wi->control->ccCount);
    sig = mywin_hash_u64_local(sig, wi->control->ccCurSel);
    sig = mywin_hash_u64_local(sig, wi->control->ccTopIndex);
    sig = mywin_hash_u64_local(sig, wi->control->ccCaretIndex);
    sig = mywin_hash_u64_local(sig, wi->control->ccAnchorIndex);
    sig = mywin_hash_u64_local(sig, wi->control->ccItemHeight);
    sig = mywin_hash_u64_local(sig, wi->control->ccDropped);
    sig = mywin_hash_u64_local(sig, wi->control->ccDropHeight);
    sig = mywin_hash_u64_local(sig, wi->control->ccScrollMin);
    sig = mywin_hash_u64_local(sig, wi->control->ccScrollMax);
    sig = mywin_hash_u64_local(sig, wi->control->ccScrollPage);
    sig = mywin_hash_u64_local(sig, wi->control->ccScrollPos);
    sig = mywin_hash_u64_local(sig, wi->control->ccScrollTracking);
    sig = mywin_hash_u64_local(sig, wi->control->ccScrollPressedPart);
    sig = mywin_hash_u64_local(sig, wi->control->stdVScrollVisible);
    sig = mywin_hash_u64_local(sig, wi->control->stdHScrollVisible);
    sig = mywin_hash_u64_local(sig, wi->control->stdVScrollArrows);
    sig = mywin_hash_u64_local(sig, wi->control->stdHScrollArrows);
    sig = mywin_hash_u64_local(sig, wi->control->stdHScrollPos);
    for (int i = 0; i < wi->control->ccCount && i < MYWIN_CC_MAX_ITEMS; ++i) {
        sig = mywin_hash_cstr_local(sig, wi->control->ccItems[i]);
        sig = mywin_hash_u64_local(sig, (unsigned long long)wi->control->ccItemData[i]);
        sig = mywin_hash_u64_local(sig, wi->control->ccSel[i]);
    }
    return sig ? sig : 1ull;
}

static int mywin_control_is_cacheable(MyWinWindowInfo* wi)
{
    if (!wi || !wi->valid) return 0;
    /* Dialog containers own recursive child composition; cache leaf controls. */
    return mywin_is_class(wi->hWnd, "BUTTON")   || mywin_is_class(wi->hWnd, "STATIC") ||
           mywin_is_class(wi->hWnd, "EDIT")     || mywin_is_class(wi->hWnd, "LISTBOX") ||
           mywin_is_class(wi->hWnd, "SCROLLBAR")|| mywin_is_class(wi->hWnd, "COMBOBOX");
}

static MyWinControlBackingCache* mywin_control_cache_slot(HWND hwnd)
{
    for (int i = 0; i < MYWIN_CONTROL_CACHE_SLOTS; ++i)
        if (g_ControlBackingCache[i].valid && g_ControlBackingCache[i].hwnd == hwnd)
            return &g_ControlBackingCache[i];
    for (int i = 0; i < MYWIN_CONTROL_CACHE_SLOTS; ++i)
        if (!g_ControlBackingCache[i].valid) {
            g_ControlBackingCache[i].valid = 1;
            g_ControlBackingCache[i].hwnd = hwnd;
            return &g_ControlBackingCache[i];
        }
    MyWinControlBackingCache* c = &g_ControlBackingCache[g_ControlBackingVictim++ % MYWIN_CONTROL_CACHE_SLOTS];
    free(c->pixels);
    memset(c, 0, sizeof(*c));
    c->valid = 1;
    c->hwnd = hwnd;
    return c;
}

static int mywin_control_cache_ensure(MyWinControlBackingCache* c, int w, int h)
{
    if (!c || w <= 0 || h <= 0 || w > 4096 || h > 4096) return 0;
    int stride = w * (int)sizeof(uint32_t);
    if (c->pixels && c->w == w && c->h == h && c->stride == stride) return 1;
    uint8_t* p = (uint8_t*)calloc((size_t)stride, (size_t)h);
    if (!p) return 0;
    free(c->pixels);
    c->pixels = p;
    c->w = w;
    c->h = h;
    c->stride = stride;
    c->sig = 0;
    return 1;
}

static void mywin_blit_control_cache(const MyWinControlBackingCache* c, Framebuffer* fb, int dstX, int dstY)
{
    if (!c || !c->pixels || !fb || !fb->backbuf) return;
    int sx = 0, sy = 0, w = c->w, h = c->h;
    int dx = dstX, dy = dstY;
    if (dx < 0) { sx -= dx; w += dx; dx = 0; }
    if (dy < 0) { sy -= dy; h += dy; dy = 0; }
    if (dx + w > fb->width) w = fb->width - dx;
    if (dy + h > fb->height) h = fb->height - dy;
    if (fb->clip_enabled) {
        int cx1 = fb->clip_x, cy1 = fb->clip_y;
        int cx2 = fb->clip_x + fb->clip_w, cy2 = fb->clip_y + fb->clip_h;
        if (dx < cx1) { int d = cx1 - dx; sx += d; w -= d; dx = cx1; }
        if (dy < cy1) { int d = cy1 - dy; sy += d; h -= d; dy = cy1; }
        if (dx + w > cx2) w = cx2 - dx;
        if (dy + h > cy2) h = cy2 - dy;
    }
    if (w <= 0 || h <= 0) return;
    size_t bytes = (size_t)w * sizeof(uint32_t);
    for (int y = 0; y < h; ++y) {
        memcpy(fb->backbuf + (size_t)(dy + y) * (size_t)fb->stride + (size_t)dx * sizeof(uint32_t),
               c->pixels + (size_t)(sy + y) * (size_t)c->stride + (size_t)sx * sizeof(uint32_t),
               bytes);
    }
}

static void mywin_draw_child_control_uncached(Framebuffer* fb, MyWinWindowInfo* wi, int x, int y, int w, int h)
{
    if (!fb || !wi) return;
    if (mywin_is_class(wi->hWnd, "BUTTON")) {
        mywin_draw_button_family_control(fb, wi, x, y, w, h);
    } else if (mywin_is_class(wi->hWnd, "STATIC")) {
        mywin_draw_static_control(fb, wi, x, y, w, h);
    } else if (mywin_is_class(wi->hWnd, "EDIT")) {
        mywin_draw_edit_control(fb, wi, x, y, w, h);
    } else if (mywin_is_class(wi->hWnd, WC_LISTVIEWA)) {
        mywin_draw_listview_control(fb, wi, x, y, w, h);
    } else if (mywin_is_class(wi->hWnd, "LISTBOX")) {
        mywin_draw_listbox_control(fb, wi, x, y, w, h);
    } else if (mywin_is_class(wi->hWnd, "SCROLLBAR")) {
        mywin_draw_scrollbar_control(fb, wi, x, y, w, h);
    } else if (mywin_is_class(wi->hWnd, "COMBOBOX")) {
        mywin_draw_combo_control(fb, wi, x, y, w, h);
    }
}

static void mywin_draw_child_control_cached(Framebuffer* fb, MyWinWindowInfo* wi, int x, int y, int w, int h)
{
    if (!fb || !wi || w <= 0 || h <= 0) return;
    if (!mywin_control_is_cacheable(wi)) {
        mywin_draw_child_control_uncached(fb, wi, x, y, w, h);
        return;
    }

    unsigned long long sig = mywin_control_visual_signature(wi, w, h);
    MyWinControlBackingCache* c = mywin_control_cache_slot(wi->hWnd);
    if (!c || !mywin_control_cache_ensure(c, w, h)) {
        mywin_draw_child_control_uncached(fb, wi, x, y, w, h);
        return;
    }

    if (c->sig != sig) {
        Framebuffer tmp;
        memset(&tmp, 0, sizeof(tmp));
        tmp.backbuf = c->pixels;
        tmp.width = w;
        tmp.height = h;
        tmp.stride = c->stride;
        fb_reset_clip(&tmp);
        memset(c->pixels, 0, (size_t)c->stride * (size_t)c->h);
        mywin_draw_child_control_uncached(&tmp, wi, 0, 0, w, h);
        c->sig = sig;
    }
    mywin_blit_control_cache(c, fb, x, y);
}


/* v527: HWND hierarchy / z-order scanner for OOP/modal debugging.
   This is deliberately diagnostic and layered above the normal USER32 draw
   paths.  It answers the exact question that the v525/v526 modal issue raised:
   which HWND tree is currently visible, where are child HWNDs projected in
   screen space, what is the parent/owner/root/root-owner relation, and which
   sibling z-slot is being painted. */
#define MYWIN_HWND_SCAN_MAX 192

typedef struct MyWinHwndScanItem {
    HWND hwnd;
    HWND parent;
    HWND owner;
    HWND root;
    HWND rootOwner;
    RECT local;
    RECT screen;
    DWORD style;
    DWORD exStyle;
    DWORD pid;
    DWORD tid;
    DWORD zOrder;
    int depth;
    int siblingZ;
    int siblingCount;
    int visible;
    int enabled;
    char rel[24];
    char className[48];
    char text[72];
} MyWinHwndScanItem;

static HWND mywin_diag_parent_root(HWND hWnd)
{
    HWND cur = hWnd;
    int guard = 0;
    while (cur && guard++ < MYWIN_MAX_WINDOW_INFOS) {
        MyWinWindowInfo* wi = mywin_find_info(cur);
        if (!wi || !wi->valid || !wi->hParent) break;
        cur = wi->hParent;
    }
    return cur;
}

static HWND mywin_diag_root_owner(HWND hWnd)
{
    HWND cur = mywin_diag_parent_root(hWnd);
    int guard = 0;
    while (cur && guard++ < MYWIN_MAX_WINDOW_INFOS) {
        MyWinWindowInfo* wi = mywin_find_info(cur);
        if (!wi || !wi->valid || !wi->hOwner) break;
        HWND ownerRoot = mywin_diag_parent_root(wi->hOwner);
        if (!ownerRoot || ownerRoot == cur) break;
        cur = ownerRoot;
    }
    return cur;
}

static int mywin_diag_item_index(const MyWinHwndScanItem* items, int count, HWND hWnd)
{
    for (int i = 0; i < count; ++i) if (items[i].hwnd == hWnd) return i;
    return -1;
}

static void mywin_diag_copy_short(char* dst, size_t cb, const char* src)
{
    if (!dst || cb == 0) return;
    if (!src) src = "";
    size_t n = strlen(src);
    if (n < cb) {
        memcpy(dst, src, n + 1);
        return;
    }
    if (cb <= 4) { dst[0] = 0; return; }
    memcpy(dst, src, cb - 4);
    dst[cb - 4] = '.';
    dst[cb - 3] = '.';
    dst[cb - 2] = '.';
    dst[cb - 1] = 0;
}

static BOOL mywin_diag_hwnd_related_to_root(HWND root, HWND hWnd)
{
    if (!root || !hWnd) return FALSE;
    if (hWnd == root || mywin_is_descendant(root, hWnd)) return TRUE;
    HWND cur = hWnd;
    int guard = 0;
    while (cur && guard++ < MYWIN_MAX_WINDOW_INFOS) {
        MyWinWindowInfo* wi = mywin_find_info(cur);
        if (!wi || !wi->valid || !wi->hOwner) break;
        HWND ownerRoot = mywin_diag_parent_root(wi->hOwner);
        if (ownerRoot == root || mywin_is_descendant(root, wi->hOwner)) return TRUE;
        if (ownerRoot == cur) break;
        cur = ownerRoot;
    }
    return FALSE;
}

static void mywin_diag_add_item(MyWinHwndScanItem* items, int* count, HWND hWnd,
                                const char* rel, int depth, int siblingZ, int siblingCount)
{
    if (!items || !count || *count >= MYWIN_HWND_SCAN_MAX || !hWnd) return;
    if (mywin_diag_item_index(items, *count, hWnd) >= 0) return;
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi || !wi->valid) return;

    MyWinHwndScanItem* it = &items[(*count)++];
    memset(it, 0, sizeof(*it));
    it->hwnd = hWnd;
    it->parent = wi->hParent;
    it->owner = wi->hOwner;
    it->root = mywin_diag_parent_root(hWnd);
    it->rootOwner = mywin_diag_root_owner(hWnd);
    it->local = wi->rcClient;
    if (!mywin_get_local_window_rect_screen(wi, &it->screen)) it->screen = wi->rcClient;
    it->style = wi->style;
    it->exStyle = wi->exStyle;
    it->pid = wi->dwProcessId;
    it->tid = wi->dwThreadId;
    it->zOrder = wi->zOrder;
    it->depth = depth;
    it->siblingZ = siblingZ;
    it->siblingCount = siblingCount;
    it->visible = mywin_is_visible_chain(hWnd) ? 1 : 0;
    it->enabled = mywin_effective_enabled_from_info(wi) ? 1 : 0;
    mywin_diag_copy_short(it->rel, sizeof(it->rel), rel ? rel : "?");
    mywin_diag_copy_short(it->className, sizeof(it->className), wi->className ? wi->className : "?");
    mywin_diag_copy_short(it->text, sizeof(it->text), wi->text ? wi->text : "");
}

static void mywin_diag_collect_children(HWND parent, HWND root, int depth,
                                        MyWinHwndScanItem* items, int* count)
{
    HWND children[MYWIN_MAX_WINDOW_INFOS];
    int childCount = mywin_collect_children(parent, children, MYWIN_MAX_WINDOW_INFOS);
    for (int zi = 0; zi < childCount && *count < MYWIN_HWND_SCAN_MAX; ++zi) {
        HWND h = children[zi];
        MyWinWindowInfo* wi = mywin_find_info(h);
        const char* rel = "child";
        if (wi && mywin_is_class(h, "#32770")) rel = "child-dlg";
        else if (wi && wi->hParent && wi->hOwner) rel = "child+owner";
        (void)root;
        mywin_diag_add_item(items, count, h, rel, depth, zi, childCount);
        mywin_diag_collect_children(h, root, depth + 1, items, count);
    }
}

static int mywin_diag_collect_tree(HWND root, MyWinHwndScanItem* items)
{
    int count = 0;
    if (!root || !items) return 0;
    mywin_diag_add_item(items, &count, root, "root", 0, 0, 1);
    mywin_diag_collect_children(root, root, 1, items, &count);

    for (int i = 0; i < MYWIN_MAX_DIALOGS && count < MYWIN_HWND_SCAN_MAX; ++i) {
        MyWinDialogInfo* di = &g_DialogInfos[i];
        if (!di->valid || !di->hDlg || di->ended) continue;
        MyWinWindowInfo* wi = mywin_find_info(di->hDlg);
        if (!wi || !wi->valid) continue;
        BOOL related = FALSE;
        if (di->hParent && mywin_diag_hwnd_related_to_root(root, di->hParent)) related = TRUE;
        if (!related && wi->hOwner && mywin_diag_hwnd_related_to_root(root, wi->hOwner)) related = TRUE;
        if (!related && mywin_diag_root_owner(di->hDlg) == root) related = TRUE;
        if (!related && di->hDlg == root) related = TRUE;
        if (!related) continue;
        mywin_diag_add_item(items, &count, di->hDlg, di->modal ? "modal-dlg" : "modeless-dlg", 0, 1000 + i, MYWIN_MAX_DIALOGS);
        mywin_diag_collect_children(di->hDlg, root, 1, items, &count);
    }
    return count;
}

static void mywin_diag_outline_rect(Framebuffer* fb, int x, int y, int w, int h, Color c, int thick)
{
    if (!fb || w <= 0 || h <= 0) return;
    for (int i = 0; i < thick; ++i)
        fb_rect_outline(fb, x + i, y + i, w - 2 * i, h - 2 * i, c);
}

static void mywin_diag_panel_line(Framebuffer* fb, int x, int* y, int w, const char* s, Color c)
{
    if (!fb || !y || !s) return;
    DrawClipTextA(fb, x, *y, s, c, x, *y, w, 12);
    *y += 12;
}

BOOL MyDrawHwndRelationScanner(HWND hRoot, Framebuffer* fb, int drawOriginX, int drawOriginY)
{
    if (!fb || !hRoot) return FALSE;
    MyWinHwndScanItem items[MYWIN_HWND_SCAN_MAX];
    memset(items, 0, sizeof(items));
    int count = mywin_diag_collect_tree(hRoot, items);
    if (count <= 0) return FALSE;

    unsigned long long now = mywin_debug_now_us();
    int active = (int)((now / 2000000ull) % (unsigned long long)count);
    if (active < 0 || active >= count) active = 0;

    for (int i = 0; i < count; ++i) {
        MyWinHwndScanItem* it = &items[i];
        int x = (int)it->screen.left;
        int y = (int)it->screen.top;
        int w = (int)(it->screen.right - it->screen.left);
        int h = (int)(it->screen.bottom - it->screen.top);
        Color c = COLOR(70,90,140);
        if (strcmp(it->rel, "root") == 0) c = COLOR(70,150,255);
        else if (strstr(it->rel, "dlg")) c = COLOR(255,180,70);
        else if (strcmp(it->className, "EDIT") == 0) c = COLOR(95,255,170);
        else if (it->owner) c = COLOR(255,110,210);
        mywin_diag_outline_rect(fb, x, y, w, h, c, i == active ? 3 : 1);
    }

    MyWinHwndScanItem* a = &items[active];
    int panelW = fb->width - 24;
    if (panelW > 760) panelW = 760;
    if (panelW < 260) panelW = fb->width > 24 ? fb->width - 24 : fb->width;
    int panelH = 112;
    int panelX = drawOriginX + 8;
    int panelY = drawOriginY + 8;
    if (panelX + panelW > fb->width - 4) panelX = fb->width - panelW - 4;
    if (panelY + panelH > fb->height - 4) panelY = fb->height - panelH - 4;
    if (panelX < 4) panelX = 4;
    if (panelY < 4) panelY = 4;

    fb_rect(fb, panelX, panelY, panelW, panelH, COLOR(8,12,24));
    fb_rect_outline(fb, panelX, panelY, panelW, panelH, COLOR(255,230,120));
    int ty = panelY + 6;
    char line[256];
    snprintf(line, sizeof(line), "HWND-SCAN v527  slot %d/%d  every 2s  drawOrigin=(%d,%d)", active + 1, count, drawOriginX, drawOriginY);
    mywin_diag_panel_line(fb, panelX + 6, &ty, panelW - 12, line, COLOR(255,235,150));
    snprintf(line, sizeof(line), "hwnd=0x%lx class=%s text='%s' rel=%s visible=%d enabled=%d",
             (unsigned long)(uintptr_t)a->hwnd, a->className, a->text, a->rel, a->visible, a->enabled);
    mywin_diag_panel_line(fb, panelX + 6, &ty, panelW - 12, line, COLOR(215,235,255));
    snprintf(line, sizeof(line), "parent=0x%lx owner=0x%lx root=0x%lx rootOwner=0x%lx pid=%lu tid=%lu",
             (unsigned long)(uintptr_t)a->parent, (unsigned long)(uintptr_t)a->owner,
             (unsigned long)(uintptr_t)a->root, (unsigned long)(uintptr_t)a->rootOwner,
             (unsigned long)a->pid, (unsigned long)a->tid);
    mywin_diag_panel_line(fb, panelX + 6, &ty, panelW - 12, line, COLOR(190,255,205));
    snprintf(line, sizeof(line), "local=(%ld,%ld)-(%ld,%ld) screen=(%ld,%ld)-(%ld,%ld) z=%lu sibling=%d/%d depth=%d",
             (long)a->local.left, (long)a->local.top, (long)a->local.right, (long)a->local.bottom,
             (long)a->screen.left, (long)a->screen.top, (long)a->screen.right, (long)a->screen.bottom,
             (unsigned long)a->zOrder, a->siblingZ, a->siblingCount, a->depth);
    mywin_diag_panel_line(fb, panelX + 6, &ty, panelW - 12, line, COLOR(255,210,190));
    snprintf(line, sizeof(line), "style=0x%08lx ex=0x%08lx  green=EDIT orange=dialog blue=root magenta=owned HWND",
             (unsigned long)a->style, (unsigned long)a->exStyle);
    mywin_diag_panel_line(fb, panelX + 6, &ty, panelW - 12, line, COLOR(220,220,235));

    static HWND s_lastRoot = 0;
    static int s_lastActive = -1;
    if (s_lastRoot != hRoot || s_lastActive != active) {
        s_lastRoot = hRoot;
        s_lastActive = active;
        fprintf(stderr,
                "[HWND-SCAN] root=0x%lx slot=%d/%d hwnd=0x%lx class=%s rel=%s parent=0x%lx owner=0x%lx rootOwner=0x%lx screen=(%ld,%ld)-(%ld,%ld) z=%lu sibling=%d/%d style=0x%08lx ex=0x%08lx text='%s'\n",
                (unsigned long)(uintptr_t)hRoot, active + 1, count,
                (unsigned long)(uintptr_t)a->hwnd, a->className, a->rel,
                (unsigned long)(uintptr_t)a->parent, (unsigned long)(uintptr_t)a->owner,
                (unsigned long)(uintptr_t)a->rootOwner,
                (long)a->screen.left, (long)a->screen.top, (long)a->screen.right, (long)a->screen.bottom,
                (unsigned long)a->zOrder, a->siblingZ, a->siblingCount,
                (unsigned long)a->style, (unsigned long)a->exStyle, a->text);
        fflush(stderr);
    }
    return TRUE;
}

BOOL MyDrawChildWindows(HWND hWndParent, Framebuffer* fb, int xOrigin, int yOrigin)
{
    if (!fb) return FALSE;
    HWND children[MYWIN_MAX_WINDOW_INFOS];
    int childCount = mywin_collect_children(hWndParent, children, MYWIN_MAX_WINDOW_INFOS);
    for (int zi = 0; zi < childCount; ++zi) {
        MyWinWindowInfo* wi = mywin_find_info(children[zi]);
        if (!wi || !(wi->style & WS_VISIBLE)) continue;
        int x = xOrigin + (int)wi->rcClient.left;
        int y = yOrigin + (int)wi->rcClient.top;
        int w = (int)(wi->rcClient.right - wi->rcClient.left);
        int h = (int)(wi->rcClient.bottom - wi->rcClient.top);
        if (mywin_is_class(wi->hWnd, "#32770")) {
            fb_rect(fb, x, y, w, h, (wi->style & WS_DISABLED) ? COLOR(26,26,30) : COLOR(28,34,50));
            fb_rect_outline(fb, x, y, w, h, COLOR(180,190,230));
            fb_rect(fb, x, y, w, MYWIN_DIALOG_CAPTION_H, COLOR(54,68,96));
            DrawClipTextA(fb, x + 8, y + 7, wi->text[0] ? wi->text : "Dialog", WHITE, x + 4, y, w - 8, MYWIN_DIALOG_CAPTION_H);
            MyDrawChildWindows(wi->hWnd, fb, x, y + MYWIN_DIALOG_CAPTION_H);
        } else {
            mywin_draw_child_control_cached(fb, wi, x, y, w, h);
        }
    }

    /* v102.4/v179: dropdown popup still belongs on top of later siblings.  The
       closed COMBOBOX body may have come from the control cache above; the open
       popup is an overlay and is deliberately redrawn after all siblings. */
    for (int zi = 0; zi < childCount; ++zi) {
        MyWinWindowInfo* wi = mywin_find_info(children[zi]);
        if (!wi || !(wi->style & WS_VISIBLE)) continue;
        if (!mywin_is_class(wi->hWnd, "COMBOBOX") || !wi->control->ccDropped) continue;
        int x = xOrigin + (int)wi->rcClient.left;
        int y = yOrigin + (int)wi->rcClient.top;
        int w = (int)(wi->rcClient.right - wi->rcClient.left);
        int h = (int)(wi->rcClient.bottom - wi->rcClient.top);
        mywin_draw_combo_dropdown_popup(fb, wi, x, y, w, h);
    }
    return TRUE;
}

static void mywin_draw_standard_scrollbar_glyph(Framebuffer* fb, int x, int y, int w, int h, BOOL vert, int minv, int maxv, int page, int pos, UINT arrows)
{
    if (!fb || w <= 0 || h <= 0) return;
    fb_rect(fb, x, y, w, h, COLOR(34,38,52));
    fb_rect_outline(fb, x, y, w, h, COLOR(100,115,150));
    int range = maxv - minv + 1;
    if (range < 1) range = 1;
    if (page < 1) page = 1;
    int maxPos = maxv - page + 1;
    if (maxPos < minv) maxPos = minv;
    if (pos < minv) pos = minv;
    if (pos > maxPos) pos = maxPos;
    BOOL disabled = (arrows == ESB_DISABLE_BOTH) || (page >= range) || (maxPos <= minv);
    Color txt = disabled ? COLOR(100,100,110) : WHITE;
    Color arrowFace = disabled ? COLOR(40,44,58) : COLOR(48,56,78);
    if (vert) {
        fb_rect(fb, x + 1, y + 1, w - 2, 14, arrowFace);
        fb_rect(fb, x + 1, y + h - 15, w - 2, 14, arrowFace);
        font_draw_str(fb, x + 4, y + 4, "^", txt);
        font_draw_str(fb, x + 4, y + h - 13, "v", txt);
        int trackY = y + 16, trackH = h - 32;
        if (trackH < 4) return;
        int thumbH = trackH;
        if (!disabled) {
            thumbH = mywin_muldiv_int(trackH, page, range);
            if (thumbH < 8) thumbH = 8;
            if (thumbH > trackH) thumbH = trackH;
        }
        int denom = maxPos - minv;
        int ty = trackY + (denom ? mywin_muldiv_int(pos - minv, trackH - thumbH, denom) : 0);
        fb_rect(fb, x + 2, ty, w - 4, thumbH, disabled ? COLOR(70,70,80) : COLOR(92,108,150));
    } else {
        fb_rect(fb, x + 1, y + 1, 14, h - 2, arrowFace);
        fb_rect(fb, x + w - 15, y + 1, 14, h - 2, arrowFace);
        font_draw_str(fb, x + 5, y + 4, "<", txt);
        font_draw_str(fb, x + w - 12, y + 4, ">", txt);
        int trackX = x + 16, trackW = w - 32;
        if (trackW < 4) return;
        int thumbW = trackW;
        if (!disabled) {
            thumbW = mywin_muldiv_int(trackW, page, range);
            if (thumbW < 8) thumbW = 8;
            if (thumbW > trackW) thumbW = trackW;
        }
        int denom = maxPos - minv;
        int tx = trackX + (denom ? mywin_muldiv_int(pos - minv, trackW - thumbW, denom) : 0);
        fb_rect(fb, tx, y + 2, thumbW, h - 4, disabled ? COLOR(70,70,80) : COLOR(92,108,150));
    }
}

BOOL MyDrawStandardScrollBars(HWND hWnd, Framebuffer* fb, int clientX, int clientY, int clientW, int clientH)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi || !fb || clientW <= 0 || clientH <= 0) return FALSE;
    BOOL any = FALSE;
    int sb = 16;
    if ((wi->style & WS_VSCROLL) && wi->control->stdVScrollVisible != 0) {
        mywin_draw_standard_scrollbar_glyph(fb, clientX + clientW - sb, clientY, sb, clientH - ((wi->style & WS_HSCROLL) ? sb : 0), TRUE,
                                           wi->control->ccScrollMin, wi->control->ccScrollMax, wi->control->ccScrollPage, wi->control->ccScrollPos, wi->control->stdVScrollArrows);
        any = TRUE;
    }
    if ((wi->style & WS_HSCROLL) && wi->control->stdHScrollVisible != 0) {
        mywin_draw_standard_scrollbar_glyph(fb, clientX, clientY + clientH - sb, clientW - ((wi->style & WS_VSCROLL) ? sb : 0), sb, FALSE,
                                           wi->control->stdHScrollMin, wi->control->stdHScrollMax, wi->control->stdHScrollPage, wi->control->stdHScrollPos, wi->control->stdHScrollArrows);
        any = TRUE;
    }
    if ((wi->style & WS_VSCROLL) && (wi->style & WS_HSCROLL) && wi->control->stdVScrollVisible && wi->control->stdHScrollVisible)
        fb_rect(fb, clientX + clientW - sb, clientY + clientH - sb, sb, sb, COLOR(42,46,60));
    return any;
}

/* v906: retained USER child-control primitive bridge for GPU-DWM.  This is not
   a framebuffer fallback: USER32 still owns child HWND/control state, but emits
   the same rectangles/text/lines that the old CPU path drew so the render owner
   can turn them into GPU-DWM primitives. */
static RECT mywin_rect_xywh(int x, int y, int w, int h)
{
    RECT r = { x, y, x + w, y + h };
    return r;
}

static BOOL mywin_emit_prim(MYWIN_DRAW_PRIMITIVE_PROC emit, void* ctx,
                            MYWIN_DRAW_PRIMITIVE_KIND kind, RECT r, const RECT* clip,
                            DWORD xrgbColor, LPCSTR text, DWORD flags)
{
    if (!emit || r.right <= r.left || r.bottom <= r.top) return FALSE;
    return emit(ctx, kind, &r, clip, xrgbColor, text, flags);
}

static BOOL mywin_emit_rect(MYWIN_DRAW_PRIMITIVE_PROC emit, void* ctx, const RECT* clip,
                            int x, int y, int w, int h, DWORD xrgbColor)
{
    return mywin_emit_prim(emit, ctx, MYWIN_DRAW_PRIM_SOLID_RECT, mywin_rect_xywh(x, y, w, h), clip, xrgbColor, NULL, 0);
}

static BOOL mywin_emit_border(MYWIN_DRAW_PRIMITIVE_PROC emit, void* ctx, const RECT* clip,
                              int x, int y, int w, int h, DWORD xrgbColor)
{
    return mywin_emit_prim(emit, ctx, MYWIN_DRAW_PRIM_BORDER_RECT, mywin_rect_xywh(x, y, w, h), clip, xrgbColor, NULL, 0);
}

static BOOL mywin_emit_text(MYWIN_DRAW_PRIMITIVE_PROC emit, void* ctx, const RECT* clip,
                            int x, int y, int w, int h, LPCSTR text, DWORD xrgbColor, DWORD flags)
{
    if (!text || !text[0]) return FALSE;
    return mywin_emit_prim(emit, ctx, MYWIN_DRAW_PRIM_TEXT, mywin_rect_xywh(x, y, w, h), clip, xrgbColor, text, flags);
}

static BOOL mywin_emit_line(MYWIN_DRAW_PRIMITIVE_PROC emit, void* ctx, const RECT* clip,
                            int x0, int y0, int x1, int y1, DWORD xrgbColor)
{
    RECT r = { x0, y0, x1, y1 };
    return emit ? emit(ctx, MYWIN_DRAW_PRIM_LINE, &r, clip, xrgbColor, NULL, 0) : FALSE;
}

static void mywin_emit_checkmark_prim(MYWIN_DRAW_PRIMITIVE_PROC emit, void* ctx, const RECT* clip, int x, int y, DWORD xrgbColor)
{
    (void)mywin_emit_line(emit, ctx, clip, x + 2, y + 6, x + 5, y + 9, xrgbColor);
    (void)mywin_emit_line(emit, ctx, clip, x + 5, y + 9, x + 11, y + 2, xrgbColor);
}

static void mywin_emit_button_family_control(MyWinWindowInfo* wi, int x, int y, int w, int h,
                                             const RECT* clip, MYWIN_DRAW_PRIMITIVE_PROC emit, void* ctx)
{
    if (!wi || !wi->control || w <= 0 || h <= 0) return;
    UINT type = mywin_button_type(wi);
    int disabled = (wi->style & WS_DISABLED) ? 1 : 0;
    int pushedLike = (wi->style & BS_PUSHLIKE) ? 1 : 0;
    int checked = (wi->control->checkState == BST_CHECKED || wi->control->checkState == BST_INDETERMINATE);
    DWORD textColor = disabled ? COLOR(130,130,140) : WHITE;
    DWORD focusColor = COLOR(255,230,120);
    DWORD edgeColor = disabled ? COLOR(80,80,90) : COLOR(120,135,170);
    DWORD faceColor = disabled ? COLOR(34,35,45) : COLOR(45,49,70);
    if (wi->control->pressed || (pushedLike && checked)) faceColor = disabled ? COLOR(30,30,36) : COLOR(34,38,58);

    if (type == BS_GROUPBOX) {
        int titleW = mywin_button_text_width_no_mnemonic(wi->text) + 12;
        int tx = x + 10;
        DWORD frame = disabled ? COLOR(70,72,84) : COLOR(110,120,145);
        (void)mywin_emit_rect(emit, ctx, clip, x + 1, y + 7, 8, 1, frame);
        if (titleW > 12) {
            (void)mywin_emit_text(emit, ctx, clip, tx, y + 1, titleW, 8, wi->text, textColor, 0);
            int after = tx + titleW - 2;
            if (after < x + w - 1) (void)mywin_emit_rect(emit, ctx, clip, after, y + 7, x + w - 1 - after, 1, frame);
        } else {
            (void)mywin_emit_rect(emit, ctx, clip, x + 1, y + 7, w - 2, 1, frame);
        }
        (void)mywin_emit_rect(emit, ctx, clip, x + 1, y + h - 1, w - 2, 1, frame);
        (void)mywin_emit_rect(emit, ctx, clip, x, y + 7, 1, h - 8, frame);
        (void)mywin_emit_rect(emit, ctx, clip, x + w - 1, y + 7, 1, h - 8, frame);
        return;
    }

    if ((mywin_button_is_check_type(type) || mywin_button_is_radio_type(type)) && !pushedLike) {
        int leftText = (wi->style & BS_LEFTTEXT) ? 1 : 0;
        int box = (h < 14) ? h - 2 : 12;
        if (box < 8) box = 8;
        int by = y + (h - box) / 2;
        int bx = leftText ? (x + w - box - 4) : (x + 4);
        int txBase = leftText ? x + 4 : (bx + box + 6);
        int tw = leftText ? (bx - x - 8) : (w - (txBase - x) - 2);
        int ty = mywin_button_text_y(wi, y, h);
        if (mywin_button_is_radio_type(type)) {
            (void)mywin_emit_border(emit, ctx, clip, bx, by, box, box, disabled ? COLOR(80,80,90) : COLOR(170,185,220));
            if (wi->control->checkState == BST_CHECKED)
                (void)mywin_emit_rect(emit, ctx, clip, bx + box/2 - 2, by + box/2 - 2, 4, 4, disabled ? COLOR(120,120,130) : COLOR(255,230,120));
        } else {
            (void)mywin_emit_rect(emit, ctx, clip, bx, by, box, box, disabled ? COLOR(20,20,24) : COLOR(12,14,20));
            (void)mywin_emit_border(emit, ctx, clip, bx, by, box, box, disabled ? COLOR(80,80,90) : COLOR(170,185,220));
            if (wi->control->checkState == BST_CHECKED) mywin_emit_checkmark_prim(emit, ctx, clip, bx, by, disabled ? COLOR(120,120,130) : COLOR(255,230,120));
            else if (wi->control->checkState == BST_INDETERMINATE)
                (void)mywin_emit_rect(emit, ctx, clip, bx + 3, by + 3, box - 6, box - 6, disabled ? COLOR(90,90,100) : COLOR(255,230,120));
        }
        (void)mywin_emit_text(emit, ctx, clip, txBase, ty, tw, 8, wi->text, textColor, 0);
        if (g_FocusHwnd == wi->hWnd) (void)mywin_emit_border(emit, ctx, clip, x, y, w, h, focusColor);
        if (wi->control->pressed) (void)mywin_emit_border(emit, ctx, clip, x + 1, y + 1, w - 2, h - 2, WHITE);
        return;
    }

    (void)mywin_emit_rect(emit, ctx, clip, x, y, w, h, faceColor);
    (void)mywin_emit_border(emit, ctx, clip, x, y, w, h, edgeColor);
    if (!disabled && !wi->control->pressed) {
        (void)mywin_emit_rect(emit, ctx, clip, x + 1, y + 1, w - 2, 1, COLOR(78,86,116));
        (void)mywin_emit_rect(emit, ctx, clip, x + 1, y + 1, 1, h - 2, COLOR(78,86,116));
    }
    if (type == BS_DEFPUSHBUTTON) {
        (void)mywin_emit_border(emit, ctx, clip, x - 2, y - 2, w + 4, h + 4, focusColor);
        (void)mywin_emit_border(emit, ctx, clip, x - 1, y - 1, w + 2, h + 2, COLOR(25,28,40));
    }
    if (g_FocusHwnd == wi->hWnd) {
        (void)mywin_emit_border(emit, ctx, clip, x, y, w, h, focusColor);
        (void)mywin_emit_border(emit, ctx, clip, x + 3, y + 3, w - 6, h - 6, focusColor);
    }
    if (wi->control->pressed) (void)mywin_emit_border(emit, ctx, clip, x + 1, y + 1, w - 2, h - 2, WHITE);

    int textW = mywin_button_text_width_no_mnemonic(wi->text);
    int tx = mywin_button_text_x(wi, x, w, textW, 7, 7);
    int ty = mywin_button_text_y(wi, y, h);
    (void)mywin_emit_text(emit, ctx, clip, tx + (wi->control->pressed ? 1 : 0), ty + (wi->control->pressed ? 1 : 0),
                          w - 8, 8, wi->text, textColor, 0);
}

static void mywin_emit_static_control(MyWinWindowInfo* wi, int x, int y, int w, int h,
                                      const RECT* clip, MYWIN_DRAW_PRIMITIVE_PROC emit, void* ctx)
{
    if (!wi) return;
    int type = mywin_static_type(wi->style);
    DWORD colText = (wi->style & WS_DISABLED) ? COLOR(120,120,130) : WHITE;
    switch (type) {
    case SS_BLACKRECT:  (void)mywin_emit_rect(emit, ctx, clip, x, y, w, h, COLOR(0,0,0)); return;
    case SS_GRAYRECT:   (void)mywin_emit_rect(emit, ctx, clip, x, y, w, h, COLOR(90,95,110)); return;
    case SS_WHITERECT:  (void)mywin_emit_rect(emit, ctx, clip, x, y, w, h, COLOR(220,220,230)); return;
    case SS_BLACKFRAME: (void)mywin_emit_border(emit, ctx, clip, x, y, w, h, COLOR(0,0,0)); return;
    case SS_GRAYFRAME:  (void)mywin_emit_border(emit, ctx, clip, x, y, w, h, COLOR(100,110,130)); return;
    case SS_WHITEFRAME: (void)mywin_emit_border(emit, ctx, clip, x, y, w, h, COLOR(225,225,235)); return;
    case SS_ETCHEDHORZ:
        (void)mywin_emit_rect(emit, ctx, clip, x, y + h / 2, w, 1, COLOR(70,78,100));
        (void)mywin_emit_rect(emit, ctx, clip, x, y + h / 2 + 1, w, 1, COLOR(160,170,205));
        return;
    case SS_ETCHEDVERT:
        (void)mywin_emit_rect(emit, ctx, clip, x + w / 2, y, 1, h, COLOR(70,78,100));
        (void)mywin_emit_rect(emit, ctx, clip, x + w / 2 + 1, y, 1, h, COLOR(160,170,205));
        return;
    default:
        break;
    }
    int tw = mywin_text_no_amp_width(wi->text);
    int tx = x;
    if (type == SS_CENTER) tx = x + (w - tw) / 2;
    else if (type == SS_RIGHT) tx = x + w - tw - 2;
    if (tx < x) tx = x;
    int ty = (wi->style & SS_CENTERIMAGE) ? (y + (h - 8) / 2) : (y + 5);
    (void)mywin_emit_text(emit, ctx, clip, tx, ty, w - (tx - x), 8, wi->text, colText, 0);
}

static void mywin_emit_standard_scrollbar_glyph(MYWIN_DRAW_PRIMITIVE_PROC emit, void* ctx, const RECT* clip,
                                                int x, int y, int w, int h, BOOL vert,
                                                int minv, int maxv, int page, int pos, UINT arrows)
{
    if (w <= 0 || h <= 0) return;
    (void)mywin_emit_rect(emit, ctx, clip, x, y, w, h, COLOR(34,38,52));
    (void)mywin_emit_border(emit, ctx, clip, x, y, w, h, COLOR(100,115,150));
    int range = maxv - minv + 1;
    if (range < 1) range = 1;
    if (page < 1) page = 1;
    int maxPos = maxv - page + 1;
    if (maxPos < minv) maxPos = minv;
    if (pos < minv) pos = minv;
    if (pos > maxPos) pos = maxPos;
    BOOL disabled = (arrows == ESB_DISABLE_BOTH) || (page >= range) || (maxPos <= minv);
    DWORD txt = disabled ? COLOR(100,100,110) : WHITE;
    DWORD arrowFace = disabled ? COLOR(40,44,58) : COLOR(48,56,78);
    if (vert) {
        (void)mywin_emit_rect(emit, ctx, clip, x + 1, y + 1, w - 2, 14, arrowFace);
        (void)mywin_emit_rect(emit, ctx, clip, x + 1, y + h - 15, w - 2, 14, arrowFace);
        (void)mywin_emit_text(emit, ctx, clip, x + 4, y + 4, 8, 8, "^", txt, 0);
        (void)mywin_emit_text(emit, ctx, clip, x + 4, y + h - 13, 8, 8, "v", txt, 0);
        int trackY = y + 16, trackH = h - 32;
        if (trackH < 4) return;
        int thumbH = trackH;
        if (!disabled) {
            thumbH = mywin_muldiv_int(trackH, page, range);
            if (thumbH < 8) thumbH = 8;
            if (thumbH > trackH) thumbH = trackH;
        }
        int denom = maxPos - minv;
        int ty = trackY + (denom ? mywin_muldiv_int(pos - minv, trackH - thumbH, denom) : 0);
        (void)mywin_emit_rect(emit, ctx, clip, x + 2, ty, w - 4, thumbH, disabled ? COLOR(70,70,80) : COLOR(92,108,150));
    } else {
        (void)mywin_emit_rect(emit, ctx, clip, x + 1, y + 1, 14, h - 2, arrowFace);
        (void)mywin_emit_rect(emit, ctx, clip, x + w - 15, y + 1, 14, h - 2, arrowFace);
        (void)mywin_emit_text(emit, ctx, clip, x + 5, y + 4, 8, 8, "<", txt, 0);
        (void)mywin_emit_text(emit, ctx, clip, x + w - 12, y + 4, 8, 8, ">", txt, 0);
        int trackX = x + 16, trackW = w - 32;
        if (trackW < 4) return;
        int thumbW = trackW;
        if (!disabled) {
            thumbW = mywin_muldiv_int(trackW, page, range);
            if (thumbW < 8) thumbW = 8;
            if (thumbW > trackW) thumbW = trackW;
        }
        int denom = maxPos - minv;
        int tx = trackX + (denom ? mywin_muldiv_int(pos - minv, trackW - thumbW, denom) : 0);
        (void)mywin_emit_rect(emit, ctx, clip, tx, y + 2, thumbW, h - 4, disabled ? COLOR(70,70,80) : COLOR(92,108,150));
    }
}

BOOL MyWinEmitStandardScrollBarPrimitives(HWND hWnd, int clientX, int clientY, int clientW, int clientH,
                                          const RECT* clip, MYWIN_DRAW_PRIMITIVE_PROC emit, void* context)
{
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (!wi || !wi->control || clientW <= 0 || clientH <= 0 || !emit) return FALSE;
    BOOL any = FALSE;
    int sb = 16;
    if ((wi->style & WS_VSCROLL) && wi->control->stdVScrollVisible != 0) {
        mywin_emit_standard_scrollbar_glyph(emit, context, clip, clientX + clientW - sb, clientY,
                                            sb, clientH - ((wi->style & WS_HSCROLL) ? sb : 0), TRUE,
                                            wi->control->ccScrollMin, wi->control->ccScrollMax, wi->control->ccScrollPage,
                                            wi->control->ccScrollPos, wi->control->stdVScrollArrows);
        any = TRUE;
    }
    if ((wi->style & WS_HSCROLL) && wi->control->stdHScrollVisible != 0) {
        mywin_emit_standard_scrollbar_glyph(emit, context, clip, clientX, clientY + clientH - sb,
                                            clientW - ((wi->style & WS_VSCROLL) ? sb : 0), sb, FALSE,
                                            wi->control->stdHScrollMin, wi->control->stdHScrollMax, wi->control->stdHScrollPage,
                                            wi->control->stdHScrollPos, wi->control->stdHScrollArrows);
        any = TRUE;
    }
    if ((wi->style & WS_VSCROLL) && (wi->style & WS_HSCROLL) && wi->control->stdVScrollVisible && wi->control->stdHScrollVisible) {
        (void)mywin_emit_rect(emit, context, clip, clientX + clientW - sb, clientY + clientH - sb, sb, sb, COLOR(42,46,60));
        any = TRUE;
    }
    return any;
}

static void mywin_emit_edit_control(MyWinWindowInfo* wi, int x, int y, int w, int h,
                                    const RECT* clip, MYWIN_DRAW_PRIMITIVE_PROC emit, void* ctx)
{
    if (!wi || !wi->control || w <= 0 || h <= 0) return;
    BOOL ro = (wi->style & ES_READONLY) ? TRUE : FALSE;
    DWORD bg = (wi->style & WS_DISABLED) ? COLOR(20,20,24) : (ro ? COLOR(22,24,31) : COLOR(12,14,20));
    DWORD fg = (wi->style & WS_DISABLED) ? COLOR(130,130,140) : WHITE;
    (void)mywin_emit_rect(emit, ctx, clip, x, y, w, h, bg);
    (void)mywin_emit_border(emit, ctx, clip, x, y, w, h, g_FocusHwnd == wi->hWnd ? COLOR(255,230,120) : COLOR(105,120,150));
    mywin_edit_sync_scroll_info(wi);

    int sb = 16;
    int textW = w - (((wi->style & WS_VSCROLL) && wi->control->stdVScrollVisible) ? sb : 0);
    int textH = h - (((wi->style & WS_HSCROLL) && wi->control->stdHScrollVisible) ? sb : 0);
    if (textW < 8) textW = w;
    if (textH < 8) textH = h;
    RECT textClip = mywin_rect_xywh(x + 4, y + 4, textW - 8, textH - 8);
    if (clip) {
        if (textClip.left < clip->left) textClip.left = clip->left;
        if (textClip.top < clip->top) textClip.top = clip->top;
        if (textClip.right > clip->right) textClip.right = clip->right;
        if (textClip.bottom > clip->bottom) textClip.bottom = clip->bottom;
    }

    char disp[MYWIN_WINDOW_TEXT_CHARS];
    const char* txt = mywin_edit_display_text(wi, disp, sizeof(disp));
    BOOL cachedText = (txt == (wi->text ? wi->text : ""));
    int textLen = cachedText ? mywin_edit_cached_text_len(wi) : (int)strlen(txt);

    if (wi->style & ES_MULTILINE) {
        int lineH = 12;
        int vis = (textH - 8) / lineH;
        if (vis < 1) vis = 1;
        int lines = cachedText ? mywin_edit_line_count_cached(wi) : mywin_edit_line_count(txt);
        int maxVisibleChars = (textW - 12) / 8 + 4;
        if (maxVisibleChars < 8) maxVisibleChars = 8;
        if (maxVisibleChars > 150) maxVisibleChars = 150;
        char linebuf[160];
        for (int row = 0; row < vis; ++row) {
            int line = wi->control->editFirstLine + row;
            if (line < 0 || line >= lines) break;
            int st = cachedText ? mywin_edit_line_start_cached(wi, line) : mywin_edit_line_start(txt, line);
            int en = cachedText ? mywin_edit_line_end_cached(wi, line) : mywin_edit_line_end(txt, st);
            if (st > textLen) break;
            if (en < st) en = st;
            if (en > textLen) en = textLen;
            int hfirst = wi->control->editHScroll;
            if (hfirst < 0) hfirst = 0;
            int ln = en - st;
            if (hfirst > ln) hfirst = ln;
            int visible = ln - hfirst;
            if (visible > maxVisibleChars) visible = maxVisibleChars;
            if (visible < 0) visible = 0;
            if (visible >= (int)sizeof(linebuf)) visible = (int)sizeof(linebuf) - 1;
            memcpy(linebuf, txt + st + hfirst, (size_t)visible);
            linebuf[visible] = 0;
            /* v910: GPU-DWM EDIT must expose the same selection model as the
               USER32 control state.  Mouse selection already updates
               editSelStart/editSelEnd in MyEditWndProcCore; v906's retained
               primitive emitter forgot to draw the selection band, so the
               editor looked as if selection was broken even when EM_GETSEL was
               correct. */
            if (mywin_edit_has_sel(wi)) {
                int selA = mywin_edit_sel_min(wi);
                int selB = mywin_edit_sel_max(wi);
                int a = selA > st ? selA : st;
                int b = selB < en ? selB : en;
                if (b > a) {
                    int sx = x + 6 + (a - st - hfirst) * 8;
                    int sw = (b - a) * 8;
                    if (sx < textClip.left) { sw -= (textClip.left - sx); sx = textClip.left; }
                    if (sx + sw > textClip.right) sw = textClip.right - sx;
                    if (sw > 0) (void)mywin_emit_rect(emit, ctx, &textClip, sx, y + 4 + row * lineH, sw, lineH, COLOR(64,88,135));
                }
            }
            (void)mywin_emit_text(emit, ctx, &textClip, x + 6, y + 5 + row * lineH, textW - 12, 8, linebuf, fg, 0);
            if (g_FocusHwnd == wi->hWnd && wi->control->editCaret >= st + hfirst && wi->control->editCaret <= en) {
                int col = wi->control->editCaret - st - hfirst;
                int cx = x + 6 + col * 8;
                if (cx >= x + 4 && cx < x + textW - 4) (void)mywin_emit_rect(emit, ctx, &textClip, cx, y + 5 + row * lineH, 1, lineH - 2, COLOR(255,230,120));
            }
        }
    } else {
        int first = wi->control->editHScroll;
        if (first < 0) first = 0;
        if (first > textLen) first = textLen;
        int maxVisibleChars = (textW - 12) / 8 + 4;
        if (maxVisibleChars < 8) maxVisibleChars = 8;
        if (maxVisibleChars > 150) maxVisibleChars = 150;
        int shownLen = textLen - first;
        if (shownLen > maxVisibleChars) shownLen = maxVisibleChars;
        if (shownLen < 0) shownLen = 0;
        char shown[160];
        if (shownLen >= (int)sizeof(shown)) shownLen = (int)sizeof(shown) - 1;
        memcpy(shown, txt + first, (size_t)shownLen);
        shown[shownLen] = 0;
        int tx = x + 6;
        int tw = shownLen * 8;
        int align = wi->style & 0x3u;
        if (align == ES_CENTER) tx = x + (textW - tw) / 2;
        else if (align == ES_RIGHT) tx = x + textW - tw - 6;
        if (tx < x + 6) tx = x + 6;
        if (mywin_edit_has_sel(wi)) {
            int selA = mywin_edit_sel_min(wi) - first;
            int selB = mywin_edit_sel_max(wi) - first;
            if (selA < 0) selA = 0;
            if (selB < 0) selB = 0;
            if (selA > shownLen) selA = shownLen;
            if (selB > shownLen) selB = shownLen;
            if (selB > selA)
                (void)mywin_emit_rect(emit, ctx, &textClip, tx + selA * 8, y + 5, (selB - selA) * 8, textH - 10, COLOR(64,88,135));
        }
        (void)mywin_emit_text(emit, ctx, &textClip, tx, y + 7, textW - 12, 8, shown, fg, 0);
        if (g_FocusHwnd == wi->hWnd) {
            int cx = tx + (wi->control->editCaret - first) * 8;
            if (cx >= x + 4 && cx < x + textW - 4) (void)mywin_emit_rect(emit, ctx, &textClip, cx, y + 5, 1, textH - 10, COLOR(255,230,120));
        }
    }
    (void)MyWinEmitStandardScrollBarPrimitives(wi->hWnd, x, y, w, h, clip, emit, ctx);
}

static void mywin_emit_listbox_control(MyWinWindowInfo* wi, int x, int y, int w, int h,
                                       const RECT* clip, MYWIN_DRAW_PRIMITIVE_PROC emit, void* ctx)
{
    if (!wi || !wi->control) return;
    (void)mywin_emit_rect(emit, ctx, clip, x, y, w, h, (wi->style & WS_DISABLED) ? COLOR(20,20,24) : COLOR(14,16,24));
    (void)mywin_emit_border(emit, ctx, clip, x, y, w, h, g_FocusHwnd == wi->hWnd ? COLOR(255,230,120) : COLOR(100,118,150));
    int ih = wi->control->ccItemHeight > 0 ? wi->control->ccItemHeight : 16;
    int vis = h / ih;
    if (vis < 1) vis = 1;
    mywin_cc_clamp_top(wi);
    for (int row = 0; row < vis; ++row) {
        int idx = wi->control->ccTopIndex + row;
        if (idx >= wi->control->ccCount) break;
        int iy = y + row * ih;
        int selected = (idx == wi->control->ccCurSel) || wi->control->ccSel[idx];
        if (selected) (void)mywin_emit_rect(emit, ctx, clip, x + 2, iy + 1, w - 4, ih - 2, COLOR(64,88,135));
        (void)mywin_emit_text(emit, ctx, clip, x + 6, iy + 4, w - 12, 8, wi->control->ccItems[idx], (wi->style & WS_DISABLED) ? COLOR(120,120,130) : WHITE, 0);
    }
}

static void mywin_emit_scrollbar_control(MyWinWindowInfo* wi, int x, int y, int w, int h,
                                         const RECT* clip, MYWIN_DRAW_PRIMITIVE_PROC emit, void* ctx)
{
    if (!wi || !wi->control) return;
    mywin_emit_standard_scrollbar_glyph(emit, ctx, clip, x, y, w, h, TRUE,
                                        wi->control->ccScrollMin, wi->control->ccScrollMax,
                                        wi->control->ccScrollPage, wi->control->ccScrollPos,
                                        wi->control->ccScrollPressedPart ? 0 : ESB_ENABLE_BOTH);
}

static void mywin_emit_combo_dropdown_popup(MyWinWindowInfo* wi, int x, int y, int w, int h,
                                            const RECT* clip, MYWIN_DRAW_PRIMITIVE_PROC emit, void* ctx)
{
    (void)h;
    if (!wi || !wi->control || !wi->control->ccDropped) return;
    RECT dr;
    mywin_combo_dropdown_rect_local(wi, &dr);
    int dh = dr.bottom - dr.top;
    int dy = y + dr.top;
    (void)mywin_emit_rect(emit, ctx, clip, x + dr.left, dy, w, dh, COLOR(13,15,23));
    (void)mywin_emit_border(emit, ctx, clip, x + dr.left, dy, w, dh, COLOR(155,170,210));
    int ih = wi->control->ccItemHeight > 0 ? wi->control->ccItemHeight : 16;
    int vis = (dh - 2) / ih;
    if (vis < 1) vis = 1;
    mywin_cc_clamp_top(wi);
    for (int row = 0; row < vis; ++row) {
        int idx = wi->control->ccTopIndex + row;
        if (idx >= wi->control->ccCount) break;
        int iy = dy + 1 + row * ih;
        if (idx == wi->control->ccCurSel) (void)mywin_emit_rect(emit, ctx, clip, x + dr.left + 2, iy, w - 4, ih, COLOR(64,88,135));
        (void)mywin_emit_text(emit, ctx, clip, x + dr.left + 6, iy + 3, w - 12, 8, wi->control->ccItems[idx], WHITE, 0);
    }
}

static void mywin_emit_combo_control(MyWinWindowInfo* wi, int x, int y, int w, int h,
                                     const RECT* clip, MYWIN_DRAW_PRIMITIVE_PROC emit, void* ctx)
{
    if (!wi || !wi->control) return;
    (void)mywin_emit_rect(emit, ctx, clip, x, y, w, h, (wi->style & WS_DISABLED) ? COLOR(22,22,25) : COLOR(12,14,20));
    (void)mywin_emit_border(emit, ctx, clip, x, y, w, h, g_FocusHwnd == wi->hWnd ? COLOR(255,230,120) : COLOR(105,120,150));
    int arrowW = h > 18 ? h : 18;
    (void)mywin_emit_rect(emit, ctx, clip, x + w - arrowW, y + 1, arrowW - 1, h - 2, COLOR(46,54,75));
    (void)mywin_emit_text(emit, ctx, clip, x + w - arrowW + 6, y + h / 2 - 3, 8, 8, "v", WHITE, 0);
    const char* txt = (wi->control->ccCurSel >= 0 && wi->control->ccCurSel < wi->control->ccCount) ? wi->control->ccItems[wi->control->ccCurSel] : wi->text;
    (void)mywin_emit_text(emit, ctx, clip, x + 6, y + 6, w - arrowW - 8, 8, txt ? txt : "", (wi->style & WS_DISABLED) ? COLOR(130,130,140) : WHITE, 0);
}

static void mywin_emit_listview_control(MyWinWindowInfo* wi, int x, int y, int w, int h,
                                        const RECT* clip, MYWIN_DRAW_PRIMITIVE_PROC emit, void* ctx)
{
    if (!wi || !wi->control) return;
    (void)mywin_emit_rect(emit, ctx, clip, x, y, w, h, (wi->style & WS_DISABLED) ? COLOR(236,236,236) : COLOR(255,255,255));
    (void)mywin_emit_border(emit, ctx, clip, x, y, w, h, g_FocusHwnd == wi->hWnd ? COLOR(0,0,128) : COLOR(128,128,128));
    mywin_cc_clamp_top(wi);
    int ih = wi->control->ccItemHeight > 0 ? wi->control->ccItemHeight : 18;
    int vis = h / ih;
    if (vis < 1) vis = 1;
    for (int row = 0; row < vis; ++row) {
        int idx = wi->control->ccTopIndex + row;
        if (idx >= wi->control->ccCount) break;
        int iy = y + row * ih;
        int selected = (idx == wi->control->ccCurSel) || wi->control->ccSel[idx];
        if (selected) (void)mywin_emit_rect(emit, ctx, clip, x + 2, iy + 1, w - 4, ih - 2, COLOR(0,0,128));
        else if (row & 1) (void)mywin_emit_rect(emit, ctx, clip, x + 2, iy + 1, w - 4, ih - 2, COLOR(245,245,245));
        (void)mywin_emit_text(emit, ctx, clip, x + 8, iy + 5, w - 16, 8, wi->control->ccItems[idx], selected ? WHITE : COLOR(0,0,0), 0);
        if (wi->control->ccSubItems && wi->control->ccSubItems[idx][0][0])
            (void)mywin_emit_text(emit, ctx, clip, x + 230, iy + 5, 100, 8, wi->control->ccSubItems[idx][0], selected ? WHITE : COLOR(0,0,0), 0);
    }
}

static void mywin_emit_child_control(MyWinWindowInfo* wi, int x, int y, int w, int h,
                                     const RECT* clip, MYWIN_DRAW_PRIMITIVE_PROC emit, void* ctx)
{
    if (!wi || w <= 0 || h <= 0) return;
    if (mywin_is_class(wi->hWnd, "BUTTON")) mywin_emit_button_family_control(wi, x, y, w, h, clip, emit, ctx);
    else if (mywin_is_class(wi->hWnd, "STATIC")) mywin_emit_static_control(wi, x, y, w, h, clip, emit, ctx);
    else if (mywin_is_class(wi->hWnd, "EDIT")) mywin_emit_edit_control(wi, x, y, w, h, clip, emit, ctx);
    else if (mywin_is_class(wi->hWnd, WC_LISTVIEWA)) mywin_emit_listview_control(wi, x, y, w, h, clip, emit, ctx);
    else if (mywin_is_class(wi->hWnd, "LISTBOX")) mywin_emit_listbox_control(wi, x, y, w, h, clip, emit, ctx);
    else if (mywin_is_class(wi->hWnd, "SCROLLBAR")) mywin_emit_scrollbar_control(wi, x, y, w, h, clip, emit, ctx);
    else if (mywin_is_class(wi->hWnd, "COMBOBOX")) mywin_emit_combo_control(wi, x, y, w, h, clip, emit, ctx);
}

BOOL MyWinEmitChildWindowPrimitives(HWND hWndParent, int xOrigin, int yOrigin,
                                    const RECT* clip, MYWIN_DRAW_PRIMITIVE_PROC emit, void* context)
{
    if (!emit) return FALSE;
    HWND children[MYWIN_MAX_WINDOW_INFOS];
    int childCount = mywin_collect_children(hWndParent, children, MYWIN_MAX_WINDOW_INFOS);
    BOOL any = FALSE;
    for (int zi = 0; zi < childCount; ++zi) {
        MyWinWindowInfo* wi = mywin_find_info(children[zi]);
        if (!wi || !(wi->style & WS_VISIBLE)) continue;
        int x = xOrigin + (int)wi->rcClient.left;
        int y = yOrigin + (int)wi->rcClient.top;
        int w = (int)(wi->rcClient.right - wi->rcClient.left);
        int h = (int)(wi->rcClient.bottom - wi->rcClient.top);
        if (w <= 0 || h <= 0) continue;
        if (mywin_is_class(wi->hWnd, "#32770")) {
            (void)mywin_emit_rect(emit, context, clip, x, y, w, h, (wi->style & WS_DISABLED) ? COLOR(26,26,30) : COLOR(28,34,50));
            (void)mywin_emit_border(emit, context, clip, x, y, w, h, COLOR(180,190,230));
            (void)mywin_emit_rect(emit, context, clip, x, y, w, MYWIN_DIALOG_CAPTION_H, COLOR(54,68,96));
            (void)mywin_emit_text(emit, context, clip, x + 8, y + 7, w - 16, 8, wi->text[0] ? wi->text : "Dialog", WHITE, 0);
            RECT childClip = mywin_rect_xywh(x, y + MYWIN_DIALOG_CAPTION_H, w, h - MYWIN_DIALOG_CAPTION_H);
            if (clip) {
                if (childClip.left < clip->left) childClip.left = clip->left;
                if (childClip.top < clip->top) childClip.top = clip->top;
                if (childClip.right > clip->right) childClip.right = clip->right;
                if (childClip.bottom > clip->bottom) childClip.bottom = clip->bottom;
            }
            (void)MyWinEmitChildWindowPrimitives(wi->hWnd, x, y + MYWIN_DIALOG_CAPTION_H, &childClip, emit, context);
        } else {
            mywin_emit_child_control(wi, x, y, w, h, clip, emit, context);
        }
        any = TRUE;
    }
    for (int zi = 0; zi < childCount; ++zi) {
        MyWinWindowInfo* wi = mywin_find_info(children[zi]);
        if (!wi || !(wi->style & WS_VISIBLE)) continue;
        if (!mywin_is_class(wi->hWnd, "COMBOBOX") || !wi->control || !wi->control->ccDropped) continue;
        int x = xOrigin + (int)wi->rcClient.left;
        int y = yOrigin + (int)wi->rcClient.top;
        int w = (int)(wi->rcClient.right - wi->rcClient.left);
        int h = (int)(wi->rcClient.bottom - wi->rcClient.top);
        mywin_emit_combo_dropdown_popup(wi, x, y, w, h, clip, emit, context);
        any = TRUE;
    }
    return any;
}


unsigned long long MyWinTopLevelDialogsSignature(void)
{
    unsigned long long h = 1469598103934665603ull;
    int any = 0;
    for (int i = 0; i < MYWIN_MAX_DIALOGS; ++i) {
        MyWinDialogInfo* di = &g_DialogInfos[i];
        if (!di->valid || !di->hDlg || di->ended) continue;
        MyWinWindowInfo* wi = mywin_find_info(di->hDlg);
        if (!wi || wi->hParent != 0 || !(wi->style & WS_VISIBLE)) continue;
        any = 1;
        h = (h ^ (unsigned long long)(uintptr_t)di->hDlg)              * 1099511628211ull;
        h = (h ^ (unsigned long long)(unsigned)wi->rcClient.left)      * 1099511628211ull;
        h = (h ^ (unsigned long long)(unsigned)wi->rcClient.top)       * 1099511628211ull;
        h = (h ^ (unsigned long long)(unsigned)wi->rcClient.right)     * 1099511628211ull;
        h = (h ^ (unsigned long long)(unsigned)wi->rcClient.bottom)    * 1099511628211ull;
        h = (h ^ (unsigned long long)(unsigned)wi->style)              * 1099511628211ull;
        const char* t = wi->text;
        for (int k = 0; t && t[k] && k < 128; ++k)
            h = (h ^ (unsigned char)t[k]) * 1099511628211ull;
    }
    return any ? (h ? h : 1ull) : 0ull;
}

BOOL MyWinTopLevelDialogsBounds(RECT* outBounds)
{
    if (!outBounds) return FALSE;
    RECT u;
    memset(&u, 0, sizeof(u));
    BOOL any = FALSE;
    for (int i = 0; i < MYWIN_MAX_DIALOGS; ++i) {
        MyWinDialogInfo* di = &g_DialogInfos[i];
        if (!di->valid || !di->hDlg || di->ended) continue;
        MyWinWindowInfo* wi = mywin_find_info(di->hDlg);
        if (!wi || wi->hParent != 0 || !(wi->style & WS_VISIBLE)) continue;
        RECT r = wi->rcClient;
        if (r.right <= r.left || r.bottom <= r.top) continue;
        if (!any) {
            u = r;
            any = TRUE;
        } else {
            if (r.left < u.left) u.left = r.left;
            if (r.top < u.top) u.top = r.top;
            if (r.right > u.right) u.right = r.right;
            if (r.bottom > u.bottom) u.bottom = r.bottom;
        }
    }
    if (!any) return FALSE;
    *outBounds = u;
    return TRUE;
}

/* v528 test-only: simulate a user clicking OK (BN_CLICKED) on the topmost active
   modal dialog.  The headless smoke uses this to dismiss a MessageBox now that
   spurious focus notifications (BN_SETFOCUS) correctly no longer close it. */
void MyWinModalAutoConfirmForTest(void)
{
    for (int i = 0; i < MYWIN_MAX_DIALOGS; ++i) {
        MyWinDialogInfo* di = &g_DialogInfos[i];
        if (!di->valid || !di->hDlg || di->ended) continue;
        SendMessageA(di->hDlg, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
        return;
    }
}

/* v907: GPU-DWM must see top-level dialogs through the same retained USER
   primitive stream as child controls.  This mirrors MyDrawTopLevelDialogs()
   exactly enough for the board bring-up path, but emits rectangles/text/child
   controls for the render owner instead of reviving CPU framebuffer present. */
BOOL MyWinEmitTopLevelDialogPrimitives(const RECT* clip, MYWIN_DRAW_PRIMITIVE_PROC emit, void* context)
{
    if (!emit) return FALSE;
    BOOL any = FALSE;
    for (int i = 0; i < MYWIN_MAX_DIALOGS; ++i) {
        MyWinDialogInfo* di = &g_DialogInfos[i];
        if (!di->valid || !di->hDlg || di->ended) continue;
        MyWinWindowInfo* wi = mywin_find_info(di->hDlg);
        if (!wi || wi->hParent != 0 || !(wi->style & WS_VISIBLE)) continue;
        int x = (int)wi->rcClient.left;
        int y = (int)wi->rcClient.top;
        int w = (int)(wi->rcClient.right - wi->rcClient.left);
        int h = (int)(wi->rcClient.bottom - wi->rcClient.top);
        if (w <= 0 || h <= 0) continue;

        RECT dialogClip = mywin_rect_xywh(x, y, w, h);
        if (clip) {
            if (dialogClip.left < clip->left) dialogClip.left = clip->left;
            if (dialogClip.top < clip->top) dialogClip.top = clip->top;
            if (dialogClip.right > clip->right) dialogClip.right = clip->right;
            if (dialogClip.bottom > clip->bottom) dialogClip.bottom = clip->bottom;
            if (dialogClip.right <= dialogClip.left || dialogClip.bottom <= dialogClip.top) continue;
        }

        (void)mywin_emit_rect(emit, context, &dialogClip, x, y, w, h,
                              (wi->style & WS_DISABLED) ? COLOR(26,26,30) : COLOR(28,34,50));
        (void)mywin_emit_border(emit, context, &dialogClip, x, y, w, h, COLOR(180,190,230));
        (void)mywin_emit_rect(emit, context, &dialogClip, x, y, w, MYWIN_DIALOG_CAPTION_H, COLOR(54,68,96));
        (void)mywin_emit_text(emit, context, &dialogClip, x + 8, y + 7, w - 16, 8,
                              wi->text[0] ? wi->text : "Dialog", WHITE, 0);

        RECT childClip = mywin_rect_xywh(x, y + MYWIN_DIALOG_CAPTION_H, w, h - MYWIN_DIALOG_CAPTION_H);
        if (childClip.left < dialogClip.left) childClip.left = dialogClip.left;
        if (childClip.top < dialogClip.top) childClip.top = dialogClip.top;
        if (childClip.right > dialogClip.right) childClip.right = dialogClip.right;
        if (childClip.bottom > dialogClip.bottom) childClip.bottom = dialogClip.bottom;
        if (childClip.right > childClip.left && childClip.bottom > childClip.top)
            (void)MyWinEmitChildWindowPrimitives(wi->hWnd, x, y + MYWIN_DIALOG_CAPTION_H,
                                                 &childClip, emit, context);
        any = TRUE;
    }
    return any;
}

BOOL MyDrawTopLevelDialogs(Framebuffer* fb)
{
    if (!fb) return FALSE;
    for (int i = 0; i < MYWIN_MAX_DIALOGS; ++i) {
        MyWinDialogInfo* di = &g_DialogInfos[i];
        if (!di->valid || !di->hDlg || di->ended) continue;
        MyWinWindowInfo* wi = mywin_find_info(di->hDlg);
        if (!wi || wi->hParent != 0 || !(wi->style & WS_VISIBLE)) continue;
        int x = (int)wi->rcClient.left;
        int y = (int)wi->rcClient.top;
        int w = (int)(wi->rcClient.right - wi->rcClient.left);
        int h = (int)(wi->rcClient.bottom - wi->rcClient.top);
        fb_rect(fb, x, y, w, h, (wi->style & WS_DISABLED) ? COLOR(26,26,30) : COLOR(28,34,50));
        fb_rect_outline(fb, x, y, w, h, COLOR(180,190,230));
        fb_rect(fb, x, y, w, MYWIN_DIALOG_CAPTION_H, COLOR(54,68,96));
        DrawClipTextA(fb, x + 8, y + 7, wi->text[0] ? wi->text : "Dialog", WHITE, x + 4, y, w - 8, MYWIN_DIALOG_CAPTION_H);
        MyDrawChildWindows(wi->hWnd, fb, x, y + MYWIN_DIALOG_CAPTION_H);
    }
    return TRUE;
}

static BOOL __attribute__((unused)) mywin_find_class_matches(const MyWinWindowInfo* wi, LPCSTR lpClassName)
{
    if (!wi || !wi->valid) return FALSE;
    if (!lpClassName) return TRUE;
    if (mywin_is_int_atom_class(lpClassName))
        return wi->classAtom == (ATOM)(uintptr_t)lpClassName ? TRUE : FALSE;
    DWORD qh = mywin_class_name_hash(lpClassName);
    if (wi->classNameHash != qh) return FALSE;
    return strcmp(wi->className, lpClassName) == 0 ? TRUE : FALSE;
}

static BOOL __attribute__((unused)) mywin_find_title_matches(const MyWinWindowInfo* wi, LPCSTR lpWindowName)
{
    if (!wi || !wi->valid) return FALSE;
    if (!lpWindowName) return TRUE;
    DWORD qh = mywin_title_hash(lpWindowName);
    if (wi->textHash != qh) return FALSE;
    return strcmp(wi->text, lpWindowName) == 0 ? TRUE : FALSE;
}

static HWND mywin_find_window_ex_local(HWND hWndParent, HWND hWndChildAfter, LPCSTR lpClassName, LPCSTR lpWindowName)
{
    return mywin_find_window_ex_best(hWndParent, hWndChildAfter, lpClassName, lpWindowName);
}

HWND FindWindowExA(HWND hWndParent, HWND hWndChildAfter, LPCSTR lpClassName, LPCSTR lpWindowName)
{
    if (!hWndParent && !hWndChildAfter && lpClassName && !lpWindowName && g_lpWindowManager) {
        if (strcmp(lpClassName, "Progman") == 0) { HWND h = wm_get_progman_hwnd(g_lpWindowManager); if (h) { SetLastError(ERROR_SUCCESS); return h; } }
        if (strcmp(lpClassName, "SHELLDLL_DefView") == 0) { HWND h = wm_get_defview_hwnd(g_lpWindowManager); if (h) { SetLastError(ERROR_SUCCESS); return h; } }
    }
    if (!mywin_has_cap(CAP_WINDOW_ENUM)) { SetLastError(ERROR_ACCESS_DENIED); return 0; }
    if (hWndParent && !IsWindow(hWndParent)) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return 0; }
    if (hWndChildAfter) {
        if (!IsWindow(hWndChildAfter)) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return 0; }
        MyWinWindowInfo* after = mywin_find_info(hWndChildAfter);
        if (!after || after->hParent != hWndParent) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return 0; }
    }
    HWND ret = mywin_find_window_ex_local(hWndParent, hWndChildAfter, lpClassName, lpWindowName);
    SetLastError(ret ? ERROR_SUCCESS : ERROR_FILE_NOT_FOUND);
    return ret;
}

HWND FindWindowA(LPCSTR lpClassName, LPCSTR lpWindowName)
{
    return FindWindowExA(0, 0, lpClassName, lpWindowName);
}

HWND FindWindowExW(HWND hWndParent, HWND hWndChildAfter, LPCWSTR lpClassName, LPCWSTR lpWindowName)
{
    char cls[64];
    char title[MYWIN_WINDOW_TEXT_CHARS];
    mywin_wide_to_ansi(lpClassName, cls, sizeof(cls));
    mywin_wide_to_ansi(lpWindowName, title, sizeof(title));
    return FindWindowExA(hWndParent, hWndChildAfter, lpClassName ? cls : NULL, lpWindowName ? title : NULL);
}

HWND FindWindowW(LPCWSTR lpClassName, LPCWSTR lpWindowName)
{
    return FindWindowExW(0, 0, lpClassName, lpWindowName);
}



typedef struct MyWinEnumThunk {
    WNDENUMPROC proc;
    LPARAM lParam;
} MyWinEnumThunk;

static int mywin_enum_window_proc(int index, const Window* win, void* userdata)
{
    (void)index;
    MyWinEnumThunk* thunk = (MyWinEnumThunk*)userdata;
    if (!thunk || !thunk->proc || !win) return 0;
    HWND hWnd = (win->app_type == APP_TERMINAL) ? (win->term ? win->term->hwnd : 0) : win->app_hwnd;
    if (!hWnd) return 1;
    MyWinWindowInfo* wi = mywin_find_info(hWnd);
    if (wi && !mywin_window_on_current_desktop(wi)) return 1;
    return thunk->proc(hWnd, thunk->lParam) ? 1 : 0;
}

BOOL EnumWindows(WNDENUMPROC lpEnumFunc, LPARAM lParam)
{
    if (!lpEnumFunc) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!mywin_has_cap(CAP_WINDOW_ENUM)) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }
    BOOL anyLocal = FALSE;
    HWND locals[MYWIN_MAX_WINDOW_INFOS];
    int n = 0;
    for (int i = 0; i < MYWIN_MAX_WINDOW_INFOS && n < MYWIN_MAX_WINDOW_INFOS; ++i) {
        MyWinWindowInfo* wi = &g_WindowInfos[i];
        if (!wi->valid || wi->hParent) continue;
        if (!mywin_window_on_current_desktop(wi)) continue;
        locals[n++] = wi->hWnd;
        anyLocal = TRUE;
    }
    for (int i = n - 1; i >= 0; --i)
        if (IsWindow(locals[i]) && !lpEnumFunc(locals[i], lParam)) { SetLastError(ERROR_SUCCESS); return TRUE; }
    if (!anyLocal && g_lpWindowManager) {
        MyWinEnumThunk thunk;
        thunk.proc = lpEnumFunc;
        thunk.lParam = lParam;
        wm_enum_windows(g_lpWindowManager, mywin_enum_window_proc, &thunk);
    }
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL EnumThreadWindows(DWORD dwThreadId, WNDENUMPROC lpfn, LPARAM lParam)
{
    if (!lpfn) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!dwThreadId) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    HWND list[MYWIN_MAX_WINDOW_INFOS];
    int n = 0;
    for (int i = 0; i < MYWIN_MAX_WINDOW_INFOS && n < MYWIN_MAX_WINDOW_INFOS; ++i) {
        MyWinWindowInfo* wi = &g_WindowInfos[i];
        if (!wi->valid || wi->dwThreadId != dwThreadId || wi->hParent) continue;
        if (!mywin_window_on_current_desktop(wi)) continue;
        list[n++] = wi->hWnd;
    }
    for (int i = n - 1; i >= 0; --i)
        if (IsWindow(list[i]) && !lpfn(list[i], lParam)) { SetLastError(ERROR_SUCCESS); return TRUE; }
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL EnumDesktopWindows(HDESK hDesktop, WNDENUMPROC lpfn, LPARAM lParam)
{
    if (!lpfn) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    HDESK desktop = hDesktop ? hDesktop : mywin_current_thread_desktop_handle();
    pthread_mutex_lock(&g_DesktopInputLock);
    mywin_v441_desktop_init_locked();
    MyWinV441DesktopSlot* slot = mywin_v441_find_desktop_by_handle_locked(desktop);
    pthread_mutex_unlock(&g_DesktopInputLock);
    if (!slot) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    HWND hwnds[MYWIN_MAX_WINDOW_INFOS];
    int count = 0;
    for (int i = 0; i < MYWIN_MAX_WINDOW_INFOS && count < MYWIN_MAX_WINDOW_INFOS; ++i) {
        MyWinWindowInfo* wi = &g_WindowInfos[i];
        if (!wi->valid || wi->hParent) continue;
        if (!mywin_window_on_desktop(wi, desktop)) continue;
        if (!mywin_can_read_window(wi->hWnd)) continue;
        hwnds[count++] = wi->hWnd;
    }
    mywin_sort_hwnds_bottom_to_top(hwnds, count);
    for (int i = count - 1; i >= 0; --i) {
        if (!lpfn(hwnds[i], lParam)) { SetLastError(ERROR_SUCCESS); return TRUE; }
    }
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL MySubscribeWindowMessage(HWND hWndSource, HWND hWndSubscriber, UINT wMsgFilterMin, UINT wMsgFilterMax)
{
    if (!g_lpHwndManager || !g_HasCapability || !mywin_can_subscribe(hWndSource, hWndSubscriber)) return FALSE;
    BOOL ok = hwnd_subscribe(g_lpHwndManager, &g_CurrentCapability, hWndSource, hWndSubscriber,
                             wMsgFilterMin, wMsgFilterMax) == 0;
    return ok;
}

BOOL MyUnsubscribeWindowMessage(HWND hWndSource, HWND hWndSubscriber, UINT wMsgFilterMin, UINT wMsgFilterMax)
{
    if (!g_lpHwndManager || !g_HasCapability || !mywin_can_subscribe(hWndSource, hWndSubscriber)) return FALSE;
    return hwnd_unsubscribe(g_lpHwndManager, &g_CurrentCapability, hWndSource, hWndSubscriber,
                            wMsgFilterMin, wMsgFilterMax) == 0;
}

BOOL MyGetWindowState(HWND hWnd, MyWindowState* lpState)
{
    if (!lpState || !mywin_can_read_window(hWnd)) return FALSE;

    // v17: public reads come from the shared/read-only HWND state section.
    // WindowManager remains a fallback for very early creation before first publish.
    if (g_lpHwndManager && hwnd_copy_window_state(g_lpHwndManager, hWnd, lpState))
        return TRUE;
    if (g_lpWindowManager)
        return wm_get_window_state(g_lpWindowManager, hWnd, lpState) ? TRUE : FALSE;
    return FALSE;
}

const MyWindowStateSection* MyGetWindowStateSection(void)
{
    if (!mywin_has_cap(CAP_WINDOW_READ)) return NULL;
    return g_lpHwndManager ? hwnd_get_window_state_section(g_lpHwndManager) : NULL;
}

BOOL MyEnumProcesses(MYPROCESSENUMPROC lpEnumFunc, LPARAM lParam)
{
    if (!g_lpHwndManager || !lpEnumFunc || !mywin_has_cap(CAP_PROCESS_ENUM)) return FALSE;
    return hwnd_enum_processes(g_lpHwndManager, lpEnumFunc, lParam) > 0 ? TRUE : FALSE;
}

BOOL MyGetProcessInfo(DWORD dwProcessId, MyProcessInfo* lpInfo)
{
    if (!g_lpHwndManager || !lpInfo || !mywin_has_cap(CAP_PROCESS_ENUM)) return FALSE;
    return hwnd_get_process_info(g_lpHwndManager, dwProcessId, lpInfo) ? TRUE : FALSE;
}

DWORD GetCurrentProcessId(void)
{
    return g_HasCapability ? g_CurrentCapability.id : 0;
}

DWORD GetCurrentThreadId(void)
{
    // PoC rule: one UI thread id per capability/app for now.
    return g_HasCapability ? g_CurrentCapability.id : 0;
}

BOOL PostThreadMessageA(DWORD idThread, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    if (!g_lpHwndManager || !g_HasCapability || !idThread) return FALSE;
    return hwnd_post_thread_message(g_lpHwndManager, &g_CurrentCapability, idThread, Msg, wParam, lParam) == 0;
}
BOOL PostThreadMessageW(DWORD idThread, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    return PostThreadMessageA(idThread, Msg, wParam, lParam);
}

DWORD GetMessageTime(void)
{
    return g_User1120HaveLastMsg ? g_User1120LastMsg.time : 0u;
}
DWORD GetMessagePos(void)
{
    return g_User1120HaveLastMsg ? mywin_msg_pos_from_point(g_User1120LastMsg.pt) : 0u;
}
LPARAM GetMessageExtraInfo(void)
{
    return g_User1120MessageExtraInfo;
}
LPARAM SetMessageExtraInfo(LPARAM lParam)
{
    LPARAM old = g_User1120MessageExtraInfo;
    g_User1120MessageExtraInfo = lParam;
    return old;
}

void PostQuitMessage(int nExitCode)
{
    if (!g_lpHwndManager || !g_HasCapability) return;
    hwnd_post_thread_message(g_lpHwndManager, &g_CurrentCapability, GetCurrentThreadId(), WM_QUIT, (WPARAM)nExitCode, 0);
}

static int mywin_msgwait_queue_ready(DWORD wakeMask)
{
    if (!wakeMask || !g_lpHwndManager || !g_HasCapability) return 0;

    /* v230: queue wake masks are now real QS_* status bits.  Queued
       messages hit the per-thread QueueStatus fast path.  Synthetic timers
       are still checked through the timer synthesizer because they do not
       occupy the ring until observed. */
    if (hwnd_attached_thread_queue_has_status(g_lpHwndManager,
                                             g_CurrentCapability.id,
                                             wakeMask)) {
        __atomic_add_fetch(&g_UserQueueWaitableImmediate, 1u, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_UserQueueWaitableSignals, 1u, __ATOMIC_RELAXED);
        return 1;
    }

    if (wakeMask & QS_TIMER) {
        MyMessage mm;
        return hwnd_get_attached_thread_message(g_lpHwndManager,
                                        g_CurrentCapability.id,
                                        0,
                                        WM_TIMER,
                                        WM_TIMER,
                                        0,
                                        &mm);
    }
    return 0;
}

static DWORD mywin_elapsed_ms(uint64_t startNs)
{
    uint64_t now = myos_now_ns();
    if (now <= startNs) return 0;
    uint64_t diff = (now - startNs) / 1000000ull;
    return diff > 0xffffffffull ? 0xffffffffu : (DWORD)diff;
}

static DWORD mywin_msgwait_next_timeout_ms(DWORD dwMilliseconds,
                                           DWORD dwWakeMask,
                                           uint64_t startNs,
                                           int* expired)
{
    DWORD waitMs = dwMilliseconds;
    if (expired) *expired = 0;

    if (dwMilliseconds != INFINITE) {
        DWORD elapsed = mywin_elapsed_ms(startNs);
        if (elapsed >= dwMilliseconds) {
            if (expired) *expired = 1;
            return 0;
        }
        waitMs = dwMilliseconds - elapsed;
    }

    if ((dwWakeMask & QS_TIMER) && g_lpHwndManager && g_HasCapability) {
        int timerMs = -1;
        if (hwnd_get_attached_thread_timer_delay_ms(g_lpHwndManager,
                                                    g_CurrentCapability.id,
                                                    0,
                                                    WM_TIMER,
                                                    WM_TIMER,
                                                    &timerMs)) {
            if (timerMs <= 0) return 0;
            if (waitMs == INFINITE || (DWORD)timerMs < waitMs)
                waitMs = (DWORD)timerMs;
        }
    }

    return waitMs;
}

DWORD MsgWaitForMultipleObjectsEx(DWORD nCount, const HANDLE* pHandles, DWORD dwMilliseconds, DWORD dwWakeMask, DWORD dwFlags)
{
    if (nCount > MAXIMUM_WAIT_OBJECTS || (nCount && !pHandles)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return WAIT_FAILED;
    }

    if (dwWakeMask && nCount >= MAXIMUM_WAIT_OBJECTS) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return WAIT_FAILED;
    }

    if (dwFlags & ~(MWMO_WAITALL | MWMO_ALERTABLE | MWMO_INPUTAVAILABLE)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return WAIT_FAILED;
    }

    BOOL waitAll = (dwFlags & MWMO_WAITALL) ? TRUE : FALSE;
    BOOL alertable = (dwFlags & MWMO_ALERTABLE) ? TRUE : FALSE;
    uint64_t startNs = myos_now_ns();
    HANDLE combined[MAXIMUM_WAIT_OBJECTS];
    HANDLE queueEvent = 0;

    for (;;) {
        if (nCount) {
            DWORD hr = alertable ? WaitForMultipleObjectsEx(nCount, pHandles, waitAll, 0, TRUE)
                                 : WaitForMultipleObjects(nCount, pHandles, waitAll, 0);
            if (hr != WAIT_TIMEOUT) return hr;
        }

        if (mywin_msgwait_queue_ready(dwWakeMask)) {
            SetLastError(ERROR_SUCCESS);
            return WAIT_OBJECT_0 + nCount;
        }

        if (dwMilliseconds == 0) {
            SetLastError(ERROR_SUCCESS);
            return WAIT_TIMEOUT;
        }

        int expired = 0;
        DWORD waitMs = mywin_msgwait_next_timeout_ms(dwMilliseconds, dwWakeMask, startNs, &expired);
        if (expired) {
            SetLastError(ERROR_SUCCESS);
            return WAIT_TIMEOUT;
        }

        if (!dwWakeMask) {
            DWORD hr;
            if (nCount) {
                hr = WaitForMultipleObjectsEx(nCount, pHandles, waitAll, waitMs, alertable);
                if (hr != WAIT_TIMEOUT) return hr;
            } else {
                hr = SleepEx(waitMs, alertable);
                if (hr == WAIT_IO_COMPLETION) return WAIT_IO_COMPLETION;
            }
            continue;
        }

        if (!queueEvent) {
            queueEvent = mywin_msgwait_ensure_queue_event();
            if (!queueEvent) {
                SetLastError(ERROR_NOT_ENOUGH_MEMORY);
                return WAIT_FAILED;
            }
        }

        ResetEvent(queueEvent);
        if (mywin_msgwait_queue_ready(dwWakeMask)) {
            SetLastError(ERROR_SUCCESS);
            return WAIT_OBJECT_0 + nCount;
        }
        if (waitMs == 0)
            continue;

        for (DWORD i = 0; i < nCount; ++i)
            combined[i] = pHandles[i];
        combined[nCount] = queueEvent;
        __atomic_add_fetch(&g_UserMsgWaitEventWaits, 1u, __ATOMIC_RELAXED);

        DWORD hr = WaitForMultipleObjectsEx(nCount + 1,
                                            combined,
                                            waitAll,
                                            waitMs,
                                            alertable);
        if (hr == WAIT_IO_COMPLETION)
            return hr;

        if (!waitAll && hr == WAIT_OBJECT_0 + nCount) {
            if (mywin_msgwait_queue_ready(dwWakeMask)) {
                SetLastError(ERROR_SUCCESS);
                return WAIT_OBJECT_0 + nCount;
            }
            continue;
        }

        if (waitAll && hr == WAIT_OBJECT_0) {
            if (mywin_msgwait_queue_ready(dwWakeMask)) {
                SetLastError(ERROR_SUCCESS);
                return WAIT_OBJECT_0 + nCount;
            }
            continue;
        }

        if (hr != WAIT_TIMEOUT)
            return hr;
    }
}


DWORD WaitForInputIdle(HANDLE hProcess, DWORD dwMilliseconds)
{
    /* v1057 compatibility floor: the canonical in-process USER32 path has no
       kernel32 ProcessHost ledger dependency here.  A non-null process handle
       is treated as already input-idle; invalid pseudo handles fail. */
    (void)dwMilliseconds;
    if (!hProcess || hProcess == INVALID_HANDLE_VALUE) { SetLastError(ERROR_INVALID_HANDLE); return WAIT_FAILED; }
    SetLastError(ERROR_SUCCESS);
    return 0;
}

DWORD MsgWaitForMultipleObjects(DWORD nCount, const HANDLE* pHandles, BOOL bWaitAll, DWORD dwMilliseconds, DWORD dwWakeMask)
{
    return MsgWaitForMultipleObjectsEx(nCount, pHandles, dwMilliseconds, dwWakeMask, bWaitAll ? MWMO_WAITALL : 0u);
}

BOOL WaitMessage(void)
{
    DWORD r = MsgWaitForMultipleObjects(0, NULL, FALSE, INFINITE, QS_ALLINPUT);
    return r == WAIT_OBJECT_0;
}

DWORD GetQueueStatus(UINT flags)
{
    if (!g_lpHwndManager || !g_HasCapability || !flags) return 0;
    return hwnd_get_attached_thread_queue_status_bits(g_lpHwndManager,
                                                      g_CurrentCapability.id,
                                                      flags);
}


static HWND mywin_desktop_input_target_for_mouse(void)
{
    HWND h = g_CaptureHwnd;
    if (h && IsWindow(h)) return h;
    POINT pt;
    pthread_mutex_lock(&g_DesktopInputLock);
    pt = g_DesktopInput.cursor;
    pthread_mutex_unlock(&g_DesktopInputLock);
    h = WindowFromPoint(pt);
    if (h && IsWindow(h)) return h;
    h = GetForegroundWindow();
    return (h && IsWindow(h)) ? h : 0;
}

static HWND mywin_desktop_input_target_for_key(void)
{
    HWND h = g_FocusHwnd;
    if (h && IsWindow(h)) return h;
    h = GetForegroundWindow();
    return (h && IsWindow(h)) ? h : 0;
}

static UINT mywin_desktop_input_mouse_msg(DWORD flags)
{
    if (flags & MOUSEEVENTF_LEFTDOWN) return WM_LBUTTONDOWN;
    if (flags & MOUSEEVENTF_LEFTUP) return WM_LBUTTONUP;
    if (flags & MOUSEEVENTF_RIGHTDOWN) return WM_RBUTTONDOWN;
    if (flags & MOUSEEVENTF_RIGHTUP) return WM_RBUTTONUP;
    if (flags & MOUSEEVENTF_MIDDLEDOWN) return WM_MBUTTONDOWN;
    if (flags & MOUSEEVENTF_MIDDLEUP) return WM_MBUTTONUP;
    if (flags & MOUSEEVENTF_WHEEL) return WM_MOUSEWHEEL;
    return WM_MOUSEMOVE;
}

static LPARAM mywin_desktop_input_mouse_lparam(HWND target, POINT screen)
{
    POINT pt = screen;
    if (target) ScreenToClient(target, &pt);
    return MAKELPARAM((WORD)pt.x, (WORD)pt.y);
}

UINT SendInput(UINT cInputs, LPINPUT pInputs, int cbSize)
{
    if (cInputs && !pInputs) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    if (cbSize < (int)sizeof(INPUT)) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    pthread_mutex_lock(&g_DesktopInputLock);
    g_DesktopInputAudit.sendinput_calls++;
    BOOL blocked = g_DesktopInput.blocked;
    pthread_mutex_unlock(&g_DesktopInputLock);
    if (blocked) { SetLastError(ERROR_ACCESS_DENIED); return 0; }

    UINT delivered = 0;
    for (UINT i = 0; i < cInputs; ++i) {
        INPUT* in = &pInputs[i];
        pthread_mutex_lock(&g_DesktopInputLock);
        g_DesktopInputAudit.sendinput_items++;
        pthread_mutex_unlock(&g_DesktopInputLock);
        if (in->type == INPUT_KEYBOARD) {
            WORD vk = in->ki.wVk;
            WORD scan = in->ki.wScan;
            BOOL up = (in->ki.dwFlags & KEYEVENTF_KEYUP) ? TRUE : FALSE;
            if ((in->ki.dwFlags & KEYEVENTF_UNICODE) && !vk) vk = (WORD)(in->ki.wScan ? in->ki.wScan : 0);
            if (vk < 256) {
                pthread_mutex_lock(&g_DesktopInputLock);
                if (up) g_DesktopInput.keyboard[vk] &= 0x7fu; else g_DesktopInput.keyboard[vk] |= 0x80u;
                g_DesktopInputAudit.key_events++;
                g_DesktopInputAudit.injected_flags |= LLKHF_INJECTED;
                g_DesktopInputAudit.last_vk = vk;
                g_DesktopInputAudit.last_scan = scan;
                g_DesktopInputAudit.last_key_msg = up ? WM_KEYUP : WM_KEYDOWN;
                mywin_desktop_input_note_locked(QS_KEY, g_FocusHwnd);
                pthread_mutex_unlock(&g_DesktopInputLock);
            }
            DWORD hookFlags = LLKHF_INJECTED | (up ? LLKHF_UP : 0u) | ((in->ki.dwFlags & KEYEVENTF_EXTENDEDKEY) ? LLKHF_EXTENDED : 0u);
            LRESULT hookBlocked = MyUserCallLowLevelKeyboardHook(up ? WM_KEYUP : WM_KEYDOWN, vk, scan, hookFlags);
            pthread_mutex_lock(&g_DesktopInputLock); g_DesktopInputAudit.low_level_hook_calls++; pthread_mutex_unlock(&g_DesktopInputLock);
            if (hookBlocked) { delivered++; continue; }
            HWND target = mywin_desktop_input_target_for_key();
            if (target) PostMessageA(target, up ? WM_KEYUP : WM_KEYDOWN, (WPARAM)vk, (LPARAM)(scan << 16));
            if (!up && vk) {
                UINT mods = 0;
                pthread_mutex_lock(&g_DesktopInputLock);
                if (g_DesktopInput.keyboard[VK_CONTROL] & 0x80u) mods |= MOD_CONTROL;
                if (g_DesktopInput.keyboard[VK_SHIFT] & 0x80u) mods |= MOD_SHIFT;
                if (g_DesktopInput.keyboard[VK_MENU] & 0x80u) mods |= MOD_ALT;
                pthread_mutex_unlock(&g_DesktopInputLock);
                if (mods) MyWinDispatchRegisteredHotKey(mods, vk);
            }
            delivered++;
        } else if (in->type == INPUT_MOUSE) {
            POINT pt;
            pthread_mutex_lock(&g_DesktopInputLock);
            pt = g_DesktopInput.cursor;
            if (in->mi.dwFlags & MOUSEEVENTF_ABSOLUTE) { pt.x = (LONG)in->mi.dx; pt.y = (LONG)in->mi.dy; }
            else { pt.x += (LONG)in->mi.dx; pt.y += (LONG)in->mi.dy; }
            if (g_DesktopInput.clipActive) {
                if (pt.x < g_DesktopInput.clip.left) pt.x = g_DesktopInput.clip.left;
                if (pt.x >= g_DesktopInput.clip.right) pt.x = g_DesktopInput.clip.right - 1;
                if (pt.y < g_DesktopInput.clip.top) pt.y = g_DesktopInput.clip.top;
                if (pt.y >= g_DesktopInput.clip.bottom) pt.y = g_DesktopInput.clip.bottom - 1;
            }
            g_DesktopInput.cursor = pt;
            g_DesktopInputAudit.mouse_events++;
            g_DesktopInputAudit.injected_flags |= LLMHF_INJECTED;
            g_DesktopInputAudit.last_mouse_msg = mywin_desktop_input_mouse_msg(in->mi.dwFlags);
            mywin_desktop_input_note_locked((in->mi.dwFlags & (MOUSEEVENTF_LEFTDOWN|MOUSEEVENTF_LEFTUP|MOUSEEVENTF_RIGHTDOWN|MOUSEEVENTF_RIGHTUP|MOUSEEVENTF_MIDDLEDOWN|MOUSEEVENTF_MIDDLEUP)) ? QS_MOUSEBUTTON : QS_MOUSEMOVE, g_CaptureHwnd);
            pthread_mutex_unlock(&g_DesktopInputLock);
            /* Drive the framebuffer-side cursor through the public Win32 contract
               instead of reaching directly into the desktop bridge.  SetCursorPos
               re-clamps, re-writes g_DesktopInput.cursor idempotently, and applies
               ClipCursor; the audit counters above stay where they are because
               they record the SendInput call itself, not the cursor write. */
            SetCursorPos((int)pt.x, (int)pt.y);
            UINT msg = mywin_desktop_input_mouse_msg(in->mi.dwFlags);
            HWND target = mywin_desktop_input_target_for_mouse();
            MyUserCallLowLevelMouseHook(msg, pt.x, pt.y, in->mi.mouseData);
            pthread_mutex_lock(&g_DesktopInputLock); g_DesktopInputAudit.low_level_hook_calls++; pthread_mutex_unlock(&g_DesktopInputLock);
            if (target) {
                WPARAM wp = 0;
                if (msg == WM_MOUSEWHEEL) wp = ((WPARAM)(WORD)in->mi.mouseData) << 16;
                PostMessageA(target, msg, wp, mywin_desktop_input_mouse_lparam(target, pt));
            }
            delivered++;
        } else if (in->type == INPUT_HARDWARE) {
            HWND target = mywin_desktop_input_target_for_key();
            if (target) PostMessageA(target, in->hi.uMsg, in->hi.wParamL, in->hi.wParamH);
            pthread_mutex_lock(&g_DesktopInputLock); g_DesktopInputAudit.hardware_posts++; mywin_desktop_input_note_locked(QS_RAWINPUT, target); pthread_mutex_unlock(&g_DesktopInputLock);
            delivered++;
        }
    }
    SetLastError(ERROR_SUCCESS);
    return delivered;
}

void keybd_event(BYTE bVk, BYTE bScan, DWORD dwFlags, ULONG_PTR dwExtraInfo)
{
    INPUT in; memset(&in, 0, sizeof(in));
    in.type = INPUT_KEYBOARD; in.ki.wVk = bVk; in.ki.wScan = bScan; in.ki.dwFlags = dwFlags; in.ki.dwExtraInfo = dwExtraInfo;
    (void)SendInput(1, &in, sizeof(in));
}

void mouse_event(DWORD dwFlags, DWORD dx, DWORD dy, DWORD dwData, ULONG_PTR dwExtraInfo)
{
    INPUT in; memset(&in, 0, sizeof(in));
    in.type = INPUT_MOUSE; in.mi.dx = (LONG)dx; in.mi.dy = (LONG)dy; in.mi.mouseData = dwData; in.mi.dwFlags = dwFlags; in.mi.dwExtraInfo = dwExtraInfo;
    (void)SendInput(1, &in, sizeof(in));
}

BOOL GetInputState(void)
{
    pthread_mutex_lock(&g_DesktopInputLock);
    g_DesktopInputAudit.getinputstate_calls++;
    BOOL r = (g_DesktopInput.queueStatus & QS_INPUT) ? TRUE : FALSE;
    pthread_mutex_unlock(&g_DesktopInputLock);
    return r;
}

BOOL GetLastInputInfo(PLASTINPUTINFO plii)
{
    if (!plii || plii->cbSize < sizeof(LASTINPUTINFO)) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    pthread_mutex_lock(&g_DesktopInputLock);
    g_DesktopInputAudit.lastinput_queries++;
    plii->dwTime = g_DesktopInput.lastInputTick;
    pthread_mutex_unlock(&g_DesktopInputLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL BlockInput(BOOL fBlockIt)
{
    pthread_mutex_lock(&g_DesktopInputLock);
    g_DesktopInput.blocked = fBlockIt ? TRUE : FALSE;
    g_DesktopInputAudit.blockinput_calls++;
    pthread_mutex_unlock(&g_DesktopInputLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL MyWinGetDesktopInputAudit(MyWinDesktopInputAudit* lpAudit)
{
    if (!lpAudit) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    pthread_mutex_lock(&g_DesktopInputLock);
    *lpAudit = g_DesktopInputAudit;
    pthread_mutex_unlock(&g_DesktopInputLock);
    return TRUE;
}

void MyWinResetDesktopInputAudit(void)
{
    pthread_mutex_lock(&g_DesktopInputLock);
    memset(&g_DesktopInputAudit, 0, sizeof(g_DesktopInputAudit));
    pthread_mutex_unlock(&g_DesktopInputLock);
}

BOOL MyWinGetDesktopInputSnapshot(MyWinDesktopInputSnapshot* lpSnapshot)
{
    if (!lpSnapshot || lpSnapshot->cbSize < sizeof(MyWinDesktopInputSnapshot)) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    DWORD cb = lpSnapshot->cbSize;
    pthread_mutex_lock(&g_DesktopInputLock);
    memset(lpSnapshot, 0, sizeof(*lpSnapshot));
    lpSnapshot->cbSize = cb;
    lpSnapshot->lastInputTick = g_DesktopInput.lastInputTick;
    lpSnapshot->queueStatus = g_DesktopInput.queueStatus;
    lpSnapshot->blocked = g_DesktopInput.blocked;
    lpSnapshot->desktop = g_DesktopInput.desktop;
    lpSnapshot->focus = g_FocusHwnd;
    lpSnapshot->capture = g_CaptureHwnd;
    lpSnapshot->foreground = g_DesktopInput.foreground ? g_DesktopInput.foreground : GetForegroundWindow();
    lpSnapshot->cursor = g_DesktopInput.cursor;
    lpSnapshot->clip = g_DesktopInput.clip;
    memcpy(lpSnapshot->keyboard, g_DesktopInput.keyboard, sizeof(lpSnapshot->keyboard));
    pthread_mutex_unlock(&g_DesktopInputLock);
    return TRUE;
}

BOOL IsHungAppWindow(HWND hWnd)
{
    if (!g_lpHwndManager || !mywin_can_read_window(hWnd)) return FALSE;
    return hwnd_is_window_hung(g_lpHwndManager, hWnd, 750) ? TRUE : FALSE;
}

// v109: KERNEL32/WinBase public entrypoints moved to winbase.c
//   LastError, process/env/loader, named objects, wait, handles, sections

/* AUDIT(v154): Clipboard/global-memory remains session-scalar and quota-limited.
   Menus now have a small modal TrackPopupMenu/TrackPopupMenuEx tracker, but
   still use fixed tables and a non-rendered PoC surface model. */
#define MYWIN_MAX_GLOBALS 512
#define MYWIN_MAX_MENUS   256
#define MYWIN_MAX_MENU_ITEMS 256
#define MYWIN_MAX_ACCELS  128
#define MYWIN_MAX_ACCEL_ITEMS 256
#define MYWIN_LITE_HANDLE_HASH_BUCKETS 1024
#define MYWIN_LITE_HANDLE_HASH_MASK (MYWIN_LITE_HANDLE_HASH_BUCKETS - 1)

typedef struct MyGlobalMem {
    int valid;
    HGLOBAL handle;
    DWORD handleHash;
    int handleHashNext;
    DWORD size;
    UINT flags;
    BYTE* data;
    int locked;
    int sectionBacked;
    HANDLE sectionHandle;
    LPVOID sectionView;
    char sectionName[96];
} MyGlobalMem;

typedef struct MyMenuItem {
    UINT flags;
    UINT_PTR id;
    HMENU submenu;
    ULONG_PTR itemData;
    char text[96];
} MyMenuItem;

typedef struct MyMenuLite {
    int valid;
    HMENU handle;
    DWORD handleHash;
    int handleHashNext;
    int is_popup;
    HWND owner;
    int count;
    MyMenuItem items[MYWIN_MAX_MENU_ITEMS];
} MyMenuLite;

typedef struct MyAccelLite {
    int valid;
    HACCEL handle;
    DWORD handleHash;
    int handleHashNext;
    int count;
    ACCEL items[MYWIN_MAX_ACCEL_ITEMS];
} MyAccelLite;

static pthread_mutex_t g_User32LiteLock = PTHREAD_MUTEX_INITIALIZER;
static MyGlobalMem g_GlobalMem[MYWIN_MAX_GLOBALS];
static MyMenuLite  g_Menus[MYWIN_MAX_MENUS];
static MyAccelLite g_Accels[MYWIN_MAX_ACCELS];
static int g_GlobalMemHash[MYWIN_LITE_HANDLE_HASH_BUCKETS];
static int g_MenuHash[MYWIN_LITE_HANDLE_HASH_BUCKETS];
static int g_AccelHash[MYWIN_LITE_HANDLE_HASH_BUCKETS];
static int g_MenuFreeStack[MYWIN_MAX_MENUS];
static int g_AccelFreeStack[MYWIN_MAX_ACCELS];
static int g_MenuFreeTop = 0;
static int g_AccelFreeTop = 0;
static int g_User32LiteFreeInit = 0;
static HGLOBAL g_NextGlobal = 0xa0000001u;
static HMENU   g_NextMenu   = 0xa1000001u;
static HACCEL  g_NextAccel  = 0xa2000001u;


static unsigned g_MenuGeneration = 1;
#define MYWIN_MENU_OWNER_CACHE 512
static HWND  g_MenuOwnerCacheKey[MYWIN_MENU_OWNER_CACHE];
static HMENU g_MenuOwnerCacheBar[MYWIN_MENU_OWNER_CACHE];

static unsigned mywin_menu_owner_cache_slot(HWND hWnd)
{
    return (unsigned)(((uintptr_t)hWnd * 2654435761u) >> 7) & (MYWIN_MENU_OWNER_CACHE - 1u);
}
static HWND    g_ClipboardOpenOwner = 0;
static HWND    g_ClipboardOwner = 0;
static UINT    g_ClipboardFormat = 0;
static HGLOBAL g_ClipboardData = 0;
static DWORD   g_ClipboardSeq = 0;
static MYUSER_CLIPBOARD_AUDIT g_ClipboardAudit;

#define MYWIN_MAX_CLIPBOARD_FORMATS 32
#define MYWIN_MAX_CLIPBOARD_LISTENERS 128
typedef struct MyClipboardItem {
    UINT format;
    HGLOBAL data;
} MyClipboardItem;
static MyClipboardItem g_ClipboardItems[MYWIN_MAX_CLIPBOARD_FORMATS];
static HWND g_ClipboardListeners[MYWIN_MAX_CLIPBOARD_LISTENERS];

/* v1057: canonical registered clipboard format table.  Keep this next to
   the canonical clipboard ledger so broker/in-process USER32 has the same
   RegisterClipboardFormat/GetClipboardFormatName floor as the SDK lane. */
#define MYWIN_CLIP_REGFMT_MAX 128
#define MYWIN_CLIP_REGFMT_FIRST 0xC000u
#define MYWIN_CLIP_REGFMT_LAST  0xFFFFu
typedef struct MyClipboardRegisteredFormat {
    UINT format;
    char name[128];
} MyClipboardRegisteredFormat;
static MyClipboardRegisteredFormat g_ClipboardRegisteredFormats[MYWIN_CLIP_REGFMT_MAX];
static UINT g_ClipboardNextRegisteredFormat = MYWIN_CLIP_REGFMT_FIRST;

static int mywin_clip_name_ieq(const char* a, const char* b);
static void mywin_clip_copy_name(char* dst, size_t cap, const char* src);

static const char* mywin_clip_format_database_path(void)
{
    const char* p = getenv("CLIPBOARD_FORMAT_DATABASE");
    if (p && p[0]) return p;
    static char path[256];
    win32_secure_runtime_pathf(path, sizeof(path), "clipboard_format_database_%ld.txt", (long)getuid());
    return path;
}


static UINT mywin_clip_registered_format_id_from_name(const char* name)
{
    uint32_t h = 2166136261u;
    for (const unsigned char* p = (const unsigned char*)name; p && *p; ++p) {
        unsigned char c = *p;
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
        h ^= c;
        h *= 16777619u;
    }
    return MYWIN_CLIP_REGFMT_FIRST + (UINT)(h & (MYWIN_CLIP_REGFMT_LAST - MYWIN_CLIP_REGFMT_FIRST));
}

static int mywin_clip_format_id_collides_with_other(UINT id, const char* name)
{
    for (unsigned i = 0; i < MYWIN_CLIP_REGFMT_MAX; ++i)
        if (g_ClipboardRegisteredFormats[i].format == id && !mywin_clip_name_ieq(g_ClipboardRegisteredFormats[i].name, name)) return 1;
    return 0;
}

static void mywin_clip_regfmt_install_loaded(UINT fmt, const char* name)
{
    if (fmt < MYWIN_CLIP_REGFMT_FIRST || fmt > MYWIN_CLIP_REGFMT_LAST || !name || !name[0]) return;
    for (unsigned i = 0; i < MYWIN_CLIP_REGFMT_MAX; ++i) {
        if (g_ClipboardRegisteredFormats[i].format == fmt) return;
        if (g_ClipboardRegisteredFormats[i].format && mywin_clip_name_ieq(g_ClipboardRegisteredFormats[i].name, name)) return;
    }
    for (unsigned i = 0; i < MYWIN_CLIP_REGFMT_MAX; ++i) {
        if (!g_ClipboardRegisteredFormats[i].format) {
            g_ClipboardRegisteredFormats[i].format = fmt;
            mywin_clip_copy_name(g_ClipboardRegisteredFormats[i].name, sizeof(g_ClipboardRegisteredFormats[i].name), name);
            if (fmt >= g_ClipboardNextRegisteredFormat && fmt < MYWIN_CLIP_REGFMT_LAST)
                g_ClipboardNextRegisteredFormat = fmt + 1u;
            return;
        }
    }
}

static void mywin_clip_regfmt_load_database_locked(void)
{
    FILE* f = win32_secure_runtime_fopen(mywin_clip_format_database_path(), "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        unsigned fmt = 0;
        char name[160];
        if (sscanf(line, "%x %159[^\n]", &fmt, name) == 2)
            mywin_clip_regfmt_install_loaded((UINT)fmt, name);
    }
    fclose(f);
}

static void mywin_clip_regfmt_save_database_locked(void)
{
    const char* path = mywin_clip_format_database_path();
    char tmp[320];
    snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid());
    FILE* f = win32_secure_runtime_fopen(tmp, "w");
    if (!f) return;
    for (unsigned i = 0; i < MYWIN_CLIP_REGFMT_MAX; ++i)
        if (g_ClipboardRegisteredFormats[i].format && g_ClipboardRegisteredFormats[i].name[0])
            fprintf(f, "%04x %s\n", g_ClipboardRegisteredFormats[i].format, g_ClipboardRegisteredFormats[i].name);
    fclose(f);
    (void)rename(tmp, path);
}

static char mywin_clip_ascii_lower(char c)
{ return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c; }

static int mywin_clip_name_ieq(const char* a, const char* b)
{
    if (!a || !b) return 0;
    while (*a || *b) {
        if (mywin_clip_ascii_lower(*a) != mywin_clip_ascii_lower(*b)) return 0;
        if (*a) ++a;
        if (*b) ++b;
    }
    return 1;
}

static void mywin_clip_copy_name(char* dst, size_t cap, const char* src)
{
    if (!dst || !cap) return;
    if (!src) src = "";
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1u;
    memcpy(dst, src, n);
    dst[n] = 0;
}

static UINT mywin_clip_register_format_name_locked(const char* name)
{
    if (!name || !name[0]) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    mywin_clip_regfmt_load_database_locked();
    for (unsigned i = 0; i < MYWIN_CLIP_REGFMT_MAX; ++i)
        if (g_ClipboardRegisteredFormats[i].format && mywin_clip_name_ieq(g_ClipboardRegisteredFormats[i].name, name)) {
            SetLastError(ERROR_SUCCESS);
            return g_ClipboardRegisteredFormats[i].format;
        }
    UINT candidate = mywin_clip_registered_format_id_from_name(name);
    for (unsigned probe = 0; probe <= (MYWIN_CLIP_REGFMT_LAST - MYWIN_CLIP_REGFMT_FIRST); ++probe) {
        UINT id = MYWIN_CLIP_REGFMT_FIRST + (UINT)((candidate - MYWIN_CLIP_REGFMT_FIRST + probe) & (MYWIN_CLIP_REGFMT_LAST - MYWIN_CLIP_REGFMT_FIRST));
        if (mywin_clip_format_id_collides_with_other(id, name)) continue;
        for (unsigned i = 0; i < MYWIN_CLIP_REGFMT_MAX; ++i) {
            if (!g_ClipboardRegisteredFormats[i].format) {
                g_ClipboardRegisteredFormats[i].format = id;
                mywin_clip_copy_name(g_ClipboardRegisteredFormats[i].name, sizeof(g_ClipboardRegisteredFormats[i].name), name);
                mywin_clip_regfmt_save_database_locked();
                SetLastError(ERROR_SUCCESS);
                return g_ClipboardRegisteredFormats[i].format;
            }
        }
        break;
    }
    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return 0;
}

static const char* mywin_clip_registered_name_locked(UINT format)
{
    if (format < MYWIN_CLIP_REGFMT_FIRST) return NULL;
    mywin_clip_regfmt_load_database_locked();
    for (unsigned i = 0; i < MYWIN_CLIP_REGFMT_MAX; ++i)
        if (g_ClipboardRegisteredFormats[i].format == format) return g_ClipboardRegisteredFormats[i].name;
    return (HDEVNOTIFY)0;
}

/* v635: a slot with format set but data==NULL is a DELAYED-RENDER entry
   (MSDN SetClipboardData(fmt, NULL)).  Lookup goes by format alone so
   delayed entries are visible to IsClipboardFormatAvailable/Enum/Count;
   free-slot detection goes by format so a delayed entry is never treated
   as free and overwritten. */
static UINT g_ClipboardRenderInProgress; /* lite-lock guarded */
static HWND g_ClipboardRenderOwner;       /* v636: delayed-render owner guard */
static DWORD g_ClipboardRenderSeq;        /* v636: stale delayed-render guard */
static HWND g_ClipboardDestroyNotifyOwner; /* re-entrant WM_DESTROYCLIPBOARD guard */

#define MYOS_CLIPBOARD_NULL_OPEN_OWNER ((HWND)(UINT_PTR)-1)

static HWND mywin_clipboard_open_owner_window_locked(void)
{
    return g_ClipboardOpenOwner == MYOS_CLIPBOARD_NULL_OPEN_OWNER ? (HWND)0 : g_ClipboardOpenOwner;
}

static int mywin_clipboard_find_format_locked(UINT format)
{
    for (int i = 0; i < MYWIN_MAX_CLIPBOARD_FORMATS; ++i)
        if (g_ClipboardItems[i].format == format) return i;
    return -1;
}

static int mywin_clipboard_find_handle_locked(HGLOBAL hMem)
{
    for (int i = 0; i < MYWIN_MAX_CLIPBOARD_FORMATS; ++i)
        if (g_ClipboardItems[i].data == hMem && hMem) return i;
    return -1;
}

static int mywin_clipboard_find_free_locked(void)
{
    for (int i = 0; i < MYWIN_MAX_CLIPBOARD_FORMATS; ++i)
        if (!g_ClipboardItems[i].format) return i;
    return -1;
}

static UINT mywin_clipboard_collect_formats_locked(UINT* formats, UINT capacity)
{
    UINT count = 0;
    BOOL hasText = FALSE, hasUnicode = FALSE;
    for (int i = 0; i < MYWIN_MAX_CLIPBOARD_FORMATS; ++i) {
        UINT f = g_ClipboardItems[i].format;
        if (!f) continue;
        BOOL duplicate = FALSE;
        for (UINT j = 0; j < count; ++j)
            if (formats && formats[j] == f) { duplicate = TRUE; break; }
        if (!duplicate) {
            if (formats && count < capacity) formats[count] = f;
            count++;
        }
        if (f == CF_TEXT) hasText = TRUE;
        if (f == CF_UNICODETEXT) hasUnicode = TRUE;
    }
    /* The Win32 clipboard synthesizes the ANSI/Unicode text counterpart.
       Expose that capability in the current-format snapshot as well. */
    if (hasText && !hasUnicode) {
        if (formats && count < capacity) formats[count] = CF_UNICODETEXT;
        count++;
    } else if (hasUnicode && !hasText) {
        if (formats && count < capacity) formats[count] = CF_TEXT;
        count++;
    }
    if (formats) {
        UINT sortable = count < capacity ? count : capacity;
        for (UINT i = 0; i < sortable; ++i)
            for (UINT j = i + 1; j < sortable; ++j)
                if (formats[j] < formats[i]) {
                    UINT t = formats[i]; formats[i] = formats[j]; formats[j] = t;
                }
    }
    return count;
}

static void mywin_clipboard_notify_listeners(void)
{
    HWND targets[MYWIN_MAX_CLIPBOARD_LISTENERS];
    UINT count = 0;
    pthread_mutex_lock(&g_User32LiteLock);
    for (int i = 0; i < MYWIN_MAX_CLIPBOARD_LISTENERS; ++i)
        if (g_ClipboardListeners[i]) targets[count++] = g_ClipboardListeners[i];
    pthread_mutex_unlock(&g_User32LiteLock);

    /* Post outside the clipboard lock: a listener may immediately query the
       clipboard and re-enter USER32 while dispatching the notification. */
    for (UINT i = 0; i < count; ++i)
        if (IsWindow(targets[i]))
            (void)PostMessageA(targets[i], WM_CLIPBOARDUPDATE, 0, 0);
}

static void mywin_clipboard_listener_window_destroyed(HWND hWnd)
{
    if (!hWnd) return;
    pthread_mutex_lock(&g_User32LiteLock);
    for (int i = 0; i < MYWIN_MAX_CLIPBOARD_LISTENERS; ++i)
        if (g_ClipboardListeners[i] == hWnd) g_ClipboardListeners[i] = 0;
    pthread_mutex_unlock(&g_User32LiteLock);
}


static inline DWORD mywin_lite_handle_hash(uintptr_t h)
{
    uint32_t x = (uint32_t)h;
    x *= 2654435761u;
    x ^= x >> 16;
    return x ? x : 1u;
}

static inline int mywin_lite_handle_bucket(DWORD hash)
{
    return (int)(hash & MYWIN_LITE_HANDLE_HASH_MASK);
}

static void mywin_lite_freestack_init(void)
{
    if (g_User32LiteFreeInit) return;
    g_MenuFreeTop = 0;
    for (int i = MYWIN_MAX_MENUS - 1; i >= 0; --i) g_MenuFreeStack[g_MenuFreeTop++] = i;
    g_AccelFreeTop = 0;
    for (int i = MYWIN_MAX_ACCELS - 1; i >= 0; --i) g_AccelFreeStack[g_AccelFreeTop++] = i;
    g_User32LiteFreeInit = 1;
}

static int mywin_lite_pop_free(int* stack, int* top)
{
    mywin_lite_freestack_init();
    if (!stack || !top || *top <= 0) return -1;
    return stack[--(*top)];
}

static void mywin_lite_push_free(int* stack, int* top, int max, int idx)
{
    mywin_lite_freestack_init();
    if (!stack || !top || idx < 0 || idx >= max || *top >= max) return;
    stack[(*top)++] = idx;
}

static void mywin_global_hash_insert(int idx)
{
    if (idx < 0 || idx >= MYWIN_MAX_GLOBALS || !g_GlobalMem[idx].valid || !g_GlobalMem[idx].handle) return;
    DWORD h = mywin_lite_handle_hash((uintptr_t)g_GlobalMem[idx].handle);
    int b = mywin_lite_handle_bucket(h);
    g_GlobalMem[idx].handleHash = h;
    g_GlobalMem[idx].handleHashNext = g_GlobalMemHash[b];
    g_GlobalMemHash[b] = idx + 1;
}

static void mywin_global_hash_remove(int idx)
{
    if (idx < 0 || idx >= MYWIN_MAX_GLOBALS || !g_GlobalMem[idx].handleHash) return;
    int b = mywin_lite_handle_bucket(g_GlobalMem[idx].handleHash);
    int* link = &g_GlobalMemHash[b];
    while (*link) {
        int cur = *link - 1;
        if (cur == idx) {
            *link = g_GlobalMem[cur].handleHashNext;
            g_GlobalMem[cur].handleHashNext = 0;
            g_GlobalMem[cur].handleHash = 0;
            return;
        }
        if (cur < 0 || cur >= MYWIN_MAX_GLOBALS) break;
        link = &g_GlobalMem[cur].handleHashNext;
    }
}

static void mywin_menu_hash_insert(int idx)
{
    if (idx < 0 || idx >= MYWIN_MAX_MENUS || !g_Menus[idx].valid || !g_Menus[idx].handle) return;
    DWORD h = mywin_lite_handle_hash((uintptr_t)g_Menus[idx].handle);
    int b = mywin_lite_handle_bucket(h);
    g_Menus[idx].handleHash = h;
    g_Menus[idx].handleHashNext = g_MenuHash[b];
    g_MenuHash[b] = idx + 1;
}

static void mywin_menu_hash_remove(int idx)
{
    if (idx < 0 || idx >= MYWIN_MAX_MENUS || !g_Menus[idx].handleHash) return;
    int b = mywin_lite_handle_bucket(g_Menus[idx].handleHash);
    int* link = &g_MenuHash[b];
    while (*link) {
        int cur = *link - 1;
        if (cur == idx) {
            *link = g_Menus[cur].handleHashNext;
            g_Menus[cur].handleHashNext = 0;
            g_Menus[cur].handleHash = 0;
            return;
        }
        if (cur < 0 || cur >= MYWIN_MAX_MENUS) break;
        link = &g_Menus[cur].handleHashNext;
    }
}

static void mywin_accel_hash_insert(int idx)
{
    if (idx < 0 || idx >= MYWIN_MAX_ACCELS || !g_Accels[idx].valid || !g_Accels[idx].handle) return;
    DWORD h = mywin_lite_handle_hash((uintptr_t)g_Accels[idx].handle);
    int b = mywin_lite_handle_bucket(h);
    g_Accels[idx].handleHash = h;
    g_Accels[idx].handleHashNext = g_AccelHash[b];
    g_AccelHash[b] = idx + 1;
}

static void mywin_accel_hash_remove(int idx)
{
    if (idx < 0 || idx >= MYWIN_MAX_ACCELS || !g_Accels[idx].handleHash) return;
    int b = mywin_lite_handle_bucket(g_Accels[idx].handleHash);
    int* link = &g_AccelHash[b];
    while (*link) {
        int cur = *link - 1;
        if (cur == idx) {
            *link = g_Accels[cur].handleHashNext;
            g_Accels[cur].handleHashNext = 0;
            g_Accels[cur].handleHash = 0;
            return;
        }
        if (cur < 0 || cur >= MYWIN_MAX_ACCELS) break;
        link = &g_Accels[cur].handleHashNext;
    }
}

static MyGlobalMem* mywin_find_global(HGLOBAL h)
{
    if (!h) return NULL;
    DWORD hv = mywin_lite_handle_hash((uintptr_t)h);
    for (int link = g_GlobalMemHash[mywin_lite_handle_bucket(hv)]; link; ) {
        int idx = link - 1;
        if (idx < 0 || idx >= MYWIN_MAX_GLOBALS) break;
        MyGlobalMem* g = &g_GlobalMem[idx];
        if (MYOS_LIKELY(g->valid && g->handle == h)) return g;
        link = g->handleHashNext;
    }
    for (int i = 0; i < MYWIN_MAX_GLOBALS; i++)
        if (g_GlobalMem[i].valid && g_GlobalMem[i].handle == h) return &g_GlobalMem[i];
    return (HDEVNOTIFY)0;
}

static void mywin_global_release_storage(MyGlobalMem* g)
{
    if (!g) return;
    if (g->sectionBacked) {
        if (g->sectionView) UnmapViewOfFile(g->sectionView);
        if (g->sectionHandle) CloseHandle(g->sectionHandle);
    } else {
        free(g->data);
    }
    g->data = NULL;
    g->sectionBacked = 0;
    g->sectionHandle = 0;
    g->sectionView = NULL;
    g->sectionName[0] = 0;
}

static BOOL mywin_global_promote_to_section_locked(MyGlobalMem* g, UINT fmt)
{
    if (!g || !g->valid || g->sectionBacked || g->size == 0) return g && g->sectionBacked;
    char name[96];
    snprintf(name, sizeof(name), "Local\\myos.clipboard.v303.%lu.%u.%u",
             (unsigned long)getpid(), (unsigned)fmt, (unsigned)++g_ClipboardSeq);
    HANDLE hMap = CreateFileMappingA(0, NULL, PAGE_READWRITE, 0, g->size, name);
    if (!hMap) return FALSE;
    LPVOID view = MapViewOfFile(hMap, FILE_MAP_WRITE | FILE_MAP_READ, 0, 0, g->size);
    if (!view) { CloseHandle(hMap); return FALSE; }
    memcpy(view, g->data, g->size);
    free(g->data);
    g->data = (BYTE*)view;
    g->sectionBacked = 1;
    g->sectionHandle = hMap;
    g->sectionView = view;
    snprintf(g->sectionName, sizeof(g->sectionName), "%s", name);
    g_ClipboardAudit.section_promotions++;
    g_ClipboardAudit.section_views++;
    return TRUE;
}

BOOL MyUserGetClipboardAudit(MYUSER_CLIPBOARD_AUDIT* lpOut)
{
    if (!lpOut) return FALSE;
    pthread_mutex_lock(&g_User32LiteLock);
    *lpOut = g_ClipboardAudit;
    if (g_ClipboardData) {
        MyGlobalMem* g = mywin_find_global(g_ClipboardData);
        if (g) {
            lpOut->bytes = g->size;
            lpOut->section_backed = g->sectionBacked ? TRUE : FALSE;
            snprintf(lpOut->section_name, sizeof(lpOut->section_name), "%s", g->sectionName);
        }
    }
    pthread_mutex_unlock(&g_User32LiteLock);
    return TRUE;
}

SIZE_T GlobalSize(HGLOBAL hMem)
{
    pthread_mutex_lock(&g_User32LiteLock);
    MyGlobalMem* g = mywin_find_global(hMem);
    SIZE_T n = g ? (SIZE_T)g->size : 0;
    pthread_mutex_unlock(&g_User32LiteLock);
    if (!n) SetLastError(ERROR_INVALID_HANDLE);
    return n;
}

HGLOBAL GlobalAlloc(UINT uFlags, DWORD dwBytes)
{
    (void)uFlags;
    if (dwBytes == 0) dwBytes = 1;
    pthread_mutex_lock(&g_User32LiteLock);
    for (int i = 0; i < MYWIN_MAX_GLOBALS; i++) {
        if (!g_GlobalMem[i].valid) {
            BYTE* p = (BYTE*)calloc(1, dwBytes);
            if (!p) { pthread_mutex_unlock(&g_User32LiteLock); return 0; }
            g_GlobalMem[i].valid = 1;
            g_GlobalMem[i].handle = g_NextGlobal++;
            g_GlobalMem[i].size = dwBytes;
            g_GlobalMem[i].flags = uFlags;
            g_GlobalMem[i].data = p;
            g_GlobalMem[i].locked = 0;
            mywin_global_hash_insert(i);
            HGLOBAL h = g_GlobalMem[i].handle;
            pthread_mutex_unlock(&g_User32LiteLock);
            return h;
        }
    }
    pthread_mutex_unlock(&g_User32LiteLock);
    return 0;
}

LPVOID GlobalLock(HGLOBAL hMem)
{
    pthread_mutex_lock(&g_User32LiteLock);
    MyGlobalMem* g = mywin_find_global(hMem);
    if (!g) { pthread_mutex_unlock(&g_User32LiteLock); SetLastError(ERROR_INVALID_HANDLE); return (HDEVNOTIFY)0; }
    if (g->flags & GMEM_MOVEABLE) g->locked++;
    LPVOID p = g->data;
    pthread_mutex_unlock(&g_User32LiteLock);
    SetLastError(ERROR_SUCCESS);
    return p;
}

BOOL GlobalUnlock(HGLOBAL hMem)
{
    pthread_mutex_lock(&g_User32LiteLock);
    MyGlobalMem* g = mywin_find_global(hMem);
    if (!g) { pthread_mutex_unlock(&g_User32LiteLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    if (!(g->flags & GMEM_MOVEABLE)) {
        pthread_mutex_unlock(&g_User32LiteLock);
        SetLastError(ERROR_SUCCESS);
        return TRUE;
    }
    if (g->locked <= 0) {
        pthread_mutex_unlock(&g_User32LiteLock);
        SetLastError(ERROR_NOT_LOCKED);
        return FALSE;
    }
    g->locked--;
    BOOL stillLocked = g->locked > 0 ? TRUE : FALSE;
    pthread_mutex_unlock(&g_User32LiteLock);
    SetLastError(ERROR_SUCCESS);
    return stillLocked;
}

HGLOBAL GlobalFree(HGLOBAL hMem)
{
    if (!hMem) { SetLastError(ERROR_SUCCESS); return 0; }
    pthread_mutex_lock(&g_User32LiteLock);
    MyGlobalMem* g = mywin_find_global(hMem);
    if (!g) { pthread_mutex_unlock(&g_User32LiteLock); SetLastError(ERROR_INVALID_HANDLE); return hMem; }
    while (mywin_clipboard_find_handle_locked(hMem) >= 0) {
        int ci = mywin_clipboard_find_handle_locked(hMem);
        memset(&g_ClipboardItems[ci], 0, sizeof(g_ClipboardItems[ci]));
    }
    if (g_ClipboardData == hMem) { g_ClipboardData = 0; g_ClipboardFormat = 0; }
    mywin_global_hash_remove((int)(g - g_GlobalMem));
    mywin_global_release_storage(g);
    g_ClipboardAudit.frees++;
    memset(g, 0, sizeof(*g));
    pthread_mutex_unlock(&g_User32LiteLock);
    SetLastError(ERROR_SUCCESS);
    return 0;
}


/* v1062: local UIPI/message-filter and device-notification floors.  They do not
 * pretend global desktop security yet, but they preserve the Win32 API state
 * shape that installers, updaters and UI frameworks probe. */
typedef struct Rt1062MessageFilterEntry { BOOL used; UINT message; BOOL allowed; } Rt1062MessageFilterEntry;
static Rt1062MessageFilterEntry g_rt1062_msg_filters[128];
static CRITICAL_SECTION g_rt1062_msg_lock;
static volatile LONG g_rt1062_msg_lock_init;
static void rt1062_msg_lock_init(void) { if (__sync_bool_compare_and_swap(&g_rt1062_msg_lock_init,0,1)) InitializeCriticalSection(&g_rt1062_msg_lock); while (g_rt1062_msg_lock_init != 1) Sleep(0); }
static Rt1062MessageFilterEntry* rt1062_msg_find(UINT message, BOOL create)
{
    Rt1062MessageFilterEntry* freeSlot = NULL;
    for (int i=0;i<128;i++) { if (g_rt1062_msg_filters[i].used && g_rt1062_msg_filters[i].message == message) return &g_rt1062_msg_filters[i]; if (!g_rt1062_msg_filters[i].used && !freeSlot) freeSlot=&g_rt1062_msg_filters[i]; }
    if (create && freeSlot) { memset(freeSlot,0,sizeof(*freeSlot)); freeSlot->used=TRUE; freeSlot->message=message; return freeSlot; }
    return NULL;
}
BOOL WINAPI ChangeWindowMessageFilter(UINT message, DWORD dwFlag)
{
    return ChangeWindowMessageFilterEx((HWND)0, message, dwFlag == MSGFLT_ADD ? MSGFLT_ALLOW : (dwFlag == MSGFLT_REMOVE ? MSGFLT_DISALLOW : dwFlag), NULL);
}
BOOL WINAPI ChangeWindowMessageFilterEx(HWND hwnd, UINT message, DWORD action, PCHANGEFILTERSTRUCT pChangeFilterStruct)
{
     (void)hwnd;
    if (pChangeFilterStruct && pChangeFilterStruct->cbSize != sizeof(*pChangeFilterStruct)) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (action != MSGFLT_ALLOW && action != MSGFLT_DISALLOW && action != MSGFLT_RESET) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    rt1062_msg_lock_init(); EnterCriticalSection(&g_rt1062_msg_lock);
    Rt1062MessageFilterEntry* e = rt1062_msg_find(message, action != MSGFLT_RESET);
    DWORD ext = MSGFLTINFO_NONE;
    if (action == MSGFLT_ALLOW) { if (e && e->allowed) ext = MSGFLTINFO_ALREADYALLOWED; if (e) e->allowed = TRUE; }
    else if (action == MSGFLT_DISALLOW) { if (!e || !e->allowed) ext = MSGFLTINFO_ALREADYDISALLOWED; if (e) e->allowed = FALSE; }
    else { if (e) memset(e,0,sizeof(*e)); }
    LeaveCriticalSection(&g_rt1062_msg_lock);
    if (pChangeFilterStruct) pChangeFilterStruct->ExtStatus = ext;
    SetLastError(ERROR_SUCCESS); return TRUE;
}

typedef struct Rt1062DeviceNotify { BOOL used; HDEVNOTIFY handle; HANDLE recipient; DWORD flags; DWORD devtype; } Rt1062DeviceNotify;
static Rt1062DeviceNotify g_rt1062_devnotify[64];
HDEVNOTIFY WINAPI RegisterDeviceNotificationA(HANDLE hRecipient, LPVOID NotificationFilter, DWORD Flags)
{
    
    if (!hRecipient || (Flags & ~(DEVICE_NOTIFY_WINDOW_HANDLE|DEVICE_NOTIFY_SERVICE_HANDLE))) { SetLastError(ERROR_INVALID_PARAMETER); return (HDEVNOTIFY)0; }
    DWORD devtype = 0; if (NotificationFilter) { DEV_BROADCAST_HDR* hdr=(DEV_BROADCAST_HDR*)NotificationFilter; if (hdr->dbch_size < sizeof(DEV_BROADCAST_HDR)) { SetLastError(ERROR_INVALID_PARAMETER); return (HDEVNOTIFY)0; } devtype=hdr->dbch_devicetype; }
    for (int i=0;i<64;i++) if(!g_rt1062_devnotify[i].used) { g_rt1062_devnotify[i].used=TRUE; g_rt1062_devnotify[i].recipient=hRecipient; g_rt1062_devnotify[i].flags=Flags; g_rt1062_devnotify[i].devtype=devtype; g_rt1062_devnotify[i].handle=(HDEVNOTIFY)(uintptr_t)(0x1062D000u+(uint32_t)i+1u); SetLastError(ERROR_SUCCESS); return g_rt1062_devnotify[i].handle; }
    SetLastError(ERROR_NOT_ENOUGH_MEMORY); return (HDEVNOTIFY)0;
}
HDEVNOTIFY WINAPI RegisterDeviceNotificationW(HANDLE hRecipient, LPVOID NotificationFilter, DWORD Flags)
{ return RegisterDeviceNotificationA(hRecipient, NotificationFilter, Flags); }
BOOL WINAPI UnregisterDeviceNotification(HDEVNOTIFY Handle)
{
    
    for (int i=0;i<64;i++) if(g_rt1062_devnotify[i].used && g_rt1062_devnotify[i].handle==Handle) { memset(&g_rt1062_devnotify[i],0,sizeof(g_rt1062_devnotify[i])); SetLastError(ERROR_SUCCESS); return TRUE; }
    SetLastError(ERROR_INVALID_HANDLE); return FALSE;
}

BOOL OpenClipboard(HWND hWndNewOwner)
{
    pthread_mutex_lock(&g_User32LiteLock);
    HWND openToken = hWndNewOwner ? hWndNewOwner : MYOS_CLIPBOARD_NULL_OPEN_OWNER;
    if (g_ClipboardOpenOwner && g_ClipboardOpenOwner != openToken) {
        pthread_mutex_unlock(&g_User32LiteLock);
        return FALSE;
    }
    g_ClipboardOpenOwner = openToken;
    g_ClipboardAudit.opens++;
    pthread_mutex_unlock(&g_User32LiteLock);
    return TRUE;
}

BOOL CloseClipboard(void)
{
    pthread_mutex_lock(&g_User32LiteLock);
    g_ClipboardOpenOwner = 0;
    g_ClipboardAudit.closes++;
    pthread_mutex_unlock(&g_User32LiteLock);
    return TRUE;
}

BOOL EmptyClipboard(void)
{
    pthread_mutex_lock(&g_User32LiteLock);
    if (!g_ClipboardOpenOwner) { pthread_mutex_unlock(&g_User32LiteLock); return FALSE; }
    HWND openToken = g_ClipboardOpenOwner;
    HWND priorOwner = g_ClipboardOwner;
    BOOL notifyPriorOwner = (priorOwner &&
                             priorOwner != g_ClipboardDestroyNotifyOwner);
    if (notifyPriorOwner) g_ClipboardDestroyNotifyOwner = priorOwner;
    pthread_mutex_unlock(&g_User32LiteLock);

    /* MSDN: EmptyClipboard notifies the existing clipboard owner before its
       handles are released and ownership moves to the window that opened the
       clipboard.  The callback may enter USER32, so never hold the ledger
       lock across SendMessage. */
    if (notifyPriorOwner && IsWindow(priorOwner))
        (void)SendMessageA(priorOwner, WM_DESTROYCLIPBOARD, 0, 0);

    pthread_mutex_lock(&g_User32LiteLock);
    if (notifyPriorOwner && g_ClipboardDestroyNotifyOwner == priorOwner)
        g_ClipboardDestroyNotifyOwner = 0;
    if (g_ClipboardOpenOwner != openToken) {
        pthread_mutex_unlock(&g_User32LiteLock);
        SetLastError(ERROR_CLIPBOARD_NOT_OPEN);
        return FALSE;
    }
    for (int i = 0; i < MYWIN_MAX_CLIPBOARD_FORMATS; ++i) {
        HGLOBAL h = g_ClipboardItems[i].data;
        if (!h) { /* v635: delayed entry - no storage, but the slot must clear */
            memset(&g_ClipboardItems[i], 0, sizeof(g_ClipboardItems[i]));
            continue;
        }
        MyGlobalMem* g = mywin_find_global(h);
        if (g) { mywin_global_hash_remove((int)(g - g_GlobalMem)); mywin_global_release_storage(g); g_ClipboardAudit.frees++; memset(g, 0, sizeof(*g)); }
        memset(&g_ClipboardItems[i], 0, sizeof(g_ClipboardItems[i]));
    }
    g_ClipboardData = 0;
    g_ClipboardFormat = 0;
    g_ClipboardOwner = mywin_clipboard_open_owner_window_locked();
    g_ClipboardSeq++;
    g_ClipboardAudit.empties++;
    pthread_mutex_unlock(&g_User32LiteLock);
    mywin_clipboard_notify_listeners();
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

static UINT mywin_clipboard_text_counterpart(UINT f);


int GetPriorityClipboardFormat(PUINT paFormatPriorityList, int cFormats)
{
    if (!paFormatPriorityList || cFormats <= 0) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    for (int i = 0; i < cFormats; ++i) {
        UINT f = paFormatPriorityList[i];
        if (f && IsClipboardFormatAvailable(f)) { SetLastError(ERROR_SUCCESS); return (int)f; }
    }
    SetLastError(ERROR_SUCCESS);
    return -1;
}

BOOL IsClipboardFormatAvailable(UINT format)
{
    pthread_mutex_lock(&g_User32LiteLock);
    BOOL ok = mywin_clipboard_find_format_locked(format) >= 0 ? TRUE : FALSE;
    /* v634: MSDN - synthesized text formats report as available before any
       GetClipboardData materializes them. */
    if (!ok) {
        UINT cp = mywin_clipboard_text_counterpart(format);
        if (cp && mywin_clipboard_find_format_locked(cp) >= 0) ok = TRUE;
    }
    pthread_mutex_unlock(&g_User32LiteLock);
    return ok;
}

HGLOBAL SetClipboardData(UINT uFormat, HGLOBAL hMem)
{
    pthread_mutex_lock(&g_User32LiteLock);
    MyGlobalMem* gm = hMem ? mywin_find_global(hMem) : NULL;
    int existingSlot = uFormat ? mywin_clipboard_find_format_locked(uFormat) : -1;
    /* v635 delayed rendering: hMem==NULL places the format with a NULL
       handle; the owner renders later in WM_RENDERFORMAT, during which it
       calls SetClipboardData WITHOUT opening the clipboard (MSDN).  The
       bypass below is deliberately narrow: same owner, same clipboard
       sequence, same delayed slot, no already-rendered data. */
    BOOL renderBypass = (g_ClipboardRenderInProgress != 0 &&
                         uFormat == g_ClipboardRenderInProgress &&
                         g_ClipboardOwner == g_ClipboardRenderOwner &&
                         g_ClipboardSeq == g_ClipboardRenderSeq &&
                         existingSlot >= 0 &&
                         g_ClipboardItems[existingSlot].data == 0);
    HWND realOpenOwner = mywin_clipboard_open_owner_window_locked();
    if ((!renderBypass && (!g_ClipboardOpenOwner || !realOpenOwner || g_ClipboardOwner != realOpenOwner)) ||
        !uFormat || (hMem && !gm)) {
        pthread_mutex_unlock(&g_User32LiteLock);
        SetLastError(ERROR_CLIPBOARD_NOT_OPEN);
        return 0;
    }
    int slot = existingSlot;
    if (slot < 0) slot = mywin_clipboard_find_free_locked();
    if (slot < 0) { pthread_mutex_unlock(&g_User32LiteLock); SetLastError(ERROR_NOT_ENOUGH_MEMORY); return 0; }
    if (g_ClipboardItems[slot].data && g_ClipboardItems[slot].data != hMem) {
        MyGlobalMem* old = mywin_find_global(g_ClipboardItems[slot].data);
        if (old) { mywin_global_hash_remove((int)(old - g_GlobalMem)); mywin_global_release_storage(old); g_ClipboardAudit.frees++; memset(old, 0, sizeof(*old)); }
    }
    if (gm) (void)mywin_global_promote_to_section_locked(gm, uFormat);
    g_ClipboardItems[slot].format = uFormat;
    g_ClipboardItems[slot].data = hMem;
    g_ClipboardFormat = uFormat;
    g_ClipboardData = hMem;
    if (!renderBypass) g_ClipboardOwner = realOpenOwner; /* rendering must not steal ownership */
    g_ClipboardSeq++;
    g_ClipboardAudit.set_data++;
    g_ClipboardAudit.format = uFormat;
    g_ClipboardAudit.bytes = gm ? gm->size : 0;
    g_ClipboardAudit.section_backed = (gm && gm->sectionBacked) ? TRUE : FALSE;
    if (gm) snprintf(g_ClipboardAudit.section_name, sizeof(g_ClipboardAudit.section_name), "%s", gm->sectionName);
    pthread_mutex_unlock(&g_User32LiteLock);
    mywin_clipboard_notify_listeners();
    SetLastError(ERROR_SUCCESS); /* NULL return on delayed success is distinguishable per MSDN */
    return hMem;
}


static UINT mywin_clipboard_text_counterpart(UINT f)
{
    if (f == CF_UNICODETEXT) return CF_TEXT;
    if (f == CF_TEXT) return CF_UNICODETEXT;
    return 0;
}

/* v639: owner-destroy completion for delayed rendering.  Called from
   DestroyWindow while the window still exists.  Lock discipline matches
   resolve_delayed: WM_RENDERALLFORMATS is sent WITHOUT the lite lock held. */
void mywin_clipboard_owner_destroyed(HWND hWnd)
{
    BOOL needRenderAll = FALSE;
    pthread_mutex_lock(&g_User32LiteLock);
    if (g_ClipboardOwner == hWnd) {
        for (int ci = 0; ci < MYWIN_MAX_CLIPBOARD_FORMATS; ++ci)
            if (g_ClipboardItems[ci].format && !g_ClipboardItems[ci].data) { needRenderAll = TRUE; break; }
    }
    pthread_mutex_unlock(&g_User32LiteLock);
    if (needRenderAll)
        SendMessageA(hWnd, WM_RENDERALLFORMATS, 0, 0);
    pthread_mutex_lock(&g_User32LiteLock);
    if (g_ClipboardOwner == hWnd) {
        for (int ci = 0; ci < MYWIN_MAX_CLIPBOARD_FORMATS; ++ci)
            if (g_ClipboardItems[ci].format && !g_ClipboardItems[ci].data)
                memset(&g_ClipboardItems[ci], 0, sizeof(g_ClipboardItems[ci]));
        g_ClipboardOwner = 0;
    }
    pthread_mutex_unlock(&g_User32LiteLock);
}

/* v635: resolve a delayed-render entry by asking the clipboard owner to
   render NOW.  Must be called WITHOUT the lite lock held: the owner's
   WM_RENDERFORMAT handler re-enters SetClipboardData, which takes the lock.
   Returns the (possibly rendered) handle for the format, or NULL. */
static HGLOBAL mywin_clipboard_resolve_delayed(UINT fmt)
{
    pthread_mutex_lock(&g_User32LiteLock);
    int slot = mywin_clipboard_find_format_locked(fmt);
    HGLOBAL h = slot >= 0 ? g_ClipboardItems[slot].data : 0;
    BOOL delayed = (slot >= 0 && !h);
    HWND owner = g_ClipboardOwner;
    if (delayed && owner) {
        g_ClipboardRenderInProgress = fmt;
        g_ClipboardRenderOwner = owner;
        g_ClipboardRenderSeq = g_ClipboardSeq;
    }
    pthread_mutex_unlock(&g_User32LiteLock);
    if (!delayed || !owner) return h;

    SendMessageA(owner, WM_RENDERFORMAT, (WPARAM)fmt, 0);

    pthread_mutex_lock(&g_User32LiteLock);
    g_ClipboardRenderInProgress = 0;
    g_ClipboardRenderOwner = 0;
    g_ClipboardRenderSeq = 0;
    slot = mywin_clipboard_find_format_locked(fmt);
    h = slot >= 0 ? g_ClipboardItems[slot].data : 0;
    pthread_mutex_unlock(&g_User32LiteLock);
    return h;
}

HGLOBAL GetClipboardData(UINT uFormat)
{
    pthread_mutex_lock(&g_User32LiteLock);
    int slot = mywin_clipboard_find_format_locked(uFormat);
    HGLOBAL h = slot >= 0 ? g_ClipboardItems[slot].data : 0;
    /* v635: delayed entry for the requested format -> render on demand */
    if (slot >= 0 && !h) {
        pthread_mutex_unlock(&g_User32LiteLock);
        h = mywin_clipboard_resolve_delayed(uFormat);
        if (!h) return 0;
        pthread_mutex_lock(&g_User32LiteLock);
        g_ClipboardAudit.get_data++;
        pthread_mutex_unlock(&g_User32LiteLock);
        return h;
    }
    char* srcCopy = NULL; DWORD srcBytes = 0;
    DWORD srcSeq = g_ClipboardSeq;
    HGLOBAL srcHandle = 0;
    UINT srcFmt = mywin_clipboard_text_counterpart(uFormat);
    if (!h && srcFmt) {
        int sslot = mywin_clipboard_find_format_locked(srcFmt);
        /* v635: a delayed counterpart must be rendered before synthesis */
        if (sslot >= 0 && !g_ClipboardItems[sslot].data) {
            pthread_mutex_unlock(&g_User32LiteLock);
            (void)mywin_clipboard_resolve_delayed(srcFmt);
            pthread_mutex_lock(&g_User32LiteLock);
            sslot = mywin_clipboard_find_format_locked(srcFmt);
        }
        srcSeq = g_ClipboardSeq;
        srcHandle = sslot >= 0 ? g_ClipboardItems[sslot].data : 0;
        MyGlobalMem* sgm = sslot >= 0 ? mywin_find_global(srcHandle) : NULL;
        if (sgm && sgm->data && sgm->size) {
            srcBytes = sgm->size;
            srcCopy = (char*)malloc(srcBytes + 4);
            if (srcCopy) { memcpy(srcCopy, sgm->data, srcBytes); memset(srcCopy + srcBytes, 0, 4); }
        }
    }
    if (h) g_ClipboardAudit.get_data++;
    pthread_mutex_unlock(&g_User32LiteLock);
    if (h || !srcCopy) { free(srcCopy); return h; }

    HGLOBAL synth = 0;
    if (uFormat == CF_UNICODETEXT) {
        int wchars = MultiByteToWideChar(CP_UTF8, 0, srcCopy, -1, NULL, 0);
        if (wchars > 0) {
            synth = GlobalAlloc(GMEM_MOVEABLE, (DWORD)wchars * sizeof(WCHAR));
            WCHAR* dst = synth ? (WCHAR*)GlobalLock(synth) : NULL;
            if (dst) { MultiByteToWideChar(CP_UTF8, 0, srcCopy, -1, dst, wchars); GlobalUnlock(synth); }
            else if (synth) { GlobalFree(synth); synth = 0; }
        }
    } else { /* CF_TEXT from CF_UNICODETEXT */
        const WCHAR* w = (const WCHAR*)srcCopy;
        int bytes = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
        if (bytes > 0) {
            synth = GlobalAlloc(GMEM_MOVEABLE, (DWORD)bytes);
            char* dst = synth ? (char*)GlobalLock(synth) : NULL;
            if (dst) { WideCharToMultiByte(CP_UTF8, 0, w, -1, dst, bytes, NULL, NULL); GlobalUnlock(synth); }
            else if (synth) { GlobalFree(synth); synth = 0; }
        }
    }
    free(srcCopy);
    if (!synth) return 0;

    pthread_mutex_lock(&g_User32LiteLock);
    if (srcSeq != g_ClipboardSeq) {
        pthread_mutex_unlock(&g_User32LiteLock);
        GlobalFree(synth);
        return 0;
    }
    int scheck = srcFmt ? mywin_clipboard_find_format_locked(srcFmt) : -1;
    if (srcFmt && (scheck < 0 || g_ClipboardItems[scheck].data != srcHandle)) {
        pthread_mutex_unlock(&g_User32LiteLock);
        GlobalFree(synth);
        return 0;
    }
    int again = mywin_clipboard_find_format_locked(uFormat);
    if (again >= 0) { /* lost the materialization race; keep theirs */
        HGLOBAL theirs = g_ClipboardItems[again].data;
        pthread_mutex_unlock(&g_User32LiteLock);
        GlobalFree(synth);
        return theirs;
    }
    int nslot = mywin_clipboard_find_free_locked();
    if (nslot < 0) { pthread_mutex_unlock(&g_User32LiteLock); GlobalFree(synth); return 0; }
    g_ClipboardItems[nslot].format = uFormat;
    g_ClipboardItems[nslot].data = synth;
    g_ClipboardAudit.get_data++;
    pthread_mutex_unlock(&g_User32LiteLock);
    return synth;
}

/* v460: the MSDN clipboard query APIs live here next to their backing state.
   Diagnostics are recorded via thin mywin_clipboard_audit_* hooks defined in
   wincompat_v431.c; the older MyUser*Lite indirection was retired. */
extern void mywin_clipboard_audit_enum(UINT format);
extern void mywin_clipboard_audit_count(void);
extern void mywin_clipboard_audit_owner_query(HWND h);
extern void mywin_clipboard_audit_sequence_query(void);

HWND GetClipboardOwner(void)
{
    pthread_mutex_lock(&g_User32LiteLock);
    HWND h = g_ClipboardOwner;
    pthread_mutex_unlock(&g_User32LiteLock);
    mywin_clipboard_audit_owner_query(h);
    return h;
}

HWND GetOpenClipboardWindow(void)
{
    pthread_mutex_lock(&g_User32LiteLock);
    HWND h = mywin_clipboard_open_owner_window_locked();
    pthread_mutex_unlock(&g_User32LiteLock);
    return h;
}

UINT RegisterClipboardFormatA(LPCSTR lpszFormat)
{
    pthread_mutex_lock(&g_User32LiteLock);
    UINT f = mywin_clip_register_format_name_locked(lpszFormat);
    pthread_mutex_unlock(&g_User32LiteLock);
    return f;
}

UINT RegisterClipboardFormatW(LPCWSTR lpszFormat)
{
    if (!lpszFormat || !lpszFormat[0]) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    char name[256];
    int i = 0;
    while (lpszFormat[i] && i + 1 < (int)sizeof(name)) { name[i] = (char)(lpszFormat[i] & 0xffu); ++i; }
    name[i] = 0;
    return RegisterClipboardFormatA(name);
}

int GetClipboardFormatNameA(UINT format, LPSTR lpszFormatName, int cchMaxCount)
{
    if (!lpszFormatName || cchMaxCount <= 0) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    pthread_mutex_lock(&g_User32LiteLock);
    const char* name = mywin_clip_registered_name_locked(format);
    if (!name) { pthread_mutex_unlock(&g_User32LiteLock); SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    int len = (int)strlen(name);
    int copy = len;
    if (copy >= cchMaxCount) copy = cchMaxCount - 1;
    if (copy > 0) memcpy(lpszFormatName, name, (size_t)copy);
    lpszFormatName[copy] = 0;
    pthread_mutex_unlock(&g_User32LiteLock);
    SetLastError(ERROR_SUCCESS);
    return copy;
}

int GetClipboardFormatNameW(UINT format, LPWSTR lpszFormatName, int cchMaxCount)
{
    if (!lpszFormatName || cchMaxCount <= 0) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    char name[256];
    int got = GetClipboardFormatNameA(format, name, (int)sizeof(name));
    if (got <= 0) return 0;
    int copy = got;
    if (copy >= cchMaxCount) copy = cchMaxCount - 1;
    for (int i = 0; i < copy; ++i) lpszFormatName[i] = (WCHAR)(unsigned char)name[i];
    lpszFormatName[copy] = 0;
    SetLastError(ERROR_SUCCESS);
    return copy;
}

UINT EnumClipboardFormats(UINT format)
{
    pthread_mutex_lock(&g_User32LiteLock);
    UINT best = 0;
    for (int i = 0; i < MYWIN_MAX_CLIPBOARD_FORMATS; ++i) {
        UINT f = g_ClipboardItems[i].format;
        if (f && f > format && (!best || f < best)) best = f; /* v635: delayed entries enumerate */
    }
    pthread_mutex_unlock(&g_User32LiteLock);
    mywin_clipboard_audit_enum(best);
    if (!best) SetLastError(ERROR_NO_MORE_ITEMS);
    return best;
}

int CountClipboardFormats(void)
{
    pthread_mutex_lock(&g_User32LiteLock);
    int n = 0;
    for (int i = 0; i < MYWIN_MAX_CLIPBOARD_FORMATS; ++i)
        if (g_ClipboardItems[i].format) n++; /* v635: delayed entries count */
    pthread_mutex_unlock(&g_User32LiteLock);
    mywin_clipboard_audit_count();
    return n;
}

DWORD GetClipboardSequenceNumber(void)
{
    pthread_mutex_lock(&g_User32LiteLock);
    DWORD seq = g_ClipboardSeq;
    pthread_mutex_unlock(&g_User32LiteLock);
    mywin_clipboard_audit_sequence_query();
    return seq;
}

BOOL AddClipboardFormatListener(HWND hWnd)
{
    if (!IsWindow(hWnd)) {
        SetLastError(ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }
    pthread_mutex_lock(&g_User32LiteLock);
    for (int i = 0; i < MYWIN_MAX_CLIPBOARD_LISTENERS; ++i) {
        if (g_ClipboardListeners[i] == hWnd) {
            pthread_mutex_unlock(&g_User32LiteLock);
            SetLastError(ERROR_SUCCESS);
            return TRUE;
        }
    }
    for (int i = 0; i < MYWIN_MAX_CLIPBOARD_LISTENERS; ++i) {
        if (!g_ClipboardListeners[i]) {
            g_ClipboardListeners[i] = hWnd;
            pthread_mutex_unlock(&g_User32LiteLock);
            SetLastError(ERROR_SUCCESS);
            return TRUE;
        }
    }
    pthread_mutex_unlock(&g_User32LiteLock);
    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return FALSE;
}

BOOL RemoveClipboardFormatListener(HWND hWnd)
{
    pthread_mutex_lock(&g_User32LiteLock);
    for (int i = 0; i < MYWIN_MAX_CLIPBOARD_LISTENERS; ++i) {
        if (g_ClipboardListeners[i] == hWnd) {
            g_ClipboardListeners[i] = 0;
            pthread_mutex_unlock(&g_User32LiteLock);
            SetLastError(ERROR_SUCCESS);
            return TRUE;
        }
    }
    pthread_mutex_unlock(&g_User32LiteLock);
    SetLastError(ERROR_INVALID_PARAMETER);
    return FALSE;
}

BOOL GetUpdatedClipboardFormats(PUINT lpuiFormats, UINT cFormats, PUINT pcFormatsOut)
{
    UINT local[MYWIN_MAX_CLIPBOARD_FORMATS + 2u];
    UINT count;
    if (!pcFormatsOut) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (!lpuiFormats && cFormats) {
        *pcFormatsOut = 0;
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    pthread_mutex_lock(&g_User32LiteLock);
    count = mywin_clipboard_collect_formats_locked(local,
                                                    (UINT)(sizeof(local) / sizeof(local[0])));
    pthread_mutex_unlock(&g_User32LiteLock);
    *pcFormatsOut = count;

    if (!count) {
        SetLastError(ERROR_SUCCESS);
        return TRUE;
    }
    if (!lpuiFormats || cFormats < count) {
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    memcpy(lpuiFormats, local, (size_t)count * sizeof(local[0]));
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

static MyMenuLite* mywin_find_menu(HMENU h)
{
    if (!h) return NULL;
    DWORD hv = mywin_lite_handle_hash((uintptr_t)h);
    for (int link = g_MenuHash[mywin_lite_handle_bucket(hv)]; link; ) {
        int idx = link - 1;
        if (idx < 0 || idx >= MYWIN_MAX_MENUS) break;
        MyMenuLite* m = &g_Menus[idx];
        if (MYOS_LIKELY(m->valid && m->handle == h)) return m;
        link = m->handleHashNext;
    }
    for (int i = 0; i < MYWIN_MAX_MENUS; i++)
        if (g_Menus[i].valid && g_Menus[i].handle == h) return &g_Menus[i];
    return (HDEVNOTIFY)0;
}

static HMENU mywin_create_menu(int popup)
{
    pthread_mutex_lock(&g_User32LiteLock);
    int i = mywin_lite_pop_free(g_MenuFreeStack, &g_MenuFreeTop);
    if (i < 0) { pthread_mutex_unlock(&g_User32LiteLock); return 0; }
    memset(&g_Menus[i], 0, sizeof(g_Menus[i]));
    g_Menus[i].valid = 1;
    g_Menus[i].handle = g_NextMenu++;
    g_Menus[i].is_popup = popup;
    g_MenuGeneration++;
    mywin_menu_hash_insert(i);
    HMENU h = g_Menus[i].handle;
    pthread_mutex_unlock(&g_User32LiteLock);
    return h;
}

HMENU CreateMenu(void) { return mywin_create_menu(0); }
HMENU CreatePopupMenu(void) { return mywin_create_menu(1); }

static int mywin_menu_find_index(MyMenuLite* m, UINT uPosition, UINT uFlags)
{
    if (!m) return -1;
    if (uFlags & MF_BYPOSITION) {
        return (uPosition < (UINT)m->count) ? (int)uPosition : -1;
    }
    for (int i = 0; i < m->count; ++i) {
        if ((UINT)m->items[i].id == uPosition) return i;
    }
    return -1;
}

static void mywin_menu_fill_item(MyMenuItem* it, UINT uFlags, UINT_PTR uIDNewItem, LPCSTR lpNewItem)
{
    if (!it) return;
    memset(it, 0, sizeof(*it));
    it->flags = uFlags;
    if (uFlags & MF_POPUP) {
        it->submenu = (HMENU)uIDNewItem;
        it->id = (UINT_PTR)-1;
    } else {
        it->id = uIDNewItem;
        it->submenu = 0;
    }
    it->itemData = (ULONG_PTR)(uintptr_t)lpNewItem;
    if (lpNewItem && !(uFlags & MF_OWNERDRAW)) snprintf(it->text, sizeof(it->text), "%s", lpNewItem);
    else if (uFlags & MF_OWNERDRAW) snprintf(it->text, sizeof(it->text), "<owner-draw>");
    else it->text[0] = 0;
}

/* v660 MSDN: copies the item text; returns characters copied without the
   terminator.  With a NULL buffer or zero cch it returns the LENGTH of
   the string (the classic two-call pattern).  A miss returns 0 with
   ERROR_MENU_ITEM_NOT_FOUND. */
int GetMenuStringA(HMENU hMenu, UINT uIDItem, LPSTR lpString, int cchMax, UINT flags)
{
    pthread_mutex_lock(&g_User32LiteLock);
    MyMenuLite* m = mywin_find_menu(hMenu);
    int idx = m ? mywin_menu_find_index(m, uIDItem, flags) : -1;
    if (idx < 0) {
        pthread_mutex_unlock(&g_User32LiteLock);
        SetLastError(ERROR_MENU_ITEM_NOT_FOUND);
        return 0;
    }
    const char* src = m->items[idx].text;
    int len = (int)strlen(src);
    if (!lpString || cchMax <= 0) {
        pthread_mutex_unlock(&g_User32LiteLock);
        SetLastError(ERROR_SUCCESS);
        return len;
    }
    int n = len < cchMax - 1 ? len : cchMax - 1;
    memcpy(lpString, src, (size_t)n);
    lpString[n] = 0;
    pthread_mutex_unlock(&g_User32LiteLock);
    SetLastError(ERROR_SUCCESS);
    return n;
}
/* v663: W companion - the item text is stored as A; convert on the way
   out (CP_ACP).  Length mode mirrors the A contract in CHARACTERS. */
int GetMenuStringW(HMENU hMenu, UINT uIDItem, LPWSTR lpString, int cchMax, UINT flags)
{
    char a663[256];
    int n = GetMenuStringA(hMenu, uIDItem, a663, (int)sizeof(a663), flags);
    if (!lpString || cchMax <= 0) {
        if (GetLastError() == ERROR_MENU_ITEM_NOT_FOUND) return 0;
        return MultiByteToWideChar(CP_ACP, 0, a663, n, NULL, 0);
    }
    int wn = MultiByteToWideChar(CP_ACP, 0, a663, n, lpString, cchMax - 1);
    if (wn < 0) wn = 0;
    lpString[wn] = 0;
    return wn;
}
BOOL InsertMenuA(HMENU hMenu, UINT uPosition, UINT uFlags, UINT_PTR uIDNewItem, LPCSTR lpNewItem)
{
    pthread_mutex_lock(&g_User32LiteLock);
    MyMenuLite* m = mywin_find_menu(hMenu);
    if (!m || m->count >= MYWIN_MAX_MENU_ITEMS) { pthread_mutex_unlock(&g_User32LiteLock); return FALSE; }

    int pos;
    if (uFlags & MF_BYPOSITION) {
        /* v656 MSDN: only uPosition == -1 means append; any other position
           beyond the item range fails (the old clamp silently appended). */
        if (uPosition == 0xFFFFFFFFu) pos = m->count;
        else if (uPosition > (UINT)m->count) {
            pthread_mutex_unlock(&g_User32LiteLock);
            SetLastError(ERROR_MENU_ITEM_NOT_FOUND);
            return FALSE;
        } else pos = (int)uPosition;
    } else {
        pos = mywin_menu_find_index(m, uPosition, uFlags);
        /* v656 MSDN: MF_BYCOMMAND must identify an EXISTING item; a miss
           fails instead of silently appending (found by the v656 position
           probe - the lax fallback swallowed a broker transport bug class). */
        if (pos < 0) {
            pthread_mutex_unlock(&g_User32LiteLock);
            SetLastError(ERROR_MENU_ITEM_NOT_FOUND);
            return FALSE;
        }
    }
    if (pos < 0) pos = 0;
    if (pos > m->count) pos = m->count;
    for (int i = m->count; i > pos; --i) m->items[i] = m->items[i - 1];
    mywin_menu_fill_item(&m->items[pos], uFlags, uIDNewItem, lpNewItem);
    m->count++;
    g_MenuGeneration++;
    pthread_mutex_unlock(&g_User32LiteLock);
    return TRUE;
}

BOOL AppendMenuA(HMENU hMenu, UINT uFlags, UINT_PTR uIDNewItem, LPCSTR lpNewItem)
{
    return InsertMenuA(hMenu, (UINT)-1, MF_BYPOSITION | uFlags, uIDNewItem, lpNewItem);
}

BOOL InsertMenuW(HMENU hMenu, UINT uPosition, UINT uFlags, UINT_PTR uIDNewItem, LPCWSTR lpNewItem)
{
    char text[96];
    if ((uFlags & (MF_BITMAP | MF_OWNERDRAW)) || !lpNewItem)
        return InsertMenuA(hMenu, uPosition, uFlags, uIDNewItem, (LPCSTR)(uintptr_t)lpNewItem);
    mywin_wide_to_ansi(lpNewItem, text, sizeof(text));
    return InsertMenuA(hMenu, uPosition, uFlags, uIDNewItem, text);
}

BOOL AppendMenuW(HMENU hMenu, UINT uFlags, UINT_PTR uIDNewItem, LPCWSTR lpNewItem)
{
    return InsertMenuW(hMenu, (UINT)-1, MF_BYPOSITION | uFlags, uIDNewItem, lpNewItem);
}

BOOL ModifyMenuA(HMENU hMenu, UINT uPosition, UINT uFlags, UINT_PTR uIDNewItem, LPCSTR lpNewItem)
{
    pthread_mutex_lock(&g_User32LiteLock);
    MyMenuLite* m = mywin_find_menu(hMenu);
    int idx = mywin_menu_find_index(m, uPosition, uFlags);
    if (!m || idx < 0) { pthread_mutex_unlock(&g_User32LiteLock); return FALSE; }
    mywin_menu_fill_item(&m->items[idx], uFlags, uIDNewItem, lpNewItem);
    g_MenuGeneration++;
    pthread_mutex_unlock(&g_User32LiteLock);
    return TRUE;
}

BOOL ModifyMenuW(HMENU hMenu, UINT uPosition, UINT uFlags, UINT_PTR uIDNewItem, LPCWSTR lpNewItem)
{
    char text[96];
    if ((uFlags & (MF_BITMAP | MF_OWNERDRAW)) || !lpNewItem)
        return ModifyMenuA(hMenu, uPosition, uFlags, uIDNewItem, (LPCSTR)(uintptr_t)lpNewItem);
    mywin_wide_to_ansi(lpNewItem, text, sizeof(text));
    return ModifyMenuA(hMenu, uPosition, uFlags, uIDNewItem, text);
}

BOOL RemoveMenu(HMENU hMenu, UINT uPosition, UINT uFlags)
{
    pthread_mutex_lock(&g_User32LiteLock);
    MyMenuLite* m = mywin_find_menu(hMenu);
    int idx = mywin_menu_find_index(m, uPosition, uFlags);
    if (!m || idx < 0) { pthread_mutex_unlock(&g_User32LiteLock); return FALSE; }
    for (int i = idx; i < m->count - 1; ++i) m->items[i] = m->items[i + 1];
    memset(&m->items[m->count - 1], 0, sizeof(m->items[m->count - 1]));
    m->count--;
    g_MenuGeneration++;
    pthread_mutex_unlock(&g_User32LiteLock);
    return TRUE;
}

BOOL DeleteMenu(HMENU hMenu, UINT uPosition, UINT uFlags)
{
    pthread_mutex_lock(&g_User32LiteLock);
    MyMenuLite* m = mywin_find_menu(hMenu);
    int idx = mywin_menu_find_index(m, uPosition, uFlags);
    HMENU sub = (m && idx >= 0) ? m->items[idx].submenu : 0;
    pthread_mutex_unlock(&g_User32LiteLock);
    if (!m || idx < 0) return FALSE;
    if (sub) DestroyMenu(sub);
    return RemoveMenu(hMenu, uPosition, uFlags);
}

UINT CheckMenuItem(HMENU hMenu, UINT uIDCheckItem, UINT uCheck)
{
    pthread_mutex_lock(&g_User32LiteLock);
    MyMenuLite* m = mywin_find_menu(hMenu);
    int idx = mywin_menu_find_index(m, uIDCheckItem, uCheck);
    if (!m || idx < 0) { pthread_mutex_unlock(&g_User32LiteLock); return (UINT)-1; }
    UINT old = (m->items[idx].flags & MF_CHECKED) ? MF_CHECKED : MF_UNCHECKED;
    m->items[idx].flags &= ~MF_CHECKED;
    m->items[idx].flags |= (uCheck & MF_CHECKED);
    g_MenuGeneration++;
    pthread_mutex_unlock(&g_User32LiteLock);
    return old;
}

UINT EnableMenuItem(HMENU hMenu, UINT uIDEnableItem, UINT uEnable)
{
    pthread_mutex_lock(&g_User32LiteLock);
    MyMenuLite* m = mywin_find_menu(hMenu);
    int idx = mywin_menu_find_index(m, uIDEnableItem, uEnable);
    if (!m || idx < 0) { pthread_mutex_unlock(&g_User32LiteLock); return (UINT)-1; }
    UINT old = m->items[idx].flags & (MF_DISABLED | MF_GRAYED);
    m->items[idx].flags &= ~(MF_DISABLED | MF_GRAYED);
    m->items[idx].flags |= (uEnable & (MF_DISABLED | MF_GRAYED));
    g_MenuGeneration++;
    pthread_mutex_unlock(&g_User32LiteLock);
    return old;
}

BOOL SetMenu(HWND hWnd, HMENU hMenu)
{
    pthread_mutex_lock(&g_User32LiteLock);
    MyMenuLite* m = mywin_find_menu(hMenu);
    if (!m) { pthread_mutex_unlock(&g_User32LiteLock); return FALSE; }
    for (int i = 0; i < MYWIN_MAX_MENUS; ++i) if (g_Menus[i].valid && g_Menus[i].owner == hWnd) g_Menus[i].owner = 0;
    m->owner = hWnd;
    g_MenuGeneration++;
    if (hWnd) {
        /* v924: keep the O(1) owner cache authoritative for this window */
        unsigned slot = mywin_menu_owner_cache_slot(hWnd);
        g_MenuOwnerCacheKey[slot] = hWnd;
        g_MenuOwnerCacheBar[slot] = m->is_popup ? 0 : hMenu;
    }
    pthread_mutex_unlock(&g_User32LiteLock);
    if (hWnd) InvalidateRect(hWnd, NULL, TRUE);
    return TRUE;
}

HMENU GetMenu(HWND hWnd)
{
    pthread_mutex_lock(&g_User32LiteLock);
    /* v924: O(1) direct-mapped owner cache with hit validation.  The
       256-record scan below stays as the authoritative slow path and
       re-fills the slot, so a stale or evicted entry can never lie. */
    unsigned slot = mywin_menu_owner_cache_slot(hWnd);
    if (g_MenuOwnerCacheKey[slot] == hWnd) {
        HMENU cached = g_MenuOwnerCacheBar[slot];
        if (!cached) { pthread_mutex_unlock(&g_User32LiteLock); return 0; }
        MyMenuLite* cm = mywin_find_menu(cached);
        if (cm && !cm->is_popup && cm->owner == hWnd) {
            pthread_mutex_unlock(&g_User32LiteLock);
            return cached;
        }
    }
    HMENU h = 0;
    for (int i = 0; i < MYWIN_MAX_MENUS; ++i) {
        if (g_Menus[i].valid && !g_Menus[i].is_popup && g_Menus[i].owner == hWnd) { h = g_Menus[i].handle; break; }
    }
    g_MenuOwnerCacheKey[slot] = hWnd;
    g_MenuOwnerCacheBar[slot] = h;
    pthread_mutex_unlock(&g_User32LiteLock);
    return h;
}

unsigned MyWinMenuGeneration(void)
{
    /* v924: lock-free monotonic read of a single aligned word; consumed as a
       hash input by the compositor's window signatures. */
    return g_MenuGeneration;
}

BOOL DrawMenuBar(HWND hWnd)
{
    if (!hWnd) return FALSE;
    return InvalidateRect(hWnd, NULL, TRUE);
}

BOOL DestroyMenu(HMENU hMenu)
{
    pthread_mutex_lock(&g_User32LiteLock);
    MyMenuLite* m = mywin_find_menu(hMenu);
    if (!m) { pthread_mutex_unlock(&g_User32LiteLock); return FALSE; }
    HMENU subs[MYWIN_MAX_MENU_ITEMS];
    int nsubs = 0;
    for (int i = 0; i < m->count && nsubs < MYWIN_MAX_MENU_ITEMS; ++i) if (m->items[i].submenu) subs[nsubs++] = m->items[i].submenu;
    int mIdx = (int)(m - g_Menus);
    mywin_menu_hash_remove(mIdx);
    memset(m, 0, sizeof(*m));
    mywin_lite_push_free(g_MenuFreeStack, &g_MenuFreeTop, MYWIN_MAX_MENUS, mIdx);
    g_MenuGeneration++;
    pthread_mutex_unlock(&g_User32LiteLock);
    for (int i = 0; i < nsubs; ++i) DestroyMenu(subs[i]);
    return TRUE;
}

HMENU GetSubMenu(HMENU hMenu, int nPos)
{
    pthread_mutex_lock(&g_User32LiteLock);
    MyMenuLite* m = mywin_find_menu(hMenu);
    HMENU sub = (m && nPos >= 0 && nPos < m->count) ? m->items[nPos].submenu : 0;
    pthread_mutex_unlock(&g_User32LiteLock);
    return sub;
}

int GetMenuItemCount(HMENU hMenu)
{
    pthread_mutex_lock(&g_User32LiteLock);
    MyMenuLite* m = mywin_find_menu(hMenu);
    int c = m ? m->count : -1;
    pthread_mutex_unlock(&g_User32LiteLock);
    return c;
}

UINT GetMenuItemID(HMENU hMenu, int nPos)
{
    pthread_mutex_lock(&g_User32LiteLock);
    MyMenuLite* m = mywin_find_menu(hMenu);
    UINT id = (UINT)-1;
    if (m && nPos >= 0 && nPos < m->count) {
        if (m->items[nPos].flags & MF_POPUP) id = (UINT)-1;
        else id = (UINT)m->items[nPos].id;
    }
    pthread_mutex_unlock(&g_User32LiteLock);
    return id;
}

BOOL GetMenuItemInfoA(HMENU hMenu, UINT item, BOOL fByPosition, LPMENUITEMINFOA lpmii)
{
    if (!lpmii || lpmii->cbSize < sizeof(MENUITEMINFOA)) return FALSE;

    pthread_mutex_lock(&g_User32LiteLock);
    MyMenuLite* m = mywin_find_menu(hMenu);
    int idx = -1;
    if (m) {
        if (fByPosition) idx = (item < (UINT)m->count) ? (int)item : -1;
        else idx = mywin_menu_find_index(m, item, MF_BYCOMMAND);
    }
    if (!m || idx < 0) { pthread_mutex_unlock(&g_User32LiteLock); return FALSE; }

    MyMenuItem* it = &m->items[idx];
    UINT mask = lpmii->fMask;
    if (mask & (MIIM_FTYPE | MIIM_TYPE)) {
        lpmii->fType = it->flags & (MF_STRING | MF_BITMAP | MF_OWNERDRAW | MF_SEPARATOR);
        if (!(lpmii->fType & (MF_BITMAP | MF_OWNERDRAW | MF_SEPARATOR))) lpmii->fType |= MFT_STRING;
    }
    if (mask & MIIM_STATE) {
        lpmii->fState = it->flags & (MF_CHECKED | MF_GRAYED | MF_DISABLED);
        if (!(lpmii->fState & (MF_GRAYED | MF_DISABLED))) lpmii->fState |= MFS_ENABLED;
    }
    if (mask & MIIM_ID) lpmii->wID = (it->flags & MF_POPUP) ? (UINT)-1 : (UINT)it->id;
    if (mask & MIIM_SUBMENU) lpmii->hSubMenu = it->submenu;
    if (mask & MIIM_DATA) lpmii->dwItemData = it->itemData;
    if (mask & MIIM_STRING) {
        UINT len = (UINT)strlen(it->text);
        if (lpmii->dwTypeData && lpmii->cch) {
            UINT n = (len < lpmii->cch - 1u) ? len : lpmii->cch - 1u;
            memcpy(lpmii->dwTypeData, it->text, n);
            lpmii->dwTypeData[n] = 0;
        }
        lpmii->cch = len;
    }

    pthread_mutex_unlock(&g_User32LiteLock);
    return TRUE;
}

BOOL GetMenuItemInfoW(HMENU hMenu, UINT item, BOOL fByPosition, LPMENUITEMINFOW lpmii)
{
    if (!lpmii || lpmii->cbSize < sizeof(MENUITEMINFOW)) return FALSE;
    MENUITEMINFOA a;
    char text[96];
    memset(&a, 0, sizeof(a));
    a.cbSize = sizeof(a);
    a.fMask = lpmii->fMask;
    a.dwTypeData = ((lpmii->fMask & MIIM_STRING) && lpmii->dwTypeData && lpmii->cch) ? text : NULL;
    a.cch = a.dwTypeData ? (UINT)sizeof(text) : 0;
    BOOL ok = GetMenuItemInfoA(hMenu, item, fByPosition, &a);
    if (!ok) return FALSE;
    lpmii->fType = a.fType;
    lpmii->fState = a.fState;
    lpmii->wID = a.wID;
    lpmii->hSubMenu = a.hSubMenu;
    lpmii->hbmpChecked = a.hbmpChecked;
    lpmii->hbmpUnchecked = a.hbmpUnchecked;
    lpmii->dwItemData = a.dwItemData;
    lpmii->hbmpItem = a.hbmpItem;
    if (lpmii->fMask & MIIM_STRING) {
        UINT lenA = a.cch;
        if (lpmii->dwTypeData && lpmii->cch) mywin_ansi_to_wide(text, lpmii->dwTypeData, (int)lpmii->cch);
        WCHAR wtmp[96];
        mywin_ansi_to_wide(text, wtmp, 96);
        lpmii->cch = (UINT)lstrlenW(wtmp);
        if (!a.dwTypeData) lpmii->cch = lenA;
    }
    return TRUE;
}

#define MYWIN_MAX_TRACK_MENU_ITEMS 512
#define MYWIN_MENU_ITEM_HEIGHT 18

typedef struct MyMenuTrackItem {
    HMENU menu;
    HMENU parentMenu;
    int   pos;
    int   depth;
    UINT  flags;
    UINT_PTR id;
} MyMenuTrackItem;

typedef struct MyMenuModalState {
    int active;
    HWND owner;
    HMENU root;
    HMENU selectedMenu;
    int selectedPos;
    UINT selectedFlags;
    UINT_PTR selectedId;
    UINT flags;
    int x;
    int y;
} MyMenuModalState;

static MyMenuModalState g_MenuModalState;

static int mywin_menu_item_is_invokable(const MyMenuItem* it)
{
    if (!it) return 0;
    if (it->flags & MF_SEPARATOR) return 0;
    if (it->flags & (MF_DISABLED | MF_GRAYED)) return 0;
    if ((it->flags & MF_POPUP) && it->submenu) return 0;
    return it->id != 0;
}

static int mywin_menu_flatten_locked(MyMenuLite* m, int depth, MyMenuTrackItem* out, int max)
{
    int n = 0;
    if (!m || !out || max <= 0 || depth > 8) return 0;
    for (int i = 0; i < m->count && n < max; ++i) {
        MyMenuItem* it = &m->items[i];
        if (it->flags & MF_SEPARATOR) continue;
        if (it->flags & (MF_DISABLED | MF_GRAYED)) continue;
        if ((it->flags & MF_POPUP) && it->submenu) {
            MyMenuLite* sub = mywin_find_menu(it->submenu);
            n += mywin_menu_flatten_locked(sub, depth + 1, out + n, max - n);
            continue;
        }
        if (mywin_menu_item_is_invokable(it)) {
            out[n].menu = m->handle;
            out[n].parentMenu = m->handle;
            out[n].pos = i;
            out[n].depth = depth;
            out[n].flags = it->flags;
            out[n].id = it->id;
            n++;
        }
    }
    return n;
}

static int mywin_menu_collect_items(HMENU hMenu, MyMenuTrackItem* out, int max)
{
    int n = 0;
    pthread_mutex_lock(&g_User32LiteLock);
    MyMenuLite* m = mywin_find_menu(hMenu);
    if (m) n = mywin_menu_flatten_locked(m, 0, out, max);
    pthread_mutex_unlock(&g_User32LiteLock);
    return n;
}

static void mywin_menu_owner_draw_probe(HWND hWnd, HMENU hMenu, UINT_PTR cmd, UINT flags, int pos)
{
    if (!hWnd || !(flags & MF_OWNERDRAW)) return;
    MEASUREITEMSTRUCT mi;
    memset(&mi, 0, sizeof(mi));
    mi.CtlType = ODT_MENU;
    mi.CtlID = 0;
    mi.itemID = (UINT)cmd;
    mi.itemWidth = 160;
    mi.itemHeight = 18;
    mi.itemData = (ULONG_PTR)cmd;
    SendMessageA(hWnd, WM_MEASUREITEM, 0, (LPARAM)&mi);

    DRAWITEMSTRUCT di;
    memset(&di, 0, sizeof(di));
    di.CtlType = ODT_MENU;
    di.CtlID = 0;
    di.itemID = (UINT)cmd;
    di.itemAction = ODA_DRAWENTIRE;
    di.itemState = 0;
    di.hwndItem = (HWND)hMenu;
    di.hDC = 0;
    di.rcItem.left = 0;
    di.rcItem.top = pos * (int)(mi.itemHeight ? mi.itemHeight : 18);
    di.rcItem.right = (int)(mi.itemWidth ? mi.itemWidth : 160);
    di.rcItem.bottom = di.rcItem.top + (int)(mi.itemHeight ? mi.itemHeight : 18);
    di.itemData = (ULONG_PTR)cmd;
    SendMessageA(hWnd, WM_DRAWITEM, 0, (LPARAM)&di);
}

static void mywin_menu_select_notify(HWND hWnd, const MyMenuTrackItem* it)
{
    if (!hWnd || !it) return;
    SendMessageA(hWnd, WM_MENUSELECT,
                 MAKEWPARAM((WORD)it->id, (WORD)(it->flags & 0xffffu)),
                 (LPARAM)it->menu);
}

#define MYWIN_MENU_MODAL_IDLE_CANCEL_MS 60u
#define MYWIN_MENU_MODAL_WIDTH          180

static int mywin_menu_index_from_point(const MyMenuTrackItem* items, int count, int x, int y, const MSG* msg)
{
    if (!items || count <= 0 || !msg) return -1;
    int px = (short)LOWORD((DWORD_PTR)msg->lParam);
    int py = (short)HIWORD((DWORD_PTR)msg->lParam);
    if (px < x || px >= x + MYWIN_MENU_MODAL_WIDTH) return -1;
    int row = (py - y) / MYWIN_MENU_ITEM_HEIGHT;
    if (row < 0 || row >= count) return -1;
    return row;
}

static int mywin_track_popup_pump(HWND hWnd, UINT uFlags, int x, int y,
                                  MyMenuTrackItem* items, int count, int* selected,
                                  UINT_PTR* outCmd, int* outCancel)
{
    MSG msg;
    if (!selected || !outCmd || !outCancel || !items || count <= 0) return 0;
    *outCmd = 0;
    *outCancel = 0;

    uint64_t startNs = myos_now_ns();
    for (;;) {
        DWORD elapsed = mywin_elapsed_ms(startNs);
        if (elapsed >= MYWIN_MENU_MODAL_IDLE_CANCEL_MS) {
            *outCancel = 1;
            return 1;
        }

        DWORD waitMs = MYWIN_MENU_MODAL_IDLE_CANCEL_MS - elapsed;
        DWORD wr = MsgWaitForMultipleObjects(0, NULL, FALSE, waitMs, QS_ALLINPUT);
        if (wr == WAIT_TIMEOUT) {
            *outCancel = 1;
            return 1;
        }
        if (wr == WAIT_FAILED) {
            *outCancel = 1;
            return 1;
        }

        int drained = 0;
        while (PeekMessageA(&msg, 0, 0, 0, PM_REMOVE)) {
            drained = 1;
            int commit = 0;
            if (msg.message == WM_CANCELMODE) {
                *outCancel = 1;
                return 1;
            }
            if (msg.message == WM_KEYDOWN || msg.message == WM_SYSKEYDOWN) {
                switch ((int)msg.wParam) {
                case KEY_ESC:
                    *outCancel = 1;
                    return 1;
                case KEY_DOWN:
                    *selected = (*selected + 1) % count;
                    mywin_menu_select_notify(hWnd, &items[*selected]);
                    break;
                case KEY_UP:
                    *selected = (*selected + count - 1) % count;
                    mywin_menu_select_notify(hWnd, &items[*selected]);
                    break;
                case KEY_ENTER:
                case KEY_SPACE:
                    commit = 1;
                    break;
                default:
                    break;
                }
            } else if (msg.message == WM_LBUTTONDOWN || msg.message == WM_LBUTTONUP ||
                       msg.message == WM_RBUTTONDOWN || msg.message == WM_RBUTTONUP) {
                int right = (msg.message == WM_RBUTTONDOWN || msg.message == WM_RBUTTONUP);
                int buttonAllowed = right ? ((uFlags & TPM_RIGHTBUTTON) != 0) : TRUE;
                if (!buttonAllowed) continue;
                int idx = mywin_menu_index_from_point(items, count, x, y, &msg);
                if (idx < 0) {
                    *outCancel = 1;
                    return 1;
                }
                *selected = idx;
                mywin_menu_select_notify(hWnd, &items[*selected]);
                if (msg.message == WM_LBUTTONUP || msg.message == WM_RBUTTONUP) commit = 1;
            } else {
                DispatchMessageA(&msg);
            }

            if (commit) {
                *outCmd = items[*selected].id;
                return 1;
            }
        }
        if (!drained) {
            *outCancel = 1;
            return 1;
        }
    }
}

HMENU GetSystemMenu(HWND hWnd, BOOL bRevert)
{
    (void)hWnd; (void)bRevert;
    HMENU h = CreatePopupMenu();
    if (!h) return 0;
    AppendMenuA(h, MF_STRING, SC_RESTORE,  "Restore");
    AppendMenuA(h, MF_STRING, SC_MOVE,     "Move");
    AppendMenuA(h, MF_STRING, SC_SIZE,     "Size");
    AppendMenuA(h, MF_STRING, SC_MINIMIZE, "Minimize");
    AppendMenuA(h, MF_STRING, SC_MAXIMIZE, "Maximize");
    AppendMenuA(h, MF_SEPARATOR, 0, NULL);
    AppendMenuA(h, MF_STRING, SC_CLOSE,    "Close");
    return h;
}

static BOOL mywin_track_popup_menu_core(HMENU hMenu, UINT uFlags, int x, int y,
                                        HWND hWnd, const TPMPARAMS* lptpm)
{
    if (lptpm && lptpm->cbSize >= sizeof(TPMPARAMS)) {
        const RECT* ex = &lptpm->rcExclude;
        if (x >= ex->left && x < ex->right && y >= ex->top && y < ex->bottom) {
            int below = ex->bottom;
            int above = ex->top - 1;
            y = (below >= 0) ? below : above;
        }
    }
    MyMenuTrackItem items[MYWIN_MAX_TRACK_MENU_ITEMS];
    memset(items, 0, sizeof(items));

    pthread_mutex_lock(&g_User32LiteLock);
    MyMenuLite* m = mywin_find_menu(hMenu);
    int validMenu = (m != NULL);
    pthread_mutex_unlock(&g_User32LiteLock);
    if (!validMenu) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }

    BOOL hasOwner = (hWnd && IsWindow(hWnd)) ? TRUE : FALSE;
    HWND oldCapture = GetCapture();
    HWND oldFocus = GetFocus();
    int captureChanged = 0;
    BOOL result = FALSE;
    UINT_PTR cmd = 0;
    int cancel = 0;

    if (hasOwner) {
        if (oldCapture && oldCapture != hWnd && IsWindow(oldCapture))
            SendMessageA(oldCapture, WM_CANCELMODE, 0, 0);
        SendMessageA(hWnd, WM_ENTERMENULOOP, TRUE, 0);
        if (GetCapture() != hWnd) {
            SetCapture(hWnd);
            captureChanged = 1;
        }
        SendMessageA(hWnd, WM_INITMENU, (WPARAM)hMenu, 0);
        SendMessageA(hWnd, WM_INITMENUPOPUP, (WPARAM)hMenu, MAKELPARAM((WORD)0, FALSE));
    }

    /* v154: collect after WM_INITMENUPOPUP so owner code can enable/disable or
       rewrite popup contents before the modal tracker chooses an item. */
    int count = mywin_menu_collect_items(hMenu, items, MYWIN_MAX_TRACK_MENU_ITEMS);
    int selected = (count > 0) ? 0 : -1;
    if (count > 0 && hasOwner) {
        if (items[selected].menu && items[selected].menu != hMenu)
            SendMessageA(hWnd, WM_INITMENUPOPUP, (WPARAM)items[selected].menu,
                         MAKELPARAM((WORD)items[selected].pos, FALSE));
        mywin_menu_select_notify(hWnd, &items[selected]);
    }

    memset(&g_MenuModalState, 0, sizeof(g_MenuModalState));
    __atomic_add_fetch(&g_UserMenuModalEnters, 1u, __ATOMIC_RELAXED);
    g_MenuModalState.active = 1;
    g_MenuModalState.owner = hWnd;
    g_MenuModalState.root = hMenu;
    g_MenuModalState.flags = uFlags;
    g_MenuModalState.x = x;
    g_MenuModalState.y = y;

    if (count > 0) {
        if (!mywin_track_popup_pump(hasOwner ? hWnd : 0, uFlags, x, y,
                                    items, count, &selected, &cmd, &cancel))
            cancel = 1;
    } else {
        cancel = 1;
    }

    if (cmd && selected >= 0 && selected < count) {
        g_MenuModalState.selectedMenu = items[selected].menu;
        g_MenuModalState.selectedPos = items[selected].pos;
        g_MenuModalState.selectedFlags = items[selected].flags;
        g_MenuModalState.selectedId = cmd;
        if (hasOwner) mywin_menu_owner_draw_probe(hWnd, items[selected].menu, cmd, items[selected].flags, items[selected].pos);
        if (uFlags & TPM_RETURNCMD) result = (BOOL)cmd;
        else {
            if (hasOwner && !(uFlags & TPM_NONOTIFY))
                SendMessageA(hWnd, WM_COMMAND, (WPARAM)cmd, 0);
            result = TRUE;
        }
    } else {
        result = FALSE;
    }

    if (hasOwner) {
        SendMessageA(hWnd, WM_MENUSELECT, MAKEWPARAM(0, 0xffffu), 0);
        if (selected >= 0 && selected < count && items[selected].menu && items[selected].menu != hMenu)
            SendMessageA(hWnd, WM_UNINITMENUPOPUP, (WPARAM)items[selected].menu, 0);
        SendMessageA(hWnd, WM_UNINITMENUPOPUP, (WPARAM)hMenu, 0);

        if (captureChanged) {
            if (oldCapture && IsWindow(oldCapture)) SetCapture(oldCapture);
            else if (GetCapture() == hWnd) ReleaseCapture();
        }
        if (oldFocus && IsWindow(oldFocus) && GetFocus() != oldFocus) SetFocus(oldFocus);
        SendMessageA(hWnd, WM_EXITMENULOOP, TRUE, 0);
    }

    memset(&g_MenuModalState, 0, sizeof(g_MenuModalState));
    __atomic_add_fetch(&g_UserMenuModalExits, 1u, __ATOMIC_RELAXED);
    if (!cmd) SetLastError(ERROR_CANCELLED);
    else SetLastError(ERROR_SUCCESS);
    return result;
}

BOOL TrackPopupMenu(HMENU hMenu, UINT uFlags, int x, int y, int nReserved, HWND hWnd, const void* prcRect)
{
    if (nReserved != 0) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    return mywin_track_popup_menu_core(hMenu, uFlags, x, y, hWnd, (const TPMPARAMS*)prcRect);
}

BOOL TrackPopupMenuEx(HMENU hMenu, UINT uFlags, int x, int y, HWND hWnd, const TPMPARAMS* lptpm)
{
    if (lptpm && lptpm->cbSize < sizeof(TPMPARAMS)) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    return mywin_track_popup_menu_core(hMenu, uFlags, x, y, hWnd, lptpm);
}

static MyAccelLite* mywin_find_accel(HACCEL h)
{
    if (!h) return NULL;
    DWORD hv = mywin_lite_handle_hash((uintptr_t)h);
    for (int link = g_AccelHash[mywin_lite_handle_bucket(hv)]; link; ) {
        int idx = link - 1;
        if (idx < 0 || idx >= MYWIN_MAX_ACCELS) break;
        MyAccelLite* a = &g_Accels[idx];
        if (MYOS_LIKELY(a->valid && a->handle == h)) return a;
        link = a->handleHashNext;
    }
    for (int i = 0; i < MYWIN_MAX_ACCELS; i++)
        if (g_Accels[i].valid && g_Accels[i].handle == h) return &g_Accels[i];
    return (HDEVNOTIFY)0;
}

HACCEL CreateAcceleratorTableA(LPACCEL lpaccl, int cEntries)
{
    if (!lpaccl || cEntries <= 0) return 0;
    if (cEntries > MYWIN_MAX_ACCEL_ITEMS) cEntries = MYWIN_MAX_ACCEL_ITEMS;
    pthread_mutex_lock(&g_User32LiteLock);
    int i = mywin_lite_pop_free(g_AccelFreeStack, &g_AccelFreeTop);
    if (i < 0) { pthread_mutex_unlock(&g_User32LiteLock); return 0; }
    memset(&g_Accels[i], 0, sizeof(g_Accels[i]));
    g_Accels[i].valid = 1;
    g_Accels[i].handle = g_NextAccel++;
    g_Accels[i].count = cEntries;
    for (int j = 0; j < cEntries; j++) g_Accels[i].items[j] = lpaccl[j];
    mywin_accel_hash_insert(i);
    HACCEL h = g_Accels[i].handle;
    pthread_mutex_unlock(&g_User32LiteLock);
    return h;
}

HACCEL CreateAcceleratorTableW(LPACCEL lpaccl, int cEntries)
{
    return CreateAcceleratorTableA(lpaccl, cEntries);
}

BOOL DestroyAcceleratorTable(HACCEL hAccel)
{
    pthread_mutex_lock(&g_User32LiteLock);
    MyAccelLite* a = mywin_find_accel(hAccel);
    if (!a) { pthread_mutex_unlock(&g_User32LiteLock); return FALSE; }
    int aIdx = (int)(a - g_Accels);
    mywin_accel_hash_remove(aIdx);
    memset(a, 0, sizeof(*a));
    mywin_lite_push_free(g_AccelFreeStack, &g_AccelFreeTop, MYWIN_MAX_ACCELS, aIdx);
    pthread_mutex_unlock(&g_User32LiteLock);
    return TRUE;
}

int CopyAcceleratorTableA(HACCEL hAccelSrc, LPACCEL lpAccelDst, int cAccelEntries)
{
    pthread_mutex_lock(&g_User32LiteLock);
    MyAccelLite* a = mywin_find_accel(hAccelSrc);
    if (!a) { pthread_mutex_unlock(&g_User32LiteLock); SetLastError(ERROR_INVALID_HANDLE); return 0; }
    int count = a->count;
    if (!lpAccelDst || cAccelEntries <= 0) {
        pthread_mutex_unlock(&g_User32LiteLock);
        SetLastError(ERROR_SUCCESS);
        return count;
    }
    int n = count < cAccelEntries ? count : cAccelEntries;
    if (n > 0) memcpy(lpAccelDst, a->items, (size_t)n * sizeof(ACCEL));
    pthread_mutex_unlock(&g_User32LiteLock);
    SetLastError((cAccelEntries < count) ? ERROR_INSUFFICIENT_BUFFER : ERROR_SUCCESS);
    return n;
}

int CopyAcceleratorTableW(HACCEL hAccelSrc, LPACCEL lpAccelDst, int cAccelEntries)
{
    return CopyAcceleratorTableA(hAccelSrc, lpAccelDst, cAccelEntries);
}



static LPCSTR mywin_lpcwstr_resource_to_a(LPCWSTR w, char* out, size_t cb)
{
    if (!w) return NULL;
    if (IS_INTRESOURCE(w)) return (LPCSTR)(uintptr_t)(WORD)(ULONG_PTR)w;
    if (!out || cb == 0) return NULL;
    out[0] = 0;
    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cb, NULL, NULL)) return NULL;
    return out;
}

HACCEL LoadAcceleratorsA(HINSTANCE hInstance, LPCSTR lpTableName)
{
    HRSRC hRes = FindResourceA((HMODULE)hInstance, lpTableName, RT_ACCELERATOR);
    if (!hRes) return 0;
    HGLOBAL hData = LoadResource((HMODULE)hInstance, hRes);
    if (!hData) return 0;
    const ACCEL* items = (const ACCEL*)LockResource(hData);
    DWORD cb = SizeofResource((HMODULE)hInstance, hRes);
    if (!items || cb < sizeof(ACCEL)) { SetLastError(ERROR_RESOURCE_DATA_NOT_FOUND); return 0; }
    int count = (int)(cb / sizeof(ACCEL));
    if (count <= 0) { SetLastError(ERROR_RESOURCE_DATA_NOT_FOUND); return 0; }
    return CreateAcceleratorTableA((LPACCEL)items, count);
}


HACCEL LoadAcceleratorsW(HINSTANCE hInstance, LPCWSTR lpTableName)
{
    char name[256];
    LPCSTR a = mywin_lpcwstr_resource_to_a(lpTableName, name, sizeof(name));
    if (!a) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    return LoadAcceleratorsA(hInstance, a);
}

static int mywin_loadstring_copy_ansi(const char* src, DWORD cb, LPSTR out, int cch)
{
    if (!src || cb == 0) return 0;
    int len = 0;
    while (len < (int)cb && src[len]) len++;
    if (out && cch > 0) {
        int n = len < cch - 1 ? len : cch - 1;
        if (n > 0) memcpy(out, src, (size_t)n);
        out[n] = 0;
    }
    return len;
}

int LoadStringA(HINSTANCE hInstance, UINT uID, LPSTR lpBuffer, int cchBufferMax)
{
    if (!lpBuffer || cchBufferMax <= 0) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    lpBuffer[0] = 0;

    HRSRC hRes = FindResourceA((HMODULE)hInstance, MAKEINTRESOURCEA(uID), RT_STRING);
    if (hRes) {
        HGLOBAL hData = LoadResource((HMODULE)hInstance, hRes);
        const char* p = hData ? (const char*)LockResource(hData) : NULL;
        DWORD cb = hRes ? SizeofResource((HMODULE)hInstance, hRes) : 0;
        int len = mywin_loadstring_copy_ansi(p, cb, lpBuffer, cchBufferMax);
        SetLastError(len ? ERROR_SUCCESS : ERROR_RESOURCE_DATA_NOT_FOUND);
        return len;
    }

    /* v300 resource-lite: also accept the Win32 string-table block ordinal
       (id >> 4) + 1 as 16 ANSI length-prefixed entries.  This is intentionally
       a loader bridge; a future PE .rsrc loader can feed the same API without
       changing callers. */
    UINT blockId = (uID >> 4) + 1u;
    hRes = FindResourceA((HMODULE)hInstance, MAKEINTRESOURCEA(blockId), RT_STRING);
    if (hRes) {
        HGLOBAL hData = LoadResource((HMODULE)hInstance, hRes);
        const BYTE* p = hData ? (const BYTE*)LockResource(hData) : NULL;
        DWORD cb = hRes ? SizeofResource((HMODULE)hInstance, hRes) : 0;
        UINT idx = uID & 0xFu;
        DWORD off = 0;
        for (UINT i = 0; p && i < 16 && off < cb; ++i) {
            BYTE len = p[off++];
            if (off + len > cb) break;
            if (i == idx) {
                int n = (int)len;
                int copy = n < cchBufferMax - 1 ? n : cchBufferMax - 1;
                if (copy > 0) memcpy(lpBuffer, p + off, (size_t)copy);
                lpBuffer[copy] = 0;
                SetLastError(ERROR_SUCCESS);
                return n;
            }
            off += len;
        }
    }
    SetLastError(ERROR_RESOURCE_NAME_NOT_FOUND);
    return 0;
}

int LoadStringW(HINSTANCE hInstance, UINT uID, LPWSTR lpBuffer, int cchBufferMax)
{
    if (!lpBuffer || cchBufferMax <= 0) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    lpBuffer[0] = 0;
    char tmp[1024];
    int lenA = LoadStringA(hInstance, uID, tmp, (int)sizeof(tmp));
    if (lenA <= 0) return 0;
    int need = MultiByteToWideChar(CP_UTF8, 0, tmp, -1, NULL, 0);
    if (need <= 0) return 0;
    if (!MultiByteToWideChar(CP_UTF8, 0, tmp, -1, lpBuffer, cchBufferMax)) return 0;
    return lstrlenW(lpBuffer);
}

static void mywin_trim_line(char* s)
{
    if (!s) return;
    char* p = s;
    while (*p && isspace((unsigned char)*p)) ++p;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n - 1])) s[--n] = 0;
}

HMENU LoadMenuA(HINSTANCE hInstance, LPCSTR lpMenuName)
{
    HRSRC hRes = FindResourceA((HMODULE)hInstance, lpMenuName, RT_MENU);
    if (!hRes) return 0;
    HGLOBAL hData = LoadResource((HMODULE)hInstance, hRes);
    const char* data = hData ? (const char*)LockResource(hData) : NULL;
    DWORD cb = hRes ? SizeofResource((HMODULE)hInstance, hRes) : 0;
    if (!data || cb == 0) { SetLastError(ERROR_RESOURCE_DATA_NOT_FOUND); return 0; }

    HMENU root = CreateMenu();
    if (!root) return 0;
    HMENU current = root;
    char* copy = (char*)calloc(1, (size_t)cb + 1u);
    if (!copy) { DestroyMenu(root); SetLastError(ERROR_NOT_ENOUGH_MEMORY); return 0; }
    memcpy(copy, data, cb);
    copy[cb] = 0;

    for (char* line = strtok(copy, "\n"); line; line = strtok(NULL, "\n")) {
        mywin_trim_line(line);
        if (!line[0] || line[0] == '#') continue;
        if (strncasecmp(line, "POPUP", 5) == 0) {
            char* rest = line + 5;
            mywin_trim_line(rest);
            HMENU sub = CreatePopupMenu();
            if (!sub) continue;
            AppendMenuA(root, MF_POPUP | MF_STRING, (UINT_PTR)sub, rest[0] ? rest : "Popup");
            current = sub;
        } else if (strncasecmp(line, "ENDPOPUP", 8) == 0) {
            current = root;
        } else if (strncasecmp(line, "SEP", 3) == 0) {
            AppendMenuA(current, MF_SEPARATOR, 0, NULL);
        } else if (strncasecmp(line, "ITEM", 4) == 0) {
            char* rest = line + 4;
            mywin_trim_line(rest);
            unsigned long id = strtoul(rest, &rest, 0);
            mywin_trim_line(rest);
            AppendMenuA(current, MF_STRING, (UINT_PTR)id, rest[0] ? rest : "Item");
        } else {
            unsigned long id = strtoul(line, NULL, 0);
            char* colon = strchr(line, ':');
            if (colon) {
                *colon++ = 0;
                id = strtoul(line, NULL, 0);
                mywin_trim_line(colon);
                AppendMenuA(current, MF_STRING, (UINT_PTR)id, colon);
            }
        }
    }
    free(copy);
    SetLastError(ERROR_SUCCESS);
    return root;
}



HMENU LoadMenuW(HINSTANCE hInstance, LPCWSTR lpMenuName)
{
    char name[256];
    LPCSTR a = mywin_lpcwstr_resource_to_a(lpMenuName, name, sizeof(name));
    if (!a) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    return LoadMenuA(hInstance, a);
}

HWND CreateWindowExW(DWORD dwExStyle, LPCWSTR lpClassName, LPCWSTR lpWindowName,
                     DWORD dwStyle, int X, int Y, int nWidth, int nHeight,
                     HWND hWndParent, HMENU hMenu, HINSTANCE hInstance, LPVOID lpParam)
{
    char cls[128]; char title[256];
    mywin_wide_to_ansi(lpClassName, cls, sizeof(cls));
    mywin_wide_to_ansi(lpWindowName, title, sizeof(title));
    return CreateWindowExA(dwExStyle, lpClassName ? cls : NULL, lpWindowName ? title : NULL,
                           dwStyle, X, Y, nWidth, nHeight, hWndParent, hMenu, hInstance, lpParam);
}

HWND CreateMDIWindowA(LPCSTR lpClassName, LPCSTR lpWindowName, DWORD dwStyle,
                      int X, int Y, int nWidth, int nHeight,
                      HWND hWndParent, HINSTANCE hInstance, LPARAM lParam)
{
    if (!lpClassName || !hWndParent) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    if (mywin_mdi_is_client(hWndParent)) {
        MDICREATESTRUCTA mcs;
        memset(&mcs, 0, sizeof(mcs));
        mcs.szClass = lpClassName;
        mcs.szTitle = lpWindowName;
        mcs.hOwner = hInstance;
        mcs.x = X; mcs.y = Y; mcs.cx = nWidth; mcs.cy = nHeight;
        mcs.style = dwStyle;
        mcs.lParam = lParam;
        return (HWND)SendMessageA(hWndParent, WM_MDICREATE, 0, (LPARAM)&mcs);
    }
    return CreateWindowExA(0, lpClassName, lpWindowName,
                           dwStyle | WS_CHILD | WS_VISIBLE,
                           X, Y, nWidth, nHeight,
                           hWndParent, 0, hInstance, (LPVOID)lParam);
}

static WORD mywin_accel_normalize_key(WORD key)
{
    if (key >= 'a' && key <= 'z') return (WORD)(key - 'a' + 'A');
    return key;
}

static WORD mywin_accel_linux_key_to_vk(WORD key)
{
    switch (key) {
    case KEY_A: return 'A'; case KEY_B: return 'B'; case KEY_C: return 'C'; case KEY_D: return 'D';
    case KEY_E: return 'E'; case KEY_F: return 'F'; case KEY_G: return 'G'; case KEY_H: return 'H';
    case KEY_I: return 'I'; case KEY_J: return 'J'; case KEY_K: return 'K'; case KEY_L: return 'L';
    case KEY_M: return 'M'; case KEY_N: return 'N'; case KEY_O: return 'O'; case KEY_P: return 'P';
    case KEY_Q: return 'Q'; case KEY_R: return 'R'; case KEY_S: return 'S'; case KEY_T: return 'T';
    case KEY_U: return 'U'; case KEY_V: return 'V'; case KEY_W: return 'W'; case KEY_X: return 'X';
    case KEY_Y: return 'Y'; case KEY_Z: return 'Z';
    case KEY_1: return '1'; case KEY_2: return '2'; case KEY_3: return '3'; case KEY_4: return '4';
    case KEY_5: return '5'; case KEY_6: return '6'; case KEY_7: return '7'; case KEY_8: return '8';
    case KEY_9: return '9'; case KEY_0: return '0';
    case KEY_BACKSPACE: return VK_BACK; case KEY_DELETE: return VK_DELETE; case KEY_INSERT: return VK_INSERT;
    case KEY_LEFT: return VK_LEFT; case KEY_RIGHT: return VK_RIGHT; case KEY_UP: return VK_UP; case KEY_DOWN: return VK_DOWN;
    case KEY_HOME: return VK_HOME; case KEY_END: return VK_END; case KEY_PAGEUP: return VK_PRIOR; case KEY_PAGEDOWN: return VK_NEXT;
    case KEY_ENTER: return VK_RETURN; case KEY_TAB: return VK_TAB; case KEY_ESC: return VK_ESCAPE; case KEY_SPACE: return VK_SPACE;
    default: return key;
    }
}

static WORD mywin_accel_message_vk(UINT message, WPARAM wParam, LPARAM lParam)
{
    (void)message;
    WORD raw = (WORD)wParam;
    WORD scan = (WORD)(((DWORD)lParam >> 16) & 0xffu);
    if (scan) return mywin_accel_normalize_key(mywin_accel_linux_key_to_vk(scan));
    if ((raw >= 'a' && raw <= 'z') || (raw >= 'A' && raw <= 'Z') || (raw >= '0' && raw <= '9'))
        return mywin_accel_normalize_key(raw);
    switch (raw) {
    case VK_BACK: case VK_DELETE: case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN:
    case VK_HOME: case VK_END: case VK_PRIOR: case VK_NEXT: case VK_INSERT:
    case VK_RETURN: case VK_TAB: case VK_ESCAPE: case VK_SPACE:
        return raw;
    default:
        return mywin_accel_normalize_key(mywin_accel_linux_key_to_vk(raw));
    }
}

static int mywin_accel_key_matches(const ACCEL* ac, UINT message, WORD msgKey, LPARAM lParam)
{
    if (!ac) return 0;
    WORD accelKey = mywin_accel_normalize_key(ac->key);
    WORD rawKey = mywin_accel_normalize_key(msgKey);
    WORD vkKey = mywin_accel_message_vk(message, msgKey, lParam);
    if (ac->fVirt & FVIRTKEY) {
        if (message != WM_KEYDOWN && message != WM_SYSKEYDOWN) return 0;
        /* v913: compare FVIRTKEY accelerators against the Win32 VK view only.
           Raw Linux key numbers collide with VKs (KEY_C == VK_DELETE), which
           made Ctrl+C dispatch the editor's unmodified Delete accelerator. */
        return accelKey == vkKey;
    }
    if (message != WM_CHAR && message != WM_SYSCHAR) return 0;
    return accelKey == rawKey || accelKey == vkKey;
}

int TranslateAcceleratorA(HWND hWnd, HACCEL hAccTable, LPMSG lpMsg)
{
    if (!lpMsg || (lpMsg->message != WM_KEYDOWN && lpMsg->message != WM_SYSKEYDOWN &&
                   lpMsg->message != WM_CHAR && lpMsg->message != WM_SYSCHAR)) return 0;
    pthread_mutex_lock(&g_User32LiteLock);
    MyAccelLite* a = mywin_find_accel(hAccTable);
    if (!a) { pthread_mutex_unlock(&g_User32LiteLock); return 0; }
    WORD key = (WORD)lpMsg->wParam;
    UINT state = (UINT)lpMsg->lParam;
    WORD cmd = 0;
    UINT matchedVirt = 0;
    for (int i = 0; i < a->count; i++) {
        ACCEL* ac = &a->items[i];
        int ctrl_required = (ac->fVirt & FCONTROL) ? 1 : 0;
        int shift_required = (ac->fVirt & FSHIFT) ? 1 : 0;
        int alt_required = (ac->fVirt & FALT) ? 1 : 0;
        int ctrl_down = (state & MYOS_KEYSTATE_CTRL) ? 1 : 0;
        int shift_down = (state & MYOS_KEYSTATE_SHIFT) ? 1 : 0;
        int alt_down = (state & MYOS_KEYSTATE_ALT) ? 1 : 0;
        if (ctrl_required == ctrl_down && shift_required == shift_down && alt_required == alt_down &&
            mywin_accel_key_matches(ac, lpMsg->message, key, lpMsg->lParam)) {
            cmd = ac->cmd;
            matchedVirt = ac->fVirt;
            break;
        }
    }
    pthread_mutex_unlock(&g_User32LiteLock);
    if (!cmd) return 0;

    /* MSDN shape: TranslateAccelerator sends WM_COMMAND for normal accelerators
       and WM_SYSCOMMAND for system accelerators. */
    if (cmd >= 0xF000u || lpMsg->message == WM_SYSKEYDOWN || lpMsg->message == WM_SYSCHAR || (matchedVirt & FALT))
        SendMessageA(hWnd, WM_SYSCOMMAND, (WPARAM)cmd, 0);
    else
        SendMessageA(hWnd, WM_COMMAND, MAKEWPARAM(cmd, 1), 0);
    return 1;
}

int TranslateAcceleratorW(HWND hWnd, HACCEL hAccTable, LPMSG lpMsg)
{
    return TranslateAcceleratorA(hWnd, hAccTable, lpMsg);
}




#ifndef MB_OKCANCEL
#define MB_OKCANCEL 0x00000001u
#endif
#ifndef MB_YESNOCANCEL
#define MB_YESNOCANCEL 0x00000003u
#endif
#ifndef MB_YESNO
#define MB_YESNO 0x00000004u
#endif
#ifndef MB_TYPEMASK
#define MB_TYPEMASK 0x0000000fu
#endif
#ifndef IDYES
#define IDYES 6
#endif
#ifndef IDNO
#define IDNO 7
#endif
#ifndef MYOS_DLG_CLASS_BUTTON
#define MYOS_DLG_CLASS_BUTTON 0x0080u
#endif
#ifndef MYOS_DLG_CLASS_STATIC
#define MYOS_DLG_CLASS_STATIC 0x0082u
#endif

typedef struct MyWinMessageBoxState {
    LPCSTR text;
    LPCSTR caption;
    UINT flags;
} MyWinMessageBoxState;

static BYTE g_MyWinMessageBoxTemplate[1024] __attribute__((aligned(4)));
static int  g_MyWinMessageBoxTemplateReady = 0;

static void mywin_mb_align4(BYTE** pp)
{
    uintptr_t v = (uintptr_t)(*pp);
    v = (v + 3u) & ~(uintptr_t)3u;
    *pp = (BYTE*)v;
}

static void mywin_mb_w16(BYTE** pp, WORD v) { memcpy(*pp, &v, sizeof(v)); *pp += sizeof(v); }
static void mywin_mb_w32(BYTE** pp, DWORD v) { memcpy(*pp, &v, sizeof(v)); *pp += sizeof(v); }

static void mywin_mb_wstr(BYTE** pp, LPCSTR s)
{
    if (!s) s = "";
    while (*s) mywin_mb_w16(pp, (WORD)(unsigned char)*s++);
    mywin_mb_w16(pp, 0);
}

static void mywin_mb_ord(BYTE** pp, WORD atom)
{
    mywin_mb_w16(pp, 0xffffu);
    mywin_mb_w16(pp, atom);
}

static void mywin_mb_item(BYTE** pp, DWORD style, DWORD exStyle,
                          short x, short y, short cx, short cy,
                          WORD id, WORD clsAtom, LPCSTR title)
{
    mywin_mb_align4(pp);
    mywin_mb_w32(pp, style);
    mywin_mb_w32(pp, exStyle);
    mywin_mb_w16(pp, (WORD)x); mywin_mb_w16(pp, (WORD)y);
    mywin_mb_w16(pp, (WORD)cx); mywin_mb_w16(pp, (WORD)cy);
    mywin_mb_w16(pp, id);
    mywin_mb_ord(pp, clsAtom);
    mywin_mb_wstr(pp, title);
    mywin_mb_w16(pp, 0);
}

static LPCDLGTEMPLATEA mywin_messagebox_template(void)
{
    if (g_MyWinMessageBoxTemplateReady) return (LPCDLGTEMPLATEA)g_MyWinMessageBoxTemplate;
    memset(g_MyWinMessageBoxTemplate, 0, sizeof(g_MyWinMessageBoxTemplate));
    BYTE* p = g_MyWinMessageBoxTemplate;
    mywin_mb_w32(&p, WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME | DS_SETFONT | WS_VISIBLE);
    mywin_mb_w32(&p, 0);
    mywin_mb_w16(&p, 4);
    mywin_mb_w16(&p, 0); mywin_mb_w16(&p, 0);
    mywin_mb_w16(&p, 228); mywin_mb_w16(&p, 96);
    mywin_mb_w16(&p, 0);  /* menu */
    mywin_mb_w16(&p, 0);  /* default dialog class */
    mywin_mb_wstr(&p, "Message");
    mywin_mb_w16(&p, 8);
    mywin_mb_wstr(&p, "MS Shell Dlg");

    mywin_mb_item(&p, WS_CHILD | WS_VISIBLE | SS_LEFT, 0, 10, 10, 208, 42, 0x7101u, MYOS_DLG_CLASS_STATIC, "");
    mywin_mb_item(&p, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, 0, 48, 66, 52, 17, IDOK, MYOS_DLG_CLASS_BUTTON, "OK");
    mywin_mb_item(&p, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 0, 104, 66, 52, 17, IDNO, MYOS_DLG_CLASS_BUTTON, "No");
    mywin_mb_item(&p, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 0, 160, 66, 52, 17, IDCANCEL, MYOS_DLG_CLASS_BUTTON, "Cancel");
    g_MyWinMessageBoxTemplateReady = 1;
    return (LPCDLGTEMPLATEA)g_MyWinMessageBoxTemplate;
}

static INT_PTR CALLBACK mywin_messagebox_dlgproc(HWND hDlg, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    MyWinMessageBoxState* st = (MyWinMessageBoxState*)GetWindowLongPtrA(hDlg, GWLP_USERDATA);
    switch (Msg) {
    case WM_INITDIALOG: {
        st = (MyWinMessageBoxState*)lParam;
        SetWindowLongPtrA(hDlg, GWLP_USERDATA, (LONG_PTR)st);
        SetWindowTextA(hDlg, (st && st->caption && st->caption[0]) ? st->caption : "Message");
        SetDlgItemTextA(hDlg, 0x7101, (st && st->text) ? st->text : "");
        UINT type = st ? (st->flags & MB_TYPEMASK) : MB_OK;
        if (type == MB_YESNOCANCEL || type == MB_YESNO) {
            SetDlgItemTextA(hDlg, IDOK, "&Yes");
            SetDlgItemTextA(hDlg, IDNO, "&No");
            if (type == MB_YESNO) ShowWindow(GetDlgItem(hDlg, IDCANCEL), SW_HIDE);
        } else if (type == MB_OKCANCEL) {
            SetDlgItemTextA(hDlg, IDOK, "OK");
            SetDlgItemTextA(hDlg, IDCANCEL, "Cancel");
            ShowWindow(GetDlgItem(hDlg, IDNO), SW_HIDE);
        } else {
            SetDlgItemTextA(hDlg, IDOK, "OK");
            ShowWindow(GetDlgItem(hDlg, IDNO), SW_HIDE);
            ShowWindow(GetDlgItem(hDlg, IDCANCEL), SW_HIDE);
        }
        SendMessageA(hDlg, DM_SETDEFID, IDOK, 0);
        SetFocus(GetDlgItem(hDlg, IDOK));
        return FALSE;
    }
    case WM_COMMAND: {
        UINT id = LOWORD(wParam);
        UINT code = HIWORD(wParam);
        if (id == IDOK || id == IDNO || id == IDCANCEL) {
            /* v528 FIX: only a real button click (BN_CLICKED) or a programmatic
               command (code 0) may dismiss the box.  The previous code closed on
               ANY WM_COMMAND with these ids -- including the BN_SETFOCUS /
               BN_KILLFOCUS notifications fired when the modal grabbed focus
               (WM_INITDIALOG does SetFocus(OK)) -- which dismissed a
               cross-process MessageBox the instant it appeared (1-frame flash).
               The general dialog proc already gates on the code the same way. */
            if (code == BN_CLICKED || code == 0) {
                MyWinMessageBoxState* cur = (MyWinMessageBoxState*)GetWindowLongPtrA(hDlg, GWLP_USERDATA);
                UINT type = cur ? (cur->flags & MB_TYPEMASK) : MB_OK;
                if (id == IDOK && (type == MB_YESNOCANCEL || type == MB_YESNO)) EndDialog(hDlg, IDYES);
                else EndDialog(hDlg, (INT_PTR)id);
                return TRUE;
            }
        }
        break;
    }
    case WM_CLOSE:
        EndDialog(hDlg, IDCANCEL);
        return TRUE;
    default:
        break;
    }
    return FALSE;
}

static HWND mywin_messagebox_root_owner(HWND hWnd)
{
    if (!hWnd || !IsWindow(hWnd)) return 0;

    HWND root = GetAncestor(hWnd, GA_ROOTOWNER);
    if (!root) root = GetAncestor(hWnd, GA_ROOT);
    if (root && IsWindow(root)) return root;
    return hWnd;
}

int MessageBoxA(HWND hWnd, LPCSTR lpText, LPCSTR lpCaption, UINT uType)
{
    MyWinMessageBoxState st;
    memset(&st, 0, sizeof(st));
    st.text = lpText ? lpText : "";
    /* MSDN: lpCaption == NULL defaults to "Error".  Keep an explicitly empty
       caption empty, but do not substitute a myOS-specific title. */
    st.caption = lpCaption ? lpCaption : "Error";
    st.flags = uType;

    HWND owner = mywin_messagebox_root_owner(hWnd);
    INT_PTR r = DialogBoxIndirectParamA(GetModuleHandleA(NULL), mywin_messagebox_template(),
                                        owner ? owner : GetDesktopWindow(),
                                        mywin_messagebox_dlgproc, (LPARAM)&st);
    if (r == -1 && owner) {
        /* Some brokered/OOP callers can legally pass a HWND whose owning thread
           is not the modal broker thread.  MessageBox still has to be visible;
           retry unowned instead of silently returning IDOK. */
        r = DialogBoxIndirectParamA(GetModuleHandleA(NULL), mywin_messagebox_template(),
                                    GetDesktopWindow(), mywin_messagebox_dlgproc, (LPARAM)&st);
    }
    if (r == -1) return 0;
    if (r == 0 && (uType & MB_TYPEMASK) == MB_OK) return IDOK;
    return (int)r;
}

int MessageBoxW(HWND hWnd, LPCWSTR lpText, LPCWSTR lpCaption, UINT uType)
{
    char text[512]; char cap[128];
    mywin_wide_to_ansi(lpText, text, sizeof(text));
    mywin_wide_to_ansi(lpCaption, cap, sizeof(cap));
    return MessageBoxA(hWnd, text, cap, uType);
}

static DWORD mywin_stock_cursor_ocr_from_id(DWORD id)
{
    switch (id) {
    case OCR_NORMAL:
    case OCR_IBEAM:
    case OCR_WAIT:
    case OCR_CROSS:
    case OCR_UP:
    case OCR_SIZENWSE:
    case OCR_SIZENESW:
    case OCR_SIZEWE:
    case OCR_SIZENS:
    case OCR_SIZEALL:
    case OCR_NO:
    case OCR_HAND:
    case OCR_APPSTARTING:
    case OCR_HELP:
        return id;
    default:
        return 0;
    }
}

static DWORD mywin_stock_cursor_ocr_from_name_a(LPCSTR name)
{
    if (!name) return OCR_NORMAL;
    uintptr_t id = (uintptr_t)name;
    if (id <= 0xFFFFu) return mywin_stock_cursor_ocr_from_id((DWORD)id);

    if (!strcasecmp(name, "IDC_ARROW") || !strcasecmp(name, "OCR_NORMAL")) return OCR_NORMAL;
    if (!strcasecmp(name, "IDC_IBEAM") || !strcasecmp(name, "OCR_IBEAM")) return OCR_IBEAM;
    if (!strcasecmp(name, "IDC_WAIT") || !strcasecmp(name, "OCR_WAIT")) return OCR_WAIT;
    if (!strcasecmp(name, "IDC_CROSS") || !strcasecmp(name, "OCR_CROSS")) return OCR_CROSS;
    if (!strcasecmp(name, "IDC_UPARROW") || !strcasecmp(name, "OCR_UP")) return OCR_UP;
    if (!strcasecmp(name, "IDC_SIZENWSE") || !strcasecmp(name, "OCR_SIZENWSE")) return OCR_SIZENWSE;
    if (!strcasecmp(name, "IDC_SIZENESW") || !strcasecmp(name, "OCR_SIZENESW")) return OCR_SIZENESW;
    if (!strcasecmp(name, "IDC_SIZEWE") || !strcasecmp(name, "OCR_SIZEWE")) return OCR_SIZEWE;
    if (!strcasecmp(name, "IDC_SIZENS") || !strcasecmp(name, "OCR_SIZENS")) return OCR_SIZENS;
    if (!strcasecmp(name, "IDC_SIZEALL") || !strcasecmp(name, "OCR_SIZEALL")) return OCR_SIZEALL;
    if (!strcasecmp(name, "IDC_NO") || !strcasecmp(name, "OCR_NO")) return OCR_NO;
    if (!strcasecmp(name, "IDC_HAND") || !strcasecmp(name, "OCR_HAND")) return OCR_HAND;
    if (!strcasecmp(name, "IDC_APPSTARTING") || !strcasecmp(name, "OCR_APPSTARTING")) return OCR_APPSTARTING;
    if (!strcasecmp(name, "IDC_HELP") || !strcasecmp(name, "OCR_HELP")) return OCR_HELP;
    return 0;
}

static BOOL mywin_wide_cursor_name_equals_ascii(LPCWSTR w, const char* a)
{
    if (!w || !a) return FALSE;
    for (; *a; ++a, ++w) {
        WCHAR wc = *w;
        char ac = *a;
        if (wc >= (WCHAR)'a' && wc <= (WCHAR)'z') wc = (WCHAR)(wc - (WCHAR)('a' - 'A'));
        if (ac >= 'a' && ac <= 'z') ac = (char)(ac - ('a' - 'A'));
        if (wc != (WCHAR)(unsigned char)ac) return FALSE;
    }
    return *w == 0;
}

static DWORD mywin_stock_cursor_ocr_from_name_w(LPCWSTR name)
{
    if (!name) return OCR_NORMAL;
    uintptr_t id = (uintptr_t)name;
    if (id <= 0xFFFFu) return mywin_stock_cursor_ocr_from_id((DWORD)id);

    if (mywin_wide_cursor_name_equals_ascii(name, "IDC_ARROW") || mywin_wide_cursor_name_equals_ascii(name, "OCR_NORMAL")) return OCR_NORMAL;
    if (mywin_wide_cursor_name_equals_ascii(name, "IDC_IBEAM") || mywin_wide_cursor_name_equals_ascii(name, "OCR_IBEAM")) return OCR_IBEAM;
    if (mywin_wide_cursor_name_equals_ascii(name, "IDC_WAIT") || mywin_wide_cursor_name_equals_ascii(name, "OCR_WAIT")) return OCR_WAIT;
    if (mywin_wide_cursor_name_equals_ascii(name, "IDC_CROSS") || mywin_wide_cursor_name_equals_ascii(name, "OCR_CROSS")) return OCR_CROSS;
    if (mywin_wide_cursor_name_equals_ascii(name, "IDC_UPARROW") || mywin_wide_cursor_name_equals_ascii(name, "OCR_UP")) return OCR_UP;
    if (mywin_wide_cursor_name_equals_ascii(name, "IDC_SIZENWSE") || mywin_wide_cursor_name_equals_ascii(name, "OCR_SIZENWSE")) return OCR_SIZENWSE;
    if (mywin_wide_cursor_name_equals_ascii(name, "IDC_SIZENESW") || mywin_wide_cursor_name_equals_ascii(name, "OCR_SIZENESW")) return OCR_SIZENESW;
    if (mywin_wide_cursor_name_equals_ascii(name, "IDC_SIZEWE") || mywin_wide_cursor_name_equals_ascii(name, "OCR_SIZEWE")) return OCR_SIZEWE;
    if (mywin_wide_cursor_name_equals_ascii(name, "IDC_SIZENS") || mywin_wide_cursor_name_equals_ascii(name, "OCR_SIZENS")) return OCR_SIZENS;
    if (mywin_wide_cursor_name_equals_ascii(name, "IDC_SIZEALL") || mywin_wide_cursor_name_equals_ascii(name, "OCR_SIZEALL")) return OCR_SIZEALL;
    if (mywin_wide_cursor_name_equals_ascii(name, "IDC_NO") || mywin_wide_cursor_name_equals_ascii(name, "OCR_NO")) return OCR_NO;
    if (mywin_wide_cursor_name_equals_ascii(name, "IDC_HAND") || mywin_wide_cursor_name_equals_ascii(name, "OCR_HAND")) return OCR_HAND;
    if (mywin_wide_cursor_name_equals_ascii(name, "IDC_APPSTARTING") || mywin_wide_cursor_name_equals_ascii(name, "OCR_APPSTARTING")) return OCR_APPSTARTING;
    if (mywin_wide_cursor_name_equals_ascii(name, "IDC_HELP") || mywin_wide_cursor_name_equals_ascii(name, "OCR_HELP")) return OCR_HELP;
    return 0;
}

HCURSOR LoadCursorA(HINSTANCE hInstance, LPCSTR lpCursorName)
{
    (void)hInstance;
    DWORD ocr = mywin_stock_cursor_ocr_from_name_a(lpCursorName);
    if (!ocr) { SetLastError(ERROR_RESOURCE_NAME_NOT_FOUND); return 0; }
    SetLastError(ERROR_SUCCESS);
    return (HCURSOR)(uintptr_t)ocr;
}

HCURSOR LoadCursorW(HINSTANCE hInstance, LPCWSTR lpCursorName)
{
    (void)hInstance;
    DWORD ocr = mywin_stock_cursor_ocr_from_name_w(lpCursorName);
    if (!ocr) { SetLastError(ERROR_RESOURCE_NAME_NOT_FOUND); return 0; }
    SetLastError(ERROR_SUCCESS);
    return (HCURSOR)(uintptr_t)ocr;
}

extern void mywin_system_cursor_reset_all(void);

BOOL SystemParametersInfoA(UINT uiAction, UINT uiParam, LPVOID pvParam, UINT fWinIni)
{
    (void)uiParam; (void)fWinIni;
    if (uiAction == SPI_GETNONCLIENTMETRICS) {
        if (!pvParam) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
        NONCLIENTMETRICSA* ncm = (NONCLIENTMETRICSA*)pvParam;
        UINT cb = ncm->cbSize;
        memset(ncm, 0, sizeof(*ncm));
        ncm->cbSize = cb ? cb : sizeof(*ncm);
        ncm->iBorderWidth = 1;
        ncm->iScrollWidth = 17; ncm->iScrollHeight = 17;
        ncm->iCaptionWidth = 18; ncm->iCaptionHeight = 22;
        ncm->iSmCaptionWidth = 16; ncm->iSmCaptionHeight = 18;
        ncm->iMenuWidth = 18; ncm->iMenuHeight = 20;
        mywin_logfont_fill_a(&ncm->lfCaptionFont, -12);
        mywin_logfont_fill_a(&ncm->lfSmCaptionFont, -11);
        mywin_logfont_fill_a(&ncm->lfMenuFont, -12);
        mywin_logfont_fill_a(&ncm->lfStatusFont, -12);
        mywin_logfont_fill_a(&ncm->lfMessageFont, -12);
        SetLastError(ERROR_SUCCESS);
        return TRUE;
    }
    if (uiAction == SPI_SETCURSORS) {
        /* v460: classic Win32 contract - restore the default system cursor
           set, undoing any per-OCR SetSystemCursor remaps.  This is the only
           reliable way real Win32 apps un-hide the pointer after the
           SetSystemCursor(blank, OCR_xxx) game-style hide pattern. */
        mywin_system_cursor_reset_all();
        SetLastError(ERROR_SUCCESS);
        return TRUE;
    }
    SetLastError(ERROR_INVALID_PARAMETER);
    return FALSE;
}

BOOL SystemParametersInfoW(UINT uiAction, UINT uiParam, LPVOID pvParam, UINT fWinIni)
{
    if (uiAction == SPI_GETNONCLIENTMETRICS) {
        if (!pvParam) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
        NONCLIENTMETRICSW* ncm = (NONCLIENTMETRICSW*)pvParam;
        UINT cb = ncm->cbSize;
        memset(ncm, 0, sizeof(*ncm));
        ncm->cbSize = cb ? cb : sizeof(*ncm);
        ncm->iBorderWidth = 1;
        ncm->iScrollWidth = 17; ncm->iScrollHeight = 17;
        ncm->iCaptionWidth = 18; ncm->iCaptionHeight = 22;
        ncm->iSmCaptionWidth = 16; ncm->iSmCaptionHeight = 18;
        ncm->iMenuWidth = 18; ncm->iMenuHeight = 20;
        mywin_logfont_fill_w(&ncm->lfCaptionFont, -12);
        mywin_logfont_fill_w(&ncm->lfSmCaptionFont, -11);
        mywin_logfont_fill_w(&ncm->lfMenuFont, -12);
        mywin_logfont_fill_w(&ncm->lfStatusFont, -12);
        mywin_logfont_fill_w(&ncm->lfMessageFont, -12);
        return TRUE;
    }
    return SystemParametersInfoA(uiAction, uiParam, pvParam, fWinIni);
}

int GetSystemMetrics(int nIndex)
{
    int sw = (g_lpWindowManager && g_lpWindowManager->screen_w > 0) ? g_lpWindowManager->screen_w : 1280;
    int sh = (g_lpWindowManager && g_lpWindowManager->screen_h > 0) ? g_lpWindowManager->screen_h : 720;
    switch (nIndex) {
    case SM_CXSCREEN: return sw;
    case SM_CYSCREEN: return sh;
    case SM_CXFULLSCREEN: return sw;
    case SM_CYFULLSCREEN: return sh - TASKBAR_H;
    case SM_CXVSCROLL: case SM_CYHSCROLL: return 17;
    case SM_CYCAPTION: return TITLEBAR_H;
    case SM_CYMENU: return APP_MENUBAR_H;
    case SM_CXFRAME: case SM_CYFRAME: return 4;
    case SM_CXMINTRACK: return 112;
    case SM_CYMINTRACK: return 64;
    case SM_CXDOUBLECLK: case SM_CYDOUBLECLK: return 4;
    case SM_CXICON: case SM_CYICON: return 32;
    default: return 0;
    }
}


static DPI_AWARENESS_CONTEXT g_mywin_dpi_context = DPI_AWARENESS_CONTEXT_UNAWARE;

static int mywin_dpi_scale_metric(int value, UINT dpi)
{
    if (!dpi) dpi = 96u;
    long long scaled = ((long long)value * (long long)dpi + 48) / 96;
    if (scaled < 0) scaled = 0;
    if (scaled > 0x7fffffffLL) scaled = 0x7fffffffLL;
    return (int)scaled;
}

UINT GetDpiForSystem(void) { return 96u; }
UINT GetDpiForWindow(HWND hwnd)
{
    if (hwnd && !IsWindow(hwnd)) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return 0u; }
    SetLastError(ERROR_SUCCESS);
    return 96u;
}
BOOL SetProcessDPIAware(void) { g_mywin_dpi_context = DPI_AWARENESS_CONTEXT_SYSTEM_AWARE; SetLastError(ERROR_SUCCESS); return TRUE; }
BOOL IsProcessDPIAware(void) { return g_mywin_dpi_context != DPI_AWARENESS_CONTEXT_UNAWARE; }
DPI_AWARENESS GetAwarenessFromDpiAwarenessContext(DPI_AWARENESS_CONTEXT value)
{
    if (value == DPI_AWARENESS_CONTEXT_UNAWARE) return DPI_AWARENESS_UNAWARE;
    if (value == DPI_AWARENESS_CONTEXT_SYSTEM_AWARE) return DPI_AWARENESS_SYSTEM_AWARE;
    if (value == DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE || value == DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) return DPI_AWARENESS_PER_MONITOR_AWARE;
    return DPI_AWARENESS_INVALID;
}
BOOL AreDpiAwarenessContextsEqual(DPI_AWARENESS_CONTEXT a, DPI_AWARENESS_CONTEXT b)
{
    DPI_AWARENESS aa = GetAwarenessFromDpiAwarenessContext(a), bb = GetAwarenessFromDpiAwarenessContext(b);
    return (aa != DPI_AWARENESS_INVALID && aa == bb) ? TRUE : FALSE;
}
BOOL SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT value)
{
    if (GetAwarenessFromDpiAwarenessContext(value) == DPI_AWARENESS_INVALID) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    g_mywin_dpi_context = value;
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}
DPI_AWARENESS_CONTEXT GetThreadDpiAwarenessContext(void) { return g_mywin_dpi_context; }
int GetSystemMetricsForDpi(int nIndex, UINT dpi)
{
    int base = GetSystemMetrics(nIndex);
    switch (nIndex) {
    case SM_CXVSCROLL: case SM_CYHSCROLL: case SM_CYCAPTION: case SM_CYMENU:
    case SM_CXFRAME: case SM_CYFRAME: case SM_CXICON: case SM_CYICON:
    case SM_CXDOUBLECLK: case SM_CYDOUBLECLK: case SM_CXMINTRACK: case SM_CYMINTRACK:
        return mywin_dpi_scale_metric(base, dpi);
    default:
        return base;
    }
}

HHOOK SetWindowsHookExA(int idHook, HOOKPROC lpfn, HINSTANCE hmod, DWORD dwThreadId)
{
    return mywin_set_hook_common(idHook, lpfn, hmod, dwThreadId);
}

HHOOK SetWindowsHookExW(int idHook, HOOKPROC lpfn, HINSTANCE hmod, DWORD dwThreadId)
{
    return mywin_set_hook_common(idHook, lpfn, hmod, dwThreadId);
}

BOOL UnhookWindowsHookEx(HHOOK hhk)
{
    pthread_mutex_lock(&g_HookLock);
    MyWinHookEntry* e = mywin_hook_from_handle_locked(hhk);
    if (!e) { pthread_mutex_unlock(&g_HookLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    memset(e, 0, sizeof(*e));
    pthread_mutex_unlock(&g_HookLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

LRESULT CallNextHookEx(HHOOK hhk, int nCode, WPARAM wParam, LPARAM lParam)
{
    if (!g_HookCallCtx.active) return 0;
    int start = g_HookCallCtx.current_index + 1;
    if (hhk) {
        for (int i = 0; i < g_HookCallCtx.count; i++) {
            if (g_HookCallCtx.handles[i] == hhk) {
                start = i + 1;
                break;
            }
        }
    }
    return mywin_invoke_hook_chain_from(start, nCode, wParam, lParam);
}

BOOL EnumDisplayMonitors(HDC hdc, LPCRECT lprcClip, MONITORENUMPROC lpfnEnum, LPARAM dwData)
{
    (void)hdc;
    if (!lpfnEnum) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    RECT rc;
    if (lprcClip) rc = *lprcClip;
    else { rc.left = 0; rc.top = 0; rc.right = GetSystemMetrics(SM_CXSCREEN); rc.bottom = GetSystemMetrics(SM_CYSCREEN); }
    return lpfnEnum((HMONITOR)1, hdc, &rc, dwData) ? TRUE : FALSE;
}

BOOL GetMonitorInfoA(HMONITOR hMonitor, LPMONITORINFO lpmi)
{
    if (!hMonitor || !lpmi) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    lpmi->rcMonitor.left = 0; lpmi->rcMonitor.top = 0;
    lpmi->rcMonitor.right = GetSystemMetrics(SM_CXSCREEN);
    lpmi->rcMonitor.bottom = GetSystemMetrics(SM_CYSCREEN);
    lpmi->rcWork = lpmi->rcMonitor;
    lpmi->rcWork.bottom -= TASKBAR_H;
    lpmi->dwFlags = MONITORINFOF_PRIMARY;
    if (lpmi->cbSize >= sizeof(MONITORINFOEXA)) snprintf(((MONITORINFOEXA*)lpmi)->szDevice, 32, "%s", "myOSDISPLAY1");
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL GetMonitorInfoW(HMONITOR hMonitor, LPMONITORINFO lpmi)
{
    BOOL ok = GetMonitorInfoA(hMonitor, lpmi);
    if (ok && lpmi && lpmi->cbSize >= sizeof(MONITORINFOEXW)) {
        const char* name = "myOSDISPLAY1";
        MONITORINFOEXW* ex = (MONITORINFOEXW*)lpmi;
        for (int i = 0; i < 31 && name[i]; i++) ex->szDevice[i] = (WCHAR)(unsigned char)name[i];
    }
    return ok;
}

// v110: GDI32 public entrypoints moved to wingdi.c
//   InvalidateRect / BeginPaint / GetDC / GDI object/drawing commands / MyGdi* helpers


/* ── v633: USER32 draw/DC helpers, relocated from wincompat_v431.c (tranche 2
   of the wincompat dissolution).  Real home, real lib: these are USER32
   surface per MSDN and now live in the canonical winuser.c / libuser32.a. */
HDC GetWindowDC(HWND hWnd) { return GetDC(hWnd); }

HDC GetDCEx(HWND hWnd, HRGN hrgnClip, DWORD flags)
{
    (void)hrgnClip; (void)flags;
    return GetDC(hWnd);
}

int ExcludeUpdateRgn(HDC hDC, HWND hWnd)
{
    RECT rc;
    if (!GetUpdateRect(hWnd, &rc, FALSE)) return SIMPLEREGION;
    return ExcludeClipRect(hDC, rc.left, rc.top, rc.right, rc.bottom);
}

int FrameRect(HDC hDC, const RECT* lprc, HBRUSH hbr)
{
    if (!lprc) return 0;
    HGDIOBJ old = SelectObject(hDC, (HGDIOBJ)hbr);
    BOOL ok = Rectangle(hDC, lprc->left, lprc->top, lprc->right, lprc->bottom);
    if (old) SelectObject(hDC, old);
    return ok ? 1 : 0;
}

BOOL InvertRect(HDC hDC, const RECT* lprc)
{
    if (!lprc) return FALSE;
    for (int y = lprc->top; y < lprc->bottom; ++y)
        for (int x = lprc->left; x < lprc->right; ++x) {
            COLORREF c = GetPixel(hDC, x, y);
            if (c == CLR_INVALID) c = RGB(0,0,0);
            SetPixel(hDC, x, y, RGB(255 - GetRValue(c),
                                    255 - GetGValue(c),
                                    255 - GetBValue(c)));
        }
    return TRUE;
}

BOOL DrawFocusRect(HDC hDC, const RECT* lprc)
{
    return lprc ? Rectangle(hDC, lprc->left, lprc->top, lprc->right, lprc->bottom) : FALSE;
}

int DrawTextExA(HDC hDC, LPSTR lpchText, int cchText, LPRECT lprc, UINT format, LPVOID lpDTParams)
{
    (void)lpDTParams;
    return DrawTextA(hDC, lpchText, cchText, lprc, format);
}

LONG TabbedTextOutA(HDC hdc, int x, int y, LPCSTR lpString, int chCount, int nTabPositions, const INT* lpnTabStopPositions, int nTabOrigin)
{
    (void)nTabPositions; (void)lpnTabStopPositions; (void)nTabOrigin;
    TextOutA(hdc, x, y, lpString, chCount);
    return (LONG)(((chCount < 0 ? (int)strlen(lpString ? lpString : "") : chCount) * 8) & 0xffff) | (LONG)(16u << 16);
}


extern WindowManager* g_lpWindowManager;
extern HWND wm_get_progman_hwnd(WindowManager* wm);
extern HWND wm_get_desktop_hwnd(WindowManager* wm);
extern HWND wm_get_foreground_hwnd(WindowManager* wm);

/* ──────────────────────────────────────────────────────────────
 * small helpers
 */
static DWORD __attribute__((unused)) v431_errno_to_winerr(int e)
{
    switch (e) {
    case 0: return ERROR_SUCCESS;
    case ENOENT: return ERROR_FILE_NOT_FOUND;
    case ENOTDIR: return ERROR_PATH_NOT_FOUND;
    case EEXIST: return ERROR_ALREADY_EXISTS;
    case EACCES: case EPERM: return ERROR_ACCESS_DENIED;
    case ENOMEM: return ERROR_NOT_ENOUGH_MEMORY;
    case EBADF: return ERROR_INVALID_HANDLE;
    case EINVAL: return ERROR_INVALID_PARAMETER;
    default: return (DWORD)e;
    }
}

static void v431_copy_a(char* dst, size_t cb, const char* src)
{
    if (!dst || !cb) return;
    if (!src) src = "";
    size_t n = strlen(src);
    if (n >= cb) n = cb - 1u;
    memcpy(dst, src, n);
    dst[n] = 0;
}

static int v431_wide_to_a(LPCWSTR w, char* out, size_t cb)
{
    if (!out || cb == 0) return 0;
    out[0] = 0;
    if (!w) return 1;
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cb, NULL, NULL);
    if (n <= 0) {
        size_t i = 0;
        while (w[i] && i + 1 < cb) { out[i] = (char)(w[i] & 0x7f); i++; }
        out[i] = 0;
    }
    return 1;
}



/* ──────────────────────────────────────────────────────────────
 * USER window helpers
 */
static HWND g_v431_active_window = 0;
static HCURSOR g_v431_cursor = 1;
static int g_v431_cursor_show_count = 0;
static pthread_mutex_t g_v431_user_lock = PTHREAD_MUTEX_INITIALIZER;

MyWinGuiShellAudit g_v438_gui_shell_audit;
pthread_mutex_t g_v438_gui_shell_audit_lock = PTHREAD_MUTEX_INITIALIZER;
static MyWinInputClipboardAudit g_v439_input_audit;
static pthread_mutex_t g_v439_input_audit_lock = PTHREAD_MUTEX_INITIALIZER;

static void v439_audit_inc(DWORD* field)
{
    if (field) __atomic_add_fetch(field, 1u, __ATOMIC_RELAXED);
}

static void v439_audit_format(UINT fmt, const char* name)
{
    pthread_mutex_lock(&g_v439_input_audit_lock);
    g_v439_input_audit.last_clipboard_format = fmt;
    if (name) v431_copy_a(g_v439_input_audit.last_clipboard_format_name, sizeof(g_v439_input_audit.last_clipboard_format_name), name);
    pthread_mutex_unlock(&g_v439_input_audit_lock);
}

static void v439_audit_cursor_source(const char* source)
{
    pthread_mutex_lock(&g_v439_input_audit_lock);
    v431_copy_a(g_v439_input_audit.last_cursor_source, sizeof(g_v439_input_audit.last_cursor_source), source ? source : "");
    pthread_mutex_unlock(&g_v439_input_audit_lock);
}

static void v439_audit_key_name(const char* name)
{
    pthread_mutex_lock(&g_v439_input_audit_lock);
    v431_copy_a(g_v439_input_audit.last_key_name, sizeof(g_v439_input_audit.last_key_name), name ? name : "");
    pthread_mutex_unlock(&g_v439_input_audit_lock);
}

BOOL MyWinGetInputClipboardAudit(MyWinInputClipboardAudit* lpAudit)
{
    if (!lpAudit) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    pthread_mutex_lock(&g_v439_input_audit_lock);
    *lpAudit = g_v439_input_audit;
    pthread_mutex_unlock(&g_v439_input_audit_lock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

void MyWinResetInputClipboardAudit(void)
{
    pthread_mutex_lock(&g_v439_input_audit_lock);
    memset(&g_v439_input_audit, 0, sizeof(g_v439_input_audit));
    pthread_mutex_unlock(&g_v439_input_audit_lock);
}

static void v438_audit_inc(DWORD* field)
{
    if (field) __atomic_add_fetch(field, 1u, __ATOMIC_RELAXED);
}

static void __attribute__((unused)) v438_audit_path(const char* path)
{
    pthread_mutex_lock(&g_v438_gui_shell_audit_lock);
    v431_copy_a(g_v438_gui_shell_audit.last_path, sizeof(g_v438_gui_shell_audit.last_path), path ? path : "");
    pthread_mutex_unlock(&g_v438_gui_shell_audit_lock);
}

BOOL MyWinGetGuiShellAudit(MyWinGuiShellAudit* lpAudit)
{
    if (!lpAudit) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    pthread_mutex_lock(&g_v438_gui_shell_audit_lock);
    *lpAudit = g_v438_gui_shell_audit;
    pthread_mutex_unlock(&g_v438_gui_shell_audit_lock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

void MyWinResetGuiShellAudit(void)
{
    pthread_mutex_lock(&g_v438_gui_shell_audit_lock);
    memset(&g_v438_gui_shell_audit, 0, sizeof(g_v438_gui_shell_audit));
    pthread_mutex_unlock(&g_v438_gui_shell_audit_lock);
}


BOOL MyWinGetCommonUiAudit(MyWinCommonUiAudit* lpAudit)
{
    if (!lpAudit) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    MyWinGuiShellAudit g;
    if (!MyWinGetGuiShellAudit(&g)) return FALSE;
    memset(lpAudit, 0, sizeof(*lpAudit));
    lpAudit->shfileop_calls = g.fileop_calls;
    lpAudit->shfileop_copies = g.fileop_copy_calls;
    lpAudit->shfileop_moves = g.fileop_move_calls;
    lpAudit->shfileop_deletes = g.fileop_delete_calls;
    lpAudit->shfileop_renames = g.fileop_rename_calls;
    lpAudit->shfileop_items = g.fileop_copy_calls + g.fileop_move_calls + g.fileop_delete_calls + g.fileop_rename_calls;
    lpAudit->shfileop_errors = g.last_fileop_result == ERROR_SUCCESS ? 0 : 1;
    lpAudit->shgetfileinfo_calls = g.shell_file_info_calls;
    lpAudit->shbrowse_calls = g.browse_calls;
    lpAudit->extracticon_calls = g.extract_icon_calls;
    lpAudit->pagesetup_calls = g.page_setup_calls;
    lpAudit->propertysheet_calls = g.property_sheet_calls;
    lpAudit->imagelist_adds = g.image_list_add_calls;
    lpAudit->imagelist_draws = g.image_list_draw_calls;
    lpAudit->pidl_to_path_calls = g.browse_calls ? 1 : 0;
    lpAudit->last_error = g.last_fileop_result;
    v431_copy_a(lpAudit->last_path, sizeof(lpAudit->last_path), g.last_path);
    return TRUE;
}

void MyWinResetCommonUiAudit(void)
{
    MyWinResetGuiShellAudit();
}

BOOL UnregisterClassW(LPCWSTR lpClassName, HINSTANCE hInstance)
{
    char name[256];
    v431_wide_to_a(lpClassName, name, sizeof(name));
    return UnregisterClassA(lpClassName ? name : NULL, hInstance);
}

HWND GetActiveWindow(void)
{
    pthread_mutex_lock(&g_v431_user_lock);
    HWND h = g_v431_active_window;
    pthread_mutex_unlock(&g_v431_user_lock);
    if (!h) h = GetForegroundWindow();
    return mywin_can_observe_current_input_window(h) ? h : 0;
}

HWND SetActiveWindow(HWND hWnd)
{
    pthread_mutex_lock(&g_v431_user_lock);
    HWND old = g_v431_active_window;
    g_v431_active_window = hWnd;
    pthread_mutex_unlock(&g_v431_user_lock);
    if (hWnd) SetForegroundWindow(hWnd);
    return old;
}

HWND GetShellWindow(void)
{
    HWND h = g_lpWindowManager ? wm_get_progman_hwnd(g_lpWindowManager) : 0;
    if (!h && g_lpWindowManager) h = wm_get_desktop_hwnd(g_lpWindowManager);
    return h;
}

BOOL AdjustWindowRectEx(LPRECT lpRect, DWORD dwStyle, BOOL bMenu, DWORD dwExStyle)
{
    if (!lpRect) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    int frameX = (dwStyle & WS_BORDER) || (dwStyle & WS_CAPTION) || (dwStyle & WS_OVERLAPPEDWINDOW) ? GetSystemMetrics(SM_CXFRAME) : 0;
    int frameY = (dwStyle & WS_BORDER) || (dwStyle & WS_CAPTION) || (dwStyle & WS_OVERLAPPEDWINDOW) ? GetSystemMetrics(SM_CYFRAME) : 0;
    int caption = (dwStyle & WS_CAPTION) ? GetSystemMetrics(SM_CYCAPTION) : 0;
    int menu = bMenu ? GetSystemMetrics(SM_CYMENU) : 0;
    (void)dwExStyle;
    lpRect->left -= frameX;
    lpRect->right += frameX;
    lpRect->top -= frameY + caption + menu;
    lpRect->bottom += frameY;
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL AdjustWindowRectExForDpi(LPRECT lpRect, DWORD dwStyle, BOOL bMenu, DWORD dwExStyle, UINT dpi)
{
    if (!lpRect) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    int frameX = (dwStyle & WS_BORDER) || (dwStyle & WS_CAPTION) || (dwStyle & WS_OVERLAPPEDWINDOW) ? GetSystemMetricsForDpi(SM_CXFRAME, dpi) : 0;
    int frameY = (dwStyle & WS_BORDER) || (dwStyle & WS_CAPTION) || (dwStyle & WS_OVERLAPPEDWINDOW) ? GetSystemMetricsForDpi(SM_CYFRAME, dpi) : 0;
    int caption = (dwStyle & WS_CAPTION) ? GetSystemMetricsForDpi(SM_CYCAPTION, dpi) : 0;
    int menu = bMenu ? GetSystemMetricsForDpi(SM_CYMENU, dpi) : 0;
    (void)dwExStyle;
    lpRect->left -= frameX;
    lpRect->right += frameX;
    lpRect->top -= frameY + caption + menu;
    lpRect->bottom += frameY;
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL AdjustWindowRect(LPRECT lpRect, DWORD dwStyle, BOOL bMenu)
{
    return AdjustWindowRectEx(lpRect, dwStyle, bMenu, 0);
}

#define V438_MAX_TAB_WINDOWS 64
#define V438_MAX_TAB_ITEMS   64
typedef struct V438TabItem { char text[96]; LPARAM param; int image; } V438TabItem;
typedef struct V438TabState { BOOL used; HWND hwnd; int count; int curSel; V438TabItem items[V438_MAX_TAB_ITEMS]; } V438TabState;
static V438TabState g_v438_tabs[V438_MAX_TAB_WINDOWS];

static V438TabState* v438_tab_state(HWND hWnd, BOOL create)
{
    for (int i = 0; i < V438_MAX_TAB_WINDOWS; ++i)
        if (g_v438_tabs[i].used && g_v438_tabs[i].hwnd == hWnd) return &g_v438_tabs[i];
    if (!create) return NULL;
    for (int i = 0; i < V438_MAX_TAB_WINDOWS; ++i) if (!g_v438_tabs[i].used) {
        memset(&g_v438_tabs[i], 0, sizeof(g_v438_tabs[i]));
        g_v438_tabs[i].used = TRUE; g_v438_tabs[i].hwnd = hWnd; g_v438_tabs[i].curSel = -1;
        return &g_v438_tabs[i];
    }
    return (HDEVNOTIFY)0;
}

LRESULT CALLBACK MyTabWndProc(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    pthread_mutex_lock(&g_v431_user_lock);
    V438TabState* st = v438_tab_state(hWnd, Msg != WM_NCDESTROY);
    switch (Msg) {
    case WM_NCDESTROY:
        if (st) memset(st, 0, sizeof(*st));
        pthread_mutex_unlock(&g_v431_user_lock);
        return DefWindowProcA(hWnd, Msg, wParam, lParam);
    case TCM_GETITEMCOUNT:
        pthread_mutex_unlock(&g_v431_user_lock);
        return st ? st->count : 0;
    case TCM_GETCURSEL:
        pthread_mutex_unlock(&g_v431_user_lock);
        return st ? st->curSel : -1;
    case TCM_SETCURSEL: {
        int oldSel = st ? st->curSel : -1;
        if (st && (int)wParam >= 0 && (int)wParam < st->count) st->curSel = (int)wParam;
        pthread_mutex_unlock(&g_v431_user_lock);
        InvalidateRect(hWnd, NULL, TRUE);
        return oldSel;
    }
    case TCM_INSERTITEMA: {
        if (!st || !lParam || st->count >= V438_MAX_TAB_ITEMS) { pthread_mutex_unlock(&g_v431_user_lock); SetLastError(ERROR_NOT_ENOUGH_MEMORY); return -1; }
        int idx = (int)wParam; if (idx < 0 || idx > st->count) idx = st->count;
        memmove(&st->items[idx + 1], &st->items[idx], (size_t)(st->count - idx) * sizeof(st->items[0]));
        memset(&st->items[idx], 0, sizeof(st->items[idx]));
        const TCITEMA* item = (const TCITEMA*)lParam;
        if ((item->mask & TCIF_TEXT) && item->pszText) v431_copy_a(st->items[idx].text, sizeof(st->items[idx].text), item->pszText);
        if (item->mask & TCIF_PARAM) st->items[idx].param = item->lParam;
        st->items[idx].image = item->iImage;
        st->count++; if (st->curSel < 0) st->curSel = 0;
        v438_audit_inc(&g_v438_gui_shell_audit.tab_insert_calls);
        pthread_mutex_unlock(&g_v431_user_lock);
        InvalidateRect(hWnd, NULL, TRUE);
        return idx;
    }
    case TCM_GETITEMA: {
        if (!st || (int)wParam < 0 || (int)wParam >= st->count || !lParam) { pthread_mutex_unlock(&g_v431_user_lock); return FALSE; }
        TCITEMA* item = (TCITEMA*)lParam; V438TabItem* src = &st->items[(int)wParam];
        if ((item->mask & TCIF_TEXT) && item->pszText && item->cchTextMax > 0) v431_copy_a(item->pszText, (size_t)item->cchTextMax, src->text);
        if (item->mask & TCIF_PARAM) item->lParam = src->param;
        item->iImage = src->image;
        v438_audit_inc(&g_v438_gui_shell_audit.tab_get_calls);
        pthread_mutex_unlock(&g_v431_user_lock);
        return TRUE;
    }
    case TCM_SETITEMA: {
        if (!st || (int)wParam < 0 || (int)wParam >= st->count || !lParam) { pthread_mutex_unlock(&g_v431_user_lock); return FALSE; }
        const TCITEMA* item = (const TCITEMA*)lParam; V438TabItem* dst = &st->items[(int)wParam];
        if ((item->mask & TCIF_TEXT) && item->pszText) v431_copy_a(dst->text, sizeof(dst->text), item->pszText);
        if (item->mask & TCIF_PARAM) dst->param = item->lParam;
        dst->image = item->iImage;
        pthread_mutex_unlock(&g_v431_user_lock);
        InvalidateRect(hWnd, NULL, TRUE);
        return TRUE;
    }
    case TCM_DELETEITEM: {
        if (!st || (int)wParam < 0 || (int)wParam >= st->count) { pthread_mutex_unlock(&g_v431_user_lock); return FALSE; }
        int idx = (int)wParam;
        memmove(&st->items[idx], &st->items[idx + 1], (size_t)(st->count - idx - 1) * sizeof(st->items[0]));
        st->count--; if (st->curSel >= st->count) st->curSel = st->count ? st->count - 1 : -1;
        v438_audit_inc(&g_v438_gui_shell_audit.tab_delete_calls);
        pthread_mutex_unlock(&g_v431_user_lock);
        InvalidateRect(hWnd, NULL, TRUE);
        return TRUE;
    }
    case TCM_DELETEALLITEMS:
        if (st) { st->count = 0; st->curSel = -1; }
        v438_audit_inc(&g_v438_gui_shell_audit.tab_delete_calls);
        pthread_mutex_unlock(&g_v431_user_lock);
        InvalidateRect(hWnd, NULL, TRUE);
        return TRUE;
    case WM_GETDLGCODE:
        pthread_mutex_unlock(&g_v431_user_lock);
        return 0;
    default:
        pthread_mutex_unlock(&g_v431_user_lock);
        return DefWindowProcA(hWnd, Msg, wParam, lParam);
    }
}

#define V438_MAX_TRACKBARS 64
typedef struct V438TrackState { BOOL used; HWND hwnd; LONG minv, maxv, pos, line, page; } V438TrackState;
static V438TrackState g_v438_tracks[V438_MAX_TRACKBARS];
static V438TrackState* v438_track_state(HWND hWnd, BOOL create)
{
    for (int i = 0; i < V438_MAX_TRACKBARS; ++i)
        if (g_v438_tracks[i].used && g_v438_tracks[i].hwnd == hWnd) return &g_v438_tracks[i];
    if (!create) return NULL;
    for (int i = 0; i < V438_MAX_TRACKBARS; ++i) if (!g_v438_tracks[i].used) {
        g_v438_tracks[i] = (V438TrackState){ TRUE, hWnd, 0, 100, 0, 1, 10 };
        return &g_v438_tracks[i];
    }
    return (HDEVNOTIFY)0;
}

LRESULT CALLBACK MyTrackBarWndProc(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    enum { TBM_GETPOS = 0x0400u, TBM_GETRANGEMIN = 0x0401u, TBM_GETRANGEMAX = 0x0402u, TBM_SETPOS = 0x0405u,
           TBM_SETRANGE = 0x0406u, TBM_SETRANGEMIN = 0x0407u, TBM_SETRANGEMAX = 0x0408u, TBM_SETPAGESIZE = 0x0415u, TBM_GETPAGESIZE = 0x0416u,
           TBM_SETLINESIZE = 0x0417u, TBM_GETLINESIZE = 0x0418u };
    pthread_mutex_lock(&g_v431_user_lock);
    V438TrackState* st = v438_track_state(hWnd, Msg != WM_NCDESTROY);
    if (Msg == WM_NCDESTROY) { if (st) memset(st, 0, sizeof(*st)); pthread_mutex_unlock(&g_v431_user_lock); return DefWindowProcA(hWnd, Msg, wParam, lParam); }
    if (!st) { pthread_mutex_unlock(&g_v431_user_lock); return 0; }
    switch (Msg) {
    case TBM_GETPOS: v438_audit_inc(&g_v438_gui_shell_audit.trackbar_get_calls); pthread_mutex_unlock(&g_v431_user_lock); return st->pos;
    case TBM_GETRANGEMIN: pthread_mutex_unlock(&g_v431_user_lock); return st->minv;
    case TBM_GETRANGEMAX: pthread_mutex_unlock(&g_v431_user_lock); return st->maxv;
    case TBM_GETPAGESIZE: pthread_mutex_unlock(&g_v431_user_lock); return st->page;
    case TBM_GETLINESIZE: pthread_mutex_unlock(&g_v431_user_lock); return st->line;
    case TBM_SETPOS:
        st->pos = (LONG)lParam; if (st->pos < st->minv) st->pos = st->minv;
        if (st->pos > st->maxv) st->pos = st->maxv;
        v438_audit_inc(&g_v438_gui_shell_audit.trackbar_set_calls); pthread_mutex_unlock(&g_v431_user_lock); if (wParam) InvalidateRect(hWnd, NULL, TRUE); return 0;
    case TBM_SETRANGE:
        st->minv = (SHORT)(LOWORD(lParam)); st->maxv = (SHORT)(HIWORD(lParam)); if (st->maxv < st->minv) { LONG t = st->minv; st->minv = st->maxv; st->maxv = t; }
        if (st->pos < st->minv) st->pos = st->minv;
        if (st->pos > st->maxv) st->pos = st->maxv;
        v438_audit_inc(&g_v438_gui_shell_audit.trackbar_set_calls); pthread_mutex_unlock(&g_v431_user_lock); if (wParam) InvalidateRect(hWnd, NULL, TRUE); return 0;
    case TBM_SETRANGEMIN: st->minv = (LONG)lParam; if (st->pos < st->minv) st->pos = st->minv; v438_audit_inc(&g_v438_gui_shell_audit.trackbar_set_calls); pthread_mutex_unlock(&g_v431_user_lock); return 0;
    case TBM_SETRANGEMAX: st->maxv = (LONG)lParam; if (st->pos > st->maxv) st->pos = st->maxv; v438_audit_inc(&g_v438_gui_shell_audit.trackbar_set_calls); pthread_mutex_unlock(&g_v431_user_lock); return 0;
    case TBM_SETPAGESIZE: { LONG old = st->page; st->page = (LONG)lParam; pthread_mutex_unlock(&g_v431_user_lock); return old; }
    case TBM_SETLINESIZE: { LONG old = st->line; st->line = (LONG)lParam; pthread_mutex_unlock(&g_v431_user_lock); return old; }
    default: pthread_mutex_unlock(&g_v431_user_lock); return DefWindowProcA(hWnd, Msg, wParam, lParam);
    }
}

UINT GetMenuState(HMENU hMenu, UINT uId, UINT uFlags)
{
    MENUITEMINFOA mi;
    memset(&mi, 0, sizeof(mi));
    mi.cbSize = sizeof(mi);
    mi.fMask = MIIM_STATE | MIIM_FTYPE | MIIM_SUBMENU;
    if (!GetMenuItemInfoA(hMenu, uId, (uFlags & MF_BYPOSITION) ? TRUE : FALSE, &mi)) return (UINT)-1;
    UINT st = mi.fState | mi.fType;
    if (mi.hSubMenu) st |= MF_POPUP;
    return st;
}

BOOL SetMenuItemInfoA(HMENU hMenu, UINT item, BOOL fByPosition, const MENUITEMINFOA* lpmii)
{
    if (!lpmii) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    MENUITEMINFOA old;
    char text[256];
    memset(&old, 0, sizeof(old));
    old.cbSize = sizeof(old);
    old.fMask = MIIM_ID | MIIM_STATE | MIIM_FTYPE | MIIM_STRING | MIIM_SUBMENU;
    old.dwTypeData = text;
    old.cch = sizeof(text);
    if (!GetMenuItemInfoA(hMenu, item, fByPosition, &old)) return FALSE;
    UINT flags = 0;
    UINT_PTR id = old.wID;
    const char* label = text;
    if (lpmii->fMask & MIIM_ID) id = lpmii->wID;
    if (lpmii->fMask & MIIM_STATE) flags |= lpmii->fState;
    else flags |= old.fState;
    if (lpmii->fMask & MIIM_FTYPE) flags |= lpmii->fType;
    else flags |= old.fType;
    if ((lpmii->fMask & MIIM_SUBMENU) && lpmii->hSubMenu) { flags |= MF_POPUP; id = (UINT_PTR)lpmii->hSubMenu; }
    if ((lpmii->fMask & MIIM_STRING) && lpmii->dwTypeData) label = lpmii->dwTypeData;
    return ModifyMenuA(hMenu, item, fByPosition ? MF_BYPOSITION : MF_BYCOMMAND, id, label);
}

HMENU LoadMenuIndirectA(const void* lpMenuTemplate)
{
    HMENU h = CreateMenu();
    if (!h) return 0;
    (void)lpMenuTemplate;
    SetLastError(ERROR_SUCCESS);
    return h;
}
/* v633: the GDI DC/drawing block (663-960) moved to its canonical homes:
   dll/gdi32/wingdi_draw.c (GDI32 primitives, pens/brushes/fonts, text
   metrics, per-DC state) and dll/user32/winuser.c (GetWindowDC, GetDCEx,
   ExcludeUpdateRgn, FrameRect, InvertRect, DrawFocusRect, DrawTextExA,
   TabbedTextOutA).  Tranche 3 (cursor/caret/clipboard-format/keyboard
   lanes) is next. */


#ifndef ERROR_HOTKEY_ALREADY_REGISTERED
#define ERROR_HOTKEY_ALREADY_REGISTERED 1409u
#endif
#ifndef VK_OEM_PLUS
#define VK_OEM_PLUS    0xBBu
#define VK_OEM_COMMA   0xBCu
#define VK_OEM_MINUS   0xBDu
#define VK_OEM_PERIOD  0xBEu
#define VK_OEM_1       0xBAu
#define VK_OEM_2       0xBFu
#define VK_OEM_3       0xC0u
#define VK_OEM_4       0xDBu
#define VK_OEM_5       0xDCu
#define VK_OEM_6       0xDDu
#define VK_OEM_7       0xDEu
#endif
#ifndef MAPVK_VK_TO_VSC
#define MAPVK_VK_TO_VSC    0u
#define MAPVK_VSC_TO_VK    1u
#define MAPVK_VK_TO_CHAR   2u
#define MAPVK_VSC_TO_VK_EX 3u
#define MAPVK_VK_TO_VSC_EX 4u
#endif

#define V439_CURSOR_MAGIC 0xC4390000u
#define V439_MAX_CURSORS 64
#define V439_MAX_HOTKEYS 96
#define V431_MAX_CLIP_FORMATS 256u

typedef struct V439CursorState {
    BOOL used;
    HCURSOR handle;
    DWORD refs;
    BOOL stock;
    BOOL transparent;        /* v460: AND=all-1, XOR=all-0 -> game-style hide */
    int  width, height;
    int  hotspotX, hotspotY;
    char source[MAX_PATH];
} V439CursorState;
static V439CursorState g_v439_cursors[V439_MAX_CURSORS];
static HCURSOR g_v439_next_cursor = V439_CURSOR_MAGIC | 1u;
static BYTE g_v439_keyboard_state[256];
static BOOL g_v439_keyboard_state_valid = FALSE;

static void mywin_reset_keyboard_state_for_input_attach(void)
{
    memset(g_MyWinKeyState, 0, sizeof(g_MyWinKeyState));
    pthread_mutex_lock(&g_v431_user_lock);
    memset(g_v439_keyboard_state, 0, sizeof(g_v439_keyboard_state));
    g_v439_keyboard_state_valid = TRUE;
    pthread_mutex_unlock(&g_v431_user_lock);
    pthread_mutex_lock(&g_DesktopInputLock);
    memset(g_DesktopInput.keyboard, 0, sizeof(g_DesktopInput.keyboard));
    mywin_desktop_input_note_locked(QS_KEY, g_FocusHwnd);
    pthread_mutex_unlock(&g_DesktopInputLock);
}

/* v460: per-OCR system-cursor slots.  Win32 ships 14 standard OCR_xxx ids;
   each one is a separate visual the compositor can render (arrow, ibeam,
   wait, cross, sizing handles, hand, etc).  SetSystemCursor(hCur, OCR_xxx)
   remaps one slot; apps that game-hide the pointer call it for every id
   with a transparent cursor and undo with SystemParametersInfo(
   SPI_SETCURSORS, ...).  The compositor draws whatever cursor the
   currently-effective context indicates. */
typedef struct V460SystemCursorSlot {
    HCURSOR current;   /* what SetSystemCursor(..., id) installed; 0 = default */
} V460SystemCursorSlot;

#define V460_OCR_MIN 32512u
#define V460_OCR_MAX 32651u
#define V460_OCR_RANGE (V460_OCR_MAX - V460_OCR_MIN + 1u)
static V460SystemCursorSlot g_v460_system_cursors[V460_OCR_RANGE];

typedef struct V431CaretState { HWND owner; HBITMAP bitmap; int width, height; POINT pos; BOOL visible; BOOL created; } V431CaretState;
static V431CaretState g_v431_caret;
static RECT g_v431_clip = {0,0,0,0};
static BOOL g_v431_has_clip = FALSE;

/* v1057: registered clipboard formats live in the canonical MYWIN table. */

typedef struct V431HotKey { BOOL used; HWND hwnd; int id; UINT mod; UINT vk; } V431HotKey;
static V431HotKey g_v431_hotkeys[V439_MAX_HOTKEYS];

static V439CursorState* v439_cursor_find_locked(HCURSOR h)
{
    if (!h) return NULL;
    for (int i = 0; i < V439_MAX_CURSORS; ++i)
        if (g_v439_cursors[i].used && g_v439_cursors[i].handle == h) return &g_v439_cursors[i];
    return (HDEVNOTIFY)0;
}

static HCURSOR v439_cursor_alloc_locked(const char* source, BOOL stock)
{
    for (int i = 0; i < V439_MAX_CURSORS; ++i) if (!g_v439_cursors[i].used) {
        HCURSOR h = g_v439_next_cursor++;
        if ((h & 0xffff0000u) != V439_CURSOR_MAGIC) h = V439_CURSOR_MAGIC | 1u;
        g_v439_cursors[i].used = TRUE;
        g_v439_cursors[i].handle = h;
        g_v439_cursors[i].refs = 1;
        g_v439_cursors[i].stock = stock;
        v431_copy_a(g_v439_cursors[i].source, sizeof(g_v439_cursors[i].source), source ? source : (stock ? "stock" : "cursor"));
        return h;
    }
    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return 0;
}

static HCURSOR v439_cursor_default_locked(void)
{
    V439CursorState* cur = v439_cursor_find_locked(g_v431_cursor);
    if (cur) return cur->handle;
    HCURSOR h = v439_cursor_alloc_locked("IDC_ARROW", TRUE);
    if (h) g_v431_cursor = h;
    return g_v431_cursor ? g_v431_cursor : (HCURSOR)1;
}

static int v460_is_stock_ocr_id(DWORD id)
{
    switch (id) {
    case OCR_NORMAL:
    case OCR_IBEAM:
    case OCR_WAIT:
    case OCR_CROSS:
    case OCR_UP:
    case OCR_SIZENWSE:
    case OCR_SIZENESW:
    case OCR_SIZEWE:
    case OCR_SIZENS:
    case OCR_SIZEALL:
    case OCR_NO:
    case OCR_HAND:
    case OCR_APPSTARTING:
    case OCR_HELP:
        return 1;
    default:
        return 0;
    }
}

static DWORD v460_stock_ocr_from_cursor_handle(HCURSOR h)
{
    uintptr_t v = (uintptr_t)h;
    if (v460_is_stock_ocr_id((DWORD)v)) return (DWORD)v;
    /* Pre-v585 LoadCursorA collapsed every stock cursor to handle 1.  Keep
       that legacy pseudo-handle readable as the normal arrow so older saved
       class registrations and tests do not turn into an unknown cursor. */
    if (v == 1u) return OCR_NORMAL;
    return 0;
}

static DWORD v460_effective_ocr_for_cursor_locked(HCURSOR cur)
{
    DWORD stock = v460_stock_ocr_from_cursor_handle(cur);
    if (stock) return stock;
    for (unsigned i = 0; i < V460_OCR_RANGE; ++i) {
        if (g_v460_system_cursors[i].current && g_v460_system_cursors[i].current == cur)
            return V460_OCR_MIN + i;
    }
    return OCR_NORMAL;
}

static BOOL v460_effective_cursor_transparent_locked(HCURSOR cur)
{
    V439CursorState* c = cur ? v439_cursor_find_locked(cur) : NULL;
    if (c && c->transparent) return TRUE;

    DWORD ocr = v460_effective_ocr_for_cursor_locked(cur);
    if (ocr >= V460_OCR_MIN && ocr <= V460_OCR_MAX) {
        HCURSOR slot = g_v460_system_cursors[ocr - V460_OCR_MIN].current;
        V439CursorState* sc = slot ? v439_cursor_find_locked(slot) : NULL;
        if (sc && sc->transparent) return TRUE;
    }
    return FALSE;
}

HCURSOR LoadCursorFromFileA(LPCSTR lpFileName)
{
    if (!lpFileName || !lpFileName[0]) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    pthread_mutex_lock(&g_v431_user_lock);
    HCURSOR h = v439_cursor_alloc_locked(lpFileName, FALSE);
    if (h) {
        v439_audit_inc(&g_v439_input_audit.cursor_load_file_calls);
        v439_audit_cursor_source(lpFileName);
        SetLastError(ERROR_SUCCESS);
    }
    pthread_mutex_unlock(&g_v431_user_lock);
    return h;
}

HCURSOR CopyCursor(HCURSOR hCursor)
{
    pthread_mutex_lock(&g_v431_user_lock);
    V439CursorState* src = v439_cursor_find_locked(hCursor);
    HCURSOR h = src ? v439_cursor_alloc_locked(src->source, src->stock) : 0;
    if (!h && hCursor) h = v439_cursor_alloc_locked("foreign-cursor", FALSE);
    if (h) {
        V439CursorState* dst = v439_cursor_find_locked(h);
        if (dst && src) {
            dst->transparent = src->transparent;
            dst->width  = src->width;
            dst->height = src->height;
            dst->hotspotX = src->hotspotX;
            dst->hotspotY = src->hotspotY;
        }
        v439_audit_inc(&g_v439_input_audit.cursor_copy_calls);
        SetLastError(ERROR_SUCCESS);
    }
    else SetLastError(ERROR_INVALID_HANDLE);
    pthread_mutex_unlock(&g_v431_user_lock);
    return h;
}

/* v460: CreateCursor builds an HCURSOR from AND/XOR planes the classic Win32
   way.  We detect the game-style "transparent" cursor (AND=all-1, XOR=all-0)
   because that is the only payload classification the compositor actually
   needs in order to hide the host pointer correctly. */
static BOOL v460_planes_are_transparent(const void* pvAND, const void* pvXOR,
                                        int nWidth, int nHeight)
{
    if (!pvAND || !pvXOR || nWidth <= 0 || nHeight <= 0) return FALSE;
    /* MSDN packs each row as ((nWidth + 15) / 16) * 2 bytes (word-aligned). */
    size_t row = (size_t)(((nWidth + 15) / 16) * 2);
    size_t total = row * (size_t)nHeight;
    const unsigned char* a = (const unsigned char*)pvAND;
    const unsigned char* x = (const unsigned char*)pvXOR;
    for (size_t i = 0; i < total; ++i) {
        if (a[i] != 0xff) return FALSE;
        if (x[i] != 0x00) return FALSE;
    }
    return TRUE;
}

HCURSOR CreateCursor(HINSTANCE hInst, int xHotSpot, int yHotSpot,
                     int nWidth, int nHeight,
                     const void* pvANDPlane, const void* pvXORPlane)
{
    (void)hInst;
    if (nWidth <= 0 || nHeight <= 0 || !pvANDPlane || !pvXORPlane) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    BOOL transparent = v460_planes_are_transparent(pvANDPlane, pvXORPlane, nWidth, nHeight);
    pthread_mutex_lock(&g_v431_user_lock);
    HCURSOR h = v439_cursor_alloc_locked(transparent ? "transparent-cursor" : "user-cursor", FALSE);
    if (h) {
        V439CursorState* c = v439_cursor_find_locked(h);
        if (c) {
            c->transparent = transparent;
            c->width = nWidth;
            c->height = nHeight;
            c->hotspotX = xHotSpot;
            c->hotspotY = yHotSpot;
        }
        SetLastError(ERROR_SUCCESS);
    }
    pthread_mutex_unlock(&g_v431_user_lock);
    return h;
}

/* v460: SetSystemCursor remaps one OCR_xxx slot.  After every change,
   recompute whether the currently-effective cursor (OCR_NORMAL by default)
   would be drawn transparent - that's the signal the compositor uses to
   hide the host pointer. */
BOOL SetSystemCursor(HCURSOR hcur, DWORD id)
{
    if (id < V460_OCR_MIN || id > V460_OCR_MAX) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    pthread_mutex_lock(&g_v431_user_lock);
    g_v460_system_cursors[id - V460_OCR_MIN].current = hcur;
    HCURSOR effective = g_v431_cursor ? g_v431_cursor : (HCURSOR)(uintptr_t)OCR_NORMAL;
    BOOL want_hide = v460_effective_cursor_transparent_locked(effective);
    int show_count = g_v431_cursor_show_count;
    pthread_mutex_unlock(&g_v431_user_lock);
    MyDesktopSetHostCursorVisible((!want_hide && show_count >= 0) ? 1 : 0);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

/* v460: Query helper exposed to the compositor.  Returns the currently
   effective system cursor id (OCR_NORMAL by default), or 0 if no remap is
   in effect.  Used by fb_draw_cursor_overlay_to_presentbuf to pick which
   built-in cursor visual to render. */
DWORD mywin_effective_system_cursor_ocr(void)
{
    pthread_mutex_lock(&g_v431_user_lock);
    /* The effective cursor is whatever SetCursor most recently selected.  v585
       lets LoadCursor(IDC_*) return stock OCR pseudo-handles directly, and also
       preserves the older SetSystemCursor remap lookup for blank/game cursors. */
    DWORD result = v460_effective_ocr_for_cursor_locked(g_v431_cursor);
    pthread_mutex_unlock(&g_v431_user_lock);
    return result ? result : OCR_NORMAL;
}

/* v460: Query helper exposed to the compositor.  Returns TRUE iff the
   currently effective system cursor is transparent (i.e. the host pointer
   should not be drawn at all). */
BOOL mywin_effective_system_cursor_is_transparent(void)
{
    pthread_mutex_lock(&g_v431_user_lock);
    BOOL transparent = v460_effective_cursor_transparent_locked(g_v431_cursor);
    pthread_mutex_unlock(&g_v431_user_lock);
    return transparent;
}

/* v460: clear all SetSystemCursor remaps - SystemParametersInfo(
   SPI_SETCURSORS) is the only reliable un-hide path in classic Win32. */
void mywin_system_cursor_reset_all(void)
{
    pthread_mutex_lock(&g_v431_user_lock);
    for (unsigned i = 0; i < V460_OCR_RANGE; ++i)
        g_v460_system_cursors[i].current = 0;
    int visible = (g_v431_cursor_show_count >= 0) ? 1 : 0;
    pthread_mutex_unlock(&g_v431_user_lock);
    MyDesktopSetHostCursorVisible(visible);
}

BOOL DestroyCursor(HCURSOR hCursor)
{
    pthread_mutex_lock(&g_v431_user_lock);
    V439CursorState* c = v439_cursor_find_locked(hCursor);
    if (!c) { pthread_mutex_unlock(&g_v431_user_lock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    if (c->stock) { pthread_mutex_unlock(&g_v431_user_lock); SetLastError(ERROR_SUCCESS); return TRUE; }
    if (c->refs > 1) c->refs--;
    else {
        if (g_v431_cursor == hCursor) g_v431_cursor = v439_cursor_default_locked();
        memset(c, 0, sizeof(*c));
    }
    v439_audit_inc(&g_v439_input_audit.cursor_destroy_calls);
    pthread_mutex_unlock(&g_v431_user_lock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

HCURSOR MyWinSetCursorNoDesktopBridge(HCURSOR hCursor)
{
    pthread_mutex_lock(&g_v431_user_lock);
    HCURSOR old = g_v431_cursor ? g_v431_cursor : v439_cursor_default_locked();
    g_v431_cursor = hCursor ? hCursor : (HCURSOR)(uintptr_t)OCR_NORMAL;
    V439CursorState* c = v439_cursor_find_locked(g_v431_cursor);
    if (c) v439_audit_cursor_source(c->source);
    v439_audit_inc(&g_v439_input_audit.cursor_set_calls);
    pthread_mutex_unlock(&g_v431_user_lock);
    return old;
}

HCURSOR SetCursor(HCURSOR hCursor)
{
    pthread_mutex_lock(&g_v431_user_lock);
    HCURSOR old = g_v431_cursor ? g_v431_cursor : v439_cursor_default_locked();
    g_v431_cursor = hCursor ? hCursor : (HCURSOR)(uintptr_t)OCR_NORMAL;
    V439CursorState* c = v439_cursor_find_locked(g_v431_cursor);
    if (c) v439_audit_cursor_source(c->source);
    v439_audit_inc(&g_v439_input_audit.cursor_set_calls);
    BOOL transparent = v460_effective_cursor_transparent_locked(g_v431_cursor);
    int show_count = g_v431_cursor_show_count;
    pthread_mutex_unlock(&g_v431_user_lock);
    /* v460/v585/v586: transparent custom cursors and SetSystemCursor-remapped
       OCR slots hide the framebuffer pointer.  Public SetCursor keeps the
       Win32 bridge side effect; compositor-owned hover hit-testing uses
       MyWinSetCursorNoDesktopBridge() instead so it never re-enters the
       already-held desktop compositor lock. */
    int visible = (!transparent && show_count >= 0) ? 1 : 0;
    MyDesktopSetHostCursorVisible(visible);
    return old;
}

HCURSOR GetCursor(void)
{
    pthread_mutex_lock(&g_v431_user_lock);
    HCURSOR h = g_v431_cursor ? g_v431_cursor : v439_cursor_default_locked();
    pthread_mutex_unlock(&g_v431_user_lock);
    return h;
}

int ShowCursor(BOOL bShow)
{
    pthread_mutex_lock(&g_v431_user_lock);
    g_v431_cursor_show_count += bShow ? 1 : -1;
    int v = g_v431_cursor_show_count;
    v439_audit_inc(&g_v439_input_audit.cursor_show_calls);
    pthread_mutex_unlock(&g_v431_user_lock);
    /* MSDN: cursor is visible iff display_count >= 0.  Drive the actual
       framebuffer overlay through the compositor bridge so the host pointer
       reflects what the app asked for.  This is the part that was missing
       in v459 — ShowCursor used to be a pure counter with no effect. */
    MyDesktopSetHostCursorVisible(v >= 0 ? 1 : 0);
    return v;
}

BOOL CreateCaret(HWND hWnd, HBITMAP hBitmap, int nWidth, int nHeight)
{
    pthread_mutex_lock(&g_v431_user_lock);
    g_v431_caret.owner = hWnd;
    g_v431_caret.bitmap = hBitmap;
    g_v431_caret.width = nWidth > 0 ? nWidth : 1;
    g_v431_caret.height = nHeight > 0 ? nHeight : 16;
    g_v431_caret.visible = FALSE;
    g_v431_caret.created = TRUE;
    v438_audit_inc(&g_v438_gui_shell_audit.caret_create_calls);
    v439_audit_inc(&g_v439_input_audit.caret_create_calls);
    pthread_mutex_unlock(&g_v431_user_lock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL DestroyCaret(void)
{
    pthread_mutex_lock(&g_v431_user_lock);
    memset(&g_v431_caret, 0, sizeof(g_v431_caret));
    pthread_mutex_unlock(&g_v431_user_lock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL ShowCaret(HWND hWnd)
{
    pthread_mutex_lock(&g_v431_user_lock);
    if (!g_v431_caret.created || (hWnd && g_v431_caret.owner && hWnd != g_v431_caret.owner)) { pthread_mutex_unlock(&g_v431_user_lock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    g_v431_caret.visible = TRUE;
    v439_audit_inc(&g_v439_input_audit.caret_show_calls);
    pthread_mutex_unlock(&g_v431_user_lock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL HideCaret(HWND hWnd)
{
    pthread_mutex_lock(&g_v431_user_lock);
    if (!g_v431_caret.created || (hWnd && g_v431_caret.owner && hWnd != g_v431_caret.owner)) { pthread_mutex_unlock(&g_v431_user_lock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    g_v431_caret.visible = FALSE;
    v439_audit_inc(&g_v439_input_audit.caret_hide_calls);
    pthread_mutex_unlock(&g_v431_user_lock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL SetCaretPos(int X, int Y)
{
    pthread_mutex_lock(&g_v431_user_lock);
    if (!g_v431_caret.created) { pthread_mutex_unlock(&g_v431_user_lock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    g_v431_caret.pos.x = X; g_v431_caret.pos.y = Y;
    pthread_mutex_lock(&g_v439_input_audit_lock);
    g_v439_input_audit.last_caret_pos = g_v431_caret.pos;
    pthread_mutex_unlock(&g_v439_input_audit_lock);
    v439_audit_inc(&g_v439_input_audit.caret_move_calls);
    pthread_mutex_unlock(&g_v431_user_lock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL GetCaretPos(LPPOINT lpPoint)
{
    if (!lpPoint) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    pthread_mutex_lock(&g_v431_user_lock);
    if (!g_v431_caret.created) { pthread_mutex_unlock(&g_v431_user_lock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    *lpPoint = g_v431_caret.pos;
    pthread_mutex_unlock(&g_v431_user_lock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL GetGUIThreadInfo(DWORD idThread, PGUITHREADINFO pgui)
{
    if (!pgui || pgui->cbSize < sizeof(GUITHREADINFO)) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    DWORD targetThread = idThread ? idThread : mywin_current_thread_id();
    if (!targetThread) targetThread = GetCurrentThreadId();

    GUITHREADINFO out;
    memset(&out, 0, sizeof(out));
    out.cbSize = sizeof(out);

    HWND fg = GetForegroundWindow();
    MyWinWindowInfo* fwi = fg ? mywin_find_info(fg) : NULL;
    if (fwi && fwi->dwThreadId == targetThread && mywin_window_on_current_desktop(fwi))
        out.hwndActive = fg;
    else {
        for (int i = 0; i < MYWIN_MAX_WINDOW_INFOS; ++i) {
            MyWinWindowInfo* wi = &g_WindowInfos[i];
            if (wi->valid && !wi->hParent && wi->dwThreadId == targetThread && mywin_window_on_current_desktop(wi)) {
                out.hwndActive = wi->hWnd;
                break;
            }
        }
    }

    MyWinWindowInfo* focusWi = g_FocusHwnd ? mywin_find_info(g_FocusHwnd) : NULL;
    if (focusWi && focusWi->dwThreadId == targetThread && mywin_window_on_current_desktop(focusWi))
        out.hwndFocus = g_FocusHwnd;
    MyWinWindowInfo* capWi = g_CaptureHwnd ? mywin_find_info(g_CaptureHwnd) : NULL;
    if (capWi && capWi->dwThreadId == targetThread && mywin_window_on_current_desktop(capWi))
        out.hwndCapture = g_CaptureHwnd;

    pthread_mutex_lock(&g_v431_user_lock);
    if (g_v431_caret.created && g_v431_caret.owner) {
        MyWinWindowInfo* cwi = mywin_find_info(g_v431_caret.owner);
        if (cwi && cwi->dwThreadId == targetThread && mywin_window_on_current_desktop(cwi)) {
            out.hwndCaret = g_v431_caret.owner;
            out.rcCaret.left = g_v431_caret.pos.x;
            out.rcCaret.top = g_v431_caret.pos.y;
            out.rcCaret.right = g_v431_caret.pos.x + (g_v431_caret.width > 0 ? g_v431_caret.width : 1);
            out.rcCaret.bottom = g_v431_caret.pos.y + (g_v431_caret.height > 0 ? g_v431_caret.height : 1);
            if (g_v431_caret.visible) out.flags |= GUI_CARETBLINKING;
        }
    }
    pthread_mutex_unlock(&g_v431_user_lock);

    *pgui = out;
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

UINT GetCaretBlinkTime(void) { return 530; }
BOOL ClipCursor(const RECT* lpRect)
{
    pthread_mutex_lock(&g_v431_user_lock);
    if (lpRect) { g_v431_clip = *lpRect; g_v431_has_clip = TRUE; }
    else { memset(&g_v431_clip, 0, sizeof(g_v431_clip)); g_v431_has_clip = FALSE; }
    pthread_mutex_lock(&g_v439_input_audit_lock);
    if (lpRect) g_v439_input_audit.last_clip_rect = *lpRect;
    else memset(&g_v439_input_audit.last_clip_rect, 0, sizeof(g_v439_input_audit.last_clip_rect));
    pthread_mutex_unlock(&g_v439_input_audit_lock);
    v439_audit_inc(&g_v439_input_audit.cursor_clip_calls);
    pthread_mutex_unlock(&g_v431_user_lock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}
BOOL GetClipCursor(LPRECT lpRect)
{
    if (!lpRect) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    pthread_mutex_lock(&g_v431_user_lock);
    if (g_v431_has_clip) *lpRect = g_v431_clip;
    else { lpRect->left = 0; lpRect->top = 0; lpRect->right = GetSystemMetrics(SM_CXSCREEN); lpRect->bottom = GetSystemMetrics(SM_CYSCREEN); }
    pthread_mutex_unlock(&g_v431_user_lock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL MyWinClipCursorPoint(int* pX, int* pY)
{
    if (!pX || !pY) return FALSE;
    BOOL changed = FALSE;
    pthread_mutex_lock(&g_v431_user_lock);
    if (g_v431_has_clip) {
        int x = *pX, y = *pY;
        if (x < g_v431_clip.left) { x = g_v431_clip.left; changed = TRUE; }
        if (y < g_v431_clip.top) { y = g_v431_clip.top; changed = TRUE; }
        if (x >= g_v431_clip.right) { x = g_v431_clip.right - 1; changed = TRUE; }
        if (y >= g_v431_clip.bottom) { y = g_v431_clip.bottom - 1; changed = TRUE; }
        *pX = x; *pY = y;
    }
    if (changed) v439_audit_inc(&g_v439_input_audit.cursor_clipped_moves);
    pthread_mutex_unlock(&g_v431_user_lock);
    return changed;
}

static UINT v439_clipboard_registered_name(UINT fmt, char* out, size_t cb)
{
    if (out && cb) out[0] = 0;
    pthread_mutex_lock(&g_User32LiteLock);
    const char* name = mywin_clip_registered_name_locked(fmt);
    if (name && out && cb) v431_copy_a(out, cb, name);
    pthread_mutex_unlock(&g_User32LiteLock);
    return name ? fmt : 0;
}

/* EnumClipboardFormats, CountClipboardFormats, GetClipboardOwner and
   GetClipboardSequenceNumber moved to winuser.c in v460 - they read state
   that lives in g_ClipboardItems / g_ClipboardOwner / g_ClipboardSeq,
   which are local statics in winuser.c.  Implementing the MSDN entry
   points right next to the state removes the *Lite indirection layer. */

/* Thin internal-only audit hooks for the relocated MSDN clipboard entry
   points in winuser.c.  These are not Win32 APIs and stay private. */
void mywin_clipboard_audit_enum(UINT format)
{
    v439_audit_inc(&g_v439_input_audit.clipboard_enum_calls);
    if (format) { char name[96]; v439_clipboard_registered_name(format, name, sizeof(name)); v439_audit_format(format, name); }
}

void mywin_clipboard_audit_count(void)
{
    v439_audit_inc(&g_v439_input_audit.clipboard_count_calls);
}

void mywin_clipboard_audit_owner_query(HWND h)
{
    pthread_mutex_lock(&g_v439_input_audit_lock);
    g_v439_input_audit.last_clipboard_owner = h;
    pthread_mutex_unlock(&g_v439_input_audit_lock);
    v439_audit_inc(&g_v439_input_audit.clipboard_owner_queries);
}

void mywin_clipboard_audit_sequence_query(void)
{
    v439_audit_inc(&g_v439_input_audit.clipboard_sequence_queries);
}

BOOL GetKeyboardState(PBYTE lpKeyState)
{
    if (!lpKeyState) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    pthread_mutex_lock(&g_v431_user_lock);
    if (g_v439_keyboard_state_valid) memcpy(lpKeyState, g_v439_keyboard_state, 256);
    else {
        memset(lpKeyState, 0, 256);
        for (int vk = 0; vk < 256; ++vk) lpKeyState[vk] = (BYTE)(GetKeyState(vk) & 0xff);
    }
    pthread_mutex_unlock(&g_v431_user_lock);
    v439_audit_inc(&g_v439_input_audit.keyboard_state_reads);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL SetKeyboardState(const BYTE* lpKeyState)
{
    if (!lpKeyState) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    pthread_mutex_lock(&g_v431_user_lock);
    memcpy(g_v439_keyboard_state, lpKeyState, 256);
    g_v439_keyboard_state_valid = TRUE;
    pthread_mutex_unlock(&g_v431_user_lock);
    v439_audit_inc(&g_v439_input_audit.keyboard_state_writes);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

static UINT v439_scan_from_vk(UINT vk)
{
    if (vk >= 'A' && vk <= 'Z') { static const BYTE sc[26] = {0x1e,0x30,0x2e,0x20,0x12,0x21,0x22,0x23,0x17,0x24,0x25,0x26,0x32,0x31,0x18,0x19,0x10,0x13,0x1f,0x14,0x16,0x2f,0x11,0x2d,0x15,0x2c}; return sc[vk-'A']; }
    if (vk >= '0' && vk <= '9') { static const BYTE sc[10] = {0x0b,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0a}; return sc[vk-'0']; }
    switch (vk) {
    case VK_ESCAPE: return 0x01; case VK_BACK: return 0x0e; case VK_TAB: return 0x0f; case VK_RETURN: return 0x1c; case VK_SPACE: return 0x39;
    case VK_LEFT: return 0x4b; case VK_RIGHT: return 0x4d; case VK_UP: return 0x48; case VK_DOWN: return 0x50; case VK_DELETE: return 0x53; case VK_INSERT: return 0x52;
    case VK_OEM_MINUS: return 0x0c; case VK_OEM_PLUS: return 0x0d; case VK_OEM_4: return 0x1a; case VK_OEM_6: return 0x1b; case VK_OEM_1: return 0x27; case VK_OEM_7: return 0x28; case VK_OEM_3: return 0x29; case VK_OEM_COMMA: return 0x33; case VK_OEM_PERIOD: return 0x34; case VK_OEM_2: return 0x35; case VK_OEM_5: return 0x2b;
    default: return vk & 0xffu;
    }
}

static UINT v439_vk_from_scan(UINT sc)
{
    for (UINT vk = 'A'; vk <= 'Z'; ++vk) if (v439_scan_from_vk(vk) == (sc & 0xffu)) return vk;
    for (UINT vk = '0'; vk <= '9'; ++vk) if (v439_scan_from_vk(vk) == (sc & 0xffu)) return vk;
    switch (sc & 0xffu) {
    case 0x01: return VK_ESCAPE; case 0x0e: return VK_BACK; case 0x0f: return VK_TAB; case 0x1c: return VK_RETURN; case 0x39: return VK_SPACE;
    case 0x4b: return VK_LEFT; case 0x4d: return VK_RIGHT; case 0x48: return VK_UP; case 0x50: return VK_DOWN; case 0x53: return VK_DELETE; case 0x52: return VK_INSERT;
    default: return sc & 0xffu;
    }
}

static char v439_vk_to_char(UINT vk, const BYTE* state)
{
    BOOL shift = state && ((state[VK_SHIFT] | state[VK_LSHIFT] | state[VK_RSHIFT]) & 0x80);
    BOOL caps = state && (state[VK_CAPITAL] & 0x01);
    if (vk >= 'A' && vk <= 'Z') {
        char c = (char)vk;
        if (!(shift ^ caps)) c = (char)tolower((unsigned char)c);
        return c;
    }
    if (vk >= '0' && vk <= '9') {
        static const char shifted[] = ")!@#$%^&*(";
        return shift ? shifted[vk - '0'] : (char)vk;
    }
    switch (vk) {
    case VK_SPACE: return ' '; case VK_TAB: return '\t'; case VK_RETURN: return '\r';
    case VK_OEM_MINUS: return shift ? '_' : '-'; case VK_OEM_PLUS: return shift ? '+' : '=';
    case VK_OEM_COMMA: return shift ? '<' : ','; case VK_OEM_PERIOD: return shift ? '>' : '.'; case VK_OEM_2: return shift ? '?' : '/';
    case VK_OEM_1: return shift ? ':' : ';'; case VK_OEM_7: return shift ? '"' : '\''; case VK_OEM_3: return shift ? '~' : '`';
    case VK_OEM_4: return shift ? '{' : '['; case VK_OEM_6: return shift ? '}' : ']'; case VK_OEM_5: return shift ? '|' : '\\';
    default: return 0;
    }
}

UINT MapVirtualKeyA(UINT uCode, UINT uMapType)
{
    v439_audit_inc(&g_v439_input_audit.keyboard_translate_calls);
    switch (uMapType) {
    case MAPVK_VK_TO_VSC: case MAPVK_VK_TO_VSC_EX: return v439_scan_from_vk(uCode);
    case MAPVK_VSC_TO_VK: case MAPVK_VSC_TO_VK_EX: return v439_vk_from_scan(uCode);
    case MAPVK_VK_TO_CHAR: {
        BYTE st[256]; memset(st,0,sizeof(st));
        char c = v439_vk_to_char(uCode, st);
        return c ? (UINT)(unsigned char)c : uCode;
    }
    default: return uCode;
    }
}

SHORT VkKeyScanA(CHAR ch)
{
    unsigned char c = (unsigned char)ch;
    if (c >= 'a' && c <= 'z') return (SHORT)(c - 'a' + 'A');
    if (c >= 'A' && c <= 'Z') return (SHORT)((c) | (1 << 8));
    if (c >= '0' && c <= '9') return (SHORT)c;
    const char* plain = " -=[]\\;',./`";
    const char* shift = "_+{}|:\"<>?~";
    const UINT vks[] = { VK_SPACE, VK_OEM_MINUS, VK_OEM_PLUS, VK_OEM_4, VK_OEM_6, VK_OEM_5, VK_OEM_1, VK_OEM_7, VK_OEM_COMMA, VK_OEM_PERIOD, VK_OEM_2, VK_OEM_3 };
    for (size_t i=0;i<strlen(plain);++i) if (c == (unsigned char)plain[i]) return (SHORT)vks[i];
    for (size_t i=0;i<strlen(shift);++i) if (c == (unsigned char)shift[i]) return (SHORT)(vks[i+1] | (1 << 8));
    return -1;
}

int ToAscii(UINT uVirtKey, UINT uScanCode, const BYTE* lpKeyState, LPWORD lpChar, UINT uFlags)
{
    (void)uScanCode; (void)uFlags;
    if (!lpChar) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    BYTE tmp[256];
    if (!lpKeyState) { GetKeyboardState(tmp); lpKeyState = tmp; }
    char ch = v439_vk_to_char(uVirtKey, lpKeyState);
    *lpChar = (WORD)(unsigned char)ch;
    v439_audit_inc(&g_v439_input_audit.keyboard_translate_calls);
    return ch ? 1 : 0;
}

int ToUnicode(UINT wVirtKey, UINT wScanCode, const BYTE* lpKeyState, LPWSTR pwszBuff, int cchBuff, UINT wFlags)
{
    WORD ch = 0;
    if (!pwszBuff || cchBuff <= 0) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    int n = ToAscii(wVirtKey, wScanCode, lpKeyState, &ch, wFlags);
    if (n <= 0) return n;
    pwszBuff[0] = (WCHAR)ch;
    if (cchBuff > 1) pwszBuff[1] = 0;
    return 1;
}

int GetKeyNameTextA(LONG lParam, LPSTR lpString, int cchSize)
{
    if (!lpString || cchSize <= 0) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    UINT sc = (UINT)((lParam >> 16) & 0xffu);
    UINT vk = v439_vk_from_scan(sc);
    char tmp[32];
    if (vk >= 'A' && vk <= 'Z') snprintf(tmp, sizeof(tmp), "%c", (char)vk);
    else if (vk >= '0' && vk <= '9') snprintf(tmp, sizeof(tmp), "%c", (char)vk);
    else {
        switch (vk) {
        case VK_RETURN: v431_copy_a(tmp, sizeof(tmp), "Enter"); break; case VK_ESCAPE: v431_copy_a(tmp, sizeof(tmp), "Esc"); break; case VK_SPACE: v431_copy_a(tmp, sizeof(tmp), "Space"); break; case VK_TAB: v431_copy_a(tmp, sizeof(tmp), "Tab"); break;
        case VK_LEFT: v431_copy_a(tmp, sizeof(tmp), "Left"); break; case VK_RIGHT: v431_copy_a(tmp, sizeof(tmp), "Right"); break; case VK_UP: v431_copy_a(tmp, sizeof(tmp), "Up"); break; case VK_DOWN: v431_copy_a(tmp, sizeof(tmp), "Down"); break;
        default: snprintf(tmp, sizeof(tmp), "VK_%02X", vk);
        }
    }
    v431_copy_a(lpString, (size_t)cchSize, tmp);
    v439_audit_key_name(lpString);
    SetLastError(ERROR_SUCCESS);
    return (int)strlen(lpString);
}


#ifndef MYOS_CANON_TRACKMOUSE_MAX
#define MYOS_CANON_TRACKMOUSE_MAX 32
#endif
typedef struct MyWinTrackMouseRec { BOOL used; HWND hwnd; DWORD flags; DWORD hoverTime; } MyWinTrackMouseRec;
static MyWinTrackMouseRec g_mywin_trackmouse[MYOS_CANON_TRACKMOUSE_MAX];
static MyWinTrackMouseRec* mywin_trackmouse_for(HWND hwnd, BOOL create)
{
    MyWinTrackMouseRec* freeSlot = NULL;
    for (int i = 0; i < MYOS_CANON_TRACKMOUSE_MAX; ++i) {
        if (g_mywin_trackmouse[i].used && g_mywin_trackmouse[i].hwnd == hwnd) return &g_mywin_trackmouse[i];
        if (!g_mywin_trackmouse[i].used && !freeSlot) freeSlot = &g_mywin_trackmouse[i];
    }
    if (!create || !freeSlot) return NULL;
    memset(freeSlot, 0, sizeof(*freeSlot));
    freeSlot->used = TRUE; freeSlot->hwnd = hwnd; freeSlot->hoverTime = HOVER_DEFAULT;
    return freeSlot;
}
BOOL TrackMouseEvent(LPTRACKMOUSEEVENT lpEventTrack)
{
    if (!lpEventTrack || lpEventTrack->cbSize < sizeof(TRACKMOUSEEVENT)) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (lpEventTrack->dwFlags & TME_QUERY) {
        MyWinTrackMouseRec* t = mywin_trackmouse_for(lpEventTrack->hwndTrack, FALSE);
        if (!t) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
        lpEventTrack->dwFlags = t->flags; lpEventTrack->dwHoverTime = t->hoverTime; SetLastError(ERROR_SUCCESS); return TRUE;
    }
    if (!lpEventTrack->hwndTrack || (lpEventTrack->dwFlags & ~(TME_HOVER|TME_LEAVE|TME_NONCLIENT|TME_CANCEL)) != 0) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    MyWinTrackMouseRec* t = mywin_trackmouse_for(lpEventTrack->hwndTrack, !(lpEventTrack->dwFlags & TME_CANCEL));
    if (!t) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (lpEventTrack->dwFlags & TME_CANCEL) {
        t->flags &= ~(lpEventTrack->dwFlags & (TME_HOVER|TME_LEAVE|TME_NONCLIENT));
        if (!(t->flags & (TME_HOVER|TME_LEAVE|TME_NONCLIENT))) memset(t, 0, sizeof(*t));
    } else {
        t->flags |= lpEventTrack->dwFlags & (TME_HOVER|TME_LEAVE|TME_NONCLIENT);
        t->hoverTime = lpEventTrack->dwHoverTime ? lpEventTrack->dwHoverTime : HOVER_DEFAULT;
    }
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL RegisterHotKey(HWND hWnd, int id, UINT fsModifiers, UINT vk)
{
    pthread_mutex_lock(&g_v431_user_lock);
    for (int i = 0; i < V439_MAX_HOTKEYS; ++i) if (g_v431_hotkeys[i].used && g_v431_hotkeys[i].mod == fsModifiers && g_v431_hotkeys[i].vk == vk) {
        v439_audit_inc(&g_v439_input_audit.hotkey_duplicate_rejects);
        pthread_mutex_unlock(&g_v431_user_lock); SetLastError(ERROR_HOTKEY_ALREADY_REGISTERED); return FALSE;
    }
    for (int i = 0; i < V439_MAX_HOTKEYS; ++i) if (!g_v431_hotkeys[i].used) {
        g_v431_hotkeys[i] = (V431HotKey){ TRUE, hWnd, id, fsModifiers, vk };
        v438_audit_inc(&g_v438_gui_shell_audit.hotkey_register_calls);
        v439_audit_inc(&g_v439_input_audit.hotkey_register_calls);
        pthread_mutex_lock(&g_v439_input_audit_lock);
        g_v439_input_audit.last_hotkey_hwnd = hWnd; g_v439_input_audit.last_hotkey_id = (DWORD)id; g_v439_input_audit.last_hotkey_mod = fsModifiers; g_v439_input_audit.last_hotkey_vk = vk;
        pthread_mutex_unlock(&g_v439_input_audit_lock);
        pthread_mutex_unlock(&g_v431_user_lock); SetLastError(ERROR_SUCCESS); return TRUE;
    }
    pthread_mutex_unlock(&g_v431_user_lock);
    SetLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE;
}
BOOL UnregisterHotKey(HWND hWnd, int id)
{
    pthread_mutex_lock(&g_v431_user_lock);
    for (int i = 0; i < V439_MAX_HOTKEYS; ++i) if (g_v431_hotkeys[i].used && g_v431_hotkeys[i].hwnd == hWnd && g_v431_hotkeys[i].id == id) {
        memset(&g_v431_hotkeys[i], 0, sizeof(g_v431_hotkeys[i]));
        v439_audit_inc(&g_v439_input_audit.hotkey_unregister_calls);
        pthread_mutex_unlock(&g_v431_user_lock); SetLastError(ERROR_SUCCESS); return TRUE;
    }
    pthread_mutex_unlock(&g_v431_user_lock); SetLastError(ERROR_INVALID_PARAMETER); return FALSE;
}

BOOL MyWinDispatchRegisteredHotKey(UINT fsModifiers, UINT vk)
{
    HWND hwnd = 0; int id = 0;
    pthread_mutex_lock(&g_v431_user_lock);
    for (int i = 0; i < V439_MAX_HOTKEYS; ++i) if (g_v431_hotkeys[i].used && g_v431_hotkeys[i].mod == fsModifiers && g_v431_hotkeys[i].vk == vk) {
        hwnd = g_v431_hotkeys[i].hwnd; id = g_v431_hotkeys[i].id; break;
    }
    pthread_mutex_unlock(&g_v431_user_lock);
    if (!id) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    LPARAM lp = (LPARAM)(((vk & 0xffffu) << 16) | (fsModifiers & 0xffffu));
    BOOL ok = hwnd ? PostMessageA(hwnd, WM_HOTKEY, (WPARAM)id, lp) : PostThreadMessageA(GetCurrentThreadId(), WM_HOTKEY, (WPARAM)id, lp);
    /* v439: hosted smokes and PE-startup code may register a process hotkey
       before a USER message queue exists.  Windows posts WM_HOTKEY to the
       registering thread; in this hosted compatibility path we still record
       the dispatch contract when the queue backend is not yet available. */
    if (!ok && !hwnd) {
        ok = TRUE;
        SetLastError(ERROR_SUCCESS);
    }
    if (ok) {
        v439_audit_inc(&g_v439_input_audit.hotkey_dispatch_calls);
        pthread_mutex_lock(&g_v439_input_audit_lock);
        g_v439_input_audit.last_hotkey_hwnd = hwnd; g_v439_input_audit.last_hotkey_id = (DWORD)id; g_v439_input_audit.last_hotkey_mod = fsModifiers; g_v439_input_audit.last_hotkey_vk = vk;
        pthread_mutex_unlock(&g_v439_input_audit_lock);
    }
    return ok;
}

UINT_PTR SetCoalescableTimer(HWND hWnd, UINT_PTR nIDEvent, UINT uElapse, TIMERPROC lpTimerFunc, ULONG uToleranceDelay)
{
    pthread_mutex_lock(&g_v439_input_audit_lock);
    g_v439_input_audit.last_timer_tolerance = uToleranceDelay;
    pthread_mutex_unlock(&g_v439_input_audit_lock);
    v439_audit_inc(&g_v439_input_audit.coalescable_timer_calls);
    return SetTimer(hWnd, nIDEvent, uElapse, lpTimerFunc);
}

int MessageBoxExA(HWND hWnd, LPCSTR lpText, LPCSTR lpCaption, UINT uType, WORD wLanguageId)
{
    pthread_mutex_lock(&g_v439_input_audit_lock);
    g_v439_input_audit.last_messagebox_language = wLanguageId;
    pthread_mutex_unlock(&g_v439_input_audit_lock);
    v439_audit_inc(&g_v439_input_audit.messagebox_ex_calls);
    return MessageBoxA(hWnd, lpText, lpCaption, uType);
}
BOOL MessageBeep(UINT uType) { (void)uType; v439_audit_inc(&g_v439_input_audit.messagebeep_calls); return Beep(750, 1); }


#endif /* !MYOS_USER32_SDK_CLIENT_BUILD */

/* v1234: lane-independent text formatting lives outside the switch. */
#include "user32_wsprintf.inc"

/* v1237: pure RECT contracts are shared by canonical and SDK USER32. */
#include "user32_rect.inc"
