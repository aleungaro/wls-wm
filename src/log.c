#include "server.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static enum swm_log_level g_log_level = SWM_LOG_INFO;
static FILE *g_log_file = NULL;
static uint64_t g_log_epoch_ns = 0;

static bool ci_eq(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

bool swm_log_parse_level(const char *str, enum swm_log_level *out) {
    if (!str || !out) return false;
    if (ci_eq(str, "error") || ci_eq(str, "err")) {
        *out = SWM_LOG_ERROR;
        return true;
    }
    if (ci_eq(str, "warn") || ci_eq(str, "warning")) {
        *out = SWM_LOG_WARN;
        return true;
    }
    if (ci_eq(str, "info")) {
        *out = SWM_LOG_INFO;
        return true;
    }
    if (ci_eq(str, "debug")) {
        *out = SWM_LOG_DEBUG;
        return true;
    }
    return false;
}

void swm_log_set_level(enum swm_log_level level) {
    g_log_level = level;
}

enum swm_log_level swm_log_get_level(void) {
    return g_log_level;
}

void swm_log_init(const char *env_level, const char *log_path) {
    if (g_log_epoch_ns == 0) {
        g_log_epoch_ns = swm_now_ns();
    }
    if (!env_level || env_level[0] == '\0') {
        env_level = getenv("WLS_WM_LOG");
    }
    enum swm_log_level parsed = SWM_LOG_INFO;
    if (env_level && env_level[0] != '\0') {
        if (swm_log_parse_level(env_level, &parsed)) {
            g_log_level = parsed;
        } else {
            fprintf(stderr, "[WARN] [wls-wm] invalid WLS_WM_LOG='%s' (use error|warn|info|debug); defaulting to info\n",
                    env_level);
            g_log_level = SWM_LOG_INFO;
        }
    }

    if (g_log_file) {
        fclose(g_log_file);
        g_log_file = NULL;
    }
    if (log_path && log_path[0] != '\0') {
        int fd = open(log_path,
                      O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOCTTY | O_NOFOLLOW | O_NONBLOCK,
                      0600);
        if (fd < 0) {
            fprintf(stderr, "[WARN] [wls-wm] failed to open log file '%s': %s\n",
                    log_path, strerror(errno));
            return;
        }
        struct stat st;
        if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
            close(fd);
            fprintf(stderr, "[WARN] [wls-wm] refusing non-regular log file '%s'\n", log_path);
            return;
        }
        FILE *f = fdopen(fd, "a");
        if (!f) {
            close(fd);
            fprintf(stderr, "[WARN] [wls-wm] failed to fdopen log file '%s': %s\n",
                    log_path, strerror(errno));
            return;
        }
        g_log_file = f;
    }
}

void swm_log_finish(void) {
    if (g_log_file) {
        fflush(g_log_file);
        fclose(g_log_file);
        g_log_file = NULL;
    }
}

static const char *level_str(enum swm_log_level level) {
    switch (level) {
    case SWM_LOG_ERROR: return "ERROR";
    case SWM_LOG_WARN:  return "WARN";
    case SWM_LOG_INFO:  return "INFO";
    case SWM_LOG_DEBUG: return "DEBUG";
    default:            return "INFO";
    }
}

void swm_log(enum swm_log_level level, const char *tag, const char *fmt, ...) {
    if (level > g_log_level || !fmt) return;
    uint64_t now = swm_now_ns();
    if (g_log_epoch_ns == 0) {
        g_log_epoch_ns = now;
    }
    uint64_t rel_ms = (now >= g_log_epoch_ns) ? ((now - g_log_epoch_ns) / 1000000ULL) : 0ULL;
    unsigned long sec = (unsigned long)(rel_ms / 1000ULL);
    unsigned long ms  = (unsigned long)(rel_ms % 1000ULL);

    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    size_t len = (size_t)n < sizeof(msg) ? (size_t)n : (sizeof(msg) - 1);
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)msg[i];
        if (c < 0x20u || c == 0x7fu) {
            msg[i] = ' ';
        }
    }

    FILE *out = g_log_file ? g_log_file : stderr;
    fprintf(out, "[%lu.%03lu] [%s] [%s] %s\n", sec, ms, level_str(level), tag ? tag : "wls-wm", msg);
    fflush(out);
}
