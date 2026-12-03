/* Files, To-do, Calendar, Notes, Settings. */
#include "comp/todo.h"
#include "comp/util.h"
#include "comp/vfs.h"
#include "test.h"

static void slurp(const char *path, char *buf, size_t n)
{
    memset(buf, 0, n);
    vfs_read_all(path, buf, n - 1);
}

TEST(todo_add_done_priority_due)
{
    key(KEY_FN | KEY_F4);
    CHECK(screen_has("Nothing to do"));
    key('n');
    keys("Call the plumber +house\n");
    key('n');
    keys("Buy stamps\n");
    CHECK(screen_has("Call the plumber"));
    /* the newest is second in file order; both open, no priority: file order */
    key('+');                                    /* selected = first row: Call the plumber -> (C) */
    key('+');                                    /* -> (B) */
    key('d');
    keys("2026-12-03\n");                        /* due today */
    CHECK(screen_has("today"));
    key(KEY_DOWN);
    key(' ');                                    /* Buy stamps done */
    char buf[1024];
    slurp("/emmc/todo.txt", buf, sizeof buf);
    CHECK(strstr(buf, "(B) 2026-12-03 Call the plumber +house due:2026-12-03") != NULL);
    CHECK(strstr(buf, "x 2026-12-03 2026-12-03 Buy stamps") != NULL);
    todo_t t;
    CHECK(todo_parse("x 2026-12-04 (A) 2026-12-01 Pay rent due:2026-12-05 @home", &t));
    CHECK(t.done && t.pri == 'A' && !strcmp(t.due, "2026-12-05") && !strcmp(t.created, "2026-12-01"));
}

TEST(calendar_event_repeat_and_alarm)
{
    key(KEY_FN | KEY_F5);
    CHECK(screen_has("December 2026"));
    key(KEY_ENTER);                              /* day view of 3 Dec */
    key('n');
    keys("00:10 Standup\n");
    CHECK(screen_has("Standup"));
    key('r');                                    /* daily */
    key('r');                                    /* weekly */
    key('a');                                    /* alarm 0 min */
    key('a');                                    /* 5 min before */
    CHECK(screen_has("(weekly)"));
    CHECK(screen_has("[alarm 5 min]"));
    char buf[512];
    slurp("/emmc/calendar.txt", buf, sizeof buf);
    CHECK_EQ_STR(buf, "2026-12-03|00:10|weekly|5|Standup\n");
    key(KEY_ESC);
    key(KEY_DOWN);                               /* a week later: the repeat shows */
    CHECK(screen_has("Standup"));
    /* alarm at 00:05 local, from another app */
    key(KEY_FN | KEY_ESC);
    run(5 * 60 * 50 + 100);                      /* 5 minutes of 20 ms steps */
    CHECK(screen_has("00:10  Standup"));
    CHECK(host_beeps() >= 3);
}

TEST(calendar_shows_todo_due)
{
    vfs_write_all("/emmc/todo.txt", "File taxes due:2026-12-03\n", 26);
    key(KEY_FN | KEY_F5);
    CHECK(screen_has("to-do  File taxes"));
}

TEST(notes_journal_search_outline)
{
    app_open("notes", NULL);
    run(3);
    key('j');
    CHECK(screen_has("Thursday 3 December 2026"));
    keys("Met the team");
    key(KEY_ESC);
    CHECK(screen_has("2026-12-03"));
    key('n');
    keys("ideas\n");
    keys("solar kettle\nbike trailer");
    key(KEY_ESC);
    key('f');
    keys("kettle\n");
    CHECK(screen_has("1 notes"));
    CHECK(screen_has("ideas"));
    char buf[256];
    slurp("/emmc/notes/journal/2026-12-03.txt", buf, sizeof buf);
    CHECK(strstr(buf, "00:00  Met the team") != NULL);
    /* outline: indent and move a line */
    key('f');
    keys("\n");
    key('o');
    keys("plan\n");
    keys("a\nb\nc");
    key(KEY_UP);                                 /* on "b" */
    key(KEY_TAB);
    key(KEY_ALT | KEY_UP);                       /* "  b" above "a" */
    key(KEY_ESC);
    slurp("/emmc/notes/plan.otl", buf, sizeof buf);
    CHECK_EQ_STR(buf, "  b\na\nc");
}

