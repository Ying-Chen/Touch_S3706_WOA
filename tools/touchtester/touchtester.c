/*
 * S3706 multi-touch paint/stress tester (ARM64, Win32, no WDK).
 *
 * Draws a circle and an ID for every contact delivered through WM_TOUCH and
 * records frame/contact/release/histogram counters.  The top bar has
 * STRESS/CLEAR/EXIT buttons (mouse or primary-finger tap) and a 30 second
 * stress timer.  It deliberately uses WM_TOUCH, not HID input reports, so it
 * exercises the Windows touch stack end to end.
 */

#define _WIN32_WINNT 0x0A00
#define WINVER 0x0A00
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winerror.h>
#include <windowsx.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")

#define APP_CLASS       "S3706TouchTester"
#define MAX_CONTACTS    10
#define HEADER_H        150
#define UI_TIMER_ID     1
#define STRESS_MS       30000

typedef struct {
    DWORD id;
    int x, y;
    int px, py;
    BOOL active;
} Contact;

static Contact g_contacts[MAX_CONTACTS];
static DWORD g_ignored[MAX_CONTACTS];
static int g_ignoredCount = 0;

static int g_active = 0;
static int g_maxContacts = 0;
static unsigned long long g_frames = 0;
static unsigned long long g_down = 0;
static unsigned long long g_up = 0;
static unsigned long long g_moves = 0;
static unsigned long long g_fullReleases = 0;
static unsigned long long g_hist[MAX_CONTACTS + 1];
static unsigned long long g_mouseDowns = 0;
static unsigned long long g_mouseMoves = 0;

static BOOL g_stressActive = FALSE;
static ULONGLONG g_stressStart = 0;
static ULONGLONG g_lastStressMs = 0;
static BOOL g_touchRegistered = FALSE;

static HDC g_memDC = NULL;
static HBITMAP g_memBmp = NULL;
static HBITMAP g_oldBmp = NULL;
static int g_width = 0;
static int g_height = 0;
static HFONT g_font = NULL;
static HFONT g_fontSmall = NULL;

static const COLORREF g_colors[MAX_CONTACTS] = {
    RGB(255, 80, 80),
    RGB(80, 255, 80),
    RGB(80, 160, 255),
    RGB(255, 220, 60),
    RGB(255, 80, 220),
    RGB(60, 240, 240),
    RGB(255, 150, 40),
    RGB(160, 120, 255),
    RGB(180, 255, 120),
    RGB(255, 160, 200)
};

static Contact *find_contact(DWORD id)
{
    int i;
    for (i = 0; i < MAX_CONTACTS; i++) {
        if (g_contacts[i].active && g_contacts[i].id == id)
            return &g_contacts[i];
    }
    return NULL;
}

static BOOL is_ignored(DWORD id)
{
    int i;
    for (i = 0; i < g_ignoredCount; i++) {
        if (g_ignored[i] == id)
            return TRUE;
    }
    return FALSE;
}

static void add_ignored(DWORD id)
{
    if (!is_ignored(id) && g_ignoredCount < MAX_CONTACTS)
        g_ignored[g_ignoredCount++] = id;
}

static void remove_ignored(DWORD id)
{
    int i;
    for (i = 0; i < g_ignoredCount; i++) {
        if (g_ignored[i] == id) {
            g_ignored[i] = g_ignored[--g_ignoredCount];
            return;
        }
    }
}

static void remove_contact(Contact *c)
{
    if (c && c->active) {
        c->active = FALSE;
        if (g_active > 0)
            g_active--;
    }
}

static Contact *add_contact(DWORD id, int x, int y)
{
    int i;
    Contact *free_c = NULL;

    for (i = 0; i < MAX_CONTACTS; i++) {
        if (g_contacts[i].active && g_contacts[i].id == id) {
            g_contacts[i].x = g_contacts[i].px = x;
            g_contacts[i].y = g_contacts[i].py = y;
            return &g_contacts[i];
        }
        if (!g_contacts[i].active && free_c == NULL)
            free_c = &g_contacts[i];
    }

    if (free_c == NULL)
        return NULL;

    free_c->id = id;
    free_c->x = free_c->px = x;
    free_c->y = free_c->py = y;
    free_c->active = TRUE;
    g_active++;
    return free_c;
}

static COLORREF contact_color(DWORD id)
{
    return g_colors[id % MAX_CONTACTS];
}

