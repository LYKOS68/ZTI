#pragma once

#include <stdint.h>
#include "myos_display_model.h"
#include <stddef.h>

#define MYOS_IPC_MAGIC      0x5849504dU /* 'MPIX' little-ish: myOS IPC */
#define MYOS_IPC_VERSION    92U /* v1041: clipboard bridge carries format-agnostic binary payload bytes */

/* ProcessHost bootstrap identity.  MYOS_PROCESS_ID is data, not authority:
   the SDK accepts it only when the inherited AF_UNIX channel and this
   ProcessHost-owned shared object prove the same parent/child/PID tuple. */
#define MYOS_PROCESS_ID_ENV                  "MYOS_PROCESS_ID"
#define MYOS_PROCESS_IDENTITY_FD_ENV         "MYOS_PROCESS_IDENTITY_FD"
#define MYOS_PROCESS_IDENTITY_SHARED_ENV     "MYOS_PROCESS_IDENTITY_SHARED"

#define MYOS_IPC_OP_HELLO       1U
#define MYOS_IPC_OP_PING        2U
#define MYOS_IPC_OP_EXIT        3U
#define MYOS_IPC_OP_TEXT        4U
#define MYOS_IPC_OP_CREATE_WINDOW 5U
#define MYOS_IPC_OP_WINDOW_ACK    6U
#define MYOS_IPC_OP_WINDOW_FAIL   7U
#define MYOS_IPC_OP_WINDOW_MESSAGE 8U   /* parent -> child: queued MSG */
#define MYOS_IPC_OP_WINDOW_DISPATCHED 9U/* child -> parent: DispatchMessage completed */
#define MYOS_IPC_OP_POST_MESSAGE 10U    /* child -> parent: PostMessage request */
#define MYOS_IPC_OP_POST_ACK     11U    /* parent -> child: PostMessage accepted/failed */
#define MYOS_IPC_OP_DESTROY_WINDOW 12U /* child -> parent: DestroyWindow request */
#define MYOS_IPC_OP_DESTROY_ACK    13U /* parent -> child: DestroyWindow accepted/failed */
#define MYOS_IPC_OP_CREATE_CHILD_WINDOW 14U /* child -> parent: CreateWindowExA(WS_CHILD/parent) */
#define MYOS_IPC_OP_CHILD_WINDOW_ACK    15U /* parent -> child: child HWND created/failed */
#define MYOS_IPC_OP_CLIPBOARD_REQUEST    16U /* child -> parent: session clipboard request */
#define MYOS_IPC_OP_CLIPBOARD_ACK        17U /* parent -> child: session clipboard result */
#define MYOS_IPC_OP_MENU_REQUEST         18U /* child -> parent: menu/accelerator diagnostic request */
#define MYOS_IPC_OP_MENU_ACK             19U /* parent -> child: menu/accelerator diagnostic ack */
#define MYOS_IPC_OP_KERNEL_REQUEST       20U /* child -> parent: ntoskrnl/object syscall-lite request */
#define MYOS_IPC_OP_KERNEL_ACK           21U /* parent -> child: ntoskrnl/object syscall-lite result */
#define MYOS_IPC_OP_ENABLE_WINDOW_REQ    22U /* child -> parent: EnableWindow(hwnd, BOOL) */
#define MYOS_IPC_OP_ENABLE_WINDOW_ACK    23U /* parent -> child: EnableWindow accepted/failed */
#define MYOS_IPC_OP_CREATE_CHILD_WINDOW_BATCH 24U /* child -> parent: batch CreateWindowExA(WS_CHILD/parent) */
#define MYOS_IPC_OP_CHILD_WINDOW_BATCH_ACK    25U /* parent -> child: batch child HWND create ack */
#define MYOS_IPC_OP_MOVE_WINDOW_REQ       26U /* child -> parent: MoveWindow/SetWindowPos geometry request */
#define MYOS_IPC_OP_MOVE_WINDOW_ACK       27U /* parent -> child: MoveWindow/SetWindowPos result */
#define MYOS_IPC_OP_USER32_CALL_REQ       28U /* child -> parent: generic USER32 API call request */
#define MYOS_IPC_OP_USER32_CALL_ACK       29U /* parent -> child: generic USER32 API call result */
#define MYOS_IPC_OP_SURFACE_DMABUF        30U /* child -> parent: per-window DMA-BUF/EGLImage surface FD */

