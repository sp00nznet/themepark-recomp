/*
 * Multiplayer menu and 4-player lobby (lobby.h).
 *
 * Draws a 320x200 Theme Park-styled menu and lobby directly into the presenter
 * framebuffer (0x00RRGGBB), runs a non-blocking TCP lobby handshake on the
 * window thread (60 Hz tick), and hands the live sockets to net.c via
 * net_adopt_lobby() when the host starts the match.
 */
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <process.h>
#define getpid _getpid
#define MSG_NOSIGNAL 0
typedef int socklen_t;
#else
#include "compat.h"
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <unistd.h>
typedef int SOCKET;
#define INVALID_SOCKET (-1)
#define closesocket close
#endif

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "dos32.h"
#include "present.h"
#include "net.h"
#include "rules.h"
#include "lobby.h"

extern int  net_port, net_resume;
extern char net_join[256];

volatile int lobby_launch_players;
volatile int lobby_start_on_boot;

/* ---- lobby wire protocol --------------------------------------------------- */

#define LOBBY_MAGIC        0x4C4E5054u   /* "TPNL": Theme Park Net Lobby */
#define LOBBY_BEACON_MAGIC 0x424E5054u   /* "TPNB": Theme Park Net Beacon (UDP LAN discovery) */
#define LOBBY_BEACON_PORT  7791

typedef struct {
    uint32_t magic;
    uint16_t port;
    uint8_t  count;
    uint8_t  max_players;
    char     host_name[16];
} lobby_beacon_t;

typedef struct {
    char     ip[32];
    uint16_t port;
    uint8_t  count;
    uint8_t  max_players;
    char     host_name[16];
    DWORD    seen_ms;
} lan_game_t;

enum {
    LPKT_STATE = 1,   /* host -> clients: full 4-slot roster + rules */
    LPKT_READY = 2,   /* client -> host: ready toggle + name */
    LPKT_START = 3,   /* host -> clients: compacted slot, count, game_id, rules, names */
    LPKT_FULL  = 4,   /* host -> client: lobby already has 4 players */
};

typedef struct {
    uint32_t magic;
    char     name[16];
} lobby_hello_t;

typedef struct {
    uint8_t  type;
    uint8_t  slot;
    uint8_t  count;
    uint8_t  flags;        /* LPKT_READY: 0/1; LPKT_STATE: host's own slot */
    uint32_t game_id;
    uint32_t rules;
    char     names[4][16];
    uint8_t  present[4];
    uint8_t  ready[4];
} lobby_pkt_t;

/* ---- lobby state ----------------------------------------------------------- */

enum {
    SCR_CLOSED = 0,
    SCR_MENU,        /* Host / Join / Resume + Name & Port */
    SCR_JOIN_FORM,   /* Host Address + Name + Connect */
    SCR_LOBBY,       /* 4-player lobby room (host or client) */
};

static volatile int screen = SCR_CLOSED;
static int is_host;
static int my_slot;
static int my_ready;
static int sel;               /* keyboard-selected item index */
static int focus_field;       /* editable text field index, or -1 */
static int shift_down;
static double cur_x = 160.0, cur_y = 136.0;
static int prev_buttons;
static int main_menu_visible; /* detected 320x200 original main menu on last frame */
static int main_menu_hover;   /* cursor over F7 MULTIPLAYER on the original main menu */

static char player_name[16] = "PLAYER 1";
static char join_addr[64]   = "127.0.0.1";
static char port_str[8]     = "7790";
static char host_ip[32]     = "";
static char status_msg[96]  = "";
static int  status_err;

/* Lobby roster (slots 0..3; slot 0 is always the host). */
static char    slot_name[4][16];
static uint8_t slot_present[4];
static uint8_t slot_ready[4];
static uint32_t lobby_rules;

/* Sockets (owned by lobby.c until handed off to net_adopt_lobby). */
static SOCKET srv_sock = INVALID_SOCKET;
static SOCKET cli_sock[4] = { INVALID_SOCKET, INVALID_SOCKET, INVALID_SOCKET, INVALID_SOCKET };
static SOCKET udp_sock = INVALID_SOCKET;   /* host: broadcast sender; join form: LAN listener */
static DWORD  beacon_next_ms;
static lan_game_t lan_games[3];
static int    n_lan_games;
static uint8_t rx_buf[4][sizeof(lobby_pkt_t)];
static size_t  rx_len[4];
static int     rx_got_hello[4];   /* host: whether slot i sent lobby_hello_t */
static int     dialing;           /* client: non-blocking connect() in progress */
static DWORD   dial_start_ms;

/* ---- socket helpers -------------------------------------------------------- */

static void net_init_once(void) {
#ifdef _WIN32
    static int done;
    if (!done) { WSADATA w; WSAStartup(MAKEWORD(2, 2), &w); done = 1; }
#endif
}

static void set_nonblock(SOCKET s, int nb) {
#ifdef _WIN32
    u_long mode = nb ? 1 : 0;
    ioctlsocket(s, FIONBIO, &mode);
#else
    int fl = fcntl(s, F_GETFL, 0);
    if (fl >= 0) fcntl(s, F_SETFL, nb ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK));
#endif
}

static void set_nodelay(SOCKET s) {
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (char*)&one, sizeof one);
}

static int send_all_blocking(SOCKET s, const void* p, size_t len) {
    set_nonblock(s, 0);
    const char* c = (const char*)p;
    while (len > 0) {
        int k = send(s, c, (int)len, MSG_NOSIGNAL);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) { set_nonblock(s, 1); return -1; }
        c += k; len -= (size_t)k;
    }
    set_nonblock(s, 1);
    return 0;
}

static void lobby_net_reset(void) {
    if (srv_sock != INVALID_SOCKET) { closesocket(srv_sock); srv_sock = INVALID_SOCKET; }
    if (udp_sock != INVALID_SOCKET) { closesocket(udp_sock); udp_sock = INVALID_SOCKET; }
    for (int i = 0; i < 4; i++) {
        if (cli_sock[i] != INVALID_SOCKET) { closesocket(cli_sock[i]); cli_sock[i] = INVALID_SOCKET; }
        rx_len[i] = 0;
        rx_got_hello[i] = 0;
        slot_present[i] = 0;
        slot_ready[i] = 0;
        slot_name[i][0] = 0;
    }
    n_lan_games = 0;
    beacon_next_ms = 0;
    dialing = 0;
    is_host = 0;
    my_slot = 0;
    my_ready = 0;
}

static void set_status(const char* msg, int is_err) {
    snprintf(status_msg, sizeof status_msg, "%s", msg ? msg : "");
    status_err = is_err;
}

static int last_synced_port = -1;

static void load_prefs(void) {
    static int loaded;
    if (!loaded) {
        loaded = 1;
        present_ini_get("net", "name", "PLAYER 1", player_name, (int)sizeof player_name);
        if (!player_name[0]) snprintf(player_name, sizeof player_name, "PLAYER 1");
        present_ini_get("net", "join", "127.0.0.1", join_addr, (int)sizeof join_addr);
        int p = present_ini_int("net", "port", net_port > 0 ? net_port : 7790);
        if (p < 1 || p > 65535) p = 7790;
        net_port = p;
        snprintf(port_str, sizeof port_str, "%d", net_port);
        last_synced_port = net_port;
    } else if (net_port > 0 && net_port <= 65535 && net_port != last_synced_port) {
        snprintf(port_str, sizeof port_str, "%d", net_port);
        last_synced_port = net_port;
    }
}

static void save_prefs(void) {
    present_ini_set("net", "name", player_name);
    present_ini_set("net", "join", join_addr);
    int p = atoi(port_str);
    if (p >= 1 && p <= 65535) {
        net_port = p;
        last_synced_port = p;
        present_ini_set_int("net", "port", net_port);
    }
}

static int active_player_count(void) {
    int n = 0;
    for (int i = 0; i < 4; i++) if (slot_present[i]) n++;
    return n;
}

/* ---- lobby networking: host ------------------------------------------------ */

static void host_broadcast_state(void) {
    lobby_pkt_t pkt;
    memset(&pkt, 0, sizeof pkt);
    pkt.type = LPKT_STATE;
    pkt.count = (uint8_t)active_player_count();
    pkt.rules = lobby_rules;
    memcpy(pkt.names, slot_name, sizeof pkt.names);
    memcpy(pkt.present, slot_present, sizeof pkt.present);
    memcpy(pkt.ready, slot_ready, sizeof pkt.ready);
    for (int i = 1; i < 4; i++) {
        if (!slot_present[i] || cli_sock[i] == INVALID_SOCKET) continue;
        pkt.slot = (uint8_t)i;
        if (send_all_blocking(cli_sock[i], &pkt, sizeof pkt) != 0) {
            closesocket(cli_sock[i]);
            cli_sock[i] = INVALID_SOCKET;
            slot_present[i] = 0;
            slot_ready[i] = 0;
            slot_name[i][0] = 0;
        }
    }
}

static void detect_lan_ip(char* out, size_t cap) {
    out[0] = 0;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s == INVALID_SOCKET) return;
    struct sockaddr_in dst, local;
    memset(&dst, 0, sizeof dst);
    dst.sin_family = AF_INET;
    dst.sin_port = htons(53);
    inet_pton(AF_INET, "8.8.8.8", &dst.sin_addr);
    socklen_t len = sizeof local;
    if (connect(s, (struct sockaddr*)&dst, sizeof dst) == 0 &&
        getsockname(s, (struct sockaddr*)&local, &len) == 0) {
        char buf[32] = "";
        if (inet_ntop(AF_INET, &local.sin_addr, buf, sizeof buf) &&
            strncmp(buf, "127.", 4) != 0 && strcmp(buf, "0.0.0.0") != 0) {
            snprintf(out, cap, "%s", buf);
        }
    }
    closesocket(s);
}

