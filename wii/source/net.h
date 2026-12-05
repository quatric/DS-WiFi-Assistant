#ifndef NET_H
#define NET_H
#include <gccore.h>

typedef struct {
    int joined;     /* a DS joined DS-Online */
    int addressed;  /* and got an address by DHCP */
    int online;     /* and reached a server through the Wii */
    u32 last_ms;    /* when it last opened a connection */
} net_status;

extern volatile net_status net_st;
extern mutex_t io_lock;  /* held around every libogc network call */

int net_start(int channel);  /* DS-Online on the air: 0, or below 0 if the chip refused */
void net_stop(void);
#endif
