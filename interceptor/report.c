#include "report.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

int meters_values(const char **names, double *values, int max);   /* meters.c */

#define ROWS 160
#define ALERTS 64
#define METERS 16

struct row { char key[96], label[140], unit[8]; unsigned long n; double sum, mn, mx, expected, lo, hi, smin, smax; };
struct alert { char code[24], sev[8]; unsigned long n; };
struct day {
    char date[16];                               /* YYYY-MM-DD local */
    struct row r[ROWS]; int nr;
    struct alert a[ALERTS]; int na;
    char mname[METERS][32]; double mstart[METERS], mend[METERS]; int nm;
    int st_runs; char st_last[6], st_worst[6], st_failed[160];   /* self-tests that day */
};

/* Shift handover: what happened this shift and last shift. */
struct shift {
    time_t start, end;
    char mname[METERS][32]; double mstart[METERS], mend[METERS]; int nm;
    struct alert a[ALERTS]; int na;
    char st_last[6];
};
static struct shift sh_cur, sh_prev;
static int shift_hours[4] = { 6, 14, 22, -1 };

static char dir[200];
static struct day cur;
static time_t last_save;
static char every[8] = "month";        /* owner setting: how often reports go to Jira */
static unsigned long outbox_seq;

/* Test hook only: INTERCEPTOR_TEST_CLOCK_FILE holds a number of seconds to add
 * to the clock, so the day/week/month rollover can be tested quickly. */
static time_t rnow(void)
{
    time_t t = time(NULL);
    const char *f = getenv("INTERCEPTOR_TEST_CLOCK_FILE");
    if (f) { FILE *x = fopen(f, "r"); if (x) { long off = 0; if (fscanf(x, "%ld", &off) == 1) t += off; fclose(x); } }
    return t;
}

const char *report_dir(void) { return dir; }

unsigned long report_outbox_seq(void) { return outbox_seq; }
static size_t build_range(const char *period, time_t end, int days, char *out, size_t max);
static void shift_load(void);
static void shift_tick(time_t now);
static void shift_save(void);

static void today(char *out, size_t n, time_t t)
{
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(out, n, "%Y-%m-%d", &tm);
}
static void day_path(char *out, size_t n, const char *date)
{
    char d[16]; int k = 0;
    for (const char *c = date; *c && k < 15; c++) if (*c != '-') d[k++] = *c;
    d[k] = 0;
    snprintf(out, n, "%s/day_%s.txt", dir, d);
}

static void meters_now(double *vals, int *n, char names[][32])
{
    const char *nm[METERS]; double v[METERS];
    int k = meters_values(nm, v, METERS);
    for (int i = 0; i < k; i++) { snprintf(names[i], 32, "%s", nm[i]); vals[i] = v[i]; }
    *n = k;
}

static int load(const char *date, struct day *d)
{
    memset(d, 0, sizeof *d);
    snprintf(d->date, sizeof d->date, "%s", date);
    char p[256];
    day_path(p, sizeof p, date);
    FILE *f = fopen(p, "r");
    if (!f) return -1;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!strncmp(line, "meter ", 6) && d->nm < METERS) {
            if (sscanf(line + 6, "%31s %lf %lf", d->mname[d->nm], &d->mstart[d->nm], &d->mend[d->nm]) == 3) d->nm++;
        } else if (!strncmp(line, "alert ", 6) && d->na < ALERTS) {
            struct alert *a = &d->a[d->na];
            if (sscanf(line + 6, "%7s %23s %lu", a->sev, a->code, &a->n) == 3) {
                for (char *c = a->code; *c; c++) if (*c == '_') *c = ' ';
                d->na++;
            }
        } else if (!strncmp(line, "selftest ", 9)) {
            char f[160] = "";
            if (sscanf(line + 9, "%d %5s %5s %159[^\n]", &d->st_runs, d->st_last, d->st_worst, f) >= 3)
                snprintf(d->st_failed, sizeof d->st_failed, "%s", strcmp(f, "-") ? f : "");
        } else if (!strncmp(line, "row ", 4) && d->nr < ROWS) {
            struct row *r = &d->r[d->nr];
            int used = 0;
            char e[32], lo[32], hi[32], s1[32], s2[32];
            if (sscanf(line + 4, "%95s %7s %lu %lf %lf %lf %31s %31s %31s %31s %31s %n",
                       r->key, r->unit, &r->n, &r->sum, &r->mn, &r->mx, e, lo, hi, s1, s2, &used) >= 11) {
                r->expected = strtod(e, NULL); r->lo = strtod(lo, NULL); r->hi = strtod(hi, NULL);
                r->smin = strtod(s1, NULL); r->smax = strtod(s2, NULL);
                snprintf(r->label, sizeof r->label, "%s", line + 4 + used);
                if (!strcmp(r->unit, "_")) r->unit[0] = 0;
                d->nr++;
            }
        }
    }
    fclose(f);
    return 0;
}

