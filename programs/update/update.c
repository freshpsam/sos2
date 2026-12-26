/* Update checks the device's system release over HTTPS. The kernel
 * verifies the downloaded boot image and installs it on supported devices. */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <sos2.h>
#include <sos2/desktop_ui.h>
#include <sos2/system.h>
#include "http/tls.h"

struct device {
    char board[16];
    const char *update_url, *name;
    bool wifi;
};
/* Generated for this ABI from the same target table as the installed images. */
#include "update_targets.h"

enum { CHECK, INSTALL_SYSTEM, RESTART, ACTIONS };

/* Two releases beside three wide buttons. Both columns start and end
 * together, with the progress bar and message spanning the row below. */
enum {
    HEIGHT = USER_SURFACE_HEIGHT,
    ACTION_PITCH = CONTROL_HEIGHT + DESKTOP_GAP,
    RELEASE_HEIGHT = (ACTIONS * ACTION_PITCH - 2 * DESKTOP_GAP) / 2,
    BAR_Y = ACTIONS * ACTION_PITCH + DESKTOP_SPACE,
    BAR_HEIGHT = 10,
    STATUS_Y = BAR_Y + BAR_HEIGHT + DESKTOP_SPACE,
    STATUS_LINE = DESKTOP_TEXT_HEIGHT + DESKTOP_GAP,
    STALL_MS = 30000,
    REDIRECTS = 5,
    HEADERS_MAX = 16384,
    URL_MAX = 2048,
};

enum job { NONE, CHECKING_SYSTEM, INSTALLING, FINISHING };

enum stage { CONNECT, HANDSHAKE, SEND, HEADERS, BODY };

/* The surface's pixels, which the desktop's columns by HEIGHT rows, where
 * it lays out, spread over (sos2/graphics.h). */
static uint32_t *pixels;
static struct framebuffer screen;
static int content_width, button_x;

static void measure(void) {
    unsigned width = sos2_surface_width(), height = sos2_surface_height();
    pixels = calloc((size_t)width * height, 4);
    if (!pixels) exit(1);
    screen = gfx_surface(pixels, width, height, HEIGHT);
    content_width = (int)screen.columns - 2 * DESKTOP_MARGIN;
    button_x = DESKTOP_MARGIN + content_width - WIDE_BUTTON;
}

static struct user_update_info info;
static const struct device *device;
static char available[48], status[128];
static uint32_t available_size;
static bool system_checked, status_warning;
static enum job job;
static int pressed = -1;
static uint64_t drawn_at;

/* The download: one HTTPS/1.1 request at a time, Connection: close. */
static struct {
    enum stage stage;
    char host[USER_NET_HOST_MAX + 1], path[URL_MAX];
    unsigned port, redirects;
    int handle;
    bool tls;
    mbedtls_ssl_context ssl;
    char request[URL_MAX + 512];
    size_t request_size, sent;
    char headers[HEADERS_MAX + 1];
    size_t header_size;
    long long length; /* of the body, or -1 for chunked */
    long long chunk;  /* data and CRLF left in this chunk, or -1 while reading a line */
    size_t line_size, trailer_size;
    bool trailers;
    uint64_t body, activity;
} net = {.handle = -1};

/* A file's first 4 KiB, then the rest in kernel-sized pieces. */
static unsigned char head[USER_UPDATE_HEADER], checked_system[USER_UPDATE_HEADER],
    piece[USER_UPDATE_WRITE_MAX];
static size_t head_used, piece_used;
static bool begun;
static uint32_t total;

static uint64_t milliseconds(void) { return (uint64_t)mbedtls_ms_time(); }

static mbedtls_ssl_config tls_config;

/* --- What is installed and what is published. */

static bool installs(void) { return info.flags & USER_UPDATE_INSTALLS; }

static void refresh_info(void) {
    (void)sos2_update(USER_UPDATE_INFO, &info, 0);
}

static void megabytes(char *out, size_t size, uint64_t bytes) {
    unsigned tenths = (unsigned)((bytes + 50000) / 100000);
    snprintf(out, size, "%u.%u MB", tenths / 10, tenths % 10);
}

/* --- Drawing. */

