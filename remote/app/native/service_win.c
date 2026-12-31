// Keeps this PC reachable with nobody at it: a Windows service that starts with
// the PC and runs the host part on whichever screen is showing, the sign-in
// screen included. Also the sign that says this PC is being controlled.
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <objbase.h>
#include <sddl.h>
#include <aclapi.h>
#include <wtsapi32.h>
#include <userenv.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define SERVICE L"RemoteHost"
#define RUN_KEY L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run"
#define APP_KEY L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\RoninDesk"

// ---- roles -----------------------------------------------------------------

// What this copy was started for:
// 0 the window, 1 the service, 2 the host part, 3 turn on, 4 turn off,
// 6 uninstall, 7 the app, shut into the tray.
int64_t sv_role(void) {
    int n = 0;
    int64_t role = 0;
    wchar_t **a = CommandLineToArgvW(GetCommandLineW(), &n);
    if (a && n == 2) {
        if (!wcscmp(a[1], L"--service")) role = 1;
        if (!wcscmp(a[1], L"--host")) role = 2;
        if (!wcscmp(a[1], L"--turn-on")) role = 3;
        if (!wcscmp(a[1], L"--turn-off")) role = 4;
        if (!wcscmp(a[1], L"--uninstall")) role = 6;
        if (!wcscmp(a[1], L"--tray")) role = 7;
    }
    if (a) LocalFree(a);
    return role;
}

// 0 when the app already runs; that one is asked to open its window instead.
int64_t sv_first_window(uint32_t show) {
    CreateMutexW(NULL, FALSE, L"Local\\RemoteApp");
    if (GetLastError() != ERROR_ALREADY_EXISTS) return 1;
    HWND h = FindWindowW(L"RemoteTray", NULL);
    DWORD who = 0;
    if (h && show) {
        GetWindowThreadProcessId(h, &who);
        AllowSetForegroundWindow(who);
        PostMessageW(h, WM_APP + 3, 0, 0);
    }
    return 0;
}

// ---- where the keys live ---------------------------------------------------

static int my_sid(wchar_t **text) {
    HANDLE t = NULL;
    BYTE buf[256];
    DWORD n = 0;
    int ok = OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t) &&
        GetTokenInformation(t, TokenUser, buf, sizeof buf, &n) &&
        ConvertSidToStringSidW(((TOKEN_USER *)buf)->User.Sid, text);
    if (t) CloseHandle(t);
    return ok;
}

// A folder left there by another account is not trusted.
static int owner_ok(const wchar_t *dir, const wchar_t *me) {
    PSID owner = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    wchar_t *who = NULL;
    int ok = 0;
    if (GetNamedSecurityInfoW(dir, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &owner, NULL, NULL, NULL, &sd) == ERROR_SUCCESS &&
        ConvertSidToStringSidW(owner, &who))
        ok = !wcscmp(who, me) || !wcscmp(who, L"S-1-5-18") || !wcscmp(who, L"S-1-5-32-544");
    if (who) LocalFree(who);
    if (sd) LocalFree(sd);
    return ok;
}

// Writes the data folder as UTF-8 and returns its length. With `create` it is
// made readable for this user, administrators and Windows itself only.
int64_t sv_data_dir(uint8_t *out, size_t cap, uint32_t create) {
    wchar_t dir[MAX_PATH], sddl[400], *me = NULL;
    if (FAILED(SHGetFolderPathW(NULL, CSIDL_COMMON_APPDATA, NULL, 0, dir)) || wcslen(dir) > 200) return -1;
    wcscat(dir, L"\\RoninDesk");
    if (create) {
        SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, FALSE };
        if (!my_sid(&me)) return -1;
        swprintf(sddl, 400, L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;%ls)", me);
        int ok = ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &sa.lpSecurityDescriptor, NULL);
        if (ok) ok = CreateDirectoryW(dir, &sa) || (GetLastError() == ERROR_ALREADY_EXISTS && owner_ok(dir, me));
        if (sa.lpSecurityDescriptor) LocalFree(sa.lpSecurityDescriptor);
        LocalFree(me);
        if (!ok) return -1;
    }
    int n = WideCharToMultiByte(CP_UTF8, 0, dir, -1, (char *)out, (int)cap, NULL, NULL);
    return n > 0 ? n - 1 : -1;
}

// ---- turning it on and off -------------------------------------------------

