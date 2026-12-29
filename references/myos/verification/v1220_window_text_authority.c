
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The v1220 error codes have to be the Windows ones - the whole point of
 * adding them was that GetWindowTextA had no conformant way to say "the read
 * failed" as distinct from "the text is empty". */
#if ERROR_WRITE_FAULT != 29
#error "v1220: ERROR_WRITE_FAULT must be 29, as on Windows"
#endif
#if ERROR_READ_FAULT != 30
#error "v1220: ERROR_READ_FAULT must be 30, as on Windows"
#endif
#if ERROR_GEN_FAILURE != 31
#error "v1220: ERROR_GEN_FAILURE must be 31, as on Windows"
#endif

#define V1220_CLASS "myOS.V1220.TextOwner"

static unsigned g_checks;

#define CHECK_TRUE(expr, label) do { \
    ++g_checks; \
    if (!(expr)) { \
        fprintf(stderr, "FAIL v1220.%s gle=%lu\n", label, (unsigned long)GetLastError()); \
        return 1; \
    } \
} while (0)

#define CHECK_INT(got, want, label) do { \
    int _got = (int)(got); \
    int _want = (int)(want); \
    ++g_checks; \
    if (_got != _want) { \
        fprintf(stderr, "FAIL v1220.%s got=%d want=%d gle=%lu\n", \
                label, _got, _want, (unsigned long)GetLastError()); \
        return 1; \
    } \
} while (0)

/* A pattern, not a run of one character: a truncation that happens to land on
 * a boundary would still be caught, and so would an off-by-one copy. */
static char* v1220_make_text(int len)
{
    char* s = (char*)malloc((size_t)len + 1);
    int i;
    if (!s) return NULL;
    for (i = 0; i < len; ++i) s[i] = (char)('A' + (i % 26));
    s[len] = 0;
    return s;
}

static LRESULT CALLBACK v1220_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    return DefWindowProcA(h, m, w, l);
}

/* Set text of the given length, then demand it back whole. */
static int v1220_round_trip(HWND hwnd, int len, const char* label)
{
    char* want = v1220_make_text(len);
    char* got = NULL;
    int reported, copied, cmp;

    ++g_checks;
    if (!want) { fprintf(stderr, "FAIL v1220.%s alloc(%d)\n", label, len); return 1; }

    ++g_checks;
    if (!SetWindowTextA(hwnd, want)) {
        fprintf(stderr, "FAIL v1220.%s set gle=%lu\n", label, (unsigned long)GetLastError());
        free(want); return 1;
    }

    /* This is the regression: for len > 127 the old code reported 127. */
    reported = GetWindowTextLengthA(hwnd);
    ++g_checks;
    if (reported != len) {
        fprintf(stderr, "FAIL v1220.%s length got=%d want=%d\n", label, reported, len);
        free(want); return 1;
    }

    /* Size the buffer exactly the way an application does. */
    got = (char*)malloc((size_t)reported + 1);
    ++g_checks;
    if (!got) { fprintf(stderr, "FAIL v1220.%s alloc_out\n", label); free(want); return 1; }
    memset(got, 0x7f, (size_t)reported + 1);

    copied = GetWindowTextA(hwnd, got, reported + 1);
    ++g_checks;
    if (copied != len) {
        fprintf(stderr, "FAIL v1220.%s copied=%d want=%d\n", label, copied, len);
        free(want); free(got); return 1;
    }

    ++g_checks;
    if (got[len] != 0) {
        fprintf(stderr, "FAIL v1220.%s not_nul_terminated\n", label);
        free(want); free(got); return 1;
    }

    cmp = memcmp(got, want, (size_t)len);
    ++g_checks;
    if (cmp != 0) {
        fprintf(stderr, "FAIL v1220.%s content_differs at_len=%d\n", label, len);
        free(want); free(got); return 1;
    }

    free(want);
    free(got);
    return 0;
}

