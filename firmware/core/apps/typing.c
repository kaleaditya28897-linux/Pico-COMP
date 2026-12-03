/* Typing: a touch-typing tutor. Lessons start on the home row and add keys a few at a time, then
 * move on to words and sentences. Each exercise shows speed (words per minute, 5 characters a word)
 * and accuracy; the best for each lesson is kept. Any text file can be used for practice too. */
#include <stdio.h>
#include <string.h>

#include "comp/app.h"
#include "comp/keys.h"
#include "comp/sys.h"
#include "comp/term.h"
#include "comp/ui.h"
#include "comp/util.h"
#include "comp/vfs.h"

typedef struct {
    const char *title;
    const char *keys;      /* letters drilled (empty: the text is given) */
    const char *text;      /* fixed text, or NULL to generate from keys */
} lesson_t;

static const lesson_t lessons[] = {
    {"Home row: f j", "fj", NULL},
    {"Home row: d k", "fjdk", NULL},
    {"Home row: s l", "fjdksl", NULL},
    {"Home row: a ;", "fjdksla;", NULL},
    {"Home row: g h", "asdfghjkl;", NULL},
    {"Top row: e i", "asdfghjkl;ei", NULL},
    {"Top row: r u", "asdfghjkl;eiru", NULL},
    {"Top row: t y", "asdfghjkl;eiruty", NULL},
    {"Top row: w o", "asdfghjkl;eirutywo", NULL},
    {"Top row: q p", "asdfghjkl;eirutywoqp", NULL},
    {"Bottom row: v m", "asdfghjkleirutywoqpvm", NULL},
    {"Bottom row: c ,", "asdfghjkleirutywoqpvmc,", NULL},
    {"Bottom row: x .", "asdfghjkleirutywoqpvmc,x.", NULL},
    {"Bottom row: z b n", "abcdefghijklmnopqrstuvwxyz,.", NULL},
    {"Common words", "", "the and for are but not you all any can her was one our out day get has him his how man new now old see two way who boy did its let put say she too use"},
    {"Longer words", "", "about after again below could every first found great house large learn never other place plant point right small sound spell still study their there these thing think three water where which world would write"},
    {"Capitals", "", "Alice met Bob in Paris. Carol flew to Tokyo on Monday. Dave and Erin live in New York. Frank reads The Times."},
    {"Numbers", "", "Call 555 0142 at 9:30. The kit has 24 parts and 120 screws. Order 7 boxes by 18 June 2027, then pay 365.50 in total."},
    {"Punctuation", "", "Wait - is it ready? Yes: the plan (version 2) is done; send it, please! \"Great,\" she said. It's Sam's turn."},
    {"Sentences", "", "A quick brown fox jumps over the lazy dog. Pack my box with five dozen liquor jugs. How vexingly quick daft zebras jump. The five boxing wizards jump quickly."},
    {"Paragraph", "", "Small computers do not need to be complicated. A good keyboard, a clear screen and a long battery life are enough for writing, planning and thinking. Everything else can wait until you are back at your desk."},
};
#define NLESSONS ((int)(sizeof lessons / sizeof lessons[0]))

enum { MENU, TYPING, DONE };
static int mode;
static ui_list_t list = {.count = NLESSONS + 1};
static int lesson;
static char target[400];
static char typed[400];
static int pos, errors, keystrokes;
static uint32_t t_start, t_end;
static char custom_path[VFS_PATH_MAX];

static void make_drill(const char *keys)
{
    /* random groups of 3-5 letters from the lesson's keys, newest keys more often */
    int nk = (int)strlen(keys);
    int k = 0;
    uint32_t seed = sys_ms() ^ (uint32_t)lesson * 2654435761u;
    while (k < 160) {
        int len = 3 + (int)(seed % 3);
        for (int i = 0; i < len && k < 170; i++) {
            seed = seed * 1103515245u + 12345u;
            int r = (int)((seed >> 16) % (unsigned)(nk + 2));
            target[k++] = r >= nk ? keys[nk - 1 - (r - nk) % (nk > 1 ? 2 : 1)] : keys[r];
        }
        target[k++] = ' ';
    }
    target[k - 1] = 0;
}

static void start(int i)
{
    lesson = i;
    if (i < NLESSONS) {
        if (lessons[i].text)
            str_copy(target, lessons[i].text, sizeof target);
        else
            make_drill(lessons[i].keys);
    }
    typed[0] = 0;
    pos = errors = keystrokes = 0;
    t_start = t_end = 0;
    mode = TYPING;
    app_redraw();
}

static void file_cb(const char *p, void *ctx)
{
    (void)ctx;
    if (!p)
        return;
    char buf[400];
    long n = vfs_read_all(p, buf, sizeof buf - 1);
    if (n <= 0) {
        ui_message("That file is empty or unreadable.");
        return;
    }
    buf[n] = 0;
    /* one paragraph of plain text: newlines and tabs become spaces, runs of spaces shrink */
    int k = 0;
    for (int i = 0; buf[i] && k < (int)sizeof target - 1; i++) {
        char c = buf[i] == '\n' || buf[i] == '\r' || buf[i] == '\t' ? ' ' : buf[i];
        if ((unsigned char)c < ' ' || (unsigned char)c > '~')
            continue;
        if (c == ' ' && (k == 0 || target[k - 1] == ' '))
            continue;
        target[k++] = c;
    }
    while (k && target[k - 1] == ' ')
        k--;
    target[k] = 0;
    str_copy(custom_path, p, sizeof custom_path);
    lesson = NLESSONS;
    typed[0] = 0;
    pos = errors = keystrokes = 0;
    t_start = t_end = 0;
    mode = TYPING;
    app_redraw();
}

