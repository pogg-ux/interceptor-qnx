/*
 * Technician web service (own thread, low priority). Every page and every
 * data view needs a login, except the login page itself.
 *   GET  /login, POST /login, GET /logout
 *   GET  /                    service page (dashboard, faults, black box, map, meters)
 *   GET  /api/<view>          any /dev/interceptor view as text
 *   GET  /api/blackbox        list of black-box files
 *   GET  /api/blackbox/<file> one black-box file
 *   GET  /api/report?period=day|week|month   machine report (JSON)
 *   POST /api/limits          set/clear a builder's acceptable range (login)
 *   POST /api/settings        how often reports go to Jira: day|week|month (login)
 *   POST /api/check           self-test / input walk test start-stop (login; read-only checks)
 * Nothing here can change the machine. The only things a logged-in tech can
 * change are the Interceptor's own acceptable-range settings.
 */
#include "httpd.h"
#include "views.h"
#include "web_files.h"
#include "prio.h"
#include "auth.h"
#include "blackbox.h"
#include "report.h"
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>

static int ls = -1;
static char body[VIEW_MAX];   /* web thread only */

static void send_all(int fd, const void *p, size_t n)
{
    const char *c = p;
    while (n > 0) {
        ssize_t w = send(fd, c, n, 0);
        if (w <= 0) { if (w < 0 && errno == EINTR) continue; return; }
        c += w; n -= (size_t)w;
    }
}

static const char *reason(int code)
{
    switch (code) {
    case 200: return "OK"; case 303: return "See Other"; case 400: return "Bad Request";
    case 401: return "Unauthorized"; case 404: return "Not Found"; case 405: return "Method Not Allowed";
    case 429: return "Too Many Requests"; default: return "Error";
    }
}

static void reply_x(int fd, int code, const char *type, const void *data, size_t len, const char *extra)
{
    char hdr[512];
    int h = snprintf(hdr, sizeof hdr,
        "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
        "Cache-Control: no-store\r\nX-Frame-Options: DENY\r\nX-Content-Type-Options: nosniff\r\n"
        "%sConnection: close\r\n\r\n",
        code, reason(code), type, len, extra ? extra : "");
    send_all(fd, hdr, (size_t)h);
    send_all(fd, data, len);
}
static void reply(int fd, int code, const char *type, const void *data, size_t len) { reply_x(fd, code, type, data, len, NULL); }
static void redirect(int fd, const char *to, const char *extra)
{
    char x[256];
    snprintf(x, sizeof x, "Location: %s\r\n%s", to, extra ? extra : "");
    reply_x(fd, 303, "text/plain", "", 0, x);
}

static const char *header(const char *req, const char *name)
{
    /* case-insensitive search for "\r\nName:" */
    size_t n = strlen(name);
    for (const char *p = strstr(req, "\r\n"); p; p = strstr(p + 2, "\r\n")) {
        if (!strncasecmp(p + 2, name, n) && p[2 + n] == ':') {
            const char *v = p + 3 + n;
            while (*v == ' ') v++;
            return v;
        }
        if (p[2] == '\r') break;
    }
    return NULL;
}

static void login_page(int fd, const char *msg, int code)
{
    char page[4096];
    int n = snprintf(page, sizeof page,
"<!DOCTYPE html><html lang=en><head><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>"
"<title>Interceptor - technician login</title><style>"
"body{margin:0;min-height:100vh;display:grid;place-items:center;background:#0f1417;color:#d7e0e5;font:15px/1.4 ui-monospace,Consolas,monospace}"
"form{background:#161d21;border:1px solid #253038;border-radius:10px;padding:28px;width:min(340px,90vw)}"
"h1{font-size:17px;letter-spacing:.08em;margin:0 0 4px}p{color:#7d8b93;margin:0 0 18px;font-size:13px}"
"input{width:100%%;box-sizing:border-box;padding:10px;border-radius:6px;border:1px solid #253038;background:#0f1417;color:#d7e0e5;font:inherit;margin-bottom:12px}"
"button{width:100%%;padding:10px;border-radius:6px;border:1px solid #3ecf8e;background:#163327;color:#d7e0e5;font:inherit;cursor:pointer}"
".m{color:#ff5a4e;font-size:13px;margin-bottom:12px}</style></head><body>"
"<form method=post action=/login><h1>INTERCEPTOR</h1><p>Technician service access. Read-only: nothing here can move the machine.</p>"
"%s%s%s<input type=password name=password placeholder=Password autofocus autocomplete=current-password>"
"<button>Log in</button></form></body></html>",
        msg ? "<div class=m>" : "", msg ? msg : "", msg ? "</div>" : "");
    reply(fd, code, "text/html; charset=utf-8", page, (size_t)n);
}