#define MYOS_FILEAPI_INHERIT_ENV_MANIFEST "MYOS_FILEAPI_INHERIT_MANIFEST_PATH" /* legacy/diagnostic sidecar path */
#define MYOS_FILEAPI_INHERIT_ENV_MANIFEST_TEXT "MYOS_FILEAPI_INHERIT_MANIFEST_TEXT"
#define MYOS_FILEAPI_INHERIT_ENV_FDS      "MYOS_FILEAPI_INHERIT_FD_TEXT"
#define MYOS_FILEAPI_INHERIT_ENV_COUNT    "MYOS_FILEAPI_INHERIT_COUNT"
#define MYOS_FILEAPI_INHERIT_ENV_VERSION  "MYOS_FILEAPI_INHERIT_VERSION"
#define MYOS_FILEAPI_INHERIT_FD_TEXT_CHARS 1024U
#define MYOS_FILEAPI_INHERIT_MANIFEST_PATH_CHARS 192U
#define MYOS_FILEAPI_INHERIT_MANIFEST_TEXT_PREVIEW_CHARS 192U

#define MYOS_KOP_CREATE_EVENT       1U
#define MYOS_KOP_OPEN_EVENT         2U
#define MYOS_KOP_SET_EVENT          3U
#define MYOS_KOP_RESET_EVENT        4U
#define MYOS_KOP_CREATE_MUTEX       5U
#define MYOS_KOP_RELEASE_MUTEX      6U
#define MYOS_KOP_CREATE_SEMAPHORE   7U
#define MYOS_KOP_RELEASE_SEMAPHORE  8U
#define MYOS_KOP_CLOSE_HANDLE       9U
#define MYOS_KOP_WAIT_ONE           10U
#define MYOS_KOP_WAIT_MANY          11U
#define MYOS_KOP_DUPLICATE_HANDLE   12U
#define MYOS_KOP_CREATE_FILE_MAPPING 13U
#define MYOS_KOP_OPEN_FILE_MAPPING   14U
#define MYOS_KOP_MAP_VIEW_OF_FILE    15U
#define MYOS_KOP_UNMAP_VIEW_OF_FILE  16U
/* v631: waitable-timer family over the kernel bridge.  SET carries the
   Win32 due time (LARGE_INTEGER) in kernel_offset_high/low and the period in
   kernel_initial; completion routines cannot cross the process boundary and
   are rejected client-side (documented non-claim). */
#define MYOS_KOP_CREATE_WAITABLE_TIMER 17U
#define MYOS_KOP_OPEN_WAITABLE_TIMER   18U
#define MYOS_KOP_SET_WAITABLE_TIMER    19U
#define MYOS_KOP_CANCEL_WAITABLE_TIMER 20U
#define MYOS_KOP_OPEN_MUTEX            21U
#define MYOS_KOP_OPEN_SEMAPHORE        22U
#define MYOS_KOP_COMPARE_OBJECT_HANDLES 23U
/* Side-effect-free dispatcher validation used before a mixed wait commits
   any auto-reset/semaphore/mutex state. */
#define MYOS_KOP_VALIDATE_WAIT_HANDLE 24U
/* v1238: canonical ProcessHost-owned handles participate in the same public
   Get/SetHandleInformation contract as SDK-local shadow handles. */
#define MYOS_KOP_GET_HANDLE_INFORMATION 25U
#define MYOS_KOP_SET_HANDLE_INFORMATION 26U

#define MYOS_KFLAG_INHERIT          0x00000001U
#define MYOS_KFLAG_MANUAL_RESET     0x00000002U
#define MYOS_KFLAG_INITIAL_STATE    0x00000004U
#define MYOS_KFLAG_INITIAL_OWNER    0x00000008U

#define MYOS_CLIP_OP_OPEN    1U
#define MYOS_CLIP_OP_CLOSE   2U
#define MYOS_CLIP_OP_EMPTY   3U
#define MYOS_CLIP_OP_SET     4U
#define MYOS_CLIP_OP_GET     5U
#define MYOS_CLIP_OP_ISAVAIL 6U
#define MYOS_CLIP_FORMAT_MAX 34U /* 32 concrete slots plus the synthesized ANSI/Unicode text pair */
#define MYOS_CLIP_DATA_MAX   4096U /* v1040: SDK clipboard transport is byte payload, not text-only */

#define MYOS_MENU_OP_CREATE  1U
#define MYOS_MENU_OP_APPEND  2U
#define MYOS_MENU_OP_SET     3U
#define MYOS_MENU_OP_TRACK   4U
#define MYOS_MENU_OP_DESTROY 5U
#define MYOS_MENU_OP_ACCEL   6U

#define MYOS_U32CALL_MESSAGEBOXA        1U
/* 2..4 retired in v544: window-text APIs now use MYOS_U32CALL_KERNEL with
   U32K_SET_WINDOW_TEXT_A / U32K_GET_WINDOW_TEXT_A /
   U32K_GET_WINDOW_TEXT_LENGTH_A. */
#define MYOS_U32CALL_SENDMESSAGEA      5U
/* 6 retired in v541: focus APIs now use MYOS_U32CALL_KERNEL with
   U32K_{GET,SET}_FOCUS, so USER32 owns the public functions. */
