/* Canonical GDI32 source.  In normal builds this file provides the
   broker/runtime GDI implementation.  For the static SDK archive, v837
   compiles the same canonical translation unit with
   MYOS_GDI32_SDK_CLIENT_BUILD and includes the OOP client recorder body. */
#ifdef MYOS_GDI32_SDK_CLIENT_BUILD
#include "gdi32_sdk_client.inc"
#else
#include <windows.h>
#include "myos_private.h"
#include "myos_diag.h"
#include "fb.h"
#include "myrender.h"
#include "drm_authority.h"
#include <stdio.h>
#include <inttypes.h>
#include <string.h>
#include <stdlib.h>
#include <pthread.h>
#include <unistd.h>
extern void GdiCanonicalLineSetCurrentPosition(HDC hdc, int x, int y);
#ifndef GetRValue
#define GetRValue(rgb) ((BYTE)((rgb) & 0xff))
#define GetGValue(rgb) ((BYTE)(((rgb) >> 8) & 0xff))
#define GetBValue(rgb) ((BYTE)(((rgb) >> 16) & 0xff))
#endif

// v110: sdk/include/wingdi.h -> wingdi.c
// Public GDI32/MSDN entrypoints live here directly.
// v545: USER32 owns update-region Win32 exports; GDI keeps MyGdi* backing helpers.

// ─────────────────────────────────────────────
// v110: GDI32/DC/WM_PAINT
// A tiny command-buffered drawing model: USER32 InvalidateRect calls into this GDI update-region core,
// BeginPaint allocates an HDC, GDI calls append commands, PaintLab blits them.
// ─────────────────────────────────────────────
/* AUDIT(v426): GDI now routes BitBlt/StretchBlt/StretchDIBits/PatBlt
   through the shared 256-byte ROP3 evaluator for memory DCs, command replay
   and GPU-backed window content_refs.  AlphaBlend and TransparentBlt are available
   for 32-bpp memory-source DCs and submit alpha/color-key operations to the
   DWM surface rail when the destination is a window/paint DC.  This is still
   a myOS software/DDI contract, not a full Windows display-driver stack. */
#define MYGDI_MAX_BRUSHES 512
#define MYGDI_MAX_BITMAPS 512
#define MYGDI_MAX_REGIONS 512
#define MYGDI_MAX_FONTS 512
#define MYGDI_MAX_PALETTES 128
#define MYGDI_MAX_COLORSPACES 64
#define MYGDI_REGION_MAX_RECTS 1024
#define MYGDI_MAX_DCS 256
#define MYGDI_MAX_WINDOWS 4096
#define MYGDI_MAX_COMMANDS 4096
#define MYGDI_DEFAULT_STRETCH_MODE BLACKONWHITE
#define MYGDI_HANDLE_HASH_BUCKETS 1024
#define MYGDI_HANDLE_HASH_MASK (MYGDI_HANDLE_HASH_BUCKETS - 1)
#define MYGDI_DC_SAVE_DEPTH 8
#define MYGDI_DC_BRUSH_HANDLE ((HBRUSH)(UINT_PTR)0x44434252u)
#define MYGDI_DC_PEN_HANDLE   ((HPEN)(UINT_PTR)0x4443504Eu)

typedef struct MyGdiRegionData {
    int count;
    RECT rects[MYGDI_REGION_MAX_RECTS];
} MyGdiRegionData;

typedef struct MyGdiBrushObj {
    int valid;
    HBRUSH handle;
    DWORD handleHash;
    int handleHashNext;
    COLORREF color;
    DWORD ownerPid;
    DWORD selectedCount;
} MyGdiBrushObj;

typedef struct MyGdiBitmapObj {
    int valid;
    HBITMAP handle;
    DWORD handleHash;
    int handleHashNext;
    int width;
    int height;
    int bpp;
    int widthBytes;
    DWORD ownerPid;
    DWORD selectedCount;
    int internalDefault;
    int dibSection;
    int dibTopDown;
    BITMAPINFOHEADER dibHeader;
    HANDLE dibSectionHandle;
    DWORD dibOffset;
    BYTE* dibRawBits;
    int dibRawBpp;
    int dibRawStride;
    RGBQUAD dibColorTable[256];
    UINT dibColorCount;
    COLORREF* pixels;
    _GDI_SURFACE surface;
    int surfaceW;
    int surfaceH;
} MyGdiBitmapObj;

typedef struct MyGdiRegionObj {
    int valid;
    HRGN handle;
    DWORD handleHash;
    int handleHashNext;
    DWORD ownerPid;
    MyGdiRegionData data;
} MyGdiRegionObj;

typedef struct MyGdiFontObj {
    int valid;
    HFONT handle;
    DWORD ownerPid;
    DWORD selectedCount;
    LOGFONTA lf;
    /* Keep the Unicode projection on the same GDI object.  A LOGFONTW face
       can occupy 31 UTF-16 code units but far more than 31 UTF-8 bytes, so an
       ANSI-sized transit buffer cannot be the authority for GetObjectW. */
    LOGFONTW lfw;
} MyGdiFontObj;

typedef struct MyGdiPaletteObj {
    int valid;
    HPALETTE handle;
    DWORD ownerPid;
    DWORD selectedCount;
    UINT count;
    PALETTEENTRY entries[256];
} MyGdiPaletteObj;

typedef struct MyGdiColorSpaceObj {
    int valid;
    HCOLORSPACE handle;
    DWORD ownerPid;
    LOGCOLORSPACEA lcs;
} MyGdiColorSpaceObj;

typedef struct MyGdiSavedDcState {
    HBRUSH selectedBrush;
    HBITMAP selectedBitmap;
    HFONT selectedFont;
    HPALETTE selectedPalette;
    HCOLORSPACE selectedColorSpace;
    int icmMode;
    COLORADJUSTMENT colorAdjustment;
    char icmProfile[260];
    int stretchMode;
    int mapMode;
    POINT viewportOrg;
    POINT windowOrg;
    SIZE viewportExt;
    SIZE windowExt;
    int graphicsMode;
    XFORM world;
    int hasClip;
    MyGdiRegionData clip;
    int boundsSet;
    RECT bounds;
    UINT textAlign;
    int textExtra;
    int textJustificationExtra;
    int textJustificationCount;
    POINT currentPos;
    DWORD mapperFlags;
    DWORD layout;
    int rop2;
    POINT brushOrg;
    COLORREF dcPenColor;
    COLORREF dcBrushColor;
} MyGdiSavedDcState;

typedef struct MyGdiDCObj {
    int valid;
    HDC handle;
    DWORD handleHash;
    int handleHashNext;
    HWND hwnd;
    HBRUSH selectedBrush;
    HBITMAP selectedBitmap;
    HFONT selectedFont;
    HPALETTE selectedPalette;
    HCOLORSPACE selectedColorSpace;
    int icmMode;
    COLORADJUSTMENT colorAdjustment;
    char icmProfile[260];
    HBITMAP defaultBitmap;
    RECT rcPaint;
    int paintDc;
    int memoryDc;
    int stretchMode;
    int mapMode;
    POINT viewportOrg;
    POINT windowOrg;
    SIZE viewportExt;
    SIZE windowExt;
    int graphicsMode;
    XFORM world;
    int hasClip;
    MyGdiRegionData clip;
    int boundsSet;
    RECT bounds;
    UINT textAlign;
    int textExtra;
    int textJustificationExtra;
    int textJustificationCount;
    POINT currentPos;
    DWORD mapperFlags;
    DWORD layout;
    int rop2;
    POINT brushOrg;
    COLORREF dcPenColor;
    COLORREF dcBrushColor;
    int saveTop;
    _GDI_SURFACE targetSurface;
    MyGdiSavedDcState saves[MYGDI_DC_SAVE_DEPTH];
} MyGdiDCObj;

static RECT mygdi_public_lp_to_dp_rect(HDC hdc, const RECT* rc);
static MyGdiDCObj* mygdi_find_dc_locked(HDC h);
static POINT mygdi_lp_to_dp_point_locked(const MyGdiDCObj* dc, int x, int y);
static COLORREF mygdi_rgbquad_to_color(RGBQUAD q);
static COLORREF mygdi_default_palette_color(UINT idx);
static COLORREF mygdi_dib32_read_color(const BYTE* row, int x);
static void mygdi_dib32_write_color(BYTE* row, int x, COLORREF c);
static int mygdi_dib_stride_bpp(int width, int bpp);


typedef struct MyGdiWindowState {
    int valid;
    HWND hwnd;
    DWORD hwndHash;
    int hwndHashNext;
    int dirty;
    int paintPending;
    int erasePending;
    int internalPaint;
    DWORD invalidateSerial;
    DWORD postedPaints;
    DWORD coalescedInvalidates;
    RECT dirtyRect;
    int firstCommand;
    int lastCommand;
    int commandCount;
    MyGdiRegionData updateRegion;
    _GDI_SURFACE surface;
    int surfaceW;
    int surfaceH;
} MyGdiWindowState;

typedef enum MyGdiCommandType {
    MYGDI_CMD_FILL = 1,
    MYGDI_CMD_RECT = 2,
    MYGDI_CMD_TEXT = 3,
    MYGDI_CMD_BLIT = 4,
    MYGDI_CMD_PATBLT = 5
} MyGdiCommandType;

typedef struct MyGdiCommand {
    int valid;
    HWND hwnd;
    MyGdiCommandType type;
    RECT rc;
    COLORREF color;
    char text[160];
    int srcX;
    int srcY;
    int blitW;
    int blitH;
    DWORD rop;
    COLORREF* blitPixels;
    int windowNext;
} MyGdiCommand;

static pthread_mutex_t g_GdiLock = PTHREAD_MUTEX_INITIALIZER;
static MyGdiBrushObj g_GdiBrushes[MYGDI_MAX_BRUSHES];
static MyGdiBitmapObj g_GdiBitmaps[MYGDI_MAX_BITMAPS];
static MyGdiRegionObj g_GdiRegions[MYGDI_MAX_REGIONS];
static MyGdiFontObj g_GdiFonts[MYGDI_MAX_FONTS];
static MyGdiPaletteObj g_GdiPalettes[MYGDI_MAX_PALETTES];
static MyGdiColorSpaceObj g_GdiColorSpaces[MYGDI_MAX_COLORSPACES];
static MyGdiDCObj g_GdiDcs[MYGDI_MAX_DCS];
static MyGdiWindowState g_GdiWindows[MYGDI_MAX_WINDOWS];
static MyGdiCommand g_GdiCommands[MYGDI_MAX_COMMANDS];
static int g_GdiBrushHash[MYGDI_HANDLE_HASH_BUCKETS];
static int g_GdiBitmapHash[MYGDI_HANDLE_HASH_BUCKETS];
static int g_GdiRegionHash[MYGDI_HANDLE_HASH_BUCKETS];
static int g_GdiDcHash[MYGDI_HANDLE_HASH_BUCKETS];
static int g_GdiWindowHash[MYGDI_HANDLE_HASH_BUCKETS];
static HBRUSH g_NextBrushHandle = 0xA000;
static HBITMAP g_NextBitmapHandle = 0xB000;
static HRGN g_NextRegionHandle = 0xC000;
static HDC g_NextDcHandle = 0xD000;
static HFONT g_NextFontHandle = (HFONT)(uintptr_t)0x0F100000u;
static HPALETTE g_NextPaletteHandle = (HPALETTE)(uintptr_t)0x0F200000u;
static HCOLORSPACE g_NextColorSpaceHandle = (HCOLORSPACE)(uintptr_t)0x0F300000u;
static int g_GdiFreeInit = 0;
static int g_GdiBrushFree[MYGDI_MAX_BRUSHES];
static int g_GdiBitmapFree[MYGDI_MAX_BITMAPS];
static int g_GdiRegionFree[MYGDI_MAX_REGIONS];
static int g_GdiDcFree[MYGDI_MAX_DCS];
static int g_GdiWindowFree[MYGDI_MAX_WINDOWS];
static int g_GdiCommandFree[MYGDI_MAX_COMMANDS];
static int g_GdiBrushFreeTop = 0;
static int g_GdiBitmapFreeTop = 0;
static int g_GdiRegionFreeTop = 0;
static int g_GdiDcFreeTop = 0;
static int g_GdiWindowFreeTop = 0;
static int g_GdiCommandFreeTop = 0;

static DWORD g_GdiBrushSlotHits = 0;
static DWORD g_GdiBrushHashHits = 0;
static DWORD g_GdiBrushScanHits = 0;
static DWORD g_GdiBitmapSlotHits = 0;
static DWORD g_GdiBitmapHashHits = 0;
static DWORD g_GdiBitmapScanHits = 0;
static DWORD g_GdiRegionSlotHits = 0;
static DWORD g_GdiRegionHashHits = 0;
static DWORD g_GdiRegionScanHits = 0;
static DWORD g_GdiDcSlotHits = 0;
static DWORD g_GdiDcHashHits = 0;
static DWORD g_GdiDcScanHits = 0;
static DWORD g_GdiWindowSlotHits = 0;
static DWORD g_GdiWindowHashHits = 0;
static DWORD g_GdiWindowScanHits = 0;
static DWORD g_GdiDirtyMarks = 0;
static DWORD g_GdiDirtyCoalesces = 0;
static DWORD g_GdiDirtyResets = 0;
static DWORD g_GdiRegionCanonicalizeCalls = 0;
static DWORD g_GdiRegionFastBounds = 0;


static void mygdi_identity_xform(XFORM* xf)
{
    if (!xf) return;
    xf->eM11 = 1.0f; xf->eM12 = 0.0f;
    xf->eM21 = 0.0f; xf->eM22 = 1.0f;
    xf->eDx = 0.0f;  xf->eDy = 0.0f;
}

static void mygdi_init_dc_mapping_state(MyGdiDCObj* dc)
{
    if (!dc) return;
    dc->mapMode = MM_TEXT;
    dc->viewportOrg.x = 0; dc->viewportOrg.y = 0;
    dc->windowOrg.x = 0; dc->windowOrg.y = 0;
    dc->viewportExt.cx = 1; dc->viewportExt.cy = 1;
    dc->windowExt.cx = 1; dc->windowExt.cy = 1;
    dc->graphicsMode = GM_COMPATIBLE;
    dc->textAlign = TA_LEFT | TA_TOP | TA_NOUPDATECP;
    dc->textExtra = 0;
    dc->textJustificationExtra = 0;
    dc->textJustificationCount = 0;
    dc->currentPos.x = 0;
    dc->currentPos.y = 0;
    dc->rop2 = R2_COPYPEN;
    dc->brushOrg.x = 0;
    dc->brushOrg.y = 0;
    dc->dcPenColor = RGB(0,0,0);
    dc->dcBrushColor = RGB(255,255,255);
    dc->selectedColorSpace = 0;
    dc->icmMode = ICM_OFF;
    memset(&dc->colorAdjustment, 0, sizeof(dc->colorAdjustment));
    dc->colorAdjustment.caSize = sizeof(COLORADJUSTMENT);
    dc->colorAdjustment.caIlluminantIndex = ILLUMINANT_DEVICE_DEFAULT;
    dc->colorAdjustment.caReferenceWhite = 10000;
    snprintf(dc->icmProfile, sizeof(dc->icmProfile), "sRGB Color Space Profile.icm");
    mygdi_identity_xform(&dc->world);
}

static POINT mygdi_public_lp_to_dp_point(HDC hdc, int x, int y);
static RECT mygdi_public_lp_to_dp_rect(HDC hdc, const RECT* rc);

static BOOL mygdi_valid_map_mode(int mode)
{
    return mode >= MM_TEXT && mode <= MM_ANISOTROPIC;
}

static int mygdi_pixels_to_mm(int pixels)
{
    if (pixels <= 0) return 1;
    int mm = (pixels * 254 + 480) / 960;
    return mm > 0 ? mm : 1;
}


static int mygdi_parse_positive_int_env(const char* name)
{
    const char* s = name ? getenv(name) : NULL;
    if (!s || !*s) return 0;
    char* end = NULL;
    long v = strtol(s, &end, 10);
    return (end && end != s && v > 0 && v < 1000000L) ? (int)v : 0;
}

static void mygdi_drm_published_mode(int* outW, int* outH, int* outHz, int* outMmW, int* outMmH)
{
    int w = mygdi_parse_positive_int_env("DRM_DISPLAY_WIDTH");
    int h = mygdi_parse_positive_int_env("DRM_DISPLAY_HEIGHT");
    int hz = mygdi_parse_positive_int_env("DRM_DISPLAY_REFRESH");
    int mmw = mygdi_parse_positive_int_env("DRM_DISPLAY_MM_WIDTH");
    int mmh = mygdi_parse_positive_int_env("DRM_DISPLAY_MM_HEIGHT");
    const char* mode = getenv("DRM_DISPLAY_MODE");
    if (mode && (!w || !h)) {
        int mw = 0, mh = 0, mhz = 0;
        if (sscanf(mode, "%dx%d@%d", &mw, &mh, &mhz) < 2) (void)sscanf(mode, "%dx%d", &mw, &mh);
        if (mw > 0 && mh > 0) { w = mw; h = mh; if (mhz > 0) hz = mhz; }
    }
    if (!w || !h || !hz) {
        DRM_AUTHORITY audit;
        memset(&audit, 0, sizeof(audit));
        DrmAuthorityGetAudit(&audit);
        if (!audit.initialized) {
            (void)DrmAuthorityInit();
            memset(&audit, 0, sizeof(audit));
            DrmAuthorityGetAudit(&audit);
        }
        if ((!w || !h) && audit.width > 0 && audit.height > 0) {
            w = (int)audit.width;
            h = (int)audit.height;
        }
        if (!hz && audit.refresh_hz > 0) hz = (int)audit.refresh_hz;
        if (!mmw && audit.mm_width > 0) mmw = (int)audit.mm_width;
        if (!mmh && audit.mm_height > 0) mmh = (int)audit.mm_height;
    }
    if (outW) *outW = w;
    if (outH) *outH = h;
    if (outHz) *outHz = hz;
    if (outMmW) *outMmW = mmw;
    if (outMmH) *outMmH = mmh;
}

static int mygdi_published_logpixels(void)
{
    int dpi = mygdi_parse_positive_int_env("DRM_DISPLAY_DPI");
    if (dpi <= 0) dpi = mygdi_parse_positive_int_env("DISPLAY_DPI");
    if (dpi > 0) return dpi;
    int q = mygdi_parse_positive_int_env("DRM_DISPLAY_DPI_Q");
    if (q <= 0) q = mygdi_parse_positive_int_env("DRM_DISPLAY_DPI_SCALE_Q");
    if (q <= 0) q = mygdi_parse_positive_int_env("DISPLAY_DPI_SCALE_Q");
    if (q > 0) {
        int scaled = (96 * q + 50) / 100;
        return scaled > 0 ? scaled : 96;
    }
    return 96;
}

static void mygdi_default_logfont(LOGFONTA* lf)
{
    if (!lf) return;
    memset(lf, 0, sizeof(*lf));
    lf->lfHeight = 16;
    lf->lfWidth = 8;
    lf->lfWeight = FW_NORMAL;
    lf->lfCharSet = ANSI_CHARSET;
    lf->lfPitchAndFamily = DEFAULT_PITCH | FF_DONTCARE;
    strcpy(lf->lfFaceName, "System");
}

static void mygdi_logfont_a_to_w(const LOGFONTA* a, LOGFONTW* w)
{
    int srcLen = 0;
    if (!a || !w) return;
    memset(w, 0, sizeof(*w));
    w->lfHeight = a->lfHeight;
    w->lfWidth = a->lfWidth;
    w->lfEscapement = a->lfEscapement;
    w->lfOrientation = a->lfOrientation;
    w->lfWeight = a->lfWeight;
    w->lfItalic = a->lfItalic;
    w->lfUnderline = a->lfUnderline;
    w->lfStrikeOut = a->lfStrikeOut;
    w->lfCharSet = a->lfCharSet;
    w->lfOutPrecision = a->lfOutPrecision;
    w->lfClipPrecision = a->lfClipPrecision;
    w->lfQuality = a->lfQuality;
    w->lfPitchAndFamily = a->lfPitchAndFamily;
    while (srcLen + 1 < LF_FACESIZE && a->lfFaceName[srcLen]) ++srcLen;
    if (srcLen > 0)
        (void)MultiByteToWideChar(CP_ACP, 0, a->lfFaceName, srcLen,
                                  w->lfFaceName, LF_FACESIZE - 1);
    w->lfFaceName[LF_FACESIZE - 1] = 0;
}

static void mygdi_logfont_w_to_a(const LOGFONTW* w, LOGFONTA* a)
{
    int srcLen = 0;
    if (!w || !a) return;
    memset(a, 0, sizeof(*a));
    a->lfHeight = w->lfHeight;
    a->lfWidth = w->lfWidth;
    a->lfEscapement = w->lfEscapement;
    a->lfOrientation = w->lfOrientation;
    a->lfWeight = w->lfWeight;
    a->lfItalic = w->lfItalic;
    a->lfUnderline = w->lfUnderline;
    a->lfStrikeOut = w->lfStrikeOut;
    a->lfCharSet = w->lfCharSet;
    a->lfOutPrecision = w->lfOutPrecision;
    a->lfClipPrecision = w->lfClipPrecision;
    a->lfQuality = w->lfQuality;
    a->lfPitchAndFamily = w->lfPitchAndFamily;
    while (srcLen + 1 < LF_FACESIZE && w->lfFaceName[srcLen]) ++srcLen;
    if (srcLen > 0)
        (void)WideCharToMultiByte(CP_ACP, 0, w->lfFaceName, srcLen,
                                  a->lfFaceName, LF_FACESIZE - 1, NULL, NULL);
    a->lfFaceName[LF_FACESIZE - 1] = 0;
}

static MyGdiFontObj* mygdi_find_font_locked(HFONT h)
{
    if (!h) return NULL;
    for (int i = 0; i < MYGDI_MAX_FONTS; ++i)
        if (g_GdiFonts[i].valid && g_GdiFonts[i].handle == h) return &g_GdiFonts[i];
    return NULL;
}

/* wingdi_draw.c owns the public GetTextFace entry points, while the selected
   logical font and its lossless LOGFONTW projection live in this translation
   unit.  Keep the bridge here so the canonical lane does not fall back to the
   literal "System" after a caller selects a Unicode font into a DC. */
int GdiCanonicalGetTextFaceA(HDC hdc, int cch, LPSTR name)
{
    char face[LF_FACESIZE];
    memcpy(face, "System", sizeof("System"));

    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) {
        pthread_mutex_unlock(&g_GdiLock);
        SetLastError(ERROR_INVALID_HANDLE);
        return 0;
    }
    MyGdiFontObj* font = dc ? mygdi_find_font_locked(dc->selectedFont) : NULL;
    if (font && font->lf.lfFaceName[0]) {
        memcpy(face, font->lf.lfFaceName, sizeof(face));
        face[LF_FACESIZE - 1] = 0;
    }
    pthread_mutex_unlock(&g_GdiLock);

    int need = (int)strlen(face) + 1;
    if (!name) { SetLastError(ERROR_SUCCESS); return need; }
    if (cch <= 0) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return 0; }
    int copy = need < cch ? need : cch;
    memcpy(name, face, (size_t)copy - 1u);
    name[copy - 1] = 0;
    SetLastError(ERROR_SUCCESS);
    return copy - 1;
}

int GdiCanonicalGetTextFaceW(HDC hdc, int cch, LPWSTR name)
{
    static const WCHAR fallback[] = { 'S','y','s','t','e','m',0 };
    WCHAR face[LF_FACESIZE];
    memcpy(face, fallback, sizeof(fallback));

    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) {
        pthread_mutex_unlock(&g_GdiLock);
        SetLastError(ERROR_INVALID_HANDLE);
        return 0;
    }
    MyGdiFontObj* font = dc ? mygdi_find_font_locked(dc->selectedFont) : NULL;
    if (font && font->lfw.lfFaceName[0]) {
        memcpy(face, font->lfw.lfFaceName, sizeof(face));
        face[LF_FACESIZE - 1] = 0;
    }
    pthread_mutex_unlock(&g_GdiLock);

    int need = 1;
    while (face[need - 1]) ++need;
    if (!name) { SetLastError(ERROR_SUCCESS); return need; }
    if (cch <= 0) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return 0; }
    int copy = need < cch ? need : cch;
    int i = 0;
    for (; i + 1 < copy && face[i]; ++i) name[i] = face[i];
    name[i] = 0;
    SetLastError(ERROR_SUCCESS);
    return copy;
}


static MyGdiPaletteObj* mygdi_find_palette_locked(HPALETTE h)
{
    if (!h) return NULL;
    for (int i = 0; i < MYGDI_MAX_PALETTES; ++i)
        if (g_GdiPalettes[i].valid && g_GdiPalettes[i].handle == h) return &g_GdiPalettes[i];
    return NULL;
}


static void mygdi_default_logcolorspace(LOGCOLORSPACEA* lcs)
{
    if (!lcs) return;
    memset(lcs, 0, sizeof(*lcs));
    lcs->lcsSignature = LCS_SIGNATURE;
    lcs->lcsVersion = 0x400;
    lcs->lcsSize = sizeof(LOGCOLORSPACEA);
    lcs->lcsCSType = LCS_sRGB;
    lcs->lcsIntent = LCS_GM_IMAGES;
    snprintf(lcs->lcsFilename, sizeof(lcs->lcsFilename), "sRGB Color Space Profile.icm");
}

static MyGdiColorSpaceObj* mygdi_find_colorspace_locked(HCOLORSPACE h)
{
    if (!h) return NULL;
    for (int i = 0; i < MYGDI_MAX_COLORSPACES; ++i)
        if (g_GdiColorSpaces[i].valid && g_GdiColorSpaces[i].handle == h) return &g_GdiColorSpaces[i];
    return NULL;
}

static MyGdiColorSpaceObj* mygdi_alloc_colorspace_locked(const LOGCOLORSPACEA* in)
{
    for (int i = 0; i < MYGDI_MAX_COLORSPACES; ++i) {
        if (!g_GdiColorSpaces[i].valid) {
            MyGdiColorSpaceObj* cs = &g_GdiColorSpaces[i];
            memset(cs, 0, sizeof(*cs));
            cs->valid = 1;
            cs->handle = g_NextColorSpaceHandle++;
            cs->ownerPid = GetCurrentProcessId();
            if (in) cs->lcs = *in; else mygdi_default_logcolorspace(&cs->lcs);
            if (cs->lcs.lcsSize == 0) cs->lcs.lcsSize = sizeof(LOGCOLORSPACEA);
            if (cs->lcs.lcsSignature == 0) cs->lcs.lcsSignature = LCS_SIGNATURE;
            return cs;
        }
    }
    return NULL;
}

static MyGdiPaletteObj* mygdi_alloc_palette_locked(UINT count, const PALETTEENTRY* entries)
{
    if (!entries || count == 0u || count > 256u) return NULL;
    for (int i = 0; i < MYGDI_MAX_PALETTES; ++i) {
        if (!g_GdiPalettes[i].valid) {
            MyGdiPaletteObj* p = &g_GdiPalettes[i];
            memset(p, 0, sizeof(*p));
            p->valid = 1;
            p->handle = g_NextPaletteHandle++;
            p->ownerPid = (DWORD)getpid();
            p->count = count;
            memcpy(p->entries, entries, (size_t)count * sizeof(PALETTEENTRY));
            return p;
        }
    }
    return NULL;
}

static DWORD mygdi_palette_distance_sq(const PALETTEENTRY* e, COLORREF cr)
{
    int dr = (int)e->peRed - (int)GetRValue(cr);
    int dg = (int)e->peGreen - (int)GetGValue(cr);
    int db = (int)e->peBlue - (int)GetBValue(cr);
    return (DWORD)(dr*dr + dg*dg + db*db);
}

static void mygdi_unselect_font_locked(MyGdiDCObj* dc)
{
    if (!dc || !dc->selectedFont) return;
    MyGdiFontObj* f = mygdi_find_font_locked(dc->selectedFont);
    if (f && f->selectedCount) f->selectedCount--;
    dc->selectedFont = 0;
}

static Color mygdi_color(COLORREF cr)
{
    return fb_color_from_colorref_bits((uint32_t)cr);
}

/* v239 quality-hotpath: GDI handles are now slot-coded where the backing
   fixed table allows it.  The hash table remains as ABI/fallback support for
   legacy/raw handles, but normal lookup becomes decode -> generation/state ->
   direct array access. */
static int mygdi_decode_slot_handle(HANDLE h, DWORD expectedType, int maxSlots)
{
    DWORD type = 0, slot = 0;
    if (!_ObjectDecodeSlotHandle(h, &type, &slot)) return -1;
    if (type != expectedType || slot >= (DWORD)maxSlots) return -1;
    return (int)slot;
}

static inline DWORD mygdi_handle_hash(HANDLE h)
{
    DWORD v = (DWORD)h;
    v *= 2654435761u;
    v ^= v >> 16;
    return v ? v : 1u;
}

static inline int mygdi_handle_bucket(DWORD hash)
{
    return (int)(hash & MYGDI_HANDLE_HASH_MASK);
}

static void mygdi_free_init_locked(void)
{
    if (g_GdiFreeInit) return;
    g_GdiBrushFreeTop = 0;
    for (int i = MYGDI_MAX_BRUSHES - 1; i >= 0; --i) g_GdiBrushFree[g_GdiBrushFreeTop++] = i;
    g_GdiBitmapFreeTop = 0;
    for (int i = MYGDI_MAX_BITMAPS - 1; i >= 0; --i) g_GdiBitmapFree[g_GdiBitmapFreeTop++] = i;
    g_GdiRegionFreeTop = 0;
    for (int i = MYGDI_MAX_REGIONS - 1; i >= 0; --i) g_GdiRegionFree[g_GdiRegionFreeTop++] = i;
    g_GdiDcFreeTop = 0;
    for (int i = MYGDI_MAX_DCS - 1; i >= 0; --i) g_GdiDcFree[g_GdiDcFreeTop++] = i;
    g_GdiWindowFreeTop = 0;
    for (int i = MYGDI_MAX_WINDOWS - 1; i >= 0; --i) g_GdiWindowFree[g_GdiWindowFreeTop++] = i;
    g_GdiCommandFreeTop = 0;
    for (int i = MYGDI_MAX_COMMANDS - 1; i >= 0; --i) g_GdiCommandFree[g_GdiCommandFreeTop++] = i;
    g_GdiFreeInit = 1;
}

static int mygdi_pop_free_locked(int* stack, int* top)
{
    mygdi_free_init_locked();
    if (!stack || !top || *top <= 0) return -1;
    return stack[--(*top)];
}

static int mygdi_free_stack_contains_locked(const int* stack, int top, int slot)
{
    if (!stack || top <= 0) return 0;
    for (int i = 0; i < top; ++i) if (stack[i] == slot) return 1;
    return 0;
}

static void mygdi_remove_free_slot_locked(int* stack, int* top, int slot)
{
    mygdi_free_init_locked();
    if (!stack || !top || *top <= 0) return;
    for (int i = 0; i < *top; ++i) {
        if (stack[i] == slot) {
            stack[i] = stack[--(*top)];
            return;
        }
    }
}

static void mygdi_push_free_locked(int* stack, int* top, int max, int slot)
{
    mygdi_free_init_locked();
    if (!stack || !top || slot < 0 || slot >= max || *top >= max) return;
    if (mygdi_free_stack_contains_locked(stack, *top, slot)) return;
    stack[(*top)++] = slot;
}

static int mygdi_pop_free_valid_locked(int* stack, int* top, int max, const void* table, size_t stride)
{
    mygdi_free_init_locked();
    while (stack && top && *top > 0) {
        int slot = stack[--(*top)];
        if (slot >= 0 && slot < max) {
            const int* valid = (const int*)((const unsigned char*)table + (size_t)slot * stride);
            if (!*valid) return slot;
        }
    }
    return -1;
}

static void mygdi_hash_insert_brush_locked(int idx)
{
    if (idx < 0 || idx >= MYGDI_MAX_BRUSHES || !g_GdiBrushes[idx].valid || !g_GdiBrushes[idx].handle) return;
    DWORD h = mygdi_handle_hash(g_GdiBrushes[idx].handle);
    int b = mygdi_handle_bucket(h);
    g_GdiBrushes[idx].handleHash = h;
    g_GdiBrushes[idx].handleHashNext = g_GdiBrushHash[b];
    g_GdiBrushHash[b] = idx + 1;
}

static void mygdi_hash_remove_brush_locked(int idx)
{
    if (idx < 0 || idx >= MYGDI_MAX_BRUSHES || !g_GdiBrushes[idx].handleHash) return;
    int b = mygdi_handle_bucket(g_GdiBrushes[idx].handleHash);
    int* link = &g_GdiBrushHash[b];
    while (*link) {
        int cur = *link - 1;
        if (cur == idx) { *link = g_GdiBrushes[cur].handleHashNext; break; }
        link = &g_GdiBrushes[cur].handleHashNext;
    }
    g_GdiBrushes[idx].handleHash = 0;
    g_GdiBrushes[idx].handleHashNext = 0;
}

static void mygdi_hash_insert_bitmap_locked(int idx)
{
    if (idx < 0 || idx >= MYGDI_MAX_BITMAPS || !g_GdiBitmaps[idx].valid || !g_GdiBitmaps[idx].handle) return;
    DWORD h = mygdi_handle_hash(g_GdiBitmaps[idx].handle);
    int b = mygdi_handle_bucket(h);
    g_GdiBitmaps[idx].handleHash = h;
    g_GdiBitmaps[idx].handleHashNext = g_GdiBitmapHash[b];
    g_GdiBitmapHash[b] = idx + 1;
}

static void mygdi_hash_remove_bitmap_locked(int idx)
{
    if (idx < 0 || idx >= MYGDI_MAX_BITMAPS || !g_GdiBitmaps[idx].handleHash) return;
    int b = mygdi_handle_bucket(g_GdiBitmaps[idx].handleHash);
    int* link = &g_GdiBitmapHash[b];
    while (*link) {
        int cur = *link - 1;
        if (cur == idx) { *link = g_GdiBitmaps[cur].handleHashNext; break; }
        link = &g_GdiBitmaps[cur].handleHashNext;
    }
    g_GdiBitmaps[idx].handleHash = 0;
    g_GdiBitmaps[idx].handleHashNext = 0;
}

static void mygdi_hash_insert_region_locked(int idx)
{
    if (idx < 0 || idx >= MYGDI_MAX_REGIONS || !g_GdiRegions[idx].valid || !g_GdiRegions[idx].handle) return;
    DWORD h = mygdi_handle_hash(g_GdiRegions[idx].handle);
    int b = mygdi_handle_bucket(h);
    g_GdiRegions[idx].handleHash = h;
    g_GdiRegions[idx].handleHashNext = g_GdiRegionHash[b];
    g_GdiRegionHash[b] = idx + 1;
}

static void mygdi_hash_remove_region_locked(int idx)
{
    if (idx < 0 || idx >= MYGDI_MAX_REGIONS || !g_GdiRegions[idx].handleHash) return;
    int b = mygdi_handle_bucket(g_GdiRegions[idx].handleHash);
    int* link = &g_GdiRegionHash[b];
    while (*link) {
        int cur = *link - 1;
        if (cur == idx) { *link = g_GdiRegions[cur].handleHashNext; break; }
        link = &g_GdiRegions[cur].handleHashNext;
    }
    g_GdiRegions[idx].handleHash = 0;
    g_GdiRegions[idx].handleHashNext = 0;
}

static void mygdi_hash_insert_dc_locked(int idx)
{
    if (idx < 0 || idx >= MYGDI_MAX_DCS || !g_GdiDcs[idx].valid || !g_GdiDcs[idx].handle) return;
    DWORD h = mygdi_handle_hash(g_GdiDcs[idx].handle);
    int b = mygdi_handle_bucket(h);
    g_GdiDcs[idx].handleHash = h;
    g_GdiDcs[idx].handleHashNext = g_GdiDcHash[b];
    g_GdiDcHash[b] = idx + 1;
}

static void mygdi_hash_remove_dc_locked(int idx)
{
    if (idx < 0 || idx >= MYGDI_MAX_DCS || !g_GdiDcs[idx].handleHash) return;
    int b = mygdi_handle_bucket(g_GdiDcs[idx].handleHash);
    int* link = &g_GdiDcHash[b];
    while (*link) {
        int cur = *link - 1;
        if (cur == idx) { *link = g_GdiDcs[cur].handleHashNext; break; }
        link = &g_GdiDcs[cur].handleHashNext;
    }
    g_GdiDcs[idx].handleHash = 0;
    g_GdiDcs[idx].handleHashNext = 0;
}

static void mygdi_hash_insert_window_locked(int idx)
{
    if (idx < 0 || idx >= MYGDI_MAX_WINDOWS || !g_GdiWindows[idx].valid || !g_GdiWindows[idx].hwnd) return;
    DWORD h = mygdi_handle_hash(g_GdiWindows[idx].hwnd);
    int b = mygdi_handle_bucket(h);
    g_GdiWindows[idx].hwndHash = h;
    g_GdiWindows[idx].hwndHashNext = g_GdiWindowHash[b];
    g_GdiWindowHash[b] = idx + 1;
}

static void mygdi_hash_remove_window_locked(int idx)
{
    if (idx < 0 || idx >= MYGDI_MAX_WINDOWS || !g_GdiWindows[idx].hwndHash) return;
    int b = mygdi_handle_bucket(g_GdiWindows[idx].hwndHash);
    int* link = &g_GdiWindowHash[b];
    while (*link) {
        int cur = *link - 1;
        if (cur == idx) { *link = g_GdiWindows[cur].hwndHashNext; break; }
        link = &g_GdiWindows[cur].hwndHashNext;
    }
    g_GdiWindows[idx].hwndHash = 0;
    g_GdiWindows[idx].hwndHashNext = 0;
}

static int mygdi_rect_empty(const RECT* rc);
static COLORREF mygdi_canonical_color(COLORREF color);
static _GDI_SURFACE mygdi_bitmap_surface_locked(MyGdiBitmapObj* bmp);
static void mygdi_sync_bitmap_surface_locked(MyGdiBitmapObj* bmp, const RECT* dirty);
static int mygdi_surface_upload_snapshot_locked(_GDI_SURFACE dstSurface, const RECT* dstRc, int width, int height, const COLORREF* pixels);
static void mygdi_surface_rect_outline_locked(_GDI_SURFACE surface, const RECT* rc, COLORREF color);
static int mygdi_patblt_solid_color(DWORD rop, COLORREF brushColor, COLORREF* outColor);

