/*
 * Stop callout (misrc_gui/net/gui_stop_callout.c): hub and client roles, a
 * stop reaching every linked app with its reason, relay between clients,
 * hub takeover, the exit stop sent during shutdown, a port held by another
 * program, and (POSIX) the raw text protocol as another app speaks it.
 */
#include "../misrc_gui/net/gui_stop_callout.h"
#include "../common/threading.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static bool wait_role(gui_stop_callout_t *h, gui_stop_callout_role_t want, int want_peers, int ms) {
    for (int t = 0; t < ms; t += 20) {
        int peers = 0;
        if (gui_stop_callout_role(h, &peers) == want && (want_peers < 0 || peers == want_peers)) return true;
        thrd_sleep_ms(20);
    }
    return false;
}

static bool wait_stop(gui_stop_callout_t *h, const char *app, const char *reason, int ms) {
    char a[GUI_STOP_CALLOUT_WORD], r[GUI_STOP_CALLOUT_WORD];
    for (int t = 0; t < ms; t += 20) {
        if (gui_stop_callout_take_stop(h, a, r)) {
            if (strcmp(a, app) == 0 && strcmp(r, reason) == 0) return true;
            fprintf(stderr, "  got stop app=%s reason=%s, wanted %s/%s\n", a, r, app, reason);
            return false;
        }
        thrd_sleep_ms(20);
    }
    return false;
}

static bool no_stop(gui_stop_callout_t *h, int ms) {
    char a[GUI_STOP_CALLOUT_WORD], r[GUI_STOP_CALLOUT_WORD];
    thrd_sleep_ms(ms);
    return !gui_stop_callout_take_stop(h, a, r);
}

#ifndef _WIN32
static int raw_connect(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(port);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) { close(fd); return -1; }
    struct timeval tv = { 2, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return fd;
}

/* One LF-terminated line (without the LF); false on timeout / close. */
static bool raw_line(int fd, char *out, size_t cap) {
    size_t n = 0;
    while (n + 1 < cap) {
        char c;
        if (recv(fd, &c, 1, 0) != 1) return false;
        if (c == '\n') { out[n] = 0; return true; }
        out[n++] = c;
    }
    return false;
}
#endif

#ifdef _WIN32
#include <process.h>
#define test_pid() ((unsigned)_getpid())
#else
#define test_pid() ((unsigned)getpid())
#endif

#ifndef _WIN32
/* A free loopback port from the kernel. With keep_fd, the listener stays
 * open (the "busy" port); otherwise it is closed for an endpoint to take. */
static uint16_t free_port(int *keep_fd) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {0};
    socklen_t len = sizeof(a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0 ||
        getsockname(fd, (struct sockaddr *)&a, &len) != 0) {
        if (fd >= 0) close(fd);
        return 0;
    }
    if (keep_fd) {
        if (listen(fd, 4) != 0) { close(fd); return 0; }
        *keep_fd = fd;
    } else {
        close(fd);
    }
    return ntohs(a.sin_port);
}
#endif

