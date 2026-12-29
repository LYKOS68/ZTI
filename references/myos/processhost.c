#include "processhost.h"
#include <windows.h>
#include "myos_private.h"
#include "myos_diag.h"
#include "commctrl.h"

#include <stdio.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <signal.h>
#include <errno.h>
#include <time.h>
#include <stdlib.h>
#include <fcntl.h>
#include <sys/epoll.h>
#include <sys/syscall.h>
#include <stdint.h>
#include <poll.h>

/* Standalone ProcessHost transport fixtures deliberately link without the
   canonical KERNEL32 object table.  Keep that test/product boundary linkable,
   but fail the validation opcode closed when the host did not provide the
   callback.  The real desktop executable supplies the strong definition. */
#if defined(__GNUC__)
extern BOOL MyWinValidateWaitHandle(HANDLE hObject, LPDWORD lpError)
    __attribute__((weak));
#endif

/* AUDIT(v118): ProcessHost is fixed-table and datagram/shared-memory based.
   It is solid for current OOP labs, but high process counts, long messages,
   or richer child USER32 calls need queueing/backpressure/error semantics. */
#define MYPROCESSHOST_MAX 512
#define MYPROCESSHOST_MAX_ARGC 128
#define MYPROCESSHOST_PID_HASH_BUCKETS 1024
#define MYPROCESSHOST_PID_HASH_MASK (MYPROCESSHOST_PID_HASH_BUCKETS - 1)

typedef struct MyProcessHostEntry {
    int valid;
    DWORD myPid;
    DWORD pidHash;
    int pidHashNext;
    int linuxPid;
    int hostPid;
    DWORD state;
    DWORD exitCode;
    DWORD rawStatus;
    DWORD pollCount;
    DWORD reapCount;
    DWORD killCount;
    DWORD cleanupCount;
    DWORD cleanupErrorCount;
    DWORD resourcesClosed;
    DWORD startMs;
    DWORD exitMs;
    char imageName[64];
    char lastEvent[96];
    char     lastKernelStatus[MYOS_IPC_TEXT_MAX]; /* v643: bridge status preserved across reap */

    // v58: per-child IPC channel + shared section.
    int ipcEnabled;
    int ipcFd;
    DWORD ipcMessages;
    DWORD ipcHello;
    DWORD ipcExitReport;
    DWORD ipcLastOpcode;
    DWORD ipcLastValue;
    char ipcLastText[MYOS_IPC_TEXT_MAX];
    char sharedName[96];
    int sharedFd;
    MyProcessIpcShared* shared;

    /* v1028: CreateProcess/AppHost canonical FileAPI inherit handoff.
       The real handles/fds travel through fork/exec; the ProcessHost entry
       keeps diagnostics only, while the apphost child confirms env/fd visibility
       through MyProcessIpcShared. */
    DWORD fileapiInheritEnabled;
    DWORD fileapiInheritCount;
    char fileapiInheritManifestTextPreview[MYOS_FILEAPI_INHERIT_MANIFEST_TEXT_PREVIEW_CHARS];
    char fileapiInheritFdText[MYOS_FILEAPI_INHERIT_FD_TEXT_CHARS];
    char fileapiInheritStatus[MYOS_IPC_TEXT_MAX];

    /* v857: strict VF2 OOP window surface FD lane.  The child sends a DMA-BUF
       FD with SCM_RIGHTS; ProcessHost owns one duplicate until the compositor
       asks for a short-lived duplicate for EGLImage import. */
    int surfaceDmabufFd;
    uint64_t surfaceDmabufModifier;
    DWORD surfaceDmabufReady;
    DWORD surfaceDmabufFdSeen;
    /* v863: host-owned geometry for the SCM_RIGHTS DMA-BUF lane.  The FD
       receive can race ahead of the child updating the legacy shared scalar
       block, and strict VF2 must not depend on that CPU/SHM side-channel to
       decide whether an already-received DMA-BUF can be submitted. */
    DWORD surfaceDmabufWidth;
    DWORD surfaceDmabufHeight;
    DWORD surfaceDmabufStride;
    DWORD surfaceDmabufFormat;

    /* v846: render/broker servicing is O(active), not O(started).  The old
       per-frame reset walked every ProcessHost entry just to clear this flag.
       Suppression is now epoch-based: ResetDrainSuppress() advances one global
       epoch in O(1), and a proxy marks itself suppressed for that epoch after
       one explicit pump drain.  ipcReadyEvents is diagnostic state from the
       epoll-backed IPC event pump. */
    DWORD drainSuppressedEpoch;
    DWORD ipcReadyEvents;

    /* v848: process-exit observation is pidfd/epoll based in the normal
       Linux path.  The old async reaper swept all running children with
       waitpid(WNOHANG) every few milliseconds, which made exit detection
       O(started).  A pidfd is readable only when this child exits, so the
       reaper does O(active exits) work. */
    int   reapFd;
    DWORD reapReadyEvents;
    DWORD reapFdRegistered;
    DWORD exitNotified;
    DWORD reapInProgress;
    DWORD terminateRequested;
    uint64_t identitySerial;
    uint64_t linuxStartTime;
    uint64_t pidNamespaceDevice;
    uint64_t pidNamespaceInode;

    /* v847: broker-ready lanes keep USER32/proxy servicing O(active).  The
       epoll IPC pump marks the process that actually produced broker work; the
       WindowManager consumes PIDs from these ready queues instead of scanning
       every proxy window on every render/modal pass. */
    DWORD brokerReadyMask;
    DWORD readyUser32Queued;
    DWORD readyProxyQueued;
    DWORD readyUser32Events;
    DWORD readyProxyEvents;

    // v59: GUI child can request parent-side CreateWindowExA.
    DWORD guiCreateRequest;
    DWORD guiCreateConsumed;
    DWORD guiCreateAck;
    DWORD guiHwnd;
    DWORD guiWindowIndex;
    char guiClass[MYOS_IPC_IMAGE_MAX];
    char guiTitle[MYOS_IPC_TEXT_MAX];
    MyProcessHostCreateWindowRequest lastCreate; /* v172: carries owner/style for top-level CreateWindowExA. */

    // v61: GUI runtime-backed cross-process PostMessage/GetMessage/DispatchMessage bridge.
    DWORD guiMsgSent;
    DWORD guiMsgReceived;
    DWORD guiMsgDispatched;
    DWORD guiPostRequest;
    DWORD guiPostConsumed;
    DWORD guiPostAck;
    DWORD guiCloseSeen;
    DWORD guiDestroyRequest;
    DWORD guiDestroyConsumed;
    DWORD guiDestroyAck;
    DWORD guiEnableRequest;
    DWORD guiEnableConsumed;
    DWORD guiEnableAck;
    DWORD guiMoveRequest;
    DWORD guiMoveConsumed;
    DWORD guiMoveAck;

    // v516-clean: pending generic USER32 API call request from SDK client.
    DWORD user32CallRequest;
    DWORD user32CallConsumed;
    DWORD user32CallAck;
    MyProcessHostUser32CallRequest lastUser32Call;

    // v66/v180: pending child-HWND/control CreateWindowExA request from GUI child.
    DWORD childCreateRequest;
    DWORD childCreateConsumed;
    DWORD childCreateAck;
    DWORD childBatchCreateRequest;
    DWORD childBatchCreateConsumed;
    DWORD childBatchCreateAck;
    DWORD childCreated;
    MyProcessHostCreateChildWindowRequest lastChildCreate;
    MyProcessHostCreateChildWindowBatchRequest lastChildBatch;

    MyProcessHostWindowMessage lastPost;
    MyProcessHostWindowMessage lastDestroy;
    MyProcessHostWindowMessage lastEnable;

    /* v515: MOVE_WINDOW_REQ is an input/control lane, not generic window
       dispatch diagnostics.  Keep it separate from lastWindowMsg so WM_SIZE,
       WM_PAINT, etc. cannot overwrite pending geometry before the parent
       consumes it. */
    MyProcessHostWindowMessage lastMove;
    MyProcessHostWindowMessage lastWindowMsg;

    
    uint64_t contentEpoch;
    uint64_t stampGen;
    uint64_t stampValue;
} MyProcessHostEntry;

static MyProcessHostEntry g_ProcessHost[MYPROCESSHOST_MAX];
static int g_ProcessHostPidHash[MYPROCESSHOST_PID_HASH_BUCKETS];
static int g_ProcessHostFreeStack[MYPROCESSHOST_MAX];
static int g_ProcessHostFreeTop = 0;
static int g_ProcessHostFreeInit = 0;
static pthread_mutex_t g_ProcessHostLock = PTHREAD_MUTEX_INITIALIZER;
static DWORD g_ProcessHostReclaimedSlots = 0;
static DWORD g_ProcessHostDrainEpoch = 1;
static uint64_t g_ProcessHostIdentitySerial = 0;

static DWORD g_ProcessHostReadyUser32Queue[MYPROCESSHOST_MAX];
static unsigned g_ProcessHostReadyUser32Head = 0;
static unsigned g_ProcessHostReadyUser32Tail = 0;
static unsigned g_ProcessHostReadyUser32Count = 0;
static DWORD g_ProcessHostReadyProxyQueue[MYPROCESSHOST_MAX];
static unsigned g_ProcessHostReadyProxyHead = 0;
static unsigned g_ProcessHostReadyProxyTail = 0;
static unsigned g_ProcessHostReadyProxyCount = 0;
static DWORD g_ProcessHostReadyUser32Enqueues = 0;
static DWORD g_ProcessHostReadyUser32Takes = 0;
static DWORD g_ProcessHostReadyProxyEnqueues = 0;
static DWORD g_ProcessHostReadyProxyTakes = 0;
static DWORD g_ProcessHostReadyStaleTakes = 0;

typedef void (*MyProcessHostIpcWakeCallback)(void*);
static pthread_mutex_t g_ProcessHostIpcPumpLock = PTHREAD_MUTEX_INITIALIZER;
static int g_ProcessHostIpcEpollFd = -1;
static pthread_t g_ProcessHostIpcPumpThread;
static int g_ProcessHostIpcPumpStarted = 0;
static DWORD g_ProcessHostIpcEpollRegisters = 0;
static DWORD g_ProcessHostIpcEpollUnregisters = 0;
static DWORD g_ProcessHostIpcReadyDrains = 0;
static DWORD g_ProcessHostIpcWakeSignals = 0;
static MyProcessHostIpcWakeCallback g_ProcessHostIpcWakeCb = NULL;
static void* g_ProcessHostIpcWakeCtx = NULL;

static void ph_drain_ipc_locked(MyProcessHostEntry* e);
static void ph_drain_ipc_force_locked(MyProcessHostEntry* e);
static void ph_ipc_epoll_register(DWORD pid, int fd);
static void ph_ipc_epoll_unregister(int fd);
static int ph_set_nonblocking(int fd);
static MyProcessHostEntry* ph_find_locked(DWORD myPid);

/* v848: ProcessHost exit observation is event-driven.  New kernels use
   pidfd readiness in the reaper epoll set; older kernels use SIGCHLD ->
   self-pipe -> targeted WNOHANG probes only when an exit event occurs.
   There is no idle 2ms/25ms sweep over all running children. */
static pthread_mutex_t g_ProcessHostReaperStartLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_ProcessHostReaperThread;
static int g_ProcessHostReaperStarted = 0;
static int g_ProcessHostReaperEpollFd = -1;
static int g_ProcessHostReaperSigPipe[2] = { -1, -1 };
#define PH_REAPER_SIGCHLD_TAG UINT64_C(0xffffffffffffffff)
static DWORD g_ProcessHostReaperPolls = 0;          /* v848: event-triggered/direct waitpid probes, not an idle sweep counter. */
static DWORD g_ProcessHostReaperReaps = 0;
static DWORD g_ProcessHostReaperNotifications = 0;
static DWORD g_ProcessHostReaperPidfdRegisters = 0;
static DWORD g_ProcessHostReaperPidfdUnregisters = 0;
static DWORD g_ProcessHostReaperEpollEvents = 0;
static DWORD g_ProcessHostReaperFallbackPolls = 0;
static DWORD g_ProcessHostReaperLostEvents = 0;
static DWORD g_ProcessHostReaperSignalWakes = 0;
static DWORD g_ProcessHostReaperSignalScans = 0;

static void ph_reaper_unregister_locked(struct MyProcessHostEntry* e);
static int ph_reap_exact_pidfd(DWORD pid, int expectedFd,
                               DWORD* exitCode, DWORD* rawStatus);

static DWORD ph_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    unsigned long long ms = (unsigned long long)ts.tv_sec * 1000ull + (unsigned long long)ts.tv_nsec / 1000000ull;
    return (DWORD)(ms & 0xffffffffu);
}

const char* MyProcessHostStateName(DWORD state)
{
    switch (state) {
    case MYPROCESSHOST_STATE_RUNNING: return "running";
    case MYPROCESSHOST_STATE_EXITED:  return "exited";
    case MYPROCESSHOST_STATE_REAPED:  return "reaped";
    case MYPROCESSHOST_STATE_LOST:    return "lost";
    case MYPROCESSHOST_STATE_KILLED:  return "killed";
    default: return "empty";
    }
}

#ifndef SYS_pidfd_open
# ifdef __NR_pidfd_open
#  define SYS_pidfd_open __NR_pidfd_open
# endif
#endif

static int ph_pidfd_open_compat(pid_t pid)
{
#ifdef SYS_pidfd_open
    return (int)syscall(SYS_pidfd_open, pid, 0u);
#else
    errno = ENOSYS;
    return -1;
#endif
}

#ifndef SYS_pidfd_send_signal
# ifdef __NR_pidfd_send_signal
#  define SYS_pidfd_send_signal __NR_pidfd_send_signal
# endif
#endif

static int ph_pidfd_send_signal_compat(int pidfd, int signo)
{
#ifdef SYS_pidfd_send_signal
    return (int)syscall(SYS_pidfd_send_signal, pidfd, signo, NULL, 0u);
#else
    (void)pidfd;
    (void)signo;
    errno = ENOSYS;
    return -1;
#endif
}

typedef struct PhLinuxProcessIdentity {
    int pid;
    int hostPid;
    int pidfd;
    uint64_t startTime;
    uint64_t namespaceDevice;
    uint64_t namespaceInode;
} PhLinuxProcessIdentity;

static int ph_pidfd_target_pids(int pidfd, int* hostPid, int* namespacePid)
{
    if (hostPid) *hostPid = -1;
    if (namespacePid) *namespacePid = -1;
    if (pidfd < 0 || !hostPid || !namespacePid) return 0;

    char path[64];
    snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", pidfd);
    FILE* f = fopen(path, "r");
    if (!f) return 0;

    char line[160];
    int foundPid = 0;
    while (fgets(line, sizeof(line), f)) {
        int parsed = -1;
        if (sscanf(line, "Pid:%d", &parsed) == 1) {
            *hostPid = parsed;
            foundPid = 1;
            continue;
        }
        if (strncmp(line, "NSpid:", 6u) == 0) {
            char* p = line + 6;
            while (*p) {
                while (*p == ' ' || *p == '\t') ++p;
                if (!*p || *p == '\n') break;
                errno = 0;
                char* end = NULL;
                long value = strtol(p, &end, 10);
                if (errno || end == p) break;
                if (value >= -1 && value <= INT32_MAX)
                    *namespacePid = (int)value;
                p = end;
            }
        }
    }
    fclose(f);
    if (*namespacePid < 0) *namespacePid = *hostPid;
    return foundPid;
}

static int ph_read_linux_start_time(int pid, uint64_t* startTime)
{
    if (startTime) *startTime = 0;
    if (pid <= 0 || !startTime) return 0;

    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/stat", pid);
    FILE* f = fopen(path, "r");
    if (!f) return 0;

    char line[4096];
    size_t got = fread(line, 1, sizeof(line) - 1u, f);
    int readError = ferror(f);
    fclose(f);
    if (readError || !got) return 0;
    line[got] = '\0';

    /* Field 2 is a parenthesized command and may contain spaces or ')'.
       Start at the final ')' and count from field 3 to Linux stat field 22. */
    char* p = strrchr(line, ')');
    if (!p) return 0;
    ++p;
    for (unsigned field = 3u; field <= 22u; ++field) {
        while (*p == ' ' || *p == '\t') ++p;
        if (!*p || *p == '\n') return 0;
        char* tokenEnd = p;
        while (*tokenEnd && *tokenEnd != ' ' && *tokenEnd != '\t' &&
               *tokenEnd != '\n') ++tokenEnd;
        if (field == 22u) {
            errno = 0;
            char* parsedEnd = NULL;
            unsigned long long value = strtoull(p, &parsedEnd, 10);
            if (errno || parsedEnd != tokenEnd || !value) return 0;
            *startTime = (uint64_t)value;
            return 1;
        }
        p = tokenEnd;
    }
    return 0;
}

static int ph_read_pid_namespace(int pid, uint64_t* device, uint64_t* inode)
{
    if (device) *device = 0;
    if (inode) *inode = 0;
    if (pid <= 0 || !device || !inode) return 0;

    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/ns/pid", pid);
    struct stat st;
    if (stat(path, &st) != 0 || !st.st_ino) return 0;
    *device = (uint64_t)st.st_dev;
    *inode = (uint64_t)st.st_ino;
    return 1;
}

static int ph_capture_linux_identity(int pid, PhLinuxProcessIdentity* identity)
{
    if (!identity) return 0;
    memset(identity, 0, sizeof(*identity));
    identity->pid = pid;
    identity->hostPid = -1;
    identity->pidfd = -1;
    if (pid <= 0) return 0;

    int pidfd = ph_pidfd_open_compat((pid_t)pid);
    if (pidfd < 0) return 0;
    (void)fcntl(pidfd, F_SETFD, fcntl(pidfd, F_GETFD, 0) | FD_CLOEXEC);

    int hostPid = -1, namespacePid = -1;
    uint64_t start1 = 0, start2 = 0;
    uint64_t dev1 = 0, dev2 = 0, ino1 = 0, ino2 = 0;
    int ok = ph_pidfd_target_pids(pidfd, &hostPid, &namespacePid) &&
             (namespacePid == pid || hostPid == pid) && hostPid > 0 &&
             ph_read_linux_start_time(hostPid, &start1) &&
             ph_read_pid_namespace(hostPid, &dev1, &ino1) &&
             ph_read_linux_start_time(hostPid, &start2) &&
             ph_read_pid_namespace(hostPid, &dev2, &ino2) &&
             start1 == start2 && dev1 == dev2 && ino1 == ino2;
    if (!ok) {
        close(pidfd);
        return 0;
    }

    identity->pidfd = pidfd;
    identity->hostPid = hostPid;
    identity->startTime = start1;
    identity->namespaceDevice = dev1;
    identity->namespaceInode = ino1;
    return 1;
}

static int ph_linux_identity_matches(int pidfd, int pid, int hostPid,
                                     uint64_t startTime,
                                     uint64_t namespaceDevice,
                                     uint64_t namespaceInode)
{
    int liveHostPid = -1, namespacePid = -1;
    uint64_t liveStart = 0, liveDevice = 0, liveInode = 0;
    return pidfd >= 0 && pid > 0 && hostPid > 0 && startTime &&
           namespaceInode &&
           ph_pidfd_target_pids(pidfd, &liveHostPid, &namespacePid) &&
           liveHostPid == hostPid &&
           (namespacePid == pid || liveHostPid == pid) &&
           ph_read_linux_start_time(hostPid, &liveStart) &&
           ph_read_pid_namespace(hostPid, &liveDevice, &liveInode) &&
           liveStart == startTime && liveDevice == namespaceDevice &&
           liveInode == namespaceInode;
}

static int ph_pidfd_is_ready(int pidfd)
{
    if (pidfd < 0) return 0;
    struct pollfd pfd;
    memset(&pfd, 0, sizeof(pfd));
    pfd.fd = pidfd;
    pfd.events = POLLIN;
    int rc;
    do {
        rc = poll(&pfd, 1, 0);
    } while (rc < 0 && errno == EINTR);
    return rc > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL));
}

static uint64_t ph_reaper_epoll_tag(DWORD pid, int fd)
{
    return ((uint64_t)(uint32_t)pid << 32) | (uint32_t)fd;
}

static DWORD ph_reaper_epoll_tag_pid(uint64_t tag)
{
    return (DWORD)(tag >> 32);
}

static int ph_reaper_epoll_tag_fd(uint64_t tag)
{
    return (int)(uint32_t)tag;
}

static void ph_reaper_notify_exit(DWORD pid, int expectedFd)
{
    DWORD exitCode = STILL_ACTIVE;
    DWORD rawStatus = 0;
    __atomic_add_fetch(&g_ProcessHostReaperPolls, 1u, __ATOMIC_RELAXED);
    if (ph_reap_exact_pidfd(pid, expectedFd, &exitCode, &rawStatus) > 0) {
        int shouldNotify = 0;
        pthread_mutex_lock(&g_ProcessHostLock);
        MyProcessHostEntry* e = ph_find_locked(pid);
        if (e && !e->exitNotified) {
            e->exitNotified = 1;
            shouldNotify = 1;
        }
        pthread_mutex_unlock(&g_ProcessHostLock);
        if (shouldNotify) {
            __atomic_add_fetch(&g_ProcessHostReaperReaps, 1u, __ATOMIC_RELAXED);
            MyWinNotifyProcessHostExit(pid, exitCode, rawStatus);
            __atomic_add_fetch(&g_ProcessHostReaperNotifications, 1u, __ATOMIC_RELAXED);
        }
    }
}

static void ph_reaper_kick_signal_pipe(void)
{
    int fd = g_ProcessHostReaperSigPipe[1];
    if (fd >= 0) {
        unsigned char b = 0x7fu;
        if (write(fd, &b, 1) < 0) { /* wake byte is advisory */ }
    }
}

static void ph_reaper_sigchld_handler(int signo)
{
    (void)signo;
    ph_reaper_kick_signal_pipe();
}

static void ph_reaper_drain_signal_pipe(void)
{
    int fd = g_ProcessHostReaperSigPipe[0];
    if (fd < 0) return;
    unsigned char buf[128];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n > 0) continue;
        if (n < 0 && errno == EINTR) continue;
        break;
    }
}

static void ph_reaper_scan_signal_children(void)
{
    DWORD pids[MYPROCESSHOST_MAX];
    int n = 0;
    pthread_mutex_lock(&g_ProcessHostLock);
    for (int i = 0; i < MYPROCESSHOST_MAX && n < MYPROCESSHOST_MAX; ++i) {
        MyProcessHostEntry* e = &g_ProcessHost[i];
        if (e->valid && e->state == MYPROCESSHOST_STATE_RUNNING && e->reapFd < 0)
            pids[n++] = e->myPid;
    }
    pthread_mutex_unlock(&g_ProcessHostLock);

    __atomic_add_fetch(&g_ProcessHostReaperSignalScans, 1u, __ATOMIC_RELAXED);
    for (int i = 0; i < n; ++i)
        ph_reaper_notify_exit(pids[i], -1);
}

/* Reap dead-owner shm after child exits, with a short debounce for exit bursts. */
static void ph_shm_scavenge_debounced(void)
{
    static DWORD lastMs;
    DWORD now = ph_now_ms();
    if (lastMs && now - lastMs < 2000u) return;
    lastMs = now;
    (void)MyOsShmScavengeDeadOwnerSegments();
}

static void* ph_reaper_main(void* arg)
{
    (void)arg;
    /* one-shot startup scavenge: residue from a previous session */
    ph_shm_scavenge_debounced();
    for (;;) {
        int epfd = __atomic_load_n(&g_ProcessHostReaperEpollFd, __ATOMIC_ACQUIRE);
        if (epfd < 0) {
            struct timespec ts = { 0, 1000000L };
            nanosleep(&ts, NULL);
            continue;
        }

        struct epoll_event evs[64];
        int n = epoll_wait(epfd, evs, (int)(sizeof(evs) / sizeof(evs[0])), -1);
        if (n < 0) {
            if (errno == EINTR) continue;
            struct timespec ts = { 0, 1000000L };
            nanosleep(&ts, NULL);
            continue;
        }

        for (int i = 0; i < n; ++i) {
            if (evs[i].data.u64 == PH_REAPER_SIGCHLD_TAG) {
                ph_reaper_drain_signal_pipe();
                __atomic_add_fetch(&g_ProcessHostReaperSignalWakes, 1u, __ATOMIC_RELAXED);
                ph_reaper_scan_signal_children();
                continue;
            }

            DWORD pid = ph_reaper_epoll_tag_pid(evs[i].data.u64);
            int fd = ph_reaper_epoll_tag_fd(evs[i].data.u64);
            int valid = 0;
            pthread_mutex_lock(&g_ProcessHostLock);
            MyProcessHostEntry* e = ph_find_locked(pid);
            if (e && e->valid && e->state == MYPROCESSHOST_STATE_RUNNING && e->reapFd == fd) {
                e->reapReadyEvents++;
                valid = 1;
            } else {
                __atomic_add_fetch(&g_ProcessHostReaperLostEvents, 1u, __ATOMIC_RELAXED);
            }
            pthread_mutex_unlock(&g_ProcessHostLock);
            if (!valid) continue;
            __atomic_add_fetch(&g_ProcessHostReaperEpollEvents, 1u, __ATOMIC_RELAXED);
            ph_reaper_notify_exit(pid, fd);
        }
        ph_shm_scavenge_debounced();
    }
    return NULL;
}

static void ph_reaper_ensure(void)
{
    pthread_mutex_lock(&g_ProcessHostReaperStartLock);
    if (!g_ProcessHostReaperStarted) {
        int epfd = epoll_create1(EPOLL_CLOEXEC);
        if (epfd >= 0) {
            int sp[2] = { -1, -1 };
            if (pipe(sp) == 0) {
                (void)ph_set_nonblocking(sp[0]);
                (void)ph_set_nonblocking(sp[1]);
                (void)fcntl(sp[0], F_SETFD, fcntl(sp[0], F_GETFD, 0) | FD_CLOEXEC);
                (void)fcntl(sp[1], F_SETFD, fcntl(sp[1], F_GETFD, 0) | FD_CLOEXEC);
                g_ProcessHostReaperSigPipe[0] = sp[0];
                g_ProcessHostReaperSigPipe[1] = sp[1];

                struct epoll_event sev;
                memset(&sev, 0, sizeof(sev));
                sev.events = EPOLLIN | EPOLLERR | EPOLLHUP;
                sev.data.u64 = PH_REAPER_SIGCHLD_TAG;
                if (epoll_ctl(epfd, EPOLL_CTL_ADD, sp[0], &sev) != 0) {
                    close(sp[0]); close(sp[1]);
                    g_ProcessHostReaperSigPipe[0] = -1;
                    g_ProcessHostReaperSigPipe[1] = -1;
                }

                struct sigaction sa;
                memset(&sa, 0, sizeof(sa));
                sa.sa_handler = ph_reaper_sigchld_handler;
                sigemptyset(&sa.sa_mask);
                sa.sa_flags = SA_RESTART | SA_NOCLDSTOP;
                (void)sigaction(SIGCHLD, &sa, NULL);
            }

            __atomic_store_n(&g_ProcessHostReaperEpollFd, epfd, __ATOMIC_RELEASE);
            if (pthread_create(&g_ProcessHostReaperThread, NULL, ph_reaper_main, NULL) == 0) {
                pthread_detach(g_ProcessHostReaperThread);
                __atomic_store_n(&g_ProcessHostReaperStarted, 1, __ATOMIC_RELEASE);
            } else {
                close(epfd);
                __atomic_store_n(&g_ProcessHostReaperEpollFd, -1, __ATOMIC_RELEASE);
            }
        }
    }
    pthread_mutex_unlock(&g_ProcessHostReaperStartLock);
}

BOOL MyProcessHostAsyncReaperActive(void)
{
    return __atomic_load_n(&g_ProcessHostReaperStarted, __ATOMIC_ACQUIRE) ? TRUE : FALSE;
}

static int ph_state_is_final(DWORD state)
{
    return state == MYPROCESSHOST_STATE_EXITED ||
           state == MYPROCESSHOST_STATE_REAPED ||
           state == MYPROCESSHOST_STATE_LOST ||
           state == MYPROCESSHOST_STATE_KILLED;
}

static int ph_entry_has_ipc_resources_locked(const MyProcessHostEntry* e)
{
    /* v848: this predicate is used by final-resource sweep/reclaim as well as
       the older IPC audit name.  A pidfd is a finalization resource too: if it
       remains open on a final ProcessHost entry, the slot must not be reclaimed. */
    return e && (e->ipcFd >= 0 || e->sharedFd >= 0 || e->shared != NULL || e->sharedName[0] != 0 || e->reapFd >= 0);
}

static void ph_freestack_init_locked(void)
{
    if (g_ProcessHostFreeInit) return;
    g_ProcessHostFreeTop = 0;
    for (int i = MYPROCESSHOST_MAX - 1; i >= 0; --i) g_ProcessHostFreeStack[g_ProcessHostFreeTop++] = i;
    g_ProcessHostFreeInit = 1;
}

static int ph_pop_free_locked(void)
{
    ph_freestack_init_locked();
    if (g_ProcessHostFreeTop <= 0) return -1;
    return g_ProcessHostFreeStack[--g_ProcessHostFreeTop];
}

static inline DWORD ph_pid_hash(DWORD pid)
{
    DWORD h = pid ? pid : 1u;
    h *= 2654435761u;
    h ^= h >> 16;
    return h ? h : 1u;
}

static inline int ph_pid_bucket(DWORD hash)
{
    return (int)(hash & MYPROCESSHOST_PID_HASH_MASK);
}

static void ph_hash_insert_locked(int idx)
{
    if (idx < 0 || idx >= MYPROCESSHOST_MAX || !g_ProcessHost[idx].valid || !g_ProcessHost[idx].myPid) return;
    DWORD h = ph_pid_hash(g_ProcessHost[idx].myPid);
    int b = ph_pid_bucket(h);
    g_ProcessHost[idx].pidHash = h;
    g_ProcessHost[idx].pidHashNext = g_ProcessHostPidHash[b];
    g_ProcessHostPidHash[b] = idx + 1;
}

static void ph_hash_remove_locked(int idx)
{
    if (idx < 0 || idx >= MYPROCESSHOST_MAX || !g_ProcessHost[idx].pidHash) return;
    int b = ph_pid_bucket(g_ProcessHost[idx].pidHash);
    int* link = &g_ProcessHostPidHash[b];
    while (*link) {
        int cur = *link - 1;
        if (cur == idx) { *link = g_ProcessHost[cur].pidHashNext; break; }
        link = &g_ProcessHost[cur].pidHashNext;
    }
    g_ProcessHost[idx].pidHash = 0;
    g_ProcessHost[idx].pidHashNext = 0;
}