/* The desktop's pixels x, y, width by height: the surface's that they fill. */
static void present(int x, int y, int width, int height) {
    if (x < 0 || y < 0 || width <= 0 || height <= 0) return;
    uint32_t x0 = gfx_pixel_x(&screen, (uint32_t)x), y0 = gfx_pixel_y(&screen, (uint32_t)y),
             x1 = gfx_pixel_x(&screen, (uint32_t)x + (uint32_t)width),
             y1 = gfx_pixel_y(&screen, (uint32_t)y + (uint32_t)height);
    if (x1 > screen.width) x1 = screen.width;
    if (y1 > screen.height) y1 = screen.height;
    if (x1 <= x0 || y1 <= y0) return;
    struct user_surface_rect changed = {x0, y0, x1 - x0, y1 - y0};
    (void)sos2_surface_present(pixels, 0, &changed, 1);
}

static bool busy(void) { return job != NONE; }

static bool download_mode(void) { return !installs() && (info.flags & USER_UPDATE_DOWNLOAD_MODE); }

static bool enabled(int target) {
    if (busy()) return false;
    if (target == INSTALL_SYSTEM) return download_mode() || (system_checked && installs());
    return target == RESTART || (target == CHECK && device->update_url);
}

static int target_y(int target) { return DESKTOP_GAP + target * ACTION_PITCH; }

static const char *target_label(int target) {
    if (target == CHECK) return "CHECK FOR UPDATES";
    if (target == RESTART) return "RESTART";
    if (download_mode()) return "DOWNLOAD MODE";
    return system_checked && !strcmp(available, info.release) ? "REINSTALL" : "INSTALL SYSTEM";
}

static void render_target(int target) {
    uint32_t fill = DESKTOP_BUTTON, ink = DESKTOP_TEXT;
    if (!enabled(target)) {
        fill = DESKTOP_DISABLED;
        ink = DESKTOP_MUTED;
    } else if (pressed == target) fill = DESKTOP_PRESSED;
    else if (target == RESTART && (info.flags & USER_UPDATE_RESTART_DUE)) {
        fill = DESKTOP_ACCENT;
        ink = DESKTOP_BACKGROUND;
    }
    desktop_button(&screen, button_x, target_y(target), WIDE_BUTTON, target_label(target), fill,
                   ink);
}

/* Wrap at a space where possible. Clear and present all the old lines
 * when a shorter message replaces a longer one. */
static int render_status(void) {
    static int previous_height;
    for (int line = 0; line < previous_height; line += STATUS_LINE)
        desktop_clear_line(&screen, DESKTOP_MARGIN, STATUS_Y + line, content_width, DESKTOP_SCALE,
                           DESKTOP_BACKGROUND);
    size_t chars = (size_t)content_width / DESKTOP_ADVANCE;
    int height = 0;
    for (const char *text = status; *text;) {
        size_t n = strlen(text);
        if (n > chars) {
            n = chars;
            while (n > chars / 2 && text[n] != ' ') --n;
            if (text[n] != ' ') n = chars;
        }
        gfx_text_within(&screen, DESKTOP_MARGIN, STATUS_Y + height, text, DESKTOP_SCALE,
                        status_warning ? DESKTOP_WARNING : DESKTOP_TEXT,
                        (unsigned)n * DESKTOP_ADVANCE);
        height += STATUS_LINE;
        text += n;
        while (*text == ' ') ++text;
    }
    int changed = height > previous_height ? height : previous_height;
    previous_height = height;
    return changed;
}

/* A download, then a system's boot-image write and read-back, as a fraction
 * of the bar. */
static void render_bar(void) {
    gfx_rect(&screen, DESKTOP_MARGIN, BAR_Y, content_width, BAR_HEIGHT, DESKTOP_PANEL);
    uint64_t done = 0, all = 0;
    if (job == INSTALLING) {
        done = net.body;
        all = total;
    } else if (job == FINISHING &&
               (info.state == USER_UPDATE_WRITING || info.state == USER_UPDATE_CHECKING)) {
        done = info.done;
        all = info.total;
    } else if (job == FINISHING || info.state == USER_UPDATE_DONE) {
        done = all = 1;
    }
    if (all) {
        int width = (int)(content_width * (done > all ? all : done) / all);
        gfx_rect(&screen, DESKTOP_MARGIN, BAR_Y, width, BAR_HEIGHT, DESKTOP_ACCENT);
    }
}

