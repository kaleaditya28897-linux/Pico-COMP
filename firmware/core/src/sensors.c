/* I2C sensors (see sensors.h). Compensation formulas follow the BME280 datasheet (rev 1.6,
 * section 4.2.3, the 32/64-bit integer versions) and the SHT3x datasheet (section 4.13). */
#include <stdio.h>
#include <string.h>

#include "comp/sensors.h"
#include "comp/sys.h"

static int rd(uint8_t addr, uint8_t reg, uint8_t *buf, size_t n) { return sys_exp_i2c(addr, &reg, 1, buf, n); }

static int wr(uint8_t addr, uint8_t reg, uint8_t v)
{
    uint8_t b[2] = {reg, v};
    return sys_exp_i2c(addr, b, 2, NULL, 0);
}

static uint8_t sht_crc(const uint8_t *p, int n)
{
    uint8_t crc = 0xFF;
    for (int i = 0; i < n; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++)
            crc = crc & 0x80 ? (uint8_t)((crc << 1) ^ 0x31) : (uint8_t)(crc << 1);
    }
    return crc;
}

static bool bme_calib(sensor_t *s)
{
    uint8_t c[26], h[7];
    if (rd(s->addr, 0x88, c, 26))
        return false;
#define U16(i) (uint16_t)(c[i] | c[(i) + 1] << 8)
#define S16(i) (int16_t)(c[i] | c[(i) + 1] << 8)
    s->T1 = U16(0);
    s->T2 = S16(2);
    s->T3 = S16(4);
    s->P1 = U16(6);
    s->P2 = S16(8);
    s->P3 = S16(10);
    s->P4 = S16(12);
    s->P5 = S16(14);
    s->P6 = S16(16);
    s->P7 = S16(18);
    s->P8 = S16(20);
    s->P9 = S16(22);
    s->H1 = c[25];
    if (s->kind == SENS_BME280) {
        if (rd(s->addr, 0xE1, h, 7))
            return false;
        s->H2 = (int16_t)(h[0] | h[1] << 8);
        s->H3 = h[2];
        s->H4 = (int16_t)((int8_t)h[3] * 16 | (h[4] & 0x0F));
        s->H5 = (int16_t)((int8_t)h[5] * 16 | h[4] >> 4);
        s->H6 = (int8_t)h[6];
    }
    return true;
}

int sensors_probe(sensor_t *s, int max)
{
    int n = 0;
    for (uint8_t a = 0x76; a <= 0x77 && n < max; a++) {
        uint8_t id;
        if (rd(a, 0xD0, &id, 1) || (id != 0x60 && id != 0x58))
            continue;
        memset(&s[n], 0, sizeof s[n]);
        s[n].addr = a;
        s[n].kind = id == 0x60 ? SENS_BME280 : SENS_BMP280;
        if (bme_calib(&s[n]))
            n++;
    }
    for (uint8_t a = 0x44; a <= 0x45 && n < max; a++) {
        uint8_t cmd[2] = {0xF3, 0x2D}, st[3];          /* read status: proves it is there */
        if (sys_exp_i2c(a, cmd, 2, st, 3) || sht_crc(st, 2) != st[2])
            continue;
        memset(&s[n], 0, sizeof s[n]);
        s[n].addr = a;
        s[n].kind = SENS_SHT3X;
        n++;
    }
    return n;
}

void sensors_trigger(const sensor_t *s, int n)
{
    for (int i = 0; i < n; i++) {
        if (s[i].kind == SENS_SHT3X) {
            uint8_t cmd[2] = {0x24, 0x00};             /* single shot, high repeatability, no stretching */
            sys_exp_i2c(s[i].addr, cmd, 2, NULL, 0);
        } else {
            if (s[i].kind == SENS_BME280)
                wr(s[i].addr, 0xF2, 0x01);             /* humidity x1 (takes effect with ctrl_meas) */
            wr(s[i].addr, 0xF4, 0x25);                 /* temperature x1, pressure x1, forced mode */
        }
    }
}

double bme280_temp(const sensor_t *s, int32_t adc_T, int32_t *t_fine)
{
    int32_t var1 = ((((adc_T >> 3) - ((int32_t)s->T1 << 1))) * ((int32_t)s->T2)) >> 11;
    int32_t var2 = (((((adc_T >> 4) - ((int32_t)s->T1)) * ((adc_T >> 4) - ((int32_t)s->T1))) >> 12) * ((int32_t)s->T3)) >> 14;
    *t_fine = var1 + var2;
    return ((*t_fine * 5 + 128) >> 8) / 100.0;
}

