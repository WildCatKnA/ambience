/*
 * Ambience - native Windows screensaver (.scr).
 *
 * The picture is synthesised procedurally in real time (see common/ambigen.h):
 * glowing coloured blobs drifting over a black 26x14 block grid, like a tiny
 * demoscene production.  No video data, decoder or external files are needed.
 * Cells are rendered with GDI using nearest-neighbour block scaling, sized to
 * the monitor or preview window while preserving the aspect ratio (or cropped
 * in Fill mode).
 *
 * Command line (standard Windows screensaver interface):
 *   /s            run the screensaver fullscreen on all monitors
 *   /p <hwnd>     preview inside the control panel's window
 *   /c[:<hwnd>]   show settings (also used when started without arguments)
 */
#define _WIN32_WINNT 0x0601
#define WINVER 0x0601
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include <windows.h>
#include <shellapi.h>

#include <cstddef>
#include <cstdint>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <cwctype>

#include "ambigen.h"
#include "resource.h"

/* Optional diagnostics: set AMBIENCE_LOG to a file path to trace events. */
static void DebugLog(const wchar_t *fmt, ...)
{
    static int enabled = -1;
    wchar_t path[MAX_PATH];
    if (enabled == -1) {
        DWORD n = GetEnvironmentVariableW(L"AMBIENCE_LOG", path, MAX_PATH);
        enabled = (n > 0 && n < MAX_PATH) ? 1 : 0;
    }
    if (!enabled)
        return;
    if (!GetEnvironmentVariableW(L"AMBIENCE_LOG", path, MAX_PATH))
        return;
    wchar_t buf[1024];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf(buf, 1023, fmt, ap);
    va_end(ap);
    buf[1023] = 0;
    HANDLE h = CreateFileW(path, FILE_APPEND_DATA,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return;
    char utf8[4096];
    int len = WideCharToMultiByte(CP_UTF8, 0, buf, -1, utf8, sizeof(utf8), nullptr, nullptr);
    DWORD written = 0;
    if (len > 1)
        WriteFile(h, utf8, static_cast<DWORD>(len - 1), &written, nullptr);
    CloseHandle(h);
}

static const wchar_t kWindowClass[] = L"AmbienceSaverWindow";
static const wchar_t kRegPath[] = L"Software\\Ambience";

/* ------------------------------------------------------------------ */
/* Registry settings                                                   */
/* ------------------------------------------------------------------ */

static bool ReadFillMode()
{
    DWORD value = 0, size = sizeof(value), type = 0;
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRegPath, 0, KEY_READ, &key) == ERROR_SUCCESS) {
        if (RegQueryValueExW(key, L"Fill", nullptr, &type,
                             reinterpret_cast<LPBYTE>(&value), &size) != ERROR_SUCCESS ||
            type != REG_DWORD)
            value = 0;
        RegCloseKey(key);
    }
    return value != 0;
}

static void WriteFillMode(bool fill)
{
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegPath, 0, nullptr, 0,
                        KEY_WRITE, nullptr, &key, nullptr) == ERROR_SUCCESS) {
        DWORD value = fill ? 1 : 0;
        RegSetValueExW(key, L"Fill", 0, REG_DWORD,
                       reinterpret_cast<const BYTE *>(&value), sizeof(value));
        RegCloseKey(key);
    }
}

/* ------------------------------------------------------------------ */
/* Procedural frame generation                                         */
/* ------------------------------------------------------------------ */

/* Top-down BGRA, 854x480 virtual canvas (26x14 cells upscaled), allocated
 * at run time so the executable itself stays tiny. */
static BYTE *g_frame = nullptr;