static void start_lan_beacon(void) {
    if (udp_sock != INVALID_SOCKET) { closesocket(udp_sock); udp_sock = INVALID_SOCKET; }
    SOCKET s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s == INVALID_SOCKET) return;
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, (char*)&one, sizeof one);
    set_nonblock(s, 1);
    udp_sock = s;
    beacon_next_ms = 0;
}

static void send_lan_beacon(void) {
    if (udp_sock == INVALID_SOCKET) return;
    DWORD now = GetTickCount();
    if (beacon_next_ms && now < beacon_next_ms) return;
    beacon_next_ms = now + 500;

    lobby_beacon_t b;
    memset(&b, 0, sizeof b);
    b.magic = LOBBY_BEACON_MAGIC;
    b.port = (uint16_t)net_port;
    b.count = (uint8_t)active_player_count();
    b.max_players = 4;
    snprintf(b.host_name, sizeof b.host_name, "%s", slot_name[0][0] ? slot_name[0] : "HOST");

    struct sockaddr_in dst;
    memset(&dst, 0, sizeof dst);
    dst.sin_family = AF_INET;
    dst.sin_port = htons(LOBBY_BEACON_PORT);
    dst.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    sendto(udp_sock, (const char*)&b, (int)sizeof b, 0, (struct sockaddr*)&dst, sizeof dst);
    /* Also ping loopback so two local instances on one PC discover each other. */
    dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sendto(udp_sock, (const char*)&b, (int)sizeof b, 0, (struct sockaddr*)&dst, sizeof dst);
}

static void start_lan_listen(void) {
    net_init_once();
    if (udp_sock != INVALID_SOCKET) { closesocket(udp_sock); udp_sock = INVALID_SOCKET; }
    n_lan_games = 0;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s == INVALID_SOCKET) return;
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (char*)&one, sizeof one);
#ifdef SO_REUSEPORT
    setsockopt(s, SOL_SOCKET, SO_REUSEPORT, (char*)&one, sizeof one);
#endif
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(LOBBY_BEACON_PORT);
    a.sin_addr.s_addr = INADDR_ANY;
    if (bind(s, (struct sockaddr*)&a, sizeof a) != 0) { closesocket(s); return; }
    set_nonblock(s, 1);
    udp_sock = s;
}

static void poll_lan_discover(void) {
    DWORD now = GetTickCount();
    /* Drop stale entries not heard from in 4 seconds. */
    int w = 0;
    for (int i = 0; i < n_lan_games; i++)
        if (now - lan_games[i].seen_ms < 4000) lan_games[w++] = lan_games[i];
    n_lan_games = w;

    if (udp_sock == INVALID_SOCKET) return;
    for (int lim = 0; lim < 8; lim++) {
        lobby_beacon_t b;
        struct sockaddr_in from;
        socklen_t flen = sizeof from;
        int k = recvfrom(udp_sock, (char*)&b, (int)sizeof b, 0, (struct sockaddr*)&from, &flen);
        if (k != (int)sizeof b || b.magic != LOBBY_BEACON_MAGIC || b.port == 0) break;
        char ip[32] = "";
        if (!inet_ntop(AF_INET, &from.sin_addr, ip, sizeof ip)) continue;
        b.host_name[15] = 0;

        int idx = -1;
        for (int i = 0; i < n_lan_games; i++)
            if (!strcmp(lan_games[i].ip, ip) && lan_games[i].port == b.port) { idx = i; break; }
        if (idx < 0) {
            if (n_lan_games >= 3) continue;
            idx = n_lan_games++;
        }
        snprintf(lan_games[idx].ip, sizeof lan_games[idx].ip, "%s", ip);
        lan_games[idx].port = b.port;
        lan_games[idx].count = b.count;
        lan_games[idx].max_players = b.max_players ? b.max_players : 4;
        snprintf(lan_games[idx].host_name, sizeof lan_games[idx].host_name, "%s", b.host_name[0] ? b.host_name : "HOST");
        lan_games[idx].seen_ms = now;
    }
}

static uint32_t all_rules_mask(void) {
    uint32_t all = 0;
    for (int i = 0; i < rule_count; i++) all |= rule_list[i].bit;
    return all;
}

static int start_hosting(void) {
    net_init_once();
    lobby_net_reset();
    save_prefs();
    detect_lan_ip(host_ip, sizeof host_ip);

    int want = net_port > 0 ? net_port : 7790;
    int port = want;
    for (; port <= want + 9; port++) {
        SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
        if (s == INVALID_SOCKET) continue;
        int one = 1;
#ifdef _WIN32
        setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (char*)&one, sizeof one);
#else
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (char*)&one, sizeof one);
#endif
        struct sockaddr_in a;
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET;
        a.sin_port = htons((uint16_t)port);
        a.sin_addr.s_addr = INADDR_ANY;
        if (!bind(s, (struct sockaddr*)&a, sizeof a) && !listen(s, 4)) {
            srv_sock = s;
            net_port = port;
            snprintf(port_str, sizeof port_str, "%d", net_port);
            last_synced_port = net_port;
            break;
        }
        closesocket(s);
    }
    if (srv_sock == INVALID_SOCKET) {
        set_status("CANNOT LISTEN ON PORT (IN USE)", 1);
        return -1;
    }
    set_nonblock(srv_sock, 1);

    is_host = 1;
    my_slot = 0;
    my_ready = 1;
    /* Default multiplayer lobbies to Modern (all on) unless Classic was chosen. */
    lobby_rules = tp_rules ? tp_rules : (present_ini_int("net", "classic", 0) ? 0u : all_rules_mask());
    slot_present[0] = 1;
    slot_ready[0] = 1;
    snprintf(slot_name[0], sizeof slot_name[0], "%s", player_name[0] ? player_name : "PLAYER 1");
    start_lan_beacon();
    screen = SCR_LOBBY;
    sel = 0;
    focus_field = -1;
    if (net_port != want) {
        char msg[96];
        snprintf(msg, sizeof msg, "PORT %d BUSY - USING %d", want, net_port);
        set_status(msg, 0);
    } else {
        set_status("WAITING FOR PLAYERS (2-4)...", 0);
    }
    return 0;
}

static void host_start_game(void) {
    int n = active_player_count();
    if (!is_host || n < 2) {
        set_status("NEED AT LEAST 2 PLAYERS TO START", 1);
        return;
    }
    /* Compact active slots into contiguous indices 0..n-1. */
    intptr_t adopted[4] = { (intptr_t)INVALID_SOCKET, (intptr_t)INVALID_SOCKET,
                            (intptr_t)INVALID_SOCKET, (intptr_t)INVALID_SOCKET };
    char compact_names[4][16];
    memset(compact_names, 0, sizeof compact_names);
    uint32_t gid = (uint32_t)time(NULL) * 2654435761u ^ (uint32_t)getpid();
    tp_rules = lobby_rules;

    int dst = 0;
    snprintf(compact_names[dst++], 16, "%s", slot_name[0]);
    for (int i = 1; i < 4; i++) {
        if (!slot_present[i] || cli_sock[i] == INVALID_SOCKET) continue;
        adopted[dst] = (intptr_t)cli_sock[i];
        snprintf(compact_names[dst], 16, "%s", slot_name[i]);
        dst++;
    }

    lobby_pkt_t pkt;
    memset(&pkt, 0, sizeof pkt);
    pkt.type = LPKT_START;
    pkt.count = (uint8_t)n;
    pkt.game_id = gid;
    pkt.rules = lobby_rules;
    memcpy(pkt.names, compact_names, sizeof pkt.names);
    for (int i = 0; i < n; i++) pkt.present[i] = 1, pkt.ready[i] = 1;

    for (int i = 1; i < n; i++) {
        SOCKET s = (SOCKET)adopted[i];
        pkt.slot = (uint8_t)i;
        if (send_all_blocking(s, &pkt, sizeof pkt) != 0) {
            set_status("A PLAYER DISCONNECTED WHILE STARTING", 1);
            return;
        }
        set_nonblock(s, 0);
        set_nodelay(s);
    }

    /* Transfer listener and client sockets to net.c; stop LAN beacon. */
    if (udp_sock != INVALID_SOCKET) { closesocket(udp_sock); udp_sock = INVALID_SOCKET; }
    set_nonblock(srv_sock, 0);
    intptr_t ls = (intptr_t)srv_sock;
    srv_sock = INVALID_SOCKET;
    for (int i = 0; i < 4; i++) cli_sock[i] = INVALID_SOCKET;

    net_adopt_lobby(0, n, gid, lobby_rules, ls, adopted, compact_names);
    screen = SCR_CLOSED;
    lobby_launch_players = n;
    dos32_quit = 1;
}

/* ---- lobby networking: client ---------------------------------------------- */