static void render_system(void) {
    int width = content_width - WIDE_BUTTON - DESKTOP_SPACE;
    const char *running = info.release[0] ? info.release : "Unknown release";
    desktop_info(&screen, DESKTOP_MARGIN, DESKTOP_GAP, width, RELEASE_HEIGHT,
                 "RUNNING RELEASE", running, NULL);
    char size[16];
    const char *value, *detail = NULL;
    if (job == CHECKING_SYSTEM) value = "Checking...";
    else if (system_checked) {
        value = available;
        megabytes(size, sizeof(size), available_size);
        detail = size;
    } else value = device->update_url ? "Not checked yet" : "No online system updates";
    desktop_info(&screen, DESKTOP_MARGIN, RELEASE_HEIGHT + 2 * DESKTOP_GAP, width, RELEASE_HEIGHT,
                 "AVAILABLE RELEASE", value, detail);
}

static void render(void) {
    gfx_rect(&screen, 0, 0, (int)screen.columns, HEIGHT, DESKTOP_BACKGROUND);
    render_system();
    for (int i = 0; i < ACTIONS; ++i) render_target(i);
    render_status();
    render_bar();
    (void)sos2_surface_present(pixels, 0, 0, 0);
    drawn_at = milliseconds();
}

/* Status and bar, at most five times a second unless forced. */
static void render_progress(bool force) {
    if (!force && milliseconds() - drawn_at < 200) return;
    int height = render_status();
    render_bar();
    const int left = DESKTOP_INK_LEFT * DESKTOP_SCALE;
    present(DESKTOP_MARGIN - left, BAR_Y, content_width + left, STATUS_Y + height - BAR_Y);
    drawn_at = milliseconds();
}

static void say(bool warning, const char *format, ...) __attribute__((format(printf, 2, 3)));

static void say(bool warning, const char *format, ...) {
    va_list args;
    va_start(args, format);
    vsnprintf(status, sizeof(status), format, args);
    va_end(args);
    status_warning = warning;
}

/* --- The request. */

static void close_connection(void) {
    if (net.tls) mbedtls_ssl_free(&net.ssl);
    net.tls = false;
    if (net.handle >= 0) sos2_net_close(net.handle);
    net.handle = -1;
}

/* Close this request and cancel any partial install. */
static void stop(bool warning, const char *text) {
    close_connection();
    if (begun && job == INSTALLING) (void)sos2_update(USER_UPDATE_CANCEL, 0, 0);
    begun = false;
    refresh_info();
    say(warning, "%s", text);
    if (job == CHECKING_SYSTEM && warning) system_checked = false;
    job = NONE;
    render();
}

/* Ends a job the kernel refused, with its reason when it gave one. */
static void refused(const char *text) {
    refresh_info();
    char reason[sizeof(info.message)];
    snprintf(reason, sizeof(reason), "%s",
             info.state == USER_UPDATE_FAILED && info.message[0] ? info.message : text);
    stop(true, reason);
}

static bool set_path(const char *path) {
    size_t length = strcspn(path, "#");
    if (length >= sizeof(net.path)) return false;
    for (size_t i = 0; i < length; ++i)
        if ((unsigned char)path[i] <= ' ' || path[i] == 127) return false;
    memcpy(net.path, path, length);
    net.path[length] = 0;
    return true;
}

/* https://host[:port][/path][?query] only. */
static bool parse_url(const char *url) {
    if (strncmp(url, "https://", 8)) return false;
    const char *host = url + 8, *end = host + strcspn(host, "/:?#");
    size_t length = (size_t)(end - host);
    if (!length || length > USER_NET_HOST_MAX) return false;
    for (size_t i = 0; i < length; ++i)
        if ((unsigned char)host[i] <= ' ' || (unsigned char)host[i] >= 127 || host[i] == '@')
            return false;
    unsigned port = 443;
    const char *path = end;
    if (*path == ':') {
        ++path;
        if (*path < '0' || *path > '9') return false;
        unsigned value = 0;
        while (*path >= '0' && *path <= '9') {
            value = value * 10 + (unsigned)(*path++ - '0');
            if (value > 65535) return false;
        }
        if (!value) return false;
        port = value;
    }
    if (*path && *path != '/' && *path != '?' && *path != '#') return false;
    char next_path[URL_MAX];
    const char *source = !*path || *path == '#' ? "/" : path;
    size_t path_len = strcspn(source, "#");
    bool prepend = source[0] == '?';
    if (path_len + (size_t)prepend >= sizeof(next_path)) return false;
    if (prepend) next_path[0] = '/';
    memcpy(next_path + prepend, source, path_len);
    next_path[path_len + prepend] = 0;
    if (!set_path(next_path)) return false;
    memcpy(net.host, host, length);
    net.host[length] = 0;
    net.port = port;
    return true;
}

