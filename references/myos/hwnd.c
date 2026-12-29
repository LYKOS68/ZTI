#include "hwnd.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include "myobject.h"

/* v133: queued HWND dispatch must run inside the target window owner
   runtime context.  v131 made HWND access policy strict; without this,
   shell/Desktop/Taskbar WndProcs executed from the compositor thread had no
   ambient Capability and legitimate shell reads like GetWindowLongPtrA failed
   with ERROR_ACCESS_DENIED.  Keep hwnd.c independent of USER32 headers by
   declaring the private context switch hooks here. */
extern BOOL MyWinEnterProcessContext(DWORD dwProcessId);
extern BOOL MyWinLeaveProcessContext(void);
extern void MyUserEnterSendDispatch(DWORD dwFlags, LPVOID lpSyncContext);
extern void MyUserLeaveSendDispatch(void);
extern BOOL MyUserHasRepliedCurrentSend(void);
extern LRESULT MyUserGetReplyResultCurrentSend(void);

typedef struct MySyncSendContext {
    pthread_mutex_t lock;
    pthread_cond_t  cond;
    int done;
    int timed_out;
    LRESULT result;
} MySyncSendContext;

static void hwnd_touch_visual_locked(HWNDManager* mgr, HWND hwnd, UINT msg);
static int synthesize_due_timer_locked(HWNDManager* mgr, int tidx, MyThreadQueue* tq, HWND hwndFilter,
                                       UINT wMsgFilterMin, UINT wMsgFilterMax,
                                       int remove, MyMessage* out);
static int next_due_timer_delay_ms_locked(MyThreadQueue* tq, HWND hwndFilter,
                                          UINT wMsgFilterMin, UINT wMsgFilterMax,
                                          uint64_t now_ns, int* out_ms);

BOOL hwnd_reply_message_context(LPVOID lpSyncContext, LRESULT lResult)
{
    MySyncSendContext* ctx = (MySyncSendContext*)lpSyncContext;
    if (!ctx) return FALSE;
    pthread_mutex_lock(&ctx->lock);
    if (!ctx->timed_out) {
        ctx->result = lResult;
        ctx->done = 1;
        pthread_cond_signal(&ctx->cond);
    }
    pthread_mutex_unlock(&ctx->lock);
    return TRUE;
}

static int cond_wait_ms(pthread_cond_t* cond, pthread_mutex_t* lock, int timeout_ms)
{
    if (timeout_ms < 0) return pthread_cond_wait(cond, lock);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec  += timeout_ms / 1000;
    ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    return pthread_cond_timedwait(cond, lock, &ts);
}

// ─────────────────────────────────────────────
//  HWND Manager Implementierung
//  Der Manager ist das OS.
//  v14: HWNDs besitzen keine eigene Queue mehr. Die Queue gehört
//       dem Owner-UI-Thread (owner_pid/owner_tid). Das ist näher
//       am Win32-Modell: Fenster hängen an Thread-Message-Queues.
// ─────────────────────────────────────────────

void hwnd_manager_init(HWNDManager* mgr)
{
    memset(mgr, 0, sizeof(*mgr));
    mgr->next_hwnd     = 1;
    mgr->chain.next_id = 1;
    mgr->state_section.cbSize = sizeof(mgr->state_section);
    mgr->state_section.magic = MYOS_WINDOWSTATE_MAGIC;
    mgr->state_section.version = MYOS_WINDOWSTATE_LAYOUT_VERSION;
    mgr->state_section.capacity = MAX_HWNDS;
    mgr->state_section.activeCount = 0;
    mgr->state_section.destroyedCount = 0;
    mgr->state_section.updateSerial = 1;
    snprintf(mgr->state_section.sectionName, sizeof(mgr->state_section.sectionName), "%s", MYOS_WINDOWSTATE_SECTION_NAME);
    for (int i = 0; i < MAX_HWNDS; i++) {
        mgr->state_section.states[i].cbSize = sizeof(MyWindowState);
        mgr->state_section.states[i].seqBegin = 0;
        mgr->state_section.states[i].seqEnd = 0;
    }

    /* v240: initialize USER object free-stacks and PID/TID queue hash.  The
       old create paths scanned entries[]/threads[] for every allocation and
       queue lookup; hot USER dispatch now decodes HWND slots and resolves the
       owning UI queue through a small hash bucket. */
    mgr->hwnd_free_top = 0;
    for (int i = MAX_HWNDS - 1; i >= 0; --i)
        mgr->hwnd_free_stack[mgr->hwnd_free_top++] = i;

    mgr->thread_free_top = 0;
    for (int i = MAX_UI_THREADS - 1; i >= 0; --i)
        mgr->thread_free_stack[mgr->thread_free_top++] = i;

    for (int i = 0; i < HWND_THREAD_HASH_BUCKETS; ++i)
        mgr->thread_hash[i] = -1;
    for (int i = 0; i < MAX_UI_THREADS; ++i) {
        mgr->threads[i].hash_next = -1;
        mgr->threads[i].dispatch_ready_next = -1;
        mgr->threads[i].timer_active_next = -1;
    }
    mgr->dispatch_ready_head = -1;
    mgr->dispatch_ready_tail = -1;
    mgr->timer_active_head = -1;

    pthread_mutex_init(&mgr->lock, NULL);
    pthread_condattr_t groupAttr;
    pthread_condattr_init(&groupAttr);
#if defined(CLOCK_MONOTONIC)
    pthread_condattr_setclock(&groupAttr, CLOCK_MONOTONIC);
#endif
    pthread_cond_init(&mgr->input_group_wake, &groupAttr);
    pthread_condattr_destroy(&groupAttr);
}

void hwnd_manager_destroy(HWNDManager* mgr)
{
    for (int i = 0; i < MAX_UI_THREADS; i++) {
        if (mgr->threads[i].valid)
            myqueue_destroy(&mgr->threads[i].queue);
    }
    pthread_cond_destroy(&mgr->input_group_wake);
    pthread_mutex_destroy(&mgr->lock);
}

static HWND hwnd_make_value(uint32_t slot, uint32_t generation)
{
    if (generation == 0) generation = 1;
    return (HWND)(_HWND_TAG | ((generation & 0xffu) << _HWND_GEN_SHIFT) | ((slot + 1u) & _HWND_SLOT_MASK));
}

static inline int hwnd_decode_fast(HWND hwnd, DWORD* outSlot, DWORD* outGeneration)
{
    if (MYOS_UNLIKELY((hwnd & _HWND_TAG_MASK) != _HWND_TAG)) return 0;
    DWORD encodedSlot = (DWORD)(hwnd & _HWND_SLOT_MASK);
    if (MYOS_UNLIKELY(encodedSlot == 0 || encodedSlot > MAX_HWNDS)) return 0;
    DWORD gen = (DWORD)((hwnd & _HWND_GEN_MASK) >> _HWND_GEN_SHIFT);
    if (MYOS_UNLIKELY(gen == 0)) return 0;
    if (outSlot) *outSlot = encodedSlot - 1u;
    if (outGeneration) *outGeneration = gen;
    return 1;
}

int hwnd_decode(HWND hwnd, DWORD* outSlot, DWORD* outGeneration)
{
    return hwnd_decode_fast(hwnd, outSlot, outGeneration);
}

static inline int find_entry_index(HWNDManager* mgr, HWND hwnd)
{
    DWORD slot = 0, gen = 0;
    if (MYOS_LIKELY(hwnd_decode_fast(hwnd, &slot, &gen))) {
        HWNDEntry* e = &mgr->entries[slot];
        if (MYOS_LIKELY(e->valid && e->hwnd == hwnd && e->hwnd_generation == gen &&
                        e->hwnd_state != _HWND_STATE_FREE &&
                        e->hwnd_state != _HWND_STATE_ZOMBIE))
            return (int)slot;
        return -1;
    }

    /* Legacy fallback for older/non-encoded diagnostic HWND values.  New v219
       HWNDs use the slot/generation fast path above. */
    for (int i = 0; i < MAX_HWNDS; i++) {
        if (mgr->entries[i].valid && mgr->entries[i].hwnd == hwnd)
            return i;
    }
    return -1;
}


static inline DWORD hwnd_state_action_mask(DWORD state)
{
    /* v241: table dispatch avoids a branchy switch in hwnd_query_action(). */
    static const DWORD masks[] = {
        0, /* FREE */
        0, /* RESERVED */
        _HWND_ACTION_QUERY | _HWND_ACTION_MESSAGE | _HWND_ACTION_MUTATE | _HWND_ACTION_DESTROY,
        _HWND_ACTION_QUERY | _HWND_ACTION_MESSAGE | _HWND_ACTION_MUTATE | _HWND_ACTION_SHOW |
        _HWND_ACTION_FOCUS | _HWND_ACTION_CAPTURE | _HWND_ACTION_PAINT | _HWND_ACTION_DESTROY |
        _HWND_ACTION_GEOMETRY | _HWND_ACTION_HITTEST,
        _HWND_ACTION_QUERY | _HWND_ACTION_MESSAGE | _HWND_ACTION_DESTROY,
        _HWND_ACTION_MESSAGE,
        0  /* ZOMBIE */
    };
    return (state < (DWORD)(sizeof(masks) / sizeof(masks[0]))) ? masks[state] : 0;
}

int hwnd_state_allows(DWORD state, DWORD action)
{
    return (hwnd_state_action_mask(state) & action) == action;
}

static inline unsigned hwnd_thread_hash_key(uint32_t pid, uint32_t tid)
{
    /* v241: one multiply per key plus a power-of-two mask; avoids DIV on the
       UI-thread queue lookup path. */
    uint32_t x = (pid * 2654435761u) ^ (tid * 2246822519u);
    x ^= x >> 16;
    return (unsigned)(x & HWND_THREAD_HASH_MASK);
}

static void hwnd_thread_hash_insert_locked(HWNDManager* mgr, int idx)
{
    if (!mgr || idx < 0 || idx >= MAX_UI_THREADS || !mgr->threads[idx].valid) return;
    unsigned bucket = hwnd_thread_hash_key(mgr->threads[idx].pid, mgr->threads[idx].tid);
    mgr->threads[idx].hash_next = mgr->thread_hash[bucket];
    mgr->thread_hash[bucket] = idx;
}

static void hwnd_thread_hash_remove_locked(HWNDManager* mgr, int idx)
{
    if (!mgr || idx < 0 || idx >= MAX_UI_THREADS) return;
    MyThreadQueue* tq = &mgr->threads[idx];
    if (!tq->valid) { tq->hash_next = -1; return; }
    unsigned bucket = hwnd_thread_hash_key(tq->pid, tq->tid);
    int* link = &mgr->thread_hash[bucket];
    while (*link >= 0 && *link < MAX_UI_THREADS) {
        if (*link == idx) {
            *link = mgr->threads[idx].hash_next;
            mgr->threads[idx].hash_next = -1;
            return;
        }
        link = &mgr->threads[*link].hash_next;
    }
    mgr->threads[idx].hash_next = -1;
}

static int hwnd_stack_contains(const int* stack, int top, int idx)
{
    for (int i = 0; i < top; ++i) if (stack[i] == idx) return 1;
    return 0;
}

static void hwnd_push_free_stack_locked(int* stack, int* top, int capacity, int idx)
{
    if (!stack || !top || idx < 0 || idx >= capacity || *top >= capacity) return;
    if (hwnd_stack_contains(stack, *top, idx)) return;
    stack[(*top)++] = idx;
}

static int hwnd_pop_hwnd_slot_locked(HWNDManager* mgr)
{
    if (!mgr) return -1;
    while (mgr->hwnd_free_top > 0) {
        int idx = mgr->hwnd_free_stack[--mgr->hwnd_free_top];
        if (idx >= 0 && idx < MAX_HWNDS && !mgr->entries[idx].valid) return idx;
    }
    for (int i = 0; i < MAX_HWNDS; ++i)
        if (!mgr->entries[i].valid) return i;
    return -1;
}

static void hwnd_push_hwnd_slot_locked(HWNDManager* mgr, int idx)
{
    if (!mgr || idx < 0 || idx >= MAX_HWNDS) return;
    hwnd_push_free_stack_locked(mgr->hwnd_free_stack, &mgr->hwnd_free_top, MAX_HWNDS, idx);
}

static int hwnd_pop_thread_slot_locked(HWNDManager* mgr)
{
    if (!mgr) return -1;
    while (mgr->thread_free_top > 0) {
        int idx = mgr->thread_free_stack[--mgr->thread_free_top];
        if (idx >= 0 && idx < MAX_UI_THREADS && !mgr->threads[idx].valid) return idx;
    }
    for (int i = 0; i < MAX_UI_THREADS; ++i)
        if (!mgr->threads[i].valid) return i;
    return -1;
}

static void hwnd_push_thread_slot_locked(HWNDManager* mgr, int idx)
{
    if (!mgr || idx < 0 || idx >= MAX_UI_THREADS) return;
    hwnd_push_free_stack_locked(mgr->thread_free_stack, &mgr->thread_free_top, MAX_UI_THREADS, idx);
}

static int find_thread_index_locked(HWNDManager* mgr, uint32_t pid, uint32_t tid)
{
    if (!mgr) return -1;
    unsigned bucket = hwnd_thread_hash_key(pid, tid);
    int idx = mgr->thread_hash[bucket];
    while (idx >= 0 && idx < MAX_UI_THREADS) {
        MyThreadQueue* tq = &mgr->threads[idx];
        if (MYOS_LIKELY(tq->valid && tq->pid == pid && tq->tid == tid)) return idx;
        idx = tq->hash_next;
    }
    return -1;
}

static int hwnd_queue_has_messages_locked(MyThreadQueue* tq)
{
    if (!tq) return 0;
    int has = 0;
    pthread_mutex_lock(&tq->queue.lock);
    has = tq->queue.count > 0;
    pthread_mutex_unlock(&tq->queue.lock);
    return has;
}

static void hwnd_dispatch_ready_remove_idx_locked(HWNDManager* mgr, int idx)
{
    if (!mgr || idx < 0 || idx >= MAX_UI_THREADS) return;
    MyThreadQueue* tq = &mgr->threads[idx];
    if (!tq->dispatch_ready) { tq->dispatch_ready_next = -1; return; }
    int prev = -1;
    int cur = mgr->dispatch_ready_head;
    while (cur >= 0 && cur < MAX_UI_THREADS) {
        if (cur == idx) {
            int next = mgr->threads[cur].dispatch_ready_next;
            if (prev < 0) mgr->dispatch_ready_head = next;
            else mgr->threads[prev].dispatch_ready_next = next;
            if (mgr->dispatch_ready_tail == idx) mgr->dispatch_ready_tail = prev;
            tq->dispatch_ready = 0;
            tq->dispatch_ready_next = -1;
            return;
        }
        prev = cur;
        cur = mgr->threads[cur].dispatch_ready_next;
    }
    tq->dispatch_ready = 0;
    tq->dispatch_ready_next = -1;
    if (mgr->dispatch_ready_tail == idx) mgr->dispatch_ready_tail = -1;
}

static void hwnd_dispatch_ready_mark_idx_locked(HWNDManager* mgr, int idx)
{
    if (!mgr || idx < 0 || idx >= MAX_UI_THREADS) return;
    MyThreadQueue* tq = &mgr->threads[idx];
    if (!tq->valid || tq->external_pump || tq->dispatch_ready) return;
    tq->dispatch_ready = 1;
    tq->dispatch_ready_next = -1;
    if (mgr->dispatch_ready_tail >= 0 && mgr->dispatch_ready_tail < MAX_UI_THREADS)
        mgr->threads[mgr->dispatch_ready_tail].dispatch_ready_next = idx;
    else
        mgr->dispatch_ready_head = idx;
    mgr->dispatch_ready_tail = idx;
    mgr->dispatch_ready_enqueues++;
}

