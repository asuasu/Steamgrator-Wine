/* sys/termios.h for Horizon: newlib's <termios.h> includes it but devkitA64 ships none.
 * There are no ttys or serial ports: tcgetattr() always fails with ENOTTY, which is exactly how
 * the wineserver decides "not a serial port / not a terminal". Values are Linux's. */
#ifndef WINE_HORIZON_SYS_TERMIOS_H
#define WINE_HORIZON_SYS_TERMIOS_H
#include <errno.h>

typedef unsigned char cc_t;
typedef unsigned int speed_t;
typedef unsigned int tcflag_t;
#define NCCS 32
struct termios
{
    tcflag_t c_iflag, c_oflag, c_cflag, c_lflag;
    cc_t c_line;
    cc_t c_cc[NCCS];
    speed_t c_ispeed, c_ospeed;
};

#define VTIME 5
#define VMIN  6
#define BRKINT 0000002
#define INPCK  0000020
#define ISTRIP 0000040
#define ICRNL  0000400
#define IXON   0002000
#define CSIZE  0000060
#define CS8    0000060
#define PARENB 0000400
#define ISIG   0000001
#define ICANON 0000002
#define ECHO   0000010
#define ECHONL 0000100
#define IEXTEN 0100000
#define TCSANOW 0
#define TCSADRAIN 1
#define TCSAFLUSH 2

static inline int tcgetattr( int fd, struct termios *t ) { (void)fd; (void)t; errno = ENOTTY; return -1; }
static inline int tcsetattr( int fd, int act, const struct termios *t ) { (void)fd; (void)act; (void)t; errno = ENOTTY; return -1; }
#endif
