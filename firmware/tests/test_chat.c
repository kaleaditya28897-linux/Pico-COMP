/* The chat app against tests/irc_server.py: SASL sign-in, a taken nickname, joining, topic and
 * names, mentions, private messages (their own window), actions, PING, colour codes, sending. */
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include "comp/net.h"
#include "comp/term.h"
#include "comp/tls.h"
#include "comp/util.h"
#include "test.h"

static FILE *srv_out;
static pid_t srv;

static bool wait_screen(const char *text, int ms)
{
    for (int i = 0; i < ms / 5; i++) {
        run(1);
        if (screen_has(text))
            return true;
        usleep(4000);
    }
    return false;
}

/* what the client sent, as the server printed it: waits (running the system) for a line starting
 * with want, consuming the lines before it */
static char got[8192];
static size_t got_len;

static bool client_sent(const char *want)
{
    for (int i = 0; i < 600; i++) {
        char *nl;
        while ((nl = memchr(got, '\n', got_len))) {
            *nl = 0;
            bool hit = str_starts(got, want);
            size_t used = (size_t)(nl - got) + 1;
            memmove(got, got + used, got_len - used);
            got_len -= used;
            if (hit)
                return true;
        }
        ssize_t r = read(fileno(srv_out), got + got_len, sizeof got - got_len - 1);
        if (r > 0)
            got_len += (size_t)r;
        else {
            run(1);
            usleep(4000);
        }
    }
    printf("    (client never sent \"%s\")\n", want);
    return false;
}

TEST(chat_irc)
{
    int port = 30000 + getpid() % 20000;
    int out[2];
    CHECK(pipe(out) == 0);
    fflush(stdout);
    srv = fork();
    if (srv == 0) {
        dup2(out[1], 1);
        close(out[0]);
        char p[16];
        snprintf(p, sizeof p, "%d", port);
        execlp("python3", "python3", COMP_TESTS_DIR "/irc_server.py", p, (char *)NULL);
        _exit(127);
    }
    close(out[1]);
    srv_out = fdopen(out[0], "r");
    fcntl(out[0], F_SETFL, O_NONBLOCK);
    got_len = 0;
    CHECK(client_sent("ready"));

    wifi_enable(true);
    cfg_set("wifi_ssid", "HomeNet");
    cfg_set("chat_server", "localhost");
    cfg_set_int("chat_port", port);
    cfg_set_int("chat_tls", 0);
    cfg_set("chat_nick", "tester");
    cfg_set("chat_pass", "secret");
    cfg_set("chat_channels", "#comp");
    app_open("chat", NULL);
    CHECK(wait_screen("signed in", 3000));
    CHECK(client_sent("CAP REQ :sasl") && client_sent("NICK tester"));
    CHECK(client_sent("NICK tester_"));          /* "tester" was taken */
    CHECK(client_sent("AUTHENTICATE dGVzdGVyAHRlc3RlcgBzZWNyZXQ="));   /* tester\0tester\0secret */
    CHECK(client_sent("JOIN #comp"));
    CHECK(wait_screen("#comp", 3000));
    CHECK(client_sent("PONG :xyz"));
    run(20);
    /* the server window is in front; #comp has a mention, bob's private message a window of its own */
    CHECK(screen_has("#comp!") && screen_has("bob!"));
    key(KEY_F2);
    CHECK(wait_screen("hi tester_ bold red", 1000));
    CHECK(screen_has("topic: The topic is caf\x82"));
    CHECK(screen_has("here: tester_ alice"));
    CHECK(screen_has("* carol waves"));
    keys("hello there\n");
    CHECK(client_sent("PRIVMSG #comp :hello there"));
    CHECK(wait_screen("echo hello there", 2000));
    CHECK(screen_has("<tester_> hello there"));
    if (getenv("SHOW"))
        dump_screen();
    key(KEY_F2);
    run(2);
    CHECK(screen_has("<bob> private hello") && screen_has("bob> "));
    /* leaving keeps the connection; a mention elsewhere shows in the status bar */
    key(KEY_ESC);
    run(2);
    CHECK(app_front() != app_find("chat"));
    app_open("chat", NULL);
    run(2);
    keys("/join #other\n");
    CHECK(client_sent("JOIN #other"));
    CHECK(wait_screen("you joined #other", 2000));
    keys("/quit\n");
    CHECK(client_sent("QUIT"));
    CHECK(wait_screen("not connected", 3000));
    fclose(srv_out);
    kill(srv, SIGTERM);
    waitpid(srv, NULL, 0);
}

/* rows on screen that contain text */
static int rows_with(const char *text)
{
    int n = 0;
    for (int y = 0; y < term_rows(); y++)
        n += strstr(row(y), text) != NULL;
    return n;
}

