/*
 * MISRC GUI - stop callout (local stop link between capture apps)
 *
 * When a recording stops, MISRC GUI tells the other capture and control apps
 * on this machine, and says why (the trigger). Each app chooses which
 * triggers it follows: vrecord-qt6 can stop its recording on MISRC GUI's
 * level autostop (tape end) and ignore a manual stop, for example. It works
 * the other way too: another app's stop can stop MISRC GUI's recording when
 * "Follow external stop" is on (timer / auto-stop window).
 *
 * Transport: TCP on 127.0.0.1 only (nothing leaves the machine), port 28092
 * (MISRC_STOP_CALLOUT_PORT overrides it; 0 turns the callout off). The first
 * MISRC GUI to start listens (the hub); a second MISRC GUI on the same
 * machine connects to it as a client, and takes over as hub if the first one
 * exits. The hub passes every line it receives on to its other clients, so
 * any two apps can follow each other.
 *
 * Protocol v1: text lines, LF terminated, at most 255 bytes. The first word
 * is the message, then key=value words (values: letters, digits, '.', '_',
 * '-', at most 31 characters). Unknown messages and keys are ignored.
 *
 *   hello app=<id> proto=1             sent by each side when it connects
 *   stop app=<id> reason=<reason>      <id> stopped recording because <reason>
 *
 * MISRC GUI's reasons: level (level autostop, tape end), dropout (frame
 * errors / missed frames), timer (record time limit), manual (Stop button,
 * R key, command line), remote (Server / Monitor & Remote command), external
 * (it followed another app's stop), capture (capture or device stopped),
 * disk (disk space guard), error (writer failure, input lost), exit (the app
 * closed while recording). Other apps send their own (vrecord-qt6: manual,
 * timer, error, external, exit).
 *
 * A stop is only an event: an app that is not recording ignores it, so two
 * apps following each other cannot loop.
 */
#ifndef GUI_STOP_CALLOUT_H
#define GUI_STOP_CALLOUT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define GUI_STOP_CALLOUT_DEFAULT_PORT 28092
#define GUI_STOP_CALLOUT_PROTO 1
#define GUI_STOP_CALLOUT_WORD 32   /* app id / reason buffer, NUL included */

typedef enum {
    GUI_STOP_REASON_MANUAL = 0,
    GUI_STOP_REASON_LEVEL,
    GUI_STOP_REASON_DROPOUT,
    GUI_STOP_REASON_TIMER,
    GUI_STOP_REASON_REMOTE,
    GUI_STOP_REASON_EXTERNAL,
    GUI_STOP_REASON_CAPTURE,
    GUI_STOP_REASON_DISK,
    GUI_STOP_REASON_ERROR,
    GUI_STOP_REASON_EXIT,
    GUI_STOP_REASON_COUNT
} gui_stop_reason_t;

typedef enum {
    GUI_STOP_CALLOUT_OFF = 0,     /* port 0, not started, or a platform without it */
    GUI_STOP_CALLOUT_SEARCHING,   /* neither hub nor client yet (retrying) */
    GUI_STOP_CALLOUT_HUB,         /* listening on 127.0.0.1:port */
    GUI_STOP_CALLOUT_CLIENT,      /* connected to another MISRC GUI's hub */
    GUI_STOP_CALLOUT_PORT_BUSY    /* another program holds the port (no hello) */
} gui_stop_callout_role_t;

/* Protocol word for a reason ("level", "manual", ...). */
const char *gui_stop_reason_name(gui_stop_reason_t reason);

typedef struct gui_stop_callout gui_stop_callout_t;

/* One endpoint. app_id: protocol word naming this app (e.g. "misrc-gui").
 * port 0 returns NULL. The worker thread starts at once and keeps trying to
 * be the hub or a client of the hub. */
gui_stop_callout_t *gui_stop_callout_create(const char *app_id, uint16_t port);
/* Sends any stop still queued (up to ~0.5 s), then closes. NULL is fine. */
void gui_stop_callout_destroy(gui_stop_callout_t *h);
/* Queue "stop app=<id> reason=<reason>" to every linked app. Thread safe. */
void gui_stop_callout_announce(gui_stop_callout_t *h, gui_stop_reason_t reason);
/* Queue a stop with any reason word (tests; reason is sanitised). */
void gui_stop_callout_announce_word(gui_stop_callout_t *h, const char *reason);
/* An external stop that arrived since the last call: true once per stop,
 * with the sending app and its reason. Buffers: GUI_STOP_CALLOUT_WORD. */
bool gui_stop_callout_take_stop(gui_stop_callout_t *h, char *app, char *reason);
/* Role and number of linked apps (hub: its clients; client: 1). */
gui_stop_callout_role_t gui_stop_callout_role(gui_stop_callout_t *h, int *peers);
/* Linked apps' ids, comma separated ("vrecord-qt6, misrc-gui"). */
void gui_stop_callout_peer_names(gui_stop_callout_t *h, char *buf, size_t cap);

/* ---- The app's own endpoint (MISRC GUI) ---------------------------------
 * Port from MISRC_STOP_CALLOUT_PORT, else the default. A no-op on Android
 * and in the browser build. */
void gui_stop_callout_app_start(void);
void gui_stop_callout_app_shutdown(void);
void gui_stop_callout_app_announce(gui_stop_reason_t reason);
bool gui_stop_callout_app_take_stop(char *app, char *reason);
gui_stop_callout_role_t gui_stop_callout_app_role(int *peers);
void gui_stop_callout_app_peer_names(char *buf, size_t cap);
uint16_t gui_stop_callout_app_port(void);
/* The last external stop the app saw, and whether it followed it (UI). */
void gui_stop_callout_app_set_last(const char *app, const char *reason, bool followed);
bool gui_stop_callout_app_last(char *app, char *reason, bool *followed);

#endif /* GUI_STOP_CALLOUT_H */
