#include "capture/tr_portal_internal.h"

#ifdef TAILREMOTE_HAS_SDBUS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
#define SESSION "/org/freedesktop/login1/session/c1"
#define SAVER "org.gnome.ScreenSaver"

enum scenario { IDLE, LOCKED, LOCK_DURING_QUERY, UNKNOWN, INACTIVE, TWICE, CANCELLED, START, X11, NO_MUTTER, NO_SAVER, DENIED,
                WINDOW_METHOD_DELAY, WINDOW_RESPONSE_DELAY, WINDOW_CANCEL_METHOD, WINDOW_CANCEL_RESPONSE };
static bool window_scenario(enum scenario scenario) { return scenario >= WINDOW_METHOD_DELAY; }
static bool cancel_scenario(enum scenario scenario) {
    return scenario == WINDOW_CANCEL_METHOD || scenario == WINDOW_CANCEL_RESPONSE;
}
static uint64_t now_ms(void) {
    struct timespec ts;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}
struct desktop {
    sd_bus *bus;
    atomic_bool stop;
    enum scenario scenario;
    int creates, wakes;
    bool locked;
    int selects, starts, opens, request_closes, session_closes;
    atomic_bool cancel;
    sd_bus_message *pending_select;
    char select_path[256];
    uint64_t select_due;
};

static int portal_response(sd_bus_message *m, struct desktop *d) {
    const char *member = sd_bus_message_get_member(m);
    bool create = !strcmp(member, "CreateSession");
    bool start = !strcmp(member, "Start");
    bool window = window_scenario(d->scenario);
    bool select = !strcmp(member, "SelectSources");
    if (window) {
        CHECK(create || start || select);
        CHECK(!strcmp(sd_bus_message_get_interface(m), TR_PORTAL_IFACE_SC));
        if (start) d->starts++;
        if (select) d->selects++;
    }
    if (create) d->creates++;
    else CHECK(sd_bus_message_skip(m, start ? "os" : "o") > 0);
    const char *key, *token;
    CHECK(sd_bus_message_enter_container(m, 'a', "{sv}") > 0);
    CHECK(sd_bus_message_enter_container(m, 'e', "sv") > 0);
    CHECK(sd_bus_message_read(m, "sv", &key, "s", &token) > 0 && !strcmp(key, "handle_token"));
    char path[256];
    snprintf(path, sizeof(path), TR_PORTAL_PATH "/request/%s/%s", sd_bus_message_get_sender(m) + 1, token);
    for (char *p = path; *p; ++p) if (*p == '.') *p = '_';
    if (window && select) {
        /* Verify that a WINDOW-only offer never asks for a monitor, multiple
           windows, remote-control devices, or the cursor-metadata retry path. */
        CHECK(d->selects == 1);
        CHECK(sd_bus_message_exit_container(m) >= 0);
        bool types = false, multiple = false, cursor = false;
        while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
            CHECK(sd_bus_message_read(m, "s", &key) > 0);
            if (!strcmp(key, "types")) {
                uint32_t v = 0;
                CHECK(sd_bus_message_read(m, "v", "u", &v) > 0 && v == TR_PORTAL_SRC_WINDOW);
                types = true;
            } else if (!strcmp(key, "multiple")) {
                int v = 1;
                CHECK(sd_bus_message_read(m, "v", "b", &v) > 0 && !v);
                multiple = true;
            } else if (!strcmp(key, "cursor_mode")) {
                uint32_t v = 0;
                CHECK(sd_bus_message_read(m, "v", "u", &v) > 0 && v == 1u);
                cursor = true;
            } else if (!strcmp(key, "persist_mode")) {
                uint32_t v = 1;
                CHECK(sd_bus_message_read(m, "v", "u", &v) > 0 && v == 0u);
            } else {
                CHECK(false); /* In particular, never accept a restore token. */
            }
            CHECK(sd_bus_message_exit_container(m) >= 0);
        }
        CHECK(types && multiple && cursor);
        snprintf(d->select_path, sizeof(d->select_path), "%s", path);
        if (d->scenario == WINDOW_METHOD_DELAY || d->scenario == WINDOW_CANCEL_METHOD)
            d->pending_select = sd_bus_message_ref(m);
        else
            CHECK(sd_bus_reply_method_return(m, "o", path) >= 0);
        d->select_due = now_ms() + (cancel_scenario(d->scenario) ? 150u : 10250u);
        return 1;
    }
    CHECK(sd_bus_reply_method_return(m, "o", path) >= 0);

    unsigned code = 0;
    if (create && d->scenario == CANCELLED) code = 1;
    else if (create && d->scenario == TWICE) code = 2;
    else if (!window && d->creates == 1 && (d->scenario == START ? start : create)) code = 2;
    int r;
    if (!code && create)
        r = sd_bus_emit_signal(d->bus, path, TR_PORTAL_IFACE_REQ, "Response", "ua{sv}",
                               0u, 1, "session_handle", "s", "/session/test");
    else if (!code && start && window)
        r = sd_bus_emit_signal(d->bus, path, TR_PORTAL_IFACE_REQ, "Response", "ua{sv}",
                               0u, 1, "streams", "a(ua{sv})", 1, 42u, 1,
                               "source_type", "u", TR_PORTAL_SRC_WINDOW);
    else if (!code && start)
        r = sd_bus_emit_signal(d->bus, path, TR_PORTAL_IFACE_REQ, "Response", "ua{sv}",
                               0u, 1, "streams", "a(ua{sv})", 1, 42u, 0);
    else
        r = sd_bus_emit_signal(d->bus, path, TR_PORTAL_IFACE_REQ, "Response", "ua{sv}", code, 0);
    CHECK(r >= 0);
    return 1;
}