static bool open_request(void) {
    close_connection();
    char port[7] = "";
    if (net.port != 443) snprintf(port, sizeof(port), ":%u", net.port);
    net.request_size =
        (size_t)snprintf(net.request, sizeof(net.request),
                         "GET %s HTTP/1.1\r\nHost: %s%s\r\nUser-Agent: SOS2-Update/1.0\r\n"
                         "Accept: */*\r\nAccept-Encoding: identity\r\nConnection: close\r\n\r\n",
                         net.path, net.host, port);
    if (net.request_size >= sizeof(net.request)) return false;
    net.sent = net.header_size = net.line_size = 0;
    net.body = 0;
    net.length = 0;
    net.chunk = -1;
    net.trailers = false;
    net.trailer_size = 0;
    net.activity = milliseconds();
    net.handle = sos2_net_open(net.host, net.port);
    if (net.handle < 0) return false;
    mbedtls_ssl_init(&net.ssl);
    net.tls = true;
    if (mbedtls_ssl_setup(&net.ssl, &tls_config) || mbedtls_ssl_set_hostname(&net.ssl, net.host))
        return false;
    mbedtls_ssl_set_bio(&net.ssl, &net.handle, tls_send, tls_receive, 0);
    net.stage = CONNECT;
    return true;
}

static bool network_ready(void) {
    int flags = sos2_net_status(0, NULL);
    if (flags < 0 || !(flags & USER_NET_ADDRESS)) {
        say(true, "%s", device->wifi ? "Connect to Wi-Fi first" : "Connect to a network first");
        render();
        return false;
    }
    /* An unset clock cannot turn certificate date checks off. */
    if (time(0) < 1735689600) {
        say(true, "No network time yet; try again soon");
        render();
        return false;
    }
    say(false, "Securing the connection...");
    render();
    static bool ready;
    if (!ready) ready = tls_configure(&tls_config, false);
    if (!ready) {
        say(true, "Secure connections unavailable");
        render();
        return false;
    }
    return true;
}

/* Checks the published release's header, or installs its size bytes. */
static void start(enum job next, uint32_t size) {
    if (!network_ready()) return;
    job = next;
    total = size;
    head_used = piece_used = 0;
    begun = false;
    net.redirects = 0;
    if (!parse_url(device->update_url) || !open_request()) {
        stop(true, "Cannot reach the server");
        return;
    }
    say(false, "Connecting to %s...", net.host);
    render();
}

/* The system update's header (struct user_update_header in
 * sdk/include/user_abi.h) names it: its magic, board, release, boot bounds,
 * size and CRC-32. The kernel verifies the full image hash when installing. */
static bool read_system_header(void) {
    struct user_update_header h;
    memcpy(&h, head, sizeof(h));
    if (!user_update_valid(&h) || memcmp(h.board, device->board, sizeof(h.board)) ||
        (net.length >= 0 && net.length != h.total_size))
        return false;
    memcpy(available, h.release, sizeof(available));
    available_size = h.total_size;
    return true;
}

static bool write_piece(void) {
    if (!piece_used) return true;
    int result = sos2_update(USER_UPDATE_WRITE, piece, (uint32_t)piece_used);
    piece_used = 0;
    return result == 0;
}

/* Finish checking the available system release. */
static void header_done(void) {
    if (!read_system_header()) {
        stop(true, "Not an SOS2 update for this device");
        return;
    }
    system_checked = true;
    memcpy(checked_system, head, sizeof(head));
    stop(false, !strcmp(available, info.release) ? "System is up to date" :
                installs() ? "System update available" : "Start the installed system to update");
}