static MyGdiWindowState* mygdi_window_locked(HWND hwnd, int create)
{
    DWORD hwndSlot = 0, hwndGen = 0;
    if (hwnd_decode(hwnd, &hwndSlot, &hwndGen) && hwndSlot < MYGDI_MAX_WINDOWS) {
        MyGdiWindowState* ws = &g_GdiWindows[hwndSlot];
        if (ws->valid && ws->hwnd == hwnd) {
            __atomic_add_fetch(&g_GdiWindowSlotHits, 1u, __ATOMIC_RELAXED);
            return ws;
        }
        if (create && !ws->valid) {
            mygdi_remove_free_slot_locked(g_GdiWindowFree, &g_GdiWindowFreeTop, (int)hwndSlot);
            memset(ws, 0, sizeof(*ws));
            ws->valid = 1;
            ws->hwnd = hwnd;
            mygdi_hash_insert_window_locked((int)hwndSlot);
            return ws;
        }
    }

    DWORD h = mygdi_handle_hash(hwnd);
    int b = mygdi_handle_bucket(h);
    for (int link = g_GdiWindowHash[b]; link; link = g_GdiWindows[link - 1].hwndHashNext) {
        int idx = link - 1;
        if (idx >= 0 && idx < MYGDI_MAX_WINDOWS && g_GdiWindows[idx].valid &&
            g_GdiWindows[idx].hwndHash == h && g_GdiWindows[idx].hwnd == hwnd) {
            __atomic_add_fetch(&g_GdiWindowHashHits, 1u, __ATOMIC_RELAXED);
            return &g_GdiWindows[idx];
        }
    }
    if (!create) return NULL;
    int i = mygdi_pop_free_valid_locked(g_GdiWindowFree, &g_GdiWindowFreeTop,
                                        MYGDI_MAX_WINDOWS, g_GdiWindows, sizeof(g_GdiWindows[0]));
    if (i < 0) return NULL;
    memset(&g_GdiWindows[i], 0, sizeof(g_GdiWindows[i]));
    g_GdiWindows[i].valid = 1;
    g_GdiWindows[i].hwnd = hwnd;
    mygdi_hash_insert_window_locked(i);
    return &g_GdiWindows[i];
}

static MyGdiBrushObj* mygdi_find_brush_locked(HBRUSH h)
{
    int slot = mygdi_decode_slot_handle((HANDLE)h, _OBJECT_TYPE_BRUSH, MYGDI_MAX_BRUSHES);
    if (slot >= 0 && g_GdiBrushes[slot].valid && g_GdiBrushes[slot].handle == h) {
        __atomic_add_fetch(&g_GdiBrushSlotHits, 1u, __ATOMIC_RELAXED);
        return &g_GdiBrushes[slot];
    }
    DWORD hh = mygdi_handle_hash(h);
    int b = mygdi_handle_bucket(hh);
    for (int link = g_GdiBrushHash[b]; link; link = g_GdiBrushes[link - 1].handleHashNext) {
        int idx = link - 1;
        if (idx >= 0 && idx < MYGDI_MAX_BRUSHES && g_GdiBrushes[idx].valid &&
            g_GdiBrushes[idx].handleHash == hh && g_GdiBrushes[idx].handle == h) {
            __atomic_add_fetch(&g_GdiBrushHashHits, 1u, __ATOMIC_RELAXED);
            return &g_GdiBrushes[idx];
        }
    }
    for (int i = 0; i < MYGDI_MAX_BRUSHES; i++)
        if (g_GdiBrushes[i].valid && g_GdiBrushes[i].handle == h) {
            __atomic_add_fetch(&g_GdiBrushScanHits, 1u, __ATOMIC_RELAXED);
            return &g_GdiBrushes[i];
        }
    return NULL;
}

static MyGdiBitmapObj* mygdi_find_bitmap_locked(HBITMAP h)
{
    int slot = mygdi_decode_slot_handle((HANDLE)h, _OBJECT_TYPE_BITMAP, MYGDI_MAX_BITMAPS);
    if (slot >= 0 && g_GdiBitmaps[slot].valid && g_GdiBitmaps[slot].handle == h) {
        __atomic_add_fetch(&g_GdiBitmapSlotHits, 1u, __ATOMIC_RELAXED);
        return &g_GdiBitmaps[slot];
    }
    DWORD hh = mygdi_handle_hash(h);
    int b = mygdi_handle_bucket(hh);
    for (int link = g_GdiBitmapHash[b]; link; link = g_GdiBitmaps[link - 1].handleHashNext) {
        int idx = link - 1;
        if (idx >= 0 && idx < MYGDI_MAX_BITMAPS && g_GdiBitmaps[idx].valid &&
            g_GdiBitmaps[idx].handleHash == hh && g_GdiBitmaps[idx].handle == h) {
            __atomic_add_fetch(&g_GdiBitmapHashHits, 1u, __ATOMIC_RELAXED);
            return &g_GdiBitmaps[idx];
        }
    }
    for (int i = 0; i < MYGDI_MAX_BITMAPS; i++)
        if (g_GdiBitmaps[i].valid && g_GdiBitmaps[i].handle == h) {
            __atomic_add_fetch(&g_GdiBitmapScanHits, 1u, __ATOMIC_RELAXED);
            return &g_GdiBitmaps[i];
        }
    return NULL;
}

static void mygdi_update_bitmap_object_locked(const MyGdiBitmapObj* bmp)
{
    if (!bmp || !bmp->valid) return;
    DWORD flags = bmp->selectedCount ? _OBJECT_FLAG_GDI_SELECTED : 0;
    if (bmp->dibSection) flags |= _OBJECT_FLAG_GDI_DIBSECTION;
    _ObjectSetInfo(bmp->handle, flags, (DWORD)(bmp->widthBytes * bmp->height), NULL);
}

static void mygdi_bitmap_init_bmi(MyGdiBitmapObj* bmp, LONG signedHeight, DWORD compression)
{
    if (!bmp) return;
    memset(&bmp->dibHeader, 0, sizeof(bmp->dibHeader));
    bmp->dibHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmp->dibHeader.biWidth = bmp->width;
    bmp->dibHeader.biHeight = signedHeight;
    bmp->dibHeader.biPlanes = 1;
    bmp->dibHeader.biBitCount = (WORD)bmp->bpp;
    bmp->dibHeader.biCompression = compression;
    bmp->dibHeader.biSizeImage = (DWORD)(bmp->widthBytes * bmp->height);
}

static int mygdi_bitmap_index(const MyGdiBitmapObj* bmp, int x, int y)
{
    if (!bmp) return -1;
    int physicalY = bmp->dibTopDown ? y : (bmp->height - 1 - y);
    return physicalY * bmp->width + x;
}

static void mygdi_fill_bitmap_struct(const MyGdiBitmapObj* bmp, BITMAP* out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!bmp) return;
    out->bmType = 0;
    out->bmWidth = bmp->width;
    out->bmHeight = bmp->height;
    out->bmWidthBytes = bmp->widthBytes;
    out->bmPlanes = 1;
    out->bmBitsPixel = (WORD)bmp->bpp;
    out->bmBits = bmp->dibRawBits ? bmp->dibRawBits : (void*)bmp->pixels;
}

static MyGdiBitmapObj* mygdi_alloc_bitmap_locked(int width, int height, int bpp, const void* bits, int internalDefault)
{
    if (width <= 0 || height <= 0) return NULL;
    if (width > 8192 || height > 8192) return NULL;
    if (bpp != 1 && bpp != 4 && bpp != 8 && bpp != 16 && bpp != 24 && bpp != 32) bpp = 32;

    int i = mygdi_pop_free_locked(g_GdiBitmapFree, &g_GdiBitmapFreeTop);
    if (i < 0) return NULL;

    MyGdiBitmapObj* bmp = &g_GdiBitmaps[i];
    memset(bmp, 0, sizeof(*bmp));
    bmp->pixels = (COLORREF*)calloc((size_t)width * (size_t)height, sizeof(COLORREF));
    if (!bmp->pixels) {
        memset(bmp, 0, sizeof(*bmp));
        mygdi_push_free_locked(g_GdiBitmapFree, &g_GdiBitmapFreeTop, MYGDI_MAX_BITMAPS, i);
        return NULL;
    }
    bmp->valid = 1;
    bmp->handle = _ObjectMakeSlotHandle(_OBJECT_TYPE_BITMAP, (DWORD)i);
    if (!bmp->handle) bmp->handle = g_NextBitmapHandle++;
    bmp->width = width;
    bmp->height = height;
    bmp->bpp = 32;
    bmp->widthBytes = width * 4;
    bmp->ownerPid = GetCurrentProcessId();
    bmp->internalDefault = internalDefault ? 1 : 0;
    bmp->dibSection = 0;
    bmp->dibTopDown = 1;
    mygdi_bitmap_init_bmi(bmp, height, BI_RGB);
    if (bits) {
        if (bpp == 32) {
            /* CreateBitmap receives bitmap bytes (B,G,R,x), not an array of
               COLORREF values.  Decode the byte layout at the API boundary. */
            const BYTE* src = (const BYTE*)bits;
            int srcStride = ((width * bpp + 31) / 32) * 4;
            for (int y = 0; y < height; ++y) {
                for (int x = 0; x < width; ++x) {
                    const BYTE* px = src + (size_t)y * (size_t)srcStride + (size_t)x * 4u;
                    bmp->pixels[y * width + x] = RGB(px[2], px[1], px[0]);
                }
            }
        } else {
            /* v156 keeps non-32-bit CreateBitmap alive but canonicalizes storage to 32-bit. */
            const BYTE* src = (const BYTE*)bits;
            int srcStride = ((width * bpp + 31) / 32) * 4;
            for (int y = 0; y < height; y++) {
                for (int x = 0; x < width; x++) {
                    if (bpp == 24) {
                        const BYTE* px = src + y * srcStride + x * 3;
                        bmp->pixels[y * width + x] = RGB(px[2], px[1], px[0]);
                    } else if (bpp == 16) {
                        const BYTE* px = src + y * srcStride + x * 2;
                        WORD v = (WORD)((WORD)px[0] | ((WORD)px[1] << 8));
                        BYTE r = (BYTE)(((v >> 10) & 0x1f) * 255 / 31);
                        BYTE g = (BYTE)(((v >> 5) & 0x1f) * 255 / 31);
                        BYTE b = (BYTE)((v & 0x1f) * 255 / 31);
                        bmp->pixels[y * width + x] = RGB(r,g,b);
                    }
                }
            }
        }
    }
    char name[96];
    snprintf(name, sizeof(name), "GDI\\BITMAP %dx%d%s", width, height, internalDefault ? " default" : "");
    mygdi_hash_insert_bitmap_locked(i);
    _ObjectRegister(bmp->handle, _OBJECT_TYPE_BITMAP, bmp->ownerPid,
                  _OBJECT_ACCESS_READ|_OBJECT_ACCESS_WRITE,
                  (DWORD)(width * height * 4), name);
    mygdi_update_bitmap_object_locked(bmp);
    return bmp;
}

static void mygdi_free_bitmap_locked(MyGdiBitmapObj* bmp)
{
    if (!bmp || !bmp->valid) return;
    int idx = (int)(bmp - g_GdiBitmaps);
    mygdi_hash_remove_bitmap_locked(idx);
    _ObjectUnregister(bmp->handle);
    if (bmp->surface) _GdiSurfaceDestroy(bmp->surface);
    free(bmp->dibRawBits);
    free(bmp->pixels);
    memset(bmp, 0, sizeof(*bmp));
    mygdi_push_free_locked(g_GdiBitmapFree, &g_GdiBitmapFreeTop, MYGDI_MAX_BITMAPS, idx);
}

static MyGdiDCObj* mygdi_find_dc_locked(HDC h)
{
    int slot = mygdi_decode_slot_handle((HANDLE)h, _OBJECT_TYPE_DC, MYGDI_MAX_DCS);
    if (slot >= 0 && g_GdiDcs[slot].valid && g_GdiDcs[slot].handle == h) {
        __atomic_add_fetch(&g_GdiDcSlotHits, 1u, __ATOMIC_RELAXED);
        return &g_GdiDcs[slot];
    }
    DWORD hh = mygdi_handle_hash(h);
    int b = mygdi_handle_bucket(hh);
    for (int link = g_GdiDcHash[b]; link; link = g_GdiDcs[link - 1].handleHashNext) {
        int idx = link - 1;
        if (idx >= 0 && idx < MYGDI_MAX_DCS && g_GdiDcs[idx].valid &&
            g_GdiDcs[idx].handleHash == hh && g_GdiDcs[idx].handle == h) {
            __atomic_add_fetch(&g_GdiDcHashHits, 1u, __ATOMIC_RELAXED);
            return &g_GdiDcs[idx];
        }
    }
    for (int i = 0; i < MYGDI_MAX_DCS; i++)
        if (g_GdiDcs[i].valid && g_GdiDcs[i].handle == h) {
            __atomic_add_fetch(&g_GdiDcScanHits, 1u, __ATOMIC_RELAXED);
            return &g_GdiDcs[i];
        }
    return NULL;
}

static COLORREF mygdi_brush_handle_or_dc_color_locked(MyGdiDCObj* dc, HBRUSH hbr, COLORREF stock)
{
    if (dc && hbr == MYGDI_DC_BRUSH_HANDLE) return dc->dcBrushColor;
    if (dc && (HPEN)hbr == MYGDI_DC_PEN_HANDLE) return dc->dcPenColor;
    MyGdiBrushObj* br = mygdi_find_brush_locked(hbr);
    return br ? br->color : stock;
}

COLORREF GdiCanonicalCurrentStrokeColor(HDC hdc)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    COLORREF out = dc ? dc->dcPenColor : RGB(255,255,255);
    pthread_mutex_unlock(&g_GdiLock);
    return out;
}

static void mygdi_update_brush_object_locked(const MyGdiBrushObj* br)
{
    if (!br || !br->valid) return;
    DWORD flags = br->selectedCount ? _OBJECT_FLAG_GDI_SELECTED : 0;
    _ObjectSetInfo(br->handle, flags, br->color, NULL);
}

static void mygdi_register_dc_locked(const MyGdiDCObj* dc)
{
    if (!dc || !dc->valid) return;
    mygdi_hash_insert_dc_locked((int)(dc - g_GdiDcs));
    char name[96];
    snprintf(name, sizeof(name), "GDI\\DC hwnd=%" PRIuPTR " %s",
             (uintptr_t)dc->hwnd, dc->paintDc ? "paint" : "window");
    _ObjectRegister(dc->handle, _OBJECT_TYPE_DC, GetCurrentProcessId(),
                  _OBJECT_ACCESS_READ|_OBJECT_ACCESS_WRITE, (DWORD)dc->hwnd, name);
    _ObjectSetInfo(dc->handle, dc->paintDc ? _OBJECT_FLAG_DC_PAINT : 0, (DWORD)dc->hwnd, NULL);
}

static MyGdiDCObj* mygdi_alloc_dc_locked(void)
{
    int idx = mygdi_pop_free_locked(g_GdiDcFree, &g_GdiDcFreeTop);
    if (idx < 0) return NULL;
    MyGdiDCObj* dc = &g_GdiDcs[idx];
    memset(dc, 0, sizeof(*dc));
    dc->valid = 1;
    dc->handle = _ObjectMakeSlotHandle(_OBJECT_TYPE_DC, (DWORD)idx);
    if (!dc->handle) dc->handle = g_NextDcHandle++;
    mygdi_init_dc_mapping_state(dc);
    return dc;
}

static void mygdi_free_dc_locked(MyGdiDCObj* dc)
{
    if (!dc || !dc->valid) return;
    int idx = (int)(dc - g_GdiDcs);
    mygdi_hash_remove_dc_locked(idx);
    _ObjectUnregister(dc->handle);
    memset(dc, 0, sizeof(*dc));
    mygdi_push_free_locked(g_GdiDcFree, &g_GdiDcFreeTop, MYGDI_MAX_DCS, idx);
}

static void mygdi_clear_command_locked(MyGdiCommand* c)
{
    if (!c) return;
    if (c->blitPixels) free(c->blitPixels);
    memset(c, 0, sizeof(*c));
}

static int mygdi_alloc_command_slot_locked(void)
{
    mygdi_free_init_locked();
    if (g_GdiCommandFreeTop <= 0) return -1;
    return g_GdiCommandFree[--g_GdiCommandFreeTop];
}

static void mygdi_free_command_slot_locked(int idx)
{
    if (idx < 0 || idx >= MYGDI_MAX_COMMANDS) return;
    mygdi_clear_command_locked(&g_GdiCommands[idx]);
    if (g_GdiCommandFreeTop < MYGDI_MAX_COMMANDS)
        g_GdiCommandFree[g_GdiCommandFreeTop++] = idx;
}

static void mygdi_link_command_to_window_locked(HWND hwnd, int idx)
{
    if (idx < 0 || idx >= MYGDI_MAX_COMMANDS) return;
    MyGdiWindowState* ws = mygdi_window_locked(hwnd, 1);
    g_GdiCommands[idx].windowNext = 0;
    if (!ws) return;
    if (ws->lastCommand) g_GdiCommands[ws->lastCommand - 1].windowNext = idx + 1;
    else ws->firstCommand = idx + 1;
    ws->lastCommand = idx + 1;
    ws->commandCount++;
}

static void mygdi_clear_commands_locked(HWND hwnd)
{
    MyGdiWindowState* ws = mygdi_window_locked(hwnd, 0);
    if (ws && ws->firstCommand) {
        int link = ws->firstCommand;
        int guard = 0;
        ws->firstCommand = 0;
        ws->lastCommand = 0;
        ws->commandCount = 0;
        while (link && guard++ < MYGDI_MAX_COMMANDS) {
            int idx = link - 1;
            if (idx < 0 || idx >= MYGDI_MAX_COMMANDS) break;
            int next = g_GdiCommands[idx].windowNext;
            mygdi_free_command_slot_locked(idx);
            link = next;
        }
        return;
    }

    for (int i = 0; i < MYGDI_MAX_COMMANDS; i++) {
        if (g_GdiCommands[i].valid && g_GdiCommands[i].hwnd == hwnd)
            mygdi_free_command_slot_locked(i);
    }
}

void MyGdiReleaseWindow(HWND hWnd)
{
    if (!hWnd) return;
    pthread_mutex_lock(&g_GdiLock);
    MyGdiWindowState* ws = mygdi_window_locked(hWnd, 0);
    if (ws) {
        int idx = (int)(ws - g_GdiWindows);
        if (ws->surface) _GdiSurfaceDestroy(ws->surface);
        mygdi_clear_commands_locked(hWnd);
        mygdi_hash_remove_window_locked(idx);
        memset(ws, 0, sizeof(*ws));
        mygdi_push_free_locked(g_GdiWindowFree, &g_GdiWindowFreeTop, MYGDI_MAX_WINDOWS, idx);
    }
    pthread_mutex_unlock(&g_GdiLock);
}

static int mygdi_collect_command_indices_locked(HWND hwnd, int* out, int maxOut)
{
    int n = 0;
    if (!out || maxOut <= 0) return 0;
    MyGdiWindowState* ws = mygdi_window_locked(hwnd, 0);
    if (ws && ws->firstCommand) {
        int link = ws->firstCommand;
        int guard = 0;
        while (link && n < maxOut && guard++ < MYGDI_MAX_COMMANDS) {
            int idx = link - 1;
            if (idx < 0 || idx >= MYGDI_MAX_COMMANDS) break;
            MyGdiCommand* c = &g_GdiCommands[idx];
            if (!c->valid || c->hwnd != hwnd) break;
            out[n++] = idx;
            link = c->windowNext;
        }
        if (!link && guard <= MYGDI_MAX_COMMANDS) return n;
        n = 0; /* corrupted list edge: fall back to table scan */
    }
    for (int i = 0; i < MYGDI_MAX_COMMANDS && n < maxOut; ++i)
        if (g_GdiCommands[i].valid && g_GdiCommands[i].hwnd == hwnd) out[n++] = i;
    return n;
}

static int mygdi_append_locked(HWND hwnd, MyGdiCommandType type, const RECT* rc, COLORREF color, LPCSTR text, int textLen)
{
    int idx = mygdi_alloc_command_slot_locked();
    if (idx < 0) return 0;
    MyGdiCommand* c = &g_GdiCommands[idx];
    memset(c, 0, sizeof(*c));
    c->valid = 1;
    c->hwnd = hwnd;
    c->type = type;
    if (rc) c->rc = *rc;
    c->color = color;
    if (text) {
        int n = textLen >= 0 ? textLen : (int)strlen(text);
        if (n < 0) n = 0;
        if (n > (int)sizeof(c->text)-1) n = (int)sizeof(c->text)-1;
        memcpy(c->text, text, (size_t)n);
        c->text[n] = 0;
    }
    mygdi_link_command_to_window_locked(hwnd, idx);
    return 1;
}

static int mygdi_append_blit_locked(HWND hwnd, const RECT* dst, int srcX, int srcY, int w, int h, const COLORREF* pixels, DWORD rop, COLORREF pattern)
{
    if (!pixels || !dst || w <= 0 || h <= 0) return 0;
    int idx = mygdi_alloc_command_slot_locked();
    if (idx < 0) return 0;
    MyGdiCommand* c = &g_GdiCommands[idx];
    memset(c, 0, sizeof(*c));
    c->valid = 1;
    c->hwnd = hwnd;
    c->type = MYGDI_CMD_BLIT;
    c->rc = *dst;
    c->srcX = srcX;
    c->srcY = srcY;
    c->blitW = w;
    c->blitH = h;
    c->rop = rop;
    c->color = mygdi_canonical_color(pattern);
    c->blitPixels = (COLORREF*)malloc((size_t)w * (size_t)h * sizeof(COLORREF));
    if (!c->blitPixels) { mygdi_free_command_slot_locked(idx); return 0; }
    memcpy(c->blitPixels, pixels, (size_t)w * (size_t)h * sizeof(COLORREF));
    mygdi_link_command_to_window_locked(hwnd, idx);
    return 1;
}

static int mygdi_valid_patblt_rop(DWORD rop)
{
    (void)rop;
    return 1; /* v426: every 8-bit ROP3 truth table is accepted. */
}

static int mygdi_rop3_is_canonical_or_byte(DWORD rop)
{
    (void)rop;
    return 1;
}

static COLORREF mygdi_apply_rop3(unsigned rop8, COLORREF dst, COLORREF src, COLORREF pat)
{
    COLORREF out = 0;
    dst &= 0x00FFFFFFu;
    src &= 0x00FFFFFFu;
    pat &= 0x00FFFFFFu;
    for (unsigned bit = 0; bit < 24u; ++bit) {
        unsigned d = (dst >> bit) & 1u;
        unsigned s = (src >> bit) & 1u;
        unsigned p = (pat >> bit) & 1u;
        unsigned idx = d | (s << 1) | (p << 2);
        if ((rop8 >> idx) & 1u) out |= (COLORREF)(1u << bit);
    }
    return out & 0x00FFFFFFu;
}

static COLORREF mygdi_apply_patblt_rop(DWORD rop, COLORREF dst, COLORREF pattern)
{
    return mygdi_apply_rop3((unsigned)((rop >> 16) & 0xffu), dst, RGB(0,0,0), pattern);
}

static int mygdi_bitblt_rop8(DWORD rop, unsigned* out)
{
    if (!mygdi_rop3_is_canonical_or_byte(rop)) return 0;
    if (out) *out = (unsigned)((rop >> 16) & 0xffu);
    return 1;
}

static int mygdi_append_patblt_locked(HWND hwnd, const RECT* rc, COLORREF brushColor, DWORD rop)
{
    if (!rc || mygdi_rect_empty(rc) || !mygdi_valid_patblt_rop(rop)) return 0;
    int idx = mygdi_alloc_command_slot_locked();
    if (idx < 0) return 0;
    MyGdiCommand* c = &g_GdiCommands[idx];
    memset(c, 0, sizeof(*c));
    c->valid = 1;
    c->hwnd = hwnd;
    c->type = MYGDI_CMD_PATBLT;
    c->rc = *rc;
    c->color = mygdi_canonical_color(brushColor);
    c->rop = rop;
    mygdi_link_command_to_window_locked(hwnd, idx);
    return 1;
}

static int mygdi_rect_empty(const RECT* rc)
{
    return !rc || rc->right <= rc->left || rc->bottom <= rc->top;
}

static RECT mygdi_default_update_rect(void)
{
    RECT rc;
    rc.left = 0; rc.top = 0; rc.right = 4096; rc.bottom = 4096;
    return rc;
}

static void mygdi_union_rect(RECT* dst, const RECT* src)
{
    if (!dst || !src) return;
    if (src->left < dst->left) dst->left = src->left;
    if (src->top < dst->top) dst->top = src->top;
    if (src->right > dst->right) dst->right = src->right;
    if (src->bottom > dst->bottom) dst->bottom = src->bottom;
}

static int mygdi_rects_equal(const RECT* a, const RECT* b)
{
    return a && b && a->left == b->left && a->top == b->top && a->right == b->right && a->bottom == b->bottom;
}

static int mygdi_rect_intersect(RECT* out, const RECT* a, const RECT* b)
{
    if (!out || !a || !b) return 0;
    out->left = a->left > b->left ? a->left : b->left;
    out->top = a->top > b->top ? a->top : b->top;
    out->right = a->right < b->right ? a->right : b->right;
    out->bottom = a->bottom < b->bottom ? a->bottom : b->bottom;
    if (mygdi_rect_empty(out)) { memset(out, 0, sizeof(*out)); return 0; }
    return 1;
}

static int mygdi_rect_cmp(const void* av, const void* bv)
{
    const RECT* a = (const RECT*)av;
    const RECT* b = (const RECT*)bv;
    if (a->top != b->top) return (a->top < b->top) ? -1 : 1;
    if (a->left != b->left) return (a->left < b->left) ? -1 : 1;
    if (a->bottom != b->bottom) return (a->bottom < b->bottom) ? -1 : 1;
    if (a->right != b->right) return (a->right < b->right) ? -1 : 1;
    return 0;
}

static void mygdi_region_clear(MyGdiRegionData* r)
{
    if (r) memset(r, 0, sizeof(*r));
}

static void mygdi_region_copy(MyGdiRegionData* dst, const MyGdiRegionData* src)
{
    if (!dst) return;
    if (!src) { mygdi_region_clear(dst); return; }
    *dst = *src;
}

static int mygdi_region_type(const MyGdiRegionData* r)
{
    if (!r || r->count <= 0) return NULLREGION;
    return (r->count == 1) ? SIMPLEREGION : COMPLEXREGION;
}

static int mygdi_region_bounds(const MyGdiRegionData* r, RECT* out)
{
    if (out) memset(out, 0, sizeof(*out));
    if (!r || r->count <= 0) return NULLREGION;
    if (r->count == 1) __atomic_add_fetch(&g_GdiRegionFastBounds, 1u, __ATOMIC_RELAXED);
    RECT b = r->rects[0];
    for (int i = 1; i < r->count; ++i) mygdi_union_rect(&b, &r->rects[i]);
    if (out) *out = b;
    return mygdi_region_type(r);
}

static int mygdi_region_add_raw(MyGdiRegionData* r, const RECT* rc)
{
    if (!r || mygdi_rect_empty(rc)) return 1;
    if (r->count >= MYGDI_REGION_MAX_RECTS) return 0;
    r->rects[r->count++] = *rc;
    return 1;
}

static int mygdi_region_can_merge(const RECT* a, const RECT* b, RECT* out)
{
    if (!a || !b || !out) return 0;
    if (mygdi_rects_equal(a, b)) { *out = *a; return 1; }
    if (a->top == b->top && a->bottom == b->bottom &&
        !(a->right < b->left || b->right < a->left)) {
        out->left = a->left < b->left ? a->left : b->left;
        out->top = a->top;
        out->right = a->right > b->right ? a->right : b->right;
        out->bottom = a->bottom;
        return 1;
    }
    if (a->left == b->left && a->right == b->right &&
        !(a->bottom < b->top || b->bottom < a->top)) {
        out->left = a->left;
        out->top = a->top < b->top ? a->top : b->top;
        out->right = a->right;
        out->bottom = a->bottom > b->bottom ? a->bottom : b->bottom;
        return 1;
    }
    return 0;
}

static void mygdi_region_canonicalize(MyGdiRegionData* r)
{
    if (!r) return;
    __atomic_add_fetch(&g_GdiRegionCanonicalizeCalls, 1u, __ATOMIC_RELAXED);
    int w = 0;
    for (int i = 0; i < r->count; ++i) if (!mygdi_rect_empty(&r->rects[i])) r->rects[w++] = r->rects[i];
    r->count = w;
    int changed = 1;
    while (changed) {
        changed = 0;
        for (int i = 0; i < r->count && !changed; ++i) {
            for (int j = i + 1; j < r->count; ++j) {
                RECT m;
                if (mygdi_region_can_merge(&r->rects[i], &r->rects[j], &m)) {
                    r->rects[i] = m;
                    memmove(&r->rects[j], &r->rects[j + 1], (size_t)(r->count - j - 1) * sizeof(RECT));
                    r->count--;
                    changed = 1;
                    break;
                }
            }
        }
    }
    if (r->count > 1) qsort(r->rects, (size_t)r->count, sizeof(RECT), mygdi_rect_cmp);
}

static void mygdi_region_from_rect(MyGdiRegionData* r, const RECT* rc)
{
    mygdi_region_clear(r);
    if (!mygdi_rect_empty(rc)) {
        r->rects[0] = *rc;
        r->count = 1;
    }
}

static int mygdi_region_contains_point(const MyGdiRegionData* r, int x, int y)
{
    if (!r) return 0;
    for (int i = 0; i < r->count; ++i) {
        const RECT* a = &r->rects[i];
        if (x >= a->left && x < a->right && y >= a->top && y < a->bottom) return 1;
    }
    return 0;
}

static int mygdi_region_rect_intersects(const MyGdiRegionData* r, const RECT* rc)
{
    if (!r || mygdi_rect_empty(rc)) return 0;
    RECT hit;
    for (int i = 0; i < r->count; ++i) if (mygdi_rect_intersect(&hit, &r->rects[i], rc)) return 1;
    return 0;
}

static int mygdi_add_unique_long(LONG* vals, int* n, LONG v)
{
    if (!vals || !n) return 0;
    for (int i = 0; i < *n; ++i) if (vals[i] == v) return 1;
    if (*n >= MYGDI_REGION_MAX_RECTS * 4) return 0;
    vals[(*n)++] = v;
    return 1;
}

static int mygdi_long_cmp(const void* av, const void* bv)
{
    LONG a = *(const LONG*)av;
    LONG b = *(const LONG*)bv;
    return (a > b) - (a < b);
}

static int mygdi_region_bool_pred(int inA, int inB, int mode)
{
    switch (mode) {
    case RGN_AND: return inA && inB;
    case RGN_OR:  return inA || inB;
    case RGN_XOR: return (!!inA) != (!!inB);
    case RGN_DIFF:return inA && !inB;
    case RGN_COPY:return inA;
    default: return 0;
    }
}

static int mygdi_region_combine_data(MyGdiRegionData* dst, const MyGdiRegionData* a, const MyGdiRegionData* b, int mode)
{
    if (!dst || !a) return ERROR;
    if (mode == RGN_COPY) {
        mygdi_region_copy(dst, a);
        mygdi_region_canonicalize(dst);
        return mygdi_region_type(dst);
    }
    if (!b) return ERROR;

    LONG xs[MYGDI_REGION_MAX_RECTS * 4];
    LONG ys[MYGDI_REGION_MAX_RECTS * 4];
    int nx = 0, ny = 0;
    for (int k = 0; k < 2; ++k) {
        const MyGdiRegionData* r = k == 0 ? a : b;
        for (int i = 0; r && i < r->count; ++i) {
            const RECT* rc = &r->rects[i];
            if (mygdi_rect_empty(rc)) continue;
            if (!mygdi_add_unique_long(xs, &nx, rc->left) || !mygdi_add_unique_long(xs, &nx, rc->right) ||
                !mygdi_add_unique_long(ys, &ny, rc->top) || !mygdi_add_unique_long(ys, &ny, rc->bottom)) {
                return ERROR;
            }
        }
    }
    mygdi_region_clear(dst);
    if (nx < 2 || ny < 2) return NULLREGION;
    qsort(xs, (size_t)nx, sizeof(LONG), mygdi_long_cmp);
    qsort(ys, (size_t)ny, sizeof(LONG), mygdi_long_cmp);
    for (int yi = 0; yi < ny - 1; ++yi) {
        for (int xi = 0; xi < nx - 1; ++xi) {
            RECT cell = { xs[xi], ys[yi], xs[xi + 1], ys[yi + 1] };
            if (mygdi_rect_empty(&cell)) continue;
            int inA = mygdi_region_contains_point(a, (int)cell.left, (int)cell.top);
            int inB = mygdi_region_contains_point(b, (int)cell.left, (int)cell.top);
            if (mygdi_region_bool_pred(inA, inB, mode)) {
                if (!mygdi_region_add_raw(dst, &cell)) return ERROR;
            }
        }
    }
    mygdi_region_canonicalize(dst);
    return mygdi_region_type(dst);
}

static MyGdiRegionObj* mygdi_find_region_locked(HRGN h)
{
    int slot = mygdi_decode_slot_handle((HANDLE)h, _OBJECT_TYPE_REGION, MYGDI_MAX_REGIONS);
    if (slot >= 0 && g_GdiRegions[slot].valid && g_GdiRegions[slot].handle == h) {
        __atomic_add_fetch(&g_GdiRegionSlotHits, 1u, __ATOMIC_RELAXED);
        return &g_GdiRegions[slot];
    }
    DWORD hh = mygdi_handle_hash(h);
    int b = mygdi_handle_bucket(hh);
    for (int link = g_GdiRegionHash[b]; link; link = g_GdiRegions[link - 1].handleHashNext) {
        int idx = link - 1;
        if (idx >= 0 && idx < MYGDI_MAX_REGIONS && g_GdiRegions[idx].valid &&
            g_GdiRegions[idx].handleHash == hh && g_GdiRegions[idx].handle == h) {
            __atomic_add_fetch(&g_GdiRegionHashHits, 1u, __ATOMIC_RELAXED);
            return &g_GdiRegions[idx];
        }
    }
    for (int i = 0; i < MYGDI_MAX_REGIONS; i++)
        if (g_GdiRegions[i].valid && g_GdiRegions[i].handle == h) {
            __atomic_add_fetch(&g_GdiRegionScanHits, 1u, __ATOMIC_RELAXED);
            return &g_GdiRegions[i];
        }
    return NULL;
}

static MyGdiRegionObj* mygdi_alloc_region_locked(const MyGdiRegionData* initial)
{
    int i = mygdi_pop_free_locked(g_GdiRegionFree, &g_GdiRegionFreeTop);
    if (i < 0) return NULL;
    MyGdiRegionObj* r = &g_GdiRegions[i];
    memset(r, 0, sizeof(*r));
    r->valid = 1;
    r->handle = _ObjectMakeSlotHandle(_OBJECT_TYPE_REGION, (DWORD)i);
    if (!r->handle) r->handle = g_NextRegionHandle++;
    r->ownerPid = GetCurrentProcessId();
    if (initial) r->data = *initial;
    mygdi_region_canonicalize(&r->data);
    char name[96];
    RECT box;
    int kind = mygdi_region_bounds(&r->data, &box);
    snprintf(name, sizeof(name), "GDI\\RGN type=%d rects=%d", kind, r->data.count);
    mygdi_hash_insert_region_locked(i);
    _ObjectRegister(r->handle, _OBJECT_TYPE_REGION, r->ownerPid, _OBJECT_ACCESS_READ|_OBJECT_ACCESS_WRITE, (DWORD)r->data.count, name);
    return r;
}

static void mygdi_update_region_object_locked(const MyGdiRegionObj* r)
{
    if (!r || !r->valid) return;
    RECT box;
    int kind = mygdi_region_bounds(&r->data, &box);
    (void)box;
    char name[96];
    snprintf(name, sizeof(name), "GDI\\RGN type=%d rects=%d", kind, r->data.count);
    _ObjectSetInfo(r->handle, 0, (DWORD)r->data.count, name);
}

static void mygdi_free_region_locked(MyGdiRegionObj* r)
{
    if (!r || !r->valid) return;
    int idx = (int)(r - g_GdiRegions);
    mygdi_hash_remove_region_locked(idx);
    _ObjectUnregister(r->handle);
    memset(r, 0, sizeof(*r));
    mygdi_push_free_locked(g_GdiRegionFree, &g_GdiRegionFreeTop, MYGDI_MAX_REGIONS, idx);
}

static void mygdi_window_refresh_bounds_locked(MyGdiWindowState* ws)
{
    if (!ws) return;
    RECT box;
    int type = mygdi_region_bounds(&ws->updateRegion, &box);
    if (type == NULLREGION) {
        memset(&ws->dirtyRect, 0, sizeof(ws->dirtyRect));
        ws->dirty = 0;
    } else {
        ws->dirtyRect = box;
        ws->dirty = 1;
    }
}

static int mygdi_is_valid_window(HWND hWnd)
{
    /* v222: paint/DC entrypoints consume the USER32 HWND state machine.
       A HWND is paintable only if the resolved lifecycle state allows the
       private PAINT action; this keeps dead/zombie HWNDs out of GDI without
       every GDI API re-deriving USER32 lifecycle truth. */
    HWNDManager* hm = MyWinGetHwndManager();
    return (hWnd && hm && hwnd_query_action(hm, hWnd, _HWND_ACTION_PAINT, NULL)) ? 1 : 0;
}

static void mygdi_remove_pending_paint(HWND hWnd)
{
    HWNDManager* hm = MyWinGetHwndManager();
    if (hm && hWnd) hwnd_remove_queued_messages_for_hwnd(hm, hWnd, WM_PAINT, WM_PAINT);
}

static COLORREF mygdi_canonical_color(COLORREF color)
{
    return color & 0x00ffffffu;
}

