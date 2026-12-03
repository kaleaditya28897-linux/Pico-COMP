/* The mail app against tests/mail_server.py: IMAP over TLS (sign-in, headers, flags, a body on
 * demand, read and deleted flags pushed back), SMTP with STARTTLS (a reply, dot-stuffing, the
 * outbox emptied into Sent), the address book, and Files opening an .eml. */
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include "comp/net.h"
#include "comp/tls.h"
#include "comp/util.h"
#include "comp/vfs.h"
#include "test.h"

static int srv_fd;
static FILE *srv_in;
static pid_t srv;
static char got[65536];
static size_t got_len;

/* waits (running the system) for the server to print a line starting with want */
static bool server_saw(const char *want, char *line_out, size_t n)
{
    for (int i = 0; i < 1000; i++) {
        char *nl;
        while ((nl = memchr(got, '\n', got_len))) {
            *nl = 0;
            bool hit = str_starts(got, want);
            if (getenv("MAILDEBUG"))
                printf("      server: %s\n", got);
            if (hit && line_out)
                str_copy(line_out, got, n);
            size_t used = (size_t)(nl - got) + 1;
            memmove(got, got + used, got_len - used);
            got_len -= used;
            if (hit)
                return true;
        }
        ssize_t r = read(srv_fd, got + got_len, sizeof got - got_len - 1);
        if (r > 0)
            got_len += (size_t)r;
        else {
            run(1);
            usleep(3000);
        }
    }
    printf("    (the server never saw \"%s\")\n", want);
    return false;
}

static bool wait_screen(const char *text, int ms)
{
    for (int i = 0; i < ms / 5; i++) {
        run(1);
        if (screen_has(text))
            return true;
        usleep(4000);
    }
    printf("    (never on screen: \"%s\")\n", text);
    return false;
}

static unsigned char ca[4096];