// 0 off, 1 running, 2 set up but not running. Needs no special rights.
int64_t sv_state(void) {
    SC_HANDLE m = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT), s = NULL;
    SERVICE_STATUS st = {0};
    int64_t r = 0;
    if (m) s = OpenServiceW(m, SERVICE, SERVICE_QUERY_STATUS);
    if (s) r = QueryServiceStatus(s, &st) && (st.dwCurrentState == SERVICE_RUNNING || st.dwCurrentState == SERVICE_START_PENDING) ? 1 : 2;
    if (s) CloseServiceHandle(s);
    if (m) CloseServiceHandle(m);
    return r;
}

// Asks Windows for permission, then runs one of the steps below as administrator:
// 0 turn off, 1 turn on, 3 uninstall.
// 1 done, 0 the person said no, -1 it failed.
static BOOL CALLBACK our_window(HWND h, LPARAM out) {
    wchar_t t[32];
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != GetCurrentProcessId() || !IsWindowVisible(h) || !GetWindowTextW(h, t, 32) || wcscmp(t, L"RoninDesk") != 0) return TRUE;
    *(HWND *)out = h;
    return FALSE;
}

int64_t sv_ask(uint32_t what) {
    static const wchar_t *const how[] = { L"--turn-off", L"--turn-on", NULL, L"--uninstall" };
    wchar_t exe[MAX_PATH];
    SHELLEXECUTEINFOW e = {0};
    DWORD code = 1;
    if (!GetModuleFileNameW(NULL, exe, MAX_PATH)) return -1;
    e.cbSize = sizeof e;
    e.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    e.lpVerb = L"runas";
    e.lpFile = exe;
    // Without a window of ours the question could hide behind others.
    EnumWindows(our_window, (LPARAM)&e.hwnd);
    if (e.hwnd) SetForegroundWindow(e.hwnd);
    if (what > 3 || !how[what]) return -1;
    e.lpParameters = how[what];
    if (!ShellExecuteExW(&e)) return GetLastError() == ERROR_CANCELLED ? 0 : -1;
    if (!e.hProcess) return -1;
    WaitForSingleObject(e.hProcess, 60000);
    GetExitCodeProcess(e.hProcess, &code);
    CloseHandle(e.hProcess);
    return code == 0 ? 1 : -1;
}

static int program_path(wchar_t *dir, wchar_t *exe) {
    if (FAILED(SHGetFolderPathW(NULL, CSIDL_PROGRAM_FILES, NULL, 0, dir)) || wcslen(dir) > 200) return 0;
    wcscat(dir, L"\\RoninDesk");
    swprintf(exe, MAX_PATH, L"%ls\\ronindesk.exe", dir);
    return 1;
}

static void stop_service(SC_HANDLE s) {
    SERVICE_STATUS st;
    ControlService(s, SERVICE_CONTROL_STOP, &st);
    for (int i = 0; i < 100 && QueryServiceStatus(s, &st) && st.dwCurrentState != SERVICE_STOPPED; i++) Sleep(100);
}

// Runs with administrator rights. The program is copied to Program Files, where
// only administrators can change it, because the service runs as Windows itself.
int64_t sv_turn_on(void) {
    wchar_t me[MAX_PATH], dir[MAX_PATH], exe[MAX_PATH], old[MAX_PATH], cmd[MAX_PATH + 32];
    SC_ACTION again[3] = { { SC_ACTION_RESTART, 2000 }, { SC_ACTION_RESTART, 5000 }, { SC_ACTION_RESTART, 30000 } };
    SERVICE_FAILURE_ACTIONSW fail = { 86400, NULL, NULL, 3, again };
    SERVICE_DESCRIPTIONW about = { L"Lets your own paired PC see and control this one." };
    SC_HANDLE m = NULL, s = NULL;
    int ok = 0;
    if (!GetModuleFileNameW(NULL, me, MAX_PATH) || !program_path(dir, exe)) return -1;
    m = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT | SC_MANAGER_CREATE_SERVICE);
    if (!m) return -1;
    s = OpenServiceW(m, SERVICE, SERVICE_ALL_ACCESS);
    if (s) stop_service(s);
    CreateDirectoryW(dir, NULL);
    if (_wcsicmp(me, exe) != 0) {
        // An open window keeps the old file in use, but it can still be renamed.
        swprintf(old, MAX_PATH, L"%ls\\old-%lu.exe", dir, GetTickCount());
        if (MoveFileW(exe, old) && !DeleteFileW(old)) MoveFileExW(old, NULL, MOVEFILE_DELAY_UNTIL_REBOOT);
        if (!CopyFileW(me, exe, FALSE)) goto done;
    }
    swprintf(cmd, MAX_PATH + 32, L"\"%ls\" --service", exe);
    if (s) ok = ChangeServiceConfigW(s, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, cmd, NULL, NULL, NULL, NULL, NULL, NULL);
    else {
        s = CreateServiceW(m, SERVICE, L"RoninDesk", SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START,
            SERVICE_ERROR_NORMAL, cmd, NULL, NULL, NULL, NULL, NULL);
        ok = s != NULL;
    }
    if (!ok) goto done;
    ChangeServiceConfig2W(s, SERVICE_CONFIG_DESCRIPTION, &about);
    ChangeServiceConfig2W(s, SERVICE_CONFIG_FAILURE_ACTIONS, &fail);
    ok = StartServiceW(s, 0, NULL) || GetLastError() == ERROR_SERVICE_ALREADY_RUNNING;
