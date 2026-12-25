/* horizon_audio.c: /dev/dsp and /dev/mixer for Wine's wineoss.drv (oss.c), on the console's audio out.
 *
 * mmdevapi loads wineoss.drv, whose unix side (oss.c, built against horizon/include/sys/soundcard.h)
 * talks OSS 4 to these fds. Each /dev/dsp open is a stream: what it writes is converted to the console's
 * format (48 kHz, stereo, 16-bit) into its own FIFO, and one thread mixes the FIFOs into audout buffers
 * of 10 ms. If audout can't be opened the thread still consumes the FIFOs at 48 kHz (silence), so a
 * game that needs a playback device keeps running.
 *
 * Also the MIDI entries of oss.c's tables (ossmidi.c isn't built: no OSS sequencer): no MIDI devices.
 * Compiled WITHOUT the Wine headers (libnx and Wine both define names like Handle/Mutex). */
#define HZ_OSS_IMPLEMENTATION
#include <errno.h>
#include <malloc.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>
#include "../include/sys/soundcard.h"
#include "horizon_chime.h"

void hz_lazy_dev_query(void);

#define OUT_RATE      48000
#define CHUNK_FRAMES  480                 /* 10 ms per audout buffer */
#define NUM_BUFS      4
#define FIFO_FRAMES   16384               /* per stream, output frames (~340 ms) */
#define DEVICE_MS     100                 /* the buffer a stream sees (GETOSPACE) */
#define MAX_STREAMS   8

#define FD_MIXER      0x7e000000
#define FD_DSP        0x7e000100

struct dsp
{
    int used;
    int fmt, rate, channels, frame_bytes;
    uint32_t step, phase;                 /* source frames per output frame, 16.16 */
    int16_t prev[2], cur[2];
    int16_t fifo[FIFO_FRAMES * 2];
    unsigned int head, count;             /* output frames */
};

static struct dsp dsps[MAX_STREAMS];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int mixer_volume = 100 | (100 << 8);
static int thread_started, audout_ok;
static volatile int stop_mixer;  /* horizon_audio_shutdown: the mixer leaves its loop */
static Thread mix_thread;
static unsigned long chunks, underruns;

static int frame_bytes( int fmt, int channels )
{
    switch (fmt)
    {
    case AFMT_U8: return channels;
    case AFMT_S16_LE: return 2 * channels;
    default: return 4 * channels;  /* S24_LE (in 32 bits), S32_LE, FLOAT */
    }
}

static void set_format( struct dsp *d )
{
    d->frame_bytes = frame_bytes( d->fmt, d->channels );
    d->step = (uint32_t)(((uint64_t)d->rate << 16) / OUT_RATE);
    if (!d->step) d->step = 1;
}

static int16_t sample( const unsigned char *p, int fmt )
{
    switch (fmt)
    {
    case AFMT_U8: return (int16_t)((p[0] - 128) << 8);
    case AFMT_S16_LE: return (int16_t)(p[0] | (p[1] << 8));
    case AFMT_FLOAT:
    {
        float f;
        memcpy( &f, p, 4 );
        if (f > 1.0f) f = 1.0f;
        if (f < -1.0f) f = -1.0f;
        return (int16_t)(f * 32767.0f);
    }
    case AFMT_S24_LE:
    {
        int32_t v;
        memcpy( &v, p, 4 );
        return (int16_t)((v << 8) >> 16);
    }
    default:  /* S32_LE */
    {
        int32_t v;
        memcpy( &v, p, 4 );
        return (int16_t)(v >> 16);
    }
    }
}

/* output frames a stream's FIFO holds, in its own frames */
static unsigned int queued_source_frames( const struct dsp *d )
{
    return (unsigned int)(((uint64_t)d->count * d->rate + OUT_RATE - 1) / OUT_RATE);
}

static unsigned int capacity_source_frames( const struct dsp *d )
{
    return (unsigned int)d->rate * DEVICE_MS / 1000;
}

extern int horizon_remote_lost(void);  /* horizon_remote.c */