static void draw_line(DWORD id, int x1, int y1, int x2, int y2)
{
    HPEN pen;
    HGDIOBJ old;

    if (g_memDC == NULL)
        return;

    pen = CreatePen(PS_SOLID, 4, contact_color(id));
    old = SelectObject(g_memDC, pen);
    MoveToEx(g_memDC, x1, y1, NULL);
    LineTo(g_memDC, x2, y2);
    SelectObject(g_memDC, old);
    DeleteObject(pen);
}

static void draw_circle(DWORD id, int x, int y)
{
    HBRUSH brush;
    HPEN pen;
    HGDIOBJ oldBrush, oldPen, oldFont = NULL;
    char label[32];

    if (g_memDC == NULL)
        return;

    pen = CreatePen(PS_SOLID, 2, contact_color(id));
    brush = CreateSolidBrush(contact_color(id));
    oldPen = SelectObject(g_memDC, pen);
    oldBrush = SelectObject(g_memDC, brush);
    Ellipse(g_memDC, x - 18, y - 18, x + 18, y + 18);
    SelectObject(g_memDC, oldBrush);
    SelectObject(g_memDC, oldPen);
    DeleteObject(brush);
    DeleteObject(pen);

    sprintf_s(label, sizeof(label), "ID %u", (unsigned id));
    if (g_fontSmall != NULL)
        oldFont = SelectObject(g_memDC, g_fontSmall);
    SetBkMode(g_memDC, TRANSPARENT);
    SetTextColor(g_memDC, RGB(255, 255, 255));
    TextOutA(g_memDC, x + 22, y - 10, label, (int)strlen(label));
    if (g_fontSmall != NULL)
        SelectObject(g_memDC, oldFont);
}

static void destroy_backbuffer(void)
{
    if (g_memDC != NULL) {
        if (g_oldBmp != NULL)
            SelectObject(g_memDC, g_oldBmp);
        DeleteDC(g_memDC);
        g_memDC = NULL;
    }
    if (g_memBmp != NULL) {
        DeleteObject(g_memBmp);
        g_memBmp = NULL;
    }
    g_oldBmp = NULL;
    g_width = 0;
    g_height = 0;
}

static void create_backbuffer(HWND hwnd)
{
    RECT rc;
    HDC hdc;
    HBRUSH black;
    int w, h;

    GetClientRect(hwnd, &rc);
    w = rc.right - rc.left;
    h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0)
        return;

    destroy_backbuffer();
    hdc = GetDC(hwnd);
    g_memDC = CreateCompatibleDC(hdc);
    g_memBmp = CreateCompatibleBitmap(hdc, w, h);
    ReleaseDC(hwnd, hdc);

    if (g_memDC == NULL || g_memBmp == NULL) {
        destroy_backbuffer();
        return;
    }

    g_oldBmp = (HBITMAP)SelectObject(g_memDC, g_memBmp);
    g_width = w;
    g_height = h;

    black = CreateSolidBrush(RGB(0, 0, 0));
    FillRect(g_memDC, &rc, black);
    DeleteObject(black);
}

static void clear_canvas(HWND hwnd)
{
    int i;
    HBRUSH black;
    RECT all;

    if (g_memDC == NULL)
        return;

    all.left = 0;
    all.top = 0;
    all.right = g_width;
    all.bottom = g_height;
    black = CreateSolidBrush(RGB(0, 0, 0));
    FillRect(g_memDC, &all, black);
    DeleteObject(black);

    for (i = 0; i < MAX_CONTACTS; i++) {
        if (g_contacts[i].active)
            draw_circle(g_contacts[i].id, g_contacts[i].x, g_contacts[i].y);
    }

    InvalidateRect(hwnd, NULL, FALSE);
}

static void reset_stats(void)
{
    g_maxContacts = 0;
    g_frames = 0;
    g_down = 0;
    g_up = 0;
    g_moves = 0;
    g_fullReleases = 0;
    g_mouseDowns = 0;
    g_mouseMoves = 0;
    memset(g_hist, 0, sizeof(g_hist));
}

static void log_stress_summary(void)
{
    FILE *f = NULL;
    int i;

    if (fopen_s(&f, "touchtester.log", "a") != 0 || f == NULL)
        return;

    fprintf(f,
            "stress %.2fs max=%d frames=%llu down=%llu up=%llu moves=%llu releases=%llu hist:",
            (double)g_lastStressMs / 1000.0,
            g_maxContacts,
            g_frames,
            g_down,
            g_up,
            g_moves,
            g_fullReleases);
    for (i = 1; i <= MAX_CONTACTS; i++)
        fprintf(f, " H%d=%llu", i, g_hist[i]);
    fprintf(f, "\n");
    fclose(f);
}

