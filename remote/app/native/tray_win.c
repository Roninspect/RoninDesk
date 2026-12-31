// The small icon next to the clock. The app lives here while its window is shut.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <dwmapi.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define WM_ICON (WM_APP + 1)
#define WM_FRESH (WM_APP + 2)
#define WM_OPEN (WM_APP + 3)    // sent by a second copy of the app
#define WM_LEAVE (WM_APP + 4)   // sent by the installer

enum { NOTHING, OPEN, CONNECT, QUIT };

static HWND t_wnd;
static HANDLE t_thread, t_ready;
static volatile LONG t_want, t_online;
static wchar_t t_name[64];
static SRWLOCK t_lock = SRWLOCK_INIT;
static UINT t_restart;

static void icon(DWORD what) {
    NOTIFYICONDATAW n = {0};
    n.cbSize = sizeof n;
    n.hWnd = t_wnd;
    n.uID = 1;
    n.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    n.uCallbackMessage = WM_ICON;
    n.hIcon = (HICON)LoadImageW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(1), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED);
    if (!n.hIcon) n.hIcon = LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION);
    AcquireSRWLockShared(&t_lock);
    if (t_name[0]) swprintf(n.szTip, 128, L"RoninDesk - %ls is %ls", t_name, t_online ? L"online" : L"offline");
    else wcscpy(n.szTip, L"RoninDesk");
    ReleaseSRWLockShared(&t_lock);
    Shell_NotifyIconW(what, &n);
}

static void menu(void) {
    wchar_t s[96];
    POINT p;
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, OPEN, L"Open RoninDesk");
    AcquireSRWLockShared(&t_lock);
    if (t_name[0]) {
        swprintf(s, 96, t_online ? L"Connect to %ls" : L"%ls is offline", t_name);
        AppendMenuW(m, MF_STRING | (t_online ? 0 : MF_GRAYED), CONNECT, s);
    }
    ReleaseSRWLockShared(&t_lock);
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, QUIT, L"Quit");
    SetMenuDefaultItem(m, OPEN, FALSE);
    GetCursorPos(&p);
    SetForegroundWindow(t_wnd);
    int got = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, p.x, p.y, 0, t_wnd, NULL);
    PostMessageW(t_wnd, WM_NULL, 0, 0);
    DestroyMenu(m);
    if (got) InterlockedExchange(&t_want, got);
}

static LRESULT CALLBACK on_tray(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_ICON) {
        if (LOWORD(l) == WM_LBUTTONUP) { AllowSetForegroundWindow(GetCurrentProcessId()); InterlockedExchange(&t_want, OPEN); }
        if (LOWORD(l) == WM_RBUTTONUP) menu();
        return 0;
    }
    if (m == WM_FRESH) { icon(NIM_MODIFY); return 0; }
    if (m == WM_OPEN) { InterlockedExchange(&t_want, OPEN); return 0; }
    if (m == WM_LEAVE) { InterlockedExchange(&t_want, QUIT); return 0; }
    if (m == WM_CLOSE) { icon(NIM_DELETE); DestroyWindow(h); return 0; }
    if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
    if (t_restart && m == t_restart) { icon(NIM_ADD); return 0; }   // Explorer was restarted
    return DefWindowProcW(h, m, w, l);
}