static void mix_chunk( int16_t *out )
{
    int32_t acc[CHUNK_FRAMES * 2];
    int i, j, active = 0;

    if (horizon_remote_lost())  /* the game is paused: silence, and its streams stay where they are */
    {
        memset( out, 0, CHUNK_FRAMES * 4 );
        return;
    }
    memset( acc, 0, sizeof(acc) );
    pthread_mutex_lock( &lock );
    for (i = 0; i < MAX_STREAMS; i++)
    {
        struct dsp *d = &dsps[i];
        unsigned int n;

        if (!d->used) continue;
        active++;
        n = d->count < CHUNK_FRAMES ? d->count : CHUNK_FRAMES;
        if (n < CHUNK_FRAMES && n) underruns++;
        for (j = 0; j < (int)n; j++)
        {
            unsigned int k = (d->head + j) % FIFO_FRAMES;
            acc[j * 2] += d->fifo[k * 2];
            acc[j * 2 + 1] += d->fifo[k * 2 + 1];
        }
        d->head = (d->head + n) % FIFO_FRAMES;
        d->count -= n;
    }
    chime_mix( acc, CHUNK_FRAMES );
    pthread_mutex_unlock( &lock );
    for (j = 0; j < CHUNK_FRAMES * 2; j++)
    {
        int32_t v = acc[j];
        out[j] = v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v;
    }
    (void)active;
}

static void mix_main( void *arg )
{
    static AudioOutBuffer bufs[NUM_BUFS];
    static int16_t scratch[CHUNK_FRAMES * 2];
    size_t buf_size = (CHUNK_FRAMES * 4 + 0xfff) & ~0xfff;
    PcmFormat pcm = PcmFormat_Invalid;
    u32 out_rate = 0, out_channels = 0;
    Result rc;
    int i;

    /* libnx opens the default audio out (aud:u's manager on Switch 2) in audoutInitialize */
    rc = audoutInitialize();
    if (R_SUCCEEDED(rc))
    {
        out_rate = audoutGetSampleRate();
        out_channels = audoutGetChannelCount();
        pcm = audoutGetPcmFormat();
        rc = audoutStartAudioOut();
    }
    fprintf( stderr, "horizon audio: audout rc=0x%x (%u Hz, %u ch, format %d)\n", rc, out_rate, out_channels, (int)pcm );
    audout_ok = R_SUCCEEDED(rc) && out_rate == OUT_RATE && out_channels == 2 && pcm == PcmFormat_Int16;
    if (R_SUCCEEDED(rc) && !audout_ok)
        fprintf( stderr, "horizon audio: audout format not 48 kHz stereo 16-bit: mixing to nowhere\n" );
    if (audout_ok)
    {
        for (i = 0; i < NUM_BUFS; i++)
        {
            void *mem = memalign( 0x1000, buf_size );
            if (!mem) { audout_ok = 0; break; }
            memset( mem, 0, buf_size );
            bufs[i].next = NULL;
            bufs[i].buffer = mem;
            bufs[i].buffer_size = buf_size;
            bufs[i].data_size = CHUNK_FRAMES * 4;
            bufs[i].data_offset = 0;
            audoutAppendAudioOutBuffer( &bufs[i] );
        }
    }
    if (!audout_ok) fprintf( stderr, "horizon audio: no audio out: streams are consumed in silence\n" );

    while (!stop_mixer)
    {
        if (audout_ok)
        {
            AudioOutBuffer *released = NULL;
            u32 count = 0;

            rc = audoutWaitPlayFinish( &released, &count, 100000000ULL );
            if (R_FAILED(rc) || !count || !released) continue;
            mix_chunk( released->buffer );
            armDCacheFlush( released->buffer, CHUNK_FRAMES * 4 );
            audoutAppendAudioOutBuffer( released );
        }
        else
        {
            svcSleepThread( 10000000ULL );
            mix_chunk( scratch );
        }
        if (++chunks == 100 || !(chunks % 6000))
        {
            fprintf( stderr, "horizon audio: %lu chunks mixed, %lu underruns\n", chunks, underruns );
        }
    }
}