static COLORREF mygdi_alpha_blend_pixel(COLORREF dst, COLORREF src, BYTE constantAlpha, int useSourceAlpha)
{
    unsigned sa = useSourceAlpha ? (unsigned)((src >> 24) & 0xffu) : 255u;
    unsigned a = (sa * (unsigned)constantAlpha + 127u) / 255u;
    unsigned inv = 255u - a;
    DWORD d = dst & 0x00ffffffu;
    DWORD s = src & 0x00ffffffu;
    unsigned dr = GetRValue(d), dg = GetGValue(d), db = GetBValue(d);
    unsigned sr = GetRValue(s), sg = GetGValue(s), sb = GetBValue(s);
    unsigned r = (sr * a + dr * inv + 127u) / 255u;
    unsigned g = (sg * a + dg * inv + 127u) / 255u;
    unsigned b = (sb * a + db * inv + 127u) / 255u;
    return RGB(r, g, b);
}

static void mygdi_set_pixel_bitmap(MyGdiBitmapObj* bmp, int x, int y, COLORREF color)
{
    if (!bmp || !bmp->valid || !bmp->pixels) return;
    if (x < 0 || y < 0 || x >= bmp->width || y >= bmp->height) return;
    bmp->pixels[mygdi_bitmap_index(bmp, x, y)] = mygdi_canonical_color(color);
    if (bmp->dibRawBits && bmp->dibRawBpp == 32 && bmp->dibRawStride > 0) {
        int physicalY = bmp->dibTopDown ? y : (bmp->height - 1 - y);
        if (physicalY >= 0 && physicalY < bmp->height)
            mygdi_dib32_write_color(bmp->dibRawBits + (size_t)physicalY * (size_t)bmp->dibRawStride, x, color);
    } else if (bmp->dibRawBits && bmp->dibRawBpp == 8 && bmp->dibRawStride > 0) {
        int physicalY = bmp->dibTopDown ? y : (bmp->height - 1 - y);
        if (physicalY >= 0 && physicalY < bmp->height) {
            /* v442: writes into an indexed DIB cache are quantized to nearest grayscale.
               Doom normally writes the raw indices itself; this just keeps GDI writes coherent. */
            COLORREF c = mygdi_canonical_color(color);
            unsigned r = GetRValue(c), g = GetGValue(c), b = GetBValue(c);
            bmp->dibRawBits[(size_t)physicalY * (size_t)bmp->dibRawStride + (size_t)x] = (BYTE)((r + g + b) / 3u);
        }
    }
}

static COLORREF mygdi_get_pixel_bitmap(const MyGdiBitmapObj* bmp, int x, int y)
{
    if (!bmp || !bmp->valid || !bmp->pixels) return CLR_INVALID;
    if (x < 0 || y < 0 || x >= bmp->width || y >= bmp->height) return CLR_INVALID;
    if (bmp->dibRawBits && bmp->dibRawBpp == 32 && bmp->dibRawStride > 0) {
        int physicalY = bmp->dibTopDown ? y : (bmp->height - 1 - y);
        if (physicalY >= 0 && physicalY < bmp->height)
            return mygdi_dib32_read_color(bmp->dibRawBits + (size_t)physicalY * (size_t)bmp->dibRawStride, x);
    }
    if (bmp->dibRawBits && bmp->dibRawBpp == 8 && bmp->dibRawStride > 0) {
        int physicalY = bmp->dibTopDown ? y : (bmp->height - 1 - y);
        if (physicalY >= 0 && physicalY < bmp->height) {
            BYTE idx = bmp->dibRawBits[(size_t)physicalY * (size_t)bmp->dibRawStride + (size_t)x];
            if (idx < bmp->dibColorCount) return mygdi_rgbquad_to_color(bmp->dibColorTable[idx]);
            return mygdi_default_palette_color(idx);
        }
    }
    return bmp->pixels[mygdi_bitmap_index(bmp, x, y)] & 0x00ffffffu;
}

static int mygdi_dib_abs_height(LONG h)
{
    return h < 0 ? (int)(-h) : (int)h;
}

static int mygdi_dib_stride_32(int width)
{
    if (width <= 0) return 0;
    return (int)((((unsigned long long)width * 32ull + 31ull) / 32ull) * 4ull);
}

static int mygdi_dib_stride_bpp(int width, int bpp)
{
    if (width <= 0 || bpp <= 0) return 0;
    return (int)((((unsigned long long)width * (unsigned long long)bpp + 31ull) / 32ull) * 4ull);
}

static COLORREF mygdi_rgbquad_to_color(RGBQUAD q)
{
    return RGB(q.rgbRed, q.rgbGreen, q.rgbBlue);
}

static COLORREF mygdi_default_palette_color(UINT idx)
{
    BYTE v = (BYTE)(idx & 0xffu);
    return RGB(v, v, v);
}

static COLORREF mygdi_dib_palette_color(const BITMAPINFO* bmi, UINT usage, UINT idx)
{
    if (!bmi) return mygdi_default_palette_color(idx);
    if (usage != DIB_RGB_COLORS) return mygdi_default_palette_color(idx);
    if (idx >= 256u) idx = 255u;
    const RGBQUAD* q = bmi->bmiColors;
    return mygdi_rgbquad_to_color(q[idx]);
}

static COLORREF mygdi_dib8_read_logical_pixel(const BYTE* bits, const BITMAPINFO* bmi, UINT usage,
                                              int width, int height, int topDown, int x, int y)
{
    if (!bits || x < 0 || y < 0 || x >= width || y >= height) return CLR_INVALID;
    int py = topDown ? y : (height - 1 - y);
    if (py < 0 || py >= height) return CLR_INVALID;
    int stride = mygdi_dib_stride_bpp(width, 8);
    BYTE idx = bits[(size_t)py * (size_t)stride + (size_t)x];
    return mygdi_dib_palette_color(bmi, usage, idx);
}

static int mygdi_validate_dib32_bmi(const BITMAPINFO* bmi, UINT usage, int requireHeight,
                                    int* widthOut, int* heightOut, int* topDownOut)
{
    if (widthOut) *widthOut = 0;
    if (heightOut) *heightOut = 0;
    if (topDownOut) *topDownOut = 1;
    if (!bmi) return 0;
    const BITMAPINFOHEADER* bih = &bmi->bmiHeader;
    if (bih->biSize != sizeof(BITMAPINFOHEADER)) return 0;
    if (usage != DIB_RGB_COLORS) return 0;
    if (bih->biWidth <= 0) return 0;
    if (requireHeight && bih->biHeight == 0) return 0;
    if (bih->biPlanes != 0 && bih->biPlanes != 1) return 0;
    if (bih->biBitCount != 0 && bih->biBitCount != 32) return 0;
    if (bih->biCompression != 0 && bih->biCompression != BI_RGB) return 0;
    int h = mygdi_dib_abs_height(bih->biHeight);
    if (requireHeight && h <= 0) return 0;
    if (bih->biWidth > 8192 || h > 8192) return 0;
    if (widthOut) *widthOut = (int)bih->biWidth;
    if (heightOut) *heightOut = h;
    if (topDownOut) *topDownOut = bih->biHeight < 0;
    return 1;
}

static COLORREF mygdi_dib32_read_color(const BYTE* row, int x)
{
    const BYTE* p = row + (size_t)x * 4u;
    /* Keep the fourth DIB byte in the private cached value for AC_SRC_ALPHA.
       Public COLORREF readers mask it before returning to the application. */
    return ((COLORREF)p[3] << 24) | RGB(p[2], p[1], p[0]);
}

static void mygdi_dib32_write_color(BYTE* row, int x, COLORREF c)
{
    BYTE* p = row + (size_t)x * 4u;
    c = mygdi_canonical_color(c);
    p[0] = GetBValue(c);
    p[1] = GetGValue(c);
    p[2] = GetRValue(c);
    p[3] = 0;
}

static void mygdi_refresh_dib32_cache_locked(MyGdiBitmapObj* bmp)
{
    if (!bmp || !bmp->pixels || !bmp->dibRawBits || bmp->dibRawBpp != 32 || bmp->dibRawStride <= 0) return;
    for (int y = 0; y < bmp->height; ++y) {
        int py = bmp->dibTopDown ? y : (bmp->height - 1 - y);
        const BYTE* row = bmp->dibRawBits + (size_t)py * (size_t)bmp->dibRawStride;
        for (int x = 0; x < bmp->width; ++x)
            bmp->pixels[mygdi_bitmap_index(bmp, x, y)] = mygdi_dib32_read_color(row, x);
    }
}

static int mygdi_dib32_physical_y(int dibHeight, int topDown, int logicalY)
{
    if (logicalY < 0 || logicalY >= dibHeight) return -1;
    return topDown ? logicalY : (dibHeight - 1 - logicalY);
}

static COLORREF mygdi_dib32_get_logical_pixel(const BYTE* bits, int width, int height, int topDown, int x, int y)
{
    if (!bits || x < 0 || y < 0 || x >= width || y >= height) return CLR_INVALID;
    int py = mygdi_dib32_physical_y(height, topDown, y);
    if (py < 0) return CLR_INVALID;
    const BYTE* row = bits + (size_t)py * (size_t)mygdi_dib_stride_32(width);
    return mygdi_dib32_read_color(row, x);
}

static int mygdi_fill_bitmap(MyGdiBitmapObj* bmp, const RECT* inRc, COLORREF color)
{
    if (!bmp || !bmp->valid || !bmp->pixels || !inRc) return 0;
    int left = inRc->left < 0 ? 0 : (int)inRc->left;
    int top = inRc->top < 0 ? 0 : (int)inRc->top;
    int right = inRc->right > bmp->width ? bmp->width : (int)inRc->right;
    int bottom = inRc->bottom > bmp->height ? bmp->height : (int)inRc->bottom;
    if (right <= left || bottom <= top) return 1;
    COLORREF c = mygdi_canonical_color(color);
    for (int y = top; y < bottom; y++)
        for (int x = left; x < right; x++)
            mygdi_set_pixel_bitmap(bmp, x, y, c);
    return 1;
}

static int mygdi_rect_bitmap(MyGdiBitmapObj* bmp, const RECT* rc, COLORREF color)
{
    if (!bmp || !rc) return 0;
    for (int x = rc->left; x < rc->right; x++) {
        mygdi_set_pixel_bitmap(bmp, x, rc->top, color);
        mygdi_set_pixel_bitmap(bmp, x, rc->bottom - 1, color);
    }
    for (int y = rc->top; y < rc->bottom; y++) {
        mygdi_set_pixel_bitmap(bmp, rc->left, y, color);
        mygdi_set_pixel_bitmap(bmp, rc->right - 1, y, color);
    }
    return 1;
}

static void mygdi_unselect_brush_locked(MyGdiDCObj* dc)
{
    if (!dc || !dc->selectedBrush) return;
    MyGdiBrushObj* br = mygdi_find_brush_locked(dc->selectedBrush);
    if (br && br->selectedCount) { br->selectedCount--; mygdi_update_brush_object_locked(br); }
    dc->selectedBrush = 0;
}

static void mygdi_unselect_bitmap_locked(MyGdiDCObj* dc)
{
    if (!dc || !dc->selectedBitmap) return;
    MyGdiBitmapObj* bmp = mygdi_find_bitmap_locked(dc->selectedBitmap);
    if (bmp && bmp->selectedCount) { bmp->selectedCount--; mygdi_update_bitmap_object_locked(bmp); }
    dc->selectedBitmap = 0;
}

static MyGdiBitmapObj* mygdi_selected_bitmap_locked(MyGdiDCObj* dc)
{
    if (!dc || !dc->memoryDc || !dc->selectedBitmap) return NULL;
    return mygdi_find_bitmap_locked(dc->selectedBitmap);
}

static _GDI_SURFACE mygdi_bitmap_surface_locked(MyGdiBitmapObj* bmp)
{
    if (!bmp || !bmp->valid || bmp->width <= 0 || bmp->height <= 0) return 0;
    mygdi_refresh_dib32_cache_locked(bmp);
    if (bmp->surface && bmp->surfaceW == bmp->width && bmp->surfaceH == bmp->height &&
        _GdiSurfaceRenderSurface(bmp->surface))
        return bmp->surface;

    if (bmp->surface) {
        _GdiSurfaceDestroy(bmp->surface);
        bmp->surface = 0;
    }

    bmp->surface = _GdiSurfaceCreate(bmp->dibSection ? _GDI_SURFACE_DIBSECTION : _GDI_SURFACE_COMPATIBLE,
                                     bmp->width, bmp->height,
                                     _GDI_SURFACE_F_GPU_RESIDENT |
                                     _GDI_SURFACE_F_MEMORY_TARGET |
                                     _GDI_SURFACE_F_CPU_SHADOW);
    bmp->surfaceW = bmp->surface ? bmp->width : 0;
    bmp->surfaceH = bmp->surface ? bmp->height : 0;
    if (bmp->surface && bmp->pixels) {
        RECT full = {0, 0, bmp->width, bmp->height};
        _GdiSurfaceUploadPixels(bmp->surface, &full, bmp->pixels, (DWORD)bmp->widthBytes);
    }
    return bmp->surface;
}

static void mygdi_sync_bitmap_surface_locked(MyGdiBitmapObj* bmp, const RECT* dirty)
{
    if (!bmp || !bmp->valid || !bmp->pixels) return;
    mygdi_refresh_dib32_cache_locked(bmp);
    _GDI_SURFACE surface = mygdi_bitmap_surface_locked(bmp);
    if (!surface) return;
    RECT full = {0, 0, bmp->width, bmp->height};
    const RECT* rc = dirty ? dirty : &full;
    _GdiSurfaceUploadPixels(surface, rc, bmp->pixels, (DWORD)bmp->widthBytes);
}

static int mygdi_surface_upload_snapshot_locked(_GDI_SURFACE dstSurface, const RECT* dstRc, int width, int height, const COLORREF* pixels)
{
    if (!dstSurface || !dstRc || !pixels || width <= 0 || height <= 0) return 0;
    RECT srcRc = { 0, 0, width, height };
    _GDI_SURFACE tmp = _GdiSurfaceCreate(_GDI_SURFACE_COMPATIBLE, width, height,
        _GDI_SURFACE_F_GPU_RESIDENT | _GDI_SURFACE_F_MEMORY_TARGET | _GDI_SURFACE_F_CPU_SHADOW);
    if (!tmp) return 0;
    BOOL uploaded = _GdiSurfaceUploadPixels(tmp, &srcRc, pixels, (DWORD)(width * (int)sizeof(COLORREF)));
    BOOL blitted = uploaded ? _GdiSurfaceBlit(dstSurface, dstRc, tmp, &srcRc) : FALSE;
    _GdiSurfaceDestroy(tmp);
    return blitted ? 1 : 0;
}

static void mygdi_surface_rect_outline_locked(_GDI_SURFACE surface, const RECT* rc, COLORREF color)
{
    if (!surface || !rc || rc->right <= rc->left || rc->bottom <= rc->top) return;

    RECT top = { rc->left, rc->top, rc->right, rc->top + 1 };
    _GdiSurfaceFillRect(surface, &top, color);

    if (rc->bottom - rc->top > 1) {
        RECT bottom = { rc->left, rc->bottom - 1, rc->right, rc->bottom };
        _GdiSurfaceFillRect(surface, &bottom, color);
    }

    if (rc->bottom - rc->top > 2) {
        RECT left = { rc->left, rc->top + 1, rc->left + 1, rc->bottom - 1 };
        _GdiSurfaceFillRect(surface, &left, color);
        if (rc->right - rc->left > 1) {
            RECT right = { rc->right - 1, rc->top + 1, rc->right, rc->bottom - 1 };
            _GdiSurfaceFillRect(surface, &right, color);
        }
    }
}

static int mygdi_patblt_solid_color(DWORD rop, COLORREF brushColor, COLORREF* outColor)
{
    if (!outColor) return 0;
    switch (rop) {
    case PATCOPY:
        *outColor = brushColor;
        return 1;
    case BLACKNESS:
        *outColor = RGB(0,0,0);
        return 1;
    case WHITENESS:
        *outColor = RGB(255,255,255);
        return 1;
    default:
        return 0;
    }
}

static BOOL mygdi_mark_dirty_region(HWND hWnd, const MyGdiRegionData* region, BOOL bErase, int internalPaint, int postPaint)
{
    if (!mygdi_is_valid_window(hWnd)) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return FALSE; }
    if ((!region || region->count <= 0) && !internalPaint) return TRUE;

    int shouldPost = 0;
    int ok = 0;
    pthread_mutex_lock(&g_GdiLock);
    MyGdiWindowState* ws = mygdi_window_locked(hWnd, 1);
    if (ws) {
        if (region && region->count > 0) {
            MyGdiRegionData combined;
            if (ws->dirty || ws->updateRegion.count > 0) {
                int r = mygdi_region_combine_data(&combined, &ws->updateRegion, region, RGN_OR);
                if (r == ERROR) { pthread_mutex_unlock(&g_GdiLock); return FALSE; }
                ws->updateRegion = combined;
            } else {
                ws->updateRegion = *region;
                mygdi_region_canonicalize(&ws->updateRegion);
            }
        } else if (internalPaint && ws->updateRegion.count == 0) {
            RECT rc = mygdi_default_update_rect();
            mygdi_region_from_rect(&ws->updateRegion, &rc);
        }
        mygdi_window_refresh_bounds_locked(ws);
        if (bErase) ws->erasePending = 1;
        if (internalPaint) ws->internalPaint = 1;
        ws->invalidateSerial++;
        if (postPaint && !ws->paintPending) {
            ws->paintPending = 1;
            ws->postedPaints++;
            shouldPost = 1;
        } else if (postPaint && ws->paintPending) {
            ws->coalescedInvalidates++;
        }
        __atomic_add_fetch(&g_GdiDirtyMarks, 1u, __ATOMIC_RELAXED);
        if (postPaint && ws->paintPending && !shouldPost) __atomic_add_fetch(&g_GdiDirtyCoalesces, 1u, __ATOMIC_RELAXED);
        ok = 1;
    }
    pthread_mutex_unlock(&g_GdiLock);

    if (shouldPost) {
        HWNDManager* hm = MyWinGetHwndManager();
        const Capability* cap = MyWinGetCurrentCapability();
        if (hm && cap) hwnd_post(hm, cap, hWnd, WM_PAINT, 0, 0);
    }
    return ok ? TRUE : FALSE;
}

static BOOL mygdi_mark_dirty(HWND hWnd, const RECT* lpRect, BOOL bErase, int internalPaint, int postPaint)
{
    RECT rc = lpRect ? *lpRect : mygdi_default_update_rect();
    MyGdiRegionData r;
    mygdi_region_from_rect(&r, &rc);
    return mygdi_mark_dirty_region(hWnd, &r, bErase, internalPaint, postPaint);
}

BOOL MyGdiInvalidateRect(HWND hWnd, const RECT* lpRect, BOOL bErase)
{
    return mygdi_mark_dirty(hWnd, lpRect, bErase, 0, 1);
}

BOOL MyGdiInvalidateRgn(HWND hWnd, HRGN hRgn, BOOL bErase)
{
    if (!mygdi_is_valid_window(hWnd)) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return FALSE; }
    if (!hRgn) return MyGdiInvalidateRect(hWnd, NULL, bErase);
    MyGdiRegionData r;
    pthread_mutex_lock(&g_GdiLock);
    MyGdiRegionObj* obj = mygdi_find_region_locked(hRgn);
    if (!obj) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    r = obj->data;
    pthread_mutex_unlock(&g_GdiLock);
    return mygdi_mark_dirty_region(hWnd, &r, bErase, 0, 1);
}

BOOL MyGdiValidateRect(HWND hWnd, const RECT* lpRect)
{
    if (!mygdi_is_valid_window(hWnd)) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return FALSE; }
    int becameClean = 0;
    pthread_mutex_lock(&g_GdiLock);
    MyGdiWindowState* ws = mygdi_window_locked(hWnd, 0);
    if (ws && (ws->dirty || ws->internalPaint || ws->paintPending)) {
        if (!lpRect) {
            mygdi_region_clear(&ws->updateRegion);
        } else {
            MyGdiRegionData sub, out;
            mygdi_region_from_rect(&sub, lpRect);
            int r = mygdi_region_combine_data(&out, &ws->updateRegion, &sub, RGN_DIFF);
            if (r != ERROR) ws->updateRegion = out;
        }
        mygdi_window_refresh_bounds_locked(ws);
        if (ws->updateRegion.count == 0) {
            ws->paintPending = 0;
            ws->erasePending = 0;
            ws->internalPaint = 0;
            becameClean = 1;
        }
    }
    pthread_mutex_unlock(&g_GdiLock);
    if (becameClean) __atomic_add_fetch(&g_GdiDirtyResets, 1u, __ATOMIC_RELAXED);
    if (becameClean) mygdi_remove_pending_paint(hWnd);
    return TRUE;
}

BOOL MyGdiValidateRgn(HWND hWnd, HRGN hRgn)
{
    if (!mygdi_is_valid_window(hWnd)) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return FALSE; }
    if (!hRgn) return MyGdiValidateRect(hWnd, NULL);
    int becameClean = 0;
    pthread_mutex_lock(&g_GdiLock);
    MyGdiRegionObj* rgn = mygdi_find_region_locked(hRgn);
    if (!rgn) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    MyGdiWindowState* ws = mygdi_window_locked(hWnd, 0);
    if (ws && (ws->dirty || ws->internalPaint || ws->paintPending)) {
        MyGdiRegionData out;
        int r = mygdi_region_combine_data(&out, &ws->updateRegion, &rgn->data, RGN_DIFF);
        if (r != ERROR) ws->updateRegion = out;
        mygdi_window_refresh_bounds_locked(ws);
        if (ws->updateRegion.count == 0) {
            ws->paintPending = 0;
            ws->erasePending = 0;
            ws->internalPaint = 0;
            becameClean = 1;
        }
    }
    pthread_mutex_unlock(&g_GdiLock);
    if (becameClean) mygdi_remove_pending_paint(hWnd);
    return TRUE;
}

BOOL MyGdiGetUpdateRect(HWND hWnd, LPRECT lpRect, BOOL bErase)
{
    if (!mygdi_is_valid_window(hWnd)) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return FALSE; }
    int dirty = 0;
    RECT rc = mygdi_default_update_rect();
    pthread_mutex_lock(&g_GdiLock);
    MyGdiWindowState* ws = mygdi_window_locked(hWnd, 0);
    if (ws && (ws->dirty || ws->internalPaint)) {
        dirty = 1;
        rc = ws->dirtyRect;
        if (bErase) ws->erasePending = 1;
    }
    pthread_mutex_unlock(&g_GdiLock);
    if (dirty && lpRect) *lpRect = rc;
    return dirty ? TRUE : FALSE;
}

int MyGdiGetUpdateRgn(HWND hWnd, HRGN hRgn, BOOL bErase)
{
    if (!mygdi_is_valid_window(hWnd)) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return ERROR; }
    if (!hRgn) { SetLastError(ERROR_INVALID_HANDLE); return ERROR; }
    pthread_mutex_lock(&g_GdiLock);
    MyGdiRegionObj* dst = mygdi_find_region_locked(hRgn);
    if (!dst) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return ERROR; }
    MyGdiWindowState* ws = mygdi_window_locked(hWnd, 0);
    int result = NULLREGION;
    if (ws && (ws->dirty || ws->internalPaint)) {
        dst->data = ws->updateRegion;
        mygdi_region_canonicalize(&dst->data);
        mygdi_update_region_object_locked(dst);
        result = mygdi_region_type(&dst->data);
        if (bErase) ws->erasePending = 1;
    } else {
        mygdi_region_clear(&dst->data);
        mygdi_update_region_object_locked(dst);
    }
    pthread_mutex_unlock(&g_GdiLock);
    return result;
}

static BOOL mygdi_peek_update_state(HWND hWnd, BOOL* lpDirty, BOOL* lpErasePending)
{
    if (lpDirty) *lpDirty = FALSE;
    if (lpErasePending) *lpErasePending = FALSE;
    pthread_mutex_lock(&g_GdiLock);
    MyGdiWindowState* ws = mygdi_window_locked(hWnd, 0);
    if (ws) {
        if (lpDirty) *lpDirty = (ws->dirty || ws->internalPaint) ? TRUE : FALSE;
        if (lpErasePending) *lpErasePending = ws->erasePending ? TRUE : FALSE;
    }
    pthread_mutex_unlock(&g_GdiLock);
    return ws ? TRUE : FALSE;
}

static void mygdi_set_erase_pending(HWND hWnd, BOOL pending)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiWindowState* ws = mygdi_window_locked(hWnd, pending ? 1 : 0);
    if (ws) ws->erasePending = pending ? 1 : 0;
    pthread_mutex_unlock(&g_GdiLock);
}

BOOL MyGdiUpdateWindow(HWND hWnd)
{
    if (!mygdi_is_valid_window(hWnd)) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return FALSE; }
    BOOL dirty = FALSE;
    mygdi_peek_update_state(hWnd, &dirty, NULL);
    if (!dirty) return TRUE;
    mygdi_remove_pending_paint(hWnd);
    SendMessageA(hWnd, WM_PAINT, 0, 0);
    return TRUE;
}

static void mygdi_redraw_children(HWND hWnd, const RECT* rc, UINT flags)
{
    if (!(flags & RDW_ALLCHILDREN) || (flags & RDW_NOCHILDREN)) return;
    for (HWND child = GetWindow(hWnd, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
        if (flags & RDW_INVALIDATE) MyGdiInvalidateRect(child, rc, (flags & RDW_ERASE) != 0);
        if (flags & RDW_VALIDATE) MyGdiValidateRect(child, rc);
        if ((flags & (RDW_UPDATENOW|RDW_ERASENOW)) != 0) MyGdiUpdateWindow(child);
    }
}

BOOL MyGdiRedrawWindow(HWND hWnd, const RECT* lprcUpdate, HRGN hrgnUpdate, UINT flags)
{
    if (!mygdi_is_valid_window(hWnd)) { SetLastError(ERROR_INVALID_WINDOW_HANDLE); return FALSE; }

    if (flags == 0) flags = RDW_INVALIDATE;

    MyGdiRegionData updateRegion;
    MyGdiRegionData* pRegion = NULL;
    if (hrgnUpdate) {
        pthread_mutex_lock(&g_GdiLock);
        MyGdiRegionObj* rgn = mygdi_find_region_locked(hrgnUpdate);
        if (!rgn) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
        updateRegion = rgn->data;
        pthread_mutex_unlock(&g_GdiLock);
        pRegion = &updateRegion;
    }

    if (flags & RDW_VALIDATE) {
        if (pRegion) {
            if (!MyGdiValidateRgn(hWnd, hrgnUpdate)) return FALSE;
        } else {
            if (!MyGdiValidateRect(hWnd, lprcUpdate)) return FALSE;
        }
    }
    if (flags & RDW_NOERASE) {
        mygdi_set_erase_pending(hWnd, FALSE);
    }
    if (flags & (RDW_INVALIDATE|RDW_INTERNALPAINT)) {
        BOOL erase = (flags & RDW_ERASE) != 0 && (flags & RDW_NOERASE) == 0;
        if (pRegion) {
            if (!mygdi_mark_dirty_region(hWnd, pRegion, erase, (flags & RDW_INTERNALPAINT) != 0, 1)) return FALSE;
        } else {
            if (!mygdi_mark_dirty(hWnd, lprcUpdate, erase, (flags & RDW_INTERNALPAINT) != 0, 1)) return FALSE;
        }
    } else if ((flags & RDW_ERASE) && !(flags & RDW_NOERASE)) {
        BOOL dirty = FALSE;
        mygdi_peek_update_state(hWnd, &dirty, NULL);
        if (dirty) mygdi_set_erase_pending(hWnd, TRUE);
    }

    mygdi_redraw_children(hWnd, lprcUpdate, flags);

    if (flags & (RDW_UPDATENOW|RDW_ERASENOW)) {
        if (!MyGdiUpdateWindow(hWnd)) return FALSE;
    }
    return TRUE;
}

static void mygdi_clamp_surface_size(int* w, int* h)
{
    if (!w || !h) return;
    if (*w < 1) *w = 1;
    if (*h < 1) *h = 1;
    if (*w > 8192) *w = 8192;
    if (*h > 8192) *h = 8192;
}

static RECT mygdi_client_rect_for_hwnd(HWND hWnd)
{
    RECT rc = {0, 0, 640, 480};
    RECT client;
    if (hWnd && GetClientRect(hWnd, &client) && client.right > client.left && client.bottom > client.top) {
        rc.left = 0;
        rc.top = 0;
        rc.right = client.right - client.left;
        rc.bottom = client.bottom - client.top;
    }
    return rc;
}

static _GDI_SURFACE mygdi_window_surface_locked(MyGdiWindowState* ws, const RECT* clientRc)
{
    if (!ws) return 0;
    int w = 640, h = 480;
    if (clientRc && clientRc->right > clientRc->left && clientRc->bottom > clientRc->top) {
        w = (int)(clientRc->right - clientRc->left);
        h = (int)(clientRc->bottom - clientRc->top);
    }
    mygdi_clamp_surface_size(&w, &h);

    if (ws->surface && (ws->surfaceW != w || ws->surfaceH != h || !_GdiSurfaceRenderSurface(ws->surface))) {
        _GdiSurfaceDestroy(ws->surface);
        ws->surface = 0;
        ws->surfaceW = 0;
        ws->surfaceH = 0;
    }
    if (ws->surface) return ws->surface;

    ws->surface = _GdiSurfaceCreate(_GDI_SURFACE_WINDOW, w, h,
        _GDI_SURFACE_F_GPU_RESIDENT | _GDI_SURFACE_F_WINDOW_TARGET |
        _GDI_SURFACE_F_COMPOSITOR_LAYER | _GDI_SURFACE_F_CPU_SHADOW);
    ws->surfaceW = ws->surface ? w : 0;
    ws->surfaceH = ws->surface ? h : 0;
    return ws->surface;
}

HDC BeginPaint(HWND hWnd, LPPAINTSTRUCT lpPaint)
{
    if (!hWnd || !lpPaint) return 0;
    RECT clientRc = mygdi_client_rect_for_hwnd(hWnd);
    pthread_mutex_lock(&g_GdiLock);
    MyGdiWindowState* ws = mygdi_window_locked(hWnd, 1);
    RECT rc = clientRc;
    BOOL erase = FALSE;
    if (ws && (ws->dirty || ws->internalPaint)) rc = ws->dirtyRect;
    if (ws) {
        erase = ws->erasePending ? TRUE : FALSE;
        ws->dirty = 0;
        ws->paintPending = 0;
        ws->erasePending = 0;
        ws->internalPaint = 0;
        mygdi_region_clear(&ws->updateRegion);
        __atomic_add_fetch(&g_GdiDirtyResets, 1u, __ATOMIC_RELAXED);
    }

    MyGdiDCObj* dc = mygdi_alloc_dc_locked();
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); return 0; }
    dc->hwnd = hWnd;
    dc->paintDc = 1;
    dc->stretchMode = MYGDI_DEFAULT_STRETCH_MODE;
    dc->rcPaint = rc;
    dc->selectedBrush = 0;
    dc->targetSurface = mygdi_window_surface_locked(ws, &clientRc);
    mygdi_register_dc_locked(dc);
    if (dc->targetSurface) _GdiSurfaceBindDC(dc->handle, dc->targetSurface);
    mygdi_clear_commands_locked(hWnd);
    memset(lpPaint, 0, sizeof(*lpPaint));
    lpPaint->hdc = dc->handle;
    lpPaint->fErase = erase;
    lpPaint->rcPaint = rc;
    pthread_mutex_unlock(&g_GdiLock);
    mygdi_remove_pending_paint(hWnd);

    if (erase) {
        /* v157: BeginPaint owns the erase-pending transition.  A custom
           WM_ERASEBKGND handler may return TRUE to suppress default erase;
           otherwise DefWindowProcA applies the class background brush. */
        LRESULT erased = SendMessageA(hWnd, WM_ERASEBKGND, (WPARAM)lpPaint->hdc, 0);
        if (!erased) (void)DefWindowProcA(hWnd, WM_ERASEBKGND, (WPARAM)lpPaint->hdc, 0);
    }
    return lpPaint->hdc;
}

BOOL EndPaint(HWND hWnd, const PAINTSTRUCT* lpPaint)
{
    (void)hWnd;
    if (!lpPaint || !lpPaint->hdc) return FALSE;
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(lpPaint->hdc);
    if (dc) {
        mygdi_unselect_brush_locked(dc);
        if (dc->targetSurface) _GdiSurfacePresent(dc->targetSurface, &dc->rcPaint);
        mygdi_unselect_bitmap_locked(dc);
        mygdi_free_dc_locked(dc);
    }
    pthread_mutex_unlock(&g_GdiLock);
    return dc ? TRUE : FALSE;
}

HDC GetDC(HWND hWnd)
{
    if (!hWnd) return 0;
    RECT clientRc = mygdi_client_rect_for_hwnd(hWnd);
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_alloc_dc_locked();
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); return 0; }
    dc->hwnd = hWnd;
    dc->paintDc = 0;
    dc->stretchMode = MYGDI_DEFAULT_STRETCH_MODE;
    dc->rcPaint = clientRc;
    MyGdiWindowState* ws2 = mygdi_window_locked(hWnd, 1);
    dc->targetSurface = mygdi_window_surface_locked(ws2, &clientRc);
    mygdi_register_dc_locked(dc);
    if (dc->targetSurface) _GdiSurfaceBindDC(dc->handle, dc->targetSurface);
    pthread_mutex_unlock(&g_GdiLock);
    return dc->handle;
}

int ReleaseDC(HWND hWnd, HDC hDC)
{
    (void)hWnd;
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hDC);
    if (dc && dc->memoryDc) {
        pthread_mutex_unlock(&g_GdiLock);
        SetLastError(ERROR_INVALID_HANDLE);
        return 0;
    }
    if (dc) {
        mygdi_unselect_brush_locked(dc);
        if (dc->targetSurface) _GdiSurfacePresent(dc->targetSurface, &dc->rcPaint);
        mygdi_unselect_bitmap_locked(dc);
        mygdi_free_dc_locked(dc);
    }
    pthread_mutex_unlock(&g_GdiLock);
    return dc ? 1 : 0;
}

HDC CreateCompatibleDC(HDC hdc)
{
    if (hdc) {
        pthread_mutex_lock(&g_GdiLock);
        MyGdiDCObj* src = mygdi_find_dc_locked(hdc);
        int valid = src != NULL;
        pthread_mutex_unlock(&g_GdiLock);
        if (!valid) { SetLastError(ERROR_INVALID_HANDLE); return 0; }
    }

    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_alloc_dc_locked();
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); return 0; }
    MyGdiBitmapObj* def = mygdi_alloc_bitmap_locked(1, 1, 32, NULL, 1);
    if (!def) { mygdi_free_dc_locked(dc); pthread_mutex_unlock(&g_GdiLock); return 0; }
    def->selectedCount = 1;
    mygdi_update_bitmap_object_locked(def);
    dc->memoryDc = 1;
    dc->stretchMode = MYGDI_DEFAULT_STRETCH_MODE;
    dc->selectedBitmap = def->handle;
    dc->defaultBitmap = def->handle;
    dc->rcPaint.left = 0; dc->rcPaint.top = 0; dc->rcPaint.right = 1; dc->rcPaint.bottom = 1;
    dc->targetSurface = mygdi_bitmap_surface_locked(def);
    mygdi_register_dc_locked(dc);
    if (dc->targetSurface) _GdiSurfaceBindDC(dc->handle, dc->targetSurface);
    HDC out = dc->handle;
    pthread_mutex_unlock(&g_GdiLock);
    return out;
}

BOOL DeleteDC(HDC hdc)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc || !dc->memoryDc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    HBITMAP defHandle = dc->defaultBitmap;
    mygdi_unselect_brush_locked(dc);
    mygdi_unselect_bitmap_locked(dc);
    mygdi_free_dc_locked(dc);
    MyGdiBitmapObj* def = mygdi_find_bitmap_locked(defHandle);
    if (def && def->internalDefault && def->selectedCount == 0) mygdi_free_bitmap_locked(def);
    pthread_mutex_unlock(&g_GdiLock);
    return TRUE;
}

static void mygdi_dc_visible_region_locked(MyGdiDCObj* dc, MyGdiRegionData* out)
{
    mygdi_region_clear(out);
    if (!dc || !out) return;
    if (dc->hasClip) { *out = dc->clip; return; }
    RECT rc = dc->rcPaint;
    if (dc->memoryDc) {
        MyGdiBitmapObj* bmp = mygdi_selected_bitmap_locked(dc);
        if (bmp) { rc.left = 0; rc.top = 0; rc.right = bmp->width; rc.bottom = bmp->height; }
    }
    mygdi_region_from_rect(out, &rc);
}

static int mygdi_dc_clip_rects_locked(MyGdiDCObj* dc, const RECT* in, RECT* outRects, int maxRects)
{
    if (!dc || !in || !outRects || maxRects <= 0) return 0;
    MyGdiRegionData base, input, clipped;
    mygdi_dc_visible_region_locked(dc, &base);
    mygdi_region_from_rect(&input, in);
    int kind = mygdi_region_combine_data(&clipped, &base, &input, RGN_AND);
    if (kind == ERROR || clipped.count <= 0) return 0;
    int n = clipped.count < maxRects ? clipped.count : maxRects;
    for (int i = 0; i < n; ++i) outRects[i] = clipped.rects[i];
    return n;
}

static int mygdi_valid_stretch_mode(int mode)
{
    return mode == BLACKONWHITE || mode == WHITEONBLACK || mode == COLORONCOLOR || mode == HALFTONE;
}

static int mygdi_abs_i(int v)
{
    return v < 0 ? -v : v;
}

static int mygdi_sgn_i(int v)
{
    return v < 0 ? -1 : 1;
}

static int mygdi_dc_allows_point_locked(MyGdiDCObj* dc, int x, int y)
{
    if (!dc) return 0;
    if (dc->hasClip) return mygdi_region_contains_point(&dc->clip, x, y);
    if (dc->memoryDc) {
        MyGdiBitmapObj* bmp = mygdi_selected_bitmap_locked(dc);
        return bmp && x >= 0 && y >= 0 && x < bmp->width && y < bmp->height;
    }
    return 1;
}

static int mygdi_map_stretch_axis(int dstIndex, int dstLen, int srcBase, int srcLen, int mirror)
{
    if (dstLen <= 0 || srcLen <= 0) return srcBase;
    int rel = (dstIndex * srcLen) / dstLen;
    if (rel < 0) rel = 0;
    if (rel >= srcLen) rel = srcLen - 1;
    return mirror ? (srcBase + srcLen - 1 - rel) : (srcBase + rel);
}