done:
    if (s) CloseServiceHandle(s);
    CloseServiceHandle(m);
    return ok ? 1 : -1;
}

// Keys and paired PCs are kept, so turning it on again needs no new code.
int64_t sv_turn_off(void) {
    SC_HANDLE m = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT), s = NULL;
    int ok = 0;
    if (!m) return -1;
    s = OpenServiceW(m, SERVICE, SERVICE_ALL_ACCESS);
    if (s) {
        stop_service(s);
        ok = DeleteService(s) || GetLastError() == ERROR_SERVICE_MARKED_FOR_DELETE;
        CloseServiceHandle(s);
    } else {
        ok = GetLastError() == ERROR_SERVICE_DOES_NOT_EXIST;
    }
    CloseServiceHandle(m);
    return ok ? 1 : -1;
}

// ---- removing --------------------------------------------------------------

static int same_place(void) {
    wchar_t me[MAX_PATH], dir[MAX_PATH], exe[MAX_PATH];
    return GetModuleFileNameW(NULL, me, MAX_PATH) && program_path(dir, exe) && !_wcsicmp(me, exe);
}

static void link_path(wchar_t *out) {
    out[0] = 0;
    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_COMMON_PROGRAMS, NULL, 0, out))) wcscat(out, L"\\RoninDesk.lnk");
}

// Asks a running copy to finish and gives it a moment.
static void ask_to_leave(void) {
    HWND h = FindWindowW(L"RemoteTray", NULL);
    if (!h) return;
    PostMessageW(h, WM_APP + 4, 0, 0);
    for (int i = 0; i < 50 && IsWindow(h); i++) Sleep(100);
}

static int elevated(void) {
    HANDLE t = NULL;
    TOKEN_ELEVATION e = {0};
    DWORD n;
    int ok = OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t) && GetTokenInformation(t, TokenElevation, &e, sizeof e, &n) && e.TokenIsElevated;
    if (t) CloseHandle(t);
    return ok;
}

// Removes the app and everything it added to Windows. The keys and paired PCs
// in ProgramData stay, so installing again needs no new code.
int64_t sv_uninstall(void) {
    wchar_t dir[MAX_PATH], exe[MAX_PATH], at[MAX_PATH + 16];
    HKEY k;
    if (!elevated()) return sv_ask(3);
    if (MessageBoxW(NULL, L"Remove RoninDesk from this PC?", L"RoninDesk", MB_YESNO | MB_ICONQUESTION | MB_SETFOREGROUND) != IDYES) return 1;
    ask_to_leave();
    if (sv_turn_off() != 1) return -1;
    link_path(at);
    if (at[0]) DeleteFileW(at);
    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_DESKTOPDIRECTORY, NULL, 0, at))) {
        wcscat(at, L"\\RoninDesk.lnk");
        if (DeleteFileW(at)) SHChangeNotify(SHCNE_DELETE, SHCNF_PATHW, at, NULL);
    }
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, RUN_KEY, 0, KEY_SET_VALUE, &k) == ERROR_SUCCESS) {
        RegDeleteValueW(k, L"RoninDesk");
        RegCloseKey(k);
    }
    RegDeleteKeyW(HKEY_LOCAL_MACHINE, APP_KEY);
    if (program_path(dir, exe)) {
        // This very program is running, so it cannot be deleted yet. Moved out of
        // the way it leaves nothing in Program Files, and goes at the next restart.
        wchar_t tmp[MAX_PATH + 1], gone[MAX_PATH + 40];
        if (!DeleteFileW(exe)) {
            DWORD n = GetTempPathW(MAX_PATH, tmp);
            swprintf(gone, MAX_PATH + 40, L"%lsronindesk-%lu.tmp", n ? tmp : L"", GetTickCount());
            int moved = n && MoveFileExW(exe, gone, 0);
            MoveFileExW(moved ? gone : exe, NULL, MOVEFILE_DELAY_UNTIL_REBOOT);
        }
        if (!RemoveDirectoryW(dir)) MoveFileExW(dir, NULL, MOVEFILE_DELAY_UNTIL_REBOOT);
    }
    MessageBoxW(NULL, L"RoninDesk was removed from this PC.", L"RoninDesk", MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
    return 1;
}