/* Process exit (nro_main.c release_process_memory). The mixer is a plain libnx thread, outside hzposix's
 * list: nothing paused or ended it, and it kept running the NRO's code after hbloader handed that memory
 * to hbmenu, whose screen then stayed black (boots 115-120; hello32, which plays no sound, came back
 * fine in boot 121). Stop it, then the audio out. */
void horizon_audio_shutdown(void)
{
    Result rc = 0;

    if (!thread_started) return;
    stop_mixer = 1;
    rc = threadWaitForExit( &mix_thread );  /* at most one audoutWaitPlayFinish timeout: 100 ms */
    if (R_SUCCEEDED(rc)) threadClose( &mix_thread );
    if (audout_ok)
    {
        audoutStopAudioOut();
        audoutExit();
        audout_ok = 0;
    }
    thread_started = 0;
    fprintf( stderr, "horizon audio: stopped (mixer thread rc=0x%x) after %lu chunks\n", rc, chunks );
}

static void start_mixer(void)
{
    Result rc;

    if (thread_started) return;
    thread_started = 1;
    rc = threadCreate( &mix_thread, mix_main, NULL, NULL, 0x20000, 0x2b, -2 );
    if (R_SUCCEEDED(rc)) rc = threadStart( &mix_thread );
    fprintf( stderr, "horizon audio: mixer thread rc=0x%x\n", rc );
}

/* The achievement notification's sound (horizon_chime.h). Before Wine starts: */
void horizon_audio_load_chime(void)
{
    static const char path[] = "sdmc:/steamgrator/overlay/achievement.wav";
    const char *err = chime_load( path );

    if (err) fprintf( stderr, "horizon audio: achievement sound: %s: %s\n", path, err );
    else fprintf( stderr, "horizon audio: achievement sound: %u ms, %u ch\n", chime_frames / 48, chime_channels );
}

/* horizon_open, on every file: DXVK opens the sound's file when it shows a notification */
void horizon_audio_file_opened( const char *path )
{
    int start;

    if (!chime || !is_chime_path( path )) return;
    pthread_mutex_lock( &lock );
    start = chime_start();
    pthread_mutex_unlock( &lock );
    if (start) start_mixer();
}

static struct dsp *get_dsp( int fd )
{
    int i = fd - FD_DSP;
    if (i < 0 || i >= MAX_STREAMS || !dsps[i].used) return NULL;
    return &dsps[i];
}

int hz_oss_open( const char *path, int flags, ... )
{
    int i;

    if (!strcmp( path, "/dev/mixer" )) return FD_MIXER;
    if (strcmp( path, "/dev/dsp" ))
    {
        errno = ENOENT;
        return -1;
    }
    if ((flags & 3) != 1)  /* O_WRONLY: no capture */
    {
        errno = ENODEV;
        return -1;
    }
    pthread_mutex_lock( &lock );
    for (i = 0; i < MAX_STREAMS; i++) if (!dsps[i].used) break;
    if (i == MAX_STREAMS)
    {
        pthread_mutex_unlock( &lock );
        errno = EBUSY;
        return -1;
    }
    memset( &dsps[i], 0, sizeof(dsps[i]) );
    dsps[i].used = 1;
    dsps[i].fmt = AFMT_S16_LE;
    dsps[i].rate = OUT_RATE;
    dsps[i].channels = 2;
    set_format( &dsps[i] );
    pthread_mutex_unlock( &lock );
    start_mixer();
    return FD_DSP + i;
}

int hz_oss_close( int fd )
{
    struct dsp *d;

    if (fd == FD_MIXER) return 0;
    pthread_mutex_lock( &lock );
    if ((d = get_dsp( fd ))) d->used = 0;
    pthread_mutex_unlock( &lock );
    if (!d)
    {
        errno = EBADF;
        return -1;
    }
    return 0;
}

ssize_t hz_oss_read( int fd, void *buf, size_t len )
{
    errno = EBADF;
    return -1;
}

