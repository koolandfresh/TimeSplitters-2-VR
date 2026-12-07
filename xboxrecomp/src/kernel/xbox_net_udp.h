/**
 * The network card's cable: Ethernet frames over UDP.
 *
 * See xbox_net_udp.c for the formats and the switches.
 */
#ifndef XBOX_NET_UDP_H
#define XBOX_NET_UDP_H

#include <stdint.h>

/* The largest frame carried: a full Ethernet frame without its checksum. */
#define XBOX_NET_FRAME_MAX 1514u

/* The port a host listens on when nobody chooses one. */
#define XBOX_NET_DEFAULT_PORT 27610

/* Consoles in one hosted session, the host's own included. */
#define XBOX_NET_MAX_CONSOLES 16

/* Open the socket and start receiving, as the settings say (RECOMP_SYSLINK
 * / syslink and the rest; see xbox_net_udp.c). Returns 1 when the tunnel is
 * up. own_mac is this console's address, so frames that come back to it are
 * not delivered. */
int  xbox_NetUdpStart(const uint8_t own_mac[6]);

/* Close what xbox_NetUdpStart opened, if anything: the socket, its thread,
 * and a host's place as the session's switch (the consoles joined to it are
 * told goodbye). The next xbox_NetUdpStart opens it again as the settings
 * are then -- how a menu changes the session while the title runs. Not to be
 * called beside the other xbox_NetUdp* calls: the card holds its lock. */
void xbox_NetUdpStop(void);

/* The session as a menu shows it. */
typedef struct XboxNetSession {
    int  mode;              /* XboxNetMode, as the settings say now */
    int  open;              /* a link is open */
    int  joined;            /* join: the host has let this console in */
    int  consoles;          /* in the session, this one included; 0 not known */
    long rtt_ms;            /* join: the last round trip to the host; -1 not known */
    const char *refused;    /* join: why the host said no, in words; NULL if it has not */
    int  port;              /* the port bound: what joiners use, for a host */
    char local[64];         /* this machine's address on its network; "" not known */
    char remote[128];       /* join: the host, as set */
    unsigned long sent, received, dropped;
    long idle_ms;           /* since this console's own card last sent a frame: the
                             * title's network code at work (a search, a lobby, a
                             * match); -1 when it never has */
} XboxNetSession;
void xbox_NetSessionStatus(XboxNetSession *out);

/* Whether the title's own network code is at work: this console's card has
 * sent a frame within the last `within_ms` (a search for games, a lobby, a
 * match). Cheap, for a title to ask every frame -- to keep to the game's own
 * rules while others are playing it too. Call it from the thread that sets
 * the session (the title's): the link it reads is closed from there. */
int xbox_NetGameActive(unsigned within_ms);

/* Send one frame now. */
void xbox_NetUdpSend(const uint8_t *frame, uint32_t len);

/* The next received frame that is due (RECOMP_SYSLINK_DELAY_MS holds frames
 * back), copied to out without taking it: its length, or 0 when none is due.
 * xbox_NetUdpPop then takes it -- the card pops only once a receive buffer
 * has accepted the frame, so a full ring delays a frame instead of losing
 * it. */
uint32_t xbox_NetUdpPeek(uint8_t *out, uint32_t cap);
void     xbox_NetUdpPop(void);

/* Counters for the summary line. */
void xbox_NetUdpStats(unsigned long *sent, unsigned long *received,
                      unsigned long *dropped);

/* ---- underneath, for tests ------------------------------------------- */

/* How a link is joined to the others. */
typedef enum XboxNetMode {
    XBOX_NET_OFF = 0,
    XBOX_NET_PAIR,      /* "udp": bare frames to one address, xemu's format   */
    XBOX_NET_HOST,      /* "host": the switch every joined console goes through */
    XBOX_NET_JOIN,      /* "join": one console, through a host               */
    XBOX_NET_NAT        /* "nat": the internet, through a router in the
                         * runtime (xbox_net_nat.c); xbox_NetUdpStart opens
                         * that instead of a link */
} XboxNetMode;

typedef struct XboxNetConfig {
    XboxNetMode mode;
    char  remote[256];      /* PAIR: where frames go; JOIN: the host, host[:port] */
    int   port;             /* HOST: where to listen; PAIR: where to receive (0 any);
                             * JOIN: the host's port when `remote` names none */
    char  code[64];         /* HOST/JOIN: the session's join code, "" for none */
    int   loopback_only;    /* bind 127.0.0.1, so a test asks no firewall anything */
    int   quiet;            /* no log lines */
    long  delay_ms;         /* added to every frame delivered here */
    int   loss_pct;         /* percentage of delivered frames dropped */
} XboxNetConfig;

typedef struct XboxNetLink XboxNetLink;

/* A link of its own: what xbox_NetUdpStart opens once, and what a test
 * opens several of, in one process, to stand in for several consoles. */
XboxNetLink *xbox_net_link_open(const XboxNetConfig *cfg, const uint8_t own_mac[6]);
void         xbox_net_link_close(XboxNetLink *l);
void         xbox_net_link_send(XboxNetLink *l, const uint8_t *frame, uint32_t len);
uint32_t     xbox_net_link_peek(XboxNetLink *l, uint8_t *out, uint32_t cap);
void         xbox_net_link_pop(XboxNetLink *l);
int          xbox_net_link_port(const XboxNetLink *l);       /* the port bound */
int          xbox_net_link_joined(const XboxNetLink *l);     /* JOIN: welcomed */
int          xbox_net_link_consoles(const XboxNetLink *l);   /* in the session */

/* Where the switch sends a frame. `from` is the peer it came from, -1 for the
 * host's own card. Peers are listed by their learned Ethernet address,
 * has_mac[i] 0 for one not learned yet. Sets *to_local when the host's own
 * card takes it, fills `to` with peer indices, and returns how many. */
int xbox_net_route(const uint8_t dest[6], const uint8_t own_mac[6],
                   const uint8_t (*peer_mac)[6], const int *has_mac, int peers,
                   int from, int *to_local, int *to);

#endif /* XBOX_NET_UDP_H */
