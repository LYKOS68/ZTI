#include "capability.h"
#include <string.h>
#include <stdio.h>
#include <pthread.h>

// ─────────────────────────────────────────────
//  Token bauen
//  Wird einmal beim App-Start aufgerufen.
//  Danach ist das Token unveränderlich.
// ─────────────────────────────────────────────

static Capability g_CapStore[CAP_STORE_MAX];
static unsigned char g_CapStoreUsed[CAP_STORE_MAX];
static pthread_mutex_t g_CapStoreLock = PTHREAD_MUTEX_INITIALIZER;

/* v1198: CAP_WIN32_COMPAT deliberately excludes CAP_REALTIME, so checks that
   mean "full normal Win32 desktop token" must test CAP_ALL rather than
   CAP_ADMIN.  Realtime remains an explicit privilege gate. */
static int cap_has_full_win32_surface(const Capability* cap)
{
    return cap && ((cap->flags & CAP_ALL) == CAP_ALL);
}

static int cap_equal_semantic(const Capability* a, const Capability* b)
{
    if (!a || !b) return 0;
    if (a->id != b->id ||
        a->flags != b->flags ||
        a->path_count != b->path_count ||
        a->target_count != b->target_count ||
        strcmp(a->name, b->name) != 0)
        return 0;

    for (int i = 0; i < a->path_count; ++i) {
        if (strcmp(a->allowed_paths[i], b->allowed_paths[i]) != 0) return 0;
    }
    for (int i = 0; i < a->target_count; ++i) {
        if (a->ipc_targets[i] != b->ipc_targets[i]) return 0;
    }
    return 1;
}

CapabilityRef cap_store_intern(const Capability* cap)
{
    if (!cap) return CAP_REF_NONE;
    pthread_mutex_lock(&g_CapStoreLock);

    for (CapabilityRef ref = 1; ref < CAP_STORE_MAX; ++ref) {
        if (g_CapStoreUsed[ref] && cap_equal_semantic(&g_CapStore[ref], cap)) {
            pthread_mutex_unlock(&g_CapStoreLock);
            return ref;
        }
    }

    for (CapabilityRef ref = 1; ref < CAP_STORE_MAX; ++ref) {
        if (!g_CapStoreUsed[ref]) {
            g_CapStore[ref] = *cap;
            g_CapStoreUsed[ref] = 1;
            pthread_mutex_unlock(&g_CapStoreLock);
            return ref;
        }
    }

    pthread_mutex_unlock(&g_CapStoreLock);
    return CAP_REF_NONE;
}

const Capability* cap_store_get(CapabilityRef ref)
{
    if (ref == CAP_REF_NONE || ref >= CAP_STORE_MAX) return NULL;
    return g_CapStoreUsed[ref] ? &g_CapStore[ref] : NULL;
}

int cap_store_copy(CapabilityRef ref, Capability* out)
{
    const Capability* cap = cap_store_get(ref);
    if (!cap || !out) return 0;
    *out = *cap;
    return 1;
}


Capability cap_create(MyCapId id, const char* name, uint32_t flags)
{
    Capability cap;
    memset(&cap, 0, sizeof(cap));
    cap.id    = id;
    cap.flags = flags;
    strncpy(cap.name, name ? name : "", sizeof(cap.name) - 1);
    cap.name[sizeof(cap.name) - 1] = 0;
    return cap;
}

Capability cap_create_win32_compat(MyCapId id, const char* name)
{
    Capability cap = cap_create(id, name, CAP_WIN32_COMPAT);
    /* Win32-compat mode mirrors classic desktop Windows: normal apps can talk
       to the desktop/session and browse the filesystem unless a restricted
       token is explicitly supplied. */
    cap_add_target(&cap, 0);
    cap_add_path(&cap, "/");
    cap_add_path(&cap, ".");
    return cap;
}

void cap_add_path(Capability* cap, const char* path)
{
    if (!cap || !path || cap->path_count >= CAP_MAX_PATHS) return;
    int idx = cap->path_count++;
    strncpy(cap->allowed_paths[idx], path, CAP_PATH_LEN - 1);
    cap->allowed_paths[idx][CAP_PATH_LEN - 1] = 0;
}

void cap_add_target(Capability* cap, MyCapId target_id)
{
    if (cap->target_count >= CAP_MAX_TARGETS) return;
    cap->ipc_targets[cap->target_count++] = target_id;
}

// ─────────────────────────────────────────────
//  Checks - schnell, kein Syscall, kein Lock
//  Das Token liegt im RAM des Prozesses.
//  Ein Vergleich, fertig.
// ─────────────────────────────────────────────

static int cap_path_grant_matches(const char* allowed, const char* path)
{
    if (!allowed || !path) return 0;
    size_t len = strlen(allowed);
    if (len == 0) return 0;

    /* v1198: "/" is the root grant for all absolute paths.  The older
       boundary-prefix rule only matched "/" and "//x", which made the
       default Win32-compat root grant ineffective for "/tmp"/"/home". */
    if (len == 1 && allowed[0] == '/')
        return path[0] == '/';

    /* v1198: "." is the current-directory grant for relative paths.  Accept
       ".", "./x", and ordinary relative names like "foo"; absolute paths
       are still governed by explicit absolute grants. */
    if (len == 1 && allowed[0] == '.')
        return path[0] != '/';

    /* Boundary-Prefix:
       /tmp erlaubt /tmp und /tmp/foo, aber NICHT /tmp_evil. */
    return strncmp(path, allowed, len) == 0 &&
           (path[len] == '\0' || path[len] == '/');
}

int cap_allows_path(const Capability* cap, const char* path, uint32_t flag)
{
    if (!cap || !path) return 0;
    /* v380/v1198: the standard Win32 compatibility token is permissive for
       documented desktop/file semantics without requiring per-directory
       manifests.  CAP_REALTIME is intentionally not part of this check. */
    if (cap_has_full_win32_surface(cap) && (cap->flags & flag)) return 1;

    if (!(cap->flags & flag)) return 0;

    for (int i = 0; i < cap->path_count; i++) {
        if (cap_path_grant_matches(cap->allowed_paths[i], path)) return 1;
    }

    return 0;
}

int cap_allows_exec(const Capability* cap)
{
    if (!cap) return 0;
    return (cap->flags & CAP_EXEC) ? 1 : 0;
}

int cap_allows_ipc(const Capability* cap, MyCapId target_id)
{
    if (!cap) return 0;
    /* v380/v1198: a full normal Win32 token can send documented IPC/messages
       without a per-target allow-list.  This must test CAP_ALL, not
       CAP_ADMIN, because CAP_REALTIME is explicitly excluded from the normal
       compatibility token. */
    if (cap_has_full_win32_surface(cap)) return 1;

    if (!(cap->flags & CAP_IPC)) return 0;
    for (int i = 0; i < cap->target_count; i++) {
        /* 0 = wildcard = darf mit allen reden */
        if (cap->ipc_targets[i] == 0 || cap->ipc_targets[i] == target_id)
            return 1;
    }
    return 0;
}