static int url_decode(const char *in, char *out, size_t max)
{
    size_t k = 0;
    for (const char *p = in; *p && *p != '&' && k + 1 < max; p++) {
        if (*p == '+') out[k++] = ' ';
        else if (*p == '%' && p[1] && p[2]) {
            char h[3] = { p[1], p[2], 0 };
            out[k++] = (char)strtol(h, NULL, 16);
            p += 2;
        } else out[k++] = *p;
    }
    out[k] = 0;
    return (int)k;
}

static int valid_bb_name(const char *n)
{
    if (strncmp(n, "bb_", 3)) return 0;
    size_t L = strlen(n);
    if (L < 8 || L > 80 || strcmp(n + L - 4, ".txt")) return 0;
    for (size_t i = 0; i < L - 4; i++) {
        char c = n[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) return 0;
    }
    return 1;
}

static int cmp_desc(const void *a, const void *b) { return strcmp(*(char *const *)b, *(char *const *)a); }

static void blackbox_list(int fd)
{
    DIR *d = opendir(blackbox_dir());
    size_t len = 0;
    char *names[512];
    int n = 0;
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) && n < 512)
            if (valid_bb_name(e->d_name)) names[n++] = strdup(e->d_name);
        closedir(d);
    }
    qsort(names, n, sizeof names[0], cmp_desc);
    for (int i = 0; i < n; i++) {
        if (len + strlen(names[i]) + 2 < sizeof body) len += (size_t)snprintf(body + len, sizeof body - len, "%s\n", names[i]);
        free(names[i]);
    }
    reply(fd, 200, "text/plain; charset=utf-8", body, len);
}

static void blackbox_file(int fd, const char *name)
{
    if (!valid_bb_name(name)) { reply(fd, 404, "text/plain", "not found\n", 10); return; }
    char path[400];
    snprintf(path, sizeof path, "%s/%s", blackbox_dir(), name);
    FILE *f = fopen(path, "rb");
    if (!f) { reply(fd, 404, "text/plain", "not found\n", 10); return; }
    static char fbuf[512 * 1024];
    size_t n = fread(fbuf, 1, sizeof fbuf, f);
    fclose(f);
    reply(fd, 200, "text/plain; charset=utf-8", fbuf, n);
}

