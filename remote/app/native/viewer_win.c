// The controlling PC: a window that shows the other screen and collects mouse
// and keyboard input for it.
//
// The window lives on its own thread. vw_frame is called by the thread that
// receives video and vw_input by the one that sends input.
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <dwmapi.h>
#include <d3d11.h>
#include <d3d10.h>
#include <dxgi1_2.h>
#include <strmif.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <wmcodecdsp.h>
#include <codecapi.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define DROP(p) do { if (p) { IUnknown_Release((IUnknown *)(p)); (p) = NULL; } } while (0)
#define EVENT_SIZE 8
#define QUEUE 512u
#define WM_APP_QUIT (WM_APP + 1)
#define WM_APP_NOTE (WM_APP + 2)
#define MAX_PATHS (1u << 20)

int64_t sh_paths(void *drop, uint8_t *out, size_t cap);          // share_win.c
int64_t sh_copied_files(uint8_t *out, size_t cap);

static struct {
    HWND hwnd;
    HANDLE thread, ready, wake;
    HHOOK hook;
    wchar_t title[128];
    CRITICAL_SECTION lock;      // guards the drawing objects
    CRITICAL_SECTION qlock;     // guards the input queue
    uint8_t queue[QUEUE][EVENT_SIZE];
    uint32_t head, tail;
    volatile LONG closed;
    uint8_t held[512];          // keys held down: scan code + 256 when extended
    uint8_t buttons;
    int active, full;
    WINDOWPLACEMENT place;

    ID3D11Device *dev;
    ID3D11DeviceContext *ctx;
    ID3D11VideoDevice *vdev;
    ID3D11VideoContext *vctx;
    ID3D11VideoProcessorEnumerator *vpe;
    ID3D11VideoProcessor *vp;
    IDXGISwapChain1 *chain;
    IMFDXGIDeviceManager *mgr;
    IMFTransform *dec;
    ID3D11Texture2D *last;      // newest picture, for redrawing after a resize
    UINT last_slice;
    uint32_t vid_w, vid_h, tex_w, tex_h, out_w, out_h, vpe_w, vpe_h;
    int mf, inited;
    int hevc;                   // what the decoder is open for
    int need_key, bad;          // pictures in between are useless until a full one
    volatile LONG ask;          // a file button that was pressed: ASK_*
    uint8_t *drop;              // files dropped on the window, guarded by qlock
    size_t drop_len;
    int64_t frame_no, shown;
} V;

enum { ASK_NOTHING, ASK_SEND, ASK_GET, ASK_STOP };
static volatile LONG g_no_hevc;  // H.265 turned out not to work here

// ---- input queue -----------------------------------------------------------
// Event: kind, a, b, c, then two 16-bit numbers (little endian).
//   'M' move x y   'B' button(a) down(b)   'W' sideways(a) amount(x)
//   'K' scan(a) extended(b) down(c)

static void push(uint8_t kind, uint8_t a, uint8_t b, uint8_t c, uint16_t x, uint16_t y) {
    EnterCriticalSection(&V.qlock);
    uint32_t used = V.head - V.tail;
    uint8_t *prev = V.queue[(V.head - 1u) % QUEUE];
    // Only the newest mouse position matters.
    if (kind == 'M' && used && prev[0] == 'M') {
        prev[4] = (uint8_t)x; prev[5] = (uint8_t)(x >> 8);
        prev[6] = (uint8_t)y; prev[7] = (uint8_t)(y >> 8);
    } else if (used < QUEUE) {
        uint8_t e[EVENT_SIZE] = { kind, a, b, c, (uint8_t)x, (uint8_t)(x >> 8), (uint8_t)y, (uint8_t)(y >> 8) };
        memcpy(V.queue[V.head % QUEUE], e, EVENT_SIZE);
        V.head++;
    }
    LeaveCriticalSection(&V.qlock);
    SetEvent(V.wake);
}

static void key(uint32_t scan, int extended, int down) {
    if (scan == 0 || scan > 255) return;
    V.held[scan + (extended ? 256 : 0)] = (uint8_t)down;
    push('K', (uint8_t)scan, (uint8_t)extended, (uint8_t)down, 0, 0);
}

// Nothing may stay pressed on the other PC when this window loses the keyboard.
static void let_go(void) {
    for (int i = 0; i < 512; i++)
        if (V.held[i]) key((uint32_t)i & 255u, i > 255, 0);
    for (uint8_t b = 0; b < 5; b++)
        if (V.buttons & (1u << b)) push('B', b, 0, 0, 0, 0);
    V.buttons = 0;
    if (GetCapture() == V.hwnd) ReleaseCapture();
}

// Where the picture sits inside the window, keeping its shape.
void vw_fit(uint32_t vw, uint32_t vh, uint32_t ww, uint32_t wh, int32_t *out4) {
    uint64_t w = ww, h = wh;
    if (vw && vh) {
        if ((uint64_t)ww * vh > (uint64_t)wh * vw) w = (uint64_t)wh * vw / vh; else h = (uint64_t)ww * vh / vw;
    }
    out4[0] = (int32_t)((ww - w) / 2);
    out4[1] = (int32_t)((wh - h) / 2);
    out4[2] = (int32_t)w;
    out4[3] = (int32_t)h;
}

// Window position to 0..65535 on the other screen, clamped to its edges.
uint32_t vw_scale(int32_t at, int32_t start, int32_t size) {
    int64_t p = (int64_t)at - start;
    if (size <= 1 || p <= 0) return 0;
    if (p >= size - 1) return 65535u;
    return (uint32_t)(p * 65535 / (size - 1));
}

static void mouse(LPARAM l) {
    RECT r;
    int32_t f[4];
    GetClientRect(V.hwnd, &r);
    vw_fit(V.vid_w, V.vid_h, (uint32_t)r.right, (uint32_t)r.bottom, f);
    push('M', 0, 0, 0, (uint16_t)vw_scale(GET_X_LPARAM(l), f[0], f[2]), (uint16_t)vw_scale(GET_Y_LPARAM(l), f[1], f[3]));
}

