/* The notification's sound (horizon_chime.h) on the PC:
 *   clang -fsanitize=address,undefined -I horizon/src horizon/test/chime_test.c -o build/toast/chime_test.exe
 *   build/toast/chime_test.exe app/romfs/overlay/achievement.wav build/toast */
#include "horizon_chime.h"

static int failed;
#define CHECK(x) do { if (!(x)) { printf( "FAILED line %d: %s\n", __LINE__, #x ); failed++; } } while (0)

static void reset(void) { free( chime ); chime = NULL; chime_frames = chime_pos = chime_channels = 0; }

static const char *load_bytes( const char *dir, const unsigned char *p, size_t n )
{
    char path[512];
    FILE *f;
    snprintf( path, sizeof(path), "%s/t.wav", dir );
    f = fopen( path, "wb" );
    fwrite( p, 1, n, f );
    fclose( f );
    reset();
    return chime_load( path );
}

int main( int argc, char **argv )
{
    static unsigned char file[400000], bad[400000];
    int32_t acc[960];
    unsigned int total = 0, i, n, k;
    long sum = 0;
    FILE *f;

    if (argc < 3) return 64;
    CHECK( chime_load( "none.wav" ) && !chime_start() );
    CHECK( !chime_load( argv[1] ) );
    printf( "%s: %u frames, %u ch\n", argv[1], chime_frames, chime_channels );
    memset( acc, 0, sizeof(acc) );
    chime_mix( acc, 480 );
    for (i = 0; i < 960; i++) CHECK( !acc[i] );      /* silent until started */
    CHECK( chime_start() == 1 && chime_start() == 0 );  /* opened twice: played once */
    while (chime_pos < chime_frames)
    {
        for (i = 0; i < 960; i++) acc[i] = 100;      /* over the game's sound */
        chime_mix( acc, 480 );
        for (i = 0; i < 960; i++) sum += labs( acc[i] - 100 );
        total += 480;
    }
    CHECK( total >= chime_frames && total < chime_frames + 480 && sum > 100000 );
    CHECK( chime_start() == 1 );                      /* the next achievement */

    CHECK( is_chime_path( "/steamgrator/overlay/achievement.wav" ) );
    CHECK( is_chime_path( "sdmc:/wine/dosdevices/z:/steamgrator/overlay/achievement.wav" ) );
    CHECK( !is_chime_path( "/game/achievement.wav" ) && !is_chime_path( "" ) && !is_chime_path( "/steamgrator/overlay/achievement.wav2" ) );

    f = fopen( argv[1], "rb" );
    n = fread( file, 1, sizeof(file), f );
    fclose( f );
    CHECK( load_bytes( argv[2], file, 0 ) && load_bytes( argv[2], file, 11 ) && load_bytes( argv[2], file, 44 ) );
    CHECK( !load_bytes( argv[2], file, 1000 ) && chime_frames == 478 );  /* cut short: what is there */
    memcpy( bad, file, n ); bad[24] = 0x44; bad[25] = 0xac;
    CHECK( load_bytes( argv[2], bad, n ) );            /* 44.1 kHz */
    srand( 1 );
    for (k = 0; k < 300; k++)
    {
        memcpy( bad, file, 2000 );
        for (i = 0; i < 4; i++) bad[rand() % 48] = rand();
        if (!load_bytes( argv[2], bad, 2000 )) { chime_start(); while (chime_pos < chime_frames) chime_mix( acc, 480 ); }
    }
    puts( failed ? "FAILED" : "all passed" );
    return failed != 0;
}