static int dispatch(sd_bus_message *m, void *data, sd_bus_error *error) {
    (void)error;
    struct desktop *d = data;
    if (!sd_bus_message_is_method_call(m, NULL, NULL)) return 0;
    if (d->scenario == NO_MUTTER) CHECK(!strcmp(sd_bus_message_get_destination(m), TR_PORTAL_DEST));
    if (sd_bus_message_is_method_call(m, TR_PORTAL_IFACE_RD, "ConnectToEIS"))
        return sd_bus_reply_method_errorf(m, SD_BUS_ERROR_UNKNOWN_METHOD, "Unavailable");
    if (sd_bus_message_is_method_call(m, "org.freedesktop.DBus.Properties", "Get")) {
        const char *iface, *prop;
        CHECK(sd_bus_message_read(m, "ss", &iface, &prop) > 0);
        if (!strcmp(prop, "Display"))
            return sd_bus_reply_method_return(m, "v", "(so)", "c1", SESSION);
        if (!strcmp(prop, "Type"))
            return sd_bus_reply_method_return(m, "v", "s", d->scenario == X11 ? "x11" : "wayland");
        if (!strcmp(prop, "AvailableSourceTypes"))
            return sd_bus_reply_method_return(m, "v", "u", TR_PORTAL_SRC_MONITOR | TR_PORTAL_SRC_WINDOW);
        if (!strcmp(prop, "version"))
            return sd_bus_reply_method_return(m, "v", "u", 4u);
        if (!strcmp(prop, "AvailableCursorModes"))
            return sd_bus_reply_method_return(m, "v", "u", window_scenario(d->scenario) ? 7u : 1u);
        CHECK(!strcmp(prop, "LockedHint") && !strcmp(sd_bus_message_get_path(m), SESSION));
        if (d->scenario == UNKNOWN)
            return sd_bus_reply_method_errorf(m, SD_BUS_ERROR_ACCESS_DENIED, "Unavailable");
        return sd_bus_reply_method_return(m, "v", "b", d->locked);
    }
    if (sd_bus_message_is_method_call(m, SAVER, "GetActive")) {
        if (d->scenario == LOCK_DURING_QUERY) d->locked = true;
        return sd_bus_reply_method_return(m, "b", d->scenario != INACTIVE);
    }
    if (sd_bus_message_is_method_call(m, SAVER, "SetActive")) {
        int active;
        CHECK(sd_bus_message_read(m, "b", &active) > 0 && !active && !d->locked);
        d->wakes++;
        if (d->scenario == DENIED)
            return sd_bus_reply_method_errorf(m, SD_BUS_ERROR_ACCESS_DENIED, "Denied");
        return sd_bus_reply_method_return(m, "");
    }
    if (sd_bus_message_is_method_call(m, TR_PORTAL_IFACE_SC, "OpenPipeWireRemote")) {
        d->opens++;
        int fd = eventfd(0, EFD_CLOEXEC);
        CHECK(fd >= 0);
        int r = sd_bus_reply_method_return(m, "h", fd);
        close(fd);
        return r;
    }
    if (!strcmp(sd_bus_message_get_member(m), "Close")) {
        if (window_scenario(d->scenario)) {
            const char *iface = sd_bus_message_get_interface(m);
            if (!strcmp(iface, TR_PORTAL_IFACE_REQ)) {
                CHECK(!strcmp(sd_bus_message_get_path(m), d->select_path));
                d->request_closes++;
                d->pending_select = sd_bus_message_unref(d->pending_select);
                d->select_due = 0;
            } else {
                CHECK(!strcmp(iface, TR_PORTAL_IFACE_SESS));
                CHECK(!strcmp(sd_bus_message_get_path(m), "/session/test"));
                d->session_closes++;
            }
        }
        return sd_bus_reply_method_return(m, "");
    }
    return portal_response(m, d);
}

