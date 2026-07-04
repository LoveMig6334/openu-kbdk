/*
 * webserv.c — raw-socket HTTP server for the KidBright µAI (port 8080).
 *
 * Routes:  /             HTML status page + live camera snapshot
 *          /status.json  the same numbers as JSON (future MQTT payload shape)
 *          /camera.jpg   latest camera frame (colour-corrected JPEG)
 *
 * Single-threaded sequential accept — one LAN client at a time is the use
 * case; per-socket SO_RCVTIMEO/SO_SNDTIMEO keep a stalled client from wedging
 * the loop. HTTP/1.0-style: every response carries Connection: close.
 * Status sources are /proc + sysfs (same as kbdk-core::hwinfo) — no libs.
 *
 * Camera: the proven camcc.c MPP path (dlopen'd VI+ISP, NV21M) runs on a
 * background thread keeping a latest-frame RGB buffer, gray-world white
 * balanced (nnacam.cpp's update_awb — fixed U/V offsets can't neutralise the
 * ISP's green cast). /camera.jpg encodes it with the vendored public-domain
 * tiny_jpeg. Camera-init failure degrades: the server runs, the route 503s.
 * Run with LD_LIBRARY_PATH=/usr/lib/eyesee-mpp:/usr/lib.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <pthread.h>
#include <dlfcn.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <linux/videodev2.h>

#include "media/mm_common.h"
#include "media/mm_comm_sys.h"
#include "media/mm_comm_video.h"
#include "media/mm_comm_vi.h"

#undef ABS   /* MPP's plat_math.h and tiny_jpeg both define it (same meaning) */
#define TJE_IMPLEMENTATION
#include "tiny_jpeg.h"

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int sig) { (void)sig; g_stop = 1; }

/* ---------- camera (MPP capture thread -> latest RGB frame) ---------- */

/* board musl 1.1.16 has plain dlsym, not the cross toolchain's __dlsym_time64 */
extern void *aw_dlsym(void *handle, const char *symbol) __asm__("dlsym");

static int (*SYS_SetConf)(const MPP_SYS_CONF_S*);
static int (*SYS_Init)(void);
static int (*SYS_Exit)(void);
static int (*ISP_Init)(void);
static int (*ISP_Run)(int);
static int (*ISP_Stop)(int);
static int (*ISP_Exit)(void);
static int (*VI_CreateVipp)(int);
static int (*VI_SetVippAttr)(int, VI_ATTR_S*);
static int (*VI_EnableVipp)(int);
static int (*VI_DisableVipp)(int);
static int (*VI_DestoryVipp)(int);
static int (*VI_CreateVirChn)(int, int, void*);
static int (*VI_EnableVirChn)(int, int);
static int (*VI_DisableVirChn)(int, int);
static int (*VI_DestoryVirChn)(int, int);
static int (*VI_GetFrame)(int, int, VIDEO_FRAME_INFO_S*, int);
static int (*VI_ReleaseFrame)(int, int, VIDEO_FRAME_INFO_S*);

static int resolve(void)
{
    const char *libs[] = { "/usr/lib/eyesee-mpp/libmedia_mpp.so",
                           "/usr/lib/eyesee-mpp/libmpp_isp.so",
                           "/usr/lib/eyesee-mpp/libmpp_vi.so" };
    for (size_t i = 0; i < sizeof libs / sizeof libs[0]; i++)
        if (!dlopen(libs[i], RTLD_NOW | RTLD_GLOBAL)) {
            fprintf(stderr, "dlopen %s: %s\n", libs[i], dlerror());
            return -1;
        }
    #define SYM(v,name) do{ *(void**)(&v)=aw_dlsym(RTLD_DEFAULT,name); \
        if(!v){ fprintf(stderr,"dlsym %s failed\n",name); return -1; } }while(0)
    SYM(SYS_SetConf,"AW_MPI_SYS_SetConf"); SYM(SYS_Init,"AW_MPI_SYS_Init"); SYM(SYS_Exit,"AW_MPI_SYS_Exit");
    SYM(ISP_Init,"AW_MPI_ISP_Init"); SYM(ISP_Run,"AW_MPI_ISP_Run");
    SYM(ISP_Stop,"AW_MPI_ISP_Stop"); SYM(ISP_Exit,"AW_MPI_ISP_Exit");
    SYM(VI_CreateVipp,"AW_MPI_VI_CreateVipp"); SYM(VI_SetVippAttr,"AW_MPI_VI_SetVippAttr");
    SYM(VI_EnableVipp,"AW_MPI_VI_EnableVipp"); SYM(VI_DisableVipp,"AW_MPI_VI_DisableVipp");
    SYM(VI_DestoryVipp,"AW_MPI_VI_DestoryVipp");
    SYM(VI_CreateVirChn,"AW_MPI_VI_CreateVirChn"); SYM(VI_EnableVirChn,"AW_MPI_VI_EnableVirChn");
    SYM(VI_DisableVirChn,"AW_MPI_VI_DisableVirChn"); SYM(VI_DestoryVirChn,"AW_MPI_VI_DestoryVirChn");
    SYM(VI_GetFrame,"AW_MPI_VI_GetFrame"); SYM(VI_ReleaseFrame,"AW_MPI_VI_ReleaseFrame");
    #undef SYM
    return 0;
}

