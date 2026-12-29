#define _GNU_SOURCE
#include <windows.h>
#include "myos_bounded_format.h"
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdarg.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <dirent.h>
#include <errno.h>
#include <ctype.h>
#include <limits.h>
#include <pwd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/ioctl.h>
#include <poll.h>
#include <time.h>

#include "kernel32_threads.h"
#include "myos_object_namespace_authority.h"
#include "myos_canonical_fileapi_transfer.h"

static void mywin_write_cancel_wakeup_byte(int fd, unsigned char byte)
{
    if (fd < 0) return;
    for (;;) {
        ssize_t n = write(fd, &byte, 1u);
        if (n == 1) return;
        if (n < 0 && errno == EINTR) continue;
        return;
    }
}

void mywin_set_last_error(DWORD dwErrCode);
BOOL MyWinResolveFileSystemPathA(LPCSTR in, char* out, size_t cb);

/* myOS Kernel32 coarse fileapi/path module.
 *
 * Internal backroom split only: the public SDK still exposes windows.h/winbase.h
 * plus libkernel32.a.  Microsoft publishes CreateFile/ReadFile/FindFirstFile/
 * GetFullPathName in fileapi.h; this source keeps the implementation together
 * without leaking our internal fileapi split into sdk/include. */

#define MYWIN_FILE_HANDLE_MAGIC 0x4f000000u
#define MYWIN_FILE_HANDLE_MASK  0x00ffffffu
#define MYWIN_FIND_HANDLE_MAGIC 0x4e000000u
#define MYWIN_FIND_HANDLE_MASK  0x00ffffffu
#define MYWIN_MAX_FILE_HANDLES  256
#define MYWIN_MAX_FIND_HANDLES  128

#ifndef ERROR_IO_PENDING
#define ERROR_IO_PENDING 997u
#endif
#ifndef ERROR_IO_INCOMPLETE
#define ERROR_IO_INCOMPLETE 996u
#endif
#ifndef ERROR_BROKEN_PIPE
#define ERROR_BROKEN_PIPE 109u
#endif
#ifndef ERROR_PIPE_BUSY
#define ERROR_PIPE_BUSY 231u
#endif
#ifndef ERROR_NO_DATA
#define ERROR_NO_DATA 232u
#endif
#ifndef ERROR_PIPE_CONNECTED
#define ERROR_PIPE_CONNECTED 535u
#endif
#ifndef ERROR_NOT_FOUND
#define ERROR_NOT_FOUND 1168u
#endif
#ifndef FILE_SKIP_COMPLETION_PORT_ON_SUCCESS
#define FILE_SKIP_COMPLETION_PORT_ON_SUCCESS 0x1u
#endif
#ifndef FILE_SKIP_SET_EVENT_ON_HANDLE
#define FILE_SKIP_SET_EVENT_ON_HANDLE 0x2u
#endif


typedef struct MyWinFileHandle {
    BOOL used;
    int fd;
    ULONGLONG pipeNamespaceObjectId;
    ULONGLONG pipeNamespaceGrantId;
    ULONGLONG pipeNamespaceHandleId;
    DWORD pipeNamespaceRefKind;
    DWORD pipeNamespaceGrantedAccess;
    ULONGLONG fileNamespaceObjectId;
    ULONGLONG fileNamespaceGrantId;
    ULONGLONG fileNamespaceHandleId;
    DWORD fileNamespaceRefKind;
    DWORD fileNamespaceGrantedAccess;
    char fileNamespaceName[MYOS_OBJECT_NAMESPACE_NAME_CHARS];
    DWORD ownerProcessId;
    DWORD access;
    DWORD shareMode;
    DWORD flags;
    BOOL deleteOnClose;
    BOOL inherit;
    BOOL protectFromClose;
    BOOL isPipe;
    BOOL pipeServer;     /* v954: this handle owns a named-pipe server instance path */
    BOOL pipeListener;
    BOOL pipeConnected;
    BOOL pipeTypeMessage;
    BOOL pipeReadModeMessage;
    DWORD pipeMode;
    DWORD pipeDefaultTimeout;
    DWORD pipeMaxInstances;
    BYTE* pipeMsgBuf;
    DWORD pipeMsgLen;
    DWORD pipeMsgOff;
    HANDLE iocp;
    ULONG_PTR iocpKey;
    DWORD completionNotificationModes; /* v1034: SetFileCompletionNotificationModes state */
    char path[PATH_MAX];
    char pipeSockPath[PATH_MAX];
    char pipeBasePath[PATH_MAX];
} MyWinFileHandle;

typedef struct MyWinFindHandle {
    BOOL used;
    DIR* dir;
    char dirpath[PATH_MAX];
    char pattern[128];
} MyWinFindHandle;

static pthread_mutex_t g_FileApiLock = PTHREAD_MUTEX_INITIALIZER;
static MyWinFileHandle g_FileHandles[MYWIN_MAX_FILE_HANDLES];
static MyWinFindHandle g_FindHandles[MYWIN_MAX_FIND_HANDLES];

static HANDLE mywin_make_file_handle(int idx) { return (HANDLE)(MYWIN_FILE_HANDLE_MAGIC | ((DWORD)idx + 1u)); }
static int mywin_file_handle_index(HANDLE h) { return ((h & 0xff000000u) == MYWIN_FILE_HANDLE_MAGIC) ? (int)((h & MYWIN_FILE_HANDLE_MASK) - 1u) : -1; }
static HANDLE mywin_make_find_handle(int idx) { return (HANDLE)(MYWIN_FIND_HANDLE_MAGIC | ((DWORD)idx + 1u)); }
static int mywin_find_handle_index(HANDLE h) { return ((h & 0xff000000u) == MYWIN_FIND_HANDLE_MAGIC) ? (int)((h & MYWIN_FIND_HANDLE_MASK) - 1u) : -1; }

DWORD mywin_errno_to_winerr(int e)
{
    switch (e) {
    case 0: return ERROR_SUCCESS;
    case ENOENT: return ERROR_FILE_NOT_FOUND;
    case ENOTDIR: return ERROR_PATH_NOT_FOUND;
    case EACCES: case EPERM: return ERROR_ACCESS_DENIED;
    case EEXIST: return ERROR_ALREADY_EXISTS;
    case EISDIR: return ERROR_ACCESS_DENIED;
    case ENOTEMPTY: return ERROR_ACCESS_DENIED;
    case EBADF: return ERROR_INVALID_HANDLE;
    case ENAMETOOLONG: return ERROR_FILENAME_EXCED_RANGE;
    case EMFILE: case ENFILE: return ERROR_TOO_MANY_OPEN_FILES;
    case EAGAIN:
#if defined(EWOULDBLOCK) && EWOULDBLOCK != EAGAIN
    case EWOULDBLOCK:
#endif
        return ERROR_NO_DATA;
    default: return ERROR_INVALID_FUNCTION;
    }
}

void mywin_path_from_w(LPCWSTR w, char* out, size_t cb)
{
    if (!out || cb == 0) return;
    out[0] = 0;
    if (!w) return;
    WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cb, NULL, NULL);
}

static void mywin_to_wbuf(LPCSTR a, LPWSTR w, DWORD cch)
{
    if (!w || cch == 0) return;
    if (!a) { w[0] = 0; return; }
    if (!MultiByteToWideChar(CP_UTF8, 0, a, -1, w, (int)cch)) w[0] = 0;
}

static BOOL __attribute__((unused)) mywin_path_is_absolute(LPCSTR p)
{
    if (!p || !p[0]) return FALSE;
    if (p[0] == '/' || p[0] == '\\') return TRUE;
    if (isalpha((unsigned char)p[0]) && p[1] == ':') return TRUE;
    return FALSE;
}


static void mywin_copy_trunc(char* out, size_t cb, const char* src)
{
    if (!out || cb == 0) return;
    if (!src) src = "";
    size_t n = strlen(src);
    if (n >= cb) n = cb - 1;
    if (n) memcpy(out, src, n);
    out[n] = 0;
}

static BOOL mywin_join_sep(char* out, size_t cb, const char* a, const char* b, char sep)
{
    if (!out || cb == 0 || !a || !b) return FALSE;
    size_t al = strlen(a);
    size_t bl = strlen(b);
    int need_sep = (al > 0 && a[al - 1] != sep) ? 1 : 0;
    if (al + (size_t)need_sep + bl >= cb) {
        if (cb) out[0] = 0;
        mywin_set_last_error(ERROR_FILENAME_EXCED_RANGE);
        return FALSE;
    }
    memcpy(out, a, al);
    size_t used = al;
    if (need_sep) out[used++] = sep;
    if (bl) memcpy(out + used, b, bl);
    out[used + bl] = 0;
    return TRUE;
}

static void mywin_normalize_slashes(char* s)
{
    if (!s) return;
    for (; *s; ++s) if (*s == '\\') *s = '/';
}

static void mywin_normalize_backslashes(char* s)
{
    if (!s) return;
    for (; *s; ++s) if (*s == '/') *s = '\\';
}

static void mywin_normalize_posix_path(char* path)
{
    if (!path || !path[0]) return;
    char in[PATH_MAX];
    snprintf(in, sizeof(in), "%s", path);
    mywin_normalize_slashes(in);

    int absolute = (in[0] == '/');
    char* parts[256];
    int count = 0;
    char* save = NULL;
    char* tok = strtok_r(in, "/", &save);
    while (tok && count < (int)(sizeof(parts) / sizeof(parts[0]))) {
        if (!strcmp(tok, ".")) {
            /* skip */
        } else if (!strcmp(tok, "..")) {
            if (count > 0 && strcmp(parts[count - 1], "..") != 0) count--;
            else if (!absolute) parts[count++] = tok;
        } else if (tok[0]) {
            parts[count++] = tok;
        }
        tok = strtok_r(NULL, "/", &save);
    }

    char out[PATH_MAX];
    size_t used = 0;
    out[0] = 0;
    if (absolute) out[used++] = '/';
    for (int i = 0; i < count; ++i) {
        if (used > 0 && out[used - 1] != '/') out[used++] = '/';
        size_t n = strlen(parts[i]);
        if (used + n >= sizeof(out)) break;
        memcpy(out + used, parts[i], n);
        used += n;
    }
    if (used == 0) out[used++] = absolute ? '/' : '.';
    out[used] = 0;
    snprintf(path, PATH_MAX, "%s", out);
}

static void mywin_normalize_win_c_path(char* path)
{
    if (!path || !path[0]) return;
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", path);
    mywin_normalize_slashes(tmp);

    const char* tail = tmp;
    if (isalpha((unsigned char)tmp[0]) && tmp[1] == ':') tail = tmp + 2;
    while (*tail == '/' || *tail == '\\') tail++;

    char work[PATH_MAX];
    snprintf(work, sizeof(work), "%s", tail);
    char* parts[256];
    int count = 0;
    char* save = NULL;
    char* tok = strtok_r(work, "/", &save);
    while (tok && count < (int)(sizeof(parts) / sizeof(parts[0]))) {
        if (!strcmp(tok, ".")) {
            /* skip */
        } else if (!strcmp(tok, "..")) {
            if (count > 0 && strcmp(parts[count - 1], "..") != 0) count--;
            else parts[count++] = tok; /* soft namespace: keep deliberate above-root traversal visible */
        } else if (tok[0]) {
            parts[count++] = tok;
        }
        tok = strtok_r(NULL, "/", &save);
    }

    char out[PATH_MAX];
    size_t used = 0;
    out[used++] = 'C';
    out[used++] = ':';
    out[used++] = '\\';
    for (int i = 0; i < count; ++i) {
        if (i > 0 && used + 1 < sizeof(out)) out[used++] = '\\';
        size_t n = strlen(parts[i]);
        if (used + n >= sizeof(out)) break;
        memcpy(out + used, parts[i], n);
        used += n;
    }
    out[used] = 0;
    snprintf(path, PATH_MAX, "%s", out);
}

static pthread_mutex_t g_MyWinFsLock = PTHREAD_MUTEX_INITIALIZER;
static int g_MyWinFsInit = 0;
static char g_MyWinStartDir[PATH_MAX];
static char g_MyWinDriveCRoot[PATH_MAX];
static char g_MyWinUserName[64];