static void hwnd_dispatch_ready_mark_by_ids(HWNDManager* mgr, uint32_t pid, uint32_t tid)
{
    if (!mgr || !pid || !tid) return;
    pthread_mutex_lock(&mgr->lock);
    int idx = find_thread_index_locked(mgr, pid, tid);
    if (idx >= 0) hwnd_dispatch_ready_mark_idx_locked(mgr, idx);
    pthread_mutex_unlock(&mgr->lock);
}

static int hwnd_dispatch_ready_take_locked(HWNDManager* mgr, uint32_t* outPid, uint32_t* outTid)
{
    if (outPid) *outPid = 0;
    if (outTid) *outTid = 0;
    if (!mgr) return 0;
    while (mgr->dispatch_ready_head >= 0 && mgr->dispatch_ready_head < MAX_UI_THREADS) {
        int idx = mgr->dispatch_ready_head;
        MyThreadQueue* tq = &mgr->threads[idx];
        mgr->dispatch_ready_head = tq->dispatch_ready_next;
        if (mgr->dispatch_ready_tail == idx || mgr->dispatch_ready_head < 0)
            mgr->dispatch_ready_tail = -1;
        tq->dispatch_ready = 0;
        tq->dispatch_ready_next = -1;
        if (tq->valid && !tq->external_pump) {
            if (outPid) *outPid = tq->pid;
            if (outTid) *outTid = tq->tid;
            mgr->dispatch_ready_takes++;
            return 1;
        }
        mgr->dispatch_ready_stale++;
    }
    mgr->dispatch_ready_head = -1;
    mgr->dispatch_ready_tail = -1;
    return 0;
}

static void hwnd_timer_active_remove_idx_locked(HWNDManager* mgr, int idx)
{
    if (!mgr || idx < 0 || idx >= MAX_UI_THREADS) return;
    MyThreadQueue* tq = &mgr->threads[idx];
    if (!tq->timer_active) { tq->timer_active_next = -1; tq->timer_next_due_ns = 0; return; }
    int prev = -1;
    int cur = mgr->timer_active_head;
    while (cur >= 0 && cur < MAX_UI_THREADS) {
        if (cur == idx) {
            int next = mgr->threads[cur].timer_active_next;
            if (prev < 0) mgr->timer_active_head = next;
            else mgr->threads[prev].timer_active_next = next;
            tq->timer_active = 0;
            tq->timer_active_next = -1;
            tq->timer_next_due_ns = 0;
            if (mgr->timer_active_queues) mgr->timer_active_queues--;
            return;
        }
        prev = cur;
        cur = mgr->threads[cur].timer_active_next;
    }
    tq->timer_active = 0;
    tq->timer_active_next = -1;
    tq->timer_next_due_ns = 0;
}

static void hwnd_timer_recompute_queue_locked(HWNDManager* mgr, int idx)
{
    if (!mgr || idx < 0 || idx >= MAX_UI_THREADS) return;
    MyThreadQueue* tq = &mgr->threads[idx];
    if (!tq->valid) { hwnd_timer_active_remove_idx_locked(mgr, idx); return; }
    uint64_t best_due = UINT64_MAX;
    for (int i = 0; i < MAX_USER_TIMERS; ++i) {
        if (tq->timers[i].valid && tq->timers[i].next_due_ns < best_due)
            best_due = tq->timers[i].next_due_ns;
    }
    if (best_due == UINT64_MAX) {
        hwnd_timer_active_remove_idx_locked(mgr, idx);
        return;
    }
    tq->timer_next_due_ns = best_due;
    if (!tq->timer_active) {
        tq->timer_active = 1;
        tq->timer_active_next = mgr->timer_active_head;
        mgr->timer_active_head = idx;
        mgr->timer_active_queues++;
    }
}

static void hwnd_mark_due_timer_queues_locked(HWNDManager* mgr, uint64_t now_ns)
{
    if (!mgr) return;
    int idx = mgr->timer_active_head;
    int guard = 0;
    while (idx >= 0 && idx < MAX_UI_THREADS && guard++ < MAX_UI_THREADS) {
        MyThreadQueue* tq = &mgr->threads[idx];
        int next = tq->timer_active_next;
        if (!tq->valid) {
            hwnd_timer_active_remove_idx_locked(mgr, idx);
        } else if (!tq->external_pump && tq->timer_next_due_ns && tq->timer_next_due_ns <= now_ns) {
            hwnd_dispatch_ready_mark_idx_locked(mgr, idx);
            mgr->dispatch_ready_timer_enqueues++;
        }
        idx = next;
    }
}

static int hwnd_thread_has_dispatch_work_locked(HWNDManager* mgr, int idx, uint64_t now_ns)
{
    if (!mgr || idx < 0 || idx >= MAX_UI_THREADS) return 0;
    MyThreadQueue* tq = &mgr->threads[idx];
    if (!tq->valid || tq->external_pump) return 0;
    if (hwnd_queue_has_messages_locked(tq)) return 1;
    if (tq->timer_active && tq->timer_next_due_ns && tq->timer_next_due_ns <= now_ns) return 1;
    return 0;
}

static MyThreadQueue* get_or_create_thread_queue_locked(HWNDManager* mgr, uint32_t pid, uint32_t tid)
{
    int idx = find_thread_index_locked(mgr, pid, tid);
    if (idx >= 0) return &mgr->threads[idx];

    idx = hwnd_pop_thread_slot_locked(mgr);
    if (idx < 0) return NULL;

    MyThreadQueue* tq = &mgr->threads[idx];
    memset(tq, 0, sizeof(*tq));
    tq->valid = 1;
    tq->hash_next = -1;
    tq->dispatch_ready_next = -1;
    tq->timer_active_next = -1;
    tq->timer_next_due_ns = 0;
    tq->pid = pid;
    tq->tid = tid;
    tq->last_pump_ns = myos_now_ns();
    tq->next_timer_id = 1;
    snprintf(tq->name, sizeof(tq->name), "pid%u-tid%u", pid, tid);
    myqueue_init(&tq->queue);
    hwnd_thread_hash_insert_locked(mgr, idx);
    printf("[HWND] Create UI thread queue: pid=%u tid=%u\n", pid, tid);
    return tq;
}


static int hwnd_thread_ref_equal(const HWNDInputThreadRef* a, const HWNDInputThreadRef* b)
{
    return a && b && a->pid == b->pid && a->tid == b->tid;
}

static int hwnd_thread_ref_contains(const HWNDInputThreadRef* refs, int count, HWNDInputThreadRef v)
{
    for (int i = 0; i < count; ++i) {
        if (hwnd_thread_ref_equal(&refs[i], &v)) return 1;
    }
    return 0;
}

static int hwnd_find_thread_by_tid_locked(HWNDManager* mgr, uint32_t tid, HWNDInputThreadRef* out)
{
    if (!mgr || !tid) return 0;
    for (int i = 0; i < MAX_UI_THREADS; ++i) {
        if (mgr->threads[i].valid && mgr->threads[i].tid == tid) {
            if (out) {
                out->pid = mgr->threads[i].pid;
                out->tid = mgr->threads[i].tid;
            }
            return 1;
        }
    }
    return 0;
}

static void hwnd_input_group_broadcast_locked(HWNDManager* mgr)
{
    if (!mgr) return;
    mgr->input_group_epoch++;
    mgr->input_group_wakeups++;
    pthread_cond_broadcast(&mgr->input_group_wake);
    if (mgr->input_group_wake_cb) {
        mgr->input_group_waitable_wakeups++;
        mgr->input_group_wake_cb(mgr->input_group_wake_ctx);
    }
}

static void hwnd_input_group_broadcast(HWNDManager* mgr)
{
    if (!mgr) return;
    pthread_mutex_lock(&mgr->lock);
    hwnd_input_group_broadcast_locked(mgr);
    pthread_mutex_unlock(&mgr->lock);
}

static int hwnd_collect_attached_thread_group_locked(HWNDManager* mgr, uint32_t seedTid,
                                                     HWNDInputThreadRef* out, int maxOut)
{
    if (!mgr || !seedTid || !out || maxOut <= 0) return 0;
    HWNDInputThreadRef seed;
    if (!hwnd_find_thread_by_tid_locked(mgr, seedTid, &seed)) return 0;

    int count = 0;
    out[count++] = seed;
    for (int scan = 0; scan < count; ++scan) {
        uint32_t tid = out[scan].tid;
        for (int i = 0; i < MAX_INPUT_ATTACHMENTS; ++i) {
            if (!mgr->input_attach[i].valid) continue;
            uint32_t otherTid = 0;
            if (mgr->input_attach[i].a_tid == tid) otherTid = mgr->input_attach[i].b_tid;
            else if (mgr->input_attach[i].b_tid == tid) otherTid = mgr->input_attach[i].a_tid;
            else continue;

            HWNDInputThreadRef other;
            if (!hwnd_find_thread_by_tid_locked(mgr, otherTid, &other)) continue;
            if (!hwnd_thread_ref_contains(out, count, other) && count < maxOut)
                out[count++] = other;
        }
    }
    return count;
}

static void hwnd_wake_input_thread_locked(HWNDManager* mgr, uint32_t tid)
{
    if (!mgr || !tid) return;
    for (int i = 0; i < MAX_UI_THREADS; ++i) {
        if (mgr->threads[i].valid && mgr->threads[i].tid == tid)
            myqueue_wake(&mgr->threads[i].queue);
    }
}

int hwnd_attach_thread_input(HWNDManager* mgr, DWORD idAttach, DWORD idAttachTo, int attach)
{
    if (!mgr || !idAttach || !idAttachTo) return -1;
    if (idAttach == idAttachTo) return 1;

    pthread_mutex_lock(&mgr->lock);
    if (attach) {
        /* AttachThreadInput is a relationship between existing input queues;
           do not manufacture pid==tid placeholder queues, because later
           retrieval would observe the placeholder instead of the real
           (pid,tid) queue. */
        HWNDInputThreadRef a, b;
        if (!hwnd_find_thread_by_tid_locked(mgr, idAttach, &a) ||
            !hwnd_find_thread_by_tid_locked(mgr, idAttachTo, &b)) {
            pthread_mutex_unlock(&mgr->lock);
            return -1;
        }
    }

    for (int i = 0; i < MAX_INPUT_ATTACHMENTS; ++i) {
        HWNDInputAttach* e = &mgr->input_attach[i];
        if (!e->valid) continue;
        if ((e->a_tid == idAttach && e->b_tid == idAttachTo) ||
            (e->a_tid == idAttachTo && e->b_tid == idAttach)) {
            if (!attach) {
                memset(e, 0, sizeof(*e));
                if (mgr->input_attach_count) mgr->input_attach_count--;
                hwnd_wake_input_thread_locked(mgr, idAttach);
                hwnd_wake_input_thread_locked(mgr, idAttachTo);
                hwnd_input_group_broadcast_locked(mgr);
            }
            pthread_mutex_unlock(&mgr->lock);
            return 1;
        }
    }

    if (!attach) {
        pthread_mutex_unlock(&mgr->lock);
        return 1;
    }

    for (int i = 0; i < MAX_INPUT_ATTACHMENTS; ++i) {
        HWNDInputAttach* e = &mgr->input_attach[i];
        if (e->valid) continue;
        e->valid = 1;
        e->a_tid = idAttach;
        e->b_tid = idAttachTo;
        mgr->input_attach_count++;
        hwnd_wake_input_thread_locked(mgr, idAttach);
        hwnd_wake_input_thread_locked(mgr, idAttachTo);
        hwnd_input_group_broadcast_locked(mgr);
        pthread_mutex_unlock(&mgr->lock);
        return 1;
    }

    pthread_mutex_unlock(&mgr->lock);
    return 0;
}

int hwnd_collect_attached_thread_group(HWNDManager* mgr, DWORD seedTid, HWNDInputThreadRef* out, int maxOut)
{
    if (!mgr || !seedTid || !out || maxOut <= 0) return 0;
    pthread_mutex_lock(&mgr->lock);
    int count = hwnd_collect_attached_thread_group_locked(mgr, seedTid, out, maxOut);
    pthread_mutex_unlock(&mgr->lock);
    return count;
}

int hwnd_threads_input_attached(HWNDManager* mgr, DWORD idAttach, DWORD idAttachTo)
{
    if (!mgr || !idAttach || !idAttachTo) return 0;
    if (idAttach == idAttachTo) return 1;
    HWNDInputThreadRef refs[MAX_UI_THREADS];
    int count = hwnd_collect_attached_thread_group(mgr, idAttach, refs, MAX_UI_THREADS);
    for (int i = 0; i < count; ++i) {
        if (refs[i].tid == idAttachTo) return 1;
    }
    return 0;
}

int hwnd_get_attached_thread_message(HWNDManager* mgr, DWORD seedTid,
                                     HWND hwndFilter, UINT wMsgFilterMin, UINT wMsgFilterMax,
                                     int remove, MyMessage* out)
{
    if (!mgr || !seedTid) return 0;
    HWNDInputThreadRef refs[MAX_UI_THREADS];
    int count = hwnd_collect_attached_thread_group(mgr, seedTid, refs, MAX_UI_THREADS);
    if (count <= 0) return 0;
    for (int i = 0; i < count; ++i) {
        if (hwnd_get_thread_message(mgr, refs[i].pid, refs[i].tid,
                                    hwndFilter, wMsgFilterMin, wMsgFilterMax,
                                    remove, out))
            return 1;
    }
    return 0;
}

static int hwnd_get_attached_thread_message_locked(HWNDManager* mgr, DWORD seedTid,
                                                   HWND hwndFilter, UINT wMsgFilterMin, UINT wMsgFilterMax,
                                                   int remove, MyMessage* out)
{
    if (!mgr || !seedTid) return 0;
    HWNDInputThreadRef refs[MAX_UI_THREADS];
    int count = hwnd_collect_attached_thread_group_locked(mgr, seedTid, refs, MAX_UI_THREADS);
    if (count <= 0) return 0;

    /* Queued messages beat synthetic timers across the whole attached group.
       Keep the canonical queue-per-thread model, but do the wait-side scan
       while holding the manager lock so post/broadcast cannot slip between
       the final scan and the blocking condvar wait. */
    for (int i = 0; i < count; ++i) {
        int idx = find_thread_index_locked(mgr, refs[i].pid, refs[i].tid);
        if (idx >= 0 && myqueue_peek_match(&mgr->threads[idx].queue, out,
                                           hwndFilter, wMsgFilterMin, wMsgFilterMax,
                                           remove))
            return 1;
    }

    for (int i = 0; i < count; ++i) {
        int idx = find_thread_index_locked(mgr, refs[i].pid, refs[i].tid);
        if (idx >= 0 && synthesize_due_timer_locked(mgr, idx, &mgr->threads[idx],
                                                    hwndFilter, wMsgFilterMin, wMsgFilterMax,
                                                    remove, out))
            return 1;
    }
    return 0;
}

static int hwnd_next_attached_thread_timer_delay_ms_locked(HWNDManager* mgr, DWORD seedTid,
                                                          HWND hwndFilter, UINT wMsgFilterMin, UINT wMsgFilterMax,
                                                          uint64_t now_ns, int* out_ms)
{
    if (!mgr || !seedTid || !out_ms) return 0;
    HWNDInputThreadRef refs[MAX_UI_THREADS];
    int count = hwnd_collect_attached_thread_group_locked(mgr, seedTid, refs, MAX_UI_THREADS);
    int found = 0;
    int best = 0x7fffffff;
    for (int i = 0; i < count; ++i) {
        int idx = find_thread_index_locked(mgr, refs[i].pid, refs[i].tid);
        if (idx < 0) continue;
        int ms = 0;
        if (next_due_timer_delay_ms_locked(&mgr->threads[idx], hwndFilter, wMsgFilterMin, wMsgFilterMax, now_ns, &ms)) {
            if (!found || ms < best) best = ms;
            found = 1;
        }
    }
    if (found) *out_ms = best;
    return found;
}