static int g_isp = 0;
static void *isp_thread(void *a) { (void)a; ISP_Run(g_isp); return NULL; }

enum { CAM_W = 320, CAM_H = 240 };
#define CLAMP8(x) ((x)<0?0:(x)>255?255:(x))

/* BT.601 coeffs with saturation folded in (<<8), camcc.c's proven values */
static int RV, GU, GV, BU;
static const int SH = 8;
static int gR = 256, gG = 256, gB = 256;   /* gray-world gains, <<8, EMA */

static void update_awb(const uint8_t *Y, const uint8_t *VU, int W, int H)
{
    int side = (W < H) ? W : H;
    int xoff = (W - side) / 2, yoff = (H - side) / 2;
    long sr = 0, sg = 0, sb = 0;
    int n = 0;
    for (int oy = 0; oy < 32; oy++) {
        int sy = yoff + oy * side / 32;
        const uint8_t *yl = Y + (size_t)sy * W;
        const uint8_t *cl = VU + (size_t)(sy >> 1) * W;
        for (int ox = 0; ox < 32; ox++) {
            int sx = xoff + ox * side / 32;
            int yv = yl[sx];
            int ci = (sx >> 1) << 1;
            int cv = cl[ci] - 128, cu = cl[ci + 1] - 128;
            int r = yv + ((cv * RV) >> SH);
            int g = yv - ((cu * GU + cv * GV) >> SH);
            int b = yv + ((cu * BU) >> SH);
            sr += CLAMP8(r); sg += CLAMP8(g); sb += CLAMP8(b); n++;
        }
    }
    if (!n || sr <= 0 || sg <= 0 || sb <= 0)
        return;
    long t = (sr + sg + sb) / 3;
    int nR = (int)(t * 256 / sr), nG = (int)(t * 256 / sg), nB = (int)(t * 256 / sb);
    const int lo = 102, hi = 640;
    if (nR < lo) nR = lo; if (nR > hi) nR = hi;
    if (nG < lo) nG = lo; if (nG > hi) nG = hi;
    if (nB < lo) nB = lo; if (nB > hi) nB = hi;
    gR = (gR * 7 + nR) >> 3;
    gG = (gG * 7 + nG) >> 3;
    gB = (gB * 7 + nB) >> 3;
}

/* full-frame NV21 -> RGB with the AWB gains folded in */
static void nv21_to_rgb(const uint8_t *Y, const uint8_t *VU, int W, int H,
                        unsigned char *rgb)
{
    for (int dy = 0; dy < H; dy++) {
        const uint8_t *yl = Y + (size_t)dy * W;
        const uint8_t *cl = VU + (size_t)(dy >> 1) * W;
        unsigned char *out = rgb + (size_t)dy * W * 3;
        for (int dx = 0; dx < W; dx++) {
            int yv = yl[dx];
            int ci = (dx >> 1) << 1;
            int cv = cl[ci] - 128;
            int cu = cl[ci + 1] - 128;
            int r = (yv + ((cv * RV) >> SH)) * gR >> 8;
            int g = (yv - ((cu * GU + cv * GV) >> SH)) * gG >> 8;
            int b = (yv + ((cu * BU) >> SH)) * gB >> 8;
            out[0] = CLAMP8(r);
            out[1] = CLAMP8(g);
            out[2] = CLAMP8(b);
            out += 3;
        }
    }
}

static unsigned char g_rgb[CAM_W * CAM_H * 3];
static pthread_mutex_t g_rgb_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_rgb_valid = 0;
static pthread_t g_isp_t, g_cap_t;
static int g_cam_up = 0;   /* MPP pieces to tear down (bitmask-free: all-or-nothing) */

static void *capture_thread(void *a)
{
    static unsigned char tmp[CAM_W * CAM_H * 3];
    (void)a;
    while (!g_stop) {
        VIDEO_FRAME_INFO_S fi;
        VIDEO_FRAME_S *fr;
        uint8_t *Y, *VU;
        long ysum = 0;
        int i;

        memset(&fi, 0, sizeof fi);
        if (VI_GetFrame(0, 0, &fi, 2000) != SUCCESS)
            continue;
        fr = &fi.VFrame;
        Y = fr->mpVirAddr[0];
        VU = fr->mpVirAddr[1];
        if (!Y || !VU) {
            VI_ReleaseFrame(0, 0, &fi);
            continue;
        }
        for (i = 0; i < 256; i++)
            ysum += Y[(size_t)i * CAM_W * CAM_H / 256];
        if (ysum / 256 < 8) {                 /* all-black glitch frame */
            VI_ReleaseFrame(0, 0, &fi);
            continue;
        }
        update_awb(Y, VU, CAM_W, CAM_H);
        nv21_to_rgb(Y, VU, CAM_W, CAM_H, tmp);
        VI_ReleaseFrame(0, 0, &fi);
        pthread_mutex_lock(&g_rgb_mu);
        memcpy(g_rgb, tmp, sizeof g_rgb);
        g_rgb_valid = 1;
        pthread_mutex_unlock(&g_rgb_mu);
    }
    return NULL;
}

