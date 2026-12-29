#include <windows.h>
#include <stdio.h>
#include <string.h>

static unsigned g_checks;
static unsigned g_failures;

static void check_true(int condition, const char* label)
{
    ++g_checks;
    if (!condition) {
        ++g_failures;
        fprintf(stderr, "FAIL v1041.clipboard.%s last_error=%lu\n",
                label, (unsigned long)GetLastError());
    } else {
        printf("PASS v1041.clipboard.%s\n", label);
    }
}

static HGLOBAL make_global_bytes(const unsigned char* bytes, DWORD count)
{
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, count);
    if (!h) return 0;
    unsigned char* p = (unsigned char*)GlobalLock(h);
    if (!p) { GlobalFree(h); return 0; }
    memcpy(p, bytes, count);
    GlobalUnlock(h);
    return h;
}

int main(void)
{
    const UINT binaryFmt = CF_PRIVATEFIRST + 0x40u;
    const unsigned char payload[] = {
        0x41u, 0x00u, 0x42u, 0xffu, 0x10u, 0x20u, 0x7fu, 0x80u,
        0x00u, 0x43u, 0x44u, 0x45u, 0x01u, 0x02u, 0x03u, 0x04u
    };

    check_true(OpenClipboard(NULL), "open_clipboard_null_owner");
    check_true(EmptyClipboard(), "empty_clipboard");

    HGLOBAL source = make_global_bytes(payload, (DWORD)sizeof(payload));
    check_true(source != 0 && GlobalSize(source) == sizeof(payload), "make_binary_global_payload");
    check_true(SetClipboardData(binaryFmt, source) == source, "set_private_binary_format_preserves_handle");
    check_true(IsClipboardFormatAvailable(binaryFmt), "private_binary_format_available");
    check_true(CountClipboardFormats() == 1, "count_one_private_format");
    check_true(EnumClipboardFormats(0) == binaryFmt, "enum_returns_private_format");

    HGLOBAL got = GetClipboardData(binaryFmt);
    check_true(got != 0, "get_private_binary_format");
    check_true(got != source, "get_returns_process_owned_copy_in_sdk_lane");
    check_true(GlobalSize(got) == sizeof(payload), "global_size_preserves_binary_length");
    const unsigned char* p = (const unsigned char*)GlobalLock(got);
    check_true(p != NULL, "lock_returned_binary_global");
    check_true(p && memcmp(p, payload, sizeof(payload)) == 0, "binary_payload_roundtrips_with_embedded_nul");
    if (p) GlobalUnlock(got);
    GlobalFree(got);

    check_true(EmptyClipboard(), "empty_before_text_pair");
    static const char textPayload[] = "hello sdk clipboard";
    source = make_global_bytes((const unsigned char*)textPayload, (DWORD)sizeof(textPayload));
    check_true(source != 0, "make_text_global_payload");
    check_true(SetClipboardData(CF_TEXT, source) == source, "set_cf_text");
    check_true(IsClipboardFormatAvailable(CF_UNICODETEXT), "unicode_text_synth_available");
    HGLOBAL wide = GetClipboardData(CF_UNICODETEXT);
    check_true(wide != 0, "get_synthesized_unicode_text");
    const WCHAR* wp = (const WCHAR*)GlobalLock(wide);
    check_true(wp && wp[0] == L'h' && wp[1] == L'e' && wp[5] == L' ',
               "synthesized_unicode_text_content");
    if (wp) GlobalUnlock(wide);
    GlobalFree(wide);

    check_true(CloseClipboard(), "close_clipboard");

    if (g_failures) {
        fprintf(stderr, "FAIL: v1041 SDK clipboard binary payload authority: %u/%u failed\n",
                g_failures, g_checks);
        return 1;
    }
    printf("PASS: v1041 SDK clipboard binary payload authority: %u/%u passed\n",
           g_checks, g_checks);
    return 0;
}