// Clears what earlier versions left: their own start entry and an open window.
static BOOL CALLBACK close_older(HWND h, LPARAM unused) {
    wchar_t t[32], exe[MAX_PATH];
    DWORD pid = 0, n = MAX_PATH;
    (void)unused;
    if (!GetWindowTextW(h, t, 32) || wcscmp(t, L"Remote") != 0) return TRUE;
    GetWindowThreadProcessId(h, &pid);
    if (pid == GetCurrentProcessId()) return TRUE;
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (p && QueryFullProcessImageNameW(p, 0, exe, &n) && n > 11 && !_wcsicmp(exe + n - 11, L"\\remote.exe")) PostMessageW(h, WM_CLOSE, 0, 0);
    if (p) CloseHandle(p);
    return TRUE;
}

void sv_tidy(void) {
    if (!same_place()) return;
    RegDeleteKeyValueW(HKEY_CURRENT_USER, RUN_KEY, L"Remote");
    EnumWindows(close_older, 0);
}

// ---- the service -----------------------------------------------------------

static SERVICE_STATUS_HANDLE g_status;
static HANDLE g_stop, g_change;

static void report(DWORD state) {
    SERVICE_STATUS st = {0};
    st.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    st.dwCurrentState = state;
    if (state == SERVICE_RUNNING) st.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_SESSIONCHANGE;
    if (state == SERVICE_STOP_PENDING) st.dwWaitHint = 5000;
    SetServiceStatus(g_status, &st);
}

static DWORD WINAPI on_control(DWORD what, DWORD kind, void *data, void *ctx) {
    (void)kind; (void)data; (void)ctx;
    if (what == SERVICE_CONTROL_STOP || what == SERVICE_CONTROL_SHUTDOWN) { report(SERVICE_STOP_PENDING); SetEvent(g_stop); return NO_ERROR; }
    if (what == SERVICE_CONTROL_SESSIONCHANGE) { SetEvent(g_change); return NO_ERROR; }
    return what == SERVICE_CONTROL_INTERROGATE ? NO_ERROR : ERROR_CALL_NOT_IMPLEMENTED;
}

// Starts the host part on the screen of `session`. A service itself cannot see
// any screen.
static HANDLE start_host(DWORD session, HANDLE job) {
    wchar_t exe[MAX_PATH], cmd[MAX_PATH + 16], desk[] = L"winsta0\\default";
    HANDLE mine = NULL, token = NULL;
    STARTUPINFOW si = {0};
    PROCESS_INFORMATION pi = {0};
    void *env = NULL;
    int ok = 0;
    if (!GetModuleFileNameW(NULL, exe, MAX_PATH)) return NULL;
    swprintf(cmd, MAX_PATH + 16, L"\"%ls\" --host", exe);
    si.cb = sizeof si;
    si.lpDesktop = desk;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_ALL_ACCESS, &mine) &&
        DuplicateTokenEx(mine, TOKEN_ALL_ACCESS, NULL, SecurityImpersonation, TokenPrimary, &token) &&
        SetTokenInformation(token, TokenSessionId, &session, sizeof session)) {
        CreateEnvironmentBlock(&env, token, FALSE);
        ok = CreateProcessAsUserW(token, exe, cmd, NULL, NULL, FALSE,
            CREATE_SUSPENDED | CREATE_NO_WINDOW | (env ? CREATE_UNICODE_ENVIRONMENT : 0), env, NULL, &si, &pi);
    }
    if (ok) {
        AssignProcessToJobObject(job, pi.hProcess);
        ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);
    }
    if (env) DestroyEnvironmentBlock(env);
    if (token) CloseHandle(token);
    if (mine) CloseHandle(mine);
    return ok ? pi.hProcess : NULL;
}