static void ph_init_slot_locked(int idx, DWORD myPid)
{
    if (idx < 0 || idx >= MYPROCESSHOST_MAX) return;
    memset(&g_ProcessHost[idx], 0, sizeof(g_ProcessHost[idx]));
    g_ProcessHost[idx].valid = 1;
    g_ProcessHost[idx].myPid = myPid;
    g_ProcessHost[idx].ipcFd = -1;
    g_ProcessHost[idx].surfaceDmabufFd = -1;
    g_ProcessHost[idx].sharedFd = -1;
    g_ProcessHost[idx].reapFd = -1;
    ph_hash_insert_locked(idx);
}

static void ph_reaper_unregister_locked(MyProcessHostEntry* e)
{
    if (!e || e->reapFd < 0) return;
    int fd = e->reapFd;
    e->reapFd = -1;
    e->reapFdRegistered = 0;

    int epfd = __atomic_load_n(&g_ProcessHostReaperEpollFd, __ATOMIC_ACQUIRE);
    if (epfd >= 0) (void)epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL);
    (void)close(fd);
    __atomic_add_fetch(&g_ProcessHostReaperPidfdUnregisters, 1u, __ATOMIC_RELAXED);
}

static void ph_cleanup_ipc_resources_locked(MyProcessHostEntry* e, const char* why)
{
    if (!e) return;

    int had = ph_entry_has_ipc_resources_locked(e);
    int errors = 0;

    ph_reaper_unregister_locked(e);

    if (e->ipcFd >= 0) {
        ph_ipc_epoll_unregister(e->ipcFd);
        if (close(e->ipcFd) != 0) errors++;
        e->ipcFd = -1;
    }
    if (e->surfaceDmabufFd >= 0) {
        if (close(e->surfaceDmabufFd) != 0) errors++;
        e->surfaceDmabufFd = -1;
    }
    e->surfaceDmabufReady = 0;
    e->surfaceDmabufFdSeen = 0;
    e->surfaceDmabufWidth = 0;
    e->surfaceDmabufHeight = 0;
    e->surfaceDmabufStride = 0;
    e->surfaceDmabufFormat = 0;
    if (e->shared) {
        if (munmap(e->shared, sizeof(MyProcessIpcShared)) != 0) errors++;
        e->shared = NULL;
    }
    if (e->sharedFd >= 0) {
        if (close(e->sharedFd) != 0) errors++;
        e->sharedFd = -1;
    }
    if (e->sharedName[0]) {
        if (shm_unlink(e->sharedName) != 0 && errno != ENOENT) errors++;
        e->sharedName[0] = '\0';
    }

    if (had) {
        e->cleanupCount++;
        e->resourcesClosed = 1;
        if (errors) e->cleanupErrorCount += (DWORD)errors;
        snprintf(e->lastEvent, sizeof(e->lastEvent), "%s; ipc resources closed err=%d",
                 why && why[0] ? why : "finalized", errors);
    }
}

static MyProcessHostEntry* ph_find_locked(DWORD myPid)
{
    if (!myPid) return NULL;
    DWORD h = ph_pid_hash(myPid);
    int b = ph_pid_bucket(h);
    for (int link = g_ProcessHostPidHash[b]; link; link = g_ProcessHost[link - 1].pidHashNext) {
        int idx = link - 1;
        if (idx >= 0 && idx < MYPROCESSHOST_MAX && g_ProcessHost[idx].valid &&
            g_ProcessHost[idx].pidHash == h && g_ProcessHost[idx].myPid == myPid) return &g_ProcessHost[idx];
    }
    return NULL;
}

static MyProcessHostEntry* ph_alloc_locked(DWORD myPid)
{
    MyProcessHostEntry* e = ph_find_locked(myPid);
    if (e) return e;
    int freeIdx = ph_pop_free_locked();
    if (freeIdx >= 0) {
        ph_init_slot_locked(freeIdx, myPid);
        return &g_ProcessHost[freeIdx];
    }

    /* v184: ProcessHost is an internal fork/exec tracker, not a Win32
       object-lifetime owner.  Finalized entries with closed IPC resources may
       be reclaimed when the fixed table is exhausted.  Running/final-open
       entries are never recycled. */
    for (int i = 0; i < MYPROCESSHOST_MAX; i++) {
        if (g_ProcessHost[i].valid && ph_state_is_final(g_ProcessHost[i].state) &&
            !ph_entry_has_ipc_resources_locked(&g_ProcessHost[i])) {
            ph_hash_remove_locked(i);
            ph_init_slot_locked(i, myPid);
            g_ProcessHostReclaimedSlots++;
            return &g_ProcessHost[i];
        }
    }
    return NULL;
}

static DWORD ph_raw_status_from_siginfo(const siginfo_t* si)
{
    if (!si) return 0;
    if (si->si_code == CLD_EXITED)
        return ((DWORD)si->si_status & 0xffu) << 8;
    if (si->si_code == CLD_DUMPED)
        return ((DWORD)si->si_status & 0x7fu) | 0x80u;
    if (si->si_code == CLD_KILLED)
        return (DWORD)si->si_status & 0x7fu;
    return 0;
}

static int ph_reap_exact_pidfd(DWORD pid, int expectedFd,
                               DWORD* exitCode, DWORD* rawStatus)
{
    int pidfd = -1;
    int linuxPid = 0;
    int hostPid = 0;
    uint64_t identitySerial = 0;
    uint64_t startTime = 0;
    uint64_t namespaceDevice = 0;
    uint64_t namespaceInode = 0;
    int finalKind = 0; /* 1 = status captured, 2 = exact pidfd dead/status unavailable. */
    DWORD capturedRaw = 0;
    DWORD capturedExit = 0;

    if (exitCode) *exitCode = STILL_ACTIVE;
    if (rawStatus) *rawStatus = 0;

    pthread_mutex_lock(&g_ProcessHostLock);
    MyProcessHostEntry* e = ph_find_locked(pid);
    if (!e) {
        pthread_mutex_unlock(&g_ProcessHostLock);
        return -1;
    }
    if (ph_state_is_final(e->state)) {
        if (exitCode) *exitCode = e->exitCode;
        if (rawStatus) *rawStatus = e->rawStatus;
        pthread_mutex_unlock(&g_ProcessHostLock);
        return 1;
    }
    if (e->state != MYPROCESSHOST_STATE_RUNNING || e->reapInProgress ||
        e->reapFd < 0 || (expectedFd >= 0 && e->reapFd != expectedFd)) {
        pthread_mutex_unlock(&g_ProcessHostLock);
        return 0;
    }

    pidfd = e->reapFd;
    linuxPid = e->linuxPid;
    hostPid = e->hostPid;
    identitySerial = e->identitySerial;
    startTime = e->linuxStartTime;
    namespaceDevice = e->pidNamespaceDevice;
    namespaceInode = e->pidNamespaceInode;
    e->reapInProgress = 1;
    pthread_mutex_unlock(&g_ProcessHostLock);

    int ready = ph_pidfd_is_ready(pidfd);
    int targetHostPid = -1, targetNamespacePid = -1;
    int targetKnown = ph_pidfd_target_pids(pidfd, &targetHostPid,
                                          &targetNamespacePid);
    int identityMatches = ph_linux_identity_matches(pidfd, linuxPid, hostPid,
                                                    startTime,
                                                    namespaceDevice,
                                                    namespaceInode);

    if (ready && (identityMatches || (targetKnown && targetHostPid == -1))) {
        siginfo_t peek;
        memset(&peek, 0, sizeof(peek));
        errno = 0;
        int rc = waitid((idtype_t)3, (id_t)pidfd, &peek,
                        WEXITED | WNOHANG | WNOWAIT);
        if (rc == 0 && peek.si_pid != 0) {
            siginfo_t consume;
            memset(&consume, 0, sizeof(consume));
            /* The WNOWAIT result above is already the authoritative status.
               This second call only consumes the zombie; no other ProcessHost
               path can enter waitid while reapInProgress is set. */
            (void)waitid((idtype_t)3, (id_t)pidfd, &consume,
                         WEXITED | WNOHANG);
            capturedRaw = ph_raw_status_from_siginfo(&peek);
            capturedExit = peek.si_code == CLD_EXITED
                         ? (DWORD)peek.si_status
                         : (DWORD)(128 + peek.si_status);
            finalKind = 1;
        } else if (rc < 0 && errno == ECHILD) {
            /* pidfd readiness proves this exact process is dead even if some
               foreign owner already consumed its wait status. */
            finalKind = 2;
        }
    }

    pthread_mutex_lock(&g_ProcessHostLock);
    e = ph_find_locked(pid);
    if (!e || e->identitySerial != identitySerial || e->reapFd != pidfd ||
        e->linuxPid != linuxPid || e->hostPid != hostPid ||
        e->state != MYPROCESSHOST_STATE_RUNNING) {
        pthread_mutex_unlock(&g_ProcessHostLock);
        return 0;
    }

    if (!finalKind) {
        e->reapInProgress = 0;
        if (ready && targetKnown && targetHostPid >= 0 && !identityMatches)
            snprintf(e->lastEvent, sizeof(e->lastEvent),
                     "pidfd identity mismatch; finalization denied");
        pthread_mutex_unlock(&g_ProcessHostLock);
        return 0;
    }

    ph_drain_ipc_locked(e);
    e->rawStatus = capturedRaw;
    if (finalKind == 1)
        e->exitCode = e->ipcExitReport ? e->exitCode : capturedExit;
    else
        e->exitCode = e->ipcExitReport ? e->exitCode : 0u;
    e->state = finalKind == 1
             ? (e->terminateRequested ? MYPROCESSHOST_STATE_KILLED
                                      : MYPROCESSHOST_STATE_REAPED)
             : MYPROCESSHOST_STATE_LOST;
    e->exitMs = ph_now_ms();
    e->reapCount++;
    e->reapInProgress = 0;
    if (e->shared)
        snprintf(e->lastKernelStatus, sizeof(e->lastKernelStatus), "%s",
                 e->shared->kernel_status);
    snprintf(e->lastEvent, sizeof(e->lastEvent),
             finalKind == 1
             ? "pidfd waitid reaped status=0x%x exit=%u ipc=%u"
             : "pidfd confirmed exit; wait status unavailable ipc=%u",
             (unsigned)e->rawStatus, e->exitCode, e->ipcMessages);
    ph_cleanup_ipc_resources_locked(e,
        finalKind == 1 ? "pidfd waitid reaped" : "pidfd confirmed lost");
    if (exitCode) *exitCode = e->exitCode;
    if (rawStatus) *rawStatus = e->rawStatus;
    pthread_mutex_unlock(&g_ProcessHostLock);
    return 1;
}

static void ph_shared_snapshot_locked(const MyProcessHostEntry* e, MyProcessHostInfo* out)
{
    if (!e || !out || !e->shared) return;
    const MyProcessIpcShared* sh = e->shared;

    out->shared_heartbeat = sh->heartbeat;
    out->shared_child_pid = sh->child_pid;
    out->shared_argc = sh->argc;
    out->shared_exit_code = sh->exit_code;
    snprintf(out->shared_status, sizeof(out->shared_status), "%s", sh->status);
    snprintf(out->shared_argv_preview, sizeof(out->shared_argv_preview), "%s", sh->argv_preview);
    if (sh->fileapi_inherit_enabled || sh->fileapi_inherit_status[0]) {
        out->fileapi_inherit_enabled = sh->fileapi_inherit_enabled;
        out->fileapi_inherit_count = sh->fileapi_inherit_count;
        out->fileapi_inherit_child_fd_count = sh->fileapi_inherit_child_fd_count;
        out->fileapi_inherit_child_fd_open_count = sh->fileapi_inherit_child_fd_open_count;
        out->fileapi_inherit_child_fd_no_cloexec_count = sh->fileapi_inherit_child_fd_no_cloexec_count;
        snprintf(out->fileapi_inherit_manifest_path, sizeof(out->fileapi_inherit_manifest_path), "%s", sh->fileapi_inherit_manifest_path);
        snprintf(out->fileapi_inherit_manifest_text_preview, sizeof(out->fileapi_inherit_manifest_text_preview), "%s", sh->fileapi_inherit_manifest_text_preview);
        snprintf(out->fileapi_inherit_fd_text, sizeof(out->fileapi_inherit_fd_text), "%s", sh->fileapi_inherit_fd_text);
        snprintf(out->fileapi_inherit_status, sizeof(out->fileapi_inherit_status), "%s", sh->fileapi_inherit_status);
    }

    /* v496: MyProcessHostGetInfo is the WM's snapshot boundary.  The child
       writes the real SDK/runtime/GDI state into the shared section; if this
       helper only copies the host-side counters, the renderer always sees
       gdi_enabled/calc_enabled/runtime counters as zero and falls back to the
       old v70 proxy panel even though the child painted successfully. */
    out->gui_create_request = sh->gui_request;
    out->gui_create_ack = sh->gui_ack;
    out->gui_hwnd = sh->gui_hwnd;
    out->gui_window_index = sh->gui_window_index;
    out->gui_initial_ready = sh->gui_initial_ready;
    out->gui_initial_ready_hwnd = sh->gui_initial_ready_hwnd;
    out->gui_x = sh->gui_x;
    out->gui_y = sh->gui_y;
    out->gui_w = sh->gui_w;
    out->gui_h = sh->gui_h;
    out->gui_class_style = sh->gui_class_style;
    snprintf(out->gui_class, sizeof(out->gui_class), "%s", sh->gui_class);
    snprintf(out->gui_title, sizeof(out->gui_title), "%s", sh->gui_title);

    if (sh->gui_msg_sent > out->gui_msg_sent) out->gui_msg_sent = sh->gui_msg_sent;
    out->gui_msg_received = sh->gui_msg_received;
    if (sh->gui_msg_dispatched > out->gui_msg_dispatched) out->gui_msg_dispatched = sh->gui_msg_dispatched;
    out->gui_post_request = sh->gui_post_request;
    out->gui_post_ack = sh->gui_post_ack;
    out->gui_close_seen = sh->gui_close_seen;
    out->gui_last_hwnd = sh->gui_last_hwnd;
    out->gui_last_msg = sh->gui_last_msg;
    out->gui_last_wparam_lo = (DWORD)(sh->gui_last_wparam & 0xffffffffu);
    out->gui_last_lparam_lo = (DWORD)(sh->gui_last_lparam & 0xffffffffu);
    snprintf(out->gui_last_text, sizeof(out->gui_last_text), "%s", sh->gui_last_text);

    out->gui_runtime_api_calls = sh->gui_runtime_api_calls;
    out->gui_register_class_calls = sh->gui_register_class_calls;
    out->gui_create_window_calls = sh->gui_create_window_calls;
    out->gui_get_message_calls = sh->gui_get_message_calls;
    out->gui_dispatch_message_calls = sh->gui_dispatch_message_calls;
    out->gui_destroy_window_calls = sh->gui_destroy_window_calls;
    if (sh->gui_destroy_request > out->gui_destroy_request) out->gui_destroy_request = sh->gui_destroy_request;
    if (sh->gui_destroy_ack > out->gui_destroy_ack) out->gui_destroy_ack = sh->gui_destroy_ack;
    snprintf(out->gui_runtime_status, sizeof(out->gui_runtime_status), "%s", sh->gui_runtime_status);

    out->calc_enabled = sh->calc_enabled;
    out->calc_revision = sh->calc_revision;
    out->calc_button_hits = sh->calc_button_hits;
    snprintf(out->calc_display, sizeof(out->calc_display), "%s", sh->calc_display);
    snprintf(out->calc_opline, sizeof(out->calc_opline), "%s", sh->calc_opline);
    snprintf(out->calc_last_button, sizeof(out->calc_last_button), "%s", sh->calc_last_button);
    snprintf(out->calc_history_preview, sizeof(out->calc_history_preview), "%s", sh->calc_history_preview);

    out->editor_enabled = sh->editor_enabled;
    out->editor_revision = sh->editor_revision;
    out->editor_chars_typed = sh->editor_chars_typed;
    out->editor_keydowns = sh->editor_keydowns;
    out->editor_cursor = sh->editor_cursor;
    out->editor_length = sh->editor_length;
    out->editor_dirty = sh->editor_dirty;
    out->editor_scroll_line = sh->editor_scroll_line;
    snprintf(out->editor_path, sizeof(out->editor_path), "%s", sh->editor_path);
    snprintf(out->editor_name, sizeof(out->editor_name), "%s", sh->editor_name);
    snprintf(out->editor_status, sizeof(out->editor_status), "%s", sh->editor_status);
    snprintf(out->editor_preview, sizeof(out->editor_preview), "%s", sh->editor_preview);

    out->paint_enabled = sh->paint_enabled;
    out->paint_revision = sh->paint_revision;
    out->paint_segments = sh->paint_segments;
    out->paint_mouse_down = sh->paint_mouse_down;
    out->paint_capture_count = sh->paint_capture_count;
    out->paint_release_count = sh->paint_release_count;
    out->paint_move_count = sh->paint_move_count;
    out->paint_clear_count = sh->paint_clear_count;
    out->paint_last_x = sh->paint_last_x;
    out->paint_last_y = sh->paint_last_y;
    snprintf(out->paint_status, sizeof(out->paint_status), "%s", sh->paint_status);

    out->clip_enabled = sh->clip_enabled;
    out->clip_request = sh->clip_request;
    out->clip_ack = sh->clip_ack;
    out->clip_op = sh->clip_op;
    out->clip_ok = sh->clip_ok;
    out->clip_set_count = sh->clip_set_count;
    out->clip_get_count = sh->clip_get_count;
    out->clip_clear_count = sh->clip_clear_count;
    out->clip_open_count = sh->clip_open_count;
    out->clip_close_count = sh->clip_close_count;
    snprintf(out->clip_text, sizeof(out->clip_text), "%s", sh->clip_text);
    snprintf(out->clip_local_text, sizeof(out->clip_local_text), "%s", sh->clip_local_text);
    snprintf(out->clip_status, sizeof(out->clip_status), "%s", sh->clip_status);

    out->menu_enabled = sh->menu_enabled;
    out->menu_request = sh->menu_request;
    out->menu_ack = sh->menu_ack;
    out->menu_op = sh->menu_op;
    out->menu_ok = sh->menu_ok;
    out->menu_create_count = sh->menu_create_count;
    out->menu_append_count = sh->menu_append_count;
    out->menu_set_count = sh->menu_set_count;
    out->menu_popup_count = sh->menu_popup_count;
    out->menu_command_count = sh->menu_command_count;
    out->accel_count = sh->accel_count;
    out->accel_translate_count = sh->accel_translate_count;
    out->menu_last_handle = sh->menu_last_handle;
    out->menu_last_command = sh->menu_last_command;
    snprintf(out->menu_status, sizeof(out->menu_status), "%s", sh->menu_status);

    out->kernel_enabled = sh->kernel_enabled;
    /* v643: the monitor lanes read the broker-maintained mirror of the most
       recently completed transaction - the live lanes are per-slot now. */
    out->kernel_request = sh->kernel_mirror.request;
    out->kernel_ack = sh->kernel_mirror.ack;
    out->kernel_op = sh->kernel_mirror.op;
    out->kernel_ok = sh->kernel_mirror.ok;
    out->kernel_error = sh->kernel_mirror.error;
    out->kernel_handle = sh->kernel_mirror.handle;
    out->kernel_result = sh->kernel_mirror.result;
    out->kernel_access = sh->kernel_mirror.access;
    out->kernel_flags = sh->kernel_mirror.flags;
    out->kernel_timeout = sh->kernel_mirror.timeout;
    out->kernel_count = sh->kernel_mirror.count;
    out->kernel_wait_all = sh->kernel_mirror.wait_all;
    snprintf(out->kernel_name, sizeof(out->kernel_name), "%s", sh->kernel_mirror.name);
    snprintf(out->kernel_status, sizeof(out->kernel_status), "%s", sh->kernel_status[0] ? sh->kernel_status : e->lastKernelStatus);

    out->child_hwnd_request = sh->child_hwnd_request;
    out->child_hwnd_ack = sh->child_hwnd_ack;
    out->child_hwnd_created = sh->child_hwnd_created;
    out->child_hwnd_count = sh->child_hwnd_count;
    out->child_hwnd_parent = sh->child_hwnd_parent;
    out->child_hwnd_last = sh->child_hwnd_last;
    out->child_hwnd_last_id = sh->child_hwnd_last_id;
    out->child_hwnd_last_msg = sh->child_hwnd_last_msg;
    out->child_hwnd_command_count = sh->child_hwnd_command_count;
    out->child_hwnd_click_count = sh->child_hwnd_click_count;
    snprintf(out->child_hwnd_status, sizeof(out->child_hwnd_status), "%s", sh->child_hwnd_status);

    out->drop_enabled = sh->drop_enabled;
    out->drop_request = sh->drop_request;
    out->drop_ack = sh->drop_ack;
    out->drop_received_count = sh->drop_received_count;
    out->drop_count = sh->drop_count;
    out->drop_last_hwnd = sh->drop_last_hwnd;
    out->drop_last_hdrop = sh->drop_last_hdrop;
    out->drop_point_x = sh->drop_point_x;
    out->drop_point_y = sh->drop_point_y;
    memcpy(out->drop_paths, sh->drop_paths, sizeof(out->drop_paths));
    snprintf(out->drop_status, sizeof(out->drop_status), "%s", sh->drop_status);

    out->copydata_enabled = sh->copydata_enabled;
    out->copydata_request = sh->copydata_request;
    out->copydata_ack = sh->copydata_ack;
    out->copydata_received_count = sh->copydata_received_count;
    out->copydata_last_hwnd = sh->copydata_last_hwnd;
    out->copydata_dwData = sh->copydata_dwData;
    out->copydata_cbData = sh->copydata_cbData;
    memcpy(out->copydata_bytes, sh->copydata_bytes, sizeof(out->copydata_bytes));
    snprintf(out->copydata_status, sizeof(out->copydata_status), "%s", sh->copydata_status);

    out->msgmarshal_enabled = sh->msgmarshal_enabled;
    out->msgmarshal_request = sh->msgmarshal_request;
    out->msgmarshal_ack = sh->msgmarshal_ack;
    out->msgmarshal_received_count = sh->msgmarshal_received_count;
    out->msgmarshal_last_hwnd = sh->msgmarshal_last_hwnd;
    out->msgmarshal_last_msg = sh->msgmarshal_last_msg;
    out->msgmarshal_kind = sh->msgmarshal_kind;
    out->msgmarshal_flags = sh->msgmarshal_flags;
    out->msgmarshal_wparam = sh->msgmarshal_wparam;
    out->msgmarshal_lparam = sh->msgmarshal_lparam;
    out->msgmarshal_cb_in = sh->msgmarshal_cb_in;
    out->msgmarshal_cb_out = sh->msgmarshal_cb_out;
    out->msgmarshal_cb_copied = sh->msgmarshal_cb_copied;
    out->msgmarshal_cb_returned = sh->msgmarshal_cb_returned;
    out->msgmarshal_result = sh->msgmarshal_result;
    snprintf(out->msgmarshal_text, sizeof(out->msgmarshal_text), "%s", sh->msgmarshal_text);
    memcpy(out->msgmarshal_bytes, sh->msgmarshal_bytes, sizeof(out->msgmarshal_bytes));
    snprintf(out->msgmarshal_status, sizeof(out->msgmarshal_status), "%s", sh->msgmarshal_status);

    out->gdi_enabled = sh->gdi_enabled;
    out->gdi_sequence = sh->gdi_sequence;
    out->gdi_paint_count = sh->gdi_paint_count;
    DWORD cmdCount = sh->gdi_command_count;
    if (cmdCount > MYOS_GDI_MAX_COMMANDS) cmdCount = MYOS_GDI_MAX_COMMANDS;
    out->gdi_command_count = cmdCount;
    out->gdi_client_w = sh->gdi_client_w;
    out->gdi_client_h = sh->gdi_client_h;
    out->gdi_last_msg = sh->gdi_last_msg;
    snprintf(out->gdi_status, sizeof(out->gdi_status), "%s", sh->gdi_status);
    if (cmdCount) memcpy(out->gdi_commands, sh->gdi_commands, (size_t)cmdCount * sizeof(out->gdi_commands[0]));
    DWORD blobCount = sh->gdi_blob_count;
    if (blobCount > MYOS_GDI_MAX_TEXTURE_BLOBS) blobCount = MYOS_GDI_MAX_TEXTURE_BLOBS;
    out->gdi_blob_count = blobCount;
    out->gdi_blob_sequence = sh->gdi_blob_sequence;
    if (blobCount) memcpy(out->gdi_blobs, sh->gdi_blobs, (size_t)blobCount * sizeof(out->gdi_blobs[0]));

    out->surface_enabled = sh->surface_enabled;
    out->surface_mapped = sh->surface_mapped;
    out->surface_width = sh->surface_width;
    out->surface_height = sh->surface_height;
    out->surface_stride = sh->surface_stride;
    out->surface_format = sh->surface_format;
    out->surface_seq = sh->surface_seq;
    out->content_seq = sh->content_seq;
    out->surface_paint_count = sh->surface_paint_count;
    out->surface_dirty_left = sh->surface_dirty_left;
    out->surface_dirty_top = sh->surface_dirty_top;
    out->surface_dirty_right = sh->surface_dirty_right;
    out->surface_dirty_bottom = sh->surface_dirty_bottom;
    out->surface_map_size = sh->surface_map_size;
    out->surface_dmabuf_ready = sh->surface_dmabuf_ready;
    out->surface_dmabuf_fd_seen = sh->surface_dmabuf_fd_seen;
    out->surface_dmabuf_modifier = sh->surface_dmabuf_modifier;
    /* v861: the FD lane is host-owned after SCM_RIGHTS receive.  Do not let a
       stale shared-section scalar hide an already received DMA-BUF from the WM
       snapshot; strict VF2 submission duplicates e->surfaceDmabufFd directly. */
    if (e->surfaceDmabufReady && e->surfaceDmabufFd >= 0) {
        out->surface_dmabuf_ready = 1;
        if (e->surfaceDmabufFdSeen > out->surface_dmabuf_fd_seen)
            out->surface_dmabuf_fd_seen = e->surfaceDmabufFdSeen;
        out->surface_dmabuf_modifier = e->surfaceDmabufModifier;
        if ((!out->surface_width || !out->surface_height || !out->surface_stride) &&
            e->surfaceDmabufWidth && e->surfaceDmabufHeight && e->surfaceDmabufStride) {
            out->surface_width = e->surfaceDmabufWidth;
            out->surface_height = e->surfaceDmabufHeight;
            out->surface_stride = e->surfaceDmabufStride;
            out->surface_format = e->surfaceDmabufFormat ? e->surfaceDmabufFormat : MYOS_SURFACE_FORMAT_XRGB8888;
            if (!out->surface_dirty_right) out->surface_dirty_right = e->surfaceDmabufWidth;
            if (!out->surface_dirty_bottom) out->surface_dirty_bottom = e->surfaceDmabufHeight;
            if (!out->surface_seq) out->surface_seq = e->surfaceDmabufFdSeen ? e->surfaceDmabufFdSeen * 2u : 2u;
            if (!out->content_seq) out->content_seq = e->surfaceDmabufFdSeen ? e->surfaceDmabufFdSeen * 2u : 2u;
        }
    }
    snprintf(out->surface_map_name, sizeof(out->surface_map_name), "%s", sh->surface_map_name);
    snprintf(out->surface_status, sizeof(out->surface_status), "%s", sh->surface_status);
}

static void ph_fill_info_locked(const MyProcessHostEntry* e, MyProcessHostInfo* out)
{
    memset(out, 0, sizeof(*out));
    if (!e) return;
    out->my_pid = e->myPid;
    out->linux_pid = e->linuxPid;
    out->state = e->state;
    out->exit_code = e->exitCode;
    out->raw_status = e->rawStatus;
    out->poll_count = e->pollCount;
    out->reap_count = e->reapCount;
    out->kill_count = e->killCount;
    out->cleanup_count = e->cleanupCount;
    out->cleanup_error_count = e->cleanupErrorCount;
    out->resources_closed = e->resourcesClosed;
    out->start_ms = e->startMs;
    out->exit_ms = e->exitMs;
    snprintf(out->state_name, sizeof(out->state_name), "%s", MyProcessHostStateName(e->state));
    snprintf(out->image_name, sizeof(out->image_name), "%s", e->imageName);
    snprintf(out->last_event, sizeof(out->last_event), "%s", e->lastEvent);

    out->ipc_enabled = e->ipcEnabled ? 1u : 0u;
    out->ipc_fd = e->ipcFd >= 0 ? (DWORD)e->ipcFd : 0u;
    out->ipc_messages = e->ipcMessages;
    out->ipc_hello = e->ipcHello;
    out->ipc_exit_report = e->ipcExitReport;
    out->ipc_last_opcode = e->ipcLastOpcode;
    out->ipc_last_value = e->ipcLastValue;
    snprintf(out->ipc_last_text, sizeof(out->ipc_last_text), "%s", e->ipcLastText);
    snprintf(out->shared_name, sizeof(out->shared_name), "%s", e->sharedName);
    out->fileapi_inherit_enabled = e->fileapiInheritEnabled;
    out->fileapi_inherit_count = e->fileapiInheritCount;
    snprintf(out->fileapi_inherit_manifest_text_preview, sizeof(out->fileapi_inherit_manifest_text_preview), "%s", e->fileapiInheritManifestTextPreview);
    snprintf(out->fileapi_inherit_fd_text, sizeof(out->fileapi_inherit_fd_text), "%s", e->fileapiInheritFdText);
    snprintf(out->fileapi_inherit_status, sizeof(out->fileapi_inherit_status), "%s", e->fileapiInheritStatus);
    out->gui_create_request = e->guiCreateRequest;
    out->gui_create_consumed = e->guiCreateConsumed;
    out->gui_create_ack = e->guiCreateAck;
    out->gui_hwnd = e->guiHwnd;
    out->gui_window_index = e->guiWindowIndex;
    snprintf(out->gui_class, sizeof(out->gui_class), "%s", e->guiClass);
    snprintf(out->gui_title, sizeof(out->gui_title), "%s", e->guiTitle);
    out->gui_msg_sent = e->guiMsgSent;
    out->gui_msg_received = e->guiMsgReceived;
    out->gui_msg_dispatched = e->guiMsgDispatched;
    out->gui_post_request = e->guiPostRequest;
    out->gui_post_ack = e->guiPostAck;
    out->gui_close_seen = e->guiCloseSeen;
    out->gui_destroy_request = e->guiDestroyRequest;
    out->gui_destroy_ack = e->guiDestroyAck;
    out->child_hwnd_request = e->childCreateRequest + e->childBatchCreateRequest;
    out->child_hwnd_ack = e->childCreateAck ? e->childCreateAck : e->childBatchCreateAck;
    out->child_hwnd_created = e->childCreated;
    out->child_hwnd_parent = (DWORD)e->lastChildCreate.parent_hwnd;
    out->child_hwnd_last_id = e->lastChildCreate.id;
    snprintf(out->child_hwnd_status, sizeof(out->child_hwnd_status), "%s", e->shared ? e->shared->child_hwnd_status : "");
    if (e->shared) {
        out->kernel_enabled = e->shared->kernel_enabled;
        out->kernel_request = e->shared->kernel_mirror.request;
        out->kernel_ack = e->shared->kernel_mirror.ack;
        out->kernel_op = e->shared->kernel_mirror.op;
        out->kernel_ok = e->shared->kernel_mirror.ok;
        out->kernel_error = e->shared->kernel_mirror.error;
        out->kernel_handle = e->shared->kernel_mirror.handle;
        out->kernel_result = e->shared->kernel_mirror.result;
        snprintf(out->kernel_status, sizeof(out->kernel_status), "%s", e->shared->kernel_status);
    }
    out->gui_last_hwnd = (DWORD)e->lastWindowMsg.hwnd;
    out->gui_last_msg = (DWORD)e->lastWindowMsg.msg;
    out->gui_last_wparam_lo = (DWORD)((uintptr_t)e->lastWindowMsg.wparam & 0xffffffffu);
    out->gui_last_lparam_lo = (DWORD)((intptr_t)e->lastWindowMsg.lparam & 0xffffffffu);
    snprintf(out->gui_last_text, sizeof(out->gui_last_text), "%s", e->lastWindowMsg.text);
    ph_shared_snapshot_locked(e, out);
}

