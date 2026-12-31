// Copying on one PC and pasting on the other, and the folder where received
// files land.
//
// The always-on part runs as Windows itself. It only touches the clipboard and
// files while a person is signed in, and files only with that person's rights.
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <sddl.h>
#include <wincodec.h>
#include <wtsapi32.h>
#include <stdint.h>
#include <string.h>

#define DROP(p) do { if (p) { IUnknown_Release((IUnknown *)(p)); (p) = NULL; } } while (0)
#define MAX_COPY (32u << 20)
#define MAX_PIXELS (100ull << 20)

// What a copied item starts with: its kind, and whether it is a secret.
//   'T' text (UTF-8)   'P' picture (PNG)   'E' the secret was cleared
enum { SECRET = 1 };

static DWORD g_seen;                // clipboard number that both PCs know
static volatile LONG g_secret;      // the last copy came from a password manager
static SRWLOCK g_lock = SRWLOCK_INIT;

// ---- whose clipboard and files ---------------------------------------------

static int i_am_windows(void) {
    static volatile LONG known;     // 1 no, 2 yes
    if (!known) {
        BYTE sid[SECURITY_MAX_SID_SIZE];
        DWORD n = sizeof sid;
        BOOL yes = FALSE;
        if (!CreateWellKnownSid(WinLocalSystemSid, NULL, sid, &n) || !CheckTokenMembership(NULL, sid, &yes)) yes = FALSE;
        InterlockedExchange(&known, yes ? 2 : 1);
    }
    return known == 2;
}

// The signed-in person: a handle, 0 for this process's own user, -1 for nobody.
int64_t sh_person(void) {
    DWORD session = 0;
    HANDLE t = NULL;
    if (!i_am_windows()) return 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session) || !WTSQueryUserToken(session, &t) || !t) return -1;
    return (int64_t)(intptr_t)t;
}

void sh_person_done(int64_t person) {
    if (person > 0) CloseHandle((HANDLE)(intptr_t)person);
}

static int someone_here(void) {
    int64_t p = sh_person();
    sh_person_done(p);
    return p >= 0;
}

static int64_t to_utf8(const wchar_t *s, int len, uint8_t *out, size_t cap) {
    if (len == 0) return 0;
    int n = WideCharToMultiByte(CP_UTF8, 0, s, len, (char *)out, cap > INT_MAX ? INT_MAX : (int)cap, NULL, NULL);
    return n > 0 ? n : -1;
}

// Downloads\RoninDesk of that person. Returns the length, or -1.
int64_t sh_inbox(int64_t person, uint8_t *out, size_t cap) {
    wchar_t *base = NULL, path[MAX_PATH + 16];
    int64_t n = -1;
    if (person < 0) return -1;
    if (SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_Downloads, 0, person ? (HANDLE)(intptr_t)person : NULL, &base)) && wcslen(base) < MAX_PATH) {
        wcscpy_s(path, MAX_PATH + 16, base);
        wcscat_s(path, MAX_PATH + 16, L"\\RoninDesk");
        n = to_utf8(path, (int)wcslen(path), out, cap);
    }
    CoTaskMemFree(base);
    return n;
}

// ---- clipboard -------------------------------------------------------------

static int open_clipboard(void) {
    for (int i = 0; i < 20; i++) {
        if (OpenClipboard(NULL)) return 1;
        Sleep(10);
    }
    return 0;
}