static bool deliver(const unsigned char *p, size_t n) {
    if (job == INSTALLING && n > total - net.body) {
        stop(true, "Download exceeds the checked size");
        return false;
    }
    net.body += n;
    net.activity = milliseconds();
    if (head_used < sizeof(head)) {
        size_t take = sizeof(head) - head_used < n ? sizeof(head) - head_used : n;
        memcpy(head + head_used, p, take);
        head_used += take;
        p += take;
        n -= take;
        if (head_used < sizeof(head)) return true;
        if (job == CHECKING_SYSTEM) {
            header_done();
            return false;
        }
        /* Install only the release the user just checked. */
        if (memcmp(head, checked_system, sizeof(head))) {
            stop(true, "The published file changed; check again");
            return false;
        }
        if (sos2_update(USER_UPDATE_BEGIN, head, sizeof(head))) {
            refused("The system refused the file");
            return false;
        }
        begun = true;
    }
    while (n) {
        size_t take = sizeof(piece) - piece_used < n ? sizeof(piece) - piece_used : n;
        memcpy(piece + piece_used, p, take);
        piece_used += take;
        p += take;
        n -= take;
        if (piece_used == sizeof(piece) && !write_piece()) {
            refused("Update failed");
            return false;
        }
    }
    char done[16], all[16];
    megabytes(done, sizeof(done), net.body);
    megabytes(all, sizeof(all), total);
    say(false, "Downloading %s of %s...", done, all);
    render_progress(false);
    return true;
}

/* The whole body arrived. */
static void body_done(void) {
    close_connection();
    if (!begun || net.body != total) {
        stop(true, "Download ended early; try again");
        return;
    }
    if (!write_piece()) {
        refused("Update failed");
        return;
    }
    job = FINISHING;
    say(false, "Checking the download...");
    render_progress(true);
}

/* Size and trailer lines reuse the response header buffer. The empty line
 * after the trailers completes the body, including when there are none. */
static bool deliver_chunked(const unsigned char *p, size_t n) {
    while (n) {
        if (net.chunk < 0) {
            unsigned char c = *p++;
            --n;
            if (net.trailers && ++net.trailer_size > HEADERS_MAX) goto damaged;
            if (c != '\n') {
                if (net.line_size == HEADERS_MAX || (c < ' ' && c != '\r' && c != '\t') ||
                    c == 127 || (net.line_size && net.headers[net.line_size - 1] == '\r'))
                    goto damaged;
                net.headers[net.line_size++] = (char)c;
                continue;
            }
            if (!net.line_size || net.headers[net.line_size - 1] != '\r') goto damaged;
            net.headers[net.line_size - 1] = 0;
            net.line_size = 0;
            if (net.trailers) {
                if (!net.headers[0]) {
                    if (n) goto damaged;
                    body_done();
                    return false;
                }
                char *colon = strchr(net.headers, ':');
                if (!colon || colon == net.headers) goto damaged;
                continue;
            }
            char *end = net.headers + strspn(net.headers, "0123456789abcdefABCDEF");
            if (end == net.headers || (*end && *end != ';')) goto damaged;
            unsigned long long size = strtoull(net.headers, NULL, 16);
            if (size > 0x7fffffff) goto damaged;
            if (!size) net.trailers = true;
            else net.chunk = (long long)size + 2;
            continue;
        }
        size_t take = 1;
        if (net.chunk > 2) {
            take = (size_t)(net.chunk - 2) < n ? (size_t)(net.chunk - 2) : n;
            if (!deliver(p, take)) return false;
        } else if (*p != (net.chunk == 2 ? '\r' : '\n')) goto damaged;
        net.chunk -= (long long)take;
        p += take;
        n -= take;
        if (!net.chunk) net.chunk = -1;
    }
    return true;
damaged:
    stop(true, "Server reply damaged");
    return false;
}

static bool receive_body(const unsigned char *p, size_t n) {
    if (net.length < 0) return deliver_chunked(p, n);
    if (n > (uint64_t)net.length - net.body) {
        stop(true, "Server sent too much");
        return false;
    }
    if (n && !deliver(p, n)) return false;
    if (net.body == (uint64_t)net.length) {
        body_done();
        return false;
    }
    return true;
}

