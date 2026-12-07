/**
 * vr_net.c -- the VR menu's NETWORK page: System Link with others, by address.
 *
 * System Link is the console's own play between machines, and the runtime
 * carries it as a session one machine hosts and the others join by its
 * address (src/kernel/xbox_net_udp.c): no server in between. On a desktop
 * the launcher's System Link tab sets that before the game starts. In a
 * headset there is no launcher and no keyboard, so the page sets it from
 * inside the game, while it runs:
 *
 *   SYSTEM LINK    Off, Host or Join
 *   STATUS         what the session is doing now
 *   CONNECT NOW    apply the rows at once, to see whether the host answers
 *   THIS HEADSET   its address on the network: what the others type to join
 *   OPEN ROUTER    a host asks its router to forward the port (UPnP)
 *   ADDRESS 1..4   the host to join, a number at a time, each a slider with
 *                  an arrow button at each end (xbox_vr_page_number_at)
 *   JOINS          those four as one address
 *
 * The rows are the title's kind (vr_core.c's g_title_opt, on the fourth of
 * those pages), so they are drawn, pointed at and kept in vr_menu.conf as
 * any other. The session follows them when CONNECT NOW is pressed and when
 * the menu closes, and at the start of the next run -- unless a variable
 * (RECOMP_SYSLINK, a test's recomp_env.txt) sets the session for that run,
 * which then also sets the rows.
 *
 * A title that has System Link asks for the page (xbox_vr_network_page);
 * on one that has none it would only be a way to find no games.
 *
 * Changing the session while the title runs is the card's to do
 * (xbox_NicSessionSet): it is switched on if it was off and the link is
 * opened at once, so STATUS can say "Joined" before the game's own System
 * Link menu has been opened. Where the title's network code is already
 * running against a card that was off, the change waits for the next start
 * and STATUS says so.
 *
 * Built with the HLE (src/hle/CMakeLists.txt), not with the rest of src/vr:
 * the menu is the renderer's library, which tools that only draw link
 * without the kernel, and this page needs the kernel's card. The menu
 * reaches it through hooks (vr_core_set_net_hooks) set when the page is
 * asked for.
 */
#include "vr_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../config/recomp_config.h"
#include "../kernel/xbox_net_udp.h"
#include "../kernel/xbox_nic.h"

enum { NET_OFF, NET_HOST, NET_JOIN };

static const char *const k_modes[3] = { "Off", "Host", "Join" };

static struct {
    int   on;                       /* the page was asked for */
    int   kept_done;                /* vr_menu.conf's rows have been looked at */
    /* The rows. */
    float mode, upnp, ip[4];
    int   connect, connect_seen;
    /* What the session was last set to from here, to know a row has moved. */
    int   live_mode, live_upnp;
    char  live_host[32];
    int   waits;                    /* the last change waits for the next start */
    int   applied;                  /* the session has been set from here this run */
    /* The rows' text, the menu's to read every frame. */
    char  status[24], here[24], joins[24], said[24];
    char  status_help[320], here_help[200];
} N;

static int row_mode(void)
{
    int m = (int)(N.mode + 0.5f);
    return m < NET_OFF ? NET_OFF : m > NET_JOIN ? NET_JOIN : m;
}

static void row_host(char *out, size_t n)
{
    int k, v[4];

    for (k = 0; k < 4; k++) {
        v[k] = (int)(N.ip[k] + 0.5f);
        v[k] = v[k] < 0 ? 0 : v[k] > 255 ? 255 : v[k];
    }
    snprintf(out, n, "%d.%d.%d.%d", v[0], v[1], v[2], v[3]);
}

/* Whether the rows ask for a session other than the one last set. */
static int rows_moved(void)
{
    char host[32];
    int mode = row_mode();

    if (mode != N.live_mode)
        return 1;
    if (mode == NET_HOST && (N.upnp > 0.5f) != N.live_upnp)
        return 1;
    row_host(host, sizeof host);
    return mode == NET_JOIN && strcmp(host, N.live_host) != 0;
}

