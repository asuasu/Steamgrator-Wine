/* First test program: kernel32 only and no CRT, to need as few DLLs as possible. Exits 42.
 *   x86_64-w64-mingw32-clang -O2 -nostdlib -e entry -o hello.exe hello.c -lkernel32 */
#include <windows.h>

void __stdcall entry(void)
{
#ifdef __i386__
    static const char msg[] = "hello from i386 (WoW64) on Horizon\r\n";  /* hello32.exe */
#else
    static const char msg[] = "hello from x86-64 on Horizon\r\n";
#endif
    DWORD n;
    WriteFile( GetStdHandle( STD_OUTPUT_HANDLE ), msg, sizeof(msg) - 1, &n, NULL );
    ExitProcess( 42 );
}