#define MYOS_U32CALL_DESTROYWINDOW     7U
#define MYOS_U32CALL_CREATEMENU        8U
#define MYOS_U32CALL_CREATEPOPUPMENU   9U
#define MYOS_U32CALL_APPENDMENUA       10U
#define MYOS_U32CALL_SETMENU           11U
#define MYOS_U32CALL_DRAGACCEPTFILES   12U
#define MYOS_U32CALL_GETOPENFILENAMEA  13U
#define MYOS_U32CALL_GETSAVEFILENAMEA  14U
#define MYOS_U32CALL_CREATEWINDOWEXA    15U
/* 16 retired in v543: MoveWindow now uses MYOS_U32CALL_KERNEL with U32K_MOVE_WINDOW. */
/* v529: broker-owned WindowLongPtr access for OOP apps. GWL_STYLE,
   GWL_EXSTYLE, GWLP_ID, GWLP_HINSTANCE, GWLP_HWNDPARENT, GWLP_USERDATA and
   positive cbWndExtra offsets are routed here and evaluated on the real HWND
   object. GWLP_WNDPROC stays in the client USER32 dispatch half because it is an
   executable function pointer in the child process. nIndex travels in
   user32_wparam, the new LONG_PTR in user32_lparam, and the returned LONG_PTR
   comes back 64-bit through user32_out0 (low) / user32_out1 (high). */
#define MYOS_U32CALL_GETWINDOWLONGPTR   17U
#define MYOS_U32CALL_SETWINDOWLONGPTR   18U
/* 19..21 retired in v543: GetWindowRect/GetClientRect/SetWindowPos now use
   MYOS_U32CALL_KERNEL with U32K_GET_WINDOW_RECT / U32K_GET_CLIENT_RECT /
   U32K_SET_WINDOW_POS.  The shared x/y/w/h lanes still carry RECT/geometry
   payloads for the generic raw seam. */
/* 22..23 retired in v540: enabled-state APIs now use MYOS_U32CALL_KERNEL with
   U32K_ENABLE_WINDOW / U32K_IS_WINDOW_ENABLED.
   24..26 retired in v540: capture APIs now use MYOS_U32CALL_KERNEL with
   U32K_{GET,SET,RELEASE}_CAPTURE, so USER32 owns the public functions. */

#define MYOS_U32CALL_SETTIMER           27U
#define MYOS_U32CALL_KILLTIMER          28U
/* v537: generic kernel-call seam transport (MyU32Call). op in user32_wparam,
   a0 in user32_target_hwnd, a1 in user32_flags; intptr_t result via out0/out1. */
#define MYOS_U32CALL_KERNEL             29U
/* v592: SDK shell32 ShellExecuteA forwards to the broker-side Shell/AppHost. */
#define MYOS_U32CALL_SHELLEXECUTEA      30U
#define MYOS_U32CALL_INSERTMENUA        31U /* v656: text op -> top-level pattern (text transport); position in wparam */

#define MYOS_IPC_SHARED_MAGIC   0x4853504dU /* 'MPSH' */
#define MYOS_IPC_SHARED_VERSION 84U /* v635a: protocol grew; struct layout unchanged */
#define MYOS_IPC_TEXT_MAX       256U
#define MYOS_IPC_IMAGE_MAX      256U
#define MYOS_IPC_SHARED_ARGV_MAX 512U

#ifndef MYOS_HDROP_MAX_PATHS
#define MYOS_HDROP_MAX_PATHS    8u
#endif
#ifndef MYOS_HDROP_PATH_CHARS
#define MYOS_HDROP_PATH_CHARS 768u
#endif


/* v64: cross-process GDI command buffer.
   The GUI child writes small scalar draw commands into the shared section during
   WM_PAINT/Invalidate-like updates. The parent Session/WindowManager only
   interprets the buffer; it no longer needs calculator-specific rendering. */

/* v403: generic pointer-message marshalling descriptor.  Message-specific
   lanes such as HDROP and COPYDATA still keep their rich diagnostics, but all
   pointer-bearing cross-PID messages now also flow through this common mirror
   so new message types do not add one-off IPC content_refs first. */
#define MYOS_MSGMARSHAL_NONE        0U
#define MYOS_MSGMARSHAL_TEXTA       1U
#define MYOS_MSGMARSHAL_TEXTW       2U
#define MYOS_MSGMARSHAL_OUTTEXTA    3U
#define MYOS_MSGMARSHAL_OUTTEXTW    4U
#define MYOS_MSGMARSHAL_COPYDATA    5U
#define MYOS_MSGMARSHAL_HDROP       6U
#define MYOS_MSGMARSHAL_STRUCTA     7U
#define MYOS_MSGMARSHAL_STRUCTW     8U
#define MYOS_MSGMARSHAL_RAWPTR      9U
#define MYOS_MSGMARSHAL_NMHDR       10U
#define MYOS_MSGMARSHAL_MAX_BYTES   1024U
#define MYOS_MSGMARSHAL_TEXT_MAX    512U