static UINT fmt_png(void) { return RegisterClipboardFormatW(L"PNG"); }
static UINT fmt_hide(void) { return RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing"); }
static UINT fmt_history(void) { return RegisterClipboardFormatW(L"CanIncludeInClipboardHistory"); }

// Password managers mark what they copy, so that it is not kept anywhere.
static int is_secret(void) {
    if (IsClipboardFormatAvailable(fmt_hide())) return 1;
    HANDLE h = IsClipboardFormatAvailable(fmt_history()) ? GetClipboardData(fmt_history()) : NULL;
    int secret = 0;
    if (h && GlobalSize(h) >= 4) {
        const DWORD *v = GlobalLock(h);
        if (v) { secret = *v == 0; GlobalUnlock(h); }
    }
    return secret;
}

// Starts afresh. `known` = what is on the clipboard now is not news.
void sh_start(uint32_t known) {
    AcquireSRWLockExclusive(&g_lock);
    g_seen = known ? GetClipboardSequenceNumber() : 0;
    g_secret = 0;
    ReleaseSRWLockExclusive(&g_lock);
}

// 0 = nothing new, 1 = new text, 2 = new picture, 3 = a secret was cleared.
// Anything else that is copied stays on this PC.
int64_t sh_news(void) {
    DWORD now = GetClipboardSequenceNumber();
    int64_t kind = 0;
    if (now == g_seen || now == 0) return 0;
    AcquireSRWLockExclusive(&g_lock);
    if (now != g_seen) {
        g_seen = now;
        if (IsClipboardFormatAvailable(CF_HDROP)) kind = 0;
        else if (IsClipboardFormatAvailable(CF_UNICODETEXT)) kind = 1;
        else if (IsClipboardFormatAvailable(fmt_png()) || IsClipboardFormatAvailable(CF_DIB)) kind = 2;
        else if (g_secret && CountClipboardFormats() == 0) kind = 3;
    }
    ReleaseSRWLockExclusive(&g_lock);
    return kind && someone_here() ? kind : 0;
}

static int64_t read_text(uint8_t *out, size_t cap) {
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    const wchar_t *s = h ? GlobalLock(h) : NULL;
    int64_t n = -1;
    if (s) {
        size_t len = wcsnlen(s, GlobalSize(h) / 2);
        if (len > 0 && len < MAX_COPY) n = to_utf8(s, (int)len, out, cap);
        GlobalUnlock(h);
    }
    return n;
}

// A device-independent bitmap starts with a header; this finds the pixels.
static size_t dib_offset(const BITMAPINFOHEADER *b, size_t size) {
    if (size < sizeof *b || b->biSize < sizeof *b || b->biSize > size) return 0;
    size_t colors = b->biClrUsed ? b->biClrUsed : b->biBitCount <= 8 ? (size_t)1 << b->biBitCount : 0;
    if (colors > 256) return 0;
    size_t at = b->biSize + colors * 4;
    if (b->biSize == sizeof *b && b->biCompression == BI_BITFIELDS) at += 12;
    return at < size ? at : 0;
}

static IWICImagingFactory *images(void) {
    IWICImagingFactory *f = NULL;
    if (FAILED(CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory, (void **)&f))) return NULL;
    return f;
}

static IWICBitmapFrameDecode *decode(IWICImagingFactory *f, IStream *s) {
    IWICBitmapDecoder *d = NULL;
    IWICBitmapFrameDecode *frame = NULL;
    UINT w = 0, h = 0;
    if (SUCCEEDED(IWICImagingFactory_CreateDecoderFromStream(f, s, NULL, WICDecodeMetadataCacheOnDemand, &d))) IWICBitmapDecoder_GetFrame(d, 0, &frame);
    DROP(d);
    if (frame && (FAILED(IWICBitmapFrameDecode_GetSize(frame, &w, &h)) || !w || !h || (uint64_t)w * h > MAX_PIXELS)) DROP(frame);
    return frame;
}

static int64_t copy_stream(IStream *s, uint8_t *out, size_t cap) {
    STATSTG st;
    LARGE_INTEGER zero = {0};
    ULONG got = 0;
    if (FAILED(IStream_Stat(s, &st, STATFLAG_NONAME)) || st.cbSize.QuadPart == 0 || st.cbSize.QuadPart > cap) return -1;
    IStream_Seek(s, zero, STREAM_SEEK_SET, NULL);
    if (FAILED(IStream_Read(s, out, (ULONG)st.cbSize.QuadPart, &got)) || got != st.cbSize.QuadPart) return -1;
    return got;
}