static int cam_init(void)
{
    const double sat = 1.6;   /* camcc.c's proven panel saturation */
    MPP_SYS_CONF_S sys;
    VI_ATTR_S attr;

    RV = (int)(1.402 * sat * 256 + 0.5);
    GU = (int)(0.344 * sat * 256 + 0.5);
    GV = (int)(0.714 * sat * 256 + 0.5);
    BU = (int)(1.772 * sat * 256 + 0.5);

    if (resolve() < 0)
        return -1;
    memset(&sys, 0, sizeof sys);
    sys.nAlignWidth = 32;
    SYS_SetConf(&sys);
    if (SYS_Init() != SUCCESS) {
        fprintf(stderr, "SYS_Init failed\n");
        return -1;
    }
    ISP_Init();
    pthread_create(&g_isp_t, NULL, isp_thread, NULL);
    usleep(200000);

    memset(&attr, 0, sizeof attr);
    attr.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    attr.memtype = V4L2_MEMORY_MMAP;
    attr.format.pixelformat = V4L2_PIX_FMT_NV21M;
    attr.format.field = V4L2_FIELD_NONE;
    attr.format.width = CAM_W;
    attr.format.height = CAM_H;
    attr.nbufs = 5;
    attr.nplanes = 2;
    attr.fps = 30;
    attr.capturemode = V4L2_MODE_VIDEO;
    if (VI_CreateVipp(0) != SUCCESS) goto fail_isp;
    VI_SetVippAttr(0, &attr);
    if (VI_EnableVipp(0) != SUCCESS) goto fail_vipp;
    if (VI_CreateVirChn(0, 0, NULL) != SUCCESS) goto fail_vipp_en;
    if (VI_EnableVirChn(0, 0) != SUCCESS) goto fail_chn;

    pthread_create(&g_cap_t, NULL, capture_thread, NULL);
    g_cam_up = 1;
    return 0;

fail_chn:     VI_DestoryVirChn(0, 0);
fail_vipp_en: VI_DisableVipp(0);
fail_vipp:    VI_DestoryVipp(0);
fail_isp:     ISP_Stop(g_isp); pthread_join(g_isp_t, NULL); ISP_Exit(); SYS_Exit();
    fprintf(stderr, "camera init failed\n");
    return -1;
}

static void cam_teardown(void)
{
    if (!g_cam_up)
        return;
    pthread_join(g_cap_t, NULL);   /* g_stop already set */
    VI_DisableVirChn(0, 0);
    VI_DestoryVirChn(0, 0);
    VI_DisableVipp(0);
    VI_DestoryVipp(0);
    ISP_Stop(g_isp);
    pthread_join(g_isp_t, NULL);
    ISP_Exit();
    SYS_Exit();
}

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

static int g_cam_ok = 0;

/* JPEG buffer callback for tiny_jpeg */
struct jbuf { unsigned char *p; size_t len, cap; };
static void jbuf_write(void *ctx, void *data, int n)
{
    struct jbuf *b = ctx;
    if (b->len + (size_t)n <= b->cap) {
        memcpy(b->p + b->len, data, (size_t)n);
        b->len += (size_t)n;
    }
}

static void handle_camera(int c)
{
    static unsigned char rgb[CAM_W * CAM_H * 3];
    static unsigned char jpg[256 * 1024];
    struct jbuf b = { jpg, 0, sizeof jpg };
    int ok;

    pthread_mutex_lock(&g_rgb_mu);
    ok = g_rgb_valid;
    if (ok)
        memcpy(rgb, g_rgb, sizeof rgb);
    pthread_mutex_unlock(&g_rgb_mu);
    if (!ok || !g_cam_ok) {
        static const char msg[] = "camera unavailable\n";
        send_resp(c, 503, "text/plain", msg, sizeof msg - 1);
        return;
    }
    if (!tje_encode_with_func(jbuf_write, &b, 3, CAM_W, CAM_H, 3, rgb) ||
        b.len == 0) {
        static const char msg[] = "encode failed\n";
        send_resp(c, 503, "text/plain", msg, sizeof msg - 1);
        return;
    }
    send_resp(c, 200, "image/jpeg", b.p, b.len);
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

    /* Camera up-front, once; failure degrades to a status-only server.
     * alarm() guards a hung MPP init (visible in the log if it fires). */
    alarm(30);
    if (cam_init() == 0)
        g_cam_ok = 1;
    else
        fprintf(stderr, "webserv: running without camera\n");
    alarm(0);

    printf("webserv: listening on :%d (camera %s)\n", port,
           g_cam_ok ? "on" : "OFF");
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
    cam_teardown();
    printf("webserv: bye\n");
    fflush(stdout);
    /* skip atexit/static-dtor territory after MPP teardown (cf. kbrun) */
    _exit(0);
}
