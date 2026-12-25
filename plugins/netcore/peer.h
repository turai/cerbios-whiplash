#pragma once
/* The other end of a UDP exchange: IPv4 address, port, and the MAC its frames
 * go to (a router's for a peer on another network). */
typedef struct NET_PEER {
    unsigned char ip[4];
    unsigned short port;
    unsigned char mac[6];
} NET_PEER;