static void hwnd_group_deadline_from_now_ms(struct timespec* ts, int timeout_ms)
{
    clock_gettime(CLOCK_MONOTONIC, ts);
    if (timeout_ms < 0) return;
    ts->tv_sec += timeout_ms / 1000;
    ts->tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec++;
        ts->tv_nsec -= 1000000000L;
    }
}

int hwnd_get_attached_thread_message_wait(HWNDManager* mgr, DWORD seedTid,
                                          HWND hwndFilter, UINT wMsgFilterMin, UINT wMsgFilterMax,
                                          int remove, int timeout_ms, MyMessage* out)
{
    if (!mgr || !seedTid) return 0;

    const uint64_t start_ns = myos_now_ns();
    const uint64_t user_timeout_ns = timeout_ms > 0 ? (uint64_t)timeout_ms * 1000000ull : 0;

    pthread_mutex_lock(&mgr->lock);
    for (;;) {
        if (hwnd_get_attached_thread_message_locked(mgr, seedTid,
                                                    hwndFilter, wMsgFilterMin, wMsgFilterMax,
                                                    remove, out)) {
            pthread_mutex_unlock(&mgr->lock);
            return 1;
        }

        HWNDInputThreadRef refs[MAX_UI_THREADS];
        int count = hwnd_collect_attached_thread_group_locked(mgr, seedTid, refs, MAX_UI_THREADS);
        if (count <= 0) {
            pthread_mutex_unlock(&mgr->lock);
            return 0;
        }

        if (timeout_ms == 0) {
            mgr->input_group_timeouts++;
            pthread_mutex_unlock(&mgr->lock);
            return 0;
        }

        int wait_ms = -1;
        uint64_t now_ns = myos_now_ns();
        if (timeout_ms > 0) {
            uint64_t elapsed = now_ns - start_ns;
            if (elapsed >= user_timeout_ns) {
                mgr->input_group_timeouts++;
                pthread_mutex_unlock(&mgr->lock);
                return 0;
            }
            uint64_t remaining_ms = (user_timeout_ns - elapsed + 999999ull) / 1000000ull;
            if (remaining_ms > (uint64_t)0x7fffffff) remaining_ms = (uint64_t)0x7fffffff;
            wait_ms = (int)remaining_ms;
        }

        int timer_ms = -1;
        if (hwnd_next_attached_thread_timer_delay_ms_locked(mgr, seedTid,
                                                           hwndFilter, wMsgFilterMin, wMsgFilterMax,
                                                           now_ns, &timer_ms)) {
            if (timer_ms <= 0) continue;
            if (wait_ms < 0 || timer_ms < wait_ms) wait_ms = timer_ms;
        }

        uint64_t before_epoch = mgr->input_group_epoch;
        mgr->input_group_waits++;
        int rc = 0;
        if (wait_ms < 0) {
            rc = pthread_cond_wait(&mgr->input_group_wake, &mgr->lock);
        } else {
            struct timespec ts;
            hwnd_group_deadline_from_now_ms(&ts, wait_ms);
            rc = pthread_cond_timedwait(&mgr->input_group_wake, &mgr->lock, &ts);
        }
        if (rc == ETIMEDOUT && mgr->input_group_epoch == before_epoch)
            mgr->input_group_timeouts++;
        (void)before_epoch;
        (void)rc;
        /* Wake, timeout, timer due, attach/detach or spurious wake: re-scan. */
    }
}

int hwnd_get_attached_thread_timer_delay_ms(HWNDManager* mgr, DWORD seedTid,
                                            HWND hwndFilter, UINT wMsgFilterMin, UINT wMsgFilterMax,
                                            int* out_ms)
{
    if (!mgr || !seedTid || !out_ms) return 0;
    pthread_mutex_lock(&mgr->lock);
    int got = hwnd_next_attached_thread_timer_delay_ms_locked(mgr, seedTid,
                                                              hwndFilter,
                                                              wMsgFilterMin,
                                                              wMsgFilterMax,
                                                              myos_now_ns(),
                                                              out_ms);
    pthread_mutex_unlock(&mgr->lock);
    return got;
}

void hwnd_set_input_group_wake_callback(HWNDManager* mgr,
                                        HWNDInputGroupWakeCallback cb,
                                        void* ctx)
{
    if (!mgr) return;
    pthread_mutex_lock(&mgr->lock);
    mgr->input_group_wake_cb = cb;
    mgr->input_group_wake_ctx = ctx;
    pthread_mutex_unlock(&mgr->lock);
}

DWORD hwnd_get_attached_thread_queue_status_bits(HWNDManager* mgr, DWORD seedTid, UINT flags)
{
    if (!mgr || !seedTid || !flags) return 0;
    HWNDInputThreadRef refs[MAX_UI_THREADS];
    int count = hwnd_collect_attached_thread_group(mgr, seedTid, refs, MAX_UI_THREADS);
    DWORD status = 0;
    for (int i = 0; i < count; ++i)
        status |= hwnd_get_thread_queue_status_bits(mgr, refs[i].pid, refs[i].tid, flags);
    return status;
}

int hwnd_attached_thread_queue_has_status(HWNDManager* mgr, DWORD seedTid, UINT flags)
{
    if (!mgr || !seedTid || !flags) return 0;
    HWNDInputThreadRef refs[MAX_UI_THREADS];
    int count = hwnd_collect_attached_thread_group(mgr, seedTid, refs, MAX_UI_THREADS);
    for (int i = 0; i < count; ++i) {
        if (hwnd_thread_queue_has_status(mgr, refs[i].pid, refs[i].tid, flags)) return 1;
    }
    return 0;
}

static void maybe_destroy_thread_queue_locked(HWNDManager* mgr, uint32_t pid, uint32_t tid)
{
    int idx = find_thread_index_locked(mgr, pid, tid);
    if (idx < 0 || mgr->threads[idx].owner_window_count > 0) return;
    hwnd_dispatch_ready_remove_idx_locked(mgr, idx);
    hwnd_timer_active_remove_idx_locked(mgr, idx);
    hwnd_thread_hash_remove_locked(mgr, idx);
    (void)myqueue_drain_sync_messages(&mgr->threads[idx].queue, 0, 0, hwnd_reply_message_context);
    myqueue_destroy(&mgr->threads[idx].queue);
    memset(&mgr->threads[idx], 0, sizeof(mgr->threads[idx]));
    mgr->threads[idx].hash_next = -1;
    hwnd_push_thread_slot_locked(mgr, idx);
    printf("[HWND] Destroy UI thread queue: pid=%u tid=%u\n", pid, tid);
}


static int timer_message_matches(const MyUserTimer* t, HWND hwndFilter,
                                 UINT wMsgFilterMin, UINT wMsgFilterMax)
{
    if (!t || !t->valid) return 0;
    if (hwndFilter && t->hwnd != hwndFilter) return 0;
    if (wMsgFilterMin || wMsgFilterMax) {
        if (WM_TIMER < wMsgFilterMin || WM_TIMER > wMsgFilterMax) return 0;
    }
    return 1;
}

static uint64_t timer_period_ns(UINT elapse_ms)
{
    UINT ms = elapse_ms ? elapse_ms : 1u;
    return (uint64_t)ms * 1000000ull;
}

static void timer_advance_phase(MyUserTimer* t, uint64_t now_ns)
{
    if (!t || !t->valid) return;
    uint64_t step = timer_period_ns(t->elapse_ms);
    if (!step) step = 1000000ull;

    /* v149: preserve timer phase.  Advance by period, then skip missed
       periods phase-aligned instead of anchoring the next tick to now. */
    t->next_due_ns += step;
    if (t->next_due_ns <= now_ns) {
        uint64_t missed = (now_ns - t->next_due_ns) / step + 1ull;
        t->next_due_ns += missed * step;
    }
    t->fire_count++;
}

static int synthesize_due_timer_locked(HWNDManager* mgr, int tidx, MyThreadQueue* tq, HWND hwndFilter,
                                       UINT wMsgFilterMin, UINT wMsgFilterMax,
                                       int remove, MyMessage* out)
{
    if (!tq || !out) return 0;
    uint64_t now = myos_now_ns();
    /* v924 (perf A11/D4-3): nothing-due early-out on the GetMessage hot path.
       timer_next_due_ns is the earliest due across ALL of this queue's valid
       timers, so if none are active or the earliest is still future, no timer
       (filtered or not) can be due -- skip the MAX_USER_TIMERS scan. */
    if (!tq->timer_active || tq->timer_next_due_ns > now) return 0;
    int best = -1;
    uint64_t best_due = UINT64_MAX;

    for (int i = 0; i < MAX_USER_TIMERS; ++i) {
        MyUserTimer* t = &tq->timers[i];
        if (!timer_message_matches(t, hwndFilter, wMsgFilterMin, wMsgFilterMax)) continue;
        if (t->next_due_ns > now) continue;
        if (t->next_due_ns < best_due) {
            best = i;
            best_due = t->next_due_ns;
        }
    }

    if (best < 0) return 0;

    MyUserTimer* t = &tq->timers[best];
    memset(out, 0, sizeof(*out));
    out->size = sizeof(*out);
    out->type = 1;
    out->sender_pid = tq->pid;
    out->sender_tid = tq->tid;
    out->target_pid = tq->pid;
    out->target_tid = tq->tid;
    out->hwnd = t->hwnd;
    out->msg = WM_TIMER;
    out->wparam = (WPARAM)t->id;
    out->lparam = (LPARAM)t->callback;
    out->priority = MYMSG_PRIO_BACKGROUND;
    out->lane = _MSG_LANE_TIMER;
    out->state = _MSG_STATE_QUEUED;
    out->timestamp_ns = now;

    if (remove) {
        timer_advance_phase(t, now);
        hwnd_timer_recompute_queue_locked(mgr, tidx);
    }
    return 1;
}

static int next_due_timer_delay_ms_locked(MyThreadQueue* tq, HWND hwndFilter,
                                          UINT wMsgFilterMin, UINT wMsgFilterMax,
                                          uint64_t now_ns, int* out_ms)
{
    if (!tq || !out_ms) return 0;
    uint64_t best_due = UINT64_MAX;
    for (int i = 0; i < MAX_USER_TIMERS; ++i) {
        MyUserTimer* t = &tq->timers[i];
        if (!timer_message_matches(t, hwndFilter, wMsgFilterMin, wMsgFilterMax)) continue;
        if (t->next_due_ns < best_due) best_due = t->next_due_ns;
    }
    if (best_due == UINT64_MAX) return 0;
    if (best_due <= now_ns) { *out_ms = 0; return 1; }
    uint64_t delta_ns = best_due - now_ns;
    uint64_t delta_ms = (delta_ns + 999999ull) / 1000000ull;
    if (delta_ms > (uint64_t)0x7fffffff) delta_ms = (uint64_t)0x7fffffff;
    *out_ms = (int)delta_ms;
    return 1;
}

static int find_timer_slot_locked(MyThreadQueue* tq, HWND hwnd, UINT_PTR id)
{
    if (!tq) return -1;
    for (int i = 0; i < MAX_USER_TIMERS; ++i) {
        MyUserTimer* t = &tq->timers[i];
        if (t->valid && t->hwnd == hwnd && t->id == id) return i;
    }
    return -1;
}

static int timer_id_in_use_locked(MyThreadQueue* tq, HWND hwnd, UINT_PTR id)
{
    return find_timer_slot_locked(tq, hwnd, id) >= 0;
}

static void prune_timers_for_hwnd_locked(HWNDManager* mgr, HWND hwnd)
{
    if (!mgr || !hwnd) return;
    int any_changed = 0;
    
    int idx = mgr->timer_active_head;
    int guard = 0;
    while (idx >= 0 && idx < MAX_UI_THREADS && guard++ < MAX_UI_THREADS) {
        MyThreadQueue* tq = &mgr->threads[idx];
        int next = tq->timer_active_next;
        if (tq->valid) {
            int changed = 0;
            for (int j = 0; j < MAX_USER_TIMERS; ++j) {
                if (tq->timers[j].valid && tq->timers[j].hwnd == hwnd) {
                    memset(&tq->timers[j], 0, sizeof(tq->timers[j]));
                    changed = 1;
                    any_changed = 1;
                }
            }
            if (changed) {
                hwnd_timer_recompute_queue_locked(mgr, idx);
                myqueue_wake(&tq->queue);
            }
        }
        idx = next;
    }
    if (any_changed) hwnd_input_group_broadcast_locked(mgr);
}


static void hwnd_sync_state_mirror_header_locked(HWNDManager* mgr)
{
    mgr->state_section.updateSerial++;
    mgr->state_section.version = MYOS_WINDOWSTATE_LAYOUT_VERSION;
    mgr->state_section.cbSize = sizeof(mgr->state_section);
    mgr->state_section.magic = MYOS_WINDOWSTATE_MAGIC;
    mgr->state_section.capacity = MAX_HWNDS;
    snprintf(mgr->state_section.sectionName, sizeof(mgr->state_section.sectionName), "%s", MYOS_WINDOWSTATE_SECTION_NAME);
}

static void hwnd_sync_state_mirror_locked(HWNDManager* mgr)
{
    if (!mgr || !mgr->state_section_mirror) return;
    hwnd_sync_state_mirror_header_locked(mgr);
    memcpy(mgr->state_section_mirror, &mgr->state_section, sizeof(mgr->state_section));
}


static void hwnd_sync_state_mirror_slot_locked(HWNDManager* mgr, int idx)
{
    if (!mgr || !mgr->state_section_mirror) return;
    if (idx < 0 || idx >= MAX_HWNDS) { hwnd_sync_state_mirror_locked(mgr); return; }
    hwnd_sync_state_mirror_header_locked(mgr);
    memcpy(mgr->state_section_mirror, &mgr->state_section, offsetof(MyWindowStateSection, states));
    memcpy(&mgr->state_section_mirror->states[idx], &mgr->state_section.states[idx],
           sizeof(mgr->state_section.states[idx]));
}

/* v924 A12: defined beside the owner-signature readers below; used by the
   state mutation sites above them. */
static void hwnd_owner_serial_bump_locked(DWORD ownerPid, int bumpContent);

int hwnd_attach_window_state_section(HWNDManager* mgr, MyWindowStateSection* sharedView)
{
    if (!mgr || !sharedView) return 0;
    pthread_mutex_lock(&mgr->lock);
    mgr->state_section_mirror = sharedView;
    memset(mgr->state_section_mirror, 0, sizeof(*mgr->state_section_mirror));
    hwnd_sync_state_mirror_locked(mgr);
    pthread_mutex_unlock(&mgr->lock);
    return 1;
}

/* v922-fix: a full Hook is ~17KB (it embeds a Capability by value), so a
   Hook[MAX_HOOKS] snapshot is ~1.08MB on the stack.  run_hooks sits deep in the
   synchronous message-dispatch path, and a single stack frame larger than the
   1MB stack guard gap faults on entry regardless of remaining rlimit (SIGSEGV
   at the function prologue).  run_hooks only needs the callback, its userdata
   and the owning capability name for logging, so snapshot just those. */
typedef struct {
    HookProc proc;
    void*    userdata;
    char     cap_name[32];
} HookCallSnapshot;

static int copy_hooks(HWNDManager* mgr, HookCallSnapshot* out, int max_hooks)
{
    int n = 0;
    pthread_mutex_lock(&mgr->lock);
    for (int i = 0; i < MAX_HOOKS && n < max_hooks; i++) {
        if (mgr->chain.hooks[i].proc) {
            out[n].proc = mgr->chain.hooks[i].proc;
            out[n].userdata = mgr->chain.hooks[i].userdata;
            snprintf(out[n].cap_name, sizeof(out[n].cap_name), "%s",
                     mgr->chain.hooks[i].cap.name);
            n++;
        }
    }
    pthread_mutex_unlock(&mgr->lock);
    return n;
}

