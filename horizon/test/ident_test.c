/* Host check of horizon_path_identity and identity_dev: cc ident_test.c */
#define HORIZON_IDENT_TEST
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "../src/horizon_ident.c"
#define ID(p, c) horizon_path_identity( p, c )

int main(void)
{
    /* dev_t is a signed short: st_dev must stay positive (wineserver: dev % DEVICE_HASH_SIZE) */
    assert( (short)identity_dev( 0xffff0000u ) > 0 && (short)identity_dev( 0x80000000u ) > 0 );
    assert( identity_dev( 0 ) == 1 && identity_dev( 0x80000000u ) == 1 );
    assert( ID( "/steamgrator/wine", NULL ) == ID( "sdmc:/steamgrator/wine/", NULL ) );
    assert( ID( "/steamgrator/wine", NULL ) == ID( "/Steamgrator//./WINE", NULL ) );
    assert( ID( "/steamgrator/wine", NULL ) == ID( "/steamgrator/prefix/../wine", NULL ) );
    assert( ID( "wine", "sdmc:/steamgrator" ) == ID( "/steamgrator/wine", NULL ) );
    assert( ID( "../wine", "/steamgrator/prefix" ) == ID( "/steamgrator/wine", NULL ) );
    assert( ID( "/", NULL ) == ID( "sdmc:", NULL ) );
    assert( ID( "/", NULL ) == ID( "/..", NULL ) );
    assert( ID( "/steamgrator/wine", NULL ) != ID( "/steamgrator/prefix", NULL ) );
    assert( ID( "/steamgrator/prefix/drive_c", NULL ) != ID( "/", NULL ) );
    puts( "ident ok" );
    return 0;
}
