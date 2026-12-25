/* gditest.exe: first video test of the Horizon display driver (x86-64, runs under FEX).
 *
 * A full-screen popup window. For about 10 seconds it repaints, every frame: 8 vertical color bars and
 * a white square bouncing over them, then exits. Nothing but GDI (no text: there are no fonts yet).
 * Progress goes to stdout (wine.log).
 *
 *   x86_64-w64-mingw32-clang -O2 -Wall -nostdlib -e entry -o gditest.exe gditest.c -luser32 -lgdi32 -lkernel32
 *
 * Run it: put "/steamgrator/wine/gditest.exe" as the first line of sdmc:/steamgrator/wine/run.txt. */
#include <windows.h>

static HANDLE out;

static void put( const char *s )
{
    DWORD n;
    WriteFile( out, s, lstrlenA( s ), &n, NULL );
}

static void put_u( unsigned long long v )
{
    char b[24];
    int i = 23;
    b[i] = 0;
    do b[--i] = '0' + v % 10; while (v /= 10);
    put( b + i );
}

static const COLORREF bars[8] =
{
    RGB(255, 255, 255), RGB(255, 255, 0), RGB(0, 255, 255), RGB(0, 255, 0),
    RGB(255, 0, 255), RGB(255, 0, 0), RGB(0, 0, 255), RGB(16, 16, 16),
};

static int box_x = 100, box_y = 100, box_dx = 9, box_dy = 6;
static unsigned frames;

static void paint( HWND hwnd, HDC dc )
{
    RECT rc, box;
    int i, w, h;
    HBRUSH brush;

    GetClientRect( hwnd, &rc );
    w = rc.right;
    h = rc.bottom;
    for (i = 0; i < 8; i++)
    {
        RECT bar = { i * w / 8, 0, (i + 1) * w / 8, h };
        brush = CreateSolidBrush( bars[i] );
        FillRect( dc, &bar, brush );
        DeleteObject( brush );
    }
    /* a frame counter as a bar at the bottom: grows with every painted frame */
    {
        RECT counter = { 0, h - 24, (int)(frames % 64) * w / 64, h };
        FillRect( dc, &counter, GetStockObject( BLACK_BRUSH ) );
    }
    SetRect( &box, box_x, box_y, box_x + 120, box_y + 120 );
    FillRect( dc, &box, GetStockObject( WHITE_BRUSH ) );
    InflateRect( &box, -20, -20 );
    FillRect( dc, &box, GetStockObject( BLACK_BRUSH ) );
}

static LRESULT CALLBACK wndproc( HWND hwnd, UINT msg, WPARAM wp, LPARAM lp )
{
    switch (msg)
    {
    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint( hwnd, &ps );
        paint( hwnd, dc );
        EndPaint( hwnd, &ps );
        frames++;
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_DESTROY:
        PostQuitMessage( 0 );
        return 0;
    }
    return DefWindowProcW( hwnd, msg, wp, lp );
}

void entry(void)
{
    WNDCLASSW wc = { 0 };
    HWND hwnd;
    MSG msg;
    RECT rc;
    ULONGLONG start, now;
    int w, h;

    out = GetStdHandle( STD_OUTPUT_HANDLE );
    put( "gditest: start\n" );

    w = GetSystemMetrics( SM_CXSCREEN );
    h = GetSystemMetrics( SM_CYSCREEN );
    put( "gditest: screen " ); put_u( w ); put( "x" ); put_u( h ); put( "\n" );

    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleW( NULL );
    wc.lpszClassName = L"gditest";
    if (!RegisterClassW( &wc ))
    {
        put( "gditest: RegisterClass failed, err " ); put_u( GetLastError() ); put( "\n" );
        ExitProcess( 1 );
    }
    hwnd = CreateWindowExW( 0, L"gditest", L"gditest", WS_POPUP | WS_VISIBLE, 0, 0, w, h,
                            NULL, NULL, wc.hInstance, NULL );
    if (!hwnd)
    {
        put( "gditest: CreateWindow failed, err " ); put_u( GetLastError() ); put( "\n" );
        ExitProcess( 1 );
    }
    GetWindowRect( hwnd, &rc );
    put( "gditest: window " ); put_u( rc.right - rc.left ); put( "x" ); put_u( rc.bottom - rc.top );
    put( ", visible " ); put_u( IsWindowVisible( hwnd ) ); put( "\n" );
    UpdateWindow( hwnd );

    start = GetTickCount64();
    for (;;)
    {
        while (PeekMessageW( &msg, NULL, 0, 0, PM_REMOVE ))
        {
            if (msg.message == WM_QUIT) goto done;
            TranslateMessage( &msg );
            DispatchMessageW( &msg );
        }
        now = GetTickCount64();
        if (now - start >= 10000) break;

        box_x += box_dx;
        box_y += box_dy;
        if (box_x < 0 || box_x + 120 > w) { box_dx = -box_dx; box_x += 2 * box_dx; }
        if (box_y < 0 || box_y + 120 > h) { box_dy = -box_dy; box_y += 2 * box_dy; }
        InvalidateRect( hwnd, NULL, FALSE );
        UpdateWindow( hwnd );
        Sleep( 16 );
    }
done:
    now = GetTickCount64();
    put( "gditest: " ); put_u( frames ); put( " frames in " ); put_u( now - start ); put( " ms\n" );
    DestroyWindow( hwnd );
    put( "gditest DONE\n" );
    ExitProcess( 0 );
}