static int start_joining(void) {
    net_init_once();
    lobby_net_reset();
    save_prefs();

    char host[128], pbuf[16];
    const char* port;
    snprintf(host, sizeof host, "%s", join_addr);
    char* colon = strrchr(host, ':');
    if (colon) { *colon = 0; port = colon + 1; }
    else { snprintf(pbuf, sizeof pbuf, "%d", net_port > 0 ? net_port : 7790); port = pbuf; }

    struct addrinfo hint, *res = NULL;
    memset(&hint, 0, sizeof hint);
    hint.ai_family = AF_INET;
    hint.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port, &hint, &res) != 0 || !res) {
        set_status("COULD NOT RESOLVE HOST ADDRESS", 1);
        return -1;
    }

    SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == INVALID_SOCKET) { freeaddrinfo(res); set_status("SOCKET ERROR", 1); return -1; }
    set_nonblock(s, 1);
    int rc = connect(s, res->ai_addr, (int)res->ai_addrlen);
    freeaddrinfo(res);

    if (rc != 0) {
#ifdef _WIN32
        int err = WSAGetLastError();
        if (err != WSAEWOULDBLOCK && err != WSAEINPROGRESS) {
            closesocket(s); set_status("CONNECTION REFUSED", 1); return -1;
        }
#else
        if (errno != EINPROGRESS && errno != EWOULDBLOCK) {
            closesocket(s); set_status("CONNECTION REFUSED", 1); return -1;
        }
#endif
    }

    cli_sock[0] = s;
    is_host = 0;
    dialing = 1;
    dial_start_ms = GetTickCount();
    set_status("CONNECTING TO HOST...", 0);
    return 0;
}

static void client_send_ready(void) {
    if (is_host || dialing || cli_sock[0] == INVALID_SOCKET) return;
    lobby_pkt_t pkt;
    memset(&pkt, 0, sizeof pkt);
    pkt.type = LPKT_READY;
    pkt.slot = (uint8_t)my_slot;
    pkt.flags = (uint8_t)my_ready;
    snprintf(pkt.names[0], 16, "%s", player_name[0] ? player_name : "PLAYER");
    send_all_blocking(cli_sock[0], &pkt, sizeof pkt);
}

/* ---- non-blocking 60 Hz socket poll ---------------------------------------- */

static int sock_readable(SOCKET s) {
    fd_set rf;
    FD_ZERO(&rf);
    FD_SET(s, &rf);
    struct timeval tv = { 0, 0 };
    return select((int)s + 1, &rf, NULL, NULL, &tv) > 0 && FD_ISSET(s, &rf);
}

static void poll_host(void) {
    send_lan_beacon();
    /* 1. Accept any incoming player connections. */
    if (srv_sock != INVALID_SOCKET && sock_readable(srv_sock)) {
        SOCKET s = accept(srv_sock, NULL, NULL);
        if (s != INVALID_SOCKET) {
            int free_slot = -1;
            for (int i = 1; i < 4; i++) if (!slot_present[i] && cli_sock[i] == INVALID_SOCKET) { free_slot = i; break; }
            if (free_slot < 0) {
                lobby_pkt_t full;
                memset(&full, 0, sizeof full);
                full.type = LPKT_FULL;
                send_all_blocking(s, &full, sizeof full);
                closesocket(s);
            } else {
                set_nonblock(s, 1);
                set_nodelay(s);
                cli_sock[free_slot] = s;
                rx_len[free_slot] = 0;
                rx_got_hello[free_slot] = 0;
            }
        }
    }

    /* 2. Read hello or ready packets from connected slots. */
    int changed = 0;
    for (int i = 1; i < 4; i++) {
        SOCKET s = cli_sock[i];
        if (s == INVALID_SOCKET || !sock_readable(s)) continue;
        size_t need = rx_got_hello[i] ? sizeof(lobby_pkt_t) : sizeof(lobby_hello_t);
        int k = recv(s, (char*)rx_buf[i] + rx_len[i], (int)(need - rx_len[i]), 0);
        if (k <= 0) {
            closesocket(s);
            cli_sock[i] = INVALID_SOCKET;
            rx_len[i] = 0;
            rx_got_hello[i] = 0;
            if (slot_present[i]) {
                slot_present[i] = 0;
                slot_ready[i] = 0;
                slot_name[i][0] = 0;
                changed = 1;
            }
            continue;
        }
        rx_len[i] += (size_t)k;
        if (rx_len[i] < need) continue;
        rx_len[i] = 0;

        if (!rx_got_hello[i]) {
            lobby_hello_t h;
            memcpy(&h, rx_buf[i], sizeof h);
            if (h.magic != LOBBY_MAGIC) {
                closesocket(s);
                cli_sock[i] = INVALID_SOCKET;
                continue;
            }
            rx_got_hello[i] = 1;
            slot_present[i] = 1;
            slot_ready[i] = 1;
            h.name[15] = 0;
            if (h.name[0]) snprintf(slot_name[i], 16, "%s", h.name);
            else snprintf(slot_name[i], 16, "PLAYER %d", i + 1);
            changed = 1;
        } else {
            lobby_pkt_t p;
            memcpy(&p, rx_buf[i], sizeof p);
            if (p.type == LPKT_READY) {
                slot_ready[i] = p.flags ? 1 : 0;
                p.names[0][15] = 0;
                if (p.names[0][0]) snprintf(slot_name[i], 16, "%s", p.names[0]);
                changed = 1;
            }
        }
    }

    if (changed) {
        host_broadcast_state();
        int n = active_player_count();
        if (n >= 2) {
            char msg[96];
            snprintf(msg, sizeof msg, "%d PLAYERS IN LOBBY - READY TO START!", n);
            set_status(msg, 0);
        } else {
            set_status("WAITING FOR PLAYERS (2-4 NEEDED)...", 0);
        }
    }
}

static void poll_client(void) {
    SOCKET s = cli_sock[0];
    if (s == INVALID_SOCKET) return;

    if (dialing) {
        fd_set wf, ef;
        FD_ZERO(&wf); FD_ZERO(&ef);
        FD_SET(s, &wf); FD_SET(s, &ef);
        struct timeval tv = { 0, 0 };
        int r = select((int)s + 1, NULL, &wf, &ef, &tv);
        if (r == 0) {
            if (GetTickCount() - dial_start_ms > 8000) {
                lobby_net_reset();
                set_status("TIMED OUT CONNECTING TO HOST", 1);
            }
            return;
        }
        int err = 0;
        socklen_t elen = sizeof err;
        getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&err, &elen);
        if (err != 0 || FD_ISSET(s, &ef)) {
            lobby_net_reset();
            set_status("COULD NOT CONNECT TO HOST", 1);
            return;
        }
        dialing = 0;
        set_nodelay(s);
        lobby_hello_t h;
        memset(&h, 0, sizeof h);
        h.magic = LOBBY_MAGIC;
        snprintf(h.name, sizeof h.name, "%s", player_name[0] ? player_name : "PLAYER");
        if (send_all_blocking(s, &h, sizeof h) != 0) {
            lobby_net_reset();
            set_status("LOST CONNECTION TO HOST", 1);
            return;
        }
        my_ready = 1;
        screen = SCR_LOBBY;
        sel = 0;
        focus_field = -1;
        set_status("CONNECTED! WAITING FOR HOST TO START...", 0);
        return;
    }

    if (!sock_readable(s)) return;
    int k = recv(s, (char*)rx_buf[0] + rx_len[0], (int)(sizeof(lobby_pkt_t) - rx_len[0]), 0);
    if (k <= 0) {
        lobby_net_reset();
        screen = SCR_JOIN_FORM;
        set_status("HOST CLOSED THE LOBBY", 1);
        return;
    }
    rx_len[0] += (size_t)k;
    if (rx_len[0] < sizeof(lobby_pkt_t)) return;
    rx_len[0] = 0;

    lobby_pkt_t p;
    memcpy(&p, rx_buf[0], sizeof p);
    if (p.type == LPKT_FULL) {
        lobby_net_reset();
        screen = SCR_JOIN_FORM;
        set_status("LOBBY IS FULL (4 PLAYERS MAX)", 1);
    } else if (p.type == LPKT_STATE) {
        my_slot = p.slot;
        lobby_rules = p.rules;
        memcpy(slot_name, p.names, sizeof slot_name);
        memcpy(slot_present, p.present, sizeof slot_present);
        memcpy(slot_ready, p.ready, sizeof slot_ready);
        my_ready = slot_ready[my_slot & 3];
    } else if (p.type == LPKT_START) {
        int me = p.slot;
        int n  = p.count;
        if (n < 2 || n > 4 || me < 1 || me >= n) {
            lobby_net_reset();
            screen = SCR_JOIN_FORM;
            set_status("INVALID START PACKET FROM HOST", 1);
            return;
        }
        set_nonblock(s, 0);
        set_nodelay(s);
        intptr_t links[4] = { (intptr_t)s, (intptr_t)INVALID_SOCKET,
                              (intptr_t)INVALID_SOCKET, (intptr_t)INVALID_SOCKET };
        cli_sock[0] = INVALID_SOCKET;   /* ownership transferred to net.c */
        snprintf(net_join, sizeof net_join, "%s", join_addr);
        net_adopt_lobby(me, n, p.game_id, p.rules, (intptr_t)INVALID_SOCKET, links, p.names);
        screen = SCR_CLOSED;
        lobby_launch_players = n;
        dos32_quit = 1;
    }
}

void lobby_tick(void) {
    if (screen == SCR_CLOSED) return;
    if (is_host) poll_host();
    else {
        if (screen == SCR_JOIN_FORM && !dialing) poll_lan_discover();
        poll_client();
    }
}

/* ---- 5x7 pixel bitmap font (ASCII 32..95) ---------------------------------- */