static int ph_set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}



static int ph_ready_lane_is_user32(DWORD lane)
{
    return (lane & MYPROCESSHOST_READY_USER32_CALL) != 0;
}

static void ph_ready_enqueue_lane_locked(MyProcessHostEntry* e, DWORD lane)
{
    if (!e || !e->valid || !e->myPid || !lane) return;
    e->brokerReadyMask |= lane;

    if (ph_ready_lane_is_user32(lane)) {
        e->readyUser32Events++;
        if (!e->readyUser32Queued && g_ProcessHostReadyUser32Count < MYPROCESSHOST_MAX) {
            g_ProcessHostReadyUser32Queue[g_ProcessHostReadyUser32Tail] = e->myPid;
            g_ProcessHostReadyUser32Tail = (g_ProcessHostReadyUser32Tail + 1u) % MYPROCESSHOST_MAX;
            g_ProcessHostReadyUser32Count++;
            e->readyUser32Queued = 1;
            g_ProcessHostReadyUser32Enqueues++;
        }
    }

    if (lane & MYPROCESSHOST_READY_PROXY_POST) {
        e->readyProxyEvents++;
        if (!e->readyProxyQueued && g_ProcessHostReadyProxyCount < MYPROCESSHOST_MAX) {
            g_ProcessHostReadyProxyQueue[g_ProcessHostReadyProxyTail] = e->myPid;
            g_ProcessHostReadyProxyTail = (g_ProcessHostReadyProxyTail + 1u) % MYPROCESSHOST_MAX;
            g_ProcessHostReadyProxyCount++;
            e->readyProxyQueued = 1;
            g_ProcessHostReadyProxyEnqueues++;
        }
    }
}

static BOOL ph_ready_take_lane_locked(DWORD lane, DWORD* lpProcessId)
{
    DWORD* q = ph_ready_lane_is_user32(lane) ? g_ProcessHostReadyUser32Queue : g_ProcessHostReadyProxyQueue;
    unsigned* head = ph_ready_lane_is_user32(lane) ? &g_ProcessHostReadyUser32Head : &g_ProcessHostReadyProxyHead;
    unsigned* count = ph_ready_lane_is_user32(lane) ? &g_ProcessHostReadyUser32Count : &g_ProcessHostReadyProxyCount;

    while (*count > 0) {
        DWORD pid = q[*head];
        *head = (*head + 1u) % MYPROCESSHOST_MAX;
        (*count)--;

        MyProcessHostEntry* e = ph_find_locked(pid);
        if (e) {
            if (ph_ready_lane_is_user32(lane)) e->readyUser32Queued = 0;
            else e->readyProxyQueued = 0;
        }
        if (!e || !(e->brokerReadyMask & lane)) {
            g_ProcessHostReadyStaleTakes++;
            continue;
        }

        e->brokerReadyMask &= ~lane;
        if (lpProcessId) *lpProcessId = pid;
        if (ph_ready_lane_is_user32(lane)) g_ProcessHostReadyUser32Takes++;
        else g_ProcessHostReadyProxyTakes++;
        return TRUE;
    }
    return FALSE;
}

static void ph_ready_requeue_lane_locked(DWORD pid, DWORD lane)
{
    MyProcessHostEntry* e = ph_find_locked(pid);
    if (e) ph_ready_enqueue_lane_locked(e, lane);
}

static uint64_t ph_ipc_epoll_tag(DWORD pid, int fd)
{
    return ((uint64_t)(uint32_t)pid << 32) | (uint32_t)fd;
}

static DWORD ph_ipc_epoll_tag_pid(uint64_t tag)
{
    return (DWORD)(tag >> 32);
}

static int ph_ipc_epoll_tag_fd(uint64_t tag)
{
    return (int)(uint32_t)tag;
}

static void ph_ipc_wake_desktop(void)
{
    MyProcessHostIpcWakeCallback cb = NULL;
    void* ctx = NULL;
    pthread_mutex_lock(&g_ProcessHostIpcPumpLock);
    cb = g_ProcessHostIpcWakeCb;
    ctx = g_ProcessHostIpcWakeCtx;
    g_ProcessHostIpcWakeSignals++;
    pthread_mutex_unlock(&g_ProcessHostIpcPumpLock);
    if (cb) cb(ctx);
}

void MyProcessHostSetIpcWakeCallback(void (*cb)(void*), void* ctx)
{
    pthread_mutex_lock(&g_ProcessHostIpcPumpLock);
    g_ProcessHostIpcWakeCb = cb;
    g_ProcessHostIpcWakeCtx = ctx;
    pthread_mutex_unlock(&g_ProcessHostIpcPumpLock);
}

static void* ph_ipc_pump_main(void* arg)
{
    (void)arg;
    for (;;) {
        int epfd;
        pthread_mutex_lock(&g_ProcessHostIpcPumpLock);
        epfd = g_ProcessHostIpcEpollFd;
        pthread_mutex_unlock(&g_ProcessHostIpcPumpLock);
        if (epfd < 0) {
            struct timespec ts = { 0, 1000000L };
            nanosleep(&ts, NULL);
            continue;
        }

        struct epoll_event evs[64];
        int n = epoll_wait(epfd, evs, (int)(sizeof(evs) / sizeof(evs[0])), -1);
        if (n < 0) {
            if (errno == EINTR) continue;
            struct timespec ts = { 0, 1000000L };
            nanosleep(&ts, NULL);
            continue;
        }

        int drained = 0;
        pthread_mutex_lock(&g_ProcessHostLock);
        for (int i = 0; i < n; ++i) {
            uint64_t tag = evs[i].data.u64;
            DWORD pid = ph_ipc_epoll_tag_pid(tag);
            int fd = ph_ipc_epoll_tag_fd(tag);
            MyProcessHostEntry* e = ph_find_locked(pid);
            if (!e || e->ipcFd != fd || !e->ipcEnabled) continue;
            DWORD before = e->ipcMessages;
            ph_drain_ipc_force_locked(e);
            if (e->ipcMessages != before || (evs[i].events & (EPOLLERR | EPOLLHUP))) {
                g_ProcessHostIpcReadyDrains++;
                drained = 1;
            }
        }
        pthread_mutex_unlock(&g_ProcessHostLock);
        if (drained) ph_ipc_wake_desktop();
    }
    return NULL;
}

static void ph_ipc_pump_ensure(void)
{
    pthread_mutex_lock(&g_ProcessHostIpcPumpLock);
    if (!g_ProcessHostIpcPumpStarted) {
        if (g_ProcessHostIpcEpollFd < 0)
            g_ProcessHostIpcEpollFd = epoll_create1(EPOLL_CLOEXEC);
        if (g_ProcessHostIpcEpollFd >= 0 && pthread_create(&g_ProcessHostIpcPumpThread, NULL, ph_ipc_pump_main, NULL) == 0) {
            pthread_detach(g_ProcessHostIpcPumpThread);
            g_ProcessHostIpcPumpStarted = 1;
        } else if (g_ProcessHostIpcEpollFd >= 0) {
            close(g_ProcessHostIpcEpollFd);
            g_ProcessHostIpcEpollFd = -1;
        }
    }
    pthread_mutex_unlock(&g_ProcessHostIpcPumpLock);
}

static void ph_ipc_epoll_register(DWORD pid, int fd)
{
    if (!pid || fd < 0) return;
    ph_ipc_pump_ensure();
    pthread_mutex_lock(&g_ProcessHostIpcPumpLock);
    int epfd = g_ProcessHostIpcEpollFd;
    pthread_mutex_unlock(&g_ProcessHostIpcPumpLock);
    if (epfd < 0) return;

    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN | EPOLLERR | EPOLLHUP;
    ev.data.u64 = ph_ipc_epoll_tag(pid, fd);
    if (epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev) == 0) {
        pthread_mutex_lock(&g_ProcessHostIpcPumpLock);
        g_ProcessHostIpcEpollRegisters++;
        pthread_mutex_unlock(&g_ProcessHostIpcPumpLock);
    }
}

static void ph_ipc_epoll_unregister(int fd)
{
    if (fd < 0) return;
    pthread_mutex_lock(&g_ProcessHostIpcPumpLock);
    int epfd = g_ProcessHostIpcEpollFd;
    pthread_mutex_unlock(&g_ProcessHostIpcPumpLock);
    if (epfd < 0) return;
    if (epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL) == 0) {
        pthread_mutex_lock(&g_ProcessHostIpcPumpLock);
        g_ProcessHostIpcEpollUnregisters++;
        pthread_mutex_unlock(&g_ProcessHostIpcPumpLock);
    }
}

static void ph_child_chdir_or_exit(LPCSTR lpDirectory)
{
    if (!lpDirectory || !lpDirectory[0]) return;
    if (chdir(lpDirectory) != 0) {
        fprintf(stderr, "[v73 processhost child] chdir('%s') failed: %s\n", lpDirectory, strerror(errno));
        _exit(125);
    }
}

static BOOL ph_directory_is_usable(LPCSTR lpDirectory)
{
    if (!lpDirectory || !lpDirectory[0]) return TRUE;
    struct stat st;
    if (stat(lpDirectory, &st) != 0) {
        SetLastError(ERROR_PATH_NOT_FOUND);
        return FALSE;
    }
    if (!S_ISDIR(st.st_mode)) {
        SetLastError(ERROR_PATH_NOT_FOUND);
        return FALSE;
    }
    if (access(lpDirectory, X_OK) != 0) {
        SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    return TRUE;
}

static ssize_t ph_ipc_send_fd(int fd, const void* buf, size_t len)
{
    if (fd < 0 || !buf || !len) return -1;
#ifdef MSG_NOSIGNAL
    return send(fd, buf, len, MSG_NOSIGNAL);
#else
    return send(fd, buf, len, 0);
#endif
}

static int ph_ipc_send_msg_fd(int fd, const MyProcessIpcMessage* msg)
{
    return (ph_ipc_send_fd(fd, msg, sizeof(*msg)) == (ssize_t)sizeof(*msg)) ? 1 : 0;
}

static ssize_t ph_ipc_recv_msg_and_fd(int fd, MyProcessIpcMessage* msg, int* outFd)
{
    if (outFd) *outFd = -1;
    if (fd < 0 || !msg) return -1;
    struct iovec iov;
    memset(&iov, 0, sizeof(iov));
    iov.iov_base = msg;
    iov.iov_len = sizeof(*msg);
    char control[CMSG_SPACE(sizeof(int))];
    struct msghdr mh;
    memset(&mh, 0, sizeof(mh));
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    mh.msg_control = control;
    mh.msg_controllen = sizeof(control);
    ssize_t n = recvmsg(fd, &mh, MSG_DONTWAIT);
    if (n == (ssize_t)sizeof(*msg) && outFd) {
        for (struct cmsghdr* c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c)) {
            if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS && c->cmsg_len >= CMSG_LEN(sizeof(int))) {
                int got = -1;
                memcpy(&got, CMSG_DATA(c), sizeof(got));
                *outFd = got;
                break;
            }
        }
    }
    return n;
}

static int ph_ipc_send_msg_locked(MyProcessHostEntry* e, const MyProcessIpcMessage* msg)
{
    if (!e || !msg || !e->ipcEnabled || e->ipcFd < 0) return 0;
    return ph_ipc_send_msg_fd(e->ipcFd, msg);
}


static void ph_send_ipc_ack_locked(MyProcessHostEntry* e, DWORD opcode, DWORD value, LPCSTR text)
{
    if (!e || !e->ipcEnabled || e->ipcFd < 0) return;
    MyProcessIpcMessage ack;
    memset(&ack, 0, sizeof(ack));
    ack.magic = MYOS_IPC_MAGIC;
    ack.version = MYOS_IPC_VERSION;
    ack.opcode = opcode;
    ack.my_pid = e->myPid;
    ack.child_pid = (uint32_t)e->linuxPid;
    ack.value = value;
    snprintf(ack.text, sizeof(ack.text), "%s", text && text[0] ? text : "ACK");
    (void)ph_ipc_send_msg_locked(e, &ack);
}

static void ph_snapshot_clipboard_state(MyProcessIpcShared* sh)
{
    UINT count = 0;
    if (!sh) return;
    sh->clip_sequence = GetClipboardSequenceNumber();
    memset(sh->clip_formats, 0, sizeof(sh->clip_formats));
    if (GetUpdatedClipboardFormats(sh->clip_formats, MYOS_CLIP_FORMAT_MAX, &count)) {
        sh->clip_format_count = count > MYOS_CLIP_FORMAT_MAX ? MYOS_CLIP_FORMAT_MAX : count;
        return;
    }
    /* The canonical clipboard currently cannot exceed this shared snapshot,
       but preserve the required count for diagnostics if that ever changes. */
    sh->clip_format_count = count > MYOS_CLIP_FORMAT_MAX ? MYOS_CLIP_FORMAT_MAX : count;
}

static void ph_handle_clipboard_request_locked(MyProcessHostEntry* e, const MyProcessIpcMessage* msg)
{
    if (!e || !e->shared || !msg) return;
    MyProcessIpcShared* sh = e->shared;
    DWORD op = sh->clip_op;
    BOOL ok = FALSE;
    const UINT fmt = sh->clip_format ? sh->clip_format : 1u;
    sh->clip_enabled = 1;

    if (op == MYOS_CLIP_OP_OPEN) {
        ok = OpenClipboard((HWND)msg->hwnd);
        if (ok) sh->clip_open_count++;
    } else if (op == MYOS_CLIP_OP_CLOSE) {
        ok = CloseClipboard();
        if (ok) sh->clip_close_count++;
    } else if (op == MYOS_CLIP_OP_EMPTY) {
        ok = EmptyClipboard();
        if (ok) sh->clip_clear_count++;
        if (ok) snprintf(sh->clip_text, sizeof(sh->clip_text), "%s", "<cleared>");
    } else if (op == MYOS_CLIP_OP_SET) {
        size_t n = sh->clip_data_bytes;
        if (n > MYOS_CLIP_DATA_MAX) n = MYOS_CLIP_DATA_MAX;
        HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, (DWORD)(n ? n : 1u));
        if (h) {
            BYTE* p = (BYTE*)GlobalLock(h);
            if (p) {
                if (n) memcpy(p, sh->clip_data, n);
                else p[0] = 0;
                (void)GlobalUnlock(h);
                ok = SetClipboardData(fmt, h) ? TRUE : FALSE;
            }
            if (!ok) (void)GlobalFree(h);
        }
        if (ok) sh->clip_set_count++;
    } else if (op == MYOS_CLIP_OP_GET) {
        HGLOBAL h = GetClipboardData(fmt);
        sh->clip_data_bytes = 0u;
        sh->clip_data_truncated = 0u;
        if (h) {
            SIZE_T bytes = GlobalSize(h);
            const BYTE* p = (const BYTE*)GlobalLock(h);
            if (p) {
                SIZE_T copy = bytes;
                if (copy > MYOS_CLIP_DATA_MAX) { copy = MYOS_CLIP_DATA_MAX; sh->clip_data_truncated = 1u; }
                if (copy) memcpy(sh->clip_data, p, (size_t)copy);
                if (copy < MYOS_CLIP_DATA_MAX) memset(sh->clip_data + copy, 0, MYOS_CLIP_DATA_MAX - (size_t)copy);
                sh->clip_data_bytes = (uint32_t)copy;
                if (copy && memchr(sh->clip_data, 0, copy)) {
                    size_t pos = 0;
                    pos += (size_t)snprintf(sh->clip_text + pos, sizeof(sh->clip_text) - pos, "<%lu bytes:", (unsigned long)bytes);
                    for (size_t i = 0; i < copy && i < 16u && pos + 4u < sizeof(sh->clip_text); ++i)
                        pos += (size_t)snprintf(sh->clip_text + pos, sizeof(sh->clip_text) - pos, " %02X", (unsigned)sh->clip_data[i]);
                    if (bytes > 16u && pos + 5u < sizeof(sh->clip_text))
                        pos += (size_t)snprintf(sh->clip_text + pos, sizeof(sh->clip_text) - pos, " ...");
                    if (pos + 2u < sizeof(sh->clip_text)) snprintf(sh->clip_text + pos, sizeof(sh->clip_text) - pos, ">");
                } else {
                    snprintf(sh->clip_text, sizeof(sh->clip_text), "%.*s",
                             (int)((copy < sizeof(sh->clip_text) - 1u) ? copy : sizeof(sh->clip_text) - 1u),
                             copy ? (const char*)sh->clip_data : "");
                }
                (void)GlobalUnlock(h);
                ok = sh->clip_data_truncated ? FALSE : TRUE;
            }
        }
        if (ok) sh->clip_get_count++;
        else if (!sh->clip_data_truncated) snprintf(sh->clip_text, sizeof(sh->clip_text), "%s", "<empty or unavailable>");
    } else if (op == MYOS_CLIP_OP_ISAVAIL) {
        ok = IsClipboardFormatAvailable(fmt);
        sh->clip_isavail_count++;
    }

    ph_snapshot_clipboard_state(sh);
    sh->clip_ok = ok ? 1u : 0u;
    sh->clip_ack = sh->clip_request;
    snprintf(sh->clip_status, sizeof(sh->clip_status), "parent clip op=%u %s text=%.46s", (unsigned)op, ok ? "OK" : "FAIL", sh->clip_text);
    ph_send_ipc_ack_locked(e, MYOS_IPC_OP_CLIPBOARD_ACK, ok ? 1u : 0u, sh->clip_status);
}

static void ph_handle_menu_request_locked(MyProcessHostEntry* e, const MyProcessIpcMessage* msg)
{
    if (!e || !e->shared || !msg) return;
    MyProcessIpcShared* sh = e->shared;
    sh->menu_enabled = 1;
    sh->menu_ok = 1;
    sh->menu_ack = sh->menu_request;
    snprintf(sh->menu_status, sizeof(sh->menu_status), "parent menu/accel op=%u handle=0x%x cmd=%u", (unsigned)sh->menu_op, (unsigned)sh->menu_last_handle, (unsigned)sh->menu_last_command);
    ph_send_ipc_ack_locked(e, MYOS_IPC_OP_MENU_ACK, 1u, sh->menu_status);
}

typedef struct MyKernelRequestJob {
    uint32_t slot;
    DWORD myPid;
    int linuxPid;
    int ipcFd;
    MyProcessIpcShared* shared;
    uint32_t seq;
    DWORD op;
    DWORD handle;
    DWORD access;
    DWORD flags;
    DWORD timeout;
    DWORD count;
    DWORD wait_all;
    DWORD options;
    DWORD target_pid;
    int initial;
    int maximum;
    int release_count;
    DWORD size;
    DWORD offset_low;
    DWORD offset_high;
    DWORD view_cookie;
    DWORD handles[MYOS_KREQ_MAX_HANDLES];
    char name[MYOS_IPC_IMAGE_MAX];
} MyKernelRequestJob;

typedef struct MyKernelRequestResult {
    DWORD ok;
    DWORD result;
    DWORD err;
    DWORD map_size;
    DWORD view_cookie;
    char map_name[MYOS_IPC_IMAGE_MAX];
    char status[MYOS_IPC_TEXT_MAX];
} MyKernelRequestResult;

#define PH_JOB_KQ(j) (&(j)->shared->kreq[(j)->slot])

static BOOL ph_kernel_job_still_current(const MyKernelRequestJob* job)
{
    if (!job || !job->shared || !job->seq) return FALSE;
    BOOL current = FALSE;
    pthread_mutex_lock(&g_ProcessHostLock);
    MyProcessHostEntry* e = ph_find_locked(job->myPid);
    if (e && e->shared == job->shared && e->state == MYPROCESSHOST_STATE_RUNNING &&
        PH_JOB_KQ(job)->request == job->seq && PH_JOB_KQ(job)->ack != job->seq) {
        current = TRUE;
    }
    pthread_mutex_unlock(&g_ProcessHostLock);
    return current;
}

static DWORD ph_kernel_wait_slice_ms(const MyKernelRequestJob* job, unsigned long long start)
{
    const DWORD slice = 50u;
    if (!job) return 0u;
    if (job->timeout == 0u) return 0u;
    if (job->timeout == INFINITE) return slice;
    unsigned long long elapsed = (unsigned long long)ph_now_ms() - start;
    if (elapsed >= (unsigned long long)job->timeout) return 0u;
    unsigned long long remain = (unsigned long long)job->timeout - elapsed;
    return (DWORD)(remain < slice ? remain : slice);
}

static DWORD ph_execute_wait_one_job(const MyKernelRequestJob* job)
{
    if (!job) return WAIT_FAILED;
    if (job->timeout == 0u)
        return WaitForSingleObject((HANDLE)job->handle, 0u);

    unsigned long long start = (unsigned long long)ph_now_ms();
    for (;;) {
        if (!ph_kernel_job_still_current(job)) return WAIT_FAILED;
        DWORD slice = ph_kernel_wait_slice_ms(job, start);
        DWORD r = WaitForSingleObject((HANDLE)job->handle, slice);
        if (r != WAIT_TIMEOUT) return r;
        if (job->timeout != INFINITE && ((unsigned long long)ph_now_ms() - start) >= (unsigned long long)job->timeout)
            return WAIT_TIMEOUT;
    }
}

static DWORD ph_execute_wait_many_job(const MyKernelRequestJob* job)
{
    if (!job) return WAIT_FAILED;
    DWORD n = job->count;
    if (n > MYOS_KREQ_MAX_HANDLES || n > MAXIMUM_WAIT_OBJECTS) return WAIT_FAILED;
    if (n == 0u) return WAIT_FAILED;
    HANDLE handles[MYOS_KREQ_MAX_HANDLES];
    for (DWORD i = 0; i < n; ++i) handles[i] = (HANDLE)job->handles[i];

    if (job->timeout == 0u)
        return WaitForMultipleObjects(n, handles, job->wait_all ? TRUE : FALSE, 0u);

    unsigned long long start = (unsigned long long)ph_now_ms();
    for (;;) {
        if (!ph_kernel_job_still_current(job)) return WAIT_FAILED;
        DWORD slice = ph_kernel_wait_slice_ms(job, start);
        DWORD r = WaitForMultipleObjects(n, handles, job->wait_all ? TRUE : FALSE, slice);
        if (r != WAIT_TIMEOUT) return r;
        if (job->timeout != INFINITE && ((unsigned long long)ph_now_ms() - start) >= (unsigned long long)job->timeout)
            return WAIT_TIMEOUT;
    }
}

