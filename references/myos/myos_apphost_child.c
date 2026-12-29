#include "process_ipc.h"
#include "myos_bounded_format.h"
#include "myos_apphost_fileapi_runtime.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stddef.h>
#include <pthread.h>
#include <unistd.h>
#include <poll.h>
#include <stdlib.h>
#include <time.h>
#include <sched.h>
#include <stdint.h>
#include <sys/socket.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <sys/select.h>
#include <errno.h>
#include <linux/input-event-codes.h>
#include <signal.h>
#include <dlfcn.h>

/* AUDIT(v119-oop): Childhost is the out-of-process app compatibility canary.
   It currently duplicates a small WinAPI runtime locally and bridges HWND/
   message/GDI/menu calls over IPC. It will intentionally change when the child
   side starts consuming the same public SDK headers/import table as normal apps.
   Breakage here usually means parent-child ABI drift, not normal USER32 failure. */


#define WM_CREATE 0x0001u
#define WM_DESTROY 0x0002u
#define WM_MOVE 0x0003u
#define WM_PAINT 0x000Fu
#define WM_CLOSE 0x0010u
#define WM_SETTEXT 0x000Cu
#define WM_GETTEXT 0x000Du
#define WM_GETTEXTLENGTH 0x000Eu
#define WM_DROPFILES 0x0233u
#define WM_COPYDATA  0x004Au
#define WM_NOTIFY    0x004Eu
#define LVM_FIRST 0x1000u
#define LVM_GETITEMA (LVM_FIRST + 5u)
#define LVM_GETITEMW (LVM_FIRST + 75u)
#define LVM_SETITEMA (LVM_FIRST + 6u)
#define LVM_SETITEMW (LVM_FIRST + 76u)
#define LVM_INSERTITEMA (LVM_FIRST + 7u)
#define LVM_INSERTITEMW (LVM_FIRST + 77u)
#define LVM_SETITEMTEXTA (LVM_FIRST + 46u)
#define LVM_SETITEMTEXTW (LVM_FIRST + 116u)
#define LVM_GETITEMTEXTA (LVM_FIRST + 45u)
#define LVM_GETITEMTEXTW (LVM_FIRST + 115u)
#define LVIF_TEXT 0x0001u
#define LVIF_PARAM 0x0004u
#define LVN_FIRST ((uint32_t)-100)
#define LVN_ITEMACTIVATE (LVN_FIRST-14u)
#define LVN_GETDISPINFOA (LVN_FIRST-50u)
#define LVN_GETDISPINFOW (LVN_FIRST-77u)
#define TCM_FIRST 0x1300u
#define TCM_GETITEMA (TCM_FIRST + 5u)
#define TCM_GETITEMW (TCM_FIRST + 60u)
#define TCM_SETITEMA (TCM_FIRST + 6u)
#define TCM_SETITEMW (TCM_FIRST + 61u)
#define TCM_INSERTITEMA (TCM_FIRST + 7u)
#define TCM_INSERTITEMW (TCM_FIRST + 62u)
#define TCIF_TEXT 0x0001u
#define TCIF_PARAM 0x0008u
#define HDM_FIRST 0x1200u
#define HDM_GETITEMA (HDM_FIRST + 3u)
#define HDM_GETITEMW (HDM_FIRST + 11u)
#define HDM_SETITEMA (HDM_FIRST + 4u)
#define HDM_SETITEMW (HDM_FIRST + 12u)
#define HDM_INSERTITEMA (HDM_FIRST + 1u)
#define HDM_INSERTITEMW (HDM_FIRST + 10u)
#define HDI_TEXT 0x0002u
#define HDI_LPARAM 0x0008u

#define NM_CUSTOMDRAW ((uint32_t)-12)
#define CDDS_PREPAINT 0x00000001u
#define CDDS_ITEMPREPAINT 0x00010001u
#define CDRF_DODEFAULT 0x00000000u
#define CDRF_NOTIFYITEMDRAW 0x00000020u
#define TVIF_TEXT 0x0001u
#define TVIF_PARAM 0x0004u
#define TVN_FIRST ((uint32_t)-400)
#define TVN_SELCHANGINGA (TVN_FIRST-1u)
#define TVN_SELCHANGEDA (TVN_FIRST-2u)
#define TVN_GETDISPINFOA (TVN_FIRST-3u)
#define TVN_ITEMEXPANDINGA (TVN_FIRST-5u)
#define TVN_SELCHANGINGW (TVN_FIRST-50u)
#define TVN_SELCHANGEDW (TVN_FIRST-51u)
#define TVN_GETDISPINFOW (TVN_FIRST-52u)
#define TVN_ITEMEXPANDINGW (TVN_FIRST-54u)
#define TCN_FIRST ((uint32_t)-550)
#define TCN_SELCHANGE (TCN_FIRST-1u)
#define TCN_SELCHANGING (TCN_FIRST-2u)
#define HDN_FIRST ((uint32_t)-300)
#define HDN_ITEMCHANGINGA (HDN_FIRST-0u)
#define HDN_ITEMCHANGEDA (HDN_FIRST-1u)
#define HDN_ITEMCLICKA (HDN_FIRST-2u)
#define HDN_ITEMCHANGINGW (HDN_FIRST-20u)
#define HDN_ITEMCHANGEDW (HDN_FIRST-21u)
#define HDN_ITEMCLICKW (HDN_FIRST-22u)
#define SB_SETTEXTA (WM_USER + 1u)
#define SB_GETTEXTA (WM_USER + 2u)
#define SB_GETTEXTLENGTHA (WM_USER + 3u)
#define SB_SETTEXTW (WM_USER + 11u)
#define SB_GETTEXTLENGTHW (WM_USER + 12u)
#define SB_GETTEXTW (WM_USER + 13u)
#define WM_SIZE 0x0005u
#define WM_GETMINMAXINFO 0x0024u
#define WM_WINDOWPOSCHANGING 0x0046u
#define WM_WINDOWPOSCHANGED 0x0047u
#define WM_KEYDOWN 0x0100u
#define WM_KEYUP 0x0101u
#define WM_CHAR 0x0102u
#define WM_SYSKEYDOWN 0x0104u
#define WM_SYSKEYUP 0x0105u
#define WM_SYSCHAR 0x0106u
#ifndef VK_BACK
#define VK_BACK 0x08u
#endif
#ifndef VK_TAB
#define VK_TAB 0x09u
#endif
#ifndef VK_RETURN
#define VK_RETURN 0x0Du
#endif
#ifndef VK_ESCAPE
#define VK_ESCAPE 0x1Bu
#endif
#ifndef VK_SPACE
#define VK_SPACE 0x20u
#endif
#ifndef VK_PRIOR
#define VK_PRIOR 0x21u
#endif
#ifndef VK_NEXT
#define VK_NEXT 0x22u
#endif
#ifndef VK_END
#define VK_END 0x23u
#endif
#ifndef VK_HOME
#define VK_HOME 0x24u
#endif
#ifndef VK_LEFT
#define VK_LEFT 0x25u
#endif
#ifndef VK_UP
#define VK_UP 0x26u
#endif
#ifndef VK_RIGHT
#define VK_RIGHT 0x27u
#endif
#ifndef VK_DOWN
#define VK_DOWN 0x28u
#endif
#ifndef VK_INSERT
#define VK_INSERT 0x2Du
#endif
#ifndef VK_DELETE
#define VK_DELETE 0x2Eu
#endif
#define WM_COMMAND 0x0111u
#define WM_SYSCOMMAND 0x0112u
#define WM_INITMENU 0x0116u
#define WM_INITMENUPOPUP 0x0117u
#define WM_MENUSELECT 0x011Fu
#define WM_ENTERMENULOOP 0x0211u
#define WM_EXITMENULOOP 0x0212u
#define WM_CANCELMODE 0x001Fu
#define WM_ENABLE 0x000Au
#define WM_LBUTTONDOWN 0x0201u
#define WM_LBUTTONUP   0x0202u
#define WM_RBUTTONDOWN 0x0204u
#define WM_RBUTTONUP   0x0205u
#define WM_MOUSEMOVE   0x0200u
#define WM_MOUSEWHEEL  0x020Au
#define WM_CAPTURECHANGED 0x0215u
#define WM_ENTERSIZEMOVE 0x0231u
#define WM_EXITSIZEMOVE  0x0232u
#define WM_USER 0x0400u
#define WM_MYOS_SUBSCRIBED (WM_USER + 0x0101u)
#define WM_MYOS_HWND_STATE_DIRTY (WM_USER + 0x0102u)
#define WM_MYOS_HWND_STATE_SUBSCRIBE_REQ (WM_USER + 0x0103u)
#define WM_MYOS_HWND_STATE_UNSUBSCRIBE_REQ (WM_USER + 0x0104u)
#define BN_CLICKED 0u
#define WS_VISIBLE 0x10000000u
#define WS_POPUP   0x80000000u
#define WS_CHILD   0x40000000u
#define WS_TABSTOP 0x00010000u
#define WS_GROUP   0x00020000u
#define BS_PUSHBUTTON 0x00000000u
#define BS_DEFPUSHBUTTON 0x00000001u
#define IDOK 1u
#define IDCANCEL 2u
#define LOWORD(l) ((uint16_t)((l) & 0xffffu))
#define HIWORD(l) ((uint16_t)(((l) >> 16) & 0xffffu))
#define MAKEWPARAM(l,h) ((WPARAM)(((uint16_t)(l)) | ((uint64_t)((uint16_t)(h)) << 16)))
#define MAKELPARAM(l,h) ((LPARAM)(((uint16_t)(l)) | ((uint64_t)((uint16_t)(h)) << 16)))
#define GET_X_LPARAM(lp) ((int)(int16_t)LOWORD(lp))
#define GET_Y_LPARAM(lp) ((int)(int16_t)HIWORD(lp))
#define MK_LBUTTON  0x0001u
#define MK_RBUTTON  0x0002u
#define MK_SHIFT    0x0004u
#define MK_CONTROL  0x0008u
#define WHEEL_DELTA 120
#define MYOS_CHILD_QUEUE_CAP 64

static int ascii_ieq(const char* a, const char* b)
{
    if (!a || !b) return 0;
    while (*a && *b) {
        char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
        char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
        if (ca != cb) return 0;
        ++a; ++b;
    }
    return *a == 0 && *b == 0;
}

typedef struct ChildIpcMessage {
    uint32_t hwnd;
    uint32_t msg;
    uint64_t wparam;
    uint64_t lparam;
} ChildIpcMessage;

typedef struct ChildIpcContext {
    int fd;
    unsigned myPid;
    const char* image;
    MyProcessIpcShared* shared;
    ChildIpcMessage q[MYOS_CHILD_QUEUE_CAP];
    int q_head;
    int q_tail;
    int q_count;
    uint32_t hwnd;
    uint32_t primary_hwnd;
    uint32_t window_ack_hwnd;
    uint32_t received;
    uint32_t dispatched;
    uint32_t close_seen;
    uint32_t post_ack;
    uint32_t pending_child_hwnd;
    uint32_t last_child_hwnd;
} ChildIpcContext;

static void child_make_argv_preview(char* out, size_t cb, int argc, char** argv)
{
    if (!out || cb == 0) return;
    out[0] = 0;
    size_t used = 0;
    for (int i = 0; i < argc; i++) {
        int wrote = snprintf(out + used, cb - used, "%s%d='%s'", used ? ";" : "", i, argv && argv[i] ? argv[i] : "");
        if (wrote < 0) break;
        if ((size_t)wrote >= cb - used) { out[cb - 1] = 0; break; }
        used += (size_t)wrote;
    }
}


static int child_queue_push(ChildIpcContext* ipc, const MyProcessIpcMessage* msg)
{
    if (!ipc || !msg) return 0;
    if (ipc->q_count >= MYOS_CHILD_QUEUE_CAP) return 0;
    ChildIpcMessage* m = &ipc->q[ipc->q_tail];
    m->hwnd = msg->hwnd;
    m->msg = msg->msg;
    m->wparam = msg->wparam;
    m->lparam = msg->lparam;
    ipc->q_tail = (ipc->q_tail + 1) % MYOS_CHILD_QUEUE_CAP;
    ipc->q_count++;
    ipc->received++;
    if (msg->msg == WM_CLOSE && (!ipc->primary_hwnd || msg->hwnd == ipc->primary_hwnd)) ipc->close_seen = 1;
    if (ipc->shared) {
        ipc->shared->gui_msg_received = ipc->received;
        if (msg->msg == WM_CLOSE && (!ipc->primary_hwnd || msg->hwnd == ipc->primary_hwnd)) ipc->shared->gui_close_seen = 1;
        ipc->shared->gui_last_hwnd = msg->hwnd;
        ipc->shared->gui_last_msg = msg->msg;
        ipc->shared->gui_last_wparam = msg->wparam;
        ipc->shared->gui_last_lparam = msg->lparam;
        snprintf(ipc->shared->gui_last_text, sizeof(ipc->shared->gui_last_text), "%s", msg->text);
    }
    return 1;
}

static int child_queue_pop(ChildIpcContext* ipc, ChildIpcMessage* out)
{
    if (!ipc || ipc->q_count <= 0) return 0;
    if (out) *out = ipc->q[ipc->q_head];
    ipc->q_head = (ipc->q_head + 1) % MYOS_CHILD_QUEUE_CAP;
    ipc->q_count--;
    return 1;
}

static void child_ipc_send(ChildIpcContext* ipc, uint32_t opcode, uint32_t value, const char* text)
{
    if (!ipc || ipc->fd < 0) return;
    MyProcessIpcMessage msg;
    memset(&msg, 0, sizeof(msg));
    msg.magic = MYOS_IPC_MAGIC;
    msg.version = MYOS_IPC_VERSION;
    msg.opcode = opcode;
    msg.my_pid = ipc->myPid;
    msg.child_pid = (uint32_t)getpid();
    msg.value = value;
    snprintf(msg.text, sizeof(msg.text), "%s", text ? text : "");
    (void)send(ipc->fd, &msg, sizeof(msg), 0);
}


static void child_gui_initial_ready(ChildIpcContext* ipc, uint32_t hwnd, const char* status)
{
    if (!ipc || !hwnd) return;
    if (ipc->shared) {
        ipc->shared->gui_initial_ready = 1u;
        ipc->shared->gui_initial_ready_hwnd = hwnd;
        snprintf(ipc->shared->gui_runtime_status, sizeof(ipc->shared->gui_runtime_status),
                 "%s", status && status[0] ? status : "child initial visual ready");
    }
    child_ipc_send(ipc, MYOS_IPC_OP_PING, hwnd,
                   status && status[0] ? status : "child initial visual ready");
}

static void child_shared_update(ChildIpcContext* ipc, const char* status, int argc, char** argv, uint32_t exitCode)
{
    if (!ipc || !ipc->shared) return;
    ipc->shared->magic = MYOS_IPC_SHARED_MAGIC;
    ipc->shared->version = MYOS_IPC_SHARED_VERSION;
    ipc->shared->my_pid = ipc->myPid;
    ipc->shared->child_pid = (uint32_t)getpid();
    ipc->shared->parent_pid = (uint32_t)getppid();
    ipc->shared->heartbeat++;
    ipc->shared->argc = (uint32_t)(argc < 0 ? 0 : argc);
    ipc->shared->exit_code = exitCode;
    snprintf(ipc->shared->image, sizeof(ipc->shared->image), "%s", ipc->image ? ipc->image : "console-child");
    snprintf(ipc->shared->status, sizeof(ipc->shared->status), "%s", status ? status : "running");
    child_make_argv_preview(ipc->shared->argv_preview, sizeof(ipc->shared->argv_preview), argc, argv);
}


#define CHILD_FILEAPI_FDS_PREFIX "myos-fileapi-fds-v1027:"

static uint32_t child_fileapi_count_fds_from_text(const char* text,
                                                  uint32_t* openOut,
                                                  uint32_t* noCloexecOut)
{
    if (openOut) *openOut = 0;
    if (noCloexecOut) *noCloexecOut = 0;
    if (!text || !text[0]) return 0;
    const size_t prefixLen = sizeof(CHILD_FILEAPI_FDS_PREFIX) - 1u;
    if (strncmp(text, CHILD_FILEAPI_FDS_PREFIX, prefixLen) != 0) return 0;
    const char* p = text + prefixLen;
    char* end = NULL;
    unsigned long declared = strtoul(p, &end, 10);
    if (!end || *end != ':') return 0;
    p = end + 1;
    uint32_t seen = 0, openCount = 0, noCloexecCount = 0;
    while (*p && seen < declared) {
        char* next = NULL;
        long fd = strtol(p, &next, 10);
        if (next == p) break;
        if (fd >= 0 && fd < 1048576L) {
            int flags = fcntl((int)fd, F_GETFD);
            if (flags >= 0) {
                openCount++;
                if ((flags & FD_CLOEXEC) == 0) noCloexecCount++;
            }
        }
        seen++;
        if (*next == ',') { p = next + 1; continue; }
        p = next;
        break;
    }
    if (openOut) *openOut = openCount;
    if (noCloexecOut) *noCloexecOut = noCloexecCount;
    return seen;
}

static void child_record_fileapi_inherit_env(ChildIpcContext* ipc)
{
    if (!ipc || !ipc->shared) return;
    const char* manifestText = getenv(MYOS_FILEAPI_INHERIT_ENV_MANIFEST_TEXT);
    const char* fdText = getenv(MYOS_FILEAPI_INHERIT_ENV_FDS);
    const char* countText = getenv(MYOS_FILEAPI_INHERIT_ENV_COUNT);
    const char* versionText = getenv(MYOS_FILEAPI_INHERIT_ENV_VERSION);
    if ((!manifestText || !manifestText[0]) && (!fdText || !fdText[0])) {
        ipc->shared->fileapi_inherit_enabled = 0;
        return;
    }
    uint32_t openCount = 0, noCloexecCount = 0;
    uint32_t parsedCount = child_fileapi_count_fds_from_text(fdText, &openCount, &noCloexecCount);
    uint32_t declaredCount = countText && countText[0] ? (uint32_t)strtoul(countText, NULL, 10) : parsedCount;
    ipc->shared->fileapi_inherit_enabled = 1;
    ipc->shared->fileapi_inherit_count = declaredCount;
    ipc->shared->fileapi_inherit_child_fd_count = parsedCount;
    ipc->shared->fileapi_inherit_child_fd_open_count = openCount;
    ipc->shared->fileapi_inherit_child_fd_no_cloexec_count = noCloexecCount;
    snprintf(ipc->shared->fileapi_inherit_manifest_path,
             sizeof(ipc->shared->fileapi_inherit_manifest_path), "%s", "env:manifest-text");
    snprintf(ipc->shared->fileapi_inherit_manifest_text_preview,
             sizeof(ipc->shared->fileapi_inherit_manifest_text_preview), "%s",
             manifestText && manifestText[0] ? manifestText : "");
    snprintf(ipc->shared->fileapi_inherit_fd_text,
             sizeof(ipc->shared->fileapi_inherit_fd_text), "%s",
             fdText && fdText[0] ? fdText : "");

    uint32_t manifestCount = 0, fdCount = 0, imported = 0, importError = 0;
    uint64_t firstPublicHandle = 0u;
    int importedOk = MyOsAppHostFileApiImportEnv(manifestText, fdText,
        &manifestCount, &fdCount, &imported, &firstPublicHandle, &importError);
    if (importedOk) {
        snprintf(ipc->shared->fileapi_inherit_status,
                 sizeof(ipc->shared->fileapi_inherit_status),
                 "child-env-seen canonical-import ok v=%s imported=%lu/%lu fd_open=%u/%u no_cloexec=%u first=0x%llx",
                 versionText && versionText[0] ? versionText : "?",
                 (unsigned long)imported, (unsigned long)manifestCount,
                 (unsigned)openCount, (unsigned)parsedCount, (unsigned)noCloexecCount,
                 (unsigned long long)firstPublicHandle);
    } else {
        snprintf(ipc->shared->fileapi_inherit_status,
                 sizeof(ipc->shared->fileapi_inherit_status),
                 "child-env-seen canonical-import fail v=%s err=%lu manifest=%lu fd=%lu fd_open=%u/%u no_cloexec=%u",
                 versionText && versionText[0] ? versionText : "?",
                 (unsigned long)importError,
                 (unsigned long)manifestCount, (unsigned long)fdCount,
                 (unsigned)openCount, (unsigned)parsedCount, (unsigned)noCloexecCount);
    }
}

static MyProcessIpcShared* child_open_shared(const char* name)
{
    if (!name || !name[0]) return NULL;
    int fd = shm_open(name, O_RDWR, 0);
    if (fd < 0) return NULL;
    MyProcessIpcShared* p = (MyProcessIpcShared*)mmap(NULL, sizeof(MyProcessIpcShared), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return NULL;
    return p;
}

static void child_kernel_bridge_selftest(ChildIpcContext* ipc);

static int child_argdump_main(int argc, char** argv, ChildIpcContext* ipc)
{
    child_shared_update(ipc, "argdump-running", argc, argv, 0);
    child_ipc_send(ipc, MYOS_IPC_OP_PING, (uint32_t)argc, "argdump argv parsed");
    printf("[v169 child pid=%ld] argdump main(argc=%d)", (long)getpid(), argc);
    for (int i = 0; i < argc; i++) printf(" argv[%d]='%s'", i, argv[i] ? argv[i] : "");
    printf("\n");
    fflush(stdout);
    child_shared_update(ipc, "argdump-exiting", argc, argv, 61);
    child_ipc_send(ipc, MYOS_IPC_OP_EXIT, 61, "argdump exit report");
    return 61;
}

static int child_sleeper_main(int argc, char** argv, ChildIpcContext* ipc)
{
    int seconds = 10;
    if (argc > 0 && argv && argv[0]) {
        int v = atoi(argv[0]);
        if (v > 0 && v < 120) seconds = v;
    }
    printf("[v169 child pid=%ld] sleeper sleeping %d sec\n", (long)getpid(), seconds);
    fflush(stdout);
    child_shared_update(ipc, "sleeper-running", argc, argv, 0);
    child_ipc_send(ipc, MYOS_IPC_OP_PING, (uint32_t)seconds, "sleeper started");
    for (int i = 0; i < seconds; i++) {
        sleep(1);
        child_shared_update(ipc, "sleeper-heartbeat", argc, argv, 0);
        child_ipc_send(ipc, MYOS_IPC_OP_PING, (uint32_t)(i + 1), "sleeper heartbeat");
    }
    printf("[v169 child pid=%ld] sleeper finished\n", (long)getpid());
    fflush(stdout);
    child_shared_update(ipc, "sleeper-exiting", argc, argv, 61);
    child_ipc_send(ipc, MYOS_IPC_OP_EXIT, 61, "sleeper exit report");
    return 61;
}


static int child_service_runner_main(int argc, char** argv, ChildIpcContext* ipc)
{
    const char* serviceName = (argc > 0 && argv && argv[0]) ? argv[0] : "service";
    int seconds = 60;
    if (argc > 1 && argv && argv[1]) {
        int v = atoi(argv[1]);
        if (v > 0 && v < 3600) seconds = v;
    }
    printf("[v467 child pid=%ld] service-runner '%s' running %d sec\n", (long)getpid(), serviceName, seconds);
    fflush(stdout);
    child_shared_update(ipc, "service-runner-running", argc, argv, 0);
    child_ipc_send(ipc, MYOS_IPC_OP_PING, (uint32_t)seconds, "service-runner started");
    for (int i = 0; i < seconds; ++i) {
        sleep(1);
        child_shared_update(ipc, "service-runner-heartbeat", argc, argv, 0);
        child_ipc_send(ipc, MYOS_IPC_OP_PING, (uint32_t)(i + 1), "service-runner heartbeat");
    }
    child_shared_update(ipc, "service-runner-exiting", argc, argv, 0);
    child_ipc_send(ipc, MYOS_IPC_OP_EXIT, 0, "service-runner clean exit");
    return 0;
}



static void child_ipc_drain(ChildIpcContext* ipc)
{
    if (!ipc || ipc->fd < 0) return;
    for (;;) {
        MyProcessIpcMessage msg;
        ssize_t n = recv(ipc->fd, &msg, sizeof(msg), MSG_DONTWAIT);
        if (n == (ssize_t)sizeof(msg) && msg.magic == MYOS_IPC_MAGIC && msg.version == MYOS_IPC_VERSION) {
            if (msg.opcode == MYOS_IPC_OP_WINDOW_MESSAGE) {
                child_queue_push(ipc, &msg);
            } else if (msg.opcode == MYOS_IPC_OP_WINDOW_ACK) {
                ipc->hwnd = msg.value;
                ipc->window_ack_hwnd = msg.value;
                if (!ipc->primary_hwnd) ipc->primary_hwnd = msg.value;
                if (ipc->shared) ipc->shared->gui_hwnd = msg.value;
            } else if (msg.opcode == MYOS_IPC_OP_POST_ACK) {
                ipc->post_ack = msg.value ? 1u : 2u;
                if (ipc->shared) ipc->shared->gui_post_ack = ipc->post_ack;
            } else if (msg.opcode == MYOS_IPC_OP_DESTROY_ACK) {
                if (ipc->shared) ipc->shared->gui_destroy_ack = msg.value ? 1u : 2u;
            } else if (msg.opcode == MYOS_IPC_OP_CHILD_WINDOW_ACK) {
                ipc->last_child_hwnd = msg.value;
                if (ipc->shared) {
                    ipc->shared->child_hwnd_ack = msg.value ? 1u : 2u;
                    ipc->shared->child_hwnd_last = msg.value;
                    snprintf(ipc->shared->child_hwnd_status, sizeof(ipc->shared->child_hwnd_status), "%s", msg.text);
                }
            } else if (msg.opcode == MYOS_IPC_OP_CHILD_WINDOW_BATCH_ACK) {
                ipc->last_child_hwnd = msg.hwnd;
                if (ipc->shared) {
                    ipc->shared->child_hwnd_ack = msg.wparam ? 1u : 2u;
                    ipc->shared->child_hwnd_last = msg.hwnd;
                    ipc->shared->child_hwnd_count = msg.value;
                    snprintf(ipc->shared->child_hwnd_status, sizeof(ipc->shared->child_hwnd_status), "%s", msg.text);
                }
            } else if (msg.opcode == MYOS_IPC_OP_KERNEL_ACK) {
                /* v821: ACK packets are wakeups only; the broker already wrote
                   the per-slot result/mirror before acking.  Replaying msg.text
                   here can arrive after the child publishes a durable self-test
                   summary and overwrite it with stale transaction telemetry. */
            } else if (msg.opcode == MYOS_IPC_OP_MENU_ACK) {
                if (ipc->shared) {
                    ipc->shared->menu_ok = (uint32_t)msg.wparam;
                    ipc->shared->menu_ack = ipc->shared->menu_request;
                    snprintf(ipc->shared->menu_status, sizeof(ipc->shared->menu_status), "%s", msg.text);
                }
            }
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) break;
        break;
    }
}

static int child_wait_for_window_ack(ChildIpcContext* ipc, int timeout_ms)
{
    if (!ipc || ipc->fd < 0) return 0;
    int elapsed = 0;
    while (elapsed < timeout_ms) {
        struct pollfd pfd;
        pfd.fd = ipc->fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int r = poll(&pfd, 1, 50);
        if (r > 0) child_ipc_drain(ipc);
        if (ipc->window_ack_hwnd) return (int)ipc->window_ack_hwnd;
        elapsed += 50;
    }
    child_ipc_drain(ipc);
    return (int)ipc->window_ack_hwnd;
}

static int child_wait_for_child_window_ack(ChildIpcContext* ipc, int timeout_ms)
{
    if (!ipc || ipc->fd < 0) return 0;
    ipc->last_child_hwnd = 0;
    int elapsed = 0;
    while (elapsed < timeout_ms) {
        struct pollfd pfd;
        pfd.fd = ipc->fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int r = poll(&pfd, 1, 50);
        if (r > 0) child_ipc_drain(ipc);
        if (ipc->last_child_hwnd) return (int)ipc->last_child_hwnd;
        elapsed += 50;
    }
    child_ipc_drain(ipc);
    return (int)ipc->last_child_hwnd;
}

static int child_wait_for_child_window_batch_ack(ChildIpcContext* ipc, uint32_t count, int timeout_ms)
{
    if (!ipc || ipc->fd < 0 || !ipc->shared) return 0;
    int elapsed = 0;
    while (elapsed < timeout_ms) {
        struct pollfd pfd;
        pfd.fd = ipc->fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int r = poll(&pfd, 1, 50);
        if (r > 0) child_ipc_drain(ipc);
        if (ipc->shared->child_hwnd_ack) {
            if (ipc->shared->child_hwnd_ack == 1u && ipc->shared->child_hwnd_count >= count) return 1;
            return 0;
        }
        elapsed += 50;
    }
    child_ipc_drain(ipc);
    return ipc->shared->child_hwnd_ack == 1u && ipc->shared->child_hwnd_count >= count ? 1 : 0;
}

static void child_post_message(ChildIpcContext* ipc, uint32_t hwnd, uint32_t msg, uint64_t wp, uint64_t lp, const char* text)
{
    if (!ipc || ipc->fd < 0) return;
    MyProcessIpcMessage m;
    memset(&m, 0, sizeof(m));
    m.magic = MYOS_IPC_MAGIC;
    m.version = MYOS_IPC_VERSION;
    m.opcode = MYOS_IPC_OP_POST_MESSAGE;
    m.my_pid = ipc->myPid;
    m.child_pid = (uint32_t)getpid();
    m.value = msg;
    m.hwnd = hwnd;
    m.msg = msg;
    m.wparam = wp;
    m.lparam = lp;
    snprintf(m.text, sizeof(m.text), "%s", text ? text : "child PostMessage request");
    if (ipc->shared) {
        ipc->shared->gui_post_request++;
        ipc->shared->gui_last_hwnd = hwnd;
        ipc->shared->gui_last_msg = msg;
        ipc->shared->gui_last_wparam = wp;
        ipc->shared->gui_last_lparam = lp;
        snprintf(ipc->shared->gui_last_text, sizeof(ipc->shared->gui_last_text), "%s", m.text);
    }
    (void)send(ipc->fd, &m, sizeof(m), 0);
}


typedef struct ChildLVITEMA { uint32_t mask; int iItem; int iSubItem; uint32_t state; uint32_t stateMask; uint64_t pszText; int cchTextMax; int iImage; int64_t lParam; } ChildLVITEMA;
typedef struct ChildLVITEMW { uint32_t mask; int iItem; int iSubItem; uint32_t state; uint32_t stateMask; uint64_t pszText; int cchTextMax; int iImage; int64_t lParam; } ChildLVITEMW;
typedef struct ChildNMHDR { uint32_t hwndFrom; uint64_t idFrom; uint32_t code; } ChildNMHDR;
typedef struct ChildPOINT { int32_t x; int32_t y; } ChildPOINT;
typedef struct ChildRECT { int32_t left; int32_t top; int32_t right; int32_t bottom; } ChildRECT;
typedef struct ChildNMCUSTOMDRAW { ChildNMHDR hdr; uint32_t dwDrawStage; uint64_t hdc; ChildRECT rc; uint64_t dwItemSpec; uint32_t uItemState; int64_t lItemlParam; } ChildNMCUSTOMDRAW;
typedef struct ChildNMLVCUSTOMDRAW { ChildNMCUSTOMDRAW nmcd; uint32_t clrText; uint32_t clrTextBk; int iSubItem; } ChildNMLVCUSTOMDRAW;
typedef struct ChildNMTVCUSTOMDRAW { ChildNMCUSTOMDRAW nmcd; uint32_t clrText; uint32_t clrTextBk; int iLevel; } ChildNMTVCUSTOMDRAW;
typedef struct ChildNMITEMACTIVATE { ChildNMHDR hdr; int iItem; int iSubItem; uint32_t uNewState; uint32_t uOldState; uint32_t uChanged; ChildPOINT ptAction; int64_t lParam; uint32_t uKeyFlags; } ChildNMITEMACTIVATE;
typedef struct ChildTVITEMA { uint32_t mask; uint64_t hItem; uint32_t state; uint32_t stateMask; uint64_t pszText; int cchTextMax; int iImage; int iSelectedImage; int cChildren; int64_t lParam; } ChildTVITEMA;
typedef struct ChildTVITEMW { uint32_t mask; uint64_t hItem; uint32_t state; uint32_t stateMask; uint64_t pszText; int cchTextMax; int iImage; int iSelectedImage; int cChildren; int64_t lParam; } ChildTVITEMW;
typedef struct ChildNMTVDISPINFOA { ChildNMHDR hdr; ChildTVITEMA item; } ChildNMTVDISPINFOA;
typedef struct ChildNMTVDISPINFOW { ChildNMHDR hdr; ChildTVITEMW item; } ChildNMTVDISPINFOW;
typedef struct ChildNMLVDISPINFOA { ChildNMHDR hdr; ChildLVITEMA item; } ChildNMLVDISPINFOA;
typedef struct ChildNMLVDISPINFOW { ChildNMHDR hdr; ChildLVITEMW item; } ChildNMLVDISPINFOW;
typedef struct ChildTCITEMA { uint32_t mask; uint32_t dwState; uint32_t dwStateMask; uint64_t pszText; int cchTextMax; int iImage; int64_t lParam; } ChildTCITEMA;
typedef struct ChildTCITEMW { uint32_t mask; uint32_t dwState; uint32_t dwStateMask; uint64_t pszText; int cchTextMax; int iImage; int64_t lParam; } ChildTCITEMW;
typedef struct ChildHDITEMA { uint32_t mask; int cxy; uint64_t pszText; uint64_t hbm; int cchTextMax; int fmt; int64_t lParam; } ChildHDITEMA;
typedef struct ChildHDITEMW { uint32_t mask; int cxy; uint64_t pszText; uint64_t hbm; int cchTextMax; int fmt; int64_t lParam; } ChildHDITEMW;

static char g_child_ipc_window_text[MYOS_MSGMARSHAL_TEXT_MAX] = "myOS OOP child";
static char g_child_cc_list_text[MYOS_MSGMARSHAL_TEXT_MAX] = "child list item";
static char g_child_cc_tab_text[MYOS_MSGMARSHAL_TEXT_MAX] = "child tab item";
static char g_child_cc_header_text[MYOS_MSGMARSHAL_TEXT_MAX] = "child header item";
static char g_child_cc_status_text[MYOS_MSGMARSHAL_TEXT_MAX] = "child status text";

static void child_msgmarshal_write_texta(MyProcessIpcShared* sh, const char* text, uint32_t cchLimit)
{
    if (!sh) return;
    if (!text) text = "";
    if (cchLimit == 0) cchLimit = 1;
    size_t maxCopy = (size_t)cchLimit - 1u;
    if (maxCopy >= sizeof(sh->msgmarshal_text)) maxCopy = sizeof(sh->msgmarshal_text) - 1u;
    size_t n = strnlen(text, maxCopy);
    memcpy(sh->msgmarshal_text, text, n);
    sh->msgmarshal_text[n] = 0;
    memset(sh->msgmarshal_bytes, 0, sizeof(sh->msgmarshal_bytes));
    memcpy(sh->msgmarshal_bytes, sh->msgmarshal_text, n + 1u);
    sh->msgmarshal_cb_returned = (uint32_t)(n + 1u);
    sh->msgmarshal_result = (uint64_t)n;
}

static uint32_t child_utf8_next_codepoint(const unsigned char** pp)
{
    const unsigned char* p = *pp;
    uint32_t cp;
    if (*p < 0x80) { cp = *p++; }
    else if ((*p & 0xE0u) == 0xC0u && p[1]) { cp = ((uint32_t)(p[0] & 0x1Fu) << 6) | (uint32_t)(p[1] & 0x3Fu); p += 2; }
    else if ((*p & 0xF0u) == 0xE0u && p[1] && p[2]) { cp = ((uint32_t)(p[0] & 0x0Fu) << 12) | ((uint32_t)(p[1] & 0x3Fu) << 6) | (uint32_t)(p[2] & 0x3Fu); p += 3; }
    else if ((*p & 0xF8u) == 0xF0u && p[1] && p[2] && p[3]) { cp = ((uint32_t)(p[0] & 0x07u) << 18) | ((uint32_t)(p[1] & 0x3Fu) << 12) | ((uint32_t)(p[2] & 0x3Fu) << 6) | (uint32_t)(p[3] & 0x3Fu); p += 4; }
    else { cp = 0xFFFDu; p++; }
    if (cp > 0x10FFFFu) cp = 0xFFFDu;
    *pp = p;
    return cp;
}

static void child_msgmarshal_write_textw(MyProcessIpcShared* sh, const char* text, uint32_t cchLimit)
{
    if (!sh) return;
    if (!text) text = "";
    if (cchLimit == 0) cchLimit = 1;
    uint32_t tmp[MYOS_MSGMARSHAL_MAX_BYTES / sizeof(uint32_t)];
    size_t cap = sizeof(tmp) / sizeof(tmp[0]);
    if ((size_t)cchLimit < cap) cap = cchLimit;
    memset(tmp, 0, sizeof(tmp));
    size_t out = 0;
    const unsigned char* p = (const unsigned char*)text;
    while (*p && out + 1 < cap) tmp[out++] = child_utf8_next_codepoint(&p);
    tmp[out < cap ? out : cap - 1u] = 0;
    uint32_t cb = (uint32_t)((out + 1u) * sizeof(uint32_t));
    if (cb > sizeof(sh->msgmarshal_bytes)) cb = sizeof(sh->msgmarshal_bytes);
    memset(sh->msgmarshal_bytes, 0, sizeof(sh->msgmarshal_bytes));
    memcpy(sh->msgmarshal_bytes, tmp, cb);
    snprintf(sh->msgmarshal_text, sizeof(sh->msgmarshal_text), "%s", text);
    sh->msgmarshal_cb_returned = cb;
    sh->msgmarshal_result = (uint64_t)out;
}

static uint32_t child_msgmarshal_struct_cch_limit(const MyProcessIpcShared* sh, uint32_t defaultLimit)
{
    if (!sh || !sh->msgmarshal_cb_copied) return defaultLimit;
    switch (sh->msgmarshal_last_msg) {
    case LVM_GETITEMTEXTA:
    case LVM_GETITEMA:
        if (sh->msgmarshal_cb_copied >= sizeof(ChildLVITEMA)) { const ChildLVITEMA* it = (const ChildLVITEMA*)sh->msgmarshal_bytes; return it->cchTextMax > 0 ? (uint32_t)it->cchTextMax : defaultLimit; }
        break;
    case LVM_GETITEMTEXTW:
    case LVM_GETITEMW:
        if (sh->msgmarshal_cb_copied >= sizeof(ChildLVITEMW)) { const ChildLVITEMW* it = (const ChildLVITEMW*)sh->msgmarshal_bytes; return it->cchTextMax > 0 ? (uint32_t)it->cchTextMax : defaultLimit; }
        break;
    case TCM_GETITEMA:
        if (sh->msgmarshal_cb_copied >= sizeof(ChildTCITEMA)) { const ChildTCITEMA* it = (const ChildTCITEMA*)sh->msgmarshal_bytes; return it->cchTextMax > 0 ? (uint32_t)it->cchTextMax : defaultLimit; }
        break;
    case TCM_GETITEMW:
        if (sh->msgmarshal_cb_copied >= sizeof(ChildTCITEMW)) { const ChildTCITEMW* it = (const ChildTCITEMW*)sh->msgmarshal_bytes; return it->cchTextMax > 0 ? (uint32_t)it->cchTextMax : defaultLimit; }
        break;
    case HDM_GETITEMA:
        if (sh->msgmarshal_cb_copied >= sizeof(ChildHDITEMA)) { const ChildHDITEMA* it = (const ChildHDITEMA*)sh->msgmarshal_bytes; return it->cchTextMax > 0 ? (uint32_t)it->cchTextMax : defaultLimit; }
        break;
    case HDM_GETITEMW:
        if (sh->msgmarshal_cb_copied >= sizeof(ChildHDITEMW)) { const ChildHDITEMW* it = (const ChildHDITEMW*)sh->msgmarshal_bytes; return it->cchTextMax > 0 ? (uint32_t)it->cchTextMax : defaultLimit; }
        break;
    case WM_NOTIFY:
        if (sh->msgmarshal_cb_copied >= sizeof(ChildNMHDR)) {
            const ChildNMHDR* nm = (const ChildNMHDR*)sh->msgmarshal_bytes;
            if (nm->code == LVN_GETDISPINFOA && sh->msgmarshal_cb_copied >= sizeof(ChildNMLVDISPINFOA)) { const ChildNMLVDISPINFOA* di = (const ChildNMLVDISPINFOA*)sh->msgmarshal_bytes; return di->item.cchTextMax > 0 ? (uint32_t)di->item.cchTextMax : defaultLimit; }
            if (nm->code == LVN_GETDISPINFOW && sh->msgmarshal_cb_copied >= sizeof(ChildNMLVDISPINFOW)) { const ChildNMLVDISPINFOW* di = (const ChildNMLVDISPINFOW*)sh->msgmarshal_bytes; return di->item.cchTextMax > 0 ? (uint32_t)di->item.cchTextMax : defaultLimit; }
            if (nm->code == TVN_GETDISPINFOA && sh->msgmarshal_cb_copied >= sizeof(ChildNMTVDISPINFOA)) { const ChildNMTVDISPINFOA* di = (const ChildNMTVDISPINFOA*)sh->msgmarshal_bytes; return di->item.cchTextMax > 0 ? (uint32_t)di->item.cchTextMax : defaultLimit; }
            if (nm->code == TVN_GETDISPINFOW && sh->msgmarshal_cb_copied >= sizeof(ChildNMTVDISPINFOW)) { const ChildNMTVDISPINFOW* di = (const ChildNMTVDISPINFOW*)sh->msgmarshal_bytes; return di->item.cchTextMax > 0 ? (uint32_t)di->item.cchTextMax : defaultLimit; }
        }
        break;
    default:
        break;
    }
    return defaultLimit;
}

static void child_msgmarshal_set_cache_for_msg(uint32_t msg, const char* text)
{
    char* dst = NULL;
    switch (msg) {
    case WM_SETTEXT: dst = g_child_ipc_window_text; break;
    case SB_SETTEXTA:
    case SB_SETTEXTW: dst = g_child_cc_status_text; break;
    case LVM_INSERTITEMA:
    case LVM_INSERTITEMW:
    case LVM_SETITEMA:
    case LVM_SETITEMW:
    case LVM_SETITEMTEXTA:
    case LVM_SETITEMTEXTW: dst = g_child_cc_list_text; break;
    case TCM_INSERTITEMA:
    case TCM_INSERTITEMW:
    case TCM_SETITEMA:
    case TCM_SETITEMW: dst = g_child_cc_tab_text; break;
    case HDM_INSERTITEMA:
    case HDM_INSERTITEMW:
    case HDM_SETITEMA:
    case HDM_SETITEMW: dst = g_child_cc_header_text; break;
    default: break;
    }
    if (dst) snprintf(dst, MYOS_MSGMARSHAL_TEXT_MAX, "%s", text ? text : "");
}

static const char* child_msgmarshal_get_cache_for_msg(uint32_t msg)
{
    switch (msg) {
    case WM_GETTEXT:
    case WM_GETTEXTLENGTH: return g_child_ipc_window_text;
    case SB_GETTEXTA:
    case SB_GETTEXTW:
    case SB_GETTEXTLENGTHA:
    case SB_GETTEXTLENGTHW: return g_child_cc_status_text;
    case LVM_GETITEMTEXTA:
    case LVM_GETITEMTEXTW:
    case LVM_GETITEMA:
    case LVM_GETITEMW: return g_child_cc_list_text;
    case TCM_GETITEMA:
    case TCM_GETITEMW: return g_child_cc_tab_text;
    case HDM_GETITEMA:
    case HDM_GETITEMW: return g_child_cc_header_text;
    default: return "";
    }
}

static void child_msgmarshal_handle_copyback(MyProcessIpcShared* sh, const ChildIpcMessage* m)
{
    if (!sh || !m || !sh->msgmarshal_enabled) return;
    if (sh->msgmarshal_last_msg != (uint32_t)m->msg || sh->msgmarshal_last_hwnd != (uint32_t)m->hwnd) return;
    switch (m->msg) {
    case WM_SETTEXT:
    case SB_SETTEXTA:
    case SB_SETTEXTW:
    case LVM_INSERTITEMA:
    case LVM_INSERTITEMW:
    case LVM_SETITEMA:
    case LVM_SETITEMW:
    case LVM_SETITEMTEXTA:
    case LVM_SETITEMTEXTW:
    case TCM_INSERTITEMA:
    case TCM_INSERTITEMW:
    case TCM_SETITEMA:
    case TCM_SETITEMW:
    case HDM_INSERTITEMA:
    case HDM_INSERTITEMW:
    case HDM_SETITEMA:
    case HDM_SETITEMW:
        child_msgmarshal_set_cache_for_msg((uint32_t)m->msg, sh->msgmarshal_text);
        sh->msgmarshal_result = 1u;
        break;
    case WM_GETTEXT:
    case SB_GETTEXTA:
        child_msgmarshal_write_texta(sh, child_msgmarshal_get_cache_for_msg((uint32_t)m->msg), (uint32_t)m->wparam);
        break;
    case SB_GETTEXTW:
        child_msgmarshal_write_textw(sh, child_msgmarshal_get_cache_for_msg((uint32_t)m->msg), (uint32_t)m->wparam);
        break;
    case LVM_GETITEMTEXTA:
    case LVM_GETITEMA:
    case TCM_GETITEMA:
    case HDM_GETITEMA:
        child_msgmarshal_write_texta(sh, child_msgmarshal_get_cache_for_msg((uint32_t)m->msg), child_msgmarshal_struct_cch_limit(sh, 128));
        if (m->msg == TCM_GETITEMA || m->msg == HDM_GETITEMA || m->msg == LVM_GETITEMA) sh->msgmarshal_result = 1u;
        break;
    case LVM_GETITEMTEXTW:
    case LVM_GETITEMW:
    case TCM_GETITEMW:
    case HDM_GETITEMW:
        child_msgmarshal_write_textw(sh, child_msgmarshal_get_cache_for_msg((uint32_t)m->msg), child_msgmarshal_struct_cch_limit(sh, 128));
        if (m->msg == TCM_GETITEMW || m->msg == HDM_GETITEMW || m->msg == LVM_GETITEMW) sh->msgmarshal_result = 1u;
        break;
    case WM_GETTEXTLENGTH:
    case SB_GETTEXTLENGTHA:
    case SB_GETTEXTLENGTHW:
        sh->msgmarshal_result = (uint64_t)strlen(child_msgmarshal_get_cache_for_msg((uint32_t)m->msg));
        sh->msgmarshal_cb_returned = 0u;
        break;
    case WM_NOTIFY:
        if (sh->msgmarshal_cb_copied >= sizeof(ChildNMHDR)) {
            const ChildNMHDR* nm = (const ChildNMHDR*)sh->msgmarshal_bytes;
            if (nm->code == LVN_GETDISPINFOA) child_msgmarshal_write_texta(sh, "v406 ownerdata A", child_msgmarshal_struct_cch_limit(sh, 128));
            else if (nm->code == LVN_GETDISPINFOW) child_msgmarshal_write_textw(sh, "v406 ownerdata W あ", child_msgmarshal_struct_cch_limit(sh, 128));
            else if (nm->code == TVN_GETDISPINFOA) child_msgmarshal_write_texta(sh, "v407 tree ownerdata A", child_msgmarshal_struct_cch_limit(sh, 128));
            else if (nm->code == TVN_GETDISPINFOW) child_msgmarshal_write_textw(sh, "v407 tree ownerdata W あ", child_msgmarshal_struct_cch_limit(sh, 128));
            else if (nm->code == NM_CUSTOMDRAW && sh->msgmarshal_cb_copied >= sizeof(ChildNMCUSTOMDRAW)) {
                const ChildNMCUSTOMDRAW* cd = (const ChildNMCUSTOMDRAW*)sh->msgmarshal_bytes;
                sh->msgmarshal_result = (cd->dwDrawStage == CDDS_PREPAINT) ? CDRF_NOTIFYITEMDRAW : CDRF_DODEFAULT;
                sh->msgmarshal_cb_returned = 0u;
            } else if (nm->code == LVN_ITEMACTIVATE && sh->msgmarshal_cb_copied >= sizeof(ChildNMITEMACTIVATE)) {
                const ChildNMITEMACTIVATE* act = (const ChildNMITEMACTIVATE*)sh->msgmarshal_bytes;
                snprintf(sh->msgmarshal_text, sizeof(sh->msgmarshal_text), "activate item=%d sub=%d", act->iItem, act->iSubItem);
                sh->msgmarshal_result = 1u;
                sh->msgmarshal_cb_returned = 0u;
            } else if (nm->code == TCN_SELCHANGE || nm->code == TCN_SELCHANGING ||
                       nm->code == HDN_ITEMCLICKA || nm->code == HDN_ITEMCLICKW ||
                       nm->code == TVN_SELCHANGEDA || nm->code == TVN_SELCHANGEDW) {
                sh->msgmarshal_result = 1u;
                sh->msgmarshal_cb_returned = 0u;
            } else { sh->msgmarshal_result = 0u; sh->msgmarshal_cb_returned = 0u; }
        }
        break;
    default:
        break;
    }
}

static int child_dispatch_message(ChildIpcContext* ipc, const ChildIpcMessage* m)
{
    if (!ipc || !m) return 0;
    ipc->dispatched++;
    const char* name = "MSG";
    if (m->msg == WM_CREATE) name = "WM_CREATE";
    else if (m->msg == WM_PAINT) name = "WM_PAINT";
    else if (m->msg == WM_CLOSE) name = "WM_CLOSE";
    else if (m->msg == WM_MOVE) name = "WM_MOVE";
    else if (m->msg == WM_SIZE) name = "WM_SIZE";
    else if (m->msg == WM_GETMINMAXINFO) name = "WM_GETMINMAXINFO";
    else if (m->msg == WM_WINDOWPOSCHANGING) name = "WM_WINDOWPOSCHANGING";
    else if (m->msg == WM_WINDOWPOSCHANGED) name = "WM_WINDOWPOSCHANGED";
    else if (m->msg == WM_KEYDOWN) name = "WM_KEYDOWN";
    else if (m->msg == WM_KEYUP) name = "WM_KEYUP";
    else if (m->msg == WM_SYSKEYDOWN) name = "WM_SYSKEYDOWN";
    else if (m->msg == WM_SYSCOMMAND) name = "WM_SYSCOMMAND";
    else if (m->msg == WM_INITMENU) name = "WM_INITMENU";
    else if (m->msg == WM_INITMENUPOPUP) name = "WM_INITMENUPOPUP";
    else if (m->msg == WM_MENUSELECT) name = "WM_MENUSELECT";
    else if (m->msg == WM_ENTERMENULOOP) name = "WM_ENTERMENULOOP";
    else if (m->msg == WM_EXITMENULOOP) name = "WM_EXITMENULOOP";
    else if (m->msg == WM_SYSKEYUP) name = "WM_SYSKEYUP";
    else if (m->msg == WM_CHAR) name = "WM_CHAR";
    else if (m->msg == WM_SYSCHAR) name = "WM_SYSCHAR";
    else if (m->msg == WM_COMMAND) name = "WM_COMMAND";
    else if (m->msg == WM_MOUSEWHEEL) name = "WM_MOUSEWHEEL";
    else if (m->msg == WM_LBUTTONDOWN) name = "WM_LBUTTONDOWN";
    else if (m->msg == WM_LBUTTONUP) name = "WM_LBUTTONUP";
    else if (m->msg == WM_MOUSEMOVE) name = "WM_MOUSEMOVE";
    else if (m->msg == WM_CAPTURECHANGED) name = "WM_CAPTURECHANGED";
    else if (m->msg == WM_ENTERSIZEMOVE) name = "WM_ENTERSIZEMOVE";
    else if (m->msg == WM_EXITSIZEMOVE) name = "WM_EXITSIZEMOVE";
    else if (m->msg == WM_MYOS_SUBSCRIBED) name = "WM_MYOS_SUBSCRIBED";
    else if (m->msg == WM_MYOS_HWND_STATE_DIRTY) name = "WM_MYOS_HWND_STATE_DIRTY";
    else if (m->msg == WM_DROPFILES) name = "WM_DROPFILES";
    else if (m->msg == WM_COPYDATA) name = "WM_COPYDATA";
    else if (m->msg == WM_NOTIFY) name = "WM_NOTIFY";
    else if (m->msg == (WM_USER + 0x61u)) name = "WM_USER+v61";
    if (m->msg == WM_CLOSE && (!ipc->primary_hwnd || m->hwnd == ipc->primary_hwnd)) ipc->close_seen = 1;
    if (ipc->shared) {
        ipc->shared->gui_msg_dispatched = ipc->dispatched;
        ipc->shared->gui_last_hwnd = m->hwnd;
        ipc->shared->gui_last_msg = m->msg;
        ipc->shared->gui_last_wparam = m->wparam;
        ipc->shared->gui_last_lparam = m->lparam;
        if (m->msg == WM_CLOSE && (!ipc->primary_hwnd || m->hwnd == ipc->primary_hwnd)) ipc->shared->gui_close_seen = 1;
        if (m->msg == WM_DROPFILES) {
            ipc->shared->drop_enabled = 1u;
            ipc->shared->drop_received_count++;
            ipc->shared->drop_ack = ipc->shared->drop_request;
            ipc->shared->drop_last_hwnd = (uint32_t)m->hwnd;
            ipc->shared->drop_last_hdrop = (uint32_t)m->wparam;
            snprintf(ipc->shared->drop_status, sizeof(ipc->shared->drop_status),
                     "child received WM_DROPFILES count=%u first=%.80s",
                     (unsigned)ipc->shared->drop_count,
                     ipc->shared->drop_count ? ipc->shared->drop_paths[0] : "");
        }
        if (m->msg == WM_COPYDATA) {
            ipc->shared->copydata_enabled = 1u;
            ipc->shared->copydata_received_count++;
            ipc->shared->copydata_ack = ipc->shared->copydata_request;
            ipc->shared->copydata_last_hwnd = (uint32_t)m->hwnd;
            snprintf(ipc->shared->copydata_status, sizeof(ipc->shared->copydata_status),
                     "child received WM_COPYDATA dwData=%llu cb=%u text=%.80s",
                     (unsigned long long)ipc->shared->copydata_dwData,
                     (unsigned)ipc->shared->copydata_cbData,
                     ipc->shared->copydata_bytes);
        }
        if (ipc->shared->msgmarshal_enabled && ipc->shared->msgmarshal_request &&
            ipc->shared->msgmarshal_last_msg == (uint32_t)m->msg &&
            ipc->shared->msgmarshal_last_hwnd == (uint32_t)m->hwnd) {
            child_msgmarshal_handle_copyback(ipc->shared, m);
            ipc->shared->msgmarshal_received_count++;
            ipc->shared->msgmarshal_ack = ipc->shared->msgmarshal_request;
            snprintf(ipc->shared->msgmarshal_status, sizeof(ipc->shared->msgmarshal_status),
                     "child received marshalled msg=0x%04x kind=%u result=%llu returned=%u text=%.80s",
                     (unsigned)m->msg, (unsigned)ipc->shared->msgmarshal_kind,
                     (unsigned long long)ipc->shared->msgmarshal_result,
                     (unsigned)ipc->shared->msgmarshal_cb_returned,
                     ipc->shared->msgmarshal_text);
        }
        snprintf(ipc->shared->gui_last_text, sizeof(ipc->shared->gui_last_text), "DispatchMessage %s", name);
        snprintf(ipc->shared->status, sizeof(ipc->shared->status), "dispatched-%s", name);
    }
    MyProcessIpcMessage ack;
    memset(&ack, 0, sizeof(ack));
    ack.magic = MYOS_IPC_MAGIC;
    ack.version = MYOS_IPC_VERSION;
    ack.opcode = MYOS_IPC_OP_WINDOW_DISPATCHED;
    ack.my_pid = ipc->myPid;
    ack.child_pid = (uint32_t)getpid();
    ack.value = m->msg;
    ack.hwnd = m->hwnd;
    ack.msg = m->msg;
    ack.wparam = m->wparam;
    ack.lparam = m->lparam;
    snprintf(ack.text, sizeof(ack.text), "DispatchMessage %s", name);
    (void)send(ipc->fd, &ack, sizeof(ack), 0);
    return (m->msg == WM_CLOSE && (!ipc->primary_hwnd || m->hwnd == ipc->primary_hwnd)) ? 0 : 1;
}

static int child_get_message(ChildIpcContext* ipc, ChildIpcMessage* out, int timeout_ms)
{
    int elapsed = 0;
    while (timeout_ms < 0 || elapsed <= timeout_ms) {
        child_ipc_drain(ipc);
        if (child_queue_pop(ipc, out)) return 1;
        if (!ipc || ipc->fd < 0) return 0;
        struct pollfd pfd;
        pfd.fd = ipc->fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int r = poll(&pfd, 1, 50);
        if (r > 0) child_ipc_drain(ipc);
        if (timeout_ms >= 0) elapsed += 50;
    }
    return child_queue_pop(ipc, out);
}


/* AUDIT(v118): Child runtime locally duplicates WinAPI typedefs/constants below.
   This will drift from sdk/include headers unless the child stubs are split into
   SDK-including child_user32/child_winbase translation units. */

/* v61: child-side GUI IPC runtime API layer.
   These are deliberately tiny user32-like stubs.  The child process no longer
   pokes the IPC structs directly from the demo app; it calls RegisterClassExA,
   CreateWindowExA, PostMessageA, GetMessageA, DispatchMessageA and
   DestroyWindow.  The stubs marshal the scalar request over ProcessHost IPC.
   This is the layer we can later reuse for real out-of-process calculator/editor
   WinMain code. */
typedef uint32_t DWORD;
typedef uint32_t UINT;
typedef uint32_t HWND;
typedef uint16_t ATOM;
typedef uint64_t WPARAM;
typedef int64_t  LPARAM;
typedef int      BOOL;
typedef long     LRESULT;
typedef LRESULT (*WNDPROC)(HWND, UINT, WPARAM, LPARAM);

#ifndef TRUE
#define TRUE 1
#define FALSE 0
#endif

typedef uint8_t  BYTE;
typedef uint16_t WORD;
typedef uint32_t HANDLE;
typedef uint32_t HGLOBAL;
typedef uint32_t HMENU;
typedef uint32_t HACCEL;
typedef uint64_t UINT_PTR;
typedef void*    LPVOID;
typedef const void* LPCVOID;
typedef const char* LPCSTR;

typedef struct SECURITY_ATTRIBUTES {
    DWORD nLength;
    LPVOID lpSecurityDescriptor;
    BOOL  bInheritHandle;
} SECURITY_ATTRIBUTES, *LPSECURITY_ATTRIBUTES;

#define INFINITE 0xffffffffu
#define WAIT_OBJECT_0 0x00000000u
#define WAIT_TIMEOUT 0x00000102u
#define WAIT_FAILED 0xffffffffu
#define MAXIMUM_WAIT_OBJECTS 64u
#define EVENT_ALL_ACCESS 0x001f0003u
#define SYNCHRONIZE 0x00100000u
#define DUPLICATE_CLOSE_SOURCE 0x00000001u
#define DUPLICATE_SAME_ACCESS  0x00000002u
#define INVALID_HANDLE_VALUE ((HANDLE)0xffffffffu)
#define PAGE_READONLY   0x02u
#define PAGE_READWRITE  0x04u
#define FILE_MAP_READ   0x0004u
#define FILE_MAP_WRITE  0x0002u
#define FILE_MAP_ALL_ACCESS (FILE_MAP_READ|FILE_MAP_WRITE|0x0008u)

#ifndef ERROR_SUCCESS
#define ERROR_SUCCESS 0u
#endif
#ifndef FILE_BEGIN
#define FILE_BEGIN 0u
#endif
typedef int32_t LONG;
extern DWORD GetLastError(void);
extern void SetLastError(DWORD dwErrCode);
extern DWORD SetFilePointer(HANDLE hFile, LONG lDistanceToMove, LONG* lpDistanceToMoveHigh, DWORD dwMoveMethod);
extern BOOL ReadFile(HANDLE hFile, LPVOID lpBuffer, DWORD nNumberOfBytesToRead, DWORD* lpNumberOfBytesRead, LPVOID lpOverlapped);
extern BOOL WriteFile(HANDLE hFile, LPCVOID lpBuffer, DWORD nNumberOfBytesToWrite, DWORD* lpNumberOfBytesWritten, LPVOID lpOverlapped);
extern BOOL GetNamedPipeInfo(HANDLE hNamedPipe, DWORD* lpFlags, DWORD* lpOutBufferSize, DWORD* lpInBufferSize, DWORD* lpMaxInstances);
extern BOOL CloseHandle(HANDLE hObject);
#ifndef PIPE_TYPE_BYTE
#define PIPE_TYPE_BYTE 0x00000000u
#endif
#ifndef PIPE_TYPE_MESSAGE
#define PIPE_TYPE_MESSAGE 0x00000004u
#endif

static uint64_t child_parse_u64_arg(const char* s)
{
    if (!s || !s[0]) return 0u;
    char* end = NULL;
    uint64_t v = (uint64_t)strtoull(s, &end, 0);
    return (end && *end == 0) ? v : 0u;
}

static int child_fileapi_inherit_probe_main(int argc, char** argv, ChildIpcContext* ipc)
{
    child_shared_update(ipc, "fileapi-inherit-probe-running", argc, argv, 0);
    if (argc < 2 || !argv || !argv[0] || !argv[1]) {
        if (ipc && ipc->shared)
            snprintf(ipc->shared->fileapi_inherit_status,
                     sizeof(ipc->shared->fileapi_inherit_status),
                     "child-env-seen canonical-import probe-fail missing-args");
        child_ipc_send(ipc, MYOS_IPC_OP_EXIT, 72, "fileapi inherit probe missing args");
        return 72;
    }

    HANDLE h = (HANDLE)(uintptr_t)child_parse_u64_arg(argv[0]);
    const char* expected = argv[1];
    size_t expectedLen = strlen(expected);
    char buf[512];
    memset(buf, 0, sizeof(buf));
    if (expectedLen >= sizeof(buf)) expectedLen = sizeof(buf) - 1u;

    LONG high = 0;
    SetLastError(ERROR_SUCCESS);
    DWORD pos = SetFilePointer(h, 0, &high, FILE_BEGIN);
    DWORD seekErr = GetLastError();
    DWORD read = 0;
    BOOL readOk = FALSE;
    if (!(pos == 0xffffffffu && seekErr != ERROR_SUCCESS))
        readOk = ReadFile(h, buf, (DWORD)expectedLen, &read, NULL);
    DWORD readErr = GetLastError();
    BOOL match = readOk && read == (DWORD)expectedLen && memcmp(buf, expected, expectedLen) == 0;

    if (ipc && ipc->shared) {
        snprintf(ipc->shared->fileapi_inherit_status,
                 sizeof(ipc->shared->fileapi_inherit_status),
                 "child-env-seen canonical-import probe-%s read=%lu/%lu seekErr=%lu readErr=%lu close=pending handle=0x%llx",
                 match ? "read-ok" : "read-fail",
                 (unsigned long)read, (unsigned long)expectedLen,
                 (unsigned long)seekErr, (unsigned long)readErr,
                 (unsigned long long)(uintptr_t)h);
    }
    child_shared_update(ipc, match ? "fileapi-inherit-probe-ok" : "fileapi-inherit-probe-fail",
                        argc, argv, match ? 0 : 73);

    /* v1029: publish/read-proof before CloseHandle so the parent-side
       verification can observe the imported child HandleRecord while the
       child process still owns it.  Windows would close it at process exit;
       this short probe window makes the authority state externally provable. */
    if (match) usleep(250 * 1000);
    BOOL closeOk = CloseHandle(h);
    if (ipc && ipc->shared) {
        snprintf(ipc->shared->fileapi_inherit_status,
                 sizeof(ipc->shared->fileapi_inherit_status),
                 "child-env-seen canonical-import probe-%s read=%lu/%lu seekErr=%lu readErr=%lu close=%u handle=0x%llx",
                 match ? "read-ok" : "read-fail",
                 (unsigned long)read, (unsigned long)expectedLen,
                 (unsigned long)seekErr, (unsigned long)readErr,
                 closeOk ? 1u : 0u, (unsigned long long)(uintptr_t)h);
    }
    child_ipc_send(ipc, MYOS_IPC_OP_EXIT, match ? 0u : 73u,
                   match ? "fileapi inherit probe read ok" : "fileapi inherit probe read failed");
    return match ? 0 : 73;
}

/* v1030: Named-pipe handles travel through the same canonical FileAPI
   AppHost inherit/import lane as regular files.  This probe intentionally uses
   only Win32 HANDLE semantics after startup import: the parent writes into the
   other end of the pipe and the child reads from the inherited public HANDLE
   value. */
static int child_fileapi_pipe_inherit_probe_main(int argc, char** argv, ChildIpcContext* ipc)
{
    child_shared_update(ipc, "fileapi-pipe-inherit-probe-running", argc, argv, 0);
    if (argc < 2 || !argv || !argv[0] || !argv[1]) {
        if (ipc && ipc->shared)
            snprintf(ipc->shared->fileapi_inherit_status,
                     sizeof(ipc->shared->fileapi_inherit_status),
                     "child-env-seen canonical-import pipe-probe-fail missing-args");
        child_ipc_send(ipc, MYOS_IPC_OP_EXIT, 74, "fileapi pipe inherit probe missing args");
        return 74;
    }

    HANDLE h = (HANDLE)(uintptr_t)child_parse_u64_arg(argv[0]);
    const char* expected = argv[1];
    size_t expectedLen = strlen(expected);
    char buf[512];
    memset(buf, 0, sizeof(buf));
    if (expectedLen >= sizeof(buf)) expectedLen = sizeof(buf) - 1u;

    DWORD pipeFlags = 0, outSize = 0, inSize = 0, maxInstances = 0;
    SetLastError(ERROR_SUCCESS);
    BOOL infoOk = GetNamedPipeInfo(h, &pipeFlags, &outSize, &inSize, &maxInstances);
    DWORD infoErr = GetLastError();

    SetLastError(ERROR_SUCCESS);
    DWORD read = 0;
    BOOL readOk = ReadFile(h, buf, (DWORD)expectedLen, &read, NULL);
    DWORD readErr = GetLastError();
    BOOL isBytePipe = ((pipeFlags & PIPE_TYPE_MESSAGE) == PIPE_TYPE_BYTE) ? TRUE : FALSE;
    BOOL match = infoOk && isBytePipe && readOk &&
                 read == (DWORD)expectedLen && memcmp(buf, expected, expectedLen) == 0;

    if (ipc && ipc->shared) {
        snprintf(ipc->shared->fileapi_inherit_status,
                 sizeof(ipc->shared->fileapi_inherit_status),
                 "child-env-seen canonical-import pipe-probe-%s info=%u flags=0x%lx read=%lu/%lu infoErr=%lu readErr=%lu close=pending handle=0x%llx",
                 match ? "read-ok" : "read-fail",
                 infoOk ? 1u : 0u, (unsigned long)pipeFlags,
                 (unsigned long)read, (unsigned long)expectedLen,
                 (unsigned long)infoErr, (unsigned long)readErr,
                 (unsigned long long)(uintptr_t)h);
    }
    child_shared_update(ipc, match ? "fileapi-pipe-inherit-probe-ok" : "fileapi-pipe-inherit-probe-fail",
                        argc, argv, match ? 0 : 75);

    if (match) usleep(250 * 1000);
    BOOL closeOk = CloseHandle(h);
    if (ipc && ipc->shared) {
        snprintf(ipc->shared->fileapi_inherit_status,
                 sizeof(ipc->shared->fileapi_inherit_status),
                 "child-env-seen canonical-import pipe-probe-%s info=%u flags=0x%lx read=%lu/%lu infoErr=%lu readErr=%lu close=%u handle=0x%llx",
                 match ? "read-ok" : "read-fail",
                 infoOk ? 1u : 0u, (unsigned long)pipeFlags,
                 (unsigned long)read, (unsigned long)expectedLen,
                 (unsigned long)infoErr, (unsigned long)readErr,
                 closeOk ? 1u : 0u, (unsigned long long)(uintptr_t)h);
    }
    child_ipc_send(ipc, MYOS_IPC_OP_EXIT, match ? 0u : 75u,
                   match ? "fileapi pipe inherit probe read ok" : "fileapi pipe inherit probe read failed");
    return match ? 0 : 75;
}

#define CF_TEXT 1u
#define GMEM_MOVEABLE 0x0002u
#define MF_STRING 0x0000u
#define MF_SEPARATOR 0x0800u
#define MF_POPUP 0x0010u
#define MF_DISABLED 0x0002u
#define MF_GRAYED   0x0001u
#define TPM_RIGHTBUTTON 0x0002u
#define TPM_RETURNCMD 0x0100u
#define TPM_NONOTIFY  0x0080u
#define FVIRTKEY 0x01u
#define FSHIFT   0x04u
#define FCONTROL 0x08u
#define FALT     0x10u
/* v458: keep modifier state in high, non-lowword bits so WM_KEYDOWN lParam
   can carry a Win32-style repeat count in bits 0..15.  ALT deliberately maps
   to bit 29, matching the Win32 KF_ALTDOWN/context-code bit. */
#define MYOS_KEYSTATE_SHIFT 0x02000000u
#define MYOS_KEYSTATE_CTRL  0x04000000u
#define MYOS_KEYSTATE_ALT   0x20000000u

typedef struct tagACCEL { BYTE fVirt; WORD key; WORD cmd; } ACCEL, *LPACCEL;

typedef struct MSG {
    HWND hwnd;
    UINT message;
    WPARAM wParam;
    LPARAM lParam;
    DWORD time;
} MSG;

typedef struct WNDCLASSEXA {
    unsigned cbSize;
    unsigned style;
    WNDPROC lpfnWndProc;
    const char* lpszClassName;
} WNDCLASSEXA;

static ChildIpcContext* g_GuiIpcRuntime = NULL;
static WNDPROC g_GuiIpcWndProc = NULL;
static char g_GuiIpcClassName[MYOS_IPC_IMAGE_MAX] = "myOS.IPCProxyWindow";
static uint32_t g_GuiIpcClassStyle = 0;
static uint32_t g_GuiIpcApiCalls = 0;

static void gui_runtime_touch(const char* status)
{
    g_GuiIpcApiCalls++;
    if (g_GuiIpcRuntime && g_GuiIpcRuntime->shared) {
        g_GuiIpcRuntime->shared->gui_runtime_api_calls = g_GuiIpcApiCalls;
        if (status) snprintf(g_GuiIpcRuntime->shared->gui_runtime_status, sizeof(g_GuiIpcRuntime->shared->gui_runtime_status), "%s", status);
    }
}

static BOOL MyGuiIpcRuntimeAttach(ChildIpcContext* ipc)
{
    g_GuiIpcRuntime = ipc;
    gui_runtime_touch("runtime-attached");
    return ipc && ipc->fd >= 0 ? TRUE : FALSE;
}

/* v643: the kernel bridge is multi-lane.  The child claims one slot per
   transaction lazily on first field access (callers keep their plain
   arg-setting style), and child_kernel_submit releases it after consuming
   the results from the owned slot.  The broker ACK message is a pure wakeup
   now - the truth lives in the slot. */
static __thread MyKernelReqSlot* g_child_kreq_slot;
static __thread uint32_t g_child_kreq_slot_idx;
/* v643 (the v642 lesson, child edition): post-submit consumers must never
   touch shared lane fields - a lazy child_kq() after release claims a FRESH
   slot and reads zeros.  The completed transaction's status lives in TLS. */
static __thread uint32_t g_child_kreq_last_ok;
static __thread uint32_t g_child_kreq_last_error;
/* v645: MAP_VIEW returns structured payload (shm name/size/view cookie).
   Snapshot it from the owned KREQ slot before release; any child_kq() after
   child_kernel_submit() would claim a fresh slot and read zeros. */
static __thread uint32_t g_child_kreq_last_map_size;
static __thread uint32_t g_child_kreq_last_view_cookie;
static __thread char g_child_kreq_last_map_name[MYOS_IPC_IMAGE_MAX];

static void child_kreq_clear_last_payload(void)
{
    g_child_kreq_last_map_size = 0;
    g_child_kreq_last_view_cookie = 0;
    g_child_kreq_last_map_name[0] = 0;
}

static void child_kreq_snapshot_payload(MyKernelReqSlot* kq)
{
    if (!kq) { child_kreq_clear_last_payload(); return; }
    g_child_kreq_last_map_size = kq->map_size;
    g_child_kreq_last_view_cookie = kq->view_cookie;
    snprintf(g_child_kreq_last_map_name, sizeof(g_child_kreq_last_map_name), "%s", kq->map_name);
}

static MyKernelReqSlot* child_kq(MyProcessIpcShared* sh)
{
    if (g_child_kreq_slot) return g_child_kreq_slot;
    for (;;) {
        for (uint32_t i = 0; i < MYOS_KREQ_SLOTS; ++i) {
            uint32_t expect = 0;
            if (__atomic_compare_exchange_n(&sh->kreq[i].busy, &expect, 1u, 0,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                /* v643: request/ack survive the claim - the per-slot sequence
                   must stay monotonic so a stale broker job from an earlier
                   (timed-out) transaction on this slot can never match a new
                   transaction's seq.  Only op/args/results are cleared. */
                memset((void*)&sh->kreq[i].op, 0,
                       sizeof(MyKernelReqSlot) - offsetof(MyKernelReqSlot, op));
                g_child_kreq_slot = &sh->kreq[i];
                g_child_kreq_slot_idx = i;
                return g_child_kreq_slot;
            }
        }
        struct timespec ts = { 0, 1000000 };
        nanosleep(&ts, NULL);
    }
}

static void child_kq_release(void)
{
    MyKernelReqSlot* kq = g_child_kreq_slot;
    g_child_kreq_slot = NULL;
    if (kq) __atomic_store_n(&kq->busy, 0u, __ATOMIC_RELEASE);
}

static DWORD child_kernel_submit(ChildIpcContext* ipc, uint32_t op, int timeout_ms)
{
    if (!ipc || ipc->fd < 0 || !ipc->shared) return 0;
    MyProcessIpcShared* sh = ipc->shared;
    MyKernelReqSlot* kq = child_kq(sh);
    uint32_t seq = kq->request + 1u;
    if (!seq) seq = 1u;
    sh->kernel_enabled = 1;
    kq->request = seq;
    kq->ack = 0;
    kq->op = op;
    g_child_kreq_last_ok = 0;
    g_child_kreq_last_error = 0;
    child_kreq_clear_last_payload();
    kq->result = 0;
    snprintf(sh->kernel_status, sizeof(sh->kernel_status), "child KREQ op=%u seq=%u", op, seq);

    MyProcessIpcMessage m;
    memset(&m, 0, sizeof(m));
    m.magic = MYOS_IPC_MAGIC;
    m.version = MYOS_IPC_VERSION;
    m.opcode = MYOS_IPC_OP_KERNEL_REQUEST;
    m.my_pid = ipc->myPid;
    m.child_pid = (uint32_t)getpid();
    m.value = op | (g_child_kreq_slot_idx << 16);
    snprintf(m.text, sizeof(m.text), "kernel syscall-lite op=%u seq=%u", op, seq);
    if (send(ipc->fd, &m, sizeof(m), 0) != (ssize_t)sizeof(m)) {
        g_child_kreq_last_ok = 0;
        g_child_kreq_last_error = 1u; /* ERROR_INVALID_FUNCTION */
        child_kreq_clear_last_payload();
        child_kq_release();
        return 0;
    }

    int elapsed = 0;
    for (;;) {
        child_ipc_drain(ipc);
        if (__atomic_load_n(&kq->ack, __ATOMIC_ACQUIRE) == seq) {
            DWORD r = kq->result;
            g_child_kreq_last_ok = kq->ok;
            g_child_kreq_last_error = kq->error;
            child_kreq_snapshot_payload(kq);
            child_kq_release();
            return r;
        }
        if (timeout_ms >= 0 && elapsed > timeout_ms) break;

        struct pollfd pfd;
        pfd.fd = ipc->fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int r = poll(&pfd, 1, 50);
        if (r > 0) child_ipc_drain(ipc);
        if (__atomic_load_n(&kq->ack, __ATOMIC_ACQUIRE) == seq) {
            DWORD rr = kq->result;
            g_child_kreq_last_ok = kq->ok;
            g_child_kreq_last_error = kq->error;
            child_kreq_snapshot_payload(kq);
            child_kq_release();
            return rr;
        }
        if (timeout_ms >= 0) elapsed += 50;
    }
    child_ipc_drain(ipc);
    {
        uint32_t got = (__atomic_load_n(&kq->ack, __ATOMIC_ACQUIRE) == seq) ? 1u : 0u;
        DWORD lastR = got ? kq->result : 0;
        g_child_kreq_last_ok = got ? kq->ok : 0u;
        g_child_kreq_last_error = got ? kq->error : 1460u;
        if (got) child_kreq_snapshot_payload(kq);
        else child_kreq_clear_last_payload();
        child_kq_release(); /* timeout path must not leak the lane */
        return lastR;
    }
}

static int child_kernel_wait_ack_budget(DWORD dwMilliseconds)
{
    if (dwMilliseconds == INFINITE) return -1;
    if (dwMilliseconds > 0x7ffff000u) return 0x7fffffff;
    return (int)dwMilliseconds + 1000;
}

static HANDLE myos_v933_legacy_CreateEventA(LPSECURITY_ATTRIBUTES lpEventAttributes, BOOL bManualReset, BOOL bInitialState, LPCSTR lpName)
{
    ChildIpcContext* ipc = g_GuiIpcRuntime;
    if (!ipc || !ipc->shared) return 0;
    MyProcessIpcShared* sh = ipc->shared;
    child_kq(sh)->flags = 0;
    if (lpEventAttributes && lpEventAttributes->bInheritHandle) child_kq(sh)->flags |= MYOS_KFLAG_INHERIT;
    if (bManualReset) child_kq(sh)->flags |= MYOS_KFLAG_MANUAL_RESET;
    if (bInitialState) child_kq(sh)->flags |= MYOS_KFLAG_INITIAL_STATE;
    child_kq(sh)->access = EVENT_ALL_ACCESS;
    snprintf(child_kq(sh)->name, sizeof(child_kq(sh)->name), "%s", lpName && lpName[0] ? lpName : "");
    return (HANDLE)child_kernel_submit(ipc, MYOS_KOP_CREATE_EVENT, 1200);
}

static HANDLE OpenEventA(DWORD dwDesiredAccess, BOOL bInheritHandle, LPCSTR lpName)
{
    ChildIpcContext* ipc = g_GuiIpcRuntime;
    if (!ipc || !ipc->shared) return 0;
    MyProcessIpcShared* sh = ipc->shared;
    child_kq(sh)->flags = bInheritHandle ? MYOS_KFLAG_INHERIT : 0;
    child_kq(sh)->access = dwDesiredAccess ? dwDesiredAccess : EVENT_ALL_ACCESS;
    snprintf(child_kq(sh)->name, sizeof(child_kq(sh)->name), "%s", lpName && lpName[0] ? lpName : "");
    return (HANDLE)child_kernel_submit(ipc, MYOS_KOP_OPEN_EVENT, 1200);
}

static BOOL SetEvent(HANDLE hEvent)
{
    ChildIpcContext* ipc = g_GuiIpcRuntime;
    if (!ipc || !ipc->shared) return FALSE;
    child_kq(ipc->shared)->handle = hEvent;
    (void)child_kernel_submit(ipc, MYOS_KOP_SET_EVENT, 1200);
    return g_child_kreq_last_ok ? TRUE : FALSE;
}

static BOOL ResetEvent(HANDLE hEvent)
{
    ChildIpcContext* ipc = g_GuiIpcRuntime;
    if (!ipc || !ipc->shared) return FALSE;
    child_kq(ipc->shared)->handle = hEvent;
    (void)child_kernel_submit(ipc, MYOS_KOP_RESET_EVENT, 1200);
    return g_child_kreq_last_ok ? TRUE : FALSE;
}

static DWORD WaitForSingleObject(HANDLE hHandle, DWORD dwMilliseconds)
{
    ChildIpcContext* ipc = g_GuiIpcRuntime;
    if (!ipc || !ipc->shared) return WAIT_FAILED;
    child_kq(ipc->shared)->handle = hHandle;
    child_kq(ipc->shared)->timeout = dwMilliseconds;
    DWORD r = child_kernel_submit(ipc, MYOS_KOP_WAIT_ONE, child_kernel_wait_ack_budget(dwMilliseconds));
    return g_child_kreq_last_ok ? r : WAIT_FAILED;
}

static DWORD WaitForMultipleObjects(DWORD nCount, const HANDLE* lpHandles, BOOL bWaitAll, DWORD dwMilliseconds)
{
    ChildIpcContext* ipc = g_GuiIpcRuntime;
    if (!ipc || !ipc->shared || !lpHandles || nCount == 0) return WAIT_FAILED;
    if (nCount > MYOS_KREQ_MAX_HANDLES || nCount > MAXIMUM_WAIT_OBJECTS) return WAIT_FAILED;
    child_kq(ipc->shared)->count = nCount;
    child_kq(ipc->shared)->wait_all = bWaitAll ? 1u : 0u;
    child_kq(ipc->shared)->timeout = dwMilliseconds;
    for (DWORD i = 0; i < nCount; ++i) child_kq(ipc->shared)->handles[i] = lpHandles[i];
    DWORD r = child_kernel_submit(ipc, MYOS_KOP_WAIT_MANY, child_kernel_wait_ack_budget(dwMilliseconds));
    return g_child_kreq_last_ok ? r : WAIT_FAILED;
}

static BOOL myos_v933_legacy_CloseHandle(HANDLE hObject)
{
    ChildIpcContext* ipc = g_GuiIpcRuntime;
    if (!ipc || !ipc->shared) return FALSE;
    child_kq(ipc->shared)->handle = hObject;
    (void)child_kernel_submit(ipc, MYOS_KOP_CLOSE_HANDLE, 1200);
    return g_child_kreq_last_ok ? TRUE : FALSE;
}

static HANDLE GetCurrentProcess(void)
{
    return (HANDLE)0xffffffffu;
}

static BOOL myos_v933_legacy_DuplicateHandle(HANDLE hSourceProcessHandle, HANDLE hSourceHandle, HANDLE hTargetProcessHandle,
                            HANDLE* lpTargetHandle, DWORD dwDesiredAccess, BOOL bInheritHandle, DWORD dwOptions)
{
    (void)hSourceProcessHandle;
    (void)hTargetProcessHandle;
    ChildIpcContext* ipc = g_GuiIpcRuntime;
    if (lpTargetHandle) *lpTargetHandle = 0;
    if (!ipc || !ipc->shared || !lpTargetHandle || !hSourceHandle) return FALSE;
    MyProcessIpcShared* sh = ipc->shared;
    child_kq(sh)->handle = hSourceHandle;
    child_kq(sh)->access = dwDesiredAccess;
    child_kq(sh)->flags = bInheritHandle ? MYOS_KFLAG_INHERIT : 0;
    child_kq(sh)->options = dwOptions ? dwOptions : DUPLICATE_SAME_ACCESS;
    DWORD r = child_kernel_submit(ipc, MYOS_KOP_DUPLICATE_HANDLE, 1200);
    if (!g_child_kreq_last_ok || !r) return FALSE;
    *lpTargetHandle = (HANDLE)r;
    return TRUE;
}


#define CHILD_MAX_MAPPED_SECTIONS 16

typedef struct ChildMappedSection {
    int valid;
    HANDLE hMap;
    DWORD viewCookie;
    LPVOID ptr;
    DWORD mapSize;
    DWORD access;
    char shmName[MYOS_IPC_IMAGE_MAX];
} ChildMappedSection;

static ChildMappedSection g_ChildSectionViews[CHILD_MAX_MAPPED_SECTIONS];

static HANDLE myos_v933_legacy_CreateFileMappingA(HANDLE hFile, LPSECURITY_ATTRIBUTES lpFileMappingAttributes,
                                 DWORD flProtect, DWORD dwMaximumSizeHigh, DWORD dwMaximumSizeLow, LPCSTR lpName)
{
    (void)hFile; (void)dwMaximumSizeHigh;
    ChildIpcContext* ipc = g_GuiIpcRuntime;
    if (!ipc || !ipc->shared) return 0;
    MyProcessIpcShared* sh = ipc->shared;
    child_kq(sh)->flags = (lpFileMappingAttributes && lpFileMappingAttributes->bInheritHandle) ? MYOS_KFLAG_INHERIT : 0;
    child_kq(sh)->access = FILE_MAP_ALL_ACCESS;
    child_kq(sh)->options = flProtect ? flProtect : PAGE_READWRITE;
    child_kq(sh)->size = dwMaximumSizeLow ? dwMaximumSizeLow : 4096u;
    child_kq(sh)->offset_low = child_kq(sh)->offset_high = 0;
    child_kq(sh)->map_size = 0;
    child_kq(sh)->view_cookie = 0;
    child_kq(sh)->map_name[0] = 0;
    snprintf(child_kq(sh)->name, sizeof(child_kq(sh)->name), "%s", lpName && lpName[0] ? lpName : "");
    return (HANDLE)child_kernel_submit(ipc, MYOS_KOP_CREATE_FILE_MAPPING, 1200);
}

static HANDLE myos_v933_legacy_OpenFileMappingA(DWORD dwDesiredAccess, BOOL bInheritHandle, LPCSTR lpName)
{
    ChildIpcContext* ipc = g_GuiIpcRuntime;
    if (!ipc || !ipc->shared) return 0;
    MyProcessIpcShared* sh = ipc->shared;
    child_kq(sh)->flags = bInheritHandle ? MYOS_KFLAG_INHERIT : 0;
    child_kq(sh)->access = dwDesiredAccess ? dwDesiredAccess : FILE_MAP_ALL_ACCESS;
    child_kq(sh)->size = 0;
    child_kq(sh)->offset_low = child_kq(sh)->offset_high = 0;
    child_kq(sh)->map_size = 0;
    child_kq(sh)->view_cookie = 0;
    child_kq(sh)->map_name[0] = 0;
    snprintf(child_kq(sh)->name, sizeof(child_kq(sh)->name), "%s", lpName && lpName[0] ? lpName : "");
    return (HANDLE)child_kernel_submit(ipc, MYOS_KOP_OPEN_FILE_MAPPING, 1200);
}

static void child_kernel_release_view_cookie(ChildIpcContext* ipc, DWORD viewCookie)
{
    if (!ipc || !ipc->shared || !viewCookie) return;
    MyProcessIpcShared* sh = ipc->shared;
    child_kq(sh)->handle = 0;
    child_kq(sh)->view_cookie = viewCookie;
    (void)child_kernel_submit(ipc, MYOS_KOP_UNMAP_VIEW_OF_FILE, 1200);
}

static LPVOID myos_v933_legacy_MapViewOfFile(HANDLE hFileMappingObject, DWORD dwDesiredAccess,
                            DWORD dwFileOffsetHigh, DWORD dwFileOffsetLow, DWORD dwNumberOfBytesToMap)
{
    ChildIpcContext* ipc = g_GuiIpcRuntime;
    if (!ipc || !ipc->shared || !hFileMappingObject) return NULL;
    if (dwFileOffsetHigh || dwFileOffsetLow) return NULL; /* OOP mmap offset support remains a later child-path extension. */
    MyProcessIpcShared* sh = ipc->shared;
    child_kq(sh)->handle = hFileMappingObject;
    child_kq(sh)->access = dwDesiredAccess ? dwDesiredAccess : FILE_MAP_READ;
    child_kq(sh)->offset_high = dwFileOffsetHigh;
    child_kq(sh)->offset_low = dwFileOffsetLow;
    child_kq(sh)->size = dwNumberOfBytesToMap;
    child_kq(sh)->map_size = 0;
    child_kq(sh)->view_cookie = 0;
    child_kq(sh)->map_name[0] = 0;
    DWORD r = child_kernel_submit(ipc, MYOS_KOP_MAP_VIEW_OF_FILE, 1200);
    DWORD viewCookie = g_child_kreq_last_view_cookie;
    DWORD mapSize = g_child_kreq_last_map_size;
    char mapName[MYOS_IPC_IMAGE_MAX];
    snprintf(mapName, sizeof(mapName), "%s", g_child_kreq_last_map_name);
    if (!g_child_kreq_last_ok || !r || !mapName[0] || !mapSize || !viewCookie) return NULL;

    int wantWrite = (dwDesiredAccess & FILE_MAP_WRITE) ? 1 : 0;
    int openFlags = wantWrite ? O_RDWR : O_RDONLY;
    int fd = shm_open(mapName, openFlags, 0);
    if (fd < 0 && !wantWrite) {
        /* Some old PoC sections were created/read back with O_RDWR-only assumptions.
           Prefer read-only for probes, but tolerate older backing objects. */
        fd = shm_open(mapName, O_RDWR, 0);
    }
    if (fd < 0) {
        snprintf(sh->kernel_status, sizeof(sh->kernel_status),
                 "shm_open %.24s %s errno=%d",
                 mapName, wantWrite ? "RW" : "RO", errno);
        child_kernel_release_view_cookie(ipc, viewCookie);
        return NULL;
    }
    int prot = PROT_READ;
    if (wantWrite) prot |= PROT_WRITE;
    LPVOID p = mmap(NULL, mapSize, prot, MAP_SHARED, fd, 0);
    int savedErrno = errno;
    close(fd);
    if (p == MAP_FAILED) {
        snprintf(sh->kernel_status, sizeof(sh->kernel_status),
                 "mmap %.24s bytes=%u prot=0x%x errno=%d",
                 mapName, (unsigned)mapSize, prot, savedErrno);
        child_kernel_release_view_cookie(ipc, viewCookie);
        return NULL;
    }

    for (int i = 0; i < CHILD_MAX_MAPPED_SECTIONS; ++i) {
        if (!g_ChildSectionViews[i].valid) {
            g_ChildSectionViews[i].valid = 1;
            g_ChildSectionViews[i].hMap = hFileMappingObject;
            g_ChildSectionViews[i].viewCookie = viewCookie;
            g_ChildSectionViews[i].ptr = p;
            g_ChildSectionViews[i].mapSize = mapSize;
            g_ChildSectionViews[i].access = dwDesiredAccess;
            snprintf(g_ChildSectionViews[i].shmName, sizeof(g_ChildSectionViews[i].shmName), "%s", mapName);
            return p;
        }
    }
    munmap(p, mapSize);
    child_kernel_release_view_cookie(ipc, viewCookie);
    return NULL;
}

static BOOL myos_v933_legacy_UnmapViewOfFile(LPCVOID lpBaseAddress)
{
    ChildIpcContext* ipc = g_GuiIpcRuntime;
    if (!ipc || !ipc->shared || !lpBaseAddress) return FALSE;
    for (int i = 0; i < CHILD_MAX_MAPPED_SECTIONS; ++i) {
        ChildMappedSection* v = &g_ChildSectionViews[i];
        if (v->valid && v->ptr == lpBaseAddress) {
            if (v->mapSize) msync(v->ptr, v->mapSize, MS_SYNC);
            munmap(v->ptr, v->mapSize);
            child_kq(ipc->shared)->handle = v->hMap; /* debug/fallback only */
            child_kq(ipc->shared)->view_cookie = v->viewCookie;
            (void)child_kernel_submit(ipc, MYOS_KOP_UNMAP_VIEW_OF_FILE, 1200);
            memset(v, 0, sizeof(*v));
            return TRUE;
        }
    }
    return FALSE;
}

static BOOL myos_v933_legacy_FlushViewOfFile(LPCVOID lpBaseAddress, DWORD dwNumberOfBytesToFlush)
{
    if (!lpBaseAddress) return FALSE;
    for (int i = 0; i < CHILD_MAX_MAPPED_SECTIONS; ++i) {
        ChildMappedSection* v = &g_ChildSectionViews[i];
        if (v->valid && v->ptr == lpBaseAddress) {
            size_t n = dwNumberOfBytesToFlush ? (size_t)dwNumberOfBytesToFlush : (size_t)v->mapSize;
            if (n > v->mapSize) n = v->mapSize;
            return msync(v->ptr, n, MS_SYNC) == 0 ? TRUE : FALSE;
        }
    }
    return FALSE;
}

/* v934: AppHost keeps using its IPC bridge.  The canonical public SDK
 * implementation lives in libkernel32 and is intentionally not duplicated
 * in this executable. */
#define CreateEventA       myos_v933_legacy_CreateEventA
#define CloseHandle        myos_v933_legacy_CloseHandle
#define DuplicateHandle    myos_v933_legacy_DuplicateHandle
#define CreateFileMappingA myos_v933_legacy_CreateFileMappingA
#define OpenFileMappingA   myos_v933_legacy_OpenFileMappingA
#define MapViewOfFile      myos_v933_legacy_MapViewOfFile
#define UnmapViewOfFile    myos_v933_legacy_UnmapViewOfFile
#define FlushViewOfFile    myos_v933_legacy_FlushViewOfFile

/* v643 multi-slot proof workers: per-thread named-event roundtrips over the
   kernel bridge, fully concurrent.  24 rounds x 2 threads = 48 expected. */
static int32_t g_v643_par_ok;
static int32_t g_v643_stage[6]; /* ev,set,wait1,reset,wait0,close */
static void* child_kreq_parallel_worker(void* arg)
{
    int id = *(int*)arg;
    char name[64];
    for (int i = 0; i < 24; ++i) {
        snprintf(name, sizeof(name), "Local\\myos.v643.par.t%d.r%d", id, i);
        HANDLE ev = CreateEventA(NULL, TRUE, FALSE, name);
        if (!ev) continue;
        __atomic_add_fetch(&g_v643_stage[0], 1, __ATOMIC_SEQ_CST);
        BOOL s1 = SetEvent(ev);                                if (s1) __atomic_add_fetch(&g_v643_stage[1], 1, __ATOMIC_SEQ_CST);
        BOOL s2 = s1 && WaitForSingleObject(ev, 1000) == WAIT_OBJECT_0; if (s2) __atomic_add_fetch(&g_v643_stage[2], 1, __ATOMIC_SEQ_CST);
        BOOL s3 = s2 && ResetEvent(ev);                        if (s3) __atomic_add_fetch(&g_v643_stage[3], 1, __ATOMIC_SEQ_CST);
        BOOL s4 = s3 && WaitForSingleObject(ev, 0) == WAIT_TIMEOUT; if (s4) __atomic_add_fetch(&g_v643_stage[4], 1, __ATOMIC_SEQ_CST);
        BOOL s5 = CloseHandle(ev) != 0;                        if (s5) __atomic_add_fetch(&g_v643_stage[5], 1, __ATOMIC_SEQ_CST);
        if (s4 && s5) __atomic_add_fetch(&g_v643_par_ok, 1, __ATOMIC_SEQ_CST);
    }
    return NULL;
}

static void child_kernel_bridge_selftest(ChildIpcContext* ipc)
{

    const char* name = "Local\\myos.v69.child.kernelbridge";
    HANDLE ev = CreateEventA(NULL, TRUE, FALSE, name);
    if (ev) {
        BOOL setOk = SetEvent(ev);
        DWORD wr = WaitForSingleObject(ev, 0);
        HANDLE ev2 = OpenEventA(SYNCHRONIZE, FALSE, name);
        HANDLE handles[2];
        handles[0] = ev;
        handles[1] = ev2 ? ev2 : ev;
        DWORD wm = WaitForMultipleObjects(ev2 ? 2u : 1u, handles, FALSE, 0);
        BOOL resetOk = ResetEvent(ev);
        BOOL close2 = ev2 ? CloseHandle(ev2) : TRUE;
        BOOL close1 = CloseHandle(ev);
        BOOL sectionOk = FALSE;
        HANDLE hm = CreateFileMappingA((HANDLE)0xffffffffu, NULL, PAGE_READWRITE, 0, 64, "Local\\myos.v645.child.mapview");
        if (hm) {
            unsigned char* p = (unsigned char*)MapViewOfFile(hm, FILE_MAP_WRITE, 0, 0, 64);
            if (p) {
                p[0] = 0x41u;
                BOOL closeMap = CloseHandle(hm);
                sectionOk = closeMap && p[0] == 0x41u && UnmapViewOfFile(p);
                hm = 0;
            }
            if (hm) CloseHandle(hm);
        }
        /* v643: the multi-slot proof - two child threads drive the kernel
           bridge CONCURRENTLY, each transaction owning its own slot.  Before
           v643 this interleaving corrupted the single lane's args/seq pairing
           by construction. */
        g_v643_par_ok = 0;
        memset((void*)g_v643_stage, 0, sizeof(g_v643_stage));
        pthread_t parA, parB;
        int idA = 0, idB = 1;
        int spawnedA = pthread_create(&parA, NULL, child_kreq_parallel_worker, &idA) == 0;
        int spawnedB = pthread_create(&parB, NULL, child_kreq_parallel_worker, &idB) == 0;
        if (spawnedA) pthread_join(parA, NULL);
        if (spawnedB) pthread_join(parB, NULL);
        unsigned parOk = (unsigned)__atomic_load_n(&g_v643_par_ok, __ATOMIC_SEQ_CST);
        snprintf(ipc->shared->kernel_status, sizeof(ipc->shared->kernel_status),
                 "v70 kbridge ser=%u sec=%u par=%u/48%s st=%d/%d/%d/%d/%d/%d",
                 (setOk && wr == WAIT_OBJECT_0 && resetOk && close1 && close2 && (!ev2 || wm <= 1u)) ? 1u : 0u,
                 sectionOk ? 1u : 0u,
                 parOk, (spawnedA && spawnedB && parOk == 48u) ? " OK" : " FAIL",
                 g_v643_stage[0], g_v643_stage[1], g_v643_stage[2], g_v643_stage[3], g_v643_stage[4], g_v643_stage[5]);
    } else {
        snprintf(ipc->shared->kernel_status, sizeof(ipc->shared->kernel_status),
                 "v70 kbridge CreateEvent failed err=%u", g_child_kreq_last_error);
    }
}

static ATOM RegisterClassExA(const WNDCLASSEXA* wc)
{
    gui_runtime_touch("RegisterClassExA");
    if (!g_GuiIpcRuntime || !wc || !wc->lpszClassName || !wc->lpszClassName[0]) return 0;
    snprintf(g_GuiIpcClassName, sizeof(g_GuiIpcClassName), "%s", wc->lpszClassName);
    g_GuiIpcWndProc = wc->lpfnWndProc;
    g_GuiIpcClassStyle = wc->style;
    if (g_GuiIpcRuntime->shared) {
        g_GuiIpcRuntime->shared->gui_register_class_calls++;
        g_GuiIpcRuntime->shared->gui_class_style = g_GuiIpcClassStyle;
        snprintf(g_GuiIpcRuntime->shared->gui_class, sizeof(g_GuiIpcRuntime->shared->gui_class), "%s", g_GuiIpcClassName);
    }
    return 0x61u;
}

static HWND CreateWindowExA(DWORD dwExStyle,
                            const char* lpClassName,
                            const char* lpWindowName,
                            DWORD dwStyle,
                            int x, int y, int w, int h,
                            HWND hWndParent,
                            void* hMenu,
                            void* hInstance,
                            void* lpParam)
{
    (void)dwExStyle; (void)dwStyle; (void)hWndParent; (void)hMenu; (void)hInstance; (void)lpParam;
    gui_runtime_touch("CreateWindowExA");
    ChildIpcContext* ipc = g_GuiIpcRuntime;
    if (!ipc || !ipc->shared) return 0;
    const char* cls = (lpClassName && lpClassName[0]) ? lpClassName : g_GuiIpcClassName;
    const char* title = (lpWindowName && lpWindowName[0]) ? lpWindowName : "IPC GUI Child";

    if (dwStyle & WS_CHILD) {
        uint32_t slot = ipc->shared->child_hwnd_request % MYOS_IPC_MAX_CHILD_CONTROLS;
        ipc->shared->child_hwnd_request++;
        ipc->shared->child_hwnd_ack = 0;
        ipc->shared->child_hwnd_parent = hWndParent;
        ipc->shared->child_hwnd_last_id = (uint32_t)(uintptr_t)hMenu;
        ipc->shared->child_hwnd_x[0] = x;
        ipc->shared->child_hwnd_y[0] = y;
        ipc->shared->child_hwnd_w[0] = w;
        ipc->shared->child_hwnd_h[0] = h;
        ipc->shared->child_hwnd_ids[slot] = (uint32_t)(uintptr_t)hMenu;
        ipc->shared->child_hwnd_style[0] = (uint32_t)dwStyle;
        ipc->shared->child_hwnd_ex_style[0] = (uint32_t)dwExStyle;
        ipc->shared->child_hwnd_style[slot] = (uint32_t)dwStyle;
        ipc->shared->child_hwnd_ex_style[slot] = (uint32_t)dwExStyle;
        ipc->shared->child_hwnd_x[slot] = x;
        ipc->shared->child_hwnd_y[slot] = y;
        ipc->shared->child_hwnd_w[slot] = w;
        ipc->shared->child_hwnd_h[slot] = h;
        snprintf(ipc->shared->child_hwnd_class[0], sizeof(ipc->shared->child_hwnd_class[0]), "%s", cls);
        snprintf(ipc->shared->child_hwnd_text[0], sizeof(ipc->shared->child_hwnd_text[0]), "%s", title);
        snprintf(ipc->shared->child_hwnd_class[slot], sizeof(ipc->shared->child_hwnd_class[slot]), "%s", cls);
        snprintf(ipc->shared->child_hwnd_text[slot], sizeof(ipc->shared->child_hwnd_text[slot]), "%s", title);
        snprintf(ipc->shared->child_hwnd_status, sizeof(ipc->shared->child_hwnd_status), "request child hwnd class=%.160s id=%u", cls, (unsigned)(uintptr_t)hMenu);
        MyProcessIpcMessage m;
        memset(&m, 0, sizeof(m));
        m.magic = MYOS_IPC_MAGIC;
        m.version = MYOS_IPC_VERSION;
        m.opcode = MYOS_IPC_OP_CREATE_CHILD_WINDOW;
        m.my_pid = ipc->myPid;
        m.child_pid = (uint32_t)getpid();
        m.value = (uint32_t)(uintptr_t)hMenu;
        m.hwnd = hWndParent;
        m.wparam = ((uint64_t)dwExStyle << 32) | (uint64_t)dwStyle;
        m.lparam = (uint64_t)(uintptr_t)hMenu;
        snprintf(m.text, sizeof(m.text), "CreateWindowExA child %.220s", cls);
        (void)send(ipc->fd, &m, sizeof(m), 0);
        return (HWND)child_wait_for_child_window_ack(ipc, 1200);
    }

    ipc->window_ack_hwnd = 0;
    ipc->shared->gui_create_window_calls++;
    ipc->shared->gui_request++;
    ipc->shared->gui_ack = 0;
    ipc->shared->gui_hwnd = 0;
    ipc->shared->gui_window_index = 0;
    ipc->shared->gui_initial_ready = 0;
    ipc->shared->gui_initial_ready_hwnd = 0;
    ipc->shared->gui_x = (uint32_t)x;
    ipc->shared->gui_y = (uint32_t)y;
    ipc->shared->gui_w = (uint32_t)w;
    ipc->shared->gui_h = (uint32_t)h;
    snprintf(ipc->shared->gui_class, sizeof(ipc->shared->gui_class), "%s", cls);
    snprintf(ipc->shared->gui_title, sizeof(ipc->shared->gui_title), "%s", title);
    ipc->shared->gui_class_style = g_GuiIpcClassStyle;
    snprintf(ipc->shared->status, sizeof(ipc->shared->status), "%s", "runtime-CreateWindowExA");
    MyProcessIpcMessage m;
    memset(&m, 0, sizeof(m));
    m.magic = MYOS_IPC_MAGIC;
    m.version = MYOS_IPC_VERSION;
    m.opcode = MYOS_IPC_OP_CREATE_WINDOW;
    m.my_pid = ipc->myPid;
    m.child_pid = (uint32_t)getpid();
    m.value = 1;
    m.hwnd = hWndParent; /* v172: owner for top-level windows; WS_CHILD uses child lane above. */
    m.wparam = ((uint64_t)dwExStyle << 32) | (uint64_t)dwStyle;
    snprintf(m.text, sizeof(m.text), "%s", title);
    (void)send(ipc->fd, &m, sizeof(m), 0);
    return (HWND)child_wait_for_window_ack(ipc, 1200);
}

typedef struct ChildCreateWindowExBatchItem {
    DWORD ex_style;
    const char* class_name;
    const char* title;
    DWORD style;
    int x;
    int y;
    int w;
    int h;
    HWND parent;
    void* menu;
} ChildCreateWindowExBatchItem;

static UINT CreateChildWindowsBatchA(ChildIpcContext* ipc,
                                     const ChildCreateWindowExBatchItem* items,
                                     HWND* out_hwnds,
                                     UINT count,
                                     const char* reason)
{
    if (!ipc || !ipc->shared || !items || !out_hwnds || !count) return 0;
    for (UINT i = 0; i < count; ++i) out_hwnds[i] = 0;
    if (count > MYOS_IPC_MAX_CHILD_CONTROLS) {
        UINT made = 0;
        for (UINT i = 0; i < count; ++i) {
            out_hwnds[i] = CreateWindowExA(items[i].ex_style, items[i].class_name, items[i].title,
                                           items[i].style, items[i].x, items[i].y, items[i].w, items[i].h,
                                           items[i].parent, items[i].menu, NULL, NULL);
            if (out_hwnds[i]) made++;
        }
        return made;
    }
    HWND parent = items[0].parent;
    for (UINT i = 0; i < count; ++i) {
        if (!(items[i].style & WS_CHILD) || items[i].parent != parent) {
            UINT made = 0;
            for (UINT j = 0; j < count; ++j) {
                out_hwnds[j] = CreateWindowExA(items[j].ex_style, items[j].class_name, items[j].title,
                                               items[j].style, items[j].x, items[j].y, items[j].w, items[j].h,
                                               items[j].parent, items[j].menu, NULL, NULL);
                if (out_hwnds[j]) made++;
            }
            return made;
        }
    }

    ipc->shared->child_hwnd_ack = 0;
    ipc->shared->child_hwnd_parent = parent;
    ipc->shared->child_hwnd_count = count;
    ipc->shared->child_hwnd_last = 0;
    ipc->shared->child_hwnd_last_id = 0;
    ipc->shared->child_hwnd_request += count;
    for (UINT i = 0; i < count; ++i) {
        const char* cls = (items[i].class_name && items[i].class_name[0]) ? items[i].class_name : "BUTTON";
        const char* title = (items[i].title && items[i].title[0]) ? items[i].title : "";
        ipc->shared->child_hwnd_ids[i] = (uint32_t)(uintptr_t)items[i].menu;
        ipc->shared->child_hwnd_hwnds[i] = 0;
        ipc->shared->child_hwnd_style[i] = (uint32_t)items[i].style;
        ipc->shared->child_hwnd_ex_style[i] = (uint32_t)items[i].ex_style;
        ipc->shared->child_hwnd_x[i] = items[i].x;
        ipc->shared->child_hwnd_y[i] = items[i].y;
        ipc->shared->child_hwnd_w[i] = items[i].w;
        ipc->shared->child_hwnd_h[i] = items[i].h;
        snprintf(ipc->shared->child_hwnd_class[i], sizeof(ipc->shared->child_hwnd_class[i]), "%s", cls);
        snprintf(ipc->shared->child_hwnd_text[i], sizeof(ipc->shared->child_hwnd_text[i]), "%s", title);
    }
    snprintf(ipc->shared->child_hwnd_status, sizeof(ipc->shared->child_hwnd_status),
             "batch request child hwnds count=%u%s%s", (unsigned)count,
             reason && reason[0] ? " " : "", reason && reason[0] ? reason : "");

    MyProcessIpcMessage m;
    memset(&m, 0, sizeof(m));
    m.magic = MYOS_IPC_MAGIC;
    m.version = MYOS_IPC_VERSION;
    m.opcode = MYOS_IPC_OP_CREATE_CHILD_WINDOW_BATCH;
    m.my_pid = ipc->myPid;
    m.child_pid = (uint32_t)getpid();
    m.value = count;
    m.hwnd = parent;
    snprintf(m.text, sizeof(m.text), "CreateWindowExA child batch %u", (unsigned)count);
    (void)send(ipc->fd, &m, sizeof(m), 0);

    if (!child_wait_for_child_window_batch_ack(ipc, count, 1200)) return 0;
    UINT made = 0;
    for (UINT i = 0; i < count; ++i) {
        out_hwnds[i] = (HWND)ipc->shared->child_hwnd_hwnds[i];
        if (out_hwnds[i]) made++;
    }
    return made;
}

static BOOL PostMessageA(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    gui_runtime_touch("PostMessageA");
    if (!g_GuiIpcRuntime || !hWnd) return FALSE;
    child_post_message(g_GuiIpcRuntime, hWnd, Msg, wParam, (uint64_t)lParam, "runtime PostMessageA");
    return TRUE;
}

static BOOL GetMessageA(MSG* lpMsg, HWND hWnd, UINT wMsgFilterMin, UINT wMsgFilterMax)
{
    (void)hWnd; (void)wMsgFilterMin; (void)wMsgFilterMax;
    gui_runtime_touch("GetMessageA");
    if (!g_GuiIpcRuntime || !lpMsg) return FALSE;
    if (g_GuiIpcRuntime->shared) g_GuiIpcRuntime->shared->gui_get_message_calls++;
    ChildIpcMessage cm;
    if (!child_get_message(g_GuiIpcRuntime, &cm, 100)) return FALSE;
    lpMsg->hwnd = cm.hwnd;
    lpMsg->message = cm.msg;
    lpMsg->wParam = cm.wparam;
    lpMsg->lParam = (LPARAM)cm.lparam;
    lpMsg->time = (DWORD)time(NULL);
    return TRUE;
}

static LRESULT DispatchMessageA(const MSG* lpMsg)
{
    gui_runtime_touch("DispatchMessageA");
    if (!g_GuiIpcRuntime || !lpMsg) return 0;
    if (g_GuiIpcRuntime->shared) g_GuiIpcRuntime->shared->gui_dispatch_message_calls++;
    ChildIpcMessage cm;
    cm.hwnd = lpMsg->hwnd;
    cm.msg = lpMsg->message;
    cm.wparam = lpMsg->wParam;
    cm.lparam = (uint64_t)lpMsg->lParam;
    if (g_GuiIpcWndProc)
        g_GuiIpcWndProc(lpMsg->hwnd, lpMsg->message, lpMsg->wParam, lpMsg->lParam);
    return child_dispatch_message(g_GuiIpcRuntime, &cm);
}

static void child_gdi_compact_without_hwnd(ChildIpcContext* ipc, uint32_t hwnd);

static BOOL __attribute__((unused)) DestroyWindow(HWND hWnd)
{
    gui_runtime_touch("DestroyWindow");
    if (!g_GuiIpcRuntime || !hWnd || g_GuiIpcRuntime->fd < 0) return FALSE;
    child_gdi_compact_without_hwnd(g_GuiIpcRuntime, (uint32_t)hWnd);
    MyProcessIpcMessage m;
    memset(&m, 0, sizeof(m));
    m.magic = MYOS_IPC_MAGIC;
    m.version = MYOS_IPC_VERSION;
    m.opcode = MYOS_IPC_OP_DESTROY_WINDOW;
    m.my_pid = g_GuiIpcRuntime->myPid;
    m.child_pid = (uint32_t)getpid();
    m.value = hWnd;
    m.hwnd = hWnd;
    m.msg = WM_CLOSE;
    snprintf(m.text, sizeof(m.text), "%s", "runtime DestroyWindow request");
    if (g_GuiIpcRuntime->shared) {
        g_GuiIpcRuntime->shared->gui_destroy_window_calls++;
        g_GuiIpcRuntime->shared->gui_destroy_request++;
        g_GuiIpcRuntime->shared->gui_last_hwnd = hWnd;
        g_GuiIpcRuntime->shared->gui_last_msg = WM_CLOSE;
        snprintf(g_GuiIpcRuntime->shared->gui_runtime_status, sizeof(g_GuiIpcRuntime->shared->gui_runtime_status), "%s", "DestroyWindow requested");
    }
    return send(g_GuiIpcRuntime->fd, &m, sizeof(m), 0) == (ssize_t)sizeof(m) ? TRUE : FALSE;
}

typedef struct RECT { int left, top, right, bottom; } RECT;

static BOOL __attribute__((unused)) InvalidateRect(HWND hWnd, const RECT* lpRect, BOOL bErase)
{
    (void)lpRect; (void)bErase;
    gui_runtime_touch("InvalidateRect");
    if (!hWnd) return FALSE;
    return PostMessageA(hWnd, WM_PAINT, 0, 0);
}

static HWND __attribute__((unused)) SetCapture(HWND hWnd)
{
    gui_runtime_touch("SetCapture");
    if (g_GuiIpcRuntime && g_GuiIpcRuntime->shared) {
        g_GuiIpcRuntime->shared->paint_capture_count++;
        snprintf(g_GuiIpcRuntime->shared->gui_runtime_status, sizeof(g_GuiIpcRuntime->shared->gui_runtime_status), "%s", "SetCapture requested; parent auto-captures IPC HWND");
    }
    return hWnd;
}

static BOOL __attribute__((unused)) ReleaseCapture(void)
{
    gui_runtime_touch("ReleaseCapture");
    if (g_GuiIpcRuntime && g_GuiIpcRuntime->shared) {
        g_GuiIpcRuntime->shared->paint_release_count++;
        snprintf(g_GuiIpcRuntime->shared->gui_runtime_status, sizeof(g_GuiIpcRuntime->shared->gui_runtime_status), "%s", "ReleaseCapture requested; parent releases on button-up");
    }
    return TRUE;
}

static BOOL __attribute__((unused)) EnableWindow(HWND hWnd, BOOL bEnable)
{
    gui_runtime_touch("EnableWindow");
    if (!g_GuiIpcRuntime || !hWnd || g_GuiIpcRuntime->fd < 0) return FALSE;
    MyProcessIpcMessage m;
    memset(&m, 0, sizeof(m));
    m.magic = MYOS_IPC_MAGIC;
    m.version = MYOS_IPC_VERSION;
    m.opcode = MYOS_IPC_OP_ENABLE_WINDOW_REQ;
    m.my_pid = g_GuiIpcRuntime->myPid;
    m.child_pid = (uint32_t)getpid();
    m.value = bEnable ? 1u : 0u;
    m.hwnd = hWnd;
    m.msg = WM_ENABLE;
    m.wparam = bEnable ? 1u : 0u;
    snprintf(m.text, sizeof(m.text), "runtime EnableWindow(%u,%s)", (unsigned)hWnd, bEnable ? "TRUE" : "FALSE");
    if (g_GuiIpcRuntime->shared) {
        g_GuiIpcRuntime->shared->gui_last_hwnd = hWnd;
        g_GuiIpcRuntime->shared->gui_last_msg = WM_ENABLE;
        g_GuiIpcRuntime->shared->gui_last_wparam = bEnable ? 1u : 0u;
        snprintf(g_GuiIpcRuntime->shared->gui_runtime_status, sizeof(g_GuiIpcRuntime->shared->gui_runtime_status), "%s", m.text);
    }
    return send(g_GuiIpcRuntime->fd, &m, sizeof(m), 0) == (ssize_t)sizeof(m) ? TRUE : FALSE;
}

/* v70: child-side USER32-lite Clipboard/Menu/Accelerator runtime.
   Clipboard is truly cross-process: the child keeps only HGLOBAL-style local
   memory and sends Open/Empty/Set/Get/Close requests to the parent Session via
   ProcessHost IPC.  Menus/accelerators are child-local handles with IPC
   diagnostics; commands still enter the normal child WndProc as WM_COMMAND. */
#define CHILD_MAX_GLOBALS 32
#define CHILD_MAX_MENUS 16
#define CHILD_MAX_MENU_ITEMS 16
#define CHILD_MAX_ACCELS 8
#define CHILD_MAX_ACCEL_ITEMS 16

typedef struct ChildGlobalMem { int valid; HGLOBAL handle; size_t size; char* data; int locked; } ChildGlobalMem;
typedef struct ChildMenuItem { UINT flags; UINT_PTR id; char text[64]; } ChildMenuItem;
typedef struct ChildMenuLite { int valid; HMENU handle; int popup; HWND owner; int count; ChildMenuItem items[CHILD_MAX_MENU_ITEMS]; } ChildMenuLite;
typedef struct ChildAccelLite { int valid; HACCEL handle; int count; ACCEL items[CHILD_MAX_ACCEL_ITEMS]; } ChildAccelLite;

static ChildGlobalMem g_ChildGlobals[CHILD_MAX_GLOBALS];
static ChildMenuLite g_ChildMenus[CHILD_MAX_MENUS];
static ChildAccelLite g_ChildAccels[CHILD_MAX_ACCELS];
static HGLOBAL g_NextChildGlobal = 0xc0000001u;
static HMENU g_NextChildMenu = 0xc1000001u;
static HACCEL g_NextChildAccel = 0xc2000001u;
static HGLOBAL g_ChildClipboardLastGet = 0;

static ChildGlobalMem* child_find_global(HGLOBAL h)
{
    for (int i = 0; i < CHILD_MAX_GLOBALS; i++) if (g_ChildGlobals[i].valid && g_ChildGlobals[i].handle == h) return &g_ChildGlobals[i];
    return NULL;
}

static HGLOBAL GlobalAlloc(UINT uFlags, DWORD dwBytes)
{
    (void)uFlags;
    if (dwBytes == 0) dwBytes = 1;
    for (int i = 0; i < CHILD_MAX_GLOBALS; i++) {
        if (!g_ChildGlobals[i].valid) {
            char* p = (char*)calloc(1, dwBytes);
            if (!p) return 0;
            g_ChildGlobals[i].valid = 1;
            g_ChildGlobals[i].handle = g_NextChildGlobal++;
            g_ChildGlobals[i].size = (size_t)dwBytes;
            g_ChildGlobals[i].data = p;
            return g_ChildGlobals[i].handle;
        }
    }
    return 0;
}

static LPVOID GlobalLock(HGLOBAL hMem)
{
    ChildGlobalMem* g = child_find_global(hMem);
    if (!g) return NULL;
    g->locked++;
    return g->data;
}

static BOOL GlobalUnlock(HGLOBAL hMem)
{
    ChildGlobalMem* g = child_find_global(hMem);
    if (!g) return FALSE;
    if (g->locked > 0) g->locked--;
    return TRUE;
}

static HGLOBAL GlobalFree(HGLOBAL hMem)
{
    ChildGlobalMem* g = child_find_global(hMem);
    if (!g) return hMem;
    free(g->data);
    memset(g, 0, sizeof(*g));
    if (g_ChildClipboardLastGet == hMem) g_ChildClipboardLastGet = 0;
    return 0;
}

static int child_wait_for_shared_ack(ChildIpcContext* ipc, uint32_t* ackField, uint32_t expected, int timeout_ms)
{
    int elapsed = 0;
    while (ipc && ipc->shared && elapsed <= timeout_ms) {
        child_ipc_drain(ipc);
        if (*ackField == expected) return 1;
        usleep(20 * 1000);
        elapsed += 20;
    }
    return 0;
}

static BOOL child_send_clip_request(UINT op, HWND hwnd, UINT format, const char* text)
{
    ChildIpcContext* ipc = g_GuiIpcRuntime;
    if (!ipc || !ipc->shared || ipc->fd < 0) return FALSE;
    MyProcessIpcShared* sh = ipc->shared;
    sh->clip_enabled = 1;
    sh->clip_op = op;
    sh->clip_format = format ? format : CF_TEXT;
    sh->clip_ok = 0;
    uint32_t req = sh->clip_request + 1;
    sh->clip_request = req;
    if (text) snprintf(sh->clip_text, sizeof(sh->clip_text), "%s", text);
    MyProcessIpcMessage m;
    memset(&m, 0, sizeof(m));
    m.magic = MYOS_IPC_MAGIC;
    m.version = MYOS_IPC_VERSION;
    m.opcode = MYOS_IPC_OP_CLIPBOARD_REQUEST;
    m.my_pid = ipc->myPid;
    m.child_pid = (uint32_t)getpid();
    m.value = op | (g_child_kreq_slot_idx << 16);
    m.hwnd = hwnd;
    snprintf(m.text, sizeof(m.text), "clipboard op=%u", (unsigned)op);
    if (send(ipc->fd, &m, sizeof(m), 0) != (ssize_t)sizeof(m)) return FALSE;
    if (!child_wait_for_shared_ack(ipc, &sh->clip_ack, req, 800)) return FALSE;
    return sh->clip_ok ? TRUE : FALSE;
}

static BOOL OpenClipboard(HWND hWndNewOwner)
{
    gui_runtime_touch("OpenClipboard");
    return child_send_clip_request(MYOS_CLIP_OP_OPEN, hWndNewOwner, CF_TEXT, NULL);
}

static BOOL CloseClipboard(void)
{
    gui_runtime_touch("CloseClipboard");
    return child_send_clip_request(MYOS_CLIP_OP_CLOSE, g_GuiIpcRuntime && g_GuiIpcRuntime->shared ? g_GuiIpcRuntime->shared->gui_hwnd : 0, CF_TEXT, NULL);
}

static BOOL EmptyClipboard(void)
{
    gui_runtime_touch("EmptyClipboard");
    return child_send_clip_request(MYOS_CLIP_OP_EMPTY, g_GuiIpcRuntime && g_GuiIpcRuntime->shared ? g_GuiIpcRuntime->shared->gui_hwnd : 0, CF_TEXT, NULL);
}

static BOOL __attribute__((unused)) IsClipboardFormatAvailable(UINT format)
{
    gui_runtime_touch("IsClipboardFormatAvailable");
    return child_send_clip_request(MYOS_CLIP_OP_ISAVAIL, g_GuiIpcRuntime && g_GuiIpcRuntime->shared ? g_GuiIpcRuntime->shared->gui_hwnd : 0, format, NULL);
}

static HGLOBAL SetClipboardData(UINT uFormat, HGLOBAL hMem)
{
    gui_runtime_touch("SetClipboardData");
    ChildGlobalMem* g = child_find_global(hMem);
    const char* text = (g && g->data) ? g->data : "";
    BOOL ok = child_send_clip_request(MYOS_CLIP_OP_SET, g_GuiIpcRuntime && g_GuiIpcRuntime->shared ? g_GuiIpcRuntime->shared->gui_hwnd : 0, uFormat, text);
    return ok ? hMem : 0;
}

static HGLOBAL GetClipboardData(UINT uFormat)
{
    gui_runtime_touch("GetClipboardData");
    if (!child_send_clip_request(MYOS_CLIP_OP_GET, g_GuiIpcRuntime && g_GuiIpcRuntime->shared ? g_GuiIpcRuntime->shared->gui_hwnd : 0, uFormat, NULL)) return 0;
    const char* text = (g_GuiIpcRuntime && g_GuiIpcRuntime->shared) ? g_GuiIpcRuntime->shared->clip_text : "";
    size_t n = strnlen(text, 191) + 1;
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, (DWORD)n);
    char* p = (char*)GlobalLock(h);
    if (p) { memcpy(p, text, n); GlobalUnlock(h); }
    if (g_ChildClipboardLastGet) GlobalFree(g_ChildClipboardLastGet);
    g_ChildClipboardLastGet = h;
    return h;
}

static void child_send_menu_diag(UINT op, HWND hwnd, HMENU menu, UINT_PTR cmd, const char* text)
{
    ChildIpcContext* ipc = g_GuiIpcRuntime;
    if (!ipc || !ipc->shared || ipc->fd < 0) return;
    MyProcessIpcShared* sh = ipc->shared;
    sh->menu_enabled = 1;
    sh->menu_op = op;
    sh->menu_last_handle = menu;
    sh->menu_last_command = (uint32_t)cmd;
    uint32_t req = sh->menu_request + 1;
    sh->menu_request = req;
    MyProcessIpcMessage m;
    memset(&m, 0, sizeof(m));
    m.magic = MYOS_IPC_MAGIC;
    m.version = MYOS_IPC_VERSION;
    m.opcode = MYOS_IPC_OP_MENU_REQUEST;
    m.my_pid = ipc->myPid;
    m.child_pid = (uint32_t)getpid();
    m.value = op | (g_child_kreq_slot_idx << 16);
    m.hwnd = hwnd;
    m.wparam = menu;
    m.lparam = (uint64_t)cmd;
    snprintf(m.text, sizeof(m.text), "%s", text && text[0] ? text : "menu op");
    (void)send(ipc->fd, &m, sizeof(m), 0);
}

static ChildMenuLite* child_find_menu(HMENU h)
{
    for (int i = 0; i < CHILD_MAX_MENUS; i++) if (g_ChildMenus[i].valid && g_ChildMenus[i].handle == h) return &g_ChildMenus[i];
    return NULL;
}

static HMENU child_create_menu(int popup)
{
    gui_runtime_touch(popup ? "CreatePopupMenu" : "CreateMenu");
    for (int i = 0; i < CHILD_MAX_MENUS; i++) {
        if (!g_ChildMenus[i].valid) {
            memset(&g_ChildMenus[i], 0, sizeof(g_ChildMenus[i]));
            g_ChildMenus[i].valid = 1;
            g_ChildMenus[i].popup = popup;
            g_ChildMenus[i].handle = g_NextChildMenu++;
            if (g_GuiIpcRuntime && g_GuiIpcRuntime->shared) g_GuiIpcRuntime->shared->menu_create_count++;
            child_send_menu_diag(MYOS_MENU_OP_CREATE, 0, g_ChildMenus[i].handle, 0, popup ? "CreatePopupMenu" : "CreateMenu");
            return g_ChildMenus[i].handle;
        }
    }
    return 0;
}

static HMENU CreateMenu(void) { return child_create_menu(0); }
static HMENU CreatePopupMenu(void) { return child_create_menu(1); }

static BOOL AppendMenuA(HMENU hMenu, UINT uFlags, UINT_PTR uIDNewItem, LPCSTR lpNewItem)
{
    gui_runtime_touch("AppendMenuA");
    ChildMenuLite* m = child_find_menu(hMenu);
    if (!m || m->count >= CHILD_MAX_MENU_ITEMS) return FALSE;
    ChildMenuItem* it = &m->items[m->count++];
    it->flags = uFlags;
    it->id = uIDNewItem;
    snprintf(it->text, sizeof(it->text), "%s", lpNewItem ? lpNewItem : "");
    if (g_GuiIpcRuntime && g_GuiIpcRuntime->shared) g_GuiIpcRuntime->shared->menu_append_count++;
    child_send_menu_diag(MYOS_MENU_OP_APPEND, m->owner, hMenu, uIDNewItem, it->text);
    return TRUE;
}

static BOOL SetMenu(HWND hWnd, HMENU hMenu)
{
    gui_runtime_touch("SetMenu");
    ChildMenuLite* m = child_find_menu(hMenu);
    if (!m) return FALSE;
    m->owner = hWnd;
    if (g_GuiIpcRuntime && g_GuiIpcRuntime->shared) g_GuiIpcRuntime->shared->menu_set_count++;
    child_send_menu_diag(MYOS_MENU_OP_SET, hWnd, hMenu, 0, "SetMenu");
    return TRUE;
}

static BOOL DestroyMenu(HMENU hMenu)
{
    gui_runtime_touch("DestroyMenu");
    ChildMenuLite* m = child_find_menu(hMenu);
    if (!m) return FALSE;
    memset(m, 0, sizeof(*m));
    if (g_GuiIpcRuntime && g_GuiIpcRuntime->shared) g_GuiIpcRuntime->shared->menu_destroy_count++;
    child_send_menu_diag(MYOS_MENU_OP_DESTROY, 0, hMenu, 0, "DestroyMenu");
    return TRUE;
}

#define CHILD_MENU_MODAL_IDLE_CANCEL_MS 80
#define CHILD_MENU_ITEM_HEIGHT 18
#define CHILD_MENU_WIDTH 180

static LRESULT child_call_wndproc(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    if (!g_GuiIpcWndProc) return 0;
    return g_GuiIpcWndProc(hWnd, Msg, wParam, lParam);
}

static int child_menu_item_invokable(const ChildMenuItem* it)
{
    if (!it) return 0;
    if (it->flags & MF_SEPARATOR) return 0;
    if (it->flags & (MF_DISABLED | MF_GRAYED)) return 0;
    if (it->flags & MF_POPUP) return 0;
    return it->id != 0;
}

static int child_menu_first_invokable(ChildMenuLite* m)
{
    if (!m) return -1;
    for (int i = 0; i < m->count; ++i) if (child_menu_item_invokable(&m->items[i])) return i;
    return -1;
}

static void child_menu_select_notify(HWND hWnd, ChildMenuLite* m, int pos)
{
    if (!hWnd || !m || pos < 0 || pos >= m->count) return;
    ChildMenuItem* it = &m->items[pos];
    child_call_wndproc(hWnd, WM_MENUSELECT, MAKEWPARAM((WORD)it->id, (WORD)(it->flags & 0xffffu)), (LPARAM)m->handle);
}

static int child_menu_next_invokable(ChildMenuLite* m, int selected, int dir)
{
    if (!m || m->count <= 0) return -1;
    int start = selected;
    if (start < 0 || start >= m->count) start = 0;
    for (int step = 0; step < m->count; ++step) {
        int idx = (start + (dir > 0 ? step + 1 : m->count - step - 1)) % m->count;
        if (child_menu_item_invokable(&m->items[idx])) return idx;
    }
    return -1;
}

static int child_menu_index_from_point(ChildMenuLite* m, int x, int y, uint64_t lp)
{
    if (!m) return -1;
    int px = GET_X_LPARAM(lp);
    int py = GET_Y_LPARAM(lp);
    if (px < x || px >= x + CHILD_MENU_WIDTH) return -1;
    int row = (py - y) / CHILD_MENU_ITEM_HEIGHT;
    if (row < 0 || row >= m->count) return -1;
    return child_menu_item_invokable(&m->items[row]) ? row : -1;
}

static BOOL TrackPopupMenu(HMENU hMenu, UINT uFlags, int x, int y, int nReserved, HWND hWnd, const void* prcRect)
{
    (void)prcRect;
    gui_runtime_touch("TrackPopupMenu");
    if (nReserved != 0) return FALSE;
    ChildMenuLite* m = child_find_menu(hMenu);
    if (!m) return FALSE;

    int selected = child_menu_first_invokable(m);
    if (selected < 0) {
        child_send_menu_diag(MYOS_MENU_OP_TRACK, hWnd, hMenu, 0, "TrackPopupMenu cancel empty/disabled");
        return FALSE;
    }

    if (g_GuiIpcRuntime && g_GuiIpcRuntime->shared) {
        g_GuiIpcRuntime->shared->menu_popup_count++;
        g_GuiIpcRuntime->shared->menu_last_command = 0;
    }
    child_send_menu_diag(MYOS_MENU_OP_TRACK, hWnd, hMenu, 0, "TrackPopupMenu modal begin");

    child_call_wndproc(hWnd, WM_ENTERMENULOOP, TRUE, 0);
    child_call_wndproc(hWnd, WM_INITMENU, (WPARAM)hMenu, 0);
    child_call_wndproc(hWnd, WM_INITMENUPOPUP, (WPARAM)hMenu, MAKELPARAM((WORD)0, FALSE));
    child_menu_select_notify(hWnd, m, selected);

    UINT_PTR cmd = 0;
    int cancel = 0;
    ChildIpcMessage cm;
    if (!child_get_message(g_GuiIpcRuntime, &cm, CHILD_MENU_MODAL_IDLE_CANCEL_MS)) {
        cancel = 1;
    } else {
        int commit = 0;
        if (cm.msg == WM_KEYDOWN || cm.msg == WM_SYSKEYDOWN) {
            if ((int)cm.wparam == KEY_ESC) cancel = 1;
            else if ((int)cm.wparam == KEY_DOWN) { selected = child_menu_next_invokable(m, selected, +1); child_menu_select_notify(hWnd, m, selected); }
            else if ((int)cm.wparam == KEY_UP) { selected = child_menu_next_invokable(m, selected, -1); child_menu_select_notify(hWnd, m, selected); }
            else if ((int)cm.wparam == KEY_ENTER || (int)cm.wparam == KEY_SPACE) commit = 1;
            else child_dispatch_message(g_GuiIpcRuntime, &cm);
        } else if (cm.msg == WM_LBUTTONDOWN || cm.msg == WM_LBUTTONUP || cm.msg == WM_RBUTTONDOWN || cm.msg == WM_RBUTTONUP) {
            int right = (cm.msg == WM_RBUTTONDOWN || cm.msg == WM_RBUTTONUP);
            int buttonAllowed = right ? ((uFlags & TPM_RIGHTBUTTON) != 0) : TRUE;
            if (!buttonAllowed) cancel = 1;
            else {
                int idx = child_menu_index_from_point(m, x, y, cm.lparam);
                if (idx < 0) cancel = 1;
                else { selected = idx; child_menu_select_notify(hWnd, m, selected); if (cm.msg == WM_LBUTTONUP || cm.msg == WM_RBUTTONUP) commit = 1; }
            }
        } else if (cm.msg == WM_CANCELMODE || cm.msg == WM_CLOSE) {
            cancel = 1;
            if (cm.msg == WM_CLOSE) child_dispatch_message(g_GuiIpcRuntime, &cm);
        } else {
            child_dispatch_message(g_GuiIpcRuntime, &cm);
        }
        if (commit && selected >= 0 && selected < m->count) cmd = m->items[selected].id;
    }

    child_call_wndproc(hWnd, WM_MENUSELECT, MAKEWPARAM(0, 0xffffu), 0);
    child_call_wndproc(hWnd, WM_EXITMENULOOP, TRUE, 0);

    if (!cmd || cancel) {
        child_send_menu_diag(MYOS_MENU_OP_TRACK, hWnd, hMenu, 0, "TrackPopupMenu modal cancel");
        return FALSE;
    }

    if (g_GuiIpcRuntime && g_GuiIpcRuntime->shared) g_GuiIpcRuntime->shared->menu_last_command = (uint32_t)cmd;
    child_send_menu_diag(MYOS_MENU_OP_TRACK, hWnd, hMenu, cmd, "TrackPopupMenu modal commit");
    if (uFlags & TPM_RETURNCMD) return (BOOL)cmd;
    if (!(uFlags & TPM_NONOTIFY)) {
        if (g_GuiIpcRuntime && g_GuiIpcRuntime->shared) g_GuiIpcRuntime->shared->menu_command_count++;
        child_call_wndproc(hWnd, WM_COMMAND, (WPARAM)cmd, 0);
    }
    return TRUE;
}

static ChildAccelLite* child_find_accel(HACCEL h)
{
    for (int i = 0; i < CHILD_MAX_ACCELS; i++) if (g_ChildAccels[i].valid && g_ChildAccels[i].handle == h) return &g_ChildAccels[i];
    return NULL;
}

static HACCEL CreateAcceleratorTableA(LPACCEL lpaccl, int cEntries)
{
    gui_runtime_touch("CreateAcceleratorTableA");
    if (!lpaccl || cEntries <= 0) return 0;
    if (cEntries > CHILD_MAX_ACCEL_ITEMS) cEntries = CHILD_MAX_ACCEL_ITEMS;
    for (int i = 0; i < CHILD_MAX_ACCELS; i++) {
        if (!g_ChildAccels[i].valid) {
            memset(&g_ChildAccels[i], 0, sizeof(g_ChildAccels[i]));
            g_ChildAccels[i].valid = 1;
            g_ChildAccels[i].handle = g_NextChildAccel++;
            g_ChildAccels[i].count = cEntries;
            for (int j = 0; j < cEntries; j++) g_ChildAccels[i].items[j] = lpaccl[j];
            if (g_GuiIpcRuntime && g_GuiIpcRuntime->shared) g_GuiIpcRuntime->shared->accel_count++;
            child_send_menu_diag(MYOS_MENU_OP_ACCEL, 0, (HMENU)g_ChildAccels[i].handle, 0, "CreateAcceleratorTableA");
            return g_ChildAccels[i].handle;
        }
    }
    return 0;
}

static BOOL DestroyAcceleratorTable(HACCEL hAccel)
{
    gui_runtime_touch("DestroyAcceleratorTable");
    ChildAccelLite* a = child_find_accel(hAccel);
    if (!a) return FALSE;
    memset(a, 0, sizeof(*a));
    return TRUE;
}

static WORD child_accel_normalize_key(WORD key)
{
    if (key >= 'a' && key <= 'z') return (WORD)(key - 'a' + 'A');
    return key;
}

static WORD child_accel_linux_key_to_vk(WORD key)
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

static WORD child_accel_message_vk(UINT message, WPARAM wParam, LPARAM lParam)
{
    (void)message;
    WORD raw = (WORD)wParam;
    WORD scan = (WORD)(((DWORD)lParam >> 16) & 0xffu);
    if (scan) return child_accel_normalize_key(child_accel_linux_key_to_vk(scan));
    if ((raw >= 'a' && raw <= 'z') || (raw >= 'A' && raw <= 'Z') || (raw >= '0' && raw <= '9'))
        return child_accel_normalize_key(raw);
    switch (raw) {
    case VK_BACK: case VK_DELETE: case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN:
    case VK_HOME: case VK_END: case VK_PRIOR: case VK_NEXT: case VK_INSERT:
    case VK_RETURN: case VK_TAB: case VK_ESCAPE: case VK_SPACE:
        return raw;
    default:
        return child_accel_normalize_key(child_accel_linux_key_to_vk(raw));
    }
}

static int child_accel_key_matches(const ACCEL* ac, UINT message, WORD msgKey, LPARAM lParam)
{
    if (!ac) return 0;
    WORD accelKey = child_accel_normalize_key(ac->key);
    WORD rawKey = child_accel_normalize_key(msgKey);
    WORD vkKey = child_accel_message_vk(message, msgKey, lParam);
    if (ac->fVirt & FVIRTKEY) {
        if (message != WM_KEYDOWN && message != WM_SYSKEYDOWN) return 0;
        /* v913: raw Linux KEY_C collides with Win32 VK_DELETE; accelerators
           always compare FVIRTKEY entries against the VK view only. */
        return accelKey == vkKey;
    }
    if (message != WM_CHAR && message != WM_SYSCHAR) return 0;
    return accelKey == rawKey || accelKey == vkKey;
}

static int TranslateAcceleratorA(HWND hWnd, HACCEL hAccTable, MSG* lpMsg)
{
    gui_runtime_touch("TranslateAcceleratorA");
    if (!lpMsg || (lpMsg->message != WM_KEYDOWN && lpMsg->message != WM_SYSKEYDOWN &&
                   lpMsg->message != WM_CHAR && lpMsg->message != WM_SYSCHAR)) return 0;
    ChildAccelLite* a = child_find_accel(hAccTable);
    if (!a) return 0;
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
            child_accel_key_matches(ac, lpMsg->message, key, lpMsg->lParam)) { cmd = ac->cmd; matchedVirt = ac->fVirt; break; }
    }
    if (!cmd) return 0;
    if (g_GuiIpcRuntime && g_GuiIpcRuntime->shared) {
        g_GuiIpcRuntime->shared->accel_translate_count++;
        g_GuiIpcRuntime->shared->menu_last_command = cmd;
    }
    if (g_GuiIpcWndProc) {
        UINT outMsg = (cmd >= 0xF000u || lpMsg->message == WM_SYSKEYDOWN || lpMsg->message == WM_SYSCHAR || (matchedVirt & FALT)) ? WM_SYSCOMMAND : WM_COMMAND;
        g_GuiIpcWndProc(hWnd, outMsg, (WPARAM)cmd, 1);
    }
    child_send_menu_diag(MYOS_MENU_OP_ACCEL, hWnd, (HMENU)hAccTable, cmd, "TranslateAcceleratorA -> command");
    return 1;
}


static int cclamp_i(int v, int lo, int hi) { if (v < lo) return lo; if (v > hi) return hi; return v; }


#define CHILD_COLOR(r,g,b) ((uint32_t)((b) | ((g) << 8) | ((r) << 16)))


/* v169: retained cross-process GDI is now HWND-targeted.
   v168 had one per-process command buffer, so two top-level windows owned by
   the same OOP child could both replay the last painted surface.  Win32 paints
   a window tree/DC, not a process.  Keep one scalar IPC array for ABI simplicity,
   but treat it as a compact set of retained per-HWND command streams. */
static uint32_t g_ChildGdiTargetHwnd = 0;
static uint32_t g_ChildGdiTargetSeq = 0;


/* v859: generic strict VF2/OOP redirect surface.  The old child GDI lane
   remains as an IPC command description, but strict VF2 additionally rasterizes
   those child-owned GDI commands into a child-owned GBM BO.  The parent imports
   only the DMA-BUF FD as EGLImage; it must not upload the command surface as
   CPU pixels. */
static int g_ChildRedirectDisabled = 0;
static void child_redirect_begin(ChildIpcContext* ipc, int cw, int ch, UINT reason, const char* status);
static void child_redirect_fill(ChildIpcContext* ipc, int x, int y, int w, int h, uint32_t color);
static void child_redirect_rect(ChildIpcContext* ipc, int x, int y, int w, int h, uint32_t color);
static void child_redirect_line(ChildIpcContext* ipc, int x0, int y0, int x1, int y1, uint32_t color);
static void child_redirect_text_n(ChildIpcContext* ipc, int x, int y, int w, int h, const char* text, size_t text_cap, uint32_t color, uint32_t flags);
static void child_redirect_shutdown(ChildIpcContext* ipc);

static uint32_t child_gdi_default_hwnd(ChildIpcContext* ipc)
{
    if (!ipc) return 0;
    if (ipc->primary_hwnd) return ipc->primary_hwnd;
    if (ipc->shared && ipc->shared->gui_hwnd) return ipc->shared->gui_hwnd;
    if (ipc->hwnd) return ipc->hwnd;
    return 0;
}

static void child_gdi_compact_without_hwnd(ChildIpcContext* ipc, uint32_t hwnd)
{
    if (!ipc || !ipc->shared) return;
    uint32_t n = ipc->shared->gdi_command_count;
    if (n > MYOS_GDI_MAX_COMMANDS) n = MYOS_GDI_MAX_COMMANDS;
    uint32_t out = 0;
    for (uint32_t i = 0; i < n; ++i) {
        MyGdiIpcCommand* c = &ipc->shared->gdi_commands[i];
        if (c->opcode == MYOS_GDI_OP_NONE) continue;
        if (hwnd && c->hwnd == hwnd) continue;
        if (out != i) ipc->shared->gdi_commands[out] = *c;
        out++;
    }
    for (uint32_t i = out; i < n; ++i) memset(&ipc->shared->gdi_commands[i], 0, sizeof(ipc->shared->gdi_commands[i]));
    ipc->shared->gdi_command_count = out;
}

static void child_gdi_reset_for_hwnd(ChildIpcContext* ipc, HWND hwnd, int cw, int ch, UINT reason, const char* status)
{
    if (!ipc || !ipc->shared) return;
    uint32_t target = (uint32_t)hwnd;
    if (!target) target = child_gdi_default_hwnd(ipc);
    g_ChildGdiTargetHwnd = target;
    g_ChildGdiTargetSeq++;
    ipc->shared->gdi_enabled = 1;
    child_gdi_compact_without_hwnd(ipc, target);
    ipc->shared->gdi_client_w = (uint32_t)(cw > 0 ? cw : 0);
    ipc->shared->gdi_client_h = (uint32_t)(ch > 0 ? ch : 0);
    ipc->shared->gdi_last_msg = reason;
    snprintf(ipc->shared->gdi_status, sizeof(ipc->shared->gdi_status), "HWND=%u %s",
             (unsigned)target, status ? status : "WM_PAINT/GDI");
    ipc->shared->surface_enabled = 1;
    ipc->shared->surface_mapped = 0;
    ipc->shared->surface_dmabuf_ready = 0;
    snprintf(ipc->shared->surface_status, sizeof(ipc->shared->surface_status),
             "v905 apphost GPU-GDI command surface active; no CPU-written redirect dmabuf");
    child_redirect_begin(ipc, cw, ch, reason, status);
}

static void child_gdi_reset(ChildIpcContext* ipc, int cw, int ch, UINT reason, const char* status)
{
    child_gdi_reset_for_hwnd(ipc, 0, cw, ch, reason, status);
}

static MyGdiIpcCommand* child_gdi_add(ChildIpcContext* ipc, uint32_t op)
{
    if (!ipc || !ipc->shared) return NULL;
    uint32_t n = ipc->shared->gdi_command_count;
    if (n >= MYOS_GDI_MAX_COMMANDS) return NULL;
    MyGdiIpcCommand* c = &ipc->shared->gdi_commands[n];
    memset(c, 0, sizeof(*c));
    c->opcode = op;
    c->hwnd = g_ChildGdiTargetHwnd ? g_ChildGdiTargetHwnd : child_gdi_default_hwnd(ipc);
    c->stream_seq = g_ChildGdiTargetSeq;
    ipc->shared->gdi_command_count = n + 1;
    return c;
}

static void child_gdi_fill(ChildIpcContext* ipc, int x, int y, int w, int h, uint32_t color)
{
    MyGdiIpcCommand* c = child_gdi_add(ipc, MYOS_GDI_OP_FILLRECT);
    if (!c) return;
    c->x = x; c->y = y; c->w = w; c->h = h; c->color = color;
    child_redirect_fill(ipc, x, y, w, h, color);
}

static void child_gdi_rect(ChildIpcContext* ipc, int x, int y, int w, int h, uint32_t color)
{
    MyGdiIpcCommand* c = child_gdi_add(ipc, MYOS_GDI_OP_RECTANGLE);
    if (!c) return;
    c->x = x; c->y = y; c->w = w; c->h = h; c->color = color;
    child_redirect_rect(ipc, x, y, w, h, color);
}

static void child_gdi_line(ChildIpcContext* ipc, int x0, int y0, int x1, int y1, uint32_t color)
{
    MyGdiIpcCommand* c = child_gdi_add(ipc, MYOS_GDI_OP_LINE);
    if (!c) return;
    c->x = x0; c->y = y0; c->w = x1; c->h = y1; c->color = color;
    child_redirect_line(ipc, x0, y0, x1, y1, color);
}

static void child_copy_cstr_bounded_n(char* dst, size_t dst_cap, const char* src, size_t src_cap)
{
    if (!dst || dst_cap == 0) return;
    if (!src || src_cap == 0) {
        dst[0] = '\0';
        return;
    }

    size_t max = dst_cap - 1;
    if (max > src_cap) max = src_cap;

    size_t n = 0;
    while (n < max && src[n] != '\0') {
        dst[n] = src[n];
        n++;
    }
    dst[n] = '\0';
}

static void child_copy_cstr_bounded(char* dst, size_t dst_cap, const char* src)
{
    child_copy_cstr_bounded_n(dst, dst_cap, src, SIZE_MAX);
}

static void child_gdi_text_n(ChildIpcContext* ipc, int x, int y, int w, int h, const char* text, size_t text_cap, uint32_t color, uint32_t flags)
{
    MyGdiIpcCommand* c = child_gdi_add(ipc, MYOS_GDI_OP_DRAWTEXT);
    if (!c) return;
    c->x = x; c->y = y; c->w = w; c->h = h; c->color = color; c->flags = flags;
    child_copy_cstr_bounded_n(c->text, sizeof(c->text), text, text_cap);
    child_redirect_text_n(ipc, x, y, w, h, text, text_cap, color, flags);
}

static void child_gdi_text(ChildIpcContext* ipc, int x, int y, int w, int h, const char* text, uint32_t color, uint32_t flags)
{
    child_gdi_text_n(ipc, x, y, w, h, text, SIZE_MAX, color, flags);
}





/* v64: first real out-of-process Editor.
   The editor's WinMain/WndProc/text buffer/caret/save state now live in this
   exec() child process. The parent still owns the desktop frame and only renders
   generic GDI IPC commands produced by the child during WM_PAINT/state changes. */
typedef struct ChildEditorRect { int x, y, w, h; } ChildEditorRect;
typedef struct ChildEditorState {
    HWND hwnd;
    char path[512];
    char name[96];
    char text[4096];
    int len;
    int cursor;
    int scroll_line;
    int dirty;
    uint32_t revision;
    uint32_t chars_typed;
    uint32_t keydowns;
    ChildEditorRect toolbar;
    ChildEditorRect save_btn;
    ChildEditorRect text_area;
} ChildEditorState;

static ChildEditorState g_ChildEditor;

static const char* child_editor_basename(const char* p)
{
    if (!p || !p[0]) return "Unbenannt.txt";
    const char* s1 = strrchr(p, '/');
    const char* s2 = strrchr(p, '\\');
    const char* s = s1 > s2 ? s1 : s2;
    return s ? s + 1 : p;
}


/* v411: OOP editor runs in myos_apphost_child and cannot call the parent's
   Win32 CreateFileA resolver.  Resolve the same soft C:\ namespace locally
   before direct fopen(), while preserving explicit Linux absolute paths. */

static void child_copy_trunc(char* out, size_t cb, const char* src)
{
    if (!out || cb == 0) return;
    if (!src) src = "";
    size_t n = strlen(src);
    if (n >= cb) n = cb - 1;
    if (n) memcpy(out, src, n);
    out[n] = 0;
}

static int child_join_slash(char* out, size_t cb, const char* a, const char* b)
{
    if (!out || cb == 0 || !a || !b) return 0;
    size_t al = strlen(a), bl = strlen(b);
    int sep = (al > 0 && a[al - 1] != '/') ? 1 : 0;
    if (al + (size_t)sep + bl >= cb) { out[0] = 0; return 0; }
    memcpy(out, a, al);
    size_t used = al;
    if (sep) out[used++] = '/';
    if (bl) memcpy(out + used, b, bl);
    out[used + bl] = 0;
    return 1;
}

static void child_editor_normalize_slashes(char* path)
{
    if (!path) return;
    for (char* p = path; *p; ++p) if (*p == '\\') *p = '/';
}

static void child_editor_normalize_posix_path(char* path)
{
    if (!path || !path[0]) return;
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", path);
    child_editor_normalize_slashes(tmp);

    char* parts[128];
    int n = 0;
    int abs = (tmp[0] == '/');
    for (char* tok = strtok(tmp, "/"); tok && n < (int)(sizeof(parts)/sizeof(parts[0])); tok = strtok(NULL, "/")) {
        if (strcmp(tok, ".") == 0 || tok[0] == 0) continue;
        if (strcmp(tok, "..") == 0) { if (n > 0) n--; continue; }
        parts[n++] = tok;
    }

    char out[1024];
    size_t used = 0;
    if (abs) out[used++] = '/';
    for (int i = 0; i < n; ++i) {
        size_t l = strlen(parts[i]);
        if (used && out[used - 1] != '/') out[used++] = '/';
        if (used + l + 1 >= sizeof(out)) break;
        memcpy(out + used, parts[i], l);
        used += l;
    }
    if (used == 0) out[used++] = abs ? '/' : '.';
    out[used] = 0;
    snprintf(path, 1024, "%s", out);
}

static void child_editor_drive_c_root(char* out, size_t cb)
{
    if (!out || cb == 0) return;
    const char* drive = getenv("MYOS_DRIVE_C");
    if (drive && drive[0]) child_copy_trunc(out, cb, drive);
    else {
        char cwd[512];
        if (!getcwd(cwd, sizeof(cwd))) child_copy_trunc(cwd, sizeof(cwd), ".");
        if (!child_join_slash(out, cb, cwd, "C")) child_copy_trunc(out, cb, "./C");
    }
    child_editor_normalize_slashes(out);
    child_editor_normalize_posix_path(out);
}

static int child_editor_is_c_path(const char* in)
{
    return in && ((in[0] == 'C' || in[0] == 'c') && in[1] == ':');
}

static int child_editor_resolve_path(const char* in, char* out, size_t cb)
{
    if (!out || cb == 0) return 0;
    out[0] = 0;
    if (!in || !in[0]) return 0;

    if (child_editor_is_c_path(in)) {
        char root[512];
        child_editor_drive_c_root(root, sizeof(root));
        const char* tail = in + 2;
        while (*tail == '/' || *tail == '\\') tail++;
        char rel[512];
        snprintf(rel, sizeof(rel), "%s", tail);
        child_editor_normalize_slashes(rel);
        if (rel[0]) {
            if (!child_join_slash(out, cb, root, rel)) return 0;
        } else {
            if (strlen(root) >= cb) return 0;
            child_copy_trunc(out, cb, root);
        }
        child_editor_normalize_posix_path(out);
        return 1;
    }

    if (in[0] == '\\' && in[1] != '\\') {
        char root[512];
        child_editor_drive_c_root(root, sizeof(root));
        const char* tail = in + 1;
        while (*tail == '/' || *tail == '\\') tail++;
        char rel[512];
        snprintf(rel, sizeof(rel), "%s", tail);
        child_editor_normalize_slashes(rel);
        if (rel[0]) {
            if (!child_join_slash(out, cb, root, rel)) return 0;
        } else {
            if (strlen(root) >= cb) return 0;
            child_copy_trunc(out, cb, root);
        }
        child_editor_normalize_posix_path(out);
        return 1;
    }

    /* Soft mode: explicit Linux/host paths and relative paths are allowed. */
    if (strlen(in) >= cb) return 0;
    child_copy_trunc(out, cb, in);
    child_editor_normalize_slashes(out);
    child_editor_normalize_posix_path(out);
    return 1;
}

static int child_editor_line_for_pos(const char* text, int pos)
{
    int line = 0;
    if (!text) return 0;
    for (int i = 0; text[i] && i < pos; i++) if (text[i] == '\n') line++;
    return line;
}

static int child_editor_line_start(const char* text, int wanted)
{
    int line = 0;
    if (!text || wanted <= 0) return 0;
    for (int i = 0; text[i]; i++) {
        if (text[i] == '\n') {
            line++;
            if (line == wanted) return i + 1;
        }
    }
    return (int)strlen(text ? text : "");
}

static void child_editor_layout(ChildEditorState* e, int cw, int ch)
{
    if (!e) return;
    e->toolbar.x = 0; e->toolbar.y = 0; e->toolbar.w = cw; e->toolbar.h = 30;
    e->save_btn.x = 8; e->save_btn.y = 5; e->save_btn.w = 92; e->save_btn.h = 20;
    e->text_area.x = 8; e->text_area.y = e->toolbar.h + 8;
    e->text_area.w = cw - 16;
    e->text_area.h = ch - e->toolbar.h - 28;
    if (e->text_area.w < 60) e->text_area.w = 60;
    if (e->text_area.h < 40) e->text_area.h = 40;
}

static void child_editor_ensure_cursor_visible(ChildEditorState* e)
{
    if (!e) return;
    int cur_line = child_editor_line_for_pos(e->text, e->cursor);
    int visible = (e->text_area.h - 8) / 12;
    if (visible < 1) visible = 1;
    if (cur_line < e->scroll_line) e->scroll_line = cur_line;
    if (cur_line >= e->scroll_line + visible) e->scroll_line = cur_line - visible + 1;
    if (e->scroll_line < 0) e->scroll_line = 0;
}

static void child_editor_load(ChildEditorState* e)
{
    if (!e) return;
    e->text[0] = 0; e->len = 0; e->cursor = 0; e->scroll_line = 0; e->dirty = 0;
    char host[1024];
    if (!child_editor_resolve_path(e->path, host, sizeof(host))) return;
    FILE* f = fopen(host, "rb");
    if (!f) return;
    size_t n = fread(e->text, 1, sizeof(e->text) - 1, f);
    fclose(f);
    e->text[n] = 0; e->len = (int)n; e->cursor = e->len;
}

static int child_editor_save(ChildEditorState* e, char* status, size_t status_cb)
{
    if (!e || !e->path[0]) return 0;
    char host[1024];
    if (!child_editor_resolve_path(e->path, host, sizeof(host))) {
        snprintf(status, status_cb, "Speichern fehlgeschlagen: Pfad zu lang");
        return 0;
    }
    FILE* f = fopen(host, "wb");
    if (!f) {
        snprintf(status, status_cb, "Speichern fehlgeschlagen: %.50s", strerror(errno));
        return 0;
    }
    fwrite(e->text, 1, (size_t)e->len, f);
    fclose(f);
    e->dirty = 0;
    snprintf(status, status_cb, "Gespeichert: %.60s (%d bytes)", e->name, e->len);
    return 1;
}

static void child_editor_insert_char(ChildEditorState* e, char ch)
{
    if (!e || e->len >= (int)sizeof(e->text) - 2) return;
    memmove(e->text + e->cursor + 1, e->text + e->cursor, (size_t)(e->len - e->cursor + 1));
    e->text[e->cursor++] = ch;
    e->len++;
    e->dirty = 1;
    e->chars_typed++;
    child_editor_ensure_cursor_visible(e);
}

static void child_editor_backspace(ChildEditorState* e)
{
    if (!e || e->cursor <= 0) return;
    memmove(e->text + e->cursor - 1, e->text + e->cursor, (size_t)(e->len - e->cursor + 1));
    e->cursor--; e->len--; e->dirty = 1;
    child_editor_ensure_cursor_visible(e);
}

static void child_editor_preview(char* out, size_t cb, const char* text)
{
    if (!out || cb == 0) return;
    out[0] = 0;
    if (!text) return;
    size_t j = 0;
    for (size_t i = 0; text[i] && j + 1 < cb; i++) {
        char ch = text[i];
        out[j++] = (ch == '\n' || ch == '\r' || ch == '\t') ? ' ' : ch;
    }
    out[j] = 0;
}

static void child_editor_publish(ChildIpcContext* ipc, UINT reason, const char* status)
{
    if (!ipc || !ipc->shared) return;
    ChildEditorState* e = &g_ChildEditor;
    int win_w = (int)ipc->shared->gui_w;
    int win_h = (int)ipc->shared->gui_h;
    int cw = win_w - 2;
    int ch = win_h - 24 - 1;
    if (cw < 80) cw = 80;
    if (ch < 80) ch = 80;
    child_editor_layout(e, cw, ch);
    child_editor_ensure_cursor_visible(e);

    ipc->shared->editor_enabled = 1;
    ipc->shared->editor_revision = ++e->revision;
    ipc->shared->editor_chars_typed = e->chars_typed;
    ipc->shared->editor_keydowns = e->keydowns;
    ipc->shared->editor_cursor = (uint32_t)e->cursor;
    ipc->shared->editor_length = (uint32_t)e->len;
    ipc->shared->editor_dirty = (uint32_t)e->dirty;
    ipc->shared->editor_scroll_line = (uint32_t)e->scroll_line;
    child_copy_cstr_bounded(ipc->shared->editor_path, sizeof(ipc->shared->editor_path), e->path);
    child_copy_cstr_bounded(ipc->shared->editor_name, sizeof(ipc->shared->editor_name), e->name);
    child_copy_cstr_bounded(ipc->shared->editor_status, sizeof(ipc->shared->editor_status), status ? status : "editor-state");
    child_editor_preview(ipc->shared->editor_preview, sizeof(ipc->shared->editor_preview), e->text);
    snprintf(ipc->shared->gui_runtime_status, sizeof(ipc->shared->gui_runtime_status), "%s", status ? status : "editor-state");

    child_gdi_reset(ipc, cw, ch, reason, status ? status : "editor WM_PAINT/GDI");
    child_gdi_fill(ipc, 0, 0, cw, ch, CHILD_COLOR(18,18,28));
    child_gdi_fill(ipc, e->toolbar.x, e->toolbar.y, e->toolbar.w, e->toolbar.h, CHILD_COLOR(32,32,48));
    uint32_t saveCol = e->dirty ? CHILD_COLOR(78,70,120) : CHILD_COLOR(45,65,55);
    child_gdi_fill(ipc, e->save_btn.x, e->save_btn.y, e->save_btn.w, e->save_btn.h, saveCol);
    child_gdi_rect(ipc, e->save_btn.x, e->save_btn.y, e->save_btn.w, e->save_btn.h, CHILD_COLOR(110,110,150));
    child_gdi_text(ipc, e->save_btn.x, e->save_btn.y, e->save_btn.w, e->save_btn.h, "Speichern", CHILD_COLOR(255,255,255), MYOS_GDI_TEXT_CENTER | MYOS_GDI_TEXT_VCENTER);
    char title[160];
    size_t title_pos = 0;
    title[0] = '\0';
    if (e->dirty) {
        child_copy_cstr_bounded_n(title, sizeof(title), "* ", 3);
        title_pos = strlen(title);
    }
    child_copy_cstr_bounded_n(title + title_pos, sizeof(title) - title_pos, e->name[0] ? e->name : "Unbenannt.txt", e->name[0] ? sizeof(e->name) : 13);
    child_gdi_text_n(ipc, e->save_btn.x + e->save_btn.w + 12, e->toolbar.y + 9, e->toolbar.w - e->save_btn.w - 22, 14, title, sizeof(title), CHILD_COLOR(220,220,235), MYOS_GDI_TEXT_LEFT);

    ChildEditorRect a = e->text_area;
    child_gdi_fill(ipc, a.x, a.y, a.w, a.h, CHILD_COLOR(8,8,13));
    child_gdi_rect(ipc, a.x, a.y, a.w, a.h, CHILD_COLOR(75,75,105));
    int visible = (a.h - 8) / 12;
    if (visible < 1) visible = 1;
    int pos = child_editor_line_start(e->text, e->scroll_line);
    int draw_y = a.y + 5;
    int cursor_drawn = 0;
    for (int ln = 0; ln < visible && pos <= e->len && ipc->shared->gdi_command_count + 3 < MYOS_GDI_MAX_COMMANDS; ln++, draw_y += 12) {
        char line[MYOS_GDI_TEXT_MAX];
        int start = pos;
        int l = 0;
        while (e->text[pos] && e->text[pos] != '\n' && l < (int)sizeof(line) - 1) line[l++] = e->text[pos++];
        line[l] = 0;
        child_gdi_text_n(ipc, a.x + 6, draw_y, a.w - 12, 12, line, sizeof(line), CHILD_COLOR(220,255,220), MYOS_GDI_TEXT_LEFT);
        if (e->cursor >= start && e->cursor <= start + l) {
            int cx = a.x + 6 + (e->cursor - start) * 8;
            child_gdi_fill(ipc, cx, draw_y, 2, 10, CHILD_COLOR(120,200,255));
            cursor_drawn = 1;
        }
        if (e->text[pos] == '\n') pos++;
        else if (!e->text[pos]) {
            if (e->cursor == e->len && !cursor_drawn) {
                int cx = a.x + 6 + l * 8;
                child_gdi_fill(ipc, cx, draw_y, 2, 10, CHILD_COLOR(120,200,255));
            }
            break;
        }
    }
    char line[128];
    snprintf(line, sizeof(line), "%s | len=%d cur=%d typed=%u", status ? status : "editor", e->len, e->cursor, (unsigned)e->chars_typed);
    child_gdi_text_n(ipc, 10, ch - 16, cw - 20, 12, line, sizeof(line), e->dirty ? CHILD_COLOR(255,220,140) : CHILD_COLOR(160,220,255), MYOS_GDI_TEXT_LEFT);
    ipc->shared->gdi_sequence++;
    ipc->shared->gdi_paint_count++;
}

static void child_editor_move_vertical(ChildEditorState* e, int dir)
{
    if (!e) return;
    int line = child_editor_line_for_pos(e->text, e->cursor);
    int start = child_editor_line_start(e->text, line);
    int col = e->cursor - start;
    int target = line + dir;
    if (target < 0) target = 0;
    int ns = child_editor_line_start(e->text, target);
    int ne = ns;
    while (e->text[ne] && e->text[ne] != '\n') ne++;
    e->cursor = ns + cclamp_i(col, 0, ne - ns);
    child_editor_ensure_cursor_visible(e);
}

static LRESULT child_editor_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    ChildIpcContext* ipc = g_GuiIpcRuntime;
    ChildEditorState* e = &g_ChildEditor;
    if (msg == WM_CREATE) {
        e->hwnd = hwnd;
        child_editor_publish(ipc, msg, e->len ? "editor WM_CREATE loaded" : "editor WM_CREATE new file");
        return 0;
    }
    if (msg == WM_WINDOWPOSCHANGED || msg == WM_PAINT) { child_editor_publish(ipc, msg, msg == WM_PAINT ? "editor WM_PAINT -> GDI" : "editor resize/move repaint"); return 0; }
    if (msg == WM_MOUSEWHEEL) { int delta = (int16_t)HIWORD(wp); e->scroll_line += (delta < 0) ? 3 : -3; if (e->scroll_line < 0) e->scroll_line = 0; child_editor_publish(ipc, msg, "editor mousewheel"); return 0; }
    if (msg == WM_LBUTTONDOWN) {
        if (!ipc || !ipc->shared) return 0;
        int mx = GET_X_LPARAM(lp);
        int my = GET_Y_LPARAM(lp);
        if (mx >= e->save_btn.x && mx < e->save_btn.x + e->save_btn.w && my >= e->save_btn.y && my < e->save_btn.y + e->save_btn.h) {
            char st[96]; child_editor_save(e, st, sizeof(st)); child_editor_publish(ipc, msg, st); return 0;
        }
        if (mx >= e->text_area.x && mx < e->text_area.x + e->text_area.w && my >= e->text_area.y && my < e->text_area.y + e->text_area.h) {
            int col = cclamp_i((mx - e->text_area.x - 6) / 8, 0, 240);
            int row = cclamp_i((my - e->text_area.y - 5) / 12, 0, 240);
            int line = e->scroll_line + row;
            int p = child_editor_line_start(e->text, line);
            int n = 0;
            while (e->text[p + n] && e->text[p + n] != '\n' && n < col) n++;
            e->cursor = p + n;
            child_editor_ensure_cursor_visible(e);
            child_editor_publish(ipc, msg, "editor caret click");
        }
        return 0;
    }
    if (msg == WM_KEYDOWN) {
        int key = (int)wp;
        e->keydowns++;
        if (key == KEY_F10) { char st[96]; child_editor_save(e, st, sizeof(st)); child_editor_publish(ipc, msg, st); return 0; }
        if (key == KEY_BACKSPACE) { child_editor_backspace(e); child_editor_publish(ipc, msg, "editor backspace"); return 0; }
        if (key == KEY_ENTER) { child_editor_insert_char(e, '\n'); child_editor_publish(ipc, msg, "editor enter"); return 0; }
        if (key == KEY_LEFT) { if (e->cursor > 0) e->cursor--; child_editor_ensure_cursor_visible(e); child_editor_publish(ipc, msg, "editor left"); return 0; }
        if (key == KEY_RIGHT) { if (e->cursor < e->len) e->cursor++; child_editor_ensure_cursor_visible(e); child_editor_publish(ipc, msg, "editor right"); return 0; }
        if (key == KEY_HOME) { e->cursor = child_editor_line_start(e->text, child_editor_line_for_pos(e->text, e->cursor)); child_editor_ensure_cursor_visible(e); child_editor_publish(ipc, msg, "editor home"); return 0; }
        if (key == KEY_END) { while (e->cursor < e->len && e->text[e->cursor] != '\n') e->cursor++; child_editor_ensure_cursor_visible(e); child_editor_publish(ipc, msg, "editor end"); return 0; }
        if (key == KEY_UP) { child_editor_move_vertical(e, -1); child_editor_publish(ipc, msg, "editor up"); return 0; }
        if (key == KEY_DOWN) { child_editor_move_vertical(e, 1); child_editor_publish(ipc, msg, "editor down"); return 0; }
        child_editor_publish(ipc, msg, "editor keydown");
        return 0;
    }
    if (msg == WM_CHAR) {
        unsigned ch = (unsigned)(wp & 0xffu);
        if (ch == 8) child_editor_backspace(e);
        else if (ch == '\r') child_editor_insert_char(e, '\n');
        else if (ch == '\n' || (ch >= 32 && ch < 127)) child_editor_insert_char(e, (char)ch);
        child_editor_publish(ipc, msg, "editor WM_CHAR");
        return 0;
    }
    if (msg == WM_CLOSE) { if (ipc) ipc->close_seen = 1; child_editor_publish(ipc, msg, "editor WM_CLOSE"); return 0; }
    return 0;
}

static int child_editor_main(int argc, char** argv, ChildIpcContext* ipc)
{
    const char* title = "Texteditor [OOP]";
    int x = 160, y = 100, w = 540, h = 380;
    const char* path = "/tmp/myos_editor_oop.txt";
    if (argc > 0 && argv && argv[0] && argv[0][0]) title = argv[0];
    if (argc > 1 && argv[1]) x = atoi(argv[1]);
    if (argc > 2 && argv[2]) y = atoi(argv[2]);
    if (argc > 3 && argv[3]) w = atoi(argv[3]);
    if (argc > 4 && argv[4]) h = atoi(argv[4]);
    if (argc > 5 && argv[5] && argv[5][0]) path = argv[5];
    if (w < 300) w = 300;
    if (h < 220) h = 220;

    memset(&g_ChildEditor, 0, sizeof(g_ChildEditor));
    snprintf(g_ChildEditor.path, sizeof(g_ChildEditor.path), "%s", path);
    snprintf(g_ChildEditor.name, sizeof(g_ChildEditor.name), "%.95s", child_editor_basename(path));
    child_editor_load(&g_ChildEditor);

    child_shared_update(ipc, "editor-runtime-start", argc, argv, 0);
    MyGuiIpcRuntimeAttach(ipc);
    WNDCLASSEXA wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = child_editor_wndproc;
    wc.lpszClassName = "myOS.Editor";
    ATOM atom = RegisterClassExA(&wc);
    HWND hwnd = atom ? CreateWindowExA(0, wc.lpszClassName, title, 0, x, y, w, h, 0, NULL, NULL, NULL) : 0;
    if (hwnd) { child_editor_wndproc(hwnd, WM_CREATE, 0, 0); child_editor_publish(ipc, WM_PAINT, "editor window created"); }
    child_gui_initial_ready(ipc, hwnd, "editor WM_CREATE/first paint complete; initial OOP visual ready");
    child_ipc_send(ipc, MYOS_IPC_OP_PING, (uint32_t)hwnd, "v70 editor oop started");
    printf("[v169 child pid=%ld] OOP editor WinMain title='%s' path='%s' hwnd=%u\n", (long)getpid(), title, path, (unsigned)hwnd);
    fflush(stdout);
    uint32_t heartbeat = 0;
    while (hwnd && !ipc->close_seen) {
        MSG msg;
        if (GetMessageA(&msg, 0, 0, 0)) {
            if (!DispatchMessageA(&msg)) break;
        }
        child_shared_update(ipc, "editor-message-loop", argc, argv, 0);
        if ((heartbeat++ % 30u) == 0u) child_ipc_send(ipc, MYOS_IPC_OP_PING, heartbeat, "v70 editor heartbeat");
    }
    child_editor_publish(ipc, WM_CLOSE, "editor exiting");
    child_shared_update(ipc, ipc->close_seen ? "editor-close-seen" : "editor-exiting", argc, argv, 64);
    child_ipc_send(ipc, MYOS_IPC_OP_EXIT, 64, ipc->close_seen ? "editor WM_CLOSE exit report" : "editor exit report");
    return 64;
}


/* v66: out-of-process PaintLab.
   This stresses mouse capture, dense WM_MOUSEMOVE traffic, InvalidateRect and
   GDI line commands across the process boundary. The stroke state lives in the
   Linux child; the parent only interprets the generic GDI buffer. */
#define CHILD_PAINT_MAX_SEGMENTS 180

typedef struct ChildPaintSegment { int x0, y0, x1, y1; uint32_t color; } ChildPaintSegment;
typedef struct ChildPaintRect { int x, y, w, h; } ChildPaintRect;
typedef struct ChildPaintLayout { ChildPaintRect toolbar, clear_btn, canvas; } ChildPaintLayout;
typedef struct ChildPaintState {
    HWND hwnd;
    int drawing;
    int last_x;
    int last_y;
    uint32_t revision;
    uint32_t move_count;
    uint32_t clear_count;
    uint32_t segments;
    ChildPaintSegment seg[CHILD_PAINT_MAX_SEGMENTS];
    char status[96];
} ChildPaintState;

static ChildPaintState g_ChildPaint;

static void child_paint_layout(ChildPaintLayout* l, int cw, int ch)
{
    if (!l) return;
    memset(l, 0, sizeof(*l));
    l->toolbar.x = 0; l->toolbar.y = 0; l->toolbar.w = cw; l->toolbar.h = 40;
    l->clear_btn.x = 10; l->clear_btn.y = 8; l->clear_btn.w = 72; l->clear_btn.h = 24;
    l->canvas.x = 10; l->canvas.y = 48; l->canvas.w = cw - 20; l->canvas.h = ch - 76;
    if (l->canvas.w < 40) l->canvas.w = 40;
    if (l->canvas.h < 40) l->canvas.h = 40;
}

static int child_paint_in_rect(int x, int y, ChildPaintRect r)
{
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

static int child_paint_clamp_to_canvas_x(int x, ChildPaintRect r)
{
    if (x < r.x) return r.x;
    if (x >= r.x + r.w) return r.x + r.w - 1;
    return x;
}

static int child_paint_clamp_to_canvas_y(int y, ChildPaintRect r)
{
    if (y < r.y) return r.y;
    if (y >= r.y + r.h) return r.y + r.h - 1;
    return y;
}

static void child_paint_screen_to_client(ChildIpcContext* ipc, WPARAM wp, LPARAM lp, int* mx, int* my)
{
    (void)ipc;
    (void)wp;
    if (mx) *mx = GET_X_LPARAM(lp);
    if (my) *my = GET_Y_LPARAM(lp);
}

static void child_paint_add_segment(ChildPaintState* p, int x0, int y0, int x1, int y1, uint32_t color)
{
    if (!p) return;
    if (p->segments >= CHILD_PAINT_MAX_SEGMENTS) {
        memmove(&p->seg[0], &p->seg[1], sizeof(p->seg[0]) * (CHILD_PAINT_MAX_SEGMENTS - 1));
        p->segments = CHILD_PAINT_MAX_SEGMENTS - 1;
    }
    ChildPaintSegment* s = &p->seg[p->segments++];
    s->x0 = x0; s->y0 = y0; s->x1 = x1; s->y1 = y1; s->color = color;
}

static void child_paint_render_gdi(ChildIpcContext* ipc, UINT reason, const char* status)
{
    if (!ipc || !ipc->shared) return;
    ChildPaintState* p = &g_ChildPaint;
    int cw = (int)ipc->shared->gui_w - 2;
    int ch = (int)ipc->shared->gui_h - 24 - 1;
    if (cw < 180) cw = 180;
    if (ch < 120) ch = 120;
    ChildPaintLayout l;
    child_paint_layout(&l, cw, ch);
    child_gdi_reset(ipc, cw, ch, reason, status ? status : "paint WM_PAINT/GDI");

    child_gdi_fill(ipc, 0, 0, cw, ch, CHILD_COLOR(12, 14, 24));
    child_gdi_fill(ipc, l.toolbar.x, l.toolbar.y, l.toolbar.w, l.toolbar.h, CHILD_COLOR(20, 24, 42));
    child_gdi_rect(ipc, l.toolbar.x, l.toolbar.y, l.toolbar.w, l.toolbar.h, CHILD_COLOR(55, 70, 110));
    child_gdi_fill(ipc, l.clear_btn.x, l.clear_btn.y, l.clear_btn.w, l.clear_btn.h, CHILD_COLOR(70, 45, 48));
    child_gdi_rect(ipc, l.clear_btn.x, l.clear_btn.y, l.clear_btn.w, l.clear_btn.h, CHILD_COLOR(130, 90, 95));
    child_gdi_text(ipc, l.clear_btn.x, l.clear_btn.y, l.clear_btn.w, l.clear_btn.h, "Clear", CHILD_COLOR(255,255,255), MYOS_GDI_TEXT_CENTER | MYOS_GDI_TEXT_VCENTER);
    child_gdi_text(ipc, 94, 14, cw - 104, 12, "PaintLab [OOP] - drag in canvas, child owns strokes", CHILD_COLOR(185,225,255), MYOS_GDI_TEXT_LEFT);

    child_gdi_fill(ipc, l.canvas.x, l.canvas.y, l.canvas.w, l.canvas.h, CHILD_COLOR(5, 7, 11));
    child_gdi_rect(ipc, l.canvas.x, l.canvas.y, l.canvas.w, l.canvas.h, CHILD_COLOR(80, 90, 130));
    uint32_t max_lines = MYOS_GDI_MAX_COMMANDS > 24 ? MYOS_GDI_MAX_COMMANDS - 24 : 0;
    uint32_t start = p->segments > max_lines ? p->segments - max_lines : 0;
    for (uint32_t i = start; i < p->segments; i++) {
        child_gdi_line(ipc, p->seg[i].x0, p->seg[i].y0, p->seg[i].x1, p->seg[i].y1, p->seg[i].color);
    }

    char line[128];
    snprintf(line, sizeof(line), "seg=%u move=%u cap=%u/%u down=%u last=(%d,%d)",
             (unsigned)p->segments, (unsigned)p->move_count,
             (unsigned)ipc->shared->paint_capture_count, (unsigned)ipc->shared->paint_release_count,
             (unsigned)p->drawing, p->last_x, p->last_y);
    child_gdi_text_n(ipc, 10, ch - 18, cw - 20, 12, line, sizeof(line), CHILD_COLOR(160,230,180), MYOS_GDI_TEXT_LEFT);

    ipc->shared->paint_enabled = 1;
    ipc->shared->paint_revision = ++p->revision;
    ipc->shared->paint_segments = p->segments;
    ipc->shared->paint_mouse_down = p->drawing ? 1u : 0u;
    ipc->shared->paint_move_count = p->move_count;
    ipc->shared->paint_clear_count = p->clear_count;
    ipc->shared->paint_last_x = p->last_x;
    ipc->shared->paint_last_y = p->last_y;
    snprintf(ipc->shared->paint_status, sizeof(ipc->shared->paint_status), "%s", status ? status : p->status);
    snprintf(ipc->shared->gui_runtime_status, sizeof(ipc->shared->gui_runtime_status), "%s", ipc->shared->paint_status);
    ipc->shared->gdi_sequence++;
    ipc->shared->gdi_paint_count++;
}

static void child_paint_publish(ChildIpcContext* ipc, UINT msg, const char* status)
{
    if (!ipc || !ipc->shared) return;
    snprintf(g_ChildPaint.status, sizeof(g_ChildPaint.status), "%s", status ? status : "paint-state");
    child_paint_render_gdi(ipc, msg, g_ChildPaint.status);
}

static LRESULT child_paint_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    ChildIpcContext* ipc = g_GuiIpcRuntime;
    ChildPaintState* p = &g_ChildPaint;
    if (msg == WM_CREATE) {
        memset(p, 0, sizeof(*p));
        p->hwnd = hwnd;
        p->last_x = -1; p->last_y = -1;
        child_paint_publish(ipc, msg, "paint WM_CREATE");
        return 0;
    }
    if (msg == WM_WINDOWPOSCHANGED || msg == WM_PAINT) {
        child_paint_publish(ipc, msg, msg == WM_PAINT ? "paint WM_PAINT -> GDI" : "paint resize/move repaint");
        return 0;
    }
    if (msg == WM_LBUTTONDOWN) {
        if (!ipc || !ipc->shared) return 0;
        int mx = 0, my = 0;
        child_paint_screen_to_client(ipc, wp, lp, &mx, &my);
        ChildPaintLayout l;
        child_paint_layout(&l, (int)ipc->shared->gui_w - 2, (int)ipc->shared->gui_h - 25);
        if (child_paint_in_rect(mx, my, l.clear_btn)) {
            p->segments = 0;
            p->clear_count++;
            p->drawing = 0;
            p->last_x = mx; p->last_y = my;
            child_paint_publish(ipc, msg, "paint clear button");
            InvalidateRect(hwnd, NULL, TRUE);
            return 0;
        }
        if (child_paint_in_rect(mx, my, l.canvas)) {
            p->drawing = 1;
            p->last_x = child_paint_clamp_to_canvas_x(mx, l.canvas);
            p->last_y = child_paint_clamp_to_canvas_y(my, l.canvas);
            SetCapture(hwnd);
            child_paint_add_segment(p, p->last_x, p->last_y, p->last_x + 1, p->last_y, CHILD_COLOR(255, 230, 120));
            child_paint_publish(ipc, msg, "paint begin stroke SetCapture");
            InvalidateRect(hwnd, NULL, TRUE);
        }
        return 0;
    }
    if (msg == WM_MOUSEMOVE) {
        if (!ipc || !ipc->shared || !p->drawing) return 0;
        int mx = 0, my = 0;
        child_paint_screen_to_client(ipc, wp, lp, &mx, &my);
        ChildPaintLayout l;
        child_paint_layout(&l, (int)ipc->shared->gui_w - 2, (int)ipc->shared->gui_h - 25);
        mx = child_paint_clamp_to_canvas_x(mx, l.canvas);
        my = child_paint_clamp_to_canvas_y(my, l.canvas);
        if (mx != p->last_x || my != p->last_y) {
            child_paint_add_segment(p, p->last_x, p->last_y, mx, my, CHILD_COLOR(120, 220, 255));
            p->last_x = mx; p->last_y = my; p->move_count++;
            child_paint_publish(ipc, msg, "paint drag WM_MOUSEMOVE");
            InvalidateRect(hwnd, NULL, TRUE);
        }
        return 0;
    }
    if (msg == WM_LBUTTONUP) {
        if (!ipc || !ipc->shared) return 0;
        int mx = 0, my = 0;
        child_paint_screen_to_client(ipc, wp, lp, &mx, &my);
        ChildPaintLayout l;
        child_paint_layout(&l, (int)ipc->shared->gui_w - 2, (int)ipc->shared->gui_h - 25);
        mx = child_paint_clamp_to_canvas_x(mx, l.canvas);
        my = child_paint_clamp_to_canvas_y(my, l.canvas);
        if (p->drawing) {
            child_paint_add_segment(p, p->last_x, p->last_y, mx, my, CHILD_COLOR(120, 220, 255));
            p->last_x = mx; p->last_y = my; p->drawing = 0;
            ReleaseCapture();
            child_paint_publish(ipc, msg, "paint end stroke ReleaseCapture");
            InvalidateRect(hwnd, NULL, TRUE);
        }
        return 0;
    }
    if (msg == WM_CLOSE) { if (ipc) ipc->close_seen = 1; child_paint_publish(ipc, msg, "paint WM_CLOSE"); return 0; }
    return 0;
}

static int child_paint_main(int argc, char** argv, ChildIpcContext* ipc)
{
    const char* title = "PaintLab [OOP]";
    int x = 180, y = 120, w = 560, h = 380;
    if (argc > 0 && argv && argv[0] && argv[0][0]) title = argv[0];
    if (argc > 1 && argv[1]) x = atoi(argv[1]);
    if (argc > 2 && argv[2]) y = atoi(argv[2]);
    if (argc > 3 && argv[3]) w = atoi(argv[3]);
    if (argc > 4 && argv[4]) h = atoi(argv[4]);
    if (w < 280) w = 280;
    if (h < 220) h = 220;

    child_shared_update(ipc, "paint-runtime-start", argc, argv, 0);
    MyGuiIpcRuntimeAttach(ipc);
    WNDCLASSEXA wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = child_paint_wndproc;
    wc.lpszClassName = "myOS.PaintLab";
    ATOM atom = RegisterClassExA(&wc);
    HWND hwnd = atom ? CreateWindowExA(0, wc.lpszClassName, title, 0, x, y, w, h, 0, NULL, NULL, NULL) : 0;
    if (hwnd) { child_paint_wndproc(hwnd, WM_CREATE, 0, 0); child_paint_publish(ipc, WM_PAINT, "paint window created"); }
    child_gui_initial_ready(ipc, hwnd, "paint WM_CREATE/first paint complete; initial OOP visual ready");
    child_ipc_send(ipc, MYOS_IPC_OP_PING, (uint32_t)hwnd, "v70 paint oop started");
    printf("[v169 child pid=%ld] OOP paint WinMain title='%s' hwnd=%u\n", (long)getpid(), title, (unsigned)hwnd);
    fflush(stdout);
    uint32_t heartbeat = 0;
    while (hwnd && !ipc->close_seen) {
        MSG msg;
        if (GetMessageA(&msg, 0, 0, 0)) {
            if (!DispatchMessageA(&msg)) break;
        }
        child_shared_update(ipc, "paint-message-loop", argc, argv, 0);
        if ((heartbeat++ % 30u) == 0u) child_ipc_send(ipc, MYOS_IPC_OP_PING, heartbeat, "v70 paint heartbeat");
    }
    child_paint_publish(ipc, WM_CLOSE, "paint exiting");
    child_shared_update(ipc, ipc->close_seen ? "paint-close-seen" : "paint-exiting", argc, argv, 65);
    child_ipc_send(ipc, MYOS_IPC_OP_EXIT, 65, ipc->close_seen ? "paint WM_CLOSE exit report" : "paint exit report");
    return 65;
}



/* v165: out-of-process DragLab.  The old DragLab was one of the remaining
   parent-process WinMain islands.  This child keeps the drag/capture state in
   the Linux child process and publishes only scalar GDI commands/status to the
   parent compositor. */
#define CHILD_DRAG_LOG_LINES 10
#define CHILD_DRAG_LOG_CHARS 96

typedef struct ChildDragState {
    HWND hwnd;
    uint32_t revision;
    int boxX, boxY, boxW, boxH;
    int targetX, targetY, targetW, targetH;
    int dragging;
    int capActive;
    int dragOffX, dragOffY;
    int mouseClientX, mouseClientY;
    uint32_t captureCount;
    uint32_t releaseCount;
    uint32_t moveCount;
    uint32_t dropCount;
    uint32_t cancelCount;
    char status[128];
    char log[CHILD_DRAG_LOG_LINES][CHILD_DRAG_LOG_CHARS];
    int logCount;
} ChildDragState;

static ChildDragState g_ChildDrag;

static int child_drag_inside(int x, int y, int rx, int ry, int rw, int rh)
{
    return x >= rx && x < rx + rw && y >= ry && y < ry + rh;
}

static void child_drag_reset_box(ChildDragState* d)
{
    if (!d) return;
    d->boxX = 48; d->boxY = 120; d->boxW = 90; d->boxH = 54;
    d->targetX = 410; d->targetY = 104; d->targetW = 170; d->targetH = 110;
}

static void child_drag_log(ChildDragState* d, const char* s)
{
    if (!d || !s) return;
    if (d->logCount < CHILD_DRAG_LOG_LINES) {
        child_copy_cstr_bounded(d->log[d->logCount++], sizeof(d->log[0]), s);
        return;
    }
    memmove(&d->log[0], &d->log[1], sizeof(d->log[0]) * (CHILD_DRAG_LOG_LINES - 1));
    child_copy_cstr_bounded(d->log[CHILD_DRAG_LOG_LINES - 1], sizeof(d->log[0]), s);
}

static void child_drag_publish(ChildIpcContext* ipc, UINT reason, const char* status)
{
    if (!ipc || !ipc->shared) return;
    ChildDragState* d = &g_ChildDrag;
    if (status && status != d->status) snprintf(d->status, sizeof(d->status), "%s", status);
    int cw = (int)ipc->shared->gui_w - 2;
    int ch = (int)ipc->shared->gui_h - 25;
    if (cw < 520) cw = 520;
    if (ch < 300) ch = 300;

    char gdiStatus[96];
    child_copy_cstr_bounded(gdiStatus, sizeof(gdiStatus), d->status[0] ? d->status : "draglab oop");
    child_gdi_reset(ipc, cw, ch, reason, gdiStatus);
    child_gdi_fill(ipc, 0, 0, cw, ch, CHILD_COLOR(8, 8, 18));

    struct Btn { int x,y,w,h; const char* t; } btns[] = {
        { 8, 8, 112, 20, "Capture" }, { 128, 8, 112, 20, "Release" },
        { 248, 8, 112, 20, "Reset" }, { 368, 8, 112, 20, "Cancel" },
    };
    for (unsigned i = 0; i < sizeof(btns)/sizeof(btns[0]); ++i) {
        child_gdi_fill(ipc, btns[i].x, btns[i].y, btns[i].w, btns[i].h, CHILD_COLOR(45, 50, 70));
        child_gdi_rect(ipc, btns[i].x, btns[i].y, btns[i].w, btns[i].h, CHILD_COLOR(120, 140, 175));
        child_gdi_text(ipc, btns[i].x, btns[i].y, btns[i].w, btns[i].h, btns[i].t, CHILD_COLOR(245,245,255), MYOS_GDI_TEXT_CENTER | MYOS_GDI_TEXT_VCENTER);
    }

    child_gdi_fill(ipc, d->targetX, d->targetY, d->targetW, d->targetH, CHILD_COLOR(28, 44, 34));
    child_gdi_rect(ipc, d->targetX, d->targetY, d->targetW, d->targetH, CHILD_COLOR(90, 190, 120));
    child_gdi_text(ipc, d->targetX + 14, d->targetY + 14, d->targetW - 28, 14, "DROP TARGET", CHILD_COLOR(160,255,180), MYOS_GDI_TEXT_LEFT);
    child_gdi_text(ipc, d->targetX + 14, d->targetY + 34, d->targetW - 28, 14, "release box here", CHILD_COLOR(190,220,190), MYOS_GDI_TEXT_LEFT);

    child_gdi_fill(ipc, d->boxX, d->boxY, d->boxW, d->boxH, d->dragging ? CHILD_COLOR(80,120,210) : CHILD_COLOR(60,80,150));
    child_gdi_rect(ipc, d->boxX, d->boxY, d->boxW, d->boxH, CHILD_COLOR(255,255,255));
    child_gdi_text(ipc, d->boxX, d->boxY, d->boxW, d->boxH, "DRAG ME", CHILD_COLOR(255,255,255), MYOS_GDI_TEXT_CENTER | MYOS_GDI_TEXT_VCENTER);

    char line[160];
    snprintf(line, sizeof(line), "OOP pid=%u hwnd=0x%x capture=%s dragging=%s mouse=(%d,%d)",
             (unsigned)ipc->shared->child_pid, (unsigned)d->hwnd, d->capActive ? "yes" : "no",
             d->dragging ? "yes" : "no", d->mouseClientX, d->mouseClientY);
    child_gdi_text_n(ipc, 8, 238, cw - 16, 14, line, sizeof(line), CHILD_COLOR(120,255,170), MYOS_GDI_TEXT_LEFT);
    snprintf(line, sizeof(line), "captures=%u releases=%u moves=%u drops=%u cancels=%u box=(%d,%d)",
             (unsigned)d->captureCount, (unsigned)d->releaseCount, (unsigned)d->moveCount,
             (unsigned)d->dropCount, (unsigned)d->cancelCount, d->boxX, d->boxY);
    child_gdi_text_n(ipc, 8, 258, cw - 16, 14, line, sizeof(line), CHILD_COLOR(160,210,255), MYOS_GDI_TEXT_LEFT);
    snprintf(line, sizeof(line), "Status: %.100s", d->status[0] ? d->status : "-");
    child_gdi_text_n(ipc, 8, 278, cw - 16, 14, line, sizeof(line), CHILD_COLOR(255,230,160), MYOS_GDI_TEXT_LEFT);

    int log_y = 304;
    child_gdi_rect(ipc, 8, log_y, cw - 16, ch - log_y - 8, CHILD_COLOR(70,80,115));
    child_gdi_text(ipc, 14, log_y + 8, cw - 28, 14, "Capture / DragDrop log [OOP child-owned]", CHILD_COLOR(255,255,255), MYOS_GDI_TEXT_LEFT);
    for (int i = 0; i < d->logCount && log_y + 28 + i * 15 < ch - 10; ++i)
        child_gdi_text_n(ipc, 14, log_y + 28 + i * 15, cw - 28, 12, d->log[i], sizeof(d->log[0]), CHILD_COLOR(240,240,255), MYOS_GDI_TEXT_LEFT);

    ipc->shared->paint_enabled = 1;
    ipc->shared->paint_revision = ++d->revision;
    ipc->shared->paint_mouse_down = d->dragging ? 1u : 0u;
    ipc->shared->paint_capture_count = d->captureCount;
    ipc->shared->paint_release_count = d->releaseCount;
    ipc->shared->paint_move_count = d->moveCount;
    ipc->shared->paint_last_x = d->mouseClientX;
    ipc->shared->paint_last_y = d->mouseClientY;
    child_copy_cstr_bounded(ipc->shared->paint_status, sizeof(ipc->shared->paint_status), d->status[0] ? d->status : "draglab oop");
    snprintf(ipc->shared->gui_runtime_status, sizeof(ipc->shared->gui_runtime_status), "%s", ipc->shared->paint_status);
    ipc->shared->gdi_sequence++;
    ipc->shared->gdi_paint_count++;
}

static LRESULT child_draglab_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    (void)wp;
    ChildIpcContext* ipc = g_GuiIpcRuntime;
    ChildDragState* d = &g_ChildDrag;
    if (msg == WM_CREATE) {
        memset(d, 0, sizeof(*d));
        d->hwnd = hwnd;
        child_drag_reset_box(d);
        snprintf(d->status, sizeof(d->status), "DragLab OOP ready: state lives in child process");
        child_drag_log(d, d->status);
        child_drag_publish(ipc, msg, d->status);
        return 0;
    }
    if (msg == WM_PAINT || msg == WM_WINDOWPOSCHANGED || msg == WM_SIZE) {
        child_drag_publish(ipc, msg, msg == WM_PAINT ? "DragLab WM_PAINT" : "DragLab geometry repaint");
        return 0;
    }
    if (msg == WM_LBUTTONDOWN) {
        int cx = GET_X_LPARAM(lp), cy = GET_Y_LPARAM(lp);
        d->mouseClientX = cx; d->mouseClientY = cy;
        if (cy >= 8 && cy < 28) {
            if (cx >= 8 && cx < 120) {
                SetCapture(hwnd); d->capActive = 1; d->captureCount++;
                snprintf(d->status, sizeof(d->status), "SetCapture requested from child");
                child_drag_log(d, d->status); child_drag_publish(ipc, msg, d->status); return 0;
            }
            if (cx >= 128 && cx < 240) {
                ReleaseCapture(); d->capActive = 0; d->dragging = 0; d->releaseCount++;
                snprintf(d->status, sizeof(d->status), "ReleaseCapture requested from child");
                child_drag_log(d, d->status); child_drag_publish(ipc, msg, d->status); return 0;
            }
            if (cx >= 248 && cx < 360) {
                child_drag_reset_box(d); d->dragging = 0;
                snprintf(d->status, sizeof(d->status), "Reset: box returned to source position");
                child_drag_log(d, d->status); child_drag_publish(ipc, msg, d->status); return 0;
            }
            if (cx >= 368 && cx < 480) {
                ReleaseCapture(); d->capActive = 0; d->dragging = 0; d->cancelCount++;
                snprintf(d->status, sizeof(d->status), "Cancel drag -> ReleaseCapture");
                child_drag_log(d, d->status); child_drag_publish(ipc, msg, d->status); return 0;
            }
        }
        if (child_drag_inside(cx, cy, d->boxX, d->boxY, d->boxW, d->boxH)) {
            d->dragging = 1;
            d->dragOffX = cx - d->boxX;
            d->dragOffY = cy - d->boxY;
            d->capActive = 1;
            d->captureCount++;
            SetCapture(hwnd);
            snprintf(d->status, sizeof(d->status), "Begin drag in child: SetCapture hwnd=0x%x", (unsigned)hwnd);
            child_drag_log(d, d->status);
            child_drag_publish(ipc, msg, d->status);
        }
        return 0;
    }
    if (msg == WM_MOUSEMOVE) {
        int cx = GET_X_LPARAM(lp), cy = GET_Y_LPARAM(lp);
        d->mouseClientX = cx; d->mouseClientY = cy;
        if (d->dragging) {
            d->boxX = cx - d->dragOffX;
            d->boxY = cy - d->dragOffY;
            if (d->boxX < 8) d->boxX = 8;
            if (d->boxY < 48) d->boxY = 48;
            int cw = ipc && ipc->shared ? ((int)ipc->shared->gui_w - 2) : 640;
            int ch = ipc && ipc->shared ? ((int)ipc->shared->gui_h - 25) : 365;
            int maxBoxX = cw - d->boxW - 24;
            int maxBoxY = ch - d->boxH - 28;
            if (maxBoxX < 8) maxBoxX = 8;
            if (maxBoxY < 48) maxBoxY = 48;
            if (d->boxX > maxBoxX) d->boxX = maxBoxX;
            if (d->boxY > maxBoxY) d->boxY = maxBoxY;
            d->moveCount++;
            snprintf(d->status, sizeof(d->status), "WM_MOUSEMOVE captured in child: client=(%d,%d)", cx, cy);
            child_drag_publish(ipc, msg, d->status);
        }
        return 0;
    }
    if (msg == WM_LBUTTONUP) {
        int cx = GET_X_LPARAM(lp), cy = GET_Y_LPARAM(lp);
        d->mouseClientX = cx; d->mouseClientY = cy;
        int wasDrag = d->dragging;
        d->dragging = 0;
        int dropped = child_drag_inside(d->boxX + d->boxW / 2, d->boxY + d->boxH / 2, d->targetX, d->targetY, d->targetW, d->targetH);
        if (wasDrag && dropped) d->dropCount++;
        ReleaseCapture(); d->capActive = 0; d->releaseCount++;
        snprintf(d->status, sizeof(d->status), "%s: WM_LBUTTONUP client=(%d,%d) drop=%s", wasDrag ? "Drop" : "MouseUp", cx, cy, (wasDrag && dropped) ? "TARGET" : "no");
        child_drag_log(d, d->status);
        child_drag_publish(ipc, msg, d->status);
        return 0;
    }
    if (msg == WM_CAPTURECHANGED || msg == WM_CANCELMODE) {
        int hadDrag = d->dragging;
        d->capActive = 0;
        d->dragging = 0;
        if (msg == WM_CANCELMODE || hadDrag) {
            snprintf(d->status, sizeof(d->status), msg == WM_CAPTURECHANGED ? "WM_CAPTURECHANGED in child" : "WM_CANCELMODE in child");
            child_drag_log(d, d->status);
            child_drag_publish(ipc, msg, d->status);
        } else {
            /* v166: parent proxy releases capture after forwarding
               WM_LBUTTONUP.  Keep the already-published Drop/MouseUp verdict
               visible; this notification is still logged and the state line
               already shows capture=no from the button-up handler. */
            child_drag_log(d, msg == WM_CAPTURECHANGED ? "WM_CAPTURECHANGED in child" : "WM_CANCELMODE in child");
            child_drag_publish(ipc, msg, d->status);
        }
        return 0;
    }
    if (msg == WM_CLOSE) {
        if (ipc) ipc->close_seen = 1;
        child_drag_publish(ipc, msg, "DragLab WM_CLOSE");
        return 0;
    }
    return 0;
}

static int child_draglab_main(int argc, char** argv, ChildIpcContext* ipc)
{
    const char* title = "DragLab [OOP]";
    int x = 240, y = 160, w = 640, h = 390;
    if (argc > 0 && argv && argv[0] && argv[0][0]) title = argv[0];
    if (argc > 1 && argv[1]) x = atoi(argv[1]);
    if (argc > 2 && argv[2]) y = atoi(argv[2]);
    if (argc > 3 && argv[3]) w = atoi(argv[3]);
    if (argc > 4 && argv[4]) h = atoi(argv[4]);
    if (w < 520) w = 520;
    if (h < 330) h = 330;

    child_shared_update(ipc, "draglab-runtime-start", argc, argv, 0);
    MyGuiIpcRuntimeAttach(ipc);
    WNDCLASSEXA wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = child_draglab_wndproc;
    wc.lpszClassName = "myOS.DragLab.OOP";
    ATOM atom = RegisterClassExA(&wc);
    HWND hwnd = atom ? CreateWindowExA(0, wc.lpszClassName, title, 0, x, y, w, h, 0, NULL, NULL, NULL) : 0;
    if (hwnd) { child_draglab_wndproc(hwnd, WM_CREATE, 0, 0); child_drag_publish(ipc, WM_PAINT, "DragLab OOP window created"); }
    child_gui_initial_ready(ipc, hwnd, "draglab WM_CREATE/first paint complete; initial OOP visual ready");
    child_ipc_send(ipc, MYOS_IPC_OP_PING, (uint32_t)hwnd, "v169 draglab oop started");
    printf("[v169 child pid=%ld] OOP draglab WinMain title='%s' hwnd=%u\n", (long)getpid(), title, (unsigned)hwnd);
    fflush(stdout);
    uint32_t heartbeat = 0;
    while (hwnd && !ipc->close_seen) {
        MSG msg;
        if (GetMessageA(&msg, 0, 0, 0)) {
            if (!DispatchMessageA(&msg)) break;
        }
        child_shared_update(ipc, "draglab-message-loop", argc, argv, 0);
        if ((heartbeat++ % 30u) == 0u) child_ipc_send(ipc, MYOS_IPC_OP_PING, heartbeat, "v169 draglab heartbeat");
    }
    child_drag_publish(ipc, WM_CLOSE, "DragLab exiting");
    child_shared_update(ipc, ipc->close_seen ? "draglab-close-seen" : "draglab-exiting", argc, argv, 66);
    child_ipc_send(ipc, MYOS_IPC_OP_EXIT, 66, ipc->close_seen ? "draglab WM_CLOSE exit report" : "draglab exit report");
    return 66;
}


/* v66: out-of-process ControlLab proving cross-process child-HWNDs.
   The top-level WndProc lives in the Linux child.  It creates real child HWNDs
   by calling CreateWindowExA(WS_CHILD|WS_VISIBLE, "BUTTON", ...).  The parent
   creates those HWNDs under the proxy top-level window; mouse hits can target
   the child HWND, and the child converts button up into WM_COMMAND. */
typedef struct ChildControlLabState {
    HWND hwnd;
    HWND button;
    HWND toggle;
    HWND staticText;
    uint32_t revision;
    uint32_t clicks;
    uint32_t commands;
    int toggled;
    char status[96];
} ChildControlLabState;

static ChildControlLabState g_ChildControlLab;

static void child_controllab_render(ChildIpcContext* ipc, UINT reason, const char* status)
{
    if (!ipc || !ipc->shared) return;
    int cw = (int)ipc->shared->gui_w - 2;
    int ch = (int)ipc->shared->gui_h - 25;
    if (cw < 180) cw = 180;
    if (ch < 110) ch = 110;
    child_gdi_reset(ipc, cw, ch, reason, status ? status : "controllab paint");
    child_gdi_fill(ipc, 0, 0, cw, ch, CHILD_COLOR(18,22,35));
    child_gdi_rect(ipc, 8, 8, cw - 16, ch - 16, CHILD_COLOR(70,100,150));
    child_gdi_text(ipc, 18, 20, cw - 36, 16, "v70 ControlLab [OOP]", CHILD_COLOR(185,230,255), MYOS_GDI_TEXT_LEFT);
    child_gdi_text(ipc, 18, 42, cw - 36, 16, "Child creates BUTTON/STATIC HWNDs via IPC", CHILD_COLOR(210,210,235), MYOS_GDI_TEXT_LEFT);
    char line[120];
    snprintf(line, sizeof(line), "top=%u button=%u toggle=%u static=%u", (unsigned)g_ChildControlLab.hwnd, (unsigned)g_ChildControlLab.button, (unsigned)g_ChildControlLab.toggle, (unsigned)g_ChildControlLab.staticText);
    child_gdi_text_n(ipc, 18, 122, cw - 36, 14, line, sizeof(line), CHILD_COLOR(190,255,210), MYOS_GDI_TEXT_LEFT);
    snprintf(line, sizeof(line), "WM_COMMAND=%u clicks=%u toggle=%s", (unsigned)g_ChildControlLab.commands, (unsigned)g_ChildControlLab.clicks, g_ChildControlLab.toggled ? "ON" : "OFF");
    child_gdi_text_n(ipc, 18, 140, cw - 36, 14, line, sizeof(line), CHILD_COLOR(255,230,170), MYOS_GDI_TEXT_LEFT);
    child_gdi_text_n(ipc, 18, ch - 24, cw - 36, 14, g_ChildControlLab.status, sizeof(g_ChildControlLab.status), CHILD_COLOR(170,220,255), MYOS_GDI_TEXT_LEFT);

    ipc->shared->child_hwnd_command_count = g_ChildControlLab.commands;
    ipc->shared->child_hwnd_click_count = g_ChildControlLab.clicks;
    ipc->shared->child_hwnd_last_msg = reason;
    snprintf(ipc->shared->child_hwnd_status, sizeof(ipc->shared->child_hwnd_status), "%s", status ? status : g_ChildControlLab.status);
    ipc->shared->gdi_sequence++;
    ipc->shared->gdi_paint_count++;
}

static void child_controllab_publish(ChildIpcContext* ipc, UINT reason, const char* status)
{
    g_ChildControlLab.revision++;
    if (!status) {
        child_copy_cstr_bounded(g_ChildControlLab.status, sizeof(g_ChildControlLab.status), "controllab");
    } else if (status != g_ChildControlLab.status) {
        child_copy_cstr_bounded(g_ChildControlLab.status, sizeof(g_ChildControlLab.status), status);
    }
    child_controllab_render(ipc, reason, g_ChildControlLab.status);
}

static LRESULT child_controllab_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    (void)lp;
    ChildIpcContext* ipc = g_GuiIpcRuntime;
    if (msg == WM_CREATE) {
        if (g_ChildControlLab.hwnd)
            return 0; /* queued duplicate top/control WM_CREATE; keep child state intact */
        memset(&g_ChildControlLab, 0, sizeof(g_ChildControlLab));
        g_ChildControlLab.hwnd = hwnd;
        snprintf(g_ChildControlLab.status, sizeof(g_ChildControlLab.status), "WM_CREATE top-level ready");
        child_controllab_publish(ipc, msg, "ControlLab top-level created");
        return 0;
    }
    if (msg == WM_PAINT || msg == WM_WINDOWPOSCHANGED) {
        child_controllab_publish(ipc, msg, msg == WM_PAINT ? "ControlLab WM_PAINT" : "ControlLab move/resize repaint");
        return 0;
    }
    if (msg == WM_LBUTTONUP && (hwnd == g_ChildControlLab.button || hwnd == g_ChildControlLab.toggle)) {
        uint16_t id = (hwnd == g_ChildControlLab.button) ? 101u : 102u;
        g_ChildControlLab.clicks++;
        if (id == 102u) g_ChildControlLab.toggled = !g_ChildControlLab.toggled;
        snprintf(g_ChildControlLab.status, sizeof(g_ChildControlLab.status), "child HWND %u click -> PostMessage WM_COMMAND", (unsigned)id);
        PostMessageA(g_ChildControlLab.hwnd, WM_COMMAND, MAKEWPARAM(id, BN_CLICKED), (LPARAM)hwnd);
        child_controllab_publish(ipc, msg, g_ChildControlLab.status);
        return 0;
    }
    if (msg == WM_COMMAND) {
        uint16_t id = LOWORD(wp);
        uint16_t code = HIWORD(wp);
        g_ChildControlLab.commands++;
        if (code == BN_CLICKED && (id == 101u || id == 102u)) {
            g_ChildControlLab.clicks++;
            if (id == 102u) g_ChildControlLab.toggled = !g_ChildControlLab.toggled;
        }
        snprintf(g_ChildControlLab.status, sizeof(g_ChildControlLab.status), "parent got WM_COMMAND id=%u code=%u lParam=0x%llx", (unsigned)id, (unsigned)code, (unsigned long long)lp);
        child_controllab_publish(ipc, msg, g_ChildControlLab.status);
        return 0;
    }
    if (msg == WM_CLOSE) {
        if (ipc) ipc->close_seen = 1;
        child_controllab_publish(ipc, msg, "ControlLab WM_CLOSE");
        return 0;
    }
    return 0;
}

static int child_controllab_main(int argc, char** argv, ChildIpcContext* ipc)
{
    const char* title = "ControlLab [OOP child-HWND]";
    int x = 220, y = 140, w = 520, h = 260;
    if (argc > 0 && argv && argv[0] && argv[0][0]) title = argv[0];
    if (argc > 1 && argv[1]) x = atoi(argv[1]);
    if (argc > 2 && argv[2]) y = atoi(argv[2]);
    if (argc > 3 && argv[3]) w = atoi(argv[3]);
    if (argc > 4 && argv[4]) h = atoi(argv[4]);
    if (w < 360) w = 360;
    if (h < 220) h = 220;

    child_shared_update(ipc, "controllab-runtime-start", argc, argv, 0);
    MyGuiIpcRuntimeAttach(ipc);
    WNDCLASSEXA wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = child_controllab_wndproc;
    wc.lpszClassName = "myOS.ControlLab.OOP";
    ATOM atom = RegisterClassExA(&wc);
    HWND hwnd = atom ? CreateWindowExA(0, wc.lpszClassName, title, 0, x, y, w, h, 0, NULL, NULL, NULL) : 0;
    if (hwnd) {
        child_controllab_wndproc(hwnd, WM_CREATE, 0, 0);
        g_ChildControlLab.button = CreateWindowExA(0, "BUTTON", "Ping", WS_CHILD|WS_VISIBLE, 20, 72, 96, 28, hwnd, (void*)(uintptr_t)101u, NULL, NULL);
        g_ChildControlLab.toggle = CreateWindowExA(0, "BUTTON", "Toggle", WS_CHILD|WS_VISIBLE, 128, 72, 108, 28, hwnd, (void*)(uintptr_t)102u, NULL, NULL);
        g_ChildControlLab.staticText = CreateWindowExA(0, "STATIC", "parent-created child HWNDs", WS_CHILD|WS_VISIBLE, 250, 76, 210, 20, hwnd, (void*)(uintptr_t)201u, NULL, NULL);
        child_controllab_publish(ipc, WM_PAINT, "ControlLab child HWNDs requested/acked");
    }
    child_gui_initial_ready(ipc, hwnd, "controllab child HWNDs created; initial OOP visual ready");
    child_ipc_send(ipc, MYOS_IPC_OP_PING, (uint32_t)hwnd, "v70 controllab oop started");
    printf("[v169 child pid=%ld] OOP controllab top=%u button=%u toggle=%u static=%u\n", (long)getpid(), (unsigned)hwnd, (unsigned)g_ChildControlLab.button, (unsigned)g_ChildControlLab.toggle, (unsigned)g_ChildControlLab.staticText);
    fflush(stdout);
    uint32_t heartbeat = 0;
    while (hwnd && !ipc->close_seen) {
        MSG msg;
        if (GetMessageA(&msg, 0, 0, 0)) {
            if (!DispatchMessageA(&msg)) break;
        }
        child_shared_update(ipc, "controllab-message-loop", argc, argv, 0);
        if ((heartbeat++ % 30u) == 0u) child_ipc_send(ipc, MYOS_IPC_OP_PING, heartbeat, "v70 controllab heartbeat");
    }
    child_controllab_publish(ipc, WM_CLOSE, "controllab exiting");
    child_shared_update(ipc, ipc->close_seen ? "controllab-close-seen" : "controllab-exiting", argc, argv, 66);
    child_ipc_send(ipc, MYOS_IPC_OP_EXIT, 66, ipc->close_seen ? "controllab WM_CLOSE exit report" : "controllab exit report");
    return 66;
}


/* v70: out-of-process ClipMenuLab.
   This ports the old clipboard/menu/accelerator lab onto the GUI IPC runtime:
   WinMain/WndProc/state live in the Linux child, while Clipboard ownership is
   parent/session-side and Menu/Accelerator operations are exposed through the
   child runtime stubs plus IPC diagnostics.  v190 replaces the old
   TrackPopupMenu-first-item shortcut with a small modal queue pump. */
#define CLIP_CMD_SET     3101u
#define CLIP_CMD_GET     3102u
#define CLIP_CMD_CLEAR   3103u
#define CLIP_CMD_NEW     3104u
#define CLIP_CMD_COPY    3105u
#define CLIP_CMD_PASTE   3106u
#define CLIP_CMD_POPUP   3107u
#define CLIP_CMD_ATTACH  3108u

typedef struct ChildClipState {
    HWND hwnd;
    HMENU hMenu;
    HMENU hPopup;
    HACCEL hAccel;
    uint32_t revision;
    uint32_t set_count;
    uint32_t get_count;
    uint32_t clear_count;
    uint32_t menu_count;
    uint32_t popup_count;
    uint32_t accel_count;
    uint32_t command_count;
    uint32_t serial;
    char local_text[192];
    char clipboard_text[192];
    char status[128];
    char log[8][96];
    int log_count;
} ChildClipState;

static ChildClipState g_ChildClip;

static void child_clip_log(const char* s)
{
    if (!s) s = "";
    if (g_ChildClip.log_count < 8) {
        child_copy_cstr_bounded(g_ChildClip.log[g_ChildClip.log_count++], sizeof(g_ChildClip.log[0]), s);
    } else {
        for (int i = 1; i < 8; i++) child_copy_cstr_bounded(g_ChildClip.log[i-1], sizeof(g_ChildClip.log[0]), g_ChildClip.log[i]);
        child_copy_cstr_bounded(g_ChildClip.log[7], sizeof(g_ChildClip.log[0]), s);
    }
}

static void child_clip_publish(ChildIpcContext* ipc, UINT reason, const char* status)
{
    if (!ipc || !ipc->shared) return;
    int win_w = (int)ipc->shared->gui_w;
    int win_h = (int)ipc->shared->gui_h;
    int cw = win_w - 2;
    int ch = win_h - 24 - 1;
    if (cw < 560) cw = 560;
    if (ch < 300) ch = 300;
    if (status) child_copy_cstr_bounded(g_ChildClip.status, sizeof(g_ChildClip.status), status);

    ipc->shared->clip_enabled = 1;
    ipc->shared->menu_enabled = 1;
    ipc->shared->clip_set_count = g_ChildClip.set_count;
    ipc->shared->clip_get_count = g_ChildClip.get_count;
    ipc->shared->clip_clear_count = g_ChildClip.clear_count;
    ipc->shared->menu_create_count = g_ChildClip.menu_count;
    ipc->shared->menu_popup_count = g_ChildClip.popup_count;
    ipc->shared->menu_command_count = g_ChildClip.command_count;
    ipc->shared->accel_translate_count = g_ChildClip.accel_count;
    child_copy_cstr_bounded(ipc->shared->clip_local_text, sizeof(ipc->shared->clip_local_text), g_ChildClip.local_text);
    child_copy_cstr_bounded(ipc->shared->clip_text, sizeof(ipc->shared->clip_text), g_ChildClip.clipboard_text);
    child_copy_cstr_bounded(ipc->shared->clip_status, sizeof(ipc->shared->clip_status), g_ChildClip.status);
    child_copy_cstr_bounded(ipc->shared->menu_status, sizeof(ipc->shared->menu_status), g_ChildClip.status);

    child_gdi_reset(ipc, cw, ch, reason, status ? status : "clipmenu WM_PAINT/GDI");
    child_gdi_fill(ipc, 0, 0, cw, ch, CHILD_COLOR(8,8,18));

    const char* row1[] = { "Set Clip", "Get Clip", "Clear", "Attach Menu", "Popup" };
    const uint32_t colors1[] = { 0,0,0,0,0 };
    (void)colors1;
    for (int i = 0; i < 5; i++) {
        int x = 8 + i * 120;
        child_gdi_fill(ipc, x, 8, 112, 20, CHILD_COLOR(36,48,78));
        child_gdi_rect(ipc, x, 8, 112, 20, CHILD_COLOR(90,110,160));
        child_gdi_text(ipc, x, 8, 112, 20, row1[i], CHILD_COLOR(235,235,255), MYOS_GDI_TEXT_CENTER|MYOS_GDI_TEXT_VCENTER);
    }
    const char* row2[] = { "Ctrl+C", "Ctrl+V", "Ctrl+N" };
    for (int i = 0; i < 3; i++) {
        int x = 8 + i * 120;
        child_gdi_fill(ipc, x, 34, 112, 20, CHILD_COLOR(42,56,64));
        child_gdi_rect(ipc, x, 34, 112, 20, CHILD_COLOR(90,130,130));
        child_gdi_text(ipc, x, 34, 112, 20, row2[i], CHILD_COLOR(230,255,240), MYOS_GDI_TEXT_CENTER|MYOS_GDI_TEXT_VCENTER);
    }

    char line[192];
    snprintf(line, sizeof(line), "MENU=0x%x POPUP=0x%x ACCEL=0x%x set=%u get=%u clear=%u menu=%u popup=%u accel=%u cmd=%u",
             (unsigned)g_ChildClip.hMenu, (unsigned)g_ChildClip.hPopup, (unsigned)g_ChildClip.hAccel,
             (unsigned)g_ChildClip.set_count, (unsigned)g_ChildClip.get_count, (unsigned)g_ChildClip.clear_count,
             (unsigned)g_ChildClip.menu_count, (unsigned)g_ChildClip.popup_count, (unsigned)g_ChildClip.accel_count,
             (unsigned)g_ChildClip.command_count);
    child_gdi_text_n(ipc, 8, 66, cw - 16, 14, line, sizeof(line), CHILD_COLOR(120,255,170), MYOS_GDI_TEXT_LEFT);
    snprintf(line, sizeof(line), "Local: %.150s", g_ChildClip.local_text);
    child_gdi_text_n(ipc, 8, 86, cw - 16, 14, line, sizeof(line), CHILD_COLOR(210,210,255), MYOS_GDI_TEXT_LEFT);
    snprintf(line, sizeof(line), "Clipboard: %.140s", g_ChildClip.clipboard_text);
    child_gdi_text_n(ipc, 8, 106, cw - 16, 14, line, sizeof(line), CHILD_COLOR(210,210,255), MYOS_GDI_TEXT_LEFT);
    snprintf(line, sizeof(line), "Status: %.150s", g_ChildClip.status);
    child_gdi_text_n(ipc, 8, 126, cw - 16, 14, line, sizeof(line), CHILD_COLOR(255,230,160), MYOS_GDI_TEXT_LEFT);

    int log_y = 150;
    child_gdi_rect(ipc, 8, log_y, cw - 16, ch - 158, CHILD_COLOR(70,80,115));
    child_gdi_text(ipc, 14, log_y + 8, cw - 28, 12, "Clipboard / Menu / Accelerator log [OOP child]", CHILD_COLOR(255,255,255), MYOS_GDI_TEXT_LEFT);
    for (int i = 0; i < g_ChildClip.log_count && i < 8; i++) {
        child_gdi_text_n(ipc, 14, log_y + 28 + i * 15, cw - 28, 12, g_ChildClip.log[i], sizeof(g_ChildClip.log[0]), CHILD_COLOR(240,240,255), MYOS_GDI_TEXT_LEFT);
    }
    snprintf(line, sizeof(line), "v70 OOP clip/menu/accel pid=%ld req=%u/%u menu=%u/%u", (long)getpid(),
             (unsigned)ipc->shared->clip_request, (unsigned)ipc->shared->clip_ack,
             (unsigned)ipc->shared->menu_request, (unsigned)ipc->shared->menu_ack);
    child_gdi_text_n(ipc, 10, ch - 16, cw - 20, 12, line, sizeof(line), CHILD_COLOR(160,220,255), MYOS_GDI_TEXT_LEFT);
    ipc->shared->gdi_sequence++;
    ipc->shared->gdi_paint_count++;
    g_ChildClip.revision++;
}

static void child_clip_attach_menu(void)
{
    if (!g_ChildClip.hMenu) {
        g_ChildClip.hMenu = CreateMenu();
        AppendMenuA(g_ChildClip.hMenu, MF_STRING, CLIP_CMD_COPY, "Copy\tCtrl+C");
        AppendMenuA(g_ChildClip.hMenu, MF_STRING, CLIP_CMD_PASTE, "Paste\tCtrl+V");
        AppendMenuA(g_ChildClip.hMenu, MF_STRING, CLIP_CMD_NEW, "New\tCtrl+N");
    }
    if (!g_ChildClip.hPopup) {
        g_ChildClip.hPopup = CreatePopupMenu();
        AppendMenuA(g_ChildClip.hPopup, MF_STRING, CLIP_CMD_PASTE, "Popup Paste");
        AppendMenuA(g_ChildClip.hPopup, MF_STRING, CLIP_CMD_COPY, "Popup Copy");
    }
    BOOL ok = SetMenu(g_ChildClip.hwnd, g_ChildClip.hMenu);
    if (ok) g_ChildClip.menu_count++;
    snprintf(g_ChildClip.status, sizeof(g_ChildClip.status), "CreateMenu/AppendMenuA/SetMenu -> %s menu=0x%x popup=0x%x", ok ? "TRUE" : "FALSE", (unsigned)g_ChildClip.hMenu, (unsigned)g_ChildClip.hPopup);
    child_clip_log(g_ChildClip.status);
}

static void child_clip_set_text(void)
{
    char text[160];
    snprintf(text, sizeof(text), "Hello from OOP ClipMenuLab v70 #%u", (unsigned)++g_ChildClip.serial);
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, (DWORD)(strlen(text) + 1));
    char* p = (char*)GlobalLock(h);
    if (p) { snprintf(p, strlen(text) + 1, "%s", text); GlobalUnlock(h); }
    BOOL ok = FALSE;
    if (OpenClipboard(g_ChildClip.hwnd)) {
        EmptyClipboard();
        ok = SetClipboardData(CF_TEXT, h) ? TRUE : FALSE;
        CloseClipboard();
    }
    if (!ok && h) GlobalFree(h);
    if (ok) g_ChildClip.set_count++;
    child_copy_cstr_bounded(g_ChildClip.local_text, sizeof(g_ChildClip.local_text), text);
    if (ok) child_copy_cstr_bounded(g_ChildClip.clipboard_text, sizeof(g_ChildClip.clipboard_text), text);
    snprintf(g_ChildClip.status, sizeof(g_ChildClip.status), "SetClipboardData(CF_TEXT) via IPC -> %s", ok ? "TRUE" : "FALSE");
    child_clip_log(g_ChildClip.status);
}

static void child_clip_get_text(void)
{
    char out[192] = "<empty or unavailable>";
    BOOL ok = FALSE;
    if (OpenClipboard(g_ChildClip.hwnd)) {
        HGLOBAL h = GetClipboardData(CF_TEXT);
        if (h) {
            const char* p = (const char*)GlobalLock(h);
            if (p) { child_copy_cstr_bounded(out, sizeof(out), p); GlobalUnlock(h); ok = TRUE; }
        }
        CloseClipboard();
    }
    if (ok) g_ChildClip.get_count++;
    child_copy_cstr_bounded(g_ChildClip.clipboard_text, sizeof(g_ChildClip.clipboard_text), out);
    snprintf(g_ChildClip.status, sizeof(g_ChildClip.status), "GetClipboardData(CF_TEXT) via IPC -> %.60s", out);
    child_clip_log(g_ChildClip.status);
}

static void child_clip_clear(void)
{
    BOOL ok = FALSE;
    if (OpenClipboard(g_ChildClip.hwnd)) { ok = EmptyClipboard(); CloseClipboard(); }
    if (ok) g_ChildClip.clear_count++;
    child_copy_cstr_bounded(g_ChildClip.clipboard_text, sizeof(g_ChildClip.clipboard_text), "<cleared>");
    snprintf(g_ChildClip.status, sizeof(g_ChildClip.status), "EmptyClipboard() via IPC -> %s", ok ? "TRUE" : "FALSE");
    child_clip_log(g_ChildClip.status);
}

static void child_clip_new_doc(void)
{
    snprintf(g_ChildClip.local_text, sizeof(g_ChildClip.local_text), "<new local buffer #%u>", (unsigned)++g_ChildClip.serial);
    snprintf(g_ChildClip.status, sizeof(g_ChildClip.status), "WM_COMMAND New/Ctrl+N -> local buffer reset");
    child_clip_log(g_ChildClip.status);
}

static void child_clip_popup(void)
{
    if (!g_ChildClip.hPopup) child_clip_attach_menu();
    BOOL r = TrackPopupMenu(g_ChildClip.hPopup, 0, 0, 0, 0, g_ChildClip.hwnd, NULL);
    if (r) g_ChildClip.popup_count++;
    snprintf(g_ChildClip.status, sizeof(g_ChildClip.status), "TrackPopupMenu modal -> %s cmd=0x%x", r ? "TRUE" : "FALSE", g_GuiIpcRuntime && g_GuiIpcRuntime->shared ? (unsigned)g_GuiIpcRuntime->shared->menu_last_command : 0u);
    child_clip_log(g_ChildClip.status);
}

static void child_clip_handle_command(UINT cmd, const char* via)
{
    g_ChildClip.command_count++;
    if (cmd == CLIP_CMD_SET) { child_clip_set_text(); return; }
    if (cmd == CLIP_CMD_GET) { child_clip_get_text(); return; }
    if (cmd == CLIP_CMD_CLEAR) { child_clip_clear(); return; }
    if (cmd == CLIP_CMD_ATTACH) { child_clip_attach_menu(); return; }
    if (cmd == CLIP_CMD_POPUP) { child_clip_popup(); return; }
    if (cmd == CLIP_CMD_COPY) { child_clip_set_text(); g_ChildClip.accel_count++; snprintf(g_ChildClip.status, sizeof(g_ChildClip.status), "%s Copy/Ctrl+C -> clipboard set", via); child_clip_log(g_ChildClip.status); return; }
    if (cmd == CLIP_CMD_PASTE) { child_clip_get_text(); g_ChildClip.accel_count++; snprintf(g_ChildClip.status, sizeof(g_ChildClip.status), "%s Paste/Ctrl+V -> clipboard read", via); child_clip_log(g_ChildClip.status); return; }
    if (cmd == CLIP_CMD_NEW) { g_ChildClip.accel_count++; child_clip_new_doc(); return; }
}

static void child_clip_hit_test(ChildIpcContext* ipc, int cx, int cy)
{
    if (!ipc || !ipc->shared) return;
    if (cy >= 8 && cy < 28) {
        if (cx >= 8   && cx < 120) { PostMessageA(g_ChildClip.hwnd, WM_COMMAND, CLIP_CMD_SET, 0); return; }
        if (cx >= 128 && cx < 240) { PostMessageA(g_ChildClip.hwnd, WM_COMMAND, CLIP_CMD_GET, 0); return; }
        if (cx >= 248 && cx < 360) { PostMessageA(g_ChildClip.hwnd, WM_COMMAND, CLIP_CMD_CLEAR, 0); return; }
        if (cx >= 368 && cx < 480) { PostMessageA(g_ChildClip.hwnd, WM_COMMAND, CLIP_CMD_ATTACH, 0); return; }
        if (cx >= 488 && cx < 600) { PostMessageA(g_ChildClip.hwnd, WM_COMMAND, CLIP_CMD_POPUP, 0); return; }
    }
    if (cy >= 34 && cy < 54) {
        if (cx >= 8   && cx < 120) { PostMessageA(g_ChildClip.hwnd, WM_COMMAND, CLIP_CMD_COPY, 0); return; }
        if (cx >= 128 && cx < 240) { PostMessageA(g_ChildClip.hwnd, WM_COMMAND, CLIP_CMD_PASTE, 0); return; }
        if (cx >= 248 && cx < 360) { PostMessageA(g_ChildClip.hwnd, WM_COMMAND, CLIP_CMD_NEW, 0); return; }
    }
}

static LRESULT child_clipmenu_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    ChildIpcContext* ipc = g_GuiIpcRuntime;
    if (msg == WM_CREATE) {
        memset(&g_ChildClip, 0, sizeof(g_ChildClip));
        g_ChildClip.hwnd = hwnd;
        child_copy_cstr_bounded(g_ChildClip.local_text, sizeof(g_ChildClip.local_text), "<local buffer>");
        child_copy_cstr_bounded(g_ChildClip.clipboard_text, sizeof(g_ChildClip.clipboard_text), "<not read yet>");
        child_copy_cstr_bounded(g_ChildClip.status, sizeof(g_ChildClip.status), "ClipMenuLab OOP ready: Clipboard + Menus + Accelerators");
        child_clip_log(g_ChildClip.status);
        child_clip_attach_menu();
        ACCEL a[3];
        a[0].fVirt = FVIRTKEY | FCONTROL; a[0].key = KEY_C; a[0].cmd = CLIP_CMD_COPY;
        a[1].fVirt = FVIRTKEY | FCONTROL; a[1].key = KEY_V; a[1].cmd = CLIP_CMD_PASTE;
        a[2].fVirt = FVIRTKEY | FCONTROL; a[2].key = KEY_N; a[2].cmd = CLIP_CMD_NEW;
        g_ChildClip.hAccel = CreateAcceleratorTableA(a, 3);
        child_clip_publish(ipc, msg, g_ChildClip.status);
        return 0;
    }
    if (msg == WM_WINDOWPOSCHANGED || msg == WM_PAINT) { child_clip_publish(ipc, msg, msg == WM_PAINT ? "clipmenu WM_PAINT" : "clipmenu move/resize repaint"); return 0; }
    if (msg == WM_LBUTTONDOWN) { child_clip_hit_test(ipc, GET_X_LPARAM(lp), GET_Y_LPARAM(lp)); child_clip_publish(ipc, msg, "clipmenu click"); return 0; }
    if (msg == WM_KEYDOWN) {
        MSG m; memset(&m, 0, sizeof(m)); m.hwnd = hwnd; m.message = WM_KEYDOWN; m.wParam = wp; m.lParam = lp;
        if (TranslateAcceleratorA(hwnd, g_ChildClip.hAccel, &m)) { child_clip_publish(ipc, msg, "TranslateAcceleratorA -> WM_COMMAND"); return 0; }
        child_clip_publish(ipc, msg, "clipmenu keydown"); return 0;
    }
    if (msg == WM_COMMAND) { child_clip_handle_command((UINT)wp, lp ? "ACCEL/MENU" : "BUTTON/MENU"); child_clip_publish(ipc, msg, g_ChildClip.status); return 0; }
    if (msg == WM_CLOSE) {
        if (ipc) ipc->close_seen = 1;
        if (g_ChildClip.hAccel) { DestroyAcceleratorTable(g_ChildClip.hAccel); g_ChildClip.hAccel = 0; }
        if (g_ChildClip.hMenu) { DestroyMenu(g_ChildClip.hMenu); g_ChildClip.hMenu = 0; }
        if (g_ChildClip.hPopup) { DestroyMenu(g_ChildClip.hPopup); g_ChildClip.hPopup = 0; }
        child_clip_publish(ipc, msg, "clipmenu WM_CLOSE");
        return 0;
    }
    return 0;
}

static int child_clipmenu_main(int argc, char** argv, ChildIpcContext* ipc)
{
    const char* title = "ClipMenuLab [OOP]";
    int x = 280, y = 160, w = 640, h = 360;
    if (argc > 0 && argv && argv[0] && argv[0][0]) title = argv[0];
    if (argc > 1 && argv[1]) x = atoi(argv[1]);
    if (argc > 2 && argv[2]) y = atoi(argv[2]);
    if (argc > 3 && argv[3]) w = atoi(argv[3]);
    if (argc > 4 && argv[4]) h = atoi(argv[4]);
    MyGuiIpcRuntimeAttach(ipc);
    child_shared_update(ipc, "clipmenu-runtime-start", argc, argv, 0);
    WNDCLASSEXA wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = child_clipmenu_wndproc;
    wc.lpszClassName = "myOS.OOPClipMenuLab";
    ATOM atom = RegisterClassExA(&wc);
    HWND hwnd = atom ? CreateWindowExA(0, wc.lpszClassName, title, 0, x, y, w, h, 0, NULL, NULL, NULL) : 0;
    if (hwnd) { child_clipmenu_wndproc(hwnd, WM_CREATE, 0, 0); child_clip_publish(ipc, WM_PAINT, "clipmenu window created"); }
    child_gui_initial_ready(ipc, hwnd, "clipmenu WM_CREATE/first paint complete; initial OOP visual ready");
    child_ipc_send(ipc, MYOS_IPC_OP_PING, (uint32_t)hwnd, "v70 clipmenu oop started");
    printf("[v169 child pid=%ld] OOP clipmenu hwnd=%u menu=0x%x accel=0x%x\n", (long)getpid(), (unsigned)hwnd, (unsigned)g_ChildClip.hMenu, (unsigned)g_ChildClip.hAccel);
    uint32_t heartbeat = 0;
    while (hwnd && ipc && !ipc->close_seen) {
        MSG msg;
        if (GetMessageA(&msg, 0, 0, 0)) DispatchMessageA(&msg);
        child_shared_update(ipc, "clipmenu-message-loop", argc, argv, 0);
        if ((heartbeat++ % 30u) == 0u) child_ipc_send(ipc, MYOS_IPC_OP_PING, heartbeat, "v70 clipmenu heartbeat");
    }
    child_clip_publish(ipc, WM_CLOSE, "clipmenu exiting");
    child_shared_update(ipc, ipc->close_seen ? "clipmenu-close-seen" : "clipmenu-exiting", argc, argv, 67);
    child_ipc_send(ipc, MYOS_IPC_OP_EXIT, 67, ipc->close_seen ? "clipmenu WM_CLOSE exit report" : "clipmenu exit report");
    return 67;
}



/* v70: OOP WaitLab/ObjectProbe.
   These are intentionally small but real: the Linux child owns the GUI loop and
   all Create/Open/Set/Reset/Wait/Duplicate/Close calls go through the v69/v70
   Kernel Bridge into the parent SessionKernel under this child's myOS PID. */
typedef struct ChildMiniRect { int x, y, w, h; } ChildMiniRect;

typedef struct ChildWaitLabState {
    HWND hwnd;
    HANDLE hEvent;
    HANDLE hOpen;
    HANDLE hDup;
    DWORD lastWait;
    uint32_t ops;
    uint32_t waits;
    char status[160];
} ChildWaitLabState;

static ChildWaitLabState g_ChildWaitLab;
static const char* g_v70_wait_event_name = "Global\\myos.v70.waitlab.event";

static int child_rect_hit(const ChildMiniRect* r, int x, int y)
{
    return r && x >= r->x && y >= r->y && x < r->x + r->w && y < r->y + r->h;
}

static void child_button_rects(ChildMiniRect* out, int count, int x, int y, int w, int h, int gap)
{
    for (int i = 0; i < count; ++i) {
        out[i].x = x + i * (w + gap);
        out[i].y = y;
        out[i].w = w;
        out[i].h = h;
    }
}

static void child_draw_button(ChildIpcContext* ipc, ChildMiniRect r, const char* text)
{
    child_gdi_fill(ipc, r.x, r.y, r.w, r.h, CHILD_COLOR(42,47,66));
    child_gdi_rect(ipc, r.x, r.y, r.w, r.h, CHILD_COLOR(115,135,175));
    child_gdi_text(ipc, r.x, r.y, r.w, r.h, text, CHILD_COLOR(245,245,255), MYOS_GDI_TEXT_CENTER | MYOS_GDI_TEXT_VCENTER);
}

static void child_waitlab_render(ChildIpcContext* ipc, UINT reason, const char* status)
{
    if (!ipc || !ipc->shared) return;
    int win_w = (int)ipc->shared->gui_w;
    int win_h = (int)ipc->shared->gui_h;
    int cw = win_w - 2;
    int ch = win_h - 24 - 1;
    if (cw < 520) cw = 520;
    if (ch < 220) ch = 220;
    child_gdi_reset(ipc, cw, ch, reason, status ? status : "waitlab v70 render");
    child_gdi_fill(ipc, 0, 0, cw, ch, CHILD_COLOR(11,13,24));
    child_gdi_text(ipc, 12, 10, cw - 24, 16, "WaitLab [OOP v70] - real child process, Kernel Bridge waits", CHILD_COLOR(175,230,255), MYOS_GDI_TEXT_LEFT);

    ChildMiniRect b[9];
    child_button_rects(b, 9, 12, 36, 74, 24, 6);
    const char* labels[9] = { "Create", "Open", "Set", "Reset", "Wait0", "Wait1s", "WaitInf", "Dup", "Close" };
    for (int i = 0; i < 9; ++i) child_draw_button(ipc, b[i], labels[i]);

    char line[192];
    snprintf(line, sizeof(line), "Name: %s", g_v70_wait_event_name);
    child_gdi_text_n(ipc, 12, 74, cw - 24, 14, line, sizeof(line), CHILD_COLOR(230,230,245), MYOS_GDI_TEXT_LEFT);
    snprintf(line, sizeof(line), "myPID=%u linuxPID=%ld hEvent=0x%x hOpen=0x%x hDup=0x%x lastWait=0x%x ops=%u waits=%u",
             ipc->myPid, (long)getpid(), (unsigned)g_ChildWaitLab.hEvent, (unsigned)g_ChildWaitLab.hOpen,
             (unsigned)g_ChildWaitLab.hDup, (unsigned)g_ChildWaitLab.lastWait,
             (unsigned)g_ChildWaitLab.ops, (unsigned)g_ChildWaitLab.waits);
    child_gdi_text_n(ipc, 12, 94, cw - 24, 14, line, sizeof(line), CHILD_COLOR(175,255,185), MYOS_GDI_TEXT_LEFT);
    child_gdi_text_n(ipc, 12, 116, cw - 24, 14, g_ChildWaitLab.status, sizeof(g_ChildWaitLab.status), CHILD_COLOR(255,230,165), MYOS_GDI_TEXT_LEFT);
    child_gdi_text_n(ipc, 12, 138, cw - 24, 14, ipc->shared->kernel_status, sizeof(ipc->shared->kernel_status), CHILD_COLOR(190,215,255), MYOS_GDI_TEXT_LEFT);
    child_gdi_text(ipc, 12, 166, cw - 24, 14, "Test: open two WaitLabs. In A click WaitInf. In B click Open/Set. A must wake without parent deadlock.", CHILD_COLOR(220,220,235), MYOS_GDI_TEXT_LEFT);
    child_gdi_text(ipc, 12, 186, cw - 24, 14, "ObjectLab classic can still observe both per-process handles; ObjectProbe OOP can create/open/dup the same named object.", CHILD_COLOR(220,220,235), MYOS_GDI_TEXT_LEFT);
    ipc->shared->gdi_sequence++;
    ipc->shared->gdi_paint_count++;
}

static HANDLE child_waitlab_primary_handle(void)
{
    if (g_ChildWaitLab.hEvent) return g_ChildWaitLab.hEvent;
    if (g_ChildWaitLab.hOpen) return g_ChildWaitLab.hOpen;
    return 0;
}

static HANDLE child_waitlab_ensure_open_or_create(void)
{
    HANDLE h = child_waitlab_primary_handle();
    if (h) return h;
    g_ChildWaitLab.hOpen = OpenEventA(EVENT_ALL_ACCESS, FALSE, g_v70_wait_event_name);
    if (g_ChildWaitLab.hOpen) return g_ChildWaitLab.hOpen;
    g_ChildWaitLab.hEvent = CreateEventA(NULL, TRUE, FALSE, g_v70_wait_event_name);
    return g_ChildWaitLab.hEvent;
}

static void child_waitlab_close_all(void)
{
    if (g_ChildWaitLab.hDup) { CloseHandle(g_ChildWaitLab.hDup); g_ChildWaitLab.hDup = 0; }
    if (g_ChildWaitLab.hOpen) { CloseHandle(g_ChildWaitLab.hOpen); g_ChildWaitLab.hOpen = 0; }
    if (g_ChildWaitLab.hEvent) { CloseHandle(g_ChildWaitLab.hEvent); g_ChildWaitLab.hEvent = 0; }
}

static void child_waitlab_action(ChildIpcContext* ipc, HWND hwnd, int action)
{
    (void)hwnd;
    g_ChildWaitLab.ops++;
    switch (action) {
    case 0:
        if (!g_ChildWaitLab.hEvent) g_ChildWaitLab.hEvent = CreateEventA(NULL, TRUE, FALSE, g_v70_wait_event_name);
        snprintf(g_ChildWaitLab.status, sizeof(g_ChildWaitLab.status), "CreateEventA -> hEvent=0x%x", (unsigned)g_ChildWaitLab.hEvent);
        break;
    case 1:
        if (!g_ChildWaitLab.hOpen) g_ChildWaitLab.hOpen = OpenEventA(EVENT_ALL_ACCESS, FALSE, g_v70_wait_event_name);
        snprintf(g_ChildWaitLab.status, sizeof(g_ChildWaitLab.status), "OpenEventA -> hOpen=0x%x", (unsigned)g_ChildWaitLab.hOpen);
        break;
    case 2: {
        HANDLE h = child_waitlab_ensure_open_or_create();
        BOOL ok = h ? SetEvent(h) : FALSE;
        snprintf(g_ChildWaitLab.status, sizeof(g_ChildWaitLab.status), "SetEvent(0x%x) -> %s", (unsigned)h, ok ? "OK" : "FAIL");
        break;
    }
    case 3: {
        HANDLE h = child_waitlab_ensure_open_or_create();
        BOOL ok = h ? ResetEvent(h) : FALSE;
        snprintf(g_ChildWaitLab.status, sizeof(g_ChildWaitLab.status), "ResetEvent(0x%x) -> %s", (unsigned)h, ok ? "OK" : "FAIL");
        break;
    }
    case 4: {
        HANDLE h = child_waitlab_ensure_open_or_create();
        g_ChildWaitLab.waits++;
        g_ChildWaitLab.lastWait = h ? WaitForSingleObject(h, 0) : WAIT_FAILED;
        snprintf(g_ChildWaitLab.status, sizeof(g_ChildWaitLab.status), "WaitForSingleObject(0x%x, 0) -> 0x%x", (unsigned)h, (unsigned)g_ChildWaitLab.lastWait);
        break;
    }
    case 5: {
        HANDLE h = child_waitlab_ensure_open_or_create();
        g_ChildWaitLab.waits++;
        g_ChildWaitLab.lastWait = h ? WaitForSingleObject(h, 1000) : WAIT_FAILED;
        snprintf(g_ChildWaitLab.status, sizeof(g_ChildWaitLab.status), "WaitForSingleObject(0x%x,1000) -> 0x%x", (unsigned)h, (unsigned)g_ChildWaitLab.lastWait);
        break;
    }
    case 6: {
        HANDLE h = child_waitlab_ensure_open_or_create();
        snprintf(g_ChildWaitLab.status, sizeof(g_ChildWaitLab.status), "WAIT INFINITE pending on 0x%x - set from another WaitLab", (unsigned)h);
        child_waitlab_render(ipc, WM_PAINT, "waitlab infinite wait pending");
        g_ChildWaitLab.waits++;
        g_ChildWaitLab.lastWait = h ? WaitForSingleObject(h, INFINITE) : WAIT_FAILED;
        snprintf(g_ChildWaitLab.status, sizeof(g_ChildWaitLab.status), "WaitForSingleObject(0x%x,INFINITE) -> 0x%x", (unsigned)h, (unsigned)g_ChildWaitLab.lastWait);
        break;
    }
    case 7: {
        HANDLE h = child_waitlab_ensure_open_or_create();
        HANDLE dup = 0;
        BOOL ok = h ? DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &dup, 0, FALSE, DUPLICATE_SAME_ACCESS) : FALSE;
        if (ok) { if (g_ChildWaitLab.hDup) CloseHandle(g_ChildWaitLab.hDup); g_ChildWaitLab.hDup = dup; }
        snprintf(g_ChildWaitLab.status, sizeof(g_ChildWaitLab.status), "DuplicateHandle(0x%x) -> %s dup=0x%x", (unsigned)h, ok ? "OK" : "FAIL", (unsigned)dup);
        break;
    }
    case 8:
        child_waitlab_close_all();
        snprintf(g_ChildWaitLab.status, sizeof(g_ChildWaitLab.status), "CloseHandle all local child handles");
        break;
    default: break;
    }
    child_waitlab_render(ipc, WM_PAINT, g_ChildWaitLab.status);
}

static LRESULT child_waitlab_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    (void)wp;
    ChildIpcContext* ipc = g_GuiIpcRuntime;
    if (msg == WM_CREATE) {
        memset(&g_ChildWaitLab, 0, sizeof(g_ChildWaitLab));
        g_ChildWaitLab.hwnd = hwnd;
        snprintf(g_ChildWaitLab.status, sizeof(g_ChildWaitLab.status), "WaitLab OOP ready. Use Global event across two child processes.");
        child_waitlab_render(ipc, msg, "waitlab create");
        return 0;
    }
    if (msg == WM_WINDOWPOSCHANGED || msg == WM_PAINT) { child_waitlab_render(ipc, msg, g_ChildWaitLab.status); return 0; }
    if (msg == WM_LBUTTONDOWN) {
        int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
        ChildMiniRect b[9]; child_button_rects(b, 9, 12, 36, 74, 24, 6);
        for (int i = 0; i < 9; ++i) if (child_rect_hit(&b[i], x, y)) { child_waitlab_action(ipc, hwnd, i); return 0; }
        return 0;
    }
    if (msg == WM_CLOSE) { if (ipc) ipc->close_seen = 1; child_waitlab_close_all(); child_waitlab_render(ipc, msg, "waitlab close"); return 0; }
    return 0;
}

static int child_waitlab_main(int argc, char** argv, ChildIpcContext* ipc)
{
    const char* title = "WaitLab [OOP v70]";
    int x = 460, y = 240, w = 760, h = 310;
    if (argc > 0 && argv && argv[0] && argv[0][0]) title = argv[0];
    if (argc > 1 && argv[1]) x = atoi(argv[1]);
    if (argc > 2 && argv[2]) y = atoi(argv[2]);
    if (argc > 3 && argv[3]) w = atoi(argv[3]);
    if (argc > 4 && argv[4]) h = atoi(argv[4]);
    if (w < 680) w = 680;
    if (h < 260) h = 260;
    MyGuiIpcRuntimeAttach(ipc);
    child_shared_update(ipc, "waitlab-oop-runtime-start", argc, argv, 0);
    WNDCLASSEXA wc; memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc); wc.lpfnWndProc = child_waitlab_wndproc; wc.lpszClassName = "myOS.OOPWaitLab";
    ATOM atom = RegisterClassExA(&wc);
    HWND hwnd = atom ? CreateWindowExA(0, wc.lpszClassName, title, 0, x, y, w, h, 0, NULL, NULL, NULL) : 0;
    if (hwnd) { child_waitlab_wndproc(hwnd, WM_CREATE, 0, 0); child_waitlab_render(ipc, WM_PAINT, "waitlab window created"); }
    child_gui_initial_ready(ipc, hwnd, "waitlab WM_CREATE/first paint complete; initial OOP visual ready");
    child_ipc_send(ipc, MYOS_IPC_OP_PING, (uint32_t)hwnd, "v70 waitlab oop started");
    uint32_t heartbeat = 0;
    while (hwnd && ipc && !ipc->close_seen) {
        MSG msg;
        if (GetMessageA(&msg, 0, 0, 0)) DispatchMessageA(&msg);
        child_shared_update(ipc, "waitlab-oop-message-loop", argc, argv, 0);
        if ((heartbeat++ % 30u) == 0u) child_ipc_send(ipc, MYOS_IPC_OP_PING, heartbeat, "v70 waitlab heartbeat");
    }
    child_waitlab_close_all();
    child_shared_update(ipc, ipc->close_seen ? "waitlab-close-seen" : "waitlab-exiting", argc, argv, 70);
    child_ipc_send(ipc, MYOS_IPC_OP_EXIT, 70, ipc->close_seen ? "waitlab WM_CLOSE exit report" : "waitlab exit report");
    return 70;
}

typedef struct ChildObjectProbeState {
    HWND hwnd;
    HANDLE hEvent;
    HANDLE hOpen;
    HANDLE hDup;
    uint32_t ops;
    char status[160];
} ChildObjectProbeState;

static ChildObjectProbeState g_ChildObjectProbe;

static void child_objectprobe_render(ChildIpcContext* ipc, UINT reason, const char* status)
{
    if (!ipc || !ipc->shared) return;
    int cw = (int)ipc->shared->gui_w - 2;
    int ch = (int)ipc->shared->gui_h - 25;
    if (cw < 560) cw = 560;
    if (ch < 220) ch = 220;
    child_gdi_reset(ipc, cw, ch, reason, status ? status : "objectprobe render");
    child_gdi_fill(ipc, 0, 0, cw, ch, CHILD_COLOR(12,12,22));
    child_gdi_text(ipc, 12, 10, cw - 24, 16, "ObjectProbe [OOP v70] - child handle table/Object Manager bridge probe", CHILD_COLOR(185,230,255), MYOS_GDI_TEXT_LEFT);
    ChildMiniRect b[5]; child_button_rects(b, 5, 12, 38, 112, 24, 8);
    const char* labels[5] = { "Create Event", "Open Event", "Dup Self", "Set Event", "Close" };
    for (int i = 0; i < 5; ++i) child_draw_button(ipc, b[i], labels[i]);
    char line[192];
    snprintf(line, sizeof(line), "Shared name: %s", g_v70_wait_event_name);
    child_gdi_text_n(ipc, 12, 78, cw - 24, 14, line, sizeof(line), CHILD_COLOR(230,230,245), MYOS_GDI_TEXT_LEFT);
    snprintf(line, sizeof(line), "myPID=%u linuxPID=%ld hEvent=0x%x hOpen=0x%x hDup=0x%x ops=%u",
             ipc->myPid, (long)getpid(), (unsigned)g_ChildObjectProbe.hEvent, (unsigned)g_ChildObjectProbe.hOpen, (unsigned)g_ChildObjectProbe.hDup, (unsigned)g_ChildObjectProbe.ops);
    child_gdi_text_n(ipc, 12, 100, cw - 24, 14, line, sizeof(line), CHILD_COLOR(175,255,185), MYOS_GDI_TEXT_LEFT);
    child_gdi_text_n(ipc, 12, 124, cw - 24, 14, g_ChildObjectProbe.status, sizeof(g_ChildObjectProbe.status), CHILD_COLOR(255,230,165), MYOS_GDI_TEXT_LEFT);
    child_gdi_text_n(ipc, 12, 146, cw - 24, 14, ipc->shared->kernel_status, sizeof(ipc->shared->kernel_status), CHILD_COLOR(190,215,255), MYOS_GDI_TEXT_LEFT);
    child_gdi_text(ipc, 12, 176, cw - 24, 14, "This OOP probe cannot enumerate kernel tables itself yet; it creates handles visible in parent/ObjectLab classic/Spy diagnostics.", CHILD_COLOR(220,220,235), MYOS_GDI_TEXT_LEFT);
    ipc->shared->gdi_sequence++;
    ipc->shared->gdi_paint_count++;
}

static HANDLE child_objectprobe_any(void)
{
    if (g_ChildObjectProbe.hEvent) return g_ChildObjectProbe.hEvent;
    if (g_ChildObjectProbe.hOpen) return g_ChildObjectProbe.hOpen;
    return 0;
}

static void child_objectprobe_close_all(void)
{
    if (g_ChildObjectProbe.hDup) { CloseHandle(g_ChildObjectProbe.hDup); g_ChildObjectProbe.hDup = 0; }
    if (g_ChildObjectProbe.hOpen) { CloseHandle(g_ChildObjectProbe.hOpen); g_ChildObjectProbe.hOpen = 0; }
    if (g_ChildObjectProbe.hEvent) { CloseHandle(g_ChildObjectProbe.hEvent); g_ChildObjectProbe.hEvent = 0; }
}

static void child_objectprobe_action(ChildIpcContext* ipc, int action)
{
    g_ChildObjectProbe.ops++;
    switch (action) {
    case 0:
        if (!g_ChildObjectProbe.hEvent) g_ChildObjectProbe.hEvent = CreateEventA(NULL, TRUE, FALSE, g_v70_wait_event_name);
        snprintf(g_ChildObjectProbe.status, sizeof(g_ChildObjectProbe.status), "CreateEventA -> hEvent=0x%x", (unsigned)g_ChildObjectProbe.hEvent);
        break;
    case 1:
        if (!g_ChildObjectProbe.hOpen) g_ChildObjectProbe.hOpen = OpenEventA(EVENT_ALL_ACCESS, FALSE, g_v70_wait_event_name);
        snprintf(g_ChildObjectProbe.status, sizeof(g_ChildObjectProbe.status), "OpenEventA -> hOpen=0x%x", (unsigned)g_ChildObjectProbe.hOpen);
        break;
    case 2: {
        HANDLE h = child_objectprobe_any();
        if (!h) h = (g_ChildObjectProbe.hEvent = CreateEventA(NULL, TRUE, FALSE, g_v70_wait_event_name));
        HANDLE dup = 0;
        BOOL ok = h ? DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &dup, 0, FALSE, DUPLICATE_SAME_ACCESS) : FALSE;
        if (ok) { if (g_ChildObjectProbe.hDup) CloseHandle(g_ChildObjectProbe.hDup); g_ChildObjectProbe.hDup = dup; }
        snprintf(g_ChildObjectProbe.status, sizeof(g_ChildObjectProbe.status), "DuplicateHandle(0x%x) -> %s dup=0x%x", (unsigned)h, ok ? "OK" : "FAIL", (unsigned)dup);
        break;
    }
    case 3: {
        HANDLE h = child_objectprobe_any();
        if (!h) h = (g_ChildObjectProbe.hOpen = OpenEventA(EVENT_ALL_ACCESS, FALSE, g_v70_wait_event_name));
        BOOL ok = h ? SetEvent(h) : FALSE;
        snprintf(g_ChildObjectProbe.status, sizeof(g_ChildObjectProbe.status), "SetEvent(0x%x) -> %s", (unsigned)h, ok ? "OK" : "FAIL");
        break;
    }
    case 4:
        child_objectprobe_close_all();
        snprintf(g_ChildObjectProbe.status, sizeof(g_ChildObjectProbe.status), "CloseHandle all ObjectProbe handles");
        break;
    default: break;
    }
    child_objectprobe_render(ipc, WM_PAINT, g_ChildObjectProbe.status);
}

static LRESULT child_objectprobe_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    (void)wp;
    ChildIpcContext* ipc = g_GuiIpcRuntime;
    if (msg == WM_CREATE) {
        memset(&g_ChildObjectProbe, 0, sizeof(g_ChildObjectProbe));
        g_ChildObjectProbe.hwnd = hwnd;
        snprintf(g_ChildObjectProbe.status, sizeof(g_ChildObjectProbe.status), "ObjectProbe OOP ready - create/open/dup named object handles.");
        child_objectprobe_render(ipc, msg, "objectprobe create"); return 0;
    }
    if (msg == WM_WINDOWPOSCHANGED || msg == WM_PAINT) { child_objectprobe_render(ipc, msg, g_ChildObjectProbe.status); return 0; }
    if (msg == WM_LBUTTONDOWN) {
        int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
        ChildMiniRect b[5]; child_button_rects(b, 5, 12, 38, 112, 24, 8);
        for (int i = 0; i < 5; ++i) if (child_rect_hit(&b[i], x, y)) { child_objectprobe_action(ipc, i); return 0; }
        return 0;
    }
    if (msg == WM_CLOSE) { if (ipc) ipc->close_seen = 1; child_objectprobe_close_all(); child_objectprobe_render(ipc, msg, "objectprobe close"); return 0; }
    return 0;
}

static int child_objectprobe_main(int argc, char** argv, ChildIpcContext* ipc)
{
    const char* title = "ObjectProbe [OOP v70]";
    int x = 420, y = 220, w = 700, h = 270;
    if (argc > 0 && argv && argv[0] && argv[0][0]) title = argv[0];
    if (argc > 1 && argv[1]) x = atoi(argv[1]);
    if (argc > 2 && argv[2]) y = atoi(argv[2]);
    if (argc > 3 && argv[3]) w = atoi(argv[3]);
    if (argc > 4 && argv[4]) h = atoi(argv[4]);
    if (w < 620) w = 620;
    if (h < 240) h = 240;
    MyGuiIpcRuntimeAttach(ipc);
    child_shared_update(ipc, "objectprobe-oop-runtime-start", argc, argv, 0);
    WNDCLASSEXA wc; memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc); wc.lpfnWndProc = child_objectprobe_wndproc; wc.lpszClassName = "myOS.OOPObjectProbe";
    ATOM atom = RegisterClassExA(&wc);
    HWND hwnd = atom ? CreateWindowExA(0, wc.lpszClassName, title, 0, x, y, w, h, 0, NULL, NULL, NULL) : 0;
    if (hwnd) { child_objectprobe_wndproc(hwnd, WM_CREATE, 0, 0); child_objectprobe_render(ipc, WM_PAINT, "objectprobe window created"); }
    child_gui_initial_ready(ipc, hwnd, "objectprobe WM_CREATE/first paint complete; initial OOP visual ready");
    child_ipc_send(ipc, MYOS_IPC_OP_PING, (uint32_t)hwnd, "v70 objectprobe oop started");
    uint32_t heartbeat = 0;
    while (hwnd && ipc && !ipc->close_seen) {
        MSG msg;
        if (GetMessageA(&msg, 0, 0, 0)) DispatchMessageA(&msg);
        child_shared_update(ipc, "objectprobe-oop-message-loop", argc, argv, 0);
        if ((heartbeat++ % 30u) == 0u) child_ipc_send(ipc, MYOS_IPC_OP_PING, heartbeat, "v70 objectprobe heartbeat");
    }
    child_objectprobe_close_all();
    child_shared_update(ipc, ipc->close_seen ? "objectprobe-close-seen" : "objectprobe-exiting", argc, argv, 70);
    child_ipc_send(ipc, MYOS_IPC_OP_EXIT, 70, ipc->close_seen ? "objectprobe WM_CLOSE exit report" : "objectprobe exit report");
    return 70;
}


/* v71: OOP SectionLab. Parent owns the Section HANDLE/Object Manager entry;
   child maps the POSIX shm backing locally. This is the real payload side of
   "Section = payload, Event = signal, Message = UI notification". */
static const char* g_v71_section_name = "Global\\myos.v71.shared.section";
static const char* g_v71_section_event_name = "Global\\myos.v71.shared.event";

typedef struct ChildSectionLabState {
    HWND hwnd;
    HANDLE hMap;
    HANDLE hOpen;
    HANDLE hEvent;
    LPVOID view;
    DWORD writes;
    DWORD reads;
    DWORD signals;
    DWORD waits;
    DWORD lastWait;
    DWORD ops;
    char status[160];
    char lastRead[192];
} ChildSectionLabState;

static ChildSectionLabState g_ChildSectionLab;

static HANDLE child_section_any_map(void)
{
    if (g_ChildSectionLab.hMap) return g_ChildSectionLab.hMap;
    if (g_ChildSectionLab.hOpen) return g_ChildSectionLab.hOpen;
    return 0;
}

static void child_section_ensure_event(void)
{
    if (!g_ChildSectionLab.hEvent) g_ChildSectionLab.hEvent = OpenEventA(EVENT_ALL_ACCESS, FALSE, g_v71_section_event_name);
    if (!g_ChildSectionLab.hEvent) g_ChildSectionLab.hEvent = CreateEventA(NULL, TRUE, FALSE, g_v71_section_event_name);
}

static void child_section_close_all(void)
{
    if (g_ChildSectionLab.view) { UnmapViewOfFile(g_ChildSectionLab.view); g_ChildSectionLab.view = NULL; }
    if (g_ChildSectionLab.hOpen) { CloseHandle(g_ChildSectionLab.hOpen); g_ChildSectionLab.hOpen = 0; }
    if (g_ChildSectionLab.hMap) { CloseHandle(g_ChildSectionLab.hMap); g_ChildSectionLab.hMap = 0; }
    if (g_ChildSectionLab.hEvent) { CloseHandle(g_ChildSectionLab.hEvent); g_ChildSectionLab.hEvent = 0; }
}

static void child_section_render(ChildIpcContext* ipc, UINT reason, const char* status)
{
    if (!ipc || !ipc->shared) return;
    int cw = ipc->shared->gdi_client_w ? (int)ipc->shared->gdi_client_w : 760;
    int ch = ipc->shared->gdi_client_h ? (int)ipc->shared->gdi_client_h : 360;
    if (cw < 680) cw = 680;
    if (ch < 300) ch = 300;
    child_gdi_reset(ipc, cw, ch, reason, status ? status : "sectionlab v71 render");
    child_gdi_fill(ipc, 0, 0, cw, ch, CHILD_COLOR(10,13,23));
    child_gdi_text(ipc, 12, 10, cw - 24, 16, "SectionLab [OOP v71] - CreateFileMapping/OpenFileMapping/MapView via Kernel Bridge", CHILD_COLOR(185,235,255), MYOS_GDI_TEXT_LEFT);

    const char* labels[9] = { "Create", "Open", "Map", "Write", "Read", "Signal", "Wait0", "Unmap", "Close" };
    ChildMiniRect b[9]; child_button_rects(b, 9, 12, 38, 74, 24, 6);
    for (int i = 0; i < 9; ++i) child_draw_button(ipc, b[i], labels[i]);

    char line[256];
    snprintf(line, sizeof(line), "myPid=%u linuxPid=%ld hMap=0x%x hOpen=0x%x hEvent=0x%x view=%p writes=%u reads=%u signals=%u waits=%u lastWait=0x%x",
             ipc->myPid, (long)getpid(), (unsigned)g_ChildSectionLab.hMap, (unsigned)g_ChildSectionLab.hOpen,
             (unsigned)g_ChildSectionLab.hEvent, g_ChildSectionLab.view, (unsigned)g_ChildSectionLab.writes,
             (unsigned)g_ChildSectionLab.reads, (unsigned)g_ChildSectionLab.signals, (unsigned)g_ChildSectionLab.waits,
             (unsigned)g_ChildSectionLab.lastWait);
    child_gdi_text_n(ipc, 12, 78, cw - 24, 14, line, sizeof(line), CHILD_COLOR(230,230,245), MYOS_GDI_TEXT_LEFT);
    child_gdi_text_n(ipc, 12, 102, cw - 24, 14, g_ChildSectionLab.status, sizeof(g_ChildSectionLab.status), CHILD_COLOR(255,230,165), MYOS_GDI_TEXT_LEFT);
    child_gdi_text_n(ipc, 12, 124, cw - 24, 14, ipc->shared->kernel_status, sizeof(ipc->shared->kernel_status), CHILD_COLOR(190,215,255), MYOS_GDI_TEXT_LEFT);
    snprintf(line, sizeof(line), "Section: %s", g_v71_section_name);
    child_gdi_text_n(ipc, 12, 152, cw - 24, 14, line, sizeof(line), CHILD_COLOR(175,255,185), MYOS_GDI_TEXT_LEFT);
    snprintf(line, sizeof(line), "Mapped backing: %.200s bytes=%u", g_child_kreq_last_map_name[0] ? g_child_kreq_last_map_name : "<none yet>", (unsigned)g_child_kreq_last_map_size);
    child_gdi_text_n(ipc, 12, 174, cw - 24, 14, line, sizeof(line), CHILD_COLOR(175,255,185), MYOS_GDI_TEXT_LEFT);
    snprintf(line, sizeof(line), "Last read: %.180s", g_ChildSectionLab.lastRead[0] ? g_ChildSectionLab.lastRead : "<empty>");
    child_gdi_text_n(ipc, 12, 202, cw - 24, 14, line, sizeof(line), CHILD_COLOR(235,245,255), MYOS_GDI_TEXT_LEFT);
    child_gdi_text(ipc, 12, 232, cw - 24, 14, "Test: open two SectionLabs. A Create/Map/Write/Signal. B Open/Map/Wait0/Read. Both see the same shared payload.", CHILD_COLOR(220,220,235), MYOS_GDI_TEXT_LEFT);
    child_gdi_text(ipc, 12, 252, cw - 24, 14, "Important: child never receives a parent pointer; it receives shm metadata and mmap()s its own address space.", CHILD_COLOR(220,220,235), MYOS_GDI_TEXT_LEFT);
    ipc->shared->gdi_sequence++;
    ipc->shared->gdi_paint_count++;
}

static void child_section_action(ChildIpcContext* ipc, int action)
{
    g_ChildSectionLab.ops++;
    switch (action) {
    case 0: /* Create */
        if (!g_ChildSectionLab.hMap) g_ChildSectionLab.hMap = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 4096, g_v71_section_name);
        child_section_ensure_event();
        snprintf(g_ChildSectionLab.status, sizeof(g_ChildSectionLab.status), "CreateFileMappingA -> hMap=0x%x event=0x%x", (unsigned)g_ChildSectionLab.hMap, (unsigned)g_ChildSectionLab.hEvent);
        break;
    case 1: /* Open */
        if (!g_ChildSectionLab.hOpen) g_ChildSectionLab.hOpen = OpenFileMappingA(FILE_MAP_READ|FILE_MAP_WRITE, FALSE, g_v71_section_name);
        child_section_ensure_event();
        snprintf(g_ChildSectionLab.status, sizeof(g_ChildSectionLab.status), "OpenFileMappingA -> hOpen=0x%x event=0x%x", (unsigned)g_ChildSectionLab.hOpen, (unsigned)g_ChildSectionLab.hEvent);
        break;
    case 2: { /* Map */
        HANDLE h = child_section_any_map();
        if (!h) h = (g_ChildSectionLab.hOpen = OpenFileMappingA(FILE_MAP_READ|FILE_MAP_WRITE, FALSE, g_v71_section_name));
        if (!h) h = (g_ChildSectionLab.hMap = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 4096, g_v71_section_name));
        if (!g_ChildSectionLab.view && h) g_ChildSectionLab.view = MapViewOfFile(h, FILE_MAP_READ|FILE_MAP_WRITE, 0, 0, 4096);
        snprintf(g_ChildSectionLab.status, sizeof(g_ChildSectionLab.status), "MapViewOfFile(0x%x) -> %p shm=%s", (unsigned)h, g_ChildSectionLab.view, g_child_kreq_last_map_name);
        break;
    }
    case 3: /* Write */
        if (!g_ChildSectionLab.view) child_section_action(ipc, 2);
        if (g_ChildSectionLab.view) {
            g_ChildSectionLab.writes++;
            snprintf((char*)g_ChildSectionLab.view, 4096, "v71 shared payload #%u from myPid=%u linuxPid=%ld view=%p",
                     (unsigned)g_ChildSectionLab.writes, ipc ? ipc->myPid : 0u, (long)getpid(), g_ChildSectionLab.view);
            FlushViewOfFile(g_ChildSectionLab.view, 0);
            snprintf(g_ChildSectionLab.status, sizeof(g_ChildSectionLab.status), "WRITE -> shared section #%u", (unsigned)g_ChildSectionLab.writes);
        } else snprintf(g_ChildSectionLab.status, sizeof(g_ChildSectionLab.status), "WRITE failed: no mapped view");
        break;
    case 4: /* Read */
        if (!g_ChildSectionLab.view) child_section_action(ipc, 2);
        if (g_ChildSectionLab.view) {
            g_ChildSectionLab.reads++;
            snprintf(g_ChildSectionLab.lastRead, sizeof(g_ChildSectionLab.lastRead), "%s", (const char*)g_ChildSectionLab.view);
            snprintf(g_ChildSectionLab.status, sizeof(g_ChildSectionLab.status), "READ <- %.80s", g_ChildSectionLab.lastRead[0] ? g_ChildSectionLab.lastRead : "<empty>");
        } else snprintf(g_ChildSectionLab.status, sizeof(g_ChildSectionLab.status), "READ failed: no mapped view");
        break;
    case 5: /* Signal */
        child_section_ensure_event();
        if (g_ChildSectionLab.hEvent && SetEvent(g_ChildSectionLab.hEvent)) {
            g_ChildSectionLab.signals++;
            snprintf(g_ChildSectionLab.status, sizeof(g_ChildSectionLab.status), "SetEvent(section event) -> OK signals=%u", (unsigned)g_ChildSectionLab.signals);
        } else snprintf(g_ChildSectionLab.status, sizeof(g_ChildSectionLab.status), "SetEvent(section event) -> FAIL");
        break;
    case 6: /* Wait0 */
        child_section_ensure_event();
        g_ChildSectionLab.lastWait = g_ChildSectionLab.hEvent ? WaitForSingleObject(g_ChildSectionLab.hEvent, 0) : WAIT_FAILED;
        g_ChildSectionLab.waits++;
        if (g_ChildSectionLab.lastWait == WAIT_OBJECT_0) {
            ResetEvent(g_ChildSectionLab.hEvent);
            child_section_action(ipc, 4);
        } else snprintf(g_ChildSectionLab.status, sizeof(g_ChildSectionLab.status), "WaitForSingleObject(event,0) -> 0x%x", (unsigned)g_ChildSectionLab.lastWait);
        break;
    case 7: /* Unmap */
        if (g_ChildSectionLab.view) { UnmapViewOfFile(g_ChildSectionLab.view); g_ChildSectionLab.view = NULL; }
        snprintf(g_ChildSectionLab.status, sizeof(g_ChildSectionLab.status), "UnmapViewOfFile -> done; handles remain open");
        break;
    case 8: /* Close */
        child_section_close_all();
        snprintf(g_ChildSectionLab.status, sizeof(g_ChildSectionLab.status), "Unmap + CloseHandle all section/event handles");
        break;
    default: break;
    }
    child_section_render(ipc, WM_PAINT, g_ChildSectionLab.status);
}

static LRESULT child_section_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    (void)wp;
    ChildIpcContext* ipc = g_GuiIpcRuntime;
    if (msg == WM_CREATE) {
        memset(&g_ChildSectionLab, 0, sizeof(g_ChildSectionLab));
        g_ChildSectionLab.hwnd = hwnd;
        snprintf(g_ChildSectionLab.status, sizeof(g_ChildSectionLab.status), "SectionLab OOP ready - Create/Open/Map shared section.");
        child_section_render(ipc, msg, "sectionlab create"); return 0;
    }
    if (msg == WM_WINDOWPOSCHANGED || msg == WM_PAINT) { child_section_render(ipc, msg, g_ChildSectionLab.status); return 0; }
    if (msg == WM_LBUTTONDOWN) {
        int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
        ChildMiniRect b[9]; child_button_rects(b, 9, 12, 38, 74, 24, 6);
        for (int i = 0; i < 9; ++i) if (child_rect_hit(&b[i], x, y)) { child_section_action(ipc, i); return 0; }
        return 0;
    }
    if (msg == WM_CLOSE) { if (ipc) ipc->close_seen = 1; child_section_close_all(); child_section_render(ipc, msg, "sectionlab close"); return 0; }
    return 0;
}

static int child_sectionlab_main(int argc, char** argv, ChildIpcContext* ipc)
{
    const char* title = "SectionLab [OOP v71]";
    int x = 380, y = 180, w = 820, h = 360;
    if (argc > 0 && argv && argv[0] && argv[0][0]) title = argv[0];
    if (argc > 1 && argv[1]) x = atoi(argv[1]);
    if (argc > 2 && argv[2]) y = atoi(argv[2]);
    if (argc > 3 && argv[3]) w = atoi(argv[3]);
    if (argc > 4 && argv[4]) h = atoi(argv[4]);
    if (w < 700) w = 700;
    if (h < 320) h = 320;
    MyGuiIpcRuntimeAttach(ipc);
    child_shared_update(ipc, "sectionlab-oop-runtime-start", argc, argv, 0);
    WNDCLASSEXA wc; memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc); wc.lpfnWndProc = child_section_wndproc; wc.lpszClassName = "myOS.OOPSectionLab";
    ATOM atom = RegisterClassExA(&wc);
    HWND hwnd = atom ? CreateWindowExA(0, wc.lpszClassName, title, 0, x, y, w, h, 0, NULL, NULL, NULL) : 0;
    if (hwnd) { child_section_wndproc(hwnd, WM_CREATE, 0, 0); child_section_render(ipc, WM_PAINT, "sectionlab window created"); }
    child_gui_initial_ready(ipc, hwnd, "sectionlab WM_CREATE/first paint complete; initial OOP visual ready");
    child_ipc_send(ipc, MYOS_IPC_OP_PING, (uint32_t)hwnd, "v71 sectionlab oop started");
    uint32_t heartbeat = 0;
    while (hwnd && ipc && !ipc->close_seen) {
        MSG msg;
        if (GetMessageA(&msg, 0, 0, 0)) DispatchMessageA(&msg);
        child_shared_update(ipc, "sectionlab-oop-message-loop", argc, argv, 0);
        if ((heartbeat++ % 30u) == 0u) child_ipc_send(ipc, MYOS_IPC_OP_PING, heartbeat, "v71 sectionlab heartbeat");
    }
    child_section_close_all();
    child_shared_update(ipc, ipc->close_seen ? "sectionlab-close-seen" : "sectionlab-exiting", argc, argv, 71);
    child_ipc_send(ipc, MYOS_IPC_OP_EXIT, 71, ipc->close_seen ? "sectionlab WM_CLOSE exit report" : "sectionlab exit report");
    return 71;
}


/* v72: OOP StateBusLab / dirty-notify shared-state demo.
   Two independent GUI children share a named Section as the payload lane.
   The publisher writes the latest state into the section and then posts only
   a tiny dirty signal (plus SetEvent for wait-style probes).  The subscriber
   reads the current state from its own mmap; no payload is copied in the
   window/message queue. */
#define STATEBUS_MAGIC 0x53544232u /* 'STB2' */
#define STATEBUS_NOTIFY (WM_USER + 0x720u)

static const char* g_v72_statebus_section_name = "Global\\myos.v72.statebus.section";
static const char* g_v72_statebus_event_name   = "Global\\myos.v72.statebus.event";

typedef struct ChildStateBusPayload {
    uint32_t magic;
    uint32_t seqBegin;
    uint32_t version;
    uint32_t seqEnd;
    uint32_t publisherPid;
    uint32_t publisherHwnd;
    uint32_t subscriberPid;
    uint32_t subscriberHwnd;
    uint32_t writes;
    uint32_t notifyPosts;
    uint32_t notifyReceived;
    uint32_t coalesced;
    uint32_t eventSignals;
    uint32_t waitHits;
    uint32_t notifyPending;
    uint32_t lastMsg;
    int32_t  lastX;
    int32_t  lastY;
    int32_t  lastW;
    int32_t  lastH;
    char     text[256];
} ChildStateBusPayload;

typedef struct ChildStateBusLabState {
    HWND hwnd;
    HANDLE hMap;
    HANDLE hOpen;
    HANDLE hEvent;
    ChildStateBusPayload* view;
    uint32_t role; /* 0 = neutral, 1 = publisher, 2 = subscriber */
    uint32_t ops;
    uint32_t localPublishes;
    uint32_t localReads;
    uint32_t localNotifies;
    uint32_t localWaits;
    uint32_t lastSeenVersion;
    uint32_t lastWait;
    char status[180];
    char lastRead[256];
} ChildStateBusLabState;

static ChildStateBusLabState g_ChildStateBus;

static void child_statebus_close_all(void)
{
    if (g_ChildStateBus.view) { UnmapViewOfFile(g_ChildStateBus.view); g_ChildStateBus.view = NULL; }
    if (g_ChildStateBus.hMap) { CloseHandle(g_ChildStateBus.hMap); g_ChildStateBus.hMap = 0; }
    if (g_ChildStateBus.hOpen) { CloseHandle(g_ChildStateBus.hOpen); g_ChildStateBus.hOpen = 0; }
    if (g_ChildStateBus.hEvent) { CloseHandle(g_ChildStateBus.hEvent); g_ChildStateBus.hEvent = 0; }
}

static void child_statebus_ensure_event(void)
{
    if (!g_ChildStateBus.hEvent) g_ChildStateBus.hEvent = OpenEventA(EVENT_ALL_ACCESS, FALSE, g_v72_statebus_event_name);
    if (!g_ChildStateBus.hEvent) g_ChildStateBus.hEvent = CreateEventA(NULL, TRUE, FALSE, g_v72_statebus_event_name);
}

static int child_statebus_ensure_map(ChildIpcContext* ipc, int writeAccess)
{
    (void)ipc;
    if (!g_ChildStateBus.hMap && !g_ChildStateBus.hOpen)
        g_ChildStateBus.hOpen = OpenFileMappingA(FILE_MAP_READ|FILE_MAP_WRITE, FALSE, g_v72_statebus_section_name);
    if (!g_ChildStateBus.hMap && !g_ChildStateBus.hOpen)
        g_ChildStateBus.hMap = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 4096, g_v72_statebus_section_name);

    HANDLE h = g_ChildStateBus.hMap ? g_ChildStateBus.hMap : g_ChildStateBus.hOpen;
    if (!g_ChildStateBus.view && h) {
        DWORD access = FILE_MAP_READ | (writeAccess ? FILE_MAP_WRITE : 0u);
        g_ChildStateBus.view = (ChildStateBusPayload*)MapViewOfFile(h, access, 0, 0, 4096);
    }
    if (g_ChildStateBus.view && g_ChildStateBus.view->magic != STATEBUS_MAGIC && writeAccess) {
        memset(g_ChildStateBus.view, 0, sizeof(*g_ChildStateBus.view));
        g_ChildStateBus.view->magic = STATEBUS_MAGIC;
        g_ChildStateBus.view->seqBegin = 2;
        g_ChildStateBus.view->seqEnd = 2;
        FlushViewOfFile(g_ChildStateBus.view, sizeof(*g_ChildStateBus.view));
    }
    child_statebus_ensure_event();
    return g_ChildStateBus.view != NULL;
}

static int child_statebus_read_snapshot(ChildStateBusPayload* out)
{
    if (!out || !g_ChildStateBus.view || g_ChildStateBus.view->magic != STATEBUS_MAGIC) return 0;
    for (int attempt = 0; attempt < 8; ++attempt) {
        uint32_t a = g_ChildStateBus.view->seqBegin;
        ChildStateBusPayload tmp = *g_ChildStateBus.view;
        uint32_t b = g_ChildStateBus.view->seqEnd;
        if (a == b && ((a & 1u) == 0u) && tmp.magic == STATEBUS_MAGIC) {
            *out = tmp;
            return 1;
        }
        usleep(1000);
    }
    return 0;
}

static void child_statebus_write_payload(ChildIpcContext* ipc, int spamIndex)
{
    if (!child_statebus_ensure_map(ipc, 1) || !g_ChildStateBus.view) {
        snprintf(g_ChildStateBus.status, sizeof(g_ChildStateBus.status), "PUBLISH failed: no shared state section");
        return;
    }

    ChildStateBusPayload* p = g_ChildStateBus.view;
    uint32_t seq = p->seqEnd + 1u;
    if ((seq & 1u) == 0u) seq++;
    p->seqBegin = seq;
    p->magic = STATEBUS_MAGIC;
    p->version++;
    p->publisherPid = ipc ? ipc->myPid : 0u;
    p->publisherHwnd = g_ChildStateBus.hwnd;
    p->writes++;
    p->lastMsg = STATEBUS_NOTIFY;
    p->lastX = spamIndex;
    p->lastY = (int32_t)g_ChildStateBus.localPublishes;
    p->lastW = ipc && ipc->shared ? (int32_t)ipc->shared->gui_w : 0;
    p->lastH = ipc && ipc->shared ? (int32_t)ipc->shared->gui_h : 0;
    snprintf(p->text, sizeof(p->text), "v72 StateBus payload v%u from myPid=%u hwnd=%u linuxPid=%ld spam=%d",
             (unsigned)p->version, ipc ? ipc->myPid : 0u, (unsigned)g_ChildStateBus.hwnd, (long)getpid(), spamIndex);

    int shouldPost = 0;
    if (!p->notifyPending && p->subscriberHwnd) {
        p->notifyPending = 1;
        p->notifyPosts++;
        shouldPost = 1;
    } else if (p->notifyPending) {
        p->coalesced++;
    }
    p->eventSignals++;
    uint32_t version = p->version;
    HWND target = (HWND)p->subscriberHwnd;
    seq++;
    if (seq & 1u) seq++;
    p->seqEnd = seq;
    p->seqBegin = seq;
    FlushViewOfFile(p, sizeof(*p));

    g_ChildStateBus.localPublishes++;
    if (g_ChildStateBus.hEvent) SetEvent(g_ChildStateBus.hEvent);
    if (shouldPost && target) PostMessageA(target, STATEBUS_NOTIFY, (WPARAM)version, (LPARAM)g_ChildStateBus.hwnd);
    snprintf(g_ChildStateBus.status, sizeof(g_ChildStateBus.status),
             "PUBLISH v%u -> subHWND=%u %s", (unsigned)version, (unsigned)target, shouldPost ? "POSTED dirty msg" : "COALESCED/no-sub");
}

static void child_statebus_read_now(ChildIpcContext* ipc, const char* reason)
{
    child_statebus_ensure_map(ipc, 1);
    ChildStateBusPayload snap;
    if (!child_statebus_read_snapshot(&snap)) {
        snprintf(g_ChildStateBus.status, sizeof(g_ChildStateBus.status), "%s failed: no stable shared state", reason ? reason : "READ");
        return;
    }
    g_ChildStateBus.localReads++;
    g_ChildStateBus.lastSeenVersion = snap.version;
    snprintf(g_ChildStateBus.lastRead, sizeof(g_ChildStateBus.lastRead), "%s", snap.text);
    snprintf(g_ChildStateBus.status, sizeof(g_ChildStateBus.status),
             "%s <- v%u writes=%u posted=%u coal=%u pending=%u", reason ? reason : "READ",
             (unsigned)snap.version, (unsigned)snap.writes, (unsigned)snap.notifyPosts,
             (unsigned)snap.coalesced, (unsigned)snap.notifyPending);
}

static void child_statebus_bind_role(ChildIpcContext* ipc, uint32_t role)
{
    if (!child_statebus_ensure_map(ipc, 1) || !g_ChildStateBus.view) {
        snprintf(g_ChildStateBus.status, sizeof(g_ChildStateBus.status), "ROLE failed: map missing");
        return;
    }
    g_ChildStateBus.role = role;
    ChildStateBusPayload* p = g_ChildStateBus.view;
    uint32_t seq = p->seqEnd + 1u;
    if ((seq & 1u) == 0u) seq++;
    p->seqBegin = seq;
    p->magic = STATEBUS_MAGIC;
    if (role == 1) { p->publisherPid = ipc ? ipc->myPid : 0u; p->publisherHwnd = g_ChildStateBus.hwnd; }
    if (role == 2) { p->subscriberPid = ipc ? ipc->myPid : 0u; p->subscriberHwnd = g_ChildStateBus.hwnd; p->notifyPending = 0; }
    seq++;
    if (seq & 1u) seq++;
    p->seqEnd = seq;
    p->seqBegin = seq;
    FlushViewOfFile(p, sizeof(*p));
    snprintf(g_ChildStateBus.status, sizeof(g_ChildStateBus.status), "%s bound: myPid=%u hwnd=%u section=%s",
             role == 1 ? "Publisher" : "Subscriber", ipc ? ipc->myPid : 0u, (unsigned)g_ChildStateBus.hwnd, g_v72_statebus_section_name);
}

static void child_statebus_clear_pending(ChildIpcContext* ipc)
{
    if (!child_statebus_ensure_map(ipc, 1) || !g_ChildStateBus.view || g_ChildStateBus.view->magic != STATEBUS_MAGIC) return;
    uint32_t seq = g_ChildStateBus.view->seqEnd + 1u;
    if ((seq & 1u) == 0u) seq++;
    g_ChildStateBus.view->seqBegin = seq;
    g_ChildStateBus.view->notifyPending = 0;
    g_ChildStateBus.view->notifyReceived++;
    seq++;
    if (seq & 1u) seq++;
    g_ChildStateBus.view->seqEnd = seq;
    g_ChildStateBus.view->seqBegin = seq;
    FlushViewOfFile(g_ChildStateBus.view, sizeof(*g_ChildStateBus.view));
}

static void child_statebus_render(ChildIpcContext* ipc, UINT reason, const char* status)
{
    if (!ipc || !ipc->shared) return;
    int win_w = (int)ipc->shared->gui_w;
    int win_h = (int)ipc->shared->gui_h;
    int cw = win_w - 2;
    int ch = win_h - 24 - 1;
    if (cw < 720) cw = 720;
    if (ch < 300) ch = 300;
    child_gdi_reset(ipc, cw, ch, reason, status ? status : "statebus v72 render");
    child_gdi_text(ipc, 12, 10, cw - 24, 16, "StateBusLab [OOP v72] - shared Section payload + coalesced dirty PostMessage/Event", CHILD_COLOR(185,235,255), MYOS_GDI_TEXT_LEFT);

    ChildMiniRect b[9]; child_button_rects(b, 9, 12, 38, 78, 24, 6);
    const char* labels[9] = { "Pub", "Sub", "Map", "Publish", "Read", "Wait0", "Spam100", "Reset", "Close" };
    for (int i = 0; i < 9; ++i) child_draw_button(ipc, b[i], labels[i]);

    ChildStateBusPayload snap;
    int have = child_statebus_read_snapshot(&snap);
    char line[256];
    snprintf(line, sizeof(line), "myPid=%u linuxPid=%ld hwnd=%u role=%s hMap=0x%x hOpen=0x%x hEvent=0x%x view=%p local pub/read/notif/wait=%u/%u/%u/%u",
             ipc->myPid, (long)getpid(), (unsigned)g_ChildStateBus.hwnd,
             g_ChildStateBus.role == 1 ? "PUB" : (g_ChildStateBus.role == 2 ? "SUB" : "neutral"),
             (unsigned)g_ChildStateBus.hMap, (unsigned)g_ChildStateBus.hOpen, (unsigned)g_ChildStateBus.hEvent,
             g_ChildStateBus.view, (unsigned)g_ChildStateBus.localPublishes, (unsigned)g_ChildStateBus.localReads,
             (unsigned)g_ChildStateBus.localNotifies, (unsigned)g_ChildStateBus.localWaits);
    child_gdi_text_n(ipc, 12, 78, cw - 24, 14, line, sizeof(line), CHILD_COLOR(230,230,245), MYOS_GDI_TEXT_LEFT);

    child_gdi_text_n(ipc, 12, 100, cw - 24, 14, g_ChildStateBus.status, sizeof(g_ChildStateBus.status), CHILD_COLOR(255,230,165), MYOS_GDI_TEXT_LEFT);
    child_gdi_text_n(ipc, 12, 122, cw - 24, 14, ipc->shared->kernel_status, sizeof(ipc->shared->kernel_status), CHILD_COLOR(190,215,255), MYOS_GDI_TEXT_LEFT);

    if (have) {
        snprintf(line, sizeof(line), "shared v=%u pubPid=%u pubHWND=%u subPid=%u subHWND=%u writes=%u posts=%u recv=%u coal=%u pending=%u eventSig=%u waitHits=%u",
                 (unsigned)snap.version, (unsigned)snap.publisherPid, (unsigned)snap.publisherHwnd,
                 (unsigned)snap.subscriberPid, (unsigned)snap.subscriberHwnd, (unsigned)snap.writes,
                 (unsigned)snap.notifyPosts, (unsigned)snap.notifyReceived, (unsigned)snap.coalesced,
                 (unsigned)snap.notifyPending, (unsigned)snap.eventSignals, (unsigned)snap.waitHits);
    } else {
        snprintf(line, sizeof(line), "shared: <not mapped/initialized yet> section=%s", g_v72_statebus_section_name);
    }
    child_gdi_text_n(ipc, 12, 150, cw - 24, 14, line, sizeof(line), CHILD_COLOR(175,255,185), MYOS_GDI_TEXT_LEFT);
    snprintf(line, sizeof(line), "last read: %.190s", g_ChildStateBus.lastRead[0] ? g_ChildStateBus.lastRead : (have ? snap.text : "<empty>"));
    child_gdi_text_n(ipc, 12, 174, cw - 24, 14, line, sizeof(line), CHILD_COLOR(235,245,255), MYOS_GDI_TEXT_LEFT);
    snprintf(line, sizeof(line), "map backing: %.200s bytes=%u", g_child_kreq_last_map_name[0] ? g_child_kreq_last_map_name : "<none yet>", (unsigned)g_child_kreq_last_map_size);
    child_gdi_text_n(ipc, 12, 198, cw - 24, 14, line, sizeof(line), CHILD_COLOR(175,255,185), MYOS_GDI_TEXT_LEFT);
    child_gdi_text(ipc, 12, 232, cw - 24, 14, "Test: open pair. Subscriber clicks Sub/Map. Publisher clicks Pub/Publish or Spam100. Subscriber gets one dirty msg and reads latest state.", CHILD_COLOR(220,220,235), MYOS_GDI_TEXT_LEFT);
    child_gdi_text(ipc, 12, 252, cw - 24, 14, "This is the WindowState/DWM pattern: shared memory holds current state; queue/event only says 'dirty, re-read'.", CHILD_COLOR(220,220,235), MYOS_GDI_TEXT_LEFT);
    ipc->shared->gdi_sequence++;
    ipc->shared->gdi_paint_count++;
}

static void child_statebus_action(ChildIpcContext* ipc, int action)
{
    g_ChildStateBus.ops++;
    switch (action) {
    case 0: child_statebus_bind_role(ipc, 1); break; /* Pub */
    case 1: child_statebus_bind_role(ipc, 2); break; /* Sub */
    case 2:
        if (child_statebus_ensure_map(ipc, 1)) snprintf(g_ChildStateBus.status, sizeof(g_ChildStateBus.status), "MAP OK section=%s view=%p", g_v72_statebus_section_name, g_ChildStateBus.view);
        else snprintf(g_ChildStateBus.status, sizeof(g_ChildStateBus.status), "MAP failed");
        break;
    case 3: child_statebus_write_payload(ipc, 0); break;
    case 4: child_statebus_read_now(ipc, "READ"); break;
    case 5:
        child_statebus_ensure_event();
        g_ChildStateBus.lastWait = g_ChildStateBus.hEvent ? WaitForSingleObject(g_ChildStateBus.hEvent, 0) : WAIT_FAILED;
        g_ChildStateBus.localWaits++;
        if (g_ChildStateBus.lastWait == WAIT_OBJECT_0) {
            if (g_ChildStateBus.view && g_ChildStateBus.view->magic == STATEBUS_MAGIC) { g_ChildStateBus.view->waitHits++; FlushViewOfFile(g_ChildStateBus.view, sizeof(*g_ChildStateBus.view)); }
            ResetEvent(g_ChildStateBus.hEvent);
            child_statebus_read_now(ipc, "WAIT0 dirty");
        } else snprintf(g_ChildStateBus.status, sizeof(g_ChildStateBus.status), "WaitForSingleObject(event,0) -> 0x%x", (unsigned)g_ChildStateBus.lastWait);
        break;
    case 6:
        for (int i = 1; i <= 100; ++i) child_statebus_write_payload(ipc, i);
        break;
    case 7:
        if (g_ChildStateBus.view && g_ChildStateBus.view->magic == STATEBUS_MAGIC) { g_ChildStateBus.view->notifyPending = 0; FlushViewOfFile(g_ChildStateBus.view, sizeof(*g_ChildStateBus.view)); }
        if (g_ChildStateBus.hEvent) ResetEvent(g_ChildStateBus.hEvent);
        snprintf(g_ChildStateBus.status, sizeof(g_ChildStateBus.status), "Reset dirty-pending + event");
        break;
    case 8:
        child_statebus_close_all();
        snprintf(g_ChildStateBus.status, sizeof(g_ChildStateBus.status), "Unmap + CloseHandle all StateBus handles");
        break;
    default: break;
    }
    child_statebus_render(ipc, WM_PAINT, g_ChildStateBus.status);
}

static LRESULT child_statebus_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    ChildIpcContext* ipc = g_GuiIpcRuntime;
    if (msg == WM_CREATE) {
        memset(&g_ChildStateBus, 0, sizeof(g_ChildStateBus));
        g_ChildStateBus.hwnd = hwnd;
        snprintf(g_ChildStateBus.status, sizeof(g_ChildStateBus.status), "StateBus OOP ready - bind Pub/Sub and share current state via Section.");
        child_statebus_render(ipc, msg, "statebus create");
        return 0;
    }
    if (msg == WM_WINDOWPOSCHANGED || msg == WM_PAINT) { child_statebus_render(ipc, msg, g_ChildStateBus.status); return 0; }
    if (msg == WM_LBUTTONDOWN) {
        int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
        ChildMiniRect b[9]; child_button_rects(b, 9, 12, 38, 78, 24, 6);
        for (int i = 0; i < 9; ++i) if (child_rect_hit(&b[i], x, y)) { child_statebus_action(ipc, i); return 0; }
        return 0;
    }
    if (msg == STATEBUS_NOTIFY) {
        g_ChildStateBus.localNotifies++;
        child_statebus_clear_pending(ipc);
        child_statebus_read_now(ipc, "DIRTY MSG");
        child_statebus_render(ipc, msg, g_ChildStateBus.status);
        return 0;
    }
    if (msg == WM_CLOSE) { if (ipc) ipc->close_seen = 1; child_statebus_close_all(); child_statebus_render(ipc, msg, "statebus close"); return 0; }
    (void)wp;
    return 0;
}

static int child_statebus_main(int argc, char** argv, ChildIpcContext* ipc)
{
    const char* title = "StateBusLab [OOP v72]";
    int x = 320, y = 180, w = 860, h = 380;
    if (argc > 0 && argv && argv[0] && argv[0][0]) title = argv[0];
    if (argc > 1 && argv[1]) x = atoi(argv[1]);
    if (argc > 2 && argv[2]) y = atoi(argv[2]);
    if (argc > 3 && argv[3]) w = atoi(argv[3]);
    if (argc > 4 && argv[4]) h = atoi(argv[4]);
    if (w < 760) w = 760;
    if (h < 340) h = 340;
    MyGuiIpcRuntimeAttach(ipc);
    child_shared_update(ipc, "statebus-oop-runtime-start", argc, argv, 0);
    WNDCLASSEXA wc; memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc); wc.lpfnWndProc = child_statebus_wndproc; wc.lpszClassName = "myOS.OOPStateBusLab";
    ATOM atom = RegisterClassExA(&wc);
    HWND hwnd = atom ? CreateWindowExA(0, wc.lpszClassName, title, 0, x, y, w, h, 0, NULL, NULL, NULL) : 0;
    if (hwnd) {
        child_statebus_wndproc(hwnd, WM_CREATE, 0, 0);
        if (strstr(title, "Publisher") || strstr(title, "PUB")) child_statebus_action(ipc, 0);
        if (strstr(title, "Subscriber") || strstr(title, "SUB")) child_statebus_action(ipc, 1);
        child_statebus_render(ipc, WM_PAINT, "statebus window created");
    }
    child_gui_initial_ready(ipc, hwnd, "statebus WM_CREATE/first paint complete; initial OOP visual ready");
    child_ipc_send(ipc, MYOS_IPC_OP_PING, (uint32_t)hwnd, "v72 statebus oop started");
    uint32_t heartbeat = 0;
    while (hwnd && ipc && !ipc->close_seen) {
        MSG msg;
        if (GetMessageA(&msg, 0, 0, 0)) DispatchMessageA(&msg);
        child_shared_update(ipc, "statebus-oop-message-loop", argc, argv, 0);
        if ((heartbeat++ % 30u) == 0u) child_ipc_send(ipc, MYOS_IPC_OP_PING, heartbeat, "v72 statebus heartbeat");
    }
    child_statebus_close_all();
    child_shared_update(ipc, ipc->close_seen ? "statebus-close-seen" : "statebus-exiting", argc, argv, 72);
    child_ipc_send(ipc, MYOS_IPC_OP_EXIT, 72, ipc->close_seen ? "statebus WM_CLOSE exit report" : "statebus exit report");
    return 72;
}




/* v75: OOP SurfaceLab.
   This is the first DWM-lite backing-store producer: the child creates a
   named FileMapping, maps it in its own address space, writes XRGB8888 pixels,
   and publishes only shm metadata/dirty counters through the existing IPC
   diagnostics section. The parent compositor maps that same shm read-only and
   blits the persistent frame. */
#define CHILD_SURFACE_NAME "Global\\myos.v75.surface.lab"
#define CHILD_SURFACE_W 560u
#define CHILD_SURFACE_H 300u

typedef struct ChildSurfaceLab {
    HWND hwnd;
    HANDLE hMap;
    MySurfaceHeader* hdr;
    void* libgbm;
    void* gbmDev;
    void* gbmBo;
    void* gbmMap;
    void* gbmMapData;
    int drmFd;
    int dmabufFd;
    uint32_t gbmStride;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t frame;
    uint32_t clicks;
    uint32_t maps;
    uint32_t draws;
    uint32_t spam;
    uint32_t unmaps;
    uint32_t initialized;
    uint32_t duplicateCreates;
    char status[MYOS_IPC_TEXT_MAX];
} ChildSurfaceLab;

static ChildSurfaceLab g_ChildSurface;
static void child_surface_publish_shared(ChildIpcContext* ipc, const char* status);

static uint32_t child_surface_rgb(uint32_t r, uint32_t g, uint32_t b)
{
    return ((r & 255u) << 16) | ((g & 255u) << 8) | (b & 255u);
}

static size_t child_surface_total_size(uint32_t w, uint32_t h, uint32_t stride)
{
    (void)w;
    return sizeof(MySurfaceHeader) + (size_t)stride * (size_t)h;
}

static int child_surface_strict_dmabuf_required(void)
{
    /* v877: strict dma-buf production is the active build contract, not a
       runner-selected mode.  Missing GBM/DRM must fail loudly instead of
       silently falling back to shared-memory pixels. */
    return 1;
}

static void child_surface_init_once(HWND hwnd)
{
    if (g_ChildSurface.initialized) {
        if (hwnd && !g_ChildSurface.hwnd) g_ChildSurface.hwnd = hwnd;
        return;
    }
    memset(&g_ChildSurface, 0, sizeof(g_ChildSurface));
    g_ChildSurface.initialized = 1;
    g_ChildSurface.hwnd = hwnd;
    g_ChildSurface.drmFd = -1;
    g_ChildSurface.dmabufFd = -1;
    g_ChildSurface.width = CHILD_SURFACE_W;
    g_ChildSurface.height = CHILD_SURFACE_H;
    g_ChildSurface.stride = CHILD_SURFACE_W * 4u;
    snprintf(g_ChildSurface.status, sizeof(g_ChildSurface.status),
             "ready: strict=%d DMA-BUF not created yet", child_surface_strict_dmabuf_required());
}


#ifndef DRM_FORMAT_XRGB8888
#define DRM_FORMAT_XRGB8888 0x34325258u
#endif
#define CHILD_GBM_BO_USE_RENDERING (1u << 2)
#define CHILD_GBM_BO_USE_WRITE     (1u << 3)
#define CHILD_GBM_BO_USE_LINEAR    (1u << 4)
#define CHILD_GBM_TRANSFER_WRITE   2u

typedef void* (*ChildPfnGbmCreateDevice)(int);
typedef void (*ChildPfnGbmDeviceDestroy)(void*);
typedef void* (*ChildPfnGbmBoCreate)(void*, uint32_t, uint32_t, uint32_t, uint32_t);
typedef void (*ChildPfnGbmBoDestroy)(void*);
typedef int (*ChildPfnGbmBoGetFd)(void*);
typedef uint32_t (*ChildPfnGbmBoGetStride)(void*);
typedef uint64_t (*ChildPfnGbmBoGetModifier)(void*);
typedef void* (*ChildPfnGbmBoMap)(void*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t*, void**);
typedef void (*ChildPfnGbmBoUnmap)(void*, void*);

static int child_ipc_send_fd(ChildIpcContext* ipc, const MyProcessIpcMessage* msg, int fd)
{
    if (!ipc || ipc->fd < 0 || !msg || fd < 0) return 0;
    struct iovec iov; memset(&iov, 0, sizeof(iov));
    iov.iov_base = (void*)msg; iov.iov_len = sizeof(*msg);
    char control[CMSG_SPACE(sizeof(int))]; memset(control, 0, sizeof(control));
    struct msghdr mh; memset(&mh, 0, sizeof(mh));
    mh.msg_iov = &iov; mh.msg_iovlen = 1; mh.msg_control = control; mh.msg_controllen = sizeof(control);
    struct cmsghdr* c = CMSG_FIRSTHDR(&mh);
    c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &fd, sizeof(fd));
    /* v861: sendmsg() should advertise the complete ancillary buffer, not only
       cmsg_len.  Some kernels tolerate CMSG_LEN here, but SCM_RIGHTS examples and
       POSIX/Linux practice use CMSG_SPACE so padding cannot truncate the FD. */
    mh.msg_controllen = sizeof(control);
#ifdef MSG_NOSIGNAL
    return sendmsg(ipc->fd, &mh, MSG_NOSIGNAL) == (ssize_t)sizeof(*msg);
#else
    return sendmsg(ipc->fd, &mh, 0) == (ssize_t)sizeof(*msg);
#endif
}


typedef struct ChildRedirectSurface {
    int initialized;
    int ready;
    int fd_sent;
    HANDLE hMap;
    MySurfaceHeader* hdr;
    void* libgbm;
    void* gbmDev;
    void* gbmBo;
    void* gbmMap;
    void* gbmMapData;
    int drmFd;
    int dmabufFd;
    uint32_t width;          /* allocated/bucket width */
    uint32_t height;         /* allocated/bucket height */
    uint32_t requestedWidth;
    uint32_t requestedHeight;
    uint32_t stride;
    uint64_t dmabufModifier;
    uint32_t seq;
    uint32_t paints;
    char mapName[MYOS_IPC_IMAGE_MAX];
    char planName[64];
    char status[MYOS_IPC_TEXT_MAX];
} ChildRedirectSurface;

static ChildRedirectSurface g_ChildRedirect;

static int child_redirect_gpu_mode(void)
{
    /* v923-spike phase 1: while this gate file exists the redirect BO is a
       GPU-WRITTEN producer surface (child-side GLES render into the BO via
       EGLImage/FBO, no CPU map ever touches it).  This is the "real GPU
       producers publish their own dmabuf" contract the v905 comments reserve.
       Cached once per process so the paint hot path does not stat() per call. */
    static int cached = -1;
    if (cached < 0) cached = (access("/tmp/myos_spike_gpu", F_OK) == 0) ? 1 : 0;
    return cached;
}

static int g_ChildForceShmRedirect = 0; /* v925: bridge/QPA producers force this */

static int child_redirect_shm_mode(void)
{
    /* v925: compositor-owned SHM lane.  The child paints CPU pixels straight
       into the shared MySurfaceHeader section (no gbm, no dmabuf); the
       compositor uploads them into a pool-owned GL_TEXTURE_2D.  This is the
       PVR-safe cross-process client-content path. */
    if (g_ChildForceShmRedirect) return 1;
    static int cached = -1;
    if (cached < 0) cached = (access("/tmp/myos_spike_shm", F_OK) == 0) ? 1 : 0;
    return cached;
}

static int child_redirect_required(void)
{
    /* v905: generic apphost GDI uses the retained command-surface route just
       like SDK GDI.  Do not create a CPU-written redirect DMA-BUF for classic
       GDI; the broker turns the recorded commands into GPU-DWM primitives.
       Dedicated GPU producers may still publish real dmabuf surfaces through
       their own explicit path. */
    if (g_ChildRedirectDisabled) return 0;
    /* v923/v925-spike gates: phase 0 (CPU-written dmabuf repro), phase 1
       (GPU-written producer), v925 (compositor-owned SHM).  Default behavior
       without a gate file is unchanged. */
    if (child_redirect_shm_mode()) return 1;
    if (child_redirect_gpu_mode()) return 1;
    if (access("/tmp/myos_spike_redirect", F_OK) == 0) return 1;
    return 0;
}

static uint32_t child_redirect_bucket_dim(uint32_t v)
{
    if (v < 1u) v = 1u;
    uint32_t q = (v <= 256u) ? 64u : (v <= 1024u ? 128u : 256u);
    uint32_t r = (v + q - 1u) & ~(q - 1u);
    return r ? r : v;
}

static void child_redirect_publish(ChildIpcContext* ipc, const char* status)
{
    static char s_last_redirect_status[MYOS_IPC_TEXT_MAX];
    if (status && status[0] && strcmp(s_last_redirect_status, status) != 0) {
        snprintf(s_last_redirect_status, sizeof(s_last_redirect_status), "%s", status);
        if (strstr(status, "failed") || strstr(status, "ready"))
            fprintf(stderr, "%s %s\n", strstr(status, "failed") ? "[REDIRECT-FAIL]" : "[REDIRECT-OK]", status);
    }
    if (!ipc || !ipc->shared) return;
    MyProcessIpcShared* sh = ipc->shared;
    sh->surface_enabled = 1;
    sh->surface_mapped = g_ChildRedirect.hdr ? 1u : 0u;
    sh->surface_width = g_ChildRedirect.width;
    sh->surface_height = g_ChildRedirect.height;
    sh->surface_stride = g_ChildRedirect.stride;
    sh->surface_format = MYOS_SURFACE_FORMAT_XRGB8888;
    sh->content_seq = g_ChildRedirect.hdr ? g_ChildRedirect.hdr->seqEnd : g_ChildRedirect.seq;
    sh->surface_paint_count = g_ChildRedirect.paints;
    if (g_ChildRedirect.hdr) {
        sh->surface_dirty_left = (uint32_t)g_ChildRedirect.hdr->dirtyLeft;
        sh->surface_dirty_top = (uint32_t)g_ChildRedirect.hdr->dirtyTop;
        sh->surface_dirty_right = (uint32_t)g_ChildRedirect.hdr->dirtyRight;
        sh->surface_dirty_bottom = (uint32_t)g_ChildRedirect.hdr->dirtyBottom;
    }
    sh->surface_map_size = g_ChildRedirect.stride && g_ChildRedirect.height
        ? (uint32_t)(sizeof(MySurfaceHeader) + (size_t)g_ChildRedirect.stride * (size_t)g_ChildRedirect.height)
        : 0u;
    /* v863: DMA-BUF readiness is FD/BO ownership, not whether a CPU write
       transfer is currently mapped.  On VF2 the CPU map is deliberately
       short-lived so gbm_bo_unmap() can flush the write before the parent
       imports/draws the EGLImage. */
    sh->surface_dmabuf_ready = (g_ChildRedirect.ready && g_ChildRedirect.dmabufFd >= 0 && g_ChildRedirect.gbmBo) ? 1u : 0u;
    sh->surface_dmabuf_modifier = g_ChildRedirect.dmabufModifier;
    if (g_ChildRedirect.fd_sent) sh->surface_dmabuf_fd_seen = g_ChildRedirect.fd_sent;
    if (g_ChildRedirect.mapName[0]) snprintf(sh->surface_map_name, sizeof(sh->surface_map_name), "%s", g_ChildRedirect.mapName);
    snprintf(sh->surface_status, sizeof(sh->surface_status), "%s", status ? status : g_ChildRedirect.status);
}

static void child_redirect_destroy(ChildIpcContext* ipc, int clearShared)
{
    if (g_ChildRedirect.gbmBo && g_ChildRedirect.gbmMap && g_ChildRedirect.libgbm) {
        ChildPfnGbmBoUnmap gbm_bo_unmap = (ChildPfnGbmBoUnmap)dlsym(g_ChildRedirect.libgbm, "gbm_bo_unmap");
        if (gbm_bo_unmap) gbm_bo_unmap(g_ChildRedirect.gbmBo, g_ChildRedirect.gbmMapData);
    }
    g_ChildRedirect.gbmMap = NULL;
    g_ChildRedirect.gbmMapData = NULL;
    if (g_ChildRedirect.dmabufFd >= 0) { close(g_ChildRedirect.dmabufFd); g_ChildRedirect.dmabufFd = -1; }
    if (g_ChildRedirect.gbmBo && g_ChildRedirect.libgbm) {
        ChildPfnGbmBoDestroy gbm_bo_destroy = (ChildPfnGbmBoDestroy)dlsym(g_ChildRedirect.libgbm, "gbm_bo_destroy");
        if (gbm_bo_destroy) gbm_bo_destroy(g_ChildRedirect.gbmBo);
    }
    g_ChildRedirect.gbmBo = NULL;
    if (g_ChildRedirect.gbmDev && g_ChildRedirect.libgbm) {
        ChildPfnGbmDeviceDestroy gbm_device_destroy = (ChildPfnGbmDeviceDestroy)dlsym(g_ChildRedirect.libgbm, "gbm_device_destroy");
        if (gbm_device_destroy) gbm_device_destroy(g_ChildRedirect.gbmDev);
    }
    g_ChildRedirect.gbmDev = NULL;
    if (g_ChildRedirect.drmFd >= 0) { close(g_ChildRedirect.drmFd); g_ChildRedirect.drmFd = -1; }
    if (g_ChildRedirect.hdr) { UnmapViewOfFile(g_ChildRedirect.hdr); g_ChildRedirect.hdr = NULL; }
    g_ChildRedirect.hMap = 0;
    g_ChildRedirect.ready = 0;
    g_ChildRedirect.dmabufModifier = 0;
    g_ChildRedirect.fd_sent = 0;
    g_ChildRedirect.mapName[0] = 0;
    g_ChildRedirect.planName[0] = 0;
    if (clearShared && ipc && ipc->shared) {
        ipc->shared->surface_mapped = 0;
        ipc->shared->surface_dmabuf_ready = 0;
        ipc->shared->surface_map_name[0] = 0;
    }
}

static void child_redirect_close_probe(void* libgbm, void* gbmDev, void* gbmBo, void* gbmMap,
                                      void* gbmMapData, int dmabufFd, int drmFd)
{
    if (gbmBo && gbmMap && libgbm) {
        ChildPfnGbmBoUnmap gbm_bo_unmap = (ChildPfnGbmBoUnmap)dlsym(libgbm, "gbm_bo_unmap");
        if (gbm_bo_unmap) gbm_bo_unmap(gbmBo, gbmMapData);
    }
    if (dmabufFd >= 0) close(dmabufFd);
    if (gbmBo && libgbm) {
        ChildPfnGbmBoDestroy gbm_bo_destroy = (ChildPfnGbmBoDestroy)dlsym(libgbm, "gbm_bo_destroy");
        if (gbm_bo_destroy) gbm_bo_destroy(gbmBo);
    }
    if (gbmDev && libgbm) {
        ChildPfnGbmDeviceDestroy gbm_device_destroy = (ChildPfnGbmDeviceDestroy)dlsym(libgbm, "gbm_device_destroy");
        if (gbm_device_destroy) gbm_device_destroy(gbmDev);
    }
    if (drmFd >= 0) close(drmFd);
}

static int child_redirect_try_gbm_node(const char* dev, uint32_t w, uint32_t h,
                                       ChildPfnGbmCreateDevice gbm_create_device,
                                       ChildPfnGbmBoCreate gbm_bo_create,
                                       ChildPfnGbmBoGetFd gbm_bo_get_fd,
                                       ChildPfnGbmBoGetStride gbm_bo_get_stride,
                                       ChildPfnGbmBoGetModifier gbm_bo_get_modifier,
                                       ChildPfnGbmBoMap gbm_bo_map,
                                       char* status, size_t status_cap)
{
    int fd = open(dev, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        snprintf(status, status_cap, "%s open errno=%d", dev, errno);
        return 0;
    }

    void* gbmDev = gbm_create_device(fd);
    if (!gbmDev) {
        snprintf(status, status_cap, "%s gbm_create_device failed fd=%d", dev, fd);
        child_redirect_close_probe(g_ChildRedirect.libgbm, NULL, NULL, NULL, NULL, -1, fd);
        return 0;
    }

    static const struct {
        uint32_t flags;
        const char* name;
    } plans[] = {
        /* v904: generic OOP redirect surfaces are PVR-render/PVR-sampled, not
           StarFive scanout buffers.  Keep scanout-style allocations out of the
           default producer contract so a bad tightly packed BO cannot hide. */
        { CHILD_GBM_BO_USE_RENDERING | CHILD_GBM_BO_USE_WRITE, "PVR-NATIVE|RENDERING|WRITE" },
        { CHILD_GBM_BO_USE_RENDERING, "PVR-NATIVE|RENDERING" },
        { 0u, NULL }
    };

    char last[MYOS_IPC_TEXT_MAX];
    snprintf(last, sizeof(last), "%s no usable GBM plan", dev);
    for (int i = 0; plans[i].name; ++i) {
        void* bo = gbm_bo_create(gbmDev, w, h, DRM_FORMAT_XRGB8888, plans[i].flags);
        if (!bo) {
            snprintf(last, sizeof(last), "%s gbm_bo_create %ux%u XRGB8888 %s failed", dev, (unsigned)w, (unsigned)h, plans[i].name);
            continue;
        }
        uint32_t stride = gbm_bo_get_stride(bo);
        if (!stride) {
            snprintf(last, sizeof(last), "%s gbm_bo_get_stride=0 plan=%s", dev, plans[i].name);
            child_redirect_close_probe(g_ChildRedirect.libgbm, NULL, bo, NULL, NULL, -1, -1);
            continue;
        }
        void* mapData = NULL;
        void* map = NULL;
        if (!child_redirect_gpu_mode()) {
            /* v923: in GPU-producer mode the BO must never see a CPU transfer
               map; the probe map/unmap alone creates PVR CPU-access transfer
               state that would blur the GPU-written experiment. */
            map = gbm_bo_map(bo, 0, 0, w, h, CHILD_GBM_TRANSFER_WRITE, &stride, &mapData);
            if (!map) {
                snprintf(last, sizeof(last), "%s gbm_bo_map failed stride=%u plan=%s", dev, (unsigned)stride, plans[i].name);
                child_redirect_close_probe(g_ChildRedirect.libgbm, NULL, bo, NULL, NULL, -1, -1);
                continue;
            }
        }
        int dmaFd = gbm_bo_get_fd(bo);
        if (dmaFd < 0) {
            snprintf(last, sizeof(last), "%s gbm_bo_get_fd failed errno=%d plan=%s", dev, errno, plans[i].name);
            child_redirect_close_probe(g_ChildRedirect.libgbm, NULL, bo, map, mapData, -1, -1);
            continue;
        }

        uint64_t modifier = 0;
        if (gbm_bo_get_modifier)
            modifier = gbm_bo_get_modifier(bo);

        g_ChildRedirect.drmFd = fd;
        g_ChildRedirect.gbmDev = gbmDev;
        g_ChildRedirect.gbmBo = bo;
        g_ChildRedirect.gbmMap = map;
        g_ChildRedirect.gbmMapData = mapData;
        g_ChildRedirect.dmabufFd = dmaFd;
        g_ChildRedirect.stride = stride;
        g_ChildRedirect.dmabufModifier = modifier;
        snprintf(g_ChildRedirect.planName, sizeof(g_ChildRedirect.planName), "%s", plans[i].name);
        snprintf(g_ChildRedirect.status, sizeof(g_ChildRedirect.status),
                 "v904 redirect PVR-native ready dev=%s plan=%s alloc=%ux%u req=%ux%u stride=%u modifier=0x%llx fd=%d",
                 dev, plans[i].name, (unsigned)w, (unsigned)h,
                 (unsigned)g_ChildRedirect.requestedWidth, (unsigned)g_ChildRedirect.requestedHeight,
                 (unsigned)stride, (unsigned long long)modifier, dmaFd);
        return 1;
    }

    snprintf(status, status_cap, "%s", last);
    child_redirect_close_probe(g_ChildRedirect.libgbm, gbmDev, NULL, NULL, NULL, -1, fd);
    return 0;
}

static int child_redirect_open_gbm(uint32_t w, uint32_t h)
{
    if (!g_ChildRedirect.libgbm) {
        g_ChildRedirect.libgbm = dlopen("libgbm.so.1", RTLD_LAZY | RTLD_LOCAL);
        if (!g_ChildRedirect.libgbm) g_ChildRedirect.libgbm = dlopen("libgbm.so", RTLD_LAZY | RTLD_LOCAL);
    }
    if (!g_ChildRedirect.libgbm) {
        snprintf(g_ChildRedirect.status, sizeof(g_ChildRedirect.status), "v867 redirect failed: libgbm missing");
        return 0;
    }
    ChildPfnGbmCreateDevice gbm_create_device = (ChildPfnGbmCreateDevice)dlsym(g_ChildRedirect.libgbm, "gbm_create_device");
    ChildPfnGbmBoCreate gbm_bo_create = (ChildPfnGbmBoCreate)dlsym(g_ChildRedirect.libgbm, "gbm_bo_create");
    ChildPfnGbmBoGetFd gbm_bo_get_fd = (ChildPfnGbmBoGetFd)dlsym(g_ChildRedirect.libgbm, "gbm_bo_get_fd");
    ChildPfnGbmBoGetStride gbm_bo_get_stride = (ChildPfnGbmBoGetStride)dlsym(g_ChildRedirect.libgbm, "gbm_bo_get_stride");
    ChildPfnGbmBoGetModifier gbm_bo_get_modifier = (ChildPfnGbmBoGetModifier)dlsym(g_ChildRedirect.libgbm, "gbm_bo_get_modifier");
    ChildPfnGbmBoMap gbm_bo_map = (ChildPfnGbmBoMap)dlsym(g_ChildRedirect.libgbm, "gbm_bo_map");
    if (!gbm_create_device || !gbm_bo_create || !gbm_bo_get_fd || !gbm_bo_get_stride || !gbm_bo_map) {
        snprintf(g_ChildRedirect.status, sizeof(g_ChildRedirect.status), "v867 redirect failed: GBM symbols missing");
        return 0;
    }

    char chosen[256];
    chosen[0] = 0;
    const char* envChild = getenv("MYOS_CHILD_GBM_DEVICE");
    const char* envDrm = getenv("MYOS_DRM_DEVICE");
    const char* devs[16];
    int n = 0;
#define CHILD_ADD_GBM_DEV(path_) do { \
        const char* _p = (path_); \
        if (_p && _p[0]) { \
            int _dup = 0; \
            for (int _i = 0; _i < n; ++_i) if (strcmp(devs[_i], _p) == 0) { _dup = 1; break; } \
            if (!_dup && n < (int)(sizeof(devs)/sizeof(devs[0])) - 1) devs[n++] = _p; \
        } \
    } while (0)
    CHILD_ADD_GBM_DEV(envChild);
    CHILD_ADD_GBM_DEV(envDrm);
    /* VF2/JH7110 commonly exposes the usable KMS display node as card1, while
       card0 may open successfully but report no CRTCs/connectors.  renderD128
       stays preferred when present, but a merely-open card0 is no longer allowed
       to win before a complete GBM BO + map + FD probe succeeds. */
    CHILD_ADD_GBM_DEV("/dev/dri/renderD128");
    CHILD_ADD_GBM_DEV("/dev/dri/renderD129");
    CHILD_ADD_GBM_DEV("/dev/dri/card1");
    CHILD_ADD_GBM_DEV("/dev/dri/card0");
    CHILD_ADD_GBM_DEV("/dev/dri/card2");
    CHILD_ADD_GBM_DEV("/dev/dri/card3");
    devs[n] = NULL;
#undef CHILD_ADD_GBM_DEV

    char last[MYOS_IPC_TEXT_MAX];
    snprintf(last, sizeof(last), "no /dev/dri candidate opened");
    for (int i = 0; devs[i]; ++i) {
        if (child_redirect_try_gbm_node(devs[i], w, h,
                                        gbm_create_device, gbm_bo_create,
                                        gbm_bo_get_fd, gbm_bo_get_stride,
                                        gbm_bo_get_modifier, gbm_bo_map,
                                        last, sizeof(last))) {
            snprintf(chosen, sizeof(chosen), "%s", devs[i]);
            (void)chosen;
            return 1;
        }
        fprintf(stderr, "[REDIRECT-PROBE] %s\n", last);
    }
    snprintf(g_ChildRedirect.status, sizeof(g_ChildRedirect.status), "v867 redirect failed: %.200s", last);
    return 0;
}



#define CHILD_EGL_NONE                    0x3038
#define CHILD_EGL_WIDTH                   0x3057
#define CHILD_EGL_HEIGHT                  0x3056
#define CHILD_EGL_RED_SIZE                0x3024
#define CHILD_EGL_GREEN_SIZE              0x3023
#define CHILD_EGL_BLUE_SIZE               0x3022
#define CHILD_EGL_ALPHA_SIZE              0x3021
#define CHILD_EGL_SURFACE_TYPE            0x3033
#define CHILD_EGL_WINDOW_BIT              0x0004
#define CHILD_EGL_RENDERABLE_TYPE         0x3040
#define CHILD_EGL_OPENGL_ES2_BIT          0x0004
#define CHILD_EGL_NATIVE_VISUAL_ID        0x302E
#define CHILD_EGL_CONTEXT_CLIENT_VERSION  0x3098
#define CHILD_EGL_OPENGL_ES_API           0x30A0
#define CHILD_EGL_PLATFORM_GBM_KHR        0x31D7
#define CHILD_EGL_SYNC_NATIVE_FENCE_ANDROID 0x3144
#define CHILD_EGL_NO_SYNC                 ((void*)0)
#define CHILD_EGL_NO_NATIVE_FENCE_FD_ANDROID (-1)
#define CHILD_GL_COLOR_BUFFER_BIT         0x00004000
#define CHILD_GL_SCISSOR_TEST             0x0C11
#define CHILD_GBM_BO_USE_SCANOUT          (1u << 0)
#define CHILD_GBM_BO_USE_RENDERING2       (1u << 2)
#define CHILD_DRM_FORMAT_XRGB8888         0x34325258u

typedef void* (*ChildPfnEglGetProcAddress)(const char*);
typedef int   (*ChildPfnEglGetError)(void);
typedef void* (*ChildPfnEglGetDisplay)(void*);
typedef void* (*ChildPfnEglGetPlatformDisplay)(unsigned int, void*, const void*);
typedef unsigned int (*ChildPfnEglInitialize)(void*, int*, int*);
typedef unsigned int (*ChildPfnEglBindAPI)(unsigned int);
typedef unsigned int (*ChildPfnEglChooseConfig)(void*, const int*, void**, int, int*);
typedef unsigned int (*ChildPfnEglGetConfigAttrib)(void*, void*, int, int*);
typedef void* (*ChildPfnEglCreateContext)(void*, void*, void*, const int*);
typedef void* (*ChildPfnEglCreateWindowSurface)(void*, void*, void*, const int*);
typedef void* (*ChildPfnEglCreatePlatformWindowSurface)(void*, void*, void*, const void*);
typedef unsigned int (*ChildPfnEglMakeCurrent)(void*, void*, void*, void*);
typedef unsigned int (*ChildPfnEglSwapBuffers)(void*, void*);
typedef void* (*ChildPfnEglCreateSyncKHR)(void*, unsigned int, const int*);
typedef int   (*ChildPfnEglDupNativeFenceFDANDROID)(void*, void*);
typedef unsigned int (*ChildPfnEglDestroySyncKHR)(void*, void*);
typedef unsigned int (*ChildPfnGlGetError)(void);
typedef void (*ChildPfnGlViewport)(int, int, int, int);
typedef void (*ChildPfnGlClearColor)(float, float, float, float);
typedef void (*ChildPfnGlClear)(unsigned int);
typedef void (*ChildPfnGlEnableDisable)(unsigned int);
typedef void (*ChildPfnGlScissor)(int, int, int, int);
typedef void (*ChildPfnGlFlush)(void);

/* gbm_surface entry points (dlopen'd from libgbm, no gbm.h) */
typedef void* (*ChildPfnGbmSurfaceCreate)(void*, uint32_t, uint32_t, uint32_t, uint32_t);
typedef void  (*ChildPfnGbmSurfaceDestroy)(void*);
typedef void* (*ChildPfnGbmSurfaceLockFront)(void*);
typedef void  (*ChildPfnGbmSurfaceReleaseBuffer)(void*, void*);
typedef int   (*ChildPfnGbmSurfaceHasFree)(void*);
typedef int   (*ChildPfnGbmBoGetFd2)(void*);
typedef uint32_t (*ChildPfnGbmBoGetStride2)(void*);
typedef uint64_t (*ChildPfnGbmBoGetModifier2)(void*);

typedef struct ChildGpuProducer {
    int initialized;
    int ready;
    void* libegl;
    void* libgles;
    void* dpy;
    void* ctx;
    void* eglsurf;      /* EGL window surface over the gbm_surface */
    void* gbmsurf;      /* gbm_surface (double-buffered render target) */
    void* frontBo;      /* currently locked front buffer (exported) */
    uint32_t width;
    uint32_t height;
    uint32_t frame;
    int lastFenceFd;    /* explicit render-complete fence for the compositor */
    ChildPfnEglMakeCurrent MakeCurrent;
    ChildPfnEglSwapBuffers SwapBuffers;
    ChildPfnEglGetError EglErr;
    ChildPfnEglCreateSyncKHR CreateSync;
    ChildPfnEglDupNativeFenceFDANDROID DupFenceFd;
    ChildPfnEglDestroySyncKHR DestroySync;
    ChildPfnGlViewport Viewport;
    ChildPfnGlClearColor ClearColor;
    ChildPfnGlClear Clear;
    ChildPfnGlEnableDisable Enable;
    ChildPfnGlEnableDisable Disable;
    ChildPfnGlScissor Scissor;
    ChildPfnGlFlush Flush;
    ChildPfnGlGetError GetError;
    ChildPfnGbmSurfaceCreate SurfaceCreate;
    ChildPfnGbmSurfaceLockFront LockFront;
    ChildPfnGbmSurfaceReleaseBuffer ReleaseBuffer;
    ChildPfnGbmBoGetFd2 BoGetFd;
    ChildPfnGbmBoGetStride2 BoGetStride;
    ChildPfnGbmBoGetModifier2 BoGetModifier;
    char status[MYOS_IPC_TEXT_MAX];
} ChildGpuProducer;

static ChildGpuProducer g_ChildGpu;

/* v923-spike: the apphost child's stderr is not captured in the desktop run
   log, so mirror GPU-producer evidence to a well-known file the spike harness
   can read regardless of stdio plumbing. */
static void child_gpu_log(const char* line)
{
    FILE* f = fopen("/tmp/myos_gpu_producer.log", "a");
    if (!f) return;
    fprintf(f, "pid=%ld %s\n", (long)getpid(), line ? line : "");
    fclose(f);
}

static int child_gpu_fail(const char* what, int eglErr, unsigned int glErr)
{
    snprintf(g_ChildGpu.status, sizeof(g_ChildGpu.status),
             "v923 gpu producer failed: %s egl=0x%x gl=0x%x", what, (unsigned)eglErr, glErr);
    fprintf(stderr, "[GPU-PRODUCER-FAIL] %s\n", g_ChildGpu.status);
    child_gpu_log(g_ChildGpu.status);
    return 0;
}

/* Render one frame into the current EGL window surface (gbm back buffer). */
static void child_gpu_draw(uint32_t w, uint32_t h)
{
    uint32_t f = g_ChildGpu.frame++;
    float t = (float)(f % 120u) / 120.0f;
    g_ChildGpu.Viewport(0, 0, (int)w, (int)h);
    g_ChildGpu.ClearColor(0.10f + 0.85f * t, 0.25f, 0.90f - 0.80f * t, 1.0f);
    g_ChildGpu.Clear(CHILD_GL_COLOR_BUFFER_BIT);
    /* moving inverse-color bar so GPU-frame progress is visible on screen */
    int bar = (int)((float)(w > 40u ? w - 40u : 1u) * t);
    g_ChildGpu.Enable(CHILD_GL_SCISSOR_TEST);
    g_ChildGpu.Scissor(bar, (int)(h / 4u), 40, (int)(h / 2u));
    g_ChildGpu.ClearColor(0.90f - 0.80f * t, 0.75f, 0.10f + 0.85f * t, 1.0f);
    g_ChildGpu.Clear(CHILD_GL_COLOR_BUFFER_BIT);
    g_ChildGpu.Disable(CHILD_GL_SCISSOR_TEST);
}

/* Swap, lock the front buffer, and publish its fd/stride/modifier into the
   redirect record; also export an explicit render-complete fence fd. */
static int child_gpu_present(uint32_t w, uint32_t h)
{
    (void)w; (void)h; /* the present size is owned by the redirect surface */
    /* explicit fence must be created BEFORE swap-driven flush so it captures the
       render; on Mesa the fence is signalled when the render completes. */
    void* sync = CHILD_EGL_NO_SYNC;
    if (g_ChildGpu.CreateSync) {
        static const int syncAttrs[] = { CHILD_EGL_NONE };
        sync = g_ChildGpu.CreateSync(g_ChildGpu.dpy, CHILD_EGL_SYNC_NATIVE_FENCE_ANDROID, syncAttrs);
    }
    if (g_ChildGpu.Flush) g_ChildGpu.Flush();

    if (!g_ChildGpu.SwapBuffers(g_ChildGpu.dpy, g_ChildGpu.eglsurf)) {
        if (sync && g_ChildGpu.DestroySync) g_ChildGpu.DestroySync(g_ChildGpu.dpy, sync);
        return child_gpu_fail("eglSwapBuffers", g_ChildGpu.EglErr ? g_ChildGpu.EglErr() : 0, 0);
    }

    /* release the previous front buffer back to the gbm_surface pool */
    if (g_ChildGpu.frontBo && g_ChildGpu.ReleaseBuffer)
        g_ChildGpu.ReleaseBuffer(g_ChildGpu.gbmsurf, g_ChildGpu.frontBo);
    g_ChildGpu.frontBo = g_ChildGpu.LockFront ? g_ChildGpu.LockFront(g_ChildGpu.gbmsurf) : NULL;
    if (!g_ChildGpu.frontBo) {
        if (sync && g_ChildGpu.DestroySync) g_ChildGpu.DestroySync(g_ChildGpu.dpy, sync);
        return child_gpu_fail("gbm_surface_lock_front_buffer", 0, 0);
    }

    int newFd = g_ChildGpu.BoGetFd ? g_ChildGpu.BoGetFd(g_ChildGpu.frontBo) : -1;
    if (newFd < 0) {
        if (sync && g_ChildGpu.DestroySync) g_ChildGpu.DestroySync(g_ChildGpu.dpy, sync);
        return child_gpu_fail("gbm_bo_get_fd(front)", 0, 0);
    }
    if (g_ChildRedirect.dmabufFd >= 0) close(g_ChildRedirect.dmabufFd);
    g_ChildRedirect.dmabufFd = newFd;
    g_ChildRedirect.stride = g_ChildGpu.BoGetStride ? g_ChildGpu.BoGetStride(g_ChildGpu.frontBo) : g_ChildRedirect.stride;
    g_ChildRedirect.dmabufModifier = g_ChildGpu.BoGetModifier ? g_ChildGpu.BoGetModifier(g_ChildGpu.frontBo) : 0;

    /* export the explicit fence fd (compositor waits on it before sampling) */
    if (g_ChildGpu.lastFenceFd >= 0) { close(g_ChildGpu.lastFenceFd); g_ChildGpu.lastFenceFd = -1; }
    if (sync) {
        if (g_ChildGpu.DupFenceFd) g_ChildGpu.lastFenceFd = g_ChildGpu.DupFenceFd(g_ChildGpu.dpy, sync);
        if (g_ChildGpu.DestroySync) g_ChildGpu.DestroySync(g_ChildGpu.dpy, sync);
    }
    return 1;
}

static int child_gpu_producer_init(uint32_t w, uint32_t h)
{
    if (g_ChildGpu.ready) return 1;
    if (g_ChildGpu.initialized) return 0; /* one honest attempt, no retry loops */
    g_ChildGpu.initialized = 1;
    g_ChildGpu.lastFenceFd = -1;
    g_ChildGpu.width = w;
    g_ChildGpu.height = h;

    if (!g_ChildRedirect.gbmDev || !g_ChildRedirect.libgbm)
        return child_gpu_fail("no gbm device", 0, 0);

    g_ChildGpu.libegl = dlopen("libEGL.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!g_ChildGpu.libegl) g_ChildGpu.libegl = dlopen("libEGL.so", RTLD_LAZY | RTLD_LOCAL);
    g_ChildGpu.libgles = dlopen("libGLESv2.so.2", RTLD_LAZY | RTLD_LOCAL);
    if (!g_ChildGpu.libgles) g_ChildGpu.libgles = dlopen("libGLESv2.so", RTLD_LAZY | RTLD_LOCAL);
    if (!g_ChildGpu.libegl || !g_ChildGpu.libgles)
        return child_gpu_fail("dlopen libEGL/libGLESv2", 0, 0);

    ChildPfnEglGetProcAddress GetProc = (ChildPfnEglGetProcAddress)dlsym(g_ChildGpu.libegl, "eglGetProcAddress");
    g_ChildGpu.EglErr = (ChildPfnEglGetError)dlsym(g_ChildGpu.libegl, "eglGetError");
    ChildPfnEglGetError EglErr = g_ChildGpu.EglErr;
    ChildPfnEglGetDisplay GetDisplay = (ChildPfnEglGetDisplay)dlsym(g_ChildGpu.libegl, "eglGetDisplay");
    ChildPfnEglInitialize Initialize = (ChildPfnEglInitialize)dlsym(g_ChildGpu.libegl, "eglInitialize");
    ChildPfnEglBindAPI BindAPI = (ChildPfnEglBindAPI)dlsym(g_ChildGpu.libegl, "eglBindAPI");
    ChildPfnEglChooseConfig ChooseConfig = (ChildPfnEglChooseConfig)dlsym(g_ChildGpu.libegl, "eglChooseConfig");
    ChildPfnEglGetConfigAttrib GetConfigAttrib = (ChildPfnEglGetConfigAttrib)dlsym(g_ChildGpu.libegl, "eglGetConfigAttrib");
    ChildPfnEglCreateContext CreateContext = (ChildPfnEglCreateContext)dlsym(g_ChildGpu.libegl, "eglCreateContext");
    ChildPfnEglCreateWindowSurface CreateWindowSurface = (ChildPfnEglCreateWindowSurface)dlsym(g_ChildGpu.libegl, "eglCreateWindowSurface");
    g_ChildGpu.MakeCurrent = (ChildPfnEglMakeCurrent)dlsym(g_ChildGpu.libegl, "eglMakeCurrent");
    g_ChildGpu.SwapBuffers = (ChildPfnEglSwapBuffers)dlsym(g_ChildGpu.libegl, "eglSwapBuffers");
    if (!GetProc || !GetDisplay || !Initialize || !BindAPI || !ChooseConfig || !GetConfigAttrib ||
        !CreateContext || !CreateWindowSurface || !g_ChildGpu.MakeCurrent || !g_ChildGpu.SwapBuffers)
        return child_gpu_fail("core EGL symbols", EglErr ? EglErr() : 0, 0);

    /* explicit-sync entry points (EGL_ANDROID_native_fence_sync) */
    g_ChildGpu.CreateSync = (ChildPfnEglCreateSyncKHR)GetProc("eglCreateSyncKHR");
    g_ChildGpu.DupFenceFd = (ChildPfnEglDupNativeFenceFDANDROID)GetProc("eglDupNativeFenceFDANDROID");
    g_ChildGpu.DestroySync = (ChildPfnEglDestroySyncKHR)GetProc("eglDestroySyncKHR");

    /* gbm_surface entry points */
    g_ChildGpu.SurfaceCreate = (ChildPfnGbmSurfaceCreate)dlsym(g_ChildRedirect.libgbm, "gbm_surface_create");
    g_ChildGpu.LockFront = (ChildPfnGbmSurfaceLockFront)dlsym(g_ChildRedirect.libgbm, "gbm_surface_lock_front_buffer");
    g_ChildGpu.ReleaseBuffer = (ChildPfnGbmSurfaceReleaseBuffer)dlsym(g_ChildRedirect.libgbm, "gbm_surface_release_buffer");
    g_ChildGpu.BoGetFd = (ChildPfnGbmBoGetFd2)dlsym(g_ChildRedirect.libgbm, "gbm_bo_get_fd");
    g_ChildGpu.BoGetStride = (ChildPfnGbmBoGetStride2)dlsym(g_ChildRedirect.libgbm, "gbm_bo_get_stride");
    g_ChildGpu.BoGetModifier = (ChildPfnGbmBoGetModifier2)dlsym(g_ChildRedirect.libgbm, "gbm_bo_get_modifier");
    if (!g_ChildGpu.SurfaceCreate || !g_ChildGpu.LockFront || !g_ChildGpu.ReleaseBuffer || !g_ChildGpu.BoGetFd)
        return child_gpu_fail("gbm_surface symbols", 0, 0);

    ChildPfnEglGetPlatformDisplay GetPlatformDisplay =
        (ChildPfnEglGetPlatformDisplay)GetProc("eglGetPlatformDisplayEXT");
    if (!GetPlatformDisplay)
        GetPlatformDisplay = (ChildPfnEglGetPlatformDisplay)dlsym(g_ChildGpu.libegl, "eglGetPlatformDisplay");
    g_ChildGpu.dpy = GetPlatformDisplay
        ? GetPlatformDisplay(CHILD_EGL_PLATFORM_GBM_KHR, g_ChildRedirect.gbmDev, NULL)
        : NULL;
    if (!g_ChildGpu.dpy) g_ChildGpu.dpy = GetDisplay(g_ChildRedirect.gbmDev);
    if (!g_ChildGpu.dpy)
        return child_gpu_fail("eglGetDisplay(gbm)", EglErr ? EglErr() : 0, 0);

    int maj = 0, min = 0;
    if (!Initialize(g_ChildGpu.dpy, &maj, &min))
        return child_gpu_fail("eglInitialize", EglErr ? EglErr() : 0, 0);
    BindAPI(CHILD_EGL_OPENGL_ES_API);

    /* Config must be WINDOW-renderable ES2.  Let the CONFIG drive the gbm format:
       read its EGL_NATIVE_VISUAL_ID (a DRM fourcc) and build the gbm_surface with
       exactly that, so the window surface and gbm_surface agree and eglMakeCurrent
       does not EGL_BAD_MATCH.  Prefer an XRGB/XBGR (opaque) visual so the
       compositor's XR24 sampling is exact; else accept ARGB (we clear alpha=1). */
    const int cfgAttrs[] = {
        CHILD_EGL_SURFACE_TYPE, CHILD_EGL_WINDOW_BIT,
        CHILD_EGL_RENDERABLE_TYPE, CHILD_EGL_OPENGL_ES2_BIT,
        CHILD_EGL_RED_SIZE, 8, CHILD_EGL_GREEN_SIZE, 8, CHILD_EGL_BLUE_SIZE, 8,
        CHILD_EGL_NONE
    };
    void* cfgs[64];
    int ncfg = 0;
    if (!ChooseConfig(g_ChildGpu.dpy, cfgAttrs, cfgs, 64, &ncfg) || ncfg < 1)
        return child_gpu_fail("eglChooseConfig(window)", EglErr ? EglErr() : 0, 0);
    void* cfg = NULL;
    uint32_t gbmFormat = 0;
    uint32_t firstVid = 0; void* firstCfg = NULL;
    for (int i = 0; i < ncfg; ++i) {
        int vid = 0;
        if (!GetConfigAttrib(g_ChildGpu.dpy, cfgs[i], CHILD_EGL_NATIVE_VISUAL_ID, &vid) || !vid) continue;
        if (!firstCfg) { firstCfg = cfgs[i]; firstVid = (uint32_t)vid; }
        if ((uint32_t)vid == CHILD_DRM_FORMAT_XRGB8888 /*XR24*/ ||
            (uint32_t)vid == 0x34324258u /*XB24 XBGR8888*/) { cfg = cfgs[i]; gbmFormat = (uint32_t)vid; break; }
    }
    if (!cfg) { cfg = firstCfg ? firstCfg : cfgs[0]; gbmFormat = firstVid ? firstVid : CHILD_DRM_FORMAT_XRGB8888; }
    {
        char vlog[96];
        snprintf(vlog, sizeof(vlog), "gpu producer config visual=0x%08x (ncfg=%d)", gbmFormat, ncfg);
        child_gpu_log(vlog);
    }

    /* RENDERING-only: the compositor samples this BO as a texture, it is never
       scanned out directly, and dropping SCANOUT widens driver compatibility. */
    g_ChildGpu.gbmsurf = g_ChildGpu.SurfaceCreate(g_ChildRedirect.gbmDev, w, h,
        gbmFormat, CHILD_GBM_BO_USE_RENDERING2);
    if (!g_ChildGpu.gbmsurf)
        g_ChildGpu.gbmsurf = g_ChildGpu.SurfaceCreate(g_ChildRedirect.gbmDev, w, h,
            gbmFormat, CHILD_GBM_BO_USE_RENDERING2 | CHILD_GBM_BO_USE_SCANOUT);
    if (!g_ChildGpu.gbmsurf)
        return child_gpu_fail("gbm_surface_create", 0, 0);

    /* Configless context (EGL_KHR_no_config_context) so eglMakeCurrent does not
       EGL_BAD_MATCH on any residual context/surface config difference. */
    static const int ctxAttrs[] = { CHILD_EGL_CONTEXT_CLIENT_VERSION, 2, CHILD_EGL_NONE };
    g_ChildGpu.ctx = CreateContext(g_ChildGpu.dpy, NULL /*EGL_NO_CONFIG_KHR*/, NULL, ctxAttrs);
    if (!g_ChildGpu.ctx) g_ChildGpu.ctx = CreateContext(g_ChildGpu.dpy, cfg, NULL, ctxAttrs);
    if (!g_ChildGpu.ctx)
        return child_gpu_fail("eglCreateContext", EglErr ? EglErr() : 0, 0);

    g_ChildGpu.eglsurf = CreateWindowSurface(g_ChildGpu.dpy, cfg, g_ChildGpu.gbmsurf, NULL);
    if (!g_ChildGpu.eglsurf)
        return child_gpu_fail("eglCreateWindowSurface(gbm_surface)", EglErr ? EglErr() : 0, 0);
    if (!g_ChildGpu.MakeCurrent(g_ChildGpu.dpy, g_ChildGpu.eglsurf, g_ChildGpu.eglsurf, g_ChildGpu.ctx))
        return child_gpu_fail("eglMakeCurrent(window)", EglErr ? EglErr() : 0, 0);

    g_ChildGpu.Viewport = (ChildPfnGlViewport)dlsym(g_ChildGpu.libgles, "glViewport");
    g_ChildGpu.ClearColor = (ChildPfnGlClearColor)dlsym(g_ChildGpu.libgles, "glClearColor");
    g_ChildGpu.Clear = (ChildPfnGlClear)dlsym(g_ChildGpu.libgles, "glClear");
    g_ChildGpu.Enable = (ChildPfnGlEnableDisable)dlsym(g_ChildGpu.libgles, "glEnable");
    g_ChildGpu.Disable = (ChildPfnGlEnableDisable)dlsym(g_ChildGpu.libgles, "glDisable");
    g_ChildGpu.Scissor = (ChildPfnGlScissor)dlsym(g_ChildGpu.libgles, "glScissor");
    g_ChildGpu.Flush = (ChildPfnGlFlush)dlsym(g_ChildGpu.libgles, "glFlush");
    g_ChildGpu.GetError = (ChildPfnGlGetError)dlsym(g_ChildGpu.libgles, "glGetError");
    if (!g_ChildGpu.Viewport || !g_ChildGpu.ClearColor || !g_ChildGpu.Clear ||
        !g_ChildGpu.Enable || !g_ChildGpu.Disable || !g_ChildGpu.Scissor)
        return child_gpu_fail("GLES symbols", EglErr ? EglErr() : 0, 0);

    /* First frame + present: this render targets a native gbm back buffer (with a
       real dma_resv), the exact path the compositor itself renders through. */
    child_gpu_draw(w, h);
    g_ChildGpu.ready = 1; /* present uses ready-gated helpers */
    if (!child_gpu_present(w, h)) { g_ChildGpu.ready = 0; return 0; }

    snprintf(g_ChildGpu.status, sizeof(g_ChildGpu.status),
             "v923 gpu producer ready (gbm_surface) egl=%d.%d alloc=%ux%u stride=%u mod=0x%llx fence_fd=%d",
             maj, min, (unsigned)w, (unsigned)h, (unsigned)g_ChildRedirect.stride,
             (unsigned long long)g_ChildRedirect.dmabufModifier, g_ChildGpu.lastFenceFd);
    fprintf(stderr, "[GPU-PRODUCER-OK] %s\n", g_ChildGpu.status);
    child_gpu_log(g_ChildGpu.status);
    return 1;
}

static int child_gpu_producer_render(uint32_t w, uint32_t h)
{
    if (!g_ChildGpu.ready) return 0;
    if (!g_ChildGpu.MakeCurrent(g_ChildGpu.dpy, g_ChildGpu.eglsurf, g_ChildGpu.eglsurf, g_ChildGpu.ctx))
        return child_gpu_fail("eglMakeCurrent(render)", g_ChildGpu.EglErr ? g_ChildGpu.EglErr() : 0, 0);
    child_gpu_draw(w, h);
    if (!child_gpu_present(w, h)) return 0;
    child_gpu_log("gpu frame presented");
    return 1;
}

static int child_redirect_map_for_write(ChildIpcContext* ipc)
{
    /* v925 shm mode: pixels live in the shared section, gbmMap already points at
       them; there is no gbm BO to (re)map. */
    if (child_redirect_shm_mode()) return g_ChildRedirect.gbmMap ? 1 : 0;
    if (!g_ChildRedirect.ready || !g_ChildRedirect.gbmBo || !g_ChildRedirect.libgbm) return 0;
    if (g_ChildRedirect.gbmMap) return 1;
    ChildPfnGbmBoMap gbm_bo_map = (ChildPfnGbmBoMap)dlsym(g_ChildRedirect.libgbm, "gbm_bo_map");
    if (!gbm_bo_map) {
        snprintf(g_ChildRedirect.status, sizeof(g_ChildRedirect.status), "v863 redirect failed: gbm_bo_map symbol missing");
        child_redirect_publish(ipc, g_ChildRedirect.status);
        return 0;
    }
    g_ChildRedirect.gbmMap = gbm_bo_map(g_ChildRedirect.gbmBo, 0, 0, g_ChildRedirect.width, g_ChildRedirect.height,
                                        CHILD_GBM_TRANSFER_WRITE, &g_ChildRedirect.stride, &g_ChildRedirect.gbmMapData);
    if (!g_ChildRedirect.gbmMap) {
        snprintf(g_ChildRedirect.status, sizeof(g_ChildRedirect.status), "v863 redirect failed: gbm_bo_map remap stride=%u",
                 (unsigned)g_ChildRedirect.stride);
        child_redirect_publish(ipc, g_ChildRedirect.status);
        return 0;
    }
    return 1;
}

static void child_redirect_unmap_after_write(ChildIpcContext* ipc)
{
    if (!g_ChildRedirect.gbmBo || !g_ChildRedirect.gbmMap || !g_ChildRedirect.libgbm) return;
    ChildPfnGbmBoUnmap gbm_bo_unmap = (ChildPfnGbmBoUnmap)dlsym(g_ChildRedirect.libgbm, "gbm_bo_unmap");
    if (!gbm_bo_unmap) {
        snprintf(g_ChildRedirect.status, sizeof(g_ChildRedirect.status), "v863 redirect warning: gbm_bo_unmap symbol missing");
        child_redirect_publish(ipc, g_ChildRedirect.status);
        return;
    }
    gbm_bo_unmap(g_ChildRedirect.gbmBo, g_ChildRedirect.gbmMapData);
    g_ChildRedirect.gbmMap = NULL;
    g_ChildRedirect.gbmMapData = NULL;
}

static int child_redirect_ensure(ChildIpcContext* ipc, int cw, int ch)
{
    if (!child_redirect_required() || !ipc || !ipc->shared) return 0;
    uint32_t reqW = (uint32_t)(cw > 0 ? cw : 1);
    uint32_t reqH = (uint32_t)(ch > 0 ? ch : 1);
    uint32_t w = child_redirect_bucket_dim(reqW);
    uint32_t h = child_redirect_bucket_dim(reqH);
    if (!g_ChildRedirect.initialized) {
        memset(&g_ChildRedirect, 0, sizeof(g_ChildRedirect));
        g_ChildRedirect.initialized = 1;
        g_ChildRedirect.drmFd = -1;
        g_ChildRedirect.dmabufFd = -1;
    }
    g_ChildRedirect.requestedWidth = reqW;
    g_ChildRedirect.requestedHeight = reqH;

    if (child_redirect_shm_mode()) {
        /* v925 compositor-owned SHM lane: paint CPU pixels directly into the
           shared section (header + tight pixels); no gbm/dmabuf at all.  CPU
           memory has no GPU allocation constraint, so use the EXACT requested
           size (no bucketing) -- avoids a black margin inside the texture. */
        w = reqW; h = reqH;
        if (g_ChildRedirect.ready && g_ChildRedirect.width == w && g_ChildRedirect.height == h && g_ChildRedirect.hdr)
            return 1;
        child_redirect_destroy(ipc, 0);
        g_ChildRedirect.width = w;
        g_ChildRedirect.height = h;
        g_ChildRedirect.stride = w * 4u;               /* tight XRGB8888 */
        g_ChildRedirect.dmabufFd = -1;
        g_ChildRedirect.dmabufModifier = 0;
        DWORD stotal = (DWORD)(sizeof(MySurfaceHeader) + (size_t)g_ChildRedirect.stride * (size_t)h);
        char sname[128];
        snprintf(sname, sizeof(sname), "Global\\myos.v925.shm.redirect.%ld", (long)getpid());
        g_ChildRedirect.hMap = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, stotal, sname);
        if (!g_ChildRedirect.hMap) {
            snprintf(g_ChildRedirect.status, sizeof(g_ChildRedirect.status), "v925 shm failed: CreateFileMapping size=%u", (unsigned)stotal);
            child_redirect_publish(ipc, g_ChildRedirect.status); return 0;
        }
        g_ChildRedirect.hdr = (MySurfaceHeader*)MapViewOfFile(g_ChildRedirect.hMap, FILE_MAP_READ|FILE_MAP_WRITE, 0, 0, stotal);
        if (!g_ChildRedirect.hdr) {
            snprintf(g_ChildRedirect.status, sizeof(g_ChildRedirect.status), "v925 shm failed: MapViewOfFile");
            child_redirect_publish(ipc, g_ChildRedirect.status); return 0;
        }
        snprintf(g_ChildRedirect.mapName, sizeof(g_ChildRedirect.mapName), "%s", g_child_kreq_last_map_name);
        memset(g_ChildRedirect.hdr, 0, stotal);
        g_ChildRedirect.hdr->magic = MYOS_SURFACE_MAGIC;
        g_ChildRedirect.hdr->version = MYOS_SURFACE_VERSION;
        g_ChildRedirect.hdr->width = w;
        g_ChildRedirect.hdr->height = h;
        g_ChildRedirect.hdr->stride = g_ChildRedirect.stride;
        g_ChildRedirect.hdr->format = MYOS_SURFACE_FORMAT_XRGB8888;
        g_ChildRedirect.hdr->seqBegin = 2;
        g_ChildRedirect.hdr->seqEnd = 2;
        g_ChildRedirect.hdr->dirtyRight = (int32_t)w;
        g_ChildRedirect.hdr->dirtyBottom = (int32_t)h;
        /* paint routines write into gbmMap; point it at the shm pixel area */
        g_ChildRedirect.gbmMap = (uint8_t*)g_ChildRedirect.hdr + sizeof(MySurfaceHeader);
        g_ChildRedirect.gbmMapData = NULL;
        g_ChildRedirect.ready = 1;
        myos_snprintf_bounded(g_ChildRedirect.status, sizeof(g_ChildRedirect.status),
                     "v925 shm redirect ready %ux%u stride=%u map=%s", (unsigned)w, (unsigned)h,
                     (unsigned)g_ChildRedirect.stride, g_ChildRedirect.mapName);
        child_redirect_publish(ipc, g_ChildRedirect.status);
        return 1;
    }

    if (g_ChildRedirect.ready && g_ChildRedirect.width == w && g_ChildRedirect.height == h &&
        g_ChildRedirect.hdr && g_ChildRedirect.gbmBo && g_ChildRedirect.dmabufFd >= 0)
        return 1;

    child_redirect_destroy(ipc, 0);
    g_ChildRedirect.width = w;
    g_ChildRedirect.height = h;
    g_ChildRedirect.drmFd = -1;
    g_ChildRedirect.dmabufFd = -1;
    g_ChildRedirect.dmabufModifier = 0;
    if (!child_redirect_open_gbm(w, h)) { child_redirect_publish(ipc, g_ChildRedirect.status); return 0; }

    DWORD total = (DWORD)(sizeof(MySurfaceHeader) + (size_t)g_ChildRedirect.stride * (size_t)h);
    char sectionName[128];
    snprintf(sectionName, sizeof(sectionName), "Global\\myos.v859.gdi.redirect.%ld", (long)getpid());
    g_ChildRedirect.hMap = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, total, sectionName);
    if (!g_ChildRedirect.hMap) {
        snprintf(g_ChildRedirect.status, sizeof(g_ChildRedirect.status), "v859 redirect failed: CreateFileMapping size=%u", (unsigned)total);
        child_redirect_publish(ipc, g_ChildRedirect.status);
        return 0;
    }
    g_ChildRedirect.hdr = (MySurfaceHeader*)MapViewOfFile(g_ChildRedirect.hMap, FILE_MAP_READ|FILE_MAP_WRITE, 0, 0, total);
    if (!g_ChildRedirect.hdr) {
        snprintf(g_ChildRedirect.status, sizeof(g_ChildRedirect.status), "v859 redirect failed: MapViewOfFile h=0x%x", (unsigned)g_ChildRedirect.hMap);
        child_redirect_publish(ipc, g_ChildRedirect.status);
        return 0;
    }
    snprintf(g_ChildRedirect.mapName, sizeof(g_ChildRedirect.mapName), "%s", g_child_kreq_last_map_name);
    memset(g_ChildRedirect.hdr, 0, sizeof(MySurfaceHeader));
    g_ChildRedirect.hdr->magic = MYOS_SURFACE_MAGIC;
    g_ChildRedirect.hdr->version = MYOS_SURFACE_VERSION;
    g_ChildRedirect.hdr->width = w;
    g_ChildRedirect.hdr->height = h;
    g_ChildRedirect.hdr->stride = g_ChildRedirect.stride;
    g_ChildRedirect.hdr->format = MYOS_SURFACE_FORMAT_XRGB8888;
    g_ChildRedirect.hdr->seqBegin = 2;
    g_ChildRedirect.hdr->seqEnd = 2;
    g_ChildRedirect.hdr->dirtyLeft = 0;
    g_ChildRedirect.hdr->dirtyTop = 0;
    g_ChildRedirect.hdr->dirtyRight = (int32_t)w;
    g_ChildRedirect.hdr->dirtyBottom = (int32_t)h;
    if (child_redirect_gpu_mode()) {
        /* v923 phase 1: the BO is initialized on the GPU (clear via FBO), never
           via a CPU transfer map.  Init + first frame must complete before the
           fd message so the compositor never samples uninitialized memory. */
        child_gpu_log("child_redirect_ensure: entering GPU producer init");
        if (!child_gpu_producer_init(w, h) || !child_gpu_producer_render(w, h)) {
            myos_snprintf_bounded(g_ChildRedirect.status, sizeof(g_ChildRedirect.status),
                         "v923 redirect failed: %s", g_ChildGpu.status);
            child_redirect_publish(ipc, g_ChildRedirect.status);
            return 0;
        }
    } else {
        memset(g_ChildRedirect.gbmMap, 0, (size_t)g_ChildRedirect.stride * (size_t)h);
        /* v863: end the initial CPU write transfer before the parent imports this
           BO as an EGLImage.  Keeping gbm_bo_map() pinned across frames looked fine
           in VM-ish paths, but on VF2 the GPU could legally keep seeing the old/zero
           contents. */
        child_redirect_unmap_after_write(ipc);
    }

    MyProcessIpcMessage m; memset(&m, 0, sizeof(m));
    m.magic = MYOS_IPC_MAGIC; m.version = MYOS_IPC_VERSION; m.opcode = MYOS_IPC_OP_SURFACE_DMABUF;
    m.my_pid = ipc->myPid; m.child_pid = (uint32_t)getpid();
    m.value = g_ChildRedirect.stride; m.hwnd = w; m.msg = h; m.lparam = g_ChildRedirect.dmabufModifier;
    snprintf(m.text, sizeof(m.text), "v904 generic OOP GDI DMA-BUF fd alloc=%ux%u req=%ux%u stride=%u mod=0x%llx",
             (unsigned)g_ChildRedirect.width, (unsigned)g_ChildRedirect.height,
             (unsigned)g_ChildRedirect.requestedWidth, (unsigned)g_ChildRedirect.requestedHeight,
             (unsigned)g_ChildRedirect.stride, (unsigned long long)g_ChildRedirect.dmabufModifier);
    if (!child_ipc_send_fd(ipc, &m, g_ChildRedirect.dmabufFd)) {
        snprintf(g_ChildRedirect.status, sizeof(g_ChildRedirect.status), "v859 redirect failed: SCM_RIGHTS send fd=%d", g_ChildRedirect.dmabufFd);
        child_redirect_publish(ipc, g_ChildRedirect.status);
        return 0;
    }
    g_ChildRedirect.fd_sent++;
    g_ChildRedirect.ready = 1;
    snprintf(g_ChildRedirect.status, sizeof(g_ChildRedirect.status),
             "v904 redirect DMA-BUF ready fd=%d plan=%s alloc=%ux%u req=%ux%u stride=%u mod=0x%llx",
             g_ChildRedirect.dmabufFd, g_ChildRedirect.planName[0] ? g_ChildRedirect.planName : "PVR-NATIVE",
             (unsigned)g_ChildRedirect.width, (unsigned)g_ChildRedirect.height,
             (unsigned)g_ChildRedirect.requestedWidth, (unsigned)g_ChildRedirect.requestedHeight,
             (unsigned)g_ChildRedirect.stride, (unsigned long long)g_ChildRedirect.dmabufModifier);
    child_redirect_publish(ipc, g_ChildRedirect.status);
    return 1;
}

static void child_redirect_finish(ChildIpcContext* ipc);

static void child_redirect_begin(ChildIpcContext* ipc, int cw, int ch, UINT reason, const char* status)
{
    (void)reason;
    if (!child_redirect_ensure(ipc, cw, ch) || !g_ChildRedirect.hdr) return;
    if (child_redirect_gpu_mode()) {
        /* v923 phase 1: one GPU frame per paint, no CPU map, then publish the
           completed frame immediately (the GDI primitives are no-ops here). */
        MySurfaceHeader* h = g_ChildRedirect.hdr;
        uint32_t end = h->seqEnd ? h->seqEnd : 2u;
        h->seqBegin = end + 1u;
        h->dirtyLeft = 0; h->dirtyTop = 0; h->dirtyRight = (int32_t)h->width; h->dirtyBottom = (int32_t)h->height;
        h->dirtyFlags = 1;
        if (child_gpu_producer_render(g_ChildRedirect.width, g_ChildRedirect.height)) {
            snprintf(g_ChildRedirect.status, sizeof(g_ChildRedirect.status),
                     "v923 gpu frame %u: %s", (unsigned)g_ChildGpu.frame, status ? status : "GDI");
            child_redirect_finish(ipc);
        }
        return;
    }
    if (!child_redirect_map_for_write(ipc)) return;
    MySurfaceHeader* h = g_ChildRedirect.hdr;
    uint32_t end = h->seqEnd ? h->seqEnd : 2u;
    h->seqBegin = end + 1u;
    h->dirtyLeft = 0; h->dirtyTop = 0; h->dirtyRight = (int32_t)h->width; h->dirtyBottom = (int32_t)h->height;
    h->dirtyFlags = 1;
    snprintf(g_ChildRedirect.status, sizeof(g_ChildRedirect.status), "v859 redirect paint: %s", status ? status : "GDI");
    child_redirect_publish(ipc, g_ChildRedirect.status);
}

static void child_redirect_finish(ChildIpcContext* ipc)
{
    if (!g_ChildRedirect.hdr) return;
    MySurfaceHeader* h = g_ChildRedirect.hdr;
    uint32_t begin = h->seqBegin;
    if (!(begin & 1u)) begin = h->seqEnd + 1u;
    h->frameSerial++;
    h->paintSerial++;
    h->seqEnd = begin + 1u;
    h->seqBegin = h->seqEnd;
    g_ChildRedirect.seq = h->seqEnd;
    g_ChildRedirect.paints++;
    child_redirect_unmap_after_write(ipc);
    child_redirect_publish(ipc, g_ChildRedirect.status);
}

static void child_redirect_put(int x, int y, uint32_t color)
{
    if (!g_ChildRedirect.gbmMap || x < 0 || y < 0 || (uint32_t)x >= g_ChildRedirect.width || (uint32_t)y >= g_ChildRedirect.height) return;
    uint32_t* row = (uint32_t*)(void*)((uint8_t*)g_ChildRedirect.gbmMap + (size_t)y * (size_t)g_ChildRedirect.stride);
    row[x] = color & 0x00ffffffu;
}

static void child_redirect_fill(ChildIpcContext* ipc, int x, int y, int w, int h, uint32_t color)
{
    if (child_redirect_gpu_mode()) return; /* v923: GPU frames come from child_redirect_begin */
    if (w <= 0 || h <= 0) return;
    if (!g_ChildRedirect.gbmMap && !child_redirect_map_for_write(ipc)) return;
    int x1 = x, y1 = y, x2 = x + w, y2 = y + h;
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 > (int)g_ChildRedirect.width) x2 = (int)g_ChildRedirect.width;
    if (y2 > (int)g_ChildRedirect.height) y2 = (int)g_ChildRedirect.height;
    if (x1 >= x2 || y1 >= y2) return;
    uint32_t c = color & 0x00ffffffu;
    for (int yy = y1; yy < y2; ++yy) {
        uint32_t* row = (uint32_t*)(void*)((uint8_t*)g_ChildRedirect.gbmMap + (size_t)yy * (size_t)g_ChildRedirect.stride);
        for (int xx = x1; xx < x2; ++xx) row[xx] = c;
    }
    child_redirect_finish(ipc);
}

static void child_redirect_rect(ChildIpcContext* ipc, int x, int y, int w, int h, uint32_t color)
{
    if (w <= 0 || h <= 0) return;
    child_redirect_fill(ipc, x, y, w, 1, color);
    child_redirect_fill(ipc, x, y + h - 1, w, 1, color);
    child_redirect_fill(ipc, x, y, 1, h, color);
    child_redirect_fill(ipc, x + w - 1, y, 1, h, color);
}

static void child_redirect_line(ChildIpcContext* ipc, int x0, int y0, int x1, int y1, uint32_t color)
{
    if (child_redirect_gpu_mode()) return; /* v923: GPU frames come from child_redirect_begin */
    if (!g_ChildRedirect.gbmMap && !child_redirect_map_for_write(ipc)) return;
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        child_redirect_put(x0, y0, color);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
    child_redirect_finish(ipc);
}

static size_t child_redirect_text_len(const char* text, size_t text_cap)
{
    if (!text) return 0;
    size_t n = 0;
    while (n < text_cap && text[n]) n++;
    return n;
}

static void child_redirect_glyph(int x, int y, unsigned char ch, uint32_t color)
{
    if (ch == ' ') return;
    /* Tiny deterministic placeholder glyph.  This keeps the strict VF2 surface\n       visibly text-shaped without dragging the parent framebuffer/font code into\n       the childhost link. */
    uint8_t seed = (uint8_t)(ch ^ 0x5du);
    for (int yy = 0; yy < 7; ++yy) {
        uint8_t pat = (uint8_t)((seed << (yy & 3)) | (seed >> (8 - (yy & 3))));
        pat ^= (uint8_t)(0x11u * (unsigned)(yy + 1));
        for (int xx = 0; xx < 5; ++xx) {
            if (xx == 0 || xx == 4 || yy == 0 || yy == 6 || (pat & (1u << xx)))
                child_redirect_put(x + xx, y + yy, color);
        }
    }
}

static void child_redirect_text_n(ChildIpcContext* ipc, int x, int y, int w, int h, const char* text, size_t text_cap, uint32_t color, uint32_t flags)
{
    if (child_redirect_gpu_mode()) return; /* v923: GPU frames come from child_redirect_begin */
    if (!text || w == 0 || h == 0) return;
    if (!g_ChildRedirect.gbmMap && !child_redirect_map_for_write(ipc)) return;
    size_t len = child_redirect_text_len(text, text_cap);
    if (!len) return;
    int maxChars = w > 0 ? w / 6 : (int)len;
    if (maxChars <= 0) maxChars = (int)len;
    if ((int)len > maxChars) len = (size_t)maxChars;
    int tw = (int)len * 6;
    int tx = x;
    if ((flags & MYOS_GDI_TEXT_RIGHT) != 0u) tx = x + w - tw - 2;
    else if ((flags & MYOS_GDI_TEXT_CENTER) != 0u) tx = x + (w - tw) / 2;
    int ty = y + 2;
    if ((flags & MYOS_GDI_TEXT_VCENTER) != 0u) ty = y + (h - 7) / 2;
    for (size_t i = 0; i < len; ++i)
        child_redirect_glyph(tx + (int)i * 6, ty, (unsigned char)text[i], color);
    child_redirect_finish(ipc);
}

static void child_redirect_shutdown(ChildIpcContext* ipc)
{
    child_redirect_destroy(ipc, 1);
}

static int child_surface_try_map_dmabuf(ChildIpcContext* ipc)
{
    child_surface_init_once(g_ChildSurface.hwnd);
    if (g_ChildSurface.gbmMap && g_ChildSurface.dmabufFd >= 0) return 1;
    if (!child_surface_strict_dmabuf_required())
        return 0;

    if (!g_ChildSurface.libgbm) {
        g_ChildSurface.libgbm = dlopen("libgbm.so.1", RTLD_LAZY | RTLD_LOCAL);
        if (!g_ChildSurface.libgbm) g_ChildSurface.libgbm = dlopen("libgbm.so", RTLD_LAZY | RTLD_LOCAL);
    }
    if (!g_ChildSurface.libgbm) {
        snprintf(g_ChildSurface.status, sizeof(g_ChildSurface.status), "strict DMA-BUF failed: libgbm missing");
        child_surface_publish_shared(ipc, g_ChildSurface.status);
        return 0;
    }

    ChildPfnGbmCreateDevice gbm_create_device = (ChildPfnGbmCreateDevice)dlsym(g_ChildSurface.libgbm, "gbm_create_device");
    ChildPfnGbmBoCreate gbm_bo_create = (ChildPfnGbmBoCreate)dlsym(g_ChildSurface.libgbm, "gbm_bo_create");
    ChildPfnGbmBoGetFd gbm_bo_get_fd = (ChildPfnGbmBoGetFd)dlsym(g_ChildSurface.libgbm, "gbm_bo_get_fd");
    ChildPfnGbmBoGetStride gbm_bo_get_stride = (ChildPfnGbmBoGetStride)dlsym(g_ChildSurface.libgbm, "gbm_bo_get_stride");
    ChildPfnGbmBoMap gbm_bo_map = (ChildPfnGbmBoMap)dlsym(g_ChildSurface.libgbm, "gbm_bo_map");
    if (!gbm_create_device || !gbm_bo_create || !gbm_bo_get_fd || !gbm_bo_get_stride || !gbm_bo_map) {
        snprintf(g_ChildSurface.status, sizeof(g_ChildSurface.status), "strict DMA-BUF failed: GBM symbols missing");
        child_surface_publish_shared(ipc, g_ChildSurface.status);
        return 0;
    }

    const char* devs[] = { "/dev/dri/renderD128", "/dev/dri/card0", "/dev/dri/card1", NULL };
    for (int i = 0; devs[i] && g_ChildSurface.drmFd < 0; ++i) {
        int fd = open(devs[i], O_RDWR | O_CLOEXEC);
        if (fd >= 0) g_ChildSurface.drmFd = fd;
    }
    if (g_ChildSurface.drmFd < 0) {
        snprintf(g_ChildSurface.status, sizeof(g_ChildSurface.status), "strict DMA-BUF failed: no /dev/dri fd errno=%d", errno);
        child_surface_publish_shared(ipc, g_ChildSurface.status);
        return 0;
    }

    if (!g_ChildSurface.gbmDev) g_ChildSurface.gbmDev = gbm_create_device(g_ChildSurface.drmFd);
    if (!g_ChildSurface.gbmDev) {
        snprintf(g_ChildSurface.status, sizeof(g_ChildSurface.status), "strict DMA-BUF failed: gbm_create_device fd=%d", g_ChildSurface.drmFd);
        child_surface_publish_shared(ipc, g_ChildSurface.status);
        return 0;
    }

    if (!g_ChildSurface.gbmBo) {
        g_ChildSurface.gbmBo = gbm_bo_create(g_ChildSurface.gbmDev, g_ChildSurface.width, g_ChildSurface.height,
                                             DRM_FORMAT_XRGB8888, CHILD_GBM_BO_USE_RENDERING | CHILD_GBM_BO_USE_WRITE);
    }
    if (!g_ChildSurface.gbmBo) {
        snprintf(g_ChildSurface.status, sizeof(g_ChildSurface.status), "strict DMA-BUF failed: gbm_bo_create %ux%u XRGB8888",
                 (unsigned)g_ChildSurface.width, (unsigned)g_ChildSurface.height);
        child_surface_publish_shared(ipc, g_ChildSurface.status);
        return 0;
    }

    g_ChildSurface.gbmStride = gbm_bo_get_stride(g_ChildSurface.gbmBo);
    if (!g_ChildSurface.gbmStride) {
        snprintf(g_ChildSurface.status, sizeof(g_ChildSurface.status), "strict DMA-BUF failed: gbm_bo_get_stride=0");
        child_surface_publish_shared(ipc, g_ChildSurface.status);
        return 0;
    }

    g_ChildSurface.gbmMap = gbm_bo_map(g_ChildSurface.gbmBo, 0, 0, g_ChildSurface.width, g_ChildSurface.height,
                                       CHILD_GBM_TRANSFER_WRITE, &g_ChildSurface.gbmStride, &g_ChildSurface.gbmMapData);
    if (!g_ChildSurface.gbmMap) {
        snprintf(g_ChildSurface.status, sizeof(g_ChildSurface.status), "strict DMA-BUF failed: gbm_bo_map stride=%u",
                 (unsigned)g_ChildSurface.gbmStride);
        child_surface_publish_shared(ipc, g_ChildSurface.status);
        return 0;
    }

    g_ChildSurface.dmabufFd = gbm_bo_get_fd(g_ChildSurface.gbmBo);
    if (g_ChildSurface.dmabufFd < 0) {
        snprintf(g_ChildSurface.status, sizeof(g_ChildSurface.status), "strict DMA-BUF failed: gbm_bo_get_fd errno=%d", errno);
        child_surface_publish_shared(ipc, g_ChildSurface.status);
        return 0;
    }

    g_ChildSurface.stride = g_ChildSurface.gbmStride;
    if (g_ChildSurface.hdr) {
        g_ChildSurface.hdr->stride = g_ChildSurface.stride;
        g_ChildSurface.hdr->width = g_ChildSurface.width;
        g_ChildSurface.hdr->height = g_ChildSurface.height;
    }

    MyProcessIpcMessage m; memset(&m, 0, sizeof(m));
    m.magic = MYOS_IPC_MAGIC; m.version = MYOS_IPC_VERSION; m.opcode = MYOS_IPC_OP_SURFACE_DMABUF;
    m.my_pid = ipc ? ipc->myPid : 0; m.child_pid = (uint32_t)getpid();
    m.value = g_ChildSurface.stride; m.hwnd = g_ChildSurface.width; m.msg = g_ChildSurface.height; m.lparam = 0;
    snprintf(m.text, sizeof(m.text), "OOP surface strict DMA-BUF fd stride=%u", (unsigned)g_ChildSurface.stride);
    if (!child_ipc_send_fd(ipc, &m, g_ChildSurface.dmabufFd)) {
        snprintf(g_ChildSurface.status, sizeof(g_ChildSurface.status), "strict DMA-BUF failed: SCM_RIGHTS send fd=%d", g_ChildSurface.dmabufFd);
        child_surface_publish_shared(ipc, g_ChildSurface.status);
        return 0;
    }
    if (ipc && ipc->shared) {
        ipc->shared->surface_dmabuf_ready = 1;
        ipc->shared->surface_dmabuf_fd_seen++;
        ipc->shared->surface_dmabuf_modifier = 0;
    }
    snprintf(g_ChildSurface.status, sizeof(g_ChildSurface.status), "strict DMA-BUF ready fd=%d stride=%u",
             g_ChildSurface.dmabufFd, (unsigned)g_ChildSurface.stride);
    child_surface_publish_shared(ipc, g_ChildSurface.status);
    return 1;
}

static void child_surface_publish_shared(ChildIpcContext* ipc, const char* status)
{
    if (!ipc || !ipc->shared) return;
    MyProcessIpcShared* sh = ipc->shared;
    sh->surface_enabled = 1;
    sh->surface_mapped = g_ChildSurface.hdr ? 1u : 0u;
    sh->surface_width = g_ChildSurface.width;
    sh->surface_height = g_ChildSurface.height;
    sh->surface_stride = g_ChildSurface.stride;
    sh->surface_format = MYOS_SURFACE_FORMAT_XRGB8888;
    sh->content_seq = g_ChildSurface.hdr ? g_ChildSurface.hdr->seqEnd : g_ChildSurface.frame;
    sh->surface_paint_count = g_ChildSurface.draws;
    if (g_ChildSurface.hdr) {
        sh->surface_dirty_left = (uint32_t)g_ChildSurface.hdr->dirtyLeft;
        sh->surface_dirty_top = (uint32_t)g_ChildSurface.hdr->dirtyTop;
        sh->surface_dirty_right = (uint32_t)g_ChildSurface.hdr->dirtyRight;
        sh->surface_dirty_bottom = (uint32_t)g_ChildSurface.hdr->dirtyBottom;
    }
    sh->surface_map_size = (uint32_t)child_surface_total_size(g_ChildSurface.width, g_ChildSurface.height, g_ChildSurface.stride);
    sh->surface_dmabuf_ready = (g_ChildSurface.dmabufFd >= 0 && g_ChildSurface.gbmMap) ? 1u : sh->surface_dmabuf_ready;
    if (g_child_kreq_last_map_name[0]) snprintf(sh->surface_map_name, sizeof(sh->surface_map_name), "%s", g_child_kreq_last_map_name);
    snprintf(sh->surface_status, sizeof(sh->surface_status), "%s", status ? status : g_ChildSurface.status);
}

static int child_surface_map(ChildIpcContext* ipc)
{
    child_surface_init_once(g_ChildSurface.hwnd);
    if (g_ChildSurface.hdr) return 1;
    g_ChildSurface.width = CHILD_SURFACE_W;
    g_ChildSurface.height = CHILD_SURFACE_H;
    g_ChildSurface.stride = CHILD_SURFACE_W * 4u;
    DWORD total = (DWORD)child_surface_total_size(g_ChildSurface.width, g_ChildSurface.height, g_ChildSurface.stride);
    if (!g_ChildSurface.hMap) {
        g_ChildSurface.hMap = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, total, CHILD_SURFACE_NAME);
    }
    if (!g_ChildSurface.hMap) {
        snprintf(g_ChildSurface.status, sizeof(g_ChildSurface.status), "CreateFileMapping failed: %.48s", ipc && ipc->shared ? ipc->shared->kernel_status : "no ipc");
        child_surface_publish_shared(ipc, g_ChildSurface.status);
        return 0;
    }
    g_ChildSurface.hdr = (MySurfaceHeader*)MapViewOfFile(g_ChildSurface.hMap, FILE_MAP_READ|FILE_MAP_WRITE, 0, 0, total);
    if (!g_ChildSurface.hdr) {
        snprintf(g_ChildSurface.status, sizeof(g_ChildSurface.status), "MapViewOfFile failed h=0x%x %.42s", (unsigned)g_ChildSurface.hMap, ipc && ipc->shared ? ipc->shared->kernel_status : "");
        child_surface_publish_shared(ipc, g_ChildSurface.status);
        return 0;
    }
    memset(g_ChildSurface.hdr, 0, total);
    g_ChildSurface.hdr->magic = MYOS_SURFACE_MAGIC;
    g_ChildSurface.hdr->version = MYOS_SURFACE_VERSION;
    g_ChildSurface.hdr->width = g_ChildSurface.width;
    g_ChildSurface.hdr->height = g_ChildSurface.height;
    g_ChildSurface.hdr->stride = g_ChildSurface.stride;
    g_ChildSurface.hdr->format = MYOS_SURFACE_FORMAT_XRGB8888;
    g_ChildSurface.hdr->seqBegin = 2;
    g_ChildSurface.hdr->seqEnd = 2;
    g_ChildSurface.hdr->dirtyLeft = 0;
    g_ChildSurface.hdr->dirtyTop = 0;
    g_ChildSurface.hdr->dirtyRight = (int32_t)g_ChildSurface.width;
    g_ChildSurface.hdr->dirtyBottom = (int32_t)g_ChildSurface.height;
    int dmabufOk = child_surface_try_map_dmabuf(ipc);
    g_ChildSurface.maps++;
    if (!child_surface_strict_dmabuf_required() || dmabufOk)
        snprintf(g_ChildSurface.status, sizeof(g_ChildSurface.status), "%s view=%p shm=%s bytes=%u",
                 dmabufOk ? "Map OK + DMA-BUF" : "Map OK (non-strict SHM)",
                 (void*)g_ChildSurface.hdr, g_child_kreq_last_map_name, (unsigned)total);
    child_surface_publish_shared(ipc, g_ChildSurface.status);
    return 1;
}

static void child_surface_unmap(ChildIpcContext* ipc)
{
    if (g_ChildSurface.gbmBo && g_ChildSurface.gbmMap && g_ChildSurface.libgbm) {
        ChildPfnGbmBoUnmap gbm_bo_unmap = (ChildPfnGbmBoUnmap)dlsym(g_ChildSurface.libgbm, "gbm_bo_unmap");
        if (gbm_bo_unmap) gbm_bo_unmap(g_ChildSurface.gbmBo, g_ChildSurface.gbmMapData);
    }
    g_ChildSurface.gbmMap = NULL; g_ChildSurface.gbmMapData = NULL;
    if (g_ChildSurface.dmabufFd >= 0) { close(g_ChildSurface.dmabufFd); g_ChildSurface.dmabufFd = -1; }
    if (g_ChildSurface.gbmBo && g_ChildSurface.libgbm) {
        ChildPfnGbmBoDestroy gbm_bo_destroy = (ChildPfnGbmBoDestroy)dlsym(g_ChildSurface.libgbm, "gbm_bo_destroy");
        if (gbm_bo_destroy) gbm_bo_destroy(g_ChildSurface.gbmBo);
    }
    g_ChildSurface.gbmBo = NULL;
    if (g_ChildSurface.gbmDev && g_ChildSurface.libgbm) {
        ChildPfnGbmDeviceDestroy gbm_device_destroy = (ChildPfnGbmDeviceDestroy)dlsym(g_ChildSurface.libgbm, "gbm_device_destroy");
        if (gbm_device_destroy) gbm_device_destroy(g_ChildSurface.gbmDev);
    }
    g_ChildSurface.gbmDev = NULL;
    if (g_ChildSurface.drmFd >= 0) { close(g_ChildSurface.drmFd); g_ChildSurface.drmFd = -1; }
    if (g_ChildSurface.hdr) {
        UnmapViewOfFile(g_ChildSurface.hdr);
        g_ChildSurface.hdr = NULL;
    }
    g_ChildSurface.unmaps++;
    snprintf(g_ChildSurface.status, sizeof(g_ChildSurface.status), "Unmap done; hMap=0x%x maps=%u unmaps=%u", (unsigned)g_ChildSurface.hMap, (unsigned)g_ChildSurface.maps, (unsigned)g_ChildSurface.unmaps);
    if (ipc && ipc->shared) {
        ipc->shared->surface_mapped = 0;
        ipc->shared->surface_map_name[0] = 0;
    }
    child_surface_publish_shared(ipc, g_ChildSurface.status);
}

static void child_surface_draw_pattern(ChildIpcContext* ipc, int mode)
{
    if (!child_surface_map(ipc) || !g_ChildSurface.hdr) return;
    MySurfaceHeader* h = g_ChildSurface.hdr;
    h->seqBegin = h->seqEnd + 1u; /* odd = writer in progress */
    int dmabufOk = child_surface_try_map_dmabuf(ipc);
    if (child_surface_strict_dmabuf_required() && !dmabufOk) {
        h->seqBegin = h->seqEnd;
        snprintf(g_ChildSurface.status, sizeof(g_ChildSurface.status),
                 "strict draw blocked: DMA-BUF unavailable; CPU SHM fallback disabled");
        child_surface_publish_shared(ipc, g_ChildSurface.status);
        return;
    }
    uint8_t* base = g_ChildSurface.gbmMap ? (uint8_t*)g_ChildSurface.gbmMap : ((uint8_t*)h) + sizeof(MySurfaceHeader);
    uint32_t targetStride = g_ChildSurface.gbmMap ? g_ChildSurface.gbmStride : h->stride;
    uint32_t f = ++g_ChildSurface.frame;
    for (uint32_t y = 0; y < h->height; ++y) {
        uint32_t* row = (uint32_t*)(void*)(base + (size_t)y * targetStride);
        for (uint32_t x = 0; x < h->width; ++x) {
            uint32_t r = (x + f * 3u) & 255u;
            uint32_t g = (y * 2u + f * 5u) & 255u;
            uint32_t b = ((x ^ y) + f * 7u) & 255u;
            if (mode == 1) {
                int bx = (int)((x / 56u) % 2u);
                int by = (int)((y / 38u) % 2u);
                r = bx ? 60u : 20u; g = by ? 180u : 70u; b = ((x + y + f * 11u) & 127u) + 80u;
            } else if (mode == 2) {
                r = g = b = 18u;
            }
            row[x] = child_surface_rgb(r, g, b);
        }
    }
    /* A moving persistent rectangle proves we are changing pixels, not just IPC text. */
    int rx = (int)((f * 17u) % (h->width - 90u));
    int ry = 70 + (int)((f * 9u) % 120u);
    for (int yy = ry; yy < ry + 58 && yy < (int)h->height; ++yy) {
        uint32_t* row = (uint32_t*)(void*)(base + (size_t)yy * targetStride);
        for (int xx = rx; xx < rx + 90 && xx < (int)h->width; ++xx) row[xx] = child_surface_rgb(255u, 235u, 90u);
    }
    h->dirtyLeft = 0; h->dirtyTop = 0; h->dirtyRight = (int32_t)h->width; h->dirtyBottom = (int32_t)h->height;
    h->dirtyFlags = 1;
    h->frameSerial = f;
    h->paintSerial++;
    h->seqEnd = h->seqBegin + 1u; /* even stable */
    g_ChildSurface.draws++;
    snprintf(g_ChildSurface.status, sizeof(g_ChildSurface.status), "Draw mode=%d frame=%u seq=%u dirty=full maps=%u", mode, (unsigned)f, (unsigned)h->seqEnd, (unsigned)g_ChildSurface.maps);
    child_surface_publish_shared(ipc, g_ChildSurface.status);
    FlushViewOfFile(h, 0);
}

typedef struct ChildSurfaceButton { int x, y, w, h; const char* label; int id; } ChildSurfaceButton;
static const ChildSurfaceButton g_SurfaceBtns[] = {
    { 12, 14, 78, 22, "Map", 1 },
    { 96, 14, 86, 22, "Gradient", 2 },
    { 188, 14, 72, 22, "Boxes", 3 },
    { 266, 14, 70, 22, "Spam20", 4 },
    { 342, 14, 68, 22, "Clear", 5 },
    { 416, 14, 76, 22, "Unmap", 6 },
};

static void child_surface_render_overlay(ChildIpcContext* ipc, UINT reason)
{
    int cw = ipc && ipc->shared && ipc->shared->gdi_client_w ? (int)ipc->shared->gdi_client_w : 620;
    int ch = ipc && ipc->shared && ipc->shared->gdi_client_h ? (int)ipc->shared->gdi_client_h : 380;
    child_gdi_reset(ipc, cw, ch, reason, "surface overlay");

    /* v75.1: do not let an unmapped SurfaceLab look transparent.
       When a real surface is mapped the parent draws the pixel backing-store
       first and then replays this GDI overlay.  Therefore only fill the full
       client when no surface exists; otherwise fill just the toolbar/status
       strips so the persistent pixels remain visible. */
    if (!g_ChildSurface.hdr) {
        child_gdi_fill(ipc, 0, 0, cw, ch, CHILD_COLOR(12,17,29));
    } else {
        child_gdi_fill(ipc, 0, 0, cw, 42, CHILD_COLOR(12,17,29));
        child_gdi_fill(ipc, 0, ch - 70, cw, 70, CHILD_COLOR(12,17,29));
    }
    child_gdi_rect(ipc, 6, 6, cw - 12, ch - 12, CHILD_COLOR(120,190,255));
    child_gdi_text(ipc, 12, 44, cw - 24, 16, "SurfaceLab [OOP v75.1] - persistent pixels live in a shared Surface Section", CHILD_COLOR(245,245,255), MYOS_GDI_TEXT_LEFT);
    for (size_t i = 0; i < sizeof(g_SurfaceBtns)/sizeof(g_SurfaceBtns[0]); ++i) {
        const ChildSurfaceButton* b = &g_SurfaceBtns[i];
        child_gdi_fill(ipc, b->x, b->y, b->w, b->h, CHILD_COLOR(28,34,52));
        child_gdi_rect(ipc, b->x, b->y, b->w, b->h, CHILD_COLOR(255,255,255));
        child_gdi_text(ipc, b->x, b->y, b->w, b->h, b->label, CHILD_COLOR(255,255,255), MYOS_GDI_TEXT_CENTER|MYOS_GDI_TEXT_VCENTER);
    }
    char line[224];
    snprintf(line, sizeof(line), "mapped=%s frame=%u seq=%u clicks=%u maps=%u draws=%u spam=%u dupCreate=%u size=%ux%u stride=%u",
             g_ChildSurface.hdr ? "YES" : "NO", (unsigned)g_ChildSurface.frame,
             g_ChildSurface.hdr ? (unsigned)g_ChildSurface.hdr->seqEnd : 0u,
             (unsigned)g_ChildSurface.clicks, (unsigned)g_ChildSurface.maps,
             (unsigned)g_ChildSurface.draws, (unsigned)g_ChildSurface.spam,
             (unsigned)g_ChildSurface.duplicateCreates,
             (unsigned)g_ChildSurface.width, (unsigned)g_ChildSurface.height, (unsigned)g_ChildSurface.stride);
    child_gdi_text_n(ipc, 12, ch - 58, cw - 24, 14, line, sizeof(line), CHILD_COLOR(220,255,220), MYOS_GDI_TEXT_LEFT);
    child_gdi_text_n(ipc, 12, ch - 38, cw - 24, 14, g_ChildSurface.status, sizeof(g_ChildSurface.status), CHILD_COLOR(255,235,170), MYOS_GDI_TEXT_LEFT);
    child_gdi_text(ipc, 12, ch - 18, cw - 24, 14, "Test: Map/Gradient, cover with another window, uncover. Pixels persist because parent reads Surface Section, not transient framebuffer.", CHILD_COLOR(235,235,245), MYOS_GDI_TEXT_LEFT);
    if (ipc && ipc->shared) ipc->shared->gdi_sequence++;
}

static LRESULT child_surface_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    (void)wp;
    ChildIpcContext* ipc = g_GuiIpcRuntime;
    if (msg == WM_CREATE) {
        /* v75.1: CreateWindowExA may be followed by a queued WM_CREATE after
           the manual bootstrap call in child_surfacelab_main().  v75 reset the
           whole SurfaceLab state on the second WM_CREATE, so the auto-created
           surface was immediately forgotten and the window looked transparent.
           Initialize once and treat later WM_CREATE messages as harmless. */
        if (!g_ChildSurface.initialized) {
            child_surface_init_once(hwnd);
            snprintf(g_ChildSurface.status, sizeof(g_ChildSurface.status),
                     "ready: click Map or Gradient; strict=%d dmabufFd=%d drmFd=%d",
                     child_surface_strict_dmabuf_required(), g_ChildSurface.dmabufFd, g_ChildSurface.drmFd);
        } else {
            g_ChildSurface.duplicateCreates++;
            if (!g_ChildSurface.hwnd) g_ChildSurface.hwnd = hwnd;
            snprintf(g_ChildSurface.status, sizeof(g_ChildSurface.status), "duplicate WM_CREATE ignored; surface state preserved dup=%u", (unsigned)g_ChildSurface.duplicateCreates);
        }
        if (ipc && ipc->shared) ipc->shared->surface_enabled = 1;
        child_surface_render_overlay(ipc, msg);
        return 0;
    }
    if (msg == WM_PAINT || msg == WM_WINDOWPOSCHANGED) { child_surface_render_overlay(ipc, msg); return 0; }
    if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP) {
        int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
        if (msg == WM_LBUTTONUP) {
            g_ChildSurface.clicks++;
            int handled = 0;
            for (size_t i = 0; i < sizeof(g_SurfaceBtns)/sizeof(g_SurfaceBtns[0]); ++i) {
                const ChildSurfaceButton* b = &g_SurfaceBtns[i];
                if (x >= b->x && y >= b->y && x < b->x + b->w && y < b->y + b->h) {
                    handled = 1;
                    if (b->id == 1) child_surface_map(ipc);
                    else if (b->id == 2) child_surface_draw_pattern(ipc, 0);
                    else if (b->id == 3) child_surface_draw_pattern(ipc, 1);
                    else if (b->id == 4) { for (int k = 0; k < 20; ++k) child_surface_draw_pattern(ipc, k & 1); g_ChildSurface.spam++; }
                    else if (b->id == 5) child_surface_draw_pattern(ipc, 2);
                    else if (b->id == 6) child_surface_unmap(ipc);
                    break;
                }
            }
            if (!handled) snprintf(g_ChildSurface.status, sizeof(g_ChildSurface.status), "click outside buttons x=%d y=%d", x, y);
            child_surface_render_overlay(ipc, msg);
        }
        return 0;
    }
    if (msg == WM_CLOSE) {
        child_surface_unmap(ipc);
        if (ipc) ipc->close_seen = 1;
        return 0;
    }
    return 0;
}

static int child_surfacelab_main(int argc, char** argv, ChildIpcContext* ipc)
{
    (void)argc; (void)argv;
    g_ChildRedirectDisabled = 1;
    child_redirect_shutdown(ipc);
    MyGuiIpcRuntimeAttach(ipc);
    const char* title = "SurfaceLab [OOP v75.1]";
    if (argc > 0 && argv && argv[0] && argv[0][0]) title = argv[0];
    child_shared_update(ipc, "surfacelab-oop-runtime-start", argc, argv, 0);
    WNDCLASSEXA wc; memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc); wc.lpfnWndProc = child_surface_wndproc; wc.lpszClassName = "myOS.OOPSurfaceLab";
    ATOM atom = RegisterClassExA(&wc);
    HWND hwnd = CreateWindowExA(0, wc.lpszClassName, title, WS_VISIBLE, 120, 110, 640, 400, 0, 0, 0, NULL);
    if (hwnd) {
        child_surface_wndproc(hwnd, WM_CREATE, 0, 0);
        child_surface_draw_pattern(ipc, 0); /* Start with visible proof pixels. */
        child_surface_render_overlay(ipc, WM_PAINT);
    }
    child_gui_initial_ready(ipc, hwnd, "surfacelab backing store/overlay ready; initial OOP visual ready");
    child_ipc_send(ipc, MYOS_IPC_OP_PING, (uint32_t)hwnd, "v75.1 surfacelab backing-store started");
    uint32_t heartbeat = 0;
    while (!ipc->close_seen) {
        MSG msg;
        if (GetMessageA(&msg, 0, 0, 0)) DispatchMessageA(&msg);
        if ((heartbeat++ % 18u) == 0u) child_surface_render_overlay(ipc, WM_PAINT);
        child_shared_update(ipc, "surfacelab-oop-message-loop", argc, argv, 0);
        if ((heartbeat % 36u) == 0u) child_ipc_send(ipc, MYOS_IPC_OP_PING, heartbeat, "v75.1 surfacelab heartbeat");
    }
    child_surface_unmap(ipc);
    child_shared_update(ipc, "surfacelab-close-seen", argc, argv, 75);
    child_ipc_send(ipc, MYOS_IPC_OP_EXIT, 75, "surfacelab exit report");
    (void)atom;
    return 751;
}

/* v74: OOP HWND StateProbe.
   The parent mirrors HWNDManager::state_section into a real named FileMapping.
   This child maps that section itself and reads current HWND state without any
   parent pointer or per-window payload messages. */
#define CHILD_WSTS_MAGIC 0x57535453u
#define CHILD_WSTS_LAYOUT_VERSION 74u
#define CHILD_WSTS_SECTION_NAME "Global\\myos.v74.hwnd.state.section"
#define CHILD_WSTS_CAPACITY 64u

#define CHILD_WS_VISIBLE   0x00000001u
#define CHILD_WS_MINIMIZED 0x00000002u
#define CHILD_WS_ACTIVE    0x00000004u
#define CHILD_WS_DESTROYED 0x00000008u

#define CHILD_WSD_RECT     0x00000001u
#define CHILD_WSD_STYLE    0x00000002u
#define CHILD_WSD_TEXT     0x00000004u
#define CHILD_WSD_VISIBLE  0x00000008u
#define CHILD_WSD_FOCUS    0x00000010u
#define CHILD_WSD_ZORDER   0x00000020u
#define CHILD_WSD_DESTROY  0x00000040u
#define CHILD_WSD_OWNER    0x00000080u

typedef struct ChildWindowState {
    DWORD cbSize;
    DWORD seqBegin;
    HWND  hWnd;
    DWORD ownerPid;
    DWORD ownerTid;
    RECT  rcWindow;
    RECT  rcClient;
    BOOL  visible;
    BOOL  minimized;
    BOOL  active;
    BOOL  focused;
    BOOL  enabled;
    BOOL  hasCapture;
    BOOL  destroyed;
    DWORD flags;
    DWORD dirtyFlags;
    DWORD zOrder;
    DWORD style;
    DWORD exStyle;
    DWORD stateVersion;
    DWORD updateSerial;
    UINT  lastMessage;
    char  szTitle[64];
    DWORD seqEnd;
} ChildWindowState;

typedef struct ChildWindowStateSection {
    DWORD cbSize;
    DWORD magic;
    DWORD version;
    DWORD capacity;
    DWORD activeCount;
    DWORD destroyedCount;
    DWORD updateSerial;
    char  sectionName[96];
    ChildWindowState states[CHILD_WSTS_CAPACITY];
} ChildWindowStateSection;

typedef struct ChildHwndStateProbe {
    HWND hwnd;
    HANDLE hMap;
    ChildWindowStateSection* view;
    uint32_t refreshes;
    uint32_t stableReads;
    uint32_t liveCount;
    uint32_t deadCount;
    uint32_t selectedIndex;
    uint32_t clicks;
    uint32_t lastAction;
    uint32_t maps;
    uint32_t closeMaps;
    uint32_t paints;
    uint32_t autoRefresh;
    uint32_t subscribed;
    uint32_t subscribeReqs;
    uint32_t unsubscribeReqs;
    uint32_t dirtyMsgs;
    uint32_t subscribeAcks;
    uint32_t lastDirtySource;
    uint32_t lastDirtySerial;
    uint32_t lastViewSerial;
    int lastMouseX;
    int lastMouseY;
    char status[192];
    char lastActionText[96];
} ChildHwndStateProbe;

static ChildHwndStateProbe g_ChildHwndState;

static void child_hwndstate_close_all(void)
{
    if (g_ChildHwndState.view) { UnmapViewOfFile(g_ChildHwndState.view); g_ChildHwndState.view = NULL; }
    if (g_ChildHwndState.hMap) { CloseHandle(g_ChildHwndState.hMap); g_ChildHwndState.hMap = 0; }
}

static int child_hwndstate_ensure_map(void)
{
    int hadView = g_ChildHwndState.view ? 1 : 0;
    if (!g_ChildHwndState.hMap)
        g_ChildHwndState.hMap = OpenFileMappingA(FILE_MAP_READ, FALSE, CHILD_WSTS_SECTION_NAME);
    if (!g_ChildHwndState.hMap) {
        snprintf(g_ChildHwndState.status, sizeof(g_ChildHwndState.status), "Map failed: OpenFileMapping(%s)", CHILD_WSTS_SECTION_NAME);
        return 0;
    }
    if (!g_ChildHwndState.view)
        g_ChildHwndState.view = (ChildWindowStateSection*)MapViewOfFile(g_ChildHwndState.hMap, FILE_MAP_READ, 0, 0, sizeof(ChildWindowStateSection));
    if (!g_ChildHwndState.view) {
        MyProcessIpcShared* sh = g_GuiIpcRuntime ? g_GuiIpcRuntime->shared : NULL;
        snprintf(g_ChildHwndState.status, sizeof(g_ChildHwndState.status),
                 "Map failed: h=0x%x ok=%u err=%u shm=%.96s bytes=%u",
                 (unsigned)g_ChildHwndState.hMap,
                 sh ? (unsigned)g_child_kreq_last_ok : 0u,
                 sh ? (unsigned)g_child_kreq_last_error : 0u,
                 (sh && g_child_kreq_last_map_name[0]) ? g_child_kreq_last_map_name : "-",
                 sh ? (unsigned)g_child_kreq_last_map_size : 0u);
        return 0;
    }
    if (g_ChildHwndState.view->magic != CHILD_WSTS_MAGIC) {
        snprintf(g_ChildHwndState.status, sizeof(g_ChildHwndState.status), "Map failed: WSTS magic mismatch: 0x%x", (unsigned)g_ChildHwndState.view->magic);
        return 0;
    }
    if (!hadView) g_ChildHwndState.maps++;
    snprintf(g_ChildHwndState.status, sizeof(g_ChildHwndState.status), "Map OK #%u: view=%p seq=%u active=%u dead=%u",
             (unsigned)g_ChildHwndState.maps, (void*)g_ChildHwndState.view,
             (unsigned)g_ChildHwndState.view->updateSerial,
             (unsigned)g_ChildHwndState.view->activeCount,
             (unsigned)g_ChildHwndState.view->destroyedCount);
    return 1;
}

static int child_hwndstate_copy_slot(uint32_t idx, ChildWindowState* out)
{
    if (!out || !g_ChildHwndState.view || idx >= g_ChildHwndState.view->capacity || idx >= CHILD_WSTS_CAPACITY) return 0;
    for (int attempt = 0; attempt < 3; ++attempt) {
        uint32_t a = g_ChildHwndState.view->states[idx].seqBegin;
        ChildWindowState tmp = g_ChildHwndState.view->states[idx];
        uint32_t b = g_ChildHwndState.view->states[idx].seqEnd;
        if (a == b && ((a & 1u) == 0u)) {
            *out = tmp;
            return tmp.hWnd ? 1 : 0;
        }
    }
    return 0;
}

static int child_hwndstate_refresh_counts_mapped(void)
{
    g_ChildHwndState.refreshes++;
    g_ChildHwndState.liveCount = 0;
    g_ChildHwndState.deadCount = 0;
    g_ChildHwndState.stableReads = 0;
    if (!g_ChildHwndState.view) return 0;
    if (g_ChildHwndState.view->magic != CHILD_WSTS_MAGIC) return 0;
    uint32_t cap = g_ChildHwndState.view->capacity;
    if (cap > CHILD_WSTS_CAPACITY) cap = CHILD_WSTS_CAPACITY;
    for (uint32_t i = 0; i < cap; ++i) {
        ChildWindowState st;
        if (!child_hwndstate_copy_slot(i, &st)) continue;
        g_ChildHwndState.stableReads++;
        if (st.destroyed || (st.flags & CHILD_WS_DESTROYED)) g_ChildHwndState.deadCount++;
        else g_ChildHwndState.liveCount++;
    }
    return 1;
}

static int child_hwndstate_find_window(HWND hwnd, ChildWindowState* out)
{
    if (!hwnd || !out) return 0;
    if (!child_hwndstate_ensure_map()) return 0;
    if (!g_ChildHwndState.view || g_ChildHwndState.view->magic != CHILD_WSTS_MAGIC) return 0;
    uint32_t cap = g_ChildHwndState.view->capacity;
    if (cap > CHILD_WSTS_CAPACITY) cap = CHILD_WSTS_CAPACITY;
    for (uint32_t i = 0; i < cap; ++i) {
        ChildWindowState st;
        if (!child_hwndstate_copy_slot(i, &st)) continue;
        if (st.hWnd != hwnd) continue;
        if (st.destroyed || (st.flags & CHILD_WS_DESTROYED)) return 0;
        *out = st;
        return 1;
    }
    return 0;
}

static void child_hwnd_client_size(HWND hwnd, int fallbackWinW, int fallbackWinH, int minCw, int minCh, int* outCw, int* outCh)
{
    int cw = fallbackWinW > 2 ? fallbackWinW - 2 : fallbackWinW;
    int ch = fallbackWinH > 25 ? fallbackWinH - 25 : fallbackWinH;
    ChildWindowState st;
    if (child_hwndstate_find_window(hwnd, &st)) {
        int w = st.rcClient.right - st.rcClient.left;
        int h = st.rcClient.bottom - st.rcClient.top;
        if (w > 0) cw = w;
        if (h > 0) ch = h;
    }
    if (cw < minCw) cw = minCw;
    if (ch < minCh) ch = minCh;
    if (outCw) *outCw = cw;
    if (outCh) *outCh = ch;
}

static void child_hwndstate_render(ChildIpcContext* ipc, UINT reason, const char* status)
{
    if (!ipc || !ipc->shared) return;
    g_ChildHwndState.paints++;
    if (g_ChildHwndState.autoRefresh && g_ChildHwndState.view)
        (void)child_hwndstate_refresh_counts_mapped();
    int win_w = (int)ipc->shared->gui_w;
    int win_h = (int)ipc->shared->gui_h;
    int cw = win_w - 2;
    int ch = win_h - 24 - 1;
    if (cw < 680) cw = 680;
    if (ch < 330) ch = 330;
    child_gdi_reset(ipc, cw, ch, reason, status ? status : "hwndstate render");
    child_gdi_fill(ipc, 0, 0, cw, ch, CHILD_COLOR(16,22,36));
    child_gdi_rect(ipc, 6, 6, cw - 12, ch - 12, CHILD_COLOR(70,105,155));
    child_gdi_text(ipc, 12, 10, cw - 24, 16, "HWND StateProbe [OOP v74] - live dirty notify + manual diagnostics", CHILD_COLOR(185,235,255), MYOS_GDI_TEXT_LEFT);
    ChildMiniRect b[6]; child_button_rects(b, 6, 12, 36, 92, 24, 8);
    child_draw_button(ipc, b[0], g_ChildHwndState.view ? "Map OK" : "Map");
    child_draw_button(ipc, b[1], "Refresh");
    child_draw_button(ipc, b[2], "CloseMap");
    child_draw_button(ipc, b[3], g_ChildHwndState.autoRefresh ? "Auto ON" : "Auto OFF");
    child_draw_button(ipc, b[4], g_ChildHwndState.subscribed ? "Sub OK" : "Subscribe");
    child_draw_button(ipc, b[5], "Unsub");

    char line[320];
    const char* mapped = g_ChildHwndState.view ? "YES" : "NO";
    snprintf(line, sizeof(line),
             "mapped=%s sub=%s hMap=0x%x view=%p pid=%u/%ld hwnd=%u clicks=%u dirty=%u src=%u serial=%u viewSeq=%u maps=%u closes=%u refresh=%u paints=%u auto=%u",
             mapped, g_ChildHwndState.subscribed ? "YES" : "NO",
             (unsigned)g_ChildHwndState.hMap, (void*)g_ChildHwndState.view,
             ipc->myPid, (long)getpid(), (unsigned)g_ChildHwndState.hwnd,
             (unsigned)g_ChildHwndState.clicks, (unsigned)g_ChildHwndState.dirtyMsgs,
             (unsigned)g_ChildHwndState.lastDirtySource, (unsigned)g_ChildHwndState.lastDirtySerial,
             (unsigned)g_ChildHwndState.lastViewSerial,
             (unsigned)g_ChildHwndState.maps, (unsigned)g_ChildHwndState.closeMaps,
             (unsigned)g_ChildHwndState.refreshes, (unsigned)g_ChildHwndState.paints,
             (unsigned)g_ChildHwndState.autoRefresh);
    child_gdi_text_n(ipc, 12, 70, cw - 24, 14, line, sizeof(line), CHILD_COLOR(230,230,245), MYOS_GDI_TEXT_LEFT);
    child_gdi_text_n(ipc, 12, 92, cw - 24, 14, g_ChildHwndState.lastActionText[0] ? g_ChildHwndState.lastActionText : "lastAction=<none yet>", sizeof(g_ChildHwndState.lastActionText), CHILD_COLOR(210,255,210), MYOS_GDI_TEXT_LEFT);
    child_gdi_text_n(ipc, 12, 114, cw - 24, 14, g_ChildHwndState.status, sizeof(g_ChildHwndState.status), CHILD_COLOR(255,230,165), MYOS_GDI_TEXT_LEFT);
    if (ipc->shared) child_gdi_text_n(ipc, 12, 136, cw - 24, 14, ipc->shared->kernel_status, sizeof(ipc->shared->kernel_status), CHILD_COLOR(190,215,255), MYOS_GDI_TEXT_LEFT);

    if (g_ChildHwndState.view && g_ChildHwndState.view->magic == CHILD_WSTS_MAGIC) {
        snprintf(line, sizeof(line), "section: name=%s seq=%u layout=%u active=%u dead=%u stable=%u capacity=%u",
                 g_ChildHwndState.view->sectionName,
                 (unsigned)g_ChildHwndState.view->updateSerial,
                 (unsigned)g_ChildHwndState.view->version,
                 (unsigned)g_ChildHwndState.view->activeCount,
                 (unsigned)g_ChildHwndState.view->destroyedCount,
                 (unsigned)g_ChildHwndState.stableReads,
                 (unsigned)g_ChildHwndState.view->capacity);
    } else {
        snprintf(line, sizeof(line), "section: not mapped - click Map. Subscribe will map once so DirtyNotify can refresh live.");
    }
    child_gdi_text_n(ipc, 12, 158, cw - 24, 14, line, sizeof(line), CHILD_COLOR(235,235,245), MYOS_GDI_TEXT_LEFT);

    child_gdi_text(ipc, 12, 184, cw - 24, 14, "slot hwnd pid/tid  rect              flags dirty seq msg title", CHILD_COLOR(160,220,255), MYOS_GDI_TEXT_LEFT);
    int y = 204;
    uint32_t shown = 0;
    if (g_ChildHwndState.view && g_ChildHwndState.view->magic == CHILD_WSTS_MAGIC) {
        uint32_t cap = g_ChildHwndState.view->capacity;
        if (cap > CHILD_WSTS_CAPACITY) cap = CHILD_WSTS_CAPACITY;
        for (uint32_t i = 0; i < cap && shown < 13u; ++i) {
            ChildWindowState st;
            if (!child_hwndstate_copy_slot(i, &st)) continue;
            if (!st.hWnd) continue;
            snprintf(line, sizeof(line), "%02u   %3u  %4u/%-4u %4d,%3d %4dx%-4d 0x%02x 0x%02x  %4u 0x%04x %.54s",
                     (unsigned)i, (unsigned)st.hWnd, (unsigned)st.ownerPid, (unsigned)st.ownerTid,
                     st.rcWindow.left, st.rcWindow.top,
                     st.rcWindow.right - st.rcWindow.left,
                     st.rcWindow.bottom - st.rcWindow.top,
                     (unsigned)st.flags, (unsigned)st.dirtyFlags,
                     (unsigned)st.stateVersion, (unsigned)st.lastMessage,
                     st.szTitle[0] ? st.szTitle : "<untitled>");
            uint32_t col = (st.flags & CHILD_WS_DESTROYED) ? CHILD_COLOR(190,150,150) : ((st.flags & CHILD_WS_ACTIVE) ? CHILD_COLOR(175,255,190) : CHILD_COLOR(235,245,255));
            child_gdi_text_n(ipc, 12, y, cw - 24, 12, line, sizeof(line), col, MYOS_GDI_TEXT_LEFT);
            y += 16;
            shown++;
        }
    }
    if (!shown) child_gdi_text(ipc, 12, y, cw - 24, 14, "No stable HWND state entries visible yet.", CHILD_COLOR(255,190,160), MYOS_GDI_TEXT_LEFT);
    child_gdi_text(ipc, 12, ch - 50, cw - 24, 14, "Test A: Map -> Subscribe, then move/focus/open/close any window. dirty/src/serial and table must update without Refresh.", CHILD_COLOR(220,220,235), MYOS_GDI_TEXT_LEFT);
    child_gdi_text(ipc, 12, ch - 34, cw - 24, 14, "Test B: Unsub stops dirty counter. CloseMap clears table; Subscribe maps again and resumes live updates.", CHILD_COLOR(220,220,235), MYOS_GDI_TEXT_LEFT);
    child_gdi_text(ipc, 12, ch - 18, cw - 24, 14, "v74: global HWND-state subscriber; MessageQueue carries only WM_MYOS_HWND_STATE_DIRTY, payload lives in WSTS section.", CHILD_COLOR(220,220,235), MYOS_GDI_TEXT_LEFT);
}

static void child_hwndstate_action(ChildIpcContext* ipc, int action)
{
    g_ChildHwndState.clicks++;
    g_ChildHwndState.lastAction = (uint32_t)action;
    if (action == 0) {
        snprintf(g_ChildHwndState.lastActionText, sizeof(g_ChildHwndState.lastActionText), "lastAction=Map clicked #%u", (unsigned)g_ChildHwndState.clicks);
        if (child_hwndstate_ensure_map()) (void)child_hwndstate_refresh_counts_mapped();
    }
    else if (action == 1) {
        snprintf(g_ChildHwndState.lastActionText, sizeof(g_ChildHwndState.lastActionText), "lastAction=Refresh clicked #%u", (unsigned)g_ChildHwndState.clicks);
        if (g_ChildHwndState.view) {
            (void)child_hwndstate_refresh_counts_mapped();
            snprintf(g_ChildHwndState.status, sizeof(g_ChildHwndState.status), "Refresh OK #%u: stable=%u live=%u dead=%u seq=%u",
                     (unsigned)g_ChildHwndState.refreshes, (unsigned)g_ChildHwndState.stableReads,
                     (unsigned)g_ChildHwndState.liveCount, (unsigned)g_ChildHwndState.deadCount,
                     (unsigned)g_ChildHwndState.view->updateSerial);
        } else {
            snprintf(g_ChildHwndState.status, sizeof(g_ChildHwndState.status), "Refresh clicked while unmapped: OK, no auto-map in v74");
        }
    }
    else if (action == 2) {
        child_hwndstate_close_all();
        g_ChildHwndState.closeMaps++;
        g_ChildHwndState.liveCount = 0;
        g_ChildHwndState.deadCount = 0;
        g_ChildHwndState.stableReads = 0;
        snprintf(g_ChildHwndState.lastActionText, sizeof(g_ChildHwndState.lastActionText), "lastAction=CloseMap clicked #%u", (unsigned)g_ChildHwndState.clicks);
        snprintf(g_ChildHwndState.status, sizeof(g_ChildHwndState.status), "CloseMap OK #%u: mapped=NO, handle closed, view cleared", (unsigned)g_ChildHwndState.closeMaps);
    }
    else if (action == 3) {
        g_ChildHwndState.autoRefresh = !g_ChildHwndState.autoRefresh;
        snprintf(g_ChildHwndState.lastActionText, sizeof(g_ChildHwndState.lastActionText), "lastAction=Auto toggled #%u -> %s", (unsigned)g_ChildHwndState.clicks, g_ChildHwndState.autoRefresh ? "ON" : "OFF");
        snprintf(g_ChildHwndState.status, sizeof(g_ChildHwndState.status), "AutoRefresh %s", g_ChildHwndState.autoRefresh ? "ON" : "OFF");
    }
    else if (action == 4) {
        g_ChildHwndState.subscribeReqs++;
        if (!g_ChildHwndState.view) (void)child_hwndstate_ensure_map();
        if (g_ChildHwndState.view) (void)child_hwndstate_refresh_counts_mapped();
        child_post_message(ipc, g_ChildHwndState.hwnd, WM_MYOS_HWND_STATE_SUBSCRIBE_REQ, 0, 0, "v74 HWND StateProbe global WSTS subscribe request");
        snprintf(g_ChildHwndState.lastActionText, sizeof(g_ChildHwndState.lastActionText), "lastAction=Subscribe request #%u", (unsigned)g_ChildHwndState.subscribeReqs);
        snprintf(g_ChildHwndState.status, sizeof(g_ChildHwndState.status), "Subscribe request sent: waiting for WM_MYOS_SUBSCRIBED/dirty notify");
    }
    else if (action == 5) {
        g_ChildHwndState.unsubscribeReqs++;
        child_post_message(ipc, g_ChildHwndState.hwnd, WM_MYOS_HWND_STATE_UNSUBSCRIBE_REQ, 0, 0, "v74 HWND StateProbe global WSTS unsubscribe request");
        snprintf(g_ChildHwndState.lastActionText, sizeof(g_ChildHwndState.lastActionText), "lastAction=Unsubscribe request #%u", (unsigned)g_ChildHwndState.unsubscribeReqs);
        snprintf(g_ChildHwndState.status, sizeof(g_ChildHwndState.status), "Unsubscribe request sent");
    }
    child_hwndstate_render(ipc, WM_PAINT, g_ChildHwndState.status);
}

static LRESULT child_hwndstate_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    (void)wp;
    ChildIpcContext* ipc = g_GuiIpcRuntime;
    if (msg == WM_CREATE) {
        memset(&g_ChildHwndState, 0, sizeof(g_ChildHwndState));
        g_ChildHwndState.hwnd = hwnd;
        g_ChildHwndState.autoRefresh = 0;
        snprintf(g_ChildHwndState.status, sizeof(g_ChildHwndState.status), "ready - Map then Subscribe; live dirty notify will update without Refresh");
        snprintf(g_ChildHwndState.lastActionText, sizeof(g_ChildHwndState.lastActionText), "lastAction=<none yet>");
        child_hwndstate_render(ipc, msg, "hwndstate create");
        return 0;
    }
    if (msg == WM_MYOS_SUBSCRIBED) {
        g_ChildHwndState.subscribeAcks++;
        g_ChildHwndState.subscribed = wp ? 1u : 0u;
        g_ChildHwndState.lastDirtySerial = (uint32_t)lp;
        snprintf(g_ChildHwndState.lastActionText, sizeof(g_ChildHwndState.lastActionText), "lastAction=WM_MYOS_SUBSCRIBED ack #%u -> %s", (unsigned)g_ChildHwndState.subscribeAcks, g_ChildHwndState.subscribed ? "subscribed" : "unsubscribed");
        snprintf(g_ChildHwndState.status, sizeof(g_ChildHwndState.status), "Subscribe ACK: subscribed=%u sectionSerial=%u", (unsigned)g_ChildHwndState.subscribed, (unsigned)g_ChildHwndState.lastDirtySerial);
        if (g_ChildHwndState.view) (void)child_hwndstate_refresh_counts_mapped();
        child_hwndstate_render(ipc, msg, g_ChildHwndState.status);
        return 0;
    }
    if (msg == WM_MYOS_HWND_STATE_DIRTY) {
        g_ChildHwndState.dirtyMsgs++;
        g_ChildHwndState.lastDirtySource = (uint32_t)wp;
        g_ChildHwndState.lastDirtySerial = (uint32_t)lp;
        if (!g_ChildHwndState.view) (void)child_hwndstate_ensure_map();
        if (g_ChildHwndState.view) {
            (void)child_hwndstate_refresh_counts_mapped();
            g_ChildHwndState.lastViewSerial = g_ChildHwndState.view->updateSerial;
        }
        snprintf(g_ChildHwndState.lastActionText, sizeof(g_ChildHwndState.lastActionText), "lastAction=DIRTY msg #%u source=%u serial=%u", (unsigned)g_ChildHwndState.dirtyMsgs, (unsigned)g_ChildHwndState.lastDirtySource, (unsigned)g_ChildHwndState.lastDirtySerial);
        snprintf(g_ChildHwndState.status, sizeof(g_ChildHwndState.status), "Live dirty notify: source=%u serial=%u stable=%u live=%u dead=%u", (unsigned)g_ChildHwndState.lastDirtySource, (unsigned)g_ChildHwndState.lastDirtySerial, (unsigned)g_ChildHwndState.stableReads, (unsigned)g_ChildHwndState.liveCount, (unsigned)g_ChildHwndState.deadCount);
        child_hwndstate_render(ipc, msg, g_ChildHwndState.status);
        return 0;
    }
    if (msg == WM_WINDOWPOSCHANGED || msg == WM_PAINT) { child_hwndstate_render(ipc, msg, g_ChildHwndState.status); return 0; }
    if (msg == WM_LBUTTONUP) {
        int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
        g_ChildHwndState.lastMouseX = x;
        g_ChildHwndState.lastMouseY = y;
        ChildMiniRect b[6]; child_button_rects(b, 6, 12, 36, 92, 24, 8);
        for (int i = 0; i < 6; ++i) if (child_rect_hit(&b[i], x, y)) { child_hwndstate_action(ipc, i); return 0; }
        snprintf(g_ChildHwndState.lastActionText, sizeof(g_ChildHwndState.lastActionText), "lastAction=client click outside buttons at %d,%d", x, y);
        child_hwndstate_render(ipc, WM_PAINT, g_ChildHwndState.status);
    }
    if (msg == WM_CLOSE) { if (ipc) ipc->close_seen = 1; child_hwndstate_close_all(); child_hwndstate_render(ipc, msg, "hwndstate close"); return 0; }
    return 0;
}

static int child_hwndstate_main(int argc, char** argv, ChildIpcContext* ipc)
{
    (void)argc; (void)argv;
    MyGuiIpcRuntimeAttach(ipc);
    const char* title = "HWND StateProbe [OOP v74]";
    if (argc > 0 && argv && argv[0] && argv[0][0]) title = argv[0];
    child_shared_update(ipc, "hwndstate-oop-runtime-start", argc, argv, 0);
    WNDCLASSEXA wc; memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc); wc.lpfnWndProc = child_hwndstate_wndproc; wc.lpszClassName = "myOS.OOPHwndStateProbe";
    ATOM atom = RegisterClassExA(&wc);
    HWND hwnd = CreateWindowExA(0, wc.lpszClassName, title, WS_VISIBLE, 80, 80, 900, 430, 0, 0, 0, NULL);
    if (hwnd) {
        child_hwndstate_wndproc(hwnd, WM_CREATE, 0, 0);
        child_hwndstate_render(ipc, WM_PAINT, "hwndstate window created - Map then Subscribe for live dirty notify");
    }
    child_gui_initial_ready(ipc, hwnd, "hwndstate WM_CREATE/first paint complete; initial OOP visual ready");
    child_ipc_send(ipc, MYOS_IPC_OP_PING, (uint32_t)hwnd, "v74 hwndstate live dirty notify oop started");
    uint32_t heartbeat = 0;
    while (!ipc->close_seen) {
        MSG msg;
        if (GetMessageA(&msg, 0, 0, 0)) DispatchMessageA(&msg);
        if ((heartbeat++ % 12u) == 0u) child_hwndstate_render(ipc, WM_PAINT, g_ChildHwndState.status);
        child_shared_update(ipc, "hwndstate-oop-message-loop", argc, argv, 0);
        if ((heartbeat % 30u) == 0u) child_ipc_send(ipc, MYOS_IPC_OP_PING, heartbeat, "v74 hwndstate live heartbeat");
    }
    child_hwndstate_close_all();
    child_shared_update(ipc, ipc->close_seen ? "hwndstate-close-seen" : "hwndstate-exiting", argc, argv, 73);
    child_ipc_send(ipc, MYOS_IPC_OP_EXIT, 73, ipc->close_seen ? "hwndstate WM_CLOSE exit report" : "hwndstate exit report");
    (void)atom;
    return 731;
}



/* v167: OOP DialogLab / modal-isolation scaffold.
   The first step is deliberately architectural: dialog-lab is now a real
   fork/exec GUI child.  The child owns the WndProc, command state and GDI
   rendering; the parent only brokers HWND creation, input and painting.  The
   classic in-process DLGTEMPLATE DialogLab remains available as
   dialog-lab-classic while this child grows toward the full DialogBoxParamA /
   CreateDialogParamA contract. */
#define CHILD_DLAB_CMD_MODAL      0x8801u
#define CHILD_DLAB_CMD_MODELESS   0x8802u
#define CHILD_DLAB_CMD_DUMP       0x8803u
#define CHILD_DLAB_CMD_CONTROLS   0x8804u
#define CHILD_DLAB_CMD_BUTTONS    0x8805u
#define CHILD_DLAB_CMD_TEXT       0x8806u
#define CHILD_DLAB_CMD_KEYBOARD   0x8807u
#define CHILD_DLAB_CMD_SCROLLSTD  0x8808u
#define CHILD_DLAB_CMD_MENU       0x8809u
#define CHILD_DLAB_CMD_DUMPNAV    0x880Au
#define CHILD_DLAB_CMD_OPENFILE   0x880Bu
#define CHILD_DLAB_CMD_SAVEFILE   0x880Cu
#define CHILD_DLAB_CMD_CHOOSEFONT 0x880Du
#define CHILD_DLAB_MAX_BUTTONS 13

typedef struct ChildDialogButtonDef {
    uint16_t id;
    const char* text;
    int x, y, w, h;
} ChildDialogButtonDef;

static const ChildDialogButtonDef g_ChildDialogButtons[CHILD_DLAB_MAX_BUTTONS] = {
    { CHILD_DLAB_CMD_MODAL,      "Open Modal Dialog",    14,  12, 160, 24 },
    { CHILD_DLAB_CMD_MODELESS,   "Open Modeless Dialog", 184, 12, 176, 24 },
    { CHILD_DLAB_CMD_DUMP,       "Dump Template",        370, 12, 130, 24 },
    { CHILD_DLAB_CMD_CONTROLS,   "Open Controls Dialog", 510, 12, 170, 24 },
    { CHILD_DLAB_CMD_BUTTONS,    "Open Button Dialog",   690, 12, 160, 24 },
    { CHILD_DLAB_CMD_TEXT,       "Open Text Dialog",     14,  42, 160, 24 },
    { CHILD_DLAB_CMD_KEYBOARD,   "Open Keyboard Dialog", 184, 42, 176, 24 },
    { CHILD_DLAB_CMD_SCROLLSTD,  "Enable Std Scrollbars",370, 42, 180, 24 },
    { CHILD_DLAB_CMD_MENU,       "Menu APIs Probe",      560, 42, 170, 24 },
    { CHILD_DLAB_CMD_DUMPNAV,    "Dump Dialog Nav",      740, 42, 160, 24 },
    { CHILD_DLAB_CMD_OPENFILE,   "GetOpenFileNameA",     14,  72, 200, 24 },
    { CHILD_DLAB_CMD_SAVEFILE,   "GetSaveFileNameA",     224, 72, 200, 24 },
    { CHILD_DLAB_CMD_CHOOSEFONT, "ChooseFontA",          434, 72, 160, 24 },
};

#define CHILD_DLAB_MAX_DIALOGS 8
#define CHILD_DLAB_ID_BASE      0x8900u
#define CHILD_DLAB_ID_OK_BASE   0x8A00u
#define CHILD_DLAB_ID_CAN_BASE  0x8B00u
#define CHILD_DLAB_ID_CLOSE_BASE 0x8C00u

typedef struct ChildDialogProbe {
    HWND hwnd;
    HWND text;
    HWND ok;
    HWND cancel;
    int winW;
    int winH;
    uint16_t command;
    uint16_t result;
    uint8_t modal;
    uint8_t active;
    char title[96];
} ChildDialogProbe;

typedef struct ChildDialogLabState {
    HWND hwnd;
    int winW;
    int winH;
    uint16_t lastModalResult;
    HWND buttons[CHILD_DLAB_MAX_BUTTONS];
    ChildDialogProbe probes[CHILD_DLAB_MAX_DIALOGS];
    uint32_t commands;
    uint32_t clicks;
    uint32_t modalCount;
    uint32_t modelessCount;
    uint32_t navDumps;
    uint32_t pseudoDialogsOpen;
    uint32_t realDialogsOpened;
    uint32_t realDialogsClosed;
    uint32_t tabLoopCanary;
    uint16_t lastCommand;
    char lastResult[96];
    char status[192];
    char dump[4][180];
} ChildDialogLabState;

static ChildDialogLabState g_ChildDialogLab;

static const char* child_dialog_cmd_name(uint16_t id)
{
    switch (id) {
    case CHILD_DLAB_CMD_MODAL: return "Open Modal Dialog";
    case CHILD_DLAB_CMD_MODELESS: return "Open Modeless Dialog";
    case CHILD_DLAB_CMD_DUMP: return "Dump Template";
    case CHILD_DLAB_CMD_CONTROLS: return "Open Controls Dialog";
    case CHILD_DLAB_CMD_BUTTONS: return "Open Button Dialog";
    case CHILD_DLAB_CMD_TEXT: return "Open Text Dialog";
    case CHILD_DLAB_CMD_KEYBOARD: return "Open Keyboard Dialog";
    case CHILD_DLAB_CMD_SCROLLSTD: return "Enable Std Scrollbars";
    case CHILD_DLAB_CMD_MENU: return "Menu APIs Probe";
    case CHILD_DLAB_CMD_DUMPNAV: return "Dump Dialog Nav";
    case CHILD_DLAB_CMD_OPENFILE: return "GetOpenFileNameA";
    case CHILD_DLAB_CMD_SAVEFILE: return "GetSaveFileNameA";
    case CHILD_DLAB_CMD_CHOOSEFONT: return "ChooseFontA";
    default: return "unknown";
    }
}

static uint16_t child_dialog_id_from_hwnd(HWND hwnd)
{
    for (int i = 0; i < CHILD_DLAB_MAX_BUTTONS; ++i)
        if (g_ChildDialogLab.buttons[i] == hwnd) return g_ChildDialogButtons[i].id;
    return 0;
}

static BOOL child_dialog_is_command_button_id(uint16_t id)
{
    for (int i = 0; i < CHILD_DLAB_MAX_BUTTONS; ++i)
        if (g_ChildDialogButtons[i].id == id) return TRUE;
    return FALSE;
}

static BOOL child_dialog_command_is_activation(WPARAM wp)
{
    /* Win32 BUTTON controls send WM_COMMAND for focus transitions too:
       LOWORD=id, HIWORD=BN_SETFOCUS/BN_KILLFOCUS, lParam=button HWND.
       DialogLab commands must fire only for real activation paths:
       BN_CLICKED (0) or menu/accelerator-style code 0.  v170 treated every
       notification as activation, so a physical click generated one modal on
       BN_SETFOCUS and a second modal on BN_CLICKED. */
    return HIWORD(wp) == BN_CLICKED ? TRUE : FALSE;
}

static int child_dialog_probe_index_from_hwnd(HWND hwnd)
{
    if (!hwnd) return -1;
    for (int i = 0; i < CHILD_DLAB_MAX_DIALOGS; ++i) {
        ChildDialogProbe* p = &g_ChildDialogLab.probes[i];
        if (!p->active) continue;
        if (p->hwnd == hwnd || p->ok == hwnd || p->cancel == hwnd || p->text == hwnd) return i;
    }
    return -1;
}

static int child_dialog_probe_button_role(HWND hwnd, int* outIndex)
{
    for (int i = 0; i < CHILD_DLAB_MAX_DIALOGS; ++i) {
        ChildDialogProbe* p = &g_ChildDialogLab.probes[i];
        if (!p->active) continue;
        if (p->ok == hwnd) { if (outIndex) *outIndex = i; return IDOK; }
        if (p->cancel == hwnd) { if (outIndex) *outIndex = i; return IDCANCEL; }
    }
    if (outIndex) *outIndex = -1;
    return 0;
}

static void child_dialog_dump_template(void)
{
    snprintf(g_ChildDialogLab.dump[0], sizeof(g_ChildDialogLab.dump[0]),
             "OOP DialogLab: top HWND=%u child buttons=%u tabstops=%u", (unsigned)g_ChildDialogLab.hwnd,
             (unsigned)CHILD_DLAB_MAX_BUTTONS, (unsigned)CHILD_DLAB_MAX_BUTTONS);
    snprintf(g_ChildDialogLab.dump[1], sizeof(g_ChildDialogLab.dump[1]),
             "v180: DialogLab child-HWND batch create; scoped damage + retained cache.");
    snprintf(g_ChildDialogLab.dump[2], sizeof(g_ChildDialogLab.dump[2]),
             "Modal owner is disabled/enabled through ProcessHost EnableWindow IPC; modeless stays independent.");
    snprintf(g_ChildDialogLab.dump[3], sizeof(g_ChildDialogLab.dump[3]),
             "WS_TABSTOP is set on command and dialog buttons, so tab walk remains circular and never falls through to IDOK.");
}

static void child_dialoglab_render(ChildIpcContext* ipc, UINT reason, const char* status)
{
    if (!ipc || !ipc->shared) return;
    int fallbackW = g_ChildDialogLab.winW > 0 ? g_ChildDialogLab.winW : 920;
    int fallbackH = g_ChildDialogLab.winH > 0 ? g_ChildDialogLab.winH : 320;
    int cw = 0, ch = 0;
    child_hwnd_client_size(g_ChildDialogLab.hwnd, fallbackW, fallbackH, 760, 260, &cw, &ch);
    child_gdi_reset_for_hwnd(ipc, g_ChildDialogLab.hwnd, cw, ch, reason, status ? status : "DialogLab OOP render");
    child_gdi_fill(ipc, 0, 0, cw, ch, CHILD_COLOR(12,14,22));
    child_gdi_rect(ipc, 0, 0, cw, ch, CHILD_COLOR(65,75,105));
    child_gdi_text(ipc, 14, 104, cw - 28, 14, "DialogLab [OOP v180] - child-HWND batch create + backing cache", CHILD_COLOR(190,235,210), MYOS_GDI_TEXT_LEFT);

    char line[320];
    snprintf(line, sizeof(line), "myPID=%u linuxPID=%ld top=%u commands=%u clicks=%u modal=%u modeless=%u open=%u real=%u/%u tabCanary=%u",
             ipc->myPid, (long)getpid(), (unsigned)g_ChildDialogLab.hwnd,
             (unsigned)g_ChildDialogLab.commands, (unsigned)g_ChildDialogLab.clicks,
             (unsigned)g_ChildDialogLab.modalCount, (unsigned)g_ChildDialogLab.modelessCount,
             (unsigned)g_ChildDialogLab.pseudoDialogsOpen, (unsigned)g_ChildDialogLab.realDialogsOpened,
             (unsigned)g_ChildDialogLab.realDialogsClosed, (unsigned)g_ChildDialogLab.tabLoopCanary);
    child_gdi_text_n(ipc, 14, 126, cw - 28, 14, line, sizeof(line), CHILD_COLOR(210,190,255), MYOS_GDI_TEXT_LEFT);
    snprintf(line, sizeof(line), "status: %s", g_ChildDialogLab.status[0] ? g_ChildDialogLab.status : "ready");
    child_gdi_text_n(ipc, 14, 148, cw - 28, 14, line, sizeof(line), CHILD_COLOR(170,210,255), MYOS_GDI_TEXT_LEFT);
    snprintf(line, sizeof(line), "last result: %s   last command=0x%04x (%s)",
             g_ChildDialogLab.lastResult[0] ? g_ChildDialogLab.lastResult : "<none>",
             (unsigned)g_ChildDialogLab.lastCommand, child_dialog_cmd_name(g_ChildDialogLab.lastCommand));
    child_gdi_text_n(ipc, 14, 170, cw - 28, 14, line, sizeof(line), CHILD_COLOR(255,230,170), MYOS_GDI_TEXT_LEFT);
    for (int i = 0; i < 4; ++i)
        if (g_ChildDialogLab.dump[i][0]) child_gdi_text_n(ipc, 14, 194 + i * 18, cw - 28, 14, g_ChildDialogLab.dump[i], sizeof(g_ChildDialogLab.dump[i]), CHILD_COLOR(200,210,225), MYOS_GDI_TEXT_LEFT);

    ipc->shared->child_hwnd_command_count = g_ChildDialogLab.commands;
    ipc->shared->child_hwnd_click_count = g_ChildDialogLab.clicks;
    ipc->shared->child_hwnd_last_msg = reason;
    child_copy_cstr_bounded(ipc->shared->child_hwnd_status, sizeof(ipc->shared->child_hwnd_status), g_ChildDialogLab.status[0] ? g_ChildDialogLab.status : "DialogLab OOP ready");
    ipc->shared->gdi_sequence++;
    ipc->shared->gdi_paint_count++;
}

static void child_dialoglab_render_probe(ChildIpcContext* ipc, int index, UINT reason, const char* status)
{
    if (!ipc || !ipc->shared) return;
    if (index < 0 || index >= CHILD_DLAB_MAX_DIALOGS) return;
    ChildDialogProbe* p = &g_ChildDialogLab.probes[index];
    if (!p->active || !p->hwnd) return;

    int w = p->winW > 0 ? p->winW : 440;
    int h = p->winH > 0 ? p->winH : 190;
    if (!p->winW && (p->command == CHILD_DLAB_CMD_OPENFILE || p->command == CHILD_DLAB_CMD_SAVEFILE || p->command == CHILD_DLAB_CMD_CHOOSEFONT)) {
        w = 500;
        h = 210;
    }
    int cw = 0, ch = 0;
    child_hwnd_client_size(p->hwnd, w, h, 220, 100, &cw, &ch);

    child_gdi_reset_for_hwnd(ipc, p->hwnd, cw, ch, reason, status ? status : "Dialog probe WM_PAINT/GDI");
    child_gdi_fill(ipc, 0, 0, cw, ch, p->modal ? CHILD_COLOR(24,18,30) : CHILD_COLOR(18,23,31));
    child_gdi_rect(ipc, 0, 0, cw, ch, p->modal ? CHILD_COLOR(120,85,150) : CHILD_COLOR(85,115,155));

    char line[220];
    snprintf(line, sizeof(line), "%s", p->title[0] ? p->title : "OOP dialog");
    child_gdi_text_n(ipc, 14, 8, cw - 28, 14, line, sizeof(line), CHILD_COLOR(245,245,255), MYOS_GDI_TEXT_LEFT);
    snprintf(line, sizeof(line), "HWND=%u owner=%u stream=%u; child PID %ld owns this top-level DC",
             (unsigned)p->hwnd, (unsigned)g_ChildDialogLab.hwnd, (unsigned)g_ChildGdiTargetSeq, (long)getpid());
    child_gdi_text_n(ipc, 14, 54, cw - 28, 14, line, sizeof(line), CHILD_COLOR(180,225,255), MYOS_GDI_TEXT_LEFT);
    snprintf(line, sizeof(line), "%s", status && status[0] ? status : "per-HWND retained GDI stream active");
    child_gdi_text_n(ipc, 14, 74, cw - 28, 14, line, sizeof(line), CHILD_COLOR(255,230,165), MYOS_GDI_TEXT_LEFT);
    child_gdi_text(ipc, 14, ch - 44, cw - 28, 14,
                   p->modal ? "Modal: owner disabled, OK/Cancel ends the modal loop." : "Modeless: independent top-level, Close only destroys this dialog.",
                   CHILD_COLOR(205,215,235), MYOS_GDI_TEXT_LEFT);

    ipc->shared->child_hwnd_last_msg = reason;
    ipc->shared->gdi_sequence++;
    ipc->shared->gdi_paint_count++;
}

static void child_dialoglab_set_status(ChildIpcContext* ipc, UINT reason, const char* text)
{
    if (text) child_copy_cstr_bounded(g_ChildDialogLab.status, sizeof(g_ChildDialogLab.status), text);
    child_dialoglab_render(ipc, reason, g_ChildDialogLab.status);
}

static int child_dialoglab_alloc_probe(void)
{
    for (int i = 0; i < CHILD_DLAB_MAX_DIALOGS; ++i)
        if (!g_ChildDialogLab.probes[i].active) return i;
    return -1;
}

static void child_dialoglab_request_owner_enable(HWND owner, BOOL enable)
{
    if (owner) (void)EnableWindow(owner, enable);
}

static void child_dialoglab_close_probe(ChildIpcContext* ipc, int index, uint16_t result, const char* why)
{
    if (index < 0 || index >= CHILD_DLAB_MAX_DIALOGS) return;
    ChildDialogProbe* p = &g_ChildDialogLab.probes[index];
    if (!p->active) return;
    HWND hwnd = p->hwnd;
    HWND text = p->text;
    HWND okBtn = p->ok;
    HWND cancelBtn = p->cancel;
    uint8_t wasModal = p->modal;
    uint16_t cmd = p->command;
    p->result = result;
    p->active = 0;
    p->modal = 0;
    p->hwnd = 0;
    p->text = 0;
    p->ok = 0;
    p->cancel = 0;
    /* v172: retained per-HWND GDI streams must have window lifetime.  When a
       top-level OOP dialog dies, forget its own stream and its child-control
       streams before publishing the owner's exposed repaint. */
    if (hwnd) child_gdi_compact_without_hwnd(ipc, (uint32_t)hwnd);
    if (text) child_gdi_compact_without_hwnd(ipc, (uint32_t)text);
    if (okBtn) child_gdi_compact_without_hwnd(ipc, (uint32_t)okBtn);
    if (cancelBtn) child_gdi_compact_without_hwnd(ipc, (uint32_t)cancelBtn);
    if (g_ChildDialogLab.pseudoDialogsOpen) g_ChildDialogLab.pseudoDialogsOpen--;
    g_ChildDialogLab.realDialogsClosed++;
    g_ChildDialogLab.lastModalResult = result;
    if (wasModal) child_dialoglab_request_owner_enable(g_ChildDialogLab.hwnd, TRUE);
    if (g_ChildDialogLab.hwnd) InvalidateRect(g_ChildDialogLab.hwnd, NULL, TRUE);
    snprintf(g_ChildDialogLab.lastResult, sizeof(g_ChildDialogLab.lastResult), "%s result=%u for %s", wasModal ? "modal" : "modeless", (unsigned)result, child_dialog_cmd_name(cmd));
    snprintf(g_ChildDialogLab.status, sizeof(g_ChildDialogLab.status), "%s closed via %s", p->title[0] ? p->title : "OOP dialog", why ? why : "command");
    if (hwnd) (void)DestroyWindow(hwnd);
    /* v173.4: Re-rendering the owner here is semantically correct: the
       DialogLab body shows the new lastResult/status immediately.  This must
       stay safe because child_dialoglab_render() no longer reads the
       process-global shared->gui_w/gui_h polluted by the dialog CreateWindowExA. */
    child_dialoglab_render(ipc, WM_COMMAND, g_ChildDialogLab.status);
}

static HWND child_dialoglab_open_probe(ChildIpcContext* ipc, uint16_t command, BOOL modal)
{
    int index = child_dialoglab_alloc_probe();
    if (index < 0) {
        snprintf(g_ChildDialogLab.status, sizeof(g_ChildDialogLab.status), "No free OOP dialog probe slots");
        return 0;
    }
    ChildDialogProbe* p = &g_ChildDialogLab.probes[index];
    memset(p, 0, sizeof(*p));
    p->command = command;
    p->modal = modal ? 1u : 0u;
    p->active = 1u;
    snprintf(p->title, sizeof(p->title), "%s%s", child_dialog_cmd_name(command), modal ? " [modal OOP]" : " [modeless OOP]");

    int x = 320 + index * 22;
    int y = 190 + index * 18;
    int w = 440;
    int h = 190;
    if (command == CHILD_DLAB_CMD_OPENFILE || command == CHILD_DLAB_CMD_SAVEFILE || command == CHILD_DLAB_CMD_CHOOSEFONT) { w = 500; h = 210; }
    p->winW = w;
    p->winH = h;
    if (modal) child_dialoglab_request_owner_enable(g_ChildDialogLab.hwnd, FALSE);
    HWND dlg = CreateWindowExA(0, "myOS.OOPDialogLab.Dialog", p->title, WS_POPUP | WS_VISIBLE, x, y, w, h, modal ? g_ChildDialogLab.hwnd : 0, NULL, NULL, NULL);
    p->hwnd = dlg;
    if (!dlg) {
        p->active = 0;
        if (modal) child_dialoglab_request_owner_enable(g_ChildDialogLab.hwnd, TRUE);
        snprintf(g_ChildDialogLab.status, sizeof(g_ChildDialogLab.status), "CreateWindowExA failed for %s", p->title);
        return 0;
    }

    char text[160];
    snprintf(text, sizeof(text), "%s lives in child PID %ld; parent only brokers HWNDs. Tab must wrap between these buttons.", child_dialog_cmd_name(command), (long)getpid());
    ChildCreateWindowExBatchItem batch[3];
    HWND madeHwnds[3];
    memset(batch, 0, sizeof(batch));
    memset(madeHwnds, 0, sizeof(madeHwnds));
    UINT n = 0;
    batch[n].class_name = "STATIC";
    batch[n].title = text;
    batch[n].style = WS_CHILD | WS_VISIBLE;
    batch[n].x = 18; batch[n].y = 24; batch[n].w = w - 38; batch[n].h = 38;
    batch[n].parent = dlg;
    batch[n].menu = (void*)(uintptr_t)(CHILD_DLAB_ID_BASE + index);
    n++;
    if (modal) {
        batch[n].class_name = "BUTTON";
        batch[n].title = "OK";
        batch[n].style = WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_GROUP | BS_DEFPUSHBUTTON;
        batch[n].x = w - 178; batch[n].y = h - 76; batch[n].w = 72; batch[n].h = 26;
        batch[n].parent = dlg;
        batch[n].menu = (void*)(uintptr_t)(CHILD_DLAB_ID_OK_BASE + index);
        n++;
        batch[n].class_name = "BUTTON";
        batch[n].title = "Cancel";
        batch[n].style = WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON;
        batch[n].x = w - 96; batch[n].y = h - 76; batch[n].w = 78; batch[n].h = 26;
        batch[n].parent = dlg;
        batch[n].menu = (void*)(uintptr_t)(CHILD_DLAB_ID_CAN_BASE + index);
        n++;
    } else {
        batch[n].class_name = "BUTTON";
        batch[n].title = "Close";
        batch[n].style = WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_GROUP | BS_DEFPUSHBUTTON;
        batch[n].x = w - 106; batch[n].y = h - 76; batch[n].w = 88; batch[n].h = 26;
        batch[n].parent = dlg;
        batch[n].menu = (void*)(uintptr_t)(CHILD_DLAB_ID_CLOSE_BASE + index);
        n++;
    }
    UINT made = CreateChildWindowsBatchA(ipc, batch, madeHwnds, n, modal ? "modal dialog controls" : "modeless dialog controls");
    p->text = madeHwnds[0];
    p->ok = madeHwnds[1];
    p->cancel = modal ? madeHwnds[2] : 0;
    if (made != n) {
        if (!p->text) p->text = CreateWindowExA(0, "STATIC", text, WS_CHILD | WS_VISIBLE, 18, 24, w - 38, 38, dlg, (void*)(uintptr_t)(CHILD_DLAB_ID_BASE + index), NULL, NULL);
        if (modal) {
            if (!p->ok) p->ok = CreateWindowExA(0, "BUTTON", "OK", WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_GROUP | BS_DEFPUSHBUTTON, w - 178, h - 76, 72, 26, dlg, (void*)(uintptr_t)(CHILD_DLAB_ID_OK_BASE + index), NULL, NULL);
            if (!p->cancel) p->cancel = CreateWindowExA(0, "BUTTON", "Cancel", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, w - 96, h - 76, 78, 26, dlg, (void*)(uintptr_t)(CHILD_DLAB_ID_CAN_BASE + index), NULL, NULL);
        } else {
            if (!p->ok) p->ok = CreateWindowExA(0, "BUTTON", "Close", WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_GROUP | BS_DEFPUSHBUTTON, w - 106, h - 76, 88, 26, dlg, (void*)(uintptr_t)(CHILD_DLAB_ID_CLOSE_BASE + index), NULL, NULL);
        }
    }
    g_ChildDialogLab.pseudoDialogsOpen++;
    g_ChildDialogLab.realDialogsOpened++;
    snprintf(g_ChildDialogLab.lastResult, sizeof(g_ChildDialogLab.lastResult), "%s HWND=%u", modal ? "modal opened" : "modeless opened", (unsigned)dlg);
    snprintf(g_ChildDialogLab.status, sizeof(g_ChildDialogLab.status), "%s opened as real OOP HWND=%u%s", p->title, (unsigned)dlg, modal ? " owner disabled" : "");
    child_dialoglab_render_probe(ipc, index, WM_PAINT, "initial per-HWND dialog paint");
    child_dialoglab_render(ipc, WM_COMMAND, g_ChildDialogLab.status);
    return dlg;
}

static uint16_t child_dialoglab_modal_loop(ChildIpcContext* ipc, HWND dlg)
{
    int index = child_dialog_probe_index_from_hwnd(dlg);
    if (index < 0) return IDCANCEL;
    uint32_t spins = 0;
    while (ipc && !ipc->close_seen) {
        index = child_dialog_probe_index_from_hwnd(dlg);
        if (index < 0 || !g_ChildDialogLab.probes[index].active) break;
        MSG msg;
        if (GetMessageA(&msg, 0, 0, 0)) {
            (void)DispatchMessageA(&msg);
        }
        if ((spins++ % 25u) == 0u) child_shared_update(ipc, "dialoglab-modal-loop", 0, NULL, 0);
    }
    index = child_dialog_probe_index_from_hwnd(dlg);
    return index >= 0 ? g_ChildDialogLab.probes[index].result : (g_ChildDialogLab.lastModalResult ? g_ChildDialogLab.lastModalResult : IDOK);
}

static void child_dialoglab_command(ChildIpcContext* ipc, uint16_t id)
{
    g_ChildDialogLab.commands++;
    g_ChildDialogLab.lastCommand = id;
    switch (id) {
    case CHILD_DLAB_CMD_MODAL: {
        g_ChildDialogLab.modalCount++;
        HWND dlg = child_dialoglab_open_probe(ipc, id, TRUE);
        uint16_t r = dlg ? child_dialoglab_modal_loop(ipc, dlg) : IDCANCEL;
        snprintf(g_ChildDialogLab.lastResult, sizeof(g_ChildDialogLab.lastResult), "DialogBoxParam-style modal returned %u", (unsigned)r);
        snprintf(g_ChildDialogLab.status, sizeof(g_ChildDialogLab.status), "OOP modal loop returned result=%u; owner re-enabled", (unsigned)r);
        break;
    }
    case CHILD_DLAB_CMD_MODELESS:
        g_ChildDialogLab.modelessCount++;
        (void)child_dialoglab_open_probe(ipc, id, FALSE);
        break;
    case CHILD_DLAB_CMD_DUMP:
        child_dialog_dump_template();
        snprintf(g_ChildDialogLab.status, sizeof(g_ChildDialogLab.status), "Dumped OOP bridge + real dialog HWND canaries");
        break;
    case CHILD_DLAB_CMD_CONTROLS:
    case CHILD_DLAB_CMD_BUTTONS:
    case CHILD_DLAB_CMD_TEXT:
    case CHILD_DLAB_CMD_KEYBOARD:
    case CHILD_DLAB_CMD_OPENFILE:
    case CHILD_DLAB_CMD_SAVEFILE:
    case CHILD_DLAB_CMD_CHOOSEFONT:
        if (id == CHILD_DLAB_CMD_KEYBOARD) g_ChildDialogLab.tabLoopCanary++;
        if (id == CHILD_DLAB_CMD_OPENFILE || id == CHILD_DLAB_CMD_SAVEFILE || id == CHILD_DLAB_CMD_CHOOSEFONT)
            snprintf(g_ChildDialogLab.status, sizeof(g_ChildDialogLab.status), "%s OOP placeholder opened; full COMDLG parser bridge remains classic", child_dialog_cmd_name(id));
        (void)child_dialoglab_open_probe(ipc, id, FALSE);
        break;
    case CHILD_DLAB_CMD_SCROLLSTD:
        snprintf(g_ChildDialogLab.status, sizeof(g_ChildDialogLab.status), "Std scrollbar probe requested from OOP DialogLab");
        break;
    case CHILD_DLAB_CMD_MENU:
        snprintf(g_ChildDialogLab.status, sizeof(g_ChildDialogLab.status), "Menu APIs probe requested from OOP DialogLab");
        break;
    case CHILD_DLAB_CMD_DUMPNAV:
        g_ChildDialogLab.navDumps++;
        snprintf(g_ChildDialogLab.status, sizeof(g_ChildDialogLab.status), "Dialog nav dump #%u: %u command tabstops + real dialog buttons are circular", (unsigned)g_ChildDialogLab.navDumps, (unsigned)CHILD_DLAB_MAX_BUTTONS);
        break;
    default:
        snprintf(g_ChildDialogLab.status, sizeof(g_ChildDialogLab.status), "Unknown DialogLab command id=0x%04x", id);
        break;
    }
    child_dialoglab_render(ipc, WM_COMMAND, g_ChildDialogLab.status);
}

static LRESULT child_dialoglab_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    ChildIpcContext* ipc = g_GuiIpcRuntime;
    if (msg == WM_CREATE) {
        if (!g_ChildDialogLab.hwnd) {
            memset(&g_ChildDialogLab, 0, sizeof(g_ChildDialogLab));
            g_ChildDialogLab.hwnd = hwnd;
            if (ipc && ipc->shared) {
                g_ChildDialogLab.winW = (int)ipc->shared->gui_w;
                g_ChildDialogLab.winH = (int)ipc->shared->gui_h;
            }
            if (g_ChildDialogLab.winW < 760) g_ChildDialogLab.winW = 920;
            if (g_ChildDialogLab.winH < 300) g_ChildDialogLab.winH = 320;
            child_dialog_dump_template();
            snprintf(g_ChildDialogLab.lastResult, sizeof(g_ChildDialogLab.lastResult), "IDCANCEL baseline");
            snprintf(g_ChildDialogLab.status, sizeof(g_ChildDialogLab.status), "DialogLab OOP ready: command buttons + real dialog HWND bridge");
            child_dialoglab_render(ipc, msg, g_ChildDialogLab.status);
        }
        return 0;
    }
    if (msg == WM_SIZE && hwnd == g_ChildDialogLab.hwnd) {
        /* v173.4: WM_SIZE is the compositor's authoritative client-size
           notification (LOWORD/HIWORD of lParam, MSDN-style).  The DialogLab
           owner must update its per-HWND cached frame size before repainting;
           otherwise resizing the shell frame leaves the retained OOP-GDI stream
           at the previous dimensions until some later repaint happens to heal it.
           Do not read process-global shared->gui_w/gui_h here: modal dialog
           CreateWindowExA calls legitimately overwrite that slot. */
        int cw = (int)(uint16_t)((uint32_t)lp & 0xffffu);
        int ch = (int)(uint16_t)(((uint32_t)lp >> 16) & 0xffffu);
        if (cw > 0) g_ChildDialogLab.winW = cw + 2;
        if (ch > 0) g_ChildDialogLab.winH = ch + 25;
        child_dialoglab_render(ipc, msg, g_ChildDialogLab.status);
        return 0;
    }
    if (msg == WM_SIZE) {
        int di = child_dialog_probe_index_from_hwnd(hwnd);
        if (di >= 0 && g_ChildDialogLab.probes[di].hwnd == hwnd) {
            int cw = (int)(uint16_t)((uint32_t)lp & 0xffffu);
            int ch = (int)(uint16_t)(((uint32_t)lp >> 16) & 0xffffu);
            if (cw > 0) g_ChildDialogLab.probes[di].winW = cw + 2;
            if (ch > 0) g_ChildDialogLab.probes[di].winH = ch + 25;
            child_dialoglab_render_probe(ipc, di, msg, g_ChildDialogLab.status);
        }
        return 0;
    }
    if (msg == WM_PAINT || msg == WM_WINDOWPOSCHANGED || msg == WM_ENABLE) {
        int di = child_dialog_probe_index_from_hwnd(hwnd);
        if (di >= 0 && g_ChildDialogLab.probes[di].hwnd == hwnd)
            child_dialoglab_render_probe(ipc, di, msg, g_ChildDialogLab.status);
        else if (hwnd == g_ChildDialogLab.hwnd)
            child_dialoglab_render(ipc, msg, g_ChildDialogLab.status);
        return 0;
    }
    if (msg == WM_LBUTTONUP) {
        uint16_t id = child_dialog_id_from_hwnd(hwnd);
        if (id) {
            g_ChildDialogLab.clicks++;
            PostMessageA(g_ChildDialogLab.hwnd, WM_COMMAND, MAKEWPARAM(id, BN_CLICKED), (LPARAM)hwnd);
            snprintf(g_ChildDialogLab.status, sizeof(g_ChildDialogLab.status), "child command button up id=0x%04x -> WM_COMMAND", id);
            child_dialoglab_render(ipc, msg, g_ChildDialogLab.status);
            return 0;
        }
        int di = -1;
        int role = child_dialog_probe_button_role(hwnd, &di);
        if (role) {
            g_ChildDialogLab.clicks++;
            child_dialoglab_close_probe(ipc, di, (uint16_t)role, role == IDOK ? "OK" : (role == IDCANCEL ? "Cancel" : "Close"));
            return 0;
        }
    }
    if (msg == WM_COMMAND) {
        uint16_t id = LOWORD(wp);
        if (!child_dialog_command_is_activation(wp)) {
            snprintf(g_ChildDialogLab.status, sizeof(g_ChildDialogLab.status),
                     "ignored WM_COMMAND notify id=0x%04x code=%u; waiting for BN_CLICKED/code0",
                     (unsigned)id, (unsigned)HIWORD(wp));
            if (hwnd == g_ChildDialogLab.hwnd)
                child_dialoglab_render(ipc, msg, g_ChildDialogLab.status);
            return 0;
        }
        if (id >= CHILD_DLAB_ID_OK_BASE && id < CHILD_DLAB_ID_OK_BASE + CHILD_DLAB_MAX_DIALOGS) {
            child_dialoglab_close_probe(ipc, (int)(id - CHILD_DLAB_ID_OK_BASE), IDOK, "OK/WM_COMMAND");
            return 0;
        }
        if (id >= CHILD_DLAB_ID_CAN_BASE && id < CHILD_DLAB_ID_CAN_BASE + CHILD_DLAB_MAX_DIALOGS) {
            child_dialoglab_close_probe(ipc, (int)(id - CHILD_DLAB_ID_CAN_BASE), IDCANCEL, "Cancel/WM_COMMAND");
            return 0;
        }
        if (id >= CHILD_DLAB_ID_CLOSE_BASE && id < CHILD_DLAB_ID_CLOSE_BASE + CHILD_DLAB_MAX_DIALOGS) {
            child_dialoglab_close_probe(ipc, (int)(id - CHILD_DLAB_ID_CLOSE_BASE), IDOK, "Close/WM_COMMAND");
            return 0;
        }
        if (child_dialog_is_command_button_id(id)) {
            child_dialoglab_command(ipc, id);
            return 0;
        }
        snprintf(g_ChildDialogLab.status, sizeof(g_ChildDialogLab.status), "ignored unknown WM_COMMAND id=0x%04x", (unsigned)id);
        if (hwnd == g_ChildDialogLab.hwnd) child_dialoglab_render(ipc, msg, g_ChildDialogLab.status);
        return 0;
    }
    if (msg == WM_KEYDOWN && (int)wp == KEY_TAB) {
        g_ChildDialogLab.tabLoopCanary++;
        child_dialoglab_set_status(ipc, msg, "WM_KEYDOWN TAB reached child fallback; expected desktop IsDialogMessage to consume/wrap");
        return 0;
    }
    if (msg == WM_KEYDOWN && ((int)wp == KEY_ENTER || (int)wp == KEY_KPENTER)) {
        int di = child_dialog_probe_index_from_hwnd(hwnd);
        if (di >= 0) { child_dialoglab_close_probe(ipc, di, IDOK, "Enter/OK"); return 0; }
    }
    if (msg == WM_KEYDOWN && (int)wp == KEY_ESC) {
        int di = child_dialog_probe_index_from_hwnd(hwnd);
        if (di >= 0) { child_dialoglab_close_probe(ipc, di, IDCANCEL, "Escape/Cancel"); return 0; }
    }
    if (msg == WM_CLOSE) {
        int di = child_dialog_probe_index_from_hwnd(hwnd);
        if (di >= 0) {
            child_dialoglab_close_probe(ipc, di, IDCANCEL, "WM_CLOSE");
            return 0;
        }
        if (hwnd == g_ChildDialogLab.hwnd) {
            if (ipc) ipc->close_seen = 1;
            for (int i = 0; i < CHILD_DLAB_MAX_DIALOGS; ++i)
                if (g_ChildDialogLab.probes[i].active) child_dialoglab_close_probe(ipc, i, IDCANCEL, "owner WM_CLOSE");
            child_dialoglab_set_status(ipc, msg, "DialogLab OOP WM_CLOSE");
        }
        return 0;
    }
    return 0;
}

static int child_dialoglab_main(int argc, char** argv, ChildIpcContext* ipc)
{
    const char* title = "DialogLab [OOP v180]";
    int x = 260, y = 140, w = 920, h = 320;
    if (argc > 0 && argv && argv[0] && argv[0][0]) title = argv[0];
    if (argc > 1 && argv[1]) x = atoi(argv[1]);
    if (argc > 2 && argv[2]) y = atoi(argv[2]);
    if (argc > 3 && argv[3]) w = atoi(argv[3]);
    if (argc > 4 && argv[4]) h = atoi(argv[4]);
    if (w < 760) w = 760;
    if (h < 300) h = 300;

    child_shared_update(ipc, "dialoglab-oop-runtime-start", argc, argv, 0);
    MyGuiIpcRuntimeAttach(ipc);
    WNDCLASSEXA wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = child_dialoglab_wndproc;
    wc.lpszClassName = "myOS.OOPDialogLab";
    ATOM atom = RegisterClassExA(&wc);
    HWND hwnd = atom ? CreateWindowExA(0, wc.lpszClassName, title, 0, x, y, w, h, 0, NULL, NULL, NULL) : 0;
    if (hwnd) {
        child_dialoglab_wndproc(hwnd, WM_CREATE, 0, 0);
        g_ChildDialogLab.winW = w;
        g_ChildDialogLab.winH = h;
        ChildCreateWindowExBatchItem batch[CHILD_DLAB_MAX_BUTTONS];
        memset(batch, 0, sizeof(batch));
        for (int i = 0; i < CHILD_DLAB_MAX_BUTTONS; ++i) {
            const ChildDialogButtonDef* b = &g_ChildDialogButtons[i];
            DWORD style = WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON;
            if (i == 0) style |= WS_GROUP;
            if (b->id == CHILD_DLAB_CMD_DUMP) style |= BS_DEFPUSHBUTTON;
            batch[i].ex_style = 0;
            batch[i].class_name = "BUTTON";
            batch[i].title = b->text;
            batch[i].style = style;
            batch[i].x = b->x;
            batch[i].y = b->y;
            batch[i].w = b->w;
            batch[i].h = b->h;
            batch[i].parent = hwnd;
            batch[i].menu = (void*)(uintptr_t)b->id;
        }
        UINT made = CreateChildWindowsBatchA(ipc, batch, g_ChildDialogLab.buttons, CHILD_DLAB_MAX_BUTTONS, "DialogLab command buttons");
        if (made != CHILD_DLAB_MAX_BUTTONS) {
            for (int i = 0; i < CHILD_DLAB_MAX_BUTTONS; ++i) {
                if (g_ChildDialogLab.buttons[i]) continue;
                const ChildDialogButtonDef* b = &g_ChildDialogButtons[i];
                DWORD style = WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON;
                if (i == 0) style |= WS_GROUP;
                if (b->id == CHILD_DLAB_CMD_DUMP) style |= BS_DEFPUSHBUTTON;
                g_ChildDialogLab.buttons[i] = CreateWindowExA(0, "BUTTON", b->text, style, b->x, b->y, b->w, b->h, hwnd, (void*)(uintptr_t)b->id, NULL, NULL);
            }
        }
        child_dialoglab_render(ipc, WM_PAINT, made == CHILD_DLAB_MAX_BUTTONS ? "DialogLab OOP child command HWND batch requested/acked" : "DialogLab OOP child command HWND batch fallback path");
    }
    child_gui_initial_ready(ipc, hwnd, "dialoglab child command HWND batch complete; initial OOP visual ready");
    child_ipc_send(ipc, MYOS_IPC_OP_PING, (uint32_t)hwnd, "v180 dialoglab oop started");
    printf("[v180 child pid=%ld] OOP dialoglab top=%u buttons=%u\n", (long)getpid(), (unsigned)hwnd, (unsigned)CHILD_DLAB_MAX_BUTTONS);
    fflush(stdout);
    uint32_t heartbeat = 0;
    while (hwnd && ipc && !ipc->close_seen) {
        MSG msg;
        if (GetMessageA(&msg, 0, 0, 0)) {
            if (!DispatchMessageA(&msg)) break;
        }
        child_shared_update(ipc, "dialoglab-oop-message-loop", argc, argv, 0);
        if ((heartbeat++ % 30u) == 0u) child_ipc_send(ipc, MYOS_IPC_OP_PING, heartbeat, "v180 dialoglab heartbeat");
    }
    child_dialoglab_render(ipc, WM_CLOSE, "dialoglab exiting");
    child_shared_update(ipc, ipc->close_seen ? "dialoglab-close-seen" : "dialoglab-exiting", argc, argv, 74);
    child_ipc_send(ipc, MYOS_IPC_OP_EXIT, 74, ipc->close_seen ? "dialoglab WM_CLOSE exit report" : "dialoglab exit report");
    return 74;
}


static int child_gui_main(int argc, char** argv, ChildIpcContext* ipc)
{
    const char* title = argc > 0 && argv && argv[0] ? argv[0] : "myOS IPC GUI Child";
    int x = argc > 1 && argv[1] ? atoi(argv[1]) : 180;
    int y = argc > 2 && argv[2] ? atoi(argv[2]) : 140;
    int w = argc > 3 && argv[3] ? atoi(argv[3]) : 360;
    int h = argc > 4 && argv[4] ? atoi(argv[4]) : 180;
    if (w < 180) w = 180;
    if (h < 100) h = 100;

    child_shared_update(ipc, "gui-runtime-start", argc, argv, 0);
    MyGuiIpcRuntimeAttach(ipc);

    WNDCLASSEXA wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpszClassName = "myOS.IPCProxyWindow";
    ATOM atom = RegisterClassExA(&wc);
    HWND hwnd = atom ? CreateWindowExA(0, wc.lpszClassName, title, 0, x, y, w, h, 0, NULL, NULL, NULL) : 0;

    char ackText[96];
    snprintf(ackText, sizeof(ackText), "v88 runtime hwnd=%u atom=%u", (unsigned)hwnd, (unsigned)atom);
    child_shared_update(ipc, hwnd ? "runtime-window-created" : "runtime-window-timeout", argc, argv, 0);
    child_gui_initial_ready(ipc, hwnd, "generic GUI child CreateWindowExA complete; initial OOP visual ready");
    child_ipc_send(ipc, MYOS_IPC_OP_PING, (uint32_t)hwnd, ackText);
    printf("[v169 child pid=%ld] GUI runtime RegisterClassExA/CreateWindowExA title='%s' hwnd=%u\n", (long)getpid(), title, (unsigned)hwnd);
    fflush(stdout);

    if (hwnd) PostMessageA(hwnd, WM_USER + 0x61u, 0x6100u, 0x0061u);

    /* v61.2: this window is a real long-lived GUI child now.
       v61/v61.1 used a fixed 240-iteration demo loop. That made the proxy
       destroy itself after a short while; dragging the window accelerated the
       counter because WM_WINDOWPOSCHANGED messages arrived continuously.
       Keep the child alive until WM_CLOSE/DestroyWindow is delivered. */
    uint32_t heartbeat = 0;
    while (!ipc->close_seen) {
        MSG msg;
        if (GetMessageA(&msg, 0, 0, 0)) {
            if (!DispatchMessageA(&msg)) break;
        }
        child_shared_update(ipc, "runtime-message-loop", argc, argv, 0);
        if ((heartbeat++ % 20u) == 0u)
            child_ipc_send(ipc, MYOS_IPC_OP_PING, heartbeat, "gui runtime heartbeat");
    }

    child_shared_update(ipc, ipc->close_seen ? "gui-runtime-close-seen" : "gui-runtime-exiting", argc, argv, 61);
    child_ipc_send(ipc, MYOS_IPC_OP_EXIT, 61, ipc->close_seen ? "gui runtime WM_CLOSE exit report" : "gui runtime exit report");
    return 61;
}



/* --- minimal Xlib/XTest surface (no dev headers on the target) --- */
#define BR_ZPixmap        2
#define BR_AllPlanes      (~0UL)
typedef struct { int width, height; int xoffset; int format; char* data;
    int byte_order; int bitmap_unit, bitmap_bit_order, bitmap_pad; int depth;
    int bytes_per_line; int bits_per_pixel; unsigned long red_mask, green_mask, blue_mask;
    char _tail[256]; } BridgeXImage; /* prefix matches Xlib _XImage; tail padded */

typedef void* (*BrPfnXOpenDisplay)(const char*);
typedef int   (*BrPfnXCloseDisplay)(void*);
typedef unsigned long (*BrPfnXRootWindow)(void*, int);
typedef int   (*BrPfnXDefaultScreen)(void*);
typedef BridgeXImage* (*BrPfnXGetImage)(void*, unsigned long, int, int, unsigned, unsigned, unsigned long, int);
typedef int   (*BrPfnXFree)(void*);
typedef int   (*BrPfnXSync)(void*, int);
typedef int   (*BrPfnXFlush)(void*);
typedef int   (*BrPfnXTestFakeKeyEvent)(void*, unsigned int, int, unsigned long);
typedef int   (*BrPfnXTestFakeButtonEvent)(void*, unsigned int, int, unsigned long);
typedef int   (*BrPfnXTestFakeMotionEvent)(void*, int, int, int, unsigned long);
typedef int   (*BrPfnXQueryTree)(void*, unsigned long, unsigned long*, unsigned long*, unsigned long**, unsigned int*);
typedef int   (*BrPfnXGetGeometry)(void*, unsigned long, unsigned long*, int*, int*, unsigned*, unsigned*, unsigned*, unsigned*);
typedef int   (*BrPfnXMoveResizeWindow)(void*, unsigned long, int, int, unsigned, unsigned);
typedef int   (*BrPfnXPending)(void*);
typedef int   (*BrPfnXNextEvent)(void*, void*);
typedef int   (*BrPfnXDamageQueryExtension)(void*, int*, int*);
typedef unsigned long (*BrPfnXDamageCreate)(void*, unsigned long, int);
typedef void  (*BrPfnXDamageSubtract)(void*, unsigned long, unsigned long, unsigned long);
#define BR_XDAMAGE_REPORT_NONEMPTY 4
/* clipboard (X selection) */
typedef unsigned long (*BrPfnXInternAtom)(void*, const char*, int);
typedef unsigned long (*BrPfnXCreateSimpleWindow)(void*, unsigned long, int, int, unsigned, unsigned, unsigned, unsigned long, unsigned long);
typedef int   (*BrPfnXConvertSelection)(void*, unsigned long, unsigned long, unsigned long, unsigned long, unsigned long);
typedef int   (*BrPfnXGetWindowProperty)(void*, unsigned long, unsigned long, long, long, int, unsigned long, unsigned long*, int*, unsigned long*, unsigned long*, unsigned char**);
typedef int   (*BrPfnXDeleteProperty)(void*, unsigned long, unsigned long);
typedef int   (*BrPfnXFixesQueryExtension)(void*, int*, int*);
typedef void  (*BrPfnXFixesSelectSelectionInput)(void*, unsigned long, unsigned long, unsigned long);
typedef int   (*BrPfnXSetSelectionOwner)(void*, unsigned long, unsigned long, unsigned long);
typedef unsigned long (*BrPfnXGetSelectionOwner)(void*, unsigned long);
typedef int   (*BrPfnXChangeProperty)(void*, unsigned long, unsigned long, unsigned long, int, int, const unsigned char*, int);
typedef int   (*BrPfnXSendEvent)(void*, unsigned long, int, long, void*);
#define BR_SELECTION_NOTIFY  31
#define BR_SELECTION_REQUEST 30
#define BR_XFIXES_SET_SEL_OWNER_MASK 1
#define BR_XA_ATOM 4
#define BR_PROP_REPLACE 0

/* X keycodes for the left modifiers (evdev keycode + 8). */
#define BR_XK_LCTRL  37   /* evdev 29 */
#define BR_XK_LSHIFT 50   /* evdev 42 */
#define BR_XK_LALT   64   /* evdev 56 */
/* WM_KEYDOWN lParam modifier bits (mirror of MYOS_KEYSTATE_*). */
#define BR_LP_SHIFT  0x02000000u
#define BR_LP_CTRL   0x04000000u
#define BR_LP_ALT    0x20000000u
/* MyOS window chrome insets (TITLEBAR_H=24, RESIZE_GRIP=6). */
#define BR_CHROME_W  12
#define BR_CHROME_H  30
#define BR_MAX_W     1920
#define BR_MAX_H     1080

typedef struct XBridge {
    void* libX11;
    void* libXtst;
    void* dpy;
    int screen;
    unsigned long root;
    unsigned long appWin;      /* the KeePassXC toplevel we scrape/resize (0 = not found) */
    int width, height;         /* current scrape/surface size */
    int pendW, pendH;          /* pending resize target from WM_SIZE (0 = none) */
    pid_t xvfbPid;
    pid_t appPid;
    HWND hwnd;
    int closing;
    ChildIpcContext* ipc;
    BrPfnXGetImage XGetImage;
    BrPfnXFree XFree;
    BrPfnXSync XSync;
    BrPfnXFlush XFlush;
    BrPfnXTestFakeKeyEvent FakeKey;
    BrPfnXTestFakeButtonEvent FakeButton;
    BrPfnXTestFakeMotionEvent FakeMotion;
    BrPfnXQueryTree XQueryTree;
    BrPfnXGetGeometry XGetGeometry;
    BrPfnXMoveResizeWindow XMoveResizeWindow;
    void* libXdamage;
    BrPfnXPending XPending;
    BrPfnXNextEvent XNextEvent;
    BrPfnXDamageCreate XDamageCreate;
    BrPfnXDamageSubtract XDamageSubtract;
    unsigned long damage;      /* XDamage handle on the root */
    int damageEventBase;
    int dirty;                 /* set by damage events (hint only) */
    int forceFull;             /* first frame / after resize -> force upload */
    uint64_t lastHash;         /* content hash of the last uploaded frame */
    int haveHash;
    /* clipboard bridge (X CLIPBOARD -> MyOS) */
    void* libXfixes;
    unsigned long clipWin;
    unsigned long atomClipboard, atomUtf8, atomProp, atomTargets, atomString;
    int xfixesEventBase;
    char lastClip[192];    /* last X->MyOS text (also what we own for MyOS->X) */
    char myosClip[192];    /* text we serve to X on paste (MyOS->X) */
    BrPfnXInternAtom XInternAtom;
    BrPfnXConvertSelection XConvertSelection;
    BrPfnXGetWindowProperty XGetWindowProperty;
    BrPfnXDeleteProperty XDeleteProperty;
    BrPfnXSetSelectionOwner XSetSelectionOwner;
    BrPfnXGetSelectionOwner XGetSelectionOwner;
    BrPfnXChangeProperty XChangeProperty;
    BrPfnXSendEvent XSendEvent;
} XBridge;

static XBridge g_XBridge;

static void xbridge_log(const char* line)
{
    fprintf(stderr, "[XBRIDGE] %s\n", line ? line : "");
    fflush(stderr);
    FILE* f = fopen("/tmp/myos_xbridge.log", "a");
    if (f) { fprintf(f, "pid=%ld %s\n", (long)getpid(), line ? line : ""); fclose(f); }
}

/* Xlib's default error handler calls exit() on any protocol error; a resize race
   (XGetImage on a window the server has not resized yet -> BadMatch) would kill
   the bridge.  Swallow all X errors instead. */
static int xbridge_x_error_handler(void* dpy, void* ev) { (void)dpy; (void)ev; return 0; }

/* One scrape: XGetImage(root) -> memcpy into the SHM redirect pixels -> bump the
   seqlock so the compositor re-uploads.  X ZPixmap 32bpp is B,G,R,X in memory,
   which is exactly MyOS XRGB8888. */
static void xbridge_scrape_frame(ChildIpcContext* ipc)
{
    XBridge* b = &g_XBridge;
    if (!b->dpy || !b->XGetImage || !g_ChildRedirect.hdr || !g_ChildRedirect.gbmMap) return;
    /* Scrape the ROOT (top-left width x height): the KeePassXC window is moved to
       0,0 to fill it, and menus/tooltips/popups are separate override-redirect
       windows on the root -- scraping the root catches them; scraping only the
       toplevel would miss every dropdown menu. */
    int W = b->width, H = b->height;
    BridgeXImage* img = b->XGetImage(b->dpy, b->root, 0, 0, (unsigned)W, (unsigned)H, BR_AllPlanes, BR_ZPixmap);
    if (!img) return;
    if (img->data && img->bits_per_pixel >= 24) {
        MySurfaceHeader* h = g_ChildRedirect.hdr;
        uint32_t dstStride = (uint32_t)W * 4u;                 /* tight for this size */
        int copyH = H < img->height ? H : img->height;
        uint32_t rowBytes = dstStride < (uint32_t)img->bytes_per_line ? dstStride : (uint32_t)img->bytes_per_line;
        uint8_t* dstBase = (uint8_t*)g_ChildRedirect.gbmMap;
        const uint8_t* srcBase = (const uint8_t*)img->data;
        int full = b->forceFull || (int)g_ChildRedirect.width != W || (int)g_ChildRedirect.height != H;

        /* Row-diff the framebuffer against the last frame already in the SHM so we
           can (a) skip the upload entirely when nothing changed and (b) tell the
           compositor the exact dirty row span -> partial glTexSubImage2D instead
           of re-uploading the whole texture (this is what made menus/resize slow).
           XGetImage(root) still reads the whole framebuffer, so popups/menus are
           always captured. */
        int minY = full ? 0 : copyH, maxY = full ? copyH : 0;
        if (!full) {
            for (int y = 0; y < copyH; ++y) {
                const uint8_t* s = srcBase + (size_t)y * (size_t)img->bytes_per_line;
                uint8_t* d = dstBase + (size_t)y * dstStride;
                if (memcmp(d, s, rowBytes) != 0) { if (y < minY) minY = y; if (y + 1 > maxY) maxY = y + 1; }
            }
            if (minY >= maxY) {           /* nothing changed */
                if (img->data) b->XFree(img->data);
                b->XFree(img);
                return;
            }
        }

        h->seqBegin = h->seqEnd + 1u;                          /* odd: update in progress */
        /* dims + pixels update together under this seqlock */
        g_ChildRedirect.width = (uint32_t)W; g_ChildRedirect.height = (uint32_t)H; g_ChildRedirect.stride = dstStride;
        h->width = (uint32_t)W; h->height = (uint32_t)H; h->stride = dstStride;
        for (int y = minY; y < maxY; ++y)
            memcpy(dstBase + (size_t)y * dstStride, srcBase + (size_t)y * (size_t)img->bytes_per_line, rowBytes);
        h->frameSerial++;
        h->paintSerial++;
        h->dirtyLeft = 0; h->dirtyRight = W;
        h->dirtyTop = minY; h->dirtyBottom = maxY;
        h->seqEnd = h->seqBegin + 1u;                          /* even: complete */
        h->seqBegin = h->seqEnd;
        g_ChildRedirect.seq = h->seqEnd;
        g_ChildRedirect.paints++;
        b->forceFull = 0; b->haveHash = 1;
        if (ipc && ipc->shared) {
            ipc->shared->surface_width = (uint32_t)W;
            ipc->shared->surface_height = (uint32_t)H;
            ipc->shared->surface_stride = dstStride;
            ipc->shared->content_seq = h->frameSerial;
            ipc->shared->surface_seq = h->seqEnd;
            ipc->shared->surface_paint_count = g_ChildRedirect.paints;
        }
    }
    if (img->data) b->XFree(img->data);
    b->XFree(img);
}

/* Map a MyOS client coordinate to an X coordinate.  Client area and X window are
   kept the same size (bridge resizes the X window to match), so it is 1:1; guard
   the edges anyway. */
static int xbridge_map_x(int cx) { XBridge* b = &g_XBridge; if (cx < 0) cx = 0; if (cx >= b->width) cx = b->width - 1; return cx; }
static int xbridge_map_y(int cy) { XBridge* b = &g_XBridge; if (cy < 0) cy = 0; if (cy >= b->height) cy = b->height - 1; return cy; }

/* Press/release the X modifier keys to match the WM_KEYDOWN lParam state. */
static void xbridge_sync_mods(XBridge* b, LPARAM lp, int press)
{
    if (!b->FakeKey) return;
    if (lp & BR_LP_CTRL)  b->FakeKey(b->dpy, BR_XK_LCTRL,  press, 0);
    if (lp & BR_LP_SHIFT) b->FakeKey(b->dpy, BR_XK_LSHIFT, press, 0);
    if (lp & BR_LP_ALT)   b->FakeKey(b->dpy, BR_XK_LALT,   press, 0);
}

static LRESULT child_xbridge_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    XBridge* b = &g_XBridge;
    if (msg == WM_CREATE) { b->hwnd = hwnd; return 0; }
    if (msg == WM_CLOSE) { b->closing = 1; return 0; }
    /* WM_SIZE / geometry change: lParam LOWORD/HIWORD carry the new client size;
       fall back to the published gui rect if the payload is empty. */
    if (msg == WM_SIZE || msg == WM_WINDOWPOSCHANGED) {
        int cw = LOWORD(lp), ch = HIWORD(lp);
        if ((cw <= 0 || ch <= 0) && b->ipc && b->ipc->shared) {
            cw = (int)b->ipc->shared->gui_w - BR_CHROME_W;
            ch = (int)b->ipc->shared->gui_h - BR_CHROME_H;
        }
        if (cw > 0 && ch > 0 && (cw != b->width || ch != b->height)) { b->pendW = cw; b->pendH = ch; }
        return 0;
    }
    if (!b->dpy) return 0;
    switch (msg) {
    case WM_MOUSEMOVE:
        if (b->FakeMotion) { b->FakeMotion(b->dpy, b->screen, xbridge_map_x(GET_X_LPARAM(lp)), xbridge_map_y(GET_Y_LPARAM(lp)), 0); b->XFlush(b->dpy); }
        return 0;
    case WM_LBUTTONDOWN: case WM_LBUTTONUP:
        if (b->FakeButton) { b->FakeMotion(b->dpy, b->screen, xbridge_map_x(GET_X_LPARAM(lp)), xbridge_map_y(GET_Y_LPARAM(lp)), 0);
            b->FakeButton(b->dpy, 1, msg == WM_LBUTTONDOWN, 0); b->XFlush(b->dpy); }
        return 0;
    case WM_RBUTTONDOWN: case WM_RBUTTONUP:
        if (b->FakeButton) { b->FakeMotion(b->dpy, b->screen, xbridge_map_x(GET_X_LPARAM(lp)), xbridge_map_y(GET_Y_LPARAM(lp)), 0);
            b->FakeButton(b->dpy, 3, msg == WM_RBUTTONDOWN, 0); b->XFlush(b->dpy); }
        return 0;
    case WM_MOUSEWHEEL: {
        int delta = (int)(int16_t)HIWORD(wp);
        unsigned btn = delta > 0 ? 4u : 5u;
        if (b->FakeButton) { b->FakeButton(b->dpy, btn, 1, 0); b->FakeButton(b->dpy, btn, 0, 0); b->XFlush(b->dpy); }
        return 0;
    }
    case WM_KEYDOWN: case WM_SYSKEYDOWN:
        if (b->FakeKey) {
            /* the desktop consumes Ctrl/Alt but forwards the modifier state in
               lParam; wrap the key with the matching X modifier presses so
               Ctrl+C, Shift+letter, etc. reach the X client. */
            xbridge_sync_mods(b, lp, 1);
            b->FakeKey(b->dpy, (unsigned)wp + 8u, 1, 0);
            b->XFlush(b->dpy);
        }
        return 0;
    case WM_KEYUP: case WM_SYSKEYUP:
        if (b->FakeKey) {
            b->FakeKey(b->dpy, (unsigned)wp + 8u, 0, 0);
            xbridge_sync_mods(b, lp, 0);
            b->XFlush(b->dpy);
        }
        return 0;
    default: return 0;
    }
}

/* Find the KeePassXC toplevel: the largest direct child of the root. */
static void xbridge_find_app_window(XBridge* b)
{
    if (!b->XQueryTree || !b->XGetGeometry) return;
    unsigned long rootRet = 0, parentRet = 0, *children = NULL;
    unsigned int n = 0;
    if (!b->XQueryTree(b->dpy, b->root, &rootRet, &parentRet, &children, &n) || !children) return;
    unsigned long best = 0; long bestArea = 0;
    for (unsigned int i = 0; i < n; ++i) {
        unsigned long r; int gx, gy; unsigned gw = 0, gh = 0, gb, gd;
        if (b->XGetGeometry(b->dpy, children[i], &r, &gx, &gy, &gw, &gh, &gb, &gd)) {
            long area = (long)gw * (long)gh;
            if (gw >= 64 && gh >= 64 && area > bestArea) { bestArea = area; best = children[i]; }
        }
    }
    if (children) b->XFree(children);
    if (best) b->appWin = best;
}

/* Apply a new surface/window size (clamped to the allocated maximum): update the
   redirect header + shared surface fields and resize the X window so KeePassXC
   re-lays-out at the new size. */
static void xbridge_set_size(XBridge* b, int w, int h)
{
    if (w < 64) w = 64;
    if (h < 64) h = 64;
    if (w > BR_MAX_W) w = BR_MAX_W;
    if (h > BR_MAX_H) h = BR_MAX_H;
    /* Only record the new target size and resize the X window here.  The redirect
       header dims and pixels are updated together inside the next scrape, under
       one seqlock transaction -- otherwise the compositor would read the new
       stride against old pixels for a frame and show a torn / skewed image. */
    b->width = w; b->height = h;
    if (b->appWin && b->XMoveResizeWindow) { b->XMoveResizeWindow(b->dpy, b->appWin, 0, 0, (unsigned)w, (unsigned)h); b->XFlush(b->dpy); }
    b->haveHash = 0;                 /* size changed -> previous frame incomparable */
    b->dirty = 1; b->forceFull = 1;  /* next scrape does a full frame at the new size */
}

static int xbridge_load_x(void)
{
    XBridge* b = &g_XBridge;
    b->libX11 = dlopen("libX11.so.6", RTLD_NOW | RTLD_LOCAL);
    if (!b->libX11) b->libX11 = dlopen("libX11.so", RTLD_NOW | RTLD_LOCAL);
    b->libXtst = dlopen("libXtst.so.6", RTLD_NOW | RTLD_LOCAL);
    if (!b->libXtst) b->libXtst = dlopen("libXtst.so", RTLD_NOW | RTLD_LOCAL);
    if (!b->libX11 || !b->libXtst) { xbridge_log("dlopen libX11/libXtst failed"); return 0; }
    /* Xlib must be told we may touch it from more than one context. */
    { int (*XInitThreads)(void) = (int(*)(void))dlsym(b->libX11, "XInitThreads");
      if (XInitThreads) XInitThreads(); }
    /* Never let an X protocol error exit() the bridge (resize races etc.). */
    { void* (*XSetErrorHandler)(void*) = (void*(*)(void*))dlsym(b->libX11, "XSetErrorHandler");
      if (XSetErrorHandler) XSetErrorHandler((void*)xbridge_x_error_handler); }
    b->XGetImage = (BrPfnXGetImage)dlsym(b->libX11, "XGetImage");
    b->XFree = (BrPfnXFree)dlsym(b->libX11, "XFree");
    b->XSync = (BrPfnXSync)dlsym(b->libX11, "XSync");
    b->XFlush = (BrPfnXFlush)dlsym(b->libX11, "XFlush");
    b->FakeKey = (BrPfnXTestFakeKeyEvent)dlsym(b->libXtst, "XTestFakeKeyEvent");
    b->FakeButton = (BrPfnXTestFakeButtonEvent)dlsym(b->libXtst, "XTestFakeButtonEvent");
    b->FakeMotion = (BrPfnXTestFakeMotionEvent)dlsym(b->libXtst, "XTestFakeMotionEvent");
    b->XQueryTree = (BrPfnXQueryTree)dlsym(b->libX11, "XQueryTree");
    b->XGetGeometry = (BrPfnXGetGeometry)dlsym(b->libX11, "XGetGeometry");
    b->XMoveResizeWindow = (BrPfnXMoveResizeWindow)dlsym(b->libX11, "XMoveResizeWindow");
    b->XPending = (BrPfnXPending)dlsym(b->libX11, "XPending");
    b->XNextEvent = (BrPfnXNextEvent)dlsym(b->libX11, "XNextEvent");
    if (!b->XGetImage || !b->XFree || !b->XFlush || !b->FakeKey || !b->FakeButton || !b->FakeMotion ||
        !b->XQueryTree || !b->XGetGeometry || !b->XMoveResizeWindow || !b->XPending || !b->XNextEvent) {
        xbridge_log("dlsym X/XTest symbols failed"); return 0;
    }
    /* XDamage is optional: without it we fall back to unconditional scraping. */
    b->libXdamage = dlopen("libXdamage.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!b->libXdamage) b->libXdamage = dlopen("libXdamage.so", RTLD_NOW | RTLD_LOCAL);
    if (b->libXdamage) {
        b->XDamageCreate = (BrPfnXDamageCreate)dlsym(b->libXdamage, "XDamageCreate");
        b->XDamageSubtract = (BrPfnXDamageSubtract)dlsym(b->libXdamage, "XDamageSubtract");
    }
    return 1;
}

/* Arm XDamage on the root so we only scrape/upload when something actually
   changed (idle KeePassXC then costs nothing; menus/popups trigger a scrape). */
static void xbridge_arm_damage(XBridge* b)
{
    if (!b->libXdamage || !b->XDamageCreate) return;
    BrPfnXDamageQueryExtension q = (BrPfnXDamageQueryExtension)dlsym(b->libXdamage, "XDamageQueryExtension");
    int evb = 0, erb = 0;
    if (!q || !q(b->dpy, &evb, &erb)) { xbridge_log("XDamage unavailable; scraping unconditionally"); b->libXdamage = NULL; return; }
    b->damageEventBase = evb;
    b->damage = b->XDamageCreate(b->dpy, b->root, BR_XDAMAGE_REPORT_NONEMPTY);
    b->dirty = 1;
    { char m[64]; snprintf(m, sizeof(m), "XDamage armed evbase=%d", evb); xbridge_log(m); }
}

/* Arm the clipboard bridge: watch the X CLIPBOARD selection for owner changes so
   a password copied inside KeePassXC lands in the MyOS clipboard. */
static void xbridge_clip_init(XBridge* b)
{
    b->XInternAtom = (BrPfnXInternAtom)dlsym(b->libX11, "XInternAtom");
    b->XConvertSelection = (BrPfnXConvertSelection)dlsym(b->libX11, "XConvertSelection");
    b->XGetWindowProperty = (BrPfnXGetWindowProperty)dlsym(b->libX11, "XGetWindowProperty");
    b->XDeleteProperty = (BrPfnXDeleteProperty)dlsym(b->libX11, "XDeleteProperty");
    b->XSetSelectionOwner = (BrPfnXSetSelectionOwner)dlsym(b->libX11, "XSetSelectionOwner");
    b->XGetSelectionOwner = (BrPfnXGetSelectionOwner)dlsym(b->libX11, "XGetSelectionOwner");
    b->XChangeProperty = (BrPfnXChangeProperty)dlsym(b->libX11, "XChangeProperty");
    b->XSendEvent = (BrPfnXSendEvent)dlsym(b->libX11, "XSendEvent");
    BrPfnXCreateSimpleWindow CreateSimpleWindow = (BrPfnXCreateSimpleWindow)dlsym(b->libX11, "XCreateSimpleWindow");
    if (!b->XInternAtom || !b->XConvertSelection || !b->XGetWindowProperty || !CreateSimpleWindow ||
        !b->XSetSelectionOwner || !b->XChangeProperty || !b->XSendEvent) { xbridge_log("clipboard: missing X symbols"); return; }
    b->libXfixes = dlopen("libXfixes.so.3", RTLD_NOW | RTLD_LOCAL);
    if (!b->libXfixes) b->libXfixes = dlopen("libXfixes.so", RTLD_NOW | RTLD_LOCAL);
    if (!b->libXfixes) { xbridge_log("clipboard: libXfixes unavailable"); return; }
    BrPfnXFixesQueryExtension fq = (BrPfnXFixesQueryExtension)dlsym(b->libXfixes, "XFixesQueryExtension");
    BrPfnXFixesSelectSelectionInput fsel = (BrPfnXFixesSelectSelectionInput)dlsym(b->libXfixes, "XFixesSelectSelectionInput");
    int evb = 0, erb = 0;
    if (!fq || !fsel || !fq(b->dpy, &evb, &erb)) { xbridge_log("clipboard: XFixes missing"); b->libXfixes = NULL; return; }
    b->xfixesEventBase = evb;
    b->atomClipboard = b->XInternAtom(b->dpy, "CLIPBOARD", 0);
    b->atomUtf8 = b->XInternAtom(b->dpy, "UTF8_STRING", 0);
    b->atomProp = b->XInternAtom(b->dpy, "MYOS_CLIP", 0);
    b->atomTargets = b->XInternAtom(b->dpy, "TARGETS", 0);
    b->atomString = b->XInternAtom(b->dpy, "STRING", 0);
    b->clipWin = CreateSimpleWindow(b->dpy, b->root, -10, -10, 1, 1, 0, 0, 0);
    fsel(b->dpy, b->clipWin, b->atomClipboard, BR_XFIXES_SET_SEL_OWNER_MASK);
    b->XFlush(b->dpy);
    xbridge_log("clipboard: bridging X CLIPBOARD <-> MyOS");
}

/* MyOS->X: poll the MyOS clipboard; when the user copied something new in a MyOS
   app, take ownership of the X CLIPBOARD so KeePassXC can paste it. */
static void xbridge_clip_poll_myos(XBridge* b)
{
    if (!b->libXfixes || !b->XSetSelectionOwner || !b->ipc || !b->ipc->shared) return;
    if (!child_send_clip_request(MYOS_CLIP_OP_GET, b->hwnd, CF_TEXT, NULL)) return;
    const char* t = b->ipc->shared->clip_text;
    if (!t[0] || strcmp(t, b->lastClip) == 0) return;   /* empty or already known */
    snprintf(b->myosClip, sizeof(b->myosClip), "%s", t);
    snprintf(b->lastClip, sizeof(b->lastClip), "%s", t); /* don't echo back via X->MyOS */
    b->XSetSelectionOwner(b->dpy, b->atomClipboard, b->clipWin, 0);
    b->XFlush(b->dpy);
    { char m[64]; snprintf(m, sizeof(m), "clipboard: MyOS->X own %u bytes", (unsigned)strlen(t)); xbridge_log(m); }
}

/* Serve a SelectionRequest from an X client pasting our (MyOS) clipboard. */
static void xbridge_clip_serve_request(XBridge* b, unsigned char* ev)
{
    if (!b->XChangeProperty || !b->XSendEvent) return;
    unsigned long requestor = *(unsigned long*)(ev + 40);
    unsigned long selection = *(unsigned long*)(ev + 48);
    unsigned long target    = *(unsigned long*)(ev + 56);
    unsigned long property  = *(unsigned long*)(ev + 64);
    unsigned long when      = *(unsigned long*)(ev + 72);
    if (property == 0) property = target;   /* obsolete-client fallback */
    unsigned long respProp = property;
    if (target == b->atomTargets) {
        unsigned long targets[3] = { b->atomTargets, b->atomUtf8, b->atomString };
        b->XChangeProperty(b->dpy, requestor, property, BR_XA_ATOM, 32, BR_PROP_REPLACE, (const unsigned char*)targets, 3);
    } else if (target == b->atomUtf8 || target == b->atomString) {
        b->XChangeProperty(b->dpy, requestor, property, target, 8, BR_PROP_REPLACE,
                           (const unsigned char*)b->myosClip, (int)strlen(b->myosClip));
    } else {
        respProp = 0;   /* unsupported target -> refuse */
    }
    unsigned char note[128]; memset(note, 0, sizeof(note));
    *(int*)(note + 0) = BR_SELECTION_NOTIFY;
    *(void**)(note + 24) = b->dpy;
    *(unsigned long*)(note + 32) = requestor;
    *(unsigned long*)(note + 40) = selection;
    *(unsigned long*)(note + 48) = target;
    *(unsigned long*)(note + 56) = respProp;
    *(unsigned long*)(note + 64) = when;
    b->XSendEvent(b->dpy, requestor, 0, 0, note);
    b->XFlush(b->dpy);
}

/* SelectionNotify: read the converted UTF8 text from our property and push it to
   the MyOS clipboard (OPEN/EMPTY/SET/CLOSE), de-duped against the last value. */
static void xbridge_clip_read_and_push(XBridge* b)
{
    if (!b->XGetWindowProperty) return;
    unsigned long actualType = 0, nitems = 0, bytesAfter = 0; int actualFormat = 0; unsigned char* prop = NULL;
    if (b->XGetWindowProperty(b->dpy, b->clipWin, b->atomProp, 0, 65536 / 4, 1 /*delete*/, b->atomUtf8,
                              &actualType, &actualFormat, &nitems, &bytesAfter, &prop) != 0 || !prop)
        return;
    char text[192];
    size_t n = nitems; if (n > sizeof(text) - 1) n = sizeof(text) - 1;
    memcpy(text, prop, n); text[n] = 0;
    b->XFree(prop);
    if (n == 0 || strcmp(text, b->lastClip) == 0) return;
    snprintf(b->lastClip, sizeof(b->lastClip), "%s", text);
    OpenClipboard(b->hwnd);
    EmptyClipboard();
    child_send_clip_request(MYOS_CLIP_OP_SET, b->hwnd, CF_TEXT, text);
    CloseClipboard();
    { char m[64]; snprintf(m, sizeof(m), "clipboard: X->MyOS %u bytes", (unsigned)n); xbridge_log(m); }
}

/* Drain pending X events; damage notifications mark us dirty, XFixes selection
   notifications trigger a clipboard fetch, SelectionNotify delivers the text. */
static void xbridge_pump_x_events(XBridge* b)
{
    if (!b->dpy || !b->XPending || !b->XNextEvent) return;
    unsigned char ev[256];
    int guard = 0;
    while (b->XPending(b->dpy) > 0 && guard++ < 256) {
        b->XNextEvent(b->dpy, ev);
        int type = *(int*)ev;
        if (b->libXdamage && type == b->damageEventBase) {
            b->dirty = 1;
            if (b->XDamageSubtract) b->XDamageSubtract(b->dpy, b->damage, 0, 0);
        } else if (b->libXfixes && type == b->xfixesEventBase) {
            /* CLIPBOARD owner changed inside X.  If WE own it (MyOS->X), ignore;
               otherwise a real X client (KeePassXC) copied -> fetch it as UTF8. */
            unsigned long owner = b->XGetSelectionOwner ? b->XGetSelectionOwner(b->dpy, b->atomClipboard) : 0;
            if (owner != b->clipWin && b->XConvertSelection)
                b->XConvertSelection(b->dpy, b->atomClipboard, b->atomUtf8, b->atomProp, b->clipWin, 0);
        } else if (type == BR_SELECTION_NOTIFY) {
            xbridge_clip_read_and_push(b);
        } else if (type == BR_SELECTION_REQUEST) {
            xbridge_clip_serve_request(b, ev);
        }
    }
}

static pid_t xbridge_spawn(const char* path, char* const argv[])
{
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        int fd = open("/dev/null", O_RDWR);
        if (fd >= 0) { dup2(fd, 0); dup2(fd, 1); dup2(fd, 2); if (fd > 2) close(fd); }
        execvp(path, argv);
        _exit(127);
    }
    return pid;
}

static int child_xbridge_main(int argc, char** argv, ChildIpcContext* ipc)
{
    const char* title = "KeePassXC [MyOS/X11]";
    int wx = 120, wy = 90;
    if (argc > 0 && argv && argv[0] && argv[0][0]) title = argv[0];
    if (argc > 1 && argv[1]) wx = atoi(argv[1]);
    if (argc > 2 && argv[2]) wy = atoi(argv[2]);

    g_XBridge.width = 800;
    g_XBridge.height = 600;
    g_XBridge.screen = 0;
    g_XBridge.ipc = ipc;
    g_ChildForceShmRedirect = 1;               /* v925 SHM lane, no gate file */
    unlink("/tmp/myos_xbridge.log");
    xbridge_log("xbridge start");

    /* Create the MyOS window and SHM surface FIRST so the broker's create-window
       handshake completes immediately -- the X bring-up below (Xvfb + display +
       client) is slow and would otherwise trip the broker's child timeout. */
    MyGuiIpcRuntimeAttach(ipc);
    g_GuiIpcWndProc = child_xbridge_wndproc;
    WNDCLASSEXA wc; memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = child_xbridge_wndproc;
    wc.lpszClassName = "myOS.XBridge";
    ATOM atom = RegisterClassExA(&wc);
    HWND hwnd = atom ? CreateWindowExA(0, wc.lpszClassName, title, 0, wx, wy,
                                       g_XBridge.width + 20, g_XBridge.height + 40, 0, NULL, NULL, NULL) : 0;
    if (!hwnd) { xbridge_log("CreateWindowExA failed"); return 73; }
    g_XBridge.hwnd = hwnd;
    child_xbridge_wndproc(hwnd, WM_CREATE, 0, 0);
    child_redirect_ensure(ipc, BR_MAX_W, BR_MAX_H);   /* allocate section at max once */
    xbridge_set_size(&g_XBridge, 800, 600);
    child_gui_initial_ready(ipc, hwnd, "xbridge window created; X client hosting");
    child_ipc_send(ipc, MYOS_IPC_OP_PING, (uint32_t)hwnd, "v926 xbridge window ready");

    if (!xbridge_load_x()) {
        child_ipc_send(ipc, MYOS_IPC_OP_EXIT, 70, "xbridge: X libs unavailable");
        return 70;
    }

    /* headless X server on a pid-derived display to avoid collisions.  The
       screen is allocated at the maximum surface size so the KeePassXC window
       can grow on resize without a RandR screen reconfigure. */
    int dispn = 40 + (int)(getpid() % 40);
    char dispStr[16]; snprintf(dispStr, sizeof(dispStr), ":%d", dispn);
    char screenArg[64]; snprintf(screenArg, sizeof(screenArg), "%dx%dx24", BR_MAX_W, BR_MAX_H);
    { char* av[] = { (char*)"Xvfb", dispStr, (char*)"-screen", (char*)"0", screenArg, (char*)"-nolisten", (char*)"tcp", NULL };
      g_XBridge.xvfbPid = xbridge_spawn("Xvfb", av); }
    if (g_XBridge.xvfbPid <= 0) { xbridge_log("Xvfb spawn failed"); return 71; }
    setenv("DISPLAY", dispStr, 1);
    xbridge_log("Xvfb spawned; opening display");

    BrPfnXOpenDisplay pXOpenDisplay = (BrPfnXOpenDisplay)dlsym(g_XBridge.libX11, "XOpenDisplay");
    BrPfnXDefaultScreen pXDefaultScreen = (BrPfnXDefaultScreen)dlsym(g_XBridge.libX11, "XDefaultScreen");
    BrPfnXRootWindow pXRootWindow = (BrPfnXRootWindow)dlsym(g_XBridge.libX11, "XRootWindow");
    if (!pXOpenDisplay || !pXDefaultScreen || !pXRootWindow) { xbridge_log("dlsym XOpenDisplay/screen/root failed"); return 72; }

    /* wait for the display to accept connections (pump MyOS messages meanwhile so
       the window stays live and the broker sees us) */
    for (int i = 0; i < 120 && !g_XBridge.dpy; ++i) {
        g_XBridge.dpy = pXOpenDisplay(dispStr);
        if (!g_XBridge.dpy) {
            MSG pm; if (GetMessageA(&pm, 0, 0, 0)) DispatchMessageA(&pm);
            usleep(60000);
        }
    }
    if (!g_XBridge.dpy) { xbridge_log("XOpenDisplay timeout"); return 72; }
    xbridge_log("display opened");
    g_XBridge.screen = pXDefaultScreen(g_XBridge.dpy);
    g_XBridge.root = pXRootWindow(g_XBridge.dpy, g_XBridge.screen);
    xbridge_arm_damage(&g_XBridge);
    xbridge_clip_init(&g_XBridge);
    { char m[96]; snprintf(m, sizeof(m), "display %s ready root=0x%lx %dx%d", dispStr, g_XBridge.root, g_XBridge.width, g_XBridge.height); xbridge_log(m); }

    /* launch the unmodified X client */
    { char* av[] = { (char*)"keepassxc", NULL };
      g_XBridge.appPid = xbridge_spawn("keepassxc", av); }
    xbridge_log(g_XBridge.appPid > 0 ? "keepassxc launched" : "keepassxc spawn failed");
    printf("[v169 child pid=%ld] XBRIDGE WinMain title='%s' hwnd=%u disp=%s\n", (long)getpid(), title, (unsigned)hwnd, dispStr);
    fflush(stdout);

    struct timespec lastScrape; lastScrape.tv_sec = 0; lastScrape.tv_nsec = 0;
    uint32_t heartbeat = 0;
    int findTries = 0;
    while (hwnd && !ipc->close_seen && !g_XBridge.closing) {
        MSG msg;
        if (GetMessageA(&msg, 0, 0, 0)) DispatchMessageA(&msg);   /* up to 100ms */
        /* locate the KeePassXC toplevel once it has mapped, then size it to the
           current client area (crisp 1:1 instead of a scaled root scrape). */
        if (!g_XBridge.appWin && (findTries++ % 5) == 0) {
            xbridge_find_app_window(&g_XBridge);
            if (g_XBridge.appWin) xbridge_set_size(&g_XBridge, g_XBridge.width, g_XBridge.height);
        }
        /* apply a pending resize from WM_SIZE */
        if (g_XBridge.pendW > 0 && g_XBridge.pendH > 0 &&
            (g_XBridge.pendW != g_XBridge.width || g_XBridge.pendH != g_XBridge.height)) {
            xbridge_set_size(&g_XBridge, g_XBridge.pendW, g_XBridge.pendH);
            g_XBridge.pendW = g_XBridge.pendH = 0;
        }
        /* Drain X events (keeps the connection healthy).  We always scrape the
           root on the throttle -- XDamage on the root does NOT report child
           window paints on a non-composited Xvfb, so menus/dialogs would be
           missed if we gated on it.  The scrape itself skips the GPU upload when
           the content hash is unchanged, which is where the real cost is. */
        xbridge_pump_x_events(&g_XBridge);
        /* poll the MyOS clipboard ~1.4x/s so copies in MyOS become pasteable in X */
        if ((heartbeat % 40u) == 7u) xbridge_clip_poll_myos(&g_XBridge);
        struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
        long dms = (now.tv_sec - lastScrape.tv_sec) * 1000L + (now.tv_nsec - lastScrape.tv_nsec) / 1000000L;
        if (dms >= 33) {
            xbridge_scrape_frame(ipc);
            g_XBridge.dirty = 0; g_XBridge.forceFull = 0;
            lastScrape = now;
        }
        child_shared_update(ipc, "xbridge-loop", argc, argv, 0);
        if ((heartbeat++ % 40u) == 0u) child_ipc_send(ipc, MYOS_IPC_OP_PING, heartbeat, "v926 xbridge heartbeat");
    }

    xbridge_log("xbridge exiting; tearing down X");
    if (g_XBridge.appPid > 0) kill(g_XBridge.appPid, SIGTERM);
    if (g_XBridge.xvfbPid > 0) kill(g_XBridge.xvfbPid, SIGTERM);
    if (g_XBridge.dpy) ((BrPfnXCloseDisplay)dlsym(g_XBridge.libX11, "XCloseDisplay"))(g_XBridge.dpy);
    child_shared_update(ipc, ipc->close_seen ? "xbridge-close-seen" : "xbridge-exiting", argc, argv, 65);
    child_ipc_send(ipc, MYOS_IPC_OP_EXIT, 65, "xbridge exit report");
    return 65;
}

int main(int argc, char** argv)
{
    signal(SIGPIPE, SIG_IGN);

    int ipcFd = -1;
    const char* sharedName = NULL;
    unsigned myPid = 0;
    int i = 1;
    while (i < argc) {
        if (ascii_ieq(argv[i], "--ipc-fd") && i + 1 < argc) { ipcFd = atoi(argv[i + 1]); i += 2; continue; }
        if (ascii_ieq(argv[i], "--shared-name") && i + 1 < argc) { sharedName = argv[i + 1]; i += 2; continue; }
        if (ascii_ieq(argv[i], "--my-pid") && i + 1 < argc) { myPid = (unsigned)strtoul(argv[i + 1], NULL, 10); i += 2; continue; }
        break;
    }
    if (i + 1 >= argc || (!ascii_ieq(argv[i], "--console") && !ascii_ieq(argv[i], "--gui"))) {
        fprintf(stderr, "myos_apphost_child v75: usage: %s [--ipc-fd N --shared-name NAME --my-pid PID] (--console|--gui) <image> [argv...]\n", argv[0] ? argv[0] : "myos_apphost_child");
        return 125;
    }

    int isGui = ascii_ieq(argv[i], "--gui");
    const char* image = argv[i + 1];
    int app_argc = argc - (i + 2);
    char** app_argv = argv + (i + 2);

    ChildIpcContext ipc;
    memset(&ipc, 0, sizeof(ipc));
    ipc.fd = ipcFd;
    ipc.myPid = myPid;
    ipc.image = image;
    ipc.shared = child_open_shared(sharedName);
    MyOsAppHostFileApiRuntimeSetProcessId(myPid);
    child_record_fileapi_inherit_env(&ipc);
    child_shared_update(&ipc, "child-hello", app_argc, app_argv, 0);
    child_ipc_send(&ipc, MYOS_IPC_OP_HELLO, (uint32_t)app_argc, "hello from exec child");

    /* v643: the kernel-bridge selftest (incl. the multi-slot concurrency
       lane) runs at the COMMON child start - after the HELLO handshake so
       the broker entry is live, before any image main, for every image.
       The kernel wrappers resolve their context through g_GuiIpcRuntime
       (historically bound during GUI setup, which is why the selftest used
       to live in child_gui_main) - bind it here first; the GUI path rebinds
       the same pointer later, idempotently. */
    g_GuiIpcRuntime = &ipc;
    child_kernel_bridge_selftest(&ipc);

    int rc = 126;
    if (isGui) {
        if (ascii_ieq(image, "editor") || ascii_ieq(image, "editor.exe") || ascii_ieq(image, "notepad") || ascii_ieq(image, "notepad.exe") || ascii_ieq(image, "texteditor"))
            rc = child_editor_main(app_argc, app_argv, &ipc);
        else if (ascii_ieq(image, "paint-lab") || ascii_ieq(image, "paintlab") || ascii_ieq(image, "paint-lab.exe"))
            rc = child_paint_main(app_argc, app_argv, &ipc);
        else if (ascii_ieq(image, "keepassxc-bridge") || ascii_ieq(image, "xbridge") || ascii_ieq(image, "keepassxc"))
            rc = child_xbridge_main(app_argc, app_argv, &ipc);
        else if (ascii_ieq(image, "drag-lab") || ascii_ieq(image, "draglab") || ascii_ieq(image, "drag-lab.exe"))
            rc = child_draglab_main(app_argc, app_argv, &ipc);
        else if (ascii_ieq(image, "control-lab") || ascii_ieq(image, "controllab") || ascii_ieq(image, "control-lab.exe"))
            rc = child_controllab_main(app_argc, app_argv, &ipc);
        else if (ascii_ieq(image, "dialog-lab") || ascii_ieq(image, "dialoglab") || ascii_ieq(image, "dialog-lab.exe"))
            rc = child_dialoglab_main(app_argc, app_argv, &ipc);
        else if (ascii_ieq(image, "clip-menu-lab") || ascii_ieq(image, "clipmenu") || ascii_ieq(image, "clip-menu-lab.exe"))
            rc = child_clipmenu_main(app_argc, app_argv, &ipc);
        else if (ascii_ieq(image, "wait-lab") || ascii_ieq(image, "waitlab") || ascii_ieq(image, "wait-lab.exe"))
            rc = child_waitlab_main(app_argc, app_argv, &ipc);
        else if (ascii_ieq(image, "object-lab") || ascii_ieq(image, "objectlab") || ascii_ieq(image, "object-lab.exe"))
            rc = child_objectprobe_main(app_argc, app_argv, &ipc);
        else if (ascii_ieq(image, "section-lab") || ascii_ieq(image, "sectionlab") || ascii_ieq(image, "section-lab.exe"))
            rc = child_sectionlab_main(app_argc, app_argv, &ipc);
        else if (ascii_ieq(image, "statebus-lab") || ascii_ieq(image, "statebus") || ascii_ieq(image, "statebus-lab.exe"))
            rc = child_statebus_main(app_argc, app_argv, &ipc);
        else if (ascii_ieq(image, "hwndstate-lab") || ascii_ieq(image, "hwndstate") || ascii_ieq(image, "hwndstate-lab.exe"))
            rc = child_hwndstate_main(app_argc, app_argv, &ipc);
        else if (ascii_ieq(image, "surface-lab") || ascii_ieq(image, "surfacelab") || ascii_ieq(image, "surface-lab.exe"))
            rc = child_surfacelab_main(app_argc, app_argv, &ipc);
        else
            rc = child_gui_main(app_argc, app_argv, &ipc);
    } else if (ascii_ieq(image, "argdump") || ascii_ieq(image, "argdump.exe") || ascii_ieq(image, "argv-lab")) {
        rc = child_argdump_main(app_argc, app_argv, &ipc);
    } else if (ascii_ieq(image, "sleeper") || ascii_ieq(image, "sleeper.exe")) {
        rc = child_sleeper_main(app_argc, app_argv, &ipc);
    } else if (ascii_ieq(image, "service-runner") || ascii_ieq(image, "service-runner.exe") || ascii_ieq(image, "svc-runner")) {
        rc = child_service_runner_main(app_argc, app_argv, &ipc);
    } else if (ascii_ieq(image, "fileapi-inherit-probe") || ascii_ieq(image, "fileapi-inherit-probe.exe") || ascii_ieq(image, "fileapi-probe")) {
        rc = child_fileapi_inherit_probe_main(app_argc, app_argv, &ipc);
    } else if (ascii_ieq(image, "fileapi-pipe-inherit-probe") || ascii_ieq(image, "fileapi-pipe-inherit-probe.exe") || ascii_ieq(image, "pipe-inherit-probe")) {
        rc = child_fileapi_pipe_inherit_probe_main(app_argc, app_argv, &ipc);
    } else {
        fprintf(stderr, "myos_apphost_child v75: unknown console image '%s'\n", image ? image : "");
        child_shared_update(&ipc, "unknown-image", app_argc, app_argv, 126);
        child_ipc_send(&ipc, MYOS_IPC_OP_EXIT, 126, "unknown console image");
        rc = 126;
    }

    if (ipc.shared) munmap(ipc.shared, sizeof(MyProcessIpcShared));
    if (ipc.fd >= 0) close(ipc.fd);
    return rc;
}


#define MYOS_V933_HAVE_LEGACY_CreateFileMappingA 1
#define MYOS_V933_HAVE_LEGACY_CreateFileMappingW 0
#define MYOS_V933_HAVE_LEGACY_OpenFileMappingA 1
#define MYOS_V933_HAVE_LEGACY_OpenFileMappingW 0
#define MYOS_V933_HAVE_LEGACY_MapViewOfFile 1
#define MYOS_V933_HAVE_LEGACY_MapViewOfFileEx 0
#define MYOS_V933_HAVE_LEGACY_UnmapViewOfFile 1
#define MYOS_V933_HAVE_LEGACY_FlushViewOfFile 1
#define MYOS_V933_HAVE_LEGACY_CloseHandle 1
#define MYOS_V933_HAVE_LEGACY_DuplicateHandle 1
#define MYOS_V933_HAVE_LEGACY_CompareObjectHandles 0

#define MYOS_V933_HAVE_LEGACY_CreateEventA 1
#define MYOS_V933_HAVE_LEGACY_CreateEventW 0
#define MYOS_V933_HAVE_LEGACY_CreateMutexA 0
#define MYOS_V933_HAVE_LEGACY_CreateMutexW 0
#define MYOS_V933_HAVE_LEGACY_CreateSemaphoreA 0
#define MYOS_V933_HAVE_LEGACY_CreateSemaphoreW 0
#define MYOS_V933_HAVE_LEGACY_CreateWaitableTimerA 0
#define MYOS_V933_HAVE_LEGACY_CreateWaitableTimerW 0
/* -------------------------------------------------------------------------
 * myOS / Linux-Win32 v933
 * Public Win32 section / file-mapping implementation.
 *
 * Application-visible code only sees the public SDK. POSIX is intentionally
 * confined to this runtime translation unit.
 * ------------------------------------------------------------------------- */
/* v934: the public section runtime moved into libkernel32.  Keep the
 * original v933 block as design history, but do not compile a second public
 * API implementation into AppHost.  AppHost continues to use the legacy
 * bridge above until it consumes the canonical SDK runtime directly. */
#define MYOS_V933_SECTION_RUNTIME 0
#if MYOS_V933_SECTION_RUNTIME

#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <stdatomic.h>
#include <limits.h>
#include <time.h>
#include <sched.h>

#ifndef ERROR_SUCCESS
#define ERROR_SUCCESS 0L
#endif
#ifndef ERROR_FILE_NOT_FOUND
#define ERROR_FILE_NOT_FOUND 2L
#endif
#ifndef ERROR_ACCESS_DENIED
#define ERROR_ACCESS_DENIED 5L
#endif
#ifndef ERROR_INVALID_HANDLE
#define ERROR_INVALID_HANDLE 6L
#endif
#ifndef ERROR_NOT_ENOUGH_MEMORY
#define ERROR_NOT_ENOUGH_MEMORY 8L
#endif
#ifndef ERROR_INVALID_DATA
#define ERROR_INVALID_DATA 13L
#endif
#ifndef ERROR_INVALID_PARAMETER
#define ERROR_INVALID_PARAMETER 87L
#endif
#ifndef ERROR_INVALID_NAME
#define ERROR_INVALID_NAME 123L
#endif
#ifndef ERROR_ALREADY_EXISTS
#define ERROR_ALREADY_EXISTS 183L
#endif
#ifndef ERROR_FILENAME_EXCED_RANGE
#define ERROR_FILENAME_EXCED_RANGE 206L
#endif
#ifndef ERROR_NOT_SAME_OBJECT
#define ERROR_NOT_SAME_OBJECT 6801L
#endif
#ifndef ERROR_MAPPED_ALIGNMENT
#define ERROR_MAPPED_ALIGNMENT 1132L
#endif
#ifndef PAGE_NOACCESS
#define PAGE_NOACCESS 0x01u
#endif
#ifndef PAGE_READONLY
#define PAGE_READONLY 0x02u
#endif
#ifndef PAGE_READWRITE
#define PAGE_READWRITE 0x04u
#endif
#ifndef PAGE_WRITECOPY
#define PAGE_WRITECOPY 0x08u
#endif
#ifndef PAGE_EXECUTE
#define PAGE_EXECUTE 0x10u
#endif
#ifndef PAGE_EXECUTE_READ
#define PAGE_EXECUTE_READ 0x20u
#endif
#ifndef PAGE_EXECUTE_READWRITE
#define PAGE_EXECUTE_READWRITE 0x40u
#endif
#ifndef PAGE_EXECUTE_WRITECOPY
#define PAGE_EXECUTE_WRITECOPY 0x80u
#endif
#ifndef SEC_COMMIT
#define SEC_COMMIT 0x08000000u
#endif
#ifndef FILE_MAP_COPY
#define FILE_MAP_COPY 0x00000001u
#endif
#ifndef FILE_MAP_WRITE
#define FILE_MAP_WRITE 0x00000002u
#endif
#ifndef FILE_MAP_READ
#define FILE_MAP_READ 0x00000004u
#endif
#ifndef FILE_MAP_EXECUTE
#define FILE_MAP_EXECUTE 0x00000020u
#endif
#ifndef FILE_MAP_ALL_ACCESS
#define FILE_MAP_ALL_ACCESS 0x000f001fu
#endif
#ifndef DUPLICATE_CLOSE_SOURCE
#define DUPLICATE_CLOSE_SOURCE 0x00000001u
#endif
#ifndef DUPLICATE_SAME_ACCESS
#define DUPLICATE_SAME_ACCESS 0x00000002u
#endif
#ifndef INVALID_HANDLE_VALUE
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)
#endif

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define MYOS_V933_SECTION_MAGIC       0x5339334du
#define MYOS_V933_CONTROL_MAGIC       0x4339334du
#define MYOS_V933_CONTROL_VERSION     1u
#define MYOS_V933_OBJECT_SECTION      5u
#define MYOS_V933_MAX_NAME            511u
#define MYOS_V933_MAX_OWNERS          64u
#define MYOS_V933_ALLOC_GRANULARITY   65536ull

typedef struct myos_v933_owner_ref {
    int64_t pid;
    uint32_t refs;
    uint32_t reserved;
} myos_v933_owner_ref;

typedef struct myos_v933_section_control {
    uint32_t magic;
    uint32_t version;
    uint32_t object_type;
    uint32_t protect;
    uint64_t maximum_size;
    uint64_t object_id;
    char canonical_name[MYOS_V933_MAX_NAME + 1u];
    char shm_name[128];
    myos_v933_owner_ref owners[MYOS_V933_MAX_OWNERS];
} myos_v933_section_control;

typedef struct myos_v933_section_handle {
    uint32_t magic;
    uint32_t access;
    int fd;
    int named;
    int inherit;
    uint64_t maximum_size;
    uint64_t object_id;
    DWORD protect;
    HANDLE namespace_token;
    char control_path[PATH_MAX];
    char shm_name[128];
    struct myos_v933_section_handle *next;
} myos_v933_section_handle;

typedef struct myos_v933_view {
    void *base;
    size_t length;
    uint64_t object_id;
    char control_path[PATH_MAX];
    int named;
    HANDLE namespace_token;
    struct myos_v933_view *next;
} myos_v933_view;

static atomic_flag myos_v933_registry_guard = ATOMIC_FLAG_INIT;
static myos_v933_section_handle *myos_v933_handles;
static myos_v933_view *myos_v933_views;
static atomic_ullong myos_v933_object_counter = 1u;

static void myos_v933_lock_registry(void) {
    while (atomic_flag_test_and_set_explicit(&myos_v933_registry_guard,
                                             memory_order_acquire)) {
        sched_yield();
    }
}
static void myos_v933_unlock_registry(void) {
    atomic_flag_clear_explicit(&myos_v933_registry_guard, memory_order_release);
}

static int myos_v933_process_alive(int64_t pid) {
    if (pid <= 0) return 0;
    if ((pid_t)pid == getpid()) return 1;
    if (kill((pid_t)pid, 0) == 0) return 1;
    return errno == EPERM;
}

static uint64_t myos_v933_hash64(const void *data, size_t length) {
    const unsigned char *p = (const unsigned char *)data;
    uint64_t h = UINT64_C(1469598103934665603);
    size_t i;
    for (i = 0; i < length; ++i) {
        h ^= (uint64_t)p[i];
        h *= UINT64_C(1099511628211);
    }
    return h;
}

static int myos_v933_mkdir_one(const char *path) {
    if (mkdir(path, 0700) == 0 || errno == EEXIST) return 1;
    return 0;
}

static int myos_v933_prepare_directory(char *out, size_t capacity,
                                       int global_scope, uint64_t session_id) {
    char p0[PATH_MAX], p1[PATH_MAX], p2[PATH_MAX];
    unsigned long uid = (unsigned long)getuid();
    if (snprintf(p0, sizeof(p0), "/tmp/myos-win32-v933") >= (int)sizeof(p0))
        return 0;
    if (!myos_v933_mkdir_one(p0)) return 0;
    if (snprintf(p1, sizeof(p1), "%s/u%lu", p0, uid) >= (int)sizeof(p1))
        return 0;
    if (!myos_v933_mkdir_one(p1)) return 0;
    if (global_scope) {
        if (snprintf(p2, sizeof(p2), "%s/global", p1) >= (int)sizeof(p2))
            return 0;
    } else {
        if (snprintf(p2, sizeof(p2), "%s/session-%llu", p1,
                     (unsigned long long)session_id) >= (int)sizeof(p2))
            return 0;
    }
    if (!myos_v933_mkdir_one(p2)) return 0;
    if (strlen(p2) + 1u > capacity) return 0;
    strcpy(out, p2);
    return 1;
}

static uint64_t myos_v933_session_id(void) {
    const char *value = getenv("MYOS_SESSION_ID");
    char *end = NULL;
    unsigned long long parsed;
    if (!value || !*value) value = getenv("MYOS_WIN32_SESSION_ID");
    if (!value || !*value) value = getenv("MYOS_APP_SESSION_ID");
    if (value && *value) {
        errno = 0;
        parsed = strtoull(value, &end, 10);
        if (!errno && end && *end == '\0') return (uint64_t)parsed;
    }
    {
        pid_t sid = getsid(0);
        if (sid > 0) return (uint64_t)sid;
    }
    return 0u;
}

static int myos_v933_utf16_to_utf8(LPCWSTR source, char *dest, size_t capacity) {
    size_t di = 0u;
    if (!source || !dest || capacity == 0u) return 0;
    while (*source) {
        uint32_t cp = (uint32_t)*source++;
        if (cp >= 0xd800u && cp <= 0xdbffu) {
            uint32_t low = (uint32_t)*source++;
            if (low < 0xdc00u || low > 0xdfffu) return 0;
            cp = 0x10000u + ((cp - 0xd800u) << 10) + (low - 0xdc00u);
        } else if (cp >= 0xdc00u && cp <= 0xdfffu) {
            return 0;
        }
        if (cp < 0x80u) {
            if (di + 1u >= capacity) return 0;
            dest[di++] = (char)cp;
        } else if (cp < 0x800u) {
            if (di + 2u >= capacity) return 0;
            dest[di++] = (char)(0xc0u | (cp >> 6));
            dest[di++] = (char)(0x80u | (cp & 0x3fu));
        } else if (cp < 0x10000u) {
            if (di + 3u >= capacity) return 0;
            dest[di++] = (char)(0xe0u | (cp >> 12));
            dest[di++] = (char)(0x80u | ((cp >> 6) & 0x3fu));
            dest[di++] = (char)(0x80u | (cp & 0x3fu));
        } else {
            if (di + 4u >= capacity) return 0;
            dest[di++] = (char)(0xf0u | (cp >> 18));
            dest[di++] = (char)(0x80u | ((cp >> 12) & 0x3fu));
            dest[di++] = (char)(0x80u | ((cp >> 6) & 0x3fu));
            dest[di++] = (char)(0x80u | (cp & 0x3fu));
        }
    }
    dest[di] = '\0';
    return 1;
}

static int myos_v933_canonical_name(const char *input, char *canonical,
                                    size_t capacity, int *global_scope,
                                    uint64_t *session_id) {
    const char *name = input;
    int global = 0;
    size_t length;
    if (!input || !canonical || !global_scope || !session_id) return 0;
    if (strncmp(name, "Global\\", 7u) == 0) {
        global = 1;
        name += 7;
    } else if (strncmp(name, "Local\\", 6u) == 0) {
        name += 6;
    }
    if (!*name || strchr(name, '\\')) return 0;
    length = strlen(name);
    if (length > MYOS_V933_MAX_NAME) return 0;
    if (length + 1u > capacity) return 0;
    memcpy(canonical, name, length + 1u);
    *global_scope = global;
    *session_id = global ? 0u : myos_v933_session_id();
    return 1;
}

static int myos_v933_control_paths(const char *name, char *control_path,
                                   size_t control_capacity, char *shm_name,
                                   size_t shm_capacity, char *canonical_out,
                                   size_t canonical_capacity) {
    char canonical[MYOS_V933_MAX_NAME + 1u], directory[PATH_MAX];
    int global_scope;
    uint64_t session_id, hash;
    if (!myos_v933_canonical_name(name, canonical, sizeof(canonical),
                                  &global_scope, &session_id)) {
        SetLastError(ERROR_INVALID_NAME);
        return 0;
    }
    if (!myos_v933_prepare_directory(directory, sizeof(directory),
                                     global_scope, session_id)) {
        SetLastError(ERROR_ACCESS_DENIED);
        return 0;
    }
    hash = myos_v933_hash64(canonical, strlen(canonical));
    hash ^= global_scope ? UINT64_C(0x474c4f42414c) : session_id;
    if (snprintf(control_path, control_capacity, "%s/%016llx.object",
                 directory, (unsigned long long)hash) >=
        (int)control_capacity) {
        SetLastError(ERROR_FILENAME_EXCED_RANGE);
        return 0;
    }
    if (snprintf(shm_name, shm_capacity, "/myos-v933-sec-%lu-%016llx",
                 (unsigned long)getuid(), (unsigned long long)hash) >=
        (int)shm_capacity) {
        SetLastError(ERROR_FILENAME_EXCED_RANGE);
        return 0;
    }
    if (strlen(canonical) + 1u > canonical_capacity) {
        SetLastError(ERROR_FILENAME_EXCED_RANGE);
        return 0;
    }
    strcpy(canonical_out, canonical);
    return 1;
}

static uint32_t myos_v933_clean_owners(myos_v933_section_control *control) {
    uint32_t total = 0u, i;
    for (i = 0u; i < MYOS_V933_MAX_OWNERS; ++i) {
        if (control->owners[i].refs &&
            !myos_v933_process_alive(control->owners[i].pid)) {
            control->owners[i].pid = 0;
            control->owners[i].refs = 0u;
        }
        total += control->owners[i].refs;
    }
    return total;
}

static int myos_v933_adjust_owner(myos_v933_section_control *control,
                                  int delta) {
    int64_t pid = (int64_t)getpid();
    uint32_t i, free_index = MYOS_V933_MAX_OWNERS;
    (void)myos_v933_clean_owners(control);
    for (i = 0u; i < MYOS_V933_MAX_OWNERS; ++i) {
        if (!control->owners[i].refs && free_index == MYOS_V933_MAX_OWNERS)
            free_index = i;
        if (control->owners[i].refs && control->owners[i].pid == pid) {
            if (delta < 0) {
                if (control->owners[i].refs < (uint32_t)(-delta)) return 0;
                control->owners[i].refs -= (uint32_t)(-delta);
                if (!control->owners[i].refs) control->owners[i].pid = 0;
            } else {
                if (UINT32_MAX - control->owners[i].refs < (uint32_t)delta)
                    return 0;
                control->owners[i].refs += (uint32_t)delta;
            }
            return 1;
        }
    }
    if (delta <= 0 || free_index == MYOS_V933_MAX_OWNERS) return 0;
    control->owners[free_index].pid = pid;
    control->owners[free_index].refs = (uint32_t)delta;
    return 1;
}

static int myos_v933_load_control_locked(int ctl_fd,
                                         myos_v933_section_control *control) {
    ssize_t got;
    if (lseek(ctl_fd, 0, SEEK_SET) < 0) return 0;
    got = read(ctl_fd, control, sizeof(*control));
    return got == (ssize_t)sizeof(*control);
}

static int myos_v933_store_control_locked(int ctl_fd,
                                          const myos_v933_section_control *control) {
    ssize_t done;
    if (lseek(ctl_fd, 0, SEEK_SET) < 0) return 0;
    done = write(ctl_fd, control, sizeof(*control));
    if (done != (ssize_t)sizeof(*control)) return 0;
    return fsync(ctl_fd) == 0;
}

static void myos_v933_register_handle(myos_v933_section_handle *handle) {
    myos_v933_lock_registry();
    handle->next = myos_v933_handles;
    myos_v933_handles = handle;
    myos_v933_unlock_registry();
}

static myos_v933_section_handle *myos_v933_find_handle(HANDLE raw) {
    myos_v933_section_handle *it, *found = NULL;
    myos_v933_lock_registry();
    for (it = myos_v933_handles; it; it = it->next) {
        if ((HANDLE)it == raw && it->magic == MYOS_V933_SECTION_MAGIC) {
            found = it;
            break;
        }
    }
    myos_v933_unlock_registry();
    return found;
}

static myos_v933_section_handle *myos_v933_detach_handle(HANDLE raw) {
    myos_v933_section_handle **link, *found = NULL;
    myos_v933_lock_registry();
    for (link = &myos_v933_handles; *link; link = &(*link)->next) {
        if ((HANDLE)*link == raw && (*link)->magic == MYOS_V933_SECTION_MAGIC) {
            found = *link;
            *link = found->next;
            found->next = NULL;
            break;
        }
    }
    myos_v933_unlock_registry();
    return found;
}

static int myos_v933_access_allowed(DWORD protect, DWORD access) {
    DWORD base = protect & 0xffu;
    int writable = base == PAGE_READWRITE || base == PAGE_WRITECOPY ||
                   base == PAGE_EXECUTE_READWRITE ||
                   base == PAGE_EXECUTE_WRITECOPY;
    int executable = base == PAGE_EXECUTE || base == PAGE_EXECUTE_READ ||
                     base == PAGE_EXECUTE_READWRITE ||
                     base == PAGE_EXECUTE_WRITECOPY;
    if ((access & FILE_MAP_WRITE) && !writable) return 0;
    if ((access & FILE_MAP_EXECUTE) && !executable) return 0;
    return 1;
}

static int myos_v933_claim_control(const char *name, uint64_t requested_size,
                                   DWORD protect, int create,
                                   myos_v933_section_control *out,
                                   int *already_exists,
                                   char *control_path, size_t control_capacity,
                                   char *shm_name, size_t shm_capacity) {
    char canonical[MYOS_V933_MAX_NAME + 1u];
    int ctl_fd = -1, data_fd = -1, created = 0;
    myos_v933_section_control control;
    if (!myos_v933_control_paths(name, control_path, control_capacity,
                                 shm_name, shm_capacity, canonical,
                                 sizeof(canonical))) return 0;
    ctl_fd = open(control_path, O_RDWR | (create ? O_CREAT : 0), 0600);
    if (ctl_fd < 0) {
        SetLastError(errno == ENOENT ? ERROR_FILE_NOT_FOUND : ERROR_ACCESS_DENIED);
        return 0;
    }
    if (flock(ctl_fd, LOCK_EX) != 0) {
        close(ctl_fd);
        SetLastError(ERROR_ACCESS_DENIED);
        return 0;
    }
    memset(&control, 0, sizeof(control));
    if (myos_v933_load_control_locked(ctl_fd, &control)) {
        if (control.magic != MYOS_V933_CONTROL_MAGIC ||
            control.version != MYOS_V933_CONTROL_VERSION ||
            control.object_type != MYOS_V933_OBJECT_SECTION ||
            strcmp(control.canonical_name, canonical) != 0) {
            flock(ctl_fd, LOCK_UN);
            close(ctl_fd);
            SetLastError(ERROR_INVALID_HANDLE);
            return 0;
        }
        if (myos_v933_clean_owners(&control) == 0u) {
            shm_unlink(control.shm_name);
            memset(&control, 0, sizeof(control));
        }
    }
    if (control.magic != MYOS_V933_CONTROL_MAGIC) {
        if (!create) {
            flock(ctl_fd, LOCK_UN);
            close(ctl_fd);
            unlink(control_path);
            SetLastError(ERROR_FILE_NOT_FOUND);
            return 0;
        }
        memset(&control, 0, sizeof(control));
        control.magic = MYOS_V933_CONTROL_MAGIC;
        control.version = MYOS_V933_CONTROL_VERSION;
        control.object_type = MYOS_V933_OBJECT_SECTION;
        control.protect = protect;
        control.maximum_size = requested_size;
        control.object_id =
            ((uint64_t)(uint32_t)getpid() << 32) ^
            (uint64_t)time(NULL) ^
            atomic_fetch_add_explicit(&myos_v933_object_counter, 1u,
                                      memory_order_relaxed);
        strncpy(control.canonical_name, canonical,
                sizeof(control.canonical_name) - 1u);
        strncpy(control.shm_name, shm_name, sizeof(control.shm_name) - 1u);
        data_fd = shm_open(control.shm_name, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (data_fd < 0 && errno == EEXIST) {
            shm_unlink(control.shm_name);
            data_fd = shm_open(control.shm_name, O_RDWR | O_CREAT | O_EXCL, 0600);
        }
        if (data_fd < 0 ||
            requested_size > (uint64_t)INT64_MAX ||
            ftruncate(data_fd, (off_t)requested_size) != 0) {
            if (data_fd >= 0) close(data_fd);
            flock(ctl_fd, LOCK_UN);
            close(ctl_fd);
            unlink(control_path);
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return 0;
        }
        close(data_fd);
        created = 1;
    }
    if (!myos_v933_adjust_owner(&control, +1) ||
        !myos_v933_store_control_locked(ctl_fd, &control)) {
        if (created) shm_unlink(control.shm_name);
        flock(ctl_fd, LOCK_UN);
        close(ctl_fd);
        if (created) unlink(control_path);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }
    *out = control;
    if (already_exists) *already_exists = !created;
    strncpy(shm_name, control.shm_name, shm_capacity - 1u);
    shm_name[shm_capacity - 1u] = '\0';
    flock(ctl_fd, LOCK_UN);
    close(ctl_fd);
    return 1;
}

static void myos_v933_release_control(const char *control_path) {
    int ctl_fd;
    myos_v933_section_control control;
    uint32_t refs;
    if (!control_path || !*control_path) return;
    ctl_fd = open(control_path, O_RDWR);
    if (ctl_fd < 0) return;
    if (flock(ctl_fd, LOCK_EX) != 0) {
        close(ctl_fd);
        return;
    }
    if (!myos_v933_load_control_locked(ctl_fd, &control) ||
        control.magic != MYOS_V933_CONTROL_MAGIC) {
        flock(ctl_fd, LOCK_UN);
        close(ctl_fd);
        return;
    }
    (void)myos_v933_adjust_owner(&control, -1);
    refs = myos_v933_clean_owners(&control);
    if (refs == 0u) {
        char shm_name[sizeof(control.shm_name)];
        strncpy(shm_name, control.shm_name, sizeof(shm_name) - 1u);
        shm_name[sizeof(shm_name) - 1u] = '\0';
        memset(&control, 0, sizeof(control));
        (void)myos_v933_store_control_locked(ctl_fd, &control);
        flock(ctl_fd, LOCK_UN);
        close(ctl_fd);
        shm_unlink(shm_name);
        unlink(control_path);
        return;
    }
    (void)myos_v933_store_control_locked(ctl_fd, &control);
    flock(ctl_fd, LOCK_UN);
    close(ctl_fd);
}

static myos_v933_section_handle *myos_v933_make_handle(
    const myos_v933_section_control *control, const char *control_path,
    const char *shm_name, DWORD access, int inherit, HANDLE namespace_token) {
    myos_v933_section_handle *handle;
    int flags = (access & FILE_MAP_WRITE) ? O_RDWR : O_RDONLY;
    int fd = shm_open(shm_name, flags, 0600);
    if (fd < 0 && flags == O_RDONLY) fd = shm_open(shm_name, O_RDWR, 0600);
    if (fd < 0) {
        SetLastError(ERROR_FILE_NOT_FOUND);
        return NULL;
    }
    handle = (myos_v933_section_handle *)calloc(1u, sizeof(*handle));
    if (!handle) {
        close(fd);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }
    handle->magic = MYOS_V933_SECTION_MAGIC;
    handle->access = access;
    handle->fd = fd;
    handle->named = control_path && *control_path;
    handle->inherit = inherit;
    handle->maximum_size = control->maximum_size;
    handle->object_id = control->object_id;
    handle->protect = control->protect;
    handle->namespace_token = namespace_token;
    if (control_path)
        strncpy(handle->control_path, control_path,
                sizeof(handle->control_path) - 1u);
    strncpy(handle->shm_name, shm_name, sizeof(handle->shm_name) - 1u);
    myos_v933_register_handle(handle);
    return handle;
}

static HANDLE myos_v933_create_mapping_a(HANDLE file,
                                         LPSECURITY_ATTRIBUTES attributes,
                                         DWORD protect, DWORD size_high,
                                         DWORD size_low, LPCSTR name) {
    uint64_t maximum_size = ((uint64_t)size_high << 32) | (uint64_t)size_low;
    myos_v933_section_control control;
    myos_v933_section_handle *handle;
    HANDLE token = NULL;
    char control_path[PATH_MAX] = {0}, shm_name[128] = {0};
    int already_exists = 0;
    DWORD saved_error = ERROR_SUCCESS;

    if (file != INVALID_HANDLE_VALUE) {
#if MYOS_V933_HAVE_LEGACY_CreateFileMappingA
        return myos_v933_legacy_CreateFileMappingA(file, attributes, protect,
                                                   size_high, size_low, name);
#else
        SetLastError(ERROR_INVALID_HANDLE);
        return NULL;
#endif
    }
    if (maximum_size == 0u || maximum_size > (uint64_t)SIZE_MAX) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return NULL;
    }
    if ((protect & 0xffu) != PAGE_READONLY &&
        (protect & 0xffu) != PAGE_READWRITE &&
        (protect & 0xffu) != PAGE_WRITECOPY &&
        (protect & 0xffu) != PAGE_EXECUTE_READ &&
        (protect & 0xffu) != PAGE_EXECUTE_READWRITE &&
        (protect & 0xffu) != PAGE_EXECUTE_WRITECOPY) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return NULL;
    }

    if (name && *name) {
#if MYOS_V933_HAVE_LEGACY_CreateFileMappingA
        token = myos_v933_legacy_CreateFileMappingA(
            file, attributes, protect, size_high, size_low, name);
        if (!token) {
            saved_error = GetLastError();
            if (saved_error == ERROR_INVALID_HANDLE) return NULL;
            token = NULL;
            saved_error = ERROR_SUCCESS;
        } else {
            saved_error = GetLastError();
        }
#endif
        if (!myos_v933_claim_control(name, maximum_size, protect, 1, &control,
                                     &already_exists, control_path,
                                     sizeof(control_path), shm_name,
                                     sizeof(shm_name))) {
#if MYOS_V933_HAVE_LEGACY_CloseHandle
            if (token) myos_v933_legacy_CloseHandle(token);
#endif
            return NULL;
        }
        handle = myos_v933_make_handle(
            &control, control_path, shm_name, FILE_MAP_ALL_ACCESS,
            attributes ? !!attributes->bInheritHandle : 0, token);
        if (!handle) {
            myos_v933_release_control(control_path);
#if MYOS_V933_HAVE_LEGACY_CloseHandle
            if (token) myos_v933_legacy_CloseHandle(token);
#endif
            return NULL;
        }
        SetLastError((already_exists || saved_error == ERROR_ALREADY_EXISTS)
                         ? ERROR_ALREADY_EXISTS
                         : ERROR_SUCCESS);
        return (HANDLE)handle;
    }

    memset(&control, 0, sizeof(control));
    control.magic = MYOS_V933_CONTROL_MAGIC;
    control.version = MYOS_V933_CONTROL_VERSION;
    control.object_type = MYOS_V933_OBJECT_SECTION;
    control.protect = protect;
    control.maximum_size = maximum_size;
    control.object_id =
        ((uint64_t)(uint32_t)getpid() << 32) ^
        atomic_fetch_add_explicit(&myos_v933_object_counter, 1u,
                                  memory_order_relaxed);
    if (snprintf(shm_name, sizeof(shm_name),
                 "/myos-v933-anon-%lu-%llu",
                 (unsigned long)getpid(),
                 (unsigned long long)control.object_id) >=
        (int)sizeof(shm_name)) {
        SetLastError(ERROR_FILENAME_EXCED_RANGE);
        return NULL;
    }
    {
        int fd = shm_open(shm_name, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd < 0 || ftruncate(fd, (off_t)maximum_size) != 0) {
            if (fd >= 0) close(fd);
            shm_unlink(shm_name);
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return NULL;
        }
        close(fd);
    }
    handle = myos_v933_make_handle(
        &control, NULL, shm_name, FILE_MAP_ALL_ACCESS,
        attributes ? !!attributes->bInheritHandle : 0, NULL);
    shm_unlink(shm_name);
    if (!handle) return NULL;
    SetLastError(ERROR_SUCCESS);
    return (HANDLE)handle;
}

HANDLE WINAPI CreateFileMappingA(HANDLE file,
                                 LPSECURITY_ATTRIBUTES attributes,
                                 DWORD protect, DWORD size_high,
                                 DWORD size_low, LPCSTR name) {
    return myos_v933_create_mapping_a(file, attributes, protect,
                                      size_high, size_low, name);
}

HANDLE WINAPI CreateFileMappingW(HANDLE file,
                                 LPSECURITY_ATTRIBUTES attributes,
                                 DWORD protect, DWORD size_high,
                                 DWORD size_low, LPCWSTR name) {
    char utf8[(MYOS_V933_MAX_NAME * 4u) + 32u];
    if (!name)
        return myos_v933_create_mapping_a(file, attributes, protect,
                                          size_high, size_low, NULL);
    if (!myos_v933_utf16_to_utf8(name, utf8, sizeof(utf8))) {
        SetLastError(ERROR_INVALID_NAME);
        return NULL;
    }
    return myos_v933_create_mapping_a(file, attributes, protect,
                                      size_high, size_low, utf8);
}

HANDLE WINAPI OpenFileMappingA(DWORD desired_access, BOOL inherit,
                               LPCSTR name) {
    myos_v933_section_control control;
    myos_v933_section_handle *handle;
    HANDLE token = NULL;
    char control_path[PATH_MAX] = {0}, shm_name[128] = {0};
    int already_exists = 0;
    if (!name || !*name) {
        SetLastError(ERROR_INVALID_NAME);
        return NULL;
    }
    if (!myos_v933_claim_control(name, 0u, 0u, 0, &control,
                                 &already_exists, control_path,
                                 sizeof(control_path), shm_name,
                                 sizeof(shm_name))) {
        return NULL;
    }
    if (!myos_v933_access_allowed(control.protect, desired_access)) {
        myos_v933_release_control(control_path);
        SetLastError(ERROR_ACCESS_DENIED);
        return NULL;
    }
#if MYOS_V933_HAVE_LEGACY_OpenFileMappingA
    token = myos_v933_legacy_OpenFileMappingA(desired_access, inherit, name);
    if (!token && GetLastError() == ERROR_INVALID_HANDLE) {
        myos_v933_release_control(control_path);
        return NULL;
    }
#endif
    handle = myos_v933_make_handle(&control, control_path, shm_name,
                                    desired_access, !!inherit, token);
    if (!handle) {
        myos_v933_release_control(control_path);
#if MYOS_V933_HAVE_LEGACY_CloseHandle
        if (token) myos_v933_legacy_CloseHandle(token);
#endif
        return NULL;
    }
    SetLastError(ERROR_SUCCESS);
    return (HANDLE)handle;
}

HANDLE WINAPI OpenFileMappingW(DWORD desired_access, BOOL inherit,
                               LPCWSTR name) {
    char utf8[(MYOS_V933_MAX_NAME * 4u) + 32u];
    if (!name || !myos_v933_utf16_to_utf8(name, utf8, sizeof(utf8))) {
        SetLastError(ERROR_INVALID_NAME);
        return NULL;
    }
    return OpenFileMappingA(desired_access, inherit, utf8);
}

static int myos_v933_mapping_prot(DWORD access) {
    int prot = 0;
    if (access & (FILE_MAP_READ | FILE_MAP_WRITE | FILE_MAP_COPY |
                  FILE_MAP_EXECUTE))
        prot |= PROT_READ;
    if (access & FILE_MAP_WRITE) prot |= PROT_WRITE;
    if (access & FILE_MAP_EXECUTE) prot |= PROT_EXEC;
    return prot;
}

static LPVOID myos_v933_map_view(HANDLE raw, DWORD desired_access,
                                 DWORD offset_high, DWORD offset_low,
                                 SIZE_T bytes, LPVOID requested) {
    myos_v933_section_handle *handle = myos_v933_find_handle(raw);
    uint64_t offset = ((uint64_t)offset_high << 32) | (uint64_t)offset_low;
    uint64_t remaining;
    size_t length;
    int flags, prot;
    void *base;
    myos_v933_view *view;
    if (!handle) return NULL;
    if (offset % MYOS_V933_ALLOC_GRANULARITY) {
        SetLastError(ERROR_MAPPED_ALIGNMENT);
        return NULL;
    }
    if (offset >= handle->maximum_size) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return NULL;
    }
    remaining = handle->maximum_size - offset;
    length = bytes ? (size_t)bytes : (size_t)remaining;
    if ((uint64_t)length > remaining || !length) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return NULL;
    }
    if (!myos_v933_access_allowed(handle->protect, desired_access) ||
        ((desired_access & FILE_MAP_WRITE) &&
         !(handle->access & (FILE_MAP_WRITE | FILE_MAP_ALL_ACCESS)))) {
        SetLastError(ERROR_ACCESS_DENIED);
        return NULL;
    }
    flags = (desired_access & FILE_MAP_COPY) ? MAP_PRIVATE : MAP_SHARED;
    prot = myos_v933_mapping_prot(desired_access);
    if (!prot) prot = PROT_READ;
    base = mmap(requested, length, prot, flags, handle->fd, (off_t)offset);
    if (base == MAP_FAILED) {
        SetLastError(errno == EACCES ? ERROR_ACCESS_DENIED
                                    : ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }
    if (requested && base != requested) {
        munmap(base, length);
        SetLastError(ERROR_INVALID_PARAMETER);
        return NULL;
    }
    view = (myos_v933_view *)calloc(1u, sizeof(*view));
    if (!view) {
        munmap(base, length);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }
    view->base = base;
    view->length = length;
    view->object_id = handle->object_id;
    view->named = handle->named;
#if MYOS_V933_HAVE_LEGACY_DuplicateHandle
    if (handle->namespace_token) {
        HANDLE duplicated_token = NULL;
        if (myos_v933_legacy_DuplicateHandle(
                GetCurrentProcess(), handle->namespace_token,
                GetCurrentProcess(), &duplicated_token, 0, FALSE,
                DUPLICATE_SAME_ACCESS))
            view->namespace_token = duplicated_token;
    }
#endif
    if (handle->named) {
        strncpy(view->control_path, handle->control_path,
                sizeof(view->control_path) - 1u);
        {
            myos_v933_section_control control;
            char cp[PATH_MAX], sn[128];
            int ae;
            /* Add a view reference. The deterministic control path is reused. */
            int fd = open(handle->control_path, O_RDWR);
            if (fd >= 0 && flock(fd, LOCK_EX) == 0) {
                if (myos_v933_load_control_locked(fd, &control) &&
                    myos_v933_adjust_owner(&control, +1))
                    (void)myos_v933_store_control_locked(fd, &control);
                flock(fd, LOCK_UN);
                close(fd);
            }
            (void)cp; (void)sn; (void)ae;
        }
    }
    myos_v933_lock_registry();
    view->next = myos_v933_views;
    myos_v933_views = view;
    myos_v933_unlock_registry();
    SetLastError(ERROR_SUCCESS);
    return base;
}

LPVOID WINAPI MapViewOfFile(HANDLE mapping, DWORD desired_access,
                            DWORD offset_high, DWORD offset_low,
                            SIZE_T bytes) {
    LPVOID mapped = myos_v933_map_view(mapping, desired_access,
                                       offset_high, offset_low, bytes, NULL);
    if (mapped || myos_v933_find_handle(mapping)) return mapped;
#if MYOS_V933_HAVE_LEGACY_MapViewOfFile
    return myos_v933_legacy_MapViewOfFile(mapping, desired_access,
                                          offset_high, offset_low, bytes);
#else
    SetLastError(ERROR_INVALID_HANDLE);
    return NULL;
#endif
}

LPVOID WINAPI MapViewOfFileEx(HANDLE mapping, DWORD desired_access,
                              DWORD offset_high, DWORD offset_low,
                              SIZE_T bytes, LPVOID base_address) {
    LPVOID mapped = myos_v933_map_view(mapping, desired_access,
                                       offset_high, offset_low,
                                       bytes, base_address);
    if (mapped || myos_v933_find_handle(mapping)) return mapped;
#if MYOS_V933_HAVE_LEGACY_MapViewOfFileEx
    return myos_v933_legacy_MapViewOfFileEx(mapping, desired_access,
                                            offset_high, offset_low,
                                            bytes, base_address);
#else
    SetLastError(ERROR_INVALID_HANDLE);
    return NULL;
#endif
}

BOOL WINAPI UnmapViewOfFile(LPCVOID base_address) {
    myos_v933_view **link, *view = NULL;
    myos_v933_lock_registry();
    for (link = &myos_v933_views; *link; link = &(*link)->next) {
        if ((*link)->base == base_address) {
            view = *link;
            *link = view->next;
            break;
        }
    }
    myos_v933_unlock_registry();
    if (!view) {
#if MYOS_V933_HAVE_LEGACY_UnmapViewOfFile
        return myos_v933_legacy_UnmapViewOfFile(base_address);
#else
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
#endif
    }
    if (munmap(view->base, view->length) != 0) {
        free(view);
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (view->named) myos_v933_release_control(view->control_path);
#if MYOS_V933_HAVE_LEGACY_CloseHandle
    if (view->namespace_token)
        (void)myos_v933_legacy_CloseHandle(view->namespace_token);
#endif
    free(view);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI FlushViewOfFile(LPCVOID base_address, SIZE_T bytes) {
    myos_v933_view *view;
    size_t length = 0u;
    myos_v933_lock_registry();
    for (view = myos_v933_views; view; view = view->next) {
        if (view->base == base_address) {
            length = bytes ? (size_t)bytes : view->length;
            if (length > view->length) length = view->length;
            break;
        }
    }
    myos_v933_unlock_registry();
    if (!view) {
#if MYOS_V933_HAVE_LEGACY_FlushViewOfFile
        return myos_v933_legacy_FlushViewOfFile(base_address, bytes);
#else
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
#endif
    }
    if (msync((void *)base_address, length, MS_SYNC) != 0) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

static BOOL myos_v933_close_section(HANDLE raw) {
    myos_v933_section_handle *handle = myos_v933_detach_handle(raw);
    if (!handle) return FALSE;
    handle->magic = 0u;
    close(handle->fd);
    if (handle->named) myos_v933_release_control(handle->control_path);
#if MYOS_V933_HAVE_LEGACY_CloseHandle
    if (handle->namespace_token)
        (void)myos_v933_legacy_CloseHandle(handle->namespace_token);
#endif
    free(handle);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI CloseHandle(HANDLE raw) {
    if (myos_v933_find_handle(raw)) return myos_v933_close_section(raw);
#if MYOS_V933_HAVE_LEGACY_CloseHandle
    return myos_v933_legacy_CloseHandle(raw);
#else
    SetLastError(ERROR_INVALID_HANDLE);
    return FALSE;
#endif
}

BOOL WINAPI DuplicateHandle(HANDLE source_process, HANDLE source_handle,
                            HANDLE target_process, LPHANDLE target_handle,
                            DWORD desired_access, BOOL inherit,
                            DWORD options) {
    myos_v933_section_handle *source =
        myos_v933_find_handle(source_handle);
    myos_v933_section_handle *copy;
    myos_v933_section_control control;
    HANDLE token = NULL;
    int fd;
    if (!source) {
#if MYOS_V933_HAVE_LEGACY_DuplicateHandle
        return myos_v933_legacy_DuplicateHandle(
            source_process, source_handle, target_process, target_handle,
            desired_access, inherit, options);
#else
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
#endif
    }
    if (!target_handle) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (source_process != GetCurrentProcess() ||
        target_process != GetCurrentProcess()) {
        SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    if (options & DUPLICATE_SAME_ACCESS) desired_access = source->access;
    if (!myos_v933_access_allowed(source->protect, desired_access)) {
        SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    fd = dup(source->fd);
    if (fd < 0) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    memset(&control, 0, sizeof(control));
    control.maximum_size = source->maximum_size;
    control.object_id = source->object_id;
    control.protect = source->protect;
    if (source->named) {
        int ctl_fd = open(source->control_path, O_RDWR);
        if (ctl_fd < 0 || flock(ctl_fd, LOCK_EX) != 0 ||
            !myos_v933_load_control_locked(ctl_fd, &control) ||
            !myos_v933_adjust_owner(&control, +1) ||
            !myos_v933_store_control_locked(ctl_fd, &control)) {
            if (ctl_fd >= 0) {
                flock(ctl_fd, LOCK_UN);
                close(ctl_fd);
            }
            close(fd);
            SetLastError(ERROR_INVALID_HANDLE);
            return FALSE;
        }
        flock(ctl_fd, LOCK_UN);
        close(ctl_fd);
    }
#if MYOS_V933_HAVE_LEGACY_DuplicateHandle
    if (source->namespace_token) {
        if (!myos_v933_legacy_DuplicateHandle(
                source_process, source->namespace_token, target_process,
                &token, desired_access, inherit, options & ~DUPLICATE_CLOSE_SOURCE)) {
            if (source->named) myos_v933_release_control(source->control_path);
            close(fd);
            return FALSE;
        }
    }
#endif
    copy = (myos_v933_section_handle *)calloc(1u, sizeof(*copy));
    if (!copy) {
        if (source->named) myos_v933_release_control(source->control_path);
#if MYOS_V933_HAVE_LEGACY_CloseHandle
        if (token) myos_v933_legacy_CloseHandle(token);
#endif
        close(fd);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    *copy = *source;
    copy->fd = fd;
    copy->access = desired_access;
    copy->inherit = !!inherit;
    copy->namespace_token = token;
    copy->next = NULL;
    myos_v933_register_handle(copy);
    *target_handle = (HANDLE)copy;
    if (options & DUPLICATE_CLOSE_SOURCE)
        (void)myos_v933_close_section(source_handle);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI CompareObjectHandles(HANDLE first, HANDLE second) {
    myos_v933_section_handle *a = myos_v933_find_handle(first);
    myos_v933_section_handle *b = myos_v933_find_handle(second);
    if (a || b) {
        if (a && b && a->object_id == b->object_id) {
            SetLastError(ERROR_SUCCESS);
            return TRUE;
        }
        SetLastError(ERROR_NOT_SAME_OBJECT);
        return FALSE;
    }
#if MYOS_V933_HAVE_LEGACY_CompareObjectHandles
    return myos_v933_legacy_CompareObjectHandles(first, second);
#else
    SetLastError(ERROR_NOT_SAME_OBJECT);
    return FALSE;
#endif
}


static int myos_v933_section_name_exists_a(LPCSTR name) {
    char control_path[PATH_MAX], shm_name[128];
    char canonical[MYOS_V933_MAX_NAME + 1u];
    int ctl_fd, global_scope;
    uint64_t session_id;
    myos_v933_section_control control;
    uint32_t refs;
    if (!name || !*name) return 0;
    if (!myos_v933_canonical_name(name, canonical, sizeof(canonical),
                                  &global_scope, &session_id))
        return 0;
    if (!myos_v933_control_paths(name, control_path, sizeof(control_path),
                                 shm_name, sizeof(shm_name), canonical,
                                 sizeof(canonical)))
        return 0;
    ctl_fd = open(control_path, O_RDWR);
    if (ctl_fd < 0) return 0;
    if (flock(ctl_fd, LOCK_EX) != 0) {
        close(ctl_fd);
        return 0;
    }
    memset(&control, 0, sizeof(control));
    if (!myos_v933_load_control_locked(ctl_fd, &control) ||
        control.magic != MYOS_V933_CONTROL_MAGIC ||
        control.version != MYOS_V933_CONTROL_VERSION ||
        control.object_type != MYOS_V933_OBJECT_SECTION) {
        flock(ctl_fd, LOCK_UN);
        close(ctl_fd);
        return 0;
    }
    refs = myos_v933_clean_owners(&control);
    if (!refs) {
        char dead_shm[sizeof(control.shm_name)];
        strncpy(dead_shm, control.shm_name, sizeof(dead_shm)-1u);
        dead_shm[sizeof(dead_shm)-1u] = '\0';
        memset(&control, 0, sizeof(control));
        (void)myos_v933_store_control_locked(ctl_fd, &control);
        flock(ctl_fd, LOCK_UN);
        close(ctl_fd);
        shm_unlink(dead_shm);
        unlink(control_path);
        return 0;
    }
    (void)myos_v933_store_control_locked(ctl_fd, &control);
    flock(ctl_fd, LOCK_UN);
    close(ctl_fd);
    return 1;
}

static int myos_v933_section_name_exists_w(LPCWSTR name) {
    char utf8[(MYOS_V933_MAX_NAME * 4u) + 32u];
    if (!name || !myos_v933_utf16_to_utf8(name, utf8, sizeof(utf8)))
        return 0;
    return myos_v933_section_name_exists_a(utf8);
}

#if MYOS_V933_HAVE_LEGACY_CreateEventA
HANDLE WINAPI CreateEventA(LPSECURITY_ATTRIBUTES attributes,
                           BOOL manual_reset, BOOL initial_state,
                           LPCSTR name) {
    if (name && myos_v933_section_name_exists_a(name)) {
        SetLastError(ERROR_INVALID_HANDLE);
        return NULL;
    }
    return myos_v933_legacy_CreateEventA(attributes, manual_reset,
                                         initial_state, name);
}
#endif
#if MYOS_V933_HAVE_LEGACY_CreateEventW
HANDLE WINAPI CreateEventW(LPSECURITY_ATTRIBUTES attributes,
                           BOOL manual_reset, BOOL initial_state,
                           LPCWSTR name) {
    if (name && myos_v933_section_name_exists_w(name)) {
        SetLastError(ERROR_INVALID_HANDLE);
        return NULL;
    }
    return myos_v933_legacy_CreateEventW(attributes, manual_reset,
                                         initial_state, name);
}
#endif
#if MYOS_V933_HAVE_LEGACY_CreateMutexA
HANDLE WINAPI CreateMutexA(LPSECURITY_ATTRIBUTES attributes,
                           BOOL initial_owner, LPCSTR name) {
    if (name && myos_v933_section_name_exists_a(name)) {
        SetLastError(ERROR_INVALID_HANDLE);
        return NULL;
    }
    return myos_v933_legacy_CreateMutexA(attributes, initial_owner, name);
}
#endif
#if MYOS_V933_HAVE_LEGACY_CreateMutexW
HANDLE WINAPI CreateMutexW(LPSECURITY_ATTRIBUTES attributes,
                           BOOL initial_owner, LPCWSTR name) {
    if (name && myos_v933_section_name_exists_w(name)) {
        SetLastError(ERROR_INVALID_HANDLE);
        return NULL;
    }
    return myos_v933_legacy_CreateMutexW(attributes, initial_owner, name);
}
#endif
#if MYOS_V933_HAVE_LEGACY_CreateSemaphoreA
HANDLE WINAPI CreateSemaphoreA(LPSECURITY_ATTRIBUTES attributes,
                               LONG initial_count, LONG maximum_count,
                               LPCSTR name) {
    if (name && myos_v933_section_name_exists_a(name)) {
        SetLastError(ERROR_INVALID_HANDLE);
        return NULL;
    }
    return myos_v933_legacy_CreateSemaphoreA(attributes, initial_count,
                                              maximum_count, name);
}
#endif
#if MYOS_V933_HAVE_LEGACY_CreateSemaphoreW
HANDLE WINAPI CreateSemaphoreW(LPSECURITY_ATTRIBUTES attributes,
                               LONG initial_count, LONG maximum_count,
                               LPCWSTR name) {
    if (name && myos_v933_section_name_exists_w(name)) {
        SetLastError(ERROR_INVALID_HANDLE);
        return NULL;
    }
    return myos_v933_legacy_CreateSemaphoreW(attributes, initial_count,
                                              maximum_count, name);
}
#endif
#if MYOS_V933_HAVE_LEGACY_CreateWaitableTimerA
HANDLE WINAPI CreateWaitableTimerA(LPSECURITY_ATTRIBUTES attributes,
                                   BOOL manual_reset, LPCSTR name) {
    if (name && myos_v933_section_name_exists_a(name)) {
        SetLastError(ERROR_INVALID_HANDLE);
        return NULL;
    }
    return myos_v933_legacy_CreateWaitableTimerA(attributes, manual_reset,
                                                  name);
}
#endif
#if MYOS_V933_HAVE_LEGACY_CreateWaitableTimerW
HANDLE WINAPI CreateWaitableTimerW(LPSECURITY_ATTRIBUTES attributes,
                                   BOOL manual_reset, LPCWSTR name) {
    if (name && myos_v933_section_name_exists_w(name)) {
        SetLastError(ERROR_INVALID_HANDLE);
        return NULL;
    }
    return myos_v933_legacy_CreateWaitableTimerW(attributes, manual_reset,
                                                  name);
}
#endif

#endif /* MYOS_V933_SECTION_RUNTIME */

