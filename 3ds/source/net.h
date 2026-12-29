// Fire TV Remote for 3DS - networking: sockets, TLS (mbedTLS) and a small HTTP/1.1 client
#pragma once
#include <3ds.h>
#include <stdbool.h>

bool net_init(void);
void net_exit(void);
u32  net_my_ip(void);                       // this 3DS's address (host order), 0 if offline
const char *ip_str(u32 ip);                 // dotted text (static buffer per call slot)
int  tcp_connect(u32 ip, int port, int ms);   // connected socket or -1

typedef struct {
    int status;                             // HTTP status, 0 = no answer
    int err;                                // 0 ok, otherwise NETERR_*
    bool sent;                              // the request may have reached the TV
    char *body; int len;                    // malloc'd, NUL terminated
} HttpAnswer;

enum { NETERR_OK = 0, NETERR_CONNECT, NETERR_TLS, NETERR_SEND, NETERR_TIMEOUT, NETERR_PROTO };

// One request. tls = HTTPS (the TV's certificate is self-signed, so it is not checked).
// headers: extra header lines, each ending in \r\n. A kept-open TLS connection is reused for the same host.
HttpAnswer http_request(const char *method, u32 ip, int port, bool tls, const char *path,
                        const char *headers, const char *body, int timeout_ms);
void http_free(HttpAnswer *a);
void http_drop_kept(void);                  // close the kept-open TLS connection

// SSDP / DIAL discovery: fills up to max (ip, location URL) pairs, returns count
int ssdp_search(u32 *ips, char (*locs)[160], int max, int wait_ms);
// TCP port probe of the whole /24, returns count of hosts with the port open
int scan_port(int port, u32 *ips, int max);