HRGN CreateRectRgn(int x1, int y1, int x2, int y2)
{
    RECT rc = { x1, y1, x2, y2 };
    MyGdiRegionData d;
    mygdi_region_from_rect(&d, &rc);
    pthread_mutex_lock(&g_GdiLock);
    MyGdiRegionObj* r = mygdi_alloc_region_locked(&d);
    HRGN h = r ? r->handle : 0;
    pthread_mutex_unlock(&g_GdiLock);
    return h;
}

HRGN CreateRectRgnIndirect(const RECT* lprc)
{
    if (!lprc) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    return CreateRectRgn((int)lprc->left, (int)lprc->top, (int)lprc->right, (int)lprc->bottom);
}

static RECT mygdi_bounds_from_points(const POINT* pts, int count)
{
    RECT rc = {0,0,0,0};
    if (!pts || count <= 0) return rc;
    rc.left = rc.right = pts[0].x;
    rc.top = rc.bottom = pts[0].y;
    for (int i = 1; i < count; ++i) {
        if (pts[i].x < rc.left) rc.left = pts[i].x;
        if (pts[i].x > rc.right) rc.right = pts[i].x;
        if (pts[i].y < rc.top) rc.top = pts[i].y;
        if (pts[i].y > rc.bottom) rc.bottom = pts[i].y;
    }
    if (rc.right <= rc.left) rc.right = rc.left + 1;
    if (rc.bottom <= rc.top) rc.bottom = rc.top + 1;
    return rc;
}

static RECT mygdi_xform_rect_bounds(const XFORM* xf, const RECT* in)
{
    if (!in) return (RECT){0,0,0,0};
    if (!xf) return *in;
    POINT pts[4] = {{in->left,in->top},{in->right,in->top},{in->right,in->bottom},{in->left,in->bottom}};
    for (int i = 0; i < 4; ++i) {
        float x = (float)pts[i].x, y = (float)pts[i].y;
        pts[i].x = (LONG)(x * xf->eM11 + y * xf->eM21 + xf->eDx + 0.5f);
        pts[i].y = (LONG)(x * xf->eM12 + y * xf->eM22 + xf->eDy + 0.5f);
    }
    return mygdi_bounds_from_points(pts, 4);
}

HRGN CreatePolygonRgn(const POINT* pptl, int cPoint, int iMode)
{
    if (!pptl || cPoint < 2 || (iMode != ALTERNATE && iMode != WINDING)) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    RECT rc = mygdi_bounds_from_points(pptl, cPoint);
    return CreateRectRgnIndirect(&rc);
}

DWORD GetRegionData(HRGN hrgn, DWORD dwCount, LPRGNDATA lpRgnData)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiRegionObj* r = mygdi_find_region_locked(hrgn);
    if (!r) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return 0; }
    MyGdiRegionData data = r->data;
    RECT bounds = {0,0,0,0};
    int kind = mygdi_region_bounds(&data, &bounds);
    DWORD nrect = (kind == NULLREGION || data.count < 0) ? 0u : (DWORD)data.count;
    DWORD need = (DWORD)(sizeof(RGNDATAHEADER) + nrect * sizeof(RECT));
    if (!lpRgnData || dwCount == 0) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_SUCCESS); return need; }
    if (dwCount < need) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INSUFFICIENT_BUFFER); return 0; }
    memset(lpRgnData, 0, dwCount);
    lpRgnData->rdh.dwSize = sizeof(RGNDATAHEADER);
    lpRgnData->rdh.iType = RDH_RECTANGLES;
    lpRgnData->rdh.nCount = nrect;
    lpRgnData->rdh.nRgnSize = nrect * sizeof(RECT);
    lpRgnData->rdh.rcBound = bounds;
    if (nrect) memcpy(lpRgnData->Buffer, data.rects, nrect * sizeof(RECT));
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return need;
}

HRGN ExtCreateRegion(const XFORM* lpx, DWORD nCount, const RGNDATA* lpData)
{
    if (!lpData || nCount < sizeof(RGNDATAHEADER) || lpData->rdh.dwSize != sizeof(RGNDATAHEADER) || lpData->rdh.iType != RDH_RECTANGLES) {
        SetLastError(ERROR_INVALID_PARAMETER); return 0;
    }
    DWORD need = (DWORD)(sizeof(RGNDATAHEADER) + lpData->rdh.nCount * sizeof(RECT));
    if (nCount < need || lpData->rdh.nCount > MYGDI_REGION_MAX_RECTS) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return 0; }
    MyGdiRegionData d;
    memset(&d, 0, sizeof(d));
    d.count = (int)lpData->rdh.nCount;
    const RECT* rects = (const RECT*)lpData->Buffer;
    for (DWORD i = 0; i < lpData->rdh.nCount; ++i) d.rects[i] = mygdi_xform_rect_bounds(lpx, &rects[i]);
    mygdi_region_canonicalize(&d);
    pthread_mutex_lock(&g_GdiLock);
    MyGdiRegionObj* r = mygdi_alloc_region_locked(&d);
    HRGN h = r ? r->handle : 0;
    pthread_mutex_unlock(&g_GdiLock);
    if (!h) SetLastError(ERROR_NOT_ENOUGH_MEMORY); else SetLastError(ERROR_SUCCESS);
    return h;
}

BOOL FillRgn(HDC hdc, HRGN hrgn, HBRUSH hbr)
{
    RECT rc;
    if (GetRgnBox(hrgn, &rc) == ERROR) return FALSE;
    return FillRect(hdc, &rc, hbr);
}
BOOL PaintRgn(HDC hdc, HRGN hrgn)
{
    return FillRgn(hdc, hrgn, (HBRUSH)GetStockObject(BLACK_BRUSH));
}
BOOL InvertRgn(HDC hdc, HRGN hrgn)
{
    return FillRgn(hdc, hrgn, (HBRUSH)GetStockObject(WHITE_BRUSH));
}
BOOL FrameRgn(HDC hdc, HRGN hrgn, HBRUSH hbr, int w, int h)
{
    RECT rc;
    if (GetRgnBox(hrgn, &rc) == ERROR) return FALSE;
    if (w <= 0) w = 1;
    if (h <= 0) h = 1;
    RECT top = {rc.left, rc.top, rc.right, rc.top + h};
    RECT bottom = {rc.left, rc.bottom - h, rc.right, rc.bottom};
    RECT left = {rc.left, rc.top, rc.left + w, rc.bottom};
    RECT right = {rc.right - w, rc.top, rc.right, rc.bottom};
    return FillRect(hdc, &top, hbr) && FillRect(hdc, &bottom, hbr) && FillRect(hdc, &left, hbr) && FillRect(hdc, &right, hbr);
}

BOOL SetRectRgn(HRGN hrgn, int left, int top, int right, int bottom)
{
    RECT rc = { left, top, right, bottom };
    MyGdiRegionData d;
    mygdi_region_from_rect(&d, &rc);
    pthread_mutex_lock(&g_GdiLock);
    MyGdiRegionObj* r = mygdi_find_region_locked(hrgn);
    if (!r) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    r->data = d;
    mygdi_update_region_object_locked(r);
    pthread_mutex_unlock(&g_GdiLock);
    return TRUE;
}

int OffsetRgn(HRGN hrgn, int x, int y)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiRegionObj* r = mygdi_find_region_locked(hrgn);
    if (!r) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return ERROR; }
    for (int i = 0; i < r->data.count; ++i) {
        r->data.rects[i].left += x;
        r->data.rects[i].right += x;
        r->data.rects[i].top += y;
        r->data.rects[i].bottom += y;
    }
    int kind = mygdi_region_type(&r->data);
    mygdi_update_region_object_locked(r);
    pthread_mutex_unlock(&g_GdiLock);
    return kind;
}

int GetRgnBox(HRGN hrgn, LPRECT lprc)
{
    if (!lprc) { SetLastError(ERROR_INVALID_PARAMETER); return ERROR; }
    pthread_mutex_lock(&g_GdiLock);
    MyGdiRegionObj* r = mygdi_find_region_locked(hrgn);
    if (!r) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return ERROR; }
    int kind = mygdi_region_bounds(&r->data, lprc);
    pthread_mutex_unlock(&g_GdiLock);
    return kind;
}

int CombineRgn(HRGN hrgnDst, HRGN hrgnSrc1, HRGN hrgnSrc2, int iMode)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiRegionObj* dst = mygdi_find_region_locked(hrgnDst);
    MyGdiRegionObj* src1 = mygdi_find_region_locked(hrgnSrc1);
    MyGdiRegionObj* src2 = (iMode == RGN_COPY) ? NULL : mygdi_find_region_locked(hrgnSrc2);
    if (!dst || !src1 || (iMode != RGN_COPY && !src2)) {
        pthread_mutex_unlock(&g_GdiLock);
        SetLastError(ERROR_INVALID_HANDLE);
        return ERROR;
    }
    MyGdiRegionData a = src1->data;
    MyGdiRegionData b;
    if (src2) b = src2->data;
    MyGdiRegionData out;
    int kind = mygdi_region_combine_data(&out, &a, src2 ? &b : NULL, iMode);
    if (kind != ERROR) {
        dst->data = out;
        mygdi_update_region_object_locked(dst);
    } else {
        SetLastError(ERROR_INVALID_PARAMETER);
    }
    pthread_mutex_unlock(&g_GdiLock);
    return kind;
}

BOOL EqualRgn(HRGN hrgn1, HRGN hrgn2)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiRegionObj* a = mygdi_find_region_locked(hrgn1);
    MyGdiRegionObj* b = mygdi_find_region_locked(hrgn2);
    if (!a || !b) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    MyGdiRegionData da = a->data, db = b->data;
    mygdi_region_canonicalize(&da);
    mygdi_region_canonicalize(&db);
    BOOL eq = (da.count == db.count) ? TRUE : FALSE;
    for (int i = 0; eq && i < da.count; ++i) if (!mygdi_rects_equal(&da.rects[i], &db.rects[i])) eq = FALSE;
    pthread_mutex_unlock(&g_GdiLock);
    return eq;
}

BOOL PtInRegion(HRGN hrgn, int x, int y)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiRegionObj* r = mygdi_find_region_locked(hrgn);
    if (!r) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    BOOL hit = mygdi_region_contains_point(&r->data, x, y) ? TRUE : FALSE;
    pthread_mutex_unlock(&g_GdiLock);
    return hit;
}

BOOL RectInRegion(HRGN hrgn, const RECT* lprc)
{
    if (!lprc) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    pthread_mutex_lock(&g_GdiLock);
    MyGdiRegionObj* r = mygdi_find_region_locked(hrgn);
    if (!r) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    BOOL hit = mygdi_region_rect_intersects(&r->data, lprc) ? TRUE : FALSE;
    pthread_mutex_unlock(&g_GdiLock);
    return hit;
}

static RECT mygdi_map_rect_for_visibility(HDC hdc, const RECT* rc)
{
    RECT out = rc ? *rc : (RECT){0,0,0,0};
    if (!rc) return out;
    POINT pts[4] = {
        { rc->left, rc->top },
        { rc->right, rc->top },
        { rc->right, rc->bottom },
        { rc->left, rc->bottom }
    };
    if (!LPtoDP(hdc, pts, 4)) return out;
    out.left = out.right = pts[0].x;
    out.top = out.bottom = pts[0].y;
    for (int i = 1; i < 4; ++i) {
        if (pts[i].x < out.left) out.left = pts[i].x;
        if (pts[i].x > out.right) out.right = pts[i].x;
        if (pts[i].y < out.top) out.top = pts[i].y;
        if (pts[i].y > out.bottom) out.bottom = pts[i].y;
    }
    if (out.right <= out.left) out.right = out.left + 1;
    if (out.bottom <= out.top) out.bottom = out.top + 1;
    return out;
}

BOOL PtVisible(HDC hdc, int x, int y)
{
    POINT p = { x, y };
    (void)LPtoDP(hdc, &p, 1);
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    MyGdiRegionData vis;
    mygdi_dc_visible_region_locked(dc, &vis);
    BOOL hit = mygdi_region_contains_point(&vis, (int)p.x, (int)p.y) ? TRUE : FALSE;
    pthread_mutex_unlock(&g_GdiLock);
    return hit;
}

BOOL RectVisible(HDC hdc, const RECT* lprc)
{
    if (!lprc) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    RECT dr = mygdi_map_rect_for_visibility(hdc, lprc);
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    MyGdiRegionData vis;
    mygdi_dc_visible_region_locked(dc, &vis);
    BOOL hit = mygdi_region_rect_intersects(&vis, &dr) ? TRUE : FALSE;
    pthread_mutex_unlock(&g_GdiLock);
    return hit;
}

int SelectClipRgn(HDC hdc, HRGN hrgn)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return ERROR; }
    if (!hrgn) {
        dc->hasClip = 0;
        mygdi_region_clear(&dc->clip);
        MyGdiRegionData vis;
        mygdi_dc_visible_region_locked(dc, &vis);
        int kind = mygdi_region_type(&vis);
        pthread_mutex_unlock(&g_GdiLock);
        return kind;
    }
    MyGdiRegionObj* r = mygdi_find_region_locked(hrgn);
    if (!r) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return ERROR; }
    dc->clip = r->data;
    dc->hasClip = 1;
    int kind = mygdi_region_type(&dc->clip);
    pthread_mutex_unlock(&g_GdiLock);
    return kind;
}

int ExtSelectClipRgn(HDC hdc, HRGN hrgn, int iMode)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return ERROR; }
    if (!hrgn) {
        if (iMode != RGN_COPY) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_PARAMETER); return ERROR; }
        dc->hasClip = 0; mygdi_region_clear(&dc->clip);
        MyGdiRegionData vis; mygdi_dc_visible_region_locked(dc, &vis);
        int kind = mygdi_region_type(&vis);
        pthread_mutex_unlock(&g_GdiLock);
        return kind;
    }
    MyGdiRegionObj* r = mygdi_find_region_locked(hrgn);
    if (!r) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return ERROR; }
    MyGdiRegionData cur, out;
    mygdi_dc_visible_region_locked(dc, &cur);
    int kind = (iMode == RGN_COPY) ? mygdi_region_combine_data(&out, &r->data, NULL, RGN_COPY)
                                   : mygdi_region_combine_data(&out, &cur, &r->data, iMode);
    if (kind == ERROR) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_PARAMETER); return ERROR; }
    dc->clip = out; dc->hasClip = 1;
    pthread_mutex_unlock(&g_GdiLock);
    return kind;
}

int GetClipRgn(HDC hdc, HRGN hrgn)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    MyGdiRegionObj* dst = mygdi_find_region_locked(hrgn);
    if (!dc || !dst) { pthread_mutex_unlock(&g_GdiLock); SetLastError(!dc ? ERROR_INVALID_HANDLE : ERROR_INVALID_HANDLE); return -1; }
    if (!dc->hasClip) { pthread_mutex_unlock(&g_GdiLock); return 0; }
    dst->data = dc->clip;
    mygdi_update_region_object_locked(dst);
    pthread_mutex_unlock(&g_GdiLock);
    return 1;
}

int GetRandomRgn(HDC hdc, HRGN hrgn, INT iNum)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    MyGdiRegionObj* dst = mygdi_find_region_locked(hrgn);
    if (!dc || !dst) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return -1; }
    if (iNum != SYSRGN) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_PARAMETER); return -1; }
    MyGdiRegionData vis; mygdi_dc_visible_region_locked(dc, &vis);
    dst->data = vis;
    mygdi_update_region_object_locked(dst);
    pthread_mutex_unlock(&g_GdiLock);
    return 1;
}

int GetMetaRgn(HDC hdc, HRGN hrgn)
{
    return GetRandomRgn(hdc, hrgn, SYSRGN);
}

int SetMetaRgn(HDC hdc)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return ERROR; }
    MyGdiRegionData vis; mygdi_dc_visible_region_locked(dc, &vis);
    int kind = mygdi_region_type(&vis);
    pthread_mutex_unlock(&g_GdiLock);
    return kind;
}

int OffsetClipRgn(HDC hdc, int x, int y)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return ERROR; }
    if (!dc->hasClip) { pthread_mutex_unlock(&g_GdiLock); return SIMPLEREGION; }
    for (int i = 0; i < dc->clip.count; ++i) {
        dc->clip.rects[i].left += x; dc->clip.rects[i].right += x;
        dc->clip.rects[i].top += y; dc->clip.rects[i].bottom += y;
    }
    mygdi_region_canonicalize(&dc->clip);
    int kind = mygdi_region_type(&dc->clip);
    pthread_mutex_unlock(&g_GdiLock);
    return kind;
}

int GetClipBox(HDC hdc, LPRECT lprc)
{
    if (!lprc) { SetLastError(ERROR_INVALID_PARAMETER); return ERROR; }
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return ERROR; }
    MyGdiRegionData vis;
    mygdi_dc_visible_region_locked(dc, &vis);
    int kind = mygdi_region_bounds(&vis, lprc);
    pthread_mutex_unlock(&g_GdiLock);
    return kind;
}

UINT GetBoundsRect(HDC hdc, LPRECT lprcBounds, UINT flags)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return 0; }
    if (lprcBounds) *lprcBounds = dc->boundsSet ? dc->bounds : (RECT){0,0,0,0};
    UINT ret = dc->boundsSet ? DCB_DIRTY : 0u;
    if (flags & DCB_RESET) { dc->boundsSet = 0; dc->bounds = (RECT){0,0,0,0}; }
    pthread_mutex_unlock(&g_GdiLock);
    return ret;
}

UINT SetBoundsRect(HDC hdc, const RECT* lprcBounds, UINT flags)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return 0; }
    if (flags & DCB_RESET) { dc->boundsSet = 0; dc->bounds = (RECT){0,0,0,0}; }
    if (lprcBounds) {
        if ((flags & DCB_ACCUMULATE) && dc->boundsSet) {
            RECT u = dc->bounds;
            if (lprcBounds->left < u.left) u.left = lprcBounds->left;
            if (lprcBounds->top < u.top) u.top = lprcBounds->top;
            if (lprcBounds->right > u.right) u.right = lprcBounds->right;
            if (lprcBounds->bottom > u.bottom) u.bottom = lprcBounds->bottom;
            dc->bounds = u;
        } else dc->bounds = *lprcBounds;
        dc->boundsSet = 1;
    }
    UINT ret = dc->boundsSet ? DCB_DIRTY : 0u;
    pthread_mutex_unlock(&g_GdiLock);
    return ret;
}

int IntersectClipRect(HDC hdc, int left, int top, int right, int bottom)
{
    RECT logical = { left, top, right, bottom };
    RECT rc = mygdi_public_lp_to_dp_rect(hdc, &logical);
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return ERROR; }
    MyGdiRegionData cur, rectRgn, out;
    mygdi_dc_visible_region_locked(dc, &cur);
    mygdi_region_from_rect(&rectRgn, &rc);
    int kind = mygdi_region_combine_data(&out, &cur, &rectRgn, RGN_AND);
    if (kind == ERROR) { pthread_mutex_unlock(&g_GdiLock); return ERROR; }
    dc->clip = out;
    dc->hasClip = 1;
    pthread_mutex_unlock(&g_GdiLock);
    return kind;
}

int ExcludeClipRect(HDC hdc, int left, int top, int right, int bottom)
{
    RECT logical = { left, top, right, bottom };
    RECT rc = mygdi_public_lp_to_dp_rect(hdc, &logical);
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return ERROR; }
    MyGdiRegionData cur, rectRgn, out;
    mygdi_dc_visible_region_locked(dc, &cur);
    mygdi_region_from_rect(&rectRgn, &rc);
    int kind = mygdi_region_combine_data(&out, &cur, &rectRgn, RGN_DIFF);
    if (kind == ERROR) { pthread_mutex_unlock(&g_GdiLock); return ERROR; }
    dc->clip = out;
    dc->hasClip = 1;
    pthread_mutex_unlock(&g_GdiLock);
    return kind;
}

HBRUSH CreateSolidBrush(COLORREF color)
{
    pthread_mutex_lock(&g_GdiLock);
    int i = mygdi_pop_free_locked(g_GdiBrushFree, &g_GdiBrushFreeTop);
    if (i < 0) { pthread_mutex_unlock(&g_GdiLock); return 0; }
    memset(&g_GdiBrushes[i], 0, sizeof(g_GdiBrushes[i]));
    g_GdiBrushes[i].valid = 1;
    g_GdiBrushes[i].handle = _ObjectMakeSlotHandle(_OBJECT_TYPE_BRUSH, (DWORD)i);
    if (!g_GdiBrushes[i].handle) g_GdiBrushes[i].handle = g_NextBrushHandle++;
    g_GdiBrushes[i].color = color;
    g_GdiBrushes[i].ownerPid = GetCurrentProcessId();
    g_GdiBrushes[i].selectedCount = 0;
    HBRUSH h = g_GdiBrushes[i].handle;
    char name[96];
    snprintf(name, sizeof(name), "GDI\\BRUSH rgb=%02x%02x%02x", (unsigned)GetRValue(color), (unsigned)GetGValue(color), (unsigned)GetBValue(color));
    mygdi_hash_insert_brush_locked(i);
    _ObjectRegister(h, _OBJECT_TYPE_BRUSH, g_GdiBrushes[i].ownerPid, _OBJECT_ACCESS_READ|_OBJECT_ACCESS_WRITE, color, name);
    pthread_mutex_unlock(&g_GdiLock);
    return h;
}

HBITMAP CreateCompatibleBitmap(HDC hdc, int cx, int cy)
{
    if (cx <= 0 || cy <= 0) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    if (hdc) {
        pthread_mutex_lock(&g_GdiLock);
        int valid = mygdi_find_dc_locked(hdc) != NULL;
        pthread_mutex_unlock(&g_GdiLock);
        if (!valid) { SetLastError(ERROR_INVALID_HANDLE); return 0; }
    }
    pthread_mutex_lock(&g_GdiLock);
    MyGdiBitmapObj* bmp = mygdi_alloc_bitmap_locked(cx, cy, 32, NULL, 0);
    HBITMAP h = bmp ? bmp->handle : 0;
    pthread_mutex_unlock(&g_GdiLock);
    return h;
}

HBITMAP CreateBitmap(int nWidth, int nHeight, UINT nPlanes, UINT nBitCount, const void* lpBits)
{
    if (nWidth <= 0 || nHeight <= 0 || nPlanes == 0 || nBitCount == 0) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    pthread_mutex_lock(&g_GdiLock);
    UINT bpp = nPlanes * nBitCount;
    MyGdiBitmapObj* bmp = mygdi_alloc_bitmap_locked(nWidth, nHeight, (int)bpp, lpBits, 0);
    HBITMAP h = bmp ? bmp->handle : 0;
    pthread_mutex_unlock(&g_GdiLock);
    return h;
}

HBITMAP CreateDIBSection(HDC hdc, const BITMAPINFO* pbmi, UINT iUsage, void** ppvBits, HANDLE hSection, DWORD dwOffset)
{
    if (!pbmi || !ppvBits) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    *ppvBits = NULL;

    if (hdc) {
        pthread_mutex_lock(&g_GdiLock);
        int validDc = mygdi_find_dc_locked(hdc) != NULL;
        pthread_mutex_unlock(&g_GdiLock);
        if (!validDc) { SetLastError(ERROR_INVALID_HANDLE); return 0; }
    }

    const BITMAPINFOHEADER* bih = &pbmi->bmiHeader;
    if (bih->biSize != sizeof(BITMAPINFOHEADER) || bih->biWidth <= 0 || bih->biHeight == 0 ||
        bih->biPlanes != 1 || bih->biCompression != BI_RGB || iUsage != DIB_RGB_COLORS ||
        hSection != 0 || dwOffset != 0) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    int bpp = (int)bih->biBitCount;
    if (bpp != 32 && bpp != 8) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }

    LONG signedHeight = bih->biHeight;
    int topDown = signedHeight < 0;
    int height = topDown ? (int)(-signedHeight) : (int)signedHeight;
    int width = (int)bih->biWidth;
    if (height <= 0 || width <= 0 || width > 8192 || height > 8192) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }

    pthread_mutex_lock(&g_GdiLock);
    MyGdiBitmapObj* bmp = mygdi_alloc_bitmap_locked(width, height, 32, NULL, 0);
    if (!bmp) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_NOT_ENOUGH_MEMORY); return 0; }
    bmp->dibSection = 1;
    bmp->dibTopDown = topDown ? 1 : 0;
    bmp->dibSectionHandle = 0;
    bmp->dibOffset = 0;
    bmp->dibHeader = *bih;

    if (bpp == 8) {
        int stride = mygdi_dib_stride_bpp(width, 8);
        bmp->dibRawBits = (BYTE*)calloc((size_t)stride * (size_t)height, 1u);
        if (!bmp->dibRawBits) {
            mygdi_free_bitmap_locked(bmp);
            pthread_mutex_unlock(&g_GdiLock);
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return 0;
        }
        bmp->dibRawBpp = 8;
        bmp->dibRawStride = stride;
        bmp->bpp = 8;
        bmp->widthBytes = stride;
        bmp->dibColorCount = bih->biClrUsed ? (UINT)bih->biClrUsed : 256u;
        if (bmp->dibColorCount > 256u) bmp->dibColorCount = 256u;
        for (UINT i = 0; i < bmp->dibColorCount; ++i) bmp->dibColorTable[i] = pbmi->bmiColors[i];
        for (UINT i = bmp->dibColorCount; i < 256u; ++i) {
            bmp->dibColorTable[i].rgbBlue = (BYTE)i;
            bmp->dibColorTable[i].rgbGreen = (BYTE)i;
            bmp->dibColorTable[i].rgbRed = (BYTE)i;
            bmp->dibColorTable[i].rgbReserved = 0;
        }
        bmp->dibHeader.biBitCount = 8;
        bmp->dibHeader.biClrUsed = bmp->dibColorCount;
        bmp->dibHeader.biSizeImage = (DWORD)(stride * height);
        *ppvBits = bmp->dibRawBits;
    } else {
        int stride = mygdi_dib_stride_32(width);
        bmp->dibRawBits = (BYTE*)calloc((size_t)stride * (size_t)height, 1u);
        if (!bmp->dibRawBits) {
            mygdi_free_bitmap_locked(bmp);
            pthread_mutex_unlock(&g_GdiLock);
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return 0;
        }
        bmp->dibRawBpp = 32;
        bmp->dibRawStride = stride;
        bmp->bpp = 32;
        bmp->widthBytes = width * 4;
        bmp->dibHeader.biBitCount = 32;
        bmp->dibHeader.biSizeImage = (DWORD)(bmp->widthBytes * bmp->height);
        *ppvBits = bmp->dibRawBits;
    }

    mygdi_update_bitmap_object_locked(bmp);
    char name[96];
    snprintf(name, sizeof(name), "GDI\\DIBSECTION %dx%d %dbpp %s", width, height, bpp, topDown ? "top-down" : "bottom-up");
    _ObjectSetInfo(bmp->handle, _OBJECT_FLAG_GDI_DIBSECTION, (DWORD)(bmp->widthBytes * bmp->height), name);
    HBITMAP h = bmp->handle;
    pthread_mutex_unlock(&g_GdiLock);
    return h;
}


HPALETTE CreatePalette(const LOGPALETTE* lplgpl)
{
    if (!lplgpl || lplgpl->palNumEntries == 0u || lplgpl->palNumEntries > 256u) { SetLastError(ERROR_INVALID_PARAMETER); return (HPALETTE)0; }
    pthread_mutex_lock(&g_GdiLock);
    MyGdiPaletteObj* p = mygdi_alloc_palette_locked(lplgpl->palNumEntries, lplgpl->palPalEntry);
    HPALETTE h = p ? p->handle : (HPALETTE)0;
    pthread_mutex_unlock(&g_GdiLock);
    if (!h) SetLastError(ERROR_NOT_ENOUGH_MEMORY); else SetLastError(ERROR_SUCCESS);
    return h;
}

UINT GetPaletteEntries(HPALETTE hpal, UINT iStart, UINT cEntries, PALETTEENTRY* ppe)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiPaletteObj* p = mygdi_find_palette_locked(hpal);
    if (!p || iStart >= p->count) { pthread_mutex_unlock(&g_GdiLock); return 0; }
    UINT n = cEntries; if (iStart + n > p->count) n = p->count - iStart;
    if (ppe && n) memcpy(ppe, &p->entries[iStart], (size_t)n * sizeof(PALETTEENTRY));
    pthread_mutex_unlock(&g_GdiLock);
    return n;
}

UINT SetPaletteEntries(HPALETTE hpal, UINT iStart, UINT cEntries, const PALETTEENTRY* ppe)
{
    if (!ppe || iStart >= 256u) return 0;
    pthread_mutex_lock(&g_GdiLock);
    MyGdiPaletteObj* p = mygdi_find_palette_locked(hpal);
    if (!p) { pthread_mutex_unlock(&g_GdiLock); return 0; }
    UINT n = cEntries; if (iStart + n > 256u) n = 256u - iStart;
    if (iStart + n > p->count) p->count = iStart + n;
    memcpy(&p->entries[iStart], ppe, (size_t)n * sizeof(PALETTEENTRY));
    pthread_mutex_unlock(&g_GdiLock);
    return n;
}

UINT AnimatePalette(HPALETTE hpal, UINT iStart, UINT cEntries, const PALETTEENTRY* ppe)
{
    return SetPaletteEntries(hpal, iStart, cEntries, ppe);
}

BOOL ResizePalette(HPALETTE hpal, UINT nEntries)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiPaletteObj* p = mygdi_find_palette_locked(hpal);
    if (!p || nEntries == 0u || nEntries > 256u) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (nEntries > p->count) memset(&p->entries[p->count], 0, (size_t)(nEntries - p->count) * sizeof(PALETTEENTRY));
    p->count = nEntries;
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

HPALETTE SelectPalette(HDC hdc, HPALETTE hpal, BOOL bForceBkgd)
{
    (void)bForceBkgd;
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    MyGdiPaletteObj* p = hpal ? mygdi_find_palette_locked(hpal) : NULL;
    if (!dc || (hpal && !p)) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return (HPALETTE)0; }
    HPALETTE old = dc->selectedPalette;
    if (old) { MyGdiPaletteObj* oldp = mygdi_find_palette_locked(old); if (oldp && oldp->selectedCount) oldp->selectedCount--; }
    dc->selectedPalette = hpal;
    if (p) p->selectedCount++;
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return old;
}

UINT RealizePalette(HDC hdc)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    MyGdiPaletteObj* p = dc ? mygdi_find_palette_locked(dc->selectedPalette) : NULL;
    UINT n = p ? p->count : 0u;
    pthread_mutex_unlock(&g_GdiLock);
    return n;
}

UINT GetSystemPaletteEntries(HDC hdc, UINT iStart, UINT cEntries, PALETTEENTRY* ppe)
{
    (void)hdc;
    if (iStart >= 256u) return 0;
    UINT n = cEntries; if (iStart + n > 256u) n = 256u - iStart;
    if (ppe) for (UINT i = 0; i < n; ++i) { UINT v = iStart + i; ppe[i].peRed=(BYTE)v; ppe[i].peGreen=(BYTE)v; ppe[i].peBlue=(BYTE)v; ppe[i].peFlags=0; }
    return n;
}

UINT GetNearestPaletteIndex(HPALETTE hpal, COLORREF crColor)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiPaletteObj* p = mygdi_find_palette_locked(hpal);
    if (!p || !p->count) { pthread_mutex_unlock(&g_GdiLock); return 0xffffffffu; }
    UINT best = 0; DWORD bestD = 0xffffffffu;
    for (UINT i = 0; i < p->count; ++i) { DWORD d = mygdi_palette_distance_sq(&p->entries[i], crColor); if (d < bestD) { bestD = d; best = i; } }
    pthread_mutex_unlock(&g_GdiLock);
    return best;
}

COLORREF GetNearestColor(HDC hdc, COLORREF crColor)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    MyGdiPaletteObj* p = dc ? mygdi_find_palette_locked(dc->selectedPalette) : NULL;
    if (!p || !p->count) { pthread_mutex_unlock(&g_GdiLock); return crColor; }
    UINT best = 0; DWORD bestD = 0xffffffffu;
    for (UINT i = 0; i < p->count; ++i) { DWORD d = mygdi_palette_distance_sq(&p->entries[i], crColor); if (d < bestD) { bestD = d; best = i; } }
    PALETTEENTRY e = p->entries[best];
    pthread_mutex_unlock(&g_GdiLock);
    return RGB(e.peRed, e.peGreen, e.peBlue);
}


/* v1110: canonical ICM compatibility floor.  The real color-management engine
   will eventually sit below this; for now keep the Win32 contract observable:
   mode/profile/color-adjustment roundtrip and in-gamut byte colors. */
static int g_mygdi_icm_mode = ICM_OFF;
static char g_mygdi_icm_profiles[16][260] = {{"sRGB Color Space Profile.icm"}};
static WORD g_mygdi_gamma_ramp[3][256];
static int g_mygdi_gamma_initialized = 0;
static COLORADJUSTMENT g_mygdi_color_adjustment = {
    sizeof(COLORADJUSTMENT), 0, ILLUMINANT_DEVICE_DEFAULT,
    10000, 10000, 10000, 0, 10000, 0, 0, 0, 0
};

int SetICMMode(HDC hdc, int mode)
{
    (void)hdc;
    if (mode != ICM_OFF && mode != ICM_ON && mode != ICM_QUERY && mode != ICM_DONE_OUTSIDEDC) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    if (mode == ICM_QUERY) return g_mygdi_icm_mode;
    int old = g_mygdi_icm_mode;
    g_mygdi_icm_mode = mode;
    SetLastError(ERROR_SUCCESS);
    return old;
}

int GetICMMode(HDC hdc)
{
    (void)hdc;
    return g_mygdi_icm_mode;
}