static void ph_execute_kernel_job(const MyKernelRequestJob* job, MyKernelRequestResult* out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->err = ERROR_SUCCESS;
    snprintf(out->status, sizeof(out->status), "kernel bridge ACK");
    if (!job) { out->err = ERROR_INVALID_PARAMETER; return; }

    BOOL entered = MyWinEnterProcessContext(job->myPid);
    if (!entered) {
        out->err = ERROR_INVALID_PARAMETER;
        snprintf(out->status, sizeof(out->status), "KREQ: no process context pid=%u", (unsigned)job->myPid);
        return;
    }

    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = (job->flags & MYOS_KFLAG_INHERIT) ? TRUE : FALSE;

    /* v636: clear the thread last-error before executing the bridged call.
       Named Create* calls that succeed with an existing object deliberately
       overwrite it with ERROR_ALREADY_EXISTS; ordinary successful calls stay
       ERROR_SUCCESS instead of leaking a stale value into the SDK client. */
    SetLastError(ERROR_SUCCESS);

    switch (job->op) {
    case MYOS_KOP_CREATE_EVENT: {
        DWORD createFlags = 0u;
        if (job->flags & MYOS_KFLAG_MANUAL_RESET)
            createFlags |= CREATE_EVENT_MANUAL_RESET;
        if (job->flags & MYOS_KFLAG_INITIAL_STATE)
            createFlags |= CREATE_EVENT_INITIAL_SET;
        HANDLE h = CreateEventExA(&sa, job->name[0] ? job->name : NULL,
                                  createFlags, job->access);
        out->ok = h ? 1u : 0u;
        out->result = (DWORD)h;
        out->err = GetLastError();
        snprintf(out->status, sizeof(out->status), "KREQ CreateEvent seq=%u name=%.28s -> h=0x%x", job->seq, job->name, (unsigned)h);
        break;
    }
    case MYOS_KOP_OPEN_EVENT: {
        HANDLE h = OpenEventA(job->access, sa.bInheritHandle, job->name);
        out->ok = h ? 1u : 0u;
        out->result = (DWORD)h;
        out->err = out->ok ? ERROR_SUCCESS : GetLastError();
        snprintf(out->status, sizeof(out->status), "KREQ OpenEvent seq=%u name=%.30s -> h=0x%x", job->seq, job->name, (unsigned)h);
        break;
    }
    case MYOS_KOP_SET_EVENT:
        out->ok = SetEvent((HANDLE)job->handle) ? 1u : 0u;
        out->result = out->ok;
        snprintf(out->status, sizeof(out->status), "KREQ SetEvent seq=%u h=0x%x -> %s", job->seq, job->handle, out->ok ? "OK" : "FAIL");
        break;
    case MYOS_KOP_RESET_EVENT:
        out->ok = ResetEvent((HANDLE)job->handle) ? 1u : 0u;
        out->result = out->ok;
        snprintf(out->status, sizeof(out->status), "KREQ ResetEvent seq=%u h=0x%x -> %s", job->seq, job->handle, out->ok ? "OK" : "FAIL");
        break;
    case MYOS_KOP_CREATE_MUTEX: {
        DWORD createFlags = (job->flags & MYOS_KFLAG_INITIAL_OWNER)
            ? CREATE_MUTEX_INITIAL_OWNER : 0u;
        HANDLE h = CreateMutexExA(&sa, job->name[0] ? job->name : NULL,
                                  createFlags, job->access);
        out->ok = h ? 1u : 0u;
        out->result = (DWORD)h;
        out->err = GetLastError();
        snprintf(out->status, sizeof(out->status), "KREQ CreateMutex seq=%u name=%.28s -> h=0x%x", job->seq, job->name, (unsigned)h);
        break;
    }
    case MYOS_KOP_RELEASE_MUTEX:
        out->ok = ReleaseMutex((HANDLE)job->handle) ? 1u : 0u;
        out->result = out->ok;
        snprintf(out->status, sizeof(out->status), "KREQ ReleaseMutex seq=%u h=0x%x -> %s", job->seq, job->handle, out->ok ? "OK" : "FAIL");
        break;
    case MYOS_KOP_CREATE_SEMAPHORE: {
        HANDLE h = CreateSemaphoreExA(&sa, job->initial, job->maximum,
                                      job->name[0] ? job->name : NULL,
                                      0u, job->access);
        out->ok = h ? 1u : 0u;
        out->result = (DWORD)h;
        out->err = GetLastError();
        snprintf(out->status, sizeof(out->status), "KREQ CreateSemaphore seq=%u name=%.24s -> h=0x%x", job->seq, job->name, (unsigned)h);
        break;
    }
    case MYOS_KOP_RELEASE_SEMAPHORE: {
        LONG prev = 0;
        out->ok = ReleaseSemaphore((HANDLE)job->handle, job->release_count ? job->release_count : 1, &prev) ? 1u : 0u;
        out->result = (DWORD)prev;
        snprintf(out->status, sizeof(out->status), "KREQ ReleaseSemaphore seq=%u h=0x%x prev=%ld -> %s", job->seq, job->handle, (long)prev, out->ok ? "OK" : "FAIL");
        break;
    }
    case MYOS_KOP_CLOSE_HANDLE:
        out->ok = CloseHandle((HANDLE)job->handle) ? 1u : 0u;
        out->result = out->ok;
        snprintf(out->status, sizeof(out->status), "KREQ CloseHandle seq=%u h=0x%x -> %s", job->seq, job->handle, out->ok ? "OK" : "FAIL");
        break;
    case MYOS_KOP_GET_HANDLE_INFORMATION: {
        DWORD handleFlags = 0u;
        out->ok = GetHandleInformation((HANDLE)job->handle,
                                       &handleFlags) ? 1u : 0u;
        out->result = out->ok ? handleFlags : 0u;
        out->err = out->ok ? ERROR_SUCCESS : GetLastError();
        snprintf(out->status, sizeof(out->status),
                 "KREQ GetHandleInformation seq=%u h=0x%x flags=0x%x -> %s",
                 job->seq, job->handle, (unsigned)out->result,
                 out->ok ? "OK" : "FAIL");
        break;
    }
    case MYOS_KOP_SET_HANDLE_INFORMATION: {
        const DWORD validFlags = HANDLE_FLAG_INHERIT |
                                 HANDLE_FLAG_PROTECT_FROM_CLOSE;
        if ((job->access & ~validFlags) || (job->flags & ~validFlags) ||
            (job->flags & ~job->access)) {
            out->ok = 0u;
            out->result = 0u;
            out->err = ERROR_INVALID_PARAMETER;
        } else {
            out->ok = SetHandleInformation((HANDLE)job->handle,
                                            job->access,
                                            job->flags) ? 1u : 0u;
            out->result = out->ok;
            out->err = out->ok ? ERROR_SUCCESS : GetLastError();
        }
        snprintf(out->status, sizeof(out->status),
                 "KREQ SetHandleInformation seq=%u h=0x%x mask=0x%x flags=0x%x -> %s",
                 job->seq, job->handle, (unsigned)job->access,
                 (unsigned)job->flags, out->ok ? "OK" : "FAIL");
        break;
    }
    case MYOS_KOP_DUPLICATE_HANDLE: {
        HANDLE dup = 0;
        DWORD opts = job->options ? job->options : DUPLICATE_SAME_ACCESS;
        out->ok = DuplicateHandle(GetCurrentProcess(), (HANDLE)job->handle,
                                  GetCurrentProcess(), &dup,
                                  job->access,
                                  (job->flags & MYOS_KFLAG_INHERIT) ? TRUE : FALSE,
                                  opts) ? 1u : 0u;
        out->result = (DWORD)dup;
        snprintf(out->status, sizeof(out->status),
                 "KREQ DuplicateHandle seq=%u src=0x%x opts=0x%x -> 0x%x %s",
                 job->seq, job->handle, opts, (unsigned)dup, out->ok ? "OK" : "FAIL");
        break;
    }
    case MYOS_KOP_COMPARE_OBJECT_HANDLES:
        out->ok = CompareObjectHandles((HANDLE)job->handle,
                                       (HANDLE)job->handles[0]) ? 1u : 0u;
        out->result = out->ok;
        out->err = GetLastError();
        snprintf(out->status, sizeof(out->status),
                 "KREQ CompareObjectHandles seq=%u first=0x%x second=0x%x -> %s",
                 job->seq, job->handle, job->handles[0],
                 out->ok ? "same" : "different/invalid");
        break;
    case MYOS_KOP_VALIDATE_WAIT_HANDLE: {
        DWORD validationError = ERROR_INVALID_HANDLE;
        out->ok = MyWinValidateWaitHandle &&
                  MyWinValidateWaitHandle((HANDLE)job->handle,
                                          &validationError) ? 1u : 0u;
        if (!MyWinValidateWaitHandle)
            validationError = ERROR_NOT_SUPPORTED;
        out->result = out->ok;
        out->err = out->ok ? ERROR_SUCCESS : validationError;
        snprintf(out->status, sizeof(out->status),
                 "KREQ ValidateWaitHandle seq=%u h=0x%x -> %s",
                 job->seq, job->handle, out->ok ? "OK" : "FAIL");
        break;
    }
    case MYOS_KOP_CREATE_FILE_MAPPING: {
        DWORD protect = job->options ? job->options : PAGE_READWRITE;
        DWORD size = job->size ? job->size : 4096u;
        HANDLE h = CreateFileMappingA(INVALID_HANDLE_VALUE, &sa, protect, 0, size, job->name[0] ? job->name : NULL);
        out->ok = h ? 1u : 0u;
        out->result = (DWORD)h;
        out->err = GetLastError();
        snprintf(out->status, sizeof(out->status), "KREQ CreateFileMapping seq=%u name=%.24s size=%u -> h=0x%x", job->seq, job->name, (unsigned)size, (unsigned)h);
        break;
    }
    case MYOS_KOP_OPEN_FILE_MAPPING: {
        HANDLE h = OpenFileMappingA(job->access, (job->flags & MYOS_KFLAG_INHERIT) ? TRUE : FALSE, job->name);
        out->ok = h ? 1u : 0u;
        out->result = (DWORD)h;
        out->err = out->ok ? ERROR_SUCCESS : GetLastError();
        snprintf(out->status, sizeof(out->status), "KREQ OpenFileMapping seq=%u name=%.28s -> h=0x%x", job->seq, job->name, (unsigned)h);
        break;
    }
    case MYOS_KOP_MAP_VIEW_OF_FILE: {
        DWORD mapBytes = 0, sectionSize = 0, protect = 0, viewCookie = 0;
        char shmName[MYOS_IPC_IMAGE_MAX];
        shmName[0] = 0;
        out->ok = MyWinGetSectionBackingInfoEx((HANDLE)job->handle, job->access, job->offset_high, job->offset_low, job->size,
                                               shmName, sizeof(shmName), &mapBytes, &sectionSize, &protect, &viewCookie) ? 1u : 0u;
        out->result = out->ok ? viewCookie : 0u;
        out->map_size = out->ok ? mapBytes : 0u;
        out->view_cookie = out->ok ? viewCookie : 0u;
        if (!out->ok) out->err = GetLastError();
        snprintf(out->map_name, sizeof(out->map_name), "%s", shmName);
        snprintf(out->status, sizeof(out->status), "KREQ MapView seq=%u h=0x%x cookie=0x%x shm=%.24s bytes=%u -> %s",
                 job->seq, job->handle, (unsigned)viewCookie, shmName, (unsigned)mapBytes, out->ok ? "OK" : "FAIL");
        break;
    }
    case MYOS_KOP_UNMAP_VIEW_OF_FILE:
        if (job->view_cookie)
            out->ok = MyWinReleaseSectionViewCookie(job->view_cookie) ? 1u : 0u;
        else
            out->ok = MyWinReleaseSectionViewHandle((HANDLE)job->handle) ? 1u : 0u;
        out->result = out->ok;
        if (!out->ok) out->err = GetLastError();
        snprintf(out->status, sizeof(out->status), "KREQ UnmapView seq=%u cookie=0x%x h=0x%x -> %s", job->seq, (unsigned)job->view_cookie, job->handle, out->ok ? "OK" : "FAIL");
        break;
    case MYOS_KOP_WAIT_ONE:
        out->result = ph_execute_wait_one_job(job);
        out->ok = (out->result != WAIT_FAILED) ? 1u : 0u;
        if (!out->ok) out->err = ERROR_OPERATION_ABORTED;
        snprintf(out->status, sizeof(out->status), "KREQ WaitOne seq=%u h=0x%x timeout=%u -> 0x%x", job->seq, job->handle, job->timeout, out->result);
        break;
    case MYOS_KOP_WAIT_MANY:
        out->result = ph_execute_wait_many_job(job);
        out->ok = (out->result != WAIT_FAILED) ? 1u : 0u;
        if (!out->ok) out->err = ERROR_OPERATION_ABORTED;
        snprintf(out->status, sizeof(out->status), "KREQ WaitMany seq=%u n=%u all=%u timeout=%u -> 0x%x", job->seq, (unsigned)job->count, job->wait_all, job->timeout, out->result);
        break;
    case MYOS_KOP_CREATE_WAITABLE_TIMER: {
        DWORD createFlags = (job->flags & MYOS_KFLAG_MANUAL_RESET)
            ? CREATE_WAITABLE_TIMER_MANUAL_RESET : 0u;
        HANDLE h = CreateWaitableTimerExA(&sa,
                                          job->name[0] ? job->name : NULL,
                                          createFlags, job->access);
        out->ok = h ? 1u : 0u;
        out->result = (DWORD)h;
        out->err = GetLastError();
        snprintf(out->status, sizeof(out->status), "KREQ CreateWaitableTimer seq=%u name=%.22s -> h=0x%x", job->seq, job->name, (unsigned)h);
        break;
    }
    case MYOS_KOP_OPEN_WAITABLE_TIMER: {
        HANDLE h = OpenWaitableTimerA(job->access,
                                      (job->flags & MYOS_KFLAG_INHERIT) ? TRUE : FALSE, job->name);
        out->ok = h ? 1u : 0u;
        out->result = (DWORD)h;
        out->err = out->ok ? ERROR_SUCCESS : GetLastError();
        snprintf(out->status, sizeof(out->status), "KREQ OpenWaitableTimer seq=%u name=%.24s -> h=0x%x", job->seq, job->name, (unsigned)h);
        break;
    }
    case MYOS_KOP_SET_WAITABLE_TIMER: {
        LARGE_INTEGER due;
        due.QuadPart = (long long)(((unsigned long long)job->offset_high << 32) | (unsigned long long)job->offset_low);
        out->ok = SetWaitableTimer((HANDLE)job->handle, &due, (LONG)job->initial, NULL, NULL, FALSE) ? 1u : 0u;
        out->result = out->ok;
        snprintf(out->status, sizeof(out->status), "KREQ SetWaitableTimer seq=%u h=0x%x period=%d -> %s", job->seq, job->handle, (int)job->initial, out->ok ? "OK" : "FAIL");
        break;
    }
    case MYOS_KOP_OPEN_MUTEX: {
        HANDLE h = OpenMutexA(job->access,
                              (job->flags & MYOS_KFLAG_INHERIT) ? TRUE : FALSE, job->name);
        out->ok = h ? 1u : 0u;
        out->result = (DWORD)h;
        out->err = out->ok ? ERROR_SUCCESS : GetLastError();
        snprintf(out->status, sizeof(out->status), "KREQ OpenMutex seq=%u name=%.28s -> h=0x%x", job->seq, job->name, (unsigned)h);
        break;
    }
    case MYOS_KOP_OPEN_SEMAPHORE: {
        HANDLE h = OpenSemaphoreA(job->access,
                                  (job->flags & MYOS_KFLAG_INHERIT) ? TRUE : FALSE, job->name);
        out->ok = h ? 1u : 0u;
        out->result = (DWORD)h;
        out->err = out->ok ? ERROR_SUCCESS : GetLastError();
        snprintf(out->status, sizeof(out->status), "KREQ OpenSemaphore seq=%u name=%.26s -> h=0x%x", job->seq, job->name, (unsigned)h);
        break;
    }
    case MYOS_KOP_CANCEL_WAITABLE_TIMER:
        out->ok = CancelWaitableTimer((HANDLE)job->handle) ? 1u : 0u;
        out->result = out->ok;
        snprintf(out->status, sizeof(out->status), "KREQ CancelWaitableTimer seq=%u h=0x%x -> %s", job->seq, job->handle, out->ok ? "OK" : "FAIL");
        break;
    default:
        out->err = ERROR_INVALID_FUNCTION;
        snprintf(out->status, sizeof(out->status), "KREQ unsupported op=%u seq=%u", (unsigned)job->op, job->seq);
        break;
    }

    {
        DWORD le = GetLastError();
        if (out->err == ERROR_SUCCESS && !out->ok && out->result == 0)
            out->err = le ? le : ERROR_INVALID_FUNCTION;
    }
    MyWinLeaveProcessContext();
}

static void ph_complete_kernel_job(const MyKernelRequestJob* job, const MyKernelRequestResult* res)
{
    if (!job || !res) return;

    MyProcessIpcMessage ack;
    memset(&ack, 0, sizeof(ack));
    ack.magic = MYOS_IPC_MAGIC;
    ack.version = MYOS_IPC_VERSION;
    ack.opcode = MYOS_IPC_OP_KERNEL_ACK;
    ack.my_pid = job->myPid;
    ack.child_pid = (uint32_t)job->linuxPid;
    ack.value = res->result;
    ack.wparam = res->ok;
    ack.lparam = res->err;
    snprintf(ack.text, sizeof(ack.text), "%s", res->status);

    int fd = -1;
    BOOL sendAck = FALSE;
    pthread_mutex_lock(&g_ProcessHostLock);
    MyProcessHostEntry* e = ph_find_locked(job->myPid);
    if (e && e->shared == job->shared) {
        MyProcessIpcShared* sh = e->shared;
        MyKernelReqSlot* kq = PH_JOB_KQ(job);
        if (sh && kq->request == job->seq && kq->ack != job->seq) {
            kq->ok = res->ok;
            kq->error = res->err;
            kq->result = res->result;
            if (job->op == MYOS_KOP_CREATE_EVENT || job->op == MYOS_KOP_OPEN_EVENT ||
                job->op == MYOS_KOP_CREATE_MUTEX || job->op == MYOS_KOP_CREATE_SEMAPHORE ||
                job->op == MYOS_KOP_DUPLICATE_HANDLE || job->op == MYOS_KOP_CREATE_FILE_MAPPING ||
                job->op == MYOS_KOP_OPEN_FILE_MAPPING ||
                job->op == MYOS_KOP_CREATE_WAITABLE_TIMER || job->op == MYOS_KOP_OPEN_WAITABLE_TIMER ||
                job->op == MYOS_KOP_OPEN_MUTEX || job->op == MYOS_KOP_OPEN_SEMAPHORE)
                kq->handle = res->result;
            if (job->op == MYOS_KOP_MAP_VIEW_OF_FILE) {
                kq->map_size = res->map_size;
                kq->view_cookie = res->view_cookie;
                snprintf(kq->map_name, sizeof(kq->map_name), "%s", res->map_name);
            }
            snprintf(sh->kernel_status, sizeof(sh->kernel_status), "%s", res->status[0] ? res->status : "kernel bridge ACK");
            /* v644: release-store - the client's acquire-load of ack
               therefore observes all result stores above, independent of
               x86-specific store ordering. */
            __atomic_store_n(&kq->ack, job->seq, __ATOMIC_RELEASE);
            /* v643: feed the monitor lanes with the completed transaction */
            sh->kernel_mirror = *kq;
            snprintf(e->lastEvent, sizeof(e->lastEvent), "KREQ ack op=%u seq=%u result=0x%x", (unsigned)job->op, job->seq, (unsigned)res->result);
            if (e->ipcEnabled && e->ipcFd >= 0) { fd = e->ipcFd; sendAck = TRUE; }
        } else {
            snprintf(e->lastEvent, sizeof(e->lastEvent), "KREQ stale op=%u seq=%u current=%u", (unsigned)job->op, job->seq, sh ? kq->request : 0u);
        }
    }
    pthread_mutex_unlock(&g_ProcessHostLock);

    if (sendAck && fd >= 0) (void)ph_ipc_send_msg_fd(fd, &ack);
}

static void* ph_kernel_request_thread(void* arg)
{
    MyKernelRequestJob* job = (MyKernelRequestJob*)arg;
    if (!job) return NULL;
    MyKernelRequestResult res;
    ph_execute_kernel_job(job, &res);
    ph_complete_kernel_job(job, &res);
    free(job);
    return NULL;
}

static void ph_kernel_ack_spawn_failure_locked(MyProcessHostEntry* e, MyKernelReqSlot* kq, uint32_t seq, DWORD op)
{
    if (!e || !e->shared || !kq) return;
    MyProcessIpcShared* sh = e->shared;
    kq->ok = 0;
    kq->error = ERROR_NOT_ENOUGH_MEMORY;
    kq->result = WAIT_FAILED;
    snprintf(sh->kernel_status, sizeof(sh->kernel_status), "KREQ spawn failed op=%u seq=%u", (unsigned)op, seq);
    __atomic_store_n(&kq->ack, seq, __ATOMIC_RELEASE); /* v644 */

    MyProcessIpcMessage ack;
    memset(&ack, 0, sizeof(ack));
    ack.magic = MYOS_IPC_MAGIC;
    ack.version = MYOS_IPC_VERSION;
    ack.opcode = MYOS_IPC_OP_KERNEL_ACK;
    ack.my_pid = e->myPid;
    ack.child_pid = (uint32_t)e->linuxPid;
    ack.value = WAIT_FAILED;
    ack.wparam = 0;
    ack.lparam = ERROR_NOT_ENOUGH_MEMORY;
    snprintf(ack.text, sizeof(ack.text), "%s", sh->kernel_status);
    if (e->ipcEnabled && e->ipcFd >= 0) (void)ph_ipc_send_msg_locked(e, &ack);
}

static void ph_queue_kernel_request_locked(MyProcessHostEntry* e, const MyProcessIpcMessage* msg)
{
    if (!e || !e->shared || !msg) return;
    MyProcessIpcShared* sh = e->shared;
    uint32_t slotIdx = (msg->value >> 16) & 0xFFu;
    if (slotIdx >= MYOS_KREQ_SLOTS) slotIdx = 0;
    MyKernelReqSlot* kq = &sh->kreq[slotIdx];
    MyKernelRequestJob* job = (MyKernelRequestJob*)calloc(1, sizeof(*job));
    if (!job) {
        ph_kernel_ack_spawn_failure_locked(e, kq, kq->request, kq->op);
        return;
    }

    sh->kernel_enabled = 1;
    job->slot = slotIdx;
    job->myPid = e->myPid;
    job->linuxPid = e->linuxPid;
    job->ipcFd = e->ipcFd;
    job->shared = sh;
    job->seq = kq->request;
    job->op = kq->op;
    job->handle = kq->handle;
    job->access = kq->access;
    job->flags = kq->flags;
    job->timeout = kq->timeout;
    job->count = kq->count;
    if (job->count > MYOS_KREQ_MAX_HANDLES) job->count = MYOS_KREQ_MAX_HANDLES;
    job->wait_all = kq->wait_all;
    job->options = kq->options;
    job->target_pid = kq->target_pid;
    job->initial = kq->initial;
    job->maximum = kq->maximum;
    job->release_count = kq->release_count;
    job->size = kq->size;
    job->offset_low = kq->offset_low;
    job->offset_high = kq->offset_high;
    job->view_cookie = kq->view_cookie;
    for (DWORD i = 0; i < MYOS_KREQ_MAX_HANDLES; ++i) job->handles[i] = kq->handles[i];
    snprintf(job->name, sizeof(job->name), "%s", kq->name);
    snprintf(sh->kernel_status, sizeof(sh->kernel_status), "KREQ queued op=%u seq=%u", (unsigned)job->op, job->seq);
    snprintf(e->lastEvent, sizeof(e->lastEvent), "KREQ queued op=%u seq=%u", (unsigned)job->op, job->seq);

    pthread_t tid;
    int rc = pthread_create(&tid, NULL, ph_kernel_request_thread, job);
    if (rc != 0) {
        ph_kernel_ack_spawn_failure_locked(e, PH_JOB_KQ(job), job->seq, job->op);
        free(job);
        return;
    }
    pthread_detach(tid);
}

static void ph_record_ipc_message_locked(MyProcessHostEntry* e, const MyProcessIpcMessage* msg, int receivedFd)
{
    if (!e || !msg) return;
    /* v922-perf: any recorded app message may change visible content. */
    e->contentEpoch++;
    e->ipcMessages++;
    e->ipcReadyEvents++;
    e->ipcLastOpcode = msg->opcode;
    e->ipcLastValue = msg->value;
    snprintf(e->ipcLastText, sizeof(e->ipcLastText), "%s", msg->text);
    if (msg->opcode == MYOS_IPC_OP_HELLO) e->ipcHello = 1;
    if (msg->opcode == MYOS_IPC_OP_EXIT) {
        e->ipcExitReport = 1;
        e->exitCode = msg->value;
    }
    if (msg->opcode == MYOS_IPC_OP_SURFACE_DMABUF) {
        if (receivedFd >= 0) {
            if (e->surfaceDmabufFd >= 0) close(e->surfaceDmabufFd);
            e->surfaceDmabufFd = receivedFd;
            receivedFd = -1;
            e->surfaceDmabufReady = 1;
            e->surfaceDmabufFdSeen++;
            e->surfaceDmabufModifier = msg->lparam;
            e->surfaceDmabufWidth = (DWORD)msg->hwnd;
            e->surfaceDmabufHeight = (DWORD)msg->msg;
            e->surfaceDmabufStride = msg->value;
            e->surfaceDmabufFormat = MYOS_SURFACE_FORMAT_XRGB8888;
            if (e->shared) {
                e->shared->surface_dmabuf_ready = 1;
                e->shared->surface_dmabuf_fd_seen = e->surfaceDmabufFdSeen;
                e->shared->surface_dmabuf_modifier = e->surfaceDmabufModifier;
                if (!e->shared->surface_width) e->shared->surface_width = e->surfaceDmabufWidth;
                if (!e->shared->surface_height) e->shared->surface_height = e->surfaceDmabufHeight;
                if (!e->shared->surface_stride) e->shared->surface_stride = e->surfaceDmabufStride;
                if (!e->shared->surface_format) e->shared->surface_format = e->surfaceDmabufFormat;
                if (!e->shared->surface_dirty_right) e->shared->surface_dirty_right = e->surfaceDmabufWidth;
                if (!e->shared->surface_dirty_bottom) e->shared->surface_dirty_bottom = e->surfaceDmabufHeight;
                if (!e->shared->surface_seq) e->shared->surface_seq = e->surfaceDmabufFdSeen * 2u;
                if (!e->shared->content_seq) e->shared->content_seq = e->surfaceDmabufFdSeen * 2u;
                snprintf(e->shared->surface_status, sizeof(e->shared->surface_status),
                         "DMA-BUF FD received %ux%u stride=%u fdSeen=%u",
                         (unsigned)e->surfaceDmabufWidth, (unsigned)e->surfaceDmabufHeight,
                         (unsigned)e->surfaceDmabufStride, (unsigned)e->surfaceDmabufFdSeen);
            }
            snprintf(e->lastEvent, sizeof(e->lastEvent), "surface DMA-BUF fd received %ux%u stride=%u",
                     (unsigned)e->surfaceDmabufWidth, (unsigned)e->surfaceDmabufHeight, (unsigned)e->surfaceDmabufStride);
        } else {
            e->surfaceDmabufReady = 0;
            if (e->shared) snprintf(e->shared->surface_status, sizeof(e->shared->surface_status), "SURFACE_DMABUF message without SCM_RIGHTS fd");
        }
    }
    if (receivedFd >= 0) { close(receivedFd); receivedFd = -1; }
    if (msg->opcode == MYOS_IPC_OP_CREATE_WINDOW) {
        e->guiCreateRequest++;
        e->guiCreateConsumed = 0;
        memset(&e->lastCreate, 0, sizeof(e->lastCreate));
        e->lastCreate.my_pid = e->myPid;
        e->lastCreate.linux_pid = e->linuxPid;
        e->lastCreate.owner_hwnd = (HWND)msg->hwnd;
        e->lastCreate.style = (DWORD)(msg->wparam & 0xffffffffu);
        e->lastCreate.ex_style = (DWORD)((msg->wparam >> 32) & 0xffffffffu);
        if (e->shared) {
            e->lastCreate.class_style = e->shared->gui_class_style;
            e->lastCreate.x = (int)e->shared->gui_x;
            e->lastCreate.y = (int)e->shared->gui_y;
            e->lastCreate.w = (int)e->shared->gui_w;
            e->lastCreate.h = (int)e->shared->gui_h;
            snprintf(e->guiClass, sizeof(e->guiClass), "%s", e->shared->gui_class);
            snprintf(e->guiTitle, sizeof(e->guiTitle), "%s", e->shared->gui_title);
            snprintf(e->lastCreate.class_name, sizeof(e->lastCreate.class_name), "%s", e->shared->gui_class[0] ? e->shared->gui_class : "myOS.IPCProxyWindow");
            snprintf(e->lastCreate.title, sizeof(e->lastCreate.title), "%s", e->shared->gui_title[0] ? e->shared->gui_title : msg->text);
        } else {
            e->lastCreate.class_style = CS_HREDRAW | CS_VREDRAW;
            snprintf(e->guiClass, sizeof(e->guiClass), "%s", "myOS.IPCProxyWindow");
            snprintf(e->guiTitle, sizeof(e->guiTitle), "%s", msg->text);
            snprintf(e->lastCreate.class_name, sizeof(e->lastCreate.class_name), "%s", "myOS.IPCProxyWindow");
            snprintf(e->lastCreate.title, sizeof(e->lastCreate.title), "%s", msg->text);
        }
    }
    if (msg->opcode == MYOS_IPC_OP_WINDOW_DISPATCHED) {
        e->guiMsgDispatched++;
        if (msg->msg == WM_CLOSE) e->guiCloseSeen = 1;
        e->lastWindowMsg.my_pid = e->myPid;
        e->lastWindowMsg.linux_pid = e->linuxPid;
        e->lastWindowMsg.hwnd = (HWND)msg->hwnd;
        e->lastWindowMsg.msg = (UINT)msg->msg;
        e->lastWindowMsg.wparam = (WPARAM)msg->wparam;
        e->lastWindowMsg.lparam = (LPARAM)msg->lparam;
        snprintf(e->lastWindowMsg.text, sizeof(e->lastWindowMsg.text), "%s", msg->text);
    }
    if (msg->opcode == MYOS_IPC_OP_POST_MESSAGE) {
        e->guiPostRequest++;
        e->guiPostConsumed = 0;
        e->lastPost.my_pid = e->myPid;
        e->lastPost.linux_pid = e->linuxPid;
        e->lastPost.hwnd = (HWND)msg->hwnd;
        e->lastPost.msg = (UINT)msg->msg;
        e->lastPost.wparam = (WPARAM)msg->wparam;
        e->lastPost.lparam = (LPARAM)msg->lparam;
        snprintf(e->lastPost.text, sizeof(e->lastPost.text), "%s", msg->text);
    }
    if (msg->opcode == MYOS_IPC_OP_DESTROY_WINDOW) {
        e->guiDestroyRequest++;
        e->guiDestroyConsumed = 0;
        e->lastDestroy.my_pid = e->myPid;
        e->lastDestroy.linux_pid = e->linuxPid;
        e->lastDestroy.hwnd = (HWND)msg->hwnd;
        e->lastDestroy.msg = (UINT)msg->msg;
        e->lastDestroy.wparam = (WPARAM)msg->wparam;
        e->lastDestroy.lparam = (LPARAM)msg->lparam;
        snprintf(e->lastDestroy.text, sizeof(e->lastDestroy.text), "%s", msg->text);
    }
    if (msg->opcode == MYOS_IPC_OP_ENABLE_WINDOW_REQ) {
        e->guiEnableRequest++;
        e->guiEnableConsumed = 0;
        e->lastEnable.my_pid = e->myPid;
        e->lastEnable.linux_pid = e->linuxPid;
        e->lastEnable.hwnd = (HWND)msg->hwnd;
        e->lastEnable.msg = (UINT)msg->msg;
        e->lastEnable.wparam = (WPARAM)msg->wparam;
        e->lastEnable.lparam = (LPARAM)msg->lparam;
        snprintf(e->lastEnable.text, sizeof(e->lastEnable.text), "%s", msg->text);
    }
    if (msg->opcode == MYOS_IPC_OP_MOVE_WINDOW_REQ) {
        e->guiMoveRequest++;
        e->guiMoveConsumed = 0;
        e->lastMove.my_pid = e->myPid;
        e->lastMove.linux_pid = e->linuxPid;
        e->lastMove.hwnd = (HWND)msg->hwnd;
        e->lastMove.msg = (UINT)msg->value; /* MoveWindow request sequence */
        e->lastMove.wparam = (WPARAM)msg->wparam; /* low=x, high=y */
        e->lastMove.lparam = (LPARAM)msg->lparam; /* low=w, high=h */
        snprintf(e->lastMove.text, sizeof(e->lastMove.text), "%s", msg->text);
        snprintf(e->lastEvent, sizeof(e->lastEvent), "move req seq=%u hwnd=%u",
                 (unsigned)msg->value, (unsigned)msg->hwnd);
    }
    if (msg->opcode == MYOS_IPC_OP_USER32_CALL_REQ) {
        e->user32CallRequest++;
        e->user32CallConsumed = 0;
        memset(&e->lastUser32Call, 0, sizeof(e->lastUser32Call));
        e->lastUser32Call.my_pid = e->myPid;
        e->lastUser32Call.linux_pid = e->linuxPid;
        e->lastUser32Call.seq = (DWORD)msg->value;
        e->lastUser32Call.op = (UINT)msg->msg;
        e->lastUser32Call.owner_hwnd = (HWND)msg->hwnd;
        e->lastUser32Call.flags = (UINT)msg->wparam;
        e->lastUser32Call.lparam = (LPARAM)msg->lparam;
        if (e->shared) {
            e->lastUser32Call.target_hwnd = (HWND)(uintptr_t)e->shared->user32_target_hwnd;
            e->lastUser32Call.menu = (HMENU)(uintptr_t)e->shared->user32_menu;
            e->lastUser32Call.item = (UINT_PTR)e->shared->user32_item;
            e->lastUser32Call.msg = (UINT)e->shared->user32_msg;
            e->lastUser32Call.flags = (UINT)e->shared->user32_flags;
            e->lastUser32Call.ex_style = (DWORD)e->shared->user32_ex_style;
            e->lastUser32Call.style = (DWORD)e->shared->user32_style;
            e->lastUser32Call.x = (int)e->shared->user32_x;
            e->lastUser32Call.y = (int)e->shared->user32_y;
            e->lastUser32Call.w = (int)e->shared->user32_w;
            e->lastUser32Call.h = (int)e->shared->user32_h;
            e->lastUser32Call.cb = (DWORD)e->shared->user32_cb;
            e->lastUser32Call.out0 = (DWORD)e->shared->user32_out0;
            e->lastUser32Call.out1 = (DWORD)e->shared->user32_out1;
            e->lastUser32Call.wparam = (WPARAM)e->shared->user32_wparam;
            e->lastUser32Call.lparam = (LPARAM)e->shared->user32_lparam;
            e->lastUser32Call.msgmarshal_kind = (DWORD)e->shared->msgmarshal_kind;
            e->lastUser32Call.msgmarshal_flags = (DWORD)e->shared->msgmarshal_flags;
            e->lastUser32Call.msgmarshal_cb_in = (DWORD)e->shared->msgmarshal_cb_in;
            e->lastUser32Call.msgmarshal_cb_out = (DWORD)e->shared->msgmarshal_cb_out;
            e->lastUser32Call.msgmarshal_cb_copied = (DWORD)e->shared->msgmarshal_cb_copied;
            e->lastUser32Call.msgmarshal_cb_returned = (DWORD)e->shared->msgmarshal_cb_returned;
            e->lastUser32Call.msgmarshal_result = (uint64_t)e->shared->msgmarshal_result;
            snprintf(e->lastUser32Call.msgmarshal_text, sizeof(e->lastUser32Call.msgmarshal_text), "%s", e->shared->msgmarshal_text);
            memcpy(e->lastUser32Call.msgmarshal_bytes, e->shared->msgmarshal_bytes, sizeof(e->lastUser32Call.msgmarshal_bytes));
            snprintf(e->lastUser32Call.text, sizeof(e->lastUser32Call.text), "%s", e->shared->user32_text);
            snprintf(e->lastUser32Call.caption, sizeof(e->lastUser32Call.caption), "%s", e->shared->user32_caption);
            snprintf(e->lastUser32Call.file, sizeof(e->lastUser32Call.file), "%s", e->shared->user32_file);
            snprintf(e->lastUser32Call.filter, sizeof(e->lastUser32Call.filter), "%s", e->shared->user32_filter);
            snprintf(e->lastUser32Call.defext, sizeof(e->lastUser32Call.defext), "%s", e->shared->user32_defext);
            e->shared->user32_enabled = 1u;
            e->shared->user32_op = e->lastUser32Call.op;
            e->shared->user32_owner_hwnd = (uint32_t)e->lastUser32Call.owner_hwnd;
            e->shared->user32_flags = e->lastUser32Call.flags;
            snprintf(e->shared->user32_status, sizeof(e->shared->user32_status),
                     "queued USER32 op=%u seq=%u", (unsigned)e->lastUser32Call.op,
                     (unsigned)e->lastUser32Call.seq);
        }
        snprintf(e->lastEvent, sizeof(e->lastEvent), "user32 req op=%u seq=%u hwnd=%u",
                 (unsigned)e->lastUser32Call.op, (unsigned)e->lastUser32Call.seq,
                 (unsigned)e->lastUser32Call.owner_hwnd);
    }
    if (msg->opcode == MYOS_IPC_OP_CREATE_CHILD_WINDOW) {
        e->childCreateRequest++;
        e->childCreateConsumed = 0;
        memset(&e->lastChildCreate, 0, sizeof(e->lastChildCreate));
        e->lastChildCreate.my_pid = e->myPid;
        e->lastChildCreate.linux_pid = e->linuxPid;
        e->lastChildCreate.parent_hwnd = (HWND)msg->hwnd;
        e->lastChildCreate.id = (UINT)(msg->value & 0xffffu);
        e->lastChildCreate.style = (DWORD)(msg->wparam & 0xffffffffu);
        e->lastChildCreate.ex_style = (DWORD)((msg->wparam >> 32) & 0xffffffffu);
        if (e->shared) {
            /* v497: runtime writes each child request into its own ring slot
               before sending CREATE_CHILD_WINDOW.  The old host path always
               copied slot 0, so all BUTTON children inherited the first
               control's rect/text even though their IDs differed. */
            uint32_t slot = e->shared->child_hwnd_request
                          ? ((e->shared->child_hwnd_request - 1u) % MYOS_IPC_MAX_CHILD_CONTROLS)
                          : 0u;
            e->lastChildCreate.x = (int)e->shared->child_hwnd_x[slot];
            e->lastChildCreate.y = (int)e->shared->child_hwnd_y[slot];
            e->lastChildCreate.w = (int)e->shared->child_hwnd_w[slot];
            e->lastChildCreate.h = (int)e->shared->child_hwnd_h[slot];
            snprintf(e->lastChildCreate.class_name, sizeof(e->lastChildCreate.class_name), "%s", e->shared->child_hwnd_class[slot]);
            snprintf(e->lastChildCreate.title, sizeof(e->lastChildCreate.title), "%s", e->shared->child_hwnd_text[slot]);
        }
    }
    if (msg->opcode == MYOS_IPC_OP_CREATE_CHILD_WINDOW_BATCH) {
        e->childBatchCreateRequest++;
        e->childBatchCreateConsumed = 0;
        memset(&e->lastChildBatch, 0, sizeof(e->lastChildBatch));
        e->lastChildBatch.my_pid = e->myPid;
        e->lastChildBatch.linux_pid = e->linuxPid;
        UINT count = (UINT)msg->value;
        if (count > MYOS_IPC_MAX_CHILD_CONTROLS) count = MYOS_IPC_MAX_CHILD_CONTROLS;
        e->lastChildBatch.count = count;
        if (e->shared) {
            for (UINT i = 0; i < count; ++i) {
                MyProcessHostCreateChildWindowRequest* r = &e->lastChildBatch.items[i];
                memset(r, 0, sizeof(*r));
                r->my_pid = e->myPid;
                r->linux_pid = e->linuxPid;
                r->parent_hwnd = (HWND)msg->hwnd;
                r->id = (UINT)(e->shared->child_hwnd_ids[i] & 0xffffu);
                r->style = (DWORD)e->shared->child_hwnd_style[i];
                r->ex_style = (DWORD)e->shared->child_hwnd_ex_style[i];
                r->x = (int)e->shared->child_hwnd_x[i];
                r->y = (int)e->shared->child_hwnd_y[i];
                r->w = (int)e->shared->child_hwnd_w[i];
                r->h = (int)e->shared->child_hwnd_h[i];
                snprintf(r->class_name, sizeof(r->class_name), "%s", e->shared->child_hwnd_class[i]);
                snprintf(r->title, sizeof(r->title), "%s", e->shared->child_hwnd_text[i]);
            }
        }
        snprintf(e->lastEvent, sizeof(e->lastEvent), "ipc child batch count=%u parent=%u", (unsigned)count, (unsigned)msg->hwnd);
    }
    if (msg->opcode == MYOS_IPC_OP_CLIPBOARD_REQUEST) {
        ph_handle_clipboard_request_locked(e, msg);
    }
    if (msg->opcode == MYOS_IPC_OP_MENU_REQUEST) {
        ph_handle_menu_request_locked(e, msg);
    }
    if (msg->opcode == MYOS_IPC_OP_KERNEL_REQUEST) {
        ph_queue_kernel_request_locked(e, msg);
    }

    switch (msg->opcode) {
    case MYOS_IPC_OP_CREATE_WINDOW:
    case MYOS_IPC_OP_POST_MESSAGE:
    case MYOS_IPC_OP_DESTROY_WINDOW:
    case MYOS_IPC_OP_CREATE_CHILD_WINDOW:
    case MYOS_IPC_OP_ENABLE_WINDOW_REQ:
    case MYOS_IPC_OP_CREATE_CHILD_WINDOW_BATCH:
    case MYOS_IPC_OP_MOVE_WINDOW_REQ:
        ph_ready_enqueue_lane_locked(e, MYPROCESSHOST_READY_PROXY_POST);
        break;
    case MYOS_IPC_OP_USER32_CALL_REQ:
        ph_ready_enqueue_lane_locked(e, MYPROCESSHOST_READY_USER32_CALL);
        break;
    default:
        break;
    }

    snprintf(e->lastEvent, sizeof(e->lastEvent), "ipc op=%u val=%u text=%.40s", msg->opcode, msg->value, msg->text);
}