int main(void) {
    /* A port of its own, so parallel test runs and a running MISRC GUI do not meet. */
#ifdef _WIN32
    const uint16_t port = (uint16_t)(21000 + test_pid() % 9000u);
#else
    const uint16_t port = free_port(NULL);
    if (!port) { fprintf(stderr, "no free loopback port\n"); return 1; }
#endif
    printf("stop callout test on 127.0.0.1:%u\n", (unsigned)port);

    CHECK(strcmp(gui_stop_reason_name(GUI_STOP_REASON_LEVEL), "level") == 0, "level name");
    CHECK(strcmp(gui_stop_reason_name(GUI_STOP_REASON_EXIT), "exit") == 0, "exit name");
    CHECK(strcmp(gui_stop_reason_name((gui_stop_reason_t)99), "manual") == 0, "out-of-range name");
    CHECK(gui_stop_callout_create("x", 0) == NULL, "port 0 is off");

    /* First endpoint becomes the hub, the second its client. */
    gui_stop_callout_t *a = gui_stop_callout_create("misrc-gui", port);
    CHECK(a && wait_role(a, GUI_STOP_CALLOUT_HUB, 0, 3000), "a is hub");
    gui_stop_callout_t *b = gui_stop_callout_create("misrc-gui", port);
    CHECK(b && wait_role(b, GUI_STOP_CALLOUT_CLIENT, 1, 3000), "b is client (role %d)", (int)gui_stop_callout_role(b, NULL));
    gui_stop_callout_t *c = gui_stop_callout_create("vrecord-qt6", port);
    CHECK(c && wait_role(c, GUI_STOP_CALLOUT_CLIENT, 1, 3000), "c is client (role %d)", (int)gui_stop_callout_role(c, NULL));
    CHECK(wait_role(a, GUI_STOP_CALLOUT_HUB, 2, 3000), "hub sees two clients");
    {
        char names[128];
        for (int t = 0; t < 2000; t += 20) {
            gui_stop_callout_peer_names(a, names, sizeof(names));
            if (strstr(names, "vrecord-qt6") && strstr(names, "misrc-gui")) break;
            thrd_sleep_ms(20);
        }
        CHECK(strstr(names, "vrecord-qt6") && strstr(names, "misrc-gui"), "hub names its clients: '%s'", names);
        gui_stop_callout_peer_names(c, names, sizeof(names));
        CHECK(strcmp(names, "misrc-gui") == 0, "client names the hub: '%s'", names);
    }

    /* Hub announces: both clients get it with the reason; the hub does not hear itself. */
    gui_stop_callout_announce(a, GUI_STOP_REASON_LEVEL);
    CHECK(wait_stop(b, "misrc-gui", "level", 2000), "b gets the hub's level stop");
    CHECK(wait_stop(c, "misrc-gui", "level", 2000), "c gets the hub's level stop");
    CHECK(no_stop(a, 200), "the hub does not get its own stop");

    /* A client announces: the hub and the other client (relay) get it, the sender does not. */
    gui_stop_callout_announce_word(c, "manual");
    CHECK(wait_stop(a, "vrecord-qt6", "manual", 2000), "hub gets c's stop");
    CHECK(wait_stop(b, "vrecord-qt6", "manual", 2000), "b gets c's stop by relay");
    CHECK(no_stop(c, 200), "c does not get its own stop back");

    /* Reason words are sanitised to the protocol's alphabet. */
    gui_stop_callout_announce_word(b, "tape end!\n stop app=evil");
    CHECK(wait_stop(c, "misrc-gui", "tapeendstopappevil", 2000), "reason sanitised");
    CHECK(wait_stop(a, "misrc-gui", "tapeendstopappevil", 2000), "hub got the sanitised stop");

    /* The newest stop wins the one-slot mailbox. */
    gui_stop_callout_announce(a, GUI_STOP_REASON_TIMER);
    gui_stop_callout_announce(a, GUI_STOP_REASON_DROPOUT);
    thrd_sleep_ms(400);
    CHECK(wait_stop(c, "misrc-gui", "dropout", 1000), "newest stop kept");

    /* The hub exits while announcing: the exit stop still goes out, then a
     * client takes over as hub and the other reconnects to it. */
    gui_stop_callout_announce(a, GUI_STOP_REASON_EXIT);
    gui_stop_callout_destroy(a);
    CHECK(wait_stop(c, "misrc-gui", "exit", 2000), "exit stop sent during shutdown");
    (void)gui_stop_callout_take_stop(b, NULL, NULL);
    bool b_hub = wait_role(b, GUI_STOP_CALLOUT_HUB, -1, 4000);
    bool c_hub = !b_hub && wait_role(c, GUI_STOP_CALLOUT_HUB, -1, 4000);
    CHECK(b_hub || c_hub, "a client took over as hub");
    gui_stop_callout_t *hub = b_hub ? b : c, *cli = b_hub ? c : b;
    CHECK(wait_role(cli, GUI_STOP_CALLOUT_CLIENT, 1, 4000), "the other reconnected");
    CHECK(wait_role(hub, GUI_STOP_CALLOUT_HUB, 1, 4000), "new hub has one client");
    gui_stop_callout_announce(cli, GUI_STOP_REASON_ERROR);
    CHECK(wait_stop(hub, cli == b ? "misrc-gui" : "vrecord-qt6", "error", 2000), "stop through the new hub");

#ifndef _WIN32
    /* Raw protocol, as another program (vrecord-qt6's QTcpSocket) speaks it. */
    {
        int fd = raw_connect(port);
        CHECK(fd >= 0, "raw connect");
        char line[256] = "";
        CHECK(fd >= 0 && raw_line(fd, line, sizeof(line)), "raw hello arrives");
        CHECK(strncmp(line, "hello app=", 10) == 0 && strstr(line, " proto=1"), "hello line: '%s'", line);
        const char *msg = "hello app=tool proto=1\r\nstop app=tool reason=timer\n";
        CHECK(fd >= 0 && send(fd, msg, strlen(msg), 0) == (ssize_t)strlen(msg), "raw send");
        CHECK(wait_stop(hub, "tool", "timer", 2000), "hub parses a raw stop (CRLF ok)");
        CHECK(wait_stop(cli, "tool", "timer", 2000), "relayed to the other client");
        gui_stop_callout_announce(hub, GUI_STOP_REASON_DISK);
        CHECK(fd >= 0 && raw_line(fd, line, sizeof(line)), "raw stop arrives");
        CHECK(strcmp(line, b_hub ? "stop app=misrc-gui reason=disk" : "stop app=vrecord-qt6 reason=disk") == 0,
              "stop line: '%s'", line);
        /* Junk and an over-long line: ignored / dropped without hurting the others. */
        const char *junk = "noise\nstop\n";
        (void)send(fd, junk, strlen(junk), 0);
        CHECK(wait_stop(hub, "tool", "manual", 2000), "bare stop: sender from hello, reason manual");
        char big[600];
        memset(big, 'x', sizeof(big));
        (void)send(fd, big, sizeof(big), 0);
        thrd_sleep_ms(300);
        CHECK(wait_role(hub, GUI_STOP_CALLOUT_HUB, 1, 2000), "the over-long sender was dropped, the client kept");
        close(fd);
    }

    /* Port held by a program that is not a stop callout hub: PORT_BUSY. */
    {
        int lfd = -1;
        const uint16_t busy = free_port(&lfd);
        CHECK(busy != 0, "busy listener");
        gui_stop_callout_t *d = gui_stop_callout_create("misrc-gui", busy);
        CHECK(d && wait_role(d, GUI_STOP_CALLOUT_PORT_BUSY, 0, 6000), "silent port owner -> PORT_BUSY");
        gui_stop_callout_destroy(d);
        close(lfd);
    }
#endif

    gui_stop_callout_destroy(cli);
    gui_stop_callout_destroy(hub);
    gui_stop_callout_destroy(NULL);

    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    printf("stop callout: all checks passed\n");
    return 0;
}