BOOL GetColorAdjustment(HDC hdc, LPCOLORADJUSTMENT lpca)
{
    (void)hdc;
    if (!lpca) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    *lpca = g_mygdi_color_adjustment;
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL SetColorAdjustment(HDC hdc, const COLORADJUSTMENT* lpca)
{
    (void)hdc;
    if (!lpca || lpca->caSize < sizeof(COLORADJUSTMENT)) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    g_mygdi_color_adjustment = *lpca;
    g_mygdi_color_adjustment.caSize = sizeof(COLORADJUSTMENT);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL CheckColorsInGamut(HDC hdc, RGBTRIPLE* lpRGBTriple, LPVOID dlpBuffer, DWORD nCount)
{
    (void)hdc;
    if (!lpRGBTriple || !dlpBuffer) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    BYTE* out = (BYTE*)dlpBuffer;
    for (DWORD i = 0; i < nCount; ++i) { (void)lpRGBTriple[i]; out[i] = CM_IN_GAMUT; }
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}


static void mygdi_icm_init_gamma(void)
{
    if (g_mygdi_gamma_initialized) return;
    for (int c = 0; c < 3; ++c)
        for (int i = 0; i < 256; ++i)
            g_mygdi_gamma_ramp[c][i] = (WORD)(i * 257u);
    g_mygdi_gamma_initialized = 1;
}

static int mygdi_icm_profile_find(const char* name)
{
    if (!name || !name[0]) return -1;
    for (int i = 0; i < 16; ++i)
        if (g_mygdi_icm_profiles[i][0] && strcasecmp(g_mygdi_icm_profiles[i], name) == 0) return i;
    return -1;
}

static BOOL mygdi_icm_profile_add(const char* name)
{
    if (!name || !name[0]) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (mygdi_icm_profile_find(name) >= 0) { SetLastError(ERROR_SUCCESS); return TRUE; }
    for (int i = 0; i < 16; ++i) {
        if (!g_mygdi_icm_profiles[i][0]) { snprintf(g_mygdi_icm_profiles[i], sizeof(g_mygdi_icm_profiles[i]), "%s", name); SetLastError(ERROR_SUCCESS); return TRUE; }
    }
    SetLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE;
}

static BOOL mygdi_icm_profile_delete(const char* name)
{
    int idx = mygdi_icm_profile_find(name);
    if (idx < 0) { SetLastError(ERROR_FILE_NOT_FOUND); return FALSE; }
    if (idx == 0) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }
    g_mygdi_icm_profiles[idx][0] = 0;
    SetLastError(ERROR_SUCCESS); return TRUE;
}

static const char* mygdi_icm_profile_name_a(void) { return g_mygdi_icm_profiles[0][0] ? g_mygdi_icm_profiles[0] : "sRGB Color Space Profile.icm"; }

BOOL GetICMProfileA(HDC hdc, LPDWORD lpcbName, LPSTR lpszFilename)
{
    (void)hdc;
    if (!lpcbName) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    const char* name = dc ? dc->icmProfile : mygdi_icm_profile_name_a();
    char localName[260]; snprintf(localName, sizeof(localName), "%s", name ? name : mygdi_icm_profile_name_a());
    pthread_mutex_unlock(&g_GdiLock);
    name = localName;
    DWORD need = (DWORD)strlen(name) + 1u;
    if (!lpszFilename || *lpcbName < need) { *lpcbName = need; SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    memcpy(lpszFilename, name, need);
    *lpcbName = need;
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL GetICMProfileW(HDC hdc, LPDWORD lpcbName, LPWSTR lpszFilename)
{
    (void)hdc;
    if (!lpcbName) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    const char* name = dc ? dc->icmProfile : mygdi_icm_profile_name_a();
    char localName[260]; snprintf(localName, sizeof(localName), "%s", name ? name : mygdi_icm_profile_name_a());
    pthread_mutex_unlock(&g_GdiLock);
    name = localName;
    DWORD need = (DWORD)strlen(name) + 1u;
    if (!lpszFilename || *lpcbName < need) { *lpcbName = need; SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    for (DWORD i = 0; i < need; ++i) lpszFilename[i] = (WCHAR)(unsigned char)name[i];
    *lpcbName = need;
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}


BOOL SetICMProfileA(HDC hdc, LPSTR lpszFilename)
{
    if (!lpszFilename || !lpszFilename[0]) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!mygdi_icm_profile_add(lpszFilename)) return FALSE;
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    snprintf(dc->icmProfile, sizeof(dc->icmProfile), "%s", lpszFilename);
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL SetICMProfileW(HDC hdc, LPWSTR lpszFilename)
{
    if (!lpszFilename) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    char tmp[260];
    WideCharToMultiByte(CP_UTF8, 0, lpszFilename, -1, tmp, sizeof(tmp), NULL, NULL);
    tmp[sizeof(tmp)-1] = 0;
    return SetICMProfileA(hdc, tmp);
}

int EnumICMProfilesA(HDC hdc, ICMENUMPROCA lpfnICMEnumProc, LPARAM lParam)
{
    (void)hdc;
    if (!lpfnICMEnumProc) { SetLastError(ERROR_INVALID_PARAMETER); return -1; }
    int count = 0;
    pthread_mutex_lock(&g_GdiLock);
    char names[16][260]; memcpy(names, g_mygdi_icm_profiles, sizeof(names));
    pthread_mutex_unlock(&g_GdiLock);
    for (int i = 0; i < 16; ++i) {
        if (!names[i][0]) continue;
        ++count;
        if (!lpfnICMEnumProc(names[i], lParam)) break;
    }
    SetLastError(ERROR_SUCCESS);
    return count;
}

int EnumICMProfilesW(HDC hdc, ICMENUMPROCW lpfnICMEnumProc, LPARAM lParam)
{
    (void)hdc;
    if (!lpfnICMEnumProc) { SetLastError(ERROR_INVALID_PARAMETER); return -1; }
    int count = 0;
    pthread_mutex_lock(&g_GdiLock);
    char names[16][260]; memcpy(names, g_mygdi_icm_profiles, sizeof(names));
    pthread_mutex_unlock(&g_GdiLock);
    WCHAR w[260];
    for (int i = 0; i < 16; ++i) {
        if (!names[i][0]) continue;
        MultiByteToWideChar(CP_UTF8, 0, names[i], -1, w, 260);
        ++count;
        if (!lpfnICMEnumProc(w, lParam)) break;
    }
    SetLastError(ERROR_SUCCESS);
    return count;
}

BOOL UpdateICMRegKeyA(DWORD reserved, LPSTR lpszCMID, LPSTR lpszFileName, UINT command)
{
    (void)reserved; (void)lpszCMID;
    switch (command) {
    case ICM_ADDPROFILE: return mygdi_icm_profile_add(lpszFileName);
    case ICM_DELETEPROFILE: return mygdi_icm_profile_delete(lpszFileName);
    case ICM_QUERYPROFILE: SetLastError(mygdi_icm_profile_find(lpszFileName) >= 0 ? ERROR_SUCCESS : ERROR_FILE_NOT_FOUND); return mygdi_icm_profile_find(lpszFileName) >= 0;
    case ICM_SETDEFAULTPROFILE:
        if (!mygdi_icm_profile_add(lpszFileName)) return FALSE;
        pthread_mutex_lock(&g_GdiLock);
        snprintf(g_mygdi_icm_profiles[0], sizeof(g_mygdi_icm_profiles[0]), "%s", lpszFileName);
        pthread_mutex_unlock(&g_GdiLock);
        SetLastError(ERROR_SUCCESS); return TRUE;
    default: SetLastError(ERROR_INVALID_PARAMETER); return FALSE;
    }
}

BOOL UpdateICMRegKeyW(DWORD reserved, LPWSTR lpszCMID, LPWSTR lpszFileName, UINT command)
{
    char cmid[260]; char file[260];
    if (lpszCMID) WideCharToMultiByte(CP_UTF8, 0, lpszCMID, -1, cmid, sizeof(cmid), NULL, NULL); else cmid[0] = 0;
    if (lpszFileName) WideCharToMultiByte(CP_UTF8, 0, lpszFileName, -1, file, sizeof(file), NULL, NULL); else file[0] = 0;
    cmid[sizeof(cmid)-1] = 0; file[sizeof(file)-1] = 0;
    return UpdateICMRegKeyA(reserved, lpszCMID ? cmid : NULL, lpszFileName ? file : NULL, command);
}

BOOL GetDeviceGammaRamp(HDC hdc, LPVOID lpRamp)
{
    (void)hdc;
    if (!lpRamp) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    mygdi_icm_init_gamma();
    memcpy(lpRamp, g_mygdi_gamma_ramp, sizeof(g_mygdi_gamma_ramp));
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL SetDeviceGammaRamp(HDC hdc, LPVOID lpRamp)
{
    (void)hdc;
    if (!lpRamp) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    memcpy(g_mygdi_gamma_ramp, lpRamp, sizeof(g_mygdi_gamma_ramp));
    g_mygdi_gamma_initialized = 1;
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

static void mygdi_wide_to_logcolorspace_a(const LOGCOLORSPACEW* w, LOGCOLORSPACEA* a)
{
    if (!a) return;
    if (!w) { mygdi_default_logcolorspace(a); return; }
    memset(a, 0, sizeof(*a));
    a->lcsSignature = w->lcsSignature;
    a->lcsVersion = w->lcsVersion;
    a->lcsSize = sizeof(LOGCOLORSPACEA);
    a->lcsCSType = w->lcsCSType;
    a->lcsIntent = w->lcsIntent;
    a->lcsEndpoints = w->lcsEndpoints;
    a->lcsGammaRed = w->lcsGammaRed;
    a->lcsGammaGreen = w->lcsGammaGreen;
    a->lcsGammaBlue = w->lcsGammaBlue;
    WideCharToMultiByte(CP_UTF8, 0, w->lcsFilename, -1, a->lcsFilename, sizeof(a->lcsFilename), NULL, NULL);
    a->lcsFilename[sizeof(a->lcsFilename)-1] = 0;
}

static void mygdi_logcolorspace_a_to_w(const LOGCOLORSPACEA* a, LOGCOLORSPACEW* w)
{
    if (!w) return;
    if (!a) { memset(w, 0, sizeof(*w)); w->lcsSize = sizeof(LOGCOLORSPACEW); return; }
    memset(w, 0, sizeof(*w));
    w->lcsSignature = a->lcsSignature;
    w->lcsVersion = a->lcsVersion;
    w->lcsSize = sizeof(LOGCOLORSPACEW);
    w->lcsCSType = a->lcsCSType;
    w->lcsIntent = a->lcsIntent;
    w->lcsEndpoints = a->lcsEndpoints;
    w->lcsGammaRed = a->lcsGammaRed;
    w->lcsGammaGreen = a->lcsGammaGreen;
    w->lcsGammaBlue = a->lcsGammaBlue;
    MultiByteToWideChar(CP_UTF8, 0, a->lcsFilename, -1, w->lcsFilename, 260);
}

HCOLORSPACE CreateColorSpaceA(LPLOGCOLORSPACEA lplcs)
{
    LOGCOLORSPACEA tmp;
    if (lplcs) tmp = *lplcs; else mygdi_default_logcolorspace(&tmp);
    if (tmp.lcsSize && tmp.lcsSize < sizeof(LOGCOLORSPACEA)) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    pthread_mutex_lock(&g_GdiLock);
    MyGdiColorSpaceObj* cs = mygdi_alloc_colorspace_locked(&tmp);
    HCOLORSPACE h = cs ? cs->handle : 0;
    pthread_mutex_unlock(&g_GdiLock);
    if (!h) SetLastError(ERROR_NOT_ENOUGH_MEMORY); else SetLastError(ERROR_SUCCESS);
    return h;
}

HCOLORSPACE CreateColorSpaceW(LPLOGCOLORSPACEW lplcs)
{
    LOGCOLORSPACEA tmp;
    mygdi_wide_to_logcolorspace_a(lplcs, &tmp);
    return CreateColorSpaceA(&tmp);
}

BOOL DeleteColorSpace(HCOLORSPACE hcs)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiColorSpaceObj* cs = mygdi_find_colorspace_locked(hcs);
    if (!cs) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    for (int i = 0; i < MYGDI_MAX_DCS; ++i) if (g_GdiDcs[i].valid && g_GdiDcs[i].selectedColorSpace == hcs) g_GdiDcs[i].selectedColorSpace = 0;
    memset(cs, 0, sizeof(*cs));
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

HCOLORSPACE SetColorSpace(HDC hdc, HCOLORSPACE hcs)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    MyGdiColorSpaceObj* cs = hcs ? mygdi_find_colorspace_locked(hcs) : NULL;
    if (!dc || (hcs && !cs)) { pthread_mutex_unlock(&g_GdiLock); SetLastError(!dc ? ERROR_INVALID_HANDLE : ERROR_INVALID_PARAMETER); return 0; }
    HCOLORSPACE old = dc->selectedColorSpace;
    dc->selectedColorSpace = hcs;
    if (cs && cs->lcs.lcsFilename[0]) snprintf(dc->icmProfile, sizeof(dc->icmProfile), "%s", cs->lcs.lcsFilename);
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return old;
}

HCOLORSPACE GetColorSpace(HDC hdc)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    HCOLORSPACE h = dc ? dc->selectedColorSpace : 0;
    pthread_mutex_unlock(&g_GdiLock);
    if (!dc) SetLastError(ERROR_INVALID_HANDLE); else SetLastError(ERROR_SUCCESS);
    return h;
}

BOOL GetLogColorSpaceA(HCOLORSPACE hcs, LPLOGCOLORSPACEA lpBuffer, DWORD nSize)
{
    if (!lpBuffer || nSize < sizeof(LOGCOLORSPACEA)) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    pthread_mutex_lock(&g_GdiLock);
    MyGdiColorSpaceObj* cs = mygdi_find_colorspace_locked(hcs);
    if (!cs) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    *lpBuffer = cs->lcs;
    lpBuffer->lcsSize = sizeof(LOGCOLORSPACEA);
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL GetLogColorSpaceW(HCOLORSPACE hcs, LPLOGCOLORSPACEW lpBuffer, DWORD nSize)
{
    if (!lpBuffer || nSize < sizeof(LOGCOLORSPACEW)) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    LOGCOLORSPACEA a;
    if (!GetLogColorSpaceA(hcs, &a, sizeof(a))) return FALSE;
    mygdi_logcolorspace_a_to_w(&a, lpBuffer);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

static BYTE mygdi_icm_clamp_byte(int v)
{
    if (v < 0) return 0;
    if (v > 255) return 255;
    return (BYTE)v;
}

static BYTE mygdi_icm_apply_channel(BYTE in, unsigned channel, DWORD lcsGamma, const COLORADJUSTMENT* ca)
{
    mygdi_icm_init_gamma();
    if (channel > 2u) channel = 0u;
    int out = (int)in;
    if (ca && (ca->caFlags & CA_NEGATIVE)) out = 255 - out;
    out = (int)((g_mygdi_gamma_ramp[channel][mygdi_icm_clamp_byte(out)] + 128u) / 257u);
    if (lcsGamma && lcsGamma != 10000u) {
        out = (int)(((long long)out * 10000ll + (long long)lcsGamma / 2ll) / (long long)lcsGamma);
    }
    if (ca) {
        if (ca->caContrast) out = 128 + ((out - 128) * (100 + (int)ca->caContrast)) / 100;
        if (ca->caBrightness) out += ((int)ca->caBrightness * 255) / 100;
        if (ca->caRedGreenTint) {
            int tint = ca->caRedGreenTint;
            if (tint < -100) tint = -100;
            if (tint > 100) tint = 100;
            int delta = (tint * 64) / 100;
            if (channel == 0u) out += delta;
            else if (channel == 1u) out -= delta;
        }
    }
    return mygdi_icm_clamp_byte(out);
}

BOOL TranslateColors(HDC hdc, const COLORREF* lpIn, DWORD nCount, DWORD iFormat, COLORREF* lpOut)
{
    (void)iFormat;
    if (!lpIn || !lpOut) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    DWORD gammaR = 10000u, gammaG = 10000u, gammaB = 10000u;
    int icmMode = g_mygdi_icm_mode;
    COLORADJUSTMENT ca = g_mygdi_color_adjustment;
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    MyGdiColorSpaceObj* cs = dc ? mygdi_find_colorspace_locked(dc->selectedColorSpace) : NULL;
    if (cs) {
        gammaR = cs->lcs.lcsGammaRed ? cs->lcs.lcsGammaRed : gammaR;
        gammaG = cs->lcs.lcsGammaGreen ? cs->lcs.lcsGammaGreen : gammaG;
        gammaB = cs->lcs.lcsGammaBlue ? cs->lcs.lcsGammaBlue : gammaB;
    }
    pthread_mutex_unlock(&g_GdiLock);
    for (DWORD i = 0; i < nCount; ++i) {
        if (icmMode == ICM_OFF) { lpOut[i] = lpIn[i]; continue; }
        BYTE r = mygdi_icm_apply_channel(GetRValue(lpIn[i]), 0u, gammaR, &ca);
        BYTE g = mygdi_icm_apply_channel(GetGValue(lpIn[i]), 1u, gammaG, &ca);
        BYTE b = mygdi_icm_apply_channel(GetBValue(lpIn[i]), 2u, gammaB, &ca);
        lpOut[i] = RGB(r, g, b);
    }
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL ColorCorrectPalette(HDC hdc, HPALETTE hPalette, DWORD dwFirstEntry, DWORD dwNumOfEntries)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiPaletteObj* p = mygdi_find_palette_locked(hPalette);
    if (!p) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    if (dwFirstEntry > p->count || dwFirstEntry + dwNumOfEntries > p->count) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    DWORD gammaR = 10000u, gammaG = 10000u, gammaB = 10000u;
    int icmMode = g_mygdi_icm_mode;
    COLORADJUSTMENT ca = g_mygdi_color_adjustment;
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    MyGdiColorSpaceObj* cs = dc ? mygdi_find_colorspace_locked(dc->selectedColorSpace) : NULL;
    if (cs) {
        gammaR = cs->lcs.lcsGammaRed ? cs->lcs.lcsGammaRed : gammaR;
        gammaG = cs->lcs.lcsGammaGreen ? cs->lcs.lcsGammaGreen : gammaG;
        gammaB = cs->lcs.lcsGammaBlue ? cs->lcs.lcsGammaBlue : gammaB;
    }
    for (DWORD i = 0; i < dwNumOfEntries; ++i) {
        PALETTEENTRY* e = &p->entries[dwFirstEntry + i];
        if (icmMode != ICM_OFF) {
            e->peRed = mygdi_icm_apply_channel(e->peRed, 0u, gammaR, &ca);
            e->peGreen = mygdi_icm_apply_channel(e->peGreen, 1u, gammaG, &ca);
            e->peBlue = mygdi_icm_apply_channel(e->peBlue, 2u, gammaB, &ca);
        }
    }
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL DeleteObject(HGDIOBJ hObject)
{
    pthread_mutex_lock(&g_GdiLock);

    MyGdiBrushObj* br = mygdi_find_brush_locked((HBRUSH)hObject);
    if (br) {
        if (br->selectedCount) { pthread_mutex_unlock(&g_GdiLock); return FALSE; }
        int idx = (int)(br - g_GdiBrushes);
        mygdi_hash_remove_brush_locked(idx);
        _ObjectUnregister(br->handle);
        memset(br, 0, sizeof(*br));
        mygdi_push_free_locked(g_GdiBrushFree, &g_GdiBrushFreeTop, MYGDI_MAX_BRUSHES, idx);
        pthread_mutex_unlock(&g_GdiLock);
        return TRUE;
    }

    MyGdiBitmapObj* bmp = mygdi_find_bitmap_locked((HBITMAP)hObject);
    if (bmp) {
        if (bmp->selectedCount || bmp->internalDefault) { pthread_mutex_unlock(&g_GdiLock); return FALSE; }
        mygdi_free_bitmap_locked(bmp);
        pthread_mutex_unlock(&g_GdiLock);
        return TRUE;
    }

    MyGdiFontObj* f = mygdi_find_font_locked((HFONT)hObject);
    if (f) {
        if (f->selectedCount) { pthread_mutex_unlock(&g_GdiLock); return FALSE; }
        memset(f, 0, sizeof(*f));
        pthread_mutex_unlock(&g_GdiLock);
        return TRUE;
    }

    MyGdiPaletteObj* pal = mygdi_find_palette_locked((HPALETTE)hObject);
    if (pal) {
        if (pal->selectedCount) { pthread_mutex_unlock(&g_GdiLock); return FALSE; }
        memset(pal, 0, sizeof(*pal));
        pthread_mutex_unlock(&g_GdiLock);
        return TRUE;
    }

    MyGdiColorSpaceObj* cs = mygdi_find_colorspace_locked((HCOLORSPACE)hObject);
    if (cs) {
        for (int i = 0; i < MYGDI_MAX_DCS; ++i) if (g_GdiDcs[i].valid && g_GdiDcs[i].selectedColorSpace == (HCOLORSPACE)hObject) g_GdiDcs[i].selectedColorSpace = 0;
        memset(cs, 0, sizeof(*cs));
        pthread_mutex_unlock(&g_GdiLock);
        return TRUE;
    }

    MyGdiRegionObj* r = mygdi_find_region_locked((HRGN)hObject);
    if (r) {
        mygdi_free_region_locked(r);
        pthread_mutex_unlock(&g_GdiLock);
        return TRUE;
    }

    pthread_mutex_unlock(&g_GdiLock);
    return FALSE;
}

HGDIOBJ SelectObject(HDC hdc, HGDIOBJ hObject)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    HGDIOBJ old = 0;
    MyGdiBrushObj* brush = mygdi_find_brush_locked((HBRUSH)hObject);
    MyGdiBitmapObj* bmp = mygdi_find_bitmap_locked((HBITMAP)hObject);
    MyGdiFontObj* font = mygdi_find_font_locked((HFONT)hObject);
    MyGdiPaletteObj* pal = mygdi_find_palette_locked((HPALETTE)hObject);
    if (dc && pal) {
        old = (HGDIOBJ)dc->selectedPalette;
        if (old) { MyGdiPaletteObj* oldp = mygdi_find_palette_locked((HPALETTE)old); if (oldp && oldp->selectedCount) oldp->selectedCount--; }
        dc->selectedPalette = (HPALETTE)hObject;
        pal->selectedCount++;
    } else if (dc && font) {
        old = (HGDIOBJ)dc->selectedFont;
        mygdi_unselect_font_locked(dc);
        dc->selectedFont = (HFONT)hObject;
        font->selectedCount++;
    } else if (dc && ((HBRUSH)hObject == MYGDI_DC_BRUSH_HANDLE || (HPEN)hObject == MYGDI_DC_PEN_HANDLE)) {
        old = dc->selectedBrush;
        mygdi_unselect_brush_locked(dc);
        dc->selectedBrush = (HBRUSH)hObject;
    } else if (dc && brush) {
        old = dc->selectedBrush;
        mygdi_unselect_brush_locked(dc);
        dc->selectedBrush = (HBRUSH)hObject;
        brush->selectedCount++;
        mygdi_update_brush_object_locked(brush);
    } else if (dc && dc->memoryDc && bmp) {
        if (bmp->selectedCount && dc->selectedBitmap != bmp->handle) {
            old = 0;
        } else {
            old = dc->selectedBitmap;
            mygdi_unselect_bitmap_locked(dc);
            dc->selectedBitmap = bmp->handle;
            bmp->selectedCount++;
            mygdi_update_bitmap_object_locked(bmp);
            dc->rcPaint.left = 0;
            dc->rcPaint.top = 0;
            dc->rcPaint.right = bmp->width;
            dc->rcPaint.bottom = bmp->height;
            dc->targetSurface = mygdi_bitmap_surface_locked(bmp);
            if (dc->targetSurface) _GdiSurfaceBindDC(dc->handle, dc->targetSurface);
        }
    }
    pthread_mutex_unlock(&g_GdiLock);
    return old;
}

int SaveDC(HDC hdc)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc || dc->saveTop >= MYGDI_DC_SAVE_DEPTH) {
        pthread_mutex_unlock(&g_GdiLock);
        SetLastError(dc ? ERROR_NOT_ENOUGH_MEMORY : ERROR_INVALID_HANDLE);
        return 0;
    }
    MyGdiSavedDcState* st = &dc->saves[dc->saveTop++];
    memset(st, 0, sizeof(*st));
    st->selectedBrush = dc->selectedBrush;
    st->selectedBitmap = dc->selectedBitmap;
    st->selectedFont = dc->selectedFont;
    st->selectedPalette = dc->selectedPalette;
    st->selectedColorSpace = dc->selectedColorSpace;
    st->icmMode = dc->icmMode;
    st->colorAdjustment = dc->colorAdjustment;
    snprintf(st->icmProfile, sizeof(st->icmProfile), "%s", dc->icmProfile);
    st->stretchMode = dc->stretchMode;
    st->mapMode = dc->mapMode;
    st->viewportOrg = dc->viewportOrg;
    st->windowOrg = dc->windowOrg;
    st->viewportExt = dc->viewportExt;
    st->windowExt = dc->windowExt;
    st->graphicsMode = dc->graphicsMode;
    st->world = dc->world;
    st->hasClip = dc->hasClip;
    st->clip = dc->clip;
    st->boundsSet = dc->boundsSet;
    st->bounds = dc->bounds;
    st->textAlign = dc->textAlign;
    st->textExtra = dc->textExtra;
    st->textJustificationExtra = dc->textJustificationExtra;
    st->textJustificationCount = dc->textJustificationCount;
    st->currentPos = dc->currentPos;
    st->mapperFlags = dc->mapperFlags;
    st->layout = dc->layout;
    st->rop2 = dc->rop2;
    st->brushOrg = dc->brushOrg;
    st->dcPenColor = dc->dcPenColor;
    st->dcBrushColor = dc->dcBrushColor;
    int level = dc->saveTop;
    pthread_mutex_unlock(&g_GdiLock);
    return level;
}

BOOL RestoreDC(HDC hdc, int nSavedDC)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc || dc->saveTop <= 0) {
        pthread_mutex_unlock(&g_GdiLock);
        SetLastError(dc ? ERROR_INVALID_PARAMETER : ERROR_INVALID_HANDLE);
        return FALSE;
    }
    int target = 0;
    if (nSavedDC > 0) target = nSavedDC;
    else target = dc->saveTop + nSavedDC + 1;
    if (target <= 0 || target > dc->saveTop) {
        pthread_mutex_unlock(&g_GdiLock);
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    MyGdiSavedDcState st = dc->saves[target - 1];

    if (dc->selectedBrush != st.selectedBrush) {
        mygdi_unselect_brush_locked(dc);
        dc->selectedBrush = 0;
        MyGdiBrushObj* br = mygdi_find_brush_locked(st.selectedBrush);
        if (br) { dc->selectedBrush = st.selectedBrush; br->selectedCount++; mygdi_update_brush_object_locked(br); }
    }
    if (dc->memoryDc && dc->selectedBitmap != st.selectedBitmap) {
        mygdi_unselect_bitmap_locked(dc);
        dc->selectedBitmap = 0;
        MyGdiBitmapObj* bmp = mygdi_find_bitmap_locked(st.selectedBitmap);
        if (bmp) {
            dc->selectedBitmap = st.selectedBitmap;
            bmp->selectedCount++;
            mygdi_update_bitmap_object_locked(bmp);
            dc->rcPaint.left = 0;
            dc->rcPaint.top = 0;
            dc->rcPaint.right = bmp->width;
            dc->rcPaint.bottom = bmp->height;
            dc->targetSurface = mygdi_bitmap_surface_locked(bmp);
            if (dc->targetSurface) _GdiSurfaceBindDC(dc->handle, dc->targetSurface);
        }
    }
    if (dc->selectedFont != st.selectedFont) {
        mygdi_unselect_font_locked(dc);
        MyGdiFontObj* f = mygdi_find_font_locked(st.selectedFont);
        if (f) { dc->selectedFont = st.selectedFont; f->selectedCount++; }
    }
    dc->selectedColorSpace = st.selectedColorSpace;
    dc->icmMode = st.icmMode;
    dc->colorAdjustment = st.colorAdjustment;
    snprintf(dc->icmProfile, sizeof(dc->icmProfile), "%s", st.icmProfile);
    dc->stretchMode = st.stretchMode;
    dc->mapMode = st.mapMode;
    dc->viewportOrg = st.viewportOrg;
    dc->windowOrg = st.windowOrg;
    dc->viewportExt = st.viewportExt;
    dc->windowExt = st.windowExt;
    dc->graphicsMode = st.graphicsMode;
    dc->world = st.world;
    dc->hasClip = st.hasClip;
    dc->clip = st.clip;
    dc->boundsSet = st.boundsSet;
    dc->bounds = st.bounds;
    dc->textAlign = st.textAlign;
    dc->textExtra = st.textExtra;
    dc->textJustificationExtra = st.textJustificationExtra;
    dc->textJustificationCount = st.textJustificationCount;
    dc->currentPos = st.currentPos;
    dc->mapperFlags = st.mapperFlags;
    dc->layout = st.layout;
    dc->rop2 = st.rop2;
    dc->brushOrg = st.brushOrg;
    dc->dcPenColor = st.dcPenColor;
    dc->dcBrushColor = st.dcBrushColor;
    dc->saveTop = target - 1;
    pthread_mutex_unlock(&g_GdiLock);
    return TRUE;
}


/* v1076: draw-path logical-to-device transform bridge for canonical GDI.
   The mapping/world-transform math lives in LPtoDP; drawing primitives now map
   the payload before surface append/raster work instead of only reporting the
   transform through query APIs. */
static POINT mygdi_public_lp_to_dp_point(HDC hdc, int x, int y)
{
    POINT p; p.x = x; p.y = y;
    if (!LPtoDP(hdc, &p, 1)) { p.x = x; p.y = y; }
    return p;
}

static RECT mygdi_public_lp_to_dp_rect(HDC hdc, const RECT* rc)
{
    RECT out = rc ? *rc : (RECT){0,0,0,0};
    if (!rc) return out;
    POINT pts[4] = {
        { rc->left, rc->top }, { rc->right, rc->top },
        { rc->right, rc->bottom }, { rc->left, rc->bottom }
    };
    if (!LPtoDP(hdc, pts, 4)) return out;
    out.left = out.right = pts[0].x;
    out.top = out.bottom = pts[0].y;
    for (int i = 1; i < 4; ++i) {
        if (pts[i].x < out.left) out.left = pts[i].x;
        if (pts[i].x > out.right) out.right = pts[i].x;
        if (pts[i].y < out.top) out.top = pts[i].y;
        if (pts[i].y > out.bottom) out.bottom = pts[i].y;
    }
    if (out.right <= out.left) out.right = out.left + 1;
    if (out.bottom <= out.top) out.bottom = out.top + 1;
    return out;
}

BOOL PatBlt(HDC hdc, int x, int y, int w, int h, DWORD rop)
{
    if (!mygdi_valid_patblt_rop(rop) || w <= 0 || h <= 0) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    RECT logicalRc = { x, y, x + w, y + h };
    RECT rc = mygdi_public_lp_to_dp_rect(hdc, &logicalRc);
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) {
        pthread_mutex_unlock(&g_GdiLock);
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }

    COLORREF brushColor = mygdi_brush_handle_or_dc_color_locked(dc, dc->selectedBrush, RGB(0,0,0));

    RECT parts[MYGDI_REGION_MAX_RECTS];
    int n = mygdi_dc_clip_rects_locked(dc, &rc, parts, MYGDI_REGION_MAX_RECTS);
    int ok = 1;
    if (dc->memoryDc) {
        MyGdiBitmapObj* bmp = mygdi_selected_bitmap_locked(dc);
        if (!bmp || !bmp->pixels) {
            pthread_mutex_unlock(&g_GdiLock);
            SetLastError(ERROR_INVALID_HANDLE);
            return FALSE;
        }
        for (int pi = 0; pi < n; ++pi) {
            RECT p = parts[pi];
            if (p.left < 0) p.left = 0;
            if (p.top < 0) p.top = 0;
            if (p.right > bmp->width) p.right = bmp->width;
            if (p.bottom > bmp->height) p.bottom = bmp->height;
            for (int yy = (int)p.top; yy < (int)p.bottom; ++yy) {
                for (int xx = (int)p.left; xx < (int)p.right; ++xx) {
                    COLORREF dst = mygdi_get_pixel_bitmap(bmp, xx, yy);
                    mygdi_set_pixel_bitmap(bmp, xx, yy, mygdi_apply_patblt_rop(rop, dst, brushColor));
                }
            }
        }
        mygdi_sync_bitmap_surface_locked(bmp, &rc);
    } else {
        COLORREF solidColor = RGB(0,0,0);
        int hasSolidSurfaceColor = mygdi_patblt_solid_color(rop, brushColor, &solidColor);
        for (int pi = 0; pi < n; ++pi) {
            if (dc->targetSurface) {
                if (hasSolidSurfaceColor) {
                    if (!_GdiSurfaceFillRect(dc->targetSurface, &parts[pi], solidColor)) ok = 0;
                } else {
                    if (!_GdiSurfaceRop3Fill(dc->targetSurface, &parts[pi], brushColor, rop, RGB(0,0,0))) ok = 0;
                }
            }
            if (!mygdi_append_patblt_locked(dc->hwnd, &parts[pi], brushColor, rop)) ok = 0;
        }
    }
    pthread_mutex_unlock(&g_GdiLock);
    if (!ok) SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return ok ? TRUE : FALSE;
}

int FillRect(HDC hDC, const RECT* lprc, HBRUSH hbr)
{
    if (!lprc) return 0;
    RECT mappedRc = mygdi_public_lp_to_dp_rect(hDC, lprc);
    lprc = &mappedRc;
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hDC);
    int ok = 0;
    if (dc) {
        COLORREF fillColor = mygdi_brush_handle_or_dc_color_locked(dc, hbr, RGB(0,0,0));
        RECT parts[MYGDI_REGION_MAX_RECTS];
        int n = mygdi_dc_clip_rects_locked(dc, lprc, parts, MYGDI_REGION_MAX_RECTS);
        ok = 1;
        if (n <= 0) ok = 1;
        for (int i = 0; i < n; ++i) {
            if (dc->targetSurface) _GdiSurfaceFillRect(dc->targetSurface, &parts[i], fillColor);
            int one = dc->memoryDc ? mygdi_fill_bitmap(mygdi_selected_bitmap_locked(dc), &parts[i], fillColor)
                                   : mygdi_append_locked(dc->hwnd, MYGDI_CMD_FILL, &parts[i], fillColor, NULL, 0);
            if (!one) ok = 0;
        }
    }
    pthread_mutex_unlock(&g_GdiLock);
    return ok;
}

BOOL Rectangle(HDC hDC, int left, int top, int right, int bottom)
{
    RECT logicalRc = { left, top, right, bottom };
    RECT rc = mygdi_public_lp_to_dp_rect(hDC, &logicalRc);
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hDC);
    COLORREF color = dc ? mygdi_brush_handle_or_dc_color_locked(dc, dc->selectedBrush, RGB(120,160,255)) : RGB(120,160,255);
    int ok = 0;
    if (dc) {
        if (dc->memoryDc) {
            MyGdiBitmapObj* bmp = mygdi_selected_bitmap_locked(dc);
            ok = mygdi_rect_bitmap(bmp, &rc, color);
            if (ok) mygdi_sync_bitmap_surface_locked(bmp, &rc);
        } else {
            if (dc->targetSurface) {
                RECT parts[MYGDI_REGION_MAX_RECTS];
                int n = mygdi_dc_clip_rects_locked(dc, &rc, parts, MYGDI_REGION_MAX_RECTS);
                for (int i = 0; i < n; ++i)
                    mygdi_surface_rect_outline_locked(dc->targetSurface, &parts[i], color);
            }
            ok = mygdi_append_locked(dc->hwnd, MYGDI_CMD_RECT, &rc, color, NULL, 0);
        }
    }
    pthread_mutex_unlock(&g_GdiLock);
    return ok ? TRUE : FALSE;
}


static int mygdi_text_char_count(LPCSTR s, int c)
{
    if (!s) return 0;
    return c < 0 ? (int)strlen(s) : c;
}

static int mygdi_text_width_locked(const MyGdiDCObj* dc, LPCSTR s, int c)
{
    int n = mygdi_text_char_count(s, c);
    int width = n > 0 ? n * 8 : 0;
    if (dc && n > 1) width += (n - 1) * dc->textExtra;
    if (dc && dc->textJustificationCount > 0) width += dc->textJustificationExtra;
    return width;
}

static POINT mygdi_text_origin_locked(MyGdiDCObj* dc, int x, int y, LPCSTR s, int c)
{
    POINT logical = { x, y };
    if (dc && (dc->textAlign & TA_UPDATECP)) logical = dc->currentPos;
    int width = mygdi_text_width_locked(dc, s, c);
    int height = 16;
    POINT adjusted = logical;
    if (dc) {
        switch (dc->textAlign & (TA_LEFT | TA_RIGHT | TA_CENTER)) {
        case TA_RIGHT: adjusted.x -= width; break;
        case TA_CENTER: adjusted.x -= width / 2; break;
        default: break;
        }
        switch (dc->textAlign & (TA_TOP | TA_BOTTOM | TA_BASELINE)) {
        case TA_BOTTOM: adjusted.y -= height; break;
        case TA_BASELINE: adjusted.y -= 12; break;
        default: break;
        }
        if (dc->textAlign & TA_UPDATECP) {
            dc->currentPos.x = logical.x + width;
            dc->currentPos.y = logical.y;
        }
    }
    return mygdi_lp_to_dp_point_locked(dc, adjusted.x, adjusted.y);
}

BOOL TextOutA(HDC hDC, int x, int y, LPCSTR lpString, int c)
{
    if (!lpString) return FALSE;
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hDC);
    int ok = 0;
    int syncCurrent = 0;
    POINT newCurrent = {0,0};
    if (dc) {
        UINT align = dc->textAlign;
        POINT dp = mygdi_text_origin_locked(dc, x, y, lpString, c);
        if (align & TA_UPDATECP) { syncCurrent = 1; newCurrent = dc->currentPos; }
        x = dp.x; y = dp.y;
        RECT rc = { x, y, x, y };
        if (dc->targetSurface) _GdiSurfaceTextOutA(dc->targetSurface, x, y, lpString);
        if (dc->memoryDc) {
            MyGdiBitmapObj* bmp = mygdi_selected_bitmap_locked(dc);
            mygdi_set_pixel_bitmap(bmp, x, y, RGB(255,255,255));
            if (bmp) { RECT dirty = { x, y, x + 1, y + 1 }; mygdi_sync_bitmap_surface_locked(bmp, &dirty); }
            ok = bmp != NULL;
        } else {
            ok = mygdi_append_locked(dc->hwnd, MYGDI_CMD_TEXT, &rc, RGB(255,255,255), lpString, c);
        }
    }
    pthread_mutex_unlock(&g_GdiLock);
    if (syncCurrent) GdiCanonicalLineSetCurrentPosition(hDC, newCurrent.x, newCurrent.y);
    return ok ? TRUE : FALSE;
}

int DrawTextA(HDC hDC, LPCSTR lpchText, int cchText, LPRECT lprc, UINT format)
{
    if (!lprc) return 0;
    int n = cchText;
    if (n < 0) n = lpchText ? (int)strlen(lpchText) : 0;
    int cw = 8, ch = 16, lines = 1;
    if (!(format & DT_SINGLELINE) && lpchText) {
        for (int i = 0; i < n; ++i) if (lpchText[i] == '\n') ++lines;
    }
    if ((format & DT_CALCRECT) || lprc->right <= lprc->left || lprc->bottom <= lprc->top) {
        lprc->right = lprc->left + (n > 0 ? n * cw : cw);
        lprc->bottom = lprc->top + lines * ch;
        SetLastError(ERROR_SUCCESS);
        return lines * ch;
    }
    if (!lpchText) return 0;
    return TextOutA(hDC, lprc->left, lprc->top, lpchText, cchText) ? ((lprc->bottom > lprc->top) ? (lprc->bottom - lprc->top) : lines * ch) : 0;
}

BOOL TextOutW(HDC hDC, int x, int y, LPCWSTR lpString, int c)
{
    if (!lpString) return FALSE;
    int srcCount = c < 0 ? -1 : c;
    char tmp[1024];
    if (!WideCharToMultiByte(CP_UTF8, 0, lpString, srcCount, tmp, sizeof(tmp), NULL, NULL)) {
        tmp[0] = 0;
        return FALSE;
    }
    int outCount = (c < 0) ? -1 : (int)strlen(tmp);
    return TextOutA(hDC, x, y, tmp, outCount);
}

int DrawTextW(HDC hDC, LPCWSTR lpchText, int cchText, LPRECT lprc, UINT format)
{
    if (!lprc || !lpchText) return 0;
    int srcCount = cchText < 0 ? -1 : cchText;
    char tmp[2048];
    if (!WideCharToMultiByte(CP_UTF8, 0, lpchText, srcCount, tmp, sizeof(tmp), NULL, NULL)) return 0;
    return DrawTextA(hDC, tmp, cchText < 0 ? -1 : (int)strlen(tmp), lprc, format);
}

DWORD GetObjectType(HGDIOBJ h)
{
    pthread_mutex_lock(&g_GdiLock);
    DWORD type = 0;
    if (mygdi_find_brush_locked((HBRUSH)h)) type = OBJ_BRUSH;
    else if ((HBRUSH)h == MYGDI_DC_BRUSH_HANDLE) type = OBJ_BRUSH;
    else if ((HPEN)h == MYGDI_DC_PEN_HANDLE) type = OBJ_PEN;
    else if (mygdi_find_font_locked((HFONT)h)) type = OBJ_FONT;
    else if (mygdi_find_bitmap_locked((HBITMAP)h)) type = OBJ_BITMAP;
    else if (mygdi_find_region_locked((HRGN)h)) type = OBJ_REGION;
    else if (mygdi_find_palette_locked((HPALETTE)h)) type = OBJ_PAL;
    else if (mygdi_find_colorspace_locked((HCOLORSPACE)h)) type = OBJ_COLORSPACE;
    else {
        MyGdiDCObj* dc = mygdi_find_dc_locked((HDC)h);
        if (dc) type = dc->memoryDc ? OBJ_MEMDC : OBJ_DC;
    }
    pthread_mutex_unlock(&g_GdiLock);
    return type;
}

HGDIOBJ GetCurrentObject(HDC hdc, UINT type)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    HGDIOBJ out = 0;
    if (dc) {
        switch (type) {
        case OBJ_BRUSH: out = (HGDIOBJ)dc->selectedBrush; break;
        case OBJ_PEN:   out = (HGDIOBJ)dc->selectedBrush; break;
        case OBJ_BITMAP: out = (HGDIOBJ)dc->selectedBitmap; break;
        case OBJ_FONT: out = (HGDIOBJ)dc->selectedFont; break;
        case OBJ_PAL: out = (HGDIOBJ)dc->selectedPalette; break;
        case OBJ_COLORSPACE: out = (HGDIOBJ)dc->selectedColorSpace; break;
        case OBJ_DC: out = dc->memoryDc ? 0 : (HGDIOBJ)dc->handle; break;
        case OBJ_MEMDC: out = dc->memoryDc ? (HGDIOBJ)dc->handle : 0; break;
        default: break;
        }
    }
    pthread_mutex_unlock(&g_GdiLock);
    return out;
}