static const uint8_t font5x7[64][7] = {
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, /* ' ' */
    {0x04,0x04,0x04,0x04,0x04,0x00,0x04}, /* '!' */
    {0x0A,0x0A,0x00,0x00,0x00,0x00,0x00}, /* '"' */
    {0x0A,0x1F,0x0A,0x0A,0x1F,0x0A,0x00}, /* '#' */
    {0x04,0x0F,0x14,0x0E,0x05,0x1E,0x04}, /* '$' */
    {0x18,0x19,0x02,0x04,0x08,0x13,0x03}, /* '%' */
    {0x0C,0x12,0x14,0x08,0x15,0x12,0x0D}, /* '&' */
    {0x04,0x04,0x00,0x00,0x00,0x00,0x00}, /* ''' */
    {0x02,0x04,0x08,0x08,0x08,0x04,0x02}, /* '(' */
    {0x08,0x04,0x02,0x02,0x02,0x04,0x08}, /* ')' */
    {0x00,0x0A,0x04,0x1F,0x04,0x0A,0x00}, /* '*' */
    {0x00,0x04,0x04,0x1F,0x04,0x04,0x00}, /* '+' */
    {0x00,0x00,0x00,0x00,0x04,0x04,0x08}, /* ',' */
    {0x00,0x00,0x00,0x1F,0x00,0x00,0x00}, /* '-' */
    {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C}, /* '.' */
    {0x01,0x02,0x02,0x04,0x08,0x08,0x10}, /* '/' */
    {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, /* '0' */
    {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}, /* '1' */
    {0x0E,0x11,0x01,0x06,0x08,0x10,0x1F}, /* '2' */
    {0x1F,0x02,0x04,0x06,0x01,0x11,0x0E}, /* '3' */
    {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, /* '4' */
    {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}, /* '5' */
    {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}, /* '6' */
    {0x1F,0x01,0x02,0x04,0x08,0x08,0x08}, /* '7' */
    {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}, /* '8' */
    {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}, /* '9' */
    {0x00,0x0C,0x0C,0x00,0x0C,0x0C,0x00}, /* ':' */
    {0x00,0x0C,0x0C,0x00,0x0C,0x04,0x08}, /* ';' */
    {0x02,0x04,0x08,0x10,0x08,0x04,0x02}, /* '<' */
    {0x00,0x00,0x1F,0x00,0x1F,0x00,0x00}, /* '=' */
    {0x08,0x04,0x02,0x01,0x02,0x04,0x08}, /* '>' */
    {0x0E,0x11,0x01,0x06,0x04,0x00,0x04}, /* '?' */
    {0x0E,0x11,0x17,0x15,0x17,0x10,0x0E}, /* '@' */
    {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}, /* 'A' */
    {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}, /* 'B' */
    {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}, /* 'C' */
    {0x1C,0x12,0x11,0x11,0x11,0x12,0x1C}, /* 'D' */
    {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}, /* 'E' */
    {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}, /* 'F' */
    {0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}, /* 'G' */
    {0x11,0x11,0x11,0x1F,0x11,0x11,0x11}, /* 'H' */
    {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}, /* 'I' */
    {0x07,0x02,0x02,0x02,0x12,0x12,0x0C}, /* 'J' */
    {0x11,0x12,0x14,0x18,0x14,0x12,0x11}, /* 'K' */
    {0x10,0x10,0x10,0x10,0x10,0x10,0x1F}, /* 'L' */
    {0x11,0x1B,0x15,0x15,0x11,0x11,0x11}, /* 'M' */
    {0x11,0x19,0x15,0x13,0x11,0x11,0x11}, /* 'N' */
    {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}, /* 'O' */
    {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}, /* 'P' */
    {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}, /* 'Q' */
    {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}, /* 'R' */
    {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}, /* 'S' */
    {0x1F,0x04,0x04,0x04,0x04,0x04,0x04}, /* 'T' */
    {0x11,0x11,0x11,0x11,0x11,0x11,0x0E}, /* 'U' */
    {0x11,0x11,0x11,0x11,0x11,0x0A,0x04}, /* 'V' */
    {0x11,0x11,0x11,0x15,0x15,0x1B,0x11}, /* 'W' */
    {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}, /* 'X' */
    {0x11,0x11,0x0A,0x04,0x04,0x04,0x04}, /* 'Y' */
    {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}, /* 'Z' */
    {0x0E,0x08,0x08,0x08,0x08,0x08,0x0E}, /* '[' */
    {0x10,0x08,0x08,0x04,0x02,0x02,0x01}, /* '\' */
    {0x0E,0x02,0x02,0x02,0x02,0x02,0x0E}, /* ']' */
    {0x04,0x0A,0x11,0x00,0x00,0x00,0x00}, /* '^' */
    {0x00,0x00,0x00,0x00,0x00,0x00,0x1F}, /* '_' */
};

/* Theme Park 1994 main-menu palette (0x00RRGGBB), sampled from main-menu.png. */
#define COL_PANEL      0x009BB411u   /* main-menu chartreuse-olive panel */
#define COL_PANEL_HI   0x00ACC424u   /* subtle raised edge */
#define COL_PANEL_LO   0x00799408u   /* subtle recessed edge */
#define COL_PANEL_IN   0x00829D0Au   /* recessed input / open slot fill */
#define COL_PANEL_ACT  0x008CA80Cu   /* button / occupied slot fill */
#define COL_PANEL_HOT  0x00749608u   /* hovered button fill */
#define COL_TEXT_DIM   0x006FA100u   /* normal main-menu text (F1..F6) */
#define COL_TEXT_BTN   0x00385404u   /* crisp dark olive for button labels */
#define COL_TEXT_HOT   0x0024962Au   /* hovered/selected main-menu green */
#define COL_TEXT_DIS   0x00637A08u   /* disabled item / open slot text */
#define COL_WHITE      0x00F8F8F8u   /* banner / header white */
#define COL_BLACK      0x000A1404u   /* logo black */
#define COL_YELLOW     0x00FFF060u   /* host badge / accent */
#define COL_ERR        0x00D82418u   /* error text */
#define COL_SHADOW     0x001E2804u   /* crisp text drop shadow */

/* Clean cursor-free 320x200 snapshot of the real main menu when visible. */
static uint32_t saved_menu_bg[320 * 200];
static int has_menu_bg;

static void put_px(uint32_t* px, int w, int h, int x, int y, uint32_t c) {
    if (x >= 0 && x < w && y >= 0 && y < h) px[y * w + x] = c;
}

static uint32_t blend_rgb(uint32_t a, uint32_t b, int num, int den) {
    int ar = (a >> 16) & 0xFF, ag = (a >> 8) & 0xFF, ab = a & 0xFF;
    int br = (b >> 16) & 0xFF, bg = (b >> 8) & 0xFF, bb = b & 0xFF;
    int r = (ar * (den - num) + br * num) / den;
    int g = (ag * (den - num) + bg * num) / den;
    int bl = (ab * (den - num) + bb * num) / den;
    return (uint32_t)((r << 16) | (g << 8) | bl);
}

static void fill_rect(uint32_t* px, int w, int h, int x, int y, int rw, int rh, uint32_t c) {
    for (int yy = y; yy < y + rh; yy++) {
        if (yy < 0 || yy >= h) continue;
        for (int xx = x; xx < x + rw; xx++)
            if (xx >= 0 && xx < w) px[yy * w + xx] = c;
    }
}

static void frame_rect(uint32_t* px, int w, int h, int x, int y, int rw, int rh, uint32_t tl, uint32_t br) {
    fill_rect(px, w, h, x, y, rw, 1, tl);
    fill_rect(px, w, h, x, y, 1, rh, tl);
    fill_rect(px, w, h, x, y + rh - 1, rw, 1, br);
    fill_rect(px, w, h, x + rw - 1, y, 1, rh, br);
}

static void draw_char(uint32_t* px, int w, int h, int x, int y, char ch, uint32_t c, int scale) {
    int u = (unsigned char)ch;
    if (u >= 'a' && u <= 'z') u -= 32;
    if (u < 32 || u > 95) u = '?';
    const uint8_t* g = font5x7[u - 32];
    for (int r = 0; r < 7; r++)
        for (int b = 0; b < 5; b++)
            if (g[r] & (1 << (4 - b)))
                fill_rect(px, w, h, x + b * scale, y + r * scale, scale, scale, c);
}

/* Exact 5-pixel-tall chunky Bullfrog main-menu glyphs matching F1..F6. */
static const struct { char ch; int gw; uint8_t rows[5]; } tp_menu_glyphs[] = {
    { ' ', 3, { 0x00, 0x00, 0x00, 0x00, 0x00 } },
    { 'A', 5, { 0x0E, 0x1D, 0x1F, 0x1D, 0x1D } },
    { 'B', 5, { 0x1E, 0x1D, 0x1E, 0x1D, 0x1E } },
    { 'C', 5, { 0x0E, 0x1D, 0x1C, 0x1D, 0x0E } },
    { 'D', 5, { 0x1E, 0x1D, 0x1D, 0x1D, 0x1E } },
    { 'E', 5, { 0x1F, 0x1C, 0x1E, 0x1C, 0x1F } },
    { 'F', 5, { 0x1F, 0x1C, 0x1E, 0x1C, 0x1C } },
    { 'G', 5, { 0x0E, 0x1C, 0x1D, 0x1D, 0x0F } },
    { 'H', 5, { 0x1D, 0x1D, 0x1F, 0x1D, 0x1D } },
    { 'I', 5, { 0x1F, 0x0E, 0x0E, 0x0E, 0x1F } },
    { 'J', 5, { 0x07, 0x07, 0x07, 0x1D, 0x0E } },
    { 'K', 5, { 0x1D, 0x1D, 0x1E, 0x1D, 0x1D } },
    { 'L', 5, { 0x1C, 0x1C, 0x1C, 0x1C, 0x1F } },
    { 'M', 7, { 0x71, 0x7B, 0x75, 0x71, 0x71 } },
    { 'N', 5, { 0x1E, 0x1D, 0x1D, 0x1D, 0x1D } },
    { 'O', 5, { 0x0E, 0x1D, 0x1D, 0x1D, 0x0E } },
    { 'P', 5, { 0x1E, 0x1D, 0x1E, 0x1C, 0x1C } },
    { 'Q', 5, { 0x0E, 0x1D, 0x1D, 0x1D, 0x1F } },
    { 'R', 5, { 0x1E, 0x1D, 0x1E, 0x1D, 0x1D } },
    { 'S', 5, { 0x0F, 0x1C, 0x0E, 0x07, 0x1E } },
    { 'T', 5, { 0x1F, 0x0E, 0x0E, 0x0E, 0x0E } },
    { 'U', 5, { 0x1D, 0x1D, 0x1D, 0x1D, 0x0E } },
    { 'V', 5, { 0x1D, 0x1D, 0x1D, 0x0E, 0x04 } },
    { 'W', 7, { 0x71, 0x71, 0x75, 0x7B, 0x71 } },
    { 'X', 5, { 0x1D, 0x0E, 0x0E, 0x0E, 0x1D } },
    { 'Y', 5, { 0x1D, 0x1D, 0x0E, 0x0E, 0x0E } },
    { 'Z', 5, { 0x1F, 0x03, 0x0E, 0x1C, 0x1F } },
    { '0', 5, { 0x0E, 0x1D, 0x1D, 0x1D, 0x0E } },
    { '1', 5, { 0x0E, 0x1E, 0x0E, 0x0E, 0x1F } },
    { '2', 5, { 0x1E, 0x07, 0x0E, 0x1C, 0x1F } },
    { '3', 5, { 0x1E, 0x07, 0x0E, 0x07, 0x1E } },
    { '4', 5, { 0x07, 0x0F, 0x17, 0x1F, 0x07 } },
    { '5', 5, { 0x1F, 0x1C, 0x1E, 0x01, 0x1E } },
    { '6', 5, { 0x0E, 0x1C, 0x1E, 0x1D, 0x0E } },
    { '7', 5, { 0x1F, 0x03, 0x07, 0x0E, 0x0E } },
    { '8', 5, { 0x0E, 0x1D, 0x0E, 0x1D, 0x0E } },
    { '9', 5, { 0x0E, 0x1D, 0x0F, 0x07, 0x1E } },
    { '.', 2, { 0x00, 0x00, 0x00, 0x03, 0x03 } },
    { ',', 2, { 0x00, 0x00, 0x01, 0x03, 0x02 } },
    { ':', 2, { 0x00, 0x03, 0x00, 0x03, 0x00 } },
    { '-', 4, { 0x00, 0x00, 0x0F, 0x00, 0x00 } },
    { '/', 4, { 0x03, 0x03, 0x06, 0x0C, 0x0C } },
    { '(', 3, { 0x03, 0x06, 0x06, 0x06, 0x03 } },
    { ')', 3, { 0x06, 0x03, 0x03, 0x03, 0x06 } },
    { '!', 2, { 0x03, 0x03, 0x03, 0x00, 0x03 } },
    { '?', 4, { 0x0E, 0x03, 0x06, 0x00, 0x06 } },
    { '_', 4, { 0x00, 0x00, 0x00, 0x00, 0x0F } },
    { '+', 4, { 0x00, 0x06, 0x0F, 0x06, 0x00 } },
    { '[', 3, { 0x07, 0x06, 0x06, 0x06, 0x07 } },
    { ']', 3, { 0x07, 0x03, 0x03, 0x03, 0x07 } },
};

static int draw_menu_glyph(uint32_t* px, int w, int h, int x, int y, char ch, uint32_t c, int s) {
    if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 32);
    for (size_t i = 0; i < sizeof(tp_menu_glyphs) / sizeof(tp_menu_glyphs[0]); i++) {
        if (tp_menu_glyphs[i].ch != ch) continue;
        int gw = tp_menu_glyphs[i].gw;
        for (int r = 0; r < 5; r++)
            for (int b = 0; b < gw; b++)
                if (tp_menu_glyphs[i].rows[r] & (1 << (gw - 1 - b)))
                    fill_rect(px, w, h, x + b * s, y + r * s, s, s, c);
        return (gw + 1) * s;
    }
    return 4 * s;
}

static int menu_text_width(const char* str, int s) {
    int tw = 0;
    for (; *str; str++) {
        char ch = *str;
        if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 32);
        int adv = 4;
        for (size_t i = 0; i < sizeof(tp_menu_glyphs) / sizeof(tp_menu_glyphs[0]); i++)
            if (tp_menu_glyphs[i].ch == ch) { adv = tp_menu_glyphs[i].gw + 1; break; }
        tw += adv * s;
    }
    return tw > 0 ? tw - s : 0;
}

