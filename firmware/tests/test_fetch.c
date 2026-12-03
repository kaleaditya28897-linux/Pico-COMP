/* fetch.c: URL handling, HTML conversion, and real Gemini / Gopher / HTTP fetches against
 * tests/fetch_server.py. */
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include "comp/fetch.h"
#include "comp/mem.h"
#include "comp/net.h"
#include "comp/sys.h"
#include "comp/util.h"
#include "comp/vfs.h"
#include "test.h"

TEST(url_parse_resolve)
{
    url_t u;
    CHECK(url_parse("gemini://Example.org/a/b?q#frag", &u) && !strcmp(u.host, "example.org") && u.port == 1965 &&
          !strcmp(u.path, "/a/b?q"));
    CHECK(url_parse("example.org", &u) && !strcmp(u.scheme, "gemini") && !strcmp(u.path, "/"));
    CHECK(url_parse("http://h:8080?x", &u) && u.port == 8080 && !strcmp(u.path, "/?x"));
    CHECK(!url_parse("ftp://h/", &u) && !url_parse("http://h:99999/", &u));
    char o[URL_MAX];
    url_resolve("gemini://h/a/b/c.gmi", "d.gmi", o, sizeof o);
    CHECK(!strcmp(o, "gemini://h/a/b/d.gmi"));
    url_resolve("gemini://h/a/b/c.gmi", "../x", o, sizeof o);
    CHECK(!strcmp(o, "gemini://h/a/x"));
    url_resolve("gemini://h/a/b/", "./", o, sizeof o);
    CHECK(!strcmp(o, "gemini://h/a/b/"));
    url_resolve("gemini://h:1966/a", "/root", o, sizeof o);
    CHECK(!strcmp(o, "gemini://h:1966/root"));
    url_resolve("https://h/a?old", "?new", o, sizeof o);
    CHECK(!strcmp(o, "https://h/a?new"));
    url_resolve("https://h/a", "//other/p", o, sizeof o);
    CHECK(!strcmp(o, "https://other/p"));
    url_resolve("https://h/a", "gopher://g/1", o, sizeof o);
    CHECK(!strcmp(o, "gopher://g/1"));
    url_resolve("gemini://h/../../x", "", o, sizeof o);
    CHECK(!strcmp(o, "gemini://h/x"));
    url_encode("a b&c/é", o, sizeof o);
    CHECK(!strcmp(o, "a%20b%26c%2F%C3%A9"));
}

TEST(html_conversion)
{
    char b[512];
    const char *html = "<html><head><title>T &amp; P</title><script>var x='<p>';</script></head>"
                       "<body><h2>Head</h2><p>One  two<br>three</p><ul><li>a</li><li>b</li></ul>"
                       "<p>See <a href=\"/x\">the x</a> now.</p><pre>a  b\n c</pre></body></html>";
    strcpy(b, html);
    size_t n = html_to_gemtext(b, strlen(b), sizeof b, "http://h/");
    b[n] = 0;
    CHECK(!strcmp(b, "# T & P\n\n## Head\n\nOne two\nthree\n\n* a\n* b\n\nSee\n=> /x the x\nnow.\n\n```\na  b\n c\n```\n"));
    if (strcmp(b, "# T & P\n\n## Head\n\nOne two\nthree\n\n* a\n* b\n\nSee\n=> /x the x\nnow.\n\n```\na  b\n c\n```\n"))
        printf("    got [%s]\n", b);
}

static pid_t server;
static FILE *server_in;

static void start_server(int port)
{
    char d[400], cmd[1200];
    snprintf(d, sizeof d, "%s/fcerts", host_root());
    snprintf(cmd, sizeof cmd,
             "mkdir -p '%s' && cd '%s' && openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes "
             "-keyout k.pem -out c.pem -subj /CN=localhost -not_before 20260101000000Z -not_after 20300101000000Z "
             ">/dev/null 2>&1", d, d);
    CHECK(system(cmd) == 0);
    int in[2], out[2];
    CHECK(pipe(in) == 0 && pipe(out) == 0);
    fflush(stdout);
    server = fork();
    if (server == 0) {
        dup2(in[0], 0);
        dup2(out[1], 1);
        close(in[1]);
        close(out[0]);
        char p[16], c[500], k[500];
        snprintf(p, sizeof p, "%d", port);
        snprintf(c, sizeof c, "%s/c.pem", d);
        snprintf(k, sizeof k, "%s/k.pem", d);
        execlp("python3", "python3", COMP_TESTS_DIR "/fetch_server.py", p, c, k, (char *)NULL);
        _exit(127);
    }
    close(in[0]);
    close(out[1]);
    server_in = fdopen(in[1], "w");
    char line[32] = "";
    FILE *o = fdopen(out[0], "r");
    CHECK(fgets(line, sizeof line, o) && !strncmp(line, "ready", 5));
    fclose(o);
}