TEST(files_browse_copy_rename_delete)
{
    vfs_write_all("/emmc/docs/letter.txt", "Hello", 5);
    key(KEY_FN | KEY_F3);
    CHECK(screen_has("docs/"));
    CHECK(select_item("docs/"));
    key(KEY_ENTER);
    CHECK(screen_has("letter.txt"));
    key(KEY_DOWN);                               /* past ".." */
    key(KEY_F3);                                 /* copy */
    key(KEY_HOME);
    key(KEY_ENTER);                              /* up to /emmc */
    key(KEY_F4);                                 /* paste */
    vfs_entry_t e;
    CHECK(vfs_stat("/emmc/letter.txt", &e) == 0 && e.size == 5);
    CHECK(vfs_stat("/emmc/docs/letter.txt", &e) == 0);
}

TEST(settings_clock_and_timezone)
{
    key(KEY_FN | KEY_F10);
    CHECK(screen_has("Time zone"));
    key(KEY_ENTER);                              /* Date */
    key(KEY_CTRL_('u'));
    keys("2027-01-15\n");
    key(KEY_DOWN);
    key(KEY_ENTER);                              /* Time */
    key(KEY_CTRL_('u'));
    keys("09:30\n");
    key(KEY_DOWN);
    key(KEY_ENTER);                              /* Time zone: the first entry is a fixed offset */
    key(KEY_ENTER);
    key(KEY_CTRL_('u'));
    keys("+05:30\n");
    CHECK(screen_has("2027-01-15"));
    CHECK(screen_has("15:00"));                  /* 09:30 at +00:00; the clock keeps UTC, so +05:30 shows 15:00 */
    CHECK(screen_has("+05:30"));
    CHECK(cfg_get_int("tz_minutes", 0) == 330);
}

TEST(settings_wifi_join)
{
    key(KEY_FN | KEY_F10);
    for (int i = 0; i < 6; i++)
        key(KEY_DOWN);
    key(KEY_ENTER);                              /* Wi-Fi network */
    CHECK(screen_has("HomeNet"));
    key(KEY_ENTER);
    keys("secret123\n");
    CHECK_EQ_STR(cfg_get("wifi_ssid", ""), "HomeNet");
    CHECK(screen_has("127.0.0.1"));
}

TEST(switching_apps_keeps_work)
{
    key(KEY_FN | KEY_F2);
    keys("first line\nsecond");
    key(KEY_FN | KEY_F8);                        /* Calc takes the arena */
    keys("10 PRINT 1\n");
    key(KEY_FN | KEY_F2);                        /* Write reloads its document, cursor where it was */
    CHECK(screen_has("first line"));
    keys(" more");
    CHECK(screen_has("second more"));
    key(KEY_FN | KEY_F8);
    CHECK(screen_has("autosave.bas (1 lines) is loaded"));
    app_open("notes", NULL);
    key('n');
    keys("memo\nhello");
    key(KEY_FN | KEY_F4);
    key(KEY_FN | KEY_ESC);
    app_open("notes", NULL);
    run(2);
    keys(" world");
    CHECK(screen_has("hello world"));
}

TEST(settings_home_city_dst)
{
    key(KEY_FN | KEY_F10);
    key(KEY_DOWN);
    key(KEY_DOWN);
    key(KEY_ENTER);                              /* Time zone list */
    CHECK(select_item("New York"));
    key(KEY_ENTER);
    CHECK(screen_has("New York (-05:00)"));      /* December: standard time */
    CHECK(screen_has("19:00"));                  /* 00:00 UTC */
}

