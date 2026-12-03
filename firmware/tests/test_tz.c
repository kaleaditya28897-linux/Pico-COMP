/* Time zones and daylight saving. */
#include "comp/tz.h"
#include "comp/util.h"
#include "test.h"

static int off(const char *city, int y, int m, int d, int h, int mi)
{
    return tz_offset(tz_find(city), date_make(y, m, d, h, mi, 0));   /* time given in UTC */
}

TEST(tz_rules)
{
    CHECK(tz_find("new york") != NULL);
    CHECK(tz_find("Atlantis") == NULL);
    /* EU 2026: 29 March 01:00 UTC .. 25 October 01:00 UTC */
    CHECK(off("London", 2026, 3, 29, 0, 59) == 0);
    CHECK(off("London", 2026, 3, 29, 1, 0) == 60);
    CHECK(off("Berlin", 2026, 10, 25, 0, 59) == 120);
    CHECK(off("Berlin", 2026, 10, 25, 1, 0) == 60);
    /* US 2026: 8 March 02:00 EST (07:00 UTC) .. 1 November 02:00 EDT (06:00 UTC) */
    CHECK(off("New York", 2026, 3, 8, 6, 59) == -300);
    CHECK(off("New York", 2026, 3, 8, 7, 0) == -240);
    CHECK(off("New York", 2026, 11, 1, 5, 59) == -240);
    CHECK(off("New York", 2026, 11, 1, 6, 0) == -300);
    /* Sydney 2026: DST ends 5 April 03:00 AEDT (16:00 UTC on the 4th), starts 4 October 02:00 AEST (16:00 UTC on the 3rd) */
    CHECK(off("Sydney", 2026, 4, 4, 15, 59) == 660);
    CHECK(off("Sydney", 2026, 4, 4, 16, 0) == 600);
    CHECK(off("Sydney", 2026, 10, 3, 15, 59) == 600);
    CHECK(off("Sydney", 2026, 10, 3, 16, 0) == 660);
    CHECK(off("Sydney", 2026, 12, 25, 0, 0) == 660);
    /* Auckland 2026: starts 27 September 02:00 NZST (14:00 UTC on the 26th) */
    CHECK(off("Auckland", 2026, 9, 26, 13, 59) == 720);
    CHECK(off("Auckland", 2026, 9, 26, 14, 0) == 780);
    CHECK(off("Tokyo", 2026, 7, 1, 0, 0) == 540);
    CHECK(off("Kathmandu", 2026, 7, 1, 0, 0) == 345);
}