static void WINAPI service_main(DWORD n, wchar_t **a) {
    (void)n; (void)a;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION lim = {0};
    HANDLE host = NULL;
    DWORD where = 0xffffffff;
    g_stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_change = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_status = RegisterServiceCtrlHandlerExW(SERVICE, on_control, NULL);
    if (!g_status) return;
    // The host part never outlives the service.
    HANDLE job = CreateJobObjectW(NULL, NULL);
    lim.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &lim, sizeof lim);
    report(SERVICE_RUNNING);
    for (;;) {
        SYSTEM_POWER_STATUS p;
        // Stays awake while plugged in; on battery the usual sleep still works.
        int plugged = GetSystemPowerStatus(&p) && p.ACLineStatus != 0;
        SetThreadExecutionState(plugged ? ES_CONTINUOUS | ES_SYSTEM_REQUIRED : ES_CONTINUOUS);
        DWORD now = WTSGetActiveConsoleSessionId();
        if (host && (now != where || WaitForSingleObject(host, 0) == WAIT_OBJECT_0)) {
            TerminateProcess(host, 0);
            WaitForSingleObject(host, 3000);
            CloseHandle(host);
            host = NULL;
        }
        if (!host && now != 0xffffffff) { host = start_host(now, job); where = now; }
        HANDLE w[2] = { g_stop, g_change };
        if (WaitForMultipleObjects(2, w, FALSE, 3000) == WAIT_OBJECT_0) break;
    }
    if (host) { TerminateProcess(host, 0); CloseHandle(host); }
    CloseHandle(job);
    report(SERVICE_STOPPED);
}

int64_t sv_run(void) {
    wchar_t name[] = SERVICE;
    SERVICE_TABLE_ENTRYW t[] = { { name, service_main }, { NULL, NULL } };
    return StartServiceCtrlDispatcherW(t) ? 1 : -1;
}

// ---- the "being controlled" sign -------------------------------------------

static HANDLE b_thread, b_ready;
static volatile LONG b_stop;
static HWND b_wnd;
static HFONT b_font;

static LRESULT CALLBACK on_sign(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_LBUTTONUP) { InterlockedExchange(&b_stop, 1); return 0; }
    if (m == WM_CLOSE) { DestroyWindow(h); return 0; }
    if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
    if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (m == WM_PAINT) {
        PAINTSTRUCT p;
        RECT r;
        HDC d = BeginPaint(h, &p);
        HBRUSH back = CreateSolidBrush(RGB(5, 7, 13)), red = CreateSolidBrush(RGB(233, 52, 113));
        GetClientRect(h, &r);
        FillRect(d, &r, back);
        RECT stop = { r.right - r.bottom * 2, 0, r.right, r.bottom };
        FillRect(d, &stop, red);
        SetBkMode(d, TRANSPARENT);
        SetTextColor(d, RGB(244, 244, 245));
        SelectObject(d, b_font);
        DrawTextW(d, L"Stop", -1, &stop, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        r.right = stop.left;
        DrawTextW(d, L"This PC is being controlled", -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        DeleteObject(back);
        DeleteObject(red);
        EndPaint(h, &p);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static DWORD WINAPI sign_thread(void *unused) {
    (void)unused;
    WNDCLASSW c = {0};
    MSG m;
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    int k = (int)GetDpiForSystem();
    c.lpfnWndProc = on_sign;
    c.hInstance = GetModuleHandleW(NULL);
    c.lpszClassName = L"RemoteSign";
    c.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_HAND);
    RegisterClassW(&c);
    b_font = CreateFontW(-13 * k / 96, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    int w = 270 * k / 96, h = 30 * k / 96;
    RECT area = { 0, 0, 0, GetSystemMetrics(SM_CYSCREEN) };
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &area, 0);
    b_wnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, c.lpszClassName, L"Being controlled", WS_POPUP,
        (GetSystemMetrics(SM_CXSCREEN) - w) / 2, area.bottom - h, w, h, NULL, NULL, c.hInstance, NULL);
    if (b_wnd) ShowWindow(b_wnd, SW_SHOWNOACTIVATE);
    SetEvent(b_ready);
    while (b_wnd && GetMessageW(&m, NULL, 0, 0) > 0) DispatchMessageW(&m);
    DeleteObject(b_font);
    return 0;
}

void bn_hide(void) {
    if (b_wnd) PostMessageW(b_wnd, WM_CLOSE, 0, 0);
    if (b_thread) { WaitForSingleObject(b_thread, 3000); CloseHandle(b_thread); }
    if (b_ready) CloseHandle(b_ready);
    b_thread = b_ready = NULL;
    b_wnd = NULL;
}

void bn_show(void) {
    bn_hide();
    InterlockedExchange(&b_stop, 0);
    b_ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    b_thread = CreateThread(NULL, 0, sign_thread, NULL, 0, NULL);
    if (b_thread) WaitForSingleObject(b_ready, 3000);
}

int64_t bn_stopped(void) { return b_stop; }

