/* The Sync app's web server driven by tests/sync_client.py over real HTTP. */
#include <fcntl.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include "comp/net.h"
#include "comp/util.h"
#include "comp/vfs.h"
#include "test.h"

TEST(sync_web)
{
    int port = 20000 + (getpid() + 333) % 20000;
    cfg_set("sync_port", "");
    char ps[12];
    snprintf(ps, sizeof ps, "%d", port);
    cfg_set("sync_port", ps);
    cfg_set("wifi_ssid", "HomeNet");
    cfg_set("mail_pass", "do-not-serve");
    vfs_mkdirs("/emmc/notes");
    vfs_write_all("/emmc/notes/cafe.txt", "Caf\x82 au lait\n", 13);
    app_open("sync", NULL);
    for (int i = 0; i < 200 && !screen_has("PIN  "); i++)
        run(1);
    CHECK(screen_has("http://"));
    int y = screen_find("PIN  ");
    CHECK(y >= 0);
    if (y < 0)
        return;
    const char *p = strstr(row(y), "PIN  ");
    char pin[8];
    str_copy(pin, p + 5, sizeof pin);
    int out[2];
    CHECK(pipe(out) == 0);
    fflush(stdout);
    pid_t c = fork();
    if (c == 0) {
        dup2(out[1], 1);
        close(out[0]);
        execlp("python3", "python3", COMP_TESTS_DIR "/sync_client.py", ps, pin, (char *)NULL);
        _exit(127);
    }
    close(out[1]);
    fcntl(out[0], F_SETFL, O_NONBLOCK);
    int st = 0;
    for (int i = 0; i < 20000; i++) {
        run(1);
        if (waitpid(c, &st, WNOHANG) == c)
            break;
        usleep(500);
    }
    char buf[4000];
    ssize_t n = read(out[0], buf, sizeof buf - 1);
    buf[n > 0 ? n : 0] = 0;
    close(out[0]);
    if (!WIFEXITED(st) || WEXITSTATUS(st))
        printf("%s", buf);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    /* on this side: the text came in as CP437 with LF, and the folder is there */
    char t[64];
    long l = vfs_read_all("/emmc/notes/na\x8bve notes.txt", t, sizeof t - 1);
    t[l > 0 ? l : 0] = 0;
    CHECK_EQ_STR(t, "na\x8bve - line\nsecond\n");
    vfs_entry_t e;
    CHECK(vfs_stat("/emmc/Trip photos", &e) == 0 && e.dir);
    CHECK(screen_has("Got /emmc/notes/blob.bin") && screen_has("A browser signed in"));
    key(KEY_ESC);
}
