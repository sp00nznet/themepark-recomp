#!/usr/bin/env python3
"""Multiplayer lobby check (docs/multiplayer.md): tests src/runtime/lobby.c
directly over TCP loopback without needing game data or MAIN.EXE.

Covers five edge cases:
  1. full_lobby        - 5th player joining a 4-player lobby is rejected cleanly
  2. drop_and_compact  - player leaves before Start; remaining 3 compact to 0..2
  3. host_cancel       - host closes lobby before Start; clients recover cleanly
  4. port_fallback     - busy port bumps to port+1 and accepts joiners there
  5. ready_and_launch  - client toggles Ready, host starts 2P match & exchanges data

SKIPs if pcrecomp headers or a POSIX C compiler are not available.

    python3 tools/lobbycheck.py
"""
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

HARNESS_C = r'''
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "dos32.h"
#include "lobby.h"
#include "net.h"
#include "present.h"
#include "rules.h"

/* Minimal runtime stubs for standalone lobby.c verification. */
int net_me = 0, net_n = 0, net_host_players = 0, net_port = 18790, net_resume = 0;
char net_join[256] = "";
uint32_t tp_rules = 0;
const rule_t rule_list[RULE_MAX] = {
    { 1u, "guards", "Guards chase thugs", "" },
    { 2u, "guests", "Guests get unstuck", "" },
};
const int rule_count = 2;
volatile int dos32_quit = 0;
char state_note[128] = "";
volatile uint32_t state_note_until = 0;
static uint8_t fake_mem[0x500000];
uint8_t* dos32_mem(uint32_t va) { return fake_mem + (va & 0xFFFFFu); }
void dos32_key(int sc, int down) { (void)sc; (void)down; }
void dos32_mouse(int x, int y, int buttons) { (void)x; (void)y; (void)buttons; }
int net_last_hosted(void) { return 0; }
void rules_save(const char* ini) { (void)ini; }
const char* present_ini(void) { return "/tmp/tp_lobbycheck.ini"; }
int present_ini_get(const char* s, const char* k, const char* d, char* o, int n) {
    (void)s;
    if (!strcmp(k, "name") && getenv("TP_NAME")) { snprintf(o, (size_t)n, "%s", getenv("TP_NAME")); return 1; }
    if (!strcmp(k, "join") && getenv("TP_JOIN")) { snprintf(o, (size_t)n, "%s", getenv("TP_JOIN")); return 1; }
    snprintf(o, (size_t)n, "%s", d);
    return 1;
}
int present_ini_int(const char* s, const char* k, int d) { (void)s; (void)k; return d; }
void present_ini_set(const char* s, const char* k, const char* v) { (void)s; (void)k; (void)v; }
void present_ini_set_int(const char* s, const char* k, int v) { (void)s; (void)k; (void)v; }

static int got_adopt, adopt_me, adopt_n;
static uint32_t adopt_gid, adopt_rules;
static intptr_t adopt_links[4];
static char adopt_names[4][16];

static void reset_adopt(void) {
    got_adopt = adopt_me = adopt_n = 0;
    adopt_gid = adopt_rules = 0;
    for (int i = 0; i < 4; i++) adopt_links[i] = -1, adopt_names[i][0] = 0;
}

void net_adopt_lobby(int me, int n, uint32_t gid, uint32_t rules,
                     intptr_t listen_sock, const intptr_t links[4],
                     const char names[4][16]) {
    got_adopt = 1;
    adopt_me = me;
    adopt_n = n;
    adopt_gid = gid;
    adopt_rules = rules;
    memcpy(adopt_links, links, sizeof adopt_links);
    memcpy(adopt_names, names, sizeof adopt_names);
    if (listen_sock >= 0) close((int)listen_sock);
}

static int wait_child(pid_t pid) {
    int st = 0;
    if (waitpid(pid, &st, 0) < 0) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* Fork a client process that connects to 127.0.0.1:port and runs one behavior:
 *   mode 0: stay until LPKT_START, verify live socket exchange
 *   mode 1: disconnect after ~250ms (mid-lobby drop)
 *   mode 2: expect rejection / host close (never gets LPKT_START, lobby stays open on join form)
 *   mode 3: toggle Ready off then on, then wait for LPKT_START & verify live exchange */
static pid_t spawn_client(const char* name, int port, int mode) {
    pid_t pid = fork();
    if (pid != 0) return pid;

    char addr[64];
    snprintf(addr, sizeof addr, "127.0.0.1:%d", port);
    setenv("TP_NAME", name, 1);
    setenv("TP_JOIN", addr, 1);
    reset_adopt();
    lobby_open_join();
    lobby_key(0x1C, 1); /* Enter -> Connect */

    int ticks = (mode == 2) ? 60 : 250;
    for (int t = 0; t < ticks; t++) {
        lobby_tick();
        if (mode == 1 && t == 25) {
            lobby_close();
            _exit(0);
        }
        if (mode == 3 && (t == 20 || t == 30)) {
            lobby_key(0x1C, 1); /* toggle READY */
        }
        if (got_adopt) break;
        usleep(10000);
    }

    if (mode == 2) {
        int ok = !got_adopt && lobby_active();
        lobby_close();
        _exit(ok ? 0 : 1);
    }
    if (!got_adopt) _exit(2);

    char msg[8];
    snprintf(msg, sizeof msg, "P%02d!", adopt_me);
    if (send((int)adopt_links[0], msg, 4, 0) != 4) _exit(3);
    char ack[4] = { 0 };
    if (recv((int)adopt_links[0], ack, 4, 0) != 4 || memcmp(ack, "OKAY", 4) != 0) _exit(4);
    close((int)adopt_links[0]);
    _exit(0);
}

static int verify_host_sockets(void) {
    for (int i = 1; i < adopt_n; i++) {
        char buf[5] = { 0 };
        if (recv((int)adopt_links[i], buf, 4, 0) != 4) return -1;
        if (send((int)adopt_links[i], "OKAY", 4, 0) != 4) return -1;
        close((int)adopt_links[i]);
    }
    return 0;
}

static int test_full_lobby(int port) {
    reset_adopt();
    net_port = port;
    setenv("TP_NAME", "HOST", 1);
    lobby_open_host();
    pid_t c1 = spawn_client("P2", port, 0);
    pid_t c2 = spawn_client("P3", port, 0);
    pid_t c3 = spawn_client("P4", port, 0);
    for (int t = 0; t < 35; t++) { lobby_tick(); usleep(10000); }

    /* 5th player tries to join full lobby -> must be rejected cleanly */
    pid_t c5 = spawn_client("P5", port, 2);
    for (int t = 0; t < 40; t++) { lobby_tick(); usleep(10000); }

    lobby_key(0x1C, 1); /* Host starts 4-player match */
    int ok = got_adopt && adopt_n == 4 && adopt_me == 0 && verify_host_sockets() == 0;
    ok &= (wait_child(c1) == 0 && wait_child(c2) == 0 && wait_child(c3) == 0 && wait_child(c5) == 0);
    return ok ? 0 : 1;
}

static int test_drop_and_compact(int port) {
    reset_adopt();
    net_port = port;
    tp_rules = 0;
    setenv("TP_NAME", "HOST", 1);
    lobby_open_host();
    pid_t c1 = spawn_client("ALICE", port, 0);
    pid_t c2 = spawn_client("BOB",   port, 1); /* drops before Start */
    pid_t c3 = spawn_client("CAROL", port, 0);
    for (int t = 0; t < 60; t++) { lobby_tick(); usleep(10000); }

    lobby_key(0x1C, 1); /* Start with 3 compacted players */
    int ok = got_adopt && adopt_n == 3 && adopt_me == 0 && verify_host_sockets() == 0;
    ok &= (wait_child(c1) == 0 && wait_child(c2) == 0 && wait_child(c3) == 0);
    return ok ? 0 : 1;
}

static int test_host_cancel(int port) {
    reset_adopt();
    net_port = port;
    setenv("TP_NAME", "HOST", 1);
    lobby_open_host();
    pid_t c1 = spawn_client("C1", port, 2);
    pid_t c2 = spawn_client("C2", port, 2);
    for (int t = 0; t < 25; t++) { lobby_tick(); usleep(10000); }

    /* Host cancels lobby before Start */
    lobby_key(0x01, 1); /* Esc -> back to menu */
    lobby_close();
    int ok = !got_adopt && wait_child(c1) == 0 && wait_child(c2) == 0;
    return ok ? 0 : 1;
}

static int test_port_fallback(int port) {
    reset_adopt();
    /* Occupy `port` first so lobby must fall back to port + 1. */
    int hog = socket(AF_INET, SOCK_STREAM, 0);
    if (hog < 0) return 1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = INADDR_ANY;
    if (bind(hog, (struct sockaddr*)&a, sizeof a) != 0 || listen(hog, 1) != 0) {
        close(hog);
        return 1;
    }

    net_port = port;
    setenv("TP_NAME", "HOST", 1);
    lobby_open_host();
    int bumped = (net_port == port + 1);
    pid_t c1 = spawn_client("P2", net_port, 0);
    for (int t = 0; t < 40; t++) { lobby_tick(); usleep(10000); }
    lobby_key(0x1C, 1);
    int ok = bumped && got_adopt && adopt_n == 2 && verify_host_sockets() == 0 && wait_child(c1) == 0;
    close(hog);
    return ok ? 0 : 1;
}

static int test_ready_and_launch(int port) {
    reset_adopt();
    net_port = port;
    setenv("TP_NAME", "HOST", 1);
    lobby_open_host();
    pid_t c1 = spawn_client("P2", port, 3);
    for (int t = 0; t < 50; t++) { lobby_tick(); usleep(10000); }
    lobby_key(0x1C, 1);
    int ok = got_adopt && adopt_n == 2 && verify_host_sockets() == 0 && wait_child(c1) == 0;
    return ok ? 0 : 1;
}

static int test_lan_discovery(int port) {
    reset_adopt();
    net_port = port;
    setenv("TP_NAME", "LANHOST", 1);
    lobby_open_host();

    pid_t pid = fork();
    if (pid == 0) {
        /* Client does NOT know the host's IP or port: listens for UDP LAN beacon
         * and clicks the first discovered LAN lobby row (x=100, y=114). */
        setenv("TP_NAME", "LANJOIN", 1);
        setenv("TP_JOIN", "0.0.0.0:1", 1);
        reset_adopt();
        lobby_open_join();
        for (int t = 0; t < 200; t++) {
            lobby_tick();
            if (t == 75) {
                /* Move cursor from default (160, 136) to (100, 118) and click row 0. */
                lobby_mouse_move(100 - 160, 118 - 136, 0);
                lobby_mouse_move(0, 0, 1);
                lobby_mouse_move(0, 0, 0);
            }
            if (got_adopt) break;
            usleep(10000);
        }
        if (!got_adopt) _exit(2);
        char msg[8] = "LAN!";
        if (send((int)adopt_links[0], msg, 4, 0) != 4) _exit(3);
        char ack[4] = { 0 };
        if (recv((int)adopt_links[0], ack, 4, 0) != 4 || memcmp(ack, "OKAY", 4) != 0) _exit(4);
        close((int)adopt_links[0]);
        _exit(0);
    }

    for (int t = 0; t < 120; t++) { lobby_tick(); usleep(10000); }
    lobby_key(0x1C, 1); /* Host starts 2-player match */
    int ok = got_adopt && adopt_n == 2 && verify_host_sockets() == 0 && wait_child(pid) == 0;
    return ok ? 0 : 1;
}

int main(void) {
    struct { const char* name; int (*fn)(int); int port; } cases[] = {
        { "full_lobby",       test_full_lobby,       18790 },
        { "drop_and_compact", test_drop_and_compact, 18800 },
        { "host_cancel",      test_host_cancel,      18810 },
        { "port_fallback",    test_port_fallback,    18820 },
        { "ready_and_launch", test_ready_and_launch, 18830 },
        { "lan_discovery",    test_lan_discovery,    18840 },
    };
    int failed = 0;
    for (int i = 0; i < (int)(sizeof cases / sizeof cases[0]); i++) {
        int r = cases[i].fn(cases[i].port);
        printf("  %-18s %s\n", cases[i].name, r == 0 ? "pass" : "FAIL");
        if (r != 0) failed++;
    }
    return failed ? 1 : 0;
}
'''


