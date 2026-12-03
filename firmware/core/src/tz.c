/* Time zones (see tz.h). */
#include <string.h>

#include "comp/tz.h"
#include "comp/util.h"

const city_t tz_cities[] = {
    {"UTC", 0, DST_NONE},           {"Reykjavik", 0, DST_NONE},     {"London", 0, DST_EU},
    {"Dublin", 0, DST_EU},          {"Lisbon", 0, DST_EU},          {"Lagos", 60, DST_NONE},
    {"Paris", 60, DST_EU},          {"Berlin", 60, DST_EU},         {"Amsterdam", 60, DST_EU},
    {"Madrid", 60, DST_EU},         {"Rome", 60, DST_EU},           {"Stockholm", 60, DST_EU},
    {"Warsaw", 60, DST_EU},         {"Athens", 120, DST_EU},        {"Helsinki", 120, DST_EU},
    {"Kyiv", 120, DST_EU},          {"Johannesburg", 120, DST_NONE}, {"Istanbul", 180, DST_NONE},
    {"Moscow", 180, DST_NONE},      {"Nairobi", 180, DST_NONE},     {"Riyadh", 180, DST_NONE},
    {"Tehran", 210, DST_NONE},      {"Dubai", 240, DST_NONE},       {"Karachi", 300, DST_NONE},
    {"Mumbai", 330, DST_NONE},      {"Delhi", 330, DST_NONE},       {"Kathmandu", 345, DST_NONE},
    {"Dhaka", 360, DST_NONE},       {"Bangkok", 420, DST_NONE},     {"Jakarta", 420, DST_NONE},
    {"Singapore", 480, DST_NONE},   {"Hong Kong", 480, DST_NONE},   {"Beijing", 480, DST_NONE},
    {"Perth", 480, DST_NONE},       {"Tokyo", 540, DST_NONE},       {"Seoul", 540, DST_NONE},
    {"Adelaide", 570, DST_AU},      {"Brisbane", 600, DST_NONE},    {"Sydney", 600, DST_AU},
    {"Melbourne", 600, DST_AU},     {"Auckland", 720, DST_NZ},      {"Honolulu", -600, DST_NONE},
    {"Anchorage", -540, DST_US},    {"Los Angeles", -480, DST_US},  {"San Francisco", -480, DST_US},
    {"Vancouver", -480, DST_US},    {"Seattle", -480, DST_US},      {"Denver", -420, DST_US},
    {"Phoenix", -420, DST_NONE},    {"Chicago", -360, DST_US},      {"Mexico City", -360, DST_NONE},
    {"New York", -300, DST_US},     {"Toronto", -300, DST_US},      {"Boston", -300, DST_US},
    {"Bogota", -300, DST_NONE},     {"Lima", -300, DST_NONE},       {"Halifax", -240, DST_US},
    {"Sao Paulo", -180, DST_NONE},  {"Buenos Aires", -180, DST_NONE},
};
const int tz_ncities = (int)(sizeof tz_cities / sizeof tz_cities[0]);

const city_t *tz_find(const char *name)
{
    for (int i = 0; i < tz_ncities; i++)
        if (str_iequal(tz_cities[i].name, name))
            return &tz_cities[i];
    return NULL;
}

/* day of month of the n-th (1..5, 5 = last) Sunday of a month */
static int nth_sunday(int y, int m, int n)
{
    int wd;
    date_split(date_make(y, m, 1, 12, 0, 0), NULL, NULL, NULL, NULL, NULL, NULL, &wd);   /* 0 = Sunday */
    int first = 1 + (7 - wd) % 7;
    int d = first + 7 * (n - 1);
    while (d > days_in_month(y, m))
        d -= 7;
    return d;
}

/* UTC instant of a local wall-clock time at a given offset */
static time_t at(int y, int m, int d, int h, int offset_min)
{
    return date_make(y, m, d, h, 0, 0) - (time_t)offset_min * 60;
}

bool tz_is_dst(const city_t *c, time_t utc)
{
    int y;
    date_split(utc + (time_t)c->std_min * 60, &y, NULL, NULL, NULL, NULL, NULL, NULL);
    int s = c->std_min, d = c->std_min + 60;
    switch (c->dst) {
    case DST_EU:   /* last Sunday of March 01:00 UTC .. last Sunday of October 01:00 UTC */
        return utc >= at(y, 3, nth_sunday(y, 3, 5), 1, 0) && utc < at(y, 10, nth_sunday(y, 10, 5), 1, 0);
    case DST_US:   /* second Sunday of March 02:00 local .. first Sunday of November 02:00 local */
        return utc >= at(y, 3, nth_sunday(y, 3, 2), 2, s) && utc < at(y, 11, nth_sunday(y, 11, 1), 2, d);
    case DST_AU:   /* southern summer: first Sunday of October 02:00 .. first Sunday of April 03:00 */
        return !(utc >= at(y, 4, nth_sunday(y, 4, 1), 3, d) && utc < at(y, 10, nth_sunday(y, 10, 1), 2, s));
    case DST_NZ:   /* last Sunday of September 02:00 .. first Sunday of April 03:00 */
        return !(utc >= at(y, 4, nth_sunday(y, 4, 1), 3, d) && utc < at(y, 9, nth_sunday(y, 9, 5), 2, s));
    default:
        return false;
    }
}

int tz_offset(const city_t *c, time_t utc) { return c->std_min + (tz_is_dst(c, utc) ? 60 : 0); }

int tz_local_offset(time_t utc)
{
    const char *home = cfg_get("home_city", "");
    const city_t *c = *home ? tz_find(home) : NULL;
    return c ? tz_offset(c, utc) : cfg_get_int("tz_minutes", 0);
}