static void stop_server(void)
{
    fclose(server_in);
    kill(server, SIGTERM);
    waitpid(server, NULL, 0);
}

static char body[8192];

static fetch_status_t fetch_run(fetch_t *f, const char *url)
{
    f->body = body;
    f->cap = sizeof body - 1;
    fetch_start(f, url);
    for (int i = 0; i < 5000 && fetch_poll(f) == FETCH_BUSY; i++)
        usleep(1000);
    body[f->len] = 0;
    return f->st;
}

TEST(fetch_protocols)
{
    int port = 40000 + getpid() % 20000;
    start_server(port);
    app_mem_reset();
    wifi_enable(true);
    static fetch_t f;
    f.s = stream_alloc();
    char url[128];

    snprintf(url, sizeof url, "gemini://localhost:%d/", port);
    CHECK(fetch_run(&f, url) == FETCH_DONE && !strcmp(f.mime, "text/gemini"));
    CHECK(!strcmp(body, "# Capsule\nHello caf\x82\n=> /next Next page\n"));
    snprintf(url, sizeof url, "gemini://localhost:%d/old", port);
    CHECK(fetch_run(&f, url) == FETCH_REDIRECT);
    char want[256];
    snprintf(want, sizeof want, "gemini://localhost:%d/next", port);
    CHECK(!strcmp(f.meta, want));
    snprintf(url, sizeof url, "gemini://localhost:%d/search", port);
    CHECK(fetch_run(&f, url) == FETCH_INPUT && !strcmp(f.meta, "Search for what?") && !f.sensitive);
    snprintf(url, sizeof url, "gemini://localhost:%d/search?a%%20b", port);
    CHECK(fetch_run(&f, url) == FETCH_DONE && !strcmp(body, "query=a%20b\n"));
    snprintf(url, sizeof url, "gemini://localhost:%d/nope", port);
    CHECK(fetch_run(&f, url) == FETCH_ERROR && strstr(f.meta, "Not found (51)"));

    snprintf(url, sizeof url, "gopher://localhost:%d/", port + 1);
    CHECK(fetch_run(&f, url) == FETCH_DONE);
    snprintf(want, sizeof want,
             "Welcome\n=> gopher://localhost:%d/0/about.txt About this\n=> gopher://other.host/1/sub%%20dir Sub menu\n"
             "=> http://example.com/ External\n", port + 1);
    CHECK(!strcmp(body, want));
    if (strcmp(body, want))
        printf("    got [%s]\n", body);
    snprintf(url, sizeof url, "gopher://localhost:%d/0/about.txt", port + 1);
    CHECK(fetch_run(&f, url) == FETCH_DONE && !strcmp(body, "Just text.\r\n") && !strcmp(f.mime, "text/plain"));
    if (strcmp(body, "Just text.\r\n"))
        printf("    got %d [%s] %s %s\n", f.st, body, f.mime, f.meta);

    snprintf(url, sizeof url, "http://localhost:%d/", port + 2);
    CHECK(fetch_run(&f, url) == FETCH_DONE && !strcmp(f.mime, "text/html"));
    CHECK(strstr(body, "# T & P") && strstr(body, "# Big") && strstr(body, "=> /x Go x") && strstr(body, "<3 \x82"));
    snprintf(url, sizeof url, "http://localhost:%d/chunked", port + 2);
    CHECK(fetch_run(&f, url) == FETCH_DONE && !strcmp(body, "Hello, world"));
    snprintf(url, sizeof url, "http://localhost:%d/moved", port + 2);
    CHECK(fetch_run(&f, url) == FETCH_REDIRECT);
    snprintf(want, sizeof want, "http://localhost:%d/chunked", port + 2);
    CHECK(!strcmp(f.meta, want));
    snprintf(url, sizeof url, "http://localhost:%d/missing", port + 2);
    CHECK(fetch_run(&f, url) == FETCH_ERROR && strstr(f.meta, "404"));
    stop_server();
}

