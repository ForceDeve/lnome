/* lnome-hold: keeps the login screen's last picture on the display while the desktop starts.
 *
 * Between the login screen's niri and the user's, nobody draws: the text console would come
 * through, black with a blinking cursor. So the login screen's niri starts this and leaves:
 *
 *   1. it goes to a console of its own (tty63, in graphics mode: the kernel draws nothing there),
 *      so whatever happens to the login screen's console isn't seen;
 *   2. it holds on to the graphics card's files it was given: as long as they're open, the last
 *      picture stays on the display;
 *   3. the user's niri connects, gets a copy of that picture to begin with, moves the display to
 *      its own console when it's ready, and hangs up once it has drawn.
 *
 * It asks for nothing and knows nothing: the password has been checked by then, and only the
 * user who logged in (or root) is answered. It ends by itself after a while; if nobody has moved
 * the display by then, it goes back to where it was.
 *
 *   lnome-hold --prepare VT USER      before the login screen starts, as root (greetd's service)
 *   lnome-hold --graphics             with the session's console as stdin (lnome-login): stops the
 *                                     kernel drawing there, or it'd be seen, empty, on the way back;
 *                                     stays behind to let people switch away from it
 *   lnome-hold NAME UID CARDS [OUTPUT:WIDTH:HEIGHT]...
 *
 * NAME: of the abstract socket. Files from number 3 on: CARDS of graphics cards, then for each
 * OUTPUT its picture (RGBA). Says "ok" on stdout once the display is its own. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/kd.h>
#include <linux/vt.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define PARK 63
#define SECONDS 15
#define MOST 16 /* outputs */

static volatile sig_atomic_t leave, stop;

static void on_signal(int sig) {
    if (sig == SIGUSR1) leave = 1;
    else if (sig != SIGUSR2) stop = 1;
}

static void catch_signals(void) {
    struct sigaction sa = {.sa_handler = on_signal};
    sigemptyset(&sa.sa_mask);
    int sigs[] = {SIGUSR1, SIGUSR2, SIGTERM, SIGINT, SIGHUP};
    for (size_t i = 0; i < sizeof sigs / sizeof *sigs; i++) sigaction(sigs[i], &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    sigset_t none; /* niri blocks some */
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, NULL);
}

static int front(int tty) {
    struct vt_stat st;
    return ioctl(tty, VT_GETSTATE, &st) == 0 ? st.v_active : -1;
}

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static int listen_at(const char *name) {
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    size_t n = strlen(name);
    if (n == 0 || n > sizeof a.sun_path - 1) return -1;
    memcpy(a.sun_path + 1, name, n); /* sun_path[0] = 0: abstract, no file */
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (s < 0 || bind(s, (void *)&a, offsetof(struct sockaddr_un, sun_path) + 1 + n) || listen(s, 4)) return -1;
    return s;
}

/* The pictures: their names and sizes as text, the files along with it. */
static int give(int to, const char *text, const int *files, int n) {
    union {
        struct cmsghdr h;
        char room[CMSG_SPACE(sizeof(int) * MOST)];
    } c = {0};
    struct iovec v = {(void *)text, strlen(text)};
    struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1};
    if (n > 0) {
        m.msg_control = &c;
        m.msg_controllen = CMSG_SPACE(sizeof(int) * n);
        struct cmsghdr *h = CMSG_FIRSTHDR(&m);
        h->cmsg_level = SOL_SOCKET;
        h->cmsg_type = SCM_RIGHTS;
        h->cmsg_len = CMSG_LEN(sizeof(int) * n);
        memcpy(CMSG_DATA(h), files, sizeof(int) * n);
    }
    return sendmsg(to, &m, MSG_NOSIGNAL) < 0 ? -1 : 0;
}

/* The login screen's user gets the console described above (an empty one, nothing else), and the
 * login screen's own comes to the front, black and without the blinking cursor. */
static int prepare(int vt, const char *user) {
    char path[32];
    struct passwd *pw = getpwnam(user);
    snprintf(path, sizeof path, "/dev/tty%d", PARK);
    if (!pw || chown(path, pw->pw_uid, -1)) fprintf(stderr, "lnome-hold: can't give %s to %s\n", path, user);

    snprintf(path, sizeof path, "/dev/tty%d", vt);
    int tty = open(path, O_RDWR | O_CLOEXEC | O_NOCTTY);
    if (vt < 1 || vt >= PARK || tty < 0) {
        perror(path);
        return 1;
    }
    static const char clear[] = "\033[?25l\033[H\033[2J";
    if (write(tty, clear, sizeof clear - 1) < 0) perror(path);
    if (ioctl(tty, VT_ACTIVATE, vt) || ioctl(tty, VT_WAITACTIVE, vt)) {
        perror("lnome-hold: VT_ACTIVATE");
        return 1;
    }
    return 0;
}

/* The session's console, until the desktop takes it over (through logind, which then looks after
 * it). The kernel doesn't let anyone leave a graphics console that nobody looks after: with a
 * desktop that hangs before that, even Ctrl+Alt+F3 would do nothing. If it isn't taken over at
 * all, the console is a text one again. */
