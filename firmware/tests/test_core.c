/* Core: screen, widgets, dates, settings, launcher, hotkeys. */
#include <stdlib.h>

#include "comp/hotkeys.h"
#include "comp/ui.h"
#include "comp/util.h"
#include "comp/vfs.h"
#include "test.h"

TEST(term_basics)
{
    term_clear(A_NORMAL);
    term_puts(78, 5, A_NORMAL, "abc");          /* clipped at the right edge */
    CHECK(term_cell(78, 5).ch == 'a');
    CHECK(term_cell(79, 5).ch == 'b');
    term_box(0, 2, 10, 4, A_NORMAL, "Hi");
    CHECK(term_cell(0, 2).ch == 0xDA);
    CHECK(strstr(row(2), "Hi") != NULL);
}

TEST(dates)
{
    int y, m, d, h, mi, s, wd;
    date_split(1796256000, &y, &m, &d, &h, &mi, &s, &wd);
    CHECK(y == 2026 && m == 12 && d == 3 && h == 0 && wd == 4);   /* Thursday */
    CHECK(date_make(2026, 12, 3, 0, 0, 0) == 1796256000);
    CHECK(days_in_month(2028, 2) == 29 && days_in_month(2100, 2) == 28);
    date_split(date_make(2000, 2, 29, 23, 59, 58), &y, &m, &d, &h, &mi, &s, &wd);
    CHECK(y == 2000 && m == 2 && d == 29 && h == 23 && mi == 59 && s == 58 && wd == 2);
    CHECK(parse_date("2026-02-29", &y, &m, &d) == false);
    CHECK(parse_date("2028-02-29", &y, &m, &d) && d == 29);
}

TEST(strings)
{
    char b[8];
    CHECK(str_copy(b, "hello world", sizeof b) == 11 && !strcmp(b, "hello w"));
    char t[] = "  x y  ";
    CHECK(!strcmp(str_trim(t), "x y"));
    CHECK(str_istr("Hello World", "WORLD") != NULL);
    char f[] = "a,b,,c";
    char *fields[8];
    CHECK(str_split(f, ',', fields, 8) == 4 && !strcmp(fields[3], "c") && !strcmp(fields[2], ""));
}

TEST(settings_persist)
{
    cfg_set("name", "Ada");
    cfg_set_int("volume", 3);
    cfg_save();
    cfg_set("name", "x");
    cfg_load();
    CHECK_EQ_STR(cfg_get("name", ""), "Ada");
    CHECK(cfg_get_int("volume", 0) == 3);
}

TEST(vfs_roundtrip)
{
    CHECK(vfs_write_all("/emmc/a/b/c.txt", "one\ntwo\n", 8) == 0);
    char buf[32] = {0};
    CHECK(vfs_read_all("/emmc/a/b/c.txt", buf, sizeof buf) == 8);
    vfile_t *f = vf_open("/emmc/a/b/c.txt", "r");
    char line[16];
    CHECK(vf_gets(f, line, sizeof line) == 3 && !strcmp(line, "one"));
    CHECK(vf_gets(f, line, sizeof line) == 3 && !strcmp(line, "two"));
    CHECK(vf_gets(f, line, sizeof line) == -1);
    vf_close(f);
    CHECK(vf_open("/etc/passwd", "r") == NULL);           /* outside the volumes */
    CHECK(vf_open("/emmc/../../x", "r") == NULL);
}

TEST(launcher_and_help)
{
    CHECK(screen_has("P I C O - C O M P"));
    CHECK(screen_has("Help"));
    key(KEY_FN | KEY_F1);
    CHECK(screen_has("Global hotkeys"));
    key(KEY_ESC);
    CHECK(screen_has("P I C O - C O M P"));
}

TEST(status_bar_clock_and_battery)
{
    CHECK(strstr(row(0), "80%") != NULL);
    CHECK(strstr(row(0), "Thu 3 Dec") != NULL);
    host_set_battery(50, true);
    run(60);
    CHECK(strstr(row(0), "+50%") != NULL);
}

TEST(colour_scheme_hotkey)
{
    CHECK(host_scheme() == SCHEME_AMBER);
    key(KEY_FN | KEY_F11);
    CHECK(host_scheme() == SCHEME_GREEN);
    key(KEY_FN | KEY_F11);
    CHECK(host_scheme() == SCHEME_PAPER);
    CHECK(cfg_get_int("scheme", -1) == 2);
}

TEST(standby_after_idle_and_wake)
{
    cfg_set_int("standby_min", 1);
    run(3100);                                  /* 62 s */
    CHECK(!host_display_on());
    key('x');
    CHECK(host_display_on());
}

TEST(low_battery_saves_and_warns)
{
    host_set_battery(4, false);
    run(10);
    CHECK(screen_has("Battery low"));
}

static char got_text[64];
static int got_yes = -1;
static void on_text(const char *t, void *ctx) { (void)ctx; str_copy(got_text, t ? t : "<cancel>", sizeof got_text); }
static void on_yes(bool y, void *ctx) { (void)ctx; got_yes = y; }

TEST(dialog_prompt_and_confirm)
{
    ui_prompt("Name?", "ab", on_text, NULL);
    run(2);
    CHECK(screen_has("Name?"));
    keys("c\n");
    CHECK_EQ_STR(got_text, "abc");
    ui_prompt("Name?", "zz", on_text, NULL);
    key(KEY_ESC);
    CHECK_EQ_STR(got_text, "<cancel>");
    ui_confirm("Delete it?", on_yes, NULL);
    run(2);
    CHECK(screen_has("Delete it?"));
    key('n');
    CHECK(got_yes == 0);
    CHECK(!ui_dialog_active());
}

TEST(resume_after_power_off)
{
    app_open("notes", NULL);
    run(3);
    key('n');
    keys("resume\n");
    keys("half a thought");
    CHECK(cfg_get("notes_open", "")[0] != 0);
    app_save_all();                             /* what power off and low battery do */
    comp_init();                                /* the next start */
    run(3);
    CHECK(app_front() == app_find("notes"));
    CHECK(screen_has("half a thought"));
    CHECK_EQ_STR(cfg_get("resume_app", ""), "notes");
    key(KEY_ESC);
    CHECK_EQ_STR(cfg_get("notes_open", "x"), "");
    /* the USB drive is not opened again by itself */
    app_open("usbdrive", NULL);
    run(3);
    app_save_all();
    comp_init();
    run(3);
    CHECK(app_front() == app_find("menu"));
    /* "Start in" other than "where I left off" wins */
    app_open("todo", NULL);
    run(3);
    cfg_set("start_app", "cal");
    app_save_all();
    comp_init();
    run(3);
    CHECK(app_front() == app_find("cal"));
}