#define MYOS_GDI_MAX_COMMANDS 2048U
#define MYOS_GDI_TEXT_MAX     256U
#define MYOS_GDI_MAX_TEXTURE_BLOBS 16U
#define MYOS_GDI_TEXTURE_BLOB_MAX_BYTES (128U * 128U * 4U)
#define MYOS_GDI_TEXTURE_BLOB_FORMAT_RGBA8888 1U

#define MYOS_GDI_OP_NONE      0U
#define MYOS_GDI_OP_FILLRECT  1U
#define MYOS_GDI_OP_RECTANGLE 2U
#define MYOS_GDI_OP_TEXTOUT   3U
#define MYOS_GDI_OP_DRAWTEXT  4U
#define MYOS_GDI_OP_LINE      5U
#define MYOS_GDI_OP_PATBLT    6U
#define MYOS_GDI_OP_TEXTURE_BLOB 7U

/* AUDIT(v118): OOP child HWND bridge has a tiny fixed child-control lane.
   Real dialog/control-heavy child apps will exceed this quickly. */
#define MYOS_IPC_MAX_CHILD_CONTROLS 256U


/* v75: DWM-lite persistent surface backing store for OOP windows.
   The child owns/mutates pixels in a named FileMapping/posix-shm view; the
   parent compositor maps the same backing object and blits the last complete
   frame.  Queue messages/IPC only carry dirty notifications and metadata. */
#define MYOS_SURFACE_MAGIC    0x5352464dU /* 'MFRS' */
#define MYOS_SURFACE_VERSION  75U
#define MYOS_SURFACE_FORMAT_XRGB8888 1U
/* v925: compositor-owned SHM redirection lane pixel contract: tight-stride
   RGBA8888 (R in byte 0), uploaded verbatim with glTexSubImage2D(GL_RGBA). */
#define MYOS_SURFACE_FORMAT_RGBA8888 2U

typedef struct MySurfaceHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t format;
    uint32_t seqBegin;
    uint32_t seqEnd;
    int32_t  dirtyLeft;
    int32_t  dirtyTop;
    int32_t  dirtyRight;
    int32_t  dirtyBottom;
    uint32_t dirtyFlags;
    uint32_t frameSerial;
    uint32_t paintSerial;
    uint32_t reserved[8];
} MySurfaceHeader;


/* v456: generic foreign-PE window backing and scalar input bridge.
   Any standalone PE loader child can publish an XRGB8888 framebuffer through
   MyOSWindowBackingSurface and receive parent-side Win32 input through the
   bounded scalar message ring below.  Chocolate Doom is only the first user;
   the compositor side intentionally treats this as a generic HWND backing. */
typedef MySurfaceHeader MyOSWindowBackingSurface;

#define MYOS_FOREIGN_INPUT_MAGIC    0x504e4946U /* 'FINP' */
#define MYOS_FOREIGN_INPUT_VERSION  459U
#define MYOS_FOREIGN_INPUT_CAPACITY 256U
#define MYOS_FOREIGN_KEY_BYTES      512U

#define MYOS_FOREIGN_MOUSE_LEFT   0x00000001U
#define MYOS_FOREIGN_MOUSE_RIGHT  0x00000002U
#define MYOS_FOREIGN_MOUSE_MIDDLE 0x00000004U

/* v459: cursor/capture hints for rendered Foreign-PE windows. */
#define MYOS_FOREIGN_CURSOR_HIDDEN   0x00000001U
#define MYOS_FOREIGN_CURSOR_RELATIVE 0x00000002U
#define MYOS_FOREIGN_CURSOR_GRABBED  0x00000004U
#define MYOS_FOREIGN_PARENT_CAPTURED 0x00000001U

typedef struct MyForeignPeMessage {
    uint32_t seq;
    uint32_t msg;
    uint64_t wparam;
    uint64_t lparam;
    uint32_t flags;
    uint32_t reserved;
} MyForeignPeMessage;

typedef struct MyForeignPeInputShared {
    uint32_t magic;
    uint32_t version;
    uint32_t capacity;
    uint32_t writeSeq;
    uint32_t readSeq;
    uint32_t lostCount;
    uint32_t hwnd;
    uint32_t mouseX;
    uint32_t mouseY;
    uint32_t mouseButtons;
    uint32_t childControlSeq;
    uint32_t childCursorFlags;
    uint32_t parentCaptureFlags;
    uint32_t reserved2;
    uint8_t  keyboard[MYOS_FOREIGN_KEY_BYTES];
    MyForeignPeMessage events[MYOS_FOREIGN_INPUT_CAPACITY];
} MyForeignPeInputShared;