static int wpm(void)
{
    uint32_t ms = (t_end ? t_end : sys_ms()) - t_start;
    if (!t_start || ms < 1000)
        return 0;
    return (int)((uint64_t)pos * 60000u / 5u / ms);
}

static int accuracy(void) { return keystrokes ? 100 * (keystrokes - errors) / keystrokes : 100; }

static void best_key(int i, char *k, size_t n) { snprintf(k, n, "typing_%d", i); }

static void finish(void)
{
    t_end = sys_ms();
    mode = DONE;
    if (lesson < NLESSONS && accuracy() >= 90) {
        char k[24];
        best_key(lesson, k, sizeof k);
        if (wpm() > cfg_get_int(k, 0)) {
            cfg_set_int(k, wpm());
            cfg_save();
        }
    }
}

static void item(int i, char *out, int n, uint8_t *attr, void *ctx)
{
    (void)attr;
    (void)ctx;
    if (i == NLESSONS) {
        snprintf(out, (size_t)n, "  %-30s", "Practise on a file...");
        return;
    }
    char k[24];
    best_key(i, k, sizeof k);
    int b = cfg_get_int(k, 0);
    char best[24] = "";
    if (b)
        snprintf(best, sizeof best, "best %d wpm", b);
    snprintf(out, (size_t)n, "  %2d  %-30s %s", i + 1, lessons[i].title, best);
}

/* the text as wrapped lines, with the typed part marked */
static void draw_text(int y)
{
    int w = TERM_COLS - 8, x0 = 4;
    int len = (int)strlen(target), i = 0, row = 0;
    while (i < len && row < 12) {
        int cut = len - i > w ? w : len - i;
        if (len - i > w) {
            while (cut > 0 && target[i + cut] != ' ')
                cut--;
            if (cut == 0)
                cut = w;
            else
                cut++;                       /* keep the space on this line */
        }
        for (int k = 0; k < cut; k++) {
            int p = i + k;
            uint8_t a = A_DIM;
            char c = target[p];
            if (p < pos)
                a = typed[p] == target[p] ? A_NORMAL : A_INVERSE;
            else if (p == pos)
                a = A_SELECT;
            term_put(x0 + k, y + row * 2, (uint8_t)(p < pos && typed[p] != target[p] && c == ' ' ? '_' : c), a);
            if (p == pos)
                term_cursor(x0 + k, y + row * 2);
        }
        i += cut;
        row++;
    }
}

static void typing_draw(void)
{
    int top = term_app_top();
    if (mode == MENU) {
        term_cursor(-1, -1);
        ui_center(top + 1, A_BRIGHT, "T O U C H   T Y P I N G");
        ui_center(top + 2, A_DIM, "Fingers on A S D F and J K L ;  -  thumbs on the space bar");
        list_draw(&list, 4, top + 4, TERM_COLS - 8, term_app_rows() - 5, item, NULL);
        app_footer("Enter Start|Esc Back");
        return;
    }
    const char *title = lesson < NLESSONS ? lessons[lesson].title : vfs_basename(custom_path);
    term_printf(2, top, A_BRIGHT, "%s", title);
    term_printf(TERM_COLS - 34, top, A_NORMAL, "%3d wpm   %3d%% accuracy", wpm(), accuracy());
    draw_text(top + 3);
    if (mode == DONE) {
        term_cursor(-1, -1);
        char m[80];
        snprintf(m, sizeof m, "Finished: %d words a minute, %d%% accurate.", wpm(), accuracy());
        ui_center(term_app_bottom() - 2, A_BRIGHT, m);
        ui_center(term_app_bottom() - 1, A_DIM,
                  accuracy() < 90 ? "Aim for 90% accuracy before speed." : "Enter: next lesson   R: again");
        app_footer("Enter Next|R Repeat|Esc Lessons");
    } else
        app_footer("Type the text|Backspace Fix|Esc Lessons");
}

static void typing_key(int key)
{
    if (mode == MENU) {
        if (list_key(&list, key))
            app_redraw();
        else if (key == KEY_ESC)
            app_back();
        else if (key == KEY_ENTER) {
            if (list.sel == NLESSONS)
                ui_pick_file("Practise on", vfs_app_dir("docs"), NULL, false, file_cb, NULL);
            else
                start(list.sel);
        }
        return;
    }
    if (key == KEY_ESC) {
        mode = MENU;
        term_cursor(-1, -1);
        app_redraw();
        return;
    }
    if (mode == DONE) {
        if (key == KEY_ENTER && lesson < NLESSONS - 1)
            start(lesson + 1), list.sel = lesson;
        else if (key == KEY_ENTER && lesson >= NLESSONS - 1)
            mode = MENU;
        else if (key == 'r' || key == 'R') {
            if (lesson < NLESSONS)
                start(lesson);
            else
                file_cb(custom_path, NULL);
        }
        app_redraw();
        return;
    }
    if (key == KEY_BACKSPACE) {
        if (pos > 0)
            pos--;
        app_redraw();
        return;
    }
    if (!KEY_IS_CHAR(key))
        return;
    if (!t_start)
        t_start = sys_ms();
    keystrokes++;
    typed[pos] = (char)key;
    if (typed[pos] != target[pos]) {
        errors++;
        if (cfg_get_int("beep", 1))
            sys_beep(300, 15);
    }
    pos++;
    if (!target[pos])
        finish();
    app_redraw();
}

static void typing_enter(const char *arg)
{
    (void)arg;
    if (mode == TYPING)
        mode = MENU;                         /* a timed exercise does not survive leaving */
    t_end = 0;
}

const app_t app_typing = {
    .id = "typing", .title = "Typing", .blurb = "Touch-typing lessons with speed and accuracy",
    .enter = typing_enter, .key = typing_key, .draw = typing_draw,
};
