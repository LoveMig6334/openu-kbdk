/*
 * webserv.c — raw-socket HTTP server for the KidBright µAI (port 8080).
 *
 * Routes:  /             HTML status page (+ camera snapshot once Task 4 lands)
 *          /status.json  the same numbers as JSON (future MQTT payload shape)
 *          /camera.jpg   latest camera frame (503 stub until the camera task)
 *
 * Single-threaded sequential accept — one LAN client at a time is the use
 * case; per-socket SO_RCVTIMEO/SO_SNDTIMEO keep a stalled client from wedging
 * the loop. HTTP/1.0-style: every response carries Connection: close.
 * Status sources are /proc + sysfs (same as kbdk-core::hwinfo) — no libs.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <net/if.h>

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int sig) { (void)sig; g_stop = 1; }

/* ---------- status ---------- */

struct status {
    char hostname[64];
    double uptime_s;
    double load1;
    long mem_avail_kb;
    double temp_c;   /* -1000 = n/a */
    char ip[32];     /* "none" if no address */
};

static int read_text(const char *path, char *buf, size_t n)
{
    int fd = open(path, O_RDONLY);
    ssize_t r;
    if (fd < 0)
        return -1;
    r = read(fd, buf, n - 1);
    close(fd);
    if (r <= 0)
        return -1;
    buf[r] = 0;
    return 0;
}

static void iface_ip(const char *ifname, char *out, size_t n)
{
    struct ifreq ifr;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    snprintf(out, n, "none");
    if (fd < 0)
        return;
    memset(&ifr, 0, sizeof ifr);
    snprintf(ifr.ifr_name, IFNAMSIZ, "%s", ifname);
    if (ioctl(fd, SIOCGIFADDR, &ifr) == 0) {
        struct sockaddr_in *sa = (struct sockaddr_in *)&ifr.ifr_addr;
        snprintf(out, n, "%s", inet_ntoa(sa->sin_addr));
    }
    close(fd);
}

static void read_status(struct status *st)
{
    char buf[512];

    memset(st, 0, sizeof *st);
    st->temp_c = -1000;
    if (gethostname(st->hostname, sizeof st->hostname) != 0)
        snprintf(st->hostname, sizeof st->hostname, "unknown");
    if (read_text("/proc/uptime", buf, sizeof buf) == 0)
        st->uptime_s = atof(buf);
    if (read_text("/proc/loadavg", buf, sizeof buf) == 0)
        st->load1 = atof(buf);
    if (read_text("/proc/meminfo", buf, sizeof buf) == 0) {
        char *p = strstr(buf, "MemAvailable:");
        if (p)
            st->mem_avail_kb = atol(p + 13);
    }
    if (read_text("/sys/class/thermal/thermal_zone0/temp", buf, sizeof buf) == 0)
        st->temp_c = atof(buf) / 1000.0;
    iface_ip("wlan0", st->ip, sizeof st->ip);
}

/* ---------- http ---------- */

static int send_all(int c, const void *data, size_t len)
{
    const char *p = data;
    while (len > 0) {
        ssize_t w = write(c, p, len);
        if (w <= 0)
            return -1;
        p += w;
        len -= (size_t)w;
    }
    return 0;
}