static void *serve(void *data) {
    struct desktop *d = data;
    while (!atomic_load(&d->stop)) {
        if (d->select_due && now_ms() >= d->select_due) {
            d->select_due = 0;
            if (cancel_scenario(d->scenario)) {
                atomic_store(&d->cancel, true);
            } else {
                if (d->pending_select) {
                    CHECK(sd_bus_reply_method_return(d->pending_select, "o", d->select_path) >= 0);
                    d->pending_select = sd_bus_message_unref(d->pending_select);
                }
                CHECK(sd_bus_emit_signal(d->bus, d->select_path, TR_PORTAL_IFACE_REQ,
                                         "Response", "ua{sv}", 0u, 0) >= 0);
            }
        }
        int r = sd_bus_process(d->bus, NULL);
        CHECK(r >= 0);
        if (!r) CHECK(sd_bus_wait(d->bus, 20000) >= 0);
    }
    return NULL;
}

static void run(enum scenario scenario, int creates, int wakes, bool success) {
    struct desktop d = {.scenario = scenario, .locked = scenario == LOCKED};
    CHECK(sd_bus_open_user(&d.bus) >= 0);
    CHECK(sd_bus_request_name(d.bus, TR_PORTAL_DEST, 0) > 0);
    CHECK(sd_bus_request_name(d.bus, "org.freedesktop.login1", 0) > 0);
    if (scenario != NO_MUTTER) CHECK(sd_bus_request_name(d.bus, "org.gnome.Mutter.RemoteDesktop", 0) > 0);
    if (scenario != NO_SAVER) CHECK(sd_bus_request_name(d.bus, SAVER, 0) > 0);
    CHECK(sd_bus_add_filter(d.bus, NULL, dispatch, &d) >= 0);
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, serve, &d) == 0);
    tr_portal_startup_t startup = {0};
    tr_portal_session_t *ps = tr_portal_session_open(false, &startup);
    CHECK((ps != NULL) == success);
    if (ps) {
        CHECK(tr_portal_session_is_open(ps) && !startup.error[0]);
        tr_portal_session_unref(ps);
    }
    atomic_store(&d.stop, true);
    CHECK(pthread_join(thread, NULL) == 0);
    sd_bus_flush_close_unref(d.bus);
    CHECK(d.creates == creates && d.wakes == wakes);
}

