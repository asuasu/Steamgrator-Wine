/* sys/soundcard.h for Horizon: the part of the OSS 4 API that Wine's wineoss.drv (oss.c) uses, over an
 * emulated /dev/dsp and /dev/mixer (horizon/src/horizon_audio.c: the console's audio out, with a
 * mixer for several streams). Request numbers are only ours: nothing else sees them.
 *
 * Included by oss.c after <fcntl.h>, <unistd.h> and <sys/ioctl.h>: from here on its open/close/read/
 * write/ioctl go to the emulation, which hands any other path or fd to the real calls. */
#ifndef HORIZON_SYS_SOUNDCARD_H
#define HORIZON_SYS_SOUNDCARD_H

#define OSS_DEVNODE_SIZE 32

typedef struct oss_sysinfo
{
    char product[32];
    char version[32];
    int versionnum;
    char options[128];
    int numaudios;
    int openedaudio[8];
    int numsynths, nummidis, numtimers, nummixers;
    int openedmidi[8];
    int numcards;
    int numaudioengines;
    char license[16];
    char revision_info[256];
    int filler[172];
} oss_sysinfo;

typedef struct oss_audioinfo
{
    int dev;
    char name[64];
    int busy, pid, caps, iformats, oformats, magic;
    char cmd[64];
    int card_number, port_number, mixer_dev, legacy_device, enabled, flags;
    int min_rate, max_rate, min_channels, max_channels;
    int binding, rate_source;
    char handle[32];
    unsigned int nrates, rates[20];
    char song_name[64], label[16];
    int latency;
    char devnode[OSS_DEVNODE_SIZE];
    int next_play_engine, next_rec_engine;
    int filler[184];
} oss_audioinfo;

typedef struct audio_buf_info
{
    int fragments, fragstotal, fragsize, bytes;
} audio_buf_info;

#define AFMT_U8       0x00000008
#define AFMT_S16_LE   0x00000010
#define AFMT_S32_LE   0x00001000
#define AFMT_FLOAT    0x00004000
#define AFMT_S24_LE   0x00008000

#define PCM_CAP_INPUT  0x00010000
#define PCM_CAP_OUTPUT 0x00020000

#define SNDCTL_SYSINFO        0x4f5301
#define SNDCTL_AUDIOINFO      0x4f5302
#define SNDCTL_ENGINEINFO     0x4f5303
#define SNDCTL_DSP_SETFMT     0x4f5310
#define SNDCTL_DSP_SPEED      0x4f5311
#define SNDCTL_DSP_CHANNELS   0x4f5312
#define SNDCTL_DSP_GETOSPACE  0x4f5313
#define SNDCTL_DSP_GETISPACE  0x4f5314

/* mixer channels: read/write a volume, left in the low byte and right in the next (0-100) */
#define SOUND_MIXER_READ_VOLUME   0x4f5320
#define SOUND_MIXER_READ_PCM      0x4f5321
#define SOUND_MIXER_READ_SYNTH    0x4f5322
#define SOUND_MIXER_READ_CD       0x4f5323
#define SOUND_MIXER_READ_LINE     0x4f5324
#define SOUND_MIXER_READ_MIC      0x4f5325
#define SOUND_MIXER_WRITE_VOLUME  0x4f5330
#define SOUND_MIXER_WRITE_PCM     0x4f5331
#define SOUND_MIXER_WRITE_SYNTH   0x4f5332
#define SOUND_MIXER_WRITE_CD      0x4f5333
#define SOUND_MIXER_WRITE_LINE    0x4f5334
#define SOUND_MIXER_WRITE_MIC     0x4f5335

#include <sys/types.h>

int hz_oss_open( const char *path, int flags, ... );
int hz_oss_close( int fd );
ssize_t hz_oss_read( int fd, void *buf, size_t len );
ssize_t hz_oss_write( int fd, const void *buf, size_t len );
int hz_oss_ioctl( int fd, unsigned long request, ... );

#ifndef HZ_OSS_IMPLEMENTATION
#undef open
#undef close
#undef read
#undef write
#undef ioctl
#define open  hz_oss_open
#define close hz_oss_close
#define read  hz_oss_read
#define write hz_oss_write
#define ioctl hz_oss_ioctl
#endif

#endif