void report_save(void)
{
    if (!cur.date[0]) return;
    double v[METERS]; char names[METERS][32]; int n;
    meters_now(v, &n, names);
    for (int i = 0; i < n; i++)
        for (int k = 0; k < cur.nm; k++) if (!strcmp(cur.mname[k], names[i])) cur.mend[k] = v[i];
    char p[256], tmp[264];
    day_path(p, sizeof p, cur.date);
    snprintf(tmp, sizeof tmp, "%s.tmp", p);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "# Interceptor day file %s (local time). meter name start end / alert sev code count /\n"
               "# row key unit n sum min max expected lo hi spec_min spec_max label\n", cur.date);
    for (int k = 0; k < cur.nm; k++) fprintf(f, "meter %s %.6f %.6f\n", cur.mname[k], cur.mstart[k], cur.mend[k]);
    for (int k = 0; k < cur.na; k++) {
        char c[24]; snprintf(c, sizeof c, "%s", cur.a[k].code);
        for (char *x = c; *x; x++) if (*x == ' ') *x = '_';
        fprintf(f, "alert %s %s %lu\n", cur.a[k].sev, c, cur.a[k].n);
    }
    if (cur.st_runs) fprintf(f, "selftest %d %s %s %s\n", cur.st_runs, cur.st_last, cur.st_worst, cur.st_failed[0] ? cur.st_failed : "-");
    for (int k = 0; k < cur.nr; k++) {
        const struct row *r = &cur.r[k];
        fprintf(f, "row %s %s %lu %.6g %.6g %.6g %.6g %.6g %.6g %.6g %.6g %s\n", r->key, r->unit[0] ? r->unit : "_",
                r->n, r->sum, r->mn, r->mx, r->expected, r->lo, r->hi, r->smin, r->smax, r->label);
    }
    fclose(f);
    rename(tmp, p);
}

static void start_day(const char *date)
{
    if (load(date, &cur) != 0) {                 /* new day: usage starts at the current meter values */
        double v[METERS]; char names[METERS][32]; int n;
        meters_now(v, &n, names);
        for (int i = 0; i < n; i++) {
            snprintf(cur.mname[i], 32, "%s", names[i]);
            cur.mstart[i] = cur.mend[i] = v[i];
        }
        cur.nm = n;
    }
}

static void settings_save(void)
{
    char p[256];
    snprintf(p, sizeof p, "%s/settings.conf", dir);
    FILE *f = fopen(p, "w");
    if (!f) return;
    fprintf(f, "# How often finished reports go to Jira: day | week | month (monthly always happens)\nreport_every %s\noutbox_seq %lu\n", every, outbox_seq);
    fprintf(f, "# Shift start hours (local, up to 4) for the shift handover\nshifts");
    for (int i = 0; i < 4 && shift_hours[i] >= 0; i++) fprintf(f, " %d", shift_hours[i]);
    fprintf(f, "\n");
    fclose(f);
}

void report_init(const char *d)
{
    snprintf(dir, sizeof dir, "%s", d);
    mkdir(dir, 0755);
    char ob[256];
    snprintf(ob, sizeof ob, "%s/outbox", dir);
    mkdir(ob, 0755);
    memset(&cur, 0, sizeof cur);
    last_save = 0;
    char p[256], line[128], v[16];
    snprintf(p, sizeof p, "%s/settings.conf", dir);
    FILE *f = fopen(p, "r");
    if (f) {
        while (fgets(line, sizeof line, f)) {
            if (sscanf(line, "report_every %7s", v) == 1 && (!strcmp(v, "day") || !strcmp(v, "week") || !strcmp(v, "month")))
                snprintf(every, sizeof every, "%s", v);
            sscanf(line, "outbox_seq %lu", &outbox_seq);
            int h[4] = { -1, -1, -1, -1 };
            if (sscanf(line, "shifts %d %d %d %d", &h[0], &h[1], &h[2], &h[3]) >= 1)
                for (int i = 0; i < 4; i++) shift_hours[i] = (h[i] >= 0 && h[i] < 24) ? h[i] : -1;
        }
        fclose(f);
    }
    shift_load();
}


