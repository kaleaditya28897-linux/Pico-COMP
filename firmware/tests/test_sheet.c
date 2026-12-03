/* Sheet. */
#include "comp/util.h"
#include "comp/vfs.h"
#include "test.h"

static void slurp(const char *path, char *buf, size_t n)
{
    memset(buf, 0, n);
    vfs_read_all(path, buf, n - 1);
}

static void go(const char *cell)
{
    key(KEY_F5);
    keys(cell);
    key(KEY_ENTER);
}

TEST(sheet_formulas_and_ranges)
{
    key(KEY_FN | KEY_F9);
    CHECK(screen_has("A1"));
    keys("Rent\t800\n");                         /* A1 Rent, B1 800, cursor to B2 */
    go("A2");
    keys("Food\t250.5\n");
    go("A3");
    keys("Total\t=SUM(B1:B2)\n");
    CHECK(screen_has("1050.5"));
    go("B4");
    keys("=B3*2\n");
    CHECK(screen_has("2101"));
    go("B1");
    keys("1000\n");                              /* recalculates the chain */
    CHECK(screen_has("1250.5"));
    CHECK(screen_has("2501"));
    go("C1");
    keys("=IF(B1>900,\"high\",\"ok\")\n");
    CHECK(screen_has("high"));
    go("C2");
    keys("=1/0\n");
    CHECK(screen_has("#ERR"));
    go("C3");
    keys("=C4\n");
    keys("=C3\n");                               /* C4 = C3: a loop */
    CHECK(screen_has("#CIRC"));
}

TEST(sheet_copy_fill_insert_sort)
{
    key(KEY_FN | KEY_F9);
    keys("3\n1\n2\n");                           /* A1..A3 */
    go("B1");
    keys("=A1*$A$1\n");
    go("B1");
    key(KEY_CTRL_('c'));
    key(KEY_DOWN);
    key(KEY_CTRL_('v'));                         /* B2 = A2*$A$1 */
    key(KEY_DOWN);
    key(KEY_CTRL_('d'));                         /* B3 = A3*$A$1 (fill from B2) */
    go("B3");
    CHECK(screen_has("=A3*$A$1"));
    CHECK(screen_has("6"));
    go("A1");
    key(KEY_F7);                                 /* insert a row at 1: everything moves down */
    go("B4");
    CHECK(screen_has("=A4*$A$2"));
    go("A2");
    key(KEY_F9);                                 /* sort rows 2.. by column A */
    go("A2");
    CHECK(screen_has("A2    1"));
    key(KEY_CTRL_('s'));
    keys("nums\n");
    char buf[512];
    slurp("/emmc/sheets/nums.sht", buf, sizeof buf);
    CHECK(strstr(buf, "A2|general|1\n") != NULL);
    CHECK(strstr(buf, "B4|general|=A4*$A$2\n") != NULL);
}

TEST(sheet_csv_round_trip)
{
    const char *csv = "name,qty,note\nbolt,12,\"M3, steel\"\nnut,30,\n";
    vfs_write_all("/emmc/sheets/in.csv", csv, strlen(csv));
    app_open("sheet", "/emmc/sheets/in.csv");
    run(2);
    CHECK(screen_has("bolt"));
    go("B4");
    keys("=SUM(B2:B3)\n");
    CHECK(screen_has("42"));
    key(KEY_F3);
    key(KEY_CTRL_('u'));
    keys("out.csv\n");
    char buf[256];
    slurp("/emmc/sheets/out.csv", buf, sizeof buf);
    CHECK_EQ_STR(buf, "name,qty,note\nbolt,12,\"M3, steel\"\nnut,30\n,=SUM(B2:B3)\n");
}