static void button(uint8_t b, int down, LPARAM l) {
    mouse(l);
    if (down) { V.buttons |= (uint8_t)(1u << b); SetCapture(V.hwnd); }
    else { V.buttons &= (uint8_t)~(1u << b); if (!V.buttons) ReleaseCapture(); }
    push('B', b, (uint8_t)down, 0, 0, 0);
}

static void toggle_full(void) {
    LONG_PTR style = GetWindowLongPtrW(V.hwnd, GWL_STYLE);
    MONITORINFO m = {0};
    m.cbSize = sizeof m;
    if (!V.full) {
        V.place.length = sizeof V.place;
        GetWindowPlacement(V.hwnd, &V.place);
        GetMonitorInfoW(MonitorFromWindow(V.hwnd, MONITOR_DEFAULTTONEAREST), &m);
        SetWindowLongPtrW(V.hwnd, GWL_STYLE, style & ~(LONG_PTR)WS_OVERLAPPEDWINDOW);
        SetWindowPos(V.hwnd, HWND_TOP, m.rcMonitor.left, m.rcMonitor.top, m.rcMonitor.right - m.rcMonitor.left,
            m.rcMonitor.bottom - m.rcMonitor.top, SWP_FRAMECHANGED);
    } else {
        SetWindowLongPtrW(V.hwnd, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
        SetWindowPlacement(V.hwnd, &V.place);
        SetWindowPos(V.hwnd, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    }
    V.full = !V.full;
}

// Sees every key while the window is active, so Alt+Tab and the Windows key go
// to the other PC. F11 stays here and switches full screen.
static LRESULT CALLBACK on_key(int code, WPARAM w, LPARAM l) {
    if (code == HC_ACTION && V.active) {
        const KBDLLHOOKSTRUCT *k = (const KBDLLHOOKSTRUCT *)l;
        int down = w == WM_KEYDOWN || w == WM_SYSKEYDOWN;
        if (!(k->flags & LLKHF_INJECTED) || k->scanCode) {
            if (k->vkCode == VK_F11) { if (down) PostMessageW(V.hwnd, WM_APP, 0, 0); return 1; }
            key(k->scanCode & 255u, (k->flags & LLKHF_EXTENDED) != 0, down);
            return 1;
        }
    }
    return CallNextHookEx(NULL, code, w, l);
}

static void draw(void);

// ---- the panel: numbers and options over the picture -----------------------

enum { ACT_NONE, ACT_TOGGLE, ACT_AUTO, ACT_SHARP, ACT_FAST, ACT_30, ACT_60, ACT_KEEP, ACT_HIDE, ACT_FULL, ACT_END, ACT_SEND, ACT_GET, ACT_STOP };

#define INK RGB(5, 7, 13)
#define PAPER RGB(234, 246, 246)
#define QUIET RGB(132, 148, 160)
#define LINE RGB(38, 46, 58)
#define CYAN RGB(34, 193, 241)
#define BLUE RGB(11, 97, 205)
#define PINK RGB(233, 52, 113)

static struct {
    HWND wnd;
    HFONT font;
    int open, dpi, over;
    volatile LONG fps, delay_ms, ping_ms, direct, kbps, w, h;    // numbers
    volatile LONG opt_fps, opt_quality, opt_keep;                // choices
    struct { RECT r; int act; } hit[20];
    int hits;
    wchar_t note[96];                                            // news about files
    int part;                    // thousandths done, or -1
    CRITICAL_SECTION lock;       // guards the note
    int locked;
} P;

#define NOTE_TALL 26

static int px(int v) { return MulDiv(v, P.dpi, 96); }

static void panel_place(void) {
    RECT c;
    POINT at = { 0, 0 };
    if (!P.wnd || !V.hwnd) return;
    GetClientRect(V.hwnd, &c);
    ClientToScreen(V.hwnd, &at);
    int note = P.note[0] != 0;
    int w = px(P.open || note ? 340 : 270), h = px((P.open ? 354 : 30) + (note ? NOTE_TALL : 0));
    int want = IsWindowVisible(V.hwnd) && !IsIconic(V.hwnd) && (P.open || P.opt_keep || P.over || note) && c.right > w;
    SetWindowPos(P.wnd, NULL, at.x + (c.right - w) / 2, at.y, w, h,
        SWP_NOACTIVATE | SWP_NOZORDER | (want ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
}

static void say(HDC d, const wchar_t *s, int x, int y, int w, int h, COLORREF ink, UINT how) {
    RECT r = { x, y, x + w, y + h };
    SetTextColor(d, ink);
    DrawTextW(d, s, -1, &r, how | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
}

static void block(HDC d, int x, int y, int w, int h, COLORREF c) {
    RECT r = { x, y, x + w, y + h };
    SetDCBrushColor(d, c);
    FillRect(d, &r, (HBRUSH)GetStockObject(DC_BRUSH));
}

static void hit(int x, int y, int w, int h, int act) {
    RECT r = { x, y, x + w, y + h };
    P.hit[P.hits].r = r;
    P.hit[P.hits++].act = act;
}

// Two choices or more side by side; the current one is filled.
static void choice(HDC d, int right, int y, int row, const wchar_t *const *names, const int *acts, int n, int on) {
    int w = px(56), h = px(22);
    for (int i = n - 1; i >= 0; i--) {
        int x = right - w * (n - i);
        block(d, x, y + (row - h) / 2, w - px(2), h, i == on ? CYAN : LINE);
        say(d, names[i], x, y, w - px(2), row, i == on ? INK : PAPER, DT_CENTER);
        hit(x, y, w, row, acts[i]);
    }
}

static void panel_paint(HWND wnd) {
    static const uint8_t bayer[4][4] = { { 0, 8, 2, 10 }, { 12, 4, 14, 6 }, { 3, 11, 1, 9 }, { 15, 7, 13, 5 } };
    PAINTSTRUCT ps;
    RECT c;
    wchar_t t[96];
    HDC real = BeginPaint(wnd, &ps);
    GetClientRect(wnd, &c);
    HDC d = CreateCompatibleDC(real);
    HBITMAP bmp = CreateCompatibleBitmap(real, c.right, c.bottom);
    HGDIOBJ was = SelectObject(d, bmp);
    SelectObject(d, P.font);
    SetBkMode(d, TRANSPARENT);
    block(d, 0, 0, c.right, c.bottom, INK);
    P.hits = 0;

    int pad = px(14), top = px(30);
    if (P.fps > 1) swprintf(t, 96, L"%ld fps", P.fps); else wcscpy(t, L"Still");
    say(d, t, pad, 0, px(70), top, PAPER, DT_LEFT);
    if (P.delay_ms > 0) swprintf(t, 96, L"%ld ms", P.delay_ms); else swprintf(t, 96, L"%ld ms", P.ping_ms);
    LONG slow = P.delay_ms > 0 ? P.delay_ms : P.ping_ms;
    say(d, t, px(88), 0, px(70), top, slow > 120 ? PINK : CYAN, DT_LEFT);
    say(d, P.direct ? L"Direct" : L"Relay", px(160), 0, px(60), top, P.direct ? PAPER : PINK, DT_LEFT);
    say(d, P.open ? L"\x25B2" : L"\x25BC", c.right - px(34), 0, px(20), top, QUIET, DT_CENTER);
    hit(0, 0, c.right, top, ACT_TOGGLE);
    if (P.note[0]) {
        int y = top, tall = px(NOTE_TALL), busy;
        EnterCriticalSection(&P.lock);
        wcscpy_s(t, 96, P.note);
        int part = P.part;
        LeaveCriticalSection(&P.lock);
        busy = part >= 0;
        block(d, 0, y, c.right, tall, LINE);
        say(d, t, pad, y, c.right - pad * 2 - (busy ? px(50) : 0), tall, PAPER, DT_LEFT);
        if (busy) {
            block(d, 0, y + tall - px(2), MulDiv(c.right, part, 1000), px(2), CYAN);
            say(d, L"Stop", c.right - pad - px(40), y, px(40), tall, PINK, DT_RIGHT);
            hit(c.right - pad - px(50), y, px(50) + pad, tall, ACT_STOP);
        }
        top += tall;
    }

    if (P.open) {
        static const wchar_t *const q[] = { L"Auto", L"Sharp", L"Fast" }, *const f[] = { L"30", L"60" }, *const k[] = { L"On", L"Off" };
        static const int qa[] = { ACT_AUTO, ACT_SHARP, ACT_FAST }, fa[] = { ACT_30, ACT_60 }, ka[] = { ACT_KEEP, ACT_HIDE };
        int cell = px(4), y = top;
        // The dither band: cyan into blue into pink, square by square.
        for (int row = 0; row < 8; row++)
            for (int col = 0; col * cell < c.right; col++) {
                int at = row * 48 / 8 + col * cell * 10 / c.right, step = at / 16, part = at % 16;
                static const COLORREF ink[] = { INK, CYAN, BLUE, INK, INK, INK };
                COLORREF a = ink[step > 4 ? 4 : step], b = step == 2 ? PINK : ink[step > 4 ? 5 : step + 1];
                if (step == 3) a = PINK;
                block(d, col * cell, y + row * cell, cell, cell, part > bayer[row & 3][col & 3] ? b : a);
            }
        y += cell * 8 + px(4);
        int row = px(31), right = c.right - pad;
        const wchar_t *names[] = { L"Network", L"Data", L"Picture", L"Quality", L"Frames a second", L"Keep numbers on" };
        for (int i = 0; i < 6; i++, y += row) {
            say(d, names[i], pad, y, px(170), row, QUIET, DT_LEFT);
            if (i == 0) swprintf(t, 96, L"%ld ms, %ls", P.ping_ms, P.direct ? L"direct" : L"through relay");
            if (i == 1) swprintf(t, 96, L"%ld.%ld Mbps", P.kbps / 1000, P.kbps % 1000 / 100);
            if (i == 2) swprintf(t, 96, L"%ld x %ld, %ls", P.w, P.h, V.hevc ? L"H.265" : L"H.264");
            if (i < 3) say(d, t, pad, y, right - pad, row, PAPER, DT_RIGHT);
            if (i == 3) choice(d, right, y, row, q, qa, 3, (int)P.opt_quality);
            if (i == 4) choice(d, right, y, row, f, fa, 2, P.opt_fps == 30 ? 0 : 1);
            if (i == 5) choice(d, right, y, row, k, ka, 2, P.opt_keep ? 0 : 1);
            block(d, pad, y + row - 1, right - pad, 1, LINE);
        }
        y += px(12);
        int half = (right - pad - px(8)) / 2, tall = px(34);
        block(d, pad, y, half, tall, LINE);
        say(d, L"Send copied files", pad, y, half, tall, PAPER, DT_CENTER);
        hit(pad, y, half, tall, ACT_SEND);
        block(d, right - half, y, half, tall, LINE);
        say(d, L"Get copied files", right - half, y, half, tall, PAPER, DT_CENTER);
        hit(right - half, y, half, tall, ACT_GET);
        y += tall + px(8);
        block(d, pad, y, half, tall, LINE);
        say(d, V.full ? L"Window (F11)" : L"Full screen (F11)", pad, y, half, tall, PAPER, DT_CENTER);
        block(d, right - half, y, half, tall, PINK);
        say(d, L"Disconnect", right - half, y, half, tall, RGB(255, 255, 255), DT_CENTER);
        hit(pad, y, half, tall, ACT_FULL);
        hit(right - half, y, half, tall, ACT_END);
    }
    BitBlt(real, 0, 0, c.right, c.bottom, d, 0, 0, SRCCOPY);
    SelectObject(d, was);
    DeleteObject(bmp);
    DeleteDC(d);
    EndPaint(wnd, &ps);
}

static LRESULT CALLBACK on_panel(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_PAINT: panel_paint(h); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_TIMER: {
        if (w == 2) {
            KillTimer(h, 2);
            EnterCriticalSection(&P.lock);
            if (P.part < 0) P.note[0] = 0;
            LeaveCriticalSection(&P.lock);
            panel_place();
            InvalidateRect(h, NULL, FALSE);
            return 0;
        }
        // With the numbers off, the bar only stays while the mouse is on it.
        POINT p;
        RECT r;
        GetCursorPos(&p);
        GetWindowRect(h, &r);
        if (!P.open && !PtInRect(&r, p)) { P.over = 0; KillTimer(h, 1); panel_place(); }
        return 0;
    }
    case WM_LBUTTONUP: {
        POINT p = { GET_X_LPARAM(l), GET_Y_LPARAM(l) };
        for (int i = 0; i < P.hits; i++) {
            if (!PtInRect(&P.hit[i].r, p)) continue;
            switch (P.hit[i].act) {
            case ACT_TOGGLE: P.open = !P.open; break;
            case ACT_AUTO: P.opt_quality = 0; break;
            case ACT_SHARP: P.opt_quality = 1; break;
            case ACT_FAST: P.opt_quality = 2; break;
            case ACT_30: P.opt_fps = 30; break;
            case ACT_60: P.opt_fps = 60; break;
            case ACT_KEEP: P.opt_keep = 1; break;
            case ACT_HIDE: P.opt_keep = 0; P.over = 1; SetTimer(h, 1, 700, NULL); break;
            case ACT_FULL: PostMessageW(V.hwnd, WM_APP, 0, 0); break;
            case ACT_END: PostMessageW(V.hwnd, WM_CLOSE, 0, 0); return 0;
            case ACT_SEND: InterlockedExchange(&V.ask, ASK_SEND); break;
            case ACT_GET: InterlockedExchange(&V.ask, ASK_GET); break;
            case ACT_STOP: InterlockedExchange(&V.ask, ASK_STOP); break;
            }
            SetEvent(V.wake);
            panel_place();
            InvalidateRect(h, NULL, FALSE);
            break;
        }
        return 0;
    }
    }
    return DefWindowProcW(h, m, w, l);
}

static void panel_make(HINSTANCE inst) {
    WNDCLASSW c = {0};
    P.dpi = (int)GetDpiForWindow(V.hwnd);
    c.lpfnWndProc = on_panel;
    c.hInstance = inst;
    c.lpszClassName = L"RemotePanel";
    c.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    RegisterClassW(&c);
    P.font = CreateFontW(-px(12), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, FIXED_PITCH, L"Consolas");
    P.wnd = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, c.lpszClassName, L"Remote panel", WS_POPUP, 0, 0, 10, 10, V.hwnd, NULL, inst, NULL);
}

// The mouse touching the top edge brings the bar back when it is hidden.
static void panel_peek(int y) {
    if (P.opt_keep || P.over || P.open || y > px(3) || V.buttons) return;
    P.over = 1;
    SetTimer(P.wnd, 1, 700, NULL);
    panel_place();
}

// Choices to start with: quality 0 auto, 1 sharp, 2 fast.
void vw_choose(uint32_t fps, uint32_t quality, uint32_t keep) {
    P.opt_fps = fps == 30 ? 30 : 60;
    P.opt_quality = quality > 2 ? 0 : (LONG)quality;
    P.opt_keep = keep != 0;
}

// Current choices: frames a second, + 256 * quality, + 65536 when numbers stay on.
int64_t vw_chosen(void) { return P.opt_fps + 256 * P.opt_quality + 65536 * P.opt_keep; }

void vw_numbers(uint32_t fps, uint32_t delay_ms, uint32_t ping_ms, uint32_t direct, uint32_t kbps, uint32_t w, uint32_t h) {
    P.fps = (LONG)fps; P.delay_ms = (LONG)delay_ms; P.ping_ms = (LONG)ping_ms; P.direct = direct != 0;
    P.kbps = (LONG)kbps; P.w = (LONG)w; P.h = (LONG)h;
    if (P.wnd) InvalidateRect(P.wnd, NULL, FALSE);
}

int64_t vw_shown(void) { return V.shown; }

// Shows a line about files under the bar. `part` is how much is done in
// thousandths; with -1 the line goes away by itself after a while.
void vw_note(const uint8_t *text, size_t len, int32_t part) {
    wchar_t t[96] = {0};
    if (!V.inited || !P.locked) return;
    MultiByteToWideChar(CP_UTF8, 0, (const char *)text, (int)(len > 90 ? 90 : len), t, 95);
    EnterCriticalSection(&P.lock);
    wcscpy_s(P.note, 96, t);
    P.part = part > 1000 ? 1000 : part;
    LeaveCriticalSection(&P.lock);
    PostMessageW(V.hwnd, WM_APP_NOTE, 0, 0);
}

// True while the person is using the other PC through this window.
int64_t vw_active(void) { return V.inited && V.active; }

// What the person wants done with files. > 0: that many bytes of paths to send,
// a line break after each. 0: nothing. -2: get the ones copied over there.
// -3: stop. -4: nothing is copied here. -5: more paths than fit.
int64_t vw_files(uint8_t *out, size_t cap) {
    int64_t n = 0;
    if (!V.inited) return 0;
    EnterCriticalSection(&V.qlock);
    if (V.drop) {
        n = V.drop_len <= cap ? (int64_t)V.drop_len : -5;
        if (n > 0) memcpy(out, V.drop, V.drop_len);
        HeapFree(GetProcessHeap(), 0, V.drop);
        V.drop = NULL;
    }
    LeaveCriticalSection(&V.qlock);
    if (n) return n;
    switch (InterlockedExchange(&V.ask, ASK_NOTHING)) {
    case ASK_SEND: n = sh_copied_files(out, cap); return n > 0 ? n : -4;
    case ASK_GET: return -2;
    case ASK_STOP: return -3;
    }
    return 0;
}

static void dropped(HDROP d) {
    uint8_t *b = HeapAlloc(GetProcessHeap(), 0, MAX_PATHS);
    int64_t n = b ? sh_paths(d, b, MAX_PATHS) : 0;
    DragFinish(d);
    EnterCriticalSection(&V.qlock);
    if (V.drop) HeapFree(GetProcessHeap(), 0, V.drop);
    V.drop = n > 0 ? b : NULL;
    V.drop_len = n > 0 ? (size_t)n : 0;
    LeaveCriticalSection(&V.qlock);
    if (b && n <= 0) HeapFree(GetProcessHeap(), 0, b);
    SetEvent(V.wake);
}

static LRESULT CALLBACK on_message(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_MOUSEMOVE: panel_peek(GET_Y_LPARAM(l)); mouse(l); return 0;
    case WM_MOVE: panel_place(); return 0;
    case WM_SHOWWINDOW: PostMessageW(h, WM_MOVE, 0, 0); break;
    case WM_LBUTTONDOWN: button(0, 1, l); return 0;
    case WM_LBUTTONUP: button(0, 0, l); return 0;
    case WM_RBUTTONDOWN: button(1, 1, l); return 0;
    case WM_RBUTTONUP: button(1, 0, l); return 0;
    case WM_MBUTTONDOWN: button(2, 1, l); return 0;
    case WM_MBUTTONUP: button(2, 0, l); return 0;
    case WM_XBUTTONDOWN: button(GET_XBUTTON_WPARAM(w) == XBUTTON1 ? 3 : 4, 1, l); return TRUE;
    case WM_XBUTTONUP: button(GET_XBUTTON_WPARAM(w) == XBUTTON1 ? 3 : 4, 0, l); return TRUE;
    case WM_MOUSEWHEEL: push('W', 0, 0, 0, (uint16_t)GET_WHEEL_DELTA_WPARAM(w), 0); return 0;
    case WM_MOUSEHWHEEL: push('W', 1, 0, 0, (uint16_t)GET_WHEEL_DELTA_WPARAM(w), 0); return 0;
    case WM_ACTIVATE:
        V.active = LOWORD(w) != WA_INACTIVE;
        if (!V.active) let_go();
        SetEvent(V.wake);
        return 0;
    case WM_DROPFILES: dropped((HDROP)w); return 0;
    case WM_APP_NOTE:
        KillTimer(P.wnd, 2);
        if (P.part < 0) SetTimer(P.wnd, 2, 6000, NULL);
        panel_place();
        InvalidateRect(P.wnd, NULL, FALSE);
        return 0;
    case WM_CAPTURECHANGED: if (V.buttons && (HWND)l != h) let_go(); return 0;
    case WM_SIZE: EnterCriticalSection(&V.lock); draw(); LeaveCriticalSection(&V.lock); panel_place(); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_APP: toggle_full(); return 0;
    case WM_APP_QUIT: DestroyWindow(h); return 0;
    case WM_CLOSE: let_go(); DestroyWindow(h); return 0;
    case WM_DESTROY: InterlockedExchange(&V.closed, 1); SetEvent(V.wake); PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static DWORD WINAPI window_thread(void *unused) {
    (void)unused;
    WNDCLASSW c = {0};
    BOOL dark = TRUE;
    RECT area;
    MSG m;
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    c.lpfnWndProc = on_message;
    c.hInstance = GetModuleHandleW(NULL);
    c.lpszClassName = L"RemoteScreen";
    c.hIcon = LoadIconW(c.hInstance, MAKEINTRESOURCEW(1));
    c.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    c.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    RegisterClassW(&c);
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &area, 0);
    int w = (area.right - area.left) * 4 / 5, h = (area.bottom - area.top) * 4 / 5;
    V.hwnd = CreateWindowExW(0, c.lpszClassName, V.title, WS_OVERLAPPEDWINDOW,
        area.left + (area.right - area.left - w) / 2, area.top + (area.bottom - area.top - h) / 2, w, h, NULL, NULL, c.hInstance, NULL);
    if (V.hwnd) {
        DwmSetWindowAttribute(V.hwnd, 20 /* dark title bar */, &dark, sizeof dark);
        panel_make(c.hInstance);
        DragAcceptFiles(V.hwnd, TRUE);
        V.hook = SetWindowsHookExW(WH_KEYBOARD_LL, on_key, c.hInstance, 0);
    }
    SetEvent(V.ready);
    while (V.hwnd && GetMessageW(&m, NULL, 0, 0) > 0) DispatchMessageW(&m);
    if (V.hook) UnhookWindowsHookEx(V.hook);
    V.hook = NULL;
    if (P.font) DeleteObject(P.font);
    P.font = NULL;
    P.wnd = NULL;
    P.open = P.over = 0;
    return 0;
}

// ---- drawing ---------------------------------------------------------------

static int open_device(void) {
    static const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    IDXGIDevice1 *gi = NULL;
    IDXGIAdapter *ad = NULL;
    IDXGIFactory2 *fac = NULL;
    ID3D10Multithread *mt = NULL;
    DXGI_SWAP_CHAIN_DESC1 d = {0};
    UINT token = 0;
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
        levels, 2, D3D11_SDK_VERSION, &V.dev, NULL, &V.ctx);
    if (FAILED(hr)) return 0;
    if (SUCCEEDED(ID3D11Device_QueryInterface(V.dev, &IID_ID3D10Multithread, (void **)&mt))) {
        ID3D10Multithread_SetMultithreadProtected(mt, TRUE);
        ID3D10Multithread_Release(mt);
    }
    if (FAILED(ID3D11Device_QueryInterface(V.dev, &IID_ID3D11VideoDevice, (void **)&V.vdev))) return 0;
    if (FAILED(ID3D11DeviceContext_QueryInterface(V.ctx, &IID_ID3D11VideoContext, (void **)&V.vctx))) return 0;
    hr = ID3D11Device_QueryInterface(V.dev, &IID_IDXGIDevice1, (void **)&gi);
    if (SUCCEEDED(hr)) hr = IDXGIDevice1_GetAdapter(gi, &ad);
    if (SUCCEEDED(hr)) hr = IDXGIAdapter_GetParent(ad, &IID_IDXGIFactory2, (void **)&fac);
    if (SUCCEEDED(hr)) {
        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.BufferCount = 2;
        d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        d.Scaling = DXGI_SCALING_STRETCH;
        d.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        IDXGIDevice1_SetMaximumFrameLatency(gi, 1);
        hr = IDXGIFactory2_CreateSwapChainForHwnd(fac, (IUnknown *)V.dev, V.hwnd, &d, NULL, NULL, &V.chain);
        IDXGIFactory2_MakeWindowAssociation(fac, V.hwnd, DXGI_MWA_NO_ALT_ENTER);
    }
    DROP(fac);
    DROP(ad);
    DROP(gi);
    if (FAILED(hr)) return 0;
    return SUCCEEDED(MFCreateDXGIDeviceManager(&token, &V.mgr)) && SUCCEEDED(IMFDXGIDeviceManager_ResetDevice(V.mgr, (IUnknown *)V.dev, token));
}

static void draw(void) {
    RECT r;
    int32_t f[4];
    ID3D11Texture2D *back = NULL;
    ID3D11VideoProcessorInputView *iv = NULL;
    ID3D11VideoProcessorOutputView *ov = NULL;
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC id = {0};
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC od = {0};
    if (!V.chain || !V.last || !GetClientRect(V.hwnd, &r) || r.right < 8 || r.bottom < 8) return;
    uint32_t w = (uint32_t)r.right, h = (uint32_t)r.bottom;
    if (w != V.out_w || h != V.out_h) {
        ID3D11DeviceContext_ClearState(V.ctx);
        if (FAILED(IDXGISwapChain1_ResizeBuffers(V.chain, 0, w, h, DXGI_FORMAT_UNKNOWN, 0))) return;
        V.out_w = w;
        V.out_h = h;
        DROP(V.vp);
        DROP(V.vpe);
    }
    if (!V.vp || V.vpe_w != V.tex_w || V.vpe_h != V.tex_h) {
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC c = {0};
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE yuv = {0}, rgb = {0};
        D3D11_VIDEO_COLOR black = {0};
        DROP(V.vp);
        DROP(V.vpe);
        c.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        c.InputWidth = V.tex_w;
        c.InputHeight = V.tex_h;
        c.OutputWidth = w;
        c.OutputHeight = h;
        c.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        if (FAILED(ID3D11VideoDevice_CreateVideoProcessorEnumerator(V.vdev, &c, &V.vpe))) return;
        if (FAILED(ID3D11VideoDevice_CreateVideoProcessor(V.vdev, V.vpe, 0, &V.vp))) return;
        V.vpe_w = V.tex_w;
        V.vpe_h = V.tex_h;
        yuv.YCbCr_Matrix = 1;
        yuv.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        black.RGBA.A = 1.0f;
        ID3D11VideoContext_VideoProcessorSetStreamColorSpace(V.vctx, V.vp, 0, &yuv);
        ID3D11VideoContext_VideoProcessorSetOutputColorSpace(V.vctx, V.vp, &rgb);
        ID3D11VideoContext_VideoProcessorSetOutputBackgroundColor(V.vctx, V.vp, FALSE, &black);
        ID3D11VideoContext_VideoProcessorSetStreamAutoProcessingMode(V.vctx, V.vp, 0, FALSE);
    }
    vw_fit(V.vid_w, V.vid_h, w, h, f);
    RECT src = { 0, 0, (LONG)V.vid_w, (LONG)V.vid_h };
    RECT dst = { f[0], f[1], f[0] + f[2], f[1] + f[3] };
    ID3D11VideoContext_VideoProcessorSetStreamSourceRect(V.vctx, V.vp, 0, TRUE, &src);
    ID3D11VideoContext_VideoProcessorSetStreamDestRect(V.vctx, V.vp, 0, TRUE, &dst);
    id.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    id.Texture2D.ArraySlice = V.last_slice;
    od.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    if (SUCCEEDED(IDXGISwapChain1_GetBuffer(V.chain, 0, &IID_ID3D11Texture2D, (void **)&back)) &&
        SUCCEEDED(ID3D11VideoDevice_CreateVideoProcessorInputView(V.vdev, (ID3D11Resource *)V.last, V.vpe, &id, &iv)) &&
        SUCCEEDED(ID3D11VideoDevice_CreateVideoProcessorOutputView(V.vdev, (ID3D11Resource *)back, V.vpe, &od, &ov))) {
        D3D11_VIDEO_PROCESSOR_STREAM s = {0};
        s.Enable = TRUE;
        s.pInputSurface = iv;
        if (SUCCEEDED(ID3D11VideoContext_VideoProcessorBlt(V.vctx, V.vp, ov, 0, 1, &s)) &&
            SUCCEEDED(IDXGISwapChain1_Present(V.chain, 0, 0))) V.shown++;
    }
    DROP(ov);
    DROP(iv);
    DROP(back);
}

// ---- decoder ---------------------------------------------------------------

static int pick_output(void) {
    IMFMediaType *t = NULL;
    for (DWORD i = 0; SUCCEEDED(IMFTransform_GetOutputAvailableType(V.dec, 0, i, &t)); i++) {
        GUID sub;
        if (SUCCEEDED(IMFMediaType_GetGUID(t, &MF_MT_SUBTYPE, &sub)) && IsEqualGUID(&sub, &MFVideoFormat_NV12)) {
            UINT64 size = 0;
            MFVideoArea a;
            HRESULT hr = IMFTransform_SetOutputType(V.dec, 0, t, 0);
            IMFMediaType_GetUINT64(t, &MF_MT_FRAME_SIZE, &size);
            V.vid_w = (uint32_t)(size >> 32);
            V.vid_h = (uint32_t)size;
            // 1080 lines are stored as 1088; show only the real ones.
            if (SUCCEEDED(IMFMediaType_GetBlob(t, &MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8 *)&a, sizeof a, NULL))) {
                V.vid_w = (uint32_t)a.Area.cx;
                V.vid_h = (uint32_t)a.Area.cy;
            }
            IMFMediaType_Release(t);
            return SUCCEEDED(hr);
        }
        IMFMediaType_Release(t);
    }
    return 0;
}

// H.265 comes with Windows as a separate part that not every PC has.
static IMFTransform *hevc_decoder(void) {
    MFT_REGISTER_TYPE_INFO in = { MFMediaType_Video, MFVideoFormat_HEVC };
    IMFActivate **list = NULL;
    IMFTransform *dec = NULL;
    UINT32 count = 0;
    if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER, &in, NULL, &list, &count))) return NULL;
    for (UINT32 i = 0; i < count; i++) {
        IMFAttributes *a = NULL;
        UINT32 d3d = 0;
        if (!dec && SUCCEEDED(IMFActivate_ActivateObject(list[i], &IID_IMFTransform, (void **)&dec))) {
            if (SUCCEEDED(IMFTransform_GetAttributes(dec, &a)) && a) { IMFAttributes_GetUINT32(a, &MF_SA_D3D11_AWARE, &d3d); IMFAttributes_Release(a); }
            if (!d3d) DROP(dec);
        }
        IMFActivate_Release(list[i]);
    }
    CoTaskMemFree(list);
    return dec;
}