enum header_result { FIELD_ABSENT, FIELD_PRESENT, FIELD_INVALID };

static enum header_result header_value(const char *name, char *out, size_t size) {
    size_t length = strlen(name);
    bool found = false;
    for (const char *line = strstr(net.headers, "\r\n"); line && line[2];) {
        const char *field = line + 2;
        const char *eol = strstr(field, "\r\n");
        if (!eol) return FIELD_INVALID;
        line = eol;
        if (strncasecmp(field, name, length) || field[length] != ':') continue;
        const char *value = field + length + 1;
        while (value < eol && (*value == ' ' || *value == '\t')) ++value;
        size_t n = (size_t)(eol - value);
        while (n && (value[n - 1] == ' ' || value[n - 1] == '\t')) --n;
        if (n >= size) return FIELD_INVALID;
        for (size_t i = 0; i < n; ++i)
            if (value[i] == '\r' || value[i] == '\n') return FIELD_INVALID;
        if (found) {
            /* Repeated Content-Length is unambiguous only when the values match. */
            if (strcmp(name, "content-length") || strlen(out) != n || memcmp(out, value, n))
                return FIELD_INVALID;
            continue;
        }
        memcpy(out, value, n);
        out[n] = 0;
        found = true;
    }
    return found ? FIELD_PRESENT : FIELD_ABSENT;
}

/* The status line and headers are complete: redirect, fail, or read the body. */
static bool begin_body(const unsigned char *rest, size_t n) {
    const char *h = net.headers;
    const char *status_end = strstr(h, "\r\n");
    if (!status_end || status_end - h < 12 || strncmp(h, "HTTP/1.", 7) ||
        (h[7] != '0' && h[7] != '1') || h[8] != ' ' || h[9] < '0' || h[9] > '9' || h[10] < '0' ||
        h[10] > '9' || h[11] < '0' || h[11] > '9' || (h[12] != ' ' && h[12] != '\r')) {
        stop(true, "Server reply is not HTTP");
        return false;
    }
    for (const char *p = h; *p; ++p)
        if ((*p == '\r' && p[1] != '\n') || (*p == '\n' && (p == h || p[-1] != '\r'))) {
            stop(true, "Server reply damaged");
            return false;
        }
    int code = (h[9] - '0') * 100 + (h[10] - '0') * 10 + (h[11] - '0');
    if (code == 301 || code == 302 || code == 303 || code == 307 || code == 308) {
        static char location[URL_MAX + 1];
        if (++net.redirects > REDIRECTS ||
            header_value("location", location, sizeof(location)) != FIELD_PRESENT) {
            stop(true, "Too many redirects");
            return false;
        }
        /* A path keeps the host; anything else must be HTTPS. */
        if (location[0] == '/' && location[1] != '/') {
            if (!set_path(location)) {
                stop(true, "Invalid redirect path");
                return false;
            }
        } else if (!parse_url(location)) {
            stop(true, "Redirect leaves HTTPS");
            return false;
        }
        if (!open_request()) stop(true, "Cannot follow the redirect");
        return false;
    }
    if (code != 200) {
        char text[64];
        snprintf(text, sizeof(text),
                 code == 404 ? "Nothing is published there yet (HTTP 404)."
                             : "The update server answered HTTP %d.",
                 code);
        stop(true, text);
        return false;
    }
    char value[64], transfer[64], length[64];
    enum header_result encoding = header_value("content-encoding", value, sizeof(value));
    enum header_result framing = header_value("transfer-encoding", transfer, sizeof(transfer));
    enum header_result declared = header_value("content-length", length, sizeof(length));
    if (encoding == FIELD_INVALID || framing == FIELD_INVALID || declared == FIELD_INVALID ||
        (framing == FIELD_PRESENT && declared == FIELD_PRESENT)) {
        stop(true, "Server reply damaged");
        return false;
    }
    if (encoding == FIELD_PRESENT && strcasecmp(value, "identity")) {
        stop(true, "Server compressed the file");
        return false;
    }
    if (framing == FIELD_PRESENT) {
        if (strcasecmp(transfer, "chunked")) {
            stop(true, "Unsupported server reply");
            return false;
        }
        net.length = -1;
    } else if (declared == FIELD_PRESENT) {
        char *end;
        errno = 0;
        net.length = strtoll(length, &end, 10);
        if (*length < '0' || *length > '9' || *end || errno == ERANGE ||
            net.length < (long long)sizeof(head)) {
            stop(true, "Server file too short");
            return false;
        }
    } else {
        stop(true, "Server sent no length");
        return false;
    }
    net.stage = BODY;
    return receive_body(rest, n);
}