static int run_hooks(HWNDManager* mgr, HWND target,
                     UINT msg, WPARAM* wp, LPARAM* lp)
{
    /* v924 (perf A11/D4-8): zero hooks is the shipped configuration.  Skip the
       mgr->lock + 64 x ~17KB-strided copy_hooks walk that ran on EVERY
       dispatched message.  chain.count is maintained under the lock at
       install(++, hwnd.c:1622) / remove(--, :1641); a stale read here at worst
       misses a brand-new hook for one in-flight message (benign / MSDN-ok). */
    if (mgr && mgr->chain.count <= 0) return HOOK_ALLOW;
    HookCallSnapshot snapshot[MAX_HOOKS];
    int count = copy_hooks(mgr, snapshot, MAX_HOOKS);
    WPARAM oldWp = wp ? *wp : 0;
    LPARAM oldLp = lp ? *lp : 0;
    int observed = 0;

    for (int i = 0; i < count; i++) {
        observed = 1;
        int result = snapshot[i].proc(target, msg, wp, lp, snapshot[i].userdata);
        if (result == HOOK_BLOCK) {
            printf("[HOOK] Message 0x%04x an hwnd=%u blockiert von '%s'\n",
                   msg, target, snapshot[i].cap_name);
            return HOOK_BLOCK;
        }
        if (result == HOOK_MODIFIED)
            observed = 2;
    }
    if (wp && lp && (*wp != oldWp || *lp != oldLp))
        observed = 2;
    return observed ? HOOK_MODIFIED : HOOK_ALLOW;
}

static int copy_entry_for_hwnd(HWNDManager* mgr, HWND hwnd, HWNDEntry* out)
{
    int ok = 0;
    pthread_mutex_lock(&mgr->lock);
    int idx = find_entry_index(mgr, hwnd);
    if (idx >= 0) {
        if (out) *out = mgr->entries[idx];
        ok = 1;
    }
    pthread_mutex_unlock(&mgr->lock);
    return ok;
}

static HWND hwnd_create_internal(HWNDManager* mgr, HWNDWndProc proc,
                                void* userdata, Capability cap, int send_create)
{
    HWND hwnd = 0;

    pthread_mutex_lock(&mgr->lock);
    if (mgr->count < MAX_HWNDS) {
        int i = hwnd_pop_hwnd_slot_locked(mgr);
        if (i >= 0) {
            uint32_t owner_pid = cap.id;
            uint32_t owner_tid = cap.id; // PoC: ein UI-Thread pro App/Cap
            MyThreadQueue* tq = get_or_create_thread_queue_locked(mgr, owner_pid, owner_tid);
            if (!tq) {
                hwnd_push_hwnd_slot_locked(mgr, i);
            } else {
                HWNDEntry* e = &mgr->entries[i];

                /* v182: WSTS slots are retained diagnostic slots, but the
                   slot itself is reused when the HWND entry becomes free.
                   A reused tombstone is no longer a destroyed slot; keep the
                   header counters in sync with the per-slot truth before the
                   new HWND overwrites it. */
                MyWindowState* prevSt = &mgr->state_section.states[i];
                if (prevSt->hWnd) {
                    if (prevSt->destroyed || (prevSt->flags & MYWSF_DESTROYED)) {
                        if (mgr->state_section.destroyedCount) mgr->state_section.destroyedCount--;
                    } else {
                        if (mgr->state_section.activeCount) mgr->state_section.activeCount--;
                    }
                }

                uint32_t generation = ++mgr->hwnd_generations[i];
                if (generation == 0) generation = ++mgr->hwnd_generations[i];
                generation &= 0xffu;
                if (generation == 0) {
                    generation = 1;
                    mgr->hwnd_generations[i] = generation;
                }

                memset(e, 0, sizeof(*e));
                e->hwnd_slot = (uint32_t)i;
                e->hwnd_generation = generation;
                e->hwnd_state = send_create ? _HWND_STATE_LIVE : _HWND_STATE_NCCREATE;
                e->hwnd      = hwnd_make_value((uint32_t)i, generation);
                mgr->next_hwnd++;
                e->wndproc   = proc;
                e->userdata  = userdata;
                e->cap_ref   = cap_store_intern(&cap);
                e->cap       = cap;
                e->owner_pid = owner_pid;
                e->owner_tid = owner_tid;
                e->valid     = 1;
                tq->owner_window_count++;

                // v17: reserve a state slot immediately. WindowManager fills
                // the real RECT/title/visibility right after the chrome object exists.
                memset(&mgr->state_section.states[i], 0, sizeof(MyWindowState));
                mgr->state_section.states[i].cbSize = sizeof(MyWindowState);
                mgr->state_section.states[i].seqBegin = 1; // odd while initializing
                mgr->state_section.states[i].hWnd = e->hwnd;
                mgr->state_section.states[i].ownerPid = owner_pid;
                mgr->state_section.states[i].ownerTid = owner_tid;
                mgr->state_section.states[i].visible = TRUE;
                mgr->state_section.states[i].enabled = TRUE;
                mgr->state_section.states[i].destroyed = FALSE;
                mgr->state_section.states[i].flags = MYWSF_VISIBLE;
                mgr->state_section.states[i].dirtyFlags = MYWS_DIRTY_OWNER|MYWS_DIRTY_VISIBLE;
                mgr->state_section.states[i].stateVersion = mgr->state_section.updateSerial++;
                mgr->state_section.states[i].updateSerial = mgr->state_section.states[i].stateVersion;
                e->hot_flags = mgr->state_section.states[i].flags;
                e->hot_update_serial = mgr->state_section.states[i].updateSerial;
                mgr->state_section.states[i].lastMessage = send_create ? WM_CREATE : WM_NCCREATE;
                mgr->state_section.states[i].seqEnd = 2;
                mgr->state_section.states[i].seqBegin = 2;
                mgr->state_section.activeCount++;
                hwnd_owner_serial_bump_locked(owner_pid, 1); /* v924 A12 */
                hwnd_sync_state_mirror_slot_locked(mgr, i); /* v924 A4 */

                mgr->count++;
                hwnd = e->hwnd;
            }
        }
    }
    pthread_mutex_unlock(&mgr->lock);

    if (!hwnd) return 0;

    printf("[HWND] CreateWindow: hwnd=%u app='%s'\n", hwnd, cap.name);
    if (send_create && proc)
        proc(hwnd, WM_CREATE, 0, 0, userdata);
    return hwnd;
}

HWND hwnd_create(HWNDManager* mgr, HWNDWndProc proc,
                 void* userdata, Capability cap)
{
    return hwnd_create_internal(mgr, proc, userdata, cap, 1);
}

HWND hwnd_create_no_create(HWNDManager* mgr, HWNDWndProc proc,
                           void* userdata, Capability cap)
{
    return hwnd_create_internal(mgr, proc, userdata, cap, 0);
}

static int post_signal_unlocked(HWNDManager* mgr, const Capability* sender,
                                HWND queueTarget, HWND source, UINT msg,
                                WPARAM wp, LPARAM lp);

void hwnd_destroy(HWNDManager* mgr, HWND hwnd)
{
    HWNDWndProc proc = NULL;
    void* userdata = NULL;
    uint32_t owner_pid = 0, owner_tid = 0;
    Capability src_cap;
    memset(&src_cap, 0, sizeof(src_cap));
    HWND targets[MAX_SUBSCRIPTIONS + 1];
    int target_count = 0;
    DWORD final_version = 0;

    // v42: USER32-like destroy ordering. WM_DESTROY is delivered while
    // IsWindow(hwnd) is still true and WindowLong/UserData is still readable.
    // Only after that do we unlink the HWND and send the final WM_NCDESTROY.
    pthread_mutex_lock(&mgr->lock);
    int idx = find_entry_index(mgr, hwnd);
    if (idx >= 0) {
        HWNDEntry* e = &mgr->entries[idx];
        proc = e->wndproc;
        userdata = e->userdata;
        owner_pid = e->owner_pid;
        owner_tid = e->owner_tid;
        src_cap = e->cap;
        if (e->hwnd_state == _HWND_STATE_LIVE || e->hwnd_state == _HWND_STATE_NCCREATE)
            e->hwnd_state = _HWND_STATE_DESTROY_PENDING;
    }
    pthread_mutex_unlock(&mgr->lock);

    if (!proc) return;
    proc(hwnd, WM_DESTROY, 0, 0, userdata);

    pthread_mutex_lock(&mgr->lock);
    idx = find_entry_index(mgr, hwnd);
    if (idx >= 0) {
        HWNDEntry* e = &mgr->entries[idx];
        owner_pid = e->owner_pid;
        owner_tid = e->owner_tid;
        src_cap = e->cap;

        MyWindowState* st = &mgr->state_section.states[idx];
        DWORD seq = st->seqEnd + 1;
        if ((seq & 1u) == 0) seq++;
        st->seqBegin = seq;
        st->visible = FALSE;
        st->minimized = FALSE;
        st->active = FALSE;
        st->focused = FALSE;
        st->enabled = FALSE;
        st->hasCapture = FALSE;
        st->destroyed = TRUE;
        st->flags = MYWSF_DESTROYED;
        st->dirtyFlags = MYWS_DIRTY_DESTROY|MYWS_DIRTY_VISIBLE|MYWS_DIRTY_FOCUS;
        st->lastMessage = WM_DESTROY;
        st->stateVersion = mgr->state_section.updateSerial++;
        st->updateSerial = st->stateVersion;
        e->hot_flags = st->flags;
        e->hot_update_serial = st->updateSerial;
        final_version = st->stateVersion;
        st->seqEnd = seq + 1;
        st->seqBegin = st->seqEnd;
        if (mgr->state_section.activeCount) mgr->state_section.activeCount--;
        mgr->state_section.destroyedCount++;
        hwnd_owner_serial_bump_locked(st->ownerPid, 1); /* v924 A12 */
        hwnd_sync_state_mirror_slot_locked(mgr, (int)(st - mgr->state_section.states)); /* v924 A4 */

        UINT target_msgs[MAX_SUBSCRIPTIONS + 1];
        targets[target_count] = hwnd;
        target_msgs[target_count] = WM_DESTROY;
        target_count++;
        for (int i = 0; i < MAX_SUBSCRIPTIONS && target_count < MAX_SUBSCRIPTIONS + 1; i++) {
            HWNDSubscription* sub = &mgr->subscriptions[i];
            if (!sub->valid) continue;
            if (sub->source != hwnd && sub->source != 0) continue;
            if ((sub->msgMin || sub->msgMax) && (WM_DESTROY < sub->msgMin || WM_DESTROY > sub->msgMax)) continue;
            targets[target_count] = sub->subscriber;
            target_msgs[target_count] = sub->source == 0 ? WM_MYOS_HWND_STATE_DIRTY : WM_DESTROY;
            target_count++;
        }

        for (int i = 0; i < target_count; i++) {
            post_signal_unlocked(mgr, &src_cap, targets[i], hwnd, target_msgs[i], (WPARAM)hwnd, (LPARAM)final_version);
        }

        for (int i = 0; i < MAX_SUBSCRIPTIONS; i++) {
            HWNDSubscription* sub = &mgr->subscriptions[i];
            if (sub->valid && (sub->source == hwnd || sub->subscriber == hwnd)) {
                memset(sub, 0, sizeof(*sub));
                if (mgr->subscription_count) mgr->subscription_count--;
            }
        }

        prune_timers_for_hwnd_locked(mgr, hwnd);
        e->hwnd_state = _HWND_STATE_NCDESTROY;
        int tidx = find_thread_index_locked(mgr, owner_pid, owner_tid);
        if (tidx >= 0 && mgr->threads[tidx].owner_window_count > 0)
            mgr->threads[tidx].owner_window_count--;
        memset(e, 0, sizeof(*e));
        mgr->count--;
        hwnd_push_hwnd_slot_locked(mgr, idx);
        maybe_destroy_thread_queue_locked(mgr, owner_pid, owner_tid);
    }
    pthread_mutex_unlock(&mgr->lock);

    _ObjectUnregister(hwnd);
    proc(hwnd, WM_NCDESTROY, 0, 0, userdata);
    printf("[HWND] DestroyWindow: hwnd=%u\n", hwnd);
}

int hwnd_post_routed(HWNDManager* mgr, const Capability* sender,
                     HWND target, UINT msg, WPARAM wp, LPARAM lp,
                     const _MsgRouteDescriptor* route)
{
    if (!sender || !(sender->flags & CAP_IPC)) {
        printf("[HWND] PostMessage verweigert: kein CAP_IPC\n");
        return -1;
    }

    int hookResult = run_hooks(mgr, target, msg, &wp, &lp);
    if (hookResult == HOOK_BLOCK)
        return 0;

    MyThreadQueue* tq = NULL;
    MyMessage m;
    memset(&m, 0, sizeof(m));

    pthread_mutex_lock(&mgr->lock);
    int idx = find_entry_index(mgr, target);
    if (idx < 0) {
        pthread_mutex_unlock(&mgr->lock);
        printf("[HWND] PostMessage: hwnd=%u nicht gefunden\n", target);
        return -1;
    }

    HWNDEntry* e = &mgr->entries[idx];
    int tidx = find_thread_index_locked(mgr, e->owner_pid, e->owner_tid);
    if (tidx >= 0) tq = &mgr->threads[tidx];

    m.size       = sizeof(m);
    m.type       = 1; // HWND/UI message
    m.sender_pid = sender->id;
    m.sender_tid = sender->id;
    m.target_pid = e->owner_pid;
    m.target_tid = e->owner_tid;
    m.hwnd       = target;
    m.msg        = msg;
    m.wparam     = wp;
    m.lparam     = lp;
    m.priority   = mymsg_default_priority(msg);
    m.route_hwnd = target;
    pthread_mutex_unlock(&mgr->lock);

    if (route)
        mymsg_apply_route_descriptor(&m, route);
    if (!m.route_reason)
        m.route_reason = mymsg_default_route_reason(msg, m.flags, mymsg_default_input_kind(msg));
    if (hookResult == HOOK_MODIFIED)
        m.route_reason |= _MSG_ROUTE_REASON_HOOK;

    if (!tq) {
        printf("[HWND] PostMessage: keine ThreadQueue für hwnd=%u\n", target);
        return -1;
    }

    int r = myqueue_post(&tq->queue, &m);
    if (r != 0) {
        printf("[HWND] PostMessage: Queue voll hwnd=%u dropped/coalesced möglich\n", target);
        return -1;
    }
    if (getenv("MYOS_QTRACE"))
        fprintf(stderr, "[QPOST] hwnd=%u msg=%u -> target_pid=%u target_tid=%u sender=%u\n",
                (unsigned)target, msg, (unsigned)m.target_pid, (unsigned)m.target_tid, (unsigned)sender->id);
    hwnd_dispatch_ready_mark_by_ids(mgr, m.target_pid, m.target_tid);
    hwnd_input_group_broadcast(mgr);
    return 0;
}

int hwnd_post(HWNDManager* mgr, const Capability* sender,
              HWND target, UINT msg, WPARAM wp, LPARAM lp)
{
    return hwnd_post_routed(mgr, sender, target, msg, wp, lp, NULL);
}

#define HWND_SMTO_BLOCK              0x0001u
#define HWND_SMTO_ABORTIFHUNG        0x0002u
#define HWND_SMTO_NOTIMEOUTIFNOTHUNG 0x0008u
#define HWND_SMTO_ERRORONEXIT        0x0020u
#define HWND_SMTO_HUNG_MS            750u