/* ----------------------------------------------------------------- shifts */
/* Start of the shift that contains t (latest shift hour at or before t). */
static time_t shift_start_for(time_t t)
{
    time_t best = 0;
    for (int back = 0; back < 2; back++) {
        struct tm tm;
        time_t day = t - back * 86400;
        localtime_r(&day, &tm);
        for (int i = 0; i < 4 && shift_hours[i] >= 0; i++) {
            tm.tm_hour = shift_hours[i]; tm.tm_min = 0; tm.tm_sec = 0; tm.tm_isdst = -1;
            time_t c = mktime(&tm);
            if (c <= t && c > best) best = c;
        }
    }
    return best;
}

static void shift_meters(struct shift *x, int end)
{
    double v[METERS]; char names[METERS][32]; int n;
    meters_now(v, &n, names);
    if (!end) { x->nm = n; for (int i = 0; i < n; i++) { snprintf(x->mname[i], 32, "%s", names[i]); x->mstart[i] = x->mend[i] = v[i]; } }
    else for (int i = 0; i < n; i++) for (int k = 0; k < x->nm; k++) if (!strcmp(x->mname[k], names[i])) x->mend[k] = v[i];
}

static void shift_save_one(FILE *f, const char *tag, const struct shift *x)
{
    fprintf(f, "%s %ld %ld %s\n", tag, (long)x->start, (long)x->end, x->st_last[0] ? x->st_last : "-");
    for (int k = 0; k < x->nm; k++) fprintf(f, "%s_meter %s %.6f %.6f\n", tag, x->mname[k], x->mstart[k], x->mend[k]);
    for (int k = 0; k < x->na; k++) {
        char c[24]; snprintf(c, sizeof c, "%s", x->a[k].code);
        for (char *q = c; *q; q++) if (*q == ' ') *q = '_';
        fprintf(f, "%s_alert %s %s %lu\n", tag, x->a[k].sev, c, x->a[k].n);
    }
}

static void shift_save(void)
{
    char p[256], tmp[264];
    snprintf(p, sizeof p, "%s/shift.txt", dir);
    snprintf(tmp, sizeof tmp, "%s.tmp", p);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    shift_save_one(f, "cur", &sh_cur);
    if (sh_prev.start) shift_save_one(f, "prev", &sh_prev);
    fclose(f);
    rename(tmp, p);
}

static void shift_load(void)
{
    char p[256], line[256];
    snprintf(p, sizeof p, "%s/shift.txt", dir);
    FILE *f = fopen(p, "r");
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        struct shift *x = !strncmp(line, "cur", 3) ? &sh_cur : !strncmp(line, "prev", 4) ? &sh_prev : NULL;
        if (!x) continue;
        const char *r = strchr(line, ' ');
        if (!r) continue;
        r++;
        long a, b; char st[8];
        if (strstr(line, "_meter ") && x->nm < METERS) {
            if (sscanf(r, "%31s %lf %lf", x->mname[x->nm], &x->mstart[x->nm], &x->mend[x->nm]) == 3) x->nm++;
        } else if (strstr(line, "_alert ") && x->na < ALERTS) {
            struct alert *al = &x->a[x->na];
            if (sscanf(r, "%7s %23s %lu", al->sev, al->code, &al->n) == 3) {
                for (char *q = al->code; *q; q++) if (*q == '_') *q = ' ';
                x->na++;
            }
        } else if (sscanf(r, "%ld %ld %7s", &a, &b, st) == 3) {
            x->start = a; x->end = b;
            snprintf(x->st_last, sizeof x->st_last, "%s", strcmp(st, "-") ? st : "");
        }
    }
    fclose(f);
}

static void shift_tick(time_t now)
{
    time_t s = shift_start_for(now);
    if (s == sh_cur.start) { shift_meters(&sh_cur, 1); return; }
    if (sh_cur.start) {                            /* shift change: this one becomes "last shift" */
        shift_meters(&sh_cur, 1);
        sh_cur.end = s;
        sh_prev = sh_cur;
        if (sh_prev.start < s - 86400) sh_prev.start = 0;   /* stale (Interceptor was off) */
    }
    memset(&sh_cur, 0, sizeof sh_cur);
    sh_cur.start = s;
    snprintf(sh_cur.st_last, sizeof sh_cur.st_last, "%s", sh_prev.st_last);
    shift_meters(&sh_cur, 0);
    shift_save();
}

