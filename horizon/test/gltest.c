/* What GLFW does: a hidden window with a pixel format stays while the real one draws. Then a second window opens
 * before the first closes. Green, blue, then the result in gltest.txt beside it. Exit code = failures. No CRT.
 *   i686-w64-mingw32-clang -O2 -nostdlib -Wl,-e,_entry -o gltest.exe gltest.c -lopengl32 -lgdi32 -luser32 -lkernel32 */
#include <windows.h>
#include <GL/gl.h>

static HANDLE out;
static int fails;

static void check( int ok, const char *what )
{
    char line[200];
    DWORD n;

    if (!ok) fails++;
    wsprintfA( line, "%s %s (last error %lu)\r\n", ok ? "ok  " : "FAIL", what, GetLastError() );
    WriteFile( out, line, lstrlenA( line ), &n, NULL );
    FlushFileBuffers( out );
    SetLastError( 0 );
}

static void pump(void)
{
    MSG msg;
    while (PeekMessageA( &msg, 0, 0, 0, PM_REMOVE )) DispatchMessageA( &msg );
}

static HWND window( const char *name )
{
    return CreateWindowExA( 0, "gltest", name, WS_POPUP | WS_CLIPSIBLINGS | WS_CLIPCHILDREN, 0, 0, 1280, 720, 0, 0,
                            GetModuleHandleA( NULL ), NULL );
}

static HGLRC context( HWND hwnd, HDC *dc, const char *what )
{
    PIXELFORMATDESCRIPTOR pfd = { sizeof(pfd), 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER, PFD_TYPE_RGBA, 24 };
    HGLRC rc;

    pfd.cDepthBits = 24;
    pfd.cStencilBits = 8;
    *dc = GetDC( hwnd );
    check( SetPixelFormat( *dc, ChoosePixelFormat( *dc, &pfd ), &pfd ), what );
    rc = wglCreateContext( *dc );
    check( rc && wglMakeCurrent( *dc, rc ), "  its context is current" );
    return rc;
}

static void draw( HDC dc, float g, float b, const char *what )
{
    unsigned char px[4] = { 0 };
    int i, swaps = 1;

    for (i = 0; i < 180; i++)
    {
        pump();
        glClearColor( 0, g, b, 1 );
        glClear( GL_COLOR_BUFFER_BIT );
        if (i == 179) glReadPixels( 10, 10, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px );
        swaps &= SwapBuffers( dc );
        Sleep( 10 );
    }
    check( swaps && !px[0] && px[1] == (g ? 255 : 0) && px[2] == (b ? 255 : 0) && !glGetError(), what );
}

void entry(void)
{
    WNDCLASSA wc = { CS_OWNDC, DefWindowProcA };
    char path[MAX_PATH], *p;
    HWND helper, first, second;
    HDC dc, dc2;
    HGLRC rc, rc2;

    GetModuleFileNameA( NULL, path, MAX_PATH );
    for (p = path + lstrlenA( path ); p > path && p[-1] != '\\'; p--) {}
    lstrcpyA( p, "gltest.txt" );
    out = CreateFileA( path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL );
    wc.hInstance = GetModuleHandleA( NULL );
    wc.lpszClassName = "gltest";
    RegisterClassA( &wc );
    SetLastError( 0 );

    helper = window( "helper" );
    rc = context( helper, &dc, "pixel format of the hidden window" );
    check( !!glGetString( GL_RENDERER ), "  it has a renderer" );
    wglMakeCurrent( NULL, NULL );
    wglDeleteContext( rc );

    first = window( "first" );
    rc = context( first, &dc, "pixel format of the window, the hidden one still open" );
    ShowWindow( first, SW_SHOW );
    draw( dc, 1, 0, "green" );

    second = window( "second" );
    rc2 = context( second, &dc2, "pixel format of a second window, the first still shown" );
    ShowWindow( second, SW_SHOW );
    wglDeleteContext( rc );
    ReleaseDC( first, dc );
    DestroyWindow( first );
    draw( dc2, 0, 1, "blue, the first window closed" );

    wglMakeCurrent( NULL, NULL );
    wglDeleteContext( rc2 );
    DestroyWindow( second );
    DestroyWindow( helper );
    check( !fails, "all" );
    ExitProcess( fails );
}