// 1 when this PC can show H.265 with its graphics chip, else 0.
int64_t vw_hevc(void) {
    static volatile LONG known;     // 1 no, 2 yes
    if (known) return known == 2 && !g_no_hevc;
    ID3D11Device *dev = NULL;
    ID3D11VideoDevice *v = NULL;
    IMFTransform *dec = NULL;
    BOOL ok = FALSE;
    HRESULT com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        if (SUCCEEDED(D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_VIDEO_SUPPORT, NULL, 0, D3D11_SDK_VERSION, &dev, NULL, NULL)) &&
            SUCCEEDED(ID3D11Device_QueryInterface(dev, &IID_ID3D11VideoDevice, (void **)&v)) &&
            FAILED(ID3D11VideoDevice_CheckVideoDecoderFormat(v, &D3D11_DECODER_PROFILE_HEVC_VLD_MAIN, DXGI_FORMAT_NV12, &ok))) ok = FALSE;
        if (ok) { dec = hevc_decoder(); ok = dec != NULL; }
        DROP(dec);
        DROP(v);
        DROP(dev);
        MFShutdown();
    }
    if (SUCCEEDED(com)) CoUninitialize();
    InterlockedExchange(&known, ok ? 2 : 1);
    return ok && !g_no_hevc;
}

static int open_decoder(int hevc) {
    IMFAttributes *attr = NULL;
    IMFMediaType *t = NULL;
    HRESULT hr = S_OK;
    DROP(V.dec);
    V.hevc = hevc;
    if (hevc) V.dec = hevc_decoder();
    else hr = CoCreateInstance(&CLSID_CMSH264DecoderMFT, NULL, CLSCTX_INPROC_SERVER, &IID_IMFTransform, (void **)&V.dec);
    if (FAILED(hr) || !V.dec) return 0;
    if (SUCCEEDED(IMFTransform_GetAttributes(V.dec, &attr)) && attr) {
        IMFAttributes_SetUINT32(attr, &CODECAPI_AVLowLatencyMode, 1);
        IMFAttributes_Release(attr);
    }
    if (FAILED(IMFTransform_ProcessMessage(V.dec, MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)V.mgr))) return 0;
    if (FAILED(MFCreateMediaType(&t))) return 0;
    IMFMediaType_SetGUID(t, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    IMFMediaType_SetGUID(t, &MF_MT_SUBTYPE, hevc ? &MFVideoFormat_HEVC : &MFVideoFormat_H264);
    // This one wants a size to begin with. The real one comes with the picture.
    if (hevc) IMFMediaType_SetUINT64(t, &MF_MT_FRAME_SIZE, (1920ull << 32) | 1080u);
    hr = IMFTransform_SetInputType(V.dec, 0, t, 0);
    IMFMediaType_Release(t);
    if (FAILED(hr)) return 0;
    if (!pick_output() && hevc) return 0;
    IMFTransform_ProcessMessage(V.dec, MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    IMFTransform_ProcessMessage(V.dec, MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    return 1;
}

// Moves finished pictures to V.last. Returns how many there were, or -1.
static int drain(void) {
    int got = 0;
    for (;;) {
        MFT_OUTPUT_DATA_BUFFER o = {0};
        DWORD status = 0;
        HRESULT hr = IMFTransform_ProcessOutput(V.dec, 0, 1, &o, &status);
        DROP(o.pEvents);
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            DROP(o.pSample);
            if (!pick_output()) return -1;
            continue;
        }
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) { DROP(o.pSample); return got; }
        if (FAILED(hr) || !o.pSample) { DROP(o.pSample); return -1; }
        IMFMediaBuffer *b = NULL;
        IMFDXGIBuffer *g = NULL;
        ID3D11Texture2D *t = NULL;
        if (SUCCEEDED(IMFSample_GetBufferByIndex(o.pSample, 0, &b)) &&
            SUCCEEDED(IMFMediaBuffer_QueryInterface(b, &IID_IMFDXGIBuffer, (void **)&g)) &&
            SUCCEEDED(IMFDXGIBuffer_GetResource(g, &IID_ID3D11Texture2D, (void **)&t))) {
            D3D11_TEXTURE2D_DESC d;
            UINT slice = 0;
            IMFDXGIBuffer_GetSubresourceIndex(g, &slice);
            ID3D11Texture2D_GetDesc(t, &d);
            // The decoder reuses its pictures, so keep a copy of our own.
            if (!V.last || V.tex_w != d.Width || V.tex_h != d.Height) {
                DROP(V.last);
                V.tex_w = d.Width;
                V.tex_h = d.Height;
                d.ArraySize = d.MipLevels = 1;
                d.BindFlags = D3D11_BIND_RENDER_TARGET;
                d.MiscFlags = 0;
                if (FAILED(ID3D11Device_CreateTexture2D(V.dev, &d, NULL, &V.last))) V.last = NULL;
            }
            if (V.last) {
                ID3D11DeviceContext_CopySubresourceRegion(V.ctx, (ID3D11Resource *)V.last, 0, 0, 0, 0, (ID3D11Resource *)t, slice, NULL);
                got++;
            }
        }
        DROP(t);
        DROP(g);
        DROP(b);
        DROP(o.pSample);
    }
}