def main():
    if os.name == 'nt':
        print('SKIP: tools/lobbycheck.py uses POSIX fork() (run on Linux/macOS/WSL)')
        return 0
    pcrecomp = os.environ.get('PCRECOMP') or os.path.join(HERE, '..', 'tools')
    if not os.path.exists(os.path.join(pcrecomp, 'runtime', 'dos32', 'dos32.h')):
        print('SKIP: needs pcrecomp headers at %s (set PCRECOMP)' % pcrecomp)
        return 0
    cc = shutil.which('gcc') or shutil.which('clang') or shutil.which('cc')
    if not cc:
        print('SKIP: no C compiler found')
        return 0

    with tempfile.TemporaryDirectory(prefix='tp_lobbycheck_') as tmp:
        src = os.path.join(tmp, 'harness.c')
        exe = os.path.join(tmp, 'lobbycheck')
        with open(src, 'w', encoding='utf-8') as f:
            f.write(HARNESS_C)
        cmd = [
            cc, '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
            '-I', os.path.join(pcrecomp, 'runtime'),
            '-I', os.path.join(pcrecomp, 'runtime', 'dos32'),
            '-I', os.path.join(pcrecomp, 'runtime', 'recomp32'),
            '-I', os.path.join(HERE, 'src', 'runtime'),
            src,
            os.path.join(HERE, 'src', 'runtime', 'lobby.c'),
            os.path.join(HERE, 'src', 'runtime', 'compat.c'),
            '-o', exe, '-lpthread',
        ]
        build = subprocess.run(cmd, capture_output=True, text=True)
        if build.returncode != 0:
            sys.stderr.write(build.stderr)
            return build.returncode
        run = subprocess.run([exe], cwd=HERE)
        return run.returncode


if __name__ == '__main__':
    sys.exit(main())
