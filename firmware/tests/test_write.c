/* Editor engine and the Write app. */
#include "comp/services.h"
#include "comp/tedit.h"
#include "comp/util.h"
#include "comp/vfs.h"
#include "test.h"

static char mem[4096];
static tedit_t te;

static void setup(const char *text)
{
    te_init(&te, mem, sizeof mem);
    te_set_text(&te, text, strlen(text));
    te.width = 10;
    te.height = 5;
}

static const char *text(void) { return te_text(&te); }

TEST(tedit_insert_delete_undo)
{
    setup("hello");
    te_goto(&te, 5);
    te_key(&te, ' ');
    te_key(&te, 'w');
    te_key(&te, 'o');
    CHECK_EQ_STR(text(), "hello wo");
    te_key(&te, KEY_BACKSPACE);
    CHECK_EQ_STR(text(), "hello w");
    te_undo(&te);                      /* the backspace */
    CHECK_EQ_STR(text(), "hello wo");
    te_undo(&te);                      /* the typing run */
    CHECK_EQ_STR(text(), "hello");
    CHECK(te.modified);
}

TEST(tedit_wrap_and_vertical_moves)
{
    setup("one two three four five");    /* width 10: "one two ", "three ", "four five" */
    term_clear(A_NORMAL);
    te_draw(&te, 0, 0, 10, 5, true);
    CHECK_EQ_STR(row(0), "one two");
    CHECK_EQ_STR(row(1), "three four");
    CHECK_EQ_STR(row(2), "five");
    te_goto(&te, 1);
    te_key(&te, KEY_DOWN);
    te_key(&te, KEY_DOWN);
    CHECK(te.cur == 20);               /* "five", column 1 */
    te_key(&te, KEY_END);
    CHECK(te.cur == 23);
    te_key(&te, KEY_CTRL | KEY_HOME);
    CHECK(te.cur == 0);
}

TEST(tedit_select_copy_paste)
{
    setup("abc def");
    te_goto(&te, 4);
    te_key(&te, KEY_SHIFT | KEY_RIGHT);
    te_key(&te, KEY_SHIFT | KEY_RIGHT);
    te_key(&te, KEY_SHIFT | KEY_RIGHT);
    te_key(&te, KEY_CTRL_('c'));
    te_key(&te, KEY_CTRL | KEY_HOME);
    te_key(&te, KEY_CTRL_('v'));
    CHECK_EQ_STR(text(), "defabc def");
    te_select_all(&te);
    te_key(&te, 'x');
    CHECK_EQ_STR(text(), "x");
    te_undo(&te);
    CHECK_EQ_STR(text(), "defabc def");
}

TEST(tedit_find_replace_indent)
{
    setup("Cat cat CAT\n  indented");
    CHECK(te_find(&te, "cat", true) && te.anchor == 0);
    CHECK(te_find(&te, "cat", false) && te.anchor == 4);
    CHECK(te_replace_all(&te, "cat", "dog") == 3);
    CHECK_EQ_STR(text(), "dog dog dog\n  indented");
    te_goto(&te, te_len(&te));
    te_key(&te, KEY_ENTER);
    te_key(&te, 'x');
    CHECK_EQ_STR(text(), "dog dog dog\n  indented\n  x");
    CHECK(te_lines(&te) == 3 && te_words(&te) == 5);
}

TEST(write_type_save_reopen)
{
    key(KEY_FN | KEY_F2);
    CHECK(screen_has("(untitled)"));
    keys("Dear diary,\nIt works.");
    CHECK(screen_has("Dear diary,"));
    key(KEY_CTRL_('s'));
    CHECK(screen_has("Save as"));
    keys("diary\n");
    CHECK(screen_has("diary.txt"));
    char buf[64] = {0};
    CHECK(vfs_read_all("/emmc/docs/diary.txt", buf, sizeof buf) == 21);
    CHECK_EQ_STR(buf, "Dear diary,\nIt works.");
    key(KEY_ESC);
    key(KEY_FN | KEY_F2);                       /* reopens the last document */
    CHECK(screen_has("It works."));
}

static char untitled[64];
static void find_untitled(const vfs_entry_t *e, void *ctx)
{
    (void)ctx;
    if (str_starts(e->name, "untitled-"))
        str_copy(untitled, e->name, sizeof untitled);
}

TEST(write_autosaves_untitled_on_leave)
{
    key(KEY_FN | KEY_F2);
    keys("unsaved thoughts");
    key(KEY_ESC);
    CHECK(screen_has("P I C O"));
    untitled[0] = 0;
    vfs_list("/emmc/docs", find_untitled, NULL);
    CHECK_EQ_STR(untitled, "untitled-2026-12-03-0000.txt");
    char buf[64] = {0}, p[96];
    snprintf(p, sizeof p, "/emmc/docs/%s", untitled);
    vfs_read_all(p, buf, sizeof buf);
    CHECK_EQ_STR(buf, "unsaved thoughts");
}

TEST(print_paginates)
{
    cfg_set("printer", "serial");
    cfg_set_int("print_lines", 20);
    cfg_set_int("print_margin", 1);
    char doc[2000] = "";
    for (int i = 0; i < 40; i++)                 /* 16 body lines per page: 16 + 16 + 8 */
        str_cat(doc, "a line of text\n", sizeof doc);
    host_clear_printed();
    CHECK(print_text("/emmc/docs/x.txt", doc, strlen(doc)) == 3);   /* 16 body lines per page */
    size_t n;
    const char *p = host_printed(&n);
    int ff = 0;
    for (size_t i = 0; i < n; i++)
        ff += p[i] == '\f';
    CHECK(ff == 3);
    CHECK(strstr(p, "x.txt - page 2") != NULL);
}
