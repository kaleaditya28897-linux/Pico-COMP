/* Remote: SSH against a real OpenSSH sshd (unprivileged, on a loopback port, key sign-in with the
 * device's own Ed25519 key), the host key check (new, remembered, changed), and Telnet option
 * negotiation against tests/telnet_server.py. */
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include "comp/net.h"
#include "comp/ssh.h"
#include "comp/util.h"
#include "comp/vfs.h"
#include "test.h"

static bool wait_for(const char *text, int ms)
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

TEST(remote_ssh)
{
    if (access("/usr/sbin/sshd", X_OK) != 0) {
        printf("    (no sshd: skipped)\n");
        return;
    }
    char d[400], cmd[3000];
    snprintf(d, sizeof d, "%s/sshd", host_root());
    int port = 20000 + (getpid() + 4242) % 20000;
    const char *user = getenv("USER");
    CHECK(user != NULL);
    wifi_enable(true);
    cfg_set("wifi_ssid", "HomeNet");
    /* the device's key, made from the list with F8 */
    app_open("remote", NULL);
    run(2);
    CHECK(screen_has("No saved computers"));
    key(KEY_F8);
    run(1);
    CHECK(screen_has("ssh-ed25519") && screen_has("AAAAC3NzaC1lZDI1NTE5") && screen_has("pico-comp"));
    key(KEY_ESC);
    snprintf(cmd, sizeof cmd,
             "mkdir -p '%s' && cd '%s' && ssh-keygen -q -t ed25519 -N '' -f hk && cp '%s' authorized_keys && "
             "printf 'Port %d\\nListenAddress 127.0.0.1\\nHostKey %s/hk\\nPidFile none\\nAuthorizedKeysFile %s/authorized_keys\\n"
             "UsePAM no\\nStrictModes no\\nPasswordAuthentication no\\nKbdInteractiveAuthentication no\\nLogLevel ERROR\\nRekeyLimit 2K\\n' > cfg",
             d, d, data_path("emmc/remote/id_ed25519.pub"), port, d, d);
    CHECK(system(cmd) == 0);
    fflush(stdout);
    pid_t srv = fork();
    if (srv == 0) {
        int nul = open("/dev/null", O_WRONLY);
        dup2(nul, 1);
        char cfg[500];
        snprintf(cfg, sizeof cfg, "%s/cfg", d);
        execl("/usr/sbin/sshd", "/usr/sbin/sshd", "-D", "-e", "-f", cfg, (char *)NULL);
        _exit(127);
    }
    usleep(400000);
    char line[200];
    int n = snprintf(line, sizeof line, "local\tssh\t127.0.0.1\t%d\t%s\tutf8\n", port, user);
    CHECK(vfs_write_all("/emmc/remote/hosts.txt", line, (size_t)n) == 0);
    app_open("menu", NULL);
    run(1);
    app_open("remote", NULL);
    run(2);
    CHECK(screen_has("local") && screen_has("ssh "));
    key(KEY_ENTER);
    CHECK(wait_for("First connection to 127.0.0.1", 8000));
    CHECK(screen_has("SHA256:"));
    key('y');
    /* the shell: a command whose output differs from what is typed */
    keys("echo PICO$((6*7))\n");
    CHECK(wait_for("PICO42", 8000));
    /* many rekeys (RekeyLimit 2K) while output streams; the session still works after */
    keys("seq 1 3000\n");
    CHECK(wait_for("2999", 15000));
    keys("echo AFTER$((2+3))\n");
    CHECK(wait_for("AFTER5", 8000));
    keys("exit\n");
    CHECK(wait_for("Connection closed", 8000));
    /* the key is remembered: no question the second time */
    key(KEY_ENTER);
    for (int i = 0; i < 400 && !screen_has("PICO42"); i++) {
        run(1);
        usleep(5000);
        if (screen_has("First connection"))
            break;
    }
    CHECK(!screen_has("First connection"));
    keys("echo SECOND$((1+1))\n");
    CHECK(wait_for("SECOND2", 8000));
    key(KEY_F9);
    run(1);
    CHECK(select_item("Disconnect"));
    key(KEY_ENTER);
    CHECK(wait_for("Enter Again", 3000));
    /* a changed key is refused */
    n = snprintf(line, sizeof line, "127.0.0.1 %d SHA256:AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\n", port);
    vfs_write_all(SSH_KNOWN_HOSTS, line, (size_t)n);
    key(KEY_ENTER);
    CHECK(wait_for("CHANGED", 8000));
    key(KEY_ESC);
    run(2);
    CHECK(screen_has("key has changed"));
    key(KEY_ESC);
    run(1);
    /* F7 forgets it; then it asks again */
    key(KEY_F7);
    key('y');
    key(KEY_ENTER);
    CHECK(wait_for("First connection", 8000));
    key('n');
    run(5);
    kill(srv, SIGTERM);
    waitpid(srv, NULL, 0);
}

TEST(remote_telnet)
{
    int port = 20000 + (getpid() + 777) % 20000;
    int out[2];
    CHECK(pipe(out) == 0);
    fflush(stdout);
    pid_t srv = fork();
    if (srv == 0) {
        dup2(out[1], 1);
        close(out[0]);
        char p[16];
        snprintf(p, sizeof p, "%d", port);
        execlp("python3", "python3", COMP_TESTS_DIR "/telnet_server.py", p, (char *)NULL);
        _exit(127);
    }
    close(out[1]);
    FILE *o = fdopen(out[0], "r");
    char line[200] = "";
    CHECK(fgets(line, sizeof line, o) && str_starts(line, "ready"));
    fcntl(out[0], F_SETFL, O_NONBLOCK);
    wifi_enable(true);
    cfg_set("wifi_ssid", "HomeNet");
    int n = snprintf(line, sizeof line, "BBS\ttelnet\t127.0.0.1\t%d\t\tcp437\n", port);
    vfs_mkdirs("/emmc/remote");
    CHECK(vfs_write_all("/emmc/remote/hosts.txt", line, (size_t)n) == 0);
    app_open("remote", NULL);
    run(2);
    CHECK(screen_has("telnet 127.0.0.1  (CP437)"));
    key(KEY_ENTER);
    CHECK(wait_for("Welcome to the Caf\x82 BBS \xff!", 8000));
    keys("Ada\xff\n");
    CHECK(wait_for("Hello Ada\xff", 8000));
    CHECK(wait_for("Connection closed", 4000));
    /* what the server saw */
    char all[2000] = "";
    size_t al = 0;
    for (int i = 0; i < 200; i++) {
        ssize_t r = read(out[0], all + al, sizeof all - 1 - al);
        if (r > 0)
            al += (size_t)r;
        else if (r == 0)
            break;
        else
            usleep(5000);
    }
    all[al] = 0;
    CHECK(strstr(all, "got DO ECHO") && strstr(all, "got DO SGA") && strstr(all, "got WILL TTYPE") &&
          strstr(all, "got NAWS 80") && strstr(all, "got WONT NEW-ENVIRON") && strstr(all, "got TTYPE XTERM"));
    CHECK(strstr(all, "name b'Ada\\xff\\xff'") != NULL);   /* 0xFF goes as IAC IAC */
    if (strstr(all, "missing"))
        printf("%s", all);
    fclose(o);
    waitpid(srv, NULL, 0);
}