static void draw_menu_text(uint32_t* px, int w, int h, int x, int y, const char* str, uint32_t c, int s) {
    for (; *str; str++) x += draw_menu_glyph(px, w, h, x, y, *str, c, s);
}

static void draw_menu_text_shadow(uint32_t* px, int w, int h, int x, int y, const char* str, uint32_t c) {
    draw_menu_text(px, w, h, x + 1, y + 1, str, COL_SHADOW, 1);
    draw_menu_text(px, w, h, x, y, str, c, 1);
}

static void draw_menu_text_center(uint32_t* px, int w, int h, int cx, int y, const char* str, uint32_t c, int shadow) {
    int tw = menu_text_width(str, 1);
    if (shadow) draw_menu_text_shadow(px, w, h, cx - tw / 2, y, str, c);
    else draw_menu_text(px, w, h, cx - tw / 2, y, str, c, 1);
}

/* Iconic 11x13 pixel Theme Park pointing hand cursor. */
static const char* const hand_cursor[13] = {
    "...oo......",
    "..oXXo.....",
    "..oXXo.....",
    "..oXXooo...",
    "..oXXoXXoo.",
    "oooXXoXXoXo",
    "oXoXXXXXXo.",
    "oXXoXXXXXo.",
    ".oXXXXXXXo.",
    ".oXXXXXXXo.",
    "..oXXXXXo..",
    "..oXXXXXo..",
    "...ooooo...",
};

static void draw_cursor(uint32_t* px, int w, int h, int cx, int cy) {
    for (int r = 0; r < 13; r++)
        for (int c = 0; c < 11; c++) {
            char ch = hand_cursor[r][c];
            if (ch == 'o') put_px(px, w, h, cx + c - 3, cy + r, 0x00181008u);
            else if (ch == 'X') put_px(px, w, h, cx + c - 3, cy + r, 0x00E89A58u);
        }
}

/* Theme Park main-menu backdrop: reuses the live captured main-menu frame (grass,
 * flowers, Bullfrog watermark, LIVECASH footer, authentic theme PARK plaque) when
 * available, or draws a matching feathered panel at the exact same coordinates. */
static void draw_backdrop(uint32_t* px, const char* subtitle) {
    if (has_menu_bg) {
        memcpy(px, saved_menu_bg, sizeof saved_menu_bg);
        /* Cleanly clear only the panel interior below the theme PARK logo plaque. */
        fill_rect(px, 320, 200, 59, 54, 206, 106, COL_PANEL);
        for (int y = 54; y < 160; y++) {
            px[y * 320 + 58]  = blend_rgb(px[y * 320 + 58],  COL_PANEL, 1, 2);
            px[y * 320 + 265] = blend_rgb(px[y * 320 + 265], COL_PANEL, 1, 2);
        }
        for (int x = 58; x <= 265; x++)
            px[160 * 320 + x] = blend_rgb(px[160 * 320 + x], COL_PANEL, 1, 2);
    } else {
        static const uint32_t grass[4] = { 0x00859905u, 0x00748904u, 0x00677B03u, 0x0090A608u };
        for (int y = 0; y < 200; y++) {
            for (int x = 0; x < 320; x++) {
                uint32_t h = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u;
                h = (h ^ (h >> 13)) * 1274126177u;
                px[y * 320 + x] = grass[(h >> 16) & 3];
            }
        }
        static const struct { int x, y; uint32_t pet, ctr; } fl[] = {
            { 26, 14, 0x00E02820u, 0x00FFD830u },
            { 14, 42, 0x004850E8u, 0x00FFE040u },
            { 32, 34, 0x009838C8u, 0x00FFE040u },
            { 40, 26, 0x00E87020u, 0x00FFF060u },
        };
        for (int i = 0; i < (int)(sizeof fl / sizeof fl[0]); i++) {
            int fx = fl[i].x, fy = fl[i].y;
            fill_rect(px, 320, 200, fx - 3, fy - 1, 7, 3, fl[i].pet);
            fill_rect(px, 320, 200, fx - 1, fy - 3, 3, 7, fl[i].pet);
            fill_rect(px, 320, 200, fx - 1, fy - 1, 3, 3, fl[i].ctr);
        }

        /* Soft-feathered main-menu rectangle at exact bounds x=57..266, y=15..161. */
        for (int y = 13; y <= 163; y++) {
            for (int x = 55; x <= 268; x++) {
                int dx = (x < 57) ? (57 - x) : (x > 266 ? x - 266 : 0);
                int dy = (y < 15) ? (15 - y) : (y > 161 ? y - 161 : 0);
                int d = dx > dy ? dx : dy;
                if (d == 0) px[y * 320 + x] = COL_PANEL;
                else if (d == 1) px[y * 320 + x] = blend_rgb(px[y * 320 + x], COL_PANEL, 2, 3);
                else px[y * 320 + x] = blend_rgb(px[y * 320 + x], COL_PANEL, 1, 3);
            }
        }

        /* Split black-and-white "theme PARK" logo plaque matching main-menu.png. */
        fill_rect(px, 320, 200, 59, 17, 206, 36, COL_BLACK);
        fill_rect(px, 320, 200, 60, 18, 204, 34, COL_WHITE);
        fill_rect(px, 320, 200, 61, 19, 101, 32, COL_WHITE);
        fill_rect(px, 320, 200, 162, 19, 101, 32, COL_BLACK);
        const char* t1 = "THEME";
        for (int i = 0; t1[i]; i++) {
            draw_char(px, 320, 200, 74 + i * 15, 28, t1[i], COL_BLACK, 2);
            draw_char(px, 320, 200, 75 + i * 15, 28, t1[i], COL_BLACK, 2);
        }
        const char* t2 = "PARK";
        for (int i = 0; t2[i]; i++)
            draw_char(px, 320, 200, 175 + i * 20, 28, t2[i], COL_WHITE, 2);
    }

    /* White shadowed header directly under the logo plaque (same y=56 as copyright). */
    draw_menu_text_center(px, 320, 200, 161, 56, subtitle, COL_WHITE, 1);
}