ssize_t hz_oss_write( int fd, const void *buf, size_t len )
{
    const unsigned char *p = buf;
    struct dsp *d;
    unsigned int frames, room, i;
    int bytes_per_sample;

    pthread_mutex_lock( &lock );
    if (!(d = get_dsp( fd )))
    {
        pthread_mutex_unlock( &lock );
        errno = EBADF;
        return -1;
    }
    frames = len / d->frame_bytes;
    room = capacity_source_frames( d );
    room = room > queued_source_frames( d ) ? room - queued_source_frames( d ) : 0;
    if (frames > room) frames = room;
    if (!frames && len)
    {
        pthread_mutex_unlock( &lock );
        errno = EAGAIN;
        return -1;
    }
    bytes_per_sample = d->frame_bytes / d->channels;
    for (i = 0; i < frames; i++, p += d->frame_bytes)
    {
        int16_t l = sample( p, d->fmt );
        int16_t r = d->channels > 1 ? sample( p + bytes_per_sample, d->fmt ) : l;

        d->prev[0] = d->cur[0];
        d->prev[1] = d->cur[1];
        d->cur[0] = l;
        d->cur[1] = r;
        while (d->phase < 0x10000)
        {
            int32_t ph = d->phase;
            if (d->count < FIFO_FRAMES)
            {
                unsigned int k = (d->head + d->count) % FIFO_FRAMES;
                d->fifo[k * 2] = (int16_t)(d->prev[0] + (int32_t)(((int64_t)(d->cur[0] - d->prev[0]) * ph) >> 16));
                d->fifo[k * 2 + 1] = (int16_t)(d->prev[1] + (int32_t)(((int64_t)(d->cur[1] - d->prev[1]) * ph) >> 16));
                d->count++;
            }
            d->phase += d->step;
        }
        d->phase -= 0x10000;
    }
    pthread_mutex_unlock( &lock );
    return (ssize_t)frames * d->frame_bytes;
}

static void fill_audioinfo( oss_audioinfo *ai )
{
    int dev = ai->dev;

    memset( ai, 0, sizeof(*ai) );
    ai->dev = dev < 0 ? 0 : dev;
    strcpy( ai->name, "Nintendo Switch 2" );
    strcpy( ai->devnode, "/dev/dsp" );
    ai->caps = PCM_CAP_OUTPUT;
    ai->oformats = AFMT_S16_LE | AFMT_U8 | AFMT_S32_LE | AFMT_S24_LE | AFMT_FLOAT;
    ai->enabled = 1;
    ai->min_rate = OUT_RATE;
    ai->max_rate = OUT_RATE;
    ai->min_channels = 2;
    ai->max_channels = 2;
}

