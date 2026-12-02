#include "slog.h"
#ifdef __QNX__
#include <string.h>
#include <sys/slog2.h>

static slog2_buffer_t buf;
static int ok;

int slog_init(void)
{
    slog2_buffer_set_config_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.buffer_set_name = "interceptor";
    cfg.num_buffers = 1;
    cfg.verbosity_level = SLOG2_INFO;
    cfg.buffer_config[0].buffer_name = "events";
    cfg.buffer_config[0].num_pages = 8;
    ok = slog2_register(&cfg, &buf, 0) == 0;
    return ok ? 0 : -1;
}
void slog_alert(const char *code, const char *text)
{
    if (ok) slog2f(buf, 0, strncmp(text, "[FAULT]", 7) ? SLOG2_WARNING : SLOG2_ERROR, "ALERT %s: %s", code, text);
}
void slog_info(const char *text) { if (ok) slog2f(buf, 0, SLOG2_INFO, "%s", text); }
#else
int  slog_init(void) { return -1; }
void slog_alert(const char *code, const char *text) { (void)code; (void)text; }
void slog_info(const char *text) { (void)text; }
#endif