// Packs the raw picture of a screenshot as PNG.
static int64_t dib_to_png(const uint8_t *dib, size_t size, uint8_t *out, size_t cap) {
    const BITMAPINFOHEADER *b = (const BITMAPINFOHEADER *)dib;
    size_t at = dib_offset(b, size);
    if (!at) return -1;
    BITMAPFILEHEADER head = {0};
    head.bfType = 0x4D42;
    head.bfSize = (DWORD)(sizeof head + size);
    head.bfOffBits = (DWORD)(sizeof head + at);
    IWICImagingFactory *f = images();
    IStream *in = NULL, *to = NULL;
    IWICBitmapFrameDecode *frame = NULL;
    IWICBitmapEncoder *enc = NULL;
    IWICBitmapFrameEncode *page = NULL;
    IWICBitmapSource *plain = NULL;
    LARGE_INTEGER zero = {0};
    int64_t n = -1;
    if (f && SUCCEEDED(CreateStreamOnHGlobal(NULL, TRUE, &in)) && SUCCEEDED(CreateStreamOnHGlobal(NULL, TRUE, &to)) &&
        SUCCEEDED(IStream_Write(in, &head, sizeof head, NULL)) && SUCCEEDED(IStream_Write(in, dib, (ULONG)size, NULL)) &&
        SUCCEEDED(IStream_Seek(in, zero, STREAM_SEEK_SET, NULL)) && (frame = decode(f, in)) != NULL &&
        SUCCEEDED(WICConvertBitmapSource(&GUID_WICPixelFormat24bppBGR, (IWICBitmapSource *)frame, &plain)) &&
        SUCCEEDED(IWICImagingFactory_CreateEncoder(f, &GUID_ContainerFormatPng, NULL, &enc)) &&
        SUCCEEDED(IWICBitmapEncoder_Initialize(enc, to, WICBitmapEncoderNoCache)) &&
        SUCCEEDED(IWICBitmapEncoder_CreateNewFrame(enc, &page, NULL)) && SUCCEEDED(IWICBitmapFrameEncode_Initialize(page, NULL)) &&
        SUCCEEDED(IWICBitmapFrameEncode_WriteSource(page, plain, NULL)) && SUCCEEDED(IWICBitmapFrameEncode_Commit(page)) &&
        SUCCEEDED(IWICBitmapEncoder_Commit(enc))) n = copy_stream(to, out, cap);
    DROP(page);
    DROP(enc);
    DROP(plain);
    DROP(frame);
    DROP(to);
    DROP(in);
    DROP(f);
    return n;
}

// Reads the clipboard into `out`: kind, flags, then the content. Returns the
// size, or 0 when it holds nothing that can be sent.
int64_t sh_read(uint8_t *out, size_t cap) {
    uint8_t *raw = NULL;
    size_t raw_size = 0;
    int64_t n = -1;
    if (cap < 16 || !open_clipboard()) return 0;
    out[1] = is_secret() ? SECRET : 0;
    InterlockedExchange(&g_secret, out[1]);
    if (IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        out[0] = 'T';
        n = read_text(out + 2, cap - 2);
    } else {
        // The picture is copied first: packing it takes a while, and nobody else
        // can use the clipboard until it is closed.
        UINT png = fmt_png();
        int packed = IsClipboardFormatAvailable(png);
        HANDLE h = GetClipboardData(packed ? png : CF_DIB);
        const uint8_t *p = h ? GlobalLock(h) : NULL;
        if (p) {
            raw_size = GlobalSize(h);
            if (raw_size && raw_size < MAX_PIXELS * 4 && (raw = HeapAlloc(GetProcessHeap(), 0, raw_size)) != NULL) memcpy(raw, p, raw_size);
            GlobalUnlock(h);
        }
        out[0] = 'P';
        if (raw && packed) {
            CloseClipboard();
            if (raw_size <= cap - 2) { memcpy(out + 2, raw, raw_size); n = (int64_t)raw_size; }
        } else if (raw) {
            CloseClipboard();
            HRESULT com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
            n = dib_to_png(raw, raw_size, out + 2, cap - 2);
            if (SUCCEEDED(com)) CoUninitialize();
        }
        if (raw) { HeapFree(GetProcessHeap(), 0, raw); return n > 0 ? n + 2 : 0; }
    }
    CloseClipboard();
    return n > 0 ? n + 2 : 0;
}

