/* Sensors and the Logger. */
#include <math.h>

#include "../host/host.h"
#include "comp/sensors.h"
#include "comp/util.h"
#include "comp/vfs.h"
#include "test.h"

TEST(bme280_matches_datasheet_example)
{
    sensor_t s[SENS_MAX];
    int n = sensors_probe(s, SENS_MAX);
    CHECK(n == 2);                               /* the fake BME280 and SHT31 */
    CHECK(s[0].kind == SENS_BME280 && s[0].T1 == 27504 && s[0].P9 == 6000);
    CHECK(s[0].H4 == 313 && s[0].H5 == 50);
    int32_t t_fine;
    double t = bme280_temp(&s[0], 519888, &t_fine);
    CHECK(fabs(t - 25.08) < 0.005);              /* datasheet: 25.08 C */
    double p = bme280_press(&s[0], 415148, t_fine);
    CHECK(fabs(p - 100653.27) < 1.0);            /* datasheet: 100653.27 Pa */
    channel_t ch[SENS_CH_MAX];
    sensors_trigger(s, n);
    int k = sensors_read(s, n, ch, SENS_CH_MAX);
    CHECK(k == 5);
    CHECK_EQ_STR(ch[0].name, "temp C 1");
    CHECK(ch[1].value > 0 && ch[1].value < 100);
    CHECK(fabs(ch[2].value - 1006.53) < 0.01);   /* hPa */
    CHECK(fabs(ch[3].value - 21.50) < 0.01);     /* SHT31 */
    CHECK(fabs(ch[4].value - 45.00) < 0.01);
    host_sensors(false);
    CHECK(sensors_probe(s, SENS_MAX) == 0);
}

TEST(logger_records_csv)
{
    host_set_input(2, 0, 0);
    app_open("logger", NULL);
    run(10);
    CHECK(screen_has("temp C 1"));
    CHECK(screen_has("21.50"));
    key(KEY_F5);
    CHECK(select_item("1 second"));
    key(KEY_ENTER);
    key(KEY_ENTER);                              /* start */
    host_set_input(2, 0, 7);                     /* seven pulses arrive */
    key(KEY_FN | KEY_F2);                        /* keeps logging from the background */
    run(3 * 50 + 10);
    app_open("logger", NULL);
    run(2);
    CHECK(screen_has("Logging every 1 second"));
    key(KEY_ENTER);                              /* stop */
    CHECK(screen_has("Saved 4 rows"));
    key(KEY_ENTER);
    char buf[2048] = {0};
    vfs_read_all("/emmc/logs/log-2026-12-03-0000.csv", buf, sizeof buf - 1);
    CHECK(str_starts(buf, "time,temp C 1,humidity % 1,hPa 1,temp C 2,humidity % 2,in0,pulses0,in1,pulses1,in2,pulses2,"));
    CHECK(strstr(buf, "\n2026-12-03 00:00:05,25.08,54.9971,1006.53,21.4992,45.0004,1,0,1,0,0,7,1,0\n") != NULL);
    CHECK(strstr(buf, "\n2026-12-03 00:00:06,25.08,54.9971,1006.53,21.4992,45.0004,1,0,1,0,0,0,1,0\n") != NULL);
}
