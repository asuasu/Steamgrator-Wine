/* One copy of Wine's unix side per Windows program, all in this process. build.sh links it HORIZON_INSTANCES
 * times. */
#ifndef HORIZON_PROCESS_H
#define HORIZON_PROCESS_H

#include <stddef.h>

struct horizon_instance
{
    void (*main)( int argc, char *argv[] );
    int  (*register_libs)(void);
    void (*ring)(void);               /* asks its threads to notice that the server ended them */
    int  (*running)(void);            /* threads still alive, but for the first one */
    void (*release_drivers)(void);
    int  (*release_jit)(void);
    void (*release_memory)(void);
    char *data, *data_end, *bss, *bss_end;
};

extern const struct horizon_instance horizon_instance_0, horizon_instance_1, horizon_instance_2;
#define HORIZON_INSTANCES 3

#endif