int GetObjectA(HGDIOBJ hgdiobj, int cbBuffer, LPVOID lpvObject)
{
    if (!lpvObject || cbBuffer <= 0) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    pthread_mutex_lock(&g_GdiLock);
    MyGdiBrushObj* br = mygdi_find_brush_locked((HBRUSH)hgdiobj);
    if (br) {
        LOGBRUSH lb;
        memset(&lb, 0, sizeof(lb));
        lb.lbStyle = BS_SOLID;
        lb.lbColor = br->color;
        int n = cbBuffer < (int)sizeof(lb) ? cbBuffer : (int)sizeof(lb);
        memcpy(lpvObject, &lb, (size_t)n);
        pthread_mutex_unlock(&g_GdiLock);
        return n;
    }

    MyGdiFontObj* font = mygdi_find_font_locked((HFONT)hgdiobj);
    if (font) {
        if (!lpvObject) { pthread_mutex_unlock(&g_GdiLock); return (int)sizeof(LOGFONTA); }
        if (cbBuffer < (int)sizeof(LOGFONTA)) { pthread_mutex_unlock(&g_GdiLock); return 0; }
        memcpy(lpvObject, &font->lf, sizeof(font->lf));
        pthread_mutex_unlock(&g_GdiLock);
        return (int)sizeof(font->lf);
    }

    MyGdiBitmapObj* bmp = mygdi_find_bitmap_locked((HBITMAP)hgdiobj);
    if (bmp) {
        BITMAP bm;
        mygdi_fill_bitmap_struct(bmp, &bm);

        if (bmp->dibSection && cbBuffer >= (int)sizeof(DIBSECTION)) {
            DIBSECTION ds;
            memset(&ds, 0, sizeof(ds));
            ds.dsBm = bm;
            ds.dsBmih = bmp->dibHeader;
            ds.dshSection = bmp->dibSectionHandle;
            ds.dsOffset = bmp->dibOffset;
            memcpy(lpvObject, &ds, sizeof(ds));
            pthread_mutex_unlock(&g_GdiLock);
            return (int)sizeof(ds);
        }

        int n = cbBuffer < (int)sizeof(bm) ? cbBuffer : (int)sizeof(bm);
        memcpy(lpvObject, &bm, (size_t)n);
        pthread_mutex_unlock(&g_GdiLock);
        return n;
    }
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_INVALID_HANDLE);
    return 0;
}

int GetObjectW(HGDIOBJ hgdiobj, int cbBuffer, LPVOID lpvObject)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiFontObj* font = mygdi_find_font_locked((HFONT)hgdiobj);
    if (font) {
        if (!lpvObject) {
            pthread_mutex_unlock(&g_GdiLock);
            return (int)sizeof(LOGFONTW);
        }
        if (cbBuffer < (int)sizeof(LOGFONTW)) {
            pthread_mutex_unlock(&g_GdiLock);
            return 0;
        }
        memcpy(lpvObject, &font->lfw, sizeof(font->lfw));
        pthread_mutex_unlock(&g_GdiLock);
        return (int)sizeof(font->lfw);
    }
    pthread_mutex_unlock(&g_GdiLock);

    /* BITMAP, DIBSECTION and LOGBRUSH have no A/W representation split. */
    return GetObjectA(hgdiobj, cbBuffer, lpvObject);
}



UINT SetDIBColorTable(HDC hdc, UINT iStart, UINT cEntries, const RGBQUAD* prgbq)
{
    if (!prgbq || cEntries == 0 || iStart >= 256u) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    if (cEntries > 256u - iStart) cEntries = 256u - iStart;
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    MyGdiBitmapObj* bmp = dc ? mygdi_selected_bitmap_locked(dc) : NULL;
    if (!dc || !bmp || !bmp->dibSection || bmp->dibRawBpp != 8) {
        pthread_mutex_unlock(&g_GdiLock);
        SetLastError(ERROR_INVALID_HANDLE);
        return 0;
    }
    memcpy(&bmp->dibColorTable[iStart], prgbq, (size_t)cEntries * sizeof(RGBQUAD));
    if (bmp->dibColorCount < iStart + cEntries) bmp->dibColorCount = iStart + cEntries;
    pthread_mutex_unlock(&g_GdiLock);
    return cEntries;
}

UINT GetDIBColorTable(HDC hdc, UINT iStart, UINT cEntries, RGBQUAD* prgbq)
{
    if (!prgbq || cEntries == 0 || iStart >= 256u) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    if (cEntries > 256u - iStart) cEntries = 256u - iStart;
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    MyGdiBitmapObj* bmp = dc ? mygdi_selected_bitmap_locked(dc) : NULL;
    if (!dc || !bmp || !bmp->dibSection || bmp->dibRawBpp != 8) {
        pthread_mutex_unlock(&g_GdiLock);
        SetLastError(ERROR_INVALID_HANDLE);
        return 0;
    }
    memcpy(prgbq, &bmp->dibColorTable[iStart], (size_t)cEntries * sizeof(RGBQUAD));
    pthread_mutex_unlock(&g_GdiLock);
    return cEntries;
}

int GetDIBits(HDC hdc, HBITMAP hbm, UINT start, UINT cLines, void* lpvBits, BITMAPINFO* lpbmi, UINT usage)
{
    if (!lpbmi) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    if (usage != DIB_RGB_COLORS) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }

    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    MyGdiBitmapObj* bmp = mygdi_find_bitmap_locked(hbm);
    if (!dc || !bmp || !bmp->valid) {
        pthread_mutex_unlock(&g_GdiLock);
        SetLastError(!dc ? ERROR_INVALID_HANDLE : ERROR_INVALID_HANDLE);
        return 0;
    }
    if (bmp->selectedCount) {
        pthread_mutex_unlock(&g_GdiLock);
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }

    BITMAPINFOHEADER* bih = &lpbmi->bmiHeader;
    if (bih->biSize != sizeof(BITMAPINFOHEADER)) {
        pthread_mutex_unlock(&g_GdiLock);
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }

    if (!lpvBits) {
        memset(bih, 0, sizeof(*bih));
        bih->biSize = sizeof(BITMAPINFOHEADER);
        bih->biWidth = bmp->width;
        bih->biHeight = bmp->dibSection ? bmp->dibHeader.biHeight : bmp->height;
        bih->biPlanes = 1;
        bih->biBitCount = 32;
        bih->biCompression = BI_RGB;
        bih->biSizeImage = (DWORD)(bmp->widthBytes * bmp->height);
        pthread_mutex_unlock(&g_GdiLock);
        return 1;
    }

    int outWidth = 0, outHeight = 0, outTopDown = 0;
    if (!mygdi_validate_dib32_bmi(lpbmi, usage, 1, &outWidth, &outHeight, &outTopDown) ||
        outWidth != bmp->width || outHeight != bmp->height) {
        pthread_mutex_unlock(&g_GdiLock);
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }

    if (start >= (UINT)bmp->height || cLines == 0) { pthread_mutex_unlock(&g_GdiLock); return 0; }
    UINT avail = (UINT)bmp->height - start;
    UINT lines = cLines < avail ? cLines : avail;
    BYTE* outBits = (BYTE*)lpvBits;
    int stride = mygdi_dib_stride_32(outWidth);
    for (UINT line = 0; line < lines; ++line) {
        int physicalOutLine = (int)(start + line);
        int logicalY = outTopDown ? physicalOutLine : (bmp->height - 1 - physicalOutLine);
        BYTE* row = outBits + (size_t)line * (size_t)stride;
        for (int x = 0; x < bmp->width; ++x) {
            COLORREF c = mygdi_get_pixel_bitmap(bmp, x, logicalY);
            mygdi_dib32_write_color(row, x, c);
        }
    }
    pthread_mutex_unlock(&g_GdiLock);
    return (int)lines;
}

int SetDIBits(HDC hdc, HBITMAP hbm, UINT start, UINT cLines, const void* lpBits, const BITMAPINFO* lpbmi, UINT ColorUse)
{
    if (!lpBits || !lpbmi) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    if (ColorUse != DIB_RGB_COLORS) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    int inWidth = 0, inHeight = 0, inTopDown = 0;
    if (!mygdi_validate_dib32_bmi(lpbmi, ColorUse, 1, &inWidth, &inHeight, &inTopDown)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }

    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    MyGdiBitmapObj* bmp = mygdi_find_bitmap_locked(hbm);
    if (!dc || !bmp || !bmp->valid) {
        pthread_mutex_unlock(&g_GdiLock);
        SetLastError(ERROR_INVALID_HANDLE);
        return 0;
    }
    if (bmp->selectedCount || inWidth != bmp->width || inHeight != bmp->height) {
        pthread_mutex_unlock(&g_GdiLock);
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }

    if (start >= (UINT)bmp->height || cLines == 0) { pthread_mutex_unlock(&g_GdiLock); return 0; }
    UINT avail = (UINT)bmp->height - start;
    UINT lines = cLines < avail ? cLines : avail;
    const BYTE* inBits = (const BYTE*)lpBits;
    int stride = mygdi_dib_stride_32(inWidth);
    for (UINT line = 0; line < lines; ++line) {
        int physicalInLine = (int)(start + line);
        int logicalY = inTopDown ? physicalInLine : (bmp->height - 1 - physicalInLine);
        const BYTE* row = inBits + (size_t)line * (size_t)stride;
        for (int x = 0; x < bmp->width; ++x) {
            COLORREF c = mygdi_dib32_read_color(row, x);
            mygdi_set_pixel_bitmap(bmp, x, logicalY, c);
        }
    }
    mygdi_sync_bitmap_surface_locked(bmp, NULL);
    pthread_mutex_unlock(&g_GdiLock);
    return (int)lines;
}

static int mygdi_stretch_dibbits_locked(MyGdiDCObj* dst, int xDest, int yDest, int DestWidth, int DestHeight,
                                        int xSrc, int ySrc, int SrcWidth, int SrcHeight,
                                        const BYTE* bits, int dibWidth, int dibHeight, int dibTopDown,
                                        DWORD rop, COLORREF pattern)
{
    if (!dst || !bits || DestWidth <= 0 || DestHeight <= 0 || SrcWidth <= 0 || SrcHeight <= 0) return 0;
    unsigned rop8 = 0;
    if (!mygdi_bitblt_rop8(rop, &rop8)) return 0;
    if (dst->memoryDc) {
        MyGdiBitmapObj* db = mygdi_selected_bitmap_locked(dst);
        if (!db || !db->pixels) return 0;
        for (int dy = 0; dy < DestHeight; ++dy) {
            int ty = yDest + dy;
            if (ty < 0 || ty >= db->height) continue;
            int sy = ySrc + (dy * SrcHeight) / DestHeight;
            for (int dx = 0; dx < DestWidth; ++dx) {
                int tx = xDest + dx;
                if (tx < 0 || tx >= db->width) continue;
                if (!mygdi_dc_allows_point_locked(dst, tx, ty)) continue;
                int sx = xSrc + (dx * SrcWidth) / DestWidth;
                COLORREF srcPix = mygdi_dib32_get_logical_pixel(bits, dibWidth, dibHeight, dibTopDown, sx, sy);
                if (srcPix == CLR_INVALID) continue;
                COLORREF dstPix = mygdi_get_pixel_bitmap(db, tx, ty);
                mygdi_set_pixel_bitmap(db, tx, ty, mygdi_apply_rop3(rop8, dstPix, srcPix, pattern));
            }
        }
        { RECT dirty = { xDest, yDest, xDest + DestWidth, yDest + DestHeight }; mygdi_sync_bitmap_surface_locked(db, &dirty); }
        return 1;
    }

    COLORREF* snap = (COLORREF*)malloc((size_t)DestWidth * (size_t)DestHeight * sizeof(COLORREF));
    if (!snap) return 0;
    for (int dy = 0; dy < DestHeight; ++dy) {
        int sy = ySrc + (dy * SrcHeight) / DestHeight;
        for (int dx = 0; dx < DestWidth; ++dx) {
            int sx = xSrc + (dx * SrcWidth) / DestWidth;
            snap[dy * DestWidth + dx] = mygdi_dib32_get_logical_pixel(bits, dibWidth, dibHeight, dibTopDown, sx, sy);
        }
    }
    RECT dstRc = { xDest, yDest, xDest + DestWidth, yDest + DestHeight };
    int surfaceOk = 1;
    if (dst->targetSurface)
        surfaceOk = _GdiSurfaceRop3Pixels(dst->targetSurface, &dstRc, snap, DestWidth, DestHeight,
                                          (DWORD)(DestWidth * (int)sizeof(COLORREF)), rop, pattern) ? 1 : 0;
    int cmdOk = mygdi_append_blit_locked(dst->hwnd, &dstRc, 0, 0, DestWidth, DestHeight, snap, rop, pattern);
    free(snap);
    return cmdOk && surfaceOk;
}

int GetStretchBltMode(HDC hdc)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    int mode = dc ? dc->stretchMode : 0;
    pthread_mutex_unlock(&g_GdiLock);
    if (!mode) SetLastError(ERROR_INVALID_HANDLE);
    return mode;
}

int SetStretchBltMode(HDC hdc, int mode)
{
    if (!mygdi_valid_stretch_mode(mode)) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return 0; }
    int old = dc->stretchMode ? dc->stretchMode : MYGDI_DEFAULT_STRETCH_MODE;
    dc->stretchMode = mode;
    pthread_mutex_unlock(&g_GdiLock);
    return old;
}

static int mygdi_dc_width_locked(MyGdiDCObj* dc)
{
    if (!dc) return 0;
    if (dc->memoryDc) {
        MyGdiBitmapObj* bmp = mygdi_selected_bitmap_locked(dc);
        return bmp && bmp->width > 0 ? bmp->width : 1;
    }
    int w = dc->rcPaint.right - dc->rcPaint.left;
    return w > 0 ? w : 640;
}

static int mygdi_dc_height_locked(MyGdiDCObj* dc)
{
    if (!dc) return 0;
    if (dc->memoryDc) {
        MyGdiBitmapObj* bmp = mygdi_selected_bitmap_locked(dc);
        return bmp && bmp->height > 0 ? bmp->height : 1;
    }
    int h = dc->rcPaint.bottom - dc->rcPaint.top;
    return h > 0 ? h : 480;
}

int GetDeviceCaps(HDC hdc, int index)
{
    int drmW = 0, drmH = 0, drmHz = 0, drmMmW = 0, drmMmH = 0;
    mygdi_drm_published_mode(&drmW, &drmH, &drmHz, &drmMmW, &drmMmH);
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    int w = dc ? mygdi_dc_width_locked(dc) : 640;
    int h = dc ? mygdi_dc_height_locked(dc) : 480;
    pthread_mutex_unlock(&g_GdiLock);
    if (drmW > 0) w = drmW;
    if (drmH > 0) h = drmH;
    switch (index) {
    case DRIVERVERSION: return 0x1078;
    case TECHNOLOGY: return DT_RASDISPLAY;
    case HORZSIZE: return drmMmW > 0 ? drmMmW : mygdi_pixels_to_mm(w);
    case VERTSIZE: return drmMmH > 0 ? drmMmH : mygdi_pixels_to_mm(h);
    case HORZRES: return w;
    case VERTRES: return h;
    case DESKTOPHORZRES: return w;
    case DESKTOPVERTRES: return h;
    case BITSPIXEL: return 32;
    case PLANES: return 1;
    case LOGPIXELSX: return mygdi_published_logpixels();
    case LOGPIXELSY: return mygdi_published_logpixels();
    case NUMBRUSHES: return -1;
    case NUMPENS: return -1;
    case NUMFONTS: return 0;
    case NUMCOLORS: return -1;
    case COLORRES: return 24;
    case SIZEPALETTE: return 256;
    case NUMRESERVED: return 20;
    case PHYSICALWIDTH: return w;
    case PHYSICALHEIGHT: return h;
    case PHYSICALOFFSETX: return 0;
    case PHYSICALOFFSETY: return 0;
    case SCALINGFACTORX: return 0;
    case SCALINGFACTORY: return 0;
    case VREFRESH: return drmHz > 0 ? drmHz : 60;
    case RASTERCAPS: return RC_BITBLT | RC_DI_BITMAP | RC_DIBTODEV | RC_STRETCHBLT | RC_STRETCHDIB;
    case CURVECAPS: return CC_NONE;
    case LINECAPS: return LC_NONE;
    case POLYGONALCAPS: return PC_NONE;
    case TEXTCAPS: return TC_NORMAL;
    case CLIPCAPS: return 1;
    case ASPECTX: return 36;
    case ASPECTY: return 36;
    case ASPECTXY: return 51;
    case BLTALIGNMENT: return 0;
    case SHADEBLENDCAPS: return 0;
    case COLORMGMTCAPS: return 0;
    default: return 0;
    }
}

int SetMapMode(HDC hdc, int iMode)
{
    if (!mygdi_valid_map_mode(iMode)) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return 0; }
    int old = dc->mapMode;
    dc->mapMode = iMode;
    if (iMode == MM_ISOTROPIC || iMode == MM_ANISOTROPIC) {
        dc->viewportExt.cx = 1; dc->viewportExt.cy = 1;
        dc->windowExt.cx = 1; dc->windowExt.cy = 1;
    }
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return old;
}

int GetMapMode(HDC hdc)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    int mode = dc ? dc->mapMode : 0;
    pthread_mutex_unlock(&g_GdiLock);
    if (!mode) SetLastError(ERROR_INVALID_HANDLE);
    return mode;
}

BOOL SetViewportOrgEx(HDC hdc, int x, int y, LPPOINT lppt)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    if (lppt) *lppt = dc->viewportOrg;
    dc->viewportOrg.x = x; dc->viewportOrg.y = y;
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL GetViewportOrgEx(HDC hdc, LPPOINT lppt)
{
    if (!lppt) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    *lppt = dc->viewportOrg;
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL OffsetViewportOrgEx(HDC hdc, int x, int y, LPPOINT lppt)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    if (lppt) *lppt = dc->viewportOrg;
    dc->viewportOrg.x += x; dc->viewportOrg.y += y;
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL SetWindowOrgEx(HDC hdc, int x, int y, LPPOINT lppt)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    if (lppt) *lppt = dc->windowOrg;
    dc->windowOrg.x = x; dc->windowOrg.y = y;
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL GetWindowOrgEx(HDC hdc, LPPOINT lppt)
{
    if (!lppt) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    *lppt = dc->windowOrg;
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL OffsetWindowOrgEx(HDC hdc, int x, int y, LPPOINT lppt)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    if (lppt) *lppt = dc->windowOrg;
    dc->windowOrg.x += x; dc->windowOrg.y += y;
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

static BOOL mygdi_map_extents_mutable(int mode);
BOOL SetViewportExtEx(HDC hdc, int x, int y, LPSIZE lpsz)
{
    if (!x || !y) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    if (lpsz) *lpsz = dc->viewportExt;
    if (mygdi_map_extents_mutable(dc->mapMode)) { dc->viewportExt.cx = x; dc->viewportExt.cy = y; }
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL GetViewportExtEx(HDC hdc, LPSIZE lpsz)
{
    if (!lpsz) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    *lpsz = dc->viewportExt;
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

/* v1111: mapper/layout compatibility state for canonical GDI. */
BOOL GetAspectRatioFilterEx(HDC hdc, LPSIZE lpsize)
{
    if (!lpsize) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    int x = GetDeviceCaps(hdc, ASPECTX);
    int y = GetDeviceCaps(hdc, ASPECTY);
    if (!x) x = 36;
    if (!y) y = 36;
    lpsize->cx = x;
    lpsize->cy = y;
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

DWORD SetMapperFlags(HDC hdc, DWORD flags)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return GDI_ERROR; }
    DWORD old = dc->mapperFlags;
    dc->mapperFlags = flags;
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return old;
}

DWORD GetLayout(HDC hdc)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    DWORD out = dc ? dc->layout : GDI_ERROR;
    pthread_mutex_unlock(&g_GdiLock);
    if (out == GDI_ERROR) SetLastError(ERROR_INVALID_HANDLE);
    else SetLastError(ERROR_SUCCESS);
    return out;
}

DWORD SetLayout(HDC hdc, DWORD layout)
{
    const DWORD valid = LAYOUT_RTL | LAYOUT_BTT | LAYOUT_VBH | LAYOUT_BITMAPORIENTATIONPRESERVED;
    if (layout & ~valid) { SetLastError(ERROR_INVALID_PARAMETER); return GDI_ERROR; }
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return GDI_ERROR; }
    DWORD old = dc->layout;
    dc->layout = layout;
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return old;
}

BOOL SetWindowExtEx(HDC hdc, int x, int y, LPSIZE lpsz)
{
    if (!x || !y) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    if (lpsz) *lpsz = dc->windowExt;
    if (mygdi_map_extents_mutable(dc->mapMode)) { dc->windowExt.cx = x; dc->windowExt.cy = y; }
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL GetWindowExtEx(HDC hdc, LPSIZE lpsz)
{
    if (!lpsz) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    *lpsz = dc->windowExt;
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL ScaleViewportExtEx(HDC hdc, int xn, int xd, int yn, int yd, LPSIZE lpsz)
{
    if (!xd || !yd) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    if (lpsz) *lpsz = dc->viewportExt;
    if (mygdi_map_extents_mutable(dc->mapMode)) {
        dc->viewportExt.cx = (dc->viewportExt.cx * xn) / xd;
        dc->viewportExt.cy = (dc->viewportExt.cy * yn) / yd;
        if (!dc->viewportExt.cx) dc->viewportExt.cx = 1;
        if (!dc->viewportExt.cy) dc->viewportExt.cy = 1;
    }
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL ScaleWindowExtEx(HDC hdc, int xn, int xd, int yn, int yd, LPSIZE lpsz)
{
    if (!xd || !yd) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    if (lpsz) *lpsz = dc->windowExt;
    if (mygdi_map_extents_mutable(dc->mapMode)) {
        dc->windowExt.cx = (dc->windowExt.cx * xn) / xd;
        dc->windowExt.cy = (dc->windowExt.cy * yn) / yd;
        if (!dc->windowExt.cx) dc->windowExt.cx = 1;
        if (!dc->windowExt.cy) dc->windowExt.cy = 1;
    }
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

int SetGraphicsMode(HDC hdc, int iMode)
{
    if (iMode != GM_COMPATIBLE && iMode != GM_ADVANCED) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return 0; }
    int old = dc->graphicsMode;
    dc->graphicsMode = iMode;
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return old;
}

int GetGraphicsMode(HDC hdc)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    int mode = dc ? dc->graphicsMode : 0;
    pthread_mutex_unlock(&g_GdiLock);
    if (!mode) SetLastError(ERROR_INVALID_HANDLE);
    return mode;
}

BOOL SetWorldTransform(HDC hdc, const XFORM* lpxf)
{
    if (!lpxf) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    if (dc->graphicsMode != GM_ADVANCED) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    dc->world = *lpxf;
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL GetWorldTransform(HDC hdc, XFORM* lpxf)
{
    if (!lpxf) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    *lpxf = dc->world;
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

static XFORM mygdi_xform_multiply(const XFORM* a, const XFORM* b)
{
    XFORM r;
    r.eM11 = a->eM11 * b->eM11 + a->eM12 * b->eM21;
    r.eM12 = a->eM11 * b->eM12 + a->eM12 * b->eM22;
    r.eM21 = a->eM21 * b->eM11 + a->eM22 * b->eM21;
    r.eM22 = a->eM21 * b->eM12 + a->eM22 * b->eM22;
    r.eDx  = a->eDx  * b->eM11 + a->eDy  * b->eM21 + b->eDx;
    r.eDy  = a->eDx  * b->eM12 + a->eDy  * b->eM22 + b->eDy;
    return r;
}

BOOL ModifyWorldTransform(HDC hdc, const XFORM* lpxf, DWORD mode)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    if (dc->graphicsMode != GM_ADVANCED) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    switch (mode) {
    case MWT_IDENTITY:
        mygdi_identity_xform(&dc->world);
        break;
    case MWT_SET:
        if (!lpxf) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
        dc->world = *lpxf;
        break;
    case MWT_LEFTMULTIPLY:
        if (!lpxf) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
        dc->world = mygdi_xform_multiply(lpxf, &dc->world);
        break;
    case MWT_RIGHTMULTIPLY:
        if (!lpxf) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
        dc->world = mygdi_xform_multiply(&dc->world, lpxf);
        break;
    default:
        pthread_mutex_unlock(&g_GdiLock);
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}


static int mygdi_round_to_int(float v)
{
    return (int)(v >= 0.0f ? v + 0.5f : v - 0.5f);
}

static void mygdi_map_scale(int mode, float* sx, float* sy)
{
    float x = 1.0f, y = 1.0f;
    switch (mode) {
    case MM_TEXT:      x = 1.0f;        y = 1.0f;        break;
    case MM_LOMETRIC:  x = 96.0f/254.0f;  y = -96.0f/254.0f;  break;
    case MM_HIMETRIC:  x = 96.0f/2540.0f; y = -96.0f/2540.0f; break;
    case MM_LOENGLISH: x = 96.0f/100.0f;  y = -96.0f/100.0f;  break;
    case MM_HIENGLISH: x = 96.0f/1000.0f; y = -96.0f/1000.0f; break;
    case MM_TWIPS:     x = 96.0f/1440.0f; y = -96.0f/1440.0f; break;
    case MM_ISOTROPIC:
    case MM_ANISOTROPIC:
    default:           x = 1.0f;        y = 1.0f;        break;
    }
    if (sx) *sx = x;
    if (sy) *sy = y;
}

static BOOL mygdi_map_extents_mutable(int mode)
{
    return mode == MM_ISOTROPIC || mode == MM_ANISOTROPIC;
}

static void mygdi_effective_map_scale(const MyGdiDCObj* dc, float* sx, float* sy)
{
    if (dc && mygdi_map_extents_mutable(dc->mapMode)) {
        float x = dc->windowExt.cx ? ((float)dc->viewportExt.cx / (float)dc->windowExt.cx) : 1.0f;
        float y = dc->windowExt.cy ? ((float)dc->viewportExt.cy / (float)dc->windowExt.cy) : 1.0f;
        if (sx) *sx = x;
        if (sy) *sy = y;
        return;
    }
    mygdi_map_scale(dc ? dc->mapMode : MM_TEXT, sx, sy);
}

static BOOL mygdi_inverse_world(const XFORM* xf, float* x, float* y)
{
    if (!xf || !x || !y) return FALSE;
    float det = xf->eM11 * xf->eM22 - xf->eM12 * xf->eM21;
    if (det > -0.000001f && det < 0.000001f) return FALSE;
    float tx = *x - xf->eDx;
    float ty = *y - xf->eDy;
    float nx = (tx * xf->eM22 - ty * xf->eM21) / det;
    float ny = (ty * xf->eM11 - tx * xf->eM12) / det;
    *x = nx;
    *y = ny;
    return TRUE;
}

/* Caller already owns g_GdiLock.  Drawing paths must not route back through
   public LPtoDP here: LPtoDP takes the same non-recursive lock. */
static POINT mygdi_lp_to_dp_point_locked(const MyGdiDCObj* dc, int x, int y)
{
    POINT mapped = { x, y };
    if (!dc) return mapped;

    float mappedX = (float)x;
    float mappedY = (float)y;
    if (dc->graphicsMode == GM_ADVANCED) {
        float transformedX = mappedX * dc->world.eM11 +
                             mappedY * dc->world.eM21 + dc->world.eDx;
        float transformedY = mappedX * dc->world.eM12 +
                             mappedY * dc->world.eM22 + dc->world.eDy;
        mappedX = transformedX;
        mappedY = transformedY;
    }

    float scaleX = 1.0f;
    float scaleY = 1.0f;
    mygdi_effective_map_scale(dc, &scaleX, &scaleY);
    mapped.x = mygdi_round_to_int((float)dc->viewportOrg.x +
                                  (mappedX - (float)dc->windowOrg.x) * scaleX);
    mapped.y = mygdi_round_to_int((float)dc->viewportOrg.y +
                                  (mappedY - (float)dc->windowOrg.y) * scaleY);
    return mapped;
}

BOOL LPtoDP(HDC hdc, LPPOINT lppt, int c)
{
    if (!lppt || c < 0) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (c == 0) { SetLastError(ERROR_SUCCESS); return TRUE; }
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    int mapMode = dc->mapMode;
    POINT viewportOrg = dc->viewportOrg;
    POINT windowOrg = dc->windowOrg;
    int graphicsMode = dc->graphicsMode;
    XFORM world = dc->world;
    SIZE viewportExt = dc->viewportExt;
    SIZE windowExt = dc->windowExt;
    MyGdiDCObj mapSnapshot; memset(&mapSnapshot, 0, sizeof(mapSnapshot));
    mapSnapshot.mapMode = mapMode; mapSnapshot.viewportExt = viewportExt; mapSnapshot.windowExt = windowExt;
    pthread_mutex_unlock(&g_GdiLock);
    float sx, sy;
    mygdi_effective_map_scale(&mapSnapshot, &sx, &sy);
    for (int i = 0; i < c; ++i) {
        float x = (float)lppt[i].x;
        float y = (float)lppt[i].y;
        if (graphicsMode == GM_ADVANCED) {
            float tx = x * world.eM11 + y * world.eM21 + world.eDx;
            float ty = x * world.eM12 + y * world.eM22 + world.eDy;
            x = tx; y = ty;
        }
        lppt[i].x = mygdi_round_to_int((float)viewportOrg.x + (x - (float)windowOrg.x) * sx);
        lppt[i].y = mygdi_round_to_int((float)viewportOrg.y + (y - (float)windowOrg.y) * sy);
    }
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL DPtoLP(HDC hdc, LPPOINT lppt, int c)
{
    if (!lppt || c < 0) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (c == 0) { SetLastError(ERROR_SUCCESS); return TRUE; }
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    int mapMode = dc->mapMode;
    POINT viewportOrg = dc->viewportOrg;
    POINT windowOrg = dc->windowOrg;
    int graphicsMode = dc->graphicsMode;
    XFORM world = dc->world;
    SIZE viewportExt = dc->viewportExt;
    SIZE windowExt = dc->windowExt;
    MyGdiDCObj mapSnapshot; memset(&mapSnapshot, 0, sizeof(mapSnapshot));
    mapSnapshot.mapMode = mapMode; mapSnapshot.viewportExt = viewportExt; mapSnapshot.windowExt = windowExt;
    pthread_mutex_unlock(&g_GdiLock);
    float sx, sy;
    mygdi_effective_map_scale(&mapSnapshot, &sx, &sy);
    if (sx > -0.000001f && sx < 0.000001f) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (sy > -0.000001f && sy < 0.000001f) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    for (int i = 0; i < c; ++i) {
        float x = ((float)lppt[i].x - (float)viewportOrg.x) / sx + (float)windowOrg.x;
        float y = ((float)lppt[i].y - (float)viewportOrg.y) / sy + (float)windowOrg.y;
        if (graphicsMode == GM_ADVANCED) {
            if (!mygdi_inverse_world(&world, &x, &y)) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
        }
        lppt[i].x = mygdi_round_to_int(x);
        lppt[i].y = mygdi_round_to_int(y);
    }
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL StretchBlt(HDC hdcDest, int xDest, int yDest, int wDest, int hDest,
                HDC hdcSrc, int xSrc, int ySrc, int wSrc, int hSrc, DWORD rop)
{
    unsigned rop8 = 0;
    if (!mygdi_bitblt_rop8(rop, &rop8) || wDest == 0 || hDest == 0 || wSrc == 0 || hSrc == 0) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    RECT logicalDst = { xDest, yDest, xDest + wDest, yDest + hDest };
    RECT deviceDst = mygdi_public_lp_to_dp_rect(hdcDest, &logicalDst);
    xDest = (int)deviceDst.left;
    yDest = (int)deviceDst.top;
    wDest = (int)(deviceDst.right - deviceDst.left);
    hDest = (int)(deviceDst.bottom - deviceDst.top);
    if (wDest == 0 || hDest == 0) return TRUE;

    int dstW = mygdi_abs_i(wDest);
    int dstH = mygdi_abs_i(hDest);
    int srcW = mygdi_abs_i(wSrc);
    int srcH = mygdi_abs_i(hSrc);
    if (dstW <= 0 || dstH <= 0 || srcW <= 0 || srcH <= 0) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    int dstLeft = wDest < 0 ? xDest + wDest : xDest;
    int dstTop  = hDest < 0 ? yDest + hDest : yDest;
    int srcLeft = wSrc < 0 ? xSrc + wSrc : xSrc;
    int srcTop  = hSrc < 0 ? ySrc + hSrc : ySrc;
    int mirrorX = mygdi_sgn_i(wDest) != mygdi_sgn_i(wSrc);
    int mirrorY = mygdi_sgn_i(hDest) != mygdi_sgn_i(hSrc);

    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dst = mygdi_find_dc_locked(hdcDest);
    MyGdiDCObj* src = mygdi_find_dc_locked(hdcSrc);
    MyGdiBitmapObj* sb = src ? mygdi_selected_bitmap_locked(src) : NULL;
    if (!dst || !src || !src->memoryDc || !sb || !sb->pixels) {
        pthread_mutex_unlock(&g_GdiLock);
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    if (srcLeft < 0 || srcTop < 0 || srcLeft + srcW > sb->width || srcTop + srcH > sb->height) {
        pthread_mutex_unlock(&g_GdiLock);
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    COLORREF brushColor = RGB(0,0,0);
    MyGdiBrushObj* br = mygdi_find_brush_locked(dst->selectedBrush);
    if (br) brushColor = br->color;

    if (dst->memoryDc) {
        MyGdiBitmapObj* db = mygdi_selected_bitmap_locked(dst);
        if (!db || !db->pixels) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
        for (int dy = 0; dy < dstH; ++dy) {
            int ty = dstTop + dy;
            if (ty < 0 || ty >= db->height) continue;
            int sy = mygdi_map_stretch_axis(dy, dstH, srcTop, srcH, mirrorY);
            for (int dx = 0; dx < dstW; ++dx) {
                int tx = dstLeft + dx;
                if (tx < 0 || tx >= db->width) continue;
                if (!mygdi_dc_allows_point_locked(dst, tx, ty)) continue;
                int sx = mygdi_map_stretch_axis(dx, dstW, srcLeft, srcW, mirrorX);
                COLORREF srcPix = mygdi_get_pixel_bitmap(sb, sx, sy);
                COLORREF dstPix = mygdi_get_pixel_bitmap(db, tx, ty);
                mygdi_set_pixel_bitmap(db, tx, ty, mygdi_apply_rop3(rop8, dstPix, srcPix, brushColor));
            }
        }
        { RECT dirty = { dstLeft, dstTop, dstLeft + dstW, dstTop + dstH }; mygdi_sync_bitmap_surface_locked(db, &dirty); }
        pthread_mutex_unlock(&g_GdiLock);
        return TRUE;
    }

    COLORREF* snap = (COLORREF*)malloc((size_t)dstW * (size_t)dstH * sizeof(COLORREF));
    if (!snap) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    for (int dy = 0; dy < dstH; ++dy) {
        int sy = mygdi_map_stretch_axis(dy, dstH, srcTop, srcH, mirrorY);
        for (int dx = 0; dx < dstW; ++dx) {
            int sx = mygdi_map_stretch_axis(dx, dstW, srcLeft, srcW, mirrorX);
            snap[dy * dstW + dx] = mygdi_get_pixel_bitmap(sb, sx, sy);
        }
    }
    RECT dstRc = { dstLeft, dstTop, dstLeft + dstW, dstTop + dstH };
    int surfaceOk = 1;
    if (dst->targetSurface)
        surfaceOk = _GdiSurfaceRop3Pixels(dst->targetSurface, &dstRc, snap, dstW, dstH,
                                          (DWORD)(dstW * (int)sizeof(COLORREF)), rop, brushColor) ? 1 : 0;
    int cmdOk = mygdi_append_blit_locked(dst->hwnd, &dstRc, 0, 0, dstW, dstH, snap, rop, brushColor);
    free(snap);
    pthread_mutex_unlock(&g_GdiLock);
    if (!cmdOk || !surfaceOk) SetLastError(ERROR_INVALID_HANDLE);
    return (cmdOk && surfaceOk) ? TRUE : FALSE;
}

int StretchDIBits(HDC hdc, int xDest, int yDest, int DestWidth, int DestHeight,
                  int xSrc, int ySrc, int SrcWidth, int SrcHeight,
                  const void* lpBits, const BITMAPINFO* lpbmi, UINT iUsage, DWORD rop)
{
    unsigned rop8 = 0;
    if (!mygdi_bitblt_rop8(rop, &rop8) || !lpBits || !lpbmi || DestWidth <= 0 || DestHeight <= 0 || SrcWidth <= 0 || SrcHeight <= 0) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return (int)GDI_ERROR;
    }
    (void)rop8;
    int dibWidth = 0, dibHeight = 0, dibTopDown = 0;
    int srcBpp = 32;
    const BYTE* srcBits = (const BYTE*)lpBits;
    BYTE* converted = NULL;

    const BITMAPINFOHEADER* bih = &lpbmi->bmiHeader;
    if (bih->biSize == sizeof(BITMAPINFOHEADER) && iUsage == DIB_RGB_COLORS &&
        bih->biWidth > 0 && bih->biHeight != 0 && (bih->biPlanes == 0 || bih->biPlanes == 1) &&
        bih->biCompression == BI_RGB && (bih->biBitCount == 8 || bih->biBitCount == 32)) {
        dibWidth = (int)bih->biWidth;
        dibHeight = mygdi_dib_abs_height(bih->biHeight);
        dibTopDown = bih->biHeight < 0;
        srcBpp = (int)bih->biBitCount;
    } else if (!mygdi_validate_dib32_bmi(lpbmi, iUsage, 1, &dibWidth, &dibHeight, &dibTopDown)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return (int)GDI_ERROR;
    }
    if (dibWidth <= 0 || dibHeight <= 0 || dibWidth > 8192 || dibHeight > 8192 ||
        xSrc < 0 || ySrc < 0 || xSrc + SrcWidth > dibWidth || ySrc + SrcHeight > dibHeight) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return (int)GDI_ERROR;
    }

    if (srcBpp == 8) {
        int stride32 = mygdi_dib_stride_32(dibWidth);
        converted = (BYTE*)calloc((size_t)stride32 * (size_t)dibHeight, 1u);
        if (!converted) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return (int)GDI_ERROR; }
        for (int y = 0; y < dibHeight; ++y) {
            BYTE* row = converted + (size_t)y * (size_t)stride32;
            for (int x = 0; x < dibWidth; ++x) {
                COLORREF c = mygdi_dib8_read_logical_pixel((const BYTE*)lpBits, lpbmi, iUsage, dibWidth, dibHeight, dibTopDown, x, y);
                if (c == CLR_INVALID) c = RGB(0,0,0);
                mygdi_dib32_write_color(row, x, c);
            }
        }
        srcBits = converted;
        dibTopDown = 1;
    }

    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); free(converted); SetLastError(ERROR_INVALID_HANDLE); return (int)GDI_ERROR; }
    COLORREF brushColor = RGB(0,0,0);
    MyGdiBrushObj* br = mygdi_find_brush_locked(dc->selectedBrush);
    if (br) brushColor = br->color;
    int ok = mygdi_stretch_dibbits_locked(dc, xDest, yDest, DestWidth, DestHeight,
                                          xSrc, ySrc, SrcWidth, SrcHeight,
                                          srcBits, dibWidth, dibHeight, dibTopDown,
                                          rop, brushColor);
    pthread_mutex_unlock(&g_GdiLock);
    free(converted);
    if (!ok) { SetLastError(ERROR_INVALID_HANDLE); return (int)GDI_ERROR; }
    return SrcHeight;
}

int SetDIBitsToDevice(HDC hdc, int xDest, int yDest, DWORD dwWidth, DWORD dwHeight,
                      int xSrc, int ySrc, UINT uStartScan, UINT cScanLines,
                      const void* lpvBits, const BITMAPINFO* lpbmi, UINT fuColorUse)
{
    if (dwWidth > 0x7fffffffu || dwHeight > 0x7fffffffu || cScanLines == 0) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return (int)GDI_ERROR;
    }
    (void)uStartScan;
    return StretchDIBits(hdc, xDest, yDest, (int)dwWidth, (int)dwHeight,
                         xSrc, ySrc, (int)dwWidth, (int)cScanLines,
                         lpvBits, lpbmi, fuColorUse, SRCCOPY);
}


BOOL AlphaBlend(HDC hdcDest, int xoriginDest, int yoriginDest, int wDest, int hDest,
                HDC hdcSrc, int xoriginSrc, int yoriginSrc, int wSrc, int hSrc,
                BLENDFUNCTION ftn)
{
    if (ftn.BlendOp != AC_SRC_OVER || ftn.BlendFlags != 0 ||
        (ftn.AlphaFormat != 0 && ftn.AlphaFormat != AC_SRC_ALPHA) ||
        wDest <= 0 || hDest <= 0 || wSrc <= 0 || hSrc <= 0) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dst = mygdi_find_dc_locked(hdcDest);
    MyGdiDCObj* src = mygdi_find_dc_locked(hdcSrc);
    MyGdiBitmapObj* sb = src ? mygdi_selected_bitmap_locked(src) : NULL;
    if (!dst || !src || !src->memoryDc || !sb || !sb->pixels ||
        xoriginSrc < 0 || yoriginSrc < 0 || xoriginSrc + wSrc > sb->width || yoriginSrc + hSrc > sb->height) {
        pthread_mutex_unlock(&g_GdiLock);
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }

    int useSrcAlpha = (ftn.AlphaFormat & AC_SRC_ALPHA) ? 1 : 0;
    if (dst->memoryDc) {
        MyGdiBitmapObj* db = mygdi_selected_bitmap_locked(dst);
        if (!db || !db->pixels) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
        for (int dy = 0; dy < hDest; ++dy) {
            int ty = yoriginDest + dy;
            if (ty < 0 || ty >= db->height) continue;
            int sy = mygdi_map_stretch_axis(dy, hDest, yoriginSrc, hSrc, 0);
            for (int dx = 0; dx < wDest; ++dx) {
                int tx = xoriginDest + dx;
                if (tx < 0 || tx >= db->width) continue;
                if (!mygdi_dc_allows_point_locked(dst, tx, ty)) continue;
                int sx = mygdi_map_stretch_axis(dx, wDest, xoriginSrc, wSrc, 0);
                COLORREF srcPix = mygdi_get_pixel_bitmap(sb, sx, sy);
                COLORREF dstPix = mygdi_get_pixel_bitmap(db, tx, ty);
                mygdi_set_pixel_bitmap(db, tx, ty, mygdi_alpha_blend_pixel(dstPix, srcPix, ftn.SourceConstantAlpha, useSrcAlpha));
            }
        }
        { RECT dirty = { xoriginDest, yoriginDest, xoriginDest + wDest, yoriginDest + hDest }; mygdi_sync_bitmap_surface_locked(db, &dirty); }
        pthread_mutex_unlock(&g_GdiLock);
        return TRUE;
    }

    COLORREF* snap = (COLORREF*)malloc((size_t)wDest * (size_t)hDest * sizeof(COLORREF));
    if (!snap) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    for (int dy = 0; dy < hDest; ++dy) {
        int sy = mygdi_map_stretch_axis(dy, hDest, yoriginSrc, hSrc, 0);
        for (int dx = 0; dx < wDest; ++dx) {
            int sx = mygdi_map_stretch_axis(dx, wDest, xoriginSrc, wSrc, 0);
            snap[dy * wDest + dx] = mygdi_get_pixel_bitmap(sb, sx, sy);
        }
    }
    RECT dstRc = { xoriginDest, yoriginDest, xoriginDest + wDest, yoriginDest + hDest };
    int surfaceOk = 1;
    if (dst->targetSurface)
        surfaceOk = _GdiSurfaceAlphaPixels(dst->targetSurface, &dstRc, snap, wDest, hDest,
                                           (DWORD)(wDest * (int)sizeof(COLORREF)),
                                           ftn.SourceConstantAlpha, useSrcAlpha ? TRUE : FALSE) ? 1 : 0;
    int cmdOk = mygdi_append_blit_locked(dst->hwnd, &dstRc, 0, 0, wDest, hDest, snap, SRCCOPY, RGB(0,0,0));
    free(snap);
    pthread_mutex_unlock(&g_GdiLock);
    if (!cmdOk || !surfaceOk) SetLastError(ERROR_INVALID_HANDLE);
    return (cmdOk && surfaceOk) ? TRUE : FALSE;
}

BOOL TransparentBlt(HDC hdcDest, int xoriginDest, int yoriginDest, int wDest, int hDest,
                    HDC hdcSrc, int xoriginSrc, int yoriginSrc, int wSrc, int hSrc,
                    UINT crTransparent)
{
    if (wDest <= 0 || hDest <= 0 || wSrc <= 0 || hSrc <= 0) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dst = mygdi_find_dc_locked(hdcDest);
    MyGdiDCObj* src = mygdi_find_dc_locked(hdcSrc);
    MyGdiBitmapObj* sb = src ? mygdi_selected_bitmap_locked(src) : NULL;
    if (!dst || !src || !src->memoryDc || !sb || !sb->pixels ||
        xoriginSrc < 0 || yoriginSrc < 0 || xoriginSrc + wSrc > sb->width || yoriginSrc + hSrc > sb->height) {
        pthread_mutex_unlock(&g_GdiLock);
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }

    COLORREF key = ((COLORREF)crTransparent) & 0x00ffffffu;
    if (dst->memoryDc) {
        MyGdiBitmapObj* db = mygdi_selected_bitmap_locked(dst);
        if (!db || !db->pixels) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
        for (int dy = 0; dy < hDest; ++dy) {
            int ty = yoriginDest + dy;
            if (ty < 0 || ty >= db->height) continue;
            int sy = mygdi_map_stretch_axis(dy, hDest, yoriginSrc, hSrc, 0);
            for (int dx = 0; dx < wDest; ++dx) {
                int tx = xoriginDest + dx;
                if (tx < 0 || tx >= db->width) continue;
                if (!mygdi_dc_allows_point_locked(dst, tx, ty)) continue;
                int sx = mygdi_map_stretch_axis(dx, wDest, xoriginSrc, wSrc, 0);
                COLORREF srcPix = mygdi_get_pixel_bitmap(sb, sx, sy);
                if ((srcPix & 0x00ffffffu) == key) continue;
                mygdi_set_pixel_bitmap(db, tx, ty, srcPix);
            }
        }
        { RECT dirty = { xoriginDest, yoriginDest, xoriginDest + wDest, yoriginDest + hDest }; mygdi_sync_bitmap_surface_locked(db, &dirty); }
        pthread_mutex_unlock(&g_GdiLock);
        return TRUE;
    }

    COLORREF* snap = (COLORREF*)malloc((size_t)wDest * (size_t)hDest * sizeof(COLORREF));
    if (!snap) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    for (int dy = 0; dy < hDest; ++dy) {
        int sy = mygdi_map_stretch_axis(dy, hDest, yoriginSrc, hSrc, 0);
        for (int dx = 0; dx < wDest; ++dx) {
            int sx = mygdi_map_stretch_axis(dx, wDest, xoriginSrc, wSrc, 0);
            snap[dy * wDest + dx] = mygdi_get_pixel_bitmap(sb, sx, sy);
        }
    }
    RECT dstRc = { xoriginDest, yoriginDest, xoriginDest + wDest, yoriginDest + hDest };
    int surfaceOk = 1;
    if (dst->targetSurface)
        surfaceOk = _GdiSurfaceTransparentPixels(dst->targetSurface, &dstRc, snap, wDest, hDest,
                                                 (DWORD)(wDest * (int)sizeof(COLORREF)), key) ? 1 : 0;
    int cmdOk = mygdi_append_blit_locked(dst->hwnd, &dstRc, 0, 0, wDest, hDest, snap, SRCCOPY, RGB(0,0,0));
    free(snap);
    pthread_mutex_unlock(&g_GdiLock);
    if (!cmdOk || !surfaceOk) SetLastError(ERROR_INVALID_HANDLE);
    return (cmdOk && surfaceOk) ? TRUE : FALSE;
}


/* v1084: SetPixel/GetPixel are public logical-coordinate APIs.  The raw
 * device-pixel helper stays available to line/ellipse rasterizers after they
 * have already consumed LPtoDP, so transformed polyline paths do not get the
 * mapping twice. */
COLORREF GdiCanonicalSetDevicePixel(HDC hdc, int x, int y, COLORREF color)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    COLORREF out = CLR_INVALID;
    if (dc && dc->memoryDc) {
        MyGdiBitmapObj* bmp = mygdi_selected_bitmap_locked(dc);
        if (bmp && x >= 0 && y >= 0 && x < bmp->width && y < bmp->height) {
            mygdi_set_pixel_bitmap(bmp, x, y, color);
            if (dc->targetSurface) { RECT dirty = { x, y, x + 1, y + 1 }; _GdiSurfaceUploadPixels(dc->targetSurface, &dirty, bmp->pixels, (DWORD)bmp->widthBytes); }
            out = mygdi_canonical_color(color);
        }
    } else if (dc && dc->targetSurface && mygdi_dc_allows_point_locked(dc, x, y)) {
        RECT dirty = { x, y, x + 1, y + 1 };
        if (_GdiSurfaceFillRect(dc->targetSurface, &dirty, color))
            out = mygdi_canonical_color(color);
    }
    pthread_mutex_unlock(&g_GdiLock);
    return out;
}

COLORREF SetPixel(HDC hdc, int x, int y, COLORREF color)
{
    POINT dp = mygdi_public_lp_to_dp_point(hdc, x, y);
    return GdiCanonicalSetDevicePixel(hdc, dp.x, dp.y, color);
}

COLORREF GetPixel(HDC hdc, int x, int y)
{
    POINT dp = mygdi_public_lp_to_dp_point(hdc, x, y);
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    COLORREF out = CLR_INVALID;
    if (dc && dc->memoryDc) out = mygdi_get_pixel_bitmap(mygdi_selected_bitmap_locked(dc), dp.x, dp.y);
    pthread_mutex_unlock(&g_GdiLock);
    return out == CLR_INVALID ? CLR_INVALID : mygdi_canonical_color(out);
}

int SetROP2(HDC hdc, int rop2)
{
    if (rop2 < R2_BLACK || rop2 > R2_WHITE) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return 0; }
    int old = dc->rop2;
    dc->rop2 = rop2;
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return old;
}

int GetROP2(HDC hdc)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    int out = dc ? dc->rop2 : 0;
    pthread_mutex_unlock(&g_GdiLock);
    if (!out) SetLastError(ERROR_INVALID_HANDLE); else SetLastError(ERROR_SUCCESS);
    return out;
}

