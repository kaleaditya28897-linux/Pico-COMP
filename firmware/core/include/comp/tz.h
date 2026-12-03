/* Time zones: a small city table with daylight-saving rules, for the world clock and for the
 * device's own clock (Settings > Home city). No tz database: the rules cover the common cases
 * (EU, North America, Australia, New Zealand) and everything else keeps a fixed offset. */
#ifndef COMP_TZ_H
#define COMP_TZ_H

#include <stdbool.h>
#include <time.h>

typedef enum { DST_NONE, DST_EU, DST_US, DST_AU, DST_NZ } dst_rule_t;

typedef struct {
    const char *name;
    short std_min;         /* standard-time offset from UTC in minutes */
    dst_rule_t dst;
} city_t;

extern const city_t tz_cities[];
extern const int tz_ncities;

const city_t *tz_find(const char *name);           /* case-insensitive; NULL if unknown */
int tz_offset(const city_t *c, time_t utc);         /* minutes, DST included */
bool tz_is_dst(const city_t *c, time_t utc);
/* the device's offset: the home city (cfg home_city) if set, else cfg tz_minutes */
int tz_local_offset(time_t utc);

#endif