static DWORD WINAPI tray_thread(void *unused) {
    (void)unused;
    WNDCLASSW c = {0};
    MSG m;
    c.lpfnWndProc = on_tray;
    c.hInstance = GetModuleHandleW(NULL);
    c.lpszClassName = L"RemoteTray";
    RegisterClassW(&c);
    t_restart = RegisterWindowMessageW(L"TaskbarCreated");
    t_wnd = CreateWindowExW(0, c.lpszClassName, L"Remote tray", 0, 0, 0, 0, 0, NULL, NULL, c.hInstance, NULL);
    if (t_wnd) icon(NIM_ADD);
    SetEvent(t_ready);
    while (t_wnd && GetMessageW(&m, NULL, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
    return 0;
}

int64_t tr_start(void) {
    t_ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    t_thread = CreateThread(NULL, 0, tray_thread, NULL, 0, NULL);
    if (t_thread) WaitForSingleObject(t_ready, 3000);
    return t_wnd != NULL;
}

void tr_stop(void) {
    if (t_wnd) PostMessageW(t_wnd, WM_CLOSE, 0, 0);
    if (t_thread) { WaitForSingleObject(t_thread, 2000); CloseHandle(t_thread); }
    t_thread = NULL;
    t_wnd = NULL;
}

// The PC offered in the menu, UTF-8.
void tr_pc(const uint8_t *name, size_t len, uint32_t online) {
    wchar_t w[64] = {0};
    int n = len ? MultiByteToWideChar(CP_UTF8, 0, (const char *)name, (int)(len > 120 ? 120 : len), w, 63) : 0;
    if (n <= 0) w[0] = 0;
    AcquireSRWLockExclusive(&t_lock);
    int changed = wcscmp(w, t_name) != 0 || t_online != (LONG)online;
    wcscpy(t_name, w);
    t_online = (LONG)online;
    ReleaseSRWLockExclusive(&t_lock);
    if (changed && t_wnd) PostMessageW(t_wnd, WM_FRESH, 0, 0);
}

// What was picked since the last call: 0 nothing, 1 open, 2 connect, 3 quit.
int64_t tr_next(void) { return InterlockedExchange(&t_want, NOTHING); }

static BOOL CALLBACK raise_ours(HWND h, LPARAM unused) {
    wchar_t t[32];
    DWORD pid = 0;
    (void)unused;
    GetWindowThreadProcessId(h, &pid);
    if (pid != GetCurrentProcessId() || !IsWindowVisible(h) || !GetWindowTextW(h, t, 32) || wcscmp(t, L"RoninDesk") != 0) return TRUE;
    if (IsIconic(h)) ShowWindow(h, SW_RESTORE);
    SetForegroundWindow(h);
    return FALSE;
}

// Brings the app window in front of the others.
void tr_front(void) { EnumWindows(raise_ours, 0); }

static HWND dressed;

static BOOL CALLBACK dress_ours(HWND h, LPARAM unused) {
    wchar_t t[32];
    DWORD pid = 0;
    COLORREF ink = RGB(0x05, 0x07, 0x0D);
    (void)unused;
    GetWindowThreadProcessId(h, &pid);
    if (pid != GetCurrentProcessId() || !GetWindowTextW(h, t, 32) || wcscmp(t, L"RoninDesk") != 0) return TRUE;
    LONG_PTR style = GetWindowLongPtrW(h, GWL_STYLE);
    if (!(style & WS_CAPTION)) return TRUE;
    SetWindowLongPtrW(h, GWL_STYLE, style & ~(LONG_PTR)(WS_THICKFRAME | WS_MAXIMIZEBOX));
    SetWindowPos(h, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    DwmSetWindowAttribute(h, 35, &ink, sizeof ink);  // title bar colour, Windows 11
    DwmSetWindowAttribute(h, 34, &ink, sizeof ink);  // border colour
    dressed = h;
    return FALSE;
}

// The app window has one size, and a title bar in the app's own colour.
void tr_dress(void) {
    if (!dressed || !IsWindow(dressed)) EnumWindows(dress_ours, 0);
}

// Where the mouse is in the app window: bits 0-1 say 0 hidden, 1 behind other
// windows, 2 in use; bit 2 button held; bit 3 mouse over it; x and y in pixels.
int64_t tr_mouse(void) {
    POINT p;
    RECT r;
    int64_t out = 1;
    if (!dressed || !IsWindow(dressed) || !IsWindowVisible(dressed) || IsIconic(dressed)) return 0;
    GetClientRect(dressed, &r);
    GetCursorPos(&p);
    HWND under = WindowFromPoint(p);
    ScreenToClient(dressed, &p);
    BOOL over = under && GetAncestor(under, GA_ROOT) == dressed && PtInRect(&r, p);
    if (over || GetForegroundWindow() == dressed) out = 2;
    if (!over) return out;
    if (GetAsyncKeyState(VK_LBUTTON) & 0x8000) out |= 4;
    return out | 8 | (int64_t)p.x << 16 | (int64_t)p.y << 32;
}

// The size of the inside of the app window in pixels: width, then height << 16.
int64_t tr_size(void) {
    RECT r = {0};
    if (dressed) GetClientRect(dressed, &r);
    return (int64_t)r.right | (int64_t)r.bottom << 16;
}

// Blows the squares up to a picture of w by h pixels, blue first.
int64_t tr_fill(uint8_t *out, size_t cap, const uint32_t *cells, size_t n, uint32_t cols, uint32_t w, uint32_t h) {
    uint32_t *px = (uint32_t *)out;
    if (!cols || !w || !h || (size_t)w * h * 4 > cap || n < cols) return 0;
    uint32_t rows = (uint32_t)(n / cols), last = UINT32_MAX;
    for (uint32_t y = 0; y < h; y++) {
        uint32_t row = (uint32_t)((uint64_t)y * rows / h), *line = px + (size_t)y * w;
        if (row == last) { memcpy(line, line - w, (size_t)w * 4); continue; }
        for (uint32_t x = 0; x < w; x++) line[x] = 0xFF000000u | cells[(size_t)row * cols + (uint64_t)x * cols / w];
        last = row;
    }
    return 1;
}
