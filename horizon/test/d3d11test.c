/* d3d11test.exe: first Direct3D 11 test (x86-64, runs under FEX), through DXVK (ARM64EC) to Vulkan.
 *
 * A full-screen window; for about 10 seconds a red/green/blue triangle spins on a dark blue background.
 * The shaders are HLSL compiled at run time by d3dcompiler_47 (Wine's), no vertex buffer (SV_VertexID),
 * the angle in a constant buffer. Without a shader compiler it still clears the screen every frame.
 * Every step goes to stdout (wine.log); DXVK writes its own log next to the exe.
 *
 *   x86_64-w64-mingw32-clang -O2 -Wall -nostdlib -e entry -o d3d11test.exe d3d11test.c -luser32 -lkernel32
 *
 * Needs DXVK's dxgi/d3d11 in the prefix's system32 and WINEDLLOVERRIDES=dxgi,d3d11=n. */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>

static HANDLE out;

static void put( const char *s )
{
    DWORD n;
    WriteFile( out, s, lstrlenA( s ), &n, NULL );
}

static void put_x( unsigned long long v )
{
    char b[24];
    int i = 23;
    b[i] = 0;
    do b[--i] = "0123456789abcdef"[v & 15]; while (v >>= 4);
    b[--i] = 'x'; b[--i] = '0';
    put( b + i );
}

static void put_u( unsigned long long v )
{
    char b[24];
    int i = 23;
    b[i] = 0;
    do b[--i] = '0' + v % 10; while (v /= 10);
    put( b + i );
}

static void fail( const char *what, HRESULT hr )
{
    put( "d3d11test: FAIL " ); put( what ); put( " " ); put_x( (ULONG)hr ); put( "\n" );
    ExitProcess( 1 );
}

static const char shader[] =
    "cbuffer C : register(b0) { float angle; float3 pad; };\n"
    "struct VO { float4 pos : SV_Position; float4 col : COLOR; };\n"
    "VO vs( uint id : SV_VertexID )\n"
    "{\n"
    "    float2 p[3] = { float2( 0.0, 0.7 ), float2( 0.6, -0.5 ), float2( -0.6, -0.5 ) };\n"
    "    float3 c[3] = { float3( 1, 0, 0 ), float3( 0, 1, 0 ), float3( 0, 0, 1 ) };\n"
    "    float s = sin( angle ), k = cos( angle );\n"
    "    float2 q = p[id];\n"
    "    VO o;\n"
    "    o.pos = float4( (q.x * k - q.y * s) * 0.5625, q.x * s + q.y * k, 0, 1 );\n"
    "    o.col = float4( c[id], 1 );\n"
    "    return o;\n"
    "}\n"
    "float4 ps( VO i ) : SV_Target { return i.col; }\n";

typedef HRESULT (WINAPI *create_fn)( IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL *,
                                     UINT, UINT, const DXGI_SWAP_CHAIN_DESC *, IDXGISwapChain **,
                                     ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext ** );
typedef HRESULT (WINAPI *compile_fn)( const void *, SIZE_T, const char *, const D3D_SHADER_MACRO *,
                                      ID3DInclude *, const char *, const char *, UINT, UINT, ID3DBlob **, ID3DBlob ** );

static ID3DBlob *compile( compile_fn fn, const char *entry, const char *target )
{
    ID3DBlob *code = NULL, *errors = NULL;
    HRESULT hr = fn( shader, sizeof(shader) - 1, "d3d11test", NULL, NULL, entry, target, 0, 0, &code, &errors );
    if (FAILED(hr))
    {
        put( "d3d11test: D3DCompile " ); put( entry ); put( " failed " ); put_x( (ULONG)hr );
        if (errors) { put( ": " ); put( ID3D10Blob_GetBufferPointer( errors ) ); }
        put( "\n" );
        return NULL;
    }
    return code;
}