static void apply(const char *why)
{
    char host[32];
    int mode = row_mode(), upnp = N.upnp > 0.5f, now;

    row_host(host, sizeof host);
    now = xbox_NicSessionSet(mode == NET_HOST ? "host" : mode == NET_JOIN ? "join" : "off",
                             mode == NET_JOIN ? host : NULL, upnp);
    N.live_mode = mode;
    N.live_upnp = upnp;
    snprintf(N.live_host, sizeof N.live_host, "%s", host);
    N.waits = !now;
    N.applied = 1;
    fprintf(stderr, "[VR] network: %s%s%s (%s)%s\n", k_modes[mode], mode == NET_JOIN ? " " : "",
            mode == NET_JOIN ? host : "", why, now ? "" : ": from the next start");
}

/* The rows' text, from the session as it is now. */
static void describe(void)
{
    XboxNetSession st;
    int mode = N.live_mode;

    xbox_NetSessionStatus(&st);
    row_host(N.joins, sizeof N.joins);
    if (st.local[0]) {
        snprintf(N.here, sizeof N.here, "%s", st.local);
        snprintf(N.here_help, sizeof N.here_help,
                 "This headset on its network. When it hosts, the others join %s%s%d. "
                 "Friends outside the house need the router's own address instead: the log "
                 "says it once the router has opened the port.",
                 st.local, st.port == XBOX_NET_DEFAULT_PORT ? ", port " : ":", st.port);
    } else {
        snprintf(N.here, sizeof N.here, "no network");
        snprintf(N.here_help, sizeof N.here_help,
                 "The headset has no address: it is not on a network.");
    }

    if (rows_moved()) {
        snprintf(N.status, sizeof N.status, "Not applied yet");
        snprintf(N.status_help, sizeof N.status_help,
                 "The rows have changed. They take effect when this menu closes, or now with "
                 "CONNECT NOW.");
    } else if (mode == NET_OFF) {
        snprintf(N.status, sizeof N.status, "Off");
        snprintf(N.status_help, sizeof N.status_help,
                 "No session. The game's System Link menu finds no games.");
    } else if (N.waits) {
        snprintf(N.status, sizeof N.status, "Restart to use it");
        snprintf(N.status_help, sizeof N.status_help,
                 "The game's own network code was already running without the card, so the "
                 "session starts with the game's next start. Set it before opening System "
                 "Link in the game and it takes effect at once.");
    } else if (!st.open && !N.applied) {
        /* Set from outside (a variable, the settings file) and not from
         * here: the card opens the link when the title first uses it. Seen
         * in a preview of a run started with RECOMP_SYSLINK=join, which read
         * "Not an address" over a good one. */
        snprintf(N.status, sizeof N.status, "Opens with the game");
        snprintf(N.status_help, sizeof N.status_help,
                 "This run's session was set outside this menu. It opens when System Link is "
                 "opened in the game, or now with CONNECT NOW.");
    } else if (!st.open) {
        snprintf(N.status, sizeof N.status, mode == NET_JOIN ? "Not an address" : "Could not start");
        snprintf(N.status_help, sizeof N.status_help,
                 mode == NET_JOIN ? "The session could not be opened with that address."
                                  : "The session could not be opened: another copy may be using "
                                    "the port.");
    } else if (mode == NET_HOST) {
        if (st.consoles > 1)
            snprintf(N.status, sizeof N.status, "Hosting, %d consoles", st.consoles);
        else
            snprintf(N.status, sizeof N.status, "Hosting, 1 here");
        snprintf(N.status_help, sizeof N.status_help,
                 "This headset is the session: %d console%s in it, this one included. The "
                 "others join the address under THIS HEADSET. Then open System Link in the "
                 "game on every console; any of them can start the game there.",
                 st.consoles > 0 ? st.consoles : 1, st.consoles > 1 ? "s" : "");
    } else if (st.joined) {
        if (st.rtt_ms >= 0)
            snprintf(N.status, sizeof N.status, "Joined, %d in, %ldms", st.consoles,
                     st.rtt_ms > 999 ? 999 : st.rtt_ms);
        else
            snprintf(N.status, sizeof N.status, "Joined, %d in", st.consoles);
        snprintf(N.status_help, sizeof N.status_help,
                 "In the session at %s with %d console%s. Now open System Link in the game: "
                 "Join Game lists what the others have started, Start Game starts one.",
                 st.remote, st.consoles, st.consoles == 1 ? "" : "s");
    } else if (st.refused) {
        snprintf(N.status, sizeof N.status, "Refused by host");
        snprintf(N.status_help, sizeof N.status_help, "The host answered and said no: %s.",
                 st.refused);
    } else {
        snprintf(N.status, sizeof N.status, "Looking for host...");
        snprintf(N.status_help, sizeof N.status_help,
                 "Nothing has answered at %s yet. Check the address against the one the host "
                 "shows, that the host is hosting, and that both are on the same network (or "
                 "that the host's router forwards port %d).", st.remote, st.port);
    }
}

