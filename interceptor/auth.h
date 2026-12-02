/*
 * Technician login for the web service page.
 * - Password stored only as a salted, stretched SHA-256 hash on the QNX disk.
 * - First start with no password: one is generated and printed ONCE on the
 *   QNX console (and stored as a hash). Change it any time, as root:
 *       /data/home/qnxuser/interceptor --set-password
 * - Sessions: random 128-bit token in an HttpOnly cookie, 8 h lifetime.
 * - Wrong passwords: at most 5 tries a minute.
 * Logging in never gives any way to drive the machine.
 */
#ifndef AUTH_H
#define AUTH_H
#include <stddef.h>

/* Load the hash file; create one with a random password if missing.
 * new_pw gets the generated password (empty if one already existed). */
int  auth_init(const char *path, char *new_pw, size_t new_pw_len);
/* Interactive: ask for a new password on the terminal and save it. */
int  auth_set_password_interactive(const char *path);
/* Check a password; on success writes a new session token (32 hex). */
int  auth_login(const char *password, char *token_out, size_t len);
int  auth_session_ok(const char *cookie_header);
void auth_logout(const char *cookie_header);
#endif
