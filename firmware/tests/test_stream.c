/* stream.c against real local servers: a plain TCP server, and openssl s_server for TLS with a test
 * root (verified), without it (refused), and trust on first use (accepted, then a changed certificate
 * refused). */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "comp/mem.h"
#include "comp/net.h"
#include "comp/stream.h"
#include "comp/tls.h"
#include "comp/util.h"
#include "test.h"

static bool wait_open(stream_t *s, int ms)
{
    bool r = false;
    for (int i = 0; i < ms && !r; i++) {
        stream_poll(s);
        stream_state_t st = stream_state(s);
        if (st == STREAM_OPEN)
            r = true;
        else if (st == STREAM_ERROR || st == STREAM_CLOSED)
            break;
        else
            usleep(1000);
    }
    if (getenv("STREAM_DEBUG"))
        printf("    wait_open: %s\n", r ? "open" : stream_error(s));
    return r;
}

static int wait_line(stream_t *s, char *line, int max, int ms)
{
    for (int i = 0; i < ms; i++) {
        stream_poll(s);
        int n = stream_gets(s, line, max);
        if (n >= 0)
            return n;
        usleep(1000);
    }
    return -1;
}

TEST(stream_plain_tcp)
{
    int l = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t al = sizeof a;
    CHECK(bind(l, (struct sockaddr *)&a, sizeof a) == 0 && listen(l, 1) == 0);
    getsockname(l, (struct sockaddr *)&a, &al);
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {                              /* the server: greet, then echo one line upper-cased */
        int c = accept(l, NULL, NULL);
        const char *hi = "hello\r\nworld\n";
        if (write(c, hi, strlen(hi)) < 0)
            _exit(1);
        char b[64];
        int n = (int)read(c, b, sizeof b);
        for (int i = 0; i < n; i++)
            if (b[i] >= 'a' && b[i] <= 'z')
                b[i] = (char)(b[i] - 32);
        if (n > 0 && write(c, b, (size_t)n) < 0)
            _exit(1);
        close(c);
        _exit(0);
    }
    close(l);
    app_mem_reset();
    wifi_enable(true);
    stream_t *s = stream_alloc();
    CHECK(stream_connect(s, "127.0.0.1", ntohs(a.sin_port), TLS_NONE));
    CHECK(stream_printf(s, "ping %d\n", 42) == 8);  /* queued while connecting */
    CHECK(wait_open(s, 2000));
    char line[64];
    CHECK(wait_line(s, line, sizeof line, 2000) == 5 && !strcmp(line, "hello"));
    CHECK(wait_line(s, line, sizeof line, 2000) == 5 && !strcmp(line, "world"));
    CHECK(wait_line(s, line, sizeof line, 2000) == 7 && !strcmp(line, "PING 42"));
    for (int i = 0; i < 2000 && stream_state(s) == STREAM_OPEN; i++) {
        stream_poll(s);
        usleep(1000);
    }
    CHECK(stream_state(s) == STREAM_CLOSED);
    stream_close(s);
    waitpid(pid, NULL, 0);
    /* nobody listening */
    CHECK(stream_connect(s, "127.0.0.1", 1, TLS_NONE));
    CHECK(!wait_open(s, 2000) && stream_state(s) == STREAM_ERROR);
}

/* ---------- TLS ---------- */

static char dir[300];

#pragma GCC diagnostic ignored "-Wformat-nonliteral"
static void sh(const char *fmt, const char *arg)
{
    char cmd[2000];
    snprintf(cmd, sizeof cmd, fmt, dir, arg ? arg : "");
    int r = system(cmd);
    CHECK(r == 0);
}

static void make_certs(void)
{
    snprintf(dir, sizeof dir, "%s/certs", host_root());
    char cmd[400];
    snprintf(cmd, sizeof cmd, "mkdir -p '%s'", dir);
    CHECK(system(cmd) == 0);
    const char *dates = "-not_before 20260101000000Z -not_after 20300101000000Z";
    char f[2000];
    snprintf(f, sizeof f,
             "cd '%%s' && openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -keyout ca.key -out ca.pem "
             "-subj '/CN=Comp Test Root' %s -addext basicConstraints=critical,CA:TRUE -addext keyUsage=critical,keyCertSign "
             ">/dev/null 2>&1 && openssl x509 -in ca.pem -outform der -out ca.der%%s", dates);
    sh(f, "");
    /* a server certificate for "localhost" from the root, and a self-signed impostor */
    snprintf(f, sizeof f,
             "cd '%%s' && openssl req -newkey rsa:2048 -nodes -keyout srv.key -out srv.csr -subj /CN=localhost >/dev/null 2>&1 && "
             "openssl x509 -req -in srv.csr -CA ca.pem -CAkey ca.key -CAcreateserial -out srv.pem %s "
             "-extfile <(printf 'subjectAltName=DNS:localhost') >/dev/null 2>&1%%s", dates);
    char wrapped[2100];
    snprintf(wrapped, sizeof wrapped, "bash -c \"%s\"", f);
    sh(wrapped, "");
    snprintf(f, sizeof f,
             "cd '%%s' && openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -keyout other.key -out other.pem "
             "-subj /CN=localhost %s >/dev/null 2>&1%%s", dates);
    sh(f, "");
}