static void fail_tls(int result, const char *what) {
    char text[96];
    uint32_t flags = net.tls ? mbedtls_ssl_get_verify_result(&net.ssl) : 0;
    if (flags && flags != (uint32_t)-1)
        snprintf(text, sizeof(text), "The update server's certificate failed (%#lx).",
                 (unsigned long)flags);
    else snprintf(text, sizeof(text), "%s (%d).", what, result);
    stop(true, text);
}

/* One bounded step of the request; true when it may do more at once. */
static bool step_request(void) {
    if (milliseconds() - net.activity > STALL_MS) {
        stop(true, "Connection stalled; try again");
        return false;
    }
    if (net.stage == CONNECT) {
        struct user_net_status state;
        if (sos2_net_status(net.handle, &state) || state.state == USER_NET_FAILED) {
            stop(true, "Cannot reach the server");
            return false;
        }
        if (state.state != USER_NET_CONNECTED) return false;
        net.stage = HANDSHAKE;
        net.activity = milliseconds();
    }
    if (net.stage == HANDSHAKE) {
        int result = mbedtls_ssl_handshake(&net.ssl);
        if (tls_waiting(result)) return false;
        if (result) {
            fail_tls(result, "The secure connection failed");
            return false;
        }
        net.stage = SEND;
        net.activity = milliseconds();
    }
    if (net.stage == SEND) {
        while (net.sent < net.request_size) {
            int result = mbedtls_ssl_write(&net.ssl, (const unsigned char *)net.request + net.sent,
                                           net.request_size - net.sent);
            if (tls_waiting(result)) return false;
            if (result <= 0) {
                fail_tls(result, "Sending the request failed");
                return false;
            }
            net.sent += (size_t)result;
        }
        net.stage = HEADERS;
        net.activity = milliseconds();
    }
    static unsigned char buffer[16384];
    int result = mbedtls_ssl_read(&net.ssl, buffer, sizeof(buffer));
    if (tls_waiting(result)) return false;
    if (result == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) return true;
    if (result == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || result == 0) {
        if (net.stage == BODY && net.length >= 0 && net.body == (uint64_t)net.length) body_done();
        else stop(true, "Connection closed early");
        return false;
    }
    if (result < 0) {
        fail_tls(result, "The connection failed");
        return false;
    }
    net.activity = milliseconds();
    const unsigned char *p = buffer;
    size_t n = (size_t)result;
    if (net.stage == HEADERS) {
        size_t take = HEADERS_MAX - net.header_size < n ? HEADERS_MAX - net.header_size : n;
        memcpy(net.headers + net.header_size, p, take);
        size_t before = net.header_size;
        net.header_size += take;
        net.headers[net.header_size] = 0;
        char *end = strstr(net.headers, "\r\n\r\n");
        if (!end) {
            if (memchr(net.headers + before, 0, take)) {
                stop(true, "Server reply damaged");
                return false;
            }
            if (net.header_size == HEADERS_MAX) stop(true, "Server headers too long");
            return net.header_size < HEADERS_MAX;
        }
        size_t used = (size_t)(end + 4 - net.headers) - before;
        end[2] = 0; /* keep the last header's CRLF for header_value */
        return begin_body(p + used, n - used);
    }
    return receive_body(p, n);
}

/* The kernel checks, then installs; each call does a bounded part. */
static bool step_finish(void) {
    int result = sos2_update(USER_UPDATE_FINISH, 0, 0);
    refresh_info();
    if (result == -EAGAIN) {
        if (info.state == USER_UPDATE_WRITING || info.state == USER_UPDATE_CHECKING) {
            char done[16], all[16];
            megabytes(done, sizeof(done), info.done);
            megabytes(all, sizeof(all), info.total);
            say(false, "%s %s of %s; keep the %s on",
                info.state == USER_UPDATE_WRITING ? "Writing" : "Verifying", done, all,
                device->name);
        }
        render_progress(true);
        return true;
    }
    if (result) {
        refused("Update failed");
        return false;
    }
    stop(false, "Installed. Restart to use it");
    return false;
}