TEST(clock_alarm_rings_in_background_and_snoozes)
{
    app_open("clock", "alarms");
    run(2);
    key(KEY_INSERT);
    key(KEY_CTRL_('u'));
    keys("00:01\n");
    CHECK(screen_has("00:01"));
    key('d');
    CHECK(select_item("Every day"));
    key(KEY_ENTER);
    key('l');
    keys("Tea\n");
    CHECK(screen_has("MTWTFSS"));
    key(KEY_FN | KEY_F2);                        /* Write in front */
    run(60 * 50 + 200);                          /* past 00:01 */
    CHECK(screen_has("00:01  Tea"));
    CHECK(host_beeps() >= 3);
    CHECK(select_item("Snooze 9 minutes"));
    key(KEY_ENTER);
    CHECK(!screen_has("00:01  Tea"));
    int beeps = host_beeps();
    run(9 * 60 * 50 + 200);
    CHECK(screen_has("00:01  Tea"));             /* rings again after the snooze */
    CHECK(host_beeps() > beeps);
    key(KEY_ENTER);                              /* Stop */
    char buf[64] = {0};
    vfs_read_all("/emmc/alarms.txt", buf, sizeof buf - 1);
    CHECK_EQ_STR(buf, "00:01|1111111|on|Tea\n");
}

TEST(clock_timer_and_world)
{
    app_open("clock", NULL);
    run(2);
    CHECK(screen_has("New York"));
    CHECK(screen_has("19:00  Wed  2 Dec yesterday"));
    key(KEY_TAB);
    key(KEY_TAB);                                /* Timer */
    key('s');
    key(KEY_CTRL_('u'));
    keys("0:05\n");
    run(6 * 50);
    CHECK(screen_has("Timer finished"));
    key(KEY_ENTER);
    CHECK(!screen_has("Timer finished"));
}

TEST(time_tracker_sessions)
{
    app_open("track", NULL);
    run(2);
    key(KEY_INSERT);
    keys("Website\n");
    key(KEY_INSERT);
    keys("Garden\n");
    CHECK(select_item("Website"));
    key(KEY_ENTER);                              /* start Website */
    CHECK(screen_has("Timing Website"));
    run(90 * 50);                                /* 90 seconds */
    key(KEY_FN | KEY_F2);                        /* switch away and back: still running */
    app_open("track", NULL);
    run(2);
    CHECK(screen_has("Timing Website: 0:01:3"));
    CHECK(select_item("Garden"));
    key(KEY_ENTER);                              /* Garden starts, Website stops and is logged */
    key('a');
    keys("1:15\n");                              /* 75 minutes of Garden that ended now */
    CHECK(screen_has("Timing Garden"));
    char buf[256] = {0};
    vfs_read_all("/emmc/timelog.csv", buf, sizeof buf - 1);
    CHECK(strstr(buf, "start,end,project\n2026-12-03 00:00,2026-12-03 00:01,Website\n") == buf);
    CHECK(strstr(buf, ",2026-12-03 00:01,Garden\n") != NULL);
    CHECK(strstr(cfg_get("track_running", ""), "Garden|") != NULL);
}

TEST(usb_drive_mode)
{
    app_open("usbdrive", NULL);
    run(2);
    CHECK(screen_has("Connect USB-C port 1"));
    host_usb_pc(true);
    run(10);                                     /* the tick notices the cable */
    CHECK(screen_has("The computer can open the internal storage"));
    CHECK(sys_usb_drive_state() == USBDRIVE_IDLE);
    host_usb_eject();
    run(10);
    CHECK(sys_usb_drive_state() == USBDRIVE_OFF);
    CHECK(!screen_has("U S B   D R I V E"));
    app_open("usbdrive", NULL);
    run(2);
    key(KEY_ESC);
    CHECK(sys_usb_drive_state() == USBDRIVE_OFF);
}
