/* hello.exe: first x86-64 program for the Wine NRO. kernel32 only, no CRT, so the
 * first boot needs as few DLLs as possible. Writes to the console (wine.log on the SD) and exits 42, which
 * Wine's log shows as the process exit code.
 *   x86_64-w64-mingw32-clang -O2 -nostdlib -e entry -o hello.exe hello.c -lkernel32  (horizon/build.sh hello) */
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