static void start_stress(HWND hwnd)
{
    reset_stats();
    clear_canvas(hwnd);
    g_stressActive = TRUE;
    g_stressStart = GetTickCount64();
    g_lastStressMs = 0;
    InvalidateRect(hwnd, NULL, FALSE);
}

static void stop_stress(HWND hwnd)
{
    ULONGLONG elapsed;

    if (!g_stressActive)
        return;

    elapsed = GetTickCount64() - g_stressStart;
    if (elapsed > STRESS_MS)
        elapsed = STRESS_MS;
    g_lastStressMs = elapsed;
    g_stressActive = FALSE;
    log_stress_summary();
    InvalidateRect(hwnd, NULL, FALSE);
}

static void toggle_stress(HWND hwnd)
{
    if (g_stressActive)
        stop_stress(hwnd);
    else
        start_stress(hwnd);
}

static RECT stress_button_rect(void)
{
    RECT r = { 10, 8, 260, 48 };
    return r;
}

static RECT clear_button_rect(void)
{
    RECT r = { 270, 8, 410, 48 };
    return r;
}

static RECT exit_button_rect(void)
{
    RECT r = { 420, 8, 540, 48 };
    return r;
}

static void draw_button(HDC hdc, RECT r, const char *text, BOOL active)
{
    HBRUSH fill;
    HGDIOBJ oldFont = NULL;

    fill = CreateSolidBrush(active ? RGB(160, 40, 40) : RGB(55, 55, 55));
    FillRect(hdc, &r, fill);
    DeleteObject(fill);
    DrawEdge(hdc, &r, EDGE_RAISED, BF_RECT);

    if (g_fontSmall != NULL)
        oldFont = SelectObject(hdc, g_fontSmall);
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, RGB(240, 240, 240));
    DrawTextA(hdc, text, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    if (g_fontSmall != NULL)
        SelectObject(hdc, oldFont);
}