/* ---- hit-testing helpers --------------------------------------------------- */

typedef struct { int x, y, w, h; } rect_t;

static int in_rect(int x, int y, rect_t r) {
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

static void draw_field(uint32_t* px, rect_t r, const char* label, const char* val, int focused) {
    draw_menu_text(px, 320, 200, r.x, r.y - 7, label, focused ? COL_WHITE : COL_TEXT_DIM, 1);
    fill_rect(px, 320, 200, r.x, r.y, r.w, r.h, COL_PANEL_IN);
    frame_rect(px, 320, 200, r.x, r.y, r.w, r.h,
               focused ? COL_WHITE : COL_PANEL_LO,
               focused ? COL_WHITE : COL_PANEL_HI);
    draw_menu_text(px, 320, 200, r.x + 3, r.y + 3, val, COL_WHITE, 1);
    if (focused && ((GetTickCount() / 400) & 1)) {
        int cx = r.x + 4 + menu_text_width(val, 1);
        if (cx < r.x + r.w - 4) fill_rect(px, 320, 200, cx, r.y + 2, 3, 7, COL_WHITE);
    }
}

static void draw_button(uint32_t* px, rect_t r, const char* label, int hot, int disabled) {
    uint32_t bg = disabled ? COL_PANEL_IN : (hot ? COL_PANEL_HOT : COL_PANEL_ACT);
    uint32_t fg = disabled ? COL_TEXT_DIS : (hot ? COL_WHITE : COL_TEXT_BTN);
    fill_rect(px, 320, 200, r.x, r.y, r.w, r.h, bg);
    frame_rect(px, 320, 200, r.x, r.y, r.w, r.h,
               hot && !disabled ? COL_WHITE : COL_PANEL_HI,
               COL_PANEL_LO);
    draw_menu_text_center(px, 320, 200, r.x + r.w / 2, r.y + (r.h - 5) / 2, label, fg, hot && !disabled);
}

/* ---- layout rects per screen (strictly inside x=58..264, y=55..160) -------- */

static const rect_t r_menu_item[4] = {
    { 76,  69, 172, 9 },    /* F1 HOST NEW GAME */
    { 76,  79, 172, 9 },    /* F2 JOIN GAME */
    { 76,  89, 172, 9 },    /* F3 RESUME HOSTED GAME */
    { 76,  99, 172, 9 },    /* ESC BACK TO GAME */
};
static const rect_t r_menu_name = { 68, 119, 122, 11 };
static const rect_t r_menu_port = { 196, 119, 56, 11 };

static const rect_t r_join_addr = { 66,  74, 114, 11 };
static const rect_t r_join_name = { 186, 74,  70, 11 };
static const rect_t r_join_go   = { 66,  89,  92, 11 };
static const rect_t r_join_back = { 164, 89,  92, 11 };
static const rect_t r_lan_row[3] = {
    { 66, 113, 190, 10 },
    { 66, 124, 190, 10 },
    { 66, 135, 190, 10 },
};

static const rect_t r_lobby_rules = { 66, 116, 190, 11 };
static const rect_t r_lobby_act1  = { 66, 131,  92, 12 };   /* START GAME / READY */
static const rect_t r_lobby_act2  = { 164, 131, 92, 12 };   /* CANCEL / LEAVE */

/* ---- screen rendering ------------------------------------------------------ */

static const char* rules_label(uint32_t bits) {
    if (bits == 0) return "RULES: 1994 CLASSIC";
    uint32_t all = 0;
    for (int i = 0; i < rule_count; i++) all |= rule_list[i].bit;
    if (bits == all) return "RULES: MODERN (ALL ON)";
    return "RULES: CUSTOM (F10)";
}

void lobby_draw(uint32_t* px, int* w, int* h) {
    *w = 320; *h = 200;
    char hdr[48] = "MULTIPLAYER LOBBY";
    if (screen == SCR_JOIN_FORM) {
        snprintf(hdr, sizeof hdr, "JOIN NETWORK GAME");
    } else if (screen == SCR_LOBBY) {
        if (is_host && host_ip[0])
            snprintf(hdr, sizeof hdr, "HOST %s:%d %d/4", host_ip, net_port, active_player_count());
        else if (is_host)
            snprintf(hdr, sizeof hdr, "HOST PORT %d  %d/4", net_port, active_player_count());
        else
            snprintf(hdr, sizeof hdr, "NETWORK LOBBY  %d/4", active_player_count());
    }
    draw_backdrop(px, hdr);
    int mx = (int)cur_x, my = (int)cur_y;

    if (screen == SCR_MENU) {
        int last = net_last_hosted();
        char resume_lbl[32];
        if (last) snprintf(resume_lbl, sizeof resume_lbl, "RESUME %dP GAME", last);
        else snprintf(resume_lbl, sizeof resume_lbl, "RESUME HOSTED");
        const char* keys[4] = { "F1", "F2", "F3", "ESC" };
        const char* labels[4] = {
            "HOST NEW GAME",
            "JOIN GAME",
            resume_lbl,
            "BACK TO GAME",
        };
        int hov = -1;
        for (int i = 0; i < 4; i++) if (in_rect(mx, my, r_menu_item[i])) hov = i;
        for (int i = 0; i < 4; i++) {
            int dis = (i == 2 && !last);
            int hot = !dis && (hov >= 0 ? hov == i : sel == i);
            uint32_t col = dis ? COL_TEXT_DIS : (hot ? COL_WHITE : COL_TEXT_DIM);
            draw_menu_text(px, 320, 200, r_menu_item[i].x,      r_menu_item[i].y + 2, keys[i], col, 1);
            draw_menu_text(px, 320, 200, r_menu_item[i].x + 24, r_menu_item[i].y + 2, labels[i], col, 1);
        }
        draw_field(px, r_menu_name, "YOUR NAME", player_name, focus_field == 0);
        draw_field(px, r_menu_port, "PORT", port_str, focus_field == 1);
        if (!status_msg[0]) {
            draw_menu_text_center(px, 320, 200, 161, 136, "UP TO 4 PLAYERS OVER TCP.", COL_TEXT_DIM, 0);
            draw_menu_text_center(px, 320, 200, 161, 143, "AFTER START: SETUP PARK, BUY LAND", COL_TEXT_DIM, 0);
            draw_menu_text_center(px, 320, 200, 161, 150, "SEE WHO BUILDS THE BEST THEME PARK!", COL_TEXT_DIM, 0);
        }
    } else if (screen == SCR_JOIN_FORM) {
        draw_field(px, r_join_addr, "HOST ADDRESS", join_addr, focus_field == 0);
        draw_field(px, r_join_name, "NAME", player_name, focus_field == 1);
        draw_button(px, r_join_go, dialing ? "DIALING..." : "CONNECT",
                    in_rect(mx, my, r_join_go) || (focus_field < 0 && sel == 0), dialing);
        draw_button(px, r_join_back, "BACK",
                    in_rect(mx, my, r_join_back) || (focus_field < 0 && sel == 1), 0);

        draw_menu_text(px, 320, 200, 66, 105, "LAN LOBBIES (CLICK TO JOIN)", COL_TEXT_DIM, 1);
        if (n_lan_games == 0) {
            fill_rect(px, 320, 200, 66, 113, 190, 32, COL_PANEL_IN);
            frame_rect(px, 320, 200, 66, 113, 190, 32, COL_PANEL_LO, COL_PANEL_HI);
            draw_menu_text_center(px, 320, 200, 161, 127, "SEARCHING LAN...", COL_TEXT_DIS, 0);
        } else {
            for (int i = 0; i < 3; i++) {
                rect_t r = r_lan_row[i];
                if (i < n_lan_games) {
                    int hot = !dialing && in_rect(mx, my, r);
                    fill_rect(px, 320, 200, r.x, r.y, r.w, r.h, hot ? COL_PANEL_HOT : COL_PANEL_ACT);
                    frame_rect(px, 320, 200, r.x, r.y, r.w, r.h, hot ? COL_WHITE : COL_PANEL_HI, COL_PANEL_LO);
                    char line[64];
                    snprintf(line, sizeof line, "%-8.8s %s:%u", lan_games[i].host_name, lan_games[i].ip, lan_games[i].port);
                    line[25] = 0;
                    draw_menu_text(px, 320, 200, r.x + 3, r.y + 3, line, hot ? COL_WHITE : COL_WHITE, 1);
                    char cnt[8];
                    snprintf(cnt, sizeof cnt, "%u/%u", lan_games[i].count, lan_games[i].max_players);
                    draw_menu_text(px, 320, 200, r.x + r.w - 20, r.y + 3, cnt, COL_YELLOW, 1);
                } else {
                    fill_rect(px, 320, 200, r.x, r.y, r.w, r.h, COL_PANEL_IN);
                    frame_rect(px, 320, 200, r.x, r.y, r.w, r.h, COL_PANEL_LO, COL_PANEL_HI);
                }
            }
        }
    } else if (screen == SCR_LOBBY) {
        /* 4 player slots */
        for (int i = 0; i < 4; i++) {
            int y = 68 + i * 11;
            fill_rect(px, 320, 200, 66, y, 190, 10, slot_present[i] ? COL_PANEL_ACT : COL_PANEL_IN);
            frame_rect(px, 320, 200, 66, y, 190, 10, COL_PANEL_LO, COL_PANEL_HI);
            char tag[8];
            snprintf(tag, sizeof tag, "P%d", i + 1);
            draw_menu_text(px, 320, 200, 70, y + 3, tag, slot_present[i] ? COL_YELLOW : COL_TEXT_DIS, 1);
            if (slot_present[i]) {
                char nm[20];
                snprintf(nm, sizeof nm, "%s%s", slot_name[i], i == 0 ? " (HOST)" : "");
                nm[16] = 0;
                draw_menu_text(px, 320, 200, 86, y + 3, nm, COL_WHITE, 1);
                draw_menu_text(px, 320, 200, 222, y + 3, slot_ready[i] ? "READY" : "WAIT",
                               slot_ready[i] ? COL_TEXT_HOT : COL_YELLOW, 1);
            } else {
                draw_menu_text(px, 320, 200, 86, y + 3, "- OPEN SLOT -", COL_TEXT_DIS, 1);
            }
        }

        /* Rules bar (clickable by host to toggle Classic / Modern) */
        draw_button(px, r_lobby_rules, rules_label(lobby_rules),
                    is_host && in_rect(mx, my, r_lobby_rules), !is_host);

        if (is_host) {
            int can_start = active_player_count() >= 2;
            draw_button(px, r_lobby_act1, "START GAME",
                        can_start && (in_rect(mx, my, r_lobby_act1) || sel == 0), !can_start);
            draw_button(px, r_lobby_act2, "CANCEL",
                        in_rect(mx, my, r_lobby_act2) || sel == 1, 0);
        } else {
            draw_button(px, r_lobby_act1, my_ready ? "READY: YES" : "READY: NO",
                        in_rect(mx, my, r_lobby_act1) || sel == 0, 0);
            draw_button(px, r_lobby_act2, "LEAVE",
                        in_rect(mx, my, r_lobby_act2) || sel == 1, 0);
        }
    }

    if (status_msg[0])
        draw_menu_text_center(px, 320, 200, 161, 149, status_msg, status_err ? COL_ERR : COL_WHITE, 1);

    draw_cursor(px, 320, 200, mx, my);
}

/* ---- main-menu overlay ("F7  MULTIPLAYER") --------------------------------- */

static int rgb_bright(uint32_t c) {
    int r = (c >> 16) & 0xFF, g = (c >> 8) & 0xFF, b = c & 0xFF;
    return r + g + b;
}

static int rgb_olive(uint32_t c) {
    int r = (c >> 16) & 0xFF, g = (c >> 8) & 0xFF, b = c & 0xFF;
    return g > r && g > b + 50 && r > 130 && g > 155 && b < 50;
}

static int rgb_menu_ink(uint32_t c) {
    /* Matches Bullfrog F1..F6 text: normal ~(111,161,0) and hovered ~(72,164,46). */
    int r = (c >> 16) & 0xFF, g = (c >> 8) & 0xFF, b = c & 0xFF;
    return r < 130 && g > 130 && (g - r) >= 30 && b < 70;
}

/* Capture a clean 320x200 snapshot of the real main menu framebuffer (skipping
 * pixels under the hand cursor after the first frame so it self-heals cleanly). */
static void capture_menu_bg(const uint32_t* px, int w, int s, int gx, int gy) {
    if (!has_menu_bg) {
        for (int y = 0; y < 200; y++)
            for (int x = 0; x < 320; x++)
                saved_menu_bg[y * 320 + x] = px[(y * s) * w + (x * s)];
        has_menu_bg = 1;
        return;
    }
    for (int y = 0; y < 200; y++) {
        int in_cy = (y >= gy - 6 && y <= gy + 20);
        for (int x = 0; x < 320; x++) {
            if (in_cy && x >= gx - 10 && x <= gx + 18) continue;
            saved_menu_bg[y * 320 + x] = px[(y * s) * w + (x * s)];
        }
    }
}

/* Detect Theme Park's main menu screen visually (320x200 or doubled 640x400/640x480)
 * without relying on guest state words: white/black logo band (y=47), copyright
 * line under the logo (y=58), all six F1..F6 rows present at x=91 with an olive
 * gutter at x=106, and a clear olive strip on the F7 row (y=135) and below (y=144).
 * Rejects submenus (Setup New Park, Load Game, Credits, etc.) that reuse the logo
 * and olive panel, while tolerating mouse cursor occlusion over any single probe. */
static int is_original_main_menu(const uint32_t* px, int w, int h, int* out_scale) {
    int s = (w == 320 && h == 200) ? 1 : (w == 640 && (h == 400 || h == 480)) ? 2 : 0;
    if (!s) return 0;
    int wk = 0, bk = 0, bot = 0, top = 0, copy_w = 0;
    static const int lx[3] = { 70, 100, 130 };
    static const int rx[3] = { 185, 215, 245 };
    static const int px3[3] = { 100, 160, 220 };
    for (int i = 0; i < 3; i++) {
        if (rgb_bright(px[(47 * s) * w + lx[i] * s]) >= 500) wk++;
        if (rgb_bright(px[(47 * s) * w + rx[i] * s]) <= 120) bk++;
        if (rgb_olive(px[(144 * s) * w + px3[i] * s])) bot++;
        if (rgb_olive(px[(74 * s) * w + px3[i] * s])) top++;
    }
    if (wk < 2 || bk < 2 || bot < 2 || top < 2) return 0;
    for (int x = 90; x <= 230; x++)
        if (rgb_bright(px[(58 * s) * w + x * s]) >= 500) copy_w++;
    if (copy_w < 20) return 0;
    /* Verify the six F1..F6 stems (x=91) and the olive gutter (x=106) beside them. */
    static const int fy[6] = { 87, 95, 103, 111, 119, 127 };
    int f_hits = 0, g_hits = 0, f56_hits = 0;
    for (int i = 0; i < 6; i++) {
        if (rgb_menu_ink(px[(fy[i] * s) * w + 91 * s])) {
            f_hits++;
            if (i >= 4) f56_hits++;
        }
        if (rgb_olive(px[(fy[i] * s) * w + 106 * s])) g_hits++;
    }
    if (f_hits < 5 || f56_hits < 1 || g_hits < 5) return 0;
    /* Verify the F7 row itself is blank olive panel before drawing over it. */
    static const int fx7[4] = { 91, 115, 145, 175 };
    int f7_clear = 0;
    for (int i = 0; i < 4; i++)
        if (rgb_olive(px[(135 * s) * w + fx7[i] * s])) f7_clear++;
    if (f7_clear < 3) return 0;
    *out_scale = s;
    return 1;
}

/* Draw chunky main-menu text only onto olive panel pixels so Theme Park's own
 * mouse hand cursor (already composited into px) always stays in front of F7. */
static void draw_menu_text_under_cursor(uint32_t* px, int w, int h, int x, int y, const char* str, uint32_t c, int s) {
    for (; *str; str++) {
        char ch = *str;
        if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 32);
        int adv = 4;
        for (size_t i = 0; i < sizeof(tp_menu_glyphs) / sizeof(tp_menu_glyphs[0]); i++) {
            if (tp_menu_glyphs[i].ch != ch) continue;
            int gw = tp_menu_glyphs[i].gw;
            for (int r = 0; r < 5; r++)
                for (int b = 0; b < gw; b++)
                    if (tp_menu_glyphs[i].rows[r] & (1 << (gw - 1 - b)))
                        for (int dy = 0; dy < s; dy++)
                            for (int dx = 0; dx < s; dx++) {
                                int xx = x + b * s + dx, yy = y + r * s + dy;
                                if (xx >= 0 && xx < w && yy >= 0 && yy < h && rgb_olive(px[yy * w + xx]))
                                    px[yy * w + xx] = c;
                            }
            adv = gw + 1;
            break;
        }
        x += adv * s;
    }
}

