/* Cards database and address book. */
#include "comp/util.h"
#include "comp/vfs.h"
#include "test.h"

bool contacts_find_email(const char *q, char *name, size_t nn, char *email, size_t ne);

static void slurp(const char *path, char *buf, size_t n)
{
    memset(buf, 0, n);
    vfs_read_all(path, buf, n - 1);
}

TEST(contacts_add_search_edit)
{
    app_open("db", NULL);
    run(2);
    CHECK(screen_has("contacts.db: 0 of 0 cards"));
    key(KEY_INSERT);
    keys("Ada Lovelace\n");                     /* opens the card on Phone */
    key(KEY_ENTER);
    keys("+44 20 7946 0000\n");
    key(KEY_DOWN);
    key(KEY_ENTER);
    keys("ada@example.org\n");
    key(KEY_ESC);
    key(KEY_INSERT);
    keys("Charles Babbage\n");
    key(KEY_ESC);
    CHECK(screen_has("2 of 2 cards"));
    keys("love");
    CHECK(screen_has("1 of 2 cards"));
    CHECK(screen_has("Ada Lovelace"));
    char buf[512];
    slurp("/emmc/contacts.db", buf, sizeof buf);
    CHECK(strstr(buf, "#fields Name|Phone|Email|Address|Birthday|Notes\n") != NULL);
    CHECK(strstr(buf, "Name: Ada Lovelace\nPhone: +44 20 7946 0000\nEmail: ada@example.org\n\n") != NULL);
    char name[64], mail[64];
    CHECK(contacts_find_email("ada", name, sizeof name, mail, sizeof mail));
    CHECK_EQ_STR(mail, "ada@example.org");
    CHECK(!contacts_find_email("babbage", name, sizeof name, mail, sizeof mail));   /* no address */
}

TEST(contacts_vcard_round_trip)
{
    const char *vcf = "BEGIN:VCARD\r\nVERSION:3.0\r\nFN:Grace Hopper\r\nN:Hopper;Grace;;;\r\n"
                      "TEL;TYPE=CELL:+1 555 0100\r\nTEL;TYPE=WORK:+1 555 0199\r\nEMAIL:grace@navy.example\r\n"
                      "ADR;TYPE=HOME:;;1 Main St;Arlington;VA;22201;USA\r\nNOTE:COBOL\\, compilers\r\nEND:VCARD\r\n";
    vfs_write_all("/emmc/phone.vcf", vcf, strlen(vcf));
    app_open("db", NULL);
    run(2);
    key(KEY_F7);
    CHECK(select_item("phone.vcf"));
    key(KEY_ENTER);
    CHECK(screen_has("Grace Hopper"));
    char buf[600];
    slurp("/emmc/contacts.db", buf, sizeof buf);
    CHECK(strstr(buf, "Phone: +1 555 0100, +1 555 0199\n") != NULL);
    CHECK(strstr(buf, "Address: 1 Main St, Arlington, VA, 22201, USA\n") != NULL);
    CHECK(strstr(buf, "Notes: COBOL, compilers\n") != NULL);
    key(KEY_F8);
    key(KEY_CTRL_('u'));
    keys("out.vcf\n");
    slurp("/emmc/out.vcf", buf, sizeof buf);
    CHECK(strstr(buf, "FN:Grace Hopper\r\nN:Hopper;Grace;;;\r\nTEL:+1 555 0100\r\nTEL:+1 555 0199\r\n") != NULL);
    CHECK(strstr(buf, "NOTE:COBOL\\, compilers\r\n") != NULL);
}

TEST(db_custom_fields)
{
    app_open("db", "/emmc/books.db");
    run(2);
    key(KEY_F6);
    key(KEY_CTRL_('u'));
    keys("Title|Author|Year\n");
    key(KEY_INSERT);
    keys("Dune\n");
    key(KEY_ENTER);
    keys("Herbert\n");
    key(KEY_ESC);
    CHECK(screen_has("Title"));
    CHECK(screen_has("Herbert"));
    char buf[256];
    slurp("/emmc/books.db", buf, sizeof buf);
    CHECK_EQ_STR(buf, "#fields Title|Author|Year\n\nTitle: Dune\nAuthor: Herbert\n\n");
}

TEST(cards_labels)
{
    cfg_set("printer", "file");
    cfg_set("label_lines", "5");
    cfg_set("label_cols", "20");
    const char *db = "#fields Name|Phone|Email|Address|Birthday|Notes\n\n"
                     "Name: Ada Lovelace\nAddress: 12 St James's Square, London, SW1Y 4JH\n\n"
                     "Name: No Address\nPhone: 123\n\n"
                     "Name: Bob Ross\nAddress: 1 Easel Way\n\n";
    vfs_write_all("/emmc/contacts.db", db, strlen(db));
    app_open("db", "/emmc/contacts.db");
    run(2);
    key(KEY_CTRL_('p'));
    run(1);
    CHECK(select_item("Print address labels"));
    key(KEY_ENTER);
    run(2);
    CHECK(screen_has("Printed 2 labels"));
    char out[400];
    long n = vfs_read_all("/emmc/print/labels.prn", out, sizeof out - 1);
    out[n > 0 ? n : 0] = 0;
    CHECK_EQ_STR(out, "Ada Lovelace\r\n12 St James's Square\r\nLondon, SW1Y 4JH\r\n\r\n\r\n"
                      "Bob Ross\r\n1 Easel Way\r\n\r\n\r\n\r\n");
}