int hwnd_send_timeout_ex(HWNDManager* mgr, const Capability* sender,
                         HWND target, UINT msg, WPARAM wp, LPARAM lp,
                         unsigned send_flags, int timeout_ms, LRESULT* lpResult)
{
    if (!sender || !(sender->flags & CAP_IPC)) {
        printf("[HWND] SendMessageTimeout verweigert: kein CAP_IPC\n");
        return -1;
    }

    if (run_hooks(mgr, target, msg, &wp, &lp) == HOOK_BLOCK)
        return 0;

    HWNDWndProc proc = NULL;
    void* userdata = NULL;
    uint32_t owner_pid = 0, owner_tid = 0;
    int external_pump = 0;
    MyThreadQueue* tq = NULL;

    pthread_mutex_lock(&mgr->lock);
    int idx = find_entry_index(mgr, target);
    if (idx >= 0) {
        proc = mgr->entries[idx].wndproc;
        userdata = mgr->entries[idx].userdata;
        owner_pid = mgr->entries[idx].owner_pid;
        owner_tid = mgr->entries[idx].owner_tid;
        int tidx = find_thread_index_locked(mgr, owner_pid, owner_tid);
        if (tidx >= 0) {
            tq = &mgr->threads[tidx];
            external_pump = tq->external_pump;
        }
    }
    pthread_mutex_unlock(&mgr->lock);

    if (!proc || !owner_pid || !owner_tid) {
        if ((send_flags & HWND_SMTO_ERRORONEXIT) && lpResult) *lpResult = 0;
        return -1;
    }

    /* v394: SMTO_ABORTIFHUNG is a pre-send escape hatch.  The existing myOS
       hung heuristic treats a queue that has not pumped for the threshold while
       work is pending, or a WndProc dispatch that runs too long, as hung. */
    if ((send_flags & HWND_SMTO_ABORTIFHUNG) && hwnd_is_window_hung(mgr, target, HWND_SMTO_HUNG_MS)) {
        pthread_mutex_lock(&mgr->lock);
        int tidx = find_thread_index_locked(mgr, owner_pid, owner_tid);
        if (tidx >= 0) mgr->threads[tidx].send_timeout_count++;
        pthread_mutex_unlock(&mgr->lock);
        if (lpResult) *lpResult = 0;
        return -2;
    }

    // Same-thread / legacy non-external queues stay direct for now. The v21 proof
    // is specifically cross-thread SendMessageTimeout to self-pumped app queues.
    if (!external_pump || (owner_pid == sender->id && owner_tid == sender->id)) {
        pthread_mutex_lock(&mgr->lock);
        int tidx = find_thread_index_locked(mgr, owner_pid, owner_tid);
        if (tidx >= 0) {
            mgr->threads[tidx].send_depth++;
            mgr->threads[tidx].in_send_dispatch = 1;
            mgr->threads[tidx].send_count++;
        }
        pthread_mutex_unlock(&mgr->lock);
        MyUserEnterSendDispatch(0x00000001u, NULL);
        proc(target, msg, wp, lp, userdata);
        LRESULT directResult = MyUserHasRepliedCurrentSend() ? MyUserGetReplyResultCurrentSend() : 0;
        MyUserLeaveSendDispatch();
        if (lpResult) *lpResult = directResult;
        pthread_mutex_lock(&mgr->lock);
        hwnd_touch_visual_locked(mgr, target, msg);
        tidx = find_thread_index_locked(mgr, owner_pid, owner_tid);
        if (tidx >= 0) {
            if (mgr->threads[tidx].send_depth) mgr->threads[tidx].send_depth--;
            mgr->threads[tidx].in_send_dispatch = 0;
        }
        pthread_mutex_unlock(&mgr->lock);
        return 0;
    }

    MySyncSendContext* ctx = (MySyncSendContext*)calloc(1, sizeof(MySyncSendContext));
    if (!ctx) return -1;
    pthread_mutex_init(&ctx->lock, NULL);
    pthread_cond_init(&ctx->cond, NULL);

    MyMessage m; memset(&m, 0, sizeof(m));
    m.size = sizeof(m);
    m.type = 1;
    m.sender_pid = sender->id;
    m.sender_tid = sender->id;
    m.target_pid = owner_pid;
    m.target_tid = owner_tid;
    m.hwnd = target;
    m.msg = msg;
    m.wparam = wp;
    m.lparam = lp;
    m.priority = mymsg_default_priority(msg);
    m.flags = MYMSG_FLAG_SYNC_REQ;
    m.sync_ctx = ctx;

    int post_r = myqueue_post(&tq->queue, &m);
    if (post_r != 0) {
        pthread_cond_destroy(&ctx->cond);
        pthread_mutex_destroy(&ctx->lock);
        free(ctx);
        return -1;
    }
    hwnd_dispatch_ready_mark_by_ids(mgr, m.target_pid, m.target_tid);
    hwnd_input_group_broadcast(mgr);

    pthread_mutex_lock(&mgr->lock);
    int tidx = find_thread_index_locked(mgr, owner_pid, owner_tid);
    if (tidx >= 0) mgr->threads[tidx].send_count++;
    pthread_mutex_unlock(&mgr->lock);

    pthread_mutex_lock(&ctx->lock);
    while (!ctx->done) {
        int wait_ms = timeout_ms;
        if ((send_flags & HWND_SMTO_NOTIMEOUTIFNOTHUNG) && timeout_ms >= 0)
            wait_ms = timeout_ms > 0 ? timeout_ms : 1;
        int r = cond_wait_ms(&ctx->cond, &ctx->lock, wait_ms);
        if (r == ETIMEDOUT) {
            int still_extend = 0;
            if ((send_flags & HWND_SMTO_NOTIMEOUTIFNOTHUNG) && timeout_ms >= 0) {
                /* Windows keeps waiting past uTimeout while the receiver is
                   not considered hung.  myOS maps that to its existing 750ms
                   pump/dispatch hung heuristic. */
                still_extend = !hwnd_is_window_hung(mgr, target, HWND_SMTO_HUNG_MS);
            }
            if (still_extend)
                continue;
            ctx->timed_out = 1;
            pthread_mutex_unlock(&ctx->lock);
            pthread_mutex_lock(&mgr->lock);
            tidx = find_thread_index_locked(mgr, owner_pid, owner_tid);
            if (tidx >= 0) mgr->threads[tidx].send_timeout_count++;
            pthread_mutex_unlock(&mgr->lock);
            printf("[HWND] SendMessageTimeout: TIMEOUT sender=%u target=%u msg=0x%04x flags=0x%x timeout=%dms\n",
                   sender->id, target, msg, send_flags, timeout_ms);
            if (lpResult) *lpResult = 0;
            return -2;
        }
        // For nonzero timeout we only wait once; for spurious wake, recompute by retrying.
    }
    LRESULT syncResult = ctx->result;
    pthread_mutex_unlock(&ctx->lock);
    if (lpResult) *lpResult = syncResult;
    return 0;
}

int hwnd_send_timeout(HWNDManager* mgr, const Capability* sender,
                      HWND target, UINT msg, WPARAM wp, LPARAM lp,
                      int timeout_ms, LRESULT* lpResult)
{
    return hwnd_send_timeout_ex(mgr, sender, target, msg, wp, lp, 0u, timeout_ms, lpResult);
}


int hwnd_send(HWNDManager* mgr, const Capability* sender,
              HWND target, UINT msg, WPARAM wp, LPARAM lp)
{
    /* v393: internal synchronous send follows SendMessage blocking semantics;
       callers that need bounded waits must use hwnd_send_timeout explicitly. */
    return hwnd_send_timeout_ex(mgr, sender, target, msg, wp, lp, 0u, -1, NULL);
}

uint32_t hwnd_set_hook(HWNDManager* mgr, HookProc proc,
                       void* userdata, Capability cap)
{
    if (!(cap.flags & CAP_HOOK)) {
        printf("[HWND] SetHook verweigert: '%s' hat kein CAP_HOOK\n", cap.name);
        return 0;
    }

    pthread_mutex_lock(&mgr->lock);
    HookChain* chain = &mgr->chain;
    if (chain->count >= MAX_HOOKS) {
        pthread_mutex_unlock(&mgr->lock);
        return 0;
    }

    for (int i = 0; i < MAX_HOOKS; i++) {
        if (!chain->hooks[i].proc) {
            chain->hooks[i].proc     = proc;
            chain->hooks[i].userdata = userdata;
            chain->hooks[i].cap      = cap;
            chain->hooks[i].hook_id  = chain->next_id++;
            chain->count++;
            uint32_t id = chain->hooks[i].hook_id;
            pthread_mutex_unlock(&mgr->lock);
            printf("[HWND] Hook gesetzt von '%s' id=%u\n", cap.name, id);
            return id;
        }
    }

    pthread_mutex_unlock(&mgr->lock);
    return 0;
}

void hwnd_remove_hook(HWNDManager* mgr, uint32_t hook_id)
{
    pthread_mutex_lock(&mgr->lock);
    HookChain* chain = &mgr->chain;
    for (int i = 0; i < MAX_HOOKS; i++) {
        if (chain->hooks[i].hook_id == hook_id) {
            memset(&chain->hooks[i], 0, sizeof(chain->hooks[i]));
            chain->count--;
            pthread_mutex_unlock(&mgr->lock);
            printf("[HWND] Hook entfernt: id=%u\n", hook_id);
            return;
        }
    }
    pthread_mutex_unlock(&mgr->lock);
}

UINT_PTR hwnd_set_user_timer(HWNDManager* mgr, uint32_t owner_pid, uint32_t owner_tid,
                             HWND hwnd, UINT_PTR idEvent, UINT elapse_ms, uintptr_t callback)
{
    if (!mgr || !owner_pid || !owner_tid) return 0;
    if (elapse_ms == 0) elapse_ms = 1;

    pthread_mutex_lock(&mgr->lock);

    if (hwnd) {
        int eidx = find_entry_index(mgr, hwnd);
        if (eidx < 0 || mgr->entries[eidx].owner_pid != owner_pid || mgr->entries[eidx].owner_tid != owner_tid) {
            pthread_mutex_unlock(&mgr->lock);
            return 0;
        }
        if (idEvent == 0) {
            pthread_mutex_unlock(&mgr->lock);
            return 0;
        }
    }

    MyThreadQueue* tq = get_or_create_thread_queue_locked(mgr, owner_pid, owner_tid);
    if (!tq) { pthread_mutex_unlock(&mgr->lock); return 0; }

    if (tq->next_timer_id == 0) tq->next_timer_id = 1;
    UINT_PTR id = idEvent;
    if (!hwnd && id == 0) {
        do {
            id = tq->next_timer_id++;
            if (id == 0) id = tq->next_timer_id++;
        } while (timer_id_in_use_locked(tq, 0, id));
    }

    int slot = find_timer_slot_locked(tq, hwnd, id);
    if (slot < 0) {
        for (int i = 0; i < MAX_USER_TIMERS; ++i) {
            if (!tq->timers[i].valid) { slot = i; break; }
        }
    }
    if (slot < 0) { pthread_mutex_unlock(&mgr->lock); return 0; }

    MyUserTimer* t = &tq->timers[slot];
    memset(t, 0, sizeof(*t));
    t->valid = 1;
    t->hwnd = hwnd;
    t->id = id;
    t->elapse_ms = elapse_ms;
    t->next_due_ns = myos_now_ns() + timer_period_ns(elapse_ms);
    t->callback = callback;

    hwnd_timer_recompute_queue_locked(mgr, find_thread_index_locked(mgr, owner_pid, owner_tid));
    myqueue_wake(&tq->queue);
    hwnd_input_group_broadcast_locked(mgr);
    pthread_mutex_unlock(&mgr->lock);
    return id;
}

int hwnd_kill_user_timer(HWNDManager* mgr, uint32_t owner_pid, uint32_t owner_tid,
                         HWND hwnd, UINT_PTR idEvent)
{
    if (!mgr || !owner_pid || !owner_tid) return 0;
    int ok = 0;
    pthread_mutex_lock(&mgr->lock);

    MyThreadQueue* tq = NULL;
    int tidx = find_thread_index_locked(mgr, owner_pid, owner_tid);
    if (tidx >= 0) tq = &mgr->threads[tidx];
    if (tq) {
        int slot = find_timer_slot_locked(tq, hwnd, idEvent);
        if (slot >= 0) {
            memset(&tq->timers[slot], 0, sizeof(tq->timers[slot]));
            hwnd_timer_recompute_queue_locked(mgr, tidx);
            ok = 1;
            myqueue_wake(&tq->queue);
            hwnd_input_group_broadcast_locked(mgr);
        }
    }

    pthread_mutex_unlock(&mgr->lock);
    return ok;
}

int hwnd_get_thread_message(HWNDManager* mgr, uint32_t owner_pid, uint32_t owner_tid,
                            HWND hwndFilter, UINT wMsgFilterMin, UINT wMsgFilterMax,
                            int remove, MyMessage* out)
{
    MyThreadQueue* tq = NULL;
    pthread_mutex_lock(&mgr->lock);
    int idx = find_thread_index_locked(mgr, owner_pid, owner_tid);
    if (idx >= 0) tq = &mgr->threads[idx];
    pthread_mutex_unlock(&mgr->lock);
    if (!tq) return 0;

    if (myqueue_peek_match(&tq->queue, out, hwndFilter, wMsgFilterMin, wMsgFilterMax, remove))
        return 1;

    pthread_mutex_lock(&mgr->lock);
    idx = find_thread_index_locked(mgr, owner_pid, owner_tid);
    int got = 0;
    if (idx >= 0)
        got = synthesize_due_timer_locked(mgr, idx, &mgr->threads[idx], hwndFilter, wMsgFilterMin, wMsgFilterMax, remove, out);
    pthread_mutex_unlock(&mgr->lock);
    return got;
}

int hwnd_get_thread_message_wait(HWNDManager* mgr, uint32_t owner_pid, uint32_t owner_tid,
                                 HWND hwndFilter, UINT wMsgFilterMin, UINT wMsgFilterMax,
                                 int remove, int timeout_ms, MyMessage* out)
{
    if (!mgr) return 0;
    uint64_t start_ns = myos_now_ns();
    uint64_t user_timeout_ns = timeout_ms > 0 ? (uint64_t)timeout_ms * 1000000ull : 0;

    for (;;) {
        MyThreadQueue* tq = NULL;
        pthread_mutex_lock(&mgr->lock);
        int idx = find_thread_index_locked(mgr, owner_pid, owner_tid);
        if (idx >= 0) tq = &mgr->threads[idx];
        pthread_mutex_unlock(&mgr->lock);
        if (!tq) return 0;

        /* WM_TIMER is low-priority/synthetic: real queued messages win first. */
        if (myqueue_peek_match(&tq->queue, out, hwndFilter, wMsgFilterMin, wMsgFilterMax, remove))
            return 1;

        pthread_mutex_lock(&mgr->lock);
        idx = find_thread_index_locked(mgr, owner_pid, owner_tid);
        tq = (idx >= 0) ? &mgr->threads[idx] : NULL;
        if (idx >= 0 && synthesize_due_timer_locked(mgr, idx, tq, hwndFilter, wMsgFilterMin, wMsgFilterMax, remove, out)) {
            pthread_mutex_unlock(&mgr->lock);
            return 1;
        }
        int timer_ms = -1;
        int has_timer = (idx >= 0) ? next_due_timer_delay_ms_locked(tq, hwndFilter, wMsgFilterMin, wMsgFilterMax, myos_now_ns(), &timer_ms) : 0;
        pthread_mutex_unlock(&mgr->lock);
        if (!tq) return 0;

        if (timeout_ms == 0) return 0;

        int wait_ms = -1;
        if (timeout_ms > 0) {
            uint64_t now = myos_now_ns();
            uint64_t elapsed = now - start_ns;
            if (elapsed >= user_timeout_ns) return 0;
            uint64_t rem_ms_u64 = (user_timeout_ns - elapsed + 999999ull) / 1000000ull;
            if (rem_ms_u64 > (uint64_t)0x7fffffff) rem_ms_u64 = (uint64_t)0x7fffffff;
            wait_ms = (int)rem_ms_u64;
        }
        if (has_timer && (wait_ms < 0 || timer_ms < wait_ms)) wait_ms = timer_ms;

        if (myqueue_wait_match_or_wake(&tq->queue, out, hwndFilter, wMsgFilterMin, wMsgFilterMax, remove, wait_ms))
            return 1;
        /* A wake without a queued message may mean a timer was added/killed or
           its deadline expired; loop and re-scan under the HWND manager lock. */
    }
}

