/* only the type, so code compiles; the wineserver connection is an hzposix socketpair */
#ifndef WINE_HORIZON_SYS_UN_H
#define WINE_HORIZON_SYS_UN_H
#include <sys/socket.h>
struct sockaddr_un
{
    sa_family_t sun_family;
    char sun_path[108];
};
#endif