static pid_t serve(int port, const char *cert, const char *key)
{
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        char p[16], c[400], k[400];
        snprintf(p, sizeof p, "127.0.0.1:%d", port);
        snprintf(c, sizeof c, "%s/%s", dir, cert);
        snprintf(k, sizeof k, "%s/%s", dir, key);
        freopen("/dev/null", "w", stdout);
        freopen("/dev/null", "w", stderr);
        execlp("openssl", "openssl", "s_server", "-accept", p, "-cert", c, "-key", k, "-rev",
               "-tls1_2", "-quiet", (char *)NULL);
        _exit(127);
    }
    /* wait until it listens */
    for (int i = 0; i < 300; i++) {
        int t = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
        bool ok = connect(t, (struct sockaddr *)&a, sizeof a) == 0;
        close(t);
        if (ok)
            break;
        usleep(10000);
    }
    return pid;
}

static void stop(pid_t pid)
{
    kill(pid, SIGTERM);
    waitpid(pid, NULL, 0);
}

static unsigned char ca_der[4096];

TEST(stream_tls)
{
    make_certs();
    char path[400];
    snprintf(path, sizeof path, "%s/ca.der", dir);
    FILE *f = fopen(path, "rb");
    size_t ca_len = f ? fread(ca_der, 1, sizeof ca_der, f) : 0;
    if (f)
        fclose(f);
    CHECK(ca_len > 100);
    int port = 20000 + getpid() % 20000;
    app_mem_reset();
    wifi_enable(true);
    stream_t *s = stream_alloc();
    char line[128];

    /* trusted: the handshake completes and data flows (s_server -rev reverses each line);
     * the handshake has been answered once a reply line comes back */
    tls_trust_der(ca_der, ca_len);
    pid_t pid = serve(port, "srv.pem", "srv.key");
    CHECK(stream_connect(s, "localhost", port, TLS_VERIFY));
    CHECK(wait_open(s, 5000));
    CHECK(stream_printf(s, "secure hello\n") > 0);
    CHECK(wait_line(s, line, sizeof line, 5000) >= 0 && !strcmp(line, "olleh eruces"));
    if (getenv("STREAM_DEBUG"))
        printf("    TLS heap peak %zu bytes\n", host_tls_peak(stream_socket(s)));
    stream_close(s);
    stop(pid);

    /* the same server without the root: refused */
    tls_trust_der(NULL, 0);
    pid = serve(port + 1, "srv.pem", "srv.key");
    CHECK(stream_connect(s, "localhost", port + 1, TLS_VERIFY));
    CHECK(!wait_open(s, 5000));
    CHECK(stream_state(s) == STREAM_ERROR && strstr(stream_error(s), "trusted"));
    stream_close(s);
    stop(pid);

    /* the right root but the wrong name */
    tls_trust_der(ca_der, ca_len);
    pid = serve(port + 2, "srv.pem", "srv.key");
    CHECK(stream_connect(s, "127.0.0.1", port + 2, TLS_VERIFY));
    CHECK(!wait_open(s, 5000) && strstr(stream_error(s), "different name"));
    stream_close(s);
    stop(pid);

    /* trust on first use: the first certificate is remembered, a different one refused */
    pid = serve(port + 3, "other.pem", "other.key");
    CHECK(stream_connect(s, "localhost", port + 3, TLS_TOFU));
    CHECK(wait_open(s, 5000));
    stream_close(s);
    stop(pid);
    pid = serve(port + 3, "srv.pem", "srv.key");
    CHECK(stream_connect(s, "localhost", port + 3, TLS_TOFU));
    CHECK(!wait_open(s, 5000) && strstr(stream_error(s), "changed"));
    stream_close(s);
    stop(pid);
    tofu_forget("localhost", port + 3);
    pid = serve(port + 3, "srv.pem", "srv.key");
    CHECK(stream_connect(s, "localhost", port + 3, TLS_TOFU));
    CHECK(wait_open(s, 5000));
    stream_close(s);
    stop(pid);
}

/* Optional, needs the internet: STREAM_REAL="host:port host:port ..." connects to each with
 * certificate checks and reports the TLS heap peak (used to size STREAM_TLS_HEAP). */
TEST(stream_real_servers)
{
    const char *list = getenv("STREAM_REAL");
    if (!list)
        return;
    char buf[512];
    str_copy(buf, list, sizeof buf);
    app_mem_reset();
    wifi_enable(true);
    stream_t *s = stream_alloc();
    for (char *tok = strtok(buf, " "); tok; tok = strtok(NULL, " ")) {
        char *c = strchr(tok, ':');
        if (!c)
            continue;
        *c = 0;
        stream_connect(s, tok, atoi(c + 1), TLS_VERIFY);
        bool ok = wait_open(s, 15000);
        if (!ok) {
            uint8_t v = 0;
            bool info = net_tls_info(stream_socket(s), &v, NULL);
            printf("    (state %d, sock %d, net state %d, tls info %d verify 0x%x, net error '%s')\n", stream_state(s),
                   stream_socket(s), net_state(stream_socket(s)), info, v, net_error(stream_socket(s)));
        }
        printf("    %-28s %-6s peak %6zu  %s\n", tok, ok ? "ok" : "FAIL", host_tls_peak(stream_socket(s)), ok ? "" : stream_error(s));
        stream_close(s);
    }
}