static HGLOBAL keep(const void *data, size_t size) {
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, size);
    void *p = h ? GlobalLock(h) : NULL;
    if (!p) { if (h) GlobalFree(h); return NULL; }
    if (data) memcpy(p, data, size); else memset(p, 0, size);
    GlobalUnlock(h);
    return h;
}

static HGLOBAL text_block(const uint8_t *s, size_t len) {
    int n = MultiByteToWideChar(CP_UTF8, 0, (const char *)s, (int)len, NULL, 0);
    HGLOBAL h = n > 0 ? keep(NULL, ((size_t)n + 1) * 2) : NULL;
    wchar_t *p = h ? GlobalLock(h) : NULL;
    if (!p) return h;
    MultiByteToWideChar(CP_UTF8, 0, (const char *)s, (int)len, p, n);
    GlobalUnlock(h);
    return h;
}

// Unpacks a PNG to the plain picture that every program can paste.
static HGLOBAL png_to_dib(const uint8_t *png, size_t size) {
    IWICImagingFactory *f = images();
    IStream *in = NULL;
    IWICBitmapFrameDecode *frame = NULL;
    IWICBitmapSource *plain = NULL;
    IWICBitmapFlipRotator *flip = NULL;
    LARGE_INTEGER zero = {0};
    HGLOBAL h = NULL;
    UINT w = 0, tall = 0;
    if (f && SUCCEEDED(CreateStreamOnHGlobal(NULL, TRUE, &in)) && SUCCEEDED(IStream_Write(in, png, (ULONG)size, NULL)) &&
        SUCCEEDED(IStream_Seek(in, zero, STREAM_SEEK_SET, NULL)) && (frame = decode(f, in)) != NULL &&
        SUCCEEDED(IWICBitmapFrameDecode_GetSize(frame, &w, &tall)) &&
        SUCCEEDED(WICConvertBitmapSource(&GUID_WICPixelFormat32bppBGRA, (IWICBitmapSource *)frame, &plain)) &&
        SUCCEEDED(IWICImagingFactory_CreateBitmapFlipRotator(f, &flip)) &&
        SUCCEEDED(IWICBitmapFlipRotator_Initialize(flip, plain, WICBitmapTransformFlipVertical))) {
        size_t bytes = (size_t)w * 4 * tall;
        h = keep(NULL, sizeof(BITMAPINFOHEADER) + bytes);
        BITMAPINFOHEADER *b = h ? GlobalLock(h) : NULL;
        if (b) {
            b->biSize = sizeof *b;
            b->biWidth = (LONG)w;
            b->biHeight = (LONG)tall;
            b->biPlanes = 1;
            b->biBitCount = 32;
            b->biSizeImage = (DWORD)bytes;
            HRESULT hr = IWICBitmapFlipRotator_CopyPixels(flip, NULL, w * 4, (UINT)bytes, (BYTE *)(b + 1));
            GlobalUnlock(h);
            if (FAILED(hr)) { GlobalFree(h); h = NULL; }
        }
    }
    DROP(flip);
    DROP(plain);
    DROP(frame);
    DROP(in);
    DROP(f);
    return h;
}

static void put(UINT format, HGLOBAL h) {
    if (h && !SetClipboardData(format, h)) GlobalFree(h);
}