double bme280_press(const sensor_t *s, int32_t adc_P, int32_t t_fine)
{
    int64_t var1 = ((int64_t)t_fine) - 128000;
    int64_t var2 = var1 * var1 * (int64_t)s->P6;
    var2 = var2 + var1 * (int64_t)s->P5 * 131072;          /* << 17 (no shifts of negatives) */
    var2 = var2 + (int64_t)s->P4 * 34359738368LL;          /* << 35 */
    var1 = ((var1 * var1 * (int64_t)s->P3) >> 8) + var1 * (int64_t)s->P2 * 4096;
    var1 = (((((int64_t)1) << 47) + var1)) * ((int64_t)s->P1) >> 33;
    if (var1 == 0)
        return 0;
    int64_t p = 1048576 - adc_P;
    p = ((p * 2147483648LL - var2) * 3125) / var1;
    var1 = (((int64_t)s->P9) * (p >> 13) * (p >> 13)) >> 25;
    var2 = (((int64_t)s->P8) * p) >> 19;
    p = ((p + var1 + var2) >> 8) + (int64_t)s->P7 * 16;
    return (double)p / 256.0;                          /* Pa */
}

double bme280_hum(const sensor_t *s, int32_t adc_H, int32_t t_fine)
{
    int32_t v = t_fine - ((int32_t)76800);
    v = ((((adc_H * 16384 - (int32_t)s->H4 * 1048576 - (int32_t)s->H5 * v) + 16384) >> 15) *
         (((((((v * ((int32_t)s->H6)) >> 10) * (((v * ((int32_t)s->H3)) >> 11) + ((int32_t)32768))) >> 10) +
            ((int32_t)2097152)) * ((int32_t)s->H2) + 8192) >> 14));
    v = (v - (((((v >> 15) * (v >> 15)) >> 7) * ((int32_t)s->H1)) >> 4));
    v = v < 0 ? 0 : v;
    v = v > 419430400 ? 419430400 : v;
    return (uint32_t)(v >> 12) / 1024.0;
}

static void chan(channel_t *ch, int *k, int max, const char *name, double v, bool ok)
{
    if (*k >= max)
        return;
    snprintf(ch[*k].name, sizeof ch[*k].name, "%s", name);
    ch[*k].value = v;
    ch[*k].ok = ok;
    (*k)++;
}

int sensors_read(const sensor_t *s, int n, channel_t *ch, int max)
{
    int k = 0;
    for (int i = 0; i < n; i++) {
        char suffix[4] = "";
        if (n > 1)
            snprintf(suffix, sizeof suffix, " %d", i + 1);
        char nt[16], nh[16], np[16];
        snprintf(nt, sizeof nt, "temp C%s", suffix);
        snprintf(nh, sizeof nh, "humidity %%%s", suffix);
        snprintf(np, sizeof np, "hPa%s", suffix);
        if (s[i].kind == SENS_SHT3X) {
            uint8_t d[6];
            bool ok = sys_exp_i2c(s[i].addr, NULL, 0, d, 6) == 0 && sht_crc(d, 2) == d[2] && sht_crc(d + 3, 2) == d[5];
            uint16_t rt = (uint16_t)(d[0] << 8 | d[1]), rh = (uint16_t)(d[3] << 8 | d[4]);
            chan(ch, &k, max, nt, ok ? -45 + 175 * rt / 65535.0 : 0, ok);
            chan(ch, &k, max, nh, ok ? 100 * rh / 65535.0 : 0, ok);
            continue;
        }
        uint8_t d[8];
        bool ok = rd(s[i].addr, 0xF7, d, s[i].kind == SENS_BME280 ? 8 : 6) == 0;
        int32_t adc_p = (int32_t)(d[0] << 12 | d[1] << 4 | d[2] >> 4);
        int32_t adc_t = (int32_t)(d[3] << 12 | d[4] << 4 | d[5] >> 4);
        int32_t t_fine = 0;
        double t = ok ? bme280_temp(&s[i], adc_t, &t_fine) : 0;
        chan(ch, &k, max, nt, t, ok);
        if (s[i].kind == SENS_BME280)
            chan(ch, &k, max, nh, ok ? bme280_hum(&s[i], (int32_t)(d[6] << 8 | d[7]), t_fine) : 0, ok);
        chan(ch, &k, max, np, ok ? bme280_press(&s[i], adc_p, t_fine) / 100.0 : 0, ok);
    }
    return k;
}