static int mywin_mkdirs_host_path(const char* path)
{
    if (!path || !path[0]) return 0;
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", path);
    mywin_normalize_slashes(tmp);
    size_t len = strlen(tmp);
    if (len == 0) return 0;
    if (len > 1 && tmp[len - 1] == '/') tmp[len - 1] = 0;
    for (char* p = tmp + 1; *p; ++p) {
        if (*p == '/') {
            *p = 0;
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return 0;
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return 0;
    return 1;
}

static void mywin_fs_pick_username(char* out, size_t cb)
{
    if (!out || cb == 0) return;
    const char* u = getenv("USERNAME");
    if (!u || !u[0]) u = getenv("USER");
    if (!u || !u[0]) u = getenv("LOGNAME");
    if (!u || !u[0]) u = getlogin();
    if (!u || !u[0]) {
        struct passwd* pw = getpwuid(getuid());
        if (pw && pw->pw_name && pw->pw_name[0]) u = pw->pw_name;
    }
    if (!u || !u[0]) u = "User";
    mywin_copy_trunc(out, cb, u);
    for (char* p = out; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        if (*p == '/' || *p == '\\' || *p == ':' || c < 32) *p = '_';
    }
}

static void mywin_fs_init_once(void)
{
    pthread_mutex_lock(&g_MyWinFsLock);
    if (!g_MyWinFsInit) {
        if (!getcwd(g_MyWinStartDir, sizeof(g_MyWinStartDir))) mywin_copy_trunc(g_MyWinStartDir, sizeof(g_MyWinStartDir), ".");
        mywin_normalize_slashes(g_MyWinStartDir);
        const char* driveC = getenv("MYOS_DRIVE_C");
        if (driveC && driveC[0]) mywin_copy_trunc(g_MyWinDriveCRoot, sizeof(g_MyWinDriveCRoot), driveC);
        else mywin_copy_trunc(g_MyWinDriveCRoot, sizeof(g_MyWinDriveCRoot), g_MyWinStartDir);
        /* v595: default C:\\ is the source/project root.  Set MYOS_DRIVE_C to
           opt into a contained mounted drive tree when desired. */
        mywin_normalize_slashes(g_MyWinDriveCRoot);
        mywin_normalize_posix_path(g_MyWinDriveCRoot);
        mywin_fs_pick_username(g_MyWinUserName, sizeof(g_MyWinUserName));
        g_MyWinFsInit = 1;
    }
    pthread_mutex_unlock(&g_MyWinFsLock);
}

BOOL MyWinGetDriveCRootA(char* out, size_t cb)
{
    if (!out || cb == 0) return FALSE;
    mywin_fs_init_once();
    if (strlen(g_MyWinDriveCRoot) >= cb) { mywin_set_last_error(ERROR_FILENAME_EXCED_RANGE); return FALSE; }
    mywin_copy_trunc(out, cb, g_MyWinDriveCRoot);
    return TRUE;
}

BOOL MyWinGetWinUserNameA(char* out, size_t cb)
{
    if (!out || cb == 0) return FALSE;
    mywin_fs_init_once();
    if (strlen(g_MyWinUserName) >= cb) { mywin_set_last_error(ERROR_FILENAME_EXCED_RANGE); return FALSE; }
    mywin_copy_trunc(out, cb, g_MyWinUserName);
    return TRUE;
}

void MyWinEnsureFilesystemSkeleton(void)
{
    mywin_fs_init_once();
    char p[PATH_MAX];
    const char* user = g_MyWinUserName[0] ? g_MyWinUserName : "User";
    const char* dirs[] = {
        "Windows", "Windows/System32", "Windows/Fonts", "Program Files", "Program Files (x86)",
        "Program Files/Common Files", "ProgramData", "ProgramData/Microsoft/Windows/Start Menu/Programs/Startup",
        "Users", "Users/Default", "Users/Public", "Users/Public/Desktop", NULL
    };
    mywin_mkdirs_host_path(g_MyWinDriveCRoot);
    for (int i = 0; dirs[i]; ++i) {
        if (mywin_join_sep(p, sizeof(p), g_MyWinDriveCRoot, dirs[i], '/'))
            mywin_mkdirs_host_path(p);
    }
    const char* userDirs[] = {
        "Desktop", "Documents", "Downloads", "Pictures", "Favorites", "Templates",
        "AppData/Roaming", "AppData/Roaming/Microsoft/Windows/Start Menu/Programs/Startup",
        "AppData/Local", "AppData/Local/Temp", "AppData/Local/Microsoft/Windows/INetCache",
        "AppData/Local/Microsoft/Windows/Cookies", "AppData/Local/Microsoft/Windows/History", NULL
    };
    char users_base[PATH_MAX];
    char user_base[PATH_MAX];
    if (mywin_join_sep(users_base, sizeof(users_base), g_MyWinDriveCRoot, "Users", '/') &&
        mywin_join_sep(user_base, sizeof(user_base), users_base, user, '/')) {
        mywin_mkdirs_host_path(user_base);
        for (int i = 0; userDirs[i]; ++i) {
            if (mywin_join_sep(p, sizeof(p), user_base, userDirs[i], '/'))
                mywin_mkdirs_host_path(p);
        }
    }
}

static BOOL mywin_build_c_host_path(const char* tail, char* out, size_t cb)
{
    if (!out || cb == 0) return FALSE;
    mywin_fs_init_once();
    char rel[PATH_MAX];
    snprintf(rel, sizeof(rel), "%s", tail ? tail : "");
    mywin_normalize_slashes(rel);
    const char* r = rel;
    while (*r == '/') r++;
    if (r[0]) {
        if (!mywin_join_sep(out, cb, g_MyWinDriveCRoot, r, '/')) return FALSE;
    } else {
        if (strlen(g_MyWinDriveCRoot) >= cb) { mywin_set_last_error(ERROR_FILENAME_EXCED_RANGE); return FALSE; }
        mywin_copy_trunc(out, cb, g_MyWinDriveCRoot);
    }
    mywin_normalize_posix_path(out);
    return TRUE;
}

static BOOL mywin_is_c_drive_path(LPCSTR in)
{
    return in && isalpha((unsigned char)in[0]) && in[1] == ':' && toupper((unsigned char)in[0]) == 'C';
}

BOOL mywin_resolve_fs_path(LPCSTR in, char* out, size_t cb)
{
    return MyWinResolveFileSystemPathA(in, out, cb);
}

BOOL MyWinResolveFileSystemPathA(LPCSTR in, char* out, size_t cb)
{
    if (!in || !in[0] || !out || cb == 0) { mywin_set_last_error(ERROR_INVALID_PARAMETER); return FALSE; }
    MyWinEnsureFilesystemSkeleton();

    char tmp[PATH_MAX];
    tmp[0] = 0;
    if (mywin_is_c_drive_path(in)) {
        const char* tail = in + 2;
        while (*tail == '/' || *tail == '\\') tail++;
        return mywin_build_c_host_path(tail, out, cb);
    }
    if (isalpha((unsigned char)in[0]) && in[1] == ':') {
        /* Legacy soft mapping for non-C drives until multi-drive support exists. */
        snprintf(tmp, sizeof(tmp), "/%c%s", (char)tolower((unsigned char)in[0]), in + 2);
    } else if (in[0] == '\\' && in[1] != '\\') {
        const char* tail = in + 1;
        while (*tail == '/' || *tail == '\\') tail++;
        return mywin_build_c_host_path(tail, out, cb);
    } else if (in[0] == '/') {
        snprintf(tmp, sizeof(tmp), "%s", in);
    } else if (in[0] == '\\' && in[1] == '\\') {
        snprintf(tmp, sizeof(tmp), "%s", in); /* soft UNC-ish pass-through for now */
    } else {
        char cwd[PATH_MAX];
        DWORD got = GetCurrentDirectoryA((DWORD)sizeof(cwd), cwd);
        if (!got || got >= sizeof(cwd)) mywin_copy_trunc(cwd, sizeof(cwd), "C:\\\\");
        if (mywin_is_c_drive_path(cwd)) {
            char joined[PATH_MAX];
            if (!mywin_join_sep(joined, sizeof(joined), cwd, in, '\\')) return FALSE;
            return MyWinResolveFileSystemPathA(joined, out, cb);
        }
        size_t cl = strlen(cwd), il = strlen(in);
        if (cl + 1u + il >= sizeof(tmp)) { mywin_set_last_error(ERROR_FILENAME_EXCED_RANGE); return FALSE; }
        memcpy(tmp, cwd, cl); tmp[cl] = '/'; memcpy(tmp + cl + 1u, in, il + 1u);
    }
    mywin_normalize_slashes(tmp);
    mywin_normalize_posix_path(tmp);
    if (strlen(tmp) >= cb) { mywin_set_last_error(ERROR_FILENAME_EXCED_RANGE); return FALSE; }
    snprintf(out, cb, "%s", tmp);
    return TRUE;
}

BOOL mywin_make_full_path_display(LPCSTR in, char* out, size_t cb)
{
    if (!in || !in[0] || !out || cb == 0) { mywin_set_last_error(ERROR_INVALID_PARAMETER); return FALSE; }
    MyWinEnsureFilesystemSkeleton();

    char tmp[PATH_MAX];
    tmp[0] = 0;
    if (mywin_is_c_drive_path(in)) {
        snprintf(tmp, sizeof(tmp), "%s", in);
        mywin_normalize_win_c_path(tmp);
    } else if (isalpha((unsigned char)in[0]) && in[1] == ':') {
        snprintf(tmp, sizeof(tmp), "%s", in);
        mywin_normalize_backslashes(tmp);
    } else if (in[0] == '\\' && in[1] != '\\') {
        snprintf(tmp, sizeof(tmp), "C:%s", in);
        mywin_normalize_win_c_path(tmp);
    } else if (in[0] == '/') {
        snprintf(tmp, sizeof(tmp), "%s", in);
        mywin_normalize_posix_path(tmp);
    } else if (in[0] == '\\' && in[1] == '\\') {
        snprintf(tmp, sizeof(tmp), "%s", in);
    } else {
        char cwd[PATH_MAX];
        DWORD got = GetCurrentDirectoryA((DWORD)sizeof(cwd), cwd);
        if (!got || got >= sizeof(cwd)) mywin_copy_trunc(cwd, sizeof(cwd), "C:\\\\");
        if (mywin_is_c_drive_path(cwd)) {
            if (!mywin_join_sep(tmp, sizeof(tmp), cwd, in, '\\')) return FALSE;
            mywin_normalize_win_c_path(tmp);
        } else {
            if (!mywin_join_sep(tmp, sizeof(tmp), cwd, in, '/')) return FALSE;
            mywin_normalize_posix_path(tmp);
        }
    }
    if (strlen(tmp) >= cb) { mywin_set_last_error(ERROR_FILENAME_EXCED_RANGE); return FALSE; }
    snprintf(out, cb, "%s", tmp);
    return TRUE;
}

static void mywin_filetime_from_timespec(time_t sec, long nsec, FILETIME* ft)
{
    if (!ft) return;
    unsigned long long ticks = ((unsigned long long)sec + 11644473600ull) * 10000000ull + (unsigned long long)(nsec / 100);
    ft->dwLowDateTime = (DWORD)(ticks & 0xffffffffu);
    ft->dwHighDateTime = (DWORD)(ticks >> 32);
}

static void mywin_filetime_to_timespec_v1062(const FILETIME* ft, struct timespec* ts)
{
    if (!ts) return;
    unsigned long long ticks = ft ? (((unsigned long long)ft->dwHighDateTime << 32) | ft->dwLowDateTime) : 0ull;
    const unsigned long long epoch = 116444736000000000ull;
    if (ticks <= epoch) { ts->tv_sec = 0; ts->tv_nsec = 0; return; }
    ticks -= epoch;
    ts->tv_sec = (time_t)(ticks / 10000000ull);
    ts->tv_nsec = (long)((ticks % 10000000ull) * 100ull);
}

static DWORD mywin_attributes_from_stat(const struct stat* st)
{
    if (!st) return INVALID_FILE_ATTRIBUTES;
    DWORD a = 0;
    if (S_ISDIR(st->st_mode)) a |= FILE_ATTRIBUTE_DIRECTORY;
    else a |= FILE_ATTRIBUTE_ARCHIVE;
    if (!(st->st_mode & S_IWUSR)) a |= FILE_ATTRIBUTE_READONLY;
    if (!a) a = FILE_ATTRIBUTE_NORMAL;
    return a;
}

static void mywin_fill_file_attr_data(const struct stat* st, WIN32_FILE_ATTRIBUTE_DATA* out)
{
    memset(out, 0, sizeof(*out));
    out->dwFileAttributes = mywin_attributes_from_stat(st);
#if defined(__APPLE__)
    mywin_filetime_from_timespec(st->st_mtimespec.tv_sec, st->st_mtimespec.tv_nsec, &out->ftLastWriteTime);
    mywin_filetime_from_timespec(st->st_atimespec.tv_sec, st->st_atimespec.tv_nsec, &out->ftLastAccessTime);
    mywin_filetime_from_timespec(st->st_ctimespec.tv_sec, st->st_ctimespec.tv_nsec, &out->ftCreationTime);
#else
    mywin_filetime_from_timespec(st->st_mtim.tv_sec, st->st_mtim.tv_nsec, &out->ftLastWriteTime);
    mywin_filetime_from_timespec(st->st_atim.tv_sec, st->st_atim.tv_nsec, &out->ftLastAccessTime);
    mywin_filetime_from_timespec(st->st_ctim.tv_sec, st->st_ctim.tv_nsec, &out->ftCreationTime);
#endif
    out->nFileSizeLow = (DWORD)((unsigned long long)st->st_size & 0xffffffffu);
    out->nFileSizeHigh = (DWORD)(((unsigned long long)st->st_size) >> 32);
}

static BOOL mywin_fill_find_data_a(LPCSTR dir, LPCSTR name, WIN32_FIND_DATAA* out)
{
    if (!out || !name) return FALSE;
    char full[PATH_MAX];
    if (dir && dir[0]) {
        if (!mywin_join_sep(full, sizeof(full), dir, name, '/')) return FALSE;
    } else {
        if (strlen(name) >= sizeof(full)) return FALSE;
        mywin_copy_trunc(full, sizeof(full), name);
    }
    struct stat st;
    memset(out, 0, sizeof(*out));
    if (stat(full, &st) == 0) {
        WIN32_FILE_ATTRIBUTE_DATA fad;
        mywin_fill_file_attr_data(&st, &fad);
        out->dwFileAttributes = fad.dwFileAttributes;
        out->ftCreationTime = fad.ftCreationTime;
        out->ftLastAccessTime = fad.ftLastAccessTime;
        out->ftLastWriteTime = fad.ftLastWriteTime;
        out->nFileSizeHigh = fad.nFileSizeHigh;
        out->nFileSizeLow = fad.nFileSizeLow;
    } else {
        out->dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
    }
    snprintf(out->cFileName, sizeof(out->cFileName), "%s", name);
    out->cAlternateFileName[0] = 0;
    return TRUE;
}

static int mywin_wildmatch(const char* pat, const char* s)
{
    if (!pat || !s) return 0;
    while (*pat) {
        if (*pat == '*') {
            while (*pat == '*') ++pat;
            if (!*pat) return 1;
            while (*s) { if (mywin_wildmatch(pat, s++)) return 1; }
            return 0;
        }
        if (*pat == '?') { if (!*s) return 0; ++pat; ++s; continue; }
        if (tolower((unsigned char)*pat) != tolower((unsigned char)*s)) return 0;
        ++pat; ++s;
    }
    return *s == 0;
}

static BOOL mywin_file_access_has_read(DWORD access)
{
    return (access & GENERIC_READ) != 0u;
}

static BOOL mywin_file_access_has_write(DWORD access)
{
    return (access & GENERIC_WRITE) != 0u;
}

static BOOL mywin_file_access_has_delete(DWORD access, DWORD flags)
{
    return ((access & DELETE) != 0u) || ((flags & FILE_FLAG_DELETE_ON_CLOSE) != 0u);
}

static BOOL mywin_file_share_conflicts_locked(LPCSTR path, DWORD desiredAccess, DWORD shareMode, DWORD flags)
{
    BOOL wantsRead = mywin_file_access_has_read(desiredAccess);
    BOOL wantsWrite = mywin_file_access_has_write(desiredAccess);
    BOOL wantsDelete = mywin_file_access_has_delete(desiredAccess, flags);
    for (int i = 0; i < MYWIN_MAX_FILE_HANDLES; ++i) {
        if (!g_FileHandles[i].used || strcmp(g_FileHandles[i].path, path) != 0) continue;
        if (wantsRead && !(g_FileHandles[i].shareMode & FILE_SHARE_READ)) return TRUE;
        if (wantsWrite && !(g_FileHandles[i].shareMode & FILE_SHARE_WRITE)) return TRUE;
        if (wantsDelete && !(g_FileHandles[i].shareMode & FILE_SHARE_DELETE)) return TRUE;
        if (mywin_file_access_has_read(g_FileHandles[i].access) && !(shareMode & FILE_SHARE_READ)) return TRUE;
        if (mywin_file_access_has_write(g_FileHandles[i].access) && !(shareMode & FILE_SHARE_WRITE)) return TRUE;
        if (mywin_file_access_has_delete(g_FileHandles[i].access, g_FileHandles[i].flags) && !(shareMode & FILE_SHARE_DELETE)) return TRUE;
    }
    return FALSE;
}

static BOOL mywin_file_delete_sharing_conflicts_locked(LPCSTR path)
{
    for (int i = 0; i < MYWIN_MAX_FILE_HANDLES; ++i) {
        if (g_FileHandles[i].used && strcmp(g_FileHandles[i].path, path) == 0 &&
            !(g_FileHandles[i].shareMode & FILE_SHARE_DELETE)) return TRUE;
    }
    return FALSE;
}

static uint64_t mywin_overlapped_offset(LPOVERLAPPED ov)
{
    return ov ? (((uint64_t)ov->OffsetHigh) << 32) | (uint64_t)ov->Offset : 0u;
}

static DWORD mywin_completion_modes_for_file(HANDLE hFile)
{
    DWORD modes = 0u;
    int idx = mywin_file_handle_index(hFile);
    if (idx < 0 || idx >= MYWIN_MAX_FILE_HANDLES) return 0u;
    pthread_mutex_lock(&g_FileApiLock);
    if (g_FileHandles[idx].used) modes = g_FileHandles[idx].completionNotificationModes;
    pthread_mutex_unlock(&g_FileApiLock);
    return modes;
}

static void mywin_signal_overlapped_event_for_file(HANDLE hFile, LPOVERLAPPED ov)
{
    if (!ov || !ov->hEvent) return;
    if (mywin_completion_modes_for_file(hFile) & FILE_SKIP_SET_EVENT_ON_HANDLE) return;
    SetEvent(ov->hEvent);
}

static void mywin_post_iocp_for_file_ex(HANDLE hFile, DWORD bytes, LPOVERLAPPED ov, DWORD status, BOOL completedFromPending)
{
    int idx = mywin_file_handle_index(hFile);
    if (idx < 0 || idx >= MYWIN_MAX_FILE_HANDLES || !g_FileHandles[idx].used || !g_FileHandles[idx].iocp || !ov) return;
    DWORD modes = g_FileHandles[idx].completionNotificationModes;
    if (!completedFromPending && status == ERROR_SUCCESS &&
        (modes & FILE_SKIP_COMPLETION_PORT_ON_SUCCESS)) {
        ov->Internal = (ULONG_PTR)status;
        ov->InternalHigh = (ULONG_PTR)bytes;
        return;
    }
    ov->Internal = (ULONG_PTR)status;
    ov->InternalHigh = (ULONG_PTR)bytes;
    PostQueuedCompletionStatus(g_FileHandles[idx].iocp, bytes, g_FileHandles[idx].iocpKey, ov);
}

static void mywin_post_iocp_for_file(HANDLE hFile, DWORD bytes, LPOVERLAPPED ov, DWORD status)
{
    mywin_post_iocp_for_file_ex(hFile, bytes, ov, status, FALSE);
}

BOOL mywin_fileapi_associate_iocp(HANDLE hFile, HANDLE hPort, ULONG_PTR key)
{
    int idx = mywin_file_handle_index(hFile);
    if (idx < 0 || idx >= MYWIN_MAX_FILE_HANDLES) {
        mywin_set_last_error(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    if (!hPort) {
        mywin_set_last_error(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    pthread_mutex_lock(&g_FileApiLock);
    if (!g_FileHandles[idx].used) {
        pthread_mutex_unlock(&g_FileApiLock);
        mywin_set_last_error(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    /* v1035: IOCP association is one-shot per FileAPI HANDLE/object lane.
       Windows keeps a file handle associated with one completion port until
       close; allowing a later CreateIoCompletionPort call to overwrite iocp/key
       silently moves completions to the wrong port. */
    if (g_FileHandles[idx].iocp) {
        pthread_mutex_unlock(&g_FileApiLock);
        mywin_set_last_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    g_FileHandles[idx].iocp = hPort;
    g_FileHandles[idx].iocpKey = key;
    pthread_mutex_unlock(&g_FileApiLock);
    mywin_set_last_error(ERROR_SUCCESS);
    return TRUE;
}

BOOL SetFileCompletionNotificationModes(HANDLE FileHandle, UCHAR Flags)
{
    const UCHAR valid = (UCHAR)(FILE_SKIP_COMPLETION_PORT_ON_SUCCESS |
                                FILE_SKIP_SET_EVENT_ON_HANDLE);
    if (Flags & (UCHAR)~valid) { mywin_set_last_error(ERROR_INVALID_PARAMETER); return FALSE; }
    int idx = mywin_file_handle_index(FileHandle);
    if (idx < 0 || idx >= MYWIN_MAX_FILE_HANDLES) { mywin_set_last_error(ERROR_INVALID_HANDLE); return FALSE; }
    pthread_mutex_lock(&g_FileApiLock);
    if (!g_FileHandles[idx].used) { pthread_mutex_unlock(&g_FileApiLock); mywin_set_last_error(ERROR_INVALID_HANDLE); return FALSE; }
    g_FileHandles[idx].completionNotificationModes = (DWORD)Flags;
    pthread_mutex_unlock(&g_FileApiLock);
    mywin_set_last_error(ERROR_SUCCESS);
    return TRUE;
}

static BOOL mywin_pipe_name_tail(LPCSTR name, const char** tail)
{
    if (!name || !tail) return FALSE;
    const char* prefixes[] = { "\\\\.\\pipe\\", "//./pipe/", "\\\\localhost\\pipe\\", "//localhost/pipe/" };
    for (size_t i = 0; i < sizeof(prefixes)/sizeof(prefixes[0]); ++i) {
        size_t n = strlen(prefixes[i]);
        if (strncasecmp(name, prefixes[i], n) == 0) { *tail = name + n; return **tail != 0; }
    }
    /* v738: keep remote pipe names explicit instead of silently mapping all
       \server\pipe\ names onto the local AF_UNIX backend. */
    if (strncmp(name, "\\\\", 2) == 0 || strncmp(name, "//", 2) == 0) { mywin_set_last_error(ERROR_PATH_NOT_FOUND); return FALSE; }
    return FALSE;
}

static unsigned mywin_hash_name_ci(const char* s)
{
    unsigned h = 2166136261u;
    for (; s && *s; ++s) {
        h ^= (unsigned char)tolower((unsigned char)*s);
        h *= 16777619u;
    }
    return h ? h : 1u;
}

static BOOL mywin_pipe_authority_name_from_tail(LPCSTR tail, LPSTR out, size_t cb)
{
    if (!tail || !tail[0] || !out || cb < 3u) return FALSE;
    size_t used = 0;
    out[used++] = 'P';
    out[used++] = ':';
    for (size_t i = 0; tail[i]; ++i) {
        if (used + 1u >= cb) {
            out[0] = '\0';
            return FALSE;
        }
        unsigned char c = (unsigned char)tail[i];
        out[used++] = (char)tolower(c);
    }
    out[used] = '\0';
    return TRUE;
}

static BOOL mywin_pipe_authority_name_from_win(LPCSTR name, LPSTR out, size_t cb)
{
    const char* tail = NULL;
    if (!mywin_pipe_name_tail(name, &tail)) return FALSE;
    if (!mywin_pipe_authority_name_from_tail(tail, out, cb)) {
        mywin_set_last_error(ERROR_FILENAME_EXCED_RANGE);
        return FALSE;
    }
    return TRUE;
}

static BOOL mywin_pipe_authority_create_or_open_grant(LPCSTR winName, DWORD grantedAccess,
                                                       ULONGLONG* objectIdOut,
                                                       ULONGLONG* grantIdOut,
                                                       DWORD* refKindOut)
{
    if (objectIdOut) *objectIdOut = 0u;
    if (grantIdOut) *grantIdOut = 0u;
    if (refKindOut) *refKindOut = MYOS_OBJECT_NAMESPACE_REF_KIND_ANY;
    char authorityName[MYOS_OBJECT_NAMESPACE_NAME_CHARS];
    if (!mywin_pipe_authority_name_from_win(winName, authorityName, sizeof(authorityName)))
        return FALSE;

    ULONGLONG objectId = 0u, grantId = 0u;
    if (MyOsObjectNamespaceCreateRefAccessGrant(authorityName,
            MYOS_OBJECT_NAMESPACE_KIND_PIPE, grantedAccess, &objectId, &grantId)) {
        if (!MyOsObjectNamespaceMarkReady(authorityName,
                MYOS_OBJECT_NAMESPACE_KIND_PIPE, objectId,
                MYOS_OBJECT_NAMESPACE_BODY_FLAG_CANONICAL_PAYLOAD)) {
            DWORD err = GetLastError();
            (void)MyOsObjectNamespaceReleaseGrantById(
                MYOS_OBJECT_NAMESPACE_KIND_PIPE, objectId, grantId,
                MYOS_OBJECT_NAMESPACE_REF_KIND_CREATE, 0u);
            mywin_set_last_error(err);
            return FALSE;
        }
        if (objectIdOut) *objectIdOut = objectId;
        if (grantIdOut) *grantIdOut = grantId;
        if (refKindOut) *refKindOut = MYOS_OBJECT_NAMESPACE_REF_KIND_CREATE;
        mywin_set_last_error(ERROR_SUCCESS);
        return TRUE;
    }

    DWORD createErr = GetLastError();
    if (createErr != ERROR_ALREADY_EXISTS) {
        mywin_set_last_error(createErr);
        return FALSE;
    }
    if (!MyOsObjectNamespaceOpenRefAccessGrant(authorityName,
            MYOS_OBJECT_NAMESPACE_KIND_PIPE, grantedAccess, &objectId, &grantId))
        return FALSE;
    if (objectIdOut) *objectIdOut = objectId;
    if (grantIdOut) *grantIdOut = grantId;
    if (refKindOut) *refKindOut = MYOS_OBJECT_NAMESPACE_REF_KIND_OPEN;
    mywin_set_last_error(ERROR_ALREADY_EXISTS);
    return TRUE;
}

static BOOL mywin_pipe_authority_open_grant(LPCSTR winName, DWORD desiredAccess,
                                            ULONGLONG* objectIdOut,
                                            ULONGLONG* grantIdOut)
{
    if (objectIdOut) *objectIdOut = 0u;
    if (grantIdOut) *grantIdOut = 0u;
    char authorityName[MYOS_OBJECT_NAMESPACE_NAME_CHARS];
    if (!mywin_pipe_authority_name_from_win(winName, authorityName, sizeof(authorityName)))
        return FALSE;
    return MyOsObjectNamespaceOpenRefAccessGrant(authorityName,
        MYOS_OBJECT_NAMESPACE_KIND_PIPE, desiredAccess, objectIdOut, grantIdOut);
}

static void mywin_pipe_authority_release_grant(LPCSTR winName,
                                               ULONGLONG expectedObjectId,
                                               ULONGLONG grantId,
                                               DWORD refKind,
                                               DWORD grantedAccess)
{
    char authorityName[MYOS_OBJECT_NAMESPACE_NAME_CHARS];
    if (!mywin_pipe_authority_name_from_win(winName, authorityName, sizeof(authorityName)))
        return;
    if (expectedObjectId && grantId) {
        (void)authorityName;
        if (MyOsObjectNamespaceReleaseGrantById(
                MYOS_OBJECT_NAMESPACE_KIND_PIPE, expectedObjectId, grantId, refKind,
                0u))
            return;
    }
    (void)MyOsObjectNamespaceReleaseRefAccess(authorityName,
        MYOS_OBJECT_NAMESPACE_KIND_PIPE, refKind, grantedAccess);
}

static void mywin_pipe_authority_release(LPCSTR winName)
{
    char authorityName[MYOS_OBJECT_NAMESPACE_NAME_CHARS];
    if (!mywin_pipe_authority_name_from_win(winName, authorityName, sizeof(authorityName)))
        return;
    (void)MyOsObjectNamespaceRelease(authorityName, MYOS_OBJECT_NAMESPACE_KIND_PIPE);
}

static DWORD mywin_pipe_authority_access_check(HANDLE hPipe, DWORD desiredAccess);

static volatile ULONGLONG g_MyWinFileAuthoritySequence;

/* v1022: canonical regular FileAPI HANDLEs are private broker bodies too.
 * They are not public Object-Manager names, so each successful CreateFile gets
 * a synthetic Authority key and then binds the concrete public HANDLE to a
 * direct HandleRecordId. */
static BOOL mywin_file_authority_private_name(HANDLE hFile, LPSTR out, size_t cb)
{
    if (!out || cb == 0) { mywin_set_last_error(ERROR_INVALID_PARAMETER); return FALSE; }
    ULONGLONG seq = __sync_add_and_fetch(&g_MyWinFileAuthoritySequence, 1u);
    int n = snprintf(out, cb, "A:CF:%lu:%08lx:%016llx",
        (unsigned long)getpid(), (unsigned long)(uintptr_t)hFile,
        (unsigned long long)seq);
    if (n <= 0 || (size_t)n >= cb) { out[0] = 0; mywin_set_last_error(ERROR_FILENAME_EXCED_RANGE); return FALSE; }
    return TRUE;
}

static BOOL mywin_file_authority_create_bind_handle(HANDLE hFile, DWORD grantedAccess)
{
    int idx = mywin_file_handle_index(hFile);
    if (idx < 0 || idx >= MYWIN_MAX_FILE_HANDLES) { mywin_set_last_error(ERROR_INVALID_HANDLE); return FALSE; }

    char authorityName[MYOS_OBJECT_NAMESPACE_NAME_CHARS];
    if (!mywin_file_authority_private_name(hFile, authorityName, sizeof(authorityName)))
        return FALSE;

    ULONGLONG objectId = 0u, grantId = 0u;
    DWORD access = grantedAccess;
    if (!MyOsObjectNamespaceCreateRefAccessGrant(authorityName,
            MYOS_OBJECT_NAMESPACE_KIND_FILE, access, &objectId, &grantId))
        return FALSE;
    if (!MyOsObjectNamespaceMarkReady(authorityName, MYOS_OBJECT_NAMESPACE_KIND_FILE,
            objectId, MYOS_OBJECT_NAMESPACE_BODY_FLAG_CANONICAL_PAYLOAD)) {
        DWORD err = GetLastError() ? GetLastError() : ERROR_INVALID_HANDLE;
        (void)MyOsObjectNamespaceReleaseGrantById(MYOS_OBJECT_NAMESPACE_KIND_FILE,
            objectId, grantId, MYOS_OBJECT_NAMESPACE_REF_KIND_CREATE, access);
        mywin_set_last_error(err);
        return FALSE;
    }

    ULONGLONG handleId = 0u;
    if (!MyOsObjectNamespaceHandleBindEx(GetCurrentProcessId(), (DWORD)getpid(), 0u,
            (ULONGLONG)(uintptr_t)hFile, MYOS_OBJECT_NAMESPACE_KIND_FILE,
            objectId, grantId, MYOS_OBJECT_NAMESPACE_REF_KIND_CREATE, access,
            MYOS_OBJECT_NAMESPACE_HANDLE_BIND_FLAG_CANONICAL, &handleId)) {
        DWORD err = GetLastError() ? GetLastError() : ERROR_INVALID_HANDLE;
        (void)MyOsObjectNamespaceReleaseGrantById(MYOS_OBJECT_NAMESPACE_KIND_FILE,
            objectId, grantId, MYOS_OBJECT_NAMESPACE_REF_KIND_CREATE, access);
        mywin_set_last_error(err);
        return FALSE;
    }

    pthread_mutex_lock(&g_FileApiLock);
    if (g_FileHandles[idx].used && !g_FileHandles[idx].isPipe) {
        g_FileHandles[idx].fileNamespaceObjectId = objectId;
        g_FileHandles[idx].fileNamespaceGrantId = grantId;
        g_FileHandles[idx].fileNamespaceHandleId = handleId;
        g_FileHandles[idx].fileNamespaceRefKind = MYOS_OBJECT_NAMESPACE_REF_KIND_CREATE;
        g_FileHandles[idx].fileNamespaceGrantedAccess = access;
        mywin_copy_trunc(g_FileHandles[idx].fileNamespaceName,
            sizeof(g_FileHandles[idx].fileNamespaceName), authorityName);
    }
    pthread_mutex_unlock(&g_FileApiLock);
    mywin_set_last_error(ERROR_SUCCESS);
    return TRUE;
}

static void mywin_file_authority_unbind_release(HANDLE hFile, ULONGLONG objectId,
                                                 ULONGLONG grantId, ULONGLONG handleId,
                                                 DWORD refKind, DWORD grantedAccess)
{
    if (!objectId || !grantId) return;
    if (handleId) {
        (void)MyOsObjectNamespaceHandleUnbindById(GetCurrentProcessId(),
            (ULONGLONG)(uintptr_t)hFile, handleId, grantId,
            MYOS_OBJECT_NAMESPACE_WAKE_REASON_NONE);
    } else {
        (void)MyOsObjectNamespaceHandleUnbind(GetCurrentProcessId(),
            (ULONGLONG)(uintptr_t)hFile, grantId,
            MYOS_OBJECT_NAMESPACE_WAKE_REASON_NONE);
    }
    (void)MyOsObjectNamespaceReleaseGrantById(MYOS_OBJECT_NAMESPACE_KIND_FILE,
        objectId, grantId, refKind ? refKind : MYOS_OBJECT_NAMESPACE_REF_KIND_ANY,
        grantedAccess);
}

static DWORD mywin_file_authority_access_check(HANDLE hFile, DWORD desiredAccess)
{
    int idx = mywin_file_handle_index(hFile);
    if (idx < 0 || idx >= MYWIN_MAX_FILE_HANDLES) return ERROR_INVALID_HANDLE;
    ULONGLONG objectId = 0u, grantId = 0u, handleId = 0u;
    DWORD localAccess = 0u, ownerProcessId = 0u;
    BOOL isPipe = FALSE, used = FALSE;
    pthread_mutex_lock(&g_FileApiLock);
    if (g_FileHandles[idx].used) {
        used = TRUE;
        isPipe = g_FileHandles[idx].isPipe;
        objectId = g_FileHandles[idx].fileNamespaceObjectId;
        grantId = g_FileHandles[idx].fileNamespaceGrantId;
        handleId = g_FileHandles[idx].fileNamespaceHandleId;
        localAccess = g_FileHandles[idx].access;
        ownerProcessId = g_FileHandles[idx].ownerProcessId;
    }
    pthread_mutex_unlock(&g_FileApiLock);
    if (!used) return ERROR_INVALID_HANDLE;
    if (ownerProcessId && ownerProcessId != GetCurrentProcessId()) return ERROR_INVALID_HANDLE;
    if (isPipe) return mywin_pipe_authority_access_check(hFile, desiredAccess);
    if (!objectId || !grantId) return ERROR_SUCCESS;

    DWORD granted = 0u;
    BOOL ok = FALSE;
    if (handleId)
        ok = MyOsObjectNamespaceHandleAccessCheckById(GetCurrentProcessId(),
            (ULONGLONG)(uintptr_t)hFile, handleId,
            MYOS_OBJECT_NAMESPACE_KIND_FILE, objectId, grantId, desiredAccess, &granted);
    else
        ok = MyOsObjectNamespaceHandleAccessCheck(GetCurrentProcessId(),
            (ULONGLONG)(uintptr_t)hFile, MYOS_OBJECT_NAMESPACE_KIND_FILE,
            objectId, grantId, desiredAccess, &granted);
    if (!ok) {
        DWORD err = GetLastError();
        return err ? err : ERROR_INVALID_HANDLE;
    }
    if (desiredAccess && ((localAccess & desiredAccess) != desiredAccess) &&
        !(mywin_file_access_has_read(localAccess) && (desiredAccess & GENERIC_READ)) &&
        !(mywin_file_access_has_write(localAccess) && (desiredAccess & GENERIC_WRITE)))
        return ERROR_ACCESS_DENIED;
    (void)granted;
    return ERROR_SUCCESS;
}


static HANDLE mywin_alloc_file_handle_from_fd_at(HANDLE preferredHandle, BOOL replaceForeignSlot,
                                                 int fd, DWORD access, DWORD shareMode,
                                                 DWORD flags, LPCSTR path, BOOL inherit);
static HANDLE mywin_alloc_file_handle_from_fd(int fd, DWORD access, DWORD shareMode, DWORD flags, LPCSTR path, BOOL inherit);
static BOOL mywin_pipe_authority_bind_handle(HANDLE hPipe, DWORD extraFlags);
static BOOL mywin_pipe_authority_bind_handle_for_pid(HANDLE hPipe, DWORD targetProcessId, DWORD extraFlags);
BOOL mywin_close_fileapi_handle(HANDLE h);

BOOL mywin_fileapi_get_handle_information(HANDLE hFile, LPDWORD flagsOut)
{
    if (!flagsOut) { mywin_set_last_error(ERROR_INVALID_PARAMETER); return FALSE; }
    int idx = mywin_file_handle_index(hFile);
    if (idx < 0 || idx >= MYWIN_MAX_FILE_HANDLES) return FALSE;
    pthread_mutex_lock(&g_FileApiLock);
    if (!g_FileHandles[idx].used) { pthread_mutex_unlock(&g_FileApiLock); return FALSE; }
    DWORD flags = 0u;
    if (g_FileHandles[idx].inherit) flags |= HANDLE_FLAG_INHERIT;
    if (g_FileHandles[idx].protectFromClose) flags |= HANDLE_FLAG_PROTECT_FROM_CLOSE;
    pthread_mutex_unlock(&g_FileApiLock);
    *flagsOut = flags;
    mywin_set_last_error(ERROR_SUCCESS);
    return TRUE;
}

BOOL mywin_fileapi_set_handle_information(HANDLE hFile, DWORD mask, DWORD flags)
{
    int idx = mywin_file_handle_index(hFile);
    if (idx < 0 || idx >= MYWIN_MAX_FILE_HANDLES) return FALSE;
    pthread_mutex_lock(&g_FileApiLock);
    if (!g_FileHandles[idx].used) { pthread_mutex_unlock(&g_FileApiLock); return FALSE; }
    if (mask & HANDLE_FLAG_INHERIT)
        g_FileHandles[idx].inherit = (flags & HANDLE_FLAG_INHERIT) ? TRUE : FALSE;
    if (mask & HANDLE_FLAG_PROTECT_FROM_CLOSE)
        g_FileHandles[idx].protectFromClose = (flags & HANDLE_FLAG_PROTECT_FROM_CLOSE) ? TRUE : FALSE;
    pthread_mutex_unlock(&g_FileApiLock);
    mywin_set_last_error(ERROR_SUCCESS);
    return TRUE;
}

BOOL mywin_fileapi_is_handle(HANDLE hFile)
{
    int idx = mywin_file_handle_index(hFile);
    if (idx < 0 || idx >= MYWIN_MAX_FILE_HANDLES) return FALSE;
    pthread_mutex_lock(&g_FileApiLock);
    BOOL ok = g_FileHandles[idx].used ? TRUE : FALSE;
    pthread_mutex_unlock(&g_FileApiLock);
    return ok;
}

BOOL mywin_fileapi_is_regular_handle(HANDLE hFile)
{
    int idx = mywin_file_handle_index(hFile);
    if (idx < 0 || idx >= MYWIN_MAX_FILE_HANDLES) return FALSE;
    pthread_mutex_lock(&g_FileApiLock);
    BOOL ok = g_FileHandles[idx].used && !g_FileHandles[idx].isPipe;
    pthread_mutex_unlock(&g_FileApiLock);
    return ok;
}

/* v1024: FileAPI handles are synthetic KERNEL32 slots rather than entries in
 * the canonical Object-Manager handle table.  Process teardown must therefore
 * close them explicitly so their broker-visible HandleRecords and GrantIds do
 * not survive the dying process.  Snapshot first, then close outside the lock
 * because CloseHandle-style cleanup re-enters the FileAPI table. */
DWORD mywin_fileapi_close_all_current_process_handles(void)
{
    HANDLE handles[MYWIN_MAX_FILE_HANDLES];
    DWORD count = 0u;
    pthread_mutex_lock(&g_FileApiLock);
    for (DWORD i = 0; i < MYWIN_MAX_FILE_HANDLES; ++i) {
        if (g_FileHandles[i].used && count < MYWIN_MAX_FILE_HANDLES)
            handles[count++] = mywin_make_file_handle((int)i);
    }
    pthread_mutex_unlock(&g_FileApiLock);

    DWORD closed = 0u;
    for (DWORD i = 0; i < count; ++i) {
        if (mywin_close_fileapi_handle(handles[i]))
            closed++;
    }
    return closed;
}

static BOOL mywin_fileapi_access_subset(DWORD sourceAccess, DWORD desiredAccess)
{
    if (!desiredAccess) return TRUE;
    DWORD generic = desiredAccess & (GENERIC_READ | GENERIC_WRITE | GENERIC_EXECUTE | GENERIC_ALL);
    if ((generic & GENERIC_READ) && !mywin_file_access_has_read(sourceAccess)) return FALSE;
    if ((generic & GENERIC_WRITE) && !mywin_file_access_has_write(sourceAccess)) return FALSE;
    if ((generic & GENERIC_EXECUTE) && !(sourceAccess & GENERIC_EXECUTE) && !mywin_file_access_has_read(sourceAccess)) return FALSE;
    if ((generic & GENERIC_ALL) && ((sourceAccess & GENERIC_ALL) != GENERIC_ALL)) return FALSE;
    DWORD nonGeneric = desiredAccess & ~(GENERIC_READ | GENERIC_WRITE | GENERIC_EXECUTE | GENERIC_ALL);
    if (nonGeneric && ((sourceAccess & nonGeneric) != nonGeneric)) return FALSE;
    return TRUE;
}

/* v1023: canonical FileAPI DuplicateHandle now creates a transferred broker
 * GrantId plus a concrete HandleRecord for the duplicated public HANDLE.  v1022
 * made CreateFileA/W handles broker-visible, and v1021 did the same for named
 * pipe handles, but DuplicateHandle still fell through the Object-Manager-table
 * path because FileAPI handles are synthetic KERNEL32 slots.  Keep the first
 * step same-process only; cross-process/imported canonical file handles still
 * need a separate manifest/rebind lane. */
BOOL mywin_fileapi_duplicate_handle_to_pid(HANDLE hSourceHandle, HANDLE* targetOut,
                                           DWORD desiredAccess, BOOL inherit,
                                           DWORD options, DWORD targetProcessId,
                                           DWORD extraBindFlags, DWORD* errorOut)
{
    if (targetOut) *targetOut = 0;
    if (errorOut) *errorOut = ERROR_INVALID_HANDLE;
    if (!targetProcessId) targetProcessId = GetCurrentProcessId();
    int idx = mywin_file_handle_index(hSourceHandle);
    if (idx < 0 || idx >= MYWIN_MAX_FILE_HANDLES) return FALSE;

    MyWinFileHandle snap;
    memset(&snap, 0, sizeof(snap));
    pthread_mutex_lock(&g_FileApiLock);
    if (g_FileHandles[idx].used) snap = g_FileHandles[idx];
    pthread_mutex_unlock(&g_FileApiLock);

    if (!snap.used || snap.fd < 0) { if (errorOut) *errorOut = ERROR_INVALID_HANDLE; return FALSE; }
    if (snap.ownerProcessId && snap.ownerProcessId != GetCurrentProcessId()) {
        if (errorOut) *errorOut = ERROR_INVALID_HANDLE;
        return FALSE;
    }
    if ((options & DUPLICATE_CLOSE_SOURCE) && snap.protectFromClose) {
        if (errorOut) *errorOut = ERROR_ACCESS_DENIED;
        return FALSE;
    }

    DWORD targetAccess = (options & DUPLICATE_SAME_ACCESS) ? snap.access : (desiredAccess ? desiredAccess : snap.access);
    if (!(options & DUPLICATE_SAME_ACCESS) && !mywin_fileapi_access_subset(snap.access, targetAccess)) {
        if (errorOut) *errorOut = ERROR_ACCESS_DENIED;
        return FALSE;
    }

    DWORD kind = snap.isPipe ? MYOS_OBJECT_NAMESPACE_KIND_PIPE : MYOS_OBJECT_NAMESPACE_KIND_FILE;
    ULONGLONG sourceObjectId = snap.isPipe ? snap.pipeNamespaceObjectId : snap.fileNamespaceObjectId;
    ULONGLONG sourceGrantId = snap.isPipe ? snap.pipeNamespaceGrantId : snap.fileNamespaceGrantId;
    char authorityName[MYOS_OBJECT_NAMESPACE_NAME_CHARS];
    memset(authorityName, 0, sizeof(authorityName));
    if (snap.isPipe) {
        if (!mywin_pipe_authority_name_from_win(snap.path, authorityName, sizeof(authorityName))) {
            if (errorOut) *errorOut = GetLastError() ? GetLastError() : ERROR_INVALID_HANDLE;
            return FALSE;
        }
    } else {
        mywin_copy_trunc(authorityName, sizeof(authorityName), snap.fileNamespaceName);
    }
    if (!sourceObjectId || !sourceGrantId || !authorityName[0]) {
        if (errorOut) *errorOut = ERROR_INVALID_HANDLE;
        return FALSE;
    }

    int newFd = fcntl(snap.fd, F_DUPFD_CLOEXEC, 0);
    if (newFd < 0) {
        newFd = dup(snap.fd);
        if (newFd >= 0) (void)fcntl(newFd, F_SETFD, FD_CLOEXEC);
    }
    if (newFd < 0) { if (errorOut) *errorOut = mywin_errno_to_winerr(errno); return FALSE; }

    ULONGLONG dupObjectId = 0u, dupGrantId = 0u;
    DWORD dupFlags = options | MYOS_OBJECT_NAMESPACE_DUPLICATE_FLAG_HANDLE_TRANSFER;
    if (!MyOsObjectNamespaceDuplicateRefGrantForHost(authorityName, kind,
            sourceObjectId, targetAccess, dupFlags, (int)getpid(),
            &dupObjectId, &dupGrantId)) {
        DWORD err = GetLastError() ? GetLastError() : ERROR_INVALID_HANDLE;
        close(newFd);
        if (errorOut) *errorOut = err;
        return FALSE;
    }

    HANDLE nh = mywin_alloc_file_handle_from_fd(newFd, targetAccess,
        snap.shareMode, snap.flags, snap.path, inherit ? TRUE : FALSE);
    if (nh == INVALID_HANDLE_VALUE) {
        DWORD err = ERROR_TOO_MANY_OPEN_FILES;
        (void)MyOsObjectNamespaceReleaseGrantById(kind, dupObjectId, dupGrantId,
            MYOS_OBJECT_NAMESPACE_REF_KIND_DUPLICATE, targetAccess);
        close(newFd);
        if (errorOut) *errorOut = err;
        return FALSE;
    }

    if (snap.isPipe) {
        int nidx = mywin_file_handle_index(nh);
        pthread_mutex_lock(&g_FileApiLock);
        if (nidx >= 0 && nidx < MYWIN_MAX_FILE_HANDLES && g_FileHandles[nidx].used) {
            g_FileHandles[nidx].isPipe = TRUE;
            g_FileHandles[nidx].pipeNamespaceObjectId = dupObjectId;
            g_FileHandles[nidx].pipeNamespaceGrantId = dupGrantId;
            g_FileHandles[nidx].pipeNamespaceHandleId = 0u;
            g_FileHandles[nidx].pipeNamespaceRefKind = MYOS_OBJECT_NAMESPACE_REF_KIND_DUPLICATE;
            g_FileHandles[nidx].pipeNamespaceGrantedAccess = targetAccess;
            g_FileHandles[nidx].pipeServer = snap.pipeServer;
            g_FileHandles[nidx].pipeListener = snap.pipeListener;
            g_FileHandles[nidx].pipeConnected = snap.pipeConnected;
            g_FileHandles[nidx].pipeTypeMessage = snap.pipeTypeMessage;
            g_FileHandles[nidx].pipeReadModeMessage = snap.pipeReadModeMessage;
            g_FileHandles[nidx].pipeMode = snap.pipeMode;
            g_FileHandles[nidx].pipeDefaultTimeout = snap.pipeDefaultTimeout;
            g_FileHandles[nidx].pipeMaxInstances = snap.pipeMaxInstances;
            g_FileHandles[nidx].pipeMsgBuf = NULL;
            g_FileHandles[nidx].pipeMsgLen = 0u;
            g_FileHandles[nidx].pipeMsgOff = 0u;
            g_FileHandles[nidx].iocp = snap.iocp;
            g_FileHandles[nidx].iocpKey = snap.iocpKey;
            g_FileHandles[nidx].completionNotificationModes = snap.completionNotificationModes;
            mywin_copy_trunc(g_FileHandles[nidx].pipeSockPath, sizeof(g_FileHandles[nidx].pipeSockPath), snap.pipeSockPath);
            mywin_copy_trunc(g_FileHandles[nidx].pipeBasePath, sizeof(g_FileHandles[nidx].pipeBasePath), snap.pipeBasePath);
        }
        pthread_mutex_unlock(&g_FileApiLock);
        if (!mywin_pipe_authority_bind_handle_for_pid(nh, targetProcessId,
                MYOS_OBJECT_NAMESPACE_HANDLE_BIND_FLAG_TRANSFER | extraBindFlags)) {
            DWORD err = GetLastError() ? GetLastError() : ERROR_INVALID_HANDLE;
            (void)MyOsObjectNamespaceReleaseGrantById(MYOS_OBJECT_NAMESPACE_KIND_PIPE,
                dupObjectId, dupGrantId, MYOS_OBJECT_NAMESPACE_REF_KIND_DUPLICATE, targetAccess);
            (void)mywin_close_fileapi_handle(nh);
            if (errorOut) *errorOut = err;
            return FALSE;
        }
        pthread_mutex_lock(&g_FileApiLock);
        int ownerIdx = mywin_file_handle_index(nh);
        if (ownerIdx >= 0 && ownerIdx < MYWIN_MAX_FILE_HANDLES && g_FileHandles[ownerIdx].used)
            g_FileHandles[ownerIdx].ownerProcessId = targetProcessId;
        pthread_mutex_unlock(&g_FileApiLock);
    } else {
        ULONGLONG handleId = 0u;
        if (!MyOsObjectNamespaceHandleBindEx(targetProcessId, (DWORD)getpid(), 0u,
                (ULONGLONG)(uintptr_t)nh, MYOS_OBJECT_NAMESPACE_KIND_FILE,
                dupObjectId, dupGrantId, MYOS_OBJECT_NAMESPACE_REF_KIND_DUPLICATE,
                targetAccess,
                MYOS_OBJECT_NAMESPACE_HANDLE_BIND_FLAG_CANONICAL |
                MYOS_OBJECT_NAMESPACE_HANDLE_BIND_FLAG_TRANSFER | extraBindFlags,
                &handleId)) {
            DWORD err = GetLastError() ? GetLastError() : ERROR_INVALID_HANDLE;
            (void)MyOsObjectNamespaceReleaseGrantById(MYOS_OBJECT_NAMESPACE_KIND_FILE,
                dupObjectId, dupGrantId, MYOS_OBJECT_NAMESPACE_REF_KIND_DUPLICATE, targetAccess);
            (void)mywin_close_fileapi_handle(nh);
            if (errorOut) *errorOut = err;
            return FALSE;
        }

        int nidx = mywin_file_handle_index(nh);
        pthread_mutex_lock(&g_FileApiLock);
        if (nidx >= 0 && nidx < MYWIN_MAX_FILE_HANDLES && g_FileHandles[nidx].used && !g_FileHandles[nidx].isPipe) {
            g_FileHandles[nidx].fileNamespaceObjectId = dupObjectId;
            g_FileHandles[nidx].fileNamespaceGrantId = dupGrantId;
            g_FileHandles[nidx].fileNamespaceHandleId = handleId;
            g_FileHandles[nidx].fileNamespaceRefKind = MYOS_OBJECT_NAMESPACE_REF_KIND_DUPLICATE;
            g_FileHandles[nidx].fileNamespaceGrantedAccess = targetAccess;
            g_FileHandles[nidx].ownerProcessId = targetProcessId;
            g_FileHandles[nidx].iocp = snap.iocp;
            g_FileHandles[nidx].iocpKey = snap.iocpKey;
            g_FileHandles[nidx].completionNotificationModes = snap.completionNotificationModes;
            mywin_copy_trunc(g_FileHandles[nidx].fileNamespaceName,
                sizeof(g_FileHandles[nidx].fileNamespaceName), authorityName);
        }
        pthread_mutex_unlock(&g_FileApiLock);
    }

    if (options & DUPLICATE_CLOSE_SOURCE) {
        if (!mywin_close_fileapi_handle(hSourceHandle)) {
            DWORD err = GetLastError() ? GetLastError() : ERROR_INVALID_HANDLE;
            (void)mywin_close_fileapi_handle(nh);
            if (errorOut) *errorOut = err;
            return FALSE;
        }
    }

    if (targetOut) *targetOut = nh;
    if (errorOut) *errorOut = ERROR_SUCCESS;
    mywin_set_last_error(ERROR_SUCCESS);
    return TRUE;
}

BOOL mywin_fileapi_duplicate_handle(HANDLE hSourceHandle, HANDLE* targetOut,
                                    DWORD desiredAccess, BOOL inherit,
                                    DWORD options, DWORD* errorOut)
{
    return mywin_fileapi_duplicate_handle_to_pid(hSourceHandle, targetOut,
        desiredAccess, inherit, options, GetCurrentProcessId(), 0u, errorOut);
}

BOOL mywin_fileapi_transfer_export(HANDLE source,
                                   MyWinFileApiTransferPayload* payload,
                                   int* fdOut,
                                   DWORD* errorOut)
{
    if (fdOut) *fdOut = -1;
    if (errorOut) *errorOut = ERROR_INVALID_HANDLE;
    if (!payload || !fdOut) {
        if (errorOut) *errorOut = ERROR_INVALID_PARAMETER;
        mywin_set_last_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    int idx = mywin_file_handle_index(source);
    if (idx < 0 || idx >= MYWIN_MAX_FILE_HANDLES) {
        mywin_set_last_error(ERROR_INVALID_HANDLE);
        return FALSE;
    }

    MyWinFileHandle snap;
    memset(&snap, 0, sizeof(snap));
    pthread_mutex_lock(&g_FileApiLock);
    if (g_FileHandles[idx].used) snap = g_FileHandles[idx];
    pthread_mutex_unlock(&g_FileApiLock);

    if (!snap.used || snap.fd < 0) {
        if (errorOut) *errorOut = ERROR_INVALID_HANDLE;
        mywin_set_last_error(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    if (snap.ownerProcessId && snap.ownerProcessId != GetCurrentProcessId()) {
        if (errorOut) *errorOut = ERROR_INVALID_HANDLE;
        mywin_set_last_error(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    if (snap.pipeMsgBuf && snap.pipeMsgOff < snap.pipeMsgLen) {
        if (errorOut) *errorOut = ERROR_NOT_SUPPORTED;
        mywin_set_last_error(ERROR_NOT_SUPPORTED);
        return FALSE;
    }

    DWORD kind = snap.isPipe ? MYWIN_FILEAPI_TRANSFER_KIND_PIPE : MYWIN_FILEAPI_TRANSFER_KIND_FILE;
    DWORD objectKind = snap.isPipe ? MYOS_OBJECT_NAMESPACE_KIND_PIPE : MYOS_OBJECT_NAMESPACE_KIND_FILE;
    ULONGLONG objectId = snap.isPipe ? snap.pipeNamespaceObjectId : snap.fileNamespaceObjectId;
    ULONGLONG grantId = snap.isPipe ? snap.pipeNamespaceGrantId : snap.fileNamespaceGrantId;
    ULONGLONG handleId = snap.isPipe ? snap.pipeNamespaceHandleId : snap.fileNamespaceHandleId;
    char authorityName[MYOS_OBJECT_NAMESPACE_NAME_CHARS];
    memset(authorityName, 0, sizeof(authorityName));
    if (snap.isPipe) {
        if (!mywin_pipe_authority_name_from_win(snap.path, authorityName, sizeof(authorityName))) {
            DWORD err = GetLastError() ? GetLastError() : ERROR_INVALID_HANDLE;
            if (errorOut) *errorOut = err;
            mywin_set_last_error(err);
            return FALSE;
        }
    } else {
        mywin_copy_trunc(authorityName, sizeof(authorityName), snap.fileNamespaceName);
    }
    if (!objectId || !grantId || !handleId || !authorityName[0] || !objectKind) {
        if (errorOut) *errorOut = ERROR_INVALID_HANDLE;
        mywin_set_last_error(ERROR_INVALID_HANDLE);
        return FALSE;
    }

    int copied = fcntl(snap.fd, F_DUPFD_CLOEXEC, 0);
    if (copied < 0) {
        copied = dup(snap.fd);
        if (copied >= 0) (void)fcntl(copied, F_SETFD, FD_CLOEXEC);
    }
    if (copied < 0) {
        DWORD err = mywin_errno_to_winerr(errno);
        if (errorOut) *errorOut = err;
        mywin_set_last_error(err);
        return FALSE;
    }

    DWORD handleFlags = 0u;
    if (snap.inherit) handleFlags |= HANDLE_FLAG_INHERIT;
    if (snap.protectFromClose) handleFlags |= HANDLE_FLAG_PROTECT_FROM_CLOSE;

    memset(payload, 0, sizeof(*payload));
    payload->cb = sizeof(*payload);
    payload->version = MYWIN_FILEAPI_TRANSFER_VERSION;
    payload->kind = kind;
    payload->access = snap.access;
    payload->shareMode = snap.shareMode;
    payload->flags = snap.flags;
    payload->handleFlags = handleFlags;
    payload->sourceProcessId = snap.ownerProcessId ? snap.ownerProcessId : GetCurrentProcessId();
    payload->objectId = objectId;
    payload->sourceGrantId = grantId;
    payload->sourceHandleId = handleId;
    payload->publicHandle = (ULONGLONG)(uintptr_t)source;
    mywin_copy_trunc(payload->authorityName, sizeof(payload->authorityName), authorityName);
    mywin_copy_trunc(payload->path, sizeof(payload->path), snap.path);
    mywin_copy_trunc(payload->pipeSockPath, sizeof(payload->pipeSockPath), snap.pipeSockPath);
    mywin_copy_trunc(payload->pipeBasePath, sizeof(payload->pipeBasePath), snap.pipeBasePath);
    payload->pipeServer = snap.pipeServer ? 1u : 0u;
    payload->pipeListener = snap.pipeListener ? 1u : 0u;
    payload->pipeConnected = snap.pipeConnected ? 1u : 0u;
    payload->pipeTypeMessage = snap.pipeTypeMessage ? 1u : 0u;
    payload->pipeReadModeMessage = snap.pipeReadModeMessage ? 1u : 0u;
    payload->pipeMode = snap.pipeMode;
    payload->pipeDefaultTimeout = snap.pipeDefaultTimeout;
    payload->pipeMaxInstances = snap.pipeMaxInstances;

    *fdOut = copied;
    if (errorOut) *errorOut = ERROR_SUCCESS;
    mywin_set_last_error(ERROR_SUCCESS);
    return TRUE;
}

BOOL mywin_fileapi_transfer_import(const MyWinFileApiTransferPayload* payload,
                                   int fd,
                                   DWORD importFlags,
                                   HANDLE* targetOut,
                                   DWORD* errorOut)
{
    if (targetOut) *targetOut = 0;
    if (errorOut) *errorOut = ERROR_INVALID_HANDLE;
    if (!payload || !targetOut || payload->cb < sizeof(*payload) ||
        payload->version != MYWIN_FILEAPI_TRANSFER_VERSION || fd < 0 ||
        fcntl(fd, F_GETFD) < 0 || !payload->objectId ||
        !memchr(payload->authorityName, 0, sizeof(payload->authorityName)) ||
        !memchr(payload->path, 0, sizeof(payload->path)) ||
        !memchr(payload->pipeSockPath, 0, sizeof(payload->pipeSockPath)) ||
        !memchr(payload->pipeBasePath, 0, sizeof(payload->pipeBasePath))) {
        if (fd >= 0) close(fd);
        if (errorOut) *errorOut = ERROR_INVALID_DATA;
        mywin_set_last_error(ERROR_INVALID_DATA);
        return FALSE;
    }

    BOOL isPipe = payload->kind == MYWIN_FILEAPI_TRANSFER_KIND_PIPE;
    if (!isPipe && payload->kind != MYWIN_FILEAPI_TRANSFER_KIND_FILE) {
        close(fd);
        if (errorOut) *errorOut = ERROR_INVALID_DATA;
        mywin_set_last_error(ERROR_INVALID_DATA);
        return FALSE;
    }
    DWORD objectKind = isPipe ? MYOS_OBJECT_NAMESPACE_KIND_PIPE : MYOS_OBJECT_NAMESPACE_KIND_FILE;
    DWORD dupFlags = MYOS_OBJECT_NAMESPACE_DUPLICATE_FLAG_HANDLE_TRANSFER;
    if ((importFlags & MYWIN_FILEAPI_TRANSFER_IMPORT_INHERITED) ||
        (payload->handleFlags & HANDLE_FLAG_INHERIT))
        dupFlags |= MYOS_OBJECT_NAMESPACE_DUPLICATE_FLAG_INHERITED;

    /* v1026: never let the serialized private payload mint more access than
       the source handle actually owns.  Export/import is a grant transfer, not
       a fresh Open*, so DACLs are not re-run here; instead the broker validates
       the original process public HANDLE + direct HandleId + GrantId tuple and
       checks that payload->access is a subset of that source capability before
       attaching the target ref. */
    DWORD sourceGranted = 0u;
    if (!payload->sourceGrantId || !payload->sourceHandleId || !payload->sourceProcessId ||
        !MyOsObjectNamespaceGrantTransferHandleCheckById(payload->sourceProcessId,
            payload->publicHandle, payload->sourceHandleId, objectKind, payload->objectId,
            payload->sourceGrantId, payload->access, &sourceGranted)) {
        DWORD err = GetLastError() ? GetLastError() : ERROR_ACCESS_DENIED;
        close(fd);
        if (errorOut) *errorOut = err;
        mywin_set_last_error(err);
        return FALSE;
    }

    ULONGLONG objectId = 0u, grantId = 0u;
    if (!MyOsObjectNamespaceDuplicateRefGrantForHost(payload->authorityName,
            objectKind, payload->objectId, payload->access, dupFlags,
            (int)getpid(), &objectId, &grantId)) {
        DWORD err = GetLastError() ? GetLastError() : ERROR_INVALID_HANDLE;
        close(fd);
        if (errorOut) *errorOut = err;
        mywin_set_last_error(err);
        return FALSE;
    }

    BOOL inherit = ((importFlags & MYWIN_FILEAPI_TRANSFER_IMPORT_INHERITED) ||
                    (payload->handleFlags & HANDLE_FLAG_INHERIT)) ? TRUE : FALSE;
    HANDLE preferred = ((importFlags & MYWIN_FILEAPI_TRANSFER_IMPORT_PRESERVE_HANDLE) &&
                        payload->publicHandle) ? (HANDLE)(uintptr_t)payload->publicHandle : 0;
    BOOL replaceForeign = (importFlags & MYWIN_FILEAPI_TRANSFER_IMPORT_REPLACE_FOREIGN_SLOT) ? TRUE : FALSE;
    HANDLE h = mywin_alloc_file_handle_from_fd_at(preferred, replaceForeign, fd,
        payload->access, payload->shareMode, payload->flags, payload->path, inherit);
    if (h == INVALID_HANDLE_VALUE || !h) {
        DWORD err = GetLastError() ? GetLastError() : ERROR_TOO_MANY_OPEN_FILES;
        (void)MyOsObjectNamespaceReleaseGrantById(objectKind, objectId, grantId,
            MYOS_OBJECT_NAMESPACE_REF_KIND_DUPLICATE, payload->access);
        close(fd);
        if (errorOut) *errorOut = err;
        mywin_set_last_error(err);
        return FALSE;
    }

    if (payload->handleFlags & HANDLE_FLAG_PROTECT_FROM_CLOSE)
        (void)SetHandleInformation(h, HANDLE_FLAG_PROTECT_FROM_CLOSE,
            HANDLE_FLAG_PROTECT_FROM_CLOSE);

    int idx = mywin_file_handle_index(h);
    if (idx < 0 || idx >= MYWIN_MAX_FILE_HANDLES) {
        (void)MyOsObjectNamespaceReleaseGrantById(objectKind, objectId, grantId,
            MYOS_OBJECT_NAMESPACE_REF_KIND_DUPLICATE, payload->access);
        (void)mywin_close_fileapi_handle(h);
        if (errorOut) *errorOut = ERROR_INVALID_HANDLE;
        mywin_set_last_error(ERROR_INVALID_HANDLE);
        return FALSE;
    }

    if (isPipe) {
        pthread_mutex_lock(&g_FileApiLock);
        if (g_FileHandles[idx].used) {
            g_FileHandles[idx].isPipe = TRUE;
            g_FileHandles[idx].pipeNamespaceObjectId = objectId;
            g_FileHandles[idx].pipeNamespaceGrantId = grantId;
            g_FileHandles[idx].pipeNamespaceHandleId = 0u;
            g_FileHandles[idx].pipeNamespaceRefKind = MYOS_OBJECT_NAMESPACE_REF_KIND_DUPLICATE;
            g_FileHandles[idx].pipeNamespaceGrantedAccess = payload->access;
            g_FileHandles[idx].pipeServer = payload->pipeServer ? TRUE : FALSE;
            g_FileHandles[idx].pipeListener = payload->pipeListener ? TRUE : FALSE;
            g_FileHandles[idx].pipeConnected = payload->pipeConnected ? TRUE : FALSE;
            g_FileHandles[idx].pipeTypeMessage = payload->pipeTypeMessage ? TRUE : FALSE;
            g_FileHandles[idx].pipeReadModeMessage = payload->pipeReadModeMessage ? TRUE : FALSE;
            g_FileHandles[idx].pipeMode = payload->pipeMode;
            g_FileHandles[idx].pipeDefaultTimeout = payload->pipeDefaultTimeout;
            g_FileHandles[idx].pipeMaxInstances = payload->pipeMaxInstances;
            mywin_copy_trunc(g_FileHandles[idx].pipeSockPath, sizeof(g_FileHandles[idx].pipeSockPath), payload->pipeSockPath);
            mywin_copy_trunc(g_FileHandles[idx].pipeBasePath, sizeof(g_FileHandles[idx].pipeBasePath), payload->pipeBasePath);
        }
        pthread_mutex_unlock(&g_FileApiLock);
        if (!mywin_pipe_authority_bind_handle(h,
                MYOS_OBJECT_NAMESPACE_HANDLE_BIND_FLAG_TRANSFER |
                ((dupFlags & MYOS_OBJECT_NAMESPACE_DUPLICATE_FLAG_INHERITED) ?
                 MYOS_OBJECT_NAMESPACE_HANDLE_BIND_FLAG_INHERITED : 0u))) {
            DWORD err = GetLastError() ? GetLastError() : ERROR_INVALID_HANDLE;
            (void)mywin_close_fileapi_handle(h);
            if (errorOut) *errorOut = err;
            mywin_set_last_error(err);
            return FALSE;
        }
    } else {
        ULONGLONG handleId = 0u;
        if (!MyOsObjectNamespaceHandleBindEx(GetCurrentProcessId(), (DWORD)getpid(), 0u,
                (ULONGLONG)(uintptr_t)h, MYOS_OBJECT_NAMESPACE_KIND_FILE,
                objectId, grantId, MYOS_OBJECT_NAMESPACE_REF_KIND_DUPLICATE,
                payload->access,
                MYOS_OBJECT_NAMESPACE_HANDLE_BIND_FLAG_CANONICAL |
                MYOS_OBJECT_NAMESPACE_HANDLE_BIND_FLAG_TRANSFER |
                ((dupFlags & MYOS_OBJECT_NAMESPACE_DUPLICATE_FLAG_INHERITED) ?
                 MYOS_OBJECT_NAMESPACE_HANDLE_BIND_FLAG_INHERITED : 0u),
                &handleId)) {
            DWORD err = GetLastError() ? GetLastError() : ERROR_INVALID_HANDLE;
            (void)MyOsObjectNamespaceReleaseGrantById(MYOS_OBJECT_NAMESPACE_KIND_FILE,
                objectId, grantId, MYOS_OBJECT_NAMESPACE_REF_KIND_DUPLICATE, payload->access);
            (void)mywin_close_fileapi_handle(h);
            if (errorOut) *errorOut = err;
            mywin_set_last_error(err);
            return FALSE;
        }
        pthread_mutex_lock(&g_FileApiLock);
        if (g_FileHandles[idx].used && !g_FileHandles[idx].isPipe) {
            g_FileHandles[idx].fileNamespaceObjectId = objectId;
            g_FileHandles[idx].fileNamespaceGrantId = grantId;
            g_FileHandles[idx].fileNamespaceHandleId = handleId;
            g_FileHandles[idx].fileNamespaceRefKind = MYOS_OBJECT_NAMESPACE_REF_KIND_DUPLICATE;
            g_FileHandles[idx].fileNamespaceGrantedAccess = payload->access;
            mywin_copy_trunc(g_FileHandles[idx].fileNamespaceName,
                sizeof(g_FileHandles[idx].fileNamespaceName), payload->authorityName);
        }
        pthread_mutex_unlock(&g_FileApiLock);
    }

    *targetOut = h;
    if (errorOut) *errorOut = ERROR_SUCCESS;
    mywin_set_last_error(ERROR_SUCCESS);
    return TRUE;
}



BOOL mywin_fileapi_inherit_prepare(MyWinFileApiInheritManifest* manifest,
                                   int* fdsOut, DWORD maxFds,
                                   DWORD* countOut, DWORD* errorOut)
{
    if (countOut) *countOut = 0u;
    if (errorOut) *errorOut = ERROR_INVALID_PARAMETER;
    if (!manifest || !fdsOut || maxFds == 0u) {
        mywin_set_last_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    HANDLE handles[MYWIN_FILEAPI_INHERIT_MAX];
    DWORD n = 0u;
    pthread_mutex_lock(&g_FileApiLock);
    for (DWORD i = 0; i < MYWIN_MAX_FILE_HANDLES; ++i) {
        if (!g_FileHandles[i].used || !g_FileHandles[i].inherit) continue;
        if (g_FileHandles[i].ownerProcessId &&
            g_FileHandles[i].ownerProcessId != GetCurrentProcessId()) continue;
        if (n >= MYWIN_FILEAPI_INHERIT_MAX || n >= maxFds) {
            pthread_mutex_unlock(&g_FileApiLock);
            if (errorOut) *errorOut = ERROR_NOT_ENOUGH_MEMORY;
            mywin_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
            return FALSE;
        }
        handles[n++] = mywin_make_file_handle((int)i);
    }
    pthread_mutex_unlock(&g_FileApiLock);

    memset(manifest, 0, sizeof(*manifest));
    manifest->cb = sizeof(*manifest);
    manifest->version = MYWIN_FILEAPI_TRANSFER_VERSION;
    manifest->count = 0u;
    for (DWORD i = 0; i < maxFds; ++i) fdsOut[i] = -1;

    for (DWORD i = 0; i < n; ++i) {
        DWORD err = ERROR_SUCCESS;
        int fd = -1;
        if (!mywin_fileapi_transfer_export(handles[i], &manifest->entries[i], &fd, &err)) {
            for (DWORD j = 0; j < i; ++j) if (fdsOut[j] >= 0) { close(fdsOut[j]); fdsOut[j] = -1; }
            memset(manifest, 0, sizeof(*manifest));
            if (errorOut) *errorOut = err ? err : ERROR_INVALID_HANDLE;
            mywin_set_last_error(err ? err : ERROR_INVALID_HANDLE);
            return FALSE;
        }
        manifest->entries[i].publicHandle = (ULONGLONG)(uintptr_t)handles[i];
        fdsOut[i] = fd;
        manifest->count++;
    }

    if (countOut) *countOut = manifest->count;
    if (errorOut) *errorOut = ERROR_SUCCESS;
    mywin_set_last_error(ERROR_SUCCESS);
    return TRUE;
}



BOOL mywin_fileapi_inherit_set_fds_cloexec(int* fds, DWORD fdCount,
                                          BOOL closeOnExec, DWORD* errorOut)
{
    if (errorOut) *errorOut = ERROR_INVALID_PARAMETER;
    if (fdCount > MYWIN_FILEAPI_INHERIT_MAX || (fdCount && !fds)) {
        mywin_set_last_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    for (DWORD i = 0; i < fdCount; ++i) {
        if (fds[i] < 0) {
            if (errorOut) *errorOut = ERROR_INVALID_HANDLE;
            mywin_set_last_error(ERROR_INVALID_HANDLE);
            return FALSE;
        }
        int flags = fcntl(fds[i], F_GETFD);
        if (flags < 0) {
            DWORD err = mywin_errno_to_winerr(errno);
            if (errorOut) *errorOut = err ? err : ERROR_INVALID_HANDLE;
            mywin_set_last_error(err ? err : ERROR_INVALID_HANDLE);
            return FALSE;
        }
        int next = closeOnExec ? (flags | FD_CLOEXEC) : (flags & ~FD_CLOEXEC);
        if (next != flags && fcntl(fds[i], F_SETFD, next) < 0) {
            DWORD err = mywin_errno_to_winerr(errno);
            if (errorOut) *errorOut = err ? err : ERROR_INVALID_HANDLE;
            mywin_set_last_error(err ? err : ERROR_INVALID_HANDLE);
            return FALSE;
        }
    }
    if (errorOut) *errorOut = ERROR_SUCCESS;
    mywin_set_last_error(ERROR_SUCCESS);
    return TRUE;
}

BOOL mywin_fileapi_inherit_fds_to_text(const int* fds, DWORD fdCount,
                                       LPSTR out, DWORD outChars,
                                       DWORD* errorOut)
{
    if (errorOut) *errorOut = ERROR_INVALID_PARAMETER;
    if (!out || outChars == 0u || fdCount > MYWIN_FILEAPI_INHERIT_MAX ||
        (fdCount && !fds)) {
        mywin_set_last_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    out[0] = 0;
    int wrote = snprintf(out, (size_t)outChars, "%s%lu:",
                         MYWIN_FILEAPI_INHERIT_FD_TEXT_PREFIX,
                         (unsigned long)fdCount);
    if (wrote < 0 || (DWORD)wrote >= outChars) {
        if (errorOut) *errorOut = ERROR_INSUFFICIENT_BUFFER;
        mywin_set_last_error(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    size_t used = (size_t)wrote;
    for (DWORD i = 0; i < fdCount; ++i) {
        if (fds[i] < 0 || fcntl(fds[i], F_GETFD) < 0) {
            if (errorOut) *errorOut = ERROR_INVALID_HANDLE;
            mywin_set_last_error(ERROR_INVALID_HANDLE);
            return FALSE;
        }
        wrote = snprintf(out + used, (size_t)outChars - used, "%s%d",
                         i ? "," : "", fds[i]);
        if (wrote < 0 || (size_t)wrote >= (size_t)outChars - used) {
            if (errorOut) *errorOut = ERROR_INSUFFICIENT_BUFFER;
            mywin_set_last_error(ERROR_INSUFFICIENT_BUFFER);
            return FALSE;
        }
        used += (size_t)wrote;
    }
    if (errorOut) *errorOut = ERROR_SUCCESS;
    mywin_set_last_error(ERROR_SUCCESS);
    return TRUE;
}

BOOL mywin_fileapi_inherit_fds_from_text(LPCSTR text, int* fdsOut,
                                         DWORD maxFds, DWORD* countOut,
                                         DWORD* errorOut)
{
    if (countOut) *countOut = 0u;
    if (errorOut) *errorOut = ERROR_INVALID_PARAMETER;
    if (!text || !fdsOut || maxFds == 0u || maxFds > MYWIN_FILEAPI_INHERIT_MAX) {
        mywin_set_last_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    for (DWORD i = 0; i < maxFds; ++i) fdsOut[i] = -1;

    const char* prefix = MYWIN_FILEAPI_INHERIT_FD_TEXT_PREFIX;
    size_t prefixLen = strlen(prefix);
    if (strncmp(text, prefix, prefixLen) != 0) {
        mywin_set_last_error(ERROR_INVALID_DATA);
        if (errorOut) *errorOut = ERROR_INVALID_DATA;
        return FALSE;
    }
    const char* p = text + prefixLen;
    if (!isdigit((unsigned char)*p)) {
        mywin_set_last_error(ERROR_INVALID_DATA);
        if (errorOut) *errorOut = ERROR_INVALID_DATA;
        return FALSE;
    }
    unsigned long declared = 0u;
    while (isdigit((unsigned char)*p)) {
        unsigned long digit = (unsigned long)(*p - '0');
        if (declared > 1000000ul) {
            mywin_set_last_error(ERROR_INVALID_DATA);
            if (errorOut) *errorOut = ERROR_INVALID_DATA;
            return FALSE;
        }
        declared = declared * 10ul + digit;
        ++p;
    }
    if (*p != ':' || declared > MYWIN_FILEAPI_INHERIT_MAX || declared > maxFds) {
        mywin_set_last_error(ERROR_INVALID_DATA);
        if (errorOut) *errorOut = ERROR_INVALID_DATA;
        return FALSE;
    }
    ++p;

    for (DWORD i = 0; i < (DWORD)declared; ++i) {
        if (!isdigit((unsigned char)*p)) {
            mywin_set_last_error(ERROR_INVALID_DATA);
            if (errorOut) *errorOut = ERROR_INVALID_DATA;
            return FALSE;
        }
        unsigned long fd = 0u;
        while (isdigit((unsigned char)*p)) {
            unsigned long digit = (unsigned long)(*p - '0');
            if (fd > 0x7ffffffful) {
                mywin_set_last_error(ERROR_INVALID_DATA);
                if (errorOut) *errorOut = ERROR_INVALID_DATA;
                return FALSE;
            }
            fd = fd * 10ul + digit;
            ++p;
        }
        if (fcntl((int)fd, F_GETFD) < 0) {
            DWORD err = mywin_errno_to_winerr(errno);
            if (errorOut) *errorOut = err ? err : ERROR_INVALID_HANDLE;
            mywin_set_last_error(err ? err : ERROR_INVALID_HANDLE);
            return FALSE;
        }
        fdsOut[i] = (int)fd;
        if (i + 1u < (DWORD)declared) {
            if (*p != ',') {
                mywin_set_last_error(ERROR_INVALID_DATA);
                if (errorOut) *errorOut = ERROR_INVALID_DATA;
                return FALSE;
            }
            ++p;
        }
    }
    if (*p) {
        mywin_set_last_error(ERROR_INVALID_DATA);
        if (errorOut) *errorOut = ERROR_INVALID_DATA;
        return FALSE;
    }
    if (countOut) *countOut = (DWORD)declared;
    if (errorOut) *errorOut = ERROR_SUCCESS;
    mywin_set_last_error(ERROR_SUCCESS);
    return TRUE;
}


static int mywin_fileapi_hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static BOOL mywin_fileapi_appendf(char* out, DWORD outChars, size_t* used,
                                  const char* fmt, ...)
{
    if (!out || !used || *used >= outChars) return FALSE;
    va_list ap;
    va_start(ap, fmt);
    int wrote = vsnprintf(out + *used, (size_t)outChars - *used, fmt, ap);
    va_end(ap);
    if (wrote < 0 || (size_t)wrote >= (size_t)outChars - *used) return FALSE;
    *used += (size_t)wrote;
    return TRUE;
}

static BOOL mywin_fileapi_append_hex_string(char* out, DWORD outChars,
                                            size_t* used,
                                            const char* src, DWORD srcChars)
{
    static const char kHex[] = "0123456789abcdef";
    if (!out || !used || !src || srcChars == 0u) return FALSE;
    size_t n = strnlen(src, srcChars);
    if (n >= srcChars) return FALSE;
    if (*used + (n * 2u) + 1u >= outChars) return FALSE;
    for (size_t i = 0; i < n; ++i) {
        unsigned char b = (unsigned char)src[i];
        out[(*used)++] = kHex[(b >> 4) & 0xfu];
        out[(*used)++] = kHex[b & 0xfu];
    }
    out[*used] = 0;
    return TRUE;
}

static BOOL mywin_fileapi_parse_u64_field(const char** cursor,
                                          char delimiter,
                                          ULONGLONG* valueOut)
{
    if (valueOut) *valueOut = 0u;
    if (!cursor || !*cursor || !valueOut) return FALSE;
    const char* p = *cursor;
    if (!isxdigit((unsigned char)*p)) return FALSE;
    ULONGLONG value = 0u;
    while (isxdigit((unsigned char)*p)) {
        int nibble = mywin_fileapi_hex_nibble(*p);
        if (nibble < 0) return FALSE;
        if (value > (0xffffffffffffffffull >> 4)) return FALSE;
        value = (value << 4) | (ULONGLONG)nibble;
        ++p;
    }
    if (*p != delimiter) return FALSE;
    *cursor = p + 1;
    *valueOut = value;
    return TRUE;
}

static BOOL mywin_fileapi_parse_hex_string_field(const char** cursor,
                                                 char delimiter,
                                                 char* dst, DWORD dstChars)
{
    if (!cursor || !*cursor || !dst || dstChars == 0u) return FALSE;
    const char* p = *cursor;
    DWORD used = 0u;
    while (*p && *p != delimiter) {
        int hi = mywin_fileapi_hex_nibble(p[0]);
        int lo = mywin_fileapi_hex_nibble(p[1]);
        if (hi < 0 || lo < 0) return FALSE;
        if (used + 1u >= dstChars) return FALSE;
        dst[used++] = (char)((hi << 4) | lo);
        p += 2;
    }
    if (*p != delimiter) return FALSE;
    dst[used] = 0;
    *cursor = p + 1;
    return TRUE;
}


BOOL mywin_fileapi_inherit_manifest_to_text(const MyWinFileApiInheritManifest* manifest,
                                            LPSTR out, DWORD outChars,
                                            DWORD* errorOut)
{
    if (errorOut) *errorOut = ERROR_INVALID_PARAMETER;
    if (!manifest || !out || outChars == 0u || manifest->cb < sizeof(*manifest) ||
        manifest->version != MYWIN_FILEAPI_TRANSFER_VERSION ||
        manifest->count > MYWIN_FILEAPI_INHERIT_MAX) {
        mywin_set_last_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    out[0] = 0;
    size_t used = 0u;
    if (!mywin_fileapi_appendf(out, outChars, &used, "%s%lx|%lx|%lx|%lx;",
            MYWIN_FILEAPI_INHERIT_MANIFEST_TEXT_PREFIX,
            (unsigned long)manifest->cb,
            (unsigned long)manifest->version,
            (unsigned long)manifest->count,
            (unsigned long)manifest->flags)) {
        if (errorOut) *errorOut = ERROR_INSUFFICIENT_BUFFER;
        mywin_set_last_error(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }

    for (DWORD i = 0; i < manifest->count; ++i) {
        const MyWinFileApiTransferPayload* e = &manifest->entries[i];
        if (e->cb < sizeof(*e) || e->version != MYWIN_FILEAPI_TRANSFER_VERSION ||
            !memchr(e->authorityName, 0, sizeof(e->authorityName)) ||
            !memchr(e->path, 0, sizeof(e->path)) ||
            !memchr(e->pipeSockPath, 0, sizeof(e->pipeSockPath)) ||
            !memchr(e->pipeBasePath, 0, sizeof(e->pipeBasePath))) {
            if (errorOut) *errorOut = ERROR_INVALID_DATA;
            mywin_set_last_error(ERROR_INVALID_DATA);
            return FALSE;
        }
        if (!mywin_fileapi_appendf(out, outChars, &used,
                "E|%lx|%lx|%lx|%lx|%lx|%lx|%lx|%lx|%llx|%llx|%llx|%llx|%lx|%lx|%lx|%lx|%lx|%lx|%lx|%lx|",
                (unsigned long)e->cb,
                (unsigned long)e->version,
                (unsigned long)e->kind,
                (unsigned long)e->access,
                (unsigned long)e->shareMode,
                (unsigned long)e->flags,
                (unsigned long)e->handleFlags,
                (unsigned long)e->sourceProcessId,
                (unsigned long long)e->objectId,
                (unsigned long long)e->sourceGrantId,
                (unsigned long long)e->sourceHandleId,
                (unsigned long long)e->publicHandle,
                (unsigned long)e->pipeServer,
                (unsigned long)e->pipeListener,
                (unsigned long)e->pipeConnected,
                (unsigned long)e->pipeTypeMessage,
                (unsigned long)e->pipeReadModeMessage,
                (unsigned long)e->pipeMode,
                (unsigned long)e->pipeDefaultTimeout,
                (unsigned long)e->pipeMaxInstances) ||
            !mywin_fileapi_append_hex_string(out, outChars, &used,
                e->authorityName, sizeof(e->authorityName)) ||
            !mywin_fileapi_appendf(out, outChars, &used, "|") ||
            !mywin_fileapi_append_hex_string(out, outChars, &used,
                e->path, sizeof(e->path)) ||
            !mywin_fileapi_appendf(out, outChars, &used, "|") ||
            !mywin_fileapi_append_hex_string(out, outChars, &used,
                e->pipeSockPath, sizeof(e->pipeSockPath)) ||
            !mywin_fileapi_appendf(out, outChars, &used, "|") ||
            !mywin_fileapi_append_hex_string(out, outChars, &used,
                e->pipeBasePath, sizeof(e->pipeBasePath)) ||
            !mywin_fileapi_appendf(out, outChars, &used, ";")) {
            if (errorOut) *errorOut = ERROR_INSUFFICIENT_BUFFER;
            mywin_set_last_error(ERROR_INSUFFICIENT_BUFFER);
            return FALSE;
        }
    }
    if (errorOut) *errorOut = ERROR_SUCCESS;
    mywin_set_last_error(ERROR_SUCCESS);
    return TRUE;
}

BOOL mywin_fileapi_inherit_manifest_from_text(LPCSTR text,
                                              MyWinFileApiInheritManifest* manifestOut,
                                              DWORD* errorOut)
{
    if (errorOut) *errorOut = ERROR_INVALID_PARAMETER;
    if (!text || !manifestOut) {
        mywin_set_last_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    memset(manifestOut, 0, sizeof(*manifestOut));
    const char* prefix = MYWIN_FILEAPI_INHERIT_MANIFEST_TEXT_PREFIX;
    size_t prefixLen = strlen(prefix);
    if (strncmp(text, prefix, prefixLen) != 0) {
        if (errorOut) *errorOut = ERROR_INVALID_DATA;
        mywin_set_last_error(ERROR_INVALID_DATA);
        return FALSE;
    }
    const char* p = text + prefixLen;
    ULONGLONG cb = 0u, version = 0u, count = 0u, flags = 0u;
    if (!mywin_fileapi_parse_u64_field(&p, '|', &cb) ||
        !mywin_fileapi_parse_u64_field(&p, '|', &version) ||
        !mywin_fileapi_parse_u64_field(&p, '|', &count) ||
        !mywin_fileapi_parse_u64_field(&p, ';', &flags) ||
        cb < sizeof(*manifestOut) || version != MYWIN_FILEAPI_TRANSFER_VERSION ||
        count > MYWIN_FILEAPI_INHERIT_MAX || flags > 0xffffffffull) {
        if (errorOut) *errorOut = ERROR_INVALID_DATA;
        mywin_set_last_error(ERROR_INVALID_DATA);
        return FALSE;
    }
    manifestOut->cb = (DWORD)cb;
    manifestOut->version = (DWORD)version;
    manifestOut->count = (DWORD)count;
    manifestOut->flags = (DWORD)flags;

    for (DWORD i = 0; i < manifestOut->count; ++i) {
        if (p[0] != 'E' || p[1] != '|') {
            if (errorOut) *errorOut = ERROR_INVALID_DATA;
            mywin_set_last_error(ERROR_INVALID_DATA);
            return FALSE;
        }
        p += 2;
        MyWinFileApiTransferPayload* e = &manifestOut->entries[i];
        ULONGLONG values[20];
        memset(values, 0, sizeof(values));
        for (DWORD j = 0; j < 20u; ++j) {
            if (!mywin_fileapi_parse_u64_field(&p, '|', &values[j])) {
                if (errorOut) *errorOut = ERROR_INVALID_DATA;
                mywin_set_last_error(ERROR_INVALID_DATA);
                return FALSE;
            }
        }
        if (values[0] < sizeof(*e) || values[1] != MYWIN_FILEAPI_TRANSFER_VERSION ||
            values[2] > 0xffffffffull || values[3] > 0xffffffffull ||
            values[4] > 0xffffffffull || values[5] > 0xffffffffull ||
            values[6] > 0xffffffffull || values[7] > 0xffffffffull ||
            values[12] > 0xffffffffull || values[13] > 0xffffffffull ||
            values[14] > 0xffffffffull || values[15] > 0xffffffffull ||
            values[16] > 0xffffffffull || values[17] > 0xffffffffull ||
            values[18] > 0xffffffffull || values[19] > 0xffffffffull) {
            if (errorOut) *errorOut = ERROR_INVALID_DATA;
            mywin_set_last_error(ERROR_INVALID_DATA);
            return FALSE;
        }
        e->cb = (DWORD)values[0];
        e->version = (DWORD)values[1];
        e->kind = (DWORD)values[2];
        e->access = (DWORD)values[3];
        e->shareMode = (DWORD)values[4];
        e->flags = (DWORD)values[5];
        e->handleFlags = (DWORD)values[6];
        e->sourceProcessId = (DWORD)values[7];
        e->objectId = values[8];
        e->sourceGrantId = values[9];
        e->sourceHandleId = values[10];
        e->publicHandle = values[11];
        e->pipeServer = (DWORD)values[12];
        e->pipeListener = (DWORD)values[13];
        e->pipeConnected = (DWORD)values[14];
        e->pipeTypeMessage = (DWORD)values[15];
        e->pipeReadModeMessage = (DWORD)values[16];
        e->pipeMode = (DWORD)values[17];
        e->pipeDefaultTimeout = (DWORD)values[18];
        e->pipeMaxInstances = (DWORD)values[19];
        if (!mywin_fileapi_parse_hex_string_field(&p, '|', e->authorityName, sizeof(e->authorityName)) ||
            !mywin_fileapi_parse_hex_string_field(&p, '|', e->path, sizeof(e->path)) ||
            !mywin_fileapi_parse_hex_string_field(&p, '|', e->pipeSockPath, sizeof(e->pipeSockPath)) ||
            !mywin_fileapi_parse_hex_string_field(&p, ';', e->pipeBasePath, sizeof(e->pipeBasePath)) ||
            e->cb < sizeof(*e) || e->version != MYWIN_FILEAPI_TRANSFER_VERSION ||
            !e->objectId || !e->sourceGrantId || !e->sourceHandleId ||
            !e->sourceProcessId || !e->publicHandle || !e->authorityName[0]) {
            if (errorOut) *errorOut = ERROR_INVALID_DATA;
            mywin_set_last_error(ERROR_INVALID_DATA);
            return FALSE;
        }
    }
    if (*p) {
        if (errorOut) *errorOut = ERROR_INVALID_DATA;
        mywin_set_last_error(ERROR_INVALID_DATA);
        return FALSE;
    }
    if (errorOut) *errorOut = ERROR_SUCCESS;
    mywin_set_last_error(ERROR_SUCCESS);
    return TRUE;
}

BOOL mywin_fileapi_inherit_import(const MyWinFileApiInheritManifest* manifest,
                                  int* fds, DWORD fdCount,
                                  DWORD* importedOut, DWORD* errorOut)
{
    if (importedOut) *importedOut = 0u;
    if (errorOut) *errorOut = ERROR_INVALID_PARAMETER;
    if (!manifest || !fds || manifest->cb < sizeof(*manifest) ||
        manifest->version != MYWIN_FILEAPI_TRANSFER_VERSION ||
        manifest->count > MYWIN_FILEAPI_INHERIT_MAX ||
        manifest->count > fdCount) {
        mywin_set_last_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    HANDLE imported[MYWIN_FILEAPI_INHERIT_MAX];
    memset(imported, 0, sizeof(imported));
    DWORD done = 0u;
    for (DWORD i = 0; i < manifest->count; ++i) {
        DWORD err = ERROR_SUCCESS;
        HANDLE h = 0;
        DWORD flags = MYWIN_FILEAPI_TRANSFER_IMPORT_INHERITED |
                      MYWIN_FILEAPI_TRANSFER_IMPORT_PRESERVE_HANDLE |
                      MYWIN_FILEAPI_TRANSFER_IMPORT_REPLACE_FOREIGN_SLOT;
        if (!mywin_fileapi_transfer_import(&manifest->entries[i], fds[i], flags, &h, &err) ||
            h != (HANDLE)(uintptr_t)manifest->entries[i].publicHandle) {
            if (h && h != INVALID_HANDLE_VALUE) (void)mywin_close_fileapi_handle(h);
            for (DWORD j = 0; j < done; ++j)
                if (imported[j]) (void)mywin_close_fileapi_handle(imported[j]);
            for (DWORD j = i + 1u; j < manifest->count && j < fdCount; ++j)
                if (fds[j] >= 0) { close(fds[j]); fds[j] = -1; }
            if (errorOut) *errorOut = err ? err : ERROR_INVALID_HANDLE;
            mywin_set_last_error(err ? err : ERROR_INVALID_HANDLE);
            return FALSE;
        }
        fds[i] = -1;
        imported[done++] = h;
    }

    if (importedOut) *importedOut = done;
    if (errorOut) *errorOut = ERROR_SUCCESS;
    mywin_set_last_error(ERROR_SUCCESS);
    return TRUE;
}



/* v1021: canonical FileAPI named-pipe handles are now first-class broker
 * HandleRecords.  Earlier pipe work attached Object/Grant lifetime to the
 * shared Object Namespace Authority, but the concrete public HANDLE value in
 * kernel32_file.c was still only a local slot.  Bind it here so use-time checks
 * validate process + public HANDLE + GrantId before touching the AF_UNIX
 * payload. */
static BOOL mywin_pipe_authority_bind_handle_for_pid(HANDLE hPipe, DWORD targetProcessId, DWORD extraFlags)
{
    if (!targetProcessId) targetProcessId = GetCurrentProcessId();
    int idx = mywin_file_handle_index(hPipe);
    if (idx < 0 || idx >= MYWIN_MAX_FILE_HANDLES) {
        mywin_set_last_error(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    ULONGLONG objectId = 0u, grantId = 0u;
    DWORD refKind = MYOS_OBJECT_NAMESPACE_REF_KIND_ANY;
    DWORD granted = 0u;
    pthread_mutex_lock(&g_FileApiLock);
    if (g_FileHandles[idx].used && g_FileHandles[idx].isPipe) {
        objectId = g_FileHandles[idx].pipeNamespaceObjectId;
        grantId = g_FileHandles[idx].pipeNamespaceGrantId;
        refKind = g_FileHandles[idx].pipeNamespaceRefKind;
        granted = g_FileHandles[idx].pipeNamespaceGrantedAccess;
    }
    pthread_mutex_unlock(&g_FileApiLock);
    if (!objectId || !grantId) return TRUE;

    DWORD flags = MYOS_OBJECT_NAMESPACE_HANDLE_BIND_FLAG_CANONICAL | extraFlags;
    if (refKind == MYOS_OBJECT_NAMESPACE_REF_KIND_DUPLICATE)
        flags |= MYOS_OBJECT_NAMESPACE_HANDLE_BIND_FLAG_TRANSFER;
    ULONGLONG handleId = 0u;
    if (!MyOsObjectNamespaceHandleBindEx(targetProcessId, (DWORD)getpid(), 0u,
            (ULONGLONG)(uintptr_t)hPipe, MYOS_OBJECT_NAMESPACE_KIND_PIPE,
            objectId, grantId, refKind ? refKind : MYOS_OBJECT_NAMESPACE_REF_KIND_ANY,
            granted, flags, &handleId))
        return FALSE;

    pthread_mutex_lock(&g_FileApiLock);
    if (idx >= 0 && idx < MYWIN_MAX_FILE_HANDLES && g_FileHandles[idx].used &&
        g_FileHandles[idx].isPipe &&
        g_FileHandles[idx].pipeNamespaceObjectId == objectId &&
        g_FileHandles[idx].pipeNamespaceGrantId == grantId)
        g_FileHandles[idx].pipeNamespaceHandleId = handleId;
    pthread_mutex_unlock(&g_FileApiLock);
    return TRUE;
}

static BOOL mywin_pipe_authority_bind_handle(HANDLE hPipe, DWORD extraFlags)
{
    return mywin_pipe_authority_bind_handle_for_pid(hPipe, GetCurrentProcessId(), extraFlags);
}

static void mywin_pipe_authority_unbind_handle(HANDLE hPipe,
                                                ULONGLONG objectId,
                                                ULONGLONG grantId,
                                                ULONGLONG handleId)
{
    if (!objectId || !grantId) return;
    if (handleId) {
        if (MyOsObjectNamespaceHandleUnbindById(GetCurrentProcessId(),
                (ULONGLONG)(uintptr_t)hPipe, handleId, grantId,
                MYOS_OBJECT_NAMESPACE_WAKE_REASON_NONE))
            return;
    }
    (void)MyOsObjectNamespaceHandleUnbind(GetCurrentProcessId(),
        (ULONGLONG)(uintptr_t)hPipe, grantId,
        MYOS_OBJECT_NAMESPACE_WAKE_REASON_NONE);
}

static DWORD mywin_pipe_authority_access_check(HANDLE hPipe, DWORD desiredAccess)
{
    int idx = mywin_file_handle_index(hPipe);
    if (idx < 0 || idx >= MYWIN_MAX_FILE_HANDLES) return ERROR_INVALID_HANDLE;
    ULONGLONG objectId = 0u, grantId = 0u, handleId = 0u;
    DWORD ownerProcessId = 0u;
    pthread_mutex_lock(&g_FileApiLock);
    BOOL okEntry = (g_FileHandles[idx].used && g_FileHandles[idx].isPipe) ? TRUE : FALSE;
    if (okEntry) {
        objectId = g_FileHandles[idx].pipeNamespaceObjectId;
        grantId = g_FileHandles[idx].pipeNamespaceGrantId;
        handleId = g_FileHandles[idx].pipeNamespaceHandleId;
        ownerProcessId = g_FileHandles[idx].ownerProcessId;
    }
    pthread_mutex_unlock(&g_FileApiLock);
    if (!okEntry) return ERROR_INVALID_HANDLE;
    if (ownerProcessId && ownerProcessId != GetCurrentProcessId()) return ERROR_INVALID_HANDLE;
    if (!objectId || !grantId) return ERROR_SUCCESS;

    DWORD granted = 0u;
    BOOL ok = FALSE;
    if (handleId)
        ok = MyOsObjectNamespaceHandleAccessCheckById(GetCurrentProcessId(),
            (ULONGLONG)(uintptr_t)hPipe, handleId,
            MYOS_OBJECT_NAMESPACE_KIND_PIPE, objectId, grantId,
            desiredAccess, &granted);
    else
        ok = MyOsObjectNamespaceHandleAccessCheck(GetCurrentProcessId(),
            (ULONGLONG)(uintptr_t)hPipe,
            MYOS_OBJECT_NAMESPACE_KIND_PIPE, objectId, grantId,
            desiredAccess, &granted);
    if (!ok) {
        DWORD err = GetLastError();
        return err ? err : ERROR_INVALID_HANDLE;
    }
    (void)granted;
    return ERROR_SUCCESS;
}

static BOOL mywin_pipe_socket_path(LPCSTR name, char* out, size_t cb)
{
    const char* tail = NULL;
    if (!mywin_pipe_name_tail(name, &tail) || !out || cb == 0) { mywin_set_last_error(ERROR_INVALID_PARAMETER); return FALSE; }
    char clean[48]; size_t j = 0;
    for (size_t i = 0; tail[i] && j + 1 < sizeof(clean); ++i) {
        unsigned char c = (unsigned char)tail[i];
        clean[j++] = (char)((isalnum(c) || c == '_' || c == '-' || c == '.') ? tolower(c) : '_');
    }
    clean[j] = 0;
    if (!clean[0]) mywin_copy_trunc(clean, sizeof(clean), "pipe");
    snprintf(out, cb, "/tmp/myos_np_%u_%08x_%s", (unsigned)getuid(), mywin_hash_name_ci(tail), clean);
    return TRUE;
}


static void mywin_pipe_meta_path(const char* sockPath, char* out, size_t cb)
{
    if (!out || cb == 0) return;
    const char* src = sockPath ? sockPath : "";
    size_t reserve = (cb > 6u) ? cb - 6u : 0u;
    size_t n = strnlen(src, reserve);
    memcpy(out, src, n);
    if (n + 6u <= cb) memcpy(out + n, ".meta", 6u);
    else out[cb - 1u] = '\0';
}


#define MYWIN_PIPE_STATE_UNKNOWN   0u
#define MYWIN_PIPE_STATE_LISTENING 1u
#define MYWIN_PIPE_STATE_CONNECTED 2u

static void mywin_pipe_state_path(const char* sockPath, char* out, size_t cb)
{
    if (!out || cb == 0) return;
    const char* src = sockPath ? sockPath : "";
    size_t reserve = (cb > 7u) ? cb - 7u : 0u;
    size_t n = strnlen(src, reserve);
    memcpy(out, src, n);
    if (n + 7u <= cb) memcpy(out + n, ".state", 7u);
    else out[cb - 1u] = '\0';
}

static void mywin_pipe_write_state(const char* sockPath, DWORD state)
{
    if (!sockPath || !sockPath[0]) return;
    char path[PATH_MAX]; mywin_pipe_state_path(sockPath, path, sizeof(path));
    FILE* f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "state=%lu\n", (unsigned long)state);
    fclose(f);
}

static DWORD mywin_pipe_read_state(const char* sockPath)
{
    if (!sockPath || !sockPath[0]) return MYWIN_PIPE_STATE_UNKNOWN;
    char path[PATH_MAX]; mywin_pipe_state_path(sockPath, path, sizeof(path));
    FILE* f = fopen(path, "r");
    if (!f) return MYWIN_PIPE_STATE_UNKNOWN;
    unsigned v = 0;
    char line[64];
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "state=%u", &v) == 1) break;
    }
    fclose(f);
    return (v == MYWIN_PIPE_STATE_LISTENING || v == MYWIN_PIPE_STATE_CONNECTED)
        ? (DWORD)v : MYWIN_PIPE_STATE_UNKNOWN;
}

static void mywin_pipe_unlink_state(const char* sockPath)
{
    if (!sockPath || !sockPath[0]) return;
    char path[PATH_MAX]; mywin_pipe_state_path(sockPath, path, sizeof(path));
    unlink(path);
}

static void mywin_pipe_write_meta(const char* sockPath, DWORD mode, DWORD maxInstances, DWORD timeout)
{
    char meta[PATH_MAX]; mywin_pipe_meta_path(sockPath, meta, sizeof(meta));
    FILE* f = fopen(meta, "w");
    if (!f) return;
    fprintf(f, "mode=%u\nmax=%u\ntimeout=%u\n", (unsigned)mode, (unsigned)maxInstances, (unsigned)timeout);
    fclose(f);
}

static void mywin_pipe_read_meta(const char* sockPath, DWORD* mode, DWORD* maxInstances, DWORD* timeout)
{
    if (mode) *mode = PIPE_WAIT;
    if (maxInstances) *maxInstances = 1;
    if (timeout) *timeout = 0;
    char meta[PATH_MAX]; mywin_pipe_meta_path(sockPath, meta, sizeof(meta));
    FILE* f = fopen(meta, "r");
    if (!f) return;
    char line[96];
    while (fgets(line, sizeof(line), f)) {
        unsigned v = 0;
        if (sscanf(line, "mode=%u", &v) == 1 && mode) *mode = v;
        else if (sscanf(line, "max=%u", &v) == 1 && maxInstances) *maxInstances = v;
        else if (sscanf(line, "timeout=%u", &v) == 1 && timeout) *timeout = v;
    }
    fclose(f);
}

static void mywin_pipe_instance_path(const char* basePath, DWORD ordinal, char* out, size_t cb)
{
    if (!out || cb == 0) return;
    if (!basePath) basePath = "";
    out[0] = 0;
    size_t used = strnlen(basePath, cb - 1u);
    if (used) memcpy(out, basePath, used);
    out[used] = 0;
    if (ordinal != 0 && used + 1u < cb) {
        char suffix[16];
        int n = snprintf(suffix, sizeof(suffix), ".%03lu", (unsigned long)ordinal);
        if (n > 0) {
            size_t avail = cb - used - 1u;
            size_t take = (size_t)n < avail ? (size_t)n : avail;
            if (take) memcpy(out + used, suffix, take);
            out[used + take] = 0;
        }
    }
}

static DWORD mywin_pipe_effective_max_instances(DWORD nMaxInstances)
{
    if (nMaxInstances == PIPE_UNLIMITED_INSTANCES) return 32u;
    if (nMaxInstances == 0) return 1u;
    return nMaxInstances > 32u ? 32u : nMaxInstances;
}

static BOOL __attribute__((unused)) mywin_pipe_any_instance_path(const char* basePath, DWORD maxInstances, char* out, size_t cb)
{
    char cand[PATH_MAX];
    DWORD max = mywin_pipe_effective_max_instances(maxInstances ? maxInstances : 1u);
    for (DWORD i = 0; i < max; ++i) {
        mywin_pipe_instance_path(basePath, i, cand, sizeof(cand));
        if (access(cand, F_OK) == 0) { if (out && cb) snprintf(out, cb, "%s", cand); return TRUE; }
    }
    return FALSE;
}


static BOOL mywin_pipe_any_listening_instance_path(const char* basePath, DWORD maxInstances, char* out, size_t cb)
{
    char cand[PATH_MAX];
    DWORD max = mywin_pipe_effective_max_instances(maxInstances ? maxInstances : 1u);
    for (DWORD i = 0; i < max; ++i) {
        mywin_pipe_instance_path(basePath, i, cand, sizeof(cand));
        if (access(cand, F_OK) != 0) continue;
        DWORD state = mywin_pipe_read_state(cand);
        /* Missing state files are treated as listening for compatibility with
         * pre-v1032 pipes; v1032-created instances pin busy/listening exactly. */
        if (state == MYWIN_PIPE_STATE_UNKNOWN || state == MYWIN_PIPE_STATE_LISTENING) {
            if (out && cb) snprintf(out, cb, "%s", cand);
            return TRUE;
        }
    }
    return FALSE;
}

static DWORD mywin_pipe_effective_wait_timeout(DWORD requested, DWORD defaultTimeout)
{
    if (requested == NMPWAIT_USE_DEFAULT_WAIT)
        return defaultTimeout ? defaultTimeout : 50u;
    return requested;
}

static int mywin_pipe_listen_socket(const char* sockPath)
{
    int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sfd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    size_t sockLen = strlen(sockPath);
    if (sockLen >= sizeof(addr.sun_path)) { close(sfd); return -1; }
    memcpy(addr.sun_path, sockPath, sockLen + 1u);
    if (bind(sfd, (struct sockaddr*)&addr, sizeof(addr)) != 0 || listen(sfd, 16) != 0) {
        close(sfd);
        return -1;
    }
    return sfd;
}

static HANDLE mywin_alloc_file_handle_from_fd_at(HANDLE preferredHandle, BOOL replaceForeignSlot,
                                                 int fd, DWORD access, DWORD shareMode,
                                                 DWORD flags, LPCSTR path, BOOL inherit)
{
    int first = 0;
    int last = MYWIN_MAX_FILE_HANDLES;
    if (preferredHandle) {
        int idx = mywin_file_handle_index(preferredHandle);
        if (idx < 0 || idx >= MYWIN_MAX_FILE_HANDLES) {
            mywin_set_last_error(ERROR_INVALID_HANDLE);
            return INVALID_HANDLE_VALUE;
        }
        first = idx;
        last = idx + 1;
    }

    pthread_mutex_lock(&g_FileApiLock);
    for (int i = first; i < last; ++i) {
        if (g_FileHandles[i].used && preferredHandle && replaceForeignSlot &&
            g_FileHandles[i].ownerProcessId &&
            g_FileHandles[i].ownerProcessId != GetCurrentProcessId()) {
            /* v1026: fork/exec style imports may see a stale copy of the
             * parent's synthetic FileAPI slot at the exact Win32 HANDLE value.
             * Drop only the child-local copied payload; the broker grant belongs
             * to the parent owner and must not be released by this process. */
            if (g_FileHandles[i].fd >= 0) close(g_FileHandles[i].fd);
            free(g_FileHandles[i].pipeMsgBuf);
            memset(&g_FileHandles[i], 0, sizeof(g_FileHandles[i]));
        }
        if (!g_FileHandles[i].used) {
            memset(&g_FileHandles[i], 0, sizeof(g_FileHandles[i]));
            g_FileHandles[i].used = TRUE;
            g_FileHandles[i].fd = fd;
            g_FileHandles[i].access = access;
            g_FileHandles[i].shareMode = shareMode;
            g_FileHandles[i].flags = flags;
            g_FileHandles[i].deleteOnClose = (flags & FILE_FLAG_DELETE_ON_CLOSE) != 0u;
            g_FileHandles[i].ownerProcessId = GetCurrentProcessId();
            g_FileHandles[i].inherit = inherit ? TRUE : FALSE;
            g_FileHandles[i].protectFromClose = FALSE;
            snprintf(g_FileHandles[i].path, sizeof(g_FileHandles[i].path), "%s", path ? path : "");
            HANDLE h = mywin_make_file_handle(i);
            pthread_mutex_unlock(&g_FileApiLock);
            if (inherit) SetHandleInformation(h, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
            mywin_set_last_error(ERROR_SUCCESS);
            return h;
        }
    }
    pthread_mutex_unlock(&g_FileApiLock);
    mywin_set_last_error(preferredHandle ? ERROR_ALREADY_EXISTS : ERROR_TOO_MANY_OPEN_FILES);
    return INVALID_HANDLE_VALUE;
}

static HANDLE mywin_alloc_file_handle_from_fd(int fd, DWORD access, DWORD shareMode, DWORD flags, LPCSTR path, BOOL inherit)
{
    return mywin_alloc_file_handle_from_fd_at(0, FALSE, fd, access, shareMode, flags, path, inherit);
}

BOOL mywin_close_fileapi_handle(HANDLE h);

static HANDLE mywin_create_pipe_client(LPCSTR name, DWORD access, DWORD shareMode, DWORD flags, BOOL inherit)
{
    char basePath[PATH_MAX];
    if (!mywin_pipe_socket_path(name, basePath, sizeof(basePath))) return INVALID_HANDLE_VALUE;
    DWORD pipeMode = PIPE_WAIT, pipeMax = 1, pipeTimeout = 0;
    mywin_pipe_read_meta(basePath, &pipeMode, &pipeMax, &pipeTimeout);
    DWORD maxInst = mywin_pipe_effective_max_instances(pipeMax ? pipeMax : 1u);
    DWORD lastErr = ERROR_FILE_NOT_FOUND;
    for (DWORD inst = 0; inst < maxInst; ++inst) {
        char sockPath[PATH_MAX];
        mywin_pipe_instance_path(basePath, inst, sockPath, sizeof(sockPath));
        if (faccessat(AT_FDCWD, sockPath, F_OK, 0) != 0) {
            lastErr = ERROR_FILE_NOT_FOUND;
            continue;
        }
        DWORD pipeState = mywin_pipe_read_state(sockPath);
        if (pipeState == MYWIN_PIPE_STATE_CONNECTED) {
            lastErr = ERROR_PIPE_BUSY;
            continue;
        }
        int cfd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (cfd < 0) { mywin_set_last_error(mywin_errno_to_winerr(errno)); return INVALID_HANDLE_VALUE; }
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        size_t sockLen = strlen(sockPath);
        if (sockLen >= sizeof(addr.sun_path)) { close(cfd); mywin_set_last_error(ERROR_FILENAME_EXCED_RANGE); return INVALID_HANDLE_VALUE; }
        memcpy(addr.sun_path, sockPath, sockLen + 1u);
        if (connect(cfd, (struct sockaddr*)&addr, sizeof(addr)) == 0) {
            mywin_pipe_write_state(sockPath, MYWIN_PIPE_STATE_CONNECTED);
            DWORD pipeAccess = access ? access : (GENERIC_READ|GENERIC_WRITE);
            ULONGLONG pipeObjectId = 0u, pipeGrantId = 0u;
            if (!mywin_pipe_authority_open_grant(name, pipeAccess, &pipeObjectId, &pipeGrantId)) {
                DWORD err = GetLastError();
                mywin_pipe_write_state(sockPath, MYWIN_PIPE_STATE_LISTENING);
                close(cfd);
                mywin_set_last_error(err);
                return INVALID_HANDLE_VALUE;
            }
            HANDLE h = mywin_alloc_file_handle_from_fd(cfd, pipeAccess, shareMode, flags, name, inherit);
            if (h == INVALID_HANDLE_VALUE) {
                DWORD err = ERROR_TOO_MANY_OPEN_FILES;
                mywin_pipe_authority_release_grant(name, pipeObjectId, pipeGrantId,
                    MYOS_OBJECT_NAMESPACE_REF_KIND_OPEN, pipeAccess);
                mywin_pipe_write_state(sockPath, MYWIN_PIPE_STATE_LISTENING);
                close(cfd);
                mywin_set_last_error(err);
                return INVALID_HANDLE_VALUE;
            }
            int idx = mywin_file_handle_index(h);
            pthread_mutex_lock(&g_FileApiLock);
            g_FileHandles[idx].pipeNamespaceObjectId = pipeObjectId;
            g_FileHandles[idx].pipeNamespaceGrantId = pipeGrantId;
            g_FileHandles[idx].pipeNamespaceRefKind = MYOS_OBJECT_NAMESPACE_REF_KIND_OPEN;
            g_FileHandles[idx].pipeNamespaceGrantedAccess = pipeAccess;
            g_FileHandles[idx].isPipe = TRUE;
            g_FileHandles[idx].pipeConnected = TRUE;
            g_FileHandles[idx].pipeMode = pipeMode;
            g_FileHandles[idx].pipeMaxInstances = maxInst;
            g_FileHandles[idx].pipeDefaultTimeout = pipeTimeout;
            g_FileHandles[idx].pipeTypeMessage = (pipeMode & PIPE_TYPE_MESSAGE) ? TRUE : FALSE;
            g_FileHandles[idx].pipeReadModeMessage = (pipeMode & PIPE_READMODE_MESSAGE) ? TRUE : FALSE;
            mywin_copy_trunc(g_FileHandles[idx].pipeSockPath, sizeof(g_FileHandles[idx].pipeSockPath), sockPath);
            mywin_copy_trunc(g_FileHandles[idx].pipeBasePath, sizeof(g_FileHandles[idx].pipeBasePath), basePath);
            pthread_mutex_unlock(&g_FileApiLock);
            if (!mywin_pipe_authority_bind_handle(h, 0u)) {
                DWORD err = GetLastError() ? GetLastError() : ERROR_INVALID_HANDLE;
                mywin_pipe_write_state(sockPath, MYWIN_PIPE_STATE_LISTENING);
                (void)mywin_close_fileapi_handle(h);
                mywin_set_last_error(err);
                return INVALID_HANDLE_VALUE;
            }
            mywin_set_last_error(ERROR_SUCCESS);
            return h;
        }
        lastErr = (errno == ENOENT) ? ERROR_FILE_NOT_FOUND : ((errno == ECONNREFUSED || errno == EAGAIN) ? ERROR_PIPE_BUSY : mywin_errno_to_winerr(errno));
        close(cfd);
    }
    char meta[PATH_MAX]; mywin_pipe_meta_path(basePath, meta, sizeof(meta));
    struct stat mst;
    if (stat(meta, &mst) == 0 && lastErr == ERROR_FILE_NOT_FOUND) lastErr = ERROR_PIPE_BUSY;
    mywin_set_last_error(lastErr);
    return INVALID_HANDLE_VALUE;
}

BOOL mywin_close_fileapi_handle(HANDLE h)
{
    int idx = mywin_file_handle_index(h);
    if (idx >= 0 && idx < MYWIN_MAX_FILE_HANDLES) {
        pthread_mutex_lock(&g_FileApiLock);
        if (g_FileHandles[idx].used) {
            if (g_FileHandles[idx].ownerProcessId && g_FileHandles[idx].ownerProcessId != GetCurrentProcessId()) {
                pthread_mutex_unlock(&g_FileApiLock);
                mywin_set_last_error(ERROR_INVALID_HANDLE);
                return FALSE;
            }
            if (g_FileHandles[idx].protectFromClose) {
                pthread_mutex_unlock(&g_FileApiLock);
                mywin_set_last_error(ERROR_ACCESS_DENIED);
                return FALSE;
            }
            int fd = g_FileHandles[idx].fd;
            BOOL del = g_FileHandles[idx].deleteOnClose;
            BOOL unlinkPipe = g_FileHandles[idx].isPipe && g_FileHandles[idx].pipeServer && g_FileHandles[idx].pipeSockPath[0];
            BOOL releasePipeAuthority = g_FileHandles[idx].isPipe && g_FileHandles[idx].path[0];
            char path[PATH_MAX];
            char pipePath[PATH_MAX];
            char pipeBase[PATH_MAX];
            char pipeMeta[PATH_MAX];
            BYTE* pipeMsg = g_FileHandles[idx].pipeMsgBuf;
            ULONGLONG pipeObjectId = g_FileHandles[idx].pipeNamespaceObjectId;
            ULONGLONG pipeGrantId = g_FileHandles[idx].pipeNamespaceGrantId;
            ULONGLONG pipeHandleId = g_FileHandles[idx].pipeNamespaceHandleId;
            DWORD pipeRefKind = g_FileHandles[idx].pipeNamespaceRefKind;
            DWORD pipeGrantedAccess = g_FileHandles[idx].pipeNamespaceGrantedAccess;
            ULONGLONG fileObjectId = g_FileHandles[idx].fileNamespaceObjectId;
            ULONGLONG fileGrantId = g_FileHandles[idx].fileNamespaceGrantId;
            ULONGLONG fileHandleId = g_FileHandles[idx].fileNamespaceHandleId;
            DWORD fileRefKind = g_FileHandles[idx].fileNamespaceRefKind;
            DWORD fileGrantedAccess = g_FileHandles[idx].fileNamespaceGrantedAccess;
            snprintf(path, sizeof(path), "%s", g_FileHandles[idx].path);
            snprintf(pipePath, sizeof(pipePath), "%s", g_FileHandles[idx].pipeSockPath);
            snprintf(pipeBase, sizeof(pipeBase), "%s", g_FileHandles[idx].pipeBasePath[0] ? g_FileHandles[idx].pipeBasePath : g_FileHandles[idx].pipeSockPath);
            mywin_pipe_meta_path(pipeBase, pipeMeta, sizeof(pipeMeta));
            BOOL keepMeta = FALSE;
            for (int j = 0; j < MYWIN_MAX_FILE_HANDLES; ++j) {
                const char* jb = g_FileHandles[j].pipeBasePath[0] ? g_FileHandles[j].pipeBasePath : g_FileHandles[j].pipeSockPath;
                if (j != idx && g_FileHandles[j].used && g_FileHandles[j].isPipe && g_FileHandles[j].pipeServer && strcmp(jb, pipeBase) == 0) { keepMeta = TRUE; break; }
            }
            memset(&g_FileHandles[idx], 0, sizeof(g_FileHandles[idx]));
            g_FileHandles[idx].fd = -1;
            pthread_mutex_unlock(&g_FileApiLock);
            if (fd >= 0) close(fd);
            if (pipeMsg) free(pipeMsg);
            if (del && path[0]) unlink(path);
            if (releasePipeAuthority) {
                if (pipeGrantId && pipeObjectId) {
                    mywin_pipe_authority_unbind_handle(h, pipeObjectId, pipeGrantId, pipeHandleId);
                    mywin_pipe_authority_release_grant(path, pipeObjectId, pipeGrantId,
                        pipeRefKind, pipeGrantedAccess);
                } else {
                    mywin_pipe_authority_release(path);
                }
            } else if (fileGrantId && fileObjectId) {
                mywin_file_authority_unbind_release(h, fileObjectId, fileGrantId, fileHandleId,
                    fileRefKind, fileGrantedAccess);
            }
            if (unlinkPipe) { unlink(pipePath); mywin_pipe_unlink_state(pipePath); if (!keepMeta) unlink(pipeMeta); }
            mywin_set_last_error(ERROR_SUCCESS);
            return TRUE;
        }
        pthread_mutex_unlock(&g_FileApiLock);
    }
    if (FindClose(h)) return TRUE;
    return FALSE;
}


HANDLE CreateFileA(LPCSTR lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode, LPSECURITY_ATTRIBUTES lpSecurityAttributes, DWORD dwCreationDisposition, DWORD dwFlagsAndAttributes, HANDLE hTemplateFile)
{
    mode_t createMode = 0666;
    int tmplSlot = mywin_file_handle_index(hTemplateFile);
    if (tmplSlot >= 0 && tmplSlot < MYWIN_MAX_FILE_HANDLES) {
        pthread_mutex_lock(&g_FileApiLock);
        if (g_FileHandles[tmplSlot].used && g_FileHandles[tmplSlot].fd >= 0) {
            struct stat tst;
            if (fstat(g_FileHandles[tmplSlot].fd, &tst) == 0) createMode = (mode_t)(tst.st_mode & 0777);
        }
        pthread_mutex_unlock(&g_FileApiLock);
    }
    BOOL inherit = (lpSecurityAttributes && lpSecurityAttributes->bInheritHandle) ? TRUE : FALSE;
    const char* pipeTail = NULL;
    if (mywin_pipe_name_tail(lpFileName, &pipeTail)) {
        (void)pipeTail;
        return mywin_create_pipe_client(lpFileName, dwDesiredAccess, dwShareMode, dwFlagsAndAttributes, inherit);
    }
    char path[PATH_MAX];
    if (!mywin_resolve_fs_path(lpFileName, path, sizeof(path))) return INVALID_HANDLE_VALUE;

    struct stat st;
    BOOL existed = (stat(path, &st) == 0);
    if (existed && S_ISDIR(st.st_mode) && !(dwFlagsAndAttributes & FILE_FLAG_BACKUP_SEMANTICS)) {
        mywin_set_last_error(ERROR_ACCESS_DENIED);
        return INVALID_HANDLE_VALUE;
    }
    if (dwCreationDisposition == TRUNCATE_EXISTING && !mywin_file_access_has_write(dwDesiredAccess)) {
        mywin_set_last_error(ERROR_ACCESS_DENIED);
        return INVALID_HANDLE_VALUE;
    }

    int flags = 0;
    if (mywin_file_access_has_read(dwDesiredAccess) && mywin_file_access_has_write(dwDesiredAccess)) flags |= O_RDWR;
    else if (mywin_file_access_has_write(dwDesiredAccess)) flags |= O_WRONLY;
    else flags |= O_RDONLY;

    switch (dwCreationDisposition) {
    case CREATE_NEW: flags |= O_CREAT | O_EXCL; break;
    case CREATE_ALWAYS: flags |= O_CREAT | O_TRUNC; break;
    case OPEN_EXISTING: break;
    case OPEN_ALWAYS: flags |= O_CREAT; break;
    case TRUNCATE_EXISTING: flags |= O_TRUNC; break;
    default: mywin_set_last_error(ERROR_INVALID_PARAMETER); return INVALID_HANDLE_VALUE;
    }

    pthread_mutex_lock(&g_FileApiLock);
    if (mywin_file_share_conflicts_locked(path, dwDesiredAccess, dwShareMode, dwFlagsAndAttributes)) {
        pthread_mutex_unlock(&g_FileApiLock);
        mywin_set_last_error(ERROR_SHARING_VIOLATION);
        return INVALID_HANDLE_VALUE;
    }
    pthread_mutex_unlock(&g_FileApiLock);

    int fd = open(path, flags, createMode);
    if (fd < 0) { mywin_set_last_error(mywin_errno_to_winerr(errno)); return INVALID_HANDLE_VALUE; }
    HANDLE h = mywin_alloc_file_handle_from_fd(fd, dwDesiredAccess, dwShareMode, dwFlagsAndAttributes, path, inherit);
    if (h == INVALID_HANDLE_VALUE) { close(fd); mywin_set_last_error(ERROR_TOO_MANY_OPEN_FILES); return INVALID_HANDLE_VALUE; }
    DWORD successStatus = ((dwCreationDisposition == CREATE_ALWAYS || dwCreationDisposition == OPEN_ALWAYS) && existed)
        ? ERROR_ALREADY_EXISTS : ERROR_SUCCESS;
    if (!mywin_file_authority_create_bind_handle(h, dwDesiredAccess)) {
        DWORD err = GetLastError() ? GetLastError() : ERROR_INVALID_HANDLE;
        (void)mywin_close_fileapi_handle(h);
        mywin_set_last_error(err);
        return INVALID_HANDLE_VALUE;
    }
    mywin_set_last_error(successStatus);
    return h;
}

HANDLE CreateFileW(LPCWSTR lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode, LPSECURITY_ATTRIBUTES lpSecurityAttributes, DWORD dwCreationDisposition, DWORD dwFlagsAndAttributes, HANDLE hTemplateFile)
{
    char path[PATH_MAX]; mywin_path_from_w(lpFileName, path, sizeof(path));
    return CreateFileA(path, dwDesiredAccess, dwShareMode, lpSecurityAttributes, dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
}

static int mywin_fd_from_handle(HANDLE h)
{
    int idx = mywin_file_handle_index(h);
    if (idx < 0 || idx >= MYWIN_MAX_FILE_HANDLES) return -1;
    return g_FileHandles[idx].used ? g_FileHandles[idx].fd : -1;
}

#define MYWIN_IO_STATE_PENDING   0L
#define MYWIN_IO_STATE_RUNNING   1L
#define MYWIN_IO_STATE_COMPLETED 2L
#define MYWIN_IO_STATE_CANCELLED 3L
#define MYWIN_MAX_IO_REQUESTS    512

typedef struct MyWinAsyncFileIo {
    HANDLE hFile;
    BOOL write;
    LPVOID userBuffer;
    LPVOID ioBuffer;          /* v737: async reads use a bounce buffer */
    DWORD bytes;
    LPOVERLAPPED ov;
    LPOVERLAPPED_COMPLETION_ROUTINE completion;
    void* apcRecord;          /* issuing thread APC record for *FileEx */
    pthread_t issuer;
    volatile LONG state;      /* complete-once CAS owns the Win32 publication */
    int cancelReadFd;         /* pipe/socket overlapped I/O can be woken before syscall */
    int cancelWriteFd;
} MyWinAsyncFileIo;

static pthread_mutex_t g_MyWinIoRequestLock = PTHREAD_MUTEX_INITIALIZER;
static MyWinAsyncFileIo* g_MyWinIoRequests[MYWIN_MAX_IO_REQUESTS];

/* v746: Overlapped file/pipe I/O is now scheduled through a small myOS
   request pump instead of creating one pthread per operation.  The public
   MY_IO_REQUEST contract stays above the backend; swapping this pool for
   epoll/io_uring later does not change completion/cancel semantics. */
#define MYWIN_IO_POOL_WORKERS 4
#define MYWIN_IO_POOL_QUEUE   128
static pthread_mutex_t g_MyWinIoPoolLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_MyWinIoPoolCond = PTHREAD_COND_INITIALIZER;
static MyWinAsyncFileIo* g_MyWinIoPoolQueue[MYWIN_IO_POOL_QUEUE];
static unsigned g_MyWinIoPoolHead = 0;
static unsigned g_MyWinIoPoolTail = 0;
static unsigned g_MyWinIoPoolCount = 0;
static int g_MyWinIoPoolStarted = 0;
static DWORD g_MyWinIoPoolSubmitted = 0;
static DWORD g_MyWinIoPoolDequeued = 0;
static DWORD g_MyWinIoPoolFallbackThreads = 0;

static void* mywin_async_file_worker(void* arg);

static BOOL mywin_io_register_request(MyWinAsyncFileIo* r)
{
    BOOL ok = FALSE;
    pthread_mutex_lock(&g_MyWinIoRequestLock);
    for (int i = 0; i < MYWIN_MAX_IO_REQUESTS; ++i) {
        if (!g_MyWinIoRequests[i]) { g_MyWinIoRequests[i] = r; ok = TRUE; break; }
    }
    pthread_mutex_unlock(&g_MyWinIoRequestLock);
    return ok;
}

static void mywin_io_unregister_request(MyWinAsyncFileIo* r)
{
    pthread_mutex_lock(&g_MyWinIoRequestLock);
    for (int i = 0; i < MYWIN_MAX_IO_REQUESTS; ++i) {
        if (g_MyWinIoRequests[i] == r) { g_MyWinIoRequests[i] = NULL; break; }
    }
    pthread_mutex_unlock(&g_MyWinIoRequestLock);
}

static void mywin_io_close_cancel_wakeup(MyWinAsyncFileIo* r)
{
    if (!r) return;
    if (r->cancelReadFd >= 0) { close(r->cancelReadFd); r->cancelReadFd = -1; }
    if (r->cancelWriteFd >= 0) { close(r->cancelWriteFd); r->cancelWriteFd = -1; }
}

static BOOL mywin_file_snapshot(HANDLE hFile, int* fdOut, DWORD* accessOut, BOOL* isPipeOut)
{
    int idx = mywin_file_handle_index(hFile);
    if (idx < 0 || idx >= MYWIN_MAX_FILE_HANDLES) return FALSE;
    pthread_mutex_lock(&g_FileApiLock);
    BOOL ok = g_FileHandles[idx].used && g_FileHandles[idx].fd >= 0;
    if (ok) {
        if (fdOut) *fdOut = g_FileHandles[idx].fd;
        if (accessOut) *accessOut = g_FileHandles[idx].access;
        if (isPipeOut) *isPipeOut = g_FileHandles[idx].isPipe;
    }
    pthread_mutex_unlock(&g_FileApiLock);
    return ok;
}


static void mywin_pipe_u32le_put(BYTE b[4], DWORD v)
{
    b[0] = (BYTE)(v & 0xffu);
    b[1] = (BYTE)((v >> 8) & 0xffu);
    b[2] = (BYTE)((v >> 16) & 0xffu);
    b[3] = (BYTE)((v >> 24) & 0xffu);
}

static DWORD mywin_pipe_u32le_get(const BYTE b[4])
{
    return (DWORD)b[0] | ((DWORD)b[1] << 8) | ((DWORD)b[2] << 16) | ((DWORD)b[3] << 24);
}

static DWORD mywin_pipe_read_exact_fd(int fd, void* buf, DWORD cb)
{
    BYTE* p = (BYTE*)buf;
    DWORD done = 0;
    while (done < cb) {
        ssize_t n = read(fd, p + done, (size_t)(cb - done));
        if (n == 0) return ERROR_BROKEN_PIPE;
        if (n < 0) { if (errno == EINTR) continue; return mywin_errno_to_winerr(errno); }
        done += (DWORD)n;
    }
    return ERROR_SUCCESS;
}

static DWORD mywin_pipe_write_exact_fd(int fd, const void* buf, DWORD cb)
{
    const BYTE* p = (const BYTE*)buf;
    DWORD done = 0;
    while (done < cb) {
        ssize_t n = write(fd, p + done, (size_t)(cb - done));
        if (n < 0) { if (errno == EINTR) continue; return mywin_errno_to_winerr(errno); }
        if (n == 0) return ERROR_BROKEN_PIPE;
        done += (DWORD)n;
    }
    return ERROR_SUCCESS;
}

static DWORD mywin_pipe_message_write_idx(int idx, int fd, LPCVOID buffer, DWORD bytes, DWORD* transferred)
{
    (void)idx;
    if (transferred) *transferred = 0;
    if (!buffer && bytes) return ERROR_INVALID_PARAMETER;
    BYTE hdr[4]; mywin_pipe_u32le_put(hdr, bytes);
    DWORD st = mywin_pipe_write_exact_fd(fd, hdr, 4);
    if (st != ERROR_SUCCESS) return st;
    if (bytes) {
        st = mywin_pipe_write_exact_fd(fd, buffer, bytes);
        if (st != ERROR_SUCCESS) return st;
    }
    if (transferred) *transferred = bytes;
    return ERROR_SUCCESS;
}

static DWORD mywin_pipe_message_read_idx(int idx, int fd, LPVOID buffer, DWORD bytes, DWORD* transferred, BOOL readModeMessage)
{
    if (transferred) *transferred = 0;
    if (!buffer && bytes) return ERROR_INVALID_PARAMETER;

    pthread_mutex_lock(&g_FileApiLock);
    if (idx < 0 || idx >= MYWIN_MAX_FILE_HANDLES || !g_FileHandles[idx].used) { pthread_mutex_unlock(&g_FileApiLock); return ERROR_INVALID_HANDLE; }
    BYTE* pending = g_FileHandles[idx].pipeMsgBuf;
    DWORD pendingLen = g_FileHandles[idx].pipeMsgLen;
    DWORD pendingOff = g_FileHandles[idx].pipeMsgOff;
    if (pending && pendingOff < pendingLen) {
        DWORD avail = pendingLen - pendingOff;
        DWORD copy = bytes < avail ? bytes : avail;
        if (copy && buffer) memcpy(buffer, pending + pendingOff, copy);
        pendingOff += copy;
        if (transferred) *transferred = copy;
        if (pendingOff < pendingLen) {
            g_FileHandles[idx].pipeMsgOff = pendingOff;
            pthread_mutex_unlock(&g_FileApiLock);
            return readModeMessage ? ERROR_MORE_DATA : ERROR_SUCCESS;
        }
        free(g_FileHandles[idx].pipeMsgBuf);
        g_FileHandles[idx].pipeMsgBuf = NULL;
        g_FileHandles[idx].pipeMsgLen = g_FileHandles[idx].pipeMsgOff = 0;
        pthread_mutex_unlock(&g_FileApiLock);
        return ERROR_SUCCESS;
    }
    pthread_mutex_unlock(&g_FileApiLock);

    BYTE hdr[4];
    DWORD st = mywin_pipe_read_exact_fd(fd, hdr, 4);
    if (st != ERROR_SUCCESS) return st;
    DWORD msgLen = mywin_pipe_u32le_get(hdr);
    if (msgLen > (64u * 1024u * 1024u)) return ERROR_MORE_DATA;
    BYTE* msg = NULL;
    if (msgLen) {
        msg = (BYTE*)malloc(msgLen);
        if (!msg) return ERROR_NOT_ENOUGH_MEMORY;
        st = mywin_pipe_read_exact_fd(fd, msg, msgLen);
        if (st != ERROR_SUCCESS) { free(msg); return st; }
    }
    DWORD copy = bytes < msgLen ? bytes : msgLen;
    if (copy && buffer && msg) memcpy(buffer, msg, copy);
    if (transferred) *transferred = copy;
    if (copy < msgLen) {
        pthread_mutex_lock(&g_FileApiLock);
        if (idx >= 0 && idx < MYWIN_MAX_FILE_HANDLES && g_FileHandles[idx].used) {
            free(g_FileHandles[idx].pipeMsgBuf);
            g_FileHandles[idx].pipeMsgBuf = msg;
            g_FileHandles[idx].pipeMsgLen = msgLen;
            g_FileHandles[idx].pipeMsgOff = copy;
            msg = NULL;
        }
        pthread_mutex_unlock(&g_FileApiLock);
        free(msg);
        return readModeMessage ? ERROR_MORE_DATA : ERROR_SUCCESS;
    }
    free(msg);
    return ERROR_SUCCESS;
}

static DWORD mywin_do_file_io(HANDLE hFile, BOOL writeOp, LPVOID buffer, DWORD bytes, LPOVERLAPPED ov, DWORD* transferred)
{
    if (transferred) *transferred = 0;
    if (!buffer && bytes) return ERROR_INVALID_PARAMETER;
    int idx = mywin_file_handle_index(hFile);
    if (idx < 0 || idx >= MYWIN_MAX_FILE_HANDLES) return ERROR_INVALID_HANDLE;
    pthread_mutex_lock(&g_FileApiLock);
    BOOL used = g_FileHandles[idx].used;
    int fd = used ? g_FileHandles[idx].fd : -1;
    DWORD access = used ? g_FileHandles[idx].access : 0;
    BOOL isPipe = used ? g_FileHandles[idx].isPipe : FALSE;
    BOOL pipeTypeMessage = used ? g_FileHandles[idx].pipeTypeMessage : FALSE;
    BOOL pipeReadModeMessage = used ? g_FileHandles[idx].pipeReadModeMessage : FALSE;
    BOOL pipeConnected = used ? g_FileHandles[idx].pipeConnected : FALSE;
    pthread_mutex_unlock(&g_FileApiLock);
    if (fd < 0) return ERROR_INVALID_HANDLE;
    DWORD brokerErr = mywin_file_authority_access_check(hFile, writeOp ? GENERIC_WRITE : GENERIC_READ);
    if (brokerErr != ERROR_SUCCESS) return brokerErr;
    if (isPipe && !pipeConnected) return ERROR_PIPE_NOT_CONNECTED;
    if (writeOp && !mywin_file_access_has_write(access)) return ERROR_ACCESS_DENIED;
    if (!writeOp && !mywin_file_access_has_read(access)) return ERROR_ACCESS_DENIED;
    if (isPipe && pipeTypeMessage) {
        return writeOp ? mywin_pipe_message_write_idx(idx, fd, buffer, bytes, transferred)
                       : mywin_pipe_message_read_idx(idx, fd, buffer, bytes, transferred, pipeReadModeMessage);
    }
    ssize_t n;
    if (ov && !isPipe) {
        off_t off = (off_t)mywin_overlapped_offset(ov);
        n = writeOp ? pwrite(fd, buffer, (size_t)bytes, off) : pread(fd, buffer, (size_t)bytes, off);
    } else {
        n = writeOp ? write(fd, buffer, (size_t)bytes) : read(fd, buffer, (size_t)bytes);
    }
    if (n < 0) return mywin_errno_to_winerr(errno);
    if (transferred) *transferred = (DWORD)n;
    if (writeOp && (DWORD)n != bytes) return ERROR_INVALID_FUNCTION;
    return ERROR_SUCCESS;
}

static DWORD mywin_do_pipe_io_cancelable(MyWinAsyncFileIo* r, DWORD* transferred)
{
    if (transferred) *transferred = 0;
    if (!r || (!r->ioBuffer && r->bytes)) return ERROR_INVALID_PARAMETER;
    int fd = -1;
    DWORD access = 0;
    BOOL isPipe = FALSE;
    if (!mywin_file_snapshot(r->hFile, &fd, &access, &isPipe) || !isPipe) return ERROR_INVALID_HANDLE;
    {
        DWORD brokerErr = mywin_pipe_authority_access_check(r->hFile, r->write ? GENERIC_WRITE : GENERIC_READ);
        if (brokerErr != ERROR_SUCCESS) return brokerErr;
    }
    if (r->write && !mywin_file_access_has_write(access)) return ERROR_ACCESS_DENIED;
    if (!r->write && !mywin_file_access_has_read(access)) return ERROR_ACCESS_DENIED;
    int hidx = mywin_file_handle_index(r->hFile);
    BOOL pipeTypeMessage = FALSE;
    BOOL pipeReadModeMessage = FALSE;
    pthread_mutex_lock(&g_FileApiLock);
    if (hidx >= 0 && hidx < MYWIN_MAX_FILE_HANDLES && g_FileHandles[hidx].used) {
        pipeTypeMessage = g_FileHandles[hidx].pipeTypeMessage;
        pipeReadModeMessage = g_FileHandles[hidx].pipeReadModeMessage;
    }
    pthread_mutex_unlock(&g_FileApiLock);
    if (r->bytes == 0) return ERROR_SUCCESS;

    for (;;) {
        LONG st = __atomic_load_n(&r->state, __ATOMIC_ACQUIRE);
        if (st == MYWIN_IO_STATE_CANCELLED) return ERROR_OPERATION_ABORTED;
        struct pollfd pfds[2];
        pfds[0].fd = fd;
        pfds[0].events = r->write ? POLLOUT : POLLIN;
        pfds[0].revents = 0;
        pfds[1].fd = r->cancelReadFd;
        pfds[1].events = POLLIN;
        pfds[1].revents = 0;
        int pr = poll(pfds, r->cancelReadFd >= 0 ? 2 : 1, -1);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return mywin_errno_to_winerr(errno);
        }
        if (r->cancelReadFd >= 0 && (pfds[1].revents & POLLIN)) return ERROR_OPERATION_ABORTED;
        st = __atomic_load_n(&r->state, __ATOMIC_ACQUIRE);
        if (st == MYWIN_IO_STATE_CANCELLED) return ERROR_OPERATION_ABORTED;
        if (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            if (!r->write && (pfds[0].revents & POLLHUP)) return ERROR_BROKEN_PIPE;
            return ERROR_INVALID_HANDLE;
        }
        if (pfds[0].revents & (r->write ? POLLOUT : POLLIN)) {
            if (pipeTypeMessage) {
                DWORD st2 = r->write ? mywin_pipe_message_write_idx(hidx, fd, r->ioBuffer, r->bytes, transferred)
                                      : mywin_pipe_message_read_idx(hidx, fd, r->ioBuffer, r->bytes, transferred, pipeReadModeMessage);
                return st2;
            }
            ssize_t n = r->write ? send(fd, r->ioBuffer, (size_t)r->bytes, MSG_DONTWAIT)
                                 : recv(fd, r->ioBuffer, (size_t)r->bytes, MSG_DONTWAIT);
            if (n < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
                return mywin_errno_to_winerr(errno);
            }
            if (transferred) *transferred = (DWORD)n;
            if (r->write && (DWORD)n != r->bytes) return ERROR_INVALID_FUNCTION;
            return ERROR_SUCCESS;
        }
    }
}

static void mywin_io_publish_completion(MyWinAsyncFileIo* r, DWORD status, DWORD bytes)
{
    if (!r || !r->ov) return;
    if (!r->write && status == ERROR_SUCCESS && r->ioBuffer && r->ioBuffer != r->userBuffer && r->userBuffer && bytes) {
        DWORD toCopy = bytes > r->bytes ? r->bytes : bytes;
        memcpy(r->userBuffer, r->ioBuffer, (size_t)toCopy);
    }
    r->ov->Internal = (ULONG_PTR)status;
    r->ov->InternalHigh = (ULONG_PTR)((status == ERROR_SUCCESS) ? bytes : 0u);
    mywin_signal_overlapped_event_for_file(r->hFile, r->ov);
    mywin_post_iocp_for_file_ex(r->hFile, (status == ERROR_SUCCESS) ? bytes : 0u, r->ov, status, TRUE);
    if (r->completion && r->apcRecord) {
        MyWinQueueFileApcToRecord(r->apcRecord, r->completion, status,
                                  (status == ERROR_SUCCESS) ? bytes : 0u, r->ov, FALSE);
    }
}

static BOOL mywin_io_worker_complete(MyWinAsyncFileIo* r, DWORD status, DWORD bytes)
{
    if (!__sync_bool_compare_and_swap(&r->state, MYWIN_IO_STATE_RUNNING, MYWIN_IO_STATE_COMPLETED)) return FALSE;
    mywin_io_publish_completion(r, status, bytes);
    return TRUE;
}

static BOOL mywin_io_cancel_one_locked(MyWinAsyncFileIo* r)
{
    if (!r) return FALSE;
    BOOL won = __sync_bool_compare_and_swap(&r->state, MYWIN_IO_STATE_PENDING, MYWIN_IO_STATE_CANCELLED) ||
               __sync_bool_compare_and_swap(&r->state, MYWIN_IO_STATE_RUNNING, MYWIN_IO_STATE_CANCELLED);
    if (!won) return FALSE;
    if (r->cancelWriteFd >= 0) {
        unsigned char b = 0x7fu;
        mywin_write_cancel_wakeup_byte(r->cancelWriteFd, b);
    }
    mywin_io_publish_completion(r, ERROR_OPERATION_ABORTED, 0);
    return TRUE;
}

static void mywin_io_free_request(MyWinAsyncFileIo* r)
{
    if (!r) return;
    mywin_io_unregister_request(r);
    mywin_io_close_cancel_wakeup(r);
    if (r->ioBuffer && r->ioBuffer != r->userBuffer) free(r->ioBuffer);
    free(r);
}

static void* mywin_async_file_worker(void* arg)
{
    MyWinAsyncFileIo* r = (MyWinAsyncFileIo*)arg;
    if (!__sync_bool_compare_and_swap(&r->state, MYWIN_IO_STATE_PENDING, MYWIN_IO_STATE_RUNNING)) {
        mywin_io_free_request(r);
        return NULL;
    }
    DWORD got = 0;
    BOOL isPipe = FALSE;
    if (!mywin_file_snapshot(r->hFile, NULL, NULL, &isPipe)) {
        (void)mywin_io_worker_complete(r, ERROR_INVALID_HANDLE, 0);
        mywin_io_free_request(r);
        return NULL;
    }
    DWORD err = isPipe ? mywin_do_pipe_io_cancelable(r, &got)
                       : mywin_do_file_io(r->hFile, r->write, r->ioBuffer, r->bytes, r->ov, &got);
    (void)mywin_io_worker_complete(r, err, got);
    mywin_io_free_request(r);
    return NULL;
}

static void* mywin_io_pool_thread(void* arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_MyWinIoPoolLock);
        while (g_MyWinIoPoolCount == 0)
            pthread_cond_wait(&g_MyWinIoPoolCond, &g_MyWinIoPoolLock);
        MyWinAsyncFileIo* r = g_MyWinIoPoolQueue[g_MyWinIoPoolHead];
        g_MyWinIoPoolQueue[g_MyWinIoPoolHead] = NULL;
        g_MyWinIoPoolHead = (g_MyWinIoPoolHead + 1u) % MYWIN_IO_POOL_QUEUE;
        g_MyWinIoPoolCount--;
        g_MyWinIoPoolDequeued++;
        pthread_mutex_unlock(&g_MyWinIoPoolLock);
        (void)mywin_async_file_worker(r);
    }
    return NULL;
}

static void mywin_io_pool_ensure_started(void)
{
    pthread_mutex_lock(&g_MyWinIoPoolLock);
    if (!g_MyWinIoPoolStarted) {
        g_MyWinIoPoolStarted = 1;
        for (int i = 0; i < MYWIN_IO_POOL_WORKERS; ++i) {
            pthread_t th;
            if (pthread_create(&th, NULL, mywin_io_pool_thread, NULL) == 0)
                pthread_detach(th);
        }
    }
    pthread_mutex_unlock(&g_MyWinIoPoolLock);
}

static BOOL mywin_io_pool_submit(MyWinAsyncFileIo* r)
{
    if (!r) return FALSE;
    mywin_io_pool_ensure_started();
    pthread_mutex_lock(&g_MyWinIoPoolLock);
    if (g_MyWinIoPoolCount >= MYWIN_IO_POOL_QUEUE) {
        pthread_mutex_unlock(&g_MyWinIoPoolLock);
        return FALSE;
    }
    g_MyWinIoPoolQueue[g_MyWinIoPoolTail] = r;
    g_MyWinIoPoolTail = (g_MyWinIoPoolTail + 1u) % MYWIN_IO_POOL_QUEUE;
    g_MyWinIoPoolCount++;
    g_MyWinIoPoolSubmitted++;
    pthread_cond_signal(&g_MyWinIoPoolCond);
    pthread_mutex_unlock(&g_MyWinIoPoolLock);
    return TRUE;
}

static BOOL mywin_io_spawn_fallback_thread(MyWinAsyncFileIo* r)
{
    pthread_t th;
    if (pthread_create(&th, NULL, mywin_async_file_worker, r) != 0) return FALSE;
    pthread_detach(th);
    pthread_mutex_lock(&g_MyWinIoPoolLock);
    g_MyWinIoPoolFallbackThreads++;
    pthread_mutex_unlock(&g_MyWinIoPoolLock);
    return TRUE;
}

static BOOL mywin_prepare_cancel_wakeup(MyWinAsyncFileIo* r, BOOL isPipe)
{
    r->cancelReadFd = -1;
    r->cancelWriteFd = -1;
    if (!isPipe) return TRUE;
    int fds[2];
    if (pipe(fds) != 0) return FALSE;
    r->cancelReadFd = fds[0];
    r->cancelWriteFd = fds[1];
    int fl = fcntl(r->cancelReadFd, F_GETFL, 0);
    if (fl >= 0) (void)fcntl(r->cancelReadFd, F_SETFL, fl | O_NONBLOCK);
    fl = fcntl(r->cancelWriteFd, F_GETFL, 0);
    if (fl >= 0) (void)fcntl(r->cancelWriteFd, F_SETFL, fl | O_NONBLOCK);
    return TRUE;
}

static BOOL mywin_start_async_file_io(HANDLE hFile, BOOL writeOp, LPVOID buffer, DWORD bytes, LPOVERLAPPED ov, LPOVERLAPPED_COMPLETION_ROUTINE completion)
{
    if (!ov) { mywin_set_last_error(ERROR_INVALID_PARAMETER); return FALSE; }
    int fd = -1;
    DWORD access = 0;
    BOOL isPipe = FALSE;
    if (!mywin_file_snapshot(hFile, &fd, &access, &isPipe)) { mywin_set_last_error(ERROR_INVALID_HANDLE); return FALSE; }
    DWORD brokerErr = mywin_file_authority_access_check(hFile, writeOp ? GENERIC_WRITE : GENERIC_READ);
    if (brokerErr != ERROR_SUCCESS) { mywin_set_last_error(brokerErr); return FALSE; }
    if (writeOp && !mywin_file_access_has_write(access)) { mywin_set_last_error(ERROR_ACCESS_DENIED); return FALSE; }
    if (!writeOp && !mywin_file_access_has_read(access)) { mywin_set_last_error(ERROR_ACCESS_DENIED); return FALSE; }
    if (!buffer && bytes) { mywin_set_last_error(ERROR_INVALID_PARAMETER); return FALSE; }

    MyWinAsyncFileIo* r = (MyWinAsyncFileIo*)calloc(1, sizeof(*r));
    if (!r) { mywin_set_last_error(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    r->hFile = hFile;
    r->write = writeOp;
    r->userBuffer = buffer;
    r->ioBuffer = buffer;
    r->bytes = bytes;
    r->ov = ov;
    r->completion = completion;
    r->apcRecord = completion ? MyWinEnsureCurrentThreadApcRecord() : NULL;
    r->issuer = pthread_self();
    r->state = MYWIN_IO_STATE_PENDING;
    r->cancelReadFd = -1;
    r->cancelWriteFd = -1;
    if (!writeOp && bytes) {
        r->ioBuffer = calloc(1, (size_t)bytes);
        if (!r->ioBuffer) { free(r); mywin_set_last_error(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    }
    if (!mywin_prepare_cancel_wakeup(r, isPipe)) {
        if (r->ioBuffer && r->ioBuffer != r->userBuffer) free(r->ioBuffer);
        free(r);
        mywin_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    ov->Internal = ERROR_IO_PENDING;
    ov->InternalHigh = 0;
    if (!mywin_io_register_request(r)) {
        mywin_io_close_cancel_wakeup(r);
        if (r->ioBuffer && r->ioBuffer != r->userBuffer) free(r->ioBuffer);
        free(r);
        ov->Internal = ERROR_NOT_ENOUGH_MEMORY;
        mywin_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    if (!mywin_io_pool_submit(r) && !mywin_io_spawn_fallback_thread(r)) {
        mywin_io_unregister_request(r);
        mywin_io_close_cancel_wakeup(r);
        if (r->ioBuffer && r->ioBuffer != r->userBuffer) free(r->ioBuffer);
        free(r);
        ov->Internal = ERROR_NOT_ENOUGH_MEMORY;
        mywin_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    return TRUE;
}

BOOL ReadFile(HANDLE hFile, LPVOID lpBuffer, DWORD nNumberOfBytesToRead, LPDWORD lpNumberOfBytesRead, LPVOID lpOverlapped)
{
    if (lpNumberOfBytesRead) *lpNumberOfBytesRead = 0;
    LPOVERLAPPED ov = (LPOVERLAPPED)lpOverlapped;
    int idx = mywin_file_handle_index(hFile);
    pthread_mutex_lock(&g_FileApiLock);
    DWORD flags = (idx >= 0 && idx < MYWIN_MAX_FILE_HANDLES && g_FileHandles[idx].used) ? g_FileHandles[idx].flags : 0;
    pthread_mutex_unlock(&g_FileApiLock);
    if (ov && (flags & FILE_FLAG_OVERLAPPED)) {
        if (!mywin_start_async_file_io(hFile, FALSE, lpBuffer, nNumberOfBytesToRead, ov, NULL)) return FALSE;
        mywin_set_last_error(ERROR_IO_PENDING);
        return FALSE;
    }
    DWORD got = 0;
    DWORD err = mywin_do_file_io(hFile, FALSE, lpBuffer, nNumberOfBytesToRead, ov, &got);
    if (lpNumberOfBytesRead) *lpNumberOfBytesRead = got;
    if (ov) { ov->Internal = err; ov->InternalHigh = got; mywin_signal_overlapped_event_for_file(hFile, ov); mywin_post_iocp_for_file(hFile, got, ov, err); }
    mywin_set_last_error(err);
    return err == ERROR_SUCCESS;
}

BOOL WriteFile(HANDLE hFile, LPCVOID lpBuffer, DWORD nNumberOfBytesToWrite, LPDWORD lpNumberOfBytesWritten, LPVOID lpOverlapped)
{
    if (lpNumberOfBytesWritten) *lpNumberOfBytesWritten = 0;
    LPOVERLAPPED ov = (LPOVERLAPPED)lpOverlapped;
    int idx = mywin_file_handle_index(hFile);
    pthread_mutex_lock(&g_FileApiLock);
    DWORD flags = (idx >= 0 && idx < MYWIN_MAX_FILE_HANDLES && g_FileHandles[idx].used) ? g_FileHandles[idx].flags : 0;
    pthread_mutex_unlock(&g_FileApiLock);
    if (ov && (flags & FILE_FLAG_OVERLAPPED)) {
        if (!mywin_start_async_file_io(hFile, TRUE, (LPVOID)lpBuffer, nNumberOfBytesToWrite, ov, NULL)) return FALSE;
        mywin_set_last_error(ERROR_IO_PENDING);
        return FALSE;
    }
    DWORD got = 0;
    DWORD err = mywin_do_file_io(hFile, TRUE, (LPVOID)lpBuffer, nNumberOfBytesToWrite, ov, &got);
    if (lpNumberOfBytesWritten) *lpNumberOfBytesWritten = got;
    if (ov) { ov->Internal = err; ov->InternalHigh = got; mywin_signal_overlapped_event_for_file(hFile, ov); mywin_post_iocp_for_file(hFile, got, ov, err); }
    mywin_set_last_error(err);
    return err == ERROR_SUCCESS;
}

BOOL ReadFileEx(HANDLE hFile, LPVOID lpBuffer, DWORD nNumberOfBytesToRead, LPOVERLAPPED lpOverlapped, LPOVERLAPPED_COMPLETION_ROUTINE lpCompletionRoutine)
{
    if (!lpOverlapped || !lpCompletionRoutine) { mywin_set_last_error(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!mywin_start_async_file_io(hFile, FALSE, lpBuffer, nNumberOfBytesToRead, lpOverlapped, lpCompletionRoutine)) return FALSE;
    mywin_set_last_error(ERROR_SUCCESS);
    return TRUE;
}

BOOL WriteFileEx(HANDLE hFile, LPCVOID lpBuffer, DWORD nNumberOfBytesToWrite, LPOVERLAPPED lpOverlapped, LPOVERLAPPED_COMPLETION_ROUTINE lpCompletionRoutine)
{
    if (!lpOverlapped || !lpCompletionRoutine) { mywin_set_last_error(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!mywin_start_async_file_io(hFile, TRUE, (LPVOID)lpBuffer, nNumberOfBytesToWrite, lpOverlapped, lpCompletionRoutine)) return FALSE;
    mywin_set_last_error(ERROR_SUCCESS);
    return TRUE;
}

BOOL GetOverlappedResult(HANDLE hFile, LPOVERLAPPED lpOverlapped, LPDWORD lpNumberOfBytesTransferred, BOOL bWait)
{
    (void)hFile;
    if (lpNumberOfBytesTransferred) *lpNumberOfBytesTransferred = 0;
    if (!lpOverlapped) { mywin_set_last_error(ERROR_INVALID_PARAMETER); return FALSE; }
    while (__atomic_load_n(&lpOverlapped->Internal, __ATOMIC_ACQUIRE) == ERROR_IO_PENDING) {
        if (!bWait) { mywin_set_last_error(ERROR_IO_INCOMPLETE); return FALSE; }
        if (lpOverlapped->hEvent) WaitForSingleObject(lpOverlapped->hEvent, 10);
        else Sleep(1);
    }
    if (lpNumberOfBytesTransferred) *lpNumberOfBytesTransferred = (DWORD)lpOverlapped->InternalHigh;
    mywin_set_last_error((DWORD)lpOverlapped->Internal);
    return lpOverlapped->Internal == ERROR_SUCCESS;
}

BOOL GetOverlappedResultEx(HANDLE hFile, LPOVERLAPPED lpOverlapped,
                           LPDWORD lpNumberOfBytesTransferred, DWORD dwMilliseconds,
                           BOOL bAlertable)
{
    (void)hFile;
    if (lpNumberOfBytesTransferred) *lpNumberOfBytesTransferred = 0;
    if (!lpOverlapped) { mywin_set_last_error(ERROR_INVALID_PARAMETER); return FALSE; }

    ULONGLONG start = GetTickCount64();
    for (;;) {
        DWORD status = (DWORD)__atomic_load_n(&lpOverlapped->Internal, __ATOMIC_ACQUIRE);
        if (status != ERROR_IO_PENDING) {
            if (lpNumberOfBytesTransferred)
                *lpNumberOfBytesTransferred = (DWORD)lpOverlapped->InternalHigh;
            mywin_set_last_error(status);
            return status == ERROR_SUCCESS;
        }

        if (dwMilliseconds == 0u) {
            mywin_set_last_error(WAIT_TIMEOUT);
            return FALSE;
        }

        DWORD waitSlice = 10u;
        if (dwMilliseconds != INFINITE) {
            ULONGLONG elapsed = GetTickCount64() - start;
            if (elapsed >= (ULONGLONG)dwMilliseconds) {
                mywin_set_last_error(WAIT_TIMEOUT);
                return FALSE;
            }
            DWORD remain = (DWORD)((ULONGLONG)dwMilliseconds - elapsed);
            if (remain < waitSlice) waitSlice = remain ? remain : 1u;
        }

        DWORD waitResult = lpOverlapped->hEvent
            ? WaitForSingleObjectEx(lpOverlapped->hEvent, waitSlice, bAlertable)
            : SleepEx(waitSlice, bAlertable);
        if (bAlertable && waitResult == WAIT_IO_COMPLETION) {
            mywin_set_last_error(WAIT_IO_COMPLETION);
            return FALSE;
        }
    }
}

/* v742: ConnectNamedPipe participates in the same myOS-side I/O
   authority model as ReadFile/WriteFile.  The POSIX listener is only a
   backend; the Win32 completion is published exactly once through this
   request object, with CancelIo able to disqualify pending connects. */
#define MYWIN_MAX_PIPE_CONNECT_REQUESTS 128

typedef struct MyWinPipeConnectIo {
    HANDLE hPipe;
    LPOVERLAPPED ov;
    pthread_t issuer;
    volatile LONG state;
    int cancelReadFd;
    int cancelWriteFd;
} MyWinPipeConnectIo;

static pthread_mutex_t g_MyWinPipeConnectLock = PTHREAD_MUTEX_INITIALIZER;
static MyWinPipeConnectIo* g_MyWinPipeConnectRequests[MYWIN_MAX_PIPE_CONNECT_REQUESTS];

static BOOL mywin_pipe_connect_register(MyWinPipeConnectIo* r)
{
    BOOL ok = FALSE;
    pthread_mutex_lock(&g_MyWinPipeConnectLock);
    for (int i = 0; i < MYWIN_MAX_PIPE_CONNECT_REQUESTS; ++i) {
        if (!g_MyWinPipeConnectRequests[i]) { g_MyWinPipeConnectRequests[i] = r; ok = TRUE; break; }
    }
    pthread_mutex_unlock(&g_MyWinPipeConnectLock);
    return ok;
}

static void mywin_pipe_connect_unregister(MyWinPipeConnectIo* r)
{
    pthread_mutex_lock(&g_MyWinPipeConnectLock);
    for (int i = 0; i < MYWIN_MAX_PIPE_CONNECT_REQUESTS; ++i) {
        if (g_MyWinPipeConnectRequests[i] == r) { g_MyWinPipeConnectRequests[i] = NULL; break; }
    }
    pthread_mutex_unlock(&g_MyWinPipeConnectLock);
}

static void mywin_pipe_connect_close_cancel(MyWinPipeConnectIo* r)
{
    if (!r) return;
    if (r->cancelReadFd >= 0) { close(r->cancelReadFd); r->cancelReadFd = -1; }
    if (r->cancelWriteFd >= 0) { close(r->cancelWriteFd); r->cancelWriteFd = -1; }
}

static BOOL mywin_pipe_connect_prepare_cancel(MyWinPipeConnectIo* r)
{
    r->cancelReadFd = -1;
    r->cancelWriteFd = -1;
    int fds[2];
    if (pipe(fds) != 0) return FALSE;
    r->cancelReadFd = fds[0];
    r->cancelWriteFd = fds[1];
    int fl = fcntl(r->cancelReadFd, F_GETFL, 0);
    if (fl >= 0) (void)fcntl(r->cancelReadFd, F_SETFL, fl | O_NONBLOCK);
    fl = fcntl(r->cancelWriteFd, F_GETFL, 0);
    if (fl >= 0) (void)fcntl(r->cancelWriteFd, F_SETFL, fl | O_NONBLOCK);
    return TRUE;
}

static void mywin_pipe_connect_publish(MyWinPipeConnectIo* r, DWORD status)
{
    if (!r || !r->ov) return;
    r->ov->Internal = (ULONG_PTR)status;
    r->ov->InternalHigh = 0;
    mywin_signal_overlapped_event_for_file(r->hPipe, r->ov);
    mywin_post_iocp_for_file_ex(r->hPipe, 0, r->ov, status, TRUE);
}

static BOOL mywin_pipe_connect_snapshot(HANDLE hPipe, int* fdOut)
{
    int idx = mywin_file_handle_index(hPipe);
    if (idx < 0 || idx >= MYWIN_MAX_FILE_HANDLES) return FALSE;
    pthread_mutex_lock(&g_FileApiLock);
    BOOL ok = g_FileHandles[idx].used && g_FileHandles[idx].isPipe &&
              g_FileHandles[idx].pipeListener && !g_FileHandles[idx].pipeConnected &&
              g_FileHandles[idx].fd >= 0;
    if (ok && fdOut) *fdOut = g_FileHandles[idx].fd;
    pthread_mutex_unlock(&g_FileApiLock);
    return ok;
}

static DWORD mywin_pipe_connect_apply(MyWinPipeConnectIo* r, int cfd)
{
    int idx = mywin_file_handle_index(r->hPipe);
    if (idx < 0 || idx >= MYWIN_MAX_FILE_HANDLES) { close(cfd); return ERROR_INVALID_HANDLE; }
    int oldfd = -1;
    char sockPath[PATH_MAX]; sockPath[0] = 0;
    pthread_mutex_lock(&g_FileApiLock);
    if (!g_FileHandles[idx].used || !g_FileHandles[idx].isPipe ||
        !g_FileHandles[idx].pipeListener || g_FileHandles[idx].pipeConnected) {
        pthread_mutex_unlock(&g_FileApiLock);
        close(cfd);
        return ERROR_INVALID_HANDLE;
    }
    oldfd = g_FileHandles[idx].fd;
    mywin_copy_trunc(sockPath, sizeof(sockPath), g_FileHandles[idx].pipeSockPath);
    g_FileHandles[idx].fd = cfd;
    g_FileHandles[idx].pipeListener = FALSE;
    g_FileHandles[idx].pipeConnected = TRUE;
    pthread_mutex_unlock(&g_FileApiLock);
    if (oldfd >= 0) close(oldfd);
    mywin_pipe_write_state(sockPath, MYWIN_PIPE_STATE_CONNECTED);
    return ERROR_SUCCESS;
}

static void mywin_pipe_connect_complete_error(MyWinPipeConnectIo* r, DWORD status)
{
    if (__sync_bool_compare_and_swap(&r->state, MYWIN_IO_STATE_RUNNING, MYWIN_IO_STATE_COMPLETED))
        mywin_pipe_connect_publish(r, status);
}

static void* mywin_pipe_connect_worker(void* arg)
{
    MyWinPipeConnectIo* r = (MyWinPipeConnectIo*)arg;
    if (!__sync_bool_compare_and_swap(&r->state, MYWIN_IO_STATE_PENDING, MYWIN_IO_STATE_RUNNING)) {
        mywin_pipe_connect_unregister(r);
        mywin_pipe_connect_close_cancel(r);
        free(r);
        return NULL;
    }
    int fd = -1;
    if (!mywin_pipe_connect_snapshot(r->hPipe, &fd)) {
        mywin_pipe_connect_complete_error(r, ERROR_INVALID_HANDLE);
        mywin_pipe_connect_unregister(r);
        mywin_pipe_connect_close_cancel(r);
        free(r);
        return NULL;
    }

    for (;;) {
        LONG st = __atomic_load_n(&r->state, __ATOMIC_ACQUIRE);
        if (st == MYWIN_IO_STATE_CANCELLED) break;
        struct pollfd pfds[2];
        pfds[0].fd = fd; pfds[0].events = POLLIN; pfds[0].revents = 0;
        pfds[1].fd = r->cancelReadFd; pfds[1].events = POLLIN; pfds[1].revents = 0;
        int pr = poll(pfds, r->cancelReadFd >= 0 ? 2 : 1, -1);
        if (pr < 0) {
            if (errno == EINTR) continue;
            mywin_pipe_connect_complete_error(r, mywin_errno_to_winerr(errno));
            break;
        }
        if (r->cancelReadFd >= 0 && (pfds[1].revents & POLLIN)) break;
        st = __atomic_load_n(&r->state, __ATOMIC_ACQUIRE);
        if (st == MYWIN_IO_STATE_CANCELLED) break;
        if (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            mywin_pipe_connect_complete_error(r, ERROR_INVALID_HANDLE);
            break;
        }
        if (pfds[0].revents & POLLIN) {
            int cfd = accept(fd, NULL, NULL);
            if (cfd < 0) {
                mywin_pipe_connect_complete_error(r, mywin_errno_to_winerr(errno));
                break;
            }
            if (!__sync_bool_compare_and_swap(&r->state, MYWIN_IO_STATE_RUNNING, MYWIN_IO_STATE_COMPLETED)) {
                close(cfd);
                break;
            }
            DWORD status = mywin_pipe_connect_apply(r, cfd);
            mywin_pipe_connect_publish(r, status);
            break;
        }
    }

    mywin_pipe_connect_unregister(r);
    mywin_pipe_connect_close_cancel(r);
    free(r);
    return NULL;
}

static BOOL mywin_start_overlapped_pipe_connect(HANDLE hPipe, LPOVERLAPPED ov)
{
    if (!ov) { mywin_set_last_error(ERROR_INVALID_PARAMETER); return FALSE; }
    int fd = -1;
    if (!mywin_pipe_connect_snapshot(hPipe, &fd)) { (void)fd; mywin_set_last_error(ERROR_INVALID_HANDLE); return FALSE; }
    MyWinPipeConnectIo* r = (MyWinPipeConnectIo*)calloc(1, sizeof(*r));
    if (!r) { mywin_set_last_error(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    r->hPipe = hPipe;
    r->ov = ov;
    r->issuer = pthread_self();
    r->state = MYWIN_IO_STATE_PENDING;
    if (!mywin_pipe_connect_prepare_cancel(r)) { free(r); mywin_set_last_error(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    ov->Internal = ERROR_IO_PENDING;
    ov->InternalHigh = 0;
    if (!mywin_pipe_connect_register(r)) {
        mywin_pipe_connect_close_cancel(r);
        free(r);
        ov->Internal = ERROR_NOT_ENOUGH_MEMORY;
        mywin_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    pthread_t th;
    if (pthread_create(&th, NULL, mywin_pipe_connect_worker, r) != 0) {
        mywin_pipe_connect_unregister(r);
        mywin_pipe_connect_close_cancel(r);
        free(r);
        ov->Internal = ERROR_NOT_ENOUGH_MEMORY;
        mywin_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    pthread_detach(th);
    mywin_set_last_error(ERROR_IO_PENDING);
    return FALSE;
}

static BOOL mywin_pipe_connect_cancel_one_locked(MyWinPipeConnectIo* r)
{
    if (!r) return FALSE;
    BOOL won = __sync_bool_compare_and_swap(&r->state, MYWIN_IO_STATE_PENDING, MYWIN_IO_STATE_CANCELLED) ||
               __sync_bool_compare_and_swap(&r->state, MYWIN_IO_STATE_RUNNING, MYWIN_IO_STATE_CANCELLED);
    if (!won) return FALSE;
    if (r->cancelWriteFd >= 0) {
        unsigned char b = 0x42u;
        mywin_write_cancel_wakeup_byte(r->cancelWriteFd, b);
    }
    mywin_pipe_connect_publish(r, ERROR_OPERATION_ABORTED);
    return TRUE;
}

static DWORD mywin_cancel_io_common(HANDLE hFile, LPOVERLAPPED ovFilter, BOOL currentThreadOnly)
{
    if (mywin_fd_from_handle(hFile) < 0) return ERROR_INVALID_HANDLE;

    BOOL matched = FALSE;
    pthread_t self = pthread_self();
    pthread_mutex_lock(&g_MyWinIoRequestLock);
    for (int i = 0; i < MYWIN_MAX_IO_REQUESTS; ++i) {
        MyWinAsyncFileIo* r = g_MyWinIoRequests[i];
        if (!r || r->hFile != hFile) continue;
        if (currentThreadOnly && !pthread_equal(r->issuer, self)) continue;
        if (ovFilter && r->ov != ovFilter) continue;
        if (mywin_io_cancel_one_locked(r)) matched = TRUE;
    }
    pthread_mutex_unlock(&g_MyWinIoRequestLock);

    pthread_mutex_lock(&g_MyWinPipeConnectLock);
    for (int i = 0; i < MYWIN_MAX_PIPE_CONNECT_REQUESTS; ++i) {
        MyWinPipeConnectIo* r = g_MyWinPipeConnectRequests[i];
        if (!r || r->hPipe != hFile) continue;
        if (currentThreadOnly && !pthread_equal(r->issuer, self)) continue;
        if (ovFilter && r->ov != ovFilter) continue;
        if (mywin_pipe_connect_cancel_one_locked(r)) matched = TRUE;
    }
    pthread_mutex_unlock(&g_MyWinPipeConnectLock);

    return matched ? ERROR_SUCCESS : ERROR_NOT_FOUND;
}

BOOL CancelIo(HANDLE hFile)
{
    DWORD status = mywin_cancel_io_common(hFile, NULL, TRUE);
    if (status == ERROR_INVALID_HANDLE) { mywin_set_last_error(status); return FALSE; }
    /* MSDN shape: CancelIo is thread-scoped and succeeds for a valid handle even
       when the calling thread has no cancellable request queued. */
    mywin_set_last_error(ERROR_SUCCESS);
    return TRUE;
}

BOOL CancelIoEx(HANDLE hFile, LPOVERLAPPED lpOverlapped)
{
    DWORD status = mywin_cancel_io_common(hFile, lpOverlapped, FALSE);
    mywin_set_last_error(status);
    return status == ERROR_SUCCESS;
}

HANDLE CreateNamedPipeA(LPCSTR lpName, DWORD dwOpenMode, DWORD dwPipeMode, DWORD nMaxInstances,
                        DWORD nOutBufferSize, DWORD nInBufferSize, DWORD nDefaultTimeOut,
                        LPSECURITY_ATTRIBUTES lpSecurityAttributes)
{
    (void)nOutBufferSize; (void)nInBufferSize;
    char basePath[PATH_MAX];
    if (!mywin_pipe_socket_path(lpName, basePath, sizeof(basePath))) return INVALID_HANDLE_VALUE;
    DWORD maxInst = mywin_pipe_effective_max_instances(nMaxInstances ? nMaxInstances : 1u);
    BOOL firstPipeInstance = (dwOpenMode & FILE_FLAG_FIRST_PIPE_INSTANCE) ? TRUE : FALSE;
    int fd = -1;
    DWORD lastPipeCreateErr = ERROR_PIPE_BUSY;
    char sockPath[PATH_MAX]; sockPath[0] = 0;
    DWORD searchMax = firstPipeInstance ? 1u : maxInst;
    for (DWORD inst = 0; inst < searchMax; ++inst) {
        mywin_pipe_instance_path(basePath, inst, sockPath, sizeof(sockPath));
        fd = mywin_pipe_listen_socket(sockPath);
        if (fd >= 0) break;
        if (errno == EADDRINUSE || errno == EEXIST || errno == EACCES) {
            lastPipeCreateErr = firstPipeInstance ? ERROR_ACCESS_DENIED : ERROR_PIPE_BUSY;
            if (firstPipeInstance) break;
            continue;
        }
        lastPipeCreateErr = mywin_errno_to_winerr(errno);
        break;
    }
    if (fd < 0) { mywin_set_last_error(lastPipeCreateErr); return INVALID_HANDLE_VALUE; }
    chmod(sockPath, (lpSecurityAttributes && lpSecurityAttributes->lpSecurityDescriptor) ? 0600 : 0666);
    mywin_pipe_write_meta(basePath, dwPipeMode, maxInst, nDefaultTimeOut);
    mywin_pipe_write_state(sockPath, MYWIN_PIPE_STATE_LISTENING);
    DWORD access = GENERIC_READ | GENERIC_WRITE;
    if ((dwOpenMode & PIPE_ACCESS_INBOUND) == PIPE_ACCESS_INBOUND && !(dwOpenMode & PIPE_ACCESS_OUTBOUND)) access = GENERIC_READ;
    else if ((dwOpenMode & PIPE_ACCESS_OUTBOUND) == PIPE_ACCESS_OUTBOUND && !(dwOpenMode & PIPE_ACCESS_INBOUND)) access = GENERIC_WRITE;
    ULONGLONG pipeObjectId = 0u, pipeGrantId = 0u;
    DWORD pipeRefKind = MYOS_OBJECT_NAMESPACE_REF_KIND_ANY;
    if (!mywin_pipe_authority_create_or_open_grant(lpName, access,
            &pipeObjectId, &pipeGrantId, &pipeRefKind)) {
        DWORD err = GetLastError();
        close(fd);
        unlink(sockPath);
        mywin_pipe_unlink_state(sockPath);
        mywin_set_last_error(err);
        return INVALID_HANDLE_VALUE;
    }
    BOOL inherit = (lpSecurityAttributes && lpSecurityAttributes->bInheritHandle) ? TRUE : FALSE;
    HANDLE h = mywin_alloc_file_handle_from_fd(fd, access, FILE_SHARE_READ|FILE_SHARE_WRITE, dwOpenMode, lpName ? lpName : "", inherit);
    if (h == INVALID_HANDLE_VALUE) {
        mywin_pipe_authority_release_grant(lpName, pipeObjectId, pipeGrantId, pipeRefKind, access);
        close(fd);
        unlink(sockPath);
        mywin_pipe_unlink_state(sockPath);
        mywin_set_last_error(ERROR_TOO_MANY_OPEN_FILES);
        return INVALID_HANDLE_VALUE;
    }
    int idx = mywin_file_handle_index(h);
    pthread_mutex_lock(&g_FileApiLock);
    g_FileHandles[idx].pipeNamespaceObjectId = pipeObjectId;
    g_FileHandles[idx].pipeNamespaceGrantId = pipeGrantId;
    g_FileHandles[idx].pipeNamespaceRefKind = pipeRefKind;
    g_FileHandles[idx].pipeNamespaceGrantedAccess = access;
    g_FileHandles[idx].isPipe = TRUE;
    g_FileHandles[idx].pipeServer = TRUE;
    g_FileHandles[idx].pipeListener = TRUE;
    g_FileHandles[idx].pipeMode = dwPipeMode;
    g_FileHandles[idx].pipeMaxInstances = maxInst;
    g_FileHandles[idx].pipeDefaultTimeout = nDefaultTimeOut;
    g_FileHandles[idx].pipeTypeMessage = (dwPipeMode & PIPE_TYPE_MESSAGE) ? TRUE : FALSE;
    g_FileHandles[idx].pipeReadModeMessage = (dwPipeMode & PIPE_READMODE_MESSAGE) ? TRUE : FALSE;
    mywin_copy_trunc(g_FileHandles[idx].pipeSockPath, sizeof(g_FileHandles[idx].pipeSockPath), sockPath);
    mywin_copy_trunc(g_FileHandles[idx].pipeBasePath, sizeof(g_FileHandles[idx].pipeBasePath), basePath);
    pthread_mutex_unlock(&g_FileApiLock);
    if (!mywin_pipe_authority_bind_handle(h, 0u)) {
        DWORD err = GetLastError() ? GetLastError() : ERROR_INVALID_HANDLE;
        (void)mywin_close_fileapi_handle(h);
        mywin_set_last_error(err);
        return INVALID_HANDLE_VALUE;
    }
    mywin_set_last_error(ERROR_SUCCESS);
    return h;
}

HANDLE CreateNamedPipeW(LPCWSTR lpName, DWORD dwOpenMode, DWORD dwPipeMode, DWORD nMaxInstances,
                        DWORD nOutBufferSize, DWORD nInBufferSize, DWORD nDefaultTimeOut,
                        LPSECURITY_ATTRIBUTES lpSecurityAttributes)
{
    char name[PATH_MAX]; mywin_path_from_w(lpName, name, sizeof(name));
    return CreateNamedPipeA(name, dwOpenMode, dwPipeMode, nMaxInstances, nOutBufferSize, nInBufferSize, nDefaultTimeOut, lpSecurityAttributes);
}

BOOL ConnectNamedPipe(HANDLE hNamedPipe, LPOVERLAPPED lpOverlapped)
{
    DWORD brokerErr = mywin_pipe_authority_access_check(hNamedPipe, 0u);
    if (brokerErr != ERROR_SUCCESS) { mywin_set_last_error(brokerErr); return FALSE; }
    int idx = mywin_file_handle_index(hNamedPipe);
    if (idx < 0 || idx >= MYWIN_MAX_FILE_HANDLES || !g_FileHandles[idx].used || !g_FileHandles[idx].isPipe) { mywin_set_last_error(ERROR_INVALID_HANDLE); return FALSE; }
    if (g_FileHandles[idx].pipeConnected) { mywin_set_last_error(ERROR_PIPE_CONNECTED); return FALSE; }
    if (!g_FileHandles[idx].pipeListener) { mywin_set_last_error(ERROR_INVALID_FUNCTION); return FALSE; }
    if (lpOverlapped) return mywin_start_overlapped_pipe_connect(hNamedPipe, lpOverlapped);
    int cfd = accept(g_FileHandles[idx].fd, NULL, NULL);
    if (cfd < 0) { mywin_set_last_error(mywin_errno_to_winerr(errno)); return FALSE; }
    char stateSockPath[PATH_MAX];
    mywin_copy_trunc(stateSockPath, sizeof(stateSockPath), g_FileHandles[idx].pipeSockPath);
    close(g_FileHandles[idx].fd);
    g_FileHandles[idx].fd = cfd;
    g_FileHandles[idx].pipeListener = FALSE;
    g_FileHandles[idx].pipeConnected = TRUE;
    mywin_pipe_write_state(stateSockPath, MYWIN_PIPE_STATE_CONNECTED);
    mywin_set_last_error(ERROR_SUCCESS);
    return TRUE;
}

BOOL DisconnectNamedPipe(HANDLE hNamedPipe)
{
    DWORD brokerErr = mywin_pipe_authority_access_check(hNamedPipe, 0u);
    if (brokerErr != ERROR_SUCCESS) { mywin_set_last_error(brokerErr); return FALSE; }
    int idx = mywin_file_handle_index(hNamedPipe);
    if (idx < 0 || idx >= MYWIN_MAX_FILE_HANDLES || !g_FileHandles[idx].used || !g_FileHandles[idx].isPipe) { mywin_set_last_error(ERROR_INVALID_HANDLE); return FALSE; }
    char stateSockPath[PATH_MAX];
    mywin_copy_trunc(stateSockPath, sizeof(stateSockPath), g_FileHandles[idx].pipeSockPath);
    if (g_FileHandles[idx].fd >= 0) close(g_FileHandles[idx].fd);
    unlink(stateSockPath);
    mywin_pipe_unlink_state(stateSockPath);
    int fd = mywin_pipe_listen_socket(stateSockPath);
    if (fd < 0) { g_FileHandles[idx].fd = -1; mywin_set_last_error(mywin_errno_to_winerr(errno)); return FALSE; }
    g_FileHandles[idx].fd = fd;
    g_FileHandles[idx].pipeListener = TRUE;
    g_FileHandles[idx].pipeConnected = FALSE;
    mywin_pipe_write_state(stateSockPath, MYWIN_PIPE_STATE_LISTENING);
    mywin_set_last_error(ERROR_SUCCESS);
    return TRUE;
}

BOOL WaitNamedPipeA(LPCSTR lpNamedPipeName, DWORD nTimeOut)
{
    char basePath[PATH_MAX];
    if (!mywin_pipe_socket_path(lpNamedPipeName, basePath, sizeof(basePath))) return FALSE;
    char meta[PATH_MAX];
    mywin_pipe_meta_path(basePath, meta, sizeof(meta));
    if (access(meta, F_OK) != 0) { mywin_set_last_error(ERROR_FILE_NOT_FOUND); return FALSE; }
    DWORD mode = PIPE_WAIT, maxInst = 1, timeout = 0;
    (void)mode;
    mywin_pipe_read_meta(basePath, &mode, &maxInst, &timeout);
    DWORD effectiveTimeout = mywin_pipe_effective_wait_timeout(nTimeOut, timeout);
    ULONGLONG start = GetTickCount64();
    for (;;) {
        if (mywin_pipe_any_listening_instance_path(basePath, maxInst, NULL, 0)) { mywin_set_last_error(ERROR_SUCCESS); return TRUE; }
        DWORD missErr = (access(meta, F_OK) == 0) ? ERROR_PIPE_BUSY : ERROR_FILE_NOT_FOUND;
        if (nTimeOut == NMPWAIT_NOWAIT) { mywin_set_last_error(missErr); return FALSE; }
        if (missErr == ERROR_FILE_NOT_FOUND) { mywin_set_last_error(ERROR_FILE_NOT_FOUND); return FALSE; }
        if (effectiveTimeout != NMPWAIT_WAIT_FOREVER && (GetTickCount64() - start) >= effectiveTimeout) {
            mywin_set_last_error(ERROR_SEM_TIMEOUT);
            return FALSE;
        }
        Sleep(10);
    }
}

BOOL WaitNamedPipeW(LPCWSTR lpNamedPipeName, DWORD nTimeOut)
{
    char name[PATH_MAX]; mywin_path_from_w(lpNamedPipeName, name, sizeof(name));
    return WaitNamedPipeA(name, nTimeOut);
}

BOOL SetNamedPipeHandleState(HANDLE hNamedPipe, LPDWORD lpMode, LPDWORD lpMaxCollectionCount, LPDWORD lpCollectDataTimeout)
{
    (void)lpMaxCollectionCount;
    (void)lpCollectDataTimeout;
    DWORD brokerErr = mywin_pipe_authority_access_check(hNamedPipe, 0u);
    if (brokerErr != ERROR_SUCCESS) { mywin_set_last_error(brokerErr); return FALSE; }
    int idx = mywin_file_handle_index(hNamedPipe);
    if (idx < 0 || idx >= MYWIN_MAX_FILE_HANDLES || !g_FileHandles[idx].used || !g_FileHandles[idx].isPipe) { mywin_set_last_error(ERROR_INVALID_HANDLE); return FALSE; }
    if (lpMode) {
        pthread_mutex_lock(&g_FileApiLock);
        DWORD mode = *lpMode;
        BOOL wantMessage = (mode & PIPE_READMODE_MESSAGE) ? TRUE : FALSE;
        if (wantMessage && !g_FileHandles[idx].pipeTypeMessage) {
            pthread_mutex_unlock(&g_FileApiLock);
            mywin_set_last_error(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        BOOL wantNowait = (mode & PIPE_NOWAIT) ? TRUE : FALSE;
        int fd = g_FileHandles[idx].fd;
        g_FileHandles[idx].pipeReadModeMessage = wantMessage;
        g_FileHandles[idx].pipeMode = (g_FileHandles[idx].pipeMode & ~(PIPE_READMODE_MESSAGE|PIPE_NOWAIT)) |
                                      (wantMessage ? PIPE_READMODE_MESSAGE : 0u) |
                                      (wantNowait ? PIPE_NOWAIT : 0u);
        if (lpCollectDataTimeout) g_FileHandles[idx].pipeDefaultTimeout = *lpCollectDataTimeout;
        pthread_mutex_unlock(&g_FileApiLock);
        if (fd >= 0) { int fl = fcntl(fd, F_GETFL, 0); if (fl >= 0) (void)fcntl(fd, F_SETFL, wantNowait ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK)); }
    }
    mywin_set_last_error(ERROR_SUCCESS);
    return TRUE;
}

BOOL PeekNamedPipe(HANDLE hNamedPipe, LPVOID lpBuffer, DWORD nBufferSize, LPDWORD lpBytesRead, LPDWORD lpTotalBytesAvail, LPDWORD lpBytesLeftThisMessage)
{
    if (lpBytesRead) *lpBytesRead = 0;
    if (lpTotalBytesAvail) *lpTotalBytesAvail = 0;
    if (lpBytesLeftThisMessage) *lpBytesLeftThisMessage = 0;
    DWORD brokerErr = mywin_pipe_authority_access_check(hNamedPipe, GENERIC_READ);
    if (brokerErr != ERROR_SUCCESS) { mywin_set_last_error(brokerErr); return FALSE; }
    int idx = mywin_file_handle_index(hNamedPipe);
    if (idx < 0 || idx >= MYWIN_MAX_FILE_HANDLES || !g_FileHandles[idx].used || !g_FileHandles[idx].isPipe) { mywin_set_last_error(ERROR_INVALID_HANDLE); return FALSE; }
    pthread_mutex_lock(&g_FileApiLock);
    BOOL message = g_FileHandles[idx].pipeTypeMessage;
    BOOL readModeMessage = g_FileHandles[idx].pipeReadModeMessage;
    BYTE* pending = g_FileHandles[idx].pipeMsgBuf;
    DWORD pendingLen = g_FileHandles[idx].pipeMsgLen;
    DWORD pendingOff = g_FileHandles[idx].pipeMsgOff;
    int fd = g_FileHandles[idx].fd;
    if (message && pending && pendingOff < pendingLen) {
        DWORD avail = pendingLen - pendingOff;
        DWORD copy = nBufferSize < avail ? nBufferSize : avail;
        if (lpBuffer && copy) memcpy(lpBuffer, pending + pendingOff, copy);
        if (lpBytesRead) *lpBytesRead = copy;
        if (lpTotalBytesAvail) *lpTotalBytesAvail = avail;
        if (lpBytesLeftThisMessage) *lpBytesLeftThisMessage = readModeMessage ? (avail > copy ? avail - copy : 0) : 0;
        pthread_mutex_unlock(&g_FileApiLock);
        mywin_set_last_error(ERROR_SUCCESS);
        return TRUE;
    }
    pthread_mutex_unlock(&g_FileApiLock);
    if (message) {
        int availBytes = 0;
        if (ioctl(fd, FIONREAD, &availBytes) != 0) { mywin_set_last_error(mywin_errno_to_winerr(errno)); return FALSE; }
        if (availBytes < 4) { mywin_set_last_error(ERROR_SUCCESS); return TRUE; }
        BYTE hdr[4];
        DWORD st = mywin_pipe_read_exact_fd(fd, hdr, 4);
        if (st != ERROR_SUCCESS) { mywin_set_last_error(st); return FALSE; }
        DWORD msgLen = mywin_pipe_u32le_get(hdr);
        if (msgLen > (64u*1024u*1024u)) { mywin_set_last_error(ERROR_MORE_DATA); return FALSE; }
        BYTE* msg = NULL;
        if (msgLen) {
            msg = (BYTE*)malloc(msgLen);
            if (!msg) { mywin_set_last_error(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
            st = mywin_pipe_read_exact_fd(fd, msg, msgLen);
            if (st != ERROR_SUCCESS) { free(msg); mywin_set_last_error(st); return FALSE; }
        }
        pthread_mutex_lock(&g_FileApiLock);
        if (idx >= 0 && idx < MYWIN_MAX_FILE_HANDLES && g_FileHandles[idx].used) {
            free(g_FileHandles[idx].pipeMsgBuf);
            g_FileHandles[idx].pipeMsgBuf = msg;
            g_FileHandles[idx].pipeMsgLen = msgLen;
            g_FileHandles[idx].pipeMsgOff = 0;
            msg = NULL;
        }
        pthread_mutex_unlock(&g_FileApiLock);
        DWORD copy = nBufferSize < msgLen ? nBufferSize : msgLen;
        BYTE* pendingNow = NULL;
        pthread_mutex_lock(&g_FileApiLock);
        if (idx >= 0 && idx < MYWIN_MAX_FILE_HANDLES && g_FileHandles[idx].used) pendingNow = g_FileHandles[idx].pipeMsgBuf;
        if (lpBuffer && copy && pendingNow) memcpy(lpBuffer, pendingNow, copy);
        pthread_mutex_unlock(&g_FileApiLock);
        if (lpBytesRead) *lpBytesRead = copy;
        if (lpTotalBytesAvail) *lpTotalBytesAvail = msgLen;
        if (lpBytesLeftThisMessage) *lpBytesLeftThisMessage = readModeMessage ? (msgLen > copy ? msgLen - copy : 0) : 0;
        free(msg);
        mywin_set_last_error(ERROR_SUCCESS);
        return TRUE;
    }
    int avail = 0;
    if (ioctl(fd, FIONREAD, &avail) != 0) { mywin_set_last_error(mywin_errno_to_winerr(errno)); return FALSE; }
    if (lpTotalBytesAvail) *lpTotalBytesAvail = (DWORD)(avail < 0 ? 0 : avail);
    DWORD toRead = nBufferSize < (DWORD)avail ? nBufferSize : (DWORD)avail;
    if (lpBuffer && toRead) {
        ssize_t n = recv(fd, lpBuffer, toRead, MSG_PEEK);
        if (n < 0) { mywin_set_last_error(mywin_errno_to_winerr(errno)); return FALSE; }
        if (lpBytesRead) *lpBytesRead = (DWORD)n;
        if (lpBytesLeftThisMessage) *lpBytesLeftThisMessage = (DWORD)(avail > n ? avail - n : 0);
    }
    mywin_set_last_error(ERROR_SUCCESS);
    return TRUE;
}


static BOOL mywin_pipe_handle_state_common(HANDLE hNamedPipe, LPDWORD lpState, LPDWORD lpCurInstances,
                                           LPDWORD lpMaxCollectionCount, LPDWORD lpCollectDataTimeout,
                                           LPSTR lpUserName, DWORD nMaxUserNameSize)
{
    DWORD brokerErr = mywin_pipe_authority_access_check(hNamedPipe, 0u);
    if (brokerErr != ERROR_SUCCESS) { mywin_set_last_error(brokerErr); return FALSE; }
    int idx = mywin_file_handle_index(hNamedPipe);
    if (idx < 0 || idx >= MYWIN_MAX_FILE_HANDLES || !g_FileHandles[idx].used || !g_FileHandles[idx].isPipe) { mywin_set_last_error(ERROR_INVALID_HANDLE); return FALSE; }
    pthread_mutex_lock(&g_FileApiLock);
    if (lpState) *lpState = g_FileHandles[idx].pipeMode;
    if (lpCurInstances) *lpCurInstances = g_FileHandles[idx].pipeConnected ? 1u : 0u;
    if (lpMaxCollectionCount) *lpMaxCollectionCount = 0;
    if (lpCollectDataTimeout) *lpCollectDataTimeout = g_FileHandles[idx].pipeDefaultTimeout;
    pthread_mutex_unlock(&g_FileApiLock);
    if (lpUserName && nMaxUserNameSize) {
        const char* name = "local";
        size_t n = strlen(name);
        if (n >= nMaxUserNameSize) n = nMaxUserNameSize - 1u;
        memcpy(lpUserName, name, n);
        lpUserName[n] = 0;
    }
    mywin_set_last_error(ERROR_SUCCESS);
    return TRUE;
}

BOOL GetNamedPipeInfo(HANDLE hNamedPipe, LPDWORD lpFlags, LPDWORD lpOutBufferSize, LPDWORD lpInBufferSize, LPDWORD lpMaxInstances)
{
    DWORD brokerErr = mywin_pipe_authority_access_check(hNamedPipe, 0u);
    if (brokerErr != ERROR_SUCCESS) { mywin_set_last_error(brokerErr); return FALSE; }
    int idx = mywin_file_handle_index(hNamedPipe);
    if (idx < 0 || idx >= MYWIN_MAX_FILE_HANDLES || !g_FileHandles[idx].used || !g_FileHandles[idx].isPipe) { mywin_set_last_error(ERROR_INVALID_HANDLE); return FALSE; }
    pthread_mutex_lock(&g_FileApiLock);
    DWORD flags = 0;
    DWORD acc = g_FileHandles[idx].access;
    if ((acc & GENERIC_READ) && (acc & GENERIC_WRITE)) flags |= PIPE_ACCESS_DUPLEX;
    else if (acc & GENERIC_READ) flags |= PIPE_ACCESS_INBOUND;
    else if (acc & GENERIC_WRITE) flags |= PIPE_ACCESS_OUTBOUND;
    flags |= g_FileHandles[idx].pipeTypeMessage ? PIPE_TYPE_MESSAGE : PIPE_TYPE_BYTE;
    DWORD maxInst = g_FileHandles[idx].pipeMaxInstances ? g_FileHandles[idx].pipeMaxInstances : 1u;
    pthread_mutex_unlock(&g_FileApiLock);
    if (lpFlags) *lpFlags = flags;
    if (lpOutBufferSize) *lpOutBufferSize = 4096;
    if (lpInBufferSize) *lpInBufferSize = 4096;
    if (lpMaxInstances) *lpMaxInstances = maxInst;
    mywin_set_last_error(ERROR_SUCCESS);
    return TRUE;
}

BOOL GetNamedPipeHandleStateA(HANDLE hNamedPipe, LPDWORD lpState, LPDWORD lpCurInstances,
                              LPDWORD lpMaxCollectionCount, LPDWORD lpCollectDataTimeout,
                              LPSTR lpUserName, DWORD nMaxUserNameSize)
{
    return mywin_pipe_handle_state_common(hNamedPipe, lpState, lpCurInstances,
                                          lpMaxCollectionCount, lpCollectDataTimeout,
                                          lpUserName, nMaxUserNameSize);
}

BOOL GetNamedPipeHandleStateW(HANDLE hNamedPipe, LPDWORD lpState, LPDWORD lpCurInstances,
                              LPDWORD lpMaxCollectionCount, LPDWORD lpCollectDataTimeout,
                              LPWSTR lpUserName, DWORD nMaxUserNameSize)
{
    char nameA[64]; nameA[0] = 0;
    BOOL ok = mywin_pipe_handle_state_common(hNamedPipe, lpState, lpCurInstances,
                                             lpMaxCollectionCount, lpCollectDataTimeout,
                                             nameA, sizeof(nameA));
    if (ok && lpUserName && nMaxUserNameSize) MultiByteToWideChar(CP_UTF8, 0, nameA, -1, lpUserName, (int)nMaxUserNameSize);
    return ok;
}

BOOL TransactNamedPipe(HANDLE hNamedPipe, LPVOID lpInBuffer, DWORD nInBufferSize,
                       LPVOID lpOutBuffer, DWORD nOutBufferSize, LPDWORD lpBytesRead,
                       LPOVERLAPPED lpOverlapped)
{
    DWORD wrote = 0;
    if (lpBytesRead) *lpBytesRead = 0;
    if (!WriteFile(hNamedPipe, lpInBuffer, nInBufferSize, &wrote, lpOverlapped)) return FALSE;
    return ReadFile(hNamedPipe, lpOutBuffer, nOutBufferSize, lpBytesRead, lpOverlapped);
}

BOOL CallNamedPipeA(LPCSTR lpNamedPipeName, LPVOID lpInBuffer, DWORD nInBufferSize,
                    LPVOID lpOutBuffer, DWORD nOutBufferSize, LPDWORD lpBytesRead,
                    DWORD nTimeOut)
{
    if (lpBytesRead) *lpBytesRead = 0;
    if (!WaitNamedPipeA(lpNamedPipeName, nTimeOut)) return FALSE;
    HANDLE h = CreateFileA(lpNamedPipeName, GENERIC_READ|GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    BOOL ok = TransactNamedPipe(h, lpInBuffer, nInBufferSize, lpOutBuffer, nOutBufferSize, lpBytesRead, NULL);
    DWORD err = GetLastError();
    CloseHandle(h);
    mywin_set_last_error(err);
    return ok;
}

BOOL CallNamedPipeW(LPCWSTR lpNamedPipeName, LPVOID lpInBuffer, DWORD nInBufferSize,
                    LPVOID lpOutBuffer, DWORD nOutBufferSize, LPDWORD lpBytesRead,
                    DWORD nTimeOut)
{
    char name[PATH_MAX]; mywin_path_from_w(lpNamedPipeName, name, sizeof(name));
    return CallNamedPipeA(name, lpInBuffer, nInBufferSize, lpOutBuffer, nOutBufferSize, lpBytesRead, nTimeOut);
}


BOOL DeviceIoControl(HANDLE hDevice, DWORD dwIoControlCode, LPVOID lpInBuffer, DWORD nInBufferSize,
                     LPVOID lpOutBuffer, DWORD nOutBufferSize, LPDWORD lpBytesReturned, LPOVERLAPPED lpOverlapped)
{
    (void)lpInBuffer; (void)nInBufferSize; (void)lpOverlapped;
    if (lpBytesReturned) *lpBytesReturned = 0;
    int fd = mywin_fd_from_handle(hDevice);
    if (fd < 0) { mywin_set_last_error(ERROR_INVALID_HANDLE); return FALSE; }
    if (dwIoControlCode == IOCTL_DISK_GET_LENGTH_INFO) {
        if (!lpOutBuffer || nOutBufferSize < sizeof(GET_LENGTH_INFORMATION)) { mywin_set_last_error(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
        struct stat st; if (fstat(fd, &st) != 0) { mywin_set_last_error(mywin_errno_to_winerr(errno)); return FALSE; }
        ((GET_LENGTH_INFORMATION*)lpOutBuffer)->Length.QuadPart = (long long)st.st_size;
        if (lpBytesReturned) *lpBytesReturned = sizeof(GET_LENGTH_INFORMATION);
        mywin_set_last_error(ERROR_SUCCESS); return TRUE;
    }
    if (dwIoControlCode == FSCTL_PIPE_PEEK) {
        DWORD read = 0, avail = 0, left = 0;
        DWORD header = (DWORD)(sizeof(FILE_PIPE_PEEK_BUFFER) - 1u);
        if (!lpOutBuffer || nOutBufferSize < header) { mywin_set_last_error(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
        BYTE* data = ((BYTE*)lpOutBuffer) + header;
        DWORD dataCap = nOutBufferSize - header;
        if (!PeekNamedPipe(hDevice, data, dataCap, &read, &avail, &left)) return FALSE;
        FILE_PIPE_PEEK_BUFFER* peek = (FILE_PIPE_PEEK_BUFFER*)lpOutBuffer;
        peek->NamedPipeState = 0; peek->ReadDataAvailable = avail; peek->NumberOfMessages = avail ? 1u : 0u; peek->MessageLength = read + left;
        if (lpBytesReturned) *lpBytesReturned = header + read;
        mywin_set_last_error(ERROR_SUCCESS); return TRUE;
    }
    mywin_set_last_error(ERROR_INVALID_FUNCTION);
    return FALSE;
}

DWORD SetFilePointer(HANDLE hFile, LONG lDistanceToMove, LONG* lpDistanceToMoveHigh, DWORD dwMoveMethod)
{
    DWORD brokerErr = mywin_file_authority_access_check(hFile, 0u);
    if (brokerErr != ERROR_SUCCESS) { mywin_set_last_error(brokerErr); return MAXDWORD; }
    pthread_mutex_lock(&g_FileApiLock); int fd = mywin_fd_from_handle(hFile); pthread_mutex_unlock(&g_FileApiLock);
    if (fd < 0) { mywin_set_last_error(ERROR_INVALID_HANDLE); return MAXDWORD; }
    int wh = (dwMoveMethod == FILE_BEGIN) ? SEEK_SET : (dwMoveMethod == FILE_CURRENT ? SEEK_CUR : (dwMoveMethod == FILE_END ? SEEK_END : -1));
    if (wh < 0) { mywin_set_last_error(ERROR_INVALID_PARAMETER); return MAXDWORD; }
    long long off = lpDistanceToMoveHigh ? (((long long)(*lpDistanceToMoveHigh)) << 32) | (DWORD)lDistanceToMove : (long long)lDistanceToMove;
    off_t ret = lseek(fd, (off_t)off, wh);
    if (ret < 0) { mywin_set_last_error(mywin_errno_to_winerr(errno)); return MAXDWORD; }
    if (lpDistanceToMoveHigh) *lpDistanceToMoveHigh = (LONG)(((unsigned long long)ret) >> 32);
    mywin_set_last_error(ERROR_SUCCESS);
    return (DWORD)((unsigned long long)ret & 0xffffffffu);
}

DWORD GetFileSize(HANDLE hFile, LPDWORD lpFileSizeHigh)
{
    DWORD brokerErr = mywin_file_authority_access_check(hFile, 0u);
    if (brokerErr != ERROR_SUCCESS) { mywin_set_last_error(brokerErr); return MAXDWORD; }
    pthread_mutex_lock(&g_FileApiLock); int fd = mywin_fd_from_handle(hFile); pthread_mutex_unlock(&g_FileApiLock);
    if (fd < 0) { mywin_set_last_error(ERROR_INVALID_HANDLE); return MAXDWORD; }
    struct stat st; if (fstat(fd, &st) != 0) { mywin_set_last_error(mywin_errno_to_winerr(errno)); return MAXDWORD; }
    if (lpFileSizeHigh) *lpFileSizeHigh = (DWORD)(((unsigned long long)st.st_size) >> 32);
    mywin_set_last_error(ERROR_SUCCESS);
    return (DWORD)(((unsigned long long)st.st_size) & 0xffffffffu);
}

BOOL GetFileTime(HANDLE hFile, LPFILETIME lpCreationTime, LPFILETIME lpLastAccessTime, LPFILETIME lpLastWriteTime)
{
    DWORD brokerErr = mywin_file_authority_access_check(hFile, 0u);
    if (brokerErr != ERROR_SUCCESS) { mywin_set_last_error(brokerErr); return FALSE; }
    pthread_mutex_lock(&g_FileApiLock); int fd = mywin_fd_from_handle(hFile); pthread_mutex_unlock(&g_FileApiLock);
    if (fd < 0) { mywin_set_last_error(ERROR_INVALID_HANDLE); return FALSE; }
    struct stat st;
    if (fstat(fd, &st) != 0) { mywin_set_last_error(mywin_errno_to_winerr(errno)); return FALSE; }
#if defined(__APPLE__)
    if (lpCreationTime) mywin_filetime_from_timespec(st.st_ctimespec.tv_sec, st.st_ctimespec.tv_nsec, lpCreationTime);
    if (lpLastAccessTime) mywin_filetime_from_timespec(st.st_atimespec.tv_sec, st.st_atimespec.tv_nsec, lpLastAccessTime);
    if (lpLastWriteTime) mywin_filetime_from_timespec(st.st_mtimespec.tv_sec, st.st_mtimespec.tv_nsec, lpLastWriteTime);
#else
    if (lpCreationTime) mywin_filetime_from_timespec(st.st_ctim.tv_sec, st.st_ctim.tv_nsec, lpCreationTime);
    if (lpLastAccessTime) mywin_filetime_from_timespec(st.st_atim.tv_sec, st.st_atim.tv_nsec, lpLastAccessTime);
    if (lpLastWriteTime) mywin_filetime_from_timespec(st.st_mtim.tv_sec, st.st_mtim.tv_nsec, lpLastWriteTime);
#endif
    mywin_set_last_error(ERROR_SUCCESS);
    return TRUE;
}

BOOL SetFileTime(HANDLE hFile, const FILETIME* lpCreationTime, const FILETIME* lpLastAccessTime, const FILETIME* lpLastWriteTime)
{
    (void)lpCreationTime; /* POSIX has no portable creation-time setter; keep it as best-effort success. */
    DWORD brokerErr = mywin_file_authority_access_check(hFile, GENERIC_WRITE);
    if (brokerErr != ERROR_SUCCESS) { mywin_set_last_error(brokerErr); return FALSE; }
    pthread_mutex_lock(&g_FileApiLock); int fd = mywin_fd_from_handle(hFile); pthread_mutex_unlock(&g_FileApiLock);
    if (fd < 0) { mywin_set_last_error(ERROR_INVALID_HANDLE); return FALSE; }
    struct stat st;
    if (fstat(fd, &st) != 0) { mywin_set_last_error(mywin_errno_to_winerr(errno)); return FALSE; }
    struct timespec ts[2];
#if defined(__APPLE__)
    ts[0] = st.st_atimespec; ts[1] = st.st_mtimespec;
#else
    ts[0] = st.st_atim; ts[1] = st.st_mtim;
#endif
    if (lpLastAccessTime) mywin_filetime_to_timespec_v1062(lpLastAccessTime, &ts[0]);
    if (lpLastWriteTime) mywin_filetime_to_timespec_v1062(lpLastWriteTime, &ts[1]);
    if (futimens(fd, ts) != 0) { mywin_set_last_error(mywin_errno_to_winerr(errno)); return FALSE; }
    mywin_set_last_error(ERROR_SUCCESS);
    return TRUE;
}

BOOL FlushFileBuffers(HANDLE hFile)
{
    DWORD brokerErr = mywin_file_authority_access_check(hFile, GENERIC_WRITE);
    if (brokerErr != ERROR_SUCCESS) { mywin_set_last_error(brokerErr); return FALSE; }
    pthread_mutex_lock(&g_FileApiLock);
    int fd = mywin_fd_from_handle(hFile);
    int idx = mywin_file_handle_index(hFile);
    BOOL isPipe = (idx >= 0 && idx < MYWIN_MAX_FILE_HANDLES && g_FileHandles[idx].used && g_FileHandles[idx].isPipe) ? TRUE : FALSE;
    pthread_mutex_unlock(&g_FileApiLock);
    if (fd < 0) { mywin_set_last_error(ERROR_INVALID_HANDLE); return FALSE; }
    if (isPipe) { mywin_set_last_error(ERROR_SUCCESS); return TRUE; }
    if (fsync(fd) != 0) { mywin_set_last_error(mywin_errno_to_winerr(errno)); return FALSE; }
    mywin_set_last_error(ERROR_SUCCESS); return TRUE;
}

BOOL GetFileAttributesExA(LPCSTR lpFileName, GET_FILEEX_INFO_LEVELS fInfoLevelId, LPVOID lpFileInformation)
{
    if (fInfoLevelId != GetFileExInfoStandard || !lpFileInformation) { mywin_set_last_error(ERROR_INVALID_PARAMETER); return FALSE; }
    char path[PATH_MAX]; if (!mywin_resolve_fs_path(lpFileName, path, sizeof(path))) return FALSE;
    struct stat st; if (stat(path, &st) != 0) { mywin_set_last_error(mywin_errno_to_winerr(errno)); return FALSE; }
    mywin_fill_file_attr_data(&st, (WIN32_FILE_ATTRIBUTE_DATA*)lpFileInformation);
    mywin_set_last_error(ERROR_SUCCESS); return TRUE;
}

BOOL GetFileAttributesExW(LPCWSTR lpFileName, GET_FILEEX_INFO_LEVELS fInfoLevelId, LPVOID lpFileInformation)
{
    char path[PATH_MAX]; mywin_path_from_w(lpFileName, path, sizeof(path));
    return GetFileAttributesExA(path, fInfoLevelId, lpFileInformation);
}

DWORD GetFileAttributesA(LPCSTR lpFileName)
{
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExA(lpFileName, GetFileExInfoStandard, &d)) return INVALID_FILE_ATTRIBUTES;
    return d.dwFileAttributes;
}

DWORD GetFileAttributesW(LPCWSTR lpFileName)
{
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(lpFileName, GetFileExInfoStandard, &d)) return INVALID_FILE_ATTRIBUTES;
    return d.dwFileAttributes;
}

BOOL SetFileAttributesA(LPCSTR lpFileName, DWORD dwFileAttributes)
{
    char path[PATH_MAX]; if (!mywin_resolve_fs_path(lpFileName, path, sizeof(path))) return FALSE;
    struct stat st; if (stat(path, &st) != 0) { mywin_set_last_error(mywin_errno_to_winerr(errno)); return FALSE; }
    mode_t mode = st.st_mode;
    if (dwFileAttributes & FILE_ATTRIBUTE_READONLY) mode &= ~(S_IWUSR|S_IWGRP|S_IWOTH);
    else mode |= S_IWUSR;
    if (chmod(path, mode) != 0) { mywin_set_last_error(mywin_errno_to_winerr(errno)); return FALSE; }
    mywin_set_last_error(ERROR_SUCCESS); return TRUE;
}
BOOL SetFileAttributesW(LPCWSTR lpFileName, DWORD dwFileAttributes) { char p[PATH_MAX]; mywin_path_from_w(lpFileName,p,sizeof(p)); return SetFileAttributesA(p,dwFileAttributes); }
BOOL DeleteFileA(LPCSTR lpFileName)
{
    char p[PATH_MAX];
    if (!mywin_resolve_fs_path(lpFileName, p, sizeof(p))) return FALSE;
    pthread_mutex_lock(&g_FileApiLock);
    BOOL blocked = mywin_file_delete_sharing_conflicts_locked(p);
    pthread_mutex_unlock(&g_FileApiLock);
    if (blocked) { mywin_set_last_error(ERROR_SHARING_VIOLATION); return FALSE; }
    if (unlink(p) != 0) { mywin_set_last_error(mywin_errno_to_winerr(errno)); return FALSE; }
    mywin_set_last_error(ERROR_SUCCESS);
    return TRUE;
}
BOOL DeleteFileW(LPCWSTR lpFileName) { char p[PATH_MAX]; mywin_path_from_w(lpFileName,p,sizeof(p)); return DeleteFileA(p); }
BOOL CreateDirectoryA(LPCSTR lpPathName, LPSECURITY_ATTRIBUTES lpSecurityAttributes) { (void)lpSecurityAttributes; char p[PATH_MAX]; if(!mywin_resolve_fs_path(lpPathName,p,sizeof(p))) return FALSE; if(mkdir(p,0777)!=0){mywin_set_last_error(mywin_errno_to_winerr(errno)); return FALSE;} mywin_set_last_error(ERROR_SUCCESS); return TRUE; }
BOOL CreateDirectoryW(LPCWSTR lpPathName, LPSECURITY_ATTRIBUTES lpSecurityAttributes) { char p[PATH_MAX]; mywin_path_from_w(lpPathName,p,sizeof(p)); return CreateDirectoryA(p,lpSecurityAttributes); }
BOOL RemoveDirectoryA(LPCSTR lpPathName) { char p[PATH_MAX]; if(!mywin_resolve_fs_path(lpPathName,p,sizeof(p))) return FALSE; if(rmdir(p)!=0){mywin_set_last_error(mywin_errno_to_winerr(errno)); return FALSE;} mywin_set_last_error(ERROR_SUCCESS); return TRUE; }
BOOL RemoveDirectoryW(LPCWSTR lpPathName) { char p[PATH_MAX]; mywin_path_from_w(lpPathName,p,sizeof(p)); return RemoveDirectoryA(p); }
BOOL MoveFileA(LPCSTR oldName, LPCSTR newName) { char o[PATH_MAX], n[PATH_MAX]; if(!mywin_resolve_fs_path(oldName,o,sizeof(o))||!mywin_resolve_fs_path(newName,n,sizeof(n))) return FALSE; if(rename(o,n)!=0){mywin_set_last_error(mywin_errno_to_winerr(errno)); return FALSE;} mywin_set_last_error(ERROR_SUCCESS); return TRUE; }
BOOL MoveFileW(LPCWSTR oldName, LPCWSTR newName) { char o[PATH_MAX], n[PATH_MAX]; mywin_path_from_w(oldName,o,sizeof(o)); mywin_path_from_w(newName,n,sizeof(n)); return MoveFileA(o,n); }

BOOL CopyFileA(LPCSTR oldName, LPCSTR newName, BOOL failIfExists)
{
    HANDLE in = CreateFileA(oldName, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, 0);
    if (in == INVALID_HANDLE_VALUE) return FALSE;
    HANDLE out = CreateFileA(newName, GENERIC_WRITE, 0, NULL, failIfExists ? CREATE_NEW : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, 0);
    if (out == INVALID_HANDLE_VALUE) { CloseHandle(in); return FALSE; }
    char buf[8192]; DWORD rd = 0, wr = 0; BOOL ok = TRUE;
    while (ReadFile(in, buf, sizeof(buf), &rd, NULL) && rd) { if (!WriteFile(out, buf, rd, &wr, NULL) || wr != rd) { ok = FALSE; break; } }
    CloseHandle(out); CloseHandle(in);
    mywin_set_last_error(ok ? ERROR_SUCCESS : ERROR_INVALID_FUNCTION);
    return ok;
}
BOOL CopyFileW(LPCWSTR oldName, LPCWSTR newName, BOOL failIfExists) { char o[PATH_MAX],n[PATH_MAX]; mywin_path_from_w(oldName,o,sizeof(o)); mywin_path_from_w(newName,n,sizeof(n)); return CopyFileA(o,n,failIfExists); }


HANDLE CreateFile2(LPCWSTR lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode,
                   DWORD dwCreationDisposition, LPCREATEFILE2_EXTENDED_PARAMETERS pCreateExParams)
{
    DWORD flags = FILE_ATTRIBUTE_NORMAL;
    LPSECURITY_ATTRIBUTES sa = NULL;
    HANDLE templateFile = 0;
    if (pCreateExParams) {
        if (pCreateExParams->dwSize && pCreateExParams->dwSize < sizeof(CREATEFILE2_EXTENDED_PARAMETERS)) { mywin_set_last_error(ERROR_INVALID_PARAMETER); return INVALID_HANDLE_VALUE; }
        flags = pCreateExParams->dwFileAttributes | pCreateExParams->dwFileFlags | pCreateExParams->dwSecurityQosFlags;
        sa = pCreateExParams->lpSecurityAttributes;
        templateFile = pCreateExParams->hTemplateFile;
    }
    return CreateFileW(lpFileName, dwDesiredAccess, dwShareMode, sa, dwCreationDisposition, flags, templateFile);
}

static BOOL mywin_v1063_copy_progress(LPPROGRESS_ROUTINE cb, LARGE_INTEGER total, LARGE_INTEGER done, LPVOID data)
{
    if (!cb) return TRUE;
    DWORD rc = cb(total, done, total, done, 1u, CALLBACK_CHUNK_FINISHED, NULL, NULL, data);
    if (rc == PROGRESS_CANCEL || rc == PROGRESS_STOP) { mywin_set_last_error(ERROR_CANCELLED); return FALSE; }
    return TRUE;
}

BOOL CopyFileExA(LPCSTR oldName, LPCSTR newName, LPPROGRESS_ROUTINE cb, LPVOID data, LPBOOL cancel, DWORD flags)
{
    if (cancel && *cancel) { mywin_set_last_error(ERROR_CANCELLED); return FALSE; }
    char src[PATH_MAX]; if (!mywin_resolve_fs_path(oldName, src, sizeof(src))) return FALSE;
    struct stat st; LARGE_INTEGER total; total.QuadPart = 0; if (stat(src, &st) == 0 && S_ISREG(st.st_mode)) total.QuadPart = (long long)st.st_size;
    LARGE_INTEGER zero; zero.QuadPart = 0; if (!mywin_v1063_copy_progress(cb,total,zero,data)) return FALSE;
    BOOL ok = CopyFileA(oldName, newName, (flags & COPY_FILE_FAIL_IF_EXISTS) ? TRUE : FALSE);
    if (!ok) return FALSE;
    if (cancel && *cancel) { DeleteFileA(newName); mywin_set_last_error(ERROR_CANCELLED); return FALSE; }
    return mywin_v1063_copy_progress(cb,total,total,data);
}

BOOL CopyFileExW(LPCWSTR oldName, LPCWSTR newName, LPPROGRESS_ROUTINE cb, LPVOID data, LPBOOL cancel, DWORD flags)
{ char o[PATH_MAX], n[PATH_MAX]; mywin_path_from_w(oldName,o,sizeof(o)); mywin_path_from_w(newName,n,sizeof(n)); return CopyFileExA(o,n,cb,data,cancel,flags); }

BOOL CreateHardLinkA(LPCSTR lpFileName, LPCSTR lpExistingFileName, LPSECURITY_ATTRIBUTES lpSecurityAttributes)
{ (void)lpSecurityAttributes; char l[PATH_MAX], e[PATH_MAX]; if(!mywin_resolve_fs_path(lpFileName,l,sizeof(l))||!mywin_resolve_fs_path(lpExistingFileName,e,sizeof(e))) return FALSE; if(link(e,l)!=0){mywin_set_last_error(mywin_errno_to_winerr(errno));return FALSE;} mywin_set_last_error(ERROR_SUCCESS); return TRUE; }
BOOL CreateHardLinkW(LPCWSTR a, LPCWSTR b, LPSECURITY_ATTRIBUTES sa)
{ char aa[PATH_MAX],bb[PATH_MAX]; mywin_path_from_w(a,aa,sizeof(aa)); mywin_path_from_w(b,bb,sizeof(bb)); return CreateHardLinkA(aa,bb,sa); }
BOOLEAN CreateSymbolicLinkA(LPCSTR lpSymlinkFileName, LPCSTR lpTargetFileName, DWORD dwFlags)
{ if(!lpSymlinkFileName||!lpTargetFileName||(dwFlags & ~(SYMBOLIC_LINK_FLAG_DIRECTORY|SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE))){mywin_set_last_error(ERROR_INVALID_PARAMETER);return FALSE;} char l[PATH_MAX],t[PATH_MAX]; if(!mywin_resolve_fs_path(lpSymlinkFileName,l,sizeof(l))) return FALSE; if(!mywin_resolve_fs_path(lpTargetFileName,t,sizeof(t))) snprintf(t,sizeof(t),"%s",lpTargetFileName); if(symlink(t,l)!=0){mywin_set_last_error(mywin_errno_to_winerr(errno));return FALSE;} mywin_set_last_error(ERROR_SUCCESS);return TRUE; }
BOOLEAN CreateSymbolicLinkW(LPCWSTR a, LPCWSTR b, DWORD f)
{ char aa[PATH_MAX],bb[PATH_MAX]; mywin_path_from_w(a,aa,sizeof(aa)); mywin_path_from_w(b,bb,sizeof(bb)); return CreateSymbolicLinkA(aa,bb,f); }

static BOOL mywin_v1063_path_has_dir(const char* s) { return s && (strchr(s,'/')||strchr(s,'\\')||(isalpha((unsigned char)s[0])&&s[1]==':')); }
DWORD SearchPathA(LPCSTR lpPath, LPCSTR lpFileName, LPCSTR lpExtension, DWORD nBufferLength, LPSTR lpBuffer, LPSTR* lpFilePart)
{
    if(!lpFileName||!*lpFileName){mywin_set_last_error(ERROR_INVALID_PARAMETER);return 0;} char found[PATH_MAX]={0};
    if(mywin_v1063_path_has_dir(lpFileName)){ char h[PATH_MAX]; if(mywin_resolve_fs_path(lpFileName,h,sizeof(h))&&access(h,F_OK)==0) snprintf(found,sizeof(found),"%s",h); }
    else { char list[4096]; if(lpPath&&*lpPath) snprintf(list,sizeof(list),"%s",lpPath); else { char cwd[PATH_MAX]; if(!getcwd(cwd,sizeof(cwd))) { cwd[0]='.'; cwd[1]=0; } myos_snprintf_bounded(list,sizeof(list),"%s;%s",cwd,getenv("PATH")?getenv("PATH"):""); } char*save=NULL; for(char*tok=strtok_r(list,";:",&save); tok; tok=strtok_r(NULL,";:",&save)){ char cand[PATH_MAX]; snprintf(cand,sizeof(cand),"%s/%s%s",tok,lpFileName,(lpExtension&&*lpExtension&&!strrchr(lpFileName,'.'))?lpExtension:""); if(access(cand,F_OK)==0){snprintf(found,sizeof(found),"%s",cand);break;} } }
    if(!found[0]){mywin_set_last_error(ERROR_FILE_NOT_FOUND);return 0;} DWORD len=(DWORD)strlen(found); if(lpBuffer&&nBufferLength){DWORD c=len<nBufferLength?len:nBufferLength-1;memcpy(lpBuffer,found,c);lpBuffer[c]=0; if(lpFilePart){char*s1=strrchr(lpBuffer,'/');char*s2=strrchr(lpBuffer,'\\');char*sl=s1>s2?s1:s2;*lpFilePart=sl?sl+1:lpBuffer;}} if(!lpBuffer||nBufferLength<=len) mywin_set_last_error(ERROR_INSUFFICIENT_BUFFER); else mywin_set_last_error(ERROR_SUCCESS); return len;
}
DWORD SearchPathW(LPCWSTR p, LPCWSTR f, LPCWSTR e, DWORD n, LPWSTR out, LPWSTR* part)
{ char pa[4096],fa[PATH_MAX],ea[64],buf[PATH_MAX]; if(p)mywin_path_from_w(p,pa,sizeof(pa)); mywin_path_from_w(f,fa,sizeof(fa)); if(e)mywin_path_from_w(e,ea,sizeof(ea)); LPSTR apart=NULL; DWORD got=SearchPathA(p?pa:NULL,fa,e?ea:NULL,sizeof(buf),buf,&apart); if(!got)return 0; int need=MultiByteToWideChar(CP_UTF8,0,buf,-1,NULL,0)-1; if(out&&n)MultiByteToWideChar(CP_UTF8,0,buf,-1,out,(int)n); if(part)*part=(out&&apart)?out+(apart-buf):NULL; return (DWORD)need; }
BOOL NeedCurrentDirectoryForExePathA(LPCSTR exe) { const char*v=getenv("NoDefaultCurrentDirectoryInExePath"); return (v&&*v)?FALSE:(!exe||!mywin_v1063_path_has_dir(exe)); }
BOOL NeedCurrentDirectoryForExePathW(LPCWSTR exe) { char a[PATH_MAX]; if(!exe)return NeedCurrentDirectoryForExePathA(NULL); mywin_path_from_w(exe,a,sizeof(a)); return NeedCurrentDirectoryForExePathA(a); }
BOOL GetBinaryTypeA(LPCSTR app, LPDWORD type) { if(!app||!type){mywin_set_last_error(ERROR_INVALID_PARAMETER);return FALSE;} char p[PATH_MAX]; if(!mywin_resolve_fs_path(app,p,sizeof(p)))return FALSE; FILE*f=fopen(p,"rb"); if(!f){mywin_set_last_error(mywin_errno_to_winerr(errno));return FALSE;} unsigned char b[8]={0}; size_t r=fread(b,1,sizeof(b),f); fclose(f); if(r>=2&&b[0]=='M'&&b[1]=='Z'){*type=SCS_32BIT_BINARY;mywin_set_last_error(ERROR_SUCCESS);return TRUE;} if(r>=5&&b[0]==0x7f&&b[1]=='E'&&b[2]=='L'&&b[3]=='F'){*type=b[4]==2?SCS_64BIT_BINARY:SCS_32BIT_BINARY;mywin_set_last_error(ERROR_SUCCESS);return TRUE;} if(r>=2&&b[0]=='#'&&b[1]=='!'){*type=SCS_POSIX_BINARY;mywin_set_last_error(ERROR_SUCCESS);return TRUE;} mywin_set_last_error(ERROR_BAD_EXE_FORMAT);return FALSE; }
BOOL GetBinaryTypeW(LPCWSTR app, LPDWORD type) { char a[PATH_MAX]; mywin_path_from_w(app,a,sizeof(a)); return GetBinaryTypeA(a,type); }

/* v1063: broader Win32 FileAPI compatibility floor. */
#ifndef INVALID_FILE_SIZE
#define INVALID_FILE_SIZE ((DWORD)0xffffffffu)
#endif

DWORD GetCompressedFileSizeA(LPCSTR lpFileName, LPDWORD high)
{
    char p[PATH_MAX]; if (!mywin_resolve_fs_path(lpFileName,p,sizeof(p))) return INVALID_FILE_SIZE;
    struct stat st; if (stat(p,&st) != 0) { SetLastError(mywin_errno_to_winerr(errno)); return INVALID_FILE_SIZE; }
    unsigned long long sz=(unsigned long long)st.st_size; if(high)*high=(DWORD)(sz>>32); SetLastError(ERROR_SUCCESS); return (DWORD)sz;
}
DWORD GetCompressedFileSizeW(LPCWSTR f, LPDWORD high)
{ char a[PATH_MAX]; mywin_path_from_w(f,a,sizeof(a)); return GetCompressedFileSizeA(a,high); }

BOOL ReplaceFileA(LPCSTR replaced, LPCSTR replacement, LPCSTR backup, DWORD flags, LPVOID exclude, LPVOID reserved)
{
    (void)flags; (void)exclude; (void)reserved;
    if (!replaced || !replacement) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (backup && backup[0] && !CopyFileA(replaced, backup, FALSE)) return FALSE;
    if (!MoveFileExA(replacement, replaced, MOVEFILE_REPLACE_EXISTING)) return FALSE;
    SetLastError(ERROR_SUCCESS); return TRUE;
}
BOOL ReplaceFileW(LPCWSTR a, LPCWSTR b, LPCWSTR c, DWORD f, LPVOID e, LPVOID r)
{ char aa[PATH_MAX],bb[PATH_MAX],cc[PATH_MAX]; mywin_path_from_w(a,aa,sizeof(aa)); mywin_path_from_w(b,bb,sizeof(bb)); mywin_path_from_w(c,cc,sizeof(cc)); return ReplaceFileA(aa,bb,c?cc:NULL,f,e,r); }

DWORD GetFullPathNameA(LPCSTR lpFileName, DWORD nBufferLength, LPSTR lpBuffer, LPSTR* lpFilePart)
{
    char p[PATH_MAX];
    if (!mywin_make_full_path_display(lpFileName, p, sizeof(p))) return 0;
    DWORD need = (DWORD)strlen(p);
    if (lpBuffer && nBufferLength) {
        size_t copy = need < nBufferLength ? need : nBufferLength - 1;
        memcpy(lpBuffer, p, copy);
        lpBuffer[copy] = 0;
    }
    if (lpFilePart) {
        char* slash1 = strrchr(p, '/');
        char* slash2 = strrchr(p, '\\');
        char* slash = slash1 > slash2 ? slash1 : slash2;
        *lpFilePart = (lpBuffer && slash) ? (lpBuffer + (slash - p) + 1) : NULL;
    }
    return need;
}
DWORD GetFullPathNameW(LPCWSTR lpFileName, DWORD nBufferLength, LPWSTR lpBuffer, LPWSTR* lpFilePart)
{
    char a[PATH_MAX], full[PATH_MAX]; mywin_path_from_w(lpFileName,a,sizeof(a)); DWORD needA=GetFullPathNameA(a,sizeof(full),full,NULL); if(!needA) return 0;
    WCHAR tmp[PATH_MAX]; int needW=MultiByteToWideChar(CP_UTF8,0,full,-1,tmp,PATH_MAX); if(!needW) return 0; DWORD ret=(DWORD)(needW-1);
    if(lpBuffer && nBufferLength){ DWORD copy=ret<nBufferLength?ret:nBufferLength-1; for(DWORD i=0;i<copy;i++) lpBuffer[i]=tmp[i]; lpBuffer[copy]=0; }
    if(lpFilePart){ WCHAR* slash=NULL; if(lpBuffer){ for(WCHAR* q=lpBuffer; *q; ++q) if(*q=='/'||*q=='\\') slash=q; } *lpFilePart=slash?slash+1:NULL; }
    return ret;
}

static BOOL mywin_find_next_locked(MyWinFindHandle* fh, WIN32_FIND_DATAA* out)
{
    struct dirent* de;
    while ((de = readdir(fh->dir)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (!mywin_wildmatch(fh->pattern, de->d_name)) continue;
        return mywin_fill_find_data_a(fh->dirpath, de->d_name, out);
    }
    return FALSE;
}

HANDLE FindFirstFileA(LPCSTR lpFileName, LPWIN32_FIND_DATAA lpFindFileData)
{
    if (!lpFileName || !lpFindFileData) { mywin_set_last_error(ERROR_INVALID_PARAMETER); return INVALID_HANDLE_VALUE; }
    char full[PATH_MAX]; if(!mywin_resolve_fs_path(lpFileName,full,sizeof(full))) return INVALID_HANDLE_VALUE;
    char* slash = strrchr(full, '/'); char dir[PATH_MAX]; char pat[128];
    if (slash) { *slash = 0; snprintf(dir,sizeof(dir),"%s", full[0]?full:"/"); snprintf(pat,sizeof(pat),"%.*s", (int)sizeof(pat)-1, slash+1); }
    else { snprintf(dir,sizeof(dir),"."); snprintf(pat,sizeof(pat),"%.*s", (int)sizeof(pat)-1, full); }
    if (!pat[0]) snprintf(pat,sizeof(pat),"*");
    DIR* d = opendir(dir); if(!d){ mywin_set_last_error(mywin_errno_to_winerr(errno)); return INVALID_HANDLE_VALUE; }
    pthread_mutex_lock(&g_FileApiLock);
    for(int i=0;i<MYWIN_MAX_FIND_HANDLES;i++) if(!g_FindHandles[i].used){
        g_FindHandles[i].used=TRUE; g_FindHandles[i].dir=d; snprintf(g_FindHandles[i].dirpath,sizeof(g_FindHandles[i].dirpath),"%s",dir); snprintf(g_FindHandles[i].pattern,sizeof(g_FindHandles[i].pattern),"%s",pat);
        if(!mywin_find_next_locked(&g_FindHandles[i], lpFindFileData)){ g_FindHandles[i].used=FALSE; g_FindHandles[i].dir=NULL; pthread_mutex_unlock(&g_FileApiLock); closedir(d); mywin_set_last_error(ERROR_NO_MORE_FILES); return INVALID_HANDLE_VALUE; }
        pthread_mutex_unlock(&g_FileApiLock); mywin_set_last_error(ERROR_SUCCESS); return mywin_make_find_handle(i);
    }
    pthread_mutex_unlock(&g_FileApiLock); closedir(d); mywin_set_last_error(ERROR_TOO_MANY_OPEN_FILES); return INVALID_HANDLE_VALUE;
}

BOOL FindNextFileA(HANDLE hFindFile, LPWIN32_FIND_DATAA lpFindFileData)
{
    int idx=mywin_find_handle_index(hFindFile); if(idx<0||idx>=MYWIN_MAX_FIND_HANDLES||!lpFindFileData){mywin_set_last_error(ERROR_INVALID_HANDLE); return FALSE;}
    pthread_mutex_lock(&g_FileApiLock); BOOL ok=g_FindHandles[idx].used?mywin_find_next_locked(&g_FindHandles[idx],lpFindFileData):FALSE; pthread_mutex_unlock(&g_FileApiLock);
    mywin_set_last_error(ok?ERROR_SUCCESS:ERROR_NO_MORE_FILES); return ok;
}
BOOL FindClose(HANDLE hFindFile)
{
    int idx=mywin_find_handle_index(hFindFile); if(idx<0||idx>=MYWIN_MAX_FIND_HANDLES) return FALSE;
    pthread_mutex_lock(&g_FileApiLock); if(!g_FindHandles[idx].used){pthread_mutex_unlock(&g_FileApiLock); return FALSE;} DIR* d=g_FindHandles[idx].dir; g_FindHandles[idx].used=FALSE; g_FindHandles[idx].dir=NULL; pthread_mutex_unlock(&g_FileApiLock); if(d) closedir(d); mywin_set_last_error(ERROR_SUCCESS); return TRUE;
}


/* v1061: ReadDirectoryChangesW snapshot floor for canonical FileAPI handles. */
#ifndef FILE_ACTION_ADDED
#define FILE_ACTION_ADDED            0x00000001u
#define FILE_ACTION_REMOVED          0x00000002u
#define FILE_ACTION_MODIFIED         0x00000003u
#define FILE_ACTION_RENAMED_OLD_NAME 0x00000004u
#define FILE_ACTION_RENAMED_NEW_NAME 0x00000005u
#endif
#ifndef FILE_LIST_DIRECTORY
#define FILE_LIST_DIRECTORY          0x00000001u
#endif

static BOOL mywin_fileapi_directory_path_from_handle(HANDLE hDirectory, char* out, size_t outSize)
{
    if (!out || outSize == 0) return FALSE;
    out[0] = 0;
    int idx = mywin_file_handle_index(hDirectory);
    if (idx < 0 || idx >= MYWIN_MAX_FILE_HANDLES) return FALSE;
    pthread_mutex_lock(&g_FileApiLock);
    if (g_FileHandles[idx].used && !g_FileHandles[idx].isPipe && g_FileHandles[idx].path[0])
        snprintf(out, outSize, "%s", g_FileHandles[idx].path);
    DWORD access = (g_FileHandles[idx].used) ? g_FileHandles[idx].access : 0u;
    pthread_mutex_unlock(&g_FileApiLock);
    if (!out[0]) return FALSE;
    if (!(access & (GENERIC_READ | FILE_LIST_DIRECTORY))) { mywin_set_last_error(ERROR_ACCESS_DENIED); return FALSE; }
    struct stat st;
    return (stat(out, &st) == 0 && S_ISDIR(st.st_mode)) ? TRUE : FALSE;
}

static void mywin_dirchange_pick_name(const char* path, char* name, size_t nameSize, DWORD* actionOut)
{
    if (name && nameSize) snprintf(name, nameSize, ".");
    if (actionOut) *actionOut = FILE_ACTION_MODIFIED;
    DIR* d = opendir(path);
    if (!d) return;
    struct dirent* de;
    time_t bestTime = (time_t)0;
    char best[NAME_MAX + 1]; best[0] = 0;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char child[PATH_MAX];
        myos_snprintf_bounded(child, sizeof(child), "%s/%s", path, de->d_name);
        struct stat st;
        time_t t = (stat(child, &st) == 0) ? (st.st_mtime > st.st_ctime ? st.st_mtime : st.st_ctime) : (time_t)0;
        if (!best[0] || t >= bestTime) { bestTime = t; snprintf(best, sizeof(best), "%s", de->d_name); }
    }
    closedir(d);
    if (best[0] && name && nameSize) { snprintf(name, nameSize, "%s", best); if (actionOut) *actionOut = FILE_ACTION_ADDED; }
}

static BOOL mywin_build_file_notify_record(const char* dirPath, LPVOID buffer, DWORD bufferLen, LPDWORD bytesReturned)
{
    if (bytesReturned) *bytesReturned = 0;
    DWORD minNeed = (DWORD)(sizeof(FILE_NOTIFY_INFORMATION));
    if (!buffer || bufferLen < minNeed) { if (bytesReturned) *bytesReturned = minNeed; mywin_set_last_error(ERROR_MORE_DATA); return FALSE; }
    char nameA[NAME_MAX + 1]; DWORD action = FILE_ACTION_MODIFIED;
    mywin_dirchange_pick_name(dirPath, nameA, sizeof(nameA), &action);
    WCHAR nameW[NAME_MAX + 1];
    int cch = MultiByteToWideChar(CP_UTF8, 0, nameA, -1, nameW, (int)(sizeof(nameW)/sizeof(nameW[0])));
    if (cch <= 0) { nameW[0] = (WCHAR)'.'; nameW[1] = 0; cch = 2; }
    DWORD nameBytes = (DWORD)((cch - 1) * sizeof(WCHAR));
    DWORD need = (DWORD)(sizeof(FILE_NOTIFY_INFORMATION) - sizeof(WCHAR) + nameBytes);
    if (bufferLen < need) { if (bytesReturned) *bytesReturned = need; mywin_set_last_error(ERROR_MORE_DATA); return FALSE; }
    FILE_NOTIFY_INFORMATION* fni = (FILE_NOTIFY_INFORMATION*)buffer;
    memset(fni, 0, need);
    fni->NextEntryOffset = 0;
    fni->Action = action;
    fni->FileNameLength = nameBytes;
    if (nameBytes) memcpy(fni->FileName, nameW, nameBytes);
    if (bytesReturned) *bytesReturned = need;
    mywin_set_last_error(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI ReadDirectoryChangesW(HANDLE hDirectory, LPVOID lpBuffer, DWORD nBufferLength,
                                  BOOL bWatchSubtree, DWORD dwNotifyFilter,
                                  LPDWORD lpBytesReturned, LPOVERLAPPED lpOverlapped,
                                  LPOVERLAPPED_COMPLETION_ROUTINE lpCompletionRoutine)
{
    (void)bWatchSubtree;
    DWORD supported = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_ATTRIBUTES |
                      FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_LAST_ACCESS |
                      FILE_NOTIFY_CHANGE_CREATION | FILE_NOTIFY_CHANGE_SECURITY;
    if (!lpBuffer || nBufferLength == 0 || (dwNotifyFilter & ~supported)) {
        if (lpBytesReturned) *lpBytesReturned = 0;
        mywin_set_last_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    char path[PATH_MAX];
    if (!mywin_fileapi_directory_path_from_handle(hDirectory, path, sizeof(path))) {
        if (lpBytesReturned) *lpBytesReturned = 0;
        if (GetLastError() != ERROR_ACCESS_DENIED) mywin_set_last_error(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    DWORD bytes = 0;
    BOOL ok = mywin_build_file_notify_record(path, lpBuffer, nBufferLength, &bytes);
    DWORD err = ok ? ERROR_SUCCESS : GetLastError();
    if (lpBytesReturned) *lpBytesReturned = bytes;
    if (lpOverlapped) {
        lpOverlapped->Internal = (ULONG_PTR)err;
        lpOverlapped->InternalHigh = ok ? bytes : 0u;
        if (lpOverlapped->hEvent) SetEvent(lpOverlapped->hEvent);
        if (lpCompletionRoutine) lpCompletionRoutine(err, ok ? bytes : 0u, lpOverlapped);
    }
    mywin_set_last_error(err);
    return ok;
}


HANDLE FindFirstFileW(LPCWSTR lpFileName, LPWIN32_FIND_DATAW lpFindFileData)
{
    char a[PATH_MAX]; WIN32_FIND_DATAA da; mywin_path_from_w(lpFileName,a,sizeof(a)); HANDLE h=FindFirstFileA(a,&da); if(h==INVALID_HANDLE_VALUE) return h; if(lpFindFileData){ memset(lpFindFileData,0,sizeof(*lpFindFileData)); lpFindFileData->dwFileAttributes=da.dwFileAttributes; lpFindFileData->ftCreationTime=da.ftCreationTime; lpFindFileData->ftLastAccessTime=da.ftLastAccessTime; lpFindFileData->ftLastWriteTime=da.ftLastWriteTime; lpFindFileData->nFileSizeHigh=da.nFileSizeHigh; lpFindFileData->nFileSizeLow=da.nFileSizeLow; mywin_to_wbuf(da.cFileName,lpFindFileData->cFileName,MAX_PATH); } return h;
}
BOOL FindNextFileW(HANDLE hFindFile, LPWIN32_FIND_DATAW lpFindFileData)
{
    WIN32_FIND_DATAA da; BOOL ok=FindNextFileA(hFindFile,&da); if(!ok) return FALSE; if(lpFindFileData){ memset(lpFindFileData,0,sizeof(*lpFindFileData)); lpFindFileData->dwFileAttributes=da.dwFileAttributes; lpFindFileData->ftCreationTime=da.ftCreationTime; lpFindFileData->ftLastAccessTime=da.ftLastAccessTime; lpFindFileData->ftLastWriteTime=da.ftLastWriteTime; lpFindFileData->nFileSizeHigh=da.nFileSizeHigh; lpFindFileData->nFileSizeLow=da.nFileSizeLow; mywin_to_wbuf(da.cFileName,lpFindFileData->cFileName,MAX_PATH); } return TRUE;
}

DWORD GetCurrentDirectoryW(DWORD nBufferLength, LPWSTR lpBuffer) { char a[PATH_MAX]; DWORD got=GetCurrentDirectoryA(sizeof(a),a); if(!got) return 0; WCHAR w[PATH_MAX]; int c=MultiByteToWideChar(CP_UTF8,0,a,-1,w,PATH_MAX); if(!c) return 0; DWORD ret=(DWORD)(c-1); if(!lpBuffer||nBufferLength==0||nBufferLength<=ret){mywin_set_last_error(ERROR_INSUFFICIENT_BUFFER); return ret+1;} for(DWORD i=0;i<=ret;i++) lpBuffer[i]=w[i]; mywin_set_last_error(ERROR_SUCCESS); return ret; }
BOOL SetCurrentDirectoryW(LPCWSTR lpPathName) { char a[PATH_MAX]; mywin_path_from_w(lpPathName,a,sizeof(a)); return SetCurrentDirectoryA(a); }
DWORD GetEnvironmentVariableW(LPCWSTR lpName, LPWSTR lpBuffer, DWORD nSize) { char name[128], val[512]; mywin_path_from_w(lpName,name,sizeof(name)); DWORD got=GetEnvironmentVariableA(name,val,sizeof(val)); if(!got) return 0; WCHAR w[512]; int c=MultiByteToWideChar(CP_UTF8,0,val,-1,w,512); if(!c) return 0; DWORD ret=(DWORD)(c-1); if(!lpBuffer||nSize==0||nSize<=ret){mywin_set_last_error(ERROR_INSUFFICIENT_BUFFER); return ret+1;} for(DWORD i=0;i<=ret;i++) lpBuffer[i]=w[i]; mywin_set_last_error(ERROR_SUCCESS); return ret; }
BOOL SetEnvironmentVariableW(LPCWSTR lpName, LPCWSTR lpValue) { char n[128],v[512]; mywin_path_from_w(lpName,n,sizeof(n)); if(lpValue) mywin_path_from_w(lpValue,v,sizeof(v)); else v[0]=0; return SetEnvironmentVariableA(n, lpValue ? v : NULL); }
DWORD ExpandEnvironmentStringsW(LPCWSTR lpSrc, LPWSTR lpDst, DWORD nSize) { char src[512], out[1024]; mywin_path_from_w(lpSrc,src,sizeof(src)); DWORD needA=ExpandEnvironmentStringsA(src,out,sizeof(out)); if(!needA) return 0; WCHAR w[1024]; int c=MultiByteToWideChar(CP_UTF8,0,out,-1,w,1024); if(!c) return 0; DWORD ret=(DWORD)c; if(lpDst&&nSize){ DWORD copy=ret<nSize?ret:nSize-1; for(DWORD i=0;i<copy;i++) lpDst[i]=w[i]; lpDst[copy]=0; } return ret; }



/* ── v635: wincompat dissolution tranche 4 - file lanes relocated to their
   canonical home.  Path conversion routes through mywin_resolve_fs_path via
   a thin adapter (the relic's v438_path_to_host equivalent); errno mapping
   uses the canonical mywin_errno_to_winerr. */
#ifndef INVALID_SET_FILE_POINTER
#define INVALID_SET_FILE_POINTER 0xFFFFFFFFu
#endif
static void v431_copy_a(char* dst, size_t cb, const char* src)
{
    if (!dst || !cb) return;
    if (!src) src = "";
    size_t n = strlen(src);
    if (n >= cb) n = cb - 1u;
    memcpy(dst, src, n);
    dst[n] = 0;
}



BOOL SetFilePointerEx(HANDLE hFile, LARGE_INTEGER liDistanceToMove, LARGE_INTEGER* lpNewFilePointer, DWORD dwMoveMethod)
{
    LONG high = liDistanceToMove.u.HighPart;
    DWORD low = SetFilePointer(hFile, (LONG)liDistanceToMove.u.LowPart, &high, dwMoveMethod);
    if (low == INVALID_SET_FILE_POINTER && GetLastError() != ERROR_SUCCESS) return FALSE;
    if (lpNewFilePointer) { lpNewFilePointer->u.LowPart = low; lpNewFilePointer->u.HighPart = high; }
    return TRUE;
}

BOOL GetFileSizeEx(HANDLE hFile, LARGE_INTEGER* lpFileSize)
{
    if (!lpFileSize) return FALSE;
    DWORD hi = 0;
    DWORD lo = GetFileSize(hFile, &hi);
    if (lo == 0xffffffffu && GetLastError() != ERROR_SUCCESS) return FALSE;
    lpFileSize->u.LowPart = lo; lpFileSize->u.HighPart = (LONG)hi;
    return TRUE;
}


#ifndef ERROR_LOCK_VIOLATION
#define ERROR_LOCK_VIOLATION 33u
#endif

static BOOL mywin_lock_file_region_fd(int fd, BOOL unlock, DWORD flags, DWORD low, DWORD high, LPOVERLAPPED ov)
{
    if (fd < 0) { mywin_set_last_error(ERROR_INVALID_HANDLE); return FALSE; }
    if (!ov) { mywin_set_last_error(ERROR_INVALID_PARAMETER); return FALSE; }
    struct flock fl;
    memset(&fl, 0, sizeof(fl));
    fl.l_type = unlock ? F_UNLCK : ((flags & LOCKFILE_EXCLUSIVE_LOCK) ? F_WRLCK : F_RDLCK);
    fl.l_whence = SEEK_SET;
    fl.l_start = (off_t)(((uint64_t)ov->OffsetHigh << 32) | (uint64_t)ov->Offset);
    uint64_t len = ((uint64_t)high << 32) | (uint64_t)low;
    fl.l_len = (off_t)len; /* len 0 means through EOF in POSIX, matching useful Win32 floor. */
    int cmd = unlock ? F_SETLK : ((flags & LOCKFILE_FAIL_IMMEDIATELY) ? F_SETLK : F_SETLKW);
    if (fcntl(fd, cmd, &fl) != 0) {
        DWORD err = (errno == EACCES || errno == EAGAIN) ? ERROR_LOCK_VIOLATION : mywin_errno_to_winerr(errno);
        mywin_set_last_error(err);
        return FALSE;
    }
    mywin_set_last_error(ERROR_SUCCESS);
    return TRUE;
}

BOOL LockFileEx(HANDLE hFile, DWORD dwFlags, DWORD dwReserved,
                DWORD nNumberOfBytesToLockLow, DWORD nNumberOfBytesToLockHigh,
                LPOVERLAPPED lpOverlapped)
{
    (void)dwReserved;
    DWORD brokerErr = mywin_file_authority_access_check(hFile, 0u);
    if (brokerErr != ERROR_SUCCESS) { mywin_set_last_error(brokerErr); return FALSE; }
    pthread_mutex_lock(&g_FileApiLock);
    int fd = mywin_fd_from_handle(hFile);
    pthread_mutex_unlock(&g_FileApiLock);
    return mywin_lock_file_region_fd(fd, FALSE, dwFlags, nNumberOfBytesToLockLow, nNumberOfBytesToLockHigh, lpOverlapped);
}

BOOL UnlockFileEx(HANDLE hFile, DWORD dwReserved,
                  DWORD nNumberOfBytesToUnlockLow, DWORD nNumberOfBytesToUnlockHigh,
                  LPOVERLAPPED lpOverlapped)
{
    (void)dwReserved;
    DWORD brokerErr = mywin_file_authority_access_check(hFile, 0u);
    if (brokerErr != ERROR_SUCCESS) { mywin_set_last_error(brokerErr); return FALSE; }
    pthread_mutex_lock(&g_FileApiLock);
    int fd = mywin_fd_from_handle(hFile);
    pthread_mutex_unlock(&g_FileApiLock);
    return mywin_lock_file_region_fd(fd, TRUE, 0u, nNumberOfBytesToUnlockLow, nNumberOfBytesToUnlockHigh, lpOverlapped);
}

BOOL GetFileInformationByHandle(HANDLE hFile, LPBY_HANDLE_FILE_INFORMATION lpFileInformation)
{
    if (!lpFileInformation) { mywin_set_last_error(ERROR_INVALID_PARAMETER); return FALSE; }
    DWORD brokerErr = mywin_file_authority_access_check(hFile, 0u);
    if (brokerErr != ERROR_SUCCESS) { mywin_set_last_error(brokerErr); return FALSE; }
    pthread_mutex_lock(&g_FileApiLock);
    int idx = mywin_file_handle_index(hFile);
    int fd = (idx >= 0 && idx < MYWIN_MAX_FILE_HANDLES && g_FileHandles[idx].used) ? g_FileHandles[idx].fd : -1;
    pthread_mutex_unlock(&g_FileApiLock);
    if (fd < 0) { mywin_set_last_error(ERROR_INVALID_HANDLE); return FALSE; }
    struct stat st;
    if (fstat(fd, &st) != 0) { mywin_set_last_error(mywin_errno_to_winerr(errno)); return FALSE; }
    memset(lpFileInformation, 0, sizeof(*lpFileInformation));
    lpFileInformation->dwFileAttributes = mywin_attributes_from_stat(&st);
    mywin_filetime_from_timespec(st.st_ctime, 0, &lpFileInformation->ftCreationTime);
    mywin_filetime_from_timespec(st.st_atime, 0, &lpFileInformation->ftLastAccessTime);
    mywin_filetime_from_timespec(st.st_mtime, 0, &lpFileInformation->ftLastWriteTime);
    lpFileInformation->dwVolumeSerialNumber = (DWORD)((unsigned long long)st.st_dev & 0xffffffffu);
    lpFileInformation->nFileSizeLow = (DWORD)((unsigned long long)st.st_size & 0xffffffffu);
    lpFileInformation->nFileSizeHigh = (DWORD)(((unsigned long long)st.st_size >> 32) & 0xffffffffu);
    lpFileInformation->nNumberOfLinks = (DWORD)st.st_nlink;
    lpFileInformation->nFileIndexLow = (DWORD)((unsigned long long)st.st_ino & 0xffffffffu);
    lpFileInformation->nFileIndexHigh = (DWORD)(((unsigned long long)st.st_ino >> 32) & 0xffffffffu);
    mywin_set_last_error(ERROR_SUCCESS);
    return TRUE;
}



BOOL GetFileInformationByHandleEx(HANDLE hFile, FILE_INFO_BY_HANDLE_CLASS FileInformationClass, LPVOID lpFileInformation, DWORD dwBufferSize)
{
    DWORD brokerErr = mywin_file_authority_access_check(hFile, 0u);
    if (brokerErr != ERROR_SUCCESS) { mywin_set_last_error(brokerErr); return FALSE; }
    pthread_mutex_lock(&g_FileApiLock);
    int idx = mywin_file_handle_index(hFile);
    int fd = (idx >= 0 && idx < MYWIN_MAX_FILE_HANDLES && g_FileHandles[idx].used) ? g_FileHandles[idx].fd : -1;
    char path[PATH_MAX]; path[0] = 0;
    if (idx >= 0 && idx < MYWIN_MAX_FILE_HANDLES && g_FileHandles[idx].used)
        snprintf(path, sizeof(path), "%s", g_FileHandles[idx].path);
    pthread_mutex_unlock(&g_FileApiLock);
    if (fd < 0) { mywin_set_last_error(ERROR_INVALID_HANDLE); return FALSE; }
    struct stat st;
    if (fstat(fd, &st) != 0) { mywin_set_last_error(mywin_errno_to_winerr(errno)); return FALSE; }
    if (!lpFileInformation) { mywin_set_last_error(ERROR_INVALID_PARAMETER); return FALSE; }
    switch (FileInformationClass) {
    case FileBasicInfo: {
        if (dwBufferSize < sizeof(FILE_BASIC_INFO)) { mywin_set_last_error(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
        FILE_BASIC_INFO* bi = (FILE_BASIC_INFO*)lpFileInformation;
        memset(bi, 0, sizeof(*bi));
        mywin_filetime_from_timespec(st.st_ctime, 0, (FILETIME*)&bi->CreationTime);
        mywin_filetime_from_timespec(st.st_atime, 0, (FILETIME*)&bi->LastAccessTime);
        mywin_filetime_from_timespec(st.st_mtime, 0, (FILETIME*)&bi->LastWriteTime);
        mywin_filetime_from_timespec(st.st_ctime, 0, (FILETIME*)&bi->ChangeTime);
        bi->FileAttributes = mywin_attributes_from_stat(&st);
        mywin_set_last_error(ERROR_SUCCESS); return TRUE;
    }
    case FileStandardInfo: {
        if (dwBufferSize < sizeof(FILE_STANDARD_INFO)) { mywin_set_last_error(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
        FILE_STANDARD_INFO* si = (FILE_STANDARD_INFO*)lpFileInformation;
        memset(si, 0, sizeof(*si));
        si->AllocationSize.QuadPart = (LONGLONG)(((st.st_size + 4095) / 4096) * 4096);
        si->EndOfFile.QuadPart = (LONGLONG)st.st_size;
        si->NumberOfLinks = (DWORD)st.st_nlink;
        si->Directory = S_ISDIR(st.st_mode) ? TRUE : FALSE;
        mywin_set_last_error(ERROR_SUCCESS); return TRUE;
    }
    case FileAttributeTagInfo: {
        if (dwBufferSize < sizeof(FILE_ATTRIBUTE_TAG_INFO)) { mywin_set_last_error(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
        FILE_ATTRIBUTE_TAG_INFO* ai = (FILE_ATTRIBUTE_TAG_INFO*)lpFileInformation;
        ai->FileAttributes = mywin_attributes_from_stat(&st); ai->ReparseTag = 0;
        mywin_set_last_error(ERROR_SUCCESS); return TRUE;
    }
    case FileIdInfo: {
        if (dwBufferSize < sizeof(FILE_ID_INFO)) { mywin_set_last_error(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
        FILE_ID_INFO* ii = (FILE_ID_INFO*)lpFileInformation;
        memset(ii, 0, sizeof(*ii));
        ii->VolumeSerialNumber = (ULONGLONG)st.st_dev;
        memcpy(ii->FileId.Identifier, &st.st_ino, sizeof(st.st_ino) < sizeof(ii->FileId.Identifier) ? sizeof(st.st_ino) : sizeof(ii->FileId.Identifier));
        mywin_set_last_error(ERROR_SUCCESS); return TRUE;
    }
    case FileNameInfo: {
        size_t n = strlen(path);
        DWORD bytes = (DWORD)(n * sizeof(WCHAR));
        DWORD need = (DWORD)offsetof(FILE_NAME_INFO, FileName) + bytes;
        if (dwBufferSize < need) { mywin_set_last_error(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
        FILE_NAME_INFO* fi = (FILE_NAME_INFO*)lpFileInformation;
        memset(fi, 0, dwBufferSize);
        fi->FileNameLength = bytes;
        for (size_t i = 0; i < n; ++i) fi->FileName[i] = (WCHAR)(unsigned char)path[i];
        mywin_set_last_error(ERROR_SUCCESS); return TRUE;
    }
    default:
        mywin_set_last_error(ERROR_INVALID_PARAMETER); return FALSE;
    }
}

BOOL SetFileInformationByHandle(HANDLE hFile, FILE_INFO_BY_HANDLE_CLASS FileInformationClass, LPVOID lpFileInformation, DWORD dwBufferSize)
{
    DWORD brokerErr = mywin_file_authority_access_check(hFile, GENERIC_WRITE);
    if (brokerErr != ERROR_SUCCESS) { mywin_set_last_error(brokerErr); return FALSE; }
    pthread_mutex_lock(&g_FileApiLock);
    int idx = mywin_file_handle_index(hFile);
    int fd = (idx >= 0 && idx < MYWIN_MAX_FILE_HANDLES && g_FileHandles[idx].used) ? g_FileHandles[idx].fd : -1;
    pthread_mutex_unlock(&g_FileApiLock);
    if (fd < 0) { mywin_set_last_error(ERROR_INVALID_HANDLE); return FALSE; }
    if (!lpFileInformation) { mywin_set_last_error(ERROR_INVALID_PARAMETER); return FALSE; }
    switch (FileInformationClass) {
    case FileEndOfFileInfo:
        if (dwBufferSize < sizeof(FILE_END_OF_FILE_INFO)) { mywin_set_last_error(ERROR_INVALID_PARAMETER); return FALSE; }
        if (ftruncate(fd, (off_t)((FILE_END_OF_FILE_INFO*)lpFileInformation)->EndOfFile.QuadPart) != 0) { mywin_set_last_error(mywin_errno_to_winerr(errno)); return FALSE; }
        mywin_set_last_error(ERROR_SUCCESS); return TRUE;
    case FileAllocationInfo:
        if (dwBufferSize < sizeof(FILE_ALLOCATION_INFO)) { mywin_set_last_error(ERROR_INVALID_PARAMETER); return FALSE; }
        if (ftruncate(fd, (off_t)((FILE_ALLOCATION_INFO*)lpFileInformation)->AllocationSize.QuadPart) != 0) { mywin_set_last_error(mywin_errno_to_winerr(errno)); return FALSE; }
        mywin_set_last_error(ERROR_SUCCESS); return TRUE;
    case FileDispositionInfo:
        if (dwBufferSize < sizeof(FILE_DISPOSITION_INFO)) { mywin_set_last_error(ERROR_INVALID_PARAMETER); return FALSE; }
        pthread_mutex_lock(&g_FileApiLock);
        if (idx >= 0 && idx < MYWIN_MAX_FILE_HANDLES && g_FileHandles[idx].used)
            g_FileHandles[idx].deleteOnClose = ((FILE_DISPOSITION_INFO*)lpFileInformation)->DeleteFileFlag ? TRUE : FALSE;
        pthread_mutex_unlock(&g_FileApiLock);
        mywin_set_last_error(ERROR_SUCCESS); return TRUE;
    default:
        mywin_set_last_error(ERROR_INVALID_PARAMETER); return FALSE;
    }
}


DWORD GetFinalPathNameByHandleA(HANDLE hFile, LPSTR lpszFilePath, DWORD cchFilePath, DWORD dwFlags)
{
    (void)dwFlags;
    DWORD brokerErr = mywin_file_authority_access_check(hFile, 0u);
    if (brokerErr != ERROR_SUCCESS) { mywin_set_last_error(brokerErr); return 0; }
    pthread_mutex_lock(&g_FileApiLock);
    int idx = mywin_file_handle_index(hFile);
    if (idx < 0 || idx >= MYWIN_MAX_FILE_HANDLES || !g_FileHandles[idx].used || g_FileHandles[idx].fd < 0) {
        pthread_mutex_unlock(&g_FileApiLock); mywin_set_last_error(ERROR_INVALID_HANDLE); return 0;
    }
    int fd = g_FileHandles[idx].fd;
    char saved[PATH_MAX];
    snprintf(saved, sizeof(saved), "%s", g_FileHandles[idx].path);
    pthread_mutex_unlock(&g_FileApiLock);
    char path[PATH_MAX];
    char proc[64];
    snprintf(proc, sizeof(proc), "/proc/self/fd/%d", fd);
    ssize_t n = readlink(proc, path, sizeof(path) - 1u);
    if (n > 0) path[n] = 0;
    else snprintf(path, sizeof(path), "%s", saved[0] ? saved : proc);
    DWORD need = (DWORD)strlen(path);
    if (!lpszFilePath || cchFilePath == 0) { mywin_set_last_error(ERROR_INSUFFICIENT_BUFFER); return need; }
    DWORD copy = need < cchFilePath - 1u ? need : cchFilePath - 1u;
    memcpy(lpszFilePath, path, copy); lpszFilePath[copy] = 0;
    mywin_set_last_error(copy == need ? ERROR_SUCCESS : ERROR_INSUFFICIENT_BUFFER);
    return copy == need ? need : need;
}

DWORD GetFinalPathNameByHandleW(HANDLE hFile, LPWSTR lpszFilePath, DWORD cchFilePath, DWORD dwFlags)
{
    char a[PATH_MAX];
    DWORD need = GetFinalPathNameByHandleA(hFile, a, sizeof(a), dwFlags);
    if (!need && GetLastError() != ERROR_INSUFFICIENT_BUFFER) return 0;
    DWORD len = (DWORD)strlen(a);
    if (!lpszFilePath || cchFilePath == 0) { mywin_set_last_error(ERROR_INSUFFICIENT_BUFFER); return len; }
    DWORD copy = len < cchFilePath - 1u ? len : cchFilePath - 1u;
    for (DWORD i = 0; i < copy; ++i) lpszFilePath[i] = (WCHAR)(unsigned char)a[i];
    lpszFilePath[copy] = 0;
    mywin_set_last_error(copy == len ? ERROR_SUCCESS : ERROR_INSUFFICIENT_BUFFER);
    return len;
}

BOOL SetEndOfFile(HANDLE hFile)
{
    DWORD brokerErr = mywin_file_authority_access_check(hFile, GENERIC_WRITE);
    if (brokerErr != ERROR_SUCCESS) { mywin_set_last_error(brokerErr); return FALSE; }
    pthread_mutex_lock(&g_FileApiLock); int fd = mywin_fd_from_handle(hFile); pthread_mutex_unlock(&g_FileApiLock);
    if (fd < 0) { mywin_set_last_error(ERROR_INVALID_HANDLE); return FALSE; }
    off_t pos = lseek(fd, 0, SEEK_CUR);
    if (pos < 0) { mywin_set_last_error(mywin_errno_to_winerr(errno)); return FALSE; }
    if (ftruncate(fd, pos) != 0) { mywin_set_last_error(mywin_errno_to_winerr(errno)); return FALSE; }
    mywin_set_last_error(ERROR_SUCCESS);
    return TRUE;
}

BOOL MoveFileExA(LPCSTR lpExistingFileName, LPCSTR lpNewFileName, DWORD dwFlags)
{
    if (!lpExistingFileName || !lpNewFileName) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!(dwFlags & MOVEFILE_REPLACE_EXISTING) && GetFileAttributesA(lpNewFileName) != INVALID_FILE_ATTRIBUTES) {
        SetLastError(ERROR_ALREADY_EXISTS); return FALSE;
    }
    BOOL ok = MoveFileA(lpExistingFileName, lpNewFileName);
    if (!ok && (dwFlags & MOVEFILE_COPY_ALLOWED)) {
        ok = CopyFileA(lpExistingFileName, lpNewFileName, FALSE);
        if (ok) DeleteFileA(lpExistingFileName);
    }
    return ok;
}

UINT GetTempFileNameA(LPCSTR lpPathName, LPCSTR lpPrefixString, UINT uUnique, LPSTR lpTempFileName)
{
    if (!lpTempFileName) return 0;
    char dir[MAX_PATH];
    if (lpPathName && lpPathName[0]) v431_copy_a(dir, sizeof(dir), lpPathName);
    else GetTempPathA(sizeof(dir), dir);
    const char* pre = lpPrefixString && lpPrefixString[0] ? lpPrefixString : "tmp";
    UINT id = uUnique ? uUnique : (UINT)(GetTickCount() & 0xffffu);
    for (UINT tries = 0; tries < 256; ++tries, ++id) {
        char candidate[1024];
        size_t dlen = strlen(dir);
        const char* sep = (dlen && (dir[dlen-1] == '\\' || dir[dlen-1] == '/')) ? "" : "\\";
        snprintf(candidate, sizeof(candidate), "%s%s%.3s%04X.tmp", dir, sep, pre, id & 0xffffu);
        v431_copy_a(lpTempFileName, MAX_PATH, candidate);
        if (uUnique || GetFileAttributesA(lpTempFileName) == INVALID_FILE_ATTRIBUTES) {
            HANDLE h = CreateFileA(lpTempFileName, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY, 0);
            if (h && h != INVALID_HANDLE_VALUE) { CloseHandle(h); return id & 0xffffu; }
            if (uUnique) return id & 0xffffu;
        }
    }
    return 0;
}
