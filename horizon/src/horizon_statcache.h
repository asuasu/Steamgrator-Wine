/* Some games look for the same missing DLL many times per frame, and the SD card takes about 1 ms each time.
 * The age limit is for changes made outside this process (FTP, sysmodules). */
#include <pthread.h>
#include <stdint.h>
#include <string.h>

#define STATCACHE_SLOTS  512
#define STATCACHE_PATH   232
#define STATCACHE_AGE_MS 1000

enum statcache_kind { STATCACHE_UNKNOWN, STATCACHE_MISSING, STATCACHE_FOLDER };

struct statcache_slot
{
    uint64_t when;
    uint32_t changes;  /* an answer asked for before a change is not stored after it */
    uint16_t len;
    uint8_t  kind;
    char     path[STATCACHE_PATH];
};
static struct statcache_slot statcache[STATCACHE_SLOTS];
static uint32_t statcache_renames;
static pthread_mutex_t statcache_lock = PTHREAD_MUTEX_INITIALIZER;

/* the card may accept these names in more than one spelling */
static int statcache_plain( const char *path, size_t len )
{
    size_t i;
    if (!len) return 0;
    for (i = 0; i < len; i++)
    {
        if ((unsigned char)path[i] >= 0x80 || path[i] == '~') return 0;
        if ((path[i] == '.' || path[i] == ' ') && (i + 1 == len || path[i + 1] == '/')) return 0;
    }
    return 1;
}

static struct statcache_slot *statcache_slot( uint32_t hash )
{
    return &statcache[(hash ^ (hash >> 16)) % STATCACHE_SLOTS];
}

/* path is canonical. ticket goes to statcache_store */
static enum statcache_kind statcache_find( const char *path, size_t len, uint32_t hash, uint64_t now, uint64_t *ticket )
{
    struct statcache_slot *s = statcache_slot( hash );
    enum statcache_kind kind = STATCACHE_UNKNOWN;

    pthread_mutex_lock( &statcache_lock );
    if (s->kind && s->len == len && now - s->when < STATCACHE_AGE_MS && !memcmp( s->path, path, len )) kind = s->kind;
    *ticket = ((uint64_t)statcache_renames << 32) | s->changes;
    pthread_mutex_unlock( &statcache_lock );
    return kind;
}

/* now: from before the card was asked */
static void statcache_store( const char *path, size_t len, uint32_t hash, uint64_t now, uint64_t ticket,
                             enum statcache_kind kind )
{
    struct statcache_slot *s = statcache_slot( hash );

    if (len > STATCACHE_PATH || !statcache_plain( path, len )) return;
    pthread_mutex_lock( &statcache_lock );
    if (ticket == (((uint64_t)statcache_renames << 32) | s->changes))
    {
        memcpy( s->path, path, len );
        s->len = len;
        s->when = now;
        s->kind = kind;
    }
    pthread_mutex_unlock( &statcache_lock );
}

/* NULL: a rename, which moves everything below it */
static void statcache_changed( const char *path, size_t len, uint32_t hash )
{
    pthread_mutex_lock( &statcache_lock );
    if (path && statcache_plain( path, len ))
    {
        struct statcache_slot *s = statcache_slot( hash );
        s->changes++;
        s->kind = STATCACHE_UNKNOWN;
    }
    else
    {
        statcache_renames++;
        for (size_t i = 0; i < STATCACHE_SLOTS; i++) statcache[i].kind = STATCACHE_UNKNOWN;
    }
    pthread_mutex_unlock( &statcache_lock );
}