// Looks at a full picture: 1 = H.264, 2 = H.265. 0 = it builds on earlier ones.
static int full_picture(const uint8_t *p, size_t n) {
    for (size_t i = 0; i + 4 < n && i < 2048; i++) {
        if (p[i] || p[i + 1] || p[i + 2] != 1) continue;
        uint8_t b = p[i + 3];
        if (!(b & 0x81) && p[i + 4] == 1) {
            // H.265: settings or a picture that stands alone, else a mark or remark.
            int kind = b >> 1;
            if ((kind >= 32 && kind <= 34) || (kind >= 16 && kind <= 21)) return 2;
            if (kind == 35 || kind == 39) continue;
        }
        int kind = b & 31;
        if (kind == 7 || kind == 5) return 1;
        if (kind != 9 && kind != 6) return 0;
    }
    return 0;
}

// ---- called from Blood -----------------------------------------------------

void vw_close(void) {
    if (!V.inited) return;
    if (V.hwnd && !V.closed) PostMessageW(V.hwnd, WM_APP_QUIT, 0, 0);
    if (V.thread) { WaitForSingleObject(V.thread, 5000); CloseHandle(V.thread); }
    if (V.drop) HeapFree(GetProcessHeap(), 0, V.drop);
    if (P.locked) DeleteCriticalSection(&P.lock);
    P.locked = 0;
    P.note[0] = 0;
    DROP(V.dec);
    DROP(V.last);
    DROP(V.vp);
    DROP(V.vpe);
    DROP(V.chain);
    DROP(V.mgr);
    DROP(V.vctx);
    DROP(V.vdev);
    DROP(V.ctx);
    DROP(V.dev);
    if (V.mf) MFShutdown();
    if (V.ready) CloseHandle(V.ready);
    if (V.wake) CloseHandle(V.wake);
    DeleteCriticalSection(&V.lock);
    DeleteCriticalSection(&V.qlock);
    memset(&V, 0, sizeof V);
}

