#include "limits.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LIM_MAX 128
static struct { char key[96]; double min, max; char note[96]; } L[LIM_MAX];
static int nl;
static char path[256];

void limits_init(const char *p) { snprintf(path, sizeof path, "%s", p); nl = 0; }
const char *limits_path(void) { return path; }

static int valid_key(const char *k)
{
    if (strncmp(k, "chain:", 6) && strncmp(k, "metric:", 7)) return 0;
    for (const char *c = k; *c; c++)
        if (!((*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '_' || *c == ':' || *c == '.'))
            return 0;
    return strlen(k) < sizeof L[0].key;
}

static double num(const char *s) { return (!s || !strcmp(s, "-")) ? NAN : atof(s); }

static int set(const char *key, double mn, double mx, const char *note)
{
    int i;
    for (i = 0; i < nl; i++) if (!strcmp(L[i].key, key)) break;
    if (i == nl) { if (nl >= LIM_MAX) return -1; nl++; }
    snprintf(L[i].key, sizeof L[i].key, "%s", key);
    L[i].min = mn; L[i].max = mx;
    snprintf(L[i].note, sizeof L[i].note, "%s", note ? note : "");
    for (char *c = L[i].note; *c; c++) if (*c == '\n' || *c == '\r' || *c == '"' || *c == '\\') *c = ' ';
    return 0;
}

int limits_load(void)
{
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[256];
    nl = 0;
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#' || line[0] == '\n') continue;
        char key[96], a[32], b[32];
        int used = 0;
        if (sscanf(line, "%95s %31s %31s %n", key, a, b, &used) < 3 || !valid_key(key)) continue;
        char *note = line + used;
        note[strcspn(note, "\r\n")] = 0;
        set(key, num(a), num(b), note);
    }
    fclose(f);
    return nl;
}

static void save(void)
{
    char tmp[264];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "# Interceptor: acceptable ranges set by people (machine builder / engineering).\n"
               "# key  min  max  note      (\"-\" = no limit on that side)\n");
    for (int i = 0; i < nl; i++) {
        char a[32], b[32];
        if (isnan(L[i].min)) strcpy(a, "-"); else snprintf(a, sizeof a, "%g", L[i].min);
        if (isnan(L[i].max)) strcpy(b, "-"); else snprintf(b, sizeof b, "%g", L[i].max);
        fprintf(f, "%s %s %s %s\n", L[i].key, a, b, L[i].note);
    }
    fclose(f);
    rename(tmp, path);
}

int limits_get(const char *key, double *mn, double *mx, const char **note)
{
    for (int i = 0; i < nl; i++)
        if (!strcmp(L[i].key, key)) { *mn = L[i].min; *mx = L[i].max; if (note) *note = L[i].note; return 1; }
    return 0;
}

int limits_command(const char *line, char *msg, size_t msglen)
{
    char cmd[16], key[96], a[32], b[32];
    int used = 0;
    if (sscanf(line, "%15s %95s", cmd, key) < 2 || !valid_key(key)) { snprintf(msg, msglen, "bad limit command"); return -1; }
    if (!strcmp(cmd, "unlimit")) {
        for (int i = 0; i < nl; i++) if (!strcmp(L[i].key, key)) { L[i] = L[--nl]; break; }
        save();
        snprintf(msg, msglen, "range removed: %s", key);
        return 0;
    }
    if (strcmp(cmd, "limit") || sscanf(line, "%15s %95s %31s %31s %n", cmd, key, a, b, &used) < 4) {
        snprintf(msg, msglen, "use: limit <key> <min|-> <max|-> [note]"); return -1;
    }
    double mn = num(a), mx = num(b);
    if ((!isnan(mn) && !isfinite(mn)) || (!isnan(mx) && !isfinite(mx)) || (!isnan(mn) && !isnan(mx) && mn > mx)) {
        snprintf(msg, msglen, "range not valid (min must be <= max)"); return -1;
    }
    const char *note = used ? line + used : "";
    if (set(key, mn, mx, note)) { snprintf(msg, msglen, "too many ranges"); return -1; }
    save();
    snprintf(msg, msglen, "range set: %s %s..%s", key, a, b);
    return 0;
}