static void ph_drain_ipc_core_locked(MyProcessHostEntry* e, int respectSuppression)
{
    if (!e || !e->ipcEnabled || e->ipcFd < 0) return;
    if (respectSuppression && e->drainSuppressedEpoch == g_ProcessHostDrainEpoch) return;
    for (;;) {
        MyProcessIpcMessage msg;
        int receivedFd = -1;
        ssize_t n = ph_ipc_recv_msg_and_fd(e->ipcFd, &msg, &receivedFd);
        if (n == (ssize_t)sizeof(msg)) {
            if (msg.magic == MYOS_IPC_MAGIC && msg.version == MYOS_IPC_VERSION) ph_record_ipc_message_locked(e, &msg, receivedFd);
            else if (receivedFd >= 0) close(receivedFd);
            continue;
        }
        if (n == 0) break;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        if (n < 0 && errno == EINTR) continue;
        break;
    }
}

static void ph_drain_ipc_locked(MyProcessHostEntry* e)
{
    ph_drain_ipc_core_locked(e, 1);
}

static void ph_drain_ipc_force_locked(MyProcessHostEntry* e)
{
    ph_drain_ipc_core_locked(e, 0);
}

/* v846: FPS pump helpers are no longer a per-frame O(N) reset.  Advancing the
   epoch makes every proxy eligible again in O(1); individual active proxies set
   drainSuppressedEpoch when their socket has been drained for this pump pass. */
void MyProcessHostResetDrainSuppress(void)
{
    pthread_mutex_lock(&g_ProcessHostLock);
    g_ProcessHostDrainEpoch++;
    if (!g_ProcessHostDrainEpoch) {
        g_ProcessHostDrainEpoch = 1;
        for (int i = 0; i < MYPROCESSHOST_MAX; ++i)
            if (g_ProcessHost[i].valid) g_ProcessHost[i].drainSuppressedEpoch = 0;
    }
    pthread_mutex_unlock(&g_ProcessHostLock);
}

void MyProcessHostPumpDrainBegin(DWORD dwProcessId)
{
    pthread_mutex_lock(&g_ProcessHostLock);
    MyProcessHostEntry* e = ph_find_locked(dwProcessId);
    if (e) {
        e->drainSuppressedEpoch = 0;
        ph_drain_ipc_force_locked(e);
        e->drainSuppressedEpoch = g_ProcessHostDrainEpoch;
    }
    pthread_mutex_unlock(&g_ProcessHostLock);
}

BOOL MyProcessHostTakeReadyUser32Call(DWORD* lpProcessId)
{
    if (lpProcessId) *lpProcessId = 0;
    pthread_mutex_lock(&g_ProcessHostLock);
    BOOL ok = ph_ready_take_lane_locked(MYPROCESSHOST_READY_USER32_CALL, lpProcessId);
    pthread_mutex_unlock(&g_ProcessHostLock);
    SetLastError(ok ? ERROR_SUCCESS : ERROR_FILE_NOT_FOUND);
    return ok;
}

BOOL MyProcessHostTakeReadyProxyPost(DWORD* lpProcessId)
{
    if (lpProcessId) *lpProcessId = 0;
    pthread_mutex_lock(&g_ProcessHostLock);
    BOOL ok = ph_ready_take_lane_locked(MYPROCESSHOST_READY_PROXY_POST, lpProcessId);
    pthread_mutex_unlock(&g_ProcessHostLock);
    SetLastError(ok ? ERROR_SUCCESS : ERROR_FILE_NOT_FOUND);
    return ok;
}

void MyProcessHostRequeueReadyUser32Call(DWORD dwProcessId)
{
    pthread_mutex_lock(&g_ProcessHostLock);
    ph_ready_requeue_lane_locked(dwProcessId, MYPROCESSHOST_READY_USER32_CALL);
    pthread_mutex_unlock(&g_ProcessHostLock);
}

void MyProcessHostRequeueReadyProxyPost(DWORD dwProcessId)
{
    pthread_mutex_lock(&g_ProcessHostLock);
    ph_ready_requeue_lane_locked(dwProcessId, MYPROCESSHOST_READY_PROXY_POST);
    pthread_mutex_unlock(&g_ProcessHostLock);
}

