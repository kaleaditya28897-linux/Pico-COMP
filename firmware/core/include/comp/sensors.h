/* Sensors on the expansion header's I2C bus: Bosch BME280 (0x76/0x77: temperature, humidity,
 * pressure; a BMP280 gives the first and last) and Sensirion SHT3x (0x44/0x45: temperature,
 * humidity). Measuring takes two steps so nothing blocks: sensors_trigger(), then at least 50 ms
 * later sensors_read(). */
#ifndef COMP_SENSORS_H
#define COMP_SENSORS_H

#include <stdbool.h>
#include <stdint.h>

#define SENS_MAX 4
#define SENS_CH_MAX 8

typedef enum { SENS_BME280, SENS_BMP280, SENS_SHT3X } sens_kind_t;

typedef struct {
    sens_kind_t kind;
    uint8_t addr;
    /* BME280 calibration */
    uint16_t T1, P1;
    int16_t T2, T3, P2, P3, P4, P5, P6, P7, P8, P9, H2, H4, H5;
    uint8_t H1, H3;
    int8_t H6;
} sensor_t;

typedef struct {
    char name[16];         /* "temp C", "humidity %", "pressure hPa" */
    double value;
    bool ok;
} channel_t;

int sensors_probe(sensor_t *s, int max);                 /* finds sensors; returns how many */
void sensors_trigger(const sensor_t *s, int n);
int sensors_read(const sensor_t *s, int n, channel_t *ch, int max);   /* fills channels; returns count */
/* BME280 compensation (exposed for tests): raw ADC values to C, Pa, %RH */
double bme280_temp(const sensor_t *s, int32_t adc_t, int32_t *t_fine);
double bme280_press(const sensor_t *s, int32_t adc_p, int32_t t_fine);
double bme280_hum(const sensor_t *s, int32_t adc_h, int32_t t_fine);

#endif
