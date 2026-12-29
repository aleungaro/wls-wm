#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#define WLS_WM_MSG_VERSION "0.22.0"
#define WLS_WM_MSG_TIMEOUT_SEC 3

static void print_usage(FILE *out) {
    fprintf(out,
            "Usage: wls-wm-msg [-s <socket>] [-h|--help] [-v|-V|--version] <command> [args...]\n"
            "Commands:\n"
            "  get-state                  Print live compositor JSON state\n"
            "  get-windows                Print JSON array of mapped windows\n"
            "  get-diagnostics            Print compositor runtime diagnostics JSON\n"
            "  subscribe                  Stream NDJSON state updates as they happen\n"
            "  action <name> [arg]        Run a WM action (e.g. maximize-column, focus-workspace 1,\n"
            "                             focus-window <id>, focus-previous, toggle-scratchpad,\n"
            "                             switch-kb-layout, output-scale 1.5, switch-output [DP-1])\n");
}

static bool socket_is_live(const char *path) {
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    size_t len = strlen(path);
    if (len >= sizeof(addr.sun_path)) return false;
    memcpy(addr.sun_path, path, len + 1);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return false;
    bool ok = (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0 ||
               errno == EINPROGRESS || errno == EAGAIN);
    close(fd);
    return ok;
}

static bool find_socket_path(char *out, size_t cap) {
    const char *env = getenv("WLS_WM_SOCKET");
    if (!env || env[0] == '\0') {
        env = getenv("SCROLLWM_SOCKET");
    }
    if (env && env[0] != '\0') {
        snprintf(out, cap, "%s", env);
        return true;
    }

    const char *xdg = getenv("XDG_RUNTIME_DIR");
    bool use_tmp = (!xdg || xdg[0] == '\0');
    const char *dir_path = use_tmp ? "/tmp" : xdg;
    DIR *dir = opendir(dir_path);
    if (!dir) return false;

    uid_t my_uid = geteuid();
    char prefix[48];
    if (use_tmp) {
        snprintf(prefix, sizeof(prefix), "wls-wm-%u-", (unsigned)my_uid);
    } else {
        snprintf(prefix, sizeof(prefix), "wls-wm-");
    }
    size_t prefix_len = strlen(prefix);

    struct dirent *ent;
    bool found = false;
    while ((ent = readdir(dir)) != NULL) {
        size_t n = strlen(ent->d_name);
        if (strncmp(ent->d_name, prefix, prefix_len) == 0 && n > prefix_len + 5 &&
            strcmp(ent->d_name + n - 5, ".sock") == 0) {
            char candidate[256];
            int wn = snprintf(candidate, sizeof(candidate), "%s/%s", dir_path, ent->d_name);
            if (wn < 0 || (size_t)wn >= sizeof(candidate)) continue;
            struct stat st;
            if (lstat(candidate, &st) != 0 || !S_ISSOCK(st.st_mode) || st.st_uid != my_uid) {
                continue;
            }
            if (!socket_is_live(candidate)) {
                continue;
            }
            snprintf(out, cap, "%s", candidate);
            found = true;
            break;
        }
    }
    closedir(dir);
    return found;
}