void lobby_overlay_main_menu(uint32_t* px, int w, int h) {
    if (net_n) { main_menu_visible = 0; main_menu_hover = 0; return; }
    int s = 1;
    main_menu_visible = is_original_main_menu(px, w, h, &s);
    if (!main_menu_visible) { main_menu_hover = 0; return; }
    /* Theme Park keeps menu mouse coordinates in 640x400 units even in 320x200. */
    int gx = (int)(*(uint16_t*)dos32_mem(0x4AECAC)) / 2;
    int gy = (int)(*(uint16_t*)dos32_mem(0x4AECAE)) / 2;
    capture_menu_bg(px, w, s, gx, gy);
    main_menu_hover = (gx >= 86 && gx <= 232 && gy >= 131 && gy <= 139);
    /* Exact Bullfrog main-menu colors: normal olive-green, hovered white. */
    uint32_t col = main_menu_hover ? COL_WHITE : COL_TEXT_DIM;
    /* Align directly under F1..F6 (key at x=90, label at x=114, 8px below F6 at y=125). */
    draw_menu_text_under_cursor(px, w, h, 90 * s, 133 * s, "F7", col, s);
    draw_menu_text_under_cursor(px, w, h, 114 * s, 133 * s, "MULTIPLAYER", col, s);
}