static bool open_window(const char *name)
{
    key(KEY_F3);
    run(1);
    if (!select_item(name))
        return false;
    key(KEY_ENTER);
    run(2);
    return true;
}

static unsigned char mx_ca[4096];

/* Matrix against tests/matrix_server.py (TLS): server discovery, password sign-in (the password is
 * not kept, the token is), the first sync (names from state, heroes, encrypted rooms, an invitation,
 * backlog without alarms), sending through a rate limit with the echo dropped, a reply's quote
 * removed, emotes, joining (an invitation and an alias), leaving, a new direct chat, a mention while
 * elsewhere, reconnecting without repeats, signing out, a wrong password and access-token sign-in. */
TEST(chat_matrix)
{
    char d[400], cmd[2000];
    snprintf(d, sizeof d, "%s/xcerts", host_root());
    snprintf(cmd, sizeof cmd,
             "bash -c \"mkdir -p '%s' && cd '%s' && "
             "openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -keyout ca.key -out ca.pem -subj '/CN=Matrix Test Root' "
             "-not_before 20260101000000Z -not_after 20300101000000Z -addext basicConstraints=critical,CA:TRUE "
             "-addext keyUsage=critical,keyCertSign && openssl x509 -in ca.pem -outform der -out ca.der && "
             "openssl req -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -keyout srv.key -out srv.csr -subj /CN=localhost && "
             "openssl x509 -req -in srv.csr -CA ca.pem -CAkey ca.key -CAcreateserial -out srv.pem "
             "-not_before 20260101000000Z -not_after 20300101000000Z -extfile <(printf 'subjectAltName=DNS:localhost')\" >/dev/null 2>&1",
             d, d);
    CHECK(system(cmd) == 0);
    snprintf(cmd, sizeof cmd, "%s/ca.der", d);
    FILE *f = fopen(cmd, "rb");
    size_t cal = f ? fread(mx_ca, 1, sizeof mx_ca, f) : 0;
    if (f)
        fclose(f);
    CHECK(cal > 100);
    tls_trust_der(mx_ca, cal);

    int port = 20000 + (getpid() + 999) % 20000;
    int out[2];
    CHECK(pipe(out) == 0);
    fflush(stdout);
    srv = fork();
    if (srv == 0) {
        dup2(out[1], 1);
        close(out[0]);
        char p[16], c[500], k[500];
        snprintf(p, sizeof p, "%d", port);
        snprintf(c, sizeof c, "%s/srv.pem", d);
        snprintf(k, sizeof k, "%s/srv.key", d);
        execlp("python3", "python3", COMP_TESTS_DIR "/matrix_server.py", p, c, k, (char *)NULL);
        _exit(127);
    }
    close(out[1]);
    srv_out = fdopen(out[0], "r");
    fcntl(out[0], F_SETFL, O_NONBLOCK);
    got_len = 0;
    CHECK(client_sent("ready"));
    wifi_enable(true);
    cfg_set("wifi_ssid", "HomeNet");

    char id[64], s[200];
    snprintf(id, sizeof id, "@ada:localhost:%d", port);
    /* sign in: the server is found through .well-known */
    app_open("chat", NULL);
    run(2);
    CHECK(screen_has("Press Enter to set up"));
    key(KEY_ENTER);
    run(1);
    CHECK(select_item("Matrix: sign in with a password"));
    key(KEY_ENTER);
    snprintf(s, sizeof s, "%s\n", id);
    keys(s);
    keys("s3cret\x82\n");                         /* CP437 e-acute goes out as UTF-8 */
    key(KEY_ENTER);
    CHECK(client_sent("wellknown"));
    CHECK(client_sent("login ok"));
    snprintf(s, sizeof s, "connected as %s", id);
    CHECK(wait_screen(s, 5000));
    CHECK(!strcmp(cfg_get("mx_token", ""), "syt_tok"));
    snprintf(s, sizeof s, "https://localhost:%d", port);
    CHECK(!strcmp(cfg_get("mx_server", ""), s));
    char cfgtext[4096] = "";
    f = fopen(data_path("emmc/settings.cfg"), "r");
    if (f) {
        cfgtext[fread(cfgtext, 1, sizeof cfgtext - 1, f)] = 0;
        fclose(f);
    }
    CHECK(strstr(cfgtext, "syt_tok") && !strstr(cfgtext, "s3cret"));
    /* the first sync: windows named from state and heroes; backlog marks nothing unread */
    CHECK(screen_has(" Lobby ") && screen_has(" carol ") && screen_has(" Secret"));
    CHECK(!screen_has("Lobby*") && !screen_has("carol!"));
    CHECK(screen_has("dave invited you to Party"));
    CHECK(open_window("Matrix Lobby"));
    CHECK(screen_has("<bob> Welcome to the caf\x82, everyone"));
    CHECK(screen_has("<ada> my old message"));
    CHECK(screen_has("<bob> line one") && screen_has("      line two"));
    /* sending: rate limited once, then sent; the server's echo is not shown twice */
    keys("hello ping\n");
    CHECK(client_sent("ratelimited"));
    snprintf(s, sizeof s, "send !lobby:localhost:%d m.text 'hello ping' new", port);
    CHECK(client_sent(s));
    CHECK(wait_screen("<bob> Pong, ada!", 5000));
    CHECK(!screen_has("> <@ada"));
    run(20);
    CHECK(rows_with("hello ping") == 1);
    keys("/me waves\n");
    snprintf(s, sizeof s, "send !lobby:localhost:%d m.emote 'waves' new", port);
    CHECK(client_sent(s));
    CHECK(screen_has("* ada waves"));
    /* an encrypted room */
    CHECK(open_window("Matrix Secret"));
    CHECK(screen_has("<bob> [encrypted message]") && screen_has("end-to-end encrypted"));
    keys("hi\n");
    CHECK(screen_has("not sent: this room is end-to-end encrypted"));
    /* the invitation, then a room by its alias (the server closes the connection after each join) */
    CHECK(open_window("network messages"));
    keys("/accept\n");
    snprintf(s, sizeof s, "join !party:localhost:%d", port);
    CHECK(client_sent(s));
    CHECK(wait_screen("<bob> Welcome to Party", 5000));
    keys("/join pico\n");
    snprintf(s, sizeof s, "join #pico:localhost:%d", port);
    CHECK(client_sent(s));
    CHECK(wait_screen("<bob> Welcome to Pico", 5000));
    run(10);
    CHECK(screen_has("Pico>"));
    keys("/part\n");
    snprintf(s, sizeof s, "leave !pico:localhost:%d", port);
    CHECK(client_sent(s));
    CHECK(wait_screen("you left Pico", 5000));
    /* a new direct chat with its first message */
    keys("/msg erin hi there\n");
    snprintf(s, sizeof s, "create [\"@erin:localhost:%d\"] True trusted_private_chat", port);
    CHECK(client_sent(s));
    snprintf(s, sizeof s, "send !dm2:localhost:%d m.text 'hi there' new", port);
    CHECK(client_sent(s));
    CHECK(wait_screen("<ada> hi there", 3000));
    CHECK(screen_has("erin>"));
    /* elsewhere: a direct message shows in the status bar */
    key(KEY_ESC);
    run(2);
    CHECK(wait_screen("Chat: <carol> are you there?", 5000));
    /* reconnecting: the first sync again, nothing shown twice */
    app_open("chat", NULL);
    run(2);
    keys("/quit\n");
    CHECK(wait_screen("disconnected", 2000));
    keys("/connect\n");
    CHECK(client_sent("sync initial"));
    CHECK(open_window("Matrix Lobby"));
    run(20);
    CHECK(rows_with("Welcome to the caf") == 1);
    /* signing out */
    key(KEY_F9);
    run(1);
    CHECK(select_item("sign out"));
    key(KEY_ENTER);
    key('y');
    CHECK(client_sent("logout"));
    CHECK(wait_screen("signed out; F9 signs in again", 3000));
    CHECK(!*cfg_get("mx_token", ""));
    /* a wrong password, with the server given */
    key(KEY_F9);
    run(1);
    CHECK(select_item("sign in with a password"));
    key(KEY_ENTER);
    key(KEY_ENTER);                               /* the ID is remembered */
    keys("wrong\n");
    snprintf(s, sizeof s, "https://localhost:%d\n", port);
    keys(s);
    CHECK(client_sent("login bad"));
    CHECK(wait_screen("sign-in failed: Invalid username or password", 3000));
    /* an access token */
    key(KEY_F9);
    run(1);
    CHECK(select_item("access token"));
    key(KEY_ENTER);
    key(KEY_ENTER);
    keys("syt_other\n");
    key(KEY_ENTER);
    CHECK(client_sent("wellknown") && client_sent("whoami") && client_sent("sync initial"));
    for (int i = 0; i < 400 && strcmp(cfg_get("mx_token", ""), "syt_other"); i++) {
        run(1);
        usleep(4000);
    }
    CHECK(!strcmp(cfg_get("mx_token", ""), "syt_other"));
    CHECK(wait_screen(" Lobby", 3000));
    if (getenv("SHOW"))
        dump_screen();
    keys("/quit\n");
    run(5);
    tls_trust_der(NULL, 0);
    fclose(srv_out);
    kill(srv, SIGTERM);
    waitpid(srv, NULL, 0);
}
