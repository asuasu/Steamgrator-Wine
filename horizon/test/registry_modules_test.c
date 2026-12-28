/* Host test of the modules' part of server/registry.c, run by registry_modules_test.sh in an empty folder */
#define __horizon__
#include "registry.c"
#undef __horizon__

static const char *modules[4];
const char *horizon_module_file( unsigned int i, const char *name, char *buf, size_t size )
{
    if (i >= 4 || !modules[i]) return NULL;
    snprintf( buf, size, "modules/%s/%s", modules[i], name );
    return buf;
}

static void put( const char *path, const char *text )
{
    FILE *f = fopen( path, "w" );
    assert( f );
    fputs( text, f );
    fclose( f );
}

static struct unicode_str *str( const char *s )
{
    static struct unicode_str u[4];
    static WCHAR b[4][256];
    static int n;
    int i;
    n = (n + 1) % 4;
    for (i = 0; s[i]; i++) b[n][i] = s[i];
    u[n].str = b[n];
    u[n].len = i * sizeof(WCHAR);
    return &u[n];
}

static struct key *hk( const char *path )
{
    struct key *key = create_key_recursive( root_key, str( path ), current_time );
    assert( key );
    return key;
}

static unsigned int get( const char *path, const char *name )
{
    int i;
    struct key *key = hk( path );
    struct key_value *v = find_value( key, str( name ), &i );
    return v ? *(unsigned int *)v->data : 0;
}

static void set( const char *path, const char *name, unsigned int v ) { set_value( hk( path ), str( name ), REG_DWORD, &v, 4 ); }

static void show( const char *name )
{
    char line[1024];
    FILE *f = fopen( name, "r" );
    assert( f );
    while (fgets( line, sizeof(line), f )) if (strncmp( line, "#time", 5 ) && line[0] != '\n') fputs( line, stdout );
    fclose( f );
}

/* a checksum of the tree without the times */
static void walk( const char **p, int depth )
{
    data_size_t len = *(data_size_t *)*p, i;
    int values, subkeys;
    printf( "%*s", depth * 2, "" );
    for (i = 0; i < len; i += 2) putchar( (*p)[4 + i] );
    *p += 4 + len;
    len = *(data_size_t *)*p;
    *p += 4 + len;
    values = *(int *)*p;
    subkeys = *(int *)(*p + 4);
    *p += 8 + 4 + sizeof(timeout_t);
    while (values--)
    {
        len = *(data_size_t *)*p;
        putchar( ' ' );
        for (i = 0; i < len; i += 2) putchar( (*p)[4 + i] );
        *p += 4 + len + 4;
        len = *(data_size_t *)*p;
        if (len == 4) printf( "=%x", *(unsigned int *)(*p + 4) );
        *p += 4 + len;
    }
    putchar( '\n' );
    while (subkeys--) walk( p, depth + 1 );
}

int main( int argc, char **argv )
{
    int i;

    for (i = 2; i < argc; i++) modules[i - 2] = argv[i];
    config_dir_fd = server_dir_fd = open( ".", O_RDONLY );
    set_current_time();
    init_user_sid();
    init_directories( load_intl_file() );
    if (!strcmp( argv[1], "make" ))
    {
        mkdir( "modules", 0777 ); mkdir( "modules/a", 0777 ); mkdir( "modules/b", 0777 ); mkdir( "drive_c", 0777 );
        put( "system.reg", "WINE REGISTRY Version 2\n#arch=win64\n[Software\\\\Prefix] 1\n\"own\"=dword:1\n\"both\"=dword:1\n[Software\\\\Leaf] 1\n" );
        put( "user.reg", "WINE REGISTRY Version 2\n#arch=win64\n[Software\\\\U] 1\n\"own\"=dword:1\n" );
        put( "modules/a/system.reg", "WINE REGISTRY Version 2\n[Software\\\\Prefix] 2\n#link\n\"both\"=dword:a\n\"a\"=dword:a\n"
                                     "[Software\\\\Leaf\\\\Deep\\\\er] 2\n\"a\"=dword:a\n[Software\\\\Mod] 2\n\"x\"=dword:a\n\"y\"=dword:a\n[Software\\\\Mod\\\\Empty]\n" );
        put( "modules/b/system.reg", "WINE REGISTRY Version 2\n[Software\\\\Prefix] 3\n\"both\"=dword:b\n\"b\"=dword:b\n" );
        put( "modules/b/user.reg", "WINE REGISTRY Version 2\n[Software\\\\U] 3\n\"own\"=dword:b\n[Software\\\\V] 3\n\"b\"=dword:b\n" );
        return 0;
    }
    init_registry();
    if (!strcmp( argv[1], "check" ))
    {
        /* what a game sees with both on */
        assert( get( "Machine\\Software\\Prefix", "own" ) == 1 && get( "Machine\\Software\\Prefix", "both" ) == 0xa );
        assert( get( "Machine\\Software\\Prefix", "a" ) == 0xa && get( "Machine\\Software\\Prefix", "b" ) == 0xb );
        assert( get( "Machine\\Software\\Leaf\\Deep\\er", "a" ) == 0xa );
        assert( !(hk( "Machine\\Software\\Prefix" )->flags & KEY_SYMLINK) );
    }
    if (!strcmp( argv[1], "write" ))
    {
        set( "Machine\\Software\\Mod", "x", 0xa );          /* same as the module's, but now the game's */
        set( "Machine\\Software\\Prefix", "both", 7 );
        set( "Machine\\Software\\Leaf\\Deep\\new", "n", 7 );  /* under a module's key */
        delete_value( hk( "Machine\\Software\\Prefix" ), str( "a" ) );
    }
    if (!strcmp( argv[1], "serialize" ))
    {
        struct key *key = hk( "Machine\\Software" );
        data_size_t size = serialize_key( key, NULL );
        char *buf = malloc( size );
        const char *p = buf;
        assert( serialize_key( key, buf ) == size );
        walk( &p, 0 );
        assert( p == buf + size );
        return 0;
    }
    if (!strcmp( argv[1], "values" ))
    {
        printf( "%u %u\n", get( "Machine\\Software\\Microsoft\\NET Framework Setup\\NDP\\v4\\Full", "Release" ),
                get( "Machine\\Software\\Wow6432Node\\Microsoft\\NET Framework Setup\\NDP\\v4\\Full", "Release" ) );
        return 0;
    }
    flush_registry();
    show( "system.reg" );
    show( "user.reg" );
    return 0;
}