static int graphics(void) {
    struct vt_mode mode = {.mode = VT_PROCESS, .relsig = SIGUSR1, .acqsig = SIGUSR2};
    int said[2];
    if (pipe(said)) return 1;
    pid_t pid = fork();
    if (pid < 0) return 1;
    if (pid > 0) {
        char ok = 0;
        close(said[1]);
        return read(said[0], &ok, 1) == 1 ? 0 : 1;
    }
    close(said[0]);
    catch_signals();
    if (ioctl(0, VT_SETMODE, &mode) || ioctl(0, KDSETMODE, KD_GRAPHICS)) {
        mode = (struct vt_mode){.mode = VT_AUTO};
        ioctl(0, VT_SETMODE, &mode);
        _exit(1);
    }
    if (write(said[1], "k", 1) < 0) stop = 1;
    close(said[1]);
    int out = open("/dev/null", O_RDWR); /* not holding up whoever reads the session's output */
    dup2(out, 1);
    dup2(out, 2);
    double end = now() + SECONDS + 5;
    while (!stop && now() < end) {
        if (leave) {
            leave = 0;
            ioctl(0, VT_RELDISP, 1);
        }
        poll(NULL, 0, 100);
        struct vt_mode m;
        if (ioctl(0, VT_GETMODE, &m)) _exit(0);
        if (m.mode != VT_PROCESS || m.relsig != SIGUSR1) _exit(0); /* taken over */
    }
    mode = (struct vt_mode){.mode = VT_AUTO};
    ioctl(0, KDSETMODE, KD_TEXT);
    ioctl(0, VT_SETMODE, &mode);
    _exit(0);
}

int main(int argc, char **argv) {
    if (argc == 4 && !strcmp(argv[1], "--prepare")) return prepare(atoi(argv[2]), argv[3]);
    if (argc == 2 && !strcmp(argv[1], "--graphics")) return graphics();
    if (argc < 4) {
        fprintf(stderr, "usage: lnome-hold NAME UID CARDS [OUTPUT:WIDTH:HEIGHT]...\n");
        return 2;
    }
    uid_t uid = (uid_t)strtoul(argv[2], NULL, 10);
    int cards = atoi(argv[3]), n = argc - 4;
    if (n > MOST) n = MOST;
    int files[MOST];
    char text[2048] = "";
    for (int i = 0; i < n; i++) {
        files[i] = 3 + cards + i;
        size_t len = strlen(text);
        snprintf(text + len, sizeof text - len, "%s\n", argv[4 + i]);
    }
    if (!*text) strcpy(text, "\n");

    /* The login screen's session ends with it; this mustn't. */
    if (setsid() < 0 && fork() > 0) _exit(0);
    setsid();
    catch_signals();

    int sock = listen_at(argv[1]);
    if (sock < 0) {
        perror("lnome-hold: socket");
        return 1;
    }

    /* Its own console, which also becomes its controlling terminal: that's what lets a program
     * without any privileges set its mode. (greetd's service gives it to the login screen's user.) */
    char path[32];
    snprintf(path, sizeof path, "/dev/tty%d", PARK);
    int tty = open(path, O_RDWR | O_CLOEXEC);
    if (tty < 0) {
        perror(path);
        return 1;
    }
    int was = front(tty);
    /* Switching away from a graphics console only works if someone says yes to it: SIGUSR1. */
    struct vt_mode mode = {.mode = VT_PROCESS, .relsig = SIGUSR1, .acqsig = SIGUSR2};
    if (was < 1 || was == PARK || ioctl(tty, KDSETMODE, KD_GRAPHICS) || ioctl(tty, VT_SETMODE, &mode) ||
        ioctl(tty, VT_ACTIVATE, PARK)) {
        perror("lnome-hold: console");
        ioctl(tty, KDSETMODE, KD_TEXT);
        return 1;
    }
    double end = now() + SECONDS;
    while (front(tty) != PARK && now() < end - SECONDS + 1) usleep(1000);
    int held = front(tty) == PARK;
    if (held) {
        if (write(1, "ok\n", 3) < 0) held = 0;
    }
    close(1);

    /* The user's niri, then: until it hangs up. */
    int peer = -1;
    double seen = now();
    while (held && !stop && now() < end) {
        if (leave) {
            leave = 0;
            ioctl(tty, VT_RELDISP, 1);
        }
        /* Nobody has asked for the picture and it isn't what's seen any more: the desktop failed
         * and the login screen is back, or somebody went to another console. */
        if (front(tty) == PARK || peer >= 0) seen = now();
        else if (now() - seen > 3) break;
        struct pollfd p = {.fd = peer >= 0 ? peer : sock, .events = POLLIN};
        if (poll(&p, 1, 100) <= 0) continue; /* a signal in between waits 0.1 s at most */
        if (peer >= 0) {
            char b[16];
            ssize_t r = recv(peer, b, sizeof b, MSG_DONTWAIT);
            if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR)) break;
            continue;
        }
        int c = accept4(sock, NULL, NULL, SOCK_CLOEXEC);
        if (c < 0) continue;
        struct ucred who;
        socklen_t len = sizeof who;
        if (getsockopt(c, SOL_SOCKET, SO_PEERCRED, &who, &len) || (who.uid != uid && who.uid != 0) ||
            give(c, text, files, n)) {
            close(c);
            continue;
        }
        peer = c;
    }

    /* Nobody took the display: back to where it was, with the cards still open. */
    if (front(tty) == PARK) {
        ioctl(tty, VT_ACTIVATE, was);
        for (int i = 0; i < 1000 && front(tty) == PARK; i++) {
            if (leave) {
                leave = 0;
                ioctl(tty, VT_RELDISP, 1);
            }
            usleep(1000);
        }
    }
    mode.mode = VT_AUTO;
    mode.relsig = mode.acqsig = 0;
    ioctl(tty, VT_SETMODE, &mode);
    ioctl(tty, KDSETMODE, KD_TEXT);
    return 0;
}
