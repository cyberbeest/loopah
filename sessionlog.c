#include "sessionlog.h"
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>

static FILE *fp;
static char log_path[512];
static unsigned long seq;
static GMutex lock;

int64_t sessionlog_unix_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

void json_escape_to(GString *out, const char *s) {
    g_string_append_c(out, '"');
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        switch (*p) {
            case '"': g_string_append(out, "\\\""); break;
            case '\\': g_string_append(out, "\\\\"); break;
            case '\n': g_string_append(out, "\\n"); break;
            case '\r': g_string_append(out, "\\r"); break;
            case '\t': g_string_append(out, "\\t"); break;
            default:
                if (*p < 0x20) g_string_append_printf(out, "\\u%04x", *p);
                else g_string_append_c(out, (char)*p);
        }
    }
    g_string_append_c(out, '"');
}

gboolean sessionlog_open(const char *path) {
    g_mutex_lock(&lock);
    if (fp) { fclose(fp); fp = NULL; }
    char *dir = g_path_get_dirname(path);
    g_mkdir_with_parents(dir, 0755);
    g_free(dir);
    seq = 0;
    FILE *r = fopen(path, "r");                           /* continue the numbering of an existing log */
    if (r) {
        char buf[8192];
        while (fgets(buf, sizeof buf, r)) if (strchr(buf, '\n')) seq++;
        fclose(r);
    }
    fp = fopen(path, "a");
    if (fp) { setvbuf(fp, NULL, _IOLBF, 0); g_strlcpy(log_path, path, sizeof log_path); }
    g_mutex_unlock(&lock);
    return fp != NULL;
}

void sessionlog_close(void) {
    g_mutex_lock(&lock);
    if (fp) { fclose(fp); fp = NULL; }
    g_mutex_unlock(&lock);
}

const char *sessionlog_path(void) { return log_path; }

void sessionlog_write(const char *kind, const char *detail_json, const char *state_json, int64_t unix_us, int64_t mono_us) {
    g_mutex_lock(&lock);
    if (!fp) { g_mutex_unlock(&lock); return; }
    int64_t u = unix_us ? unix_us : sessionlog_unix_now_us();
    int64_t m = mono_us ? mono_us : g_get_monotonic_time();
    time_t secs = (time_t)(u / 1000000);
    struct tm tm; localtime_r(&secs, &tm);
    char when[40]; strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", &tm);
    GString *s = g_string_new(NULL);
    g_string_append_printf(s, "{\"seq\":%lu,\"time\":\"%s.%06d\",\"unix_us\":%lld,\"mono_us\":%lld,\"kind\":", ++seq, when, (int)(u % 1000000), (long long)u, (long long)m);
    json_escape_to(s, kind);
    if (detail_json) { g_string_append(s, ",\"detail\":"); g_string_append(s, detail_json); }
    if (state_json) { g_string_append(s, ",\"state\":"); g_string_append(s, state_json); }
    g_string_append(s, "}\n");
    fputs(s->str, fp);
    g_string_free(s, TRUE);
    g_mutex_unlock(&lock);
}

char *sessionlog_last_state_line(const char *path) {
    FILE *r = fopen(path, "r");
    if (!r) return NULL;
    GString *line = g_string_new(NULL);
    char *best = NULL;
    int c;
    while ((c = fgetc(r)) != EOF) {
        if (c == '\n') {
            if (strstr(line->str, "\"state\":")) { g_free(best); best = g_strdup(line->str); }
            g_string_truncate(line, 0);
        } else g_string_append_c(line, (char)c);
    }
    g_string_free(line, TRUE);
    fclose(r);
    return best;
}