static void handle(int fd)
{
    struct timeval tv = { 2, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    static char req[8192];
    ssize_t n = 0, got;
    while ((size_t)n < sizeof req - 1 && (got = recv(fd, req + n, sizeof req - 1 - (size_t)n, 0)) > 0) {
        n += got;
        req[n] = 0;
        char *end = strstr(req, "\r\n\r\n");
        if (end) {                                   /* have headers: body complete? */
            const char *cl = header(req, "Content-Length");
            long want = cl ? atol(cl) : 0;
            if (want < 0 || want > 2048) break;
            if (n - (end + 4 - req) >= want) break;
        }
    }
    if (n <= 0) return;
    req[n] = 0;
    char method[8], path[160];
    if (sscanf(req, "%7s %159s", method, path) != 2) return;
    const char *cookie = header(req, "Cookie");

    /* --- public --- */
    if (!strcmp(path, "/login")) {
        if (!strcmp(method, "GET")) { login_page(fd, NULL, 200); return; }
        if (!strcmp(method, "POST")) {
            const char *b = strstr(req, "\r\n\r\n");
            const char *pw = b ? strstr(b + 4, "password=") : NULL;
            char pass[128] = "";
            if (pw) url_decode(pw + 9, pass, sizeof pass);
            char tok[40];
            int r = auth_login(pass, tok, sizeof tok);
            memset(pass, 0, sizeof pass);
            if (r == -2) { login_page(fd, "Too many tries. Wait a minute.", 429); return; }
            if (r != 0)  { login_page(fd, "Wrong password.", 401); return; }
            char ck[160];
            snprintf(ck, sizeof ck, "Set-Cookie: icpt_session=%s; Path=/; HttpOnly; SameSite=Strict; Max-Age=28800\r\n", tok);
            redirect(fd, "/", ck);
            return;
        }
    }
    if (!strcmp(path, "/logout")) {
        auth_logout(cookie);
        redirect(fd, "/login", "Set-Cookie: icpt_session=; Path=/; Max-Age=0\r\n");
        return;
    }
    if (!strcmp(method, "POST") && !strcmp(path, "/api/check")) {
        /* Technician checks: self-test, input walk test. Both only read. */
        if (!auth_session_ok(cookie)) { reply(fd, 401, "text/plain", "login required\n", 15); return; }
        const char *xr = header(req, "X-Interceptor");
        if (!xr || strncmp(xr, "1", 1)) { reply(fd, 400, "text/plain", "bad request\n", 12); return; }
        const char *b = strstr(req, "\r\n\r\n");
        const char *p = b ? strstr(b + 4, "action=") : NULL;
        char v[24] = "";
        if (p) url_decode(p + 7, v, sizeof v);
        const char *c = !strcmp(v, "selftest") ? "\x01" "check selftest" : !strcmp(v, "walk-start") ? "\x01" "check walk start"
                      : !strcmp(v, "walk-stop") ? "\x01" "check walk stop" : NULL;
        if (!c) { reply(fd, 400, "text/plain", "bad request\n", 12); return; }
        views_push_cmd(c);
        reply(fd, 200, "text/plain", "ok\n", 3);
        return;
    }
    if (!strcmp(method, "POST") && !strcmp(path, "/api/settings")) {
        /* Owner setting: how often finished reports go to Jira (monthly is the minimum). */
        if (!auth_session_ok(cookie)) { reply(fd, 401, "text/plain", "login required\n", 15); return; }
        const char *xr = header(req, "X-Interceptor");
        if (!xr || strncmp(xr, "1", 1)) { reply(fd, 400, "text/plain", "bad request\n", 12); return; }
        const char *b = strstr(req, "\r\n\r\n");
        const char *p = b ? strstr(b + 4, "report_every=") : NULL;
        char v[16] = "";
        if (p) url_decode(p + 13, v, sizeof v);
        if (strcmp(v, "day") && strcmp(v, "week") && strcmp(v, "month")) { reply(fd, 400, "text/plain", "bad request\n", 12); return; }
        char cmd[40];
        snprintf(cmd, sizeof cmd, "\x01report-every %s", v);
        views_push_cmd(cmd);
        reply(fd, 200, "text/plain", "ok\n", 3);
        return;
    }
    if (!strcmp(method, "POST") && !strcmp(path, "/api/limits")) {
        /* The only setting a technician can change: the builder's acceptable
         * ranges, stored by the Interceptor. Never anything on the machine. */
        if (!auth_session_ok(cookie)) { reply(fd, 401, "text/plain", "login required\n", 15); return; }
        const char *xr = header(req, "X-Interceptor");
        if (!xr || strncmp(xr, "1", 1)) { reply(fd, 400, "text/plain", "bad request\n", 12); return; }
        const char *b = strstr(req, "\r\n\r\n");
        b = b ? b + 4 : "";
        char key[96] = "", mn[32] = "-", mx[32] = "-", note[96] = "", action[16] = "set";
        const char *p;
        if ((p = strstr(b, "key=")))    url_decode(p + 4, key, sizeof key);
        if ((p = strstr(b, "min=")))    url_decode(p + 4, mn, sizeof mn);
        if ((p = strstr(b, "max=")))    url_decode(p + 4, mx, sizeof mx);
        if ((p = strstr(b, "note=")))   url_decode(p + 5, note, sizeof note);
        if ((p = strstr(b, "action="))) url_decode(p + 7, action, sizeof action);
        if (!mn[0]) strcpy(mn, "-");
        if (!mx[0]) strcpy(mx, "-");
        for (char *c = key; *c; c++) if (*c == ' ') *c = '_';
        char cmd[260];
        if (!strcmp(action, "clear")) snprintf(cmd, sizeof cmd, "\x01unlimit %s", key);
        else snprintf(cmd, sizeof cmd, "\x01limit %s %s %s %s", key, mn, mx, note);
        views_push_cmd(cmd);
        reply(fd, 200, "text/plain", "ok\n", 3);
        return;
    }
    if (strcmp(method, "GET")) { reply(fd, 405, "text/plain", "read-only\n", 10); return; }
    for (size_t i = 0; i < sizeof WEB_FILES / sizeof WEB_FILES[0]; i++)
        if (strcmp(WEB_FILES[i].path, "/") && !strcmp(path, WEB_FILES[i].path)) {   /* icon, manifest, sw */
            reply(fd, 200, WEB_FILES[i].type, WEB_FILES[i].data, WEB_FILES[i].len);
            return;
        }

    /* --- everything else needs a login --- */
    if (!auth_session_ok(cookie)) {
        if (!strncmp(path, "/api/", 5)) reply(fd, 401, "text/plain", "login required\n", 15);
        else redirect(fd, "/login", NULL);
        return;
    }
    if (!strncmp(path, "/api/report", 11)) {
        const char *q = strstr(path, "period=");
        enum view_id v = !q ? VIEW_REPORT_DAY : !strncmp(q + 7, "month", 5) ? VIEW_REPORT_MONTH
                       : !strncmp(q + 7, "week", 4) ? VIEW_REPORT_WEEK : VIEW_REPORT_DAY;
        size_t len = views_get(v, body, sizeof body);     /* built by the main loop once a minute */
        reply(fd, 200, "application/json", body, len);
        return;
    }
    if (!strcmp(path, "/api/blackbox")) { blackbox_list(fd); return; }
    if (!strncmp(path, "/api/blackbox/", 14)) { blackbox_file(fd, path + 14); return; }
    if (!strncmp(path, "/api/", 5)) {
        for (int v = 0; v < VIEW_N; v++) {
            if (strcmp(path + 5, VIEW_NAMES[v])) continue;
            size_t len = views_get((enum view_id)v, body, sizeof body);
            reply(fd, 200, v == VIEW_MAPJSON ? "application/json" : "text/plain; charset=utf-8", body, len);
            return;
        }
    }
    if (!strcmp(path, "/") || !strncmp(path, "/?", 2)) {
        reply(fd, 200, WEB_FILES[0].type, WEB_FILES[0].data, WEB_FILES[0].len);
        return;
    }
    reply(fd, 404, "text/plain", "not found\n", 10);
}

static void *server(void *arg)
{
    (void)arg;
    prio_set(PRIO_WEB);
    for (;;) {
        int c = accept(ls, NULL, NULL);
        if (c < 0) { if (errno == EINTR) continue; usleep(100000); continue; }
        handle(c);
        close(c);
    }
    return NULL;
}

int httpd_start(int port, char *why, unsigned long why_len)
{
    ls = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(ls, (struct sockaddr *)&a, sizeof a) < 0 || listen(ls, 8) < 0) {
        snprintf(why, why_len, "technician web: can't listen on :%d (%s)", port, strerror(errno));
        close(ls);
        return -1;
    }
    pthread_t t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t, &at, server, NULL) != 0) {
        snprintf(why, why_len, "technician web: thread failed");
        return -1;
    }
    pthread_attr_destroy(&at);
    snprintf(why, why_len, "technician web page on :%d (login required, read-only)", port);
    return 0;
}