BOOL SetBrushOrgEx(HDC hdc, int x, int y, LPPOINT lppt)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    if (lppt) *lppt = dc->brushOrg;
    dc->brushOrg.x = x;
    dc->brushOrg.y = y;
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL GetBrushOrgEx(HDC hdc, LPPOINT lppt)
{
    if (!lppt) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    *lppt = dc->brushOrg;
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

COLORREF SetDCPenColor(HDC hdc, COLORREF color)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return CLR_INVALID; }
    COLORREF old = dc->dcPenColor;
    dc->dcPenColor = mygdi_canonical_color(color);
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return old;
}

COLORREF GetDCPenColor(HDC hdc)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    COLORREF out = dc ? dc->dcPenColor : CLR_INVALID;
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(out == CLR_INVALID ? ERROR_INVALID_HANDLE : ERROR_SUCCESS);
    return out;
}

COLORREF SetDCBrushColor(HDC hdc, COLORREF color)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return CLR_INVALID; }
    COLORREF old = dc->dcBrushColor;
    dc->dcBrushColor = mygdi_canonical_color(color);
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return old;
}

COLORREF GetDCBrushColor(HDC hdc)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    COLORREF out = dc ? dc->dcBrushColor : CLR_INVALID;
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(out == CLR_INVALID ? ERROR_INVALID_HANDLE : ERROR_SUCCESS);
    return out;
}

BOOL BitBlt(HDC hdcDest, int xDest, int yDest, int w, int h, HDC hdcSrc, int xSrc, int ySrc, DWORD rop)
{
    unsigned rop8 = 0;
    if (!mygdi_bitblt_rop8(rop, &rop8) || w <= 0 || h <= 0) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    RECT logicalDst = { xDest, yDest, xDest + w, yDest + h };
    RECT deviceDst = mygdi_public_lp_to_dp_rect(hdcDest, &logicalDst);
    xDest = (int)deviceDst.left;
    yDest = (int)deviceDst.top;
    w = (int)(deviceDst.right - deviceDst.left);
    h = (int)(deviceDst.bottom - deviceDst.top);
    if (w <= 0 || h <= 0) return TRUE;
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dst = mygdi_find_dc_locked(hdcDest);
    MyGdiDCObj* src = mygdi_find_dc_locked(hdcSrc);
    MyGdiBitmapObj* sb = src ? mygdi_selected_bitmap_locked(src) : NULL;
    if (!dst || !src || !src->memoryDc || !sb || !sb->pixels) {
        pthread_mutex_unlock(&g_GdiLock);
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }

    COLORREF brushColor = RGB(0,0,0);
    MyGdiBrushObj* br = mygdi_find_brush_locked(dst->selectedBrush);
    if (br) brushColor = br->color;

    int copyW = w;
    int copyH = h;
    if (xSrc < 0) { xDest -= xSrc; copyW += xSrc; xSrc = 0; }
    if (ySrc < 0) { yDest -= ySrc; copyH += ySrc; ySrc = 0; }
    if (xSrc + copyW > sb->width) copyW = sb->width - xSrc;
    if (ySrc + copyH > sb->height) copyH = sb->height - ySrc;
    if (copyW <= 0 || copyH <= 0) { pthread_mutex_unlock(&g_GdiLock); return TRUE; }

    if (dst->memoryDc) {
        MyGdiBitmapObj* db = mygdi_selected_bitmap_locked(dst);
        if (!db || !db->pixels) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
        for (int yy = 0; yy < copyH; yy++) {
            int sy = ySrc + yy;
            int dy = yDest + yy;
            if (dy < 0 || dy >= db->height) continue;
            for (int xx = 0; xx < copyW; xx++) {
                int sx = xSrc + xx;
                int dx = xDest + xx;
                if (dx < 0 || dx >= db->width) continue;
                COLORREF srcPix = mygdi_get_pixel_bitmap(sb, sx, sy);
                COLORREF dstPix = mygdi_get_pixel_bitmap(db, dx, dy);
                mygdi_set_pixel_bitmap(db, dx, dy, mygdi_apply_rop3(rop8, dstPix, srcPix, brushColor));
            }
        }
        mygdi_sync_bitmap_surface_locked(db, NULL);
        pthread_mutex_unlock(&g_GdiLock);
        return TRUE;
    }

    RECT dstRc = { xDest, yDest, xDest + copyW, yDest + copyH };
    COLORREF* snap = (COLORREF*)malloc((size_t)copyW * (size_t)copyH * sizeof(COLORREF));
    if (!snap) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    for (int yy = 0; yy < copyH; yy++)
        for (int xx = 0; xx < copyW; xx++)
            snap[yy * copyW + xx] = mygdi_get_pixel_bitmap(sb, xSrc + xx, ySrc + yy);
    int surfaceOk = 1;
    if (dst->targetSurface && rop == SRCCOPY)
        surfaceOk = mygdi_surface_upload_snapshot_locked(dst->targetSurface, &dstRc, copyW, copyH, snap);
    int cmdOk = mygdi_append_blit_locked(dst->hwnd, &dstRc, 0, 0, copyW, copyH, snap, rop, brushColor);
    free(snap);
    pthread_mutex_unlock(&g_GdiLock);
    return (cmdOk && surfaceOk) ? TRUE : FALSE;
}




static int mygdi_intersect_rect_local(RECT* out, const RECT* a, const RECT* b)
{
    if (!out || !a || !b) return 0;
    out->left = a->left > b->left ? a->left : b->left;
    out->top = a->top > b->top ? a->top : b->top;
    out->right = a->right < b->right ? a->right : b->right;
    out->bottom = a->bottom < b->bottom ? a->bottom : b->bottom;
    if (out->right <= out->left || out->bottom <= out->top) {
        memset(out, 0, sizeof(*out));
        return 0;
    }
    return 1;
}

BOOL _GdiSubmitWindowSurfaceTransform(HWND hWnd, const RECT* lpDst, int clientW, int clientH, int zOrder)
{
    if (!hWnd || !lpDst) return FALSE;
    int w = clientW;
    int h = clientH;
    mygdi_clamp_surface_size(&w, &h);

    pthread_mutex_lock(&g_GdiLock);
    MyGdiWindowState* ws = mygdi_window_locked(hWnd, 0);
    if (!ws || !ws->surface || !_GdiSurfaceRenderSurface(ws->surface)) {
        if (ws && ws->surface && !_GdiSurfaceRenderSurface(ws->surface)) {
            ws->surface = 0;
            ws->surfaceW = 0;
            ws->surfaceH = 0;
        }
        pthread_mutex_unlock(&g_GdiLock);
        return FALSE;
    }

    if ((w > 0 && h > 0) && (ws->surfaceW != w || ws->surfaceH != h)) {
        _GdiSurfaceDestroy(ws->surface);
        ws->surface = 0;
        ws->surfaceW = 0;
        ws->surfaceH = 0;
        pthread_mutex_unlock(&g_GdiLock);
        return TRUE;
    }

    BOOL ok = _GdiSurfaceMoveLayer(ws->surface, lpDst, zOrder);
    pthread_mutex_unlock(&g_GdiLock);
    return ok;
}

BOOL MyGdiScrollWindowContent(HWND hWnd, int dx, int dy, const RECT* prcScroll, const RECT* prcClip)
{
    if (!hWnd) return FALSE;
    if (dx == 0 && dy == 0) return TRUE;

    RECT scroll = prcScroll ? *prcScroll : mygdi_default_update_rect();
    RECT clip = prcClip ? *prcClip : scroll;
    RECT effective;
    if (!mygdi_intersect_rect_local(&effective, &scroll, &clip)) return TRUE;

    pthread_mutex_lock(&g_GdiLock);
    int cmdIdx[MYGDI_MAX_COMMANDS];
    int cmdCount = mygdi_collect_command_indices_locked(hWnd, cmdIdx, MYGDI_MAX_COMMANDS);
    for (int ci = 0; ci < cmdCount; ++ci) {
        MyGdiCommand* c = &g_GdiCommands[cmdIdx[ci]];

        /* v158 command-buffer approximation of ScrollWindowEx's client bits:
           commands wholly inside the scroll source are translated by dx/dy.
           Partial commands are intentionally left for the invalidated uncovered
           region/WM_PAINT path until true retained content_refs/clipping regions land. */
        if (c->rc.left >= effective.left && c->rc.top >= effective.top &&
            c->rc.right <= effective.right && c->rc.bottom <= effective.bottom) {
            c->rc.left += dx;
            c->rc.right += dx;
            c->rc.top += dy;
            c->rc.bottom += dy;
        }
    }
    pthread_mutex_unlock(&g_GdiLock);
    return TRUE;
}

BOOL MyGdiGetHandleAudit(MYGDI_HANDLE_AUDIT* lpOut)
{
    if (!lpOut) return FALSE;
    memset(lpOut, 0, sizeof(*lpOut));
    lpOut->brush_slot_hits = __atomic_load_n(&g_GdiBrushSlotHits, __ATOMIC_RELAXED);
    lpOut->brush_hash_hits = __atomic_load_n(&g_GdiBrushHashHits, __ATOMIC_RELAXED);
    lpOut->brush_scan_hits = __atomic_load_n(&g_GdiBrushScanHits, __ATOMIC_RELAXED);
    lpOut->bitmap_slot_hits = __atomic_load_n(&g_GdiBitmapSlotHits, __ATOMIC_RELAXED);
    lpOut->bitmap_hash_hits = __atomic_load_n(&g_GdiBitmapHashHits, __ATOMIC_RELAXED);
    lpOut->bitmap_scan_hits = __atomic_load_n(&g_GdiBitmapScanHits, __ATOMIC_RELAXED);
    lpOut->region_slot_hits = __atomic_load_n(&g_GdiRegionSlotHits, __ATOMIC_RELAXED);
    lpOut->region_hash_hits = __atomic_load_n(&g_GdiRegionHashHits, __ATOMIC_RELAXED);
    lpOut->region_scan_hits = __atomic_load_n(&g_GdiRegionScanHits, __ATOMIC_RELAXED);
    lpOut->dc_slot_hits = __atomic_load_n(&g_GdiDcSlotHits, __ATOMIC_RELAXED);
    lpOut->dc_hash_hits = __atomic_load_n(&g_GdiDcHashHits, __ATOMIC_RELAXED);
    lpOut->dc_scan_hits = __atomic_load_n(&g_GdiDcScanHits, __ATOMIC_RELAXED);
    lpOut->window_slot_hits = __atomic_load_n(&g_GdiWindowSlotHits, __ATOMIC_RELAXED);
    lpOut->window_hash_hits = __atomic_load_n(&g_GdiWindowHashHits, __ATOMIC_RELAXED);
    lpOut->window_scan_hits = __atomic_load_n(&g_GdiWindowScanHits, __ATOMIC_RELAXED);
    return TRUE;
}


static DWORD mygdi_free_top_snapshot(int top)
{
    return top < 0 ? 0u : (DWORD)top;
}

BOOL MyGdiGetDamageAudit(MYGDI_DAMAGE_AUDIT* lpOut)
{
    if (!lpOut) return FALSE;
    memset(lpOut, 0, sizeof(*lpOut));
    lpOut->dirty_marks = __atomic_load_n(&g_GdiDirtyMarks, __ATOMIC_RELAXED);
    lpOut->dirty_coalesces = __atomic_load_n(&g_GdiDirtyCoalesces, __ATOMIC_RELAXED);
    lpOut->dirty_resets = __atomic_load_n(&g_GdiDirtyResets, __ATOMIC_RELAXED);
    lpOut->region_canonicalize_calls = __atomic_load_n(&g_GdiRegionCanonicalizeCalls, __ATOMIC_RELAXED);
    lpOut->region_fast_bounds = __atomic_load_n(&g_GdiRegionFastBounds, __ATOMIC_RELAXED);
    pthread_mutex_lock(&g_GdiLock);
    mygdi_free_init_locked();
    lpOut->brush_free_slots = mygdi_free_top_snapshot(g_GdiBrushFreeTop);
    lpOut->bitmap_free_slots = mygdi_free_top_snapshot(g_GdiBitmapFreeTop);
    lpOut->region_free_slots = mygdi_free_top_snapshot(g_GdiRegionFreeTop);
    lpOut->dc_free_slots = mygdi_free_top_snapshot(g_GdiDcFreeTop);
    lpOut->window_free_slots = mygdi_free_top_snapshot(g_GdiWindowFreeTop);
    lpOut->command_free_slots = mygdi_free_top_snapshot(g_GdiCommandFreeTop);
    pthread_mutex_unlock(&g_GdiLock);
    return TRUE;
}

BOOL MyGdiGetWindowState(HWND hWnd, MYGDI_WINDOW_SNAPSHOT* lpOut)
{
    if (!lpOut) return FALSE;
    memset(lpOut, 0, sizeof(*lpOut));
    pthread_mutex_lock(&g_GdiLock);
    MyGdiWindowState* ws = mygdi_window_locked(hWnd, 0);
    if (ws) {
        lpOut->dirty = ws->dirty;
        lpOut->paintPending = ws->paintPending;
        lpOut->erasePending = ws->erasePending;
        lpOut->internalPaint = ws->internalPaint;
        lpOut->dirtyRect = ws->dirtyRect;
        lpOut->invalidateSerial = ws->invalidateSerial;
        lpOut->postedPaints = ws->postedPaints;
        lpOut->coalescedInvalidates = ws->coalescedInvalidates;
    }
    pthread_mutex_unlock(&g_GdiLock);
    return ws ? TRUE : FALSE;
}

DWORD MyGdiGetBrushSelectedCount(HBRUSH hBrush)
{
    DWORD n = 0;
    pthread_mutex_lock(&g_GdiLock);
    MyGdiBrushObj* br = mygdi_find_brush_locked(hBrush);
    if (br) n = br->selectedCount;
    pthread_mutex_unlock(&g_GdiLock);
    return n;
}

void MyGdiBlitWindow(HWND hWnd, int clientX, int clientY, int clientW, int clientH, Framebuffer* fb)
{
    if (!fb || !hWnd) return;
    pthread_mutex_lock(&g_GdiLock);
    MyGdiCommand cmds[MYGDI_MAX_COMMANDS];
    int n = 0;
    int cmdIdx[MYGDI_MAX_COMMANDS];
    int cmdCount = mygdi_collect_command_indices_locked(hWnd, cmdIdx, MYGDI_MAX_COMMANDS);
    for (int ci = 0; ci < cmdCount && n < MYGDI_MAX_COMMANDS; ++ci) {
        int i = cmdIdx[ci];
        cmds[n] = g_GdiCommands[i];
        if (g_GdiCommands[i].type == MYGDI_CMD_BLIT && g_GdiCommands[i].blitPixels &&
            g_GdiCommands[i].blitW > 0 && g_GdiCommands[i].blitH > 0) {
            size_t bytes = (size_t)g_GdiCommands[i].blitW * (size_t)g_GdiCommands[i].blitH * sizeof(COLORREF);
            cmds[n].blitPixels = (COLORREF*)malloc(bytes);
            if (cmds[n].blitPixels) memcpy(cmds[n].blitPixels, g_GdiCommands[i].blitPixels, bytes);
        }
        n++;
    }
    pthread_mutex_unlock(&g_GdiLock);

    for (int i = 0; i < n; i++) {
        MyGdiCommand* c = &cmds[i];
        int x = clientX + (int)c->rc.left;
        int y = clientY + (int)c->rc.top;
        if (c->type == MYGDI_CMD_FILL) {
            int w = (int)(c->rc.right - c->rc.left);
            int h = (int)(c->rc.bottom - c->rc.top);
            if (x < clientX) { w -= (clientX - x); x = clientX; }
            if (y < clientY) { h -= (clientY - y); y = clientY; }
            if (x + w > clientX + clientW) w = clientX + clientW - x;
            if (y + h > clientY + clientH) h = clientY + clientH - y;
            if (w > 0 && h > 0) fb_rect(fb, x, y, w, h, mygdi_color(c->color));
        } else if (c->type == MYGDI_CMD_RECT) {
            int w = (int)(c->rc.right - c->rc.left);
            int h = (int)(c->rc.bottom - c->rc.top);
            if (w > 0 && h > 0) fb_rect_outline(fb, x, y, w, h, mygdi_color(c->color));
        } else if (c->type == MYGDI_CMD_TEXT) {
            if (x >= clientX && y >= clientY && x < clientX + clientW && y < clientY + clientH)
                font_draw_str(fb, x, y, c->text, mygdi_color(c->color));
        } else if (c->type == MYGDI_CMD_PATBLT) {
            int w = (int)(c->rc.right - c->rc.left);
            int h = (int)(c->rc.bottom - c->rc.top);
            int sx0 = 0, sy0 = 0;
            if (x < clientX) { sx0 = clientX - x; w -= sx0; x = clientX; }
            if (y < clientY) { sy0 = clientY - y; h -= sy0; y = clientY; }
            if (x + w > clientX + clientW) w = clientX + clientW - x;
            if (y + h > clientY + clientH) h = clientY + clientH - y;
            if (w > 0 && h > 0) {
                int clip_x = 0, clip_y = 0, clip_w = fb->width, clip_h = fb->height;
                fb_current_clip(fb, &clip_x, &clip_y, &clip_w, &clip_h);
                int clip_r = clip_x + clip_w;
                int clip_b = clip_y + clip_h;
                for (int yy = 0; yy < h; ++yy) {
                    int fy = y + yy;
                    if (fy < 0 || fy >= fb->height || fy < clip_y || fy >= clip_b) continue;
                    uint32_t* row = (uint32_t*)(fb->backbuf + fy * fb->stride);
                    (void)sy0;
                    for (int xx = 0; xx < w; ++xx) {
                        int fx = x + xx;
                        if (fx < 0 || fx >= fb->width || fx < clip_x || fx >= clip_r) continue;
                        (void)sx0;
                        row[fx] = mygdi_apply_patblt_rop(c->rop, row[fx], mygdi_color(c->color));
                    }
                }
            }
        } else if (c->type == MYGDI_CMD_BLIT && c->blitPixels) {
            unsigned rop8 = 0;
            if (!mygdi_bitblt_rop8(c->rop ? c->rop : SRCCOPY, &rop8)) rop8 = (SRCCOPY >> 16) & 0xffu;
            int clip_x = 0, clip_y = 0, clip_w = fb->width, clip_h = fb->height;
            fb_current_clip(fb, &clip_x, &clip_y, &clip_w, &clip_h);
            int clip_r = clip_x + clip_w;
            int clip_b = clip_y + clip_h;
            for (int yy = 0; yy < c->blitH; yy++) {
                int dy = y + yy;
                if (dy < clientY || dy >= clientY + clientH || dy < clip_y || dy >= clip_b || dy < 0 || dy >= fb->height) continue;
                uint32_t* row = (uint32_t*)(fb->backbuf + dy * fb->stride);
                for (int xx = 0; xx < c->blitW; xx++) {
                    int dx = x + xx;
                    if (dx < clientX || dx >= clientX + clientW || dx < clip_x || dx >= clip_r || dx < 0 || dx >= fb->width) continue;
                    Color srcPix = mygdi_color(c->blitPixels[yy * c->blitW + xx]);
                    Color dstPix = row[dx] & 0x00FFFFFFu;
                    row[dx] = mygdi_apply_rop3(rop8, dstPix, srcPix, mygdi_color(c->color));
                }
            }
        }
        if (c->type == MYGDI_CMD_BLIT && c->blitPixels) free(c->blitPixels);
    }
}


static HFONT mygdi_font_alloc(const LOGFONTA* lplfA, const LOGFONTW* lplfW)
{
    pthread_mutex_lock(&g_GdiLock);
    for (int i = 0; i < MYGDI_MAX_FONTS; ++i) if (!g_GdiFonts[i].valid) {
        MyGdiFontObj* f = &g_GdiFonts[i];
        memset(f, 0, sizeof(*f));
        f->valid = 1;
        f->handle = g_NextFontHandle++;
        f->ownerPid = GetCurrentProcessId();
        if (lplfW) {
            f->lfw = *lplfW;
            f->lfw.lfFaceName[LF_FACESIZE - 1] = 0;
            mygdi_logfont_w_to_a(&f->lfw, &f->lf);
        } else {
            if (lplfA) f->lf = *lplfA; else mygdi_default_logfont(&f->lf);
            f->lf.lfFaceName[LF_FACESIZE - 1] = 0;
            mygdi_logfont_a_to_w(&f->lf, &f->lfw);
        }
        HFONT h = f->handle;
        pthread_mutex_unlock(&g_GdiLock);
        return h;
    }
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return (HFONT)0;
}

HFONT CreateFontIndirectA(const LOGFONTA* lplf)
{
    return mygdi_font_alloc(lplf, NULL);
}

HFONT CreateFontIndirectW(const LOGFONTW* lplf)
{
    return mygdi_font_alloc(NULL, lplf);
}


void GdiCanonicalDcSetCurrentPosition(HDC hdc, int x, int y)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (dc) { dc->currentPos.x = x; dc->currentPos.y = y; }
    pthread_mutex_unlock(&g_GdiLock);
}

BOOL GetCurrentPositionEx(HDC hdc, LPPOINT lppt)
{
    if (!lppt) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    *lppt = dc->currentPos;
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

UINT SetTextAlign(HDC hdc, UINT align)
{
    if (align & ~(UINT)TA_MASK) { SetLastError(ERROR_INVALID_PARAMETER); return GDI_ERROR; }
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return GDI_ERROR; }
    UINT old = dc->textAlign;
    dc->textAlign = align & TA_MASK;
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return old;
}

UINT GetTextAlign(HDC hdc)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return GDI_ERROR; }
    UINT out = dc->textAlign;
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return out;
}

int SetTextCharacterExtra(HDC hdc, int extra)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return 0x80000000; }
    int old = dc->textExtra;
    dc->textExtra = extra;
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return old;
}

int GetTextCharacterExtra(HDC hdc)
{
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return 0x80000000; }
    int out = dc->textExtra;
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return out;
}

