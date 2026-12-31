/* Host check: cc chain_test.c */
#define _GNU_SOURCE
#define HORIZON_CHAIN_TEST
#include "../src/horizon_chain.c"
#undef NDEBUG
#include <assert.h>
#define G "/steamgrator/library/1236780/common/AKIBA'S TRIP Hellbound & Debriefed/"
int main(void)
{
    assert( !chain_refusal( G "AkibaHD.exe", G "Launcher.exe" ) );
    assert( !chain_refusal( G "Launcher.exe", G "AkibaHD.exe" ) );
    assert( !chain_refusal( G "bin/x64/launcher.exe", "/steamgrator/Library/1236780/common/akiba's trip hellbound & debriefed/Game.EXE" ) );
    assert( chain_refusal( G "AkibaHD.exe", G "UnityCrashHandler64.exe" ) );
    assert( chain_refusal( G "AkibaHD.exe", G "x/CrashReportClient.exe" ) );
    assert( chain_refusal( G "AkibaHD.exe", G "../Other/a.exe" ) );
    assert( chain_refusal( G "AkibaHD.exe", G "a/../../b.exe" ) );
    assert( chain_refusal( G "AkibaHD.exe", G "read.txt" ) );
    assert( chain_refusal( G "AkibaHD.exe", "/steamgrator/library/99/common/B/b.exe" ) );
    assert( chain_refusal( G "AkibaHD.exe", "/steamgrator/prefix/drive_c/windows/explorer.exe" ) );
    assert( chain_refusal( "/steamgrator/wine/wintest.exe", "/steamgrator/wine/hello.exe" ) );
    assert( chain_refusal( G "a.exe", "" ) );
    assert( !strcmp( command_args( "\"Z:\\a b\\AkibaHD.exe\" -s \"x y\"" ), "-s \"x y\"" ) );
    assert( !strcmp( command_args( "AkibaHD.exe  -s" ), "-s" ) );
    assert( !*command_args( "\"Z:\\a b\\c.exe\"" ) && !*command_args( "" ) && !*command_args( "\"open" ) );
    {
        long long t;
        assert( chain_wait_ms( NULL ) == CHAIN_WAIT_MS );
        t = -600000000ll; assert( chain_wait_ms( &t ) == CHAIN_WAIT_MS );  /* 60 s */
        t = 1ll << 60; assert( chain_wait_ms( &t ) == CHAIN_WAIT_MS );     /* a date */
        t = 1; assert( chain_wait_ms( &t ) == CHAIN_WAIT_MS );
        t = -1000000; assert( !chain_wait_ms( &t ) );                      /* 100 ms: looks again by itself */
        t = -CHAIN_WAIT_MS * 10000ll; assert( !chain_wait_ms( &t ) );
    }
    assert( !chain_refusal( G "Launcher.exe", G "Launcher.exe" ) );  /* a game may restart itself */
    horizon_chain_main_failed();
    assert( chain_refusal( G "Launcher.exe", G "LAUNCHER.exe" ) );
    assert( !chain_refusal( G "Launcher.exe", G "AkibaHD.exe" ) );
    chain_asked(); assert( chain_window_drops() );    /* spawned before its window: the game itself */
    chain_asked(); assert( !chain_window_drops() );   /* a launcher already on screen */
    puts( "chain ok" );
    return 0;
}
