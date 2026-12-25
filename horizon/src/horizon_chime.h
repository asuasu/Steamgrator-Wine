/* horizon_chime.h: the sound of the achievement notification, mixed over the game's own by horizon_audio.c.
 *
 * sdmc:/steamgrator/overlay/achievement.wav (16-bit PCM, 48 kHz, mono or stereo, up to 3 s) is read once, before
 * Wine starts; the app writes a default one there and the user may replace it. Our DXVK plays it by opening the
 * file (dxvk_toast.cpp; horizon_open sees the path): no Windows audio stream, and no thread for one, inside the
 * game. No libnx in here: horizon/test/chime_test.c runs it on the PC. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHIME_MAX_FRAMES (48000 * 3)

static int16_t *chime;                    /* interleaved */
static unsigned int chime_channels, chime_frames, chime_pos;  /* pos == frames: silent */

static uint32_t chime_u32( const unsigned char *p )
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

/* NULL: loaded; else why not */
static const char *chime_load( const char *path )
{
    unsigned char b[16];
    unsigned int channels = 0;
    const char *err = "no sound data";
    FILE *f = fopen( path, "rb" );

    if (!f) return "not there";
    if (fread( b, 1, 12, f ) != 12 || memcmp( b, "RIFF", 4 ) || memcmp( b + 8, "WAVE", 4 )) err = "not a WAV file";
    else while (fread( b, 1, 8, f ) == 8)
    {
        uint32_t size = chime_u32( b + 4 );

        if (!memcmp( b, "fmt ", 4 ) && size >= 16)
        {
            if (fread( b, 1, 16, f ) != 16) break;
            channels = b[2] | b[3] << 8;
            if ((b[0] | b[1] << 8) != 1 || chime_u32( b + 4 ) != 48000 || (b[14] | b[15] << 8) != 16 || channels < 1 || channels > 2)
            {
                err = "not 16-bit PCM at 48 kHz";
                break;
            }
            size -= 16;
        }
        else if (!memcmp( b, "data", 4 ))
        {
            unsigned int frames;
            int16_t *data;

            if (!channels) break;
            frames = size / (2 * channels);
            if (frames > CHIME_MAX_FRAMES) frames = CHIME_MAX_FRAMES;
            if (!frames || !(data = malloc( frames * 2 * channels ))) break;
            frames = fread( data, 2 * channels, frames, f );
            if (!frames)
            {
                free( data );
                break;
            }
            chime = data;
            chime_channels = channels;
            chime_frames = chime_pos = frames;
            err = NULL;
            break;
        }
        if (size > 0x1000000 || fseek( f, size + (size & 1), SEEK_CUR )) break;
    }
    fclose( f );
    return err;
}

/* From the start; 0 when there is none, or it is still playing (the file may be opened more than once) */
static int chime_start(void)
{
    if (!chime || chime_pos < chime_frames) return 0;
    chime_pos = 0;
    return 1;
}

static void chime_mix( int32_t *acc, unsigned int frames )
{
    for (; frames && chime_pos < chime_frames; frames--, chime_pos++, acc += 2)
    {
        acc[0] += chime[chime_pos * chime_channels];
        acc[1] += chime[chime_pos * chime_channels + chime_channels - 1];
    }
}

static int is_chime_path( const char *path )
{
    static const char name[] = "/steamgrator/overlay/achievement.wav";
    size_t len = strlen( path );
    return len >= sizeof(name) - 1 && !strcmp( path + len - (sizeof(name) - 1), name );
}