static int send_resp(int c, int code, const char *ctype,
                     const void *body, size_t len)
{
    char head[256];
    const char *msg = code == 200 ? "OK" :
                      code == 404 ? "Not Found" :
                      code == 503 ? "Service Unavailable" : "Error";
    int n = snprintf(head, sizeof head,
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n\r\n", code, msg, ctype, len);
    if (send_all(c, head, (size_t)n) < 0)
        return -1;
    return send_all(c, body, len);
}

/* Task 4 replaces this stub with the real camera route. */
static int g_cam_ok = 0;
static void handle_camera(int c)
{
    static const char msg[] = "camera unavailable\n";
    send_resp(c, 503, "text/plain", msg, sizeof msg - 1);
}

static void handle_root(int c)
{
    struct status st;
    char cam[256], page[4096];
    int n;

    char temp[32];

    read_status(&st);
    if (st.temp_c <= -999)
        snprintf(temp, sizeof temp, "n/a");
    else
        snprintf(temp, sizeof temp, "%.1f C", st.temp_c);
    if (g_cam_ok)
        snprintf(cam, sizeof cam,
            "<p><img src=\"/camera.jpg\" width=\"320\" alt=\"camera\"></p>");
    else
        snprintf(cam, sizeof cam, "<p><em>camera unavailable</em></p>");
    n = snprintf(page, sizeof page,
        "<!doctype html><html><head><meta charset=\"utf-8\">"
        "<title>KidBright uAI</title></head><body>"
        "<h1>KidBright uAI — %s</h1>"
        "<ul>"
        "<li>uptime: %.0f s</li>"
        "<li>load(1m): %.2f</li>"
        "<li>mem available: %ld kB</li>"
        "<li>temp: %s</li>"
        "<li>wlan0: %s</li>"
        "</ul>%s"
        "<p><a href=\"/\">Refresh</a> · <a href=\"/status.json\">status.json</a></p>"
        "</body></html>",
        st.hostname, st.uptime_s, st.load1, st.mem_avail_kb,
        temp, st.ip, cam);
    send_resp(c, 200, "text/html", page, (size_t)n);
}

static void handle_json(int c)
{
    struct status st;
    char body[512];
    int n;

    char temp[32];

    read_status(&st);
    if (st.temp_c <= -999)
        snprintf(temp, sizeof temp, "null");
    else
        snprintf(temp, sizeof temp, "%.1f", st.temp_c);
    n = snprintf(body, sizeof body,
        "{\"hostname\":\"%s\",\"uptime_s\":%.0f,\"load1\":%.2f,"
        "\"mem_avail_kb\":%ld,\"temp_c\":%s,\"ip\":\"%s\",\"camera\":%s}\n",
        st.hostname, st.uptime_s, st.load1, st.mem_avail_kb,
        temp, st.ip, g_cam_ok ? "true" : "false");
    send_resp(c, 200, "application/json", body, (size_t)n);
}

static void handle_client(int c)
{
    char req[1024], path[256];
    ssize_t r = read(c, req, sizeof req - 1);

    if (r <= 0)
        return;
    req[r] = 0;
    /* request line: METHOD SP PATH SP VERSION */
    if (sscanf(req, "%*s %255s", path) != 1)
        return;
    if (strcmp(path, "/") == 0)
        handle_root(c);
    else if (strcmp(path, "/status.json") == 0)
        handle_json(c);
    else if (strcmp(path, "/camera.jpg") == 0)
        handle_camera(c);
    else
        send_resp(c, 404, "text/plain", "not found\n", 10);
}

/*
 * Self-daemonize (same reason as kbrun): this adbd kills the whole process
 * group when the shell session closes — `(cmd &)` does NOT survive over adb
 * (it does over the serial console). -d forks, setsids, points stdio at
 * /tmp/webserv.log and writes /tmp/webserv.pid.
 */
static void daemonize(void)
{
    int sync_pipe[2];
    pid_t pid;
    int fd;
    char b;
    FILE *pf;

    /* Pipe-synced like kbrun: the parent must not exit until the child has
     * setsid()'d, or adbd's process-group kill (fired when the adb command
     * exits) reaps the child first. */
    if (pipe(sync_pipe) < 0) { perror("pipe"); exit(1); }
    pid = fork();
    if (pid < 0) { perror("fork"); exit(1); }
    if (pid > 0) {
        close(sync_pipe[1]);
        if (read(sync_pipe[0], &b, 1) != 1) {
            fprintf(stderr, "webserv: daemon failed to start\n");
            exit(1);
        }
        printf("webserv: daemon pid %d\n", (int)pid);
        exit(0);
    }
    close(sync_pipe[0]);
    setsid();
    fd = open("/tmp/webserv.log", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        dup2(fd, 1);
        dup2(fd, 2);
        if (fd > 2)
            close(fd);
    }
    close(0);
    pf = fopen("/tmp/webserv.pid", "w");
    if (pf) {
        fprintf(pf, "%d\n", (int)getpid());
        fclose(pf);
    }
    b = '1';
    write(sync_pipe[1], &b, 1);
    close(sync_pipe[1]);
}

int main(int argc, char **argv)
{
    int port = 8080;
    int s, one = 1, i, daemon = 0;
    struct sockaddr_in addr;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0)
            daemon = 1;
        else
            port = atoi(argv[i]);
    }
    if (daemon)
        daemonize();

    /* sigaction WITHOUT SA_RESTART: musl's signal() restarts syscalls, which
     * would leave the loop parked in accept() after SIGTERM (no "bye" until
     * one more connection arrives). EINTR from accept re-checks g_stop. */
    {
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = on_sig;
        sigaction(SIGINT, &sa, NULL);
        sigaction(SIGTERM, &sa, NULL);
        signal(SIGPIPE, SIG_IGN);
    }

    s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) { perror("socket"); return 1; }
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((unsigned short)port);
    if (bind(s, (struct sockaddr *)&addr, sizeof addr) < 0) {
        perror("bind");
        return 1;
    }
    if (listen(s, 4) < 0) { perror("listen"); return 1; }
    printf("webserv: listening on :%d\n", port);
    fflush(stdout);

    while (!g_stop) {
        struct timeval tv = { 5, 0 };
        int c = accept(s, NULL, NULL);
        if (c < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        handle_client(c);
        close(c);
    }
    close(s);
    printf("webserv: bye\n");
    return 0;
}