static size_t shift_json_one(char *out, size_t max, const struct shift *x, time_t end)
{
    size_t l = 0;
    char a[16], b[16];
    struct tm tm;
    localtime_r(&x->start, &tm); strftime(a, sizeof a, "%a %H:%M", &tm);
    localtime_r(&end, &tm); strftime(b, sizeof b, "%H:%M", &tm);
    unsigned long fa = 0, wa = 0;
    for (int i = 0; i < x->na; i++) { if (!strcmp(x->a[i].sev, "FAULT")) fa += x->a[i].n; else wa += x->a[i].n; }
    l += snprintf(out + l, max - l, "{\"from\":\"%s\",\"to\":\"%s\",\"faults\":%lu,\"warnings\":%lu,\"selftest\":\"%s\",\"usage\":{",
                  a, b, fa, wa, x->st_last);
    for (int k = 0; k < x->nm && l < max; k++)
        l += snprintf(out + l, max - l, "%s\"%s\":%.2f", k ? "," : "", x->mname[k], x->mend[k] - x->mstart[k]);
    l += snprintf(out + l, max - l, "},\"alerts\":[");
    for (int k = 0; k < x->na && l < max; k++)
        l += snprintf(out + l, max - l, "%s{\"code\":\"%s\",\"severity\":\"%s\",\"count\":%lu}", k ? "," : "", x->a[k].code, x->a[k].sev, x->a[k].n);
    l += snprintf(out + l, max - l, "]}");
    return l < max ? l : max - 1;
}

size_t report_shift_json(char *out, size_t max)
{
    size_t l = 0;
    l += snprintf(out, max, "{\"now\":");
    l += shift_json_one(out + l, max - l, &sh_cur, time(NULL));
    l += snprintf(out + l, max - l, ",\"last\":");
    if (sh_prev.start) l += shift_json_one(out + l, max - l, &sh_prev, sh_prev.end);
    else l += snprintf(out + l, max - l, "null");
    l += snprintf(out + l, max - l, "}");
    return l < max ? l : max - 1;
}

const char *report_every(void) { return every; }
int report_set_every(const char *v)
{
    if (strcmp(v, "day") && strcmp(v, "week") && strcmp(v, "month")) return -1;
    snprintf(every, sizeof every, "%s", v);
    settings_save();
    return 0;
}

/* A finished period goes to the outbox; the uplink sends it to Jira. */
static void outbox(const char *period, time_t end, int days)
{
    static char buf[256 * 1024];
    size_t n = build_range(period, end, days, buf, sizeof buf);
    char p[256], tmp[264];
    outbox_seq++;
    snprintf(p, sizeof p, "%s/outbox/%06lu_%s.json", dir, outbox_seq, period);
    snprintf(tmp, sizeof tmp, "%s.tmp", p);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fwrite(buf, 1, n, f);
    fclose(f);
    rename(tmp, p);
    settings_save();
}

static void finished_periods(time_t now)
{
    struct tm tm;
    localtime_r(&now, &tm);
    time_t yday = now - 86400;                   /* the day that just ended */
    if (!strcmp(every, "day")) outbox("day", yday, 1);
    if (strcmp(every, "month") && tm.tm_wday == 1) outbox("week", yday, 7);   /* Monday: last Mon-Sun */
    if (tm.tm_mday == 1) {                       /* the 1st: last calendar month, always */
        struct tm y;
        localtime_r(&yday, &y);
        outbox("month", yday, y.tm_mday);
    }
}

void report_tick(void)
{
    time_t now = rnow();
    char d[16];
    today(d, sizeof d, now);
    if (strcmp(d, cur.date)) {                   /* first call, or midnight */
        int rollover = cur.date[0] != 0;
        if (rollover) report_save();
        start_day(d);
        if (rollover) { report_save(); finished_periods(now); }
    }
    if (now - last_save >= 60 || now < last_save || !sh_cur.start) { last_save = now; report_save(); shift_tick(now); shift_save(); }
}

