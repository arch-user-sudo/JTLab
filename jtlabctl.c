/* jtlabctl — send a command to a running jtlab bar over its control socket.
 *
 * Usage: jtlabctl <command> [arg]
 *   menu                 toggle the app menu open/closed
 *   screenshot           start the interactive screenshot region selector
 *   next                 select next window in preview
 *   previous             select previous window in preview
 *   focus                focus selected preview window
 *   rainbow [on|off|toggle]  cycle accent colours
 *   layout [tiling|floating|toggle|get]  set or query window layout
 *   fonts                re-read /etc/jt/fonts.conf
 *   -w, --wallpaper PATH set the wallpaper to PATH
 *   quit                 exit the bar
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>

static void
ctl_path(char *buf, size_t n)
{
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (!rt || !rt[0]) rt = "/tmp";
    snprintf(buf, n, "%s/jtlab-ctl.sock", rt);
}

int
main(int argc, char *argv[])
{
    if (argc < 2) {
        fprintf(stderr,
                "usage: %s <command> [arg]\n"
                "  menu | screenshot | next | previous | focus | fonts | "
                "rainbow [on|off|toggle] | layout [tiling|floating|toggle|get] | -w PATH | quit\n", argv[0]);
        return 1;
    }

    const char *cmd = argv[1];
    const char *arg = argc > 2 ? argv[2] : NULL;
    if (!strcmp(cmd, "-w") || !strcmp(cmd, "--wallpaper")) {
        if (!arg || !*arg) {
            fprintf(stderr, "jtlabctl: %s needs a wallpaper path\n", cmd);
            return 1;
        }
        cmd = "wallpaper";
    }

    size_t cmd_len = strlen(cmd);
    size_t arg_len = arg ? strlen(arg) : 0;
    /* cmd + optional space + arg + newline + NUL, built by hand so long
     * wallpaper paths are never silently truncated by a format buffer. */
    size_t len = cmd_len + (arg ? 1 + arg_len : 0) + 2;
    char *buf = malloc(len);
    if (!buf) {
        fprintf(stderr, "jtlabctl: out of memory\n");
        return 1;
    }
    size_t pos = 0;
    memcpy(buf + pos, cmd, cmd_len);
    pos += cmd_len;
    if (arg) {
        buf[pos++] = ' ';
        memcpy(buf + pos, arg, arg_len);
        pos += arg_len;
    }
    buf[pos++] = '\n';
    buf[pos] = '\0';

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("jtlabctl: socket");
        free(buf);
        return 1;
    }

    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    ctl_path(addr.sun_path, sizeof(addr.sun_path));
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        fprintf(stderr, "jtlabctl: cannot connect to %s (is jtlab running?)\n",
                addr.sun_path);
        close(fd);
        free(buf);
        return 1;
    }

    /* Loop until everything is sent: a single write() may be partial
     * (long wallpaper path) or interrupted. */
    size_t total = strlen(buf);
    size_t sent = 0;
    while (sent < total) {
        ssize_t n = write(fd, buf + sent, total - sent);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        sent += (size_t)n;
    }
    close(fd);
    free(buf);
    return sent == total ? 0 : 1;
}