static void GenerateFrame(double t)
{
    uint8_t grid[AMBIGEN_H][AMBIGEN_W][3];
    ambigen_frame(t, grid);
    if (!g_frame)
        g_frame = static_cast<BYTE *>(malloc(
            static_cast<size_t>(AMBIGEN_ASPECT_W) * AMBIGEN_ASPECT_H * 4));
    if (!g_frame)
        return;
    /* Blocky pixel-art upscale: 26x14 cells -> 854x480 virtual canvas. */
    BYTE *row = g_frame;
    for (int y = 0; y < AMBIGEN_ASPECT_H; ++y) {
        const uint8_t (*grow)[3] = grid[(y * AMBIGEN_H) / AMBIGEN_ASPECT_H];
        for (int x = 0; x < AMBIGEN_ASPECT_W; ++x) {
            const uint8_t *c = grow[(x * AMBIGEN_W) / AMBIGEN_ASPECT_W];
            row[0] = c[2];
            row[1] = c[1];
            row[2] = c[0];
            row[3] = 255;
            row += 4;
        }
    }
}

/* ------------------------------------------------------------------ */
/* GDI rendering                                                       */
/* ------------------------------------------------------------------ */

static bool g_fill_mode = false;

static bool g_running = false;
static bool g_saver_mode = false;
static bool g_preview_mode = false;
static HWND g_preview_parent = nullptr;
static HWND g_preview_child = nullptr;
static int g_preview_w = 0, g_preview_h = 0;
#define MAX_MONITORS 32
static HWND g_saver_windows[MAX_MONITORS];
static int g_saver_count = 0;

static bool g_input_armed = false;
static bool g_input_has_lii = false;
static DWORD g_last_input_tick = 0;
static ULONGLONG g_input_start_tick = 0;
static POINT g_cursor_start = {0, 0};

static double NowSec()
{
    static LARGE_INTEGER freq = {};
    if (freq.QuadPart == 0)
        QueryPerformanceFrequency(&freq);
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    return static_cast<double>(counter.QuadPart) / static_cast<double>(freq.QuadPart);
}

static int RoundInt(double v)
{
    return static_cast<int>(v >= 0.0 ? v + 0.5 : v - 0.5);
}

static int AbsInt(int v)
{
    return v < 0 ? -v : v;
}

static void ComputeGeometry(int sw, int sh, int dw, int dh, bool fill,
                            int *out_dx, int *out_dy, int *out_dw, int *out_dh,
                            int *out_sx, int *out_sy, int *out_sw, int *out_sh)
{
    if (sw < 1) sw = 1;
    if (sh < 1) sh = 1;
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;

    if (!fill) {
        double sx_scale = static_cast<double>(dw) / sw;
        double sy_scale = static_cast<double>(dh) / sh;
        double scale = sx_scale < sy_scale ? sx_scale : sy_scale;
        int w = RoundInt(sw * scale);
        int h = RoundInt(sh * scale);
        if (w > dw) w = dw;
        if (h > dh) h = dh;
        if (w < 1) w = 1;
        if (h < 1) h = 1;
        *out_dx = (dw - w) / 2;
        *out_dy = (dh - h) / 2;
        *out_dw = w;
        *out_dh = h;
        *out_sx = 0;
        *out_sy = 0;
        *out_sw = sw;
        *out_sh = sh;
    } else {
        double target_ar = static_cast<double>(dw) / dh;
        double src_ar = static_cast<double>(sw) / sh;
        int cw, ch;
        if (target_ar > src_ar) {
            cw = sw;
            ch = RoundInt(sw / target_ar);
        } else {
            ch = sh;
            cw = RoundInt(sh * target_ar);
        }
        if (cw > sw) cw = sw;
        if (ch > sh) ch = sh;
        if (cw < 1) cw = 1;
        if (ch < 1) ch = 1;
        int sx = (sw - cw) / 2;
        int sy = (sh - ch) / 2;
        if (sx + cw > sw) sx = sw - cw;
        if (sy + ch > sh) sy = sh - ch;
        *out_dx = 0;
        *out_dy = 0;
        *out_dw = dw;
        *out_dh = dh;
        *out_sx = sx;
        *out_sy = sy;
        *out_sw = cw;
        *out_sh = ch;
    }
}