int hz_oss_ioctl( int fd, unsigned long request, ... )
{
    struct dsp *d = NULL;
    va_list ap;
    void *arg;
    int *iarg;

    va_start( ap, request );
    arg = va_arg( ap, void * );
    va_end( ap );
    iarg = arg;

    if (fd != FD_MIXER && !(d = get_dsp( fd )))
    {
        errno = EBADF;
        return -1;
    }
    switch (request)
    {
    case SNDCTL_SYSINFO:
    {
        oss_sysinfo *si = arg;
        memset( si, 0, sizeof(*si) );
        strcpy( si->product, "Horizon audout" );
        strcpy( si->version, "4.2" );
        si->versionnum = 0x040200;
        si->numaudios = 1;
        si->nummixers = 1;
        si->numcards = 1;
        si->numaudioengines = 1;
        return 0;
    }
    case SNDCTL_AUDIOINFO:
    case SNDCTL_ENGINEINFO:
    {
        oss_audioinfo *ai = arg;
        if (request == SNDCTL_AUDIOINFO && ai->dev > 0)
        {
            errno = EINVAL;
            return -1;
        }
        fill_audioinfo( ai );
        return 0;
    }
    case SNDCTL_DSP_SETFMT:
        if (!d) break;
        pthread_mutex_lock( &lock );
        if (*iarg == AFMT_U8 || *iarg == AFMT_S16_LE || *iarg == AFMT_S32_LE || *iarg == AFMT_S24_LE || *iarg == AFMT_FLOAT)
            d->fmt = *iarg;
        *iarg = d->fmt;
        set_format( d );
        pthread_mutex_unlock( &lock );
        return 0;
    case SNDCTL_DSP_SPEED:
        if (!d) break;
        pthread_mutex_lock( &lock );
        if (*iarg >= 4000 && *iarg <= 192000) d->rate = *iarg;
        *iarg = d->rate;
        set_format( d );
        pthread_mutex_unlock( &lock );
        return 0;
    case SNDCTL_DSP_CHANNELS:
        if (!d) break;
        pthread_mutex_lock( &lock );
        if (*iarg >= 1 && *iarg <= 8) d->channels = *iarg;
        *iarg = d->channels;
        set_format( d );
        pthread_mutex_unlock( &lock );
        return 0;
    case SNDCTL_DSP_GETOSPACE:
    {
        audio_buf_info *bi = arg;
        unsigned int cap, queued, frag;
        if (!d) break;
        pthread_mutex_lock( &lock );
        cap = capacity_source_frames( d );
        queued = queued_source_frames( d );
        frag = d->rate / 100;
        bi->fragsize = frag * d->frame_bytes;
        bi->bytes = (queued < cap ? cap - queued : 0) * d->frame_bytes;
        bi->fragstotal = cap / frag;
        bi->fragments = bi->bytes / bi->fragsize;
        pthread_mutex_unlock( &lock );
        return 0;
    }
    case SOUND_MIXER_READ_VOLUME:
    case SOUND_MIXER_READ_PCM:
    case SOUND_MIXER_READ_SYNTH:
    case SOUND_MIXER_READ_CD:
    case SOUND_MIXER_READ_LINE:
    case SOUND_MIXER_READ_MIC:
        *iarg = mixer_volume;
        return 0;
    case SOUND_MIXER_WRITE_VOLUME:
    case SOUND_MIXER_WRITE_PCM:
    case SOUND_MIXER_WRITE_SYNTH:
    case SOUND_MIXER_WRITE_CD:
    case SOUND_MIXER_WRITE_LINE:
    case SOUND_MIXER_WRITE_MIC:
        mixer_volume = *iarg;
        return 0;
    }
    errno = EINVAL;
    return -1;
}

/* ---- MIDI: none (the entries oss.c's tables expect from ossmidi.c) ---- */
#define MODM_GETNUMDEVS 1
#define MIDM_GETNUMDEVS 53
#define DRVM_INIT       100
#define MMSYSERR_BADDEVICEID 2

struct midi_message_params { uint32_t dev_id, msg; uintptr_t user, param_1, param_2; uint32_t *err; int32_t *notify; };
struct midi_message_params32 { uint32_t dev_id, msg, user, param_1, param_2, err, notify; };
struct midi_notify_wait_params { int32_t *quit; int32_t *notify; };
struct midi_notify_wait_params32 { uint32_t quit, notify; };

static uint32_t midi_result( uint32_t msg )
{
    return (msg == MODM_GETNUMDEVS || msg == MIDM_GETNUMDEVS || msg >= DRVM_INIT) ? 0 : MMSYSERR_BADDEVICEID;
}

int oss_midi_release( void *args ) { return 0; }

int oss_midi_out_message( void *args )
{
    struct midi_message_params *p = args;
    if (p->notify) *p->notify = 0;  /* send_notify */
    *p->err = midi_result( p->msg );
    return 0;
}

int oss_midi_in_message( void *args ) { return oss_midi_out_message( args ); }

int oss_midi_notify_wait( void *args )
{
    struct midi_notify_wait_params *p = args;
    if (p->notify) *p->notify = 0;
    *p->quit = 1;
    return 0;
}

int oss_wow64_midi_out_message( void *args )
{
    struct midi_message_params32 *p = args;
    if (p->notify) *(int32_t *)(uintptr_t)p->notify = 0;
    *(uint32_t *)(uintptr_t)p->err = midi_result( p->msg );
    return 0;
}

int oss_wow64_midi_in_message( void *args ) { return oss_wow64_midi_out_message( args ); }

int oss_wow64_midi_notify_wait( void *args )
{
    struct midi_notify_wait_params32 *p = args;
    if (p->notify) *(int32_t *)(uintptr_t)p->notify = 0;
    *(int32_t *)(uintptr_t)p->quit = 1;
    return 0;
}