// Opens the window. `title` is UTF-8. 1 = ready.
int64_t vw_open(const uint8_t *title, size_t len) {
    vw_close();
    InitializeCriticalSection(&V.lock);
    InitializeCriticalSection(&V.qlock);
    InitializeCriticalSection(&P.lock);
    P.locked = 1;
    P.part = -1;
    V.need_key = 1;
    V.inited = 1;
    MultiByteToWideChar(CP_UTF8, 0, (const char *)title, (int)(len > 100 ? 100 : len), V.title, 127);
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    V.mf = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
    V.ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    V.wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!V.mf || !V.ready || !V.wake) { vw_close(); return -1; }
    V.thread = CreateThread(NULL, 0, window_thread, NULL, 0, NULL);
    if (V.thread) WaitForSingleObject(V.ready, 5000);
    if (!V.hwnd) { vw_close(); return -2; }
    if (!open_device()) { vw_close(); return -3; }
    if (!open_decoder(0)) { vw_close(); return -4; }
    return 1;
}

// Shows one compressed picture. 1 = shown, 0 = nothing to show yet,
// -1 = damaged (ask the other PC for a key frame), -2 = window closed.
int64_t vw_frame(const uint8_t *data, size_t len) {
    IMFMediaBuffer *b = NULL;
    IMFSample *s = NULL;
    BYTE *p = NULL;
    int got = -1;
    if (!V.inited || V.closed) return -2;
    if (!data || !len || len > (64u << 20)) return -1;
    int full = full_picture(data, len);
    if (V.need_key && !full) return 0;
    if (full && (full == 2) != V.hevc) {
        EnterCriticalSection(&V.lock);
        int ok = open_decoder(full == 2);
        LeaveCriticalSection(&V.lock);
        if (!ok) {
            if (full == 2) InterlockedExchange(&g_no_hevc, 1);
            V.need_key = 1;
            return -1;
        }
    }
    if (FAILED(MFCreateMemoryBuffer((DWORD)len, &b))) return -1;
    if (SUCCEEDED(IMFMediaBuffer_Lock(b, &p, NULL, NULL))) {
        memcpy(p, data, len);
        IMFMediaBuffer_Unlock(b);
        IMFMediaBuffer_SetCurrentLength(b, (DWORD)len);
        if (SUCCEEDED(MFCreateSample(&s))) {
            IMFSample_AddBuffer(s, b);
            IMFSample_SetSampleTime(s, V.frame_no++ * 166667);
            IMFSample_SetSampleDuration(s, 166667);
            EnterCriticalSection(&V.lock);
            if (SUCCEEDED(IMFTransform_ProcessInput(V.dec, 0, s, 0))) got = drain();
            if (got > 0) draw();
            LeaveCriticalSection(&V.lock);
            if (got > 0 && V.shown == 1) ShowWindow(V.hwnd, SW_SHOW);
            IMFSample_Release(s);
        }
    }
    IMFMediaBuffer_Release(b);
    V.need_key = got < 0;
    V.bad = got < 0 ? V.bad + 1 : got > 0 ? 0 : V.bad;
    // The other PC goes back to H.264 when this one keeps failing.
    if (V.bad >= 3 && V.hevc) InterlockedExchange(&g_no_hevc, 1);
    return got > 0 ? 1 : got;
}

// Pictures went missing on the way: wait for a full one.
void vw_lost(void) { V.need_key = 1; }

// Waits for input and copies as many 8-byte events as fit.
// Returns the bytes copied, 0 on timeout, -1 once the window is closed.
int64_t vw_input(uint8_t *out, size_t cap, uint32_t wait_ms) {
    int64_t n = 0;
    if (!V.inited) return -1;
    for (int pass = 0; pass < 2; pass++) {
        EnterCriticalSection(&V.qlock);
        while (V.tail != V.head && (size_t)n + EVENT_SIZE <= cap) {
            memcpy(out + n, V.queue[V.tail % QUEUE], EVENT_SIZE);
            V.tail++;
            n += EVENT_SIZE;
        }
        LeaveCriticalSection(&V.qlock);
        if (n) return n;
        if (V.closed) return -1;
        if (pass == 0) WaitForSingleObject(V.wake, wait_ms);
    }
    return V.closed ? -1 : 0;
}