#ifdef TAILREMOTE_HAS_PIPEWIRE
static void run_window(enum scenario scenario) {
    struct desktop d = {.scenario = scenario};
    CHECK(sd_bus_open_user(&d.bus) >= 0);
    CHECK(sd_bus_request_name(d.bus, TR_PORTAL_DEST, 0) > 0);
    CHECK(sd_bus_add_filter(d.bus, NULL, dispatch, &d) >= 0);
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, serve, &d) == 0);
    tr_portal_startup_t startup = {.cancel = &d.cancel};
    uint64_t begin = now_ms();
    tr_portal_session_t *ps = tr_portal_session_open_window(false, &startup);
    uint64_t elapsed = now_ms() - begin;
    bool cancelled = cancel_scenario(scenario);
    CHECK((ps == NULL) == cancelled);
    if (ps) {
        CHECK(tr_portal_session_is_open(ps) && tr_portal_session_is_window(ps));
        CHECK(tr_portal_session_stream_node_id(ps) == 42u);
        CHECK(!tr_portal_session_input_ops(ps));
        CHECK(!startup.error[0]);
        CHECK(elapsed >= 10250u);
        tr_portal_session_unref(ps);
    } else {
        CHECK(atomic_load(&d.cancel));
        CHECK(elapsed < 3000u);
        /* Close is intentionally sent without awaiting a reply. Drain the
           fake bus before asserting both cleanup messages were delivered. */
        usleep(100000);
    }
    atomic_store(&d.stop, true);
    CHECK(pthread_join(thread, NULL) == 0);
    sd_bus_message_unref(d.pending_select);
    sd_bus_flush_close_unref(d.bus);
    CHECK(d.creates == 1 && d.selects == 1 && d.wakes == 0);
    CHECK(d.starts == (cancelled ? 0 : 1));
    CHECK(d.opens == (cancelled ? 0 : 1));
    CHECK(d.request_closes == (cancelled ? 1 : 0));
    CHECK(d.session_closes == 1);
}
#endif

void test_portal_gnome(void) {
    CHECK(unsetenv("XDG_CURRENT_DESKTOP") == 0);
    CHECK(getenv("DBUS_SESSION_BUS_ADDRESS"));
    CHECK(setenv("DBUS_SYSTEM_BUS_ADDRESS", getenv("DBUS_SESSION_BUS_ADDRESS"), 1) == 0);
    CHECK(setenv("TAILREMOTE_PORTAL_TOKEN_PATH", "/dev/null/token", 1) == 0);
    run(IDLE, 2, 1, true);
    run(LOCKED, 1, 0, false);
    run(LOCK_DURING_QUERY, 1, 0, false);
    run(UNKNOWN, 1, 0, false);
    run(INACTIVE, 1, 0, false);
    run(TWICE, 2, 1, false);
    run(CANCELLED, 1, 0, false);
    run(X11, 1, 0, false);
    run(NO_MUTTER, 1, 0, false);
    run(NO_SAVER, 1, 0, false);
    run(DENIED, 1, 1, false);
    char file[] = "/tmp/tr-gnome-token-XXXXXX";
    int fd = mkstemp(file);
    CHECK(fd >= 0 && write(fd, "saved", 5) == 5);
    close(fd);
    CHECK(setenv("TAILREMOTE_PORTAL_TOKEN_PATH", file, 1) == 0);
    run(START, 2, 1, true);
    char token[32];
    CHECK(tr_portal_token_load(token, sizeof(token)) && !strcmp(token, "saved"));
#ifdef TAILREMOTE_HAS_PIPEWIRE
    run_window(WINDOW_CANCEL_METHOD);
    run_window(WINDOW_CANCEL_RESPONSE);
    run_window(WINDOW_METHOD_DELAY);
    run_window(WINDOW_RESPONSE_DELAY);
    CHECK(tr_portal_token_load(token, sizeof(token)) && !strcmp(token, "saved"));
#endif
    CHECK(unlink(file) == 0);
}
#endif
