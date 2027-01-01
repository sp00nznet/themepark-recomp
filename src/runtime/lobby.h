/*
 * Multiplayer menu and 4-player lobby (lobby.c).
 *
 * Rendered into the 320x200 presenter framebuffer in the style of Theme Park's
 * 1994 main menu. Lets 2 to 4 players host or join a lobby over TCP, see who
 * has joined, and launch straight into the network game in the same window
 * without command-line flags or restarting the executable.
 */
#pragma once
#include <stdint.h>

/* Nonzero while the multiplayer menu or lobby screen is open. */
int lobby_active(void);

/* Open the multiplayer menu (Host / Join / Resume) or jump straight to a mode. */
void lobby_open(void);
void lobby_open_host(void);
void lobby_open_join(void);

/* Close the lobby cleanly (closing any unstarted lobby sockets) and return to
 * the game without starting a network match. */
void lobby_close(void);

/* Main-menu overlay: when the lifted game is showing its 320x200 main menu in
 * single-player, draws "F7  MULTIPLAYER" below "F6  QUIT TO DOS". */
void lobby_overlay_main_menu(uint32_t* px, int w, int h);

/* Presenter hooks (called on the window thread): */
void lobby_draw(uint32_t* px, int* w, int* h);
int  lobby_key(int sc, int down);
int  lobby_mouse_move(double dx, double dy, int buttons);
void lobby_tick(void);

/* Handoff to main.c's game_thread:
 * Set to 2..4 when a lobby match is ready to launch (sockets already adopted
 * by net.c via net_adopt_lobby, or net_resume set for Resume). main.c consumes
 * it and runs MAIN.EXE with -m<N> on a fresh dos32 machine in the same window. */
extern volatile int lobby_launch_players;
extern volatile int lobby_start_on_boot;   /* --lobby CLI flag */
