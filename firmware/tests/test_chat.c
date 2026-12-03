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
static char got[32768];
static size_t got_len;
static char said[65536];                /* every line so far (server_said), and the last one matched */
static size_t said_len;
static char sent_line[512];

static bool client_sent(const char *want)
{
    for (int i = 0; i < 600; i++) {
        char *nl;
        while ((nl = memchr(got, '\n', got_len))) {
            *nl = 0;
            bool hit = str_starts(got, want);
            size_t ln = (size_t)(nl - got);
            if (said_len + ln + 2 < sizeof said) {
                said[said_len++] = '\n';
                memcpy(said + said_len, got, ln);
                said_len += ln;
                said[said_len] = 0;
            }
            if (hit)
                str_copy(sent_line, got, sizeof sent_line);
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

/* a line starting with want was printed by the server: read already (said) or not yet (got, which
 * is left for client_sent) */
static bool server_said(const char *want)
{
    char pat[300];
    snprintf(pat, sizeof pat, "\n%s", want);
    for (int i = 0; i < 600; i++) {
        if (strstr(said, pat))
            return true;
        for (size_t o = 0; o < got_len;) {
            char *nl = memchr(got + o, '\n', got_len - o);
            if (!nl)
                break;
            if (!strncmp(got + o, want, strlen(want)))
                return true;
            o = (size_t)(nl - got) + 1;
        }
        ssize_t r = read(fileno(srv_out), got + got_len, sizeof got - got_len - 1);
        if (r > 0)
            got_len += (size_t)r;
        else {
            run(1);
            usleep(4000);
        }
    }
    printf("    (server never said \"%s\")\n", want);
    return false;
}

/* already printed (no waiting) */
static bool server_said_now(const char *want)
{
    char pat[300];
    snprintf(pat, sizeof pat, "\n%s", want);
    if (strstr(said, pat))
        return true;
    for (size_t o = 0; o < got_len;) {
        char *nl = memchr(got + o, '\n', got_len - o);
        if (!nl)
            break;
        if (!strncmp(got + o, want, strlen(want)))
            return true;
        o = (size_t)(nl - got) + 1;
    }
    return false;
}

/* rows on screen that contain text */
/* real time passes too: the servers answer in their own time */
static void mx_wait(int ms)
{
    for (int i = 0; i < ms / 5; i++) {
        run(1);
        usleep(4000);
    }
}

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

/* starts tests/matrix_server.py (TLS, with a test root it trusts) with this Python; the port */
static int mx_server(const char *python, bool e2e)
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

    int port = 20000 + (getpid() + 999 + (e2e ? 7 : 0)) % 20000;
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
        execlp(python, python, COMP_TESTS_DIR "/matrix_server.py", p, c, k, e2e ? "--e2e" : (char *)NULL, (char *)NULL);
        _exit(127);
    }
    close(out[1]);
    srv_out = fdopen(out[0], "r");
    fcntl(out[0], F_SETFL, O_NONBLOCK);
    got_len = 0;
    return port;
}

/* Matrix against tests/matrix_server.py (TLS): server discovery, password sign-in (the password is
 * not kept, the token is), the first sync (names from state, heroes, encrypted rooms, an invitation,
 * backlog without alarms), sending through a rate limit with the echo dropped, a reply's quote
 * removed, emotes, joining (an invitation and an alias), leaving, a new direct chat, a mention while
 * elsewhere, reconnecting without repeats, signing out, a wrong password and access-token sign-in. */
TEST(chat_matrix)
{
    int port = mx_server("python3", false);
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
    FILE *f = fopen(data_path("emmc/settings.cfg"), "r");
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
    CHECK(screen_has("<bob> [could not decrypt this message]"));
    CHECK(screen_has("encrypted, not verified"));
    keys("hi\n");                                 /* nobody else has a device: nothing to share */
    snprintf(s, sizeof s, "send !sec:localhost:%d encrypted", port);
    CHECK(client_sent(s));
    CHECK(wait_screen("<ada> hi", 3000));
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
    CHECK(client_sent("created encrypted"));
    snprintf(s, sizeof s, "send !dm2:localhost:%d encrypted", port);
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
    CHECK(wait_screen("Welcome to the caf", 5000));
    mx_wait(500);                                /* time for a second copy to show, if any did */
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

/* SHOW=1: the screen, what the server printed, the network window and the log */
static void mx_debug(void)
{
    if (!getenv("SHOW"))
        return;
    dump_screen();
    printf("%s\n----\n%.*s\n", said, (int)got_len, got);
    open_window("network messages");
    dump_screen();
    char c[600];
    snprintf(c, sizeof c, "cat '%s/sim.log' 2>/dev/null", host_root());
    if (system(c)) {
    }
    open_window("Matrix Secret");
}

/* Matrix end-to-end encryption against real Olm/Megolm peers (vodozemac in matrix_server.py --e2e;
 * skipped unless VODOZEMAC_PYTHON names a Python that has it): this device's keys, a message that
 * comes before its key, a wrong and a right recovery key (cross-signing, the key backup reading an
 * older message, marked until its sender's device is known), sharing the room key with trusted devices only, a new device of a member, a member
 * leaving (a new session), a replayed message and a forged sender, the keys kept over reconnecting,
 * and signing out deleting them. */
TEST(chat_matrix_e2e)
{
    const char *py = getenv("VODOZEMAC_PYTHON");
    if (!py || !*py) {
        printf("    (vodozemac missing: skipped; set VODOZEMAC_PYTHON)\n");
        return;
    }
    said_len = 0;
    said[0] = 0;
    int port = mx_server(py, true);
    char rkey[100] = "", wkey[100] = "", s[300];
    CHECK(client_sent("recovery "));
    str_copy(rkey, sent_line + 9, sizeof rkey);
    CHECK(client_sent("wrongkey "));
    str_copy(wkey, sent_line + 9, sizeof wkey);
    CHECK(client_sent("ready"));
    wifi_enable(true);
    cfg_set("wifi_ssid", "HomeNet");

    /* signing in uploads this device's keys */
    app_open("chat", NULL);
    run(2);
    key(KEY_ENTER);
    run(1);
    CHECK(select_item("Matrix: sign in with a password"));
    key(KEY_ENTER);
    snprintf(s, sizeof s, "@ada:localhost:%d\n", port);
    keys(s);
    keys("s3cret\x82\n");
    key(KEY_ENTER);
    CHECK(client_sent("login ok"));
    CHECK(client_sent("keys device DEV m.olm.v1.curve25519-aes-sha2 m.megolm.v1.aes-sha2"));
    CHECK(server_said("keys fallback"));
    CHECK(client_sent("keys otk"));
    /* bob's message arrives in the same sync as its key, before it */
    CHECK(client_sent("bob shared"));
    CHECK(wait_screen(" Secret", 5000));
    CHECK(open_window("Matrix Secret"));
    CHECK(wait_screen("<bob> hello from bob", 8000));
    CHECK(screen_has("<bob> [can't read this yet: waiting for its key]"));   /* the older one */
    CHECK(screen_has("encrypted, not verified"));
    /* the recovery key: a wrong one, then the right one */
    key(KEY_F9);
    run(1);
    CHECK(select_item("recovery key"));
    key(KEY_ENTER);
    snprintf(s, sizeof s, "%s\n", wkey);
    keys(s);
    CHECK(wait_screen("not this account's recovery key", 5000));
    key(KEY_F9);
    run(1);
    CHECK(select_item("recovery key"));
    key(KEY_ENTER);
    snprintf(s, sizeof s, "%s\n", rkey);
    keys(s);
    CHECK(client_sent("cross-signed DEV"));
    CHECK(wait_screen("this device is verified", 5000));
    CHECK(open_window("Matrix Secret"));
    CHECK(client_sent("backup get"));
    CHECK(wait_screen("<bob> an old secret [sender not verified: key from backup]", 5000));
    CHECK(screen_has("encrypted") && !screen_has("encrypted, not verified"));
    /* sending: the key goes to cross-signed devices only (not BOBOLD), and into the backup */
    keys("first\n");
    snprintf(s, sizeof s, "send !sec:localhost:%d encrypted m.text 'first' new to=BOBDEV,DAVEDEV,ELEMENT", port);
    CHECK(client_sent(s));
    CHECK(wait_screen("<ada> first", 2000));
    CHECK(server_said("backup put !sec"));
    CHECK(!server_said_now("room_key BOBOLD"));
    /* bob has a new device: it gets the same session */
    keys("again\n");
    snprintf(s, sizeof s, "send !sec:localhost:%d encrypted m.text 'again' new to=BOBDEV,DAVEDEV,ELEMENT", port);
    CHECK(client_sent(s));
    mx_wait(1500);
    keys("third\n");
    CHECK(client_sent("room_key BOBNEW"));
    snprintf(s, sizeof s, "send !sec:localhost:%d encrypted m.text 'third' new to=BOBDEV,BOBNEW,DAVEDEV,ELEMENT", port);
    CHECK(client_sent(s));
    /* dave leaves: a new session, which he does not get */
    mx_wait(1500);
    keys("fourth\n");
    snprintf(s, sizeof s, "send !sec:localhost:%d encrypted m.text 'fourth' new to=BOBDEV,BOBNEW,ELEMENT", port);
    CHECK(client_sent(s));
    /* a replay of bob's message, and mallory claiming bob's session */
    CHECK(wait_screen("[not shown: a repeat of an earlier message]", 5000));
    CHECK(wait_screen("<mallory> [not shown: the sender does not match the room key]", 5000));
    CHECK(rows_with("hello from bob") == 1 && !screen_has("trust me"));
    /* reconnecting: the keys were kept; the session is shared already */
    keys("/quit\n");
    CHECK(wait_screen("disconnected", 2000));
    keys("/connect\n");
    CHECK(client_sent("sync initial"));
    CHECK(open_window("Matrix Secret"));
    mx_wait(1000);
    CHECK(screen_has("<bob> hello from bob") && screen_has("<bob> an old secret"));
    keys("fifth\n");
    snprintf(s, sizeof s, "send !sec:localhost:%d encrypted m.text 'fifth' new to=BOBDEV,BOBNEW,ELEMENT", port);
    CHECK(client_sent(s));
    mx_debug();
    /* signing out deletes this device's keys */
    key(KEY_F9);
    run(1);
    CHECK(select_item("sign out"));
    key(KEY_ENTER);
    key('y');
    CHECK(client_sent("logout"));
    CHECK(wait_screen("signed out", 3000));
    CHECK(access(data_path("emmc/.matrix/account"), F_OK) != 0);
    run(5);
    tls_trust_der(NULL, 0);
    fclose(srv_out);
    kill(srv, SIGTERM);
    waitpid(srv, NULL, 0);
}