static void net_menu_tick(void)
{
    if (!N.on)
        return;
    if (N.connect != N.connect_seen) {
        N.connect_seen = N.connect;
        apply("CONNECT NOW");
        snprintf(N.said, sizeof N.said, "%s", N.waits ? "At the next start" : "Applied");
    } else if (rows_moved()) {
        N.said[0] = 0;
    }
    describe();
}

static void net_menu_closed(void)
{
    if (!N.on)
        return;
    if (rows_moved())
        apply("the menu closed");
    N.said[0] = 0;
}

/* vr_menu.conf's rows, once they are read: the player's word from the last
 * run, unless a variable sets the session for this one. */
static void net_store_applied(void)
{
    const char *env = getenv("RECOMP_SYSLINK");

    if (!N.on || N.kept_done)
        return;
    N.kept_done = 1;
    if (env && *env)
        return;                     /* a run set up from outside: the rows show it */
    if (vr_core_menu_stored("title_system_link") && rows_moved())
        apply("as the VR menu left it");
    describe();
}

/* Whether the game's own network code is at work in a session: this
 * console's card has sent a frame in the last few seconds -- a search for
 * games, a lobby, a match (TimeSplitters 2 sends about eleven a second in
 * one). The menu asks as it opens: held then, the title would stop
 * answering the others, who would see this player frozen and then dropped,
 * and a host held is everyone's game stopped. A session that is merely set
 * (Host or Join, with the game somewhere else, in its story say) does not
 * count: there the menu pauses as ever. Five seconds, so that a level
 * loading between two frames is still a game. That is the judgement for a
 * title that says nothing of itself; one that knows says so
 * (xbox_vr_network_game) and is believed instead -- the traffic stops while
 * a host waits alone in its lobby, which is just when its friends are
 * about to look for it. */
#define NET_LIVE_MS 5000
static int g_title_net = -1;        /* the title's own word (xbox_vr_network_game); -1 none yet */

void xbox_vr_network_game(int on)
{
    on = on ? 1 : 0;
    if (on != g_title_net && (on || g_title_net >= 0))
        fprintf(stderr, "[VR] network: the title says it is %s a network game\n",
                on ? "in" : "out of");
    g_title_net = on;
}

static int net_game_live(void)
{
    XboxNetSession st;

    if (g_title_net >= 0)
        return g_title_net;         /* a title that knows: a lobby with nobody in it yet counts */
    if (!N.on)
        return 0;
    xbox_NetSessionStatus(&st);
    return st.open && st.idle_ms >= 0 && st.idle_ms < NET_LIVE_MS;
}