int hwnd_remove_thread_messages(HWNDManager* mgr, uint32_t owner_pid, uint32_t owner_tid,
                                HWND hwndFilter, UINT wMsgFilterMin, UINT wMsgFilterMax)
{
    if (!mgr || !owner_pid || !owner_tid) return 0;
    MyThreadQueue* tq = NULL;
    pthread_mutex_lock(&mgr->lock);
    int idx = find_thread_index_locked(mgr, owner_pid, owner_tid);
    if (idx >= 0) tq = &mgr->threads[idx];
    pthread_mutex_unlock(&mgr->lock);
    if (!tq) return 0;
    return myqueue_remove_matching(&tq->queue, hwndFilter, wMsgFilterMin, wMsgFilterMax);
}

int hwnd_remove_queued_messages_for_hwnd(HWNDManager* mgr, HWND hwnd, UINT wMsgFilterMin, UINT wMsgFilterMax)
{
    if (!mgr || !hwnd) return 0;
    uint32_t owner_pid = 0, owner_tid = 0;
    pthread_mutex_lock(&mgr->lock);
    int idx = find_entry_index(mgr, hwnd);
    if (idx >= 0) {
        owner_pid = mgr->entries[idx].owner_pid;
        owner_tid = mgr->entries[idx].owner_tid;
    }
    pthread_mutex_unlock(&mgr->lock);
    if (!owner_pid) return 0;
    return hwnd_remove_thread_messages(mgr, owner_pid, owner_tid, hwnd, wMsgFilterMin, wMsgFilterMax);
}

int hwnd_get_message(HWNDManager* mgr, HWND hwnd, MyMessage* out)
{
    uint32_t owner_pid = 0, owner_tid = 0;
    pthread_mutex_lock(&mgr->lock);
    int idx = find_entry_index(mgr, hwnd);
    if (idx >= 0) {
        owner_pid = mgr->entries[idx].owner_pid;
        owner_tid = mgr->entries[idx].owner_tid;
    }
    pthread_mutex_unlock(&mgr->lock);
    if (!owner_pid) return 0;
    return hwnd_get_thread_message(mgr, owner_pid, owner_tid, hwnd, 0, 0, 1, out);
}

int hwnd_get_message_wait(HWNDManager* mgr, HWND hwnd, MyMessage* out, int timeout_ms)
{
    uint32_t owner_pid = 0, owner_tid = 0;
    pthread_mutex_lock(&mgr->lock);
    int idx = find_entry_index(mgr, hwnd);
    if (idx >= 0) {
        owner_pid = mgr->entries[idx].owner_pid;
        owner_tid = mgr->entries[idx].owner_tid;
    }
    pthread_mutex_unlock(&mgr->lock);
    if (!owner_pid) return 0;
    return hwnd_get_thread_message_wait(mgr, owner_pid, owner_tid, hwnd, 0, 0, 1, timeout_ms, out);
}


static DWORD hwnd_required_action_for_message(const MyMessage* msg)
{
    if (!msg) return _HWND_ACTION_MESSAGE;
    _MsgRouteDescriptor route;
    mymsg_make_route_descriptor(msg, &route);
    return route.hwnd_action ? route.hwnd_action : _HWND_ACTION_MESSAGE;
}

static void mark_dispatch_begin(HWNDManager* mgr, const MyMessage* msg)
{
    pthread_mutex_lock(&mgr->lock);
    int idx = find_thread_index_locked(mgr, msg->target_pid, msg->target_tid);
    if (idx >= 0) {
        mgr->threads[idx].in_dispatch = 1;
        mgr->threads[idx].dispatch_start_ns = myos_now_ns();
    }
    pthread_mutex_unlock(&mgr->lock);
}

static void mark_dispatched_for_message(HWNDManager* mgr, const MyMessage* msg)
{
    pthread_mutex_lock(&mgr->lock);
    int idx = find_thread_index_locked(mgr, msg->target_pid, msg->target_tid);
    if (idx >= 0) {
        mgr->threads[idx].in_dispatch = 0;
        mgr->threads[idx].dispatch_start_ns = 0;
        mgr->threads[idx].last_pump_ns = myos_now_ns();
        mgr->threads[idx].dispatch_count++;
        myqueue_mark_dispatched(&mgr->threads[idx].queue);
    }
    pthread_mutex_unlock(&mgr->lock);
}

int hwnd_dispatch_message(HWNDManager* mgr, const MyMessage* msg)
{
    if (!msg) return -1;

    HWNDWndProc proc = NULL;
    void* userdata = NULL;

    DWORD requiredAction = hwnd_required_action_for_message(msg);
    pthread_mutex_lock(&mgr->lock);
    int idx = find_entry_index(mgr, msg->hwnd);
    if (idx >= 0 && hwnd_state_allows(mgr->entries[idx].hwnd_state, requiredAction)) {
        proc = mgr->entries[idx].wndproc;
        userdata = mgr->entries[idx].userdata;
    }
    pthread_mutex_unlock(&mgr->lock);

    if (!proc) {
        if ((msg->flags & MYMSG_FLAG_SYNC_REQ) && msg->sync_ctx)
            hwnd_reply_message_context(msg->sync_ctx, 0);
        return -1;
    }
    mark_dispatch_begin(mgr, msg);

    /* v133: Dispatch in the receiver's runtime context.  This is the USER32
       side of thread/window ownership: queued messages execute as the target
       UI thread, not as whatever compositor/render thread happened to pump the
       queue.  It fixes shell broker regressions from v131 while preserving the
       injection guards in PostMessageA/SendMessageA/DispatchMessageA. */
    BOOL entered_context = FALSE;
    if (msg->target_pid)
        entered_context = MyWinEnterProcessContext((DWORD)msg->target_pid);

    if ((msg->flags & MYMSG_FLAG_SYNC_REQ) && msg->sync_ctx)
        MyUserEnterSendDispatch(0x00000001u, msg->sync_ctx);
    proc(msg->hwnd, msg->msg, msg->wparam, msg->lparam, userdata);
    if ((msg->flags & MYMSG_FLAG_SYNC_REQ) && msg->sync_ctx)
        MyUserLeaveSendDispatch();

    pthread_mutex_lock(&mgr->lock);
    hwnd_touch_visual_locked(mgr, msg->hwnd, msg->msg);
    pthread_mutex_unlock(&mgr->lock);

    if (entered_context)
        MyWinLeaveProcessContext();

    if ((msg->flags & MYMSG_FLAG_SYNC_REQ) && msg->sync_ctx) {
        MySyncSendContext* ctx = (MySyncSendContext*)msg->sync_ctx;
        pthread_mutex_lock(&ctx->lock);
        if (!ctx->timed_out && !ctx->done) {
            ctx->result = 1;
            ctx->done = 1;
            pthread_cond_signal(&ctx->cond);
        }
        pthread_mutex_unlock(&ctx->lock);
    }
    mark_dispatched_for_message(mgr, msg);
    return 0;
}

void hwnd_dispatch(HWNDManager* mgr)
{
    if (!mgr) return;
    for (;;) {
        MyMessage msg;
        uint32_t pid = 0, tid = 0;

        pthread_mutex_lock(&mgr->lock);
        hwnd_mark_due_timer_queues_locked(mgr, myos_now_ns());
        int have = hwnd_dispatch_ready_take_locked(mgr, &pid, &tid);
        pthread_mutex_unlock(&mgr->lock);
        if (!have) break;

        if (hwnd_get_thread_message(mgr, pid, tid, 0, 0, 0, 1, &msg)) {
            hwnd_dispatch_message(mgr, &msg);
            pthread_mutex_lock(&mgr->lock);
            int idx = find_thread_index_locked(mgr, pid, tid);
            if (idx >= 0 && hwnd_thread_has_dispatch_work_locked(mgr, idx, myos_now_ns()))
                hwnd_dispatch_ready_mark_idx_locked(mgr, idx);
            pthread_mutex_unlock(&mgr->lock);
        } else {
            pthread_mutex_lock(&mgr->lock);
            mgr->dispatch_ready_empty_skips++;
            pthread_mutex_unlock(&mgr->lock);
        }
    }
}

int hwnd_next_dispatch_deadline_ns(HWNDManager* mgr, uint64_t now_ns, uint64_t* out_ns)
{
    (void)now_ns;
    if (!mgr || !out_ns) return 0;
    uint64_t best = UINT64_MAX;
    pthread_mutex_lock(&mgr->lock);
    int idx = mgr->timer_active_head;
    int guard = 0;
    while (idx >= 0 && idx < MAX_UI_THREADS && guard++ < MAX_UI_THREADS) {
        MyThreadQueue* tq = &mgr->threads[idx];
        int next = tq->timer_active_next;
        if (tq->valid && !tq->external_pump && tq->timer_next_due_ns && tq->timer_next_due_ns < best)
            best = tq->timer_next_due_ns;
        idx = next;
    }
    pthread_mutex_unlock(&mgr->lock);
    if (best == UINT64_MAX) return 0;
    *out_ns = best;
    return 1;
}


static inline void hwnd_fill_header_locked(HWNDEntry* e, _HwndHeader* out)
{
    out->cbSize = sizeof(*out);
    out->hwnd = e->hwnd;
    out->hwnd_slot = e->hwnd_slot;
    out->hwnd_generation = e->hwnd_generation;
    out->hwnd_state = e->hwnd_state;
    out->owner_pid = e->owner_pid;
    out->owner_tid = e->owner_tid;
    out->state_flags = e->hot_flags;
    out->update_serial = e->hot_update_serial;
}

int hwnd_query_header(HWNDManager* mgr, HWND hwnd, _HwndHeader* out)
{
    if (MYOS_UNLIKELY(!mgr || !hwnd || !out)) return 0;
    pthread_mutex_lock(&mgr->lock);
    int idx = find_entry_index(mgr, hwnd);
    if (MYOS_UNLIKELY(idx < 0)) {
        pthread_mutex_unlock(&mgr->lock);
        memset(out, 0, sizeof(*out));
        return 0;
    }
    HWNDEntry* e = &mgr->entries[idx];
    hwnd_fill_header_locked(e, out);
    pthread_mutex_unlock(&mgr->lock);
    return 1;
}

int hwnd_query_action(HWNDManager* mgr, HWND hwnd, DWORD action, _HwndHeader* out)
{
    if (MYOS_UNLIKELY(!mgr || !hwnd)) {
        if (out) memset(out, 0, sizeof(*out));
        return 0;
    }

    pthread_mutex_lock(&mgr->lock);
    int idx = find_entry_index(mgr, hwnd);
    if (MYOS_UNLIKELY(idx < 0)) {
        pthread_mutex_unlock(&mgr->lock);
        if (out) memset(out, 0, sizeof(*out));
        return 0;
    }

    HWNDEntry* e = &mgr->entries[idx];
    if (MYOS_UNLIKELY(!hwnd_state_allows(e->hwnd_state, action))) {
        pthread_mutex_unlock(&mgr->lock);
        if (out) memset(out, 0, sizeof(*out));
        return 0;
    }

    if (out) hwnd_fill_header_locked(e, out);
    pthread_mutex_unlock(&mgr->lock);
    return 1;
}


int hwnd_set_state(HWNDManager* mgr, HWND hwnd, DWORD state)
{
    if (!mgr || !hwnd) return 0;
    pthread_mutex_lock(&mgr->lock);
    int idx = find_entry_index(mgr, hwnd);
    if (idx < 0) {
        pthread_mutex_unlock(&mgr->lock);
        return 0;
    }
    mgr->entries[idx].hwnd_state = state;
    pthread_mutex_unlock(&mgr->lock);
    return 1;
}

int hwnd_is_window(HWNDManager* mgr, HWND hwnd)
{
    if (!mgr || !hwnd) return 0;
    return hwnd_query_action(mgr, hwnd, _HWND_ACTION_QUERY, NULL);
}

int hwnd_subscribe(HWNDManager* mgr, const Capability* subscriberCap,
                   HWND source, HWND subscriber, UINT msgMin, UINT msgMax)
{
    if (!mgr || !subscriberCap || !subscriber) return -1;
    if (!(subscriberCap->flags & CAP_IPC)) return -1;
    /* v74: source==0 means global HWND-state dirty subscription.
       This is intentionally privilege gated because it observes every top-level HWND. */
    if (!source && !(subscriberCap->flags & CAP_WINDOW_SUBSCRIBE)) return -1;

    pthread_mutex_lock(&mgr->lock);
    if ((source && find_entry_index(mgr, source) < 0) || find_entry_index(mgr, subscriber) < 0) {
        pthread_mutex_unlock(&mgr->lock);
        return -1;
    }
    for (int i = 0; i < MAX_SUBSCRIPTIONS; i++) {
        HWNDSubscription* sub = &mgr->subscriptions[i];
        if (sub->valid && sub->source == source && sub->subscriber == subscriber &&
            sub->msgMin == msgMin && sub->msgMax == msgMax) {
            pthread_mutex_unlock(&mgr->lock);
            return 0;
        }
    }
    for (int i = 0; i < MAX_SUBSCRIPTIONS; i++) {
        HWNDSubscription* sub = &mgr->subscriptions[i];
        if (!sub->valid) {
            sub->valid = 1;
            sub->source = source;
            sub->subscriber = subscriber;
            sub->msgMin = msgMin;
            sub->msgMax = msgMax;
            sub->subscriber_pid = subscriberCap->id;
            mgr->subscription_count++;
            pthread_mutex_unlock(&mgr->lock);
            printf("[HWND] Subscribe: hwnd=%u observes %s%u msg=%u..%u\n", subscriber, source ? "hwnd=" : "GLOBAL-WSTS ", source, msgMin, msgMax);
            return 0;
        }
    }
    pthread_mutex_unlock(&mgr->lock);
    return -1;
}

int hwnd_unsubscribe(HWNDManager* mgr, const Capability* subscriberCap,
                     HWND source, HWND subscriber, UINT msgMin, UINT msgMax)
{
    if (!mgr || !subscriberCap) return -1;
    pthread_mutex_lock(&mgr->lock);
    for (int i = 0; i < MAX_SUBSCRIPTIONS; i++) {
        HWNDSubscription* sub = &mgr->subscriptions[i];
        if (sub->valid && sub->source == source && sub->subscriber == subscriber &&
            sub->msgMin == msgMin && sub->msgMax == msgMax &&
            sub->subscriber_pid == subscriberCap->id) {
            memset(sub, 0, sizeof(*sub));
            if (mgr->subscription_count) mgr->subscription_count--;
            pthread_mutex_unlock(&mgr->lock);
            return 0;
        }
    }
    pthread_mutex_unlock(&mgr->lock);
    return -1;
}

static int post_signal_unlocked(HWNDManager* mgr, const Capability* sender,
                                HWND queueTarget, HWND source, UINT msg,
                                WPARAM wp, LPARAM lp)
{
    if (!sender || !(sender->flags & CAP_IPC)) return -1;

    int idx = find_entry_index(mgr, queueTarget);
    if (idx < 0) return -1;

    HWNDEntry* e = &mgr->entries[idx];
    int tidx = find_thread_index_locked(mgr, e->owner_pid, e->owner_tid);
    if (tidx < 0) return -1;

    MyMessage m;
    memset(&m, 0, sizeof(m));
    m.size       = sizeof(m);
    m.type       = 1;
    m.sender_pid = sender->id;
    m.sender_tid = sender->id;
    m.target_pid = e->owner_pid;
    m.target_tid = e->owner_tid;
    m.hwnd       = queueTarget;          // receiver HWND
    m.msg        = msg;                  // signal only
    m.wparam     = wp ? wp : (WPARAM)source; // source HWND by convention for subscriptions
    m.lparam     = lp;                   // usually shared state version
    m.priority   = mymsg_default_priority(msg);
    int r = myqueue_post(&mgr->threads[tidx].queue, &m);
    if (r == 0) {
        hwnd_dispatch_ready_mark_idx_locked(mgr, tidx);
        hwnd_input_group_broadcast_locked(mgr);
    }
    return r;
}