BOOL MyProcessHostTrack(DWORD dwProcessId, int nLinuxPid, LPCSTR lpImageName)
{
    if (!dwProcessId || nLinuxPid <= 0) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }

    /* ProcessHost identities are committed only after all four Linux identity
       coordinates are known: host PID, pidfd, start time and PID namespace.
       There is deliberately no PID-only fallback. */
    ph_reaper_ensure();
    int epfd = __atomic_load_n(&g_ProcessHostReaperEpollFd, __ATOMIC_ACQUIRE);
    if (epfd < 0 || !MyProcessHostAsyncReaperActive()) {
        __atomic_add_fetch(&g_ProcessHostReaperFallbackPolls, 1u,
                           __ATOMIC_RELAXED);
        SetLastError(ERROR_NOT_SUPPORTED);
        return FALSE;
    }

    PhLinuxProcessIdentity identity;
    if (!ph_capture_linux_identity(nLinuxPid, &identity)) {
        __atomic_add_fetch(&g_ProcessHostReaperFallbackPolls, 1u,
                           __ATOMIC_RELAXED);
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    (void)ph_set_nonblocking(identity.pidfd);

    pthread_mutex_lock(&g_ProcessHostLock);
    if (ph_find_locked(dwProcessId)) {
        pthread_mutex_unlock(&g_ProcessHostLock);
        close(identity.pidfd);
        SetLastError(ERROR_ALREADY_EXISTS);
        return FALSE;
    }

    /* Add the pidfd while holding the table lock.  If it is already readable,
       the reaper may wake immediately but cannot inspect the entry until the
       exact identity below has been committed. */
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN | EPOLLERR | EPOLLHUP;
    ev.data.u64 = ph_reaper_epoll_tag(dwProcessId, identity.pidfd);
    if (epoll_ctl(epfd, EPOLL_CTL_ADD, identity.pidfd, &ev) != 0) {
        pthread_mutex_unlock(&g_ProcessHostLock);
        close(identity.pidfd);
        SetLastError(ERROR_INVALID_FUNCTION);
        return FALSE;
    }

    MyProcessHostEntry* e = ph_alloc_locked(dwProcessId);
    if (!e) {
        (void)epoll_ctl(epfd, EPOLL_CTL_DEL, identity.pidfd, NULL);
        pthread_mutex_unlock(&g_ProcessHostLock);
        close(identity.pidfd);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    e->myPid = dwProcessId;
    e->linuxPid = nLinuxPid;
    e->hostPid = identity.hostPid;
    e->state = MYPROCESSHOST_STATE_RUNNING;
    e->reapFd = identity.pidfd;
    e->reapFdRegistered = 1;
    e->linuxStartTime = identity.startTime;
    e->pidNamespaceDevice = identity.namespaceDevice;
    e->pidNamespaceInode = identity.namespaceInode;
    g_ProcessHostIdentitySerial++;
    if (!g_ProcessHostIdentitySerial) g_ProcessHostIdentitySerial++;
    e->identitySerial = g_ProcessHostIdentitySerial;
    e->exitNotified = 0;
    e->reapInProgress = 0;
    e->terminateRequested = 0;
    e->exitCode = STILL_ACTIVE;
    e->rawStatus = 0;
    e->pollCount = 0;
    e->reapCount = 0;
    e->killCount = 0;
    e->cleanupCount = 0;
    e->cleanupErrorCount = 0;
    e->resourcesClosed = 0;
    e->startMs = ph_now_ms();
    e->exitMs = 0;
    snprintf(e->imageName, sizeof(e->imageName), "%s", lpImageName && lpImageName[0] ? lpImageName : "process");
    snprintf(e->lastEvent, sizeof(e->lastEvent), "track linux-pid=%d", nLinuxPid);
    e->fileapiInheritEnabled = 0;
    e->fileapiInheritCount = 0;
    e->fileapiInheritManifestTextPreview[0] = '\0';
    e->fileapiInheritFdText[0] = '\0';
    e->fileapiInheritStatus[0] = '\0';
    __atomic_add_fetch(&g_ProcessHostReaperPidfdRegisters, 1u,
                       __ATOMIC_RELAXED);
    pthread_mutex_unlock(&g_ProcessHostLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

#define MYPROCESSHOST_FILEAPI_INHERIT_MAX 64u

static BOOL ph_fileapi_launch_is_enabled(const MyProcessHostFileApiInheritLaunch* launch)
{
    return launch && launch->enabled && launch->fdCount && launch->fds &&
           launch->manifestText && launch->manifestText[0] &&
           launch->fdText && launch->fdText[0];
}

static BOOL ph_fileapi_launch_validate(const MyProcessHostFileApiInheritLaunch* launch)
{
    if (!launch || !launch->enabled) { SetLastError(ERROR_SUCCESS); return TRUE; }
    if (!ph_fileapi_launch_is_enabled(launch)) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (launch->fdCount > MYPROCESSHOST_FILEAPI_INHERIT_MAX) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (strlen(launch->fdText) >= MYOS_FILEAPI_INHERIT_FD_TEXT_CHARS) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    for (DWORD i = 0; i < launch->fdCount; ++i) {
        if (launch->fds[i] < 0 || fcntl(launch->fds[i], F_GETFD) < 0) {
            SetLastError(ERROR_INVALID_HANDLE);
            return FALSE;
        }
    }
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

static BOOL ph_set_fd_cloexec_bit(int fd, int closeOnExec)
{
    int flags = fcntl(fd, F_GETFD);
    if (flags < 0) return FALSE;
    int want = closeOnExec ? (flags | FD_CLOEXEC) : (flags & ~FD_CLOEXEC);
    if (want == flags) return TRUE;
    return fcntl(fd, F_SETFD, want) == 0 ? TRUE : FALSE;
}

static BOOL ph_set_launch_fds_cloexec(const MyProcessHostFileApiInheritLaunch* launch,
                                      int closeOnExec,
                                      DWORD* errOut)
{
    if (errOut) *errOut = ERROR_SUCCESS;
    if (!ph_fileapi_launch_is_enabled(launch)) return TRUE;
    for (DWORD i = 0; i < launch->fdCount; ++i) {
        if (!ph_set_fd_cloexec_bit(launch->fds[i], closeOnExec)) {
            if (errOut) *errOut = ERROR_INVALID_HANDLE;
            return FALSE;
        }
    }
    return TRUE;
}

static void ph_copy_text_preview(char* dst, size_t dstCb, const char* src)
{
    if (!dst || !dstCb) return;
    snprintf(dst, dstCb, "%s", src && src[0] ? src : "");
}

static BOOL ph_spawn_child_with_mode(DWORD dwProcessId,
                                     LPCSTR lpChildExePath,
                                     LPCSTR lpDirectory,
                                     LPCSTR lpImageName,
                                     LPCSTR lpMode,
                                     int argc,
                                     char* const argv[],
                                     const MyProcessHostFileApiInheritLaunch* lpFileApiInherit,
                                     int* outLinuxPid)
{
    if (outLinuxPid) *outLinuxPid = 0;
    if (!dwProcessId || !lpChildExePath || !lpChildExePath[0] || !lpMode || !lpMode[0]) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!ph_directory_is_usable(lpDirectory)) return FALSE;

    BOOL fileApiInherit = ph_fileapi_launch_is_enabled(lpFileApiInherit) ? TRUE : FALSE;
    if (lpFileApiInherit && lpFileApiInherit->enabled && !fileApiInherit) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (fileApiInherit && !ph_fileapi_launch_validate(lpFileApiInherit)) return FALSE;

    int sv[2] = { -1, -1 };
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) != 0) {
        SetLastError(ERROR_INVALID_FUNCTION);
        return FALSE;
    }
    (void)ph_set_nonblocking(sv[0]);

    char shmName[96];
    snprintf(shmName, sizeof(shmName), "/myos_v73_%u_%lu", (unsigned)dwProcessId, (unsigned long)ph_now_ms());
    int shmFd = shm_open(shmName, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (shmFd < 0) {
        close(sv[0]); close(sv[1]);
        SetLastError(ERROR_INVALID_FUNCTION);
        return FALSE;
    }
    /* v184: child reopens by shared-name; the inherited shm fd must not leak
       through exec into myos_apphost_child. */
    (void)fcntl(shmFd, F_SETFD, FD_CLOEXEC);
    if (ftruncate(shmFd, (off_t)sizeof(MyProcessIpcShared)) != 0) {
        close(sv[0]); close(sv[1]); close(shmFd); shm_unlink(shmName);
        SetLastError(ERROR_INVALID_FUNCTION);
        return FALSE;
    }
    MyProcessIpcShared* shared = (MyProcessIpcShared*)mmap(NULL, sizeof(MyProcessIpcShared), PROT_READ | PROT_WRITE, MAP_SHARED, shmFd, 0);
    if (shared == MAP_FAILED) {
        close(sv[0]); close(sv[1]); close(shmFd); shm_unlink(shmName);
        SetLastError(ERROR_INVALID_FUNCTION);
        return FALSE;
    }
    memset(shared, 0, sizeof(*shared));
    shared->magic = MYOS_IPC_SHARED_MAGIC;
    shared->version = MYOS_IPC_SHARED_VERSION;
    shared->my_pid = dwProcessId;
    shared->parent_pid = (uint32_t)getpid();
    snprintf(shared->image, sizeof(shared->image), "%s", lpImageName && lpImageName[0] ? lpImageName : "child");
    snprintf(shared->status, sizeof(shared->status), "parent-created");
    if (fileApiInherit) {
        shared->fileapi_inherit_enabled = 1;
        shared->fileapi_inherit_count = lpFileApiInherit->fdCount;
        ph_copy_text_preview(shared->fileapi_inherit_manifest_path,
                             sizeof(shared->fileapi_inherit_manifest_path),
                             "env:manifest-text");
        ph_copy_text_preview(shared->fileapi_inherit_manifest_text_preview,
                             sizeof(shared->fileapi_inherit_manifest_text_preview),
                             lpFileApiInherit->manifestText);
        ph_copy_text_preview(shared->fileapi_inherit_fd_text,
                             sizeof(shared->fileapi_inherit_fd_text),
                             lpFileApiInherit->fdText);
        snprintf(shared->fileapi_inherit_status, sizeof(shared->fileapi_inherit_status),
                 "parent-prepared env manifest+fd handoff count=%u", (unsigned)lpFileApiInherit->fdCount);
    }

    char ipcFdStr[24];
    snprintf(ipcFdStr, sizeof(ipcFdStr), "%d", sv[1]);

    char fileApiCountStr[24];
    snprintf(fileApiCountStr, sizeof(fileApiCountStr), "%u", fileApiInherit ? (unsigned)lpFileApiInherit->fdCount : 0u);

    char* childArgv[MYPROCESSHOST_MAX_ARGC + 9];
    int ai = 0;
    childArgv[ai++] = (char*)lpChildExePath;
    childArgv[ai++] = "--ipc-fd";
    childArgv[ai++] = ipcFdStr;
    childArgv[ai++] = "--shared-name";
    childArgv[ai++] = shmName;
    childArgv[ai++] = "--my-pid";
    char myPidStr[24];
    snprintf(myPidStr, sizeof(myPidStr), "%u", (unsigned)dwProcessId);
    childArgv[ai++] = myPidStr;
    childArgv[ai++] = (char*)lpMode;
    childArgv[ai++] = (char*)(lpImageName && lpImageName[0] ? lpImageName : "child");
    for (int i = 0; i < argc && argv && ai < (int)(sizeof(childArgv)/sizeof(childArgv[0])) - 1; i++)
        childArgv[ai++] = argv[i];
    childArgv[ai] = NULL;

    DWORD fdFlagErr = ERROR_SUCCESS;
    if (fileApiInherit && !ph_set_launch_fds_cloexec(lpFileApiInherit, 0, &fdFlagErr)) {
        close(sv[0]); close(sv[1]); munmap(shared, sizeof(*shared)); close(shmFd); shm_unlink(shmName);
        SetLastError(fdFlagErr ? fdFlagErr : ERROR_INVALID_HANDLE);
        return FALSE;
    }

    pid_t cpid = fork();
    if (cpid < 0) {
        if (fileApiInherit) (void)ph_set_launch_fds_cloexec(lpFileApiInherit, 1, NULL);
        close(sv[0]); close(sv[1]); munmap(shared, sizeof(*shared)); close(shmFd); shm_unlink(shmName);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    if (cpid == 0) {
        close(sv[0]);
        /* Publish locators, not authority.  SDK Kernel32 accepts this logical
         * PID only after the inherited socket peer and the ProcessHost-owned
         * shared identity record prove the same parent/child tuple. */
        shared->child_pid = (uint32_t)getpid();
        if (setenv(MYOS_PROCESS_ID_ENV, myPidStr, 1) != 0 ||
            setenv(MYOS_PROCESS_IDENTITY_FD_ENV, ipcFdStr, 1) != 0 ||
            setenv(MYOS_PROCESS_IDENTITY_SHARED_ENV, shmName, 1) != 0) {
            fprintf(stderr, "[v1237 processhost child] setenv(identity bootstrap) failed: %s\n",
                    strerror(errno));
            _exit(125);
        }
        if (fileApiInherit) {
            if (setenv(MYOS_FILEAPI_INHERIT_ENV_MANIFEST_TEXT, lpFileApiInherit->manifestText, 1) != 0 ||
                setenv(MYOS_FILEAPI_INHERIT_ENV_FDS, lpFileApiInherit->fdText, 1) != 0 ||
                setenv(MYOS_FILEAPI_INHERIT_ENV_COUNT, fileApiCountStr, 1) != 0 ||
                setenv(MYOS_FILEAPI_INHERIT_ENV_VERSION, "1030", 1) != 0) {
                fprintf(stderr, "[v1030 processhost child] setenv(fileapi inherit) failed: %s\n", strerror(errno));
                _exit(125);
            }
            unsetenv(MYOS_FILEAPI_INHERIT_ENV_MANIFEST);
        }
        ph_child_chdir_or_exit(lpDirectory);
        execv(lpChildExePath, childArgv);
        fprintf(stderr, "[v73 processhost child] execv('%s') failed: %s\n", lpChildExePath, strerror(errno));
        _exit(126);
    }

    if (fileApiInherit && !ph_set_launch_fds_cloexec(lpFileApiInherit, 1, &fdFlagErr)) {
        (void)kill(cpid, SIGKILL);
        (void)waitpid(cpid, NULL, 0);
        close(sv[0]); close(sv[1]); munmap(shared, sizeof(*shared)); close(shmFd); shm_unlink(shmName);
        SetLastError(fdFlagErr ? fdFlagErr : ERROR_INVALID_HANDLE);
        return FALSE;
    }

    close(sv[1]);
    if (!MyProcessHostTrack(dwProcessId, (int)cpid, lpImageName)) {
        /* v184: if the internal ProcessHost table cannot commit the child,
           rollback the already-forked Linux process instead of leaking it. */
        (void)kill(cpid, SIGKILL);
        (void)waitpid(cpid, NULL, 0);
        close(sv[0]); munmap(shared, sizeof(*shared)); close(shmFd); shm_unlink(shmName);
        return FALSE;
    }

    pthread_mutex_lock(&g_ProcessHostLock);
    MyProcessHostEntry* e = ph_find_locked(dwProcessId);
    if (e) {
        e->ipcEnabled = 1;
        e->ipcFd = sv[0];
        ph_ipc_epoll_register(dwProcessId, sv[0]);
        e->sharedFd = shmFd;
        e->shared = shared;
        snprintf(e->sharedName, sizeof(e->sharedName), "%s", shmName);
        if (fileApiInherit) {
            e->fileapiInheritEnabled = 1;
            e->fileapiInheritCount = lpFileApiInherit->fdCount;
            ph_copy_text_preview(e->fileapiInheritManifestTextPreview,
                                 sizeof(e->fileapiInheritManifestTextPreview),
                                 lpFileApiInherit->manifestText);
            ph_copy_text_preview(e->fileapiInheritFdText,
                                 sizeof(e->fileapiInheritFdText),
                                 lpFileApiInherit->fdText);
            snprintf(e->fileapiInheritStatus, sizeof(e->fileapiInheritStatus),
                     "parent-forked env manifest+fd handoff count=%u", (unsigned)lpFileApiInherit->fdCount);
        }
        snprintf(e->lastEvent, sizeof(e->lastEvent), "fork/exec pid=%d ipc-fd=%d shm=v73%s", (int)cpid, sv[0], fileApiInherit ? " fileapi-inherit-env" : "");
    }
    pthread_mutex_unlock(&g_ProcessHostLock);

    if (outLinuxPid) *outLinuxPid = (int)cpid;
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL MyProcessHostSpawnConsoleWithFileApiInheritance(DWORD dwProcessId,
                               LPCSTR lpChildExePath,
                               LPCSTR lpDirectory,
                               LPCSTR lpImageName,
                               int argc,
                               char* const argv[],
                               const MyProcessHostFileApiInheritLaunch* lpFileApiInherit,
                               int* outLinuxPid)
{
    return ph_spawn_child_with_mode(dwProcessId, lpChildExePath, lpDirectory,
                                    lpImageName, "--console", argc, argv,
                                    lpFileApiInherit, outLinuxPid);
}

BOOL MyProcessHostSpawnConsole(DWORD dwProcessId,
                               LPCSTR lpChildExePath,
                               LPCSTR lpDirectory,
                               LPCSTR lpImageName,
                               int argc,
                               char* const argv[],
                               int* outLinuxPid)
{
    return MyProcessHostSpawnConsoleWithFileApiInheritance(dwProcessId,
                                                          lpChildExePath,
                                                          lpDirectory,
                                                          lpImageName,
                                                          argc,
                                                          argv,
                                                          NULL,
                                                          outLinuxPid);
}


BOOL MyProcessHostSpawnGui(DWORD dwProcessId,
                           LPCSTR lpChildExePath,
                           LPCSTR lpDirectory,
                           LPCSTR lpImageName,
                           LPCSTR lpTitle,
                           LPCSTR lpPath,
                           int x,
                           int y,
                           int w,
                           int h,
                           int* outLinuxPid)
{
    char argTitle[96], argX[24], argY[24], argW[24], argH[24], argPath[512];
    snprintf(argTitle, sizeof(argTitle), "%s", lpTitle && lpTitle[0] ? lpTitle : "myOS IPC GUI Child");
    snprintf(argX, sizeof(argX), "%d", x);
    snprintf(argY, sizeof(argY), "%d", y);
    snprintf(argW, sizeof(argW), "%d", w);
    snprintf(argH, sizeof(argH), "%d", h);
    snprintf(argPath, sizeof(argPath), "%s", lpPath && lpPath[0] ? lpPath : "");
    char* argv[6] = { argTitle, argX, argY, argW, argH, argPath };
    return ph_spawn_child_with_mode(dwProcessId, lpChildExePath, lpDirectory, lpImageName, "--gui", 6, argv, NULL, outLinuxPid);
}

BOOL MyProcessHostTakeCreateWindowRequest(DWORD dwProcessId, MyProcessHostCreateWindowRequest* lpRequest)
{
    if (!lpRequest) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    memset(lpRequest, 0, sizeof(*lpRequest));

    pthread_mutex_lock(&g_ProcessHostLock);
    MyProcessHostEntry* e = ph_find_locked(dwProcessId);
    if (!e) { pthread_mutex_unlock(&g_ProcessHostLock); SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    ph_drain_ipc_locked(e);
    if (!e->guiCreateRequest || e->guiCreateConsumed || !e->shared || !e->shared->gui_request) {
        pthread_mutex_unlock(&g_ProcessHostLock);
        SetLastError(ERROR_INVALID_FUNCTION);
        return FALSE;
    }
    *lpRequest = e->lastCreate;
    lpRequest->my_pid = e->myPid;
    lpRequest->linux_pid = e->linuxPid;
    lpRequest->x = (int)e->shared->gui_x;
    lpRequest->y = (int)e->shared->gui_y;
    lpRequest->w = (int)e->shared->gui_w;
    lpRequest->h = (int)e->shared->gui_h;
    lpRequest->class_style = e->shared->gui_class_style ? e->shared->gui_class_style : lpRequest->class_style;
    snprintf(lpRequest->class_name, sizeof(lpRequest->class_name), "%s", e->shared->gui_class[0] ? e->shared->gui_class : (lpRequest->class_name[0] ? lpRequest->class_name : "myOS.IPCProxyWindow"));
    snprintf(lpRequest->title, sizeof(lpRequest->title), "%s", e->shared->gui_title[0] ? e->shared->gui_title : (lpRequest->title[0] ? lpRequest->title : "myOS IPC GUI Child"));
    e->guiCreateConsumed = 1;
    snprintf(e->guiClass, sizeof(e->guiClass), "%s", lpRequest->class_name);
    snprintf(e->guiTitle, sizeof(e->guiTitle), "%s", lpRequest->title);
    snprintf(e->lastEvent, sizeof(e->lastEvent), "take CREATE_WINDOW %.40s", lpRequest->title);
    pthread_mutex_unlock(&g_ProcessHostLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL MyProcessHostAckCreateWindow(DWORD dwProcessId, HWND hwnd, DWORD windowIndex, BOOL ok, LPCSTR lpText)
{
    pthread_mutex_lock(&g_ProcessHostLock);
    MyProcessHostEntry* e = ph_find_locked(dwProcessId);
    if (!e) { pthread_mutex_unlock(&g_ProcessHostLock); SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (e->shared) {
        e->shared->gui_ack = ok ? 1u : 2u;
        e->shared->gui_hwnd = (uint32_t)hwnd;
        e->shared->gui_window_index = windowIndex;
        snprintf(e->shared->status, sizeof(e->shared->status), "%s", ok ? "parent-created-window" : "parent-create-window-failed");
    }
    e->guiCreateAck = ok ? 1u : 2u;
    e->guiHwnd = (DWORD)hwnd;
    e->guiWindowIndex = windowIndex;
    MyProcessIpcMessage msg;
    memset(&msg, 0, sizeof(msg));
    msg.magic = MYOS_IPC_MAGIC;
    msg.version = MYOS_IPC_VERSION;
    msg.opcode = ok ? MYOS_IPC_OP_WINDOW_ACK : MYOS_IPC_OP_WINDOW_FAIL;
    msg.my_pid = dwProcessId;
    msg.child_pid = (uint32_t)e->linuxPid;
    msg.value = (uint32_t)hwnd;
    snprintf(msg.text, sizeof(msg.text), "%s", lpText && lpText[0] ? lpText : (ok ? "CreateWindowExA ACK" : "CreateWindowExA failed"));
    if (e->ipcEnabled && e->ipcFd >= 0) (void)ph_ipc_send_msg_locked(e, &msg);
    snprintf(e->lastEvent, sizeof(e->lastEvent), "CREATE_WINDOW %s hwnd=%u idx=%u", ok ? "ack" : "fail", (unsigned)hwnd, (unsigned)windowIndex);
    pthread_mutex_unlock(&g_ProcessHostLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}


BOOL MyProcessHostUpdateGuiRect(DWORD dwProcessId, int x, int y, int w, int h)
{
    pthread_mutex_lock(&g_ProcessHostLock);
    MyProcessHostEntry* e = ph_find_locked(dwProcessId);
    if (!e || !e->shared) {
        pthread_mutex_unlock(&g_ProcessHostLock);
        return FALSE;
    }
    e->shared->gui_x = (uint32_t)x;
    e->shared->gui_y = (uint32_t)y;
    e->shared->gui_w = (uint32_t)w;
    e->shared->gui_h = (uint32_t)h;
    pthread_mutex_unlock(&g_ProcessHostLock);
    return TRUE;
}


static void ph_msgmarshal_begin(MyProcessIpcShared* sh, HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, uint32_t kind)
{
    if (!sh) return;
    sh->msgmarshal_enabled = 1u;
    sh->msgmarshal_request++;
    sh->msgmarshal_last_hwnd = (uint32_t)hwnd;
    sh->msgmarshal_last_msg = (uint32_t)msg;
    sh->msgmarshal_kind = kind;
    sh->msgmarshal_flags = 0u;
    sh->msgmarshal_wparam = (uint64_t)(uintptr_t)wParam;
    sh->msgmarshal_lparam = (uint64_t)(uintptr_t)lParam;
    sh->msgmarshal_cb_in = 0u;
    sh->msgmarshal_cb_out = 0u;
    sh->msgmarshal_cb_copied = 0u;
    sh->msgmarshal_cb_returned = 0u;
    sh->msgmarshal_result = 0u;
    memset(sh->msgmarshal_text, 0, sizeof(sh->msgmarshal_text));
    memset(sh->msgmarshal_bytes, 0, sizeof(sh->msgmarshal_bytes));
}

static void ph_msgmarshal_copy_bytes(MyProcessIpcShared* sh, const void* ptr, uint32_t cb)
{
    if (!sh || !ptr || !cb) return;
    uint32_t n = cb;
    if (n > sizeof(sh->msgmarshal_bytes)) n = (uint32_t)sizeof(sh->msgmarshal_bytes);
    memcpy(sh->msgmarshal_bytes, ptr, n);
    sh->msgmarshal_cb_in = cb;
    sh->msgmarshal_cb_copied = n;
}

static void ph_msgmarshal_copy_texta(MyProcessIpcShared* sh, const char* text)
{
    if (!sh || !text) return;
    size_t n = strnlen(text, sizeof(sh->msgmarshal_text) - 1u);
    memcpy(sh->msgmarshal_text, text, n);
    sh->msgmarshal_text[n] = 0;
    ph_msgmarshal_copy_bytes(sh, text, (uint32_t)(n + 1u));
}

static void ph_msgmarshal_copy_textw(MyProcessIpcShared* sh, const WCHAR* text)
{
    if (!sh || !text) return;
    int need = WideCharToMultiByte(CP_UTF8, 0, text, -1, NULL, 0, NULL, NULL);
    if (need > 0) {
        int cap = (int)sizeof(sh->msgmarshal_text);
        WideCharToMultiByte(CP_UTF8, 0, text, -1, sh->msgmarshal_text, cap, NULL, NULL);
        sh->msgmarshal_text[sizeof(sh->msgmarshal_text) - 1u] = 0;
    }
    size_t units = 0;
    while (text[units] && units < (sizeof(sh->msgmarshal_bytes) / sizeof(WCHAR)) - 1u) units++;
    ph_msgmarshal_copy_bytes(sh, text, (uint32_t)((units + 1u) * sizeof(WCHAR)));
}

static const char* ph_msg_name_for_marshal(UINT msg)
{
    switch (msg) {
    case WM_SETTEXT: return "WM_SETTEXT";
    case WM_GETTEXT: return "WM_GETTEXT";
    case WM_GETTEXTLENGTH: return "WM_GETTEXTLENGTH";
    case WM_COPYDATA: return "WM_COPYDATA";
    case WM_DROPFILES: return "WM_DROPFILES";
    case WM_NOTIFY: return "WM_NOTIFY";
    case TVM_GETITEMA: return "TVM_GETITEMA";
    case TVM_GETITEMW: return "TVM_GETITEMW";
    case LVM_INSERTITEMA: return "LVM_INSERTITEMA";
    case LVM_INSERTITEMW: return "LVM_INSERTITEMW";
    case LVM_SETITEMA: return "LVM_SETITEMA";
    case LVM_SETITEMW: return "LVM_SETITEMW";
    case LVM_SETITEMTEXTA: return "LVM_SETITEMTEXTA";
    case LVM_SETITEMTEXTW: return "LVM_SETITEMTEXTW";
    case LVM_GETITEMA: return "LVM_GETITEMA";
    case LVM_GETITEMW: return "LVM_GETITEMW";
    case TCM_INSERTITEMA: return "TCM_INSERTITEMA";
    case TCM_INSERTITEMW: return "TCM_INSERTITEMW";
    case TCM_SETITEMA: return "TCM_SETITEMA";
    case TCM_SETITEMW: return "TCM_SETITEMW";
    case HDM_INSERTITEMA: return "HDM_INSERTITEMA";
    case HDM_INSERTITEMW: return "HDM_INSERTITEMW";
    case HDM_SETITEMA: return "HDM_SETITEMA";
    case HDM_SETITEMW: return "HDM_SETITEMW";
    case SB_SETTEXTA: return "SB_SETTEXTA";
    case SB_SETTEXTW: return "SB_SETTEXTW";
    case SB_GETTEXTA: return "SB_GETTEXTA";
    case SB_GETTEXTW: return "SB_GETTEXTW";
    case SB_GETTEXTLENGTHA: return "SB_GETTEXTLENGTHA";
    case SB_GETTEXTLENGTHW: return "SB_GETTEXTLENGTHW";
    default: return "MSG";
    }
}

static void ph_marshal_common_control_text(MyProcessIpcShared* sh, UINT msg, LPARAM lParam)
{
    if (!sh || !lParam) return;
    switch (msg) {
    case LVM_INSERTITEMA:
    case LVM_SETITEMA:
    case LVM_SETITEMTEXTA: {
        const LVITEMA* it = (const LVITEMA*)(uintptr_t)lParam;
        ph_msgmarshal_copy_bytes(sh, it, (uint32_t)sizeof(*it));
        if (it->pszText) ph_msgmarshal_copy_texta(sh, it->pszText);
        break;
    }
    case LVM_INSERTITEMW:
    case LVM_SETITEMW:
    case LVM_SETITEMTEXTW: {
        const LVITEMW* it = (const LVITEMW*)(uintptr_t)lParam;
        ph_msgmarshal_copy_bytes(sh, it, (uint32_t)sizeof(*it));
        if (it->pszText) ph_msgmarshal_copy_textw(sh, it->pszText);
        break;
    }
    case TCM_INSERTITEMA:
    case TCM_SETITEMA: {
        const TCITEMA* it = (const TCITEMA*)(uintptr_t)lParam;
        ph_msgmarshal_copy_bytes(sh, it, (uint32_t)sizeof(*it));
        if (it->pszText) ph_msgmarshal_copy_texta(sh, it->pszText);
        break;
    }
    case TCM_INSERTITEMW:
    case TCM_SETITEMW: {
        const TCITEMW* it = (const TCITEMW*)(uintptr_t)lParam;
        ph_msgmarshal_copy_bytes(sh, it, (uint32_t)sizeof(*it));
        if (it->pszText) ph_msgmarshal_copy_textw(sh, it->pszText);
        break;
    }
    case HDM_INSERTITEMA:
    case HDM_SETITEMA: {
        const HDITEMA* it = (const HDITEMA*)(uintptr_t)lParam;
        ph_msgmarshal_copy_bytes(sh, it, (uint32_t)sizeof(*it));
        if (it->pszText) ph_msgmarshal_copy_texta(sh, it->pszText);
        break;
    }
    case HDM_INSERTITEMW:
    case HDM_SETITEMW: {
        const HDITEMW* it = (const HDITEMW*)(uintptr_t)lParam;
        ph_msgmarshal_copy_bytes(sh, it, (uint32_t)sizeof(*it));
        if (it->pszText) ph_msgmarshal_copy_textw(sh, it->pszText);
        break;
    }
    default:
        break;
    }
}

static uint32_t ph_classify_pointer_message(UINT msg)
{
    switch (msg) {
    case WM_SETTEXT: return MYOS_MSGMARSHAL_TEXTA;
    case WM_GETTEXT:
    case WM_GETTEXTLENGTH:
    case SB_GETTEXTA:
    case SB_GETTEXTLENGTHA:
    case LVM_GETITEMTEXTA:
    case LVM_GETITEMA:
    case TCM_GETITEMA:
    case HDM_GETITEMA:
        return MYOS_MSGMARSHAL_OUTTEXTA;
    case SB_GETTEXTW:
    case SB_GETTEXTLENGTHW:
    case LVM_GETITEMTEXTW:
    case LVM_GETITEMW:
    case TCM_GETITEMW:
    case HDM_GETITEMW:
        return MYOS_MSGMARSHAL_OUTTEXTW;
    case WM_COPYDATA: return MYOS_MSGMARSHAL_COPYDATA;
    case WM_DROPFILES: return MYOS_MSGMARSHAL_HDROP;
    case WM_NOTIFY: return MYOS_MSGMARSHAL_NMHDR;
    case LVM_INSERTITEMA:
    case LVM_SETITEMA:
    case LVM_SETITEMTEXTA:
    case TCM_INSERTITEMA:
    case TCM_SETITEMA:
    case HDM_INSERTITEMA:
    case HDM_SETITEMA:
    case SB_SETTEXTA:
        return MYOS_MSGMARSHAL_STRUCTA;
    case LVM_INSERTITEMW:
    case LVM_SETITEMW:
    case LVM_SETITEMTEXTW:
    case TCM_INSERTITEMW:
    case TCM_SETITEMW:
    case HDM_INSERTITEMW:
    case HDM_SETITEMW:
    case SB_SETTEXTW:
        return MYOS_MSGMARSHAL_STRUCTW;
    default:
        return MYOS_MSGMARSHAL_NONE;
    }
}

static uint32_t ph_notify_payload_size(const NMHDR* nm)
{
    if (!nm) return 0;
    switch (nm->code) {
    case LVN_GETDISPINFOA: return (uint32_t)sizeof(NMLVDISPINFOA);
    case LVN_GETDISPINFOW: return (uint32_t)sizeof(NMLVDISPINFOW);
    case TVN_GETDISPINFOA: return (uint32_t)sizeof(NMTVDISPINFOA);
    case TVN_GETDISPINFOW: return (uint32_t)sizeof(NMTVDISPINFOW);
    case TVN_SELCHANGINGA:
    case TVN_SELCHANGEDA:
    case TVN_ITEMEXPANDINGA: return (uint32_t)sizeof(NMTREEVIEWA);
    case TVN_SELCHANGINGW:
    case TVN_SELCHANGEDW:
    case TVN_ITEMEXPANDINGW: return (uint32_t)sizeof(NMTREEVIEWW);
    case LVN_ITEMACTIVATE: return (uint32_t)sizeof(NMITEMACTIVATE);
    case NM_CUSTOMDRAW: return (uint32_t)sizeof(NMLVCUSTOMDRAW);
    case HDN_ITEMCHANGINGA:
    case HDN_ITEMCHANGEDA:
    case HDN_ITEMCLICKA: return (uint32_t)sizeof(NMHEADERA);
    case HDN_ITEMCHANGINGW:
    case HDN_ITEMCHANGEDW:
    case HDN_ITEMCLICKW: return (uint32_t)sizeof(NMHEADERW);
    case TCN_SELCHANGE:
    case TCN_SELCHANGING:
    default: return (uint32_t)sizeof(NMHDR);
    }
}

static void ph_marshal_notify(MyProcessIpcShared* sh, LPARAM lParam)
{
    if (!sh || !lParam) return;
    const NMHDR* nm = (const NMHDR*)(uintptr_t)lParam;
    uint32_t cb = ph_notify_payload_size(nm);
    if (cb > MYOS_MSGMARSHAL_MAX_BYTES) cb = MYOS_MSGMARSHAL_MAX_BYTES;
    ph_msgmarshal_copy_bytes(sh, nm, cb);
    if (nm->code == LVN_GETDISPINFOA) {
        const NMLVDISPINFOA* di = (const NMLVDISPINFOA*)nm;
        sh->msgmarshal_cb_out = (di->item.pszText && di->item.cchTextMax > 0) ? (uint32_t)di->item.cchTextMax : 0u;
    } else if (nm->code == LVN_GETDISPINFOW) {
        const NMLVDISPINFOW* di = (const NMLVDISPINFOW*)nm;
        sh->msgmarshal_cb_out = (di->item.pszText && di->item.cchTextMax > 0) ? (uint32_t)di->item.cchTextMax * (uint32_t)sizeof(WCHAR) : 0u;
    } else if (nm->code == TVN_GETDISPINFOA) {
        const NMTVDISPINFOA* di = (const NMTVDISPINFOA*)nm;
        sh->msgmarshal_cb_out = (di->item.pszText && di->item.cchTextMax > 0) ? (uint32_t)di->item.cchTextMax : 0u;
    } else if (nm->code == TVN_GETDISPINFOW) {
        const NMTVDISPINFOW* di = (const NMTVDISPINFOW*)nm;
        sh->msgmarshal_cb_out = (di->item.pszText && di->item.cchTextMax > 0) ? (uint32_t)di->item.cchTextMax * (uint32_t)sizeof(WCHAR) : 0u;
    }
    snprintf(sh->msgmarshal_text, sizeof(sh->msgmarshal_text),
             "hwndFrom=%u id=%llu code=0x%x cb=%u",
             (unsigned)(uintptr_t)nm->hwndFrom, (unsigned long long)nm->idFrom,
             (unsigned)nm->code, (unsigned)cb);
}


static void ph_marshal_common_control_get(MyProcessIpcShared* sh, UINT msg, LPARAM lParam)
{
    if (!sh || !lParam) return;
    switch (msg) {
    case LVM_GETITEMTEXTA:
    case LVM_GETITEMA: {
        const LVITEMA* it = (const LVITEMA*)(uintptr_t)lParam;
        ph_msgmarshal_copy_bytes(sh, it, (uint32_t)sizeof(*it));
        sh->msgmarshal_cb_out = (it && it->cchTextMax > 0) ? (uint32_t)it->cchTextMax : 0u;
        break;
    }
    case LVM_GETITEMTEXTW:
    case LVM_GETITEMW: {
        const LVITEMW* it = (const LVITEMW*)(uintptr_t)lParam;
        ph_msgmarshal_copy_bytes(sh, it, (uint32_t)sizeof(*it));
        sh->msgmarshal_cb_out = (it && it->cchTextMax > 0) ? (uint32_t)it->cchTextMax * (uint32_t)sizeof(WCHAR) : 0u;
        break;
    }
    case TCM_GETITEMA: {
        const TCITEMA* it = (const TCITEMA*)(uintptr_t)lParam;
        ph_msgmarshal_copy_bytes(sh, it, (uint32_t)sizeof(*it));
        sh->msgmarshal_cb_out = (it && it->cchTextMax > 0) ? (uint32_t)it->cchTextMax : 0u;
        break;
    }
    case TCM_GETITEMW: {
        const TCITEMW* it = (const TCITEMW*)(uintptr_t)lParam;
        ph_msgmarshal_copy_bytes(sh, it, (uint32_t)sizeof(*it));
        sh->msgmarshal_cb_out = (it && it->cchTextMax > 0) ? (uint32_t)it->cchTextMax * (uint32_t)sizeof(WCHAR) : 0u;
        break;
    }
    case HDM_GETITEMA: {
        const HDITEMA* it = (const HDITEMA*)(uintptr_t)lParam;
        ph_msgmarshal_copy_bytes(sh, it, (uint32_t)sizeof(*it));
        sh->msgmarshal_cb_out = (it && it->cchTextMax > 0) ? (uint32_t)it->cchTextMax : 0u;
        break;
    }
    case HDM_GETITEMW: {
        const HDITEMW* it = (const HDITEMW*)(uintptr_t)lParam;
        ph_msgmarshal_copy_bytes(sh, it, (uint32_t)sizeof(*it));
        sh->msgmarshal_cb_out = (it && it->cchTextMax > 0) ? (uint32_t)it->cchTextMax * (uint32_t)sizeof(WCHAR) : 0u;
        break;
    }
    default:
        break;
    }
}

static void ph_marshal_pointer_message(MyProcessIpcShared* sh, HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, MyProcessIpcMessage* m)
{
    uint32_t kind = ph_classify_pointer_message(msg);
    if (!sh || !kind || !m) return;
    ph_msgmarshal_begin(sh, hwnd, msg, wParam, lParam, kind);
    switch (msg) {
    case WM_SETTEXT:
        ph_msgmarshal_copy_texta(sh, (const char*)(uintptr_t)lParam);
        m->lparam = 0;
        break;
    case WM_GETTEXT:
    case SB_GETTEXTA:
        sh->msgmarshal_cb_out = (uint32_t)wParam;
        m->lparam = 0;
        break;
    case SB_GETTEXTW:
        sh->msgmarshal_cb_out = (uint32_t)wParam * (uint32_t)sizeof(WCHAR);
        m->lparam = 0;
        break;
    case LVM_GETITEMTEXTA:
    case LVM_GETITEMTEXTW:
    case LVM_GETITEMA:
    case LVM_GETITEMW:
    case TCM_GETITEMA:
    case TCM_GETITEMW:
    case HDM_GETITEMA:
    case HDM_GETITEMW:
        ph_marshal_common_control_get(sh, msg, lParam);
        m->lparam = 0;
        break;
    case WM_GETTEXTLENGTH:
    case SB_GETTEXTLENGTHA:
    case SB_GETTEXTLENGTHW:
        sh->msgmarshal_cb_out = 0;
        m->lparam = 0;
        break;
    case WM_NOTIFY:
        ph_marshal_notify(sh, lParam);
        m->lparam = 0;
        break;
    case WM_COPYDATA:
        /* Rich COPYDATA lane is filled by the existing block below; this common
           lane still records that the message used typed pointer marshalling. */
        break;
    case WM_DROPFILES:
        break;
    case SB_SETTEXTA:
        ph_msgmarshal_copy_texta(sh, (const char*)(uintptr_t)lParam);
        m->lparam = 0;
        break;
    case SB_SETTEXTW:
        ph_msgmarshal_copy_textw(sh, (const WCHAR*)(uintptr_t)lParam);
        m->lparam = 0;
        break;
    default:
        ph_marshal_common_control_text(sh, msg, lParam);
        m->lparam = 0;
        break;
    }
    snprintf(sh->msgmarshal_status, sizeof(sh->msgmarshal_status),
             "marshalled %s kind=%u in=%u out=%u text=%.80s",
             ph_msg_name_for_marshal(msg), (unsigned)sh->msgmarshal_kind,
             (unsigned)sh->msgmarshal_cb_in, (unsigned)sh->msgmarshal_cb_out,
             sh->msgmarshal_text);
    snprintf(m->text, sizeof(m->text), "%s", sh->msgmarshal_status);
}

BOOL MyProcessHostSendWindowMessage(DWORD dwProcessId, HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, LPCSTR lpText)
{
    pthread_mutex_lock(&g_ProcessHostLock);
    MyProcessHostEntry* e = ph_find_locked(dwProcessId);
    if (!e) { pthread_mutex_unlock(&g_ProcessHostLock); SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!e->ipcEnabled || e->ipcFd < 0) { pthread_mutex_unlock(&g_ProcessHostLock); SetLastError(ERROR_INVALID_FUNCTION); return FALSE; }

    MyProcessIpcMessage m;
    memset(&m, 0, sizeof(m));
    m.magic = MYOS_IPC_MAGIC;
    m.version = MYOS_IPC_VERSION;
    m.opcode = MYOS_IPC_OP_WINDOW_MESSAGE;
    m.my_pid = dwProcessId;
    m.child_pid = (uint32_t)e->linuxPid;
    m.value = (uint32_t)msg;
    m.hwnd = (uint32_t)hwnd;
    m.msg = (uint32_t)msg;
    m.wparam = (uint64_t)(uintptr_t)wParam;
    m.lparam = (uint64_t)(intptr_t)lParam;
    snprintf(m.text, sizeof(m.text), "%s", lpText && lpText[0] ? lpText : "parent queued MSG");

    if (e->shared)
        ph_marshal_pointer_message(e->shared, hwnd, msg, wParam, lParam, &m);

    if (msg == WM_DROPFILES && e->shared) {
        HDROP hDrop = (HDROP)wParam;
        UINT n = DragQueryFileA(hDrop, 0xffffffffu, NULL, 0);
        if (n > MYOS_HDROP_MAX_PATHS) n = MYOS_HDROP_MAX_PATHS;
        memset(e->shared->drop_paths, 0, sizeof(e->shared->drop_paths));
        e->shared->drop_enabled = 1u;
        e->shared->drop_request++;
        e->shared->drop_count = n;
        e->shared->drop_last_hwnd = (uint32_t)hwnd;
        e->shared->drop_last_hdrop = (uint32_t)(uintptr_t)hDrop;
        POINT pt;
        memset(&pt, 0, sizeof(pt));
        if (DragQueryPoint(hDrop, &pt)) {
            e->shared->drop_point_x = pt.x;
            e->shared->drop_point_y = pt.y;
        }
        for (UINT di = 0; di < n; ++di)
            (void)DragQueryFileA(hDrop, di, e->shared->drop_paths[di], MYOS_HDROP_PATH_CHARS);
        snprintf(e->shared->drop_status, sizeof(e->shared->drop_status),
                 "marshalled WM_DROPFILES count=%u pt=%d,%d",
                 (unsigned)n, (int)e->shared->drop_point_x, (int)e->shared->drop_point_y);
        if (e->shared->msgmarshal_enabled && e->shared->msgmarshal_last_msg == WM_DROPFILES) {
            e->shared->msgmarshal_cb_in = n;
            e->shared->msgmarshal_cb_copied = n;
            if (n) {
                size_t mt = strnlen(e->shared->drop_paths[0], sizeof(e->shared->msgmarshal_text) - 1u);
                memcpy(e->shared->msgmarshal_text, e->shared->drop_paths[0], mt);
                e->shared->msgmarshal_text[mt] = 0;
            } else {
                e->shared->msgmarshal_text[0] = 0;
            }
            snprintf(e->shared->msgmarshal_status, sizeof(e->shared->msgmarshal_status),
                     "marshalled WM_DROPFILES via generic lane count=%u first=%.80s",
                     (unsigned)n, e->shared->msgmarshal_text);
        }
        snprintf(m.text, sizeof(m.text), "%s", e->shared->drop_status);
    }

    if (msg == WM_COPYDATA && e->shared) {
        const COPYDATASTRUCT* cds = (const COPYDATASTRUCT*)(uintptr_t)lParam;
        e->shared->copydata_enabled = 1u;
        e->shared->copydata_request++;
        e->shared->copydata_last_hwnd = (uint32_t)hwnd;
        e->shared->copydata_dwData = cds ? (uint64_t)cds->dwData : 0u;
        e->shared->copydata_cbData = (cds && cds->cbData < sizeof(e->shared->copydata_bytes)) ? cds->cbData : (uint32_t)sizeof(e->shared->copydata_bytes);
        memset(e->shared->copydata_bytes, 0, sizeof(e->shared->copydata_bytes));
        if (cds && cds->lpData && e->shared->copydata_cbData)
            memcpy(e->shared->copydata_bytes, cds->lpData, e->shared->copydata_cbData);
        snprintf(e->shared->copydata_status, sizeof(e->shared->copydata_status),
                 "marshalled WM_COPYDATA dwData=%llu cb=%u",
                 (unsigned long long)e->shared->copydata_dwData,
                 (unsigned)e->shared->copydata_cbData);
        if (e->shared->msgmarshal_enabled && e->shared->msgmarshal_last_msg == WM_COPYDATA) {
            e->shared->msgmarshal_cb_in = cds ? cds->cbData : 0u;
            e->shared->msgmarshal_cb_copied = e->shared->copydata_cbData;
            memcpy(e->shared->msgmarshal_bytes, e->shared->copydata_bytes, e->shared->copydata_cbData);
            size_t mt = strnlen(e->shared->copydata_bytes, sizeof(e->shared->msgmarshal_text) - 1u);
            memcpy(e->shared->msgmarshal_text, e->shared->copydata_bytes, mt);
            e->shared->msgmarshal_text[mt] = 0;
            snprintf(e->shared->msgmarshal_status, sizeof(e->shared->msgmarshal_status),
                     "marshalled WM_COPYDATA via generic lane dwData=%llu cb=%u",
                     (unsigned long long)e->shared->copydata_dwData,
                     (unsigned)e->shared->copydata_cbData);
        }
        snprintf(m.text, sizeof(m.text), "%s", e->shared->copydata_status);
        m.lparam = 0; /* child must read the shared mirror, never parent pointer */
    }

    int r = ph_ipc_send_msg_locked(e, &m) ? (int)sizeof(m) : -1;
    if (r == (int)sizeof(m)) {
        e->guiMsgSent++;
        e->lastWindowMsg.my_pid = e->myPid;
        e->lastWindowMsg.linux_pid = e->linuxPid;
        e->lastWindowMsg.hwnd = hwnd;
        e->lastWindowMsg.msg = msg;
        e->lastWindowMsg.wparam = wParam;
        e->lastWindowMsg.lparam = lParam;
        snprintf(e->lastWindowMsg.text, sizeof(e->lastWindowMsg.text), "%s", m.text);
        if (e->shared) {
            e->shared->gui_msg_sent = e->guiMsgSent;
            e->shared->gui_last_hwnd = (uint32_t)hwnd;
            e->shared->gui_last_msg = (uint32_t)msg;
            e->shared->gui_last_wparam = (uint64_t)(uintptr_t)wParam;
            e->shared->gui_last_lparam = (uint64_t)(intptr_t)lParam;
            snprintf(e->shared->gui_last_text, sizeof(e->shared->gui_last_text), "%s", m.text);
        }
        snprintf(e->lastEvent, sizeof(e->lastEvent), "send MSG hwnd=%u msg=0x%04x", (unsigned)hwnd, (unsigned)msg);
        pthread_mutex_unlock(&g_ProcessHostLock);
        SetLastError(ERROR_SUCCESS);
        return TRUE;
    }
    pthread_mutex_unlock(&g_ProcessHostLock);
    SetLastError(ERROR_INVALID_FUNCTION);
    return FALSE;
}


static int ph_message_needs_copyback(UINT msg)
{
    switch (msg) {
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
    case WM_GETTEXT:
    case WM_GETTEXTLENGTH:
    case SB_GETTEXTA:
    case SB_GETTEXTW:
    case SB_GETTEXTLENGTHA:
    case SB_GETTEXTLENGTHW:
    case LVM_GETITEMTEXTA:
    case LVM_GETITEMTEXTW:
    case LVM_GETITEMA:
    case LVM_GETITEMW:
    case TCM_GETITEMA:
    case TCM_GETITEMW:
    case HDM_GETITEMA:
    case HDM_GETITEMW:
    case WM_NOTIFY:
        return 1;
    default:
        return 0;
    }
}


static uint32_t ph_copy_msgmarshal_text_to_a(const MyProcessIpcShared* sh, char* dst, uint32_t cchMax)
{
    if (!sh || !dst || cchMax == 0) return 0;
    uint32_t n = sh->msgmarshal_cb_returned;
    if (n > sizeof(sh->msgmarshal_bytes)) n = sizeof(sh->msgmarshal_bytes);
    if (n > cchMax) n = cchMax;
    if (n) memcpy(dst, sh->msgmarshal_bytes, n);
    dst[cchMax - 1u] = 0;
    return n;
}

static uint32_t ph_copy_msgmarshal_text_to_w(const MyProcessIpcShared* sh, WCHAR* dst, uint32_t cchMax)
{
    if (!sh || !dst || cchMax == 0) return 0;
    uint32_t maxBytes = cchMax * (uint32_t)sizeof(WCHAR);
    uint32_t n = sh->msgmarshal_cb_returned;
    if (n > sizeof(sh->msgmarshal_bytes)) n = sizeof(sh->msgmarshal_bytes);
    if (n > maxBytes) n = maxBytes;
    if (n) memcpy(dst, sh->msgmarshal_bytes, n);
    dst[cchMax - 1u] = 0;
    return n;
}

static uint32_t ph_copyback_notify(LPARAM lParam, const MyProcessIpcShared* sh)
{
    if (!lParam || !sh) return 0;
    NMHDR* nm = (NMHDR*)(uintptr_t)lParam;
    if (nm->code == LVN_GETDISPINFOA) {
        NMLVDISPINFOA* di = (NMLVDISPINFOA*)nm;
        if (!(di->item.mask & LVIF_TEXT) || !di->item.pszText || di->item.cchTextMax <= 0) return 0;
        return ph_copy_msgmarshal_text_to_a(sh, di->item.pszText, (uint32_t)di->item.cchTextMax);
    }
    if (nm->code == LVN_GETDISPINFOW) {
        NMLVDISPINFOW* di = (NMLVDISPINFOW*)nm;
        if (!(di->item.mask & LVIF_TEXT) || !di->item.pszText || di->item.cchTextMax <= 0) return 0;
        return ph_copy_msgmarshal_text_to_w(sh, di->item.pszText, (uint32_t)di->item.cchTextMax);
    }
    if (nm->code == TVN_GETDISPINFOA) {
        NMTVDISPINFOA* di = (NMTVDISPINFOA*)nm;
        if (!(di->item.mask & TVIF_TEXT) || !di->item.pszText || di->item.cchTextMax <= 0) return 0;
        return ph_copy_msgmarshal_text_to_a(sh, di->item.pszText, (uint32_t)di->item.cchTextMax);
    }
    if (nm->code == TVN_GETDISPINFOW) {
        NMTVDISPINFOW* di = (NMTVDISPINFOW*)nm;
        if (!(di->item.mask & TVIF_TEXT) || !di->item.pszText || di->item.cchTextMax <= 0) return 0;
        return ph_copy_msgmarshal_text_to_w(sh, di->item.pszText, (uint32_t)di->item.cchTextMax);
    }
    return 0;
}


static uint32_t ph_copyback_common_control_text(UINT msg, LPARAM lParam, const MyProcessIpcShared* sh)
{
    if (!lParam || !sh) return 0;
    switch (msg) {
    case LVM_GETITEMTEXTA:
    case LVM_GETITEMA: {
        LVITEMA* it = (LVITEMA*)(uintptr_t)lParam;
        if (!it || !it->pszText || it->cchTextMax <= 0) return 0;
        if (msg == LVM_GETITEMA && !(it->mask & LVIF_TEXT)) return 0;
        return ph_copy_msgmarshal_text_to_a(sh, it->pszText, (uint32_t)it->cchTextMax);
    }
    case LVM_GETITEMTEXTW:
    case LVM_GETITEMW: {
        LVITEMW* it = (LVITEMW*)(uintptr_t)lParam;
        if (!it || !it->pszText || it->cchTextMax <= 0) return 0;
        if (msg == LVM_GETITEMW && !(it->mask & LVIF_TEXT)) return 0;
        return ph_copy_msgmarshal_text_to_w(sh, it->pszText, (uint32_t)it->cchTextMax);
    }
    case TCM_GETITEMA: {
        TCITEMA* it = (TCITEMA*)(uintptr_t)lParam;
        if (!it || !(it->mask & TCIF_TEXT) || !it->pszText || it->cchTextMax <= 0) return 0;
        return ph_copy_msgmarshal_text_to_a(sh, it->pszText, (uint32_t)it->cchTextMax);
    }
    case TCM_GETITEMW: {
        TCITEMW* it = (TCITEMW*)(uintptr_t)lParam;
        if (!it || !(it->mask & TCIF_TEXT) || !it->pszText || it->cchTextMax <= 0) return 0;
        return ph_copy_msgmarshal_text_to_w(sh, it->pszText, (uint32_t)it->cchTextMax);
    }
    case HDM_GETITEMA: {
        HDITEMA* it = (HDITEMA*)(uintptr_t)lParam;
        if (!it || !(it->mask & HDI_TEXT) || !it->pszText || it->cchTextMax <= 0) return 0;
        return ph_copy_msgmarshal_text_to_a(sh, it->pszText, (uint32_t)it->cchTextMax);
    }
    case HDM_GETITEMW: {
        HDITEMW* it = (HDITEMW*)(uintptr_t)lParam;
        if (!it || !(it->mask & HDI_TEXT) || !it->pszText || it->cchTextMax <= 0) return 0;
        return ph_copy_msgmarshal_text_to_w(sh, it->pszText, (uint32_t)it->cchTextMax);
    }
    default:
        return 0;
    }
}

BOOL MyProcessHostCopyBackWindowMessage(DWORD dwProcessId, HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, DWORD timeoutMs, LRESULT* lpResult)
{
    if (lpResult) *lpResult = 0;
    if (!ph_message_needs_copyback(msg)) { SetLastError(ERROR_INVALID_FUNCTION); return FALSE; }
    const unsigned long long start = ph_now_ms();
    for (;;) {
        pthread_mutex_lock(&g_ProcessHostLock);
        MyProcessHostEntry* e = ph_find_locked(dwProcessId);
        if (!e || !e->shared) {
            pthread_mutex_unlock(&g_ProcessHostLock);
            SetLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        ph_drain_ipc_locked(e);
        MyProcessIpcShared* sh = e->shared;
        if (sh->msgmarshal_enabled && sh->msgmarshal_request && sh->msgmarshal_ack == sh->msgmarshal_request &&
            sh->msgmarshal_last_hwnd == (uint32_t)hwnd && sh->msgmarshal_last_msg == (uint32_t)msg) {
            uint32_t n = sh->msgmarshal_cb_returned;
            if (n > sizeof(sh->msgmarshal_bytes)) n = sizeof(sh->msgmarshal_bytes);
            if (lParam && n) {
                if (msg == WM_GETTEXT || msg == SB_GETTEXTA) {
                    uint32_t max = (uint32_t)wParam;
                    if (max && n > max) n = max;
                    if (max) memcpy((void*)(uintptr_t)lParam, sh->msgmarshal_bytes, n);
                } else if (msg == SB_GETTEXTW) {
                    uint32_t max = (uint32_t)wParam * (uint32_t)sizeof(WCHAR);
                    if (max && n > max) n = max;
                    if (max) memcpy((void*)(uintptr_t)lParam, sh->msgmarshal_bytes, n);
                } else if (msg == WM_NOTIFY) {
                    n = ph_copyback_notify(lParam, sh);
                } else {
                    n = ph_copyback_common_control_text(msg, lParam, sh);
                }
            }
            uint64_t marshalResult = sh->msgmarshal_result;
            if (!marshalResult && n &&
                (msg == LVM_GETITEMA || msg == LVM_GETITEMW ||
                 msg == TCM_GETITEMA || msg == TCM_GETITEMW ||
                 msg == HDM_GETITEMA || msg == HDM_GETITEMW))
                marshalResult = 1u;
            if (lpResult) *lpResult = (LRESULT)(intptr_t)marshalResult;
            snprintf(e->lastEvent, sizeof(e->lastEvent), "copyback MSG hwnd=%u msg=0x%04x bytes=%u result=%llu",
                     (unsigned)hwnd, (unsigned)msg, (unsigned)n, (unsigned long long)marshalResult);
            pthread_mutex_unlock(&g_ProcessHostLock);
            SetLastError(ERROR_SUCCESS);
            return TRUE;
        }
        pthread_mutex_unlock(&g_ProcessHostLock);
        unsigned long long now = ph_now_ms();
        if (timeoutMs != 0xffffffffu && now - start >= timeoutMs) { SetLastError(ERROR_TIMEOUT); return FALSE; }
        usleep(1000);
    }
}


BOOL MyProcessHostTakeUser32CallRequest(DWORD dwProcessId, MyProcessHostUser32CallRequest* lpRequest)
{
    if (!lpRequest) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    memset(lpRequest, 0, sizeof(*lpRequest));
    pthread_mutex_lock(&g_ProcessHostLock);
    MyProcessHostEntry* e = ph_find_locked(dwProcessId);
    if (!e) { pthread_mutex_unlock(&g_ProcessHostLock); SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    ph_drain_ipc_locked(e);
    if (!e->user32CallRequest || e->user32CallConsumed) {
        pthread_mutex_unlock(&g_ProcessHostLock);
        SetLastError(ERROR_INVALID_FUNCTION);
        return FALSE;
    }
    *lpRequest = e->lastUser32Call;
    e->user32CallConsumed = 1;
    snprintf(e->lastEvent, sizeof(e->lastEvent), "take USER32 op=%u seq=%u hwnd=%u",
             (unsigned)lpRequest->op, (unsigned)lpRequest->seq, (unsigned)lpRequest->owner_hwnd);
    pthread_mutex_unlock(&g_ProcessHostLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL MyProcessHostSetUser32CallOutputs(DWORD dwProcessId, LPCSTR lpOutText, LPCSTR lpOutFile, DWORD out0, DWORD out1)
{
    pthread_mutex_lock(&g_ProcessHostLock);
    MyProcessHostEntry* e = ph_find_locked(dwProcessId);
    if (!e) { pthread_mutex_unlock(&g_ProcessHostLock); SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (e->shared) {
        if (lpOutText) snprintf(e->shared->user32_text, sizeof(e->shared->user32_text), "%s", lpOutText);
        if (lpOutFile) snprintf(e->shared->user32_file, sizeof(e->shared->user32_file), "%s", lpOutFile);
        e->shared->user32_out0 = out0;
        e->shared->user32_out1 = out1;
    }
    pthread_mutex_unlock(&g_ProcessHostLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL MyProcessHostSetUser32CallRect(DWORD dwProcessId, LONG left, LONG top, LONG right, LONG bottom)
{
    pthread_mutex_lock(&g_ProcessHostLock);
    MyProcessHostEntry* e = ph_find_locked(dwProcessId);
    if (!e) { pthread_mutex_unlock(&g_ProcessHostLock); SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (e->shared) {
        e->shared->user32_x = (int32_t)left;
        e->shared->user32_y = (int32_t)top;
        e->shared->user32_w = (int32_t)right;
        e->shared->user32_h = (int32_t)bottom;
    }
    pthread_mutex_unlock(&g_ProcessHostLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL MyProcessHostSetUser32CallMarshalOutput(DWORD dwProcessId, DWORD seq, DWORD kind, uint64_t result,
                                             LPCVOID lpBytes, DWORD cbReturned, LPCSTR lpText)
{
    pthread_mutex_lock(&g_ProcessHostLock);
    MyProcessHostEntry* e = ph_find_locked(dwProcessId);
    if (!e) { pthread_mutex_unlock(&g_ProcessHostLock); SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (e->shared) {
        DWORD n = cbReturned;
        if (n > sizeof(e->shared->msgmarshal_bytes)) n = (DWORD)sizeof(e->shared->msgmarshal_bytes);
        e->shared->msgmarshal_enabled = 1u;
        e->shared->msgmarshal_ack = seq;
        e->shared->msgmarshal_kind = kind;
        e->shared->msgmarshal_result = result;
        e->shared->msgmarshal_cb_returned = n;
        memset(e->shared->msgmarshal_bytes, 0, sizeof(e->shared->msgmarshal_bytes));
        if (lpBytes && n) memcpy(e->shared->msgmarshal_bytes, lpBytes, n);
        if (lpText && lpText[0]) {
            snprintf(e->shared->msgmarshal_text, sizeof(e->shared->msgmarshal_text), "%s", lpText);
        } else if (lpBytes && n) {
            size_t mt = strnlen((const char*)lpBytes, n);
            if (mt >= sizeof(e->shared->msgmarshal_text)) mt = sizeof(e->shared->msgmarshal_text) - 1u;
            memcpy(e->shared->msgmarshal_text, lpBytes, mt);
            e->shared->msgmarshal_text[mt] = 0;
        }
        snprintf(e->shared->msgmarshal_status, sizeof(e->shared->msgmarshal_status),
                 "USER32 SendMessage marshal ack seq=%u kind=%u result=%llu bytes=%u",
                 (unsigned)seq, (unsigned)kind, (unsigned long long)result, (unsigned)n);
    }
    pthread_mutex_unlock(&g_ProcessHostLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}





BOOL MyProcessHostAckUser32Call(DWORD dwProcessId, DWORD seq, BOOL ok, DWORD result, LPCSTR lpText)
{
    pthread_mutex_lock(&g_ProcessHostLock);
    MyProcessHostEntry* e = ph_find_locked(dwProcessId);
    if (!e) { pthread_mutex_unlock(&g_ProcessHostLock); SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    e->user32CallAck = seq;
    if (e->shared) {
        e->shared->user32_ack = seq;
        e->shared->user32_ok = ok ? 1u : 0u;
        e->shared->user32_result = result;
        snprintf(e->shared->user32_status, sizeof(e->shared->user32_status), "%s",
                 lpText && lpText[0] ? lpText : (ok ? "USER32 broker OK" : "USER32 broker failed"));
    }
    MyProcessIpcMessage msg;
    memset(&msg, 0, sizeof(msg));
    msg.magic = MYOS_IPC_MAGIC;
    msg.version = MYOS_IPC_VERSION;
    msg.opcode = MYOS_IPC_OP_USER32_CALL_ACK;
    msg.my_pid = dwProcessId;
    msg.child_pid = (uint32_t)e->linuxPid;
    msg.value = seq;
    msg.wparam = ok ? 1u : 0u;
    msg.lparam = result;
    snprintf(msg.text, sizeof(msg.text), "%s", lpText && lpText[0] ? lpText : "USER32 broker ACK");
    if (e->ipcEnabled && e->ipcFd >= 0) (void)ph_ipc_send_msg_locked(e, &msg);
    snprintf(e->lastEvent, sizeof(e->lastEvent), "ack USER32 seq=%u ok=%u result=%u",
             (unsigned)seq, ok ? 1u : 0u, (unsigned)result);
    pthread_mutex_unlock(&g_ProcessHostLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL MyProcessHostTakeCreateChildWindowRequest(DWORD dwProcessId, MyProcessHostCreateChildWindowRequest* lpRequest)
{
    if (!lpRequest) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    memset(lpRequest, 0, sizeof(*lpRequest));
    pthread_mutex_lock(&g_ProcessHostLock);
    MyProcessHostEntry* e = ph_find_locked(dwProcessId);
    if (!e) { pthread_mutex_unlock(&g_ProcessHostLock); SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    ph_drain_ipc_locked(e);
    if (!e->childCreateRequest || e->childCreateConsumed) { pthread_mutex_unlock(&g_ProcessHostLock); SetLastError(ERROR_INVALID_FUNCTION); return FALSE; }
    *lpRequest = e->lastChildCreate;
    e->childCreateConsumed = 1;
    snprintf(e->lastEvent, sizeof(e->lastEvent), "take CHILD_CREATE parent=%u id=%u class=%.24s", (unsigned)lpRequest->parent_hwnd, (unsigned)lpRequest->id, lpRequest->class_name);
    pthread_mutex_unlock(&g_ProcessHostLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL MyProcessHostAckCreateChildWindow(DWORD dwProcessId, HWND hwnd, UINT id, BOOL ok, LPCSTR lpText)
{
    pthread_mutex_lock(&g_ProcessHostLock);
    MyProcessHostEntry* e = ph_find_locked(dwProcessId);
    if (!e) { pthread_mutex_unlock(&g_ProcessHostLock); SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (e->shared) {
        e->shared->child_hwnd_ack = ok ? 1u : 2u;
        e->shared->child_hwnd_last = (uint32_t)hwnd;
        e->shared->child_hwnd_last_id = id;
        if (ok) {
            uint32_t slot = e->shared->child_hwnd_created;
            if (slot < MYOS_IPC_MAX_CHILD_CONTROLS) {
                e->shared->child_hwnd_hwnds[slot] = (uint32_t)hwnd;
                e->shared->child_hwnd_ids[slot] = id;
            }
            e->shared->child_hwnd_created++;
            e->shared->child_hwnd_count = e->shared->child_hwnd_created;
        }
        snprintf(e->shared->child_hwnd_status, sizeof(e->shared->child_hwnd_status), "%s", lpText && lpText[0] ? lpText : (ok ? "child HWND ACK" : "child HWND failed"));
    }
    e->childCreateAck = ok ? 1u : 2u;
    if (ok) e->childCreated++;
    MyProcessIpcMessage msg;
    memset(&msg, 0, sizeof(msg));
    msg.magic = MYOS_IPC_MAGIC;
    msg.version = MYOS_IPC_VERSION;
    msg.opcode = MYOS_IPC_OP_CHILD_WINDOW_ACK;
    msg.my_pid = dwProcessId;
    msg.child_pid = (uint32_t)e->linuxPid;
    msg.value = (uint32_t)hwnd;
    msg.hwnd = (uint32_t)hwnd;
    msg.msg = WM_CREATE;
    msg.wparam = (uint64_t)id;
    snprintf(msg.text, sizeof(msg.text), "%s", lpText && lpText[0] ? lpText : (ok ? "CreateWindowExA child ACK" : "CreateWindowExA child failed"));
    if (e->ipcEnabled && e->ipcFd >= 0) (void)ph_ipc_send_msg_locked(e, &msg);
    snprintf(e->lastEvent, sizeof(e->lastEvent), "CHILD_CREATE %s hwnd=%u id=%u", ok ? "ack" : "fail", (unsigned)hwnd, (unsigned)id);
    pthread_mutex_unlock(&g_ProcessHostLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL MyProcessHostTakeCreateChildWindowBatchRequest(DWORD dwProcessId, MyProcessHostCreateChildWindowBatchRequest* lpRequest)
{
    if (!lpRequest) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    memset(lpRequest, 0, sizeof(*lpRequest));
    pthread_mutex_lock(&g_ProcessHostLock);
    MyProcessHostEntry* e = ph_find_locked(dwProcessId);
    if (!e) { pthread_mutex_unlock(&g_ProcessHostLock); SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    ph_drain_ipc_locked(e);
    if (!e->childBatchCreateRequest || e->childBatchCreateConsumed || !e->lastChildBatch.count) {
        pthread_mutex_unlock(&g_ProcessHostLock);
        SetLastError(ERROR_INVALID_FUNCTION);
        return FALSE;
    }
    *lpRequest = e->lastChildBatch;
    e->childBatchCreateConsumed = 1;
    snprintf(e->lastEvent, sizeof(e->lastEvent), "take CHILD_BATCH_CREATE count=%u parent=%u",
             (unsigned)lpRequest->count, (unsigned)(lpRequest->count ? lpRequest->items[0].parent_hwnd : 0));
    pthread_mutex_unlock(&g_ProcessHostLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL MyProcessHostAckCreateChildWindowBatch(DWORD dwProcessId, const HWND* hwnds, const UINT* ids, UINT count, BOOL ok, LPCSTR lpText)
{
    if (count > MYOS_IPC_MAX_CHILD_CONTROLS) count = MYOS_IPC_MAX_CHILD_CONTROLS;
    pthread_mutex_lock(&g_ProcessHostLock);
    MyProcessHostEntry* e = ph_find_locked(dwProcessId);
    if (!e) { pthread_mutex_unlock(&g_ProcessHostLock); SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    UINT made = 0;
    HWND last = 0;
    if (e->shared) {
        e->shared->child_hwnd_ack = ok ? 1u : 2u;
        e->shared->child_hwnd_count = count;
        e->shared->child_hwnd_last = 0;
        e->shared->child_hwnd_last_id = 0;
        for (UINT i = 0; i < count; ++i) {
            HWND h = hwnds ? hwnds[i] : 0;
            UINT id = ids ? ids[i] : 0;
            e->shared->child_hwnd_hwnds[i] = (uint32_t)h;
            e->shared->child_hwnd_ids[i] = id;
            if (h) { made++; last = h; e->shared->child_hwnd_last = (uint32_t)h; e->shared->child_hwnd_last_id = id; }
        }
        e->shared->child_hwnd_created += made;
        snprintf(e->shared->child_hwnd_status, sizeof(e->shared->child_hwnd_status), "%s",
                 lpText && lpText[0] ? lpText : (ok ? "child HWND batch ACK" : "child HWND batch failed"));
    }
    e->childBatchCreateAck = ok ? 1u : 2u;
    e->childCreated += made;
    MyProcessIpcMessage msg;
    memset(&msg, 0, sizeof(msg));
    msg.magic = MYOS_IPC_MAGIC;
    msg.version = MYOS_IPC_VERSION;
    msg.opcode = MYOS_IPC_OP_CHILD_WINDOW_BATCH_ACK;
    msg.my_pid = dwProcessId;
    msg.child_pid = (uint32_t)e->linuxPid;
    msg.value = (uint32_t)count;
    msg.hwnd = (uint32_t)last;
    msg.msg = WM_CREATE;
    msg.wparam = (uint64_t)made;
    snprintf(msg.text, sizeof(msg.text), "%s", lpText && lpText[0] ? lpText : (ok ? "CreateWindowExA child batch ACK" : "CreateWindowExA child batch failed"));
    if (e->ipcEnabled && e->ipcFd >= 0) (void)ph_ipc_send_msg_locked(e, &msg);
    snprintf(e->lastEvent, sizeof(e->lastEvent), "CHILD_BATCH_CREATE %s made=%u/%u", ok ? "ack" : "fail", (unsigned)made, (unsigned)count);
    pthread_mutex_unlock(&g_ProcessHostLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL MyProcessHostTakePostMessageRequest(DWORD dwProcessId, MyProcessHostWindowMessage* lpRequest)
{
    if (!lpRequest) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    memset(lpRequest, 0, sizeof(*lpRequest));
    pthread_mutex_lock(&g_ProcessHostLock);
    MyProcessHostEntry* e = ph_find_locked(dwProcessId);
    if (!e) { pthread_mutex_unlock(&g_ProcessHostLock); SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    ph_drain_ipc_locked(e);
    if (!e->guiPostRequest || e->guiPostConsumed) { pthread_mutex_unlock(&g_ProcessHostLock); SetLastError(ERROR_INVALID_FUNCTION); return FALSE; }
    *lpRequest = e->lastPost;
    e->guiPostConsumed = 1;
    snprintf(e->lastEvent, sizeof(e->lastEvent), "take POST hwnd=%u msg=0x%04x", (unsigned)lpRequest->hwnd, (unsigned)lpRequest->msg);
    pthread_mutex_unlock(&g_ProcessHostLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL MyProcessHostAckPostMessage(DWORD dwProcessId, BOOL ok, LPCSTR lpText)
{
    pthread_mutex_lock(&g_ProcessHostLock);
    MyProcessHostEntry* e = ph_find_locked(dwProcessId);
    if (!e) { pthread_mutex_unlock(&g_ProcessHostLock); SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (e->shared) {
        e->shared->gui_post_ack = ok ? 1u : 2u;
        snprintf(e->shared->gui_last_text, sizeof(e->shared->gui_last_text), "%s", lpText && lpText[0] ? lpText : (ok ? "PostMessage ACK" : "PostMessage failed"));
    }
    e->guiPostAck = ok ? 1u : 2u;
    MyProcessIpcMessage msg;
    memset(&msg, 0, sizeof(msg));
    msg.magic = MYOS_IPC_MAGIC;
    msg.version = MYOS_IPC_VERSION;
    msg.opcode = MYOS_IPC_OP_POST_ACK;
    msg.my_pid = dwProcessId;
    msg.child_pid = (uint32_t)e->linuxPid;
    msg.value = ok ? 1u : 0u;
    snprintf(msg.text, sizeof(msg.text), "%s", lpText && lpText[0] ? lpText : (ok ? "PostMessage ACK" : "PostMessage failed"));
    if (e->ipcEnabled && e->ipcFd >= 0) (void)ph_ipc_send_msg_locked(e, &msg);
    snprintf(e->lastEvent, sizeof(e->lastEvent), "POST %s", ok ? "ack" : "fail");
    pthread_mutex_unlock(&g_ProcessHostLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}


BOOL MyProcessHostTakeDestroyWindowRequest(DWORD dwProcessId, MyProcessHostWindowMessage* lpRequest)
{
    if (!lpRequest) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    memset(lpRequest, 0, sizeof(*lpRequest));
    pthread_mutex_lock(&g_ProcessHostLock);
    MyProcessHostEntry* e = ph_find_locked(dwProcessId);
    if (!e) { pthread_mutex_unlock(&g_ProcessHostLock); SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    ph_drain_ipc_locked(e);
    if (!e->guiDestroyRequest || e->guiDestroyConsumed) { pthread_mutex_unlock(&g_ProcessHostLock); SetLastError(ERROR_INVALID_FUNCTION); return FALSE; }
    *lpRequest = e->lastDestroy;
    e->guiDestroyConsumed = 1;
    snprintf(e->lastEvent, sizeof(e->lastEvent), "take DESTROY hwnd=%u", (unsigned)lpRequest->hwnd);
    pthread_mutex_unlock(&g_ProcessHostLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL MyProcessHostAckDestroyWindow(DWORD dwProcessId, BOOL ok, LPCSTR lpText)
{
    pthread_mutex_lock(&g_ProcessHostLock);
    MyProcessHostEntry* e = ph_find_locked(dwProcessId);
    if (!e) { pthread_mutex_unlock(&g_ProcessHostLock); SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (e->shared) {
        e->shared->gui_destroy_ack = ok ? 1u : 2u;
        snprintf(e->shared->gui_last_text, sizeof(e->shared->gui_last_text), "%s", lpText && lpText[0] ? lpText : (ok ? "DestroyWindow ACK" : "DestroyWindow failed"));
    }
    e->guiDestroyAck = ok ? 1u : 2u;
    MyProcessIpcMessage msg;
    memset(&msg, 0, sizeof(msg));
    msg.magic = MYOS_IPC_MAGIC;
    msg.version = MYOS_IPC_VERSION;
    msg.opcode = MYOS_IPC_OP_DESTROY_ACK;
    msg.my_pid = dwProcessId;
    msg.child_pid = (uint32_t)e->linuxPid;
    msg.value = ok ? 1u : 0u;
    snprintf(msg.text, sizeof(msg.text), "%s", lpText && lpText[0] ? lpText : (ok ? "DestroyWindow ACK" : "DestroyWindow failed"));
    if (e->ipcEnabled && e->ipcFd >= 0) (void)ph_ipc_send_msg_locked(e, &msg);
    snprintf(e->lastEvent, sizeof(e->lastEvent), "DESTROY %s", ok ? "ack" : "fail");
    pthread_mutex_unlock(&g_ProcessHostLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL MyProcessHostTakeEnableWindowRequest(DWORD dwProcessId, MyProcessHostWindowMessage* lpRequest)
{
    if (!lpRequest) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    memset(lpRequest, 0, sizeof(*lpRequest));
    pthread_mutex_lock(&g_ProcessHostLock);
    MyProcessHostEntry* e = ph_find_locked(dwProcessId);
    if (!e) { pthread_mutex_unlock(&g_ProcessHostLock); SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    ph_drain_ipc_locked(e);
    if (!e->guiEnableRequest || e->guiEnableConsumed) { pthread_mutex_unlock(&g_ProcessHostLock); SetLastError(ERROR_INVALID_FUNCTION); return FALSE; }
    *lpRequest = e->lastEnable;
    e->guiEnableConsumed = 1;
    snprintf(e->lastEvent, sizeof(e->lastEvent), "take ENABLE hwnd=%u enable=%u", (unsigned)lpRequest->hwnd, (unsigned)lpRequest->wparam);
    pthread_mutex_unlock(&g_ProcessHostLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL MyProcessHostAckEnableWindow(DWORD dwProcessId, BOOL ok, LPCSTR lpText)
{
    pthread_mutex_lock(&g_ProcessHostLock);
    MyProcessHostEntry* e = ph_find_locked(dwProcessId);
    if (!e) { pthread_mutex_unlock(&g_ProcessHostLock); SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (e->shared) {
        snprintf(e->shared->gui_last_text, sizeof(e->shared->gui_last_text), "%s", lpText && lpText[0] ? lpText : (ok ? "EnableWindow ACK" : "EnableWindow failed"));
    }
    e->guiEnableAck = ok ? 1u : 2u;
    MyProcessIpcMessage msg;
    memset(&msg, 0, sizeof(msg));
    msg.magic = MYOS_IPC_MAGIC;
    msg.version = MYOS_IPC_VERSION;
    msg.opcode = MYOS_IPC_OP_ENABLE_WINDOW_ACK;
    msg.my_pid = dwProcessId;
    msg.child_pid = (uint32_t)e->linuxPid;
    msg.value = ok ? 1u : 0u;
    snprintf(msg.text, sizeof(msg.text), "%s", lpText && lpText[0] ? lpText : (ok ? "EnableWindow ACK" : "EnableWindow failed"));
    if (e->ipcEnabled && e->ipcFd >= 0) (void)ph_ipc_send_msg_locked(e, &msg);
    snprintf(e->lastEvent, sizeof(e->lastEvent), "ENABLE %s", ok ? "ack" : "fail");
    pthread_mutex_unlock(&g_ProcessHostLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL MyProcessHostTakeMoveWindowRequest(DWORD dwProcessId, MyProcessHostWindowMessage* lpRequest)
{
    if (!lpRequest) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    memset(lpRequest, 0, sizeof(*lpRequest));
    pthread_mutex_lock(&g_ProcessHostLock);
    MyProcessHostEntry* e = ph_find_locked(dwProcessId);
    if (!e) { pthread_mutex_unlock(&g_ProcessHostLock); SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    ph_drain_ipc_locked(e);
    if (!e->guiMoveRequest || e->guiMoveConsumed) { pthread_mutex_unlock(&g_ProcessHostLock); SetLastError(ERROR_INVALID_FUNCTION); return FALSE; }
    *lpRequest = e->lastMove;
    e->guiMoveConsumed = 1;
    snprintf(e->lastEvent, sizeof(e->lastEvent), "take MOVE hwnd=%u seq=%u",
             (unsigned)lpRequest->hwnd, (unsigned)lpRequest->msg);
    pthread_mutex_unlock(&g_ProcessHostLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL MyProcessHostAckMoveWindow(DWORD dwProcessId, DWORD seq, BOOL ok, LPCSTR lpText)
{
    pthread_mutex_lock(&g_ProcessHostLock);
    MyProcessHostEntry* e = ph_find_locked(dwProcessId);
    if (!e) { pthread_mutex_unlock(&g_ProcessHostLock); SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    e->guiMoveAck = ok ? 1u : 2u;
    if (e->shared) {
        snprintf(e->shared->child_hwnd_status, sizeof(e->shared->child_hwnd_status), "%s",
                 lpText && lpText[0] ? lpText : (ok ? "MoveWindow ACK" : "MoveWindow failed"));
    }
    MyProcessIpcMessage msg;
    memset(&msg, 0, sizeof(msg));
    msg.magic = MYOS_IPC_MAGIC;
    msg.version = MYOS_IPC_VERSION;
    msg.opcode = MYOS_IPC_OP_MOVE_WINDOW_ACK;
    msg.my_pid = dwProcessId;
    msg.child_pid = (uint32_t)e->linuxPid;
    msg.value = seq;
    msg.wparam = ok ? 1u : 0u;
    snprintf(msg.text, sizeof(msg.text), "%s",
             lpText && lpText[0] ? lpText : (ok ? "MoveWindow ACK" : "MoveWindow failed"));
    if (e->ipcEnabled && e->ipcFd >= 0) (void)ph_ipc_send_msg_locked(e, &msg);
    snprintf(e->lastEvent, sizeof(e->lastEvent), "MOVE %s seq=%u", ok ? "ack" : "fail", (unsigned)seq);
    pthread_mutex_unlock(&g_ProcessHostLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}


BOOL MyProcessHostSnapshotChildWindowLayout(DWORD dwProcessId, MyProcessHostChildWindowLayoutSnapshot* lpSnapshot)
{
    if (!lpSnapshot) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    memset(lpSnapshot, 0, sizeof(*lpSnapshot));

    pthread_mutex_lock(&g_ProcessHostLock);
    MyProcessHostEntry* e = ph_find_locked(dwProcessId);
    if (!e || !e->shared) {
        pthread_mutex_unlock(&g_ProcessHostLock);
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    ph_drain_ipc_locked(e);
    MyProcessIpcShared* sh = e->shared;
    lpSnapshot->my_pid = e->myPid;
    lpSnapshot->linux_pid = e->linuxPid;
    lpSnapshot->command_count = sh->child_hwnd_command_count;

    uint32_t limit = sh->child_hwnd_count;
    if (limit < sh->child_hwnd_created) limit = sh->child_hwnd_created;
    if (limit < sh->child_hwnd_request) limit = sh->child_hwnd_request;
    if (limit > MYOS_IPC_MAX_CHILD_CONTROLS) limit = MYOS_IPC_MAX_CHILD_CONTROLS;

    for (uint32_t i = 0; i < limit; ++i) {
        HWND hwnd = (HWND)(uintptr_t)sh->child_hwnd_hwnds[i];
        if (!hwnd) continue;
        MyProcessHostChildWindowLayoutItem* it = &lpSnapshot->items[lpSnapshot->count++];
        it->hwnd = hwnd;
        it->parent_hwnd = (HWND)(uintptr_t)sh->child_hwnd_parent;
        it->id = sh->child_hwnd_ids[i];
        it->style = sh->child_hwnd_style[i];
        it->ex_style = sh->child_hwnd_ex_style[i];
        it->x = sh->child_hwnd_x[i];
        it->y = sh->child_hwnd_y[i];
        it->w = sh->child_hwnd_w[i];
        it->h = sh->child_hwnd_h[i];
        snprintf(it->class_name, sizeof(it->class_name), "%s", sh->child_hwnd_class[i]);
        snprintf(it->title, sizeof(it->title), "%s", sh->child_hwnd_text[i]);
    }

    snprintf(e->lastEvent, sizeof(e->lastEvent), "snapshot CHILD_LAYOUT count=%u cmd=%u",
             (unsigned)lpSnapshot->count, (unsigned)lpSnapshot->command_count);
    pthread_mutex_unlock(&g_ProcessHostLock);
    SetLastError(lpSnapshot->count ? ERROR_SUCCESS : ERROR_FILE_NOT_FOUND);
    return lpSnapshot->count ? TRUE : FALSE;
}

BOOL MyProcessHostPoll(DWORD dwProcessId, BOOL* lpExited, DWORD* lpExitCode, DWORD* lpRawStatus)
{
    if (lpExited) *lpExited = FALSE;
    if (lpExitCode) *lpExitCode = STILL_ACTIVE;
    if (lpRawStatus) *lpRawStatus = 0;

    pthread_mutex_lock(&g_ProcessHostLock);
    MyProcessHostEntry* e = ph_find_locked(dwProcessId);
    if (!e) { pthread_mutex_unlock(&g_ProcessHostLock); SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    e->pollCount++;
    ph_drain_ipc_locked(e);
    if (ph_state_is_final(e->state)) {
        ph_cleanup_ipc_resources_locked(e, "already-final poll");
        if (lpExited) *lpExited = TRUE;
        if (lpExitCode) *lpExitCode = e->exitCode;
        if (lpRawStatus) *lpRawStatus = e->rawStatus;
        pthread_mutex_unlock(&g_ProcessHostLock);
        SetLastError(ERROR_SUCCESS);
        return TRUE;
    }
    /* The asynchronous reaper is the sole waitid owner.  Public Poll is a
       cache snapshot only, so arbitrarily many waiters cannot steal or
       overwrite the one terminal status. */
    pthread_mutex_unlock(&g_ProcessHostLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

DWORD MyProcessHostPollAll(void)
{
    DWORD pids[MYPROCESSHOST_MAX];
    DWORD n = 0;
    pthread_mutex_lock(&g_ProcessHostLock);
    for (int i = 0; i < MYPROCESSHOST_MAX && n < MYPROCESSHOST_MAX; i++) {
        if (g_ProcessHost[i].valid && g_ProcessHost[i].state == MYPROCESSHOST_STATE_RUNNING)
            pids[n++] = g_ProcessHost[i].myPid;
    }
    pthread_mutex_unlock(&g_ProcessHostLock);

    DWORD reaped = 0;
    for (DWORD i = 0; i < n; i++) {
        BOOL exited = FALSE;
        if (MyProcessHostPoll(pids[i], &exited, NULL, NULL) && exited) reaped++;
    }
    (void)MyProcessHostSweepFinalizedResources();
    return reaped;
}

DWORD MyProcessHostSweepFinalizedResources(void)
{
    DWORD cleaned = 0;
    pthread_mutex_lock(&g_ProcessHostLock);
    for (int i = 0; i < MYPROCESSHOST_MAX; i++) {
        MyProcessHostEntry* e = &g_ProcessHost[i];
        if (!e->valid || !ph_state_is_final(e->state)) continue;
        if (ph_entry_has_ipc_resources_locked(e)) {
            ph_cleanup_ipc_resources_locked(e, "sweep finalized");
            cleaned++;
        }
    }
    pthread_mutex_unlock(&g_ProcessHostLock);
    return cleaned;
}

BOOL MyProcessHostTerminate(DWORD dwProcessId, DWORD* lpRawStatus)
{
    int pidfd = -1;
    int linuxPid = 0;
    int hostPid = 0;
    uint64_t identitySerial = 0;
    uint64_t startTime = 0;
    uint64_t namespaceDevice = 0;
    uint64_t namespaceInode = 0;
    if (lpRawStatus) *lpRawStatus = 0;

    pthread_mutex_lock(&g_ProcessHostLock);
    MyProcessHostEntry* e = ph_find_locked(dwProcessId);
    if (!e) { pthread_mutex_unlock(&g_ProcessHostLock); SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    ph_drain_ipc_locked(e);
    if (ph_state_is_final(e->state)) {
        ph_cleanup_ipc_resources_locked(e, "already-final terminate");
        if (lpRawStatus) *lpRawStatus = e->rawStatus;
        pthread_mutex_unlock(&g_ProcessHostLock);
        SetLastError(ERROR_SUCCESS);
        return TRUE;
    }
    if (e->reapFd < 0 || !e->identitySerial || !e->linuxStartTime ||
        !e->pidNamespaceInode) {
        pthread_mutex_unlock(&g_ProcessHostLock);
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    pidfd = fcntl(e->reapFd, F_DUPFD_CLOEXEC, 3);
    if (pidfd < 0) {
        pthread_mutex_unlock(&g_ProcessHostLock);
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    linuxPid = e->linuxPid;
    hostPid = e->hostPid;
    identitySerial = e->identitySerial;
    startTime = e->linuxStartTime;
    namespaceDevice = e->pidNamespaceDevice;
    namespaceInode = e->pidNamespaceInode;
    e->killCount++;
    snprintf(e->lastEvent, sizeof(e->lastEvent),
             "pidfd SIGKILL identity validation requested");
    pthread_mutex_unlock(&g_ProcessHostLock);

    if (ph_pidfd_is_ready(pidfd)) {
        close(pidfd);
        ph_reaper_notify_exit(dwProcessId, -1);
        pthread_mutex_lock(&g_ProcessHostLock);
        e = ph_find_locked(dwProcessId);
        if (e && ph_state_is_final(e->state) && lpRawStatus)
            *lpRawStatus = e->rawStatus;
        pthread_mutex_unlock(&g_ProcessHostLock);
        SetLastError(ERROR_SUCCESS);
        return TRUE;
    }

    if (!ph_linux_identity_matches(pidfd, linuxPid, hostPid, startTime,
                                   namespaceDevice, namespaceInode)) {
        close(pidfd);
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }

    pthread_mutex_lock(&g_ProcessHostLock);
    e = ph_find_locked(dwProcessId);
    if (!e || e->identitySerial != identitySerial ||
        e->linuxPid != linuxPid || e->hostPid != hostPid ||
        ph_state_is_final(e->state)) {
        int wasFinal = e && ph_state_is_final(e->state);
        DWORD raw = wasFinal ? e->rawStatus : 0u;
        pthread_mutex_unlock(&g_ProcessHostLock);
        close(pidfd);
        if (lpRawStatus) *lpRawStatus = raw;
        SetLastError(wasFinal ? ERROR_SUCCESS : ERROR_INVALID_HANDLE);
        return wasFinal ? TRUE : FALSE;
    }
    e->terminateRequested = 1;
    pthread_mutex_unlock(&g_ProcessHostLock);

    if (ph_pidfd_send_signal_compat(pidfd, SIGKILL) != 0) {
        int sendError = errno;
        pthread_mutex_lock(&g_ProcessHostLock);
        e = ph_find_locked(dwProcessId);
        if (e && e->identitySerial == identitySerial &&
            e->state == MYPROCESSHOST_STATE_RUNNING)
            e->terminateRequested = 0;
        pthread_mutex_unlock(&g_ProcessHostLock);
        close(pidfd);
        if (sendError == ESRCH) {
            ph_reaper_notify_exit(dwProcessId, -1);
            SetLastError(ERROR_SUCCESS);
            return TRUE;
        }
        SetLastError(sendError == EPERM ? ERROR_ACCESS_DENIED
                                       : ERROR_NOT_SUPPORTED);
        return FALSE;
    }

    close(pidfd);
    /* Termination is asynchronous just like Win32 TerminateProcess.  The sole
       reaper publishes the terminal status and wakes process waiters. */
    ph_reaper_notify_exit(dwProcessId, -1);
    pthread_mutex_lock(&g_ProcessHostLock);
    e = ph_find_locked(dwProcessId);
    if (e && ph_state_is_final(e->state) && lpRawStatus)
        *lpRawStatus = e->rawStatus;
    pthread_mutex_unlock(&g_ProcessHostLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL MyProcessHostGetAuditStats(MyProcessHostAudit* lpAudit)
{
    if (!lpAudit) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    memset(lpAudit, 0, sizeof(*lpAudit));
    pthread_mutex_lock(&g_ProcessHostLock);
    for (int i = 0; i < MYPROCESSHOST_MAX; i++) {
        MyProcessHostEntry* e = &g_ProcessHost[i];
        if (!e->valid) continue;
        lpAudit->valid_count++;
        if (e->state == MYPROCESSHOST_STATE_RUNNING) lpAudit->running_count++;
        if (ph_state_is_final(e->state)) lpAudit->final_count++;
        if (e->state == MYPROCESSHOST_STATE_EXITED) lpAudit->exited_count++;
        if (e->state == MYPROCESSHOST_STATE_REAPED) lpAudit->reaped_count++;
        if (e->state == MYPROCESSHOST_STATE_KILLED) lpAudit->killed_count++;
        if (e->state == MYPROCESSHOST_STATE_LOST) lpAudit->lost_count++;
        if (ph_entry_has_ipc_resources_locked(e)) {
            lpAudit->open_ipc_resources++;
            if (ph_state_is_final(e->state)) lpAudit->final_open_ipc_resources++;
        }
        lpAudit->cleanup_count += e->cleanupCount;
        lpAudit->cleanup_error_count += e->cleanupErrorCount;
    }
    lpAudit->reclaimed_slots = g_ProcessHostReclaimedSlots;
    lpAudit->async_reaper_started = MyProcessHostAsyncReaperActive();
    lpAudit->async_reaper_polls = __atomic_load_n(&g_ProcessHostReaperPolls, __ATOMIC_RELAXED);
    lpAudit->async_reaper_reaps = __atomic_load_n(&g_ProcessHostReaperReaps, __ATOMIC_RELAXED);
    lpAudit->async_reaper_notifications = __atomic_load_n(&g_ProcessHostReaperNotifications, __ATOMIC_RELAXED);
    lpAudit->async_reaper_pidfd_registers = __atomic_load_n(&g_ProcessHostReaperPidfdRegisters, __ATOMIC_RELAXED);
    lpAudit->async_reaper_pidfd_unregisters = __atomic_load_n(&g_ProcessHostReaperPidfdUnregisters, __ATOMIC_RELAXED);
    lpAudit->async_reaper_epoll_events = __atomic_load_n(&g_ProcessHostReaperEpollEvents, __ATOMIC_RELAXED);
    lpAudit->async_reaper_fallback_polls = __atomic_load_n(&g_ProcessHostReaperFallbackPolls, __ATOMIC_RELAXED);
    lpAudit->async_reaper_lost_events = __atomic_load_n(&g_ProcessHostReaperLostEvents, __ATOMIC_RELAXED);
    lpAudit->async_reaper_signal_wakes = __atomic_load_n(&g_ProcessHostReaperSignalWakes, __ATOMIC_RELAXED);
    lpAudit->async_reaper_signal_scans = __atomic_load_n(&g_ProcessHostReaperSignalScans, __ATOMIC_RELAXED);
    pthread_mutex_lock(&g_ProcessHostIpcPumpLock);
    lpAudit->ipc_event_pump_started = (DWORD)g_ProcessHostIpcPumpStarted;
    lpAudit->ipc_event_epoll_registers = g_ProcessHostIpcEpollRegisters;
    lpAudit->ipc_event_epoll_unregisters = g_ProcessHostIpcEpollUnregisters;
    lpAudit->ipc_event_ready_drains = g_ProcessHostIpcReadyDrains;
    lpAudit->ipc_event_wake_signals = g_ProcessHostIpcWakeSignals;
    pthread_mutex_unlock(&g_ProcessHostIpcPumpLock);
    lpAudit->ready_user32_enqueues = g_ProcessHostReadyUser32Enqueues;
    lpAudit->ready_user32_takes = g_ProcessHostReadyUser32Takes;
    lpAudit->ready_proxy_enqueues = g_ProcessHostReadyProxyEnqueues;
    lpAudit->ready_proxy_takes = g_ProcessHostReadyProxyTakes;
    lpAudit->ready_stale_takes = g_ProcessHostReadyStaleTakes;
    pthread_mutex_unlock(&g_ProcessHostLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}


int MyProcessHostDupSurfaceDmabuf(DWORD dwProcessId, uint64_t* lpModifier)
{
    if (lpModifier) *lpModifier = 0;
    pthread_mutex_lock(&g_ProcessHostLock);
    MyProcessHostEntry* e = ph_find_locked(dwProcessId);
    if (!e) { pthread_mutex_unlock(&g_ProcessHostLock); SetLastError(ERROR_INVALID_PARAMETER); return -1; }
    ph_drain_ipc_locked(e);
    if (!e->surfaceDmabufReady || e->surfaceDmabufFd < 0) {
        pthread_mutex_unlock(&g_ProcessHostLock);
        SetLastError(ERROR_FILE_NOT_FOUND);
        return -1;
    }
    int fd = dup(e->surfaceDmabufFd);
    if (lpModifier) *lpModifier = e->surfaceDmabufModifier;
    pthread_mutex_unlock(&g_ProcessHostLock);
    SetLastError(fd >= 0 ? ERROR_SUCCESS : ERROR_INVALID_FUNCTION);
    return fd;
}


static uint64_t g_phiCurGen = 0;
static uint64_t g_phiCacheGen = 0;
static DWORD    g_phiCachePid = 0;
static MyProcessHostInfo g_phiCache;

void MyProcessHostBeginCompositeFrame(void)
{
    pthread_mutex_lock(&g_ProcessHostLock);
    g_phiCurGen++;
    /* v1219: generation 0 means "no composite-frame epoch was ever opened".
       A wrap must not land there or that host starts caching forever again. */
    if (!g_phiCurGen) g_phiCurGen = 1;
    pthread_mutex_unlock(&g_ProcessHostLock);
}

static uint64_t ph_stamp_hash_u64(uint64_t h, uint64_t v)
{
    h ^= v;
    h *= 0x100000001b3ull;
    return h;
}

static uint64_t ph_stamp_hash_bytes(uint64_t h, const void* p, size_t n)
{
    const unsigned char* b = (const unsigned char*)p;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t v;
        memcpy(&v, b + i, 8);
        h = ph_stamp_hash_u64(h, v);
    }
    for (; i < n; ++i) h = ph_stamp_hash_u64(h, b[i]);
    return h;
}

ULONGLONG MyProcessHostGetContentStamp(DWORD dwProcessId)
{
    
    pthread_mutex_lock(&g_ProcessHostLock);
    MyProcessHostEntry* e = ph_find_locked(dwProcessId);
    if (!e) {
        pthread_mutex_unlock(&g_ProcessHostLock);
        return 0;
    }
    if (g_phiCurGen && e->stampGen == g_phiCurGen) {
        ULONGLONG cached = (ULONGLONG)e->stampValue;
        pthread_mutex_unlock(&g_ProcessHostLock);
        return cached;
    }
    
    ph_drain_ipc_locked(e);
    uint64_t h = 1469598103934665603ull;
    h = ph_stamp_hash_u64(h, e->contentEpoch);
    const MyProcessIpcShared* sh = e->shared;
    if (sh) {
        /* GDI command surface: scalars up to (excluding) gdi_last_msg, then the
           used slice of the command array. */
        h = ph_stamp_hash_u64(h, sh->gdi_enabled);
        h = ph_stamp_hash_u64(h, sh->gdi_sequence);
        h = ph_stamp_hash_u64(h, sh->gdi_paint_count);
        h = ph_stamp_hash_u64(h, sh->gdi_command_count);
        h = ph_stamp_hash_u64(h, ((uint64_t)sh->gdi_client_w << 32) | sh->gdi_client_h);
        uint32_t cmds = sh->gdi_command_count;
        if (cmds > MYOS_GDI_MAX_COMMANDS) cmds = MYOS_GDI_MAX_COMMANDS;
        if (cmds && sh->gdi_enabled)
            h = ph_stamp_hash_bytes(h, sh->gdi_commands, (size_t)cmds * sizeof(sh->gdi_commands[0]));
        h = ph_stamp_hash_u64(h, ((uint64_t)sh->gdi_blob_count << 32) | sh->gdi_blob_sequence);

        /* App-state blocks consumed by the renderer views / fallback panel. */
        h = ph_stamp_hash_u64(h, ((uint64_t)sh->calc_enabled << 32) | sh->calc_revision);
        h = ph_stamp_hash_u64(h, sh->calc_button_hits);
        h = ph_stamp_hash_bytes(h, sh->calc_display, sizeof(sh->calc_display));
        h = ph_stamp_hash_bytes(h, sh->calc_opline, sizeof(sh->calc_opline));
        h = ph_stamp_hash_bytes(h, sh->calc_last_button, sizeof(sh->calc_last_button));
        h = ph_stamp_hash_bytes(h, sh->calc_history_preview, sizeof(sh->calc_history_preview));
        h = ph_stamp_hash_u64(h, ((uint64_t)sh->editor_enabled << 32) | sh->editor_revision);
        h = ph_stamp_hash_u64(h, ((uint64_t)sh->editor_cursor << 32) | sh->editor_length);
        h = ph_stamp_hash_u64(h, ((uint64_t)sh->editor_dirty << 32) | sh->editor_scroll_line);
        h = ph_stamp_hash_u64(h, ((uint64_t)sh->editor_chars_typed << 32) | sh->editor_keydowns);
        h = ph_stamp_hash_bytes(h, sh->editor_name, sizeof(sh->editor_name));
        h = ph_stamp_hash_bytes(h, sh->editor_status, sizeof(sh->editor_status));
        h = ph_stamp_hash_bytes(h, sh->editor_preview, sizeof(sh->editor_preview));
        h = ph_stamp_hash_u64(h, ((uint64_t)sh->paint_enabled << 32) | sh->paint_revision);
        h = ph_stamp_hash_u64(h, ((uint64_t)sh->paint_segments << 32) | sh->paint_clear_count);
        h = ph_stamp_hash_u64(h, ((uint64_t)sh->paint_mouse_down << 32) | sh->paint_move_count);
        h = ph_stamp_hash_u64(h, ((uint64_t)sh->paint_last_x << 32) | (uint32_t)sh->paint_last_y);
        h = ph_stamp_hash_bytes(h, sh->paint_status, sizeof(sh->paint_status));

        /* Backing-store / dmabuf surface counters (texture windows are never
           replay-cached, but the window signature also gates damage). */
        h = ph_stamp_hash_u64(h, ((uint64_t)sh->surface_enabled << 32) | sh->surface_mapped);
        h = ph_stamp_hash_u64(h, ((uint64_t)sh->surface_width << 32) | sh->surface_height);
        h = ph_stamp_hash_u64(h, ((uint64_t)sh->surface_stride << 32) | sh->surface_format);
        h = ph_stamp_hash_u64(h, sh->surface_seq);
        h = ph_stamp_hash_u64(h, sh->content_seq);
        h = ph_stamp_hash_u64(h, sh->surface_paint_count);
        h = ph_stamp_hash_u64(h, ((uint64_t)sh->surface_dirty_left << 32) | sh->surface_dirty_top);
        h = ph_stamp_hash_u64(h, ((uint64_t)sh->surface_dirty_right << 32) | sh->surface_dirty_bottom);
    }
    if (!h) h = 1;
    e->stampGen = g_phiCurGen;
    e->stampValue = h;
    pthread_mutex_unlock(&g_ProcessHostLock);
    return (ULONGLONG)h;
}

BOOL MyProcessHostGetFileApiInheritInfo(DWORD dwProcessId,
                                        MyProcessHostFileApiInheritInfo* lpInfo)
{
    if (!lpInfo) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    memset(lpInfo, 0, sizeof(*lpInfo));
    pthread_mutex_lock(&g_ProcessHostLock);
    MyProcessHostEntry* e = ph_find_locked(dwProcessId);
    if (!e) {
        pthread_mutex_unlock(&g_ProcessHostLock);
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    lpInfo->enabled = e->fileapiInheritEnabled;
    lpInfo->count = e->fileapiInheritCount;
    ph_copy_text_preview(lpInfo->manifest_text_preview,
                         sizeof(lpInfo->manifest_text_preview),
                         e->fileapiInheritManifestTextPreview);
    ph_copy_text_preview(lpInfo->fd_text, sizeof(lpInfo->fd_text), e->fileapiInheritFdText);
    ph_copy_text_preview(lpInfo->status, sizeof(lpInfo->status), e->fileapiInheritStatus);
    if (e->shared && (e->shared->fileapi_inherit_enabled || e->shared->fileapi_inherit_status[0])) {
        lpInfo->enabled = e->shared->fileapi_inherit_enabled;
        lpInfo->count = e->shared->fileapi_inherit_count;
        lpInfo->child_fd_count = e->shared->fileapi_inherit_child_fd_count;
        lpInfo->child_fd_open_count = e->shared->fileapi_inherit_child_fd_open_count;
        lpInfo->child_fd_no_cloexec_count = e->shared->fileapi_inherit_child_fd_no_cloexec_count;
        ph_copy_text_preview(lpInfo->manifest_text_preview,
                             sizeof(lpInfo->manifest_text_preview),
                             e->shared->fileapi_inherit_manifest_text_preview);
        ph_copy_text_preview(lpInfo->fd_text, sizeof(lpInfo->fd_text), e->shared->fileapi_inherit_fd_text);
        ph_copy_text_preview(lpInfo->status, sizeof(lpInfo->status), e->shared->fileapi_inherit_status);
    }
    pthread_mutex_unlock(&g_ProcessHostLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL MyProcessHostGetInfo(DWORD dwProcessId, MyProcessHostInfo* lpInfo)
{
    if (!lpInfo) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    pthread_mutex_lock(&g_ProcessHostLock);
    
    if (g_phiCurGen && dwProcessId && g_phiCachePid == dwProcessId &&
        g_phiCacheGen == g_phiCurGen) {
        memcpy(lpInfo, &g_phiCache, sizeof(*lpInfo));
        pthread_mutex_unlock(&g_ProcessHostLock);
        SetLastError(ERROR_SUCCESS);
        return TRUE;
    }
    MyProcessHostEntry* e = ph_find_locked(dwProcessId);
    if (!e) {
        memset(lpInfo, 0, sizeof(*lpInfo));
        pthread_mutex_unlock(&g_ProcessHostLock);
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    ph_drain_ipc_locked(e);
    ph_fill_info_locked(e, lpInfo);
    if (g_phiCurGen) {
        memcpy(&g_phiCache, lpInfo, sizeof(g_phiCache));
        g_phiCachePid = dwProcessId;
        g_phiCacheGen = g_phiCurGen;
    } else {
        /* Without an epoch there can never be a hit - do not pay the copy, and
           do not leave a stale entry behind. */
        g_phiCachePid = 0;
        g_phiCacheGen = 0;
    }
    pthread_mutex_unlock(&g_ProcessHostLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

/* v924 (perf A6): see processhost.h.  Single static command scratch: the
   render thread requests exactly one view at a time and consumes it fully
   (under the desktop lock) before requesting the next window's view. */
static MyGdiIpcCommand g_phRenderViewCmds[MYOS_GDI_MAX_COMMANDS];

BOOL MyProcessHostGetRenderView(DWORD dwProcessId, MyProcessHostRenderView* lpView)
{
    if (!lpView) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    memset(lpView, 0, sizeof(*lpView));
    pthread_mutex_lock(&g_ProcessHostLock);
    MyProcessHostEntry* e = ph_find_locked(dwProcessId);
    if (!e) {
        pthread_mutex_unlock(&g_ProcessHostLock);
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    ph_drain_ipc_locked(e);
    const MyProcessIpcShared* sh = e->shared;
    if (sh) {
        lpView->gdi_enabled = sh->gdi_enabled;
        DWORD cmds = sh->gdi_command_count;
        if (cmds > MYOS_GDI_MAX_COMMANDS) cmds = MYOS_GDI_MAX_COMMANDS;
        if (sh->gdi_enabled && cmds) {
            memcpy(g_phRenderViewCmds, sh->gdi_commands, (size_t)cmds * sizeof(g_phRenderViewCmds[0]));
            lpView->gdi_commands = g_phRenderViewCmds;
            lpView->gdi_command_count = cmds;
        }
        DWORD blobs = sh->gdi_blob_count;
        if (blobs > MYOS_GDI_MAX_TEXTURE_BLOBS) blobs = MYOS_GDI_MAX_TEXTURE_BLOBS;
        lpView->gdi_blob_count = blobs;
        lpView->gdi_blobs = sh->gdi_blobs;
        lpView->surface_enabled = sh->surface_enabled;
        lpView->surface_mapped = sh->surface_mapped;
        lpView->surface_width = sh->surface_width;
        lpView->surface_height = sh->surface_height;
        lpView->surface_stride = sh->surface_stride;
        lpView->surface_format = sh->surface_format;
        lpView->surface_seq = sh->surface_seq;
        lpView->content_seq = sh->content_seq;
        lpView->surface_dmabuf_ready = sh->surface_dmabuf_ready;
        lpView->surface_dmabuf_fd_seen = sh->surface_dmabuf_fd_seen;
        lpView->surface_dmabuf_modifier = sh->surface_dmabuf_modifier;
        lpView->surface_map_size = sh->surface_map_size;
        snprintf(lpView->surface_map_name, sizeof(lpView->surface_map_name), "%s", sh->surface_map_name);
    }
    /* v861 semantics (mirror of the ph_fill_* surface block): a host-received
       DMA-BUF FD must not be hidden by stale shared-section scalars. */
    if (e->surfaceDmabufReady && e->surfaceDmabufFd >= 0) {
        lpView->surface_dmabuf_ready = 1;
        if (e->surfaceDmabufFdSeen > lpView->surface_dmabuf_fd_seen)
            lpView->surface_dmabuf_fd_seen = e->surfaceDmabufFdSeen;
        lpView->surface_dmabuf_modifier = e->surfaceDmabufModifier;
        if ((!lpView->surface_width || !lpView->surface_height || !lpView->surface_stride) &&
            e->surfaceDmabufWidth && e->surfaceDmabufHeight && e->surfaceDmabufStride) {
            lpView->surface_width = e->surfaceDmabufWidth;
            lpView->surface_height = e->surfaceDmabufHeight;
            lpView->surface_stride = e->surfaceDmabufStride;
            lpView->surface_format = e->surfaceDmabufFormat ? e->surfaceDmabufFormat : MYOS_SURFACE_FORMAT_XRGB8888;
            if (!lpView->surface_seq) lpView->surface_seq = e->surfaceDmabufFdSeen ? e->surfaceDmabufFdSeen * 2u : 2u;
            if (!lpView->content_seq) lpView->content_seq = e->surfaceDmabufFdSeen ? (ULONGLONG)e->surfaceDmabufFdSeen * 2u : 2u;
        }
    }
    lpView->valid = TRUE;
    pthread_mutex_unlock(&g_ProcessHostLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}