void report_row(const char *key, const char *label, const char *unit, double value,
                double expected, double lo, double hi, double smin, double smax)
{
    if (!cur.date[0]) return;
    struct row *r = NULL;
    for (int i = 0; i < cur.nr; i++) if (!strcmp(cur.r[i].key, key)) { r = &cur.r[i]; break; }
    if (!r) {
        if (cur.nr >= ROWS) return;
        r = &cur.r[cur.nr++];
        memset(r, 0, sizeof *r);
        snprintf(r->key, sizeof r->key, "%s", key);
        r->mn = r->mx = value;
    }
    snprintf(r->label, sizeof r->label, "%s", label);
    snprintf(r->unit, sizeof r->unit, "%s", unit);
    r->n++; r->sum += value;
    if (value < r->mn) r->mn = value;
    if (value > r->mx) r->mx = value;
    r->expected = expected; r->lo = lo; r->hi = hi; r->smin = smin; r->smax = smax;
}

static void alert_add(struct alert *a, int *na, const char *code, const char *sev)
{
    for (int i = 0; i < *na; i++)
        if (!strcmp(a[i].code, code) && !strcmp(a[i].sev, sev)) { a[i].n++; return; }
    if (*na >= ALERTS) return;
    snprintf(a[*na].code, sizeof a[0].code, "%s", code);
    snprintf(a[*na].sev, sizeof a[0].sev, "%s", sev);
    a[(*na)++].n = 1;
}

static int sev_rank(const char *s) { return !strcmp(s, "FAIL") ? 2 : !strcmp(s, "WARN") ? 1 : 0; }

void report_selftest(const char *overall, const char *failed)
{
    if (!cur.date[0]) return;
    cur.st_runs++;
    snprintf(cur.st_last, sizeof cur.st_last, "%s", overall);
    if (cur.st_runs == 1 || sev_rank(overall) >= sev_rank(cur.st_worst)) {
        snprintf(cur.st_worst, sizeof cur.st_worst, "%s", overall);
        snprintf(cur.st_failed, sizeof cur.st_failed, "%s", failed);
    }
    snprintf(sh_cur.st_last, sizeof sh_cur.st_last, "%s", overall);
}

void report_alert(const char *code, const char *sev)
{
    alert_add(sh_cur.a, &sh_cur.na, code, sev);
    if (!cur.date[0]) return;
    for (int i = 0; i < cur.na; i++)
        if (!strcmp(cur.a[i].code, code) && !strcmp(cur.a[i].sev, sev)) { cur.a[i].n++; return; }
    if (cur.na >= ALERTS) return;
    snprintf(cur.a[cur.na].code, sizeof cur.a[0].code, "%s", code);
    snprintf(cur.a[cur.na].sev, sizeof cur.a[0].sev, "%s", sev);
    cur.a[cur.na++].n = 1;
}

/* ---------------------------------------------------------------- build */
static void jesc(char *out, size_t max, size_t *len, const char *s)
{
    for (const char *c = s; *c && *len + 2 < max; c++) {
        if (*c == '"' || *c == '\\') out[(*len)++] = '\\';
        out[(*len)++] = (*c >= 32) ? *c : ' ';
    }
    out[*len] = 0;
}

size_t report_build(const char *period, char *out, size_t max)
{
    int days = !strcmp(period, "month") ? 30 : !strcmp(period, "week") ? 7 : 1;
    return build_range(period, rnow(), days, out, max);
}

