/*
 * TT Play display test - a small Windows program with a window.
 *
 * It opens a window, draws colours and text, and marks every place it is clicked or
 * touched. It writes what happens to the console, so TT Play can check it:
 *   WINDOW SHOWN, PAINTED, CLICK x y, ... and at the end RESULT: OK clicks=N
 * The test ends when the "Finish test" button is pressed, the window is closed,
 * or after the time limit given as the first argument (seconds, default 90).
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

#define ID_FINISH 101
#define MAX_MARKS 64

static int clicks;
static int painted;
static POINT marks[MAX_MARKS];
static int n_marks;
static DWORD start_tick;
static int time_limit = 90;

static void say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
}

static void paint(HWND hwnd)
{
    PAINTSTRUCT ps;
    RECT rc;
    HDC dc = BeginPaint(hwnd, &ps);
    GetClientRect(hwnd, &rc);

    /* colour bands: red, green, blue, white - shows the colours arrive the right way round */
    const COLORREF bands[4] = { RGB(220, 40, 40), RGB(40, 180, 60), RGB(40, 80, 220), RGB(245, 245, 245) };
    int bh = 40;
    for (int i = 0; i < 4; i++) {
        RECT b = { rc.left + i * (rc.right / 4), rc.top, rc.left + (i + 1) * (rc.right / 4), rc.top + bh };
        HBRUSH br = CreateSolidBrush(bands[i]);
        FillRect(dc, &b, br);
        DeleteObject(br);
    }

    /* soft gradient background */
    for (int y = bh; y < rc.bottom; y += 4) {
        int v = 30 + (y * 60) / (rc.bottom ? rc.bottom : 1);
        RECT line = { 0, y, rc.right, y + 4 };
        HBRUSH br = CreateSolidBrush(RGB(v / 2, v / 2, v));
        FillRect(dc, &line, br);
        DeleteObject(br);
    }

    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(255, 255, 255));
    HFONT big = CreateFontA(34, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, "Tahoma");
    HFONT small = CreateFontA(20, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, "Tahoma");
    HGDIOBJ old = SelectObject(dc, big);
    RECT t1 = { 20, bh + 20, rc.right - 20, bh + 70 };
    DrawTextA(dc, "Hello from Windows!", -1, &t1, DT_LEFT | DT_SINGLELINE);
    SelectObject(dc, small);
    char line[160];
    snprintf(line, sizeof(line), "TT Play display test  -  %s", sizeof(void *) == 8 ? "64-bit" : "32-bit");
    RECT t2 = { 20, bh + 72, rc.right - 20, bh + 100 };
    DrawTextA(dc, line, -1, &t2, DT_LEFT | DT_SINGLELINE);
    snprintf(line, sizeof(line), "Touch anywhere in this window. Touches so far: %d", clicks);
    RECT t3 = { 20, bh + 104, rc.right - 20, bh + 132 };
    DrawTextA(dc, line, -1, &t3, DT_LEFT | DT_SINGLELINE);
    snprintf(line, sizeof(line), "Screen size Windows sees: %d x %d",
             GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN));
    RECT t4 = { 20, bh + 136, rc.right - 20, bh + 164 };
    DrawTextA(dc, line, -1, &t4, DT_LEFT | DT_SINGLELINE);
    SelectObject(dc, old);
    DeleteObject(big);
    DeleteObject(small);

    /* a yellow dot where each touch landed */
    HBRUSH dot = CreateSolidBrush(RGB(255, 210, 0));
    HGDIOBJ oldb = SelectObject(dc, dot);
    HGDIOBJ oldp = SelectObject(dc, GetStockObject(NULL_PEN));
    for (int i = 0; i < n_marks; i++)
        Ellipse(dc, marks[i].x - 12, marks[i].y - 12, marks[i].x + 12, marks[i].y + 12);
    SelectObject(dc, oldb);
    SelectObject(dc, oldp);
    DeleteObject(dot);

    EndPaint(hwnd, &ps);
    if (!painted) {
        painted = 1;
        say("PAINTED %ldx%ld", rc.right - rc.left, rc.bottom - rc.top);
    }
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE:
        CreateWindowA("BUTTON", "Finish test", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                      20, 230, 180, 44, hwnd, (HMENU)ID_FINISH, NULL, NULL);
        SetTimer(hwnd, 1, 1000, NULL);
        return 0;
    case WM_SHOWWINDOW:
        if (wp) say("WINDOW SHOWN");
        break;
    case WM_PAINT:
        paint(hwnd);
        return 0;
    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN: {
        int x = (short)LOWORD(lp), y = (short)HIWORD(lp);
        clicks++;
        if (n_marks < MAX_MARKS) { marks[n_marks].x = x; marks[n_marks].y = y; n_marks++; }
        say("CLICK %s %d %d", msg == WM_LBUTTONDOWN ? "left" : "right", x, y);
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == ID_FINISH) {
            say("FINISH PRESSED");
            DestroyWindow(hwnd);
        }
        return 0;
    case WM_TIMER:
        if ((GetTickCount() - start_tick) / 1000 >= (DWORD)time_limit) {
            say("TIME LIMIT");
            DestroyWindow(hwnd);
        }
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

int main(int argc, char **argv)
{
    WNDCLASSA wc = { 0 };
    MSG m;

    if (argc > 1) time_limit = atoi(argv[1]);
    if (time_limit <= 0) time_limit = 90;
    start_tick = GetTickCount();

    say("TT Play display test (%s), screen %d x %d", sizeof(void *) == 8 ? "64-bit" : "32-bit",
        GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN));

    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = "TTPlayDisplayTest";
    if (!RegisterClassA(&wc)) { say("RESULT: FAIL could not register window class"); return 1; }

    HWND hwnd = CreateWindowA("TTPlayDisplayTest", "TT Play display test",
                              WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT, CW_USEDEFAULT,
                              760, 340, NULL, NULL, wc.hInstance, NULL);
    if (!hwnd) { say("RESULT: FAIL could not create the window"); return 1; }
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    while (GetMessageA(&m, NULL, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageA(&m);
    }

    if (painted) say("RESULT: OK clicks=%d", clicks);
    else say("RESULT: FAIL the window was never drawn");
    return painted ? 0 : 1;
}
