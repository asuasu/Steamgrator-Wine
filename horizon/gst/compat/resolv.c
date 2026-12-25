/* No DNS resolver on the Horizon port (gst/compat/include/resolv.h): queries fail. */
#include <errno.h>
#include <resolv.h>

int res_init( void ) { return 0; }
int res_query( const char *dname, int klass, int type, unsigned char *answer, int anslen )
{
    (void)dname; (void)klass; (void)type; (void)answer; (void)anslen;
    errno = ENOSYS;
    return -1;
}
int res_search( const char *dname, int klass, int type, unsigned char *answer, int anslen )
{
    return res_query( dname, klass, type, answer, anslen );
}
int dn_expand( const unsigned char *msg, const unsigned char *eom, const unsigned char *src, char *dst, int dstsiz )
{
    (void)msg; (void)eom; (void)src; (void)dst; (void)dstsiz;
    return -1;
}