static void DrawFrameToDC(HDC hdc, int cw, int ch)
{
    if (!hdc || cw <= 0 || ch <= 0 || !g_frame)
        return;

    int dx, dy, dw, dh, sx, sy, sw, sh;
    ComputeGeometry(AMBIGEN_ASPECT_W, AMBIGEN_ASPECT_H, cw, ch, g_fill_mode,
                    &dx, &dy, &dw, &dh, &sx, &sy, &sw, &sh);

    BITMAPINFO bmi;
    ZeroMemory(&bmi, sizeof(bmi));
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = AMBIGEN_ASPECT_W;
    bmi.bmiHeader.biHeight = -AMBIGEN_ASPECT_H; /* top-down DIB */
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    /* Nearest-neighbour scaling keeps the 26x14 pixel-art blocks crisp. */
    SetStretchBltMode(hdc, COLORONCOLOR);
    int lines = StretchDIBits(hdc, dx, dy, dw, dh, sx, sy, sw, sh,
                              g_frame, &bmi, DIB_RGB_COLORS, SRCCOPY);
    if (lines <= 0)
        DebugLog(L"StretchDIBits failed lines=%d err=%lu\n", lines, GetLastError());
    (void)lines;
}

static void RenderWindow(HWND hwnd)
{
    if (!IsWindow(hwnd))
        return;
    HDC hdc = GetDC(hwnd);
    if (!hdc)
        return;
    RECT rc;
    GetClientRect(hwnd, &rc);
    DrawFrameToDC(hdc, rc.right - rc.left, rc.bottom - rc.top);
    ReleaseDC(hwnd, hdc);
}

static void RenderAll()
{
    if (g_preview_mode) {
        RenderWindow(g_preview_child);
    } else {
        for (int i = 0; i < g_saver_count; ++i)
            RenderWindow(g_saver_windows[i]);
    }
}

/* ------------------------------------------------------------------ */
/* Window procedure                                                    */
/* ------------------------------------------------------------------ */