static bool run_until(const char *text, int ms)
{
    for (int i = 0; i < ms / 5; i++) {
        run(1);
        if (screen_has(text))
            return true;
        usleep(4000);
    }
    return false;
}

TEST(browser_app)
{
    int port = 40000 + (getpid() + 7000) % 20000;
    start_server(port);
    wifi_enable(true);
    app_open("web", NULL);
    run(2);
    CHECK(screen_has("Places to start") && screen_has("Project Gemini"));
    /* type an address */
    key(KEY_F2);
    char addr[64];
    snprintf(addr, sizeof addr, "localhost:%d/\n", port);      /* a bare name means Gemini */
    keys(addr);
    CHECK(run_until("Capsule", 3000));
    CHECK(screen_has("Hello caf"));
    /* the link is selected; Enter follows it */
    CHECK(screen_has("Next page"));
    key(KEY_ENTER);
    CHECK(run_until("Arrived", 3000));
    key(KEY_BACKSPACE);
    CHECK(run_until("Capsule", 3000));
    /* bookmark, then it shows on the home page */
    key(KEY_CTRL_('d'));
    run(2);
    key(KEY_F3);
    run(2);
    CHECK(screen_has("Capsule") && screen_has("Bookmarks"));
    /* a search prompt from the server */
    key(KEY_F2);
    key(KEY_CTRL_('u'));                         /* the field starts with the current address */
    snprintf(addr, sizeof addr, "gemini://localhost:%d/search\n", port);
    keys(addr);
    CHECK(run_until("Search for what?", 3000));
    keys("two words\n");
    CHECK(run_until("query=two%20words", 3000));
    /* an HTML page */
    key(KEY_F2);
    key(KEY_CTRL_('u'));                         /* the field starts with the current address */
    snprintf(addr, sizeof addr, "http://localhost:%d/\n", port + 2);
    keys(addr);
    CHECK(run_until("Big", 3000));
    CHECK(screen_has("Go x") && screen_has("T & P"));
    /* an error keeps the page and says why */
    key(KEY_F2);
    key(KEY_CTRL_('u'));                         /* the field starts with the current address */
    snprintf(addr, sizeof addr, "gemini://localhost:%d/nope\n", port);
    keys(addr);
    CHECK(run_until("Not found (51)", 3000));
    key(KEY_ESC);
    run(1);
    CHECK(screen_has("Big"));
    key(KEY_ESC);
    run(2);
    CHECK(!screen_has("Big"));
    stop_server();
}

TEST(feeds_app)
{
    int port = 40000 + (getpid() + 9000) % 20000;
    start_server(port);
    wifi_enable(true);
    cfg_set("wifi_ssid", "HomeNet");
    char list[200];
    int n = snprintf(list, sizeof list, "# test\nhttp://localhost:%d/rss\nhttp://localhost:%d/atom My Atom\n", port + 2, port + 2);
    vfs_mkdirs("/emmc/feeds");
    CHECK(vfs_write_all("/emmc/feeds/feeds.txt", list, (size_t)n) == 0);
    app_open("feeds", NULL);
    run(2);
    key(KEY_F5);
    CHECK(run_until("3 new", 5000));
    CHECK(screen_has("Daily & News") && screen_has("2 new") && screen_has("My Atom") && screen_has("1 new"));
    key(KEY_ENTER);
    run(2);
    /* newest first, with dates */
    CHECK(screen_has("Caf\x82 opens") && screen_has("Older story") && screen_has(" 2 Dec"));
    key(KEY_ENTER);
    run(2);
    if (getenv("DUMP"))
        dump_screen();
    CHECK(screen_has("A new caf\x82 & bakery.") && screen_has("http://x/2"));
    key('n');
    run(2);
    CHECK(screen_has("First bold text."));
    key(KEY_ESC);
    key(KEY_ESC);
    run(2);
    CHECK(screen_has("Daily & News") && !screen_has("2 new") && screen_has("1 new"));
    /* fetching again adds nothing */
    key(KEY_F5);
    CHECK(run_until("Nothing new", 5000));
    /* the Atom item opens the article in the browser */
    key(KEY_DOWN);
    key(KEY_ENTER);
    run(2);
    CHECK(screen_has("Hello Atom"));
    key(KEY_ENTER);
    run(2);
    CHECK(screen_has("Atom summary here.") && screen_has("http://y/post"));
    stop_server();
}