static size_t build_range(const char *period, time_t end, int days, char *out, size_t max)
{
    static struct day d;                          /* only the web thread calls this */
    static struct row R[ROWS]; int nr = 0;
    static struct alert A[ALERTS]; int na = 0;
    char un[METERS][32]; double use[METERS]; int nu = 0;
    char from[16] = "", to[16] = "";
    int have = 0, st_runs = 0;
    char st_last[6] = "", st_worst[6] = "", st_failed[160] = "";
    for (int k = days - 1; k >= 0; k--) {
        char date[16];
        today(date, sizeof date, end - (time_t)k * 86400);
        if (k == days - 1) snprintf(from, sizeof from, "%s", date);
        if (k == 0) snprintf(to, sizeof to, "%s", date);
        if (load(date, &d) != 0) continue;
        have++;
        if (d.st_runs) {
            st_runs += d.st_runs;
            snprintf(st_last, sizeof st_last, "%s", d.st_last);
            if (!st_worst[0] || sev_rank(d.st_worst) >= sev_rank(st_worst)) {
                snprintf(st_worst, sizeof st_worst, "%s", d.st_worst);
                snprintf(st_failed, sizeof st_failed, "%s", d.st_failed);
            }
        }
        for (int m = 0; m < d.nm; m++) {
            int i;
            for (i = 0; i < nu; i++) if (!strcmp(un[i], d.mname[m])) break;
            if (i == nu) { if (nu >= METERS) continue; snprintf(un[nu], 32, "%s", d.mname[m]); use[nu++] = 0; }
            use[i] += d.mend[m] - d.mstart[m];
        }
        for (int a = 0; a < d.na; a++) {
            int i;
            for (i = 0; i < na; i++) if (!strcmp(A[i].code, d.a[a].code) && !strcmp(A[i].sev, d.a[a].sev)) break;
            if (i == na) { if (na >= ALERTS) continue; A[na] = d.a[a]; A[na++].n = 0; }
            A[i].n += d.a[a].n;
        }
        for (int r = 0; r < d.nr; r++) {
            int i;
            for (i = 0; i < nr; i++) if (!strcmp(R[i].key, d.r[r].key)) break;
            if (i == nr) { if (nr >= ROWS) continue; R[nr] = d.r[r]; nr++; continue; }
            R[i].n += d.r[r].n; R[i].sum += d.r[r].sum;
            if (d.r[r].mn < R[i].mn) R[i].mn = d.r[r].mn;
            if (d.r[r].mx > R[i].mx) R[i].mx = d.r[r].mx;
            R[i].expected = d.r[r].expected; R[i].lo = d.r[r].lo; R[i].hi = d.r[r].hi;   /* newest */
            R[i].smin = d.r[r].smin; R[i].smax = d.r[r].smax; snprintf(R[i].label, sizeof R[i].label, "%s", d.r[r].label);
        }
    }

    size_t len = 0;
#define P(...) do { if (len < max) { int n_ = snprintf(out + len, max - len, __VA_ARGS__); \
                    if (n_ > 0) len += (size_t)n_ < max - len ? (size_t)n_ : max - len - 1; } } while (0)
#define N(v) do { if (isnan(v)) P("null"); else P("%.2f", (double)(v)); } while (0)
    unsigned long faults = 0, warnings = 0;
    for (int i = 0; i < na; i++) { if (!strcmp(A[i].sev, "FAULT")) faults += A[i].n; else warnings += A[i].n; }
    int out_spec = 0, peaks = 0, drifting = 0;
    P("{\"period\":\"%s\",\"from\":\"%s\",\"to\":\"%s\",\"days_with_data\":%d,\"faults\":%lu,\"warnings\":%lu,\"usage\":{",
      period, from, to, have, faults, warnings);
    for (int i = 0; i < nu; i++) { P("%s\"%s\":", i ? "," : "", un[i]); N(use[i]); }
    P("},\"alerts\":[");
    for (int i = 0; i < na; i++) P("%s{\"code\":\"%s\",\"severity\":\"%s\",\"count\":%lu}", i ? "," : "", A[i].code, A[i].sev, A[i].n);
    P("],\"rows\":[");
    for (int i = 0; i < nr; i++) {
        const struct row *r = &R[i];
        double avg = r->n ? r->sum / r->n : NAN;
        const char *st = "ok";
        if ((!isnan(r->smin) && avg < r->smin) || (!isnan(r->smax) && avg > r->smax)) { st = "spec"; out_spec++; }
        else if ((!isnan(r->smin) && r->mn < r->smin) || (!isnan(r->smax) && r->mx > r->smax)) { st = "spec_peaks"; peaks++; }
        else if ((!isnan(r->lo) && avg < r->lo) || (!isnan(r->hi) && avg > r->hi)) { st = "drifting"; drifting++; }
        P("%s\n{\"key\":\"%s\",\"label\":\"", i ? "," : "", r->key);
        jesc(out, max, &len, r->label);
        P("\",\"unit\":\"%s\",\"n\":%lu,\"avg\":", r->unit, r->n); N(avg);
        P(",\"min\":"); N(r->mn); P(",\"max\":"); N(r->mx);
        P(",\"expected\":"); N(r->expected); P(",\"lo\":"); N(r->lo); P(",\"hi\":"); N(r->hi);
        P(",\"spec_min\":"); N(r->smin); P(",\"spec_max\":"); N(r->smax);
        P(",\"status\":\"%s\"}", st);
    }
    P("\n],\"selftest\":{\"runs\":%d,\"last\":\"%s\",\"worst\":\"%s\",\"failed\":\"", st_runs, st_last, st_worst);
    jesc(out, max, &len, st_failed);
    P("\"},\"rows_out_of_spec\":%d,\"rows_peaks_out_of_spec\":%d,\"rows_drifting\":%d}\n", out_spec, peaks, drifting);
#undef N
#undef P
    return len;
}