void xbox_vr_network_page(void)
{
    XboxNetSession st;
    unsigned a, b, c, d;

    if (N.on)
        return;
    N.on = 1;

    /* The rows as the session is now: what the settings file or a variable
     * asked for. With no host named yet, this headset's own network, so
     * that at home only the last number is left to set. */
    xbox_NetSessionStatus(&st);
    N.live_mode = st.mode == XBOX_NET_HOST ? NET_HOST : st.mode == XBOX_NET_JOIN ? NET_JOIN : NET_OFF;
    N.live_upnp = recomp_config_bool("RECOMP_SYSLINK_UPNP", "syslink_upnp", 1);
    if (sscanf(st.remote, "%u.%u.%u.%u", &a, &b, &c, &d) == 4 && a < 256 && b < 256 && c < 256 &&
        d < 256) {
        /* as named */
    } else if (sscanf(st.local, "%u.%u.%u.%u", &a, &b, &c, &d) == 4 && a < 256 && b < 256 &&
               c < 256) {
        d = 1;
    } else {
        a = 192; b = 168; c = 0; d = 1;
    }
    N.ip[0] = (float)a; N.ip[1] = (float)b; N.ip[2] = (float)c; N.ip[3] = (float)d;
    N.mode = (float)N.live_mode;
    N.upnp = (float)N.live_upnp;
    row_host(N.live_host, sizeof N.live_host);

    xbox_vr_title_page_at(VR_NET_PAGE, "Network", "System Link with others, by address");
    xbox_vr_page_choice_at(VR_NET_PAGE, "SYSTEM LINK", "SYSTEM LINK", &N.mode, k_modes, 3);
    xbox_vr_page_text(VR_NET_PAGE, "SYSTEM LINK", "STATUS", N.status);
    xbox_vr_page_button(VR_NET_PAGE, "SYSTEM LINK", "CONNECT NOW", &N.connect, N.said);
    xbox_vr_page_text(VR_NET_PAGE, "WHEN HOSTING", "THIS HEADSET", N.here);
    xbox_vr_page_option_at(VR_NET_PAGE, "WHEN HOSTING", "OPEN ROUTER", &N.upnp, 0.0f, 1.0f, 1.0f);
    /* The address's four numbers, each a slider with an arrow button at
     * each end of its bar: the bar alone cannot be pointed to one value in
     * 256. */
    xbox_vr_page_number_at(VR_NET_PAGE, "WHEN JOINING", "ADDRESS 1", &N.ip[0], 0.0f, 255.0f, 1.0f);
    xbox_vr_page_number_at(VR_NET_PAGE, "WHEN JOINING", "ADDRESS 2", &N.ip[1], 0.0f, 255.0f, 1.0f);
    xbox_vr_page_number_at(VR_NET_PAGE, "WHEN JOINING", "ADDRESS 3", &N.ip[2], 0.0f, 255.0f, 1.0f);
    xbox_vr_page_number_at(VR_NET_PAGE, "WHEN JOINING", "ADDRESS 4", &N.ip[3], 0.0f, 255.0f, 1.0f);
    xbox_vr_page_text(VR_NET_PAGE, "WHEN JOINING", "JOINS", N.joins);
    /* Each mode's rows only in that mode, and the router left alone unless
     * asked (a release's menu). */
    xbox_vr_page_shown_when(VR_NET_PAGE, "WHEN HOSTING", &N.mode, (float)NET_HOST);
    xbox_vr_page_shown_when(VR_NET_PAGE, "WHEN JOINING", &N.mode, (float)NET_JOIN);
    xbox_vr_page_advanced(VR_NET_PAGE, "WHEN HOSTING", "OPEN ROUTER");

    xbox_vr_row_help("SYSTEM LINK",
        "Play with other consoles, straight to one another: no server. HOST makes this "
        "headset the session the others join. JOIN joins a session someone else hosts, at "
        "the address below. Then everyone opens System Link in the game's own Arcade menu. "
        "Takes effect when this menu closes, or with CONNECT NOW.");
    xbox_vr_row_help("STATUS", N.status_help);
    xbox_vr_row_help("CONNECT NOW",
        "Applies the rows now instead of when the menu closes, so STATUS can say whether "
        "the host answered while you are still here.");
    xbox_vr_row_help("THIS HEADSET", N.here_help);
    xbox_vr_row_help("OPEN ROUTER",
        "When hosting: ask the router to send the session's port to this headset, so "
        "friends outside the house can join. Not needed when everyone is on the same "
        "network. Some routers refuse; the others then cannot reach a host here.");
    xbox_vr_row_help("ADDRESS 1",
        "The host's address, a number at a time: 192.168.0.20 is 192, 168, 0 and 20. The "
        "host shows its own (a PC in its log and its launcher's System Link tab, a headset "
        "under THIS HEADSET). Drag the bar for the rough number, then the arrows at its "
        "ends for the exact one: each press changes it by 1, and a trigger held on one "
        "keeps it going. The stick's left and right change it by 1 as well.");
    xbox_vr_row_help("ADDRESS 2", "The second number of the host's address.");
    xbox_vr_row_help("ADDRESS 3", "The third number of the host's address.");
    xbox_vr_row_help("ADDRESS 4",
        "The last number of the host's address. At home it is usually the only one that "
        "differs from this headset's own.");
    xbox_vr_row_help("JOINS", "The four numbers above as one address: what JOIN connects to.");

    /* The rows as vr_menu.conf kept them, if it has been read already
     * (title_opt_add took them as the rows were added). */
    vr_core_set_net_hooks(net_menu_tick, net_menu_closed, net_store_applied, net_game_live);
    if (vr_core_menu_stored("title_system_link"))
        net_store_applied();
    describe();
}