// Puts an item from the other PC on this clipboard. 1 = done.
int64_t sh_write(const uint8_t *data, size_t len) {
    static const uint8_t sign[8] = { 0x89, 'P', 'N', 'G', 13, 10, 26, 10 };
    HGLOBAL text = NULL, dib = NULL, png = NULL;
    if (!data || len < 2 || len > MAX_COPY || !someone_here()) return 0;
    int secret = data[1] & SECRET;
    if (data[0] == 'T' && len > 2) {
        text = text_block(data + 2, len - 2);
        if (!text) return 0;
    } else if (data[0] == 'P' && len > 10 && memcmp(data + 2, sign, 8) == 0) {
        HRESULT com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
        dib = png_to_dib(data + 2, len - 2);
        if (SUCCEEDED(com)) CoUninitialize();
        if (!dib) return 0;
        png = keep(data + 2, len - 2);
    } else if (data[0] != 'E' || !g_secret) {
        return 0;
    }
    AcquireSRWLockExclusive(&g_lock);
    int ok = open_clipboard();
    if (ok) {
        EmptyClipboard();
        if (secret) {
            DWORD no = 0;
            put(fmt_hide(), keep(&no, sizeof no));
            put(fmt_history(), keep(&no, sizeof no));
            put(RegisterClipboardFormatW(L"CanUploadToCloudClipboard"), keep(&no, sizeof no));
        }
        if (text) put(CF_UNICODETEXT, text);
        if (dib) put(CF_DIB, dib);
        if (png) put(fmt_png(), png);
        CloseClipboard();
        // Our own change must not be sent back.
        g_seen = GetClipboardSequenceNumber();
        InterlockedExchange(&g_secret, secret);
    } else {
        if (text) GlobalFree(text);
        if (dib) GlobalFree(dib);
        if (png) GlobalFree(png);
    }
    ReleaseSRWLockExclusive(&g_lock);
    return ok;
}

// ---- copied files ----------------------------------------------------------

// Full paths in a drop or copy, as UTF-8 with a line break after each.
int64_t sh_paths(void *drop, uint8_t *out, size_t cap) {
    HDROP d = drop;
    UINT count = DragQueryFileW(d, 0xFFFFFFFFu, NULL, 0);
    size_t at = 0;
    for (UINT i = 0; i < count; i++) {
        UINT len = DragQueryFileW(d, i, NULL, 0);
        wchar_t *s = HeapAlloc(GetProcessHeap(), 0, ((size_t)len + 1) * 2);
        if (!s) return -1;
        DragQueryFileW(d, i, s, len + 1);
        int64_t n = at + 1 < cap ? to_utf8(s, (int)len, out + at, cap - at - 1) : -1;
        HeapFree(GetProcessHeap(), 0, s);
        if (n < 0) return -1;
        at += (size_t)n;
        out[at++] = '\n';
    }
    return (int64_t)at;
}

// Files that were copied in Explorer. 0 = none.
int64_t sh_copied_files(uint8_t *out, size_t cap) {
    int64_t n = 0;
    if (!someone_here() || !IsClipboardFormatAvailable(CF_HDROP) || !open_clipboard()) return 0;
    HANDLE h = GetClipboardData(CF_HDROP);
    if (h) n = sh_paths(h, out, cap);
    CloseClipboard();
    return n < 0 ? 0 : n;
}

// Puts received files on the clipboard, ready to paste into any folder.
int64_t sh_offer_files(const uint8_t *paths, size_t len) {
    if (!paths || !len || len > (4u << 20)) return 0;
    int n = MultiByteToWideChar(CP_UTF8, 0, (const char *)paths, (int)len, NULL, 0);
    HGLOBAL h = n > 0 ? keep(NULL, sizeof(DROPFILES) + ((size_t)n + 2) * 2) : NULL;
    DROPFILES *d = h ? GlobalLock(h) : NULL;
    if (!d) return 0;
    d->pFiles = sizeof *d;
    d->fWide = TRUE;
    wchar_t *s = (wchar_t *)(d + 1);
    MultiByteToWideChar(CP_UTF8, 0, (const char *)paths, (int)len, s, n);
    for (int i = 0; i < n; i++) if (s[i] == L'\n') s[i] = 0;
    GlobalUnlock(h);
    AcquireSRWLockExclusive(&g_lock);
    int ok = open_clipboard();
    if (ok) {
        DWORD copy = DROPEFFECT_COPY;
        EmptyClipboard();
        put(CF_HDROP, h);
        put(RegisterClipboardFormatW(L"Preferred DropEffect"), keep(&copy, sizeof copy));
        CloseClipboard();
        g_seen = GetClipboardSequenceNumber();
    } else {
        GlobalFree(h);
    }
    ReleaseSRWLockExclusive(&g_lock);
    return ok;
}
