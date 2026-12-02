#include "auth.h"
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

/* ---------------------------------------------------------- SHA-256 (FIPS 180-4) */
typedef struct { uint32_t h[8]; uint64_t len; uint8_t buf[64]; size_t n; } sha256_t;
static const uint32_t K[64] = {
 0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
 0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
 0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
 0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
 0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
 0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
 0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
 0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
#define ROR(x,n) (((x) >> (n)) | ((x) << (32 - (n))))
static void sha_block(sha256_t *s, const uint8_t *p)
{
    uint32_t w[64], a, b, c, d, e, f, g, h;
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4*i] << 24 | (uint32_t)p[4*i+1] << 16 | (uint32_t)p[4*i+2] << 8 | p[4*i+3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i-15], 7) ^ ROR(w[i-15], 18) ^ (w[i-15] >> 3);
        uint32_t s1 = ROR(w[i-2], 17) ^ ROR(w[i-2], 19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    a = s->h[0]; b = s->h[1]; c = s->h[2]; d = s->h[3]; e = s->h[4]; f = s->h[5]; g = s->h[6]; h = s->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
        uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d; s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}
static void sha_init(sha256_t *s)
{
    static const uint32_t iv[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    memcpy(s->h, iv, sizeof iv); s->len = 0; s->n = 0;
}
static void sha_update(sha256_t *s, const void *data, size_t len)
{
    const uint8_t *p = data;
    s->len += len;
    while (len) {
        size_t take = 64 - s->n < len ? 64 - s->n : len;
        memcpy(s->buf + s->n, p, take); s->n += take; p += take; len -= take;
        if (s->n == 64) { sha_block(s, s->buf); s->n = 0; }
    }
}
static void sha_final(sha256_t *s, uint8_t out[32])
{
    uint64_t bits = s->len * 8;
    uint8_t pad = 0x80, z = 0;
    sha_update(s, &pad, 1);
    while (s->n != 56) sha_update(s, &z, 1);
    uint8_t lb[8];
    for (int i = 0; i < 8; i++) lb[i] = (uint8_t)(bits >> (56 - 8 * i));
    sha_update(s, lb, 8);
    for (int i = 0; i < 8; i++) { out[4*i] = s->h[i] >> 24; out[4*i+1] = s->h[i] >> 16; out[4*i+2] = s->h[i] >> 8; out[4*i+3] = s->h[i]; }
}

/* ---------------------------------------------------------- helpers */
#define ITER 20000
static char hash_path[256];
static char salt_hex[33], hash_hex[65];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static int rnd(void *out, size_t n)
{
    FILE *f = fopen("/dev/urandom", "rb");
    if (!f) return -1;
    size_t got = fread(out, 1, n, f);
    fclose(f);
    return got == n ? 0 : -1;
}
static void hex(const uint8_t *b, size_t n, char *out) { for (size_t i = 0; i < n; i++) sprintf(out + 2 * i, "%02x", b[i]); }

static void derive(const char *salt, const char *pw, char out_hex[65])
{
    uint8_t d[32];
    sha256_t s;
    sha_init(&s); sha_update(&s, salt, strlen(salt)); sha_update(&s, pw, strlen(pw)); sha_final(&s, d);
    for (int i = 1; i < ITER; i++) {             /* stretch: slows down guessing */
        sha_init(&s); sha_update(&s, d, 32); sha_update(&s, salt, strlen(salt)); sha_final(&s, d);
    }
    hex(d, 32, out_hex);
}

static int eq_const(const char *a, const char *b)
{
    size_t la = strlen(a), lb = strlen(b);
    unsigned diff = (unsigned)(la ^ lb);
    for (size_t i = 0; i < la && i < lb; i++) diff |= (unsigned)(a[i] ^ b[i]);
    return diff == 0;
}

static int save_hash(const char *pw)
{
    uint8_t salt[16];
    if (rnd(salt, sizeof salt)) return -1;
    hex(salt, sizeof salt, salt_hex);
    derive(salt_hex, pw, hash_hex);
    char tmp[264];
    snprintf(tmp, sizeof tmp, "%s.tmp", hash_path);
    FILE *f = fopen(tmp, "w");
    if (!f) return -1;
    fprintf(f, "sha256-x%d %s %s\n", ITER, salt_hex, hash_hex);
    fclose(f);
    chmod(tmp, 0600);
    return rename(tmp, hash_path);
}

int auth_init(const char *path, char *new_pw, size_t new_pw_len)
{
    snprintf(hash_path, sizeof hash_path, "%s", path);
    if (new_pw_len) new_pw[0] = 0;
    FILE *f = fopen(path, "r");
    if (f) {
        int it = 0;
        int n = fscanf(f, "sha256-x%d %32s %64s", &it, salt_hex, hash_hex);
        fclose(f);
        if (n == 3 && it == ITER) return 0;
    }
    /* No (valid) password yet: make one the tech can read once on the console.
     * Shown and stored exactly as typed, e.g. "k7mq-2xhp-9tna". */
    static const char alpha[] = "abcdefghjkmnpqrstuvwxyz23456789";   /* no look-alikes */
    uint8_t r[12];
    if (rnd(r, sizeof r)) return -1;
    char pw[16];
    int k = 0;
    for (int i = 0; i < 12; i++) {
        if (i && i % 4 == 0) pw[k++] = '-';
        pw[k++] = alpha[r[i] % (sizeof alpha - 1)];
    }
    pw[k] = 0;
    if (save_hash(pw)) return -1;
    snprintf(new_pw, new_pw_len, "%s", pw);
    return 0;
}

int auth_set_password_interactive(const char *path)
{
    snprintf(hash_path, sizeof hash_path, "%s", path);
    char a[128], b[128];
    struct termios t, quiet;
    int tty = tcgetattr(0, &t) == 0;
    if (tty) { quiet = t; quiet.c_lflag &= ~ECHO; tcsetattr(0, TCSANOW, &quiet); }
    printf("New technician password (8+ characters): "); fflush(stdout);
    if (!fgets(a, sizeof a, stdin)) a[0] = 0;
    printf("\nAgain: "); fflush(stdout);
    if (!fgets(b, sizeof b, stdin)) b[0] = 0;
    if (tty) tcsetattr(0, TCSANOW, &t);
    printf("\n");
    a[strcspn(a, "\r\n")] = 0; b[strcspn(b, "\r\n")] = 0;
    if (strcmp(a, b)) { printf("They don't match. Nothing changed.\n"); return 1; }
    if (strlen(a) < 8) { printf("Too short. Nothing changed.\n"); return 1; }
    if (save_hash(a)) { printf("Could not save %s\n", path); return 1; }
    printf("Saved. Log in with it now (no restart needed).\n");
    return 0;
}

/* ---------------------------------------------------------- sessions */
#define MAX_SESS 32
#define SESS_TTL (8 * 3600)
static struct { char tok[33]; time_t exp; } sess[MAX_SESS];
static time_t fail_t[5];

/* Pick up a password changed with --set-password without a restart. */
static void reload_if_changed(void)
{
    static time_t seen;
    struct stat st;
    if (stat(hash_path, &st) != 0 || st.st_mtime == seen) return;
    FILE *f = fopen(hash_path, "r");
    if (!f) return;
    char s[33], h[65];
    int it = 0;
    if (fscanf(f, "sha256-x%d %32s %64s", &it, s, h) == 3 && it == ITER) {
        memcpy(salt_hex, s, sizeof s); memcpy(hash_hex, h, sizeof h);
        seen = st.st_mtime;
    }
    fclose(f);
}

int auth_login(const char *password, char *token_out, size_t len)
{
    time_t now = time(NULL);
    pthread_mutex_lock(&lock);
    reload_if_changed();
    pthread_mutex_unlock(&lock);
    pthread_mutex_lock(&lock);
    int recent = 0;
    for (int i = 0; i < 5; i++) if (now - fail_t[i] < 60) recent++;
    pthread_mutex_unlock(&lock);
    if (recent >= 5) return -2;                      /* too many tries: wait a minute */

    char h[65];
    derive(salt_hex, password, h);
    if (!eq_const(h, hash_hex)) {
        pthread_mutex_lock(&lock);
        int oldest = 0;
        for (int i = 1; i < 5; i++) if (fail_t[i] < fail_t[oldest]) oldest = i;
        fail_t[oldest] = now;
        pthread_mutex_unlock(&lock);
        return -1;
    }
    uint8_t r[16];
    if (rnd(r, sizeof r)) return -1;
    char tok[33];
    hex(r, sizeof r, tok);
    pthread_mutex_lock(&lock);
    int slot = 0;
    for (int i = 0; i < MAX_SESS; i++) {
        if (sess[i].exp < now) { slot = i; break; }
        if (sess[i].exp < sess[slot].exp) slot = i;
    }
    snprintf(sess[slot].tok, sizeof sess[slot].tok, "%s", tok);
    sess[slot].exp = now + SESS_TTL;
    pthread_mutex_unlock(&lock);
    snprintf(token_out, len, "%s", tok);
    return 0;
}

static int cookie_token(const char *cookie, char tok[33])
{
    const char *p = cookie ? strstr(cookie, "icpt_session=") : NULL;
    if (!p) return 0;
    p += 13;
    int n = 0;
    while (n < 32 && ((p[n] >= '0' && p[n] <= '9') || (p[n] >= 'a' && p[n] <= 'f'))) { tok[n] = p[n]; n++; }
    tok[n] = 0;
    return n == 32;
}

int auth_session_ok(const char *cookie)
{
    char tok[33];
    if (!cookie_token(cookie, tok)) return 0;
    time_t now = time(NULL);
    int ok = 0;
    pthread_mutex_lock(&lock);
    for (int i = 0; i < MAX_SESS; i++)
        if (sess[i].exp >= now && eq_const(sess[i].tok, tok)) { ok = 1; break; }
    pthread_mutex_unlock(&lock);
    return ok;
}

void auth_logout(const char *cookie)
{
    char tok[33];
    if (!cookie_token(cookie, tok)) return;
    pthread_mutex_lock(&lock);
    for (int i = 0; i < MAX_SESS; i++) if (eq_const(sess[i].tok, tok)) sess[i].exp = 0;
    pthread_mutex_unlock(&lock);
}