BOOL SetTextJustification(HDC hdc, int extra, int count)
{
    if (count < 0) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    if (!dc) { pthread_mutex_unlock(&g_GdiLock); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    dc->textJustificationExtra = extra;
    dc->textJustificationCount = count;
    pthread_mutex_unlock(&g_GdiLock);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

int SetBkMode(HDC hdc, int mode)
{
    (void)hdc;
    return mode ? mode : TRANSPARENT;
}

COLORREF SetTextColor(HDC hdc, COLORREF color)
{
    (void)hdc;
    return color;
}

HGDIOBJ GetStockObject(int fnObject)
{
    switch (fnObject) {
    case WHITE_BRUSH: return (HGDIOBJ)CreateSolidBrush(RGB(255,255,255));
    case LTGRAY_BRUSH: return (HGDIOBJ)CreateSolidBrush(RGB(192,192,192));
    case GRAY_BRUSH: return (HGDIOBJ)CreateSolidBrush(RGB(128,128,128));
    case DKGRAY_BRUSH: return (HGDIOBJ)CreateSolidBrush(RGB(64,64,64));
    case BLACK_BRUSH: return (HGDIOBJ)CreateSolidBrush(RGB(0,0,0));
    case NULL_BRUSH: return (HGDIOBJ)CreateSolidBrush(RGB(0,0,0));
    case DC_BRUSH: return (HGDIOBJ)MYGDI_DC_BRUSH_HANDLE;
    case DC_PEN: return (HGDIOBJ)MYGDI_DC_PEN_HANDLE;
    case SYSTEM_FONT:
    case DEFAULT_GUI_FONT: { static HFONT sysFont; if (!sysFont) sysFont = CreateFontIndirectA(NULL); return (HGDIOBJ)sysFont; }
    default:
        return 0;
    }
}


/* v1063 canonical GDI path floor.  v1078 keeps exact logical path
 * points and lets PathToRegion consume the DC logical-to-device transform,
 * so LineTo/Polyline/Polygon and path queries no longer disagree with
 * transformed rectangle/text drawing. */
#define GDI_CANONICAL_PATH_POINT_MAX 256
static __thread BOOL g_mygdi_path_open = FALSE;
static __thread BOOL g_mygdi_path_ended = FALSE;
static __thread HDC  g_mygdi_path_hdc = 0;
static __thread POINT g_mygdi_path_points[GDI_CANONICAL_PATH_POINT_MAX];
static __thread BYTE  g_mygdi_path_types[GDI_CANONICAL_PATH_POINT_MAX];
static __thread int   g_mygdi_path_count = 0;
static __thread POINT g_mygdi_path_figure_start;
static __thread BOOL  g_mygdi_path_have_figure_start = FALSE;
static __thread int   g_mygdi_poly_fill_mode = ALTERNATE;
static __thread FLOAT g_mygdi_miter_limit = 10.0f;

static void gdi_canonical_path_append(HDC hdc, int x, int y, BYTE type)
{
    if (!g_mygdi_path_open) return;
    if (g_mygdi_path_hdc && g_mygdi_path_hdc != hdc) return;
    if (!g_mygdi_path_hdc) g_mygdi_path_hdc = hdc;
    if ((type & ~PT_CLOSEFIGURE) == PT_MOVETO) {
        g_mygdi_path_figure_start.x = x;
        g_mygdi_path_figure_start.y = y;
        g_mygdi_path_have_figure_start = TRUE;
    }
    if (g_mygdi_path_count >= GDI_CANONICAL_PATH_POINT_MAX) return;
    g_mygdi_path_points[g_mygdi_path_count].x = x;
    g_mygdi_path_points[g_mygdi_path_count].y = y;
    g_mygdi_path_types[g_mygdi_path_count] = type;
    g_mygdi_path_count++;
}

void GdiCanonicalPathRecordMoveTo(HDC hdc, int x, int y)
{
    gdi_canonical_path_append(hdc, x, y, PT_MOVETO);
}

void GdiCanonicalPathRecordLineTo(HDC hdc, int x0, int y0, int x1, int y1)
{
    if (!g_mygdi_path_open) return;
    if (g_mygdi_path_count == 0)
        gdi_canonical_path_append(hdc, x0, y0, PT_MOVETO);
    gdi_canonical_path_append(hdc, x1, y1, PT_LINETO);
}

extern void GdiCanonicalDrawBezierSegment(HDC hdc, POINT p0, POINT p1, POINT p2, POINT p3);
extern POINT GdiCanonicalGetCurrentPosition(HDC hdc);

static int gdi_round_double(double v)
{
    return (int)(v >= 0.0 ? v + 0.5 : v - 0.5);
}

static POINT gdi_bezier_point(POINT p0, POINT p1, POINT p2, POINT p3, int step, int steps)
{
    double t = (double)step / (double)steps;
    double u = 1.0 - t;
    double b0 = u * u * u;
    double b1 = 3.0 * u * u * t;
    double b2 = 3.0 * u * t * t;
    double b3 = t * t * t;
    POINT p;
    p.x = gdi_round_double(b0 * p0.x + b1 * p1.x + b2 * p2.x + b3 * p3.x);
    p.y = gdi_round_double(b0 * p0.y + b1 * p1.y + b2 * p2.y + b3 * p3.y);
    return p;
}

static void gdi_canonical_path_append_flattened_bezier(HDC hdc, POINT p0, POINT p1, POINT p2, POINT p3,
                                                       POINT* outPts, BYTE* outTypes, int* outCount, int outCap)
{
    const int steps = 16;
    (void)hdc;
    for (int i = 1; i <= steps; ++i) {
        if (*outCount >= outCap) return;
        outPts[*outCount] = gdi_bezier_point(p0, p1, p2, p3, i, steps);
        outTypes[*outCount] = PT_LINETO;
        (*outCount)++;
    }
}

static void gdi_canonical_stroke_bezier(HDC hdc, POINT p0, POINT p1, POINT p2, POINT p3)
{
    GdiCanonicalDrawBezierSegment(hdc, p0, p1, p2, p3);
}

BOOL BeginPath(HDC hdc)
{
    g_mygdi_path_open = TRUE;
    g_mygdi_path_ended = FALSE;
    g_mygdi_path_hdc = hdc;
    g_mygdi_path_count = 0;
    g_mygdi_path_have_figure_start = FALSE;
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL EndPath(HDC hdc)
{
    if (!g_mygdi_path_open || (g_mygdi_path_hdc && g_mygdi_path_hdc != hdc)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    g_mygdi_path_open = FALSE;
    g_mygdi_path_ended = TRUE;
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL AbortPath(HDC hdc)
{
    (void)hdc;
    g_mygdi_path_open = FALSE;
    g_mygdi_path_ended = FALSE;
    g_mygdi_path_hdc = 0;
    g_mygdi_path_count = 0;
    g_mygdi_path_have_figure_start = FALSE;
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL StrokePath(HDC hdc)
{
    if (!g_mygdi_path_ended || (g_mygdi_path_hdc && g_mygdi_path_hdc != hdc)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    int have = 0;
    POINT cur = {0,0};
    for (int i = 0; i < g_mygdi_path_count; ++i) {
        BYTE type = (BYTE)(g_mygdi_path_types[i] & ~PT_CLOSEFIGURE);
        if (type == PT_MOVETO) { MoveToEx(hdc, g_mygdi_path_points[i].x, g_mygdi_path_points[i].y, NULL); cur = g_mygdi_path_points[i]; have = 1; }
        else if (type == PT_LINETO) {
            if (!have) { MoveToEx(hdc, g_mygdi_path_points[i].x, g_mygdi_path_points[i].y, NULL); have = 1; }
            else LineTo(hdc, g_mygdi_path_points[i].x, g_mygdi_path_points[i].y);
            cur = g_mygdi_path_points[i];
        } else if (type == PT_BEZIERTO && i + 2 < g_mygdi_path_count) {
            POINT p1 = g_mygdi_path_points[i];
            POINT p2 = g_mygdi_path_points[i+1];
            POINT p3 = g_mygdi_path_points[i+2];
            if (!have) { MoveToEx(hdc, cur.x, cur.y, NULL); have = 1; }
            gdi_canonical_stroke_bezier(hdc, cur, p1, p2, p3);
            cur = p3;
            i += 2;
        }
    }
    g_mygdi_path_count = 0; g_mygdi_path_ended = FALSE; SetLastError(ERROR_SUCCESS); return TRUE;
}
BOOL FillPath(HDC hdc)
{
    if (!g_mygdi_path_ended || (g_mygdi_path_hdc && g_mygdi_path_hdc != hdc)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    HRGN r = PathToRegion(hdc);
    if (!r) return FALSE;
    BOOL ok = PaintRgn(hdc, r);
    DeleteObject(r);
    g_mygdi_path_count = 0; g_mygdi_path_ended = FALSE; SetLastError(ok ? ERROR_SUCCESS : GetLastError()); return ok;
}

BOOL StrokeAndFillPath(HDC hdc)
{
    if (!g_mygdi_path_ended || (g_mygdi_path_hdc && g_mygdi_path_hdc != hdc)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    HRGN r = PathToRegion(hdc);
    if (!r) return FALSE;
    BOOL ok = PaintRgn(hdc, r);
    DeleteObject(r);
    if (ok) {
        int have = 0;
        POINT cur = {0,0};
        for (int i = 0; i < g_mygdi_path_count; ++i) {
            BYTE type = (BYTE)(g_mygdi_path_types[i] & ~PT_CLOSEFIGURE);
            if (type == PT_MOVETO) { MoveToEx(hdc, g_mygdi_path_points[i].x, g_mygdi_path_points[i].y, NULL); cur = g_mygdi_path_points[i]; have = 1; }
            else if (type == PT_LINETO) {
                if (!have) { MoveToEx(hdc, g_mygdi_path_points[i].x, g_mygdi_path_points[i].y, NULL); have = 1; }
                else LineTo(hdc, g_mygdi_path_points[i].x, g_mygdi_path_points[i].y);
                cur = g_mygdi_path_points[i];
            } else if (type == PT_BEZIERTO && i + 2 < g_mygdi_path_count) {
                POINT p1 = g_mygdi_path_points[i], p2 = g_mygdi_path_points[i+1], p3 = g_mygdi_path_points[i+2];
                if (!have) { MoveToEx(hdc, cur.x, cur.y, NULL); have = 1; }
                gdi_canonical_stroke_bezier(hdc, cur, p1, p2, p3);
                cur = p3;
                i += 2;
            }
        }
    }
    g_mygdi_path_count = 0; g_mygdi_path_ended = FALSE;
    SetLastError(ok ? ERROR_SUCCESS : GetLastError());
    return ok;
}
BOOL SelectClipPath(HDC hdc, int iMode)
{
    HRGN r = PathToRegion(hdc);
    if (!r) return FALSE;
    int kind = ExtSelectClipRgn(hdc, r, iMode);
    DeleteObject(r);
    AbortPath(hdc);
    return kind != ERROR;
}

BOOL CloseFigure(HDC hdc)
{
    if (!g_mygdi_path_open || (g_mygdi_path_hdc && g_mygdi_path_hdc != hdc) || !g_mygdi_path_have_figure_start) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    gdi_canonical_path_append(hdc, g_mygdi_path_figure_start.x, g_mygdi_path_figure_start.y, (BYTE)(PT_LINETO | PT_CLOSEFIGURE));
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL FlattenPath(HDC hdc)
{
    if (!g_mygdi_path_ended || (g_mygdi_path_hdc && g_mygdi_path_hdc != hdc)) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    POINT outPts[GDI_CANONICAL_PATH_POINT_MAX];
    BYTE outTypes[GDI_CANONICAL_PATH_POINT_MAX];
    int outCount = 0;
    POINT cur = {0,0};
    int have = 0;
    for (int i = 0; i < g_mygdi_path_count && outCount < GDI_CANONICAL_PATH_POINT_MAX; ++i) {
        BYTE type = (BYTE)(g_mygdi_path_types[i] & ~PT_CLOSEFIGURE);
        if (type == PT_MOVETO || type == PT_LINETO) {
            outPts[outCount] = g_mygdi_path_points[i];
            outTypes[outCount] = g_mygdi_path_types[i];
            outCount++;
            cur = g_mygdi_path_points[i];
            have = 1;
        } else if (type == PT_BEZIERTO && i + 2 < g_mygdi_path_count) {
            POINT p0 = have ? cur : g_mygdi_path_points[i];
            POINT p1 = g_mygdi_path_points[i];
            POINT p2 = g_mygdi_path_points[i+1];
            POINT p3 = g_mygdi_path_points[i+2];
            gdi_canonical_path_append_flattened_bezier(hdc, p0, p1, p2, p3, outPts, outTypes, &outCount, GDI_CANONICAL_PATH_POINT_MAX);
            cur = p3; have = 1; i += 2;
        }
    }
    memcpy(g_mygdi_path_points, outPts, (size_t)outCount * sizeof(POINT));
    memcpy(g_mygdi_path_types, outTypes, (size_t)outCount * sizeof(BYTE));
    g_mygdi_path_count = outCount;
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WidenPath(HDC hdc)
{
    if (!g_mygdi_path_ended || (g_mygdi_path_hdc && g_mygdi_path_hdc != hdc)) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL GetMiterLimit(HDC hdc, FLOAT* peLimit)
{
    (void)hdc;
    if (!peLimit) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    *peLimit = g_mygdi_miter_limit;
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL SetMiterLimit(HDC hdc, FLOAT eNewLimit, FLOAT* peOldLimit)
{
    (void)hdc;
    if (eNewLimit < 1.0f) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (peOldLimit) *peOldLimit = g_mygdi_miter_limit;
    g_mygdi_miter_limit = eNewLimit;
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

int SetPolyFillMode(HDC hdc, int mode)
{
    (void)hdc;
    if (mode != ALTERNATE && mode != WINDING) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    int old = g_mygdi_poly_fill_mode;
    g_mygdi_poly_fill_mode = mode;
    SetLastError(ERROR_SUCCESS);
    return old;
}

int GetPolyFillMode(HDC hdc)
{
    (void)hdc;
    SetLastError(ERROR_SUCCESS);
    return g_mygdi_poly_fill_mode;
}

HRGN PathToRegion(HDC hdc)
{
    if (!g_mygdi_path_ended || (g_mygdi_path_hdc && g_mygdi_path_hdc != hdc)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    RECT r = {0,0,1,1};
    if (g_mygdi_path_count > 0) {
        POINT pts[GDI_CANONICAL_PATH_POINT_MAX];
        int n = g_mygdi_path_count;
        if (n > GDI_CANONICAL_PATH_POINT_MAX) n = GDI_CANONICAL_PATH_POINT_MAX;
        for (int i = 0; i < n; ++i) pts[i] = g_mygdi_path_points[i];
        (void)LPtoDP(hdc, pts, n);
        r.left = r.right = pts[0].x;
        r.top = r.bottom = pts[0].y;
        for (int i = 1; i < n; ++i) {
            if (pts[i].x < r.left) r.left = pts[i].x;
            if (pts[i].x > r.right) r.right = pts[i].x;
            if (pts[i].y < r.top) r.top = pts[i].y;
            if (pts[i].y > r.bottom) r.bottom = pts[i].y;
        }
        if (r.right <= r.left) r.right = r.left + 1;
        if (r.bottom <= r.top) r.bottom = r.top + 1;
    }
    SetLastError(ERROR_SUCCESS);
    return CreateRectRgnIndirect(&r);
}

int GetPath(HDC hdc, LPPOINT apt, LPBYTE aj, int cpt)
{
    if (g_mygdi_path_hdc && g_mygdi_path_hdc != hdc) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return -1;
    }
    if (cpt == 0 && !apt && !aj) {
        SetLastError(ERROR_SUCCESS);
        return g_mygdi_path_count;
    }
    if (!apt || !aj || cpt < g_mygdi_path_count) {
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return -1;
    }
    for (int i = 0; i < g_mygdi_path_count; i++) {
        apt[i] = g_mygdi_path_points[i];
        aj[i] = g_mygdi_path_types[i];
    }
    SetLastError(ERROR_SUCCESS);
    return g_mygdi_path_count;
}

BOOL PolyBezier(HDC hdc, const POINT* apt, DWORD cpt)
{
    if (!apt || cpt < 4u || ((cpt - 1u) % 3u) != 0u) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    MoveToEx(hdc, apt[0].x, apt[0].y, NULL);
    POINT cur = apt[0];
    for (DWORD i = 1; i + 2u < cpt; i += 3u) {
        if (g_mygdi_path_open) {
            gdi_canonical_path_append(hdc, apt[i].x, apt[i].y, PT_BEZIERTO);
            gdi_canonical_path_append(hdc, apt[i+1u].x, apt[i+1u].y, PT_BEZIERTO);
            gdi_canonical_path_append(hdc, apt[i+2u].x, apt[i+2u].y, PT_BEZIERTO);
        }
        gdi_canonical_stroke_bezier(hdc, cur, apt[i], apt[i+1u], apt[i+2u]);
        cur = apt[i+2u];
    }
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL PolyBezierTo(HDC hdc, const POINT* apt, DWORD cpt)
{
    if (!apt || cpt < 3u || (cpt % 3u) != 0u) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    POINT cur = GdiCanonicalGetCurrentPosition(hdc);
    if (g_mygdi_path_count > 0) cur = g_mygdi_path_points[g_mygdi_path_count - 1];
    for (DWORD i = 0; i + 2u < cpt; i += 3u) {
        if (g_mygdi_path_open) {
            if (g_mygdi_path_count == 0) gdi_canonical_path_append(hdc, cur.x, cur.y, PT_MOVETO);
            gdi_canonical_path_append(hdc, apt[i].x, apt[i].y, PT_BEZIERTO);
            gdi_canonical_path_append(hdc, apt[i+1u].x, apt[i+1u].y, PT_BEZIERTO);
            gdi_canonical_path_append(hdc, apt[i+2u].x, apt[i+2u].y, PT_BEZIERTO);
        }
        gdi_canonical_stroke_bezier(hdc, cur, apt[i], apt[i+1u], apt[i+2u]);
        cur = apt[i+2u];
    }
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL PolyDraw(HDC hdc, const POINT* apt, const BYTE* aj, int cpt)
{
    if (!apt || !aj || cpt <= 0) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    for (int i = 0; i < cpt; ++i) {
        BYTE t = (BYTE)(aj[i] & ~PT_CLOSEFIGURE);
        if (t == PT_MOVETO) MoveToEx(hdc, apt[i].x, apt[i].y, NULL);
        else if (t == PT_LINETO) LineTo(hdc, apt[i].x, apt[i].y);
        else if (t == PT_BEZIERTO) {
            if (i + 2 >= cpt || ((aj[i+1] & ~PT_CLOSEFIGURE) != PT_BEZIERTO) || ((aj[i+2] & ~PT_CLOSEFIGURE) != PT_BEZIERTO)) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
            POINT seg[3] = { apt[i], apt[i+1], apt[i+2] };
            if (!PolyBezierTo(hdc, seg, 3)) return FALSE;
            if (aj[i+2] & PT_CLOSEFIGURE) CloseFigure(hdc);
            i += 2;
            continue;
        }
        else { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
        if (aj[i] & PT_CLOSEFIGURE) CloseFigure(hdc);
    }
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}



/* v1104: OutlineTextMetrics/RasterizerCaps compatibility floor.  The values are
 * tied to the selected logical font and existing TextMetrics path; string
 * pointers are placed inside the caller supplied buffer like Win32 expects. */
static UINT mygdi_outline_metrics_need_a(const char* face)
{
    size_t n = strlen((face && face[0]) ? face : "System") + 1u;
    return (UINT)(sizeof(OUTLINETEXTMETRICA) + n * 4u);
}

UINT GetOutlineTextMetricsA(HDC hdc, UINT cjCopy, LPOUTLINETEXTMETRICA potm)
{
    char face[LF_FACESIZE];
    int faceNeed = GetTextFaceA(hdc, LF_FACESIZE, face);
    if (faceNeed <= 0) snprintf(face, sizeof(face), "System");
    UINT need = mygdi_outline_metrics_need_a(face);
    if (!potm || cjCopy == 0) { SetLastError(ERROR_SUCCESS); return need; }
    if (cjCopy < need) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return 0; }
    memset(potm, 0, cjCopy);
    potm->otmSize = need;
    (void)GetTextMetricsA(hdc, &potm->otmTextMetrics);
    potm->otmPanoseNumber.bFamilyType = 2;
    potm->otmPanoseNumber.bProportion = 9;
    potm->otmfsSelection = (potm->otmTextMetrics.tmWeight >= FW_BOLD ? 0x20u : 0u);
    potm->otmEMSquare = 2048u;
    potm->otmAscent = (int)potm->otmTextMetrics.tmAscent;
    potm->otmDescent = (int)potm->otmTextMetrics.tmDescent;
    potm->otmLineGap = (UINT)potm->otmTextMetrics.tmExternalLeading;
    potm->otmsCapEmHeight = (UINT)((potm->otmTextMetrics.tmHeight * 7) / 10);
    potm->otmsXHeight = (UINT)(potm->otmTextMetrics.tmHeight / 2);
    potm->otmrcFontBox.left = 0;
    potm->otmrcFontBox.top = -(LONG)potm->otmTextMetrics.tmAscent;
    potm->otmrcFontBox.right = potm->otmTextMetrics.tmMaxCharWidth;
    potm->otmrcFontBox.bottom = potm->otmTextMetrics.tmDescent;
    potm->otmMacAscent = potm->otmAscent;
    potm->otmMacDescent = potm->otmDescent;
    potm->otmusMinimumPPEM = 8u;
    potm->otmptSubscriptSize.x = potm->otmTextMetrics.tmAveCharWidth;
    potm->otmptSubscriptSize.y = potm->otmTextMetrics.tmHeight / 2;
    potm->otmptSuperscriptSize = potm->otmptSubscriptSize;
    potm->otmsStrikeoutSize = 1u;
    potm->otmsStrikeoutPosition = potm->otmTextMetrics.tmAscent / 3;
    potm->otmsUnderscoreSize = 1u;
    potm->otmsUnderscorePosition = potm->otmTextMetrics.tmDescent / 2;
    char* str = (char*)((BYTE*)potm + sizeof(OUTLINETEXTMETRICA));
    size_t len = strlen(face) + 1u;
    memcpy(str, face, len); potm->otmpFamilyName = str; str += len;
    memcpy(str, face, len); potm->otmpFaceName = str; str += len;
    memcpy(str, "Regular", 8); potm->otmpStyleName = str; str += 8;
    snprintf(str, len + 16u, "%s Regular", face); potm->otmpFullName = str;
    SetLastError(ERROR_SUCCESS);
    return need;
}

UINT GetOutlineTextMetricsW(HDC hdc, UINT cjCopy, LPOUTLINETEXTMETRICW potm)
{
    WCHAR face[LF_FACESIZE];
    int faceNeed = GetTextFaceW(hdc, LF_FACESIZE, face);
    if (faceNeed <= 0) { face[0] = 'S'; face[1] = 'y'; face[2] = 's'; face[3] = 't'; face[4] = 'e'; face[5] = 'm'; face[6] = 0; }
    size_t flen = lstrlenW(face) + 1u;
    UINT need = (UINT)(sizeof(OUTLINETEXTMETRICW) + flen * sizeof(WCHAR) * 4u + 16u * sizeof(WCHAR));
    if (!potm || cjCopy == 0) { SetLastError(ERROR_SUCCESS); return need; }
    if (cjCopy < need) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return 0; }
    memset(potm, 0, cjCopy);
    potm->otmSize = need;
    (void)GetTextMetricsW(hdc, &potm->otmTextMetrics);
    potm->otmPanoseNumber.bFamilyType = 2;
    potm->otmPanoseNumber.bProportion = 9;
    potm->otmfsSelection = (potm->otmTextMetrics.tmWeight >= FW_BOLD ? 0x20u : 0u);
    potm->otmEMSquare = 2048u;
    potm->otmAscent = (int)potm->otmTextMetrics.tmAscent;
    potm->otmDescent = (int)potm->otmTextMetrics.tmDescent;
    potm->otmLineGap = (UINT)potm->otmTextMetrics.tmExternalLeading;
    potm->otmsCapEmHeight = (UINT)((potm->otmTextMetrics.tmHeight * 7) / 10);
    potm->otmsXHeight = (UINT)(potm->otmTextMetrics.tmHeight / 2);
    potm->otmrcFontBox.left = 0;
    potm->otmrcFontBox.top = -(LONG)potm->otmTextMetrics.tmAscent;
    potm->otmrcFontBox.right = potm->otmTextMetrics.tmMaxCharWidth;
    potm->otmrcFontBox.bottom = potm->otmTextMetrics.tmDescent;
    potm->otmMacAscent = potm->otmAscent;
    potm->otmMacDescent = potm->otmDescent;
    potm->otmusMinimumPPEM = 8u;
    potm->otmsStrikeoutSize = 1u;
    potm->otmsStrikeoutPosition = potm->otmTextMetrics.tmAscent / 3;
    potm->otmsUnderscoreSize = 1u;
    potm->otmsUnderscorePosition = potm->otmTextMetrics.tmDescent / 2;
    WCHAR* str = (WCHAR*)((BYTE*)potm + sizeof(OUTLINETEXTMETRICW));
    memcpy(str, face, flen * sizeof(WCHAR)); potm->otmpFamilyName = str; str += flen;
    memcpy(str, face, flen * sizeof(WCHAR)); potm->otmpFaceName = str; str += flen;
    const WCHAR regular[] = {'R','e','g','u','l','a','r',0};
    memcpy(str, regular, sizeof(regular)); potm->otmpStyleName = str; str += sizeof(regular)/sizeof(WCHAR);
    for (size_t i = 0; i < flen - 1u; ++i) str[i] = face[i];
    str[flen - 1u] = ' ';
    memcpy(str + flen, regular, sizeof(regular));
    potm->otmpFullName = str;
    SetLastError(ERROR_SUCCESS);
    return need;
}

BOOL GetRasterizerCaps(LPRASTERIZER_STATUS lprs, UINT cjBytes)
{
    if (!lprs || cjBytes < sizeof(RASTERIZER_STATUS)) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    memset(lprs, 0, sizeof(*lprs));
    lprs->nSize = (short)sizeof(RASTERIZER_STATUS);
    lprs->wFlags = (short)(TT_AVAILABLE | TT_ENABLED);
    lprs->nLanguageID = 0;
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}


/* v1104: canonical charset/language probes mirror the SDK LOGFONT-backed
 * answers so GetProcAddress callers see the same floor. */
static UINT mygdi_selected_charset_for_hdc(HDC hdc)
{
    UINT cs = DEFAULT_CHARSET;
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    MyGdiFontObj* f = dc ? mygdi_find_font_locked(dc->selectedFont) : NULL;
    if (f) cs = (UINT)f->lf.lfCharSet;
    pthread_mutex_unlock(&g_GdiLock);
    if (cs == DEFAULT_CHARSET) cs = ANSI_CHARSET;
    return cs;
}

static UINT mygdi_charset_codepage(UINT charset)
{
    switch (charset) {
        case SHIFTJIS_CHARSET: return 932u;
        case HANGUL_CHARSET: return 949u;
        case GB2312_CHARSET: return 936u;
        case CHINESEBIG5_CHARSET: return 950u;
        case OEM_CHARSET: return 437u;
        case SYMBOL_CHARSET: return 42u;
        case ANSI_CHARSET:
        case DEFAULT_CHARSET:
        default: return 1252u;
    }
}

static void mygdi_fill_font_signature(FONTSIGNATURE* sig, UINT charset)
{
    if (!sig) return;
    memset(sig, 0, sizeof(*sig));
    sig->fsUsb[0] = FS_LATIN1;
    if (charset == SHIFTJIS_CHARSET) sig->fsCsb[0] = (1u << 17);
    else if (charset == HANGUL_CHARSET) sig->fsCsb[0] = (1u << 19);
    else if (charset == GB2312_CHARSET) sig->fsCsb[0] = (1u << 18);
    else if (charset == CHINESEBIG5_CHARSET) sig->fsCsb[0] = (1u << 20);
    else if (charset == OEM_CHARSET) sig->fsCsb[0] = (1u << 31);
    else sig->fsCsb[0] = 1u;
}

int GetTextCharset(HDC hdc)
{
    SetLastError(ERROR_SUCCESS);
    return (int)mygdi_selected_charset_for_hdc(hdc);
}

int GetTextCharsetInfo(HDC hdc, LPFONTSIGNATURE lpSig, DWORD dwFlags)
{
    (void)dwFlags;
    UINT cs = mygdi_selected_charset_for_hdc(hdc);
    if (lpSig) mygdi_fill_font_signature(lpSig, cs);
    SetLastError(ERROR_SUCCESS);
    return (int)cs;
}

BOOL TranslateCharsetInfo(DWORD* lpSrc, LPCHARSETINFO lpCs, DWORD dwFlags)
{
    if (!lpSrc || !lpCs) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    UINT charset = ANSI_CHARSET;
    if (dwFlags == TCI_SRCCHARSET) charset = (UINT)(uintptr_t)lpSrc;
    else if (dwFlags == TCI_SRCCODEPAGE) {
        DWORD cp = (DWORD)(uintptr_t)lpSrc;
        if (cp == 932u) charset = SHIFTJIS_CHARSET;
        else if (cp == 949u) charset = HANGUL_CHARSET;
        else if (cp == 936u) charset = GB2312_CHARSET;
        else if (cp == 950u) charset = CHINESEBIG5_CHARSET;
        else if (cp == 437u) charset = OEM_CHARSET;
        else charset = ANSI_CHARSET;
    } else if (dwFlags == TCI_SRCFONTSIG) {
        const FONTSIGNATURE* sig = (const FONTSIGNATURE*)lpSrc;
        if (sig && (sig->fsCsb[0] & (1u << 17))) charset = SHIFTJIS_CHARSET;
        else if (sig && (sig->fsCsb[0] & (1u << 19))) charset = HANGUL_CHARSET;
        else if (sig && (sig->fsCsb[0] & (1u << 18))) charset = GB2312_CHARSET;
        else if (sig && (sig->fsCsb[0] & (1u << 20))) charset = CHINESEBIG5_CHARSET;
        else if (sig && (sig->fsCsb[0] & (1u << 31))) charset = OEM_CHARSET;
        else charset = ANSI_CHARSET;
    } else { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    memset(lpCs, 0, sizeof(*lpCs));
    lpCs->ciCharset = charset;
    lpCs->ciACP = mygdi_charset_codepage(charset);
    mygdi_fill_font_signature(&lpCs->fs, charset);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

DWORD GetFontLanguageInfo(HDC hdc)
{
    (void)hdc;
    SetLastError(ERROR_SUCCESS);
    return GCP_USEKERNING;
}


static DWORD mygdi_make_extent_dword(int width, int height)
{
    if (width < 0) width = 0;
    if (height < 0) height = 0;
    return ((DWORD)(height & 0xffff) << 16) | (DWORD)(width & 0xffff);
}

DWORD GetCharacterPlacementA(HDC hdc, LPCSTR lpString, int nCount, int nMaxExtent, LPGCP_RESULTSA lpResults, DWORD dwFlags)
{
    (void)dwFlags;
    if (!lpString || !lpResults || lpResults->lStructSize < sizeof(GCP_RESULTSA)) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    int count = nCount < 0 ? (int)strlen(lpString) : nCount;
    if (count < 0) count = 0;
    SIZE sz = {0,0};
    (void)GetTextExtentPoint32A(hdc, lpString, count, &sz);
    int cw = count > 0 ? (sz.cx / count) : 8;
    if (cw <= 0) cw = 8;
    UINT outCount = (lpResults->nGlyphs && lpResults->nGlyphs < (UINT)count) ? lpResults->nGlyphs : (UINT)count;
    int maxFit = (int)outCount;
    if (nMaxExtent > 0 && cw > 0 && nMaxExtent / cw < maxFit) maxFit = nMaxExtent / cw;
    for (UINT i = 0; i < outCount; ++i) {
        unsigned char ch = (unsigned char)lpString[i];
        if (lpResults->lpOutString) lpResults->lpOutString[i] = (char)ch;
        if (lpResults->lpOrder) lpResults->lpOrder[i] = i;
        if (lpResults->lpDx) lpResults->lpDx[i] = cw;
        if (lpResults->lpCaretPos) lpResults->lpCaretPos[i] = (int)((i + 1u) * (UINT)cw);
        if (lpResults->lpClass) lpResults->lpClass[i] = 0;
        if (lpResults->lpGlyphs) lpResults->lpGlyphs[i] = (WCHAR)ch;
    }
    lpResults->nGlyphs = outCount;
    lpResults->nMaxFit = maxFit;
    SetLastError(ERROR_SUCCESS);
    return mygdi_make_extent_dword((int)outCount * cw, sz.cy ? sz.cy : 16);
}

DWORD GetCharacterPlacementW(HDC hdc, LPCWSTR lpString, int nCount, int nMaxExtent, LPGCP_RESULTSW lpResults, DWORD dwFlags)
{
    (void)hdc; (void)dwFlags;
    if (!lpString || !lpResults || lpResults->lStructSize < sizeof(GCP_RESULTSW)) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    int count = nCount < 0 ? (int)wcslen(lpString) : nCount;
    if (count < 0) count = 0;
    int cw = 8, ch = 16;
    UINT outCount = (lpResults->nGlyphs && lpResults->nGlyphs < (UINT)count) ? lpResults->nGlyphs : (UINT)count;
    int maxFit = (int)outCount;
    if (nMaxExtent > 0 && cw > 0 && nMaxExtent / cw < maxFit) maxFit = nMaxExtent / cw;
    for (UINT i = 0; i < outCount; ++i) {
        WCHAR chv = lpString[i];
        if (lpResults->lpOutString) lpResults->lpOutString[i] = chv;
        if (lpResults->lpOrder) lpResults->lpOrder[i] = i;
        if (lpResults->lpDx) lpResults->lpDx[i] = cw;
        if (lpResults->lpCaretPos) lpResults->lpCaretPos[i] = (int)((i + 1u) * (UINT)cw);
        if (lpResults->lpClass) lpResults->lpClass[i] = 0;
        if (lpResults->lpGlyphs) lpResults->lpGlyphs[i] = chv;
    }
    lpResults->nGlyphs = outCount;
    lpResults->nMaxFit = maxFit;
    SetLastError(ERROR_SUCCESS);
    return mygdi_make_extent_dword((int)outCount * cw, ch);
}


/* v1098: canonical glyph-outline/font-data floor mirrors the SDK metric-backed
 * behavior so dynamically resolved GDI32 probes do not fall through. */
static void mygdi_current_font_metrics_for_hdc(HDC hdc, int* widthOut, int* heightOut)
{
    int w = 8, h = 16;
    pthread_mutex_lock(&g_GdiLock);
    MyGdiDCObj* dc = mygdi_find_dc_locked(hdc);
    MyGdiFontObj* f = dc ? mygdi_find_font_locked(dc->selectedFont) : NULL;
    if (f) {
        h = f->lf.lfHeight < 0 ? -f->lf.lfHeight : f->lf.lfHeight;
        w = f->lf.lfWidth < 0 ? -f->lf.lfWidth : f->lf.lfWidth;
    }
    pthread_mutex_unlock(&g_GdiLock);
    if (h <= 0) h = 16;
    if (w <= 0) w = h / 2;
    if (w <= 0) w = 8;
    if (widthOut) *widthOut = w;
    if (heightOut) *heightOut = h;
}

static void mygdi_fill_glyph_metrics(HDC hdc, LPGLYPHMETRICS gm)
{
    if (!gm) return;
    int w = 8, h = 16;
    mygdi_current_font_metrics_for_hdc(hdc, &w, &h);
    memset(gm, 0, sizeof(*gm));
    gm->gmBlackBoxX = (UINT)w;
    gm->gmBlackBoxY = (UINT)h;
    gm->gmptGlyphOrigin.x = 0;
    gm->gmptGlyphOrigin.y = (LONG)((h * 3) / 4);
    gm->gmCellIncX = (short)w;
    gm->gmCellIncY = 0;
}

DWORD GetGlyphOutlineA(HDC hdc, UINT uChar, UINT fuFormat, LPGLYPHMETRICS lpgm, DWORD cjBuffer, LPVOID pvBuffer, const MAT2* lpmat2)
{
    (void)uChar; (void)lpmat2;
    if (!lpgm) { SetLastError(ERROR_INVALID_PARAMETER); return GDI_ERROR; }
    int w = 8, h = 16;
    mygdi_current_font_metrics_for_hdc(hdc, &w, &h);
    mygdi_fill_glyph_metrics(hdc, lpgm);
    UINT fmt = fuFormat & ~(GGO_GLYPH_INDEX | GGO_UNHINTED);
    if (fmt == GGO_METRICS) { SetLastError(ERROR_SUCCESS); return 0; }
    if (fmt != GGO_BITMAP && fmt != GGO_GRAY2_BITMAP && fmt != GGO_GRAY4_BITMAP && fmt != GGO_GRAY8_BITMAP && fmt != GGO_NATIVE && fmt != GGO_BEZIER) {
        SetLastError(ERROR_INVALID_PARAMETER); return GDI_ERROR;
    }
    DWORD stride = (DWORD)(((w + 31) / 32) * 4);
    if (!stride) stride = 4;
    DWORD need = stride * (DWORD)h;
    if (!pvBuffer || cjBuffer == 0) { SetLastError(ERROR_SUCCESS); return need; }
    if (cjBuffer < need) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return GDI_ERROR; }
    memset(pvBuffer, (fmt == GGO_NATIVE || fmt == GGO_BEZIER) ? 0 : 0xff, need);
    SetLastError(ERROR_SUCCESS);
    return need;
}

DWORD GetGlyphOutlineW(HDC hdc, UINT uChar, UINT fuFormat, LPGLYPHMETRICS lpgm, DWORD cjBuffer, LPVOID pvBuffer, const MAT2* lpmat2)
{
    return GetGlyphOutlineA(hdc, uChar, fuFormat, lpgm, cjBuffer, pvBuffer, lpmat2);
}

DWORD GetKerningPairsA(HDC hdc, DWORD nPairs, LPKERNINGPAIR lpKernPair)
{
    (void)hdc;
    if (nPairs && !lpKernPair) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    if (lpKernPair && nPairs) memset(lpKernPair, 0, sizeof(KERNINGPAIR) * nPairs);
    SetLastError(ERROR_SUCCESS);
    return 0;
}

DWORD GetKerningPairsW(HDC hdc, DWORD nPairs, LPKERNINGPAIR lpKernPair)
{
    return GetKerningPairsA(hdc, nPairs, lpKernPair);
}

DWORD GetFontData(HDC hdc, DWORD dwTable, DWORD dwOffset, LPVOID pvBuffer, DWORD cjBuffer)
{
    (void)hdc; (void)dwTable;
    static const BYTE stubFontData[] = { 'O','T','T','O', 0,1,0,0, 'm','y','O','S','-','G','D','I' };
    if (dwOffset >= (DWORD)sizeof(stubFontData)) { SetLastError(ERROR_INVALID_PARAMETER); return GDI_ERROR; }
    DWORD avail = (DWORD)sizeof(stubFontData) - dwOffset;
    if (!pvBuffer || cjBuffer == 0) { SetLastError(ERROR_SUCCESS); return avail; }
    DWORD n = cjBuffer < avail ? cjBuffer : avail;
    memcpy(pvBuffer, stubFontData + dwOffset, n);
    SetLastError(ERROR_SUCCESS);
    return n;
}

/* v1102: Unicode-range and glyph-index probes for canonical GDI32. */
static DWORD mygdi_font_unicode_ranges_impl(LPGLYPHSET lpgs)
{
    DWORD need = (DWORD)(sizeof(GLYPHSET));
    if (!lpgs) return need;
    if (lpgs->cbThis && lpgs->cbThis < need) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return 0; }
    memset(lpgs, 0, need);
    lpgs->cbThis = need;
    lpgs->flAccel = 0;
    lpgs->cGlyphsSupported = 0x0100u;
    lpgs->cRanges = 1;
    lpgs->ranges[0].wcLow = 0x0000;
    lpgs->ranges[0].cGlyphs = 0x0100u;
    SetLastError(ERROR_SUCCESS);
    return need;
}

static WORD mygdi_glyph_index_for_wchar(WCHAR ch, DWORD flags)
{
    unsigned int c = (unsigned int)ch;
    if (c < 0x0100u) return (WORD)c;
    return (flags & GGI_MARK_NONEXISTING_GLYPHS) ? 0xffffu : 0u;
}

DWORD GetFontUnicodeRanges(HDC hdc, LPGLYPHSET lpgs)
{
    (void)hdc;
    return mygdi_font_unicode_ranges_impl(lpgs);
}

DWORD GetGlyphIndicesW(HDC hdc, LPCWSTR lpstr, int c, LPWORD pgi, DWORD fl)
{
    (void)hdc;
    if (!lpstr || !pgi) { SetLastError(ERROR_INVALID_PARAMETER); return GDI_ERROR; }
    int n = c < 0 ? lstrlenW(lpstr) : c;
    if (n < 0) { SetLastError(ERROR_INVALID_PARAMETER); return GDI_ERROR; }
    for (int i = 0; i < n; ++i) pgi[i] = mygdi_glyph_index_for_wchar(lpstr[i], fl);
    SetLastError(ERROR_SUCCESS);
    return (DWORD)n;
}

DWORD GetGlyphIndicesA(HDC hdc, LPCSTR lpstr, int c, LPWORD pgi, DWORD fl)
{
    (void)hdc;
    if (!lpstr || !pgi) { SetLastError(ERROR_INVALID_PARAMETER); return GDI_ERROR; }
    int n = c < 0 ? (int)strlen(lpstr) : c;
    if (n < 0) { SetLastError(ERROR_INVALID_PARAMETER); return GDI_ERROR; }
    for (int i = 0; i < n; ++i) pgi[i] = mygdi_glyph_index_for_wchar((unsigned char)lpstr[i], fl);
    SetLastError(ERROR_SUCCESS);
    return (DWORD)n;
}




#endif /* MYOS_GDI32_SDK_CLIENT_BUILD */

/* v1234: lane-independent W twins live outside the switch. */
#include "gdi32_createfontw.inc"