int main(void)
{
    HINSTANCE inst = GetModuleHandleA(NULL);
    WNDCLASSA wc;
    HWND hwnd;
    char small[16];
    char* longText;
    char* bigBuf;
    int n;

    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = v1220_proc;
    wc.hInstance = inst;
    wc.lpszClassName = V1220_CLASS;
    CHECK_TRUE(RegisterClassA(&wc) != 0, "register_class");

    hwnd = CreateWindowExA(0, V1220_CLASS, "seed", WS_OVERLAPPEDWINDOW,
                           30, 30, 400, 300, (HWND)0, (HMENU)0, inst, NULL);
    CHECK_TRUE(hwnd != (HWND)0, "create_window");

    /* The title given to CreateWindowExA is readable, and short text still
     * takes the inline path unchanged. */
    CHECK_INT(GetWindowTextLengthA(hwnd), 4, "create_title_length");
    memset(small, 0x7f, sizeof(small));
    CHECK_INT(GetWindowTextA(hwnd, small, (int)sizeof(small)), 4, "create_title_copied");
    CHECK_TRUE(strcmp(small, "seed") == 0, "create_title_content");

    /* Walk the old 128-byte edge: last inline length, the boundary itself, and
     * the first length that must spill. */
    if (v1220_round_trip(hwnd, 1, "len_1")) return 1;
    if (v1220_round_trip(hwnd, 126, "len_126")) return 1;
    if (v1220_round_trip(hwnd, 127, "len_127_last_inline")) return 1;
    if (v1220_round_trip(hwnd, 128, "len_128_boundary")) return 1;
    if (v1220_round_trip(hwnd, 129, "len_129_first_spill")) return 1;
    if (v1220_round_trip(hwnd, 255, "len_255")) return 1;
    if (v1220_round_trip(hwnd, 4096, "len_4096")) return 1;

    /* The size the editor case actually loses data at. */
    if (v1220_round_trip(hwnd, 65537, "len_65537_editor_case")) return 1;

    /* Growing and shrinking repeatedly must not leak the previous spill into
     * the next read - a stale heap pointer would show up here as a length that
     * belongs to the earlier text. */
    if (v1220_round_trip(hwnd, 300, "regrow_300")) return 1;
    if (v1220_round_trip(hwnd, 12, "shrink_to_12")) return 1;
    CHECK_INT(GetWindowTextLengthA(hwnd), 12, "shrink_length_is_current");
    if (v1220_round_trip(hwnd, 900, "regrow_900")) return 1;

    /* Empty text is empty, not stale. */
    CHECK_TRUE(SetWindowTextA(hwnd, ""), "set_empty");
    CHECK_INT(GetWindowTextLengthA(hwnd), 0, "empty_length");
    memset(small, 0x7f, sizeof(small));
    CHECK_INT(GetWindowTextA(hwnd, small, (int)sizeof(small)), 0, "empty_copied");
    CHECK_INT(small[0], 0, "empty_is_nul_terminated");

    /* A caller with a small buffer still gets Win32 truncation semantics:
     * nMaxCount - 1 characters plus the terminator, and the return value is
     * what was copied, not what exists. */
    longText = v1220_make_text(1000);
    CHECK_TRUE(longText != NULL, "alloc_truncation_text");
    CHECK_TRUE(SetWindowTextA(hwnd, longText), "set_truncation_text");
    CHECK_INT(GetWindowTextLengthA(hwnd), 1000, "truncation_source_length");
    memset(small, 0x7f, sizeof(small));
    n = GetWindowTextA(hwnd, small, 8);
    CHECK_INT(n, 7, "small_buffer_copies_nmaxcount_minus_one");
    CHECK_INT(small[7], 0, "small_buffer_is_nul_terminated");
    CHECK_TRUE(memcmp(small, longText, 7) == 0, "small_buffer_holds_the_prefix");

    /* The remaining truncation values were read off the real API with the
     * same program built against mingw-w64, so these are measurements and
     * not guesses:  (buf,8) -> 7,  (buf,1) -> 0,  (buf,len) -> len-1,
     * (buf,len+1) -> len,  (NULL,0) -> 0. */
    memset(small, 0x7f, sizeof(small));
    CHECK_INT(GetWindowTextA(hwnd, small, 1), 0, "nmaxcount_one_copies_nothing");
    CHECK_INT(small[0], 0, "nmaxcount_one_still_terminates");

    bigBuf = (char*)malloc(1002);
    CHECK_TRUE(bigBuf != NULL, "alloc_exact_buffer");
    memset(bigBuf, 0x7f, 1002);
    CHECK_INT(GetWindowTextA(hwnd, bigBuf, 1001), 1000, "exact_buffer_returns_full_length");
    CHECK_INT(bigBuf[1000], 0, "exact_buffer_is_nul_terminated");
    memset(bigBuf, 0x7f, 1002);
    CHECK_INT(GetWindowTextA(hwnd, bigBuf, 1000), 999, "one_short_buffer_returns_len_minus_one");
    CHECK_INT(bigBuf[999], 0, "one_short_buffer_is_nul_terminated");
    free(bigBuf);
    bigBuf = NULL;

    CHECK_INT(GetWindowTextA(hwnd, NULL, 0), 0, "null_buffer_copies_nothing");
    CHECK_INT(GetWindowTextLengthA(hwnd), 1000, "length_is_unaffected_by_short_reads");

    /* FindWindowA matches on the full text, not on the 127-character prefix. */
    CHECK_TRUE(FindWindowA(V1220_CLASS, longText) == hwnd, "findwindow_matches_full_title");
    longText[500] = (char)(longText[500] == 'Z' ? 'Y' : 'Z');
    CHECK_TRUE(FindWindowA(V1220_CLASS, longText) == (HWND)0, "findwindow_rejects_late_difference");
    free(longText);

    /* SetWindowTextA(NULL) is defined as clearing the text, not as a fault. */
    CHECK_TRUE(SetWindowTextA(hwnd, NULL), "set_null_text");
    CHECK_INT(GetWindowTextLengthA(hwnd), 0, "null_text_length_is_zero");

    /* A live window with text is not a read failure - the error-code guard the
     * editor now relies on must not fire on the good path. */
    CHECK_TRUE(SetWindowTextA(hwnd, "final"), "set_final");
    SetLastError(0xdeadbeef);
    CHECK_INT(GetWindowTextLengthA(hwnd), 5, "final_length");
    CHECK_INT(GetLastError(), ERROR_SUCCESS, "successful_length_clears_last_error");

    CHECK_TRUE(DestroyWindow(hwnd), "destroy_window");
    CHECK_TRUE(UnregisterClassA(V1220_CLASS, inst), "unregister_class");

    printf("PASS: v1220 window text authority: %u checks\n", g_checks);
    return 0;
}