/* ---- input handling (set-1 scancodes + relative mouse) --------------------- */

static char scancode_to_char(int sc, int shift) {
    static const char lower[58] = {
        0, 0, '1','2','3','4','5','6','7','8','9','0','-','=', 0, 0,
        'q','w','e','r','t','y','u','i','o','p','[',']', 0, 0,
        'a','s','d','f','g','h','j','k','l',';','\'','`', 0, '\\',
        'z','x','c','v','b','n','m',',','.','/', 0, '*', 0, ' '
    };
    static const char upper[58] = {
        0, 0, '!','@','#','$','%','^','&','*','(',')','_','+', 0, 0,
        'Q','W','E','R','T','Y','U','I','O','P','{','}', 0, 0,
        'A','S','D','F','G','H','J','K','L',':','"','~', 0, '|',
        'Z','X','C','V','B','N','M','<','>','?', 0, '*', 0, ' '
    };
    if (sc < 0 || sc >= 58) return 0;
    return shift ? upper[sc] : lower[sc];
}

static void edit_buf(char* buf, size_t cap, int sc, int digits_only) {
    size_t len = strlen(buf);
    if (sc == 0x0E) {   /* Backspace */
        if (len > 0) buf[len - 1] = 0;
        return;
    }
    char ch = scancode_to_char(sc, shift_down);
    if (!ch || len + 1 >= cap) return;
    if (digits_only) {
        if (ch >= '0' && ch <= '9') { buf[len] = ch; buf[len + 1] = 0; }
        return;
    }
    if (isprint((unsigned char)ch)) {
        buf[len] = (char)toupper((unsigned char)ch);
        buf[len + 1] = 0;
    }
}

static void trigger_resume(void) {
    int last = net_last_hosted();
    if (!last) { set_status("NO PREVIOUS HOSTED GAME TO RESUME", 1); return; }
    save_prefs();
    net_host_players = last;
    net_resume = 1;
    screen = SCR_CLOSED;
    lobby_launch_players = last;
    dos32_quit = 1;
}

static void toggle_host_rules(void) {
    if (!is_host) return;
    lobby_rules = lobby_rules ? 0 : all_rules_mask();
    tp_rules = lobby_rules;
    present_ini_set_int("net", "classic", lobby_rules == 0 ? 1 : 0);
    rules_save(present_ini());
    host_broadcast_state();
}

int lobby_active(void) { return screen != SCR_CLOSED; }

void lobby_open(void) {
    if (net_n) return;
    load_prefs();
    lobby_net_reset();
    screen = SCR_MENU;
    sel = 0;
    focus_field = -1;
    set_status("", 0);
}

void lobby_open_host(void) {
    if (net_n) return;
    load_prefs();
    if (start_hosting() != 0) screen = SCR_MENU;
}

void lobby_open_join(void) {
    if (net_n) return;
    load_prefs();
    lobby_net_reset();
    start_lan_listen();
    screen = SCR_JOIN_FORM;
    focus_field = 0;
    sel = 0;
    set_status("", 0);
}

void lobby_close(void) {
    lobby_net_reset();
    screen = SCR_CLOSED;
    set_status("", 0);
}

int lobby_key(int sc, int down) {
    if (sc == 0x2A || sc == 0x36) shift_down = down;

    /* F7 opens the multiplayer menu anytime when not already in a network game. */
    if (screen == SCR_CLOSED) {
        if (down && sc == 0x41 && !net_n) { lobby_open(); return 1; }
        return 0;
    }

    if (!down) return 1;

    if (sc == 0x01) {   /* Esc */
        if (screen == SCR_MENU) lobby_close();
        else { lobby_net_reset(); screen = SCR_MENU; focus_field = -1; sel = 0; set_status("", 0); }
        return 1;
    }

    if (screen == SCR_MENU) {
        if (sc == 0x3B) { start_hosting(); return 1; }                      /* F1 */
        if (sc == 0x3C) { lobby_open_join(); return 1; }                    /* F2 */
        if (sc == 0x3D) { trigger_resume(); return 1; }                     /* F3 */
        if (sc == 0x0F) {                                                   /* Tab */
            focus_field = focus_field < 0 ? 0 : (focus_field == 0 ? 1 : -1);
            return 1;
        }
        if (focus_field == 0) {
            if (sc == 0x1C) { focus_field = -1; save_prefs(); return 1; }
            edit_buf(player_name, sizeof player_name, sc, 0);
            return 1;
        }
        if (focus_field == 1) {
            if (sc == 0x1C) { focus_field = -1; save_prefs(); return 1; }
            edit_buf(port_str, sizeof port_str, sc, 1);
            return 1;
        }
        if (sc == 0xE048 || sc == 0x48) { sel = (sel + 3) % 4; return 1; }  /* Up */
        if (sc == 0xE050 || sc == 0x50) { sel = (sel + 1) % 4; return 1; }  /* Down */
        if (sc == 0x1C) {                                                   /* Enter */
            if (sel == 0) start_hosting();
            else if (sel == 1) lobby_open_join();
            else if (sel == 2) trigger_resume();
            else lobby_close();
            return 1;
        }
        return 1;
    }

    if (screen == SCR_JOIN_FORM) {
        if (sc == 0x0F) { focus_field = (focus_field + 1) % 2; return 1; }  /* Tab */
        if (sc == 0xE048 || sc == 0x48) { focus_field = 0; return 1; }
        if (sc == 0xE050 || sc == 0x50) { focus_field = 1; return 1; }
        if (sc == 0x1C) { if (!dialing) start_joining(); return 1; }        /* Enter */
        if (focus_field == 0) edit_buf(join_addr, sizeof join_addr, sc, 0);
        else if (focus_field == 1) edit_buf(player_name, sizeof player_name, sc, 0);
        return 1;
    }

    if (screen == SCR_LOBBY) {
        if (sc == 0xE04B || sc == 0x4B || sc == 0xE04D || sc == 0x4D || sc == 0x0F) {
            sel ^= 1; return 1;
        }
        if (sc == 0x1C || sc == 0x39) {   /* Enter or Space */
            if (sel == 0) {
                if (is_host) host_start_game();
                else { my_ready = !my_ready; client_send_ready(); }
            } else {
                lobby_net_reset(); screen = SCR_MENU; sel = 0; set_status("", 0);
            }
            return 1;
        }
        return 1;
    }

    return 1;
}

int lobby_mouse_move(double dx, double dy, int buttons) {
    int click = (buttons & 1) && !(prev_buttons & 1);
    prev_buttons = buttons;

    /* Clicking "F7  MULTIPLAYER" directly on the game's original main menu. */
    if (screen == SCR_CLOSED) {
        if (click && main_menu_visible && main_menu_hover && !net_n) {
            lobby_open();
            return 1;
        }
        return 0;
    }

    cur_x += dx; cur_y += dy;
    if (cur_x < 0) cur_x = 0;
    if (cur_x > 319) cur_x = 319;
    if (cur_y < 0) cur_y = 0;
    if (cur_y > 199) cur_y = 199;
    int mx = (int)cur_x, my = (int)cur_y;
    if (!click) return 1;

    if (screen == SCR_MENU) {
        focus_field = -1;
        if (in_rect(mx, my, r_menu_name)) { focus_field = 0; return 1; }
        if (in_rect(mx, my, r_menu_port)) { focus_field = 1; return 1; }
        if (in_rect(mx, my, r_menu_item[0])) { start_hosting(); return 1; }
        if (in_rect(mx, my, r_menu_item[1])) { lobby_open_join(); return 1; }
        if (in_rect(mx, my, r_menu_item[2])) { trigger_resume(); return 1; }
        if (in_rect(mx, my, r_menu_item[3])) { lobby_close(); return 1; }
        return 1;
    }

    if (screen == SCR_JOIN_FORM) {
        if (in_rect(mx, my, r_join_addr)) { focus_field = 0; return 1; }
        if (in_rect(mx, my, r_join_name)) { focus_field = 1; return 1; }
        if (in_rect(mx, my, r_join_go) && !dialing) { start_joining(); return 1; }
        if (in_rect(mx, my, r_join_back)) { lobby_net_reset(); screen = SCR_MENU; focus_field = -1; set_status("", 0); return 1; }
        if (!dialing) {
            for (int i = 0; i < n_lan_games; i++) {
                if (in_rect(mx, my, r_lan_row[i])) {
                    snprintf(join_addr, sizeof join_addr, "%s:%u", lan_games[i].ip, lan_games[i].port);
                    start_joining();
                    return 1;
                }
            }
        }
        return 1;
    }

    if (screen == SCR_LOBBY) {
        if (is_host && in_rect(mx, my, r_lobby_rules)) { toggle_host_rules(); return 1; }
        if (in_rect(mx, my, r_lobby_act1)) {
            if (is_host) host_start_game();
            else { my_ready = !my_ready; client_send_ready(); }
            return 1;
        }
        if (in_rect(mx, my, r_lobby_act2)) {
            lobby_net_reset(); screen = SCR_MENU; sel = 0; set_status("", 0);
            return 1;
        }
        return 1;
    }

    return 1;
}
