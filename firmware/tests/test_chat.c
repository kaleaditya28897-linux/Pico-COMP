/* The chat app against tests/irc_server.py: SASL sign-in, a taken nickname, joining, topic and
 * names, mentions, private messages (their own window), actions, PING, colour codes, sending. */
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include "comp/net.h"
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