#define MYOS_GDI_TEXT_LEFT         0U
#define MYOS_GDI_TEXT_CENTER       1U
#define MYOS_GDI_TEXT_RIGHT        2U
#define MYOS_GDI_TEXT_VCENTER      4U
/* v599: carry Win32 DrawText formatting across the OOP GDI seam. */
#define MYOS_GDI_TEXT_WORDBREAK    8U
#define MYOS_GDI_TEXT_END_ELLIPSIS 16U
#define MYOS_GDI_TEXT_SINGLELINE   32U

/* v911: MyGdiElementCommand is the canonical display-language name.
   MyGdiIpcCommand remains the wire-compatible transport typedef so older
   code does not have to fork the element vocabulary. */
typedef struct MyGdiElementCommand {
    uint32_t opcode;
    uint32_t hwnd;        /* v169: target top-level HWND for retained per-window streams. */
    uint32_t stream_seq;  /* v169: sequence of the target HWND stream snapshot. */
    int32_t  x;
    int32_t  y;
    int32_t  w;
    int32_t  h;
    uint32_t color;       /* private renderer XRGB8888, never public COLORREF */
    uint32_t aux_color;   /* private renderer XRGB8888, never public COLORREF */
    uint32_t flags;       /* opcode-local flags, e.g. MYOS_GDI_TEXT_* */

    /* v909: the GDI command name is also display identity.  The child stamps a
       placement-independent key before the broker turns the command into DWM
       primitives, so atlas/surface caches do not guess at the API boundary. */
    MyosDisplayElementKey element_key;
    uint64_t element_hash;

    /* v920: bounded texture-blob references.  Arbitrary BitBlt/DIB pixels are
       not a CPU-present fallback and are not CPU-written DMA-BUF surfaces: the
       child publishes a bounded immutable payload plus this canonical blob key;
       the GPU-DWM present owner uploads it into a GL texture. */
    uint32_t blob_id;
    uint32_t blob_index;
    uint32_t blob_w;
    uint32_t blob_h;
    uint32_t blob_stride;
    uint32_t blob_format;
    uint32_t blob_bytes;
    uint32_t blob_reserved;
    uint64_t blob_hash;

    char     text[MYOS_GDI_TEXT_MAX];
} MyGdiElementCommand;

typedef MyGdiElementCommand MyGdiIpcCommand;

typedef struct MyGdiTextureBlob {
    uint32_t valid;
    uint32_t blob_id;
    uint32_t seq;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t format;
    uint32_t bytes;
    uint64_t hash;
    uint8_t  pixels[MYOS_GDI_TEXTURE_BLOB_MAX_BYTES];
} MyGdiTextureBlob;

typedef struct MyProcessIpcMessage {
    uint32_t magic;
    uint32_t version;
    uint32_t opcode;
    uint32_t my_pid;
    uint32_t child_pid;
    uint32_t value;
    char     text[MYOS_IPC_TEXT_MAX];

    /* v61: GUI runtime-backed cross-process MSG payload.  We keep it small and scalar-only;
       pointer payloads move through shared sections later. */
    uint32_t hwnd;
    uint32_t msg;
    uint64_t wparam;
    uint64_t lparam;
} MyProcessIpcMessage;


/* v643: one kernel-bridge transaction lane (see kreq[] in the shared block). */
#define MYOS_KREQ_SLOTS 4U
#define MYOS_KREQ_MAX_HANDLES 64U /* Win32 MAXIMUM_WAIT_OBJECTS; keep process_ipc.h standalone. */
typedef struct MyKernelReqSlot {
    volatile uint32_t busy;        /* 0 free, 1 claimed by a client thread */
    volatile uint32_t request;     /* client-bumped sequence */
    volatile uint32_t ack;         /* broker ack == request when complete */
    uint32_t op;
    uint32_t ok;
    uint32_t error;
    uint32_t handle;
    uint32_t result;
    uint32_t access;
    uint32_t flags;
    uint32_t timeout;
    uint32_t count;
    uint32_t wait_all;
    uint32_t options;
    uint32_t target_pid;
    uint32_t size;
    uint32_t offset_low;
    uint32_t offset_high;
    uint32_t map_size;
    uint32_t view_cookie;
    int32_t  initial;
    int32_t  maximum;
    int32_t  release_count;
    uint32_t handles[MYOS_KREQ_MAX_HANDLES];
    char     name[MYOS_IPC_IMAGE_MAX];
    char     map_name[MYOS_IPC_IMAGE_MAX];
} MyKernelReqSlot;