static void draw_header(HDC hdc)
{
    RECT hdr = { 0, 0, g_width, HEADER_H };
    RECT r1 = { 10, 52, g_width - 10, 74 };
    RECT r2 = { 10, 74, g_width - 10, 96 };
    RECT r3 = { 10, 96, g_width - 10, 118 };
    RECT r4 = { 10, 120, g_width - 10, 144 };
    HBRUSH bg;
    HGDIOBJ oldFont = NULL;
    RECT stressR;
    RECT clearR;
    RECT exitR;
    char line[1200];
    char hist[1200];
    char stress[128];
    int off = 0;
    int i;

    if (g_width <= 0)
        return;

    bg = CreateSolidBrush(RGB(24, 24, 24));
    FillRect(hdc, &hdr, bg);
    DeleteObject(bg);

    stressR = stress_button_rect();
    clearR = clear_button_rect();
    exitR = exit_button_rect();
    draw_button(hdc, stressR, g_stressActive ? "STOP (S)" : "STRESS (S)", g_stressActive);
    draw_button(hdc, clearR, "CLEAR (C)", FALSE);
    draw_button(hdc, exitR, "EXIT (Esc)", FALSE);

    if (g_font != NULL) {
        oldFont = SelectObject(hdc, g_font);
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, RGB(200, 200, 200));
        TextOutA(hdc, 560, 16, "S3706 Touch Tester", (int)strlen("S3706 Touch Tester"));
        SelectObject(hdc, oldFont);
        oldFont = NULL;
    }

    if (g_fontSmall != NULL)
        oldFont = SelectObject(hdc, g_fontSmall);

    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, RGB(230, 230, 230));

    sprintf_s(line, sizeof(line),
              "Contacts: %d   Max: %d   Down: %llu   Up: %llu   Moves: %llu   Releases: %llu",
              g_active, g_maxContacts, g_down, g_up, g_moves, g_fullReleases);
    DrawTextA(hdc, line, -1, &r1, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    if (g_maxContacts == 0) {
        sprintf_s(hist, sizeof(hist), "Hist: (no canvas touch frames yet)");
    } else {
        off += sprintf_s(hist + off, sizeof(hist) - off, "Hist:");
        for (i = 1; i <= g_maxContacts && i <= MAX_CONTACTS; i++) {
            if (g_hist[i] != 0)
                off += sprintf_s(hist + off, sizeof(hist) - off, " H%d=%llu", i, g_hist[i]);
        }
    }
    DrawTextA(hdc, hist, -1, &r2, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    if (g_stressActive) {
        ULONGLONG elapsed = GetTickCount64() - g_stressStart;
        unsigned long long left = 0;
        if (elapsed < STRESS_MS)
            left = (STRESS_MS - elapsed + 999) / 1000;
        sprintf_s(stress, sizeof(stress), "Stress: %llus left", left);
    } else if (g_lastStressMs > 0) {
        sprintf_s(stress, sizeof(stress), "Stress: done %llus",
                  (unsigned long long)((g_lastStressMs + 999) / 1000));
    } else {
        sprintf_s(stress, sizeof(stress), "Stress: idle (S)");
    }

    sprintf_s(line, sizeof(line),
              "TouchFrames: %llu   Mouse: down %llu / move %llu   %s%s",
              g_frames, g_mouseDowns, g_mouseMoves, stress,
              g_touchRegistered ? "" : "   WM_TOUCH OFF");
    DrawTextA(hdc, line, -1, &r3, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    sprintf_s(line, sizeof(line),
              "Draw below. Basic: single=%s multi=%s release=%s   S=30s stress C=clear R=reset Esc=exit",
              g_hist[1] > 0 ? "YES" : "no",
              g_maxContacts >= 2 ? "YES" : "no",
              g_fullReleases > 0 ? "YES" : "no");
    DrawTextA(hdc, line, -1, &r4, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    if (g_fontSmall != NULL)
        SelectObject(hdc, oldFont);
}

static void handle_touch(HWND hwnd, WPARAM wParam, LPARAM lParam)
{
    UINT count = LOWORD(wParam);
    PTOUCHINPUT inputs;
    UINT i;
    BOOL hadActive;

    if (count == 0)
        return;

    inputs = (PTOUCHINPUT)malloc(sizeof(TOUCHINPUT) * count);
    if (inputs == NULL)
        return;

    if (!GetTouchInputInfo((HTOUCHINPUT)lParam, count, inputs, sizeof(TOUCHINPUT))) {
        free(inputs);
        return;
    }

    hadActive = (g_active > 0);

    for (i = 0; i < count; i++) {
        TOUCHINPUT *ti = &inputs[i];
        POINT pt;
        int x, y;

        pt.x = (LONG)(ti->x / 100);
        pt.y = (LONG)(ti->y / 100);
        ScreenToClient(hwnd, &pt);
        x = pt.x;
        y = pt.y;

        if (ti->dwFlags & TOUCHEVENTF_DOWN) {
            if (y >= HEADER_H) {
                if (find_contact(ti->dwID) == NULL)
                    add_contact(ti->dwID, x, y);
                else {
                    Contact *c = find_contact(ti->dwID);
                    c->x = c->px = x;
                    c->y = c->py = y;
                }
                g_down++;
                draw_circle(ti->dwID, x, y);
            } else {
                add_ignored(ti->dwID);
            }
        } else if (ti->dwFlags & TOUCHEVENTF_MOVE) {
            Contact *c = find_contact(ti->dwID);
            if (c != NULL) {
                draw_line(ti->dwID, c->px, c->py, x, y);
                c->x = x;
                c->y = y;
                c->px = x;
                c->py = y;
                g_moves++;
                draw_circle(ti->dwID, x, y);
            } else if (!is_ignored(ti->dwID)) {
                add_contact(ti->dwID, x, y);
                g_down++;
                draw_circle(ti->dwID, x, y);
            }
        } else if (ti->dwFlags & TOUCHEVENTF_UP) {
            Contact *c = find_contact(ti->dwID);
            if (c != NULL) {
                draw_line(ti->dwID, c->px, c->py, x, y);
                c->px = x;
                c->py = y;
                remove_contact(c);
                g_up++;
            } else {
                remove_ignored(ti->dwID);
            }
        }
    }

    CloseTouchInputHandle((HTOUCHINPUT)lParam);
    free(inputs);

    g_frames++;
    if (g_active > 0) {
        if (g_active <= MAX_CONTACTS)
            g_hist[g_active]++;
        if (g_active > g_maxContacts)
            g_maxContacts = g_active;
    }
    if (hadActive && g_active == 0)
        g_fullReleases++;

    InvalidateRect(hwnd, NULL, FALSE);
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    switch (message) {
    case WM_CREATE:
        g_font = CreateFontA(20, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                             ANSI_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, "Segoe UI");
        g_fontSmall = CreateFontA(16, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                  ANSI_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                  CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, "Segoe UI");
        g_touchRegistered = RegisterTouchWindow(hwnd, 0) ? TRUE : FALSE;
        create_backbuffer(hwnd);
        SetTimer(hwnd, UI_TIMER_ID, 200, NULL);
        return 0;

    case WM_SIZE:
        create_backbuffer(hwnd);
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        if (g_memDC != NULL) {
            BitBlt(hdc, 0, 0, g_width, g_height, g_memDC, 0, 0, SRCCOPY);
        } else {
            RECT rc;
            HBRUSH black;
            GetClientRect(hwnd, &rc);
            black = CreateSolidBrush(RGB(0, 0, 0));
            FillRect(hdc, &rc, black);
            DeleteObject(black);
        }
        draw_header(hdc);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_LBUTTONDOWN: {
        int x = GET_X_LPARAM(lParam);
        int y = GET_Y_LPARAM(lParam);
        POINT pt = { x, y };
        RECT r;

        if (y < HEADER_H) {
            r = stress_button_rect();
            if (PtInRect(&r, pt)) {
                toggle_stress(hwnd);
                return 0;
            }
            r = clear_button_rect();
            if (PtInRect(&r, pt)) {
                clear_canvas(hwnd);
                return 0;
            }
            r = exit_button_rect();
            if (PtInRect(&r, pt)) {
                PostMessage(hwnd, WM_CLOSE, 0, 0);
                return 0;
            }
        } else {
            g_mouseDowns++;
            InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;
    }

    case WM_MOUSEMOVE:
        if (GET_Y_LPARAM(lParam) >= HEADER_H)
            g_mouseMoves++;
        return 0;

    case WM_TOUCH:
        handle_touch(hwnd, wParam, lParam);
        return 0;

    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) {
            PostMessage(hwnd, WM_CLOSE, 0, 0);
            return 0;
        }
        if (wParam == 'S') {
            toggle_stress(hwnd);
            return 0;
        }
        if (wParam == 'C') {
            clear_canvas(hwnd);
            return 0;
        }
        if (wParam == 'R') {
            reset_stats();
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        }
        return 0;

    case WM_TIMER: {
        RECT hr;
        if (wParam == UI_TIMER_ID) {
            if (g_stressActive && GetTickCount64() - g_stressStart >= STRESS_MS)
                stop_stress(hwnd);
            hr.left = 0;
            hr.top = 0;
            hr.right = g_width;
            hr.bottom = HEADER_H;
            InvalidateRect(hwnd, &hr, FALSE);
        }
        return 0;
    }

    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        if (g_stressActive) {
            ULONGLONG elapsed = GetTickCount64() - g_stressStart;
            if (elapsed > STRESS_MS)
                elapsed = STRESS_MS;
            g_lastStressMs = elapsed;
            g_stressActive = FALSE;
            log_stress_summary();
        }
        KillTimer(hwnd, UI_TIMER_ID);
        destroy_backbuffer();
        if (g_font != NULL) {
            DeleteObject(g_font);
            g_font = NULL;
        }
        if (g_fontSmall != NULL) {
            DeleteObject(g_fontSmall);
            g_fontSmall = NULL;
        }
        PostQuitMessage(0);
        return 0;
    }

    return DefWindowProcA(hwnd, message, wParam, lParam);
}

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nCmdShow)
{
    WNDCLASSA wc;
    HWND hwnd;
    MSG msg;

    UNREFERENCED_PARAMETER(hPrevInstance);
    UNREFERENCED_PARAMETER(lpCmdLine);
    UNREFERENCED_PARAMETER(nCmdShow);

    SetProcessDPIAware();

    ZeroMemory(&wc, sizeof(wc));
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = APP_CLASS;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.style = CS_HREDRAW | CS_VREDRAW;

    if (!RegisterClassA(&wc)) {
        if (GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            MessageBoxA(NULL, "RegisterClassA failed.", "S3706 Touch Tester", MB_ICONERROR);
            return 1;
        }
    }

    hwnd = CreateWindowExA(0, APP_CLASS, "S3706 Touch Tester", WS_OVERLAPPEDWINDOW,
                           0, 0, 1080, 2000, NULL, NULL, hInstance, NULL);
    if (hwnd == NULL) {
        MessageBoxA(NULL, "CreateWindowExA failed.", "S3706 Touch Tester", MB_ICONERROR);
        return 1;
    }

    ShowWindow(hwnd, SW_MAXIMIZE);
    SetForegroundWindow(hwnd);
    UpdateWindow(hwnd);
    SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);

    while (GetMessage(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }
    return (int)msg.wParam;
}