TEST(mail_imap_smtp)
{
    char d[400], cmd[2000];
    snprintf(d, sizeof d, "%s/mcerts", host_root());
    snprintf(cmd, sizeof cmd,
             "bash -c \"mkdir -p '%s' && cd '%s' && "
             "openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -keyout ca.key -out ca.pem -subj '/CN=Mail Test Root' "
             "-not_before 20260101000000Z -not_after 20300101000000Z -addext basicConstraints=critical,CA:TRUE "
             "-addext keyUsage=critical,keyCertSign && openssl x509 -in ca.pem -outform der -out ca.der && "
             "openssl req -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -keyout srv.key -out srv.csr -subj /CN=localhost && "
             "openssl x509 -req -in srv.csr -CA ca.pem -CAkey ca.key -CAcreateserial -out srv.pem "
             "-not_before 20260101000000Z -not_after 20300101000000Z -extfile <(printf 'subjectAltName=DNS:localhost')\" >/dev/null 2>&1",
             d, d);
    CHECK(system(cmd) == 0);
    snprintf(cmd, sizeof cmd, "%s/ca.der", d);
    FILE *f = fopen(cmd, "rb");
    size_t cal = f ? fread(ca, 1, sizeof ca, f) : 0;
    if (f)
        fclose(f);
    CHECK(cal > 100);
    tls_trust_der(ca, cal);

    int ip = 20000 + getpid() % 20000, sp = ip + 1;
    int in[2], out[2];
    CHECK(pipe(in) == 0 && pipe(out) == 0);
    fflush(stdout);
    srv = fork();
    if (srv == 0) {
        dup2(in[0], 0);
        dup2(out[1], 1);
        close(in[1]);
        close(out[0]);
        char a[16], b[16], c[500], k[500];
        snprintf(a, sizeof a, "%d", ip);
        snprintf(b, sizeof b, "%d", sp);
        snprintf(c, sizeof c, "%s/srv.pem", d);
        snprintf(k, sizeof k, "%s/srv.key", d);
        execlp("python3", "python3", COMP_TESTS_DIR "/mail_server.py", a, b, c, k, (char *)NULL);
        _exit(127);
    }
    close(in[0]);
    close(out[1]);
    srv_in = fdopen(in[1], "w");
    srv_fd = out[0];
    fcntl(srv_fd, F_SETFL, O_NONBLOCK);
    got_len = 0;
    CHECK(server_saw("ready", NULL, 0));

    wifi_enable(true);
    cfg_set("wifi_ssid", "HomeNet");
    cfg_set("mail_address", "me@example.org");
    cfg_set("mail_name", "Me Myself");
    cfg_set("mail_pass", "secret");
    char hp[64];
    snprintf(hp, sizeof hp, "localhost:%d", ip);
    cfg_set("mail_imap", hp);
    snprintf(hp, sizeof hp, "localhost:%d", sp);
    cfg_set("mail_smtp", hp);
    /* the address book */
    vfs_write_all(HOME "/contacts.db", "#fields Name|Phone|Email\nName: Dana Scully\nEmail: dana@fbi.gov\n\nName: No Mail\nPhone: 1\n\n", 76);

    app_open("mail", NULL);
    CHECK(server_saw("IMAP LOGIN \"me@example.org\"", NULL, 0));
    CHECK(server_saw("IMAP SELECT INBOX", NULL, 0));
    CHECK(server_saw("IMAP UID FETCH 44:*", NULL, 0));      /* UIDNEXT 104 - 60 */
    CHECK(server_saw("IMAP UID FETCH 101:103 (UID FLAGS)", NULL, 0));
    CHECK(wait_screen("Synced", 3000));
    CHECK(screen_has("Bob") && screen_has("Lunch") && screen_has("Ren\x82" "e") && screen_has("Caf\x82") &&
          screen_has("Alice") && screen_has("2 new"));
    /* the newest is first; reading it downloads it and marks it read */
    key(KEY_ENTER);
    CHECK(server_saw("IMAP UID FETCH 103 BODY.PEEK[]", NULL, 0));
    CHECK(wait_screen("Lunch at noon?", 3000));
    CHECK(screen_has("Subject: Lunch") && screen_has("From:    Bob <bob@example.org>"));
    CHECK(server_saw("IMAP UID STORE 103 +FLAGS.SILENT (\\Seen)", NULL, 0));
    /* reply */
    key('r');
    run(2);
    CHECK(screen_has("Re: Lunch") && screen_has("bob@example.org") && screen_has("> Lunch at noon?"));
    keys("Yes, see you there.");
    key(KEY_F10);
    CHECK(server_saw("SMTP STARTTLS", NULL, 0));
    CHECK(server_saw("SMTP AUTH PLAIN", NULL, 0));
    CHECK(server_saw("SMTP MAIL FROM:<me@example.org>", NULL, 0));
    CHECK(server_saw("SMTP RCPT TO:<bob@example.org>", NULL, 0));
    char line[300];
    CHECK(server_saw("DATA From: Me Myself <me@example.org>", NULL, 0));
    CHECK(server_saw("DATA Subject: Re: Lunch", NULL, 0));
    CHECK(server_saw("DATA In-Reply-To: <m3@x>", NULL, 0));
    CHECK(server_saw("DATA Yes, see you there.", NULL, 0));
    CHECK(server_saw("DATA > Lunch at noon?", NULL, 0));
    CHECK(server_saw("DATA > .dotted line", line, sizeof line));
    CHECK(server_saw("SMTP QUIT", NULL, 0));
    CHECK(wait_screen("Sent", 2000));
    /* Outbox is empty, Sent has it */
    key(KEY_TAB);
    run(2);
    CHECK(screen_has("Nothing here"));
    key(KEY_TAB);
    run(2);
    CHECK(screen_has("To Bob") && screen_has("Re: Lunch"));
    key(KEY_TAB);
    key(KEY_TAB);
    run(2);
    /* delete Alice's message (the oldest, at the bottom) */
    key(KEY_END);
    CHECK(select_item("Alice"));
    key(KEY_DELETE);
    key('y');
    if (getenv("MAILDEBUG"))
        dump_screen();
    CHECK(server_saw("IMAP UID STORE 101 +FLAGS.SILENT (\\Deleted)", NULL, 0));
    CHECK(server_saw("IMAP EXPUNGE", NULL, 0));
    for (int i = 0; i < 400 && screen_has("Alice"); i++) {
        run(1);
        usleep(4000);
    }
    CHECK(!screen_has("Alice"));
    /* write a new one to someone from the address book */
    key('n');
    run(1);
    keys("dan");
    key(KEY_F3);
    run(1);
    CHECK(screen_has("Dana Scully <dana@fbi.gov>") && !screen_has("No Mail"));
    key(KEY_ENTER);
    run(1);
    CHECK(screen_has("To:      Dana Scully <dana@fbi.gov>,"));
    /* Esc keeps it as a draft */
    key(KEY_TAB);
    keys("Files");
    key(KEY_ESC);
    key(KEY_ENTER);
    run(2);
    CHECK(screen_has("Saved in Drafts"));
    /* the cached message opens from Files */
    key(KEY_ESC);
    run(1);
    app_open("mail", "/emmc/mail/inbox/103.eml");
    run(2);
    CHECK(wait_screen("Lunch at noon?", 3000));
    CHECK(screen_has("To:      me@example.org"));
    key(KEY_ESC);
    fclose(srv_in);
    kill(srv, SIGTERM);
    waitpid(srv, NULL, 0);
    close(srv_fd);
    tls_trust_der(NULL, 0);
}