typedef struct MyProcessIpcShared {
    uint32_t magic;
    uint32_t version;
    uint32_t my_pid;
    uint32_t child_pid;
    uint32_t parent_pid;
    uint32_t heartbeat;
    uint32_t argc;
    uint32_t exit_code;
    uint32_t flags;
    char     image[MYOS_IPC_IMAGE_MAX];
    char     status[MYOS_IPC_TEXT_MAX];
    char     argv_preview[MYOS_IPC_SHARED_ARGV_MAX];

    /* v1027: private ProcessHost launch diagnostics for canonical FileAPI
       inheritance.  The actual fds travel through fork/exec; this shared view
       proves the apphost child saw the private manifest/fd ABI before image
       dispatch. */
    uint32_t fileapi_inherit_enabled;
    uint32_t fileapi_inherit_count;
    uint32_t fileapi_inherit_child_fd_count;
    uint32_t fileapi_inherit_child_fd_open_count;
    uint32_t fileapi_inherit_child_fd_no_cloexec_count;
    char     fileapi_inherit_manifest_path[MYOS_FILEAPI_INHERIT_MANIFEST_PATH_CHARS];
    char     fileapi_inherit_manifest_text_preview[MYOS_FILEAPI_INHERIT_MANIFEST_TEXT_PREVIEW_CHARS];
    char     fileapi_inherit_fd_text[MYOS_FILEAPI_INHERIT_FD_TEXT_CHARS];
    char     fileapi_inherit_status[MYOS_IPC_TEXT_MAX];

    /* v59: GUI child -> parent CreateWindowExA bridge request/ack. */
    uint32_t gui_request;
    uint32_t gui_ack;
    uint32_t gui_hwnd;
    uint32_t gui_window_index;
    /* v578: child-side initial CreateWindowEx/WM_CREATE publication barrier.
       The broker may create the real HWND immediately, but the compositor must
       not expose the first empty OOP frame before the child finished its
       synchronous WM_CREATE work and brokered child controls. */
    uint32_t gui_initial_ready;
    uint32_t gui_initial_ready_hwnd;
    uint32_t gui_x;
    uint32_t gui_y;
    uint32_t gui_w;
    uint32_t gui_h;
    char     gui_class[MYOS_IPC_IMAGE_MAX];
    char     gui_title[MYOS_IPC_TEXT_MAX];
    /* v593: preserve the child RegisterClassExA style across the OOP seam so
       broker-side hit routing can honor CS_DBLCLKS and related class semantics. */
    uint32_t gui_class_style;

    /* v61: parent<->GUI-child message queue bridge diagnostics. */
    uint32_t gui_msg_sent;
    uint32_t gui_msg_received;
    uint32_t gui_msg_dispatched;
    uint32_t gui_post_request;
    uint32_t gui_post_ack;
    uint32_t gui_close_seen;
    uint32_t gui_last_hwnd;
    uint32_t gui_last_msg;
    uint64_t gui_last_wparam;
    uint64_t gui_last_lparam;
    char     gui_last_text[MYOS_IPC_TEXT_MAX];

    /* v61: child-side GUI IPC runtime API diagnostics. */
    uint32_t gui_runtime_api_calls;
    uint32_t gui_register_class_calls;
    uint32_t gui_create_window_calls;
    uint32_t gui_get_message_calls;
    uint32_t gui_dispatch_message_calls;
    uint32_t gui_destroy_window_calls;
    uint32_t gui_destroy_request;
    uint32_t gui_destroy_ack;
    char     gui_runtime_status[MYOS_IPC_TEXT_MAX];

    /* v62: first real out-of-process GUI app payload: Calculator state.
       v63 keeps this for diagnostics, but rendering now flows through the
       generic GDI IPC command buffer below. */
    uint32_t calc_enabled;
    uint32_t calc_revision;
    uint32_t calc_button_hits;
    char     calc_display[64];
    char     calc_opline[32];
    char     calc_last_button[16];
    char     calc_history_preview[192];

    /* v64: first real out-of-process Editor payload. Rendering remains generic
       GDI commands; these fields expose child-side text/caret/save state for
       diagnostics without making the parent understand the editor UI. */
    uint32_t editor_enabled;
    uint32_t editor_revision;
    uint32_t editor_chars_typed;
    uint32_t editor_keydowns;
    uint32_t editor_cursor;
    uint32_t editor_length;
    uint32_t editor_dirty;
    uint32_t editor_scroll_line;
    char     editor_path[160];
    char     editor_name[64];
    char     editor_status[MYOS_IPC_TEXT_MAX];
    char     editor_preview[192];

    /* v65: out-of-process PaintLab payload. The stroke list itself is rendered
       via the generic GDI command buffer; these fields are diagnostics only. */
    uint32_t paint_enabled;
    uint32_t paint_revision;
    uint32_t paint_segments;
    uint32_t paint_mouse_down;
    uint32_t paint_capture_count;
    uint32_t paint_release_count;
    uint32_t paint_move_count;
    uint32_t paint_clear_count;
    int32_t  paint_last_x;
    int32_t  paint_last_y;
    char     paint_status[MYOS_IPC_TEXT_MAX];


    /* v70: cross-process clipboard/menu/accelerator runtime bridge + kernel syscall-lite diagnostics.
       Clipboard data is session-owned by the parent; the child sends scalar
       requests and mirrors text/status here for diagnostics and ACK waits. */
    uint32_t clip_enabled;
    uint32_t clip_request;
    uint32_t clip_ack;
    uint32_t clip_op;
    uint32_t clip_format;
    uint32_t clip_ok;
    uint32_t clip_set_count;
    uint32_t clip_get_count;
    uint32_t clip_clear_count;
    uint32_t clip_open_count;
    uint32_t clip_close_count;
    uint32_t clip_isavail_count;
    uint32_t clip_sequence;
    uint32_t clip_format_count;
    uint32_t clip_formats[MYOS_CLIP_FORMAT_MAX];
    uint32_t clip_data_bytes;
    uint32_t clip_data_truncated;
    unsigned char clip_data[MYOS_CLIP_DATA_MAX];
    char     clip_text[192];      /* diagnostics/preview only; data lives in clip_data */
    char     clip_local_text[192];
    char     clip_status[MYOS_IPC_TEXT_MAX];

    uint32_t menu_enabled;
    uint32_t menu_request;
    uint32_t menu_ack;
    uint32_t menu_op;
    uint32_t menu_ok;
    uint32_t menu_create_count;
    uint32_t menu_append_count;
    uint32_t menu_set_count;
    uint32_t menu_popup_count;
    uint32_t menu_destroy_count;
    uint32_t menu_command_count;
    uint32_t accel_count;
    uint32_t accel_translate_count;
    uint32_t menu_last_handle;
    uint32_t menu_last_command;
    char     menu_status[MYOS_IPC_TEXT_MAX];

    /* v70: child -> parent kernel/object syscall bridge.
       This is the first generic bridge where an out-of-process child asks the
       parent SessionKernel to operate on the parent's real per-process handle
       table/Object Manager under the child's myOS PID context. */
    uint32_t kernel_enabled;

    
    MyKernelReqSlot kernel_mirror; /* broker-written: full copy of the most
                                      recently completed transaction, feeding
                                      the host monitor lanes unchanged. */
    MyKernelReqSlot kreq[MYOS_KREQ_SLOTS];
    char     kernel_status[MYOS_IPC_TEXT_MAX];

    /* v66: cross-process child-HWND/control bridge. A GUI child can call
       CreateWindowExA with WS_CHILD / hWndParent; the parent creates a real
       USER32 child HWND under the proxy top-level HWND and returns the handle. */
    uint32_t child_hwnd_request;
    uint32_t child_hwnd_ack;
    uint32_t child_hwnd_created;
    uint32_t child_hwnd_count;
    uint32_t child_hwnd_parent;
    uint32_t child_hwnd_last;
    uint32_t child_hwnd_last_id;
    uint32_t child_hwnd_last_msg;
    uint32_t child_hwnd_command_count;
    uint32_t child_hwnd_click_count;
    uint32_t child_hwnd_ids[MYOS_IPC_MAX_CHILD_CONTROLS];
    uint32_t child_hwnd_hwnds[MYOS_IPC_MAX_CHILD_CONTROLS];
    uint32_t child_hwnd_style[MYOS_IPC_MAX_CHILD_CONTROLS];
    uint32_t child_hwnd_ex_style[MYOS_IPC_MAX_CHILD_CONTROLS];
    int32_t  child_hwnd_x[MYOS_IPC_MAX_CHILD_CONTROLS];
    int32_t  child_hwnd_y[MYOS_IPC_MAX_CHILD_CONTROLS];
    int32_t  child_hwnd_w[MYOS_IPC_MAX_CHILD_CONTROLS];
    int32_t  child_hwnd_h[MYOS_IPC_MAX_CHILD_CONTROLS];
    char     child_hwnd_class[MYOS_IPC_MAX_CHILD_CONTROLS][MYOS_IPC_IMAGE_MAX];
    char     child_hwnd_text[MYOS_IPC_MAX_CHILD_CONTROLS][MYOS_IPC_TEXT_MAX];
    char     child_hwnd_status[MYOS_IPC_TEXT_MAX];


    /* v398: typed cross-PID WM_DROPFILES payload.  Parent-owned HDROP handles
       are not process-valid in a real child, so ProcessHost marshals the file
       list and client drop point through the shared section before forwarding
       WM_DROPFILES to the child queue. */
    uint32_t drop_enabled;
    uint32_t drop_request;
    uint32_t drop_ack;
    uint32_t drop_received_count;
    uint32_t drop_count;
    uint32_t drop_last_hwnd;
    uint32_t drop_last_hdrop;
    int32_t  drop_point_x;
    int32_t  drop_point_y;
    char     drop_paths[MYOS_HDROP_MAX_PATHS][MYOS_HDROP_PATH_CHARS];
    char     drop_status[MYOS_IPC_TEXT_MAX];

    /* v402: typed cross-PID WM_COPYDATA payload.  Like HDROP, LPARAM is not
       process-valid, so the sender's COPYDATASTRUCT bytes are mirrored here. */
    uint32_t copydata_enabled;
    uint32_t copydata_request;
    uint32_t copydata_ack;
    uint32_t copydata_received_count;
    uint32_t copydata_last_hwnd;
    uint64_t copydata_dwData;
    uint32_t copydata_cbData;
    char     copydata_bytes[1024];
    char     copydata_status[MYOS_IPC_TEXT_MAX];

    /* v403: generic pointer-message mirror for cross-PID SendMessage. */
    uint32_t msgmarshal_enabled;
    uint32_t msgmarshal_request;
    uint32_t msgmarshal_ack;
    uint32_t msgmarshal_received_count;
    uint32_t msgmarshal_last_hwnd;
    uint32_t msgmarshal_last_msg;
    uint32_t msgmarshal_kind;
    uint32_t msgmarshal_flags;
    uint64_t msgmarshal_wparam;
    uint64_t msgmarshal_lparam;
    uint32_t msgmarshal_cb_in;
    uint32_t msgmarshal_cb_out;
    uint32_t msgmarshal_cb_copied;
    uint32_t msgmarshal_cb_returned;   /* v404: bytes copied back to sender buffer */
    uint64_t msgmarshal_result;        /* v404: LRESULT-compatible child result */
    char     msgmarshal_text[MYOS_MSGMARSHAL_TEXT_MAX];
    char     msgmarshal_bytes[MYOS_MSGMARSHAL_MAX_BYTES];
    char     msgmarshal_status[MYOS_IPC_TEXT_MAX];

    /* v516-clean: generic child -> parent USER32 API call bridge.  The SDK lib
       owns no dialog/control semantics; it only marshals scalar/string inputs
       and waits while the broker calls its existing USER32 implementation. */
    uint32_t user32_enabled;
    uint32_t user32_request;
    uint32_t user32_ack;
    uint32_t user32_op;
    uint32_t user32_ok;
    uint32_t user32_result;
    uint32_t user32_owner_hwnd;
    uint32_t user32_target_hwnd;
    uint32_t user32_menu;
    uint32_t user32_item;
    uint32_t user32_msg;
    uint32_t user32_flags;
    uint32_t user32_ex_style;
    uint32_t user32_style;
    int32_t  user32_x;
    int32_t  user32_y;
    int32_t  user32_w;
    int32_t  user32_h;
    uint32_t user32_cb;
    uint32_t user32_out0;
    uint32_t user32_out1;
    uint64_t user32_wparam;
    uint64_t user32_lparam;
    char     user32_text[MYOS_MSGMARSHAL_TEXT_MAX];
    char     user32_caption[MYOS_IPC_TEXT_MAX];
    char     user32_file[MYOS_HDROP_PATH_CHARS];
    char     user32_filter[MYOS_MSGMARSHAL_TEXT_MAX];
    char     user32_defext[64];
    char     user32_status[MYOS_IPC_TEXT_MAX];

    /* v65: cross-process WM_PAINT/GDI command surface. Coordinates are client-
       relative; the parent renderer offsets them by the window client origin. */
    uint32_t gdi_enabled;
    uint32_t gdi_sequence;
    uint32_t gdi_paint_count;
    uint32_t gdi_command_count;
    uint32_t gdi_client_w;
    uint32_t gdi_client_h;
    uint32_t gdi_last_msg;
    char     gdi_status[MYOS_IPC_TEXT_MAX];
    MyGdiIpcCommand gdi_commands[MYOS_GDI_MAX_COMMANDS];

    /* v920: bounded pixel BLOB side-table for true BitBlt/DIB payloads.
       This is source data for GPU upload, not a presentable CPU/backing surface. */
    uint32_t gdi_blob_count;
    uint32_t gdi_blob_sequence;
    MyGdiTextureBlob gdi_blobs[MYOS_GDI_MAX_TEXTURE_BLOBS];

    /* v75: OOP DWM-lite surface/backing-store diagnostics.
       surface_map_name is a POSIX shm name returned by the kernel section
       bridge. Parent maps it read-only and composites pixels from the backing
       store instead of replaying only transient GDI command buffers. */
    uint32_t surface_enabled;
    uint32_t surface_mapped;
    uint32_t surface_width;
    uint32_t surface_height;
    uint32_t surface_stride;
    uint32_t surface_format;
    uint32_t surface_seq;
    uint64_t content_seq;        /* v883: producer content sequence for DWM texture-cache keys. */
    uint32_t surface_paint_count;
    uint32_t surface_dirty_left;
    uint32_t surface_dirty_top;
    uint32_t surface_dirty_right;
    uint32_t surface_dirty_bottom;
    uint32_t surface_map_size;
    uint32_t surface_dmabuf_ready;
    uint32_t surface_dmabuf_fd_seen;
    uint64_t surface_dmabuf_modifier;
    char     surface_map_name[MYOS_IPC_IMAGE_MAX];
    char     surface_status[MYOS_IPC_TEXT_MAX];
} MyProcessIpcShared;