static bool step(void) {
    if (job == CHECKING_SYSTEM || job == INSTALLING) return step_request();
    if (job == FINISHING) return step_finish();
    return false;
}

/* --- Input. */

static int target_at(int x, int y) {
    if (x < button_x || x >= button_x + WIDE_BUTTON) return -1;
    for (int t = 0; t < ACTIONS; ++t)
        if (y >= target_y(t) && y < target_y(t) + CONTROL_HEIGHT) return t;
    return -1;
}

static void show_pressed(int target) {
    if (target == pressed) return;
    int previous = pressed;
    pressed = target;
    int both[2] = {previous, target};
    for (int i = 0; i < 2; ++i) {
        if (both[i] < 0) continue;
        render_target(both[i]);
        present(button_x, target_y(both[i]), WIDE_BUTTON, CONTROL_HEIGHT);
    }
}

static void act(int target) {
    if (!enabled(target)) return;
    if (target == CHECK) {
        start(CHECKING_SYSTEM, 0);
    } else if (target == INSTALL_SYSTEM && download_mode()) {
        say(false, "Restarting into download mode...");
        render();
        if (sos2_update(USER_UPDATE_RESTART, 0, 1)) {
            refresh_info();
            say(true, "%s", info.message[0] ? info.message : "Download mode failed");
            render();
        }
    } else if (target == INSTALL_SYSTEM) {
        start(INSTALLING, available_size);
    } else {
        say(false, "Restarting...");
        render();
        if (sos2_update(USER_UPDATE_RESTART, 0, 0)) {
            refresh_info();
            say(true, "%s", info.message[0] ? info.message : "Restart failed");
            render();
        }
    }
}

static int armed = -1;

static void handle(const struct user_event *event) {
    if (event->type == USER_EVENT_RESET || event->type == USER_EVENT_FOCUS ||
        (event->type == USER_EVENT_POINTER && (event->flags & USER_EVENT_CANCEL))) {
        armed = -1;
        show_pressed(-1);
        if ((event->type == USER_EVENT_RESET || event->type == USER_EVENT_FOCUS) &&
            (event->flags & USER_EVENT_FOCUSED)) {
            refresh_info();
            render();
        }
        return;
    }
    if (event->type != USER_EVENT_POINTER) return;
    int hit = target_at(event->x, event->y);
    if (hit >= 0 && !enabled(hit)) hit = -1;
    if (event->code == 1) {
        armed = hit;
        show_pressed(hit);
        if (hit >= 0) (void)sos2_haptic_tap();
    } else if (event->code == 2) {
        int target = armed;
        armed = -1;
        show_pressed(-1);
        if (target >= 0 && target == hit) act(target);
    } else if (event->flags & USER_EVENT_DOWN) show_pressed(hit == armed ? armed : -1);
}

int main(void) {
    measure();
    refresh_info();
    for (size_t i = 0; i < sizeof devices / sizeof devices[0]; ++i)
        if (!memcmp(info.board, devices[i].board, sizeof(info.board))) device = &devices[i];
    if (!device) return 1;
    /* What ended the last update, such as a boot image left unwritten. */
    if (info.state == USER_UPDATE_FAILED && info.message[0]) say(true, "%s", info.message);
    else if (info.flags & USER_UPDATE_RESTART_DUE) say(false, "Installed; restart to use it");
    else if (download_mode()) say(false, "Updates cannot install here yet");
    else if (!device->update_url) say(false, "Replace the system image to update this device");
    else if (!installs()) say(false, "Running from RAM. System updates cannot install");
    else say(false, "Ready");
    render();
    uint32_t wait = 0;
    for (;;) {
        struct user_event events[16];
        int count = sos2_event_read(events, 16, wait);
        for (int i = 0; i < count; ++i) handle(&events[i]);
        bool more = false;
        for (unsigned budget = 0; budget < 8 && step(); ++budget) more = true;
        wait = more ? 1000 : busy() ? 4000 : USER_THREAD_WAIT_FOREVER;
    }
}
