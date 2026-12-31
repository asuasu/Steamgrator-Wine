/* Host check: cc gpufault_test.c */
#define HORIZON_GPUFAULT_TEST
#include "../src/horizon_gpufault.c"
#undef NDEBUG
#include <assert.h>

int main(void)
{
    uint32_t n;
    range_add( 7, 0x100000, 0x10000 );
    map_add( 0x5000, 0x4000, 7, 0x1000 );
    n = 0x100; assert( map_find( 0x6000, &n ) == 0x102000 && n == 0x100 );
    n = 0x9000; assert( map_find( 0x8000, &n ) == 0x104000 && n == 0x1000 );
    n = 4; assert( !map_find( 0x9000, &n ) && !map_find( 0x4fff, &n ) );
    map_remove( 0x6000, 0x1000 );                      /* a hole in the middle */
    n = 4; assert( map_find( 0x5ffc, &n ) == 0x101ffc && !map_find( 0x6000, &n ) );
    n = 4; assert( map_find( 0x7000, &n ) == 0x103000 && nb_maps == 2 );
    range_add( 8, 0x900000, 0x10000 );
    map_add( 0x5000, 0x4000, 8, 0 );                   /* mapped again elsewhere */
    n = 4; assert( map_find( 0x7000, &n ) == 0x902000 && nb_maps == 1 );
    map_add( 0x20000, 0x1000, 99, 0 );
    assert( lost == 1 && nb_maps == 1 );
    range_remove( 7 );
    assert( nb_ranges == 1 && ranges[0].id == 8 );

    {
        uint32_t push[] = { 0x80000000 | 0x123 << 16 | 0x40,
                            1u << 29 | 2 << 16 | 0x2054 >> 2, 0x12, 0x3400,           /* A, B of stage 1 */
                            1u << 29 | 2 << 16 | 0x2054 >> 2, 0x12, 0x3400,           /* the same */
                            3u << 29 | 3 << 16 | 0x100 >> 2, 0x20000805, 1, 2,        /* data like a header */
                            1u << 29 | 2 << 16 | 1 << 13 | 0x2054 >> 2, 0x1, 0x2,     /* compute subchannel */
                            1u << 29 | 5 << 16 | 0x2140 >> 2, 0, 0, 0, 0, 0,          /* stage 5, no address */
                            1u << 29 | 2 << 16 | 0x2154 >> 2, 0x1, 0x80,
                            1u << 29 | 9 << 16 | 0x2014 >> 2, 0x1 };                  /* cut short */
        find_code( push, sizeof(push) / 4 );
        assert( !nb_qmds );
        {
            uint32_t dispatch[] = { 1u << 29 | 1 << 16 | 1 << 13 | 0x2b4 >> 2, 0xaa9c8 };
            find_code( dispatch, 2 );
            assert( nb_qmds == 1 && qmds[0] == 0xaa9c800 );
        }
        assert( nb_code == 2 && code[0] == 0x1200003400 && code[1] == 0x100000080 );
    }
    {
        uint32_t state[] = { 1u << 29 | 2 << 16 | 1 << 13 | 0x790 >> 2, 0x1, 0x2000,
                             1u << 29 | 3 << 16 | 1 << 13 | 0x2e4 >> 2, 0, 0x2b0000, 0xff,
                             1u << 29 | 2 << 16 | 0x790 >> 2, 7, 7,                 /* the 3D class */
                             1u << 29 | 2 << 16 | 1 << 13 | 0x790 >> 2, 9 };        /* cut short */
        find_slm( state, sizeof(state) / 4, 42 );
        assert( slm[0] == 1 && slm[1] == 0x2000 && !slm[2] && slm[3] == 0x2b0000 && slm[4] == 42 );
    }
    puts( "gpufault ok" );
    return 0;
}