static int find_state_index_locked(HWNDManager* mgr, HWND hwnd)
{
    if (!mgr || !hwnd) return -1;

    /* v281: WSTS is slot-parallel to HWNDEntry for generated HWND values.
       The old diagnostic lookup scanned every state slot on copy/touch/update;
       keep that only as the legacy fallback for pre-slot diagnostic HWNDs. */
    DWORD slot = 0, gen = 0;
    if (MYOS_LIKELY(hwnd_decode_fast(hwnd, &slot, &gen))) {
        if (slot < MAX_HWNDS) {
            const MyWindowState* st = &mgr->state_section.states[slot];
            const HWNDEntry* e = &mgr->entries[slot];
            if (st->hWnd == hwnd) return (int)slot;
            if (e->valid && e->hwnd == hwnd && e->hwnd_generation == gen) return (int)slot;
        }
        return -1;
    }

    for (int i = 0; i < MAX_HWNDS; i++) {
        if (mgr->state_section.states[i].hWnd == hwnd)
            return i;
    }
    return -1;
}


/* v924 A5: message ids for the read-only deny-list below; hwnd.c's include set
   does not pull the full public winuser message table.  Values mirror
   sdk/include/winuser.h. */
#ifndef WM_NULL
#define WM_NULL          0x0000u
#endif
#ifndef WM_GETTEXT
#define WM_GETTEXT       0x000Du
#endif
#ifndef WM_GETTEXTLENGTH
#define WM_GETTEXTLENGTH 0x000Eu
#endif
#ifndef WM_GETMINMAXINFO
#define WM_GETMINMAXINFO 0x0024u
#endif
#ifndef WM_GETDLGCODE
#define WM_GETDLGCODE    0x0087u
#endif

static void hwnd_touch_visual_locked(HWNDManager* mgr, HWND hwnd, UINT msg)
{
    if (!mgr || !hwnd) return;
    /* v924 (perf A5): provably read-only messages must not advance the visual
       serial.  With a queue pumped every frame the conservative always-bump
       kept every window's signature permanently unstable -- the standing
       engine behind per-frame full window rebuilds.  Any doubt-case stays on
       the conservative bump path below. */
    switch (msg) {
    case WM_NULL:
    case WM_GETTEXT:
    case WM_GETTEXTLENGTH:
    case WM_GETDLGCODE:
    case WM_GETMINMAXINFO:
        return;
    default:
        break;
    }
    int idx = find_state_index_locked(mgr, hwnd);
    if (idx < 0) return;

    MyWindowState* st = &mgr->state_section.states[idx];
    if (!st->hWnd || st->destroyed) return;

    DWORD seq = st->seqEnd + 1;
    if ((seq & 1u) == 0) seq++;
    st->seqBegin = seq; /* odd while writing */
    st->lastMessage = msg;
    st->dirtyFlags |= MYWS_DIRTY_VISIBLE;
    st->stateVersion = mgr->state_section.updateSerial++;
    st->updateSerial = st->stateVersion;
    if (idx >= 0 && idx < MAX_HWNDS && mgr->entries[idx].valid) {
        mgr->entries[idx].hot_flags = st->flags;
        mgr->entries[idx].hot_update_serial = st->updateSerial;
    }
    st->seqEnd = seq + 1;
    st->seqBegin = st->seqEnd; /* even = stable */
    hwnd_owner_serial_bump_locked(st->ownerPid, 1); /* v924 A12 */
    hwnd_sync_state_mirror_slot_locked(mgr, idx); /* v924 A4 */
}


#define HWND_OWNER_SERIAL_SLOTS 256
static DWORD    g_ownerSerialPid[HWND_OWNER_SERIAL_SLOTS];
static uint64_t g_ownerVisualSerial[HWND_OWNER_SERIAL_SLOTS];
static uint64_t g_ownerContentSerial[HWND_OWNER_SERIAL_SLOTS];
static uint64_t g_ownerSerialEpoch;

static unsigned hwnd_owner_serial_slot(DWORD pid)
{
    return (unsigned)((pid * 2654435761u) >> 6) & (HWND_OWNER_SERIAL_SLOTS - 1u);
}

static void hwnd_owner_serial_bump_locked(DWORD ownerPid, int bumpContent)
{
    if (!ownerPid) return;
    unsigned s = hwnd_owner_serial_slot(ownerPid);
    if (g_ownerSerialPid[s] != ownerPid) {
        g_ownerSerialPid[s] = ownerPid;
        g_ownerVisualSerial[s] = ++g_ownerSerialEpoch << 20;
        g_ownerContentSerial[s] = g_ownerVisualSerial[s];
    }
    g_ownerVisualSerial[s]++;
    if (bumpContent) g_ownerContentSerial[s]++;
}

/* Pure translation: rcWindow AND rcClient shifted by the same delta with
   identical sizes and every content-relevant scalar unchanged.  Bookkeeping
   serials are deliberately ignored -- for the root the reader ignores them
   too, and a child is never published as a bare translation by any layout
   path in this tree (layout moves come with size/state changes). */
static int hwnd_state_write_is_pure_translation(const MyWindowState* o, const MyWindowState* n)
{
    if (!o->hWnd || o->hWnd != n->hWnd) return 0;
    LONG dx = n->rcWindow.left - o->rcWindow.left;
    LONG dy = n->rcWindow.top - o->rcWindow.top;
    if (n->rcWindow.right - o->rcWindow.right != dx || n->rcWindow.bottom - o->rcWindow.bottom != dy) return 0;
    if (n->rcClient.left - o->rcClient.left != dx || n->rcClient.top - o->rcClient.top != dy) return 0;
    if (n->rcClient.right - o->rcClient.right != dx || n->rcClient.bottom - o->rcClient.bottom != dy) return 0;
    if (o->visible != n->visible || o->enabled != n->enabled || o->focused != n->focused ||
        o->minimized != n->minimized || o->active != n->active || o->destroyed != n->destroyed) return 0;
    if (o->style != n->style || o->exStyle != n->exStyle) return 0;
    if (memcmp(o->szTitle, n->szTitle, sizeof(o->szTitle)) != 0) return 0;
    return 1;
}

uint64_t hwnd_get_owner_visual_signature(HWNDManager* mgr, DWORD ownerPid, HWND rootHwnd)
{
    if (!mgr) return 0;
    uint64_t h = 1469598103934665603ull;
    if (ownerPid) {
        /* v924 A12: serial short-circuit -- one load instead of a 737KB walk. */
        pthread_mutex_lock(&mgr->lock);
        unsigned s = hwnd_owner_serial_slot(ownerPid);
        uint64_t serial = (g_ownerSerialPid[s] == ownerPid) ? g_ownerVisualSerial[s] : 0;
        pthread_mutex_unlock(&mgr->lock);
        h ^= (uint64_t)ownerPid; h *= 1099511628211ull;
        h ^= serial;             h *= 1099511628211ull;
        return h ? h : 1;
    }
    pthread_mutex_lock(&mgr->lock);
    for (int i = 0; i < MAX_HWNDS; ++i) {
        MyWindowState* st = &mgr->state_section.states[i];
        if (!st->hWnd || st->destroyed) continue;
        if (ownerPid && st->ownerPid != ownerPid) continue;
        if (!ownerPid && rootHwnd && st->hWnd != rootHwnd) continue;
        h ^= (uint64_t)st->hWnd;          h *= 1099511628211ull;
        h ^= (uint64_t)st->ownerPid;      h *= 1099511628211ull;
        h ^= (uint64_t)st->ownerTid;      h *= 1099511628211ull;
        h ^= (uint64_t)st->stateVersion;  h *= 1099511628211ull;
        h ^= (uint64_t)st->updateSerial;  h *= 1099511628211ull;
        h ^= (uint64_t)st->lastMessage;   h *= 1099511628211ull;
        h ^= (uint64_t)st->dirtyFlags;    h *= 1099511628211ull;
        h ^= (uint64_t)st->flags;         h *= 1099511628211ull;
        h ^= (uint64_t)st->enabled;       h *= 1099511628211ull;
        h ^= (uint64_t)st->focused;       h *= 1099511628211ull;
        h ^= (uint64_t)st->visible;       h *= 1099511628211ull;
        h ^= (uint64_t)st->rcWindow.left; h *= 1099511628211ull;
        h ^= (uint64_t)st->rcWindow.top;  h *= 1099511628211ull;
        h ^= (uint64_t)st->rcWindow.right;h *= 1099511628211ull;
        h ^= (uint64_t)st->rcWindow.bottom;h *= 1099511628211ull;
        h ^= (uint64_t)st->rcClient.left; h *= 1099511628211ull;
        h ^= (uint64_t)st->rcClient.top;  h *= 1099511628211ull;
        h ^= (uint64_t)st->rcClient.right;h *= 1099511628211ull;
        h ^= (uint64_t)st->rcClient.bottom;h *= 1099511628211ull;
        const unsigned char* p = (const unsigned char*)st->szTitle;
        for (size_t j = 0; j < sizeof(st->szTitle); ++j) { h ^= (uint64_t)p[j]; h *= 1099511628211ull; }
    }
    pthread_mutex_unlock(&mgr->lock);
    return h ? h : 1;
}


uint64_t hwnd_get_owner_content_signature(HWNDManager* mgr, DWORD ownerPid, HWND rootHwnd)
{
    if (!mgr) return 0;
    uint64_t h = 1469598103934665603ull;
    LONG rootLeft = 0, rootTop = 0;
    int haveRoot = 0;

    if (ownerPid) {
        /* v924 A12: serial short-circuit (see visual reader above).  The
           content serial skips pure-translation writes, preserving the
           root-move normalization / transform-only drag path. */
        pthread_mutex_lock(&mgr->lock);
        unsigned s = hwnd_owner_serial_slot(ownerPid);
        uint64_t serial = (g_ownerSerialPid[s] == ownerPid) ? g_ownerContentSerial[s] : 0;
        pthread_mutex_unlock(&mgr->lock);
        h ^= (uint64_t)ownerPid; h *= 1099511628211ull;
        h ^= serial;             h *= 1099511628211ull;
        h *= 16777619u; /* decorrelate from the visual-serial hash stream */
        return h ? h : 1;
    }

    pthread_mutex_lock(&mgr->lock);
    if (rootHwnd) {
        for (int i = 0; i < MAX_HWNDS; ++i) {
            MyWindowState* st = &mgr->state_section.states[i];
            if (!st->hWnd || st->destroyed || st->hWnd != rootHwnd) continue;
            rootLeft = st->rcWindow.left;
            rootTop = st->rcWindow.top;
            haveRoot = 1;
            break;
        }
    }

    for (int i = 0; i < MAX_HWNDS; ++i) {
        MyWindowState* st = &mgr->state_section.states[i];
        if (!st->hWnd || st->destroyed) continue;
        if (ownerPid && st->ownerPid != ownerPid) continue;
        if (!ownerPid && rootHwnd && st->hWnd != rootHwnd) continue;

        int isRoot = (rootHwnd && st->hWnd == rootHwnd);
        LONG relWinLeft = haveRoot ? (st->rcWindow.left - rootLeft) : st->rcWindow.left;
        LONG relWinTop = haveRoot ? (st->rcWindow.top - rootTop) : st->rcWindow.top;
        LONG winW = st->rcWindow.right - st->rcWindow.left;
        LONG winH = st->rcWindow.bottom - st->rcWindow.top;
        LONG relCliLeft = haveRoot ? (st->rcClient.left - rootLeft) : st->rcClient.left;
        LONG relCliTop = haveRoot ? (st->rcClient.top - rootTop) : st->rcClient.top;
        LONG cliW = st->rcClient.right - st->rcClient.left;
        LONG cliH = st->rcClient.bottom - st->rcClient.top;

        h ^= (uint64_t)st->hWnd;          h *= 1099511628211ull;
        h ^= (uint64_t)st->ownerPid;      h *= 1099511628211ull;
        h ^= (uint64_t)st->ownerTid;      h *= 1099511628211ull;
        if (!isRoot) {
            h ^= (uint64_t)st->stateVersion; h *= 1099511628211ull;
            h ^= (uint64_t)st->updateSerial; h *= 1099511628211ull;
            h ^= (uint64_t)st->lastMessage;  h *= 1099511628211ull;
            h ^= (uint64_t)st->dirtyFlags;   h *= 1099511628211ull;
        }
        h ^= (uint64_t)st->flags;         h *= 1099511628211ull;
        h ^= (uint64_t)st->enabled;       h *= 1099511628211ull;
        h ^= (uint64_t)st->focused;       h *= 1099511628211ull;
        h ^= (uint64_t)st->visible;       h *= 1099511628211ull;
        h ^= (uint64_t)st->style;         h *= 1099511628211ull;
        h ^= (uint64_t)st->exStyle;       h *= 1099511628211ull;
        h ^= (uint64_t)relWinLeft;        h *= 1099511628211ull;
        h ^= (uint64_t)relWinTop;         h *= 1099511628211ull;
        h ^= (uint64_t)winW;              h *= 1099511628211ull;
        h ^= (uint64_t)winH;              h *= 1099511628211ull;
        h ^= (uint64_t)relCliLeft;        h *= 1099511628211ull;
        h ^= (uint64_t)relCliTop;         h *= 1099511628211ull;
        h ^= (uint64_t)cliW;              h *= 1099511628211ull;
        h ^= (uint64_t)cliH;              h *= 1099511628211ull;
        const unsigned char* p = (const unsigned char*)st->szTitle;
        for (size_t j = 0; j < sizeof(st->szTitle); ++j) { h ^= (uint64_t)p[j]; h *= 1099511628211ull; }
    }
    pthread_mutex_unlock(&mgr->lock);
    return h ? h : 1;
}

int hwnd_update_window_state(HWNDManager* mgr, const MyWindowState* state)
{
    if (!mgr || !state || !state->hWnd) return -1;

    pthread_mutex_lock(&mgr->lock);
    int idx = find_entry_index(mgr, state->hWnd);
    if (idx < 0) idx = find_state_index_locked(mgr, state->hWnd);
    if (idx < 0) {
        pthread_mutex_unlock(&mgr->lock);
        return -1;
    }

    MyWindowState* dst = &mgr->state_section.states[idx];
    DWORD seq = dst->seqEnd + 1;
    if ((seq & 1u) == 0) seq++;
    dst->seqBegin = seq; // odd = writer active

    /* v924 A12: a pure whole-state translation (window drag publishing the
       root) must not bump the CONTENT serial -- the content reader normalizes
       root movement away so drags stay on the transform-only replay path. */
    int a12PureMove = hwnd_state_write_is_pure_translation(dst, state);

    HWND hwnd = dst->hWnd ? dst->hWnd : state->hWnd;
    *dst = *state;
    dst->cbSize = sizeof(MyWindowState);
    dst->hWnd = hwnd;
    dst->flags = 0;
    if (dst->visible)   dst->flags |= MYWSF_VISIBLE;
    if (dst->minimized) dst->flags |= MYWSF_MINIMIZED;
    if (dst->active)    dst->flags |= MYWSF_ACTIVE;
    if (dst->destroyed) dst->flags |= MYWSF_DESTROYED;
    if (dst->stateVersion == 0)
        dst->stateVersion = mgr->state_section.updateSerial++;
    dst->updateSerial = dst->stateVersion;
    mgr->state_section.updateSerial = dst->stateVersion + 1;
    mgr->state_section.version = MYOS_WINDOWSTATE_LAYOUT_VERSION;
    if (idx >= 0 && idx < MAX_HWNDS && mgr->entries[idx].valid) {
        mgr->entries[idx].hot_flags = dst->flags;
        mgr->entries[idx].hot_update_serial = dst->updateSerial;
    }

    dst->seqEnd = seq + 1;
    dst->seqBegin = dst->seqEnd; // even = stable
    hwnd_owner_serial_bump_locked(dst->ownerPid, !a12PureMove); /* v924 A12 */
    hwnd_sync_state_mirror_slot_locked(mgr, idx); /* v924 A4 */
    pthread_mutex_unlock(&mgr->lock);
    return 0;
}