int main(int argc, char **argv) {
    const char *sock_override = NULL;
    int argi = 1;

    while (argi < argc) {
        if (strcmp(argv[argi], "-s") == 0 || strcmp(argv[argi], "--socket") == 0) {
            if (argi + 1 >= argc) {
                fprintf(stderr, "wls-wm-msg: %s requires a socket path argument\n", argv[argi]);
                return 1;
            }
            sock_override = argv[argi + 1];
            argi += 2;
        } else if (strcmp(argv[argi], "-h") == 0 || strcmp(argv[argi], "--help") == 0) {
            print_usage(stdout);
            return 0;
        } else if (strcmp(argv[argi], "-v") == 0 || strcmp(argv[argi], "-V") == 0 ||
                   strcmp(argv[argi], "--version") == 0) {
            printf("wls-wm-msg " WLS_WM_MSG_VERSION "\n");
            return 0;
        } else {
            break;
        }
    }

    if (argi >= argc) {
        print_usage(stderr);
        return 1;
    }

    char sock_path[256];
    if (sock_override) {
        snprintf(sock_path, sizeof(sock_path), "%s", sock_override);
    } else if (!find_socket_path(sock_path, sizeof(sock_path))) {
        fprintf(stderr, "wls-wm-msg: no wls-wm socket found (set WLS_WM_SOCKET)\n");
        return 1;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        perror("socket");
        return 1;
    }

    bool streaming = (strcmp(argv[argi], "subscribe") == 0);
    struct timeval tv = { .tv_sec = WLS_WM_MSG_TIMEOUT_SEC, .tv_usec = 0 };
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (!streaming) {
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(sock_path) >= sizeof(addr.sun_path)) {
        fprintf(stderr, "wls-wm-msg: socket path too long\n");
        close(fd);
        return 1;
    }
    memcpy(addr.sun_path, sock_path, strlen(sock_path) + 1);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        fprintf(stderr, "wls-wm-msg: connect(%s): %s\n", sock_path, strerror(errno));
        close(fd);
        return 1;
    }

    struct ucred cred = { .pid = 0, .uid = (uid_t)-1, .gid = (gid_t)-1 };
    socklen_t cred_len = sizeof(cred);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &cred_len) != 0 ||
        cred_len != sizeof(cred) || cred.uid != geteuid()) {
        fprintf(stderr, "wls-wm-msg: refusing socket owned by uid %u\n",
                (unsigned)cred.uid);
        close(fd);
        return 1;
    }

    /* Join command arguments into a single newline-terminated IPC line */
    char cmd[1024];
    size_t pos = 0;
    for (int i = argi; i < argc; i++) {
        if (strchr(argv[i], '\n') != NULL || strchr(argv[i], '\r') != NULL) {
            fprintf(stderr, "wls-wm-msg: arguments must not contain newline characters\n");
            close(fd);
            return 1;
        }
        if (i > argi && pos + 1 < sizeof(cmd)) cmd[pos++] = ' ';
        int n = snprintf(cmd + pos, sizeof(cmd) - pos, "%s", argv[i]);
        if (n < 0 || pos + (size_t)n >= sizeof(cmd) - 2) {
            fprintf(stderr, "wls-wm-msg: command too long\n");
            close(fd);
            return 1;
        }
        pos += (size_t)n;
    }
    cmd[pos++] = '\n';
    cmd[pos] = '\0';

    size_t sent = 0;
    while (sent < pos) {
        ssize_t wn = write(fd, cmd + sent, pos - sent);
        if (wn < 0) {
            if (errno == EINTR) continue;
            perror("write");
            close(fd);
            return 1;
        }
        if (wn == 0) {
            fprintf(stderr, "wls-wm-msg: short write\n");
            close(fd);
            return 1;
        }
        sent += (size_t)wn;
    }

    char buf[4096];
    char resp_head[256];
    size_t resp_head_len = 0;
    bool saw_newline = false;
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                fprintf(stderr, "wls-wm-msg: timed out waiting for compositor reply\n");
            } else {
                perror("read");
            }
            close(fd);
            return 1;
        }
        if (n == 0) break;
        if (!streaming && resp_head_len + 1 < sizeof(resp_head)) {
            size_t take = (size_t)n;
            if (take > sizeof(resp_head) - 1 - resp_head_len) {
                take = sizeof(resp_head) - 1 - resp_head_len;
            }
            memcpy(resp_head + resp_head_len, buf, take);
            resp_head_len += take;
            resp_head[resp_head_len] = '\0';
        }
        if (fwrite(buf, 1, (size_t)n, stdout) != (size_t)n) break;
        fflush(stdout);
        if (!streaming && memchr(buf, '\n', (size_t)n) != NULL) {
            saw_newline = true;
            break;
        }
    }

    close(fd);
    if (!streaming && !saw_newline) {
        fprintf(stderr, "wls-wm-msg: connection closed before receiving reply\n");
        return 1;
    }
    if (!streaming && resp_head_len > 0 &&
        (strstr(resp_head, "\"ok\":false") != NULL ||
         strstr(resp_head, "\"ok\": false") != NULL)) {
        return 2;
    }
    return 0;
}