static LRESULT CALLBACK SaverWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc;
        GetClientRect(hwnd, &rc);
        FillRect(hdc, &rc, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        DrawFrameToDC(hdc, rc.right - rc.left, rc.bottom - rc.top);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1; /* WM_PAINT paints the black background and the frame */
    case WM_SIZE:
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_CLOSE:
        if (g_saver_mode) {
            g_running = false;
            return 0;
        }
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        if (hwnd == g_preview_child)
            g_preview_child = nullptr;
        if (g_saver_mode)
            g_running = false;
        return 0;
    case WM_SYSKEYDOWN:
    case WM_KEYDOWN:
    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN:
    case WM_MBUTTONDOWN:
    case WM_XBUTTONDOWN:
        if (g_saver_mode) {
            g_running = false;
            return 0;
        }
        break;
    case WM_ENDSESSION:
        g_running = false;
        return 0;
    case WM_SYSCOMMAND:
        if (g_saver_mode) {
            UINT cmd = static_cast<UINT>(wp & 0xFFF0);
            if (cmd == SC_SCREENSAVE || cmd == SC_MONITORPOWER)
                return 0;
        }
        break;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static bool EnsureWindowClass(HINSTANCE hInst)
{
    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    if (!GetClassInfoExW(hInst, kWindowClass, &wc)) {
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = SaverWndProc;
        wc.hInstance = hInst;
        wc.hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(IDI_APP_ICON));
        wc.hCursor = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
        wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        wc.lpszClassName = kWindowClass;
        if (!RegisterClassExW(&wc))
            return false;
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* Input detection and message pump                                    */
/* ------------------------------------------------------------------ */

static bool CheckSaverInput()
{
    ULONGLONG now = GetTickCount64();
    LASTINPUTINFO lii;
    lii.cbSize = sizeof(lii);
    lii.dwTime = 0;
    const bool have_lii = GetLastInputInfo(&lii) != 0;

    if (!g_input_armed) {
        /* Ignore the click/key that launched the screensaver. */
        if (now - g_input_start_tick >= 500) {
            GetCursorPos(&g_cursor_start);
            g_input_has_lii = have_lii;
            g_last_input_tick = lii.dwTime;
            g_input_armed = true;
        }
        return false;
    }

    /* Primary detector: any keyboard or mouse input in this session. */
    if (g_input_has_lii && have_lii && lii.dwTime != g_last_input_tick) {
        DebugLog(L"exit: user input tick %lu -> %lu\n", g_last_input_tick, lii.dwTime);
        return true;
    }

    /* Fallbacks for environments where GetLastInputInfo is unavailable. */
    POINT p;
    if (GetCursorPos(&p)) {
        if (AbsInt(p.x - g_cursor_start.x) > 8 || AbsInt(p.y - g_cursor_start.y) > 8) {
            DebugLog(L"exit: cursor moved from %ld,%ld to %ld,%ld\n",
                     g_cursor_start.x, g_cursor_start.y, p.x, p.y);
            return true;
        }
    }
    for (int vk = 1; vk < 255; ++vk) {
        /* Toggle keys report their latched state through GetAsyncKeyState;
         * NumLock being on must not dismiss the screensaver. */
        if (vk == VK_NUMLOCK || vk == VK_CAPITAL || vk == VK_SCROLL)
            continue;
        if (GetAsyncKeyState(vk) & 0x8000) {
            DebugLog(L"exit: key vk=0x%02x down\n", vk);
            return true;
        }
    }
    return false;
}

static void TickPreview()
{
    if (!g_preview_mode || !g_preview_parent)
        return;
    if (!IsWindow(g_preview_parent) || !IsWindow(g_preview_child)) {
        g_running = false;
        return;
    }
    RECT rc;
    if (!GetClientRect(g_preview_parent, &rc))
        return;
    int w = rc.right - rc.left;
    int h = rc.bottom - rc.top;
    if (w > 0 && h > 0 && (w != g_preview_w || h != g_preview_h)) {
        MoveWindow(g_preview_child, 0, 0, w, h, TRUE);
        g_preview_w = w;
        g_preview_h = h;
    }
}

/* Pumps messages and waits until 'due' (monotonic seconds).  Returns false
 * when the saver should stop (WM_QUIT, user input, parent window gone). */
static bool PumpUntil(double due)
{
    for (;;) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                g_running = false;
                return false;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (!g_running)
            return false;
        if (g_saver_mode && CheckSaverInput()) {
            g_running = false;
            return false;
        }
        if (g_preview_mode)
            TickPreview();
        if (!g_running)
            return false;

        double now = NowSec();
        if (now >= due)
            return true;
        double rem = due - now;
        DWORD wait_ms = static_cast<DWORD>(rem * 1000.0);
        if (wait_ms > 10)
            wait_ms = 10;
        if (wait_ms < 1)
            wait_ms = 1;
        MsgWaitForMultipleObjectsEx(0, nullptr, wait_ms, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    }
}

/* ------------------------------------------------------------------ */
/* Pacing helper                                                       */
/* ------------------------------------------------------------------ */

/* Wait for frame number *frame_no + 1 and advance; skips stale frames if
 * the system stalled.  Returns false when the saver should stop. */
static bool NextFrameTick(double start, unsigned long long &frame_no)
{
    const double fps = 30.0;
    double due = start + static_cast<double>(frame_no + 1) / fps;
    if (!PumpUntil(due))
        return false;
    if (!g_running)
        return false;
    double now = NowSec();
    double late = now - due;
    if (late > 0.25) {
        unsigned long long skip = static_cast<unsigned long long>(late * fps);
        if (skip > 0)
            frame_no += skip;
    }
    ++frame_no;
    GenerateFrame(static_cast<double>(frame_no) / fps);
    return true;
}

struct MonitorEnumCtx {
    RECT rects[MAX_MONITORS];
    int count;
};

/* Plain CALLBACK function (__stdcall on 32-bit) matching MONITORENUMPROC. */
static BOOL CALLBACK CollectMonitor(HMONITOR, HDC, LPRECT rc, LPARAM lp)
{
    MonitorEnumCtx *ctx = reinterpret_cast<MonitorEnumCtx *>(lp);
    if (ctx->count < MAX_MONITORS)
        ctx->rects[ctx->count++] = *rc;
    return TRUE;
}

static bool CreateSaverWindows(HINSTANCE hInst)
{
    MonitorEnumCtx ctx;
    ctx.count = 0;
    EnumDisplayMonitors(nullptr, nullptr, CollectMonitor, reinterpret_cast<LPARAM>(&ctx));

    if (ctx.count == 0) {
        RECT rc;
        rc.left = GetSystemMetrics(SM_XVIRTUALSCREEN);
        rc.top = GetSystemMetrics(SM_YVIRTUALSCREEN);
        rc.right = rc.left + GetSystemMetrics(SM_CXVIRTUALSCREEN);
        rc.bottom = rc.top + GetSystemMetrics(SM_CYVIRTUALSCREEN);
        if (rc.right - rc.left <= 0 || rc.bottom - rc.top <= 0) {
            rc.left = rc.top = 0;
            rc.right = GetSystemMetrics(SM_CXSCREEN);
            rc.bottom = GetSystemMetrics(SM_CYSCREEN);
        }
        ctx.rects[ctx.count++] = rc;
    }

    int index = 0;
    for (int m = 0; m < ctx.count; ++m) {
        const RECT &rc = ctx.rects[m];
        int w = rc.right - rc.left;
        int h = rc.bottom - rc.top;
        if (w <= 0 || h <= 0)
            continue;
        HWND hwnd = CreateWindowExW(WS_EX_TOPMOST, kWindowClass, L"Ambience",
                                    WS_POPUP | WS_VISIBLE,
                                    rc.left, rc.top, w, h,
                                    nullptr, nullptr, hInst, nullptr);
        if (!hwnd)
            continue;
        if (g_saver_count >= MAX_MONITORS) {
            DestroyWindow(hwnd);
            continue;
        }
        g_saver_windows[g_saver_count++] = hwnd;
        if (index == 0) {
            SetWindowPos(hwnd, HWND_TOPMOST, rc.left, rc.top, w, h, SWP_SHOWWINDOW);
            SetForegroundWindow(hwnd);
            SetFocus(hwnd);
        } else {
            SetWindowPos(hwnd, HWND_TOPMOST, rc.left, rc.top, w, h,
                         SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }
        ++index;
    }
    return g_saver_count > 0;
}

static int RunScreensaver(HINSTANCE hInst)
{
    DebugLog(L"RunScreensaver start fill=%d\n", ReadFillMode() ? 1 : 0);
    if (!EnsureWindowClass(hInst)) {
        DebugLog(L"EnsureWindowClass failed err=%lu\n", GetLastError());
        return 1;
    }

    g_fill_mode = ReadFillMode();
    g_saver_mode = true;
    g_preview_mode = false;

    GenerateFrame(0.0);

    g_running = true;
    if (!CreateSaverWindows(hInst)) {
        DebugLog(L"CreateSaverWindows failed err=%lu\n", GetLastError());
        g_running = false;
        g_saver_mode = false;
        return 1;
    }
    DebugLog(L"created %d saver window(s)\n", g_saver_count);

    g_input_start_tick = GetTickCount64();
    g_input_armed = false;
    GetCursorPos(&g_cursor_start);
    ShowCursor(FALSE);
    /* Keep the display awake while the screensaver is showing. */
    SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);

    double start = NowSec();
    unsigned long long frame_no = 0;
    RenderAll();

    while (g_running) {
        if (!NextFrameTick(start, frame_no))
            break;
        RenderAll();
    }
    DebugLog(L"screensaver loop ended running=%d\n", g_running ? 1 : 0);

    SetThreadExecutionState(ES_CONTINUOUS);
    ShowCursor(TRUE);
    g_running = false;
    for (int i = 0; i < g_saver_count; ++i) {
        if (IsWindow(g_saver_windows[i]))
            DestroyWindow(g_saver_windows[i]);
    }
    g_saver_count = 0;
    g_saver_mode = false;
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}

static int RunPreview(HINSTANCE hInst, HWND parent)
{
    DebugLog(L"RunPreview parent=%p valid=%d\n", static_cast<void *>(parent),
             (parent && IsWindow(parent)) ? 1 : 0);
    if (!parent || !IsWindow(parent))
        return 1;
    if (!EnsureWindowClass(hInst))
        return 1;

    g_fill_mode = ReadFillMode();
    g_saver_mode = false;
    g_preview_mode = true;
    g_preview_parent = parent;

    GenerateFrame(0.0);

    RECT prc;
    GetClientRect(parent, &prc);
    int w = prc.right - prc.left;
    int h = prc.bottom - prc.top;
    if (w < 1) w = 160;
    if (h < 1) h = 120;

    g_preview_child = CreateWindowExW(0, kWindowClass, L"",
                                      WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS,
                                      0, 0, w, h, parent, nullptr, hInst, nullptr);
    if (!g_preview_child) {
        g_preview_mode = false;
        g_preview_parent = nullptr;
        return 1;
    }
    g_preview_w = w;
    g_preview_h = h;
    ShowWindow(g_preview_child, SW_SHOW);
    g_running = true;
    DebugLog(L"preview child created %dx%d hwnd=%p\n", w, h, static_cast<void *>(g_preview_child));
    RenderWindow(g_preview_child);

    double start = NowSec();
    unsigned long long frame_no = 0;
    while (g_running) {
        if (!NextFrameTick(start, frame_no))
            break;
        RenderWindow(g_preview_child);
    }

    DebugLog(L"preview loop ended running=%d err=%lu\n", g_running ? 1 : 0, GetLastError());
    g_running = false;
    if (g_preview_child && IsWindow(g_preview_child))
        DestroyWindow(g_preview_child);
    g_preview_child = nullptr;
    g_preview_parent = nullptr;
    g_preview_mode = false;
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Settings dialog                                                     */
/* ------------------------------------------------------------------ */

static INT_PTR CALLBACK ConfigDlgProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
{
    (void)lp;
    switch (msg) {
    case WM_INITDIALOG:
        CheckRadioButton(dlg, IDC_FIT, IDC_FILL, ReadFillMode() ? IDC_FILL : IDC_FIT);
        return TRUE;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDOK:
            WriteFillMode(IsDlgButtonChecked(dlg, IDC_FILL) == BST_CHECKED);
            EndDialog(dlg, IDOK);
            return TRUE;
        case IDCANCEL:
            EndDialog(dlg, IDCANCEL);
            return TRUE;
        default:
            break;
        }
        break;
    default:
        break;
    }
    return FALSE;
}

static int RunConfig(HINSTANCE hInst, HWND parent)
{
    return static_cast<int>(DialogBoxParamW(hInst, MAKEINTRESOURCEW(IDD_CONFIG),
                                            parent, ConfigDlgProc, 0));
}

/* ------------------------------------------------------------------ */
/* Entry point                                                         */
/* ------------------------------------------------------------------ */

static HWND ParseHwnd(const wchar_t *s)
{
    if (!s || !s[0])
        return nullptr;
    wchar_t *end = nullptr;
    unsigned long long value = wcstoull(s, &end, 0);
    if (end == s)
        return nullptr;
    return reinterpret_cast<HWND>(static_cast<ULONG_PTR>(value));
}

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE, LPSTR, int)
{
    SetProcessDPIAware();

    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv)
        return RunConfig(hInst, nullptr);

    if (argc < 2) {
        LocalFree(argv);
        return RunConfig(hInst, nullptr);
    }

    const wchar_t *arg = argv[1];
    wchar_t opt = 0;
    const wchar_t *rest = L"";
    if (arg[0] && arg[1] && (arg[0] == L'/' || arg[0] == L'-')) {
        opt = static_cast<wchar_t>(towlower(arg[1]));
        rest = arg + 2;
        if (rest[0] == L':' || rest[0] == L'=')
            ++rest;
    }

    if (opt == L's') {
        LocalFree(argv);
        return RunScreensaver(hInst);
    }
    if (opt == L'p') {
        const wchar_t *hw = rest;
        if (!hw[0] && argc > 2)
            hw = argv[2];
        HWND parent = ParseHwnd(hw);
        LocalFree(argv);
        if (!parent)
            return 1;
        return RunPreview(hInst, parent);
    }
    if (opt == L'c') {
        HWND parent = rest[0] ? ParseHwnd(rest) : nullptr;
        LocalFree(argv);
        return RunConfig(hInst, parent);
    }

    LocalFree(argv);
    return RunConfig(hInst, nullptr);
}