int hwnd_copy_window_state(HWNDManager* mgr, HWND hwnd, MyWindowState* out)
{
    if (!mgr || !hwnd || !out) return 0;

    for (int attempt = 0; attempt < 3; attempt++) {
        MyWindowState tmp;
        pthread_mutex_lock(&mgr->lock);
        int idx = find_entry_index(mgr, hwnd);
        if (idx < 0) idx = find_state_index_locked(mgr, hwnd);
        if (idx < 0) {
            pthread_mutex_unlock(&mgr->lock);
            return 0;
        }
        DWORD a = mgr->state_section.states[idx].seqBegin;
        tmp = mgr->state_section.states[idx];
        DWORD b = mgr->state_section.states[idx].seqEnd;
        pthread_mutex_unlock(&mgr->lock);

        if (a == b && (a & 1u) == 0 && tmp.hWnd == hwnd) {
            *out = tmp;
            out->cbSize = sizeof(MyWindowState);
            return 1;
        }
    }
    return 0;
}

const MyWindowStateSection* hwnd_get_window_state_section(HWNDManager* mgr)
{
    if (!mgr) return NULL;
    return &mgr->state_section;
}

int hwnd_publish_from_window(HWNDManager* mgr, HWND source, UINT msg, WPARAM wp, LPARAM lp)
{
    if (!mgr || !source) return -1;
    HWNDEntry src;
    if (!copy_entry_for_hwnd(mgr, source, &src)) return -1;

    if (run_hooks(mgr, source, msg, &wp, &lp) == HOOK_BLOCK)
        return 0;

    
    HWND targets[MAX_SUBSCRIPTIONS];
    int target_count = 0;

    pthread_mutex_lock(&mgr->lock);
    for (int i = 0; i < MAX_SUBSCRIPTIONS && target_count < MAX_SUBSCRIPTIONS; i++) {
        HWNDSubscription* sub = &mgr->subscriptions[i];
        if (!sub->valid) continue;
        if (sub->subscriber == source) continue; /* no synthetic self-message */
        if (sub->source != source && sub->source != 0) continue;
        if ((sub->msgMin || sub->msgMax) && (msg < sub->msgMin || msg > sub->msgMax)) continue;
        targets[target_count++] = sub->subscriber;
    }

    for (int i = 0; i < target_count; i++) {
        // wParam = source HWND, lParam = shared state version/signal id.
        post_signal_unlocked(mgr, &src.cap, targets[i], source,
                             WM_MYOS_HWND_STATE_DIRTY, (WPARAM)source, lp);
    }
    pthread_mutex_unlock(&mgr->lock);
    return 0;
}

void hwnd_get_stats(HWNDManager* mgr, HWNDManagerStats* out)
{
    if (!mgr || !out) return;
    memset(out, 0, sizeof(*out));

    pthread_mutex_lock(&mgr->lock);
    out->hwnd_count = (uint32_t)mgr->count;
    out->subscription_count = mgr->subscription_count;
    out->state_version = mgr->state_section.updateSerial;
    out->state_capacity = mgr->state_section.capacity;
    out->state_active = mgr->state_section.activeCount;
    out->state_destroyed = mgr->state_section.destroyedCount;
    for (int i = 0; i < MAX_UI_THREADS; i++) {
        if (!mgr->threads[i].valid) continue;
        MyThreadQueue* tq = &mgr->threads[i];
        out->thread_count++;
        MyQueueStats s;
        myqueue_get_stats(&tq->queue, &s);
        out->posted += s.posted;
        out->dispatched += s.dispatched;
        out->dropped += s.dropped;
        out->coalesced += s.coalesced;
        out->current_depth += s.current_depth;
        out->send_count += tq->send_count;
        out->send_timeouts += tq->send_timeout_count;
        if (s.peak_depth > out->peak_depth) out->peak_depth = s.peak_depth;
        uint64_t now = myos_now_ns();
        uint64_t limit = 750ull * 1000000ull;
        int thread_hung = 0;
        if (tq->in_dispatch && tq->dispatch_start_ns && now - tq->dispatch_start_ns > limit)
            thread_hung = 1;
        if (s.current_depth > 0 && tq->last_pump_ns && now - tq->last_pump_ns > limit)
            thread_hung = 1;
        if (thread_hung) {
            for (int j = 0; j < MAX_HWNDS; j++) {
                if (mgr->entries[j].valid && mgr->entries[j].owner_pid == tq->pid && mgr->entries[j].owner_tid == tq->tid)
                    out->hung_windows++;
            }
        }
    }
    pthread_mutex_unlock(&mgr->lock);
}

uint32_t hwnd_get_owner_pid(HWNDManager* mgr, HWND hwnd)
{
    if (!mgr || !hwnd) return 0;
    pthread_mutex_lock(&mgr->lock);
    int idx = find_entry_index(mgr, hwnd);
    uint32_t pid = (idx >= 0) ? mgr->entries[idx].owner_pid : 0;
    pthread_mutex_unlock(&mgr->lock);
    return pid;
}

uint32_t hwnd_get_owner_tid(HWNDManager* mgr, HWND hwnd)
{
    if (!mgr || !hwnd) return 0;
    pthread_mutex_lock(&mgr->lock);
    int idx = find_entry_index(mgr, hwnd);
    uint32_t tid = (idx >= 0) ? mgr->entries[idx].owner_tid : 0;
    pthread_mutex_unlock(&mgr->lock);
    return tid;
}

static void hwnd_fill_process_info_locked(HWNDManager* mgr, DWORD pid, MyProcessInfo* out)
{
    memset(out, 0, sizeof(*out));
    out->cbSize = sizeof(*out);
    out->pid = pid;
    out->alive = TRUE;
    snprintf(out->szName, sizeof(out->szName), "pid-%u", pid);

    for (int i = 0; i < MAX_HWNDS; i++) {
        HWNDEntry* e = &mgr->entries[i];
        if (!e->valid || e->owner_pid != pid) continue;
        out->hwndCount++;
        out->capabilityFlags = e->cap.flags;
        snprintf(out->szName, sizeof(out->szName), "%s", e->cap.name);
    }

    for (int i = 0; i < MAX_UI_THREADS; i++) {
        MyThreadQueue* tq = &mgr->threads[i];
        if (!tq->valid || tq->pid != pid) continue;
        MyQueueStats qs;
        myqueue_get_stats(&tq->queue, &qs);
        out->uiQueueDepth += qs.current_depth;
    }
}

int hwnd_get_process_info(HWNDManager* mgr, DWORD pid, MyProcessInfo* out)
{
    if (!mgr || !pid || !out) return 0;
    pthread_mutex_lock(&mgr->lock);
    int seen = 0;
    for (int i = 0; i < MAX_HWNDS; i++) {
        if (mgr->entries[i].valid && mgr->entries[i].owner_pid == pid) { seen = 1; break; }
    }
    if (seen) hwnd_fill_process_info_locked(mgr, pid, out);
    pthread_mutex_unlock(&mgr->lock);
    return seen;
}

int hwnd_enum_processes(HWNDManager* mgr, MYPROCESSENUMPROC proc, LPARAM lParam)
{
    if (!mgr || !proc) return 0;
    DWORD pids[MAX_HWNDS];
    int count = 0;

    pthread_mutex_lock(&mgr->lock);
    for (int i = 0; i < MAX_HWNDS; i++) {
        HWNDEntry* e = &mgr->entries[i];
        if (!e->valid || !e->owner_pid) continue;
        int known = 0;
        for (int j = 0; j < count; j++) if (pids[j] == e->owner_pid) { known = 1; break; }
        if (!known && count < MAX_HWNDS) pids[count++] = e->owner_pid;
    }

    MyProcessInfo infos[MAX_HWNDS];
    for (int i = 0; i < count; i++) hwnd_fill_process_info_locked(mgr, pids[i], &infos[i]);
    pthread_mutex_unlock(&mgr->lock);

    for (int i = 0; i < count; i++) {
        if (!proc(&infos[i], lParam)) break;
    }
    return count;
}


int hwnd_set_thread_external_pump(HWNDManager* mgr, DWORD pid, DWORD tid, int enabled, const char* name)
{
    if (!mgr || !pid || !tid) return 0;
    pthread_mutex_lock(&mgr->lock);
    MyThreadQueue* tq = get_or_create_thread_queue_locked(mgr, pid, tid);
    if (!tq) { pthread_mutex_unlock(&mgr->lock); return 0; }
    tq->external_pump = enabled ? 1 : 0;
    tq->last_pump_ns = myos_now_ns();
    if (!tq->external_pump)
        hwnd_dispatch_ready_mark_idx_locked(mgr, find_thread_index_locked(mgr, pid, tid));
    if (name && name[0]) snprintf(tq->name, sizeof(tq->name), "%s", name);
    pthread_mutex_unlock(&mgr->lock);
    return 1;
}

DWORD hwnd_get_thread_queue_status(HWNDManager* mgr, DWORD pid, DWORD tid)
{
    if (!mgr || !pid || !tid) return 0;
    DWORD depth = 0;
    pthread_mutex_lock(&mgr->lock);
    int idx = find_thread_index_locked(mgr, pid, tid);
    if (idx >= 0) {
        MyQueueStats qs;
        myqueue_get_stats(&mgr->threads[idx].queue, &qs);
        depth = qs.current_depth;
    }
    pthread_mutex_unlock(&mgr->lock);
    return depth;
}


DWORD hwnd_get_thread_queue_status_bits(HWNDManager* mgr, DWORD pid, DWORD tid, UINT flags)
{
    if (!mgr || !pid || !tid || !flags) return 0;
    MyThreadQueue* tq = NULL;
    pthread_mutex_lock(&mgr->lock);
    int idx = find_thread_index_locked(mgr, pid, tid);
    if (idx >= 0) tq = &mgr->threads[idx];
    pthread_mutex_unlock(&mgr->lock);
    if (!tq) return 0;
    return myqueue_get_queue_status(&tq->queue, flags);
}

int hwnd_thread_queue_has_status(HWNDManager* mgr, DWORD pid, DWORD tid, UINT flags)
{
    if (!mgr || !pid || !tid || !flags) return 0;
    MyThreadQueue* tq = NULL;
    pthread_mutex_lock(&mgr->lock);
    int idx = find_thread_index_locked(mgr, pid, tid);
    if (idx >= 0) tq = &mgr->threads[idx];
    pthread_mutex_unlock(&mgr->lock);
    if (!tq) return 0;
    return myqueue_has_queue_status(&tq->queue, flags);
}

uint64_t hwnd_get_thread_send_count(HWNDManager* mgr, DWORD pid, DWORD tid)
{
    if (!mgr || !pid || !tid) return 0;
    uint64_t v = 0;
    pthread_mutex_lock(&mgr->lock);
    int idx = find_thread_index_locked(mgr, pid, tid);
    if (idx >= 0) v = mgr->threads[idx].send_count;
    pthread_mutex_unlock(&mgr->lock);
    return v;
}

uint64_t hwnd_get_thread_send_timeout_count(HWNDManager* mgr, DWORD pid, DWORD tid)
{
    if (!mgr || !pid || !tid) return 0;
    uint64_t v = 0;
    pthread_mutex_lock(&mgr->lock);
    int idx = find_thread_index_locked(mgr, pid, tid);
    if (idx >= 0) v = mgr->threads[idx].send_timeout_count;
    pthread_mutex_unlock(&mgr->lock);
    return v;
}

int hwnd_post_thread_message(HWNDManager* mgr, const Capability* sender, DWORD tid, UINT msg, WPARAM wp, LPARAM lp)
{
    if (!mgr || !sender || !(sender->flags & CAP_IPC) || !tid) return -1;
    MyThreadQueue* tq = NULL;
    pthread_mutex_lock(&mgr->lock);
    for (int i = 0; i < MAX_UI_THREADS; i++) {
        if (mgr->threads[i].valid && mgr->threads[i].tid == tid) { tq = &mgr->threads[i]; break; }
    }
    if (!tq) { pthread_mutex_unlock(&mgr->lock); return -1; }
    MyMessage m; memset(&m, 0, sizeof(m));
    m.size = sizeof(m);
    m.type = 1;
    m.sender_pid = sender->id;
    m.sender_tid = sender->id;
    m.target_pid = tq->pid;
    m.target_tid = tq->tid;
    m.hwnd = 0;
    m.msg = msg;
    m.wparam = wp;
    m.lparam = lp;
    m.priority = mymsg_default_priority(msg);
    int r = myqueue_post(&tq->queue, &m);
    if (r == 0) {
        int tidx = find_thread_index_locked(mgr, tq->pid, tq->tid);
        if (tidx >= 0) hwnd_dispatch_ready_mark_idx_locked(mgr, tidx);
        hwnd_input_group_broadcast_locked(mgr);
    }
    pthread_mutex_unlock(&mgr->lock);
    return r;
}

/* Private queue primitive for SDK-owned proxy HWNDs.  Their executable
   WndProc lives in the client and the HWND is intentionally not registered as
   a second system window in this local HWNDManager, but USER32 still needs a
   real thread queue entry carrying the target HWND. */
int hwnd_post_thread_window_message(HWNDManager* mgr, const Capability* sender, DWORD tid,
                                    HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (!mgr || !sender || !(sender->flags & CAP_IPC) || !tid || !hwnd) return -1;
    MyThreadQueue* tq = NULL;
    pthread_mutex_lock(&mgr->lock);
    for (int i = 0; i < MAX_UI_THREADS; i++) {
        if (mgr->threads[i].valid && mgr->threads[i].tid == tid) { tq = &mgr->threads[i]; break; }
    }
    if (!tq) { pthread_mutex_unlock(&mgr->lock); return -1; }
    MyMessage m; memset(&m, 0, sizeof(m));
    m.size = sizeof(m);
    m.type = 1;
    m.sender_pid = sender->id;
    m.sender_tid = sender->id;
    m.target_pid = tq->pid;
    m.target_tid = tq->tid;
    m.hwnd = hwnd;
    m.msg = msg;
    m.wparam = wp;
    m.lparam = lp;
    m.priority = mymsg_default_priority(msg);
    int r = myqueue_post(&tq->queue, &m);
    if (r == 0) {
        int tidx = find_thread_index_locked(mgr, tq->pid, tq->tid);
        if (tidx >= 0) hwnd_dispatch_ready_mark_idx_locked(mgr, tidx);
        hwnd_input_group_broadcast_locked(mgr);
    }
    pthread_mutex_unlock(&mgr->lock);
    return r;
}

int hwnd_is_window_hung(HWNDManager* mgr, HWND hwnd, DWORD timeout_ms)
{
    if (!mgr || !hwnd) return 0;
    uint32_t pid = 0, tid = 0;
    int in_dispatch = 0;
    uint64_t dispatch_start = 0;
    uint64_t last_pump = 0;
    uint32_t depth = 0;
    uint64_t now = myos_now_ns();

    pthread_mutex_lock(&mgr->lock);
    int eidx = find_entry_index(mgr, hwnd);
    if (eidx >= 0) {
        pid = mgr->entries[eidx].owner_pid;
        tid = mgr->entries[eidx].owner_tid;
        int tidx = find_thread_index_locked(mgr, pid, tid);
        if (tidx >= 0) {
            MyThreadQueue* tq = &mgr->threads[tidx];
            in_dispatch = tq->in_dispatch;
            dispatch_start = tq->dispatch_start_ns;
            last_pump = tq->last_pump_ns;
            MyQueueStats qs;
            myqueue_get_stats(&tq->queue, &qs);
            depth = qs.current_depth;
        }
    }
    pthread_mutex_unlock(&mgr->lock);

    uint64_t limit = (uint64_t)timeout_ms * 1000000ull;
    if (in_dispatch && dispatch_start && now - dispatch_start > limit) return 1;
    if (depth > 0 && last_pump && now - last_pump > limit) return 1;
    return 0;
}