void entry(void)
{
    static const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0 };
    DXGI_SWAP_CHAIN_DESC scd = { 0 };
    D3D11_BUFFER_DESC cbd = { 0 };
    D3D11_VIEWPORT vp = { 0 };
    WNDCLASSW wc = { 0 };
    ID3D11Device *device;
    ID3D11DeviceContext *ctx;
    IDXGISwapChain *swapchain;
    ID3D11Texture2D *backbuffer;
    ID3D11RenderTargetView *rtv;
    ID3D11VertexShader *vs = NULL;
    ID3D11PixelShader *ps = NULL;
    ID3D11Buffer *cb = NULL;
    D3D_FEATURE_LEVEL level;
    create_fn create;
    compile_fn compiler = NULL;
    HMODULE d3d11, d3dcompiler;
    char path[MAX_PATH];
    ULONGLONG start, now;
    unsigned frames = 0;
    HRESULT hr;
    HWND hwnd;
    MSG msg;
    int w, h;

    out = GetStdHandle( STD_OUTPUT_HANDLE );
    put( "d3d11test: start\n" );

    w = GetSystemMetrics( SM_CXSCREEN );
    h = GetSystemMetrics( SM_CYSCREEN );
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW( NULL );
    wc.lpszClassName = L"d3d11test";
    RegisterClassW( &wc );
    hwnd = CreateWindowExW( 0, L"d3d11test", L"d3d11test", WS_POPUP | WS_VISIBLE, 0, 0, w, h, NULL, NULL,
                            wc.hInstance, NULL );
    if (!hwnd) fail( "CreateWindow", GetLastError() );

    if (!(d3d11 = LoadLibraryA( "d3d11.dll" ))) fail( "LoadLibrary d3d11", GetLastError() );
    GetModuleFileNameA( d3d11, path, sizeof(path) );
    put( "d3d11test: d3d11.dll from " ); put( path ); put( "\n" );
    create = (create_fn)(void *)GetProcAddress( d3d11, "D3D11CreateDeviceAndSwapChain" );
    if (!create) fail( "no D3D11CreateDeviceAndSwapChain", 0 );

    scd.BufferCount = 2;
    scd.BufferDesc.Width = w;
    scd.BufferDesc.Height = h;
    scd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scd.BufferDesc.RefreshRate.Numerator = 60;
    scd.BufferDesc.RefreshRate.Denominator = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.OutputWindow = hwnd;
    scd.SampleDesc.Count = 1;
    scd.Windowed = TRUE;
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    hr = create( NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, levels, 1, D3D11_SDK_VERSION, &scd, &swapchain,
                 &device, &level, &ctx );
    if (FAILED(hr)) fail( "D3D11CreateDeviceAndSwapChain", hr );
    put( "d3d11test: device ok, feature level " ); put_x( level ); put( "\n" );

    hr = IDXGISwapChain_GetBuffer( swapchain, 0, &IID_ID3D11Texture2D, (void **)&backbuffer );
    if (FAILED(hr)) fail( "GetBuffer", hr );
    hr = ID3D11Device_CreateRenderTargetView( device, (ID3D11Resource *)backbuffer, NULL, &rtv );
    if (FAILED(hr)) fail( "CreateRenderTargetView", hr );

    if ((d3dcompiler = LoadLibraryA( "d3dcompiler_47.dll" )))
        compiler = (compile_fn)(void *)GetProcAddress( d3dcompiler, "D3DCompile" );
    if (compiler)
    {
        ID3DBlob *vsb = compile( compiler, "vs", "vs_4_0" ), *psb = compile( compiler, "ps", "ps_4_0" );
        if (vsb && psb)
        {
            hr = ID3D11Device_CreateVertexShader( device, ID3D10Blob_GetBufferPointer( vsb ),
                                                  ID3D10Blob_GetBufferSize( vsb ), NULL, &vs );
            if (FAILED(hr)) fail( "CreateVertexShader", hr );
            hr = ID3D11Device_CreatePixelShader( device, ID3D10Blob_GetBufferPointer( psb ),
                                                 ID3D10Blob_GetBufferSize( psb ), NULL, &ps );
            if (FAILED(hr)) fail( "CreatePixelShader", hr );
            cbd.ByteWidth = 16;
            cbd.Usage = D3D11_USAGE_DEFAULT;
            cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            hr = ID3D11Device_CreateBuffer( device, &cbd, NULL, &cb );
            if (FAILED(hr)) fail( "CreateBuffer", hr );
            put( "d3d11test: shaders ok (vs " ); put_u( ID3D10Blob_GetBufferSize( vsb ) ); put( " bytes, ps " );
            put_u( ID3D10Blob_GetBufferSize( psb ) ); put( " bytes)\n" );
        }
    }
    else put( "d3d11test: no D3DCompile, clearing only\n" );

    vp.Width = (float)w;
    vp.Height = (float)h;
    vp.MaxDepth = 1.0f;

    start = GetTickCount64();
    for (;;)
    {
        static const float clear[4] = { 0.05f, 0.08f, 0.25f, 1.0f };
        float consts[4] = { 0 };

        while (PeekMessageW( &msg, NULL, 0, 0, PM_REMOVE )) DispatchMessageW( &msg );
        now = GetTickCount64();
        if (now - start >= 10000) break;

        ID3D11DeviceContext_OMSetRenderTargets( ctx, 1, &rtv, NULL );
        ID3D11DeviceContext_ClearRenderTargetView( ctx, rtv, clear );
        if (vs && ps)
        {
            consts[0] = (float)(now - start) * 0.0015f;
            ID3D11DeviceContext_UpdateSubresource( ctx, (ID3D11Resource *)cb, 0, NULL, consts, 0, 0 );
            ID3D11DeviceContext_RSSetViewports( ctx, 1, &vp );
            ID3D11DeviceContext_IASetPrimitiveTopology( ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
            ID3D11DeviceContext_VSSetShader( ctx, vs, NULL, 0 );
            ID3D11DeviceContext_VSSetConstantBuffers( ctx, 0, 1, &cb );
            ID3D11DeviceContext_PSSetShader( ctx, ps, NULL, 0 );
            ID3D11DeviceContext_Draw( ctx, 3, 0 );
        }
        hr = IDXGISwapChain_Present( swapchain, 1, 0 );
        if (FAILED(hr)) fail( "Present", hr );
        if (!frames++) put( "d3d11test: first frame presented\n" );
    }
    now = GetTickCount64();
    put( "d3d11test: " ); put_u( frames ); put( " frames in " ); put_u( now - start ); put( " ms\n" );

    ID3D11DeviceContext_ClearState( ctx );
    ID3D11RenderTargetView_Release( rtv );
    ID3D11Texture2D_Release( backbuffer );
    IDXGISwapChain_Release( swapchain );
    ID3D11DeviceContext_Release( ctx );
    ID3D11Device_Release( device );
    DestroyWindow( hwnd );
    put( "d3d11test DONE\n" );
    ExitProcess( 0 );
}
