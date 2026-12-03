/* Power on the NET MCU: the BQ25798 charger (I2C0 GPIO20/21, address 0x6B; register numbers from TI
 * SLUSDV2C) and the TUSB320 USB-C controller (0x60, same bus, interrupt shared on GPIO22).
 *  - battery: VBAT/IBAT ADC every second, state of charge by coulomb counting, anchored to the
 *    open-circuit voltage at rest and to 100% at charge termination; reported to the UI every 2 s.
 *  - USB-C port 1 role: Attached.SRC (we are the host: OTG boost on, 5 V out) or Attached.SNK (a
 *    charger or PC: device role, input current from the Type-C advertisement).
 *  - ship mode for power-off (SDRV_CTRL = 10 in REG0x11). */
#include <string.h>

#include "hardware/gpio.h"
#include "hardware/i2c.h"
#include "net_fw.h"
#include "pico/stdlib.h"
#include "pins.h"

#define BQ 0x6B
#define TUSB 0x60
#define I2C i2c0

#define PACK_MAH 6000                   /* 2S2P, 2 x 3000 mAh in parallel */

static bool bq_ok, tusb_ok;
static uint16_t charge_ma = 1500;       /* 0.25 C */
static uint16_t input_cap_ma = 3000;
static float soc_mah = -1;
static uint32_t last_ms, last_report;
static link_usb_role_t role = USB_NONE;
static bool otg;

static int rd(uint8_t dev, uint8_t reg, uint8_t *v, size_t n)
{
    if (i2c_write_blocking_until(I2C, dev, &reg, 1, true, make_timeout_time_ms(10)) != 1)
        return -1;
    return i2c_read_blocking_until(I2C, dev, v, n, false, make_timeout_time_ms(10)) == (int)n ? 0 : -1;
}

static int wr(uint8_t dev, uint8_t reg, const uint8_t *v, size_t n)
{
    uint8_t b[4] = {reg};
    memcpy(b + 1, v, n);
    return i2c_write_blocking_until(I2C, dev, b, n + 1, false, make_timeout_time_ms(10)) == (int)n + 1 ? 0 : -1;
}

static int rd8(uint8_t reg) { uint8_t v; return rd(BQ, reg, &v, 1) ? -1 : v; }
static void wr8(uint8_t reg, uint8_t v) { wr(BQ, reg, &v, 1); }
static int rd16(uint8_t reg)            /* 16-bit registers: MSB at the lower address */
{
    uint8_t v[2];
    return rd(BQ, reg, v, 2) ? -1 : (int)(v[0] << 8 | v[1]);
}
static void wr16(uint8_t reg, uint16_t v)
{
    uint8_t b[2] = {(uint8_t)(v >> 8), (uint8_t)v};
    wr(BQ, reg, b, 2);
}

static void set_bits(uint8_t reg, uint8_t mask, uint8_t val)
{
    int v = rd8(reg);
    if (v >= 0)
        wr8(reg, (uint8_t)((v & ~mask) | (val & mask)));
}

/* open-circuit voltage of one NMC cell -> state of charge (%) */
static int ocv_percent(int cell_mv)
{
    static const int mv[] = {3000, 3300, 3500, 3600, 3700, 3800, 3900, 4000, 4100, 4200};
    static const int pc[] = {0, 3, 8, 15, 35, 55, 68, 80, 90, 100};
    if (cell_mv <= mv[0])
        return 0;
    for (int i = 1; i < 10; i++)
        if (cell_mv <= mv[i])
            return pc[i - 1] + (pc[i] - pc[i - 1]) * (cell_mv - mv[i - 1]) / (mv[i] - mv[i - 1]);
    return 100;
}

void power_set_limits(uint16_t chg, uint16_t input)
{
    if (chg >= 100 && chg <= 3000)
        charge_ma = chg;
    if (input >= 100 && input <= 3300)
        input_cap_ma = input;
    if (bq_ok)
        wr16(0x03, (uint16_t)(charge_ma / 10));
}

void power_clock_changed(void) { i2c_set_baudrate(I2C, 400000); }

void power_init(void)
{
    i2c_init(I2C, 400000);
    gpio_set_function(NET_PIN_I2C_SDA, GPIO_FUNC_I2C);
    gpio_set_function(NET_PIN_I2C_SCL, GPIO_FUNC_I2C);
    gpio_init(NET_PIN_CHG_INT);
    gpio_pull_up(NET_PIN_CHG_INT);
    int part = rd8(0x48);
    bq_ok = part >= 0 && ((part >> 3) & 7) == 3;
    if (!bq_ok)
        link_logf("charger: BQ25798 not found (0x%02x)", part);
    else {
        set_bits(0x10, 0x07, 0x00);                   /* WATCHDOG off: our settings stay */
        wr16(0x03, (uint16_t)(charge_ma / 10));       /* ICHG */
        set_bits(0x0F, 0x20, 0x20);                   /* EN_CHG */
        wr8(0x2E, 0x80 | 1 << 4);                     /* ADC on, continuous, 14-bit */
        set_bits(0x0D, 0x7F, (1000 - 40) / 40);       /* OTG current limit 1 A (printers, keyboards) */
    }
    uint8_t id[8];
    tusb_ok = rd(TUSB, 0x00, id, 8) == 0;             /* "023BSUT" + revision */
    if (!tusb_ok)
        link_logf("usb-c: TUSB320 not found");
    last_ms = to_ms_since_boot(get_absolute_time());
}

static void set_otg(bool on)
{
    if (!bq_ok || on == otg)
        return;
    otg = on;
    if (on) {
        set_bits(0x0F, 0x20, 0x00);                   /* no charging while we supply VBUS */
        set_bits(0x12, 0x40, 0x40);                   /* EN_OTG */
    } else {
        set_bits(0x12, 0x40, 0x00);
        set_bits(0x0F, 0x20, 0x20);
    }
}

static void poll_usb_c(bool vbus)
{
    link_usb_role_t r = USB_NONE;
    int detect_ma = 500;
    if (tusb_ok) {
        uint8_t s[2];
        if (rd(TUSB, 0x08, s, 2) == 0) {
            int att = s[1] >> 6;
            r = att == 1 ? USB_ROLE_HOST : att == 2 ? USB_ROLE_DEVICE : USB_NONE;
            int cur = (s[0] >> 4) & 3;
            detect_ma = cur == 1 ? 1500 : cur == 3 ? 3000 : 500;
            if (s[1] & 0x10) {
                uint8_t clr = 0x10;                   /* clear INTERRUPT_STATUS */
                wr(TUSB, 0x09, &clr, 1);
            }
        }
    } else if (vbus)
        r = USB_ROLE_DEVICE;
    set_otg(r == USB_ROLE_HOST);
    if (r != role) {
        role = r;
        uint8_t b = (uint8_t)r;
        link_send(MSG_USB_ROLE, &b, 1);
    }
    /* charging from a source: never draw more than it advertises (the ILIM resistor caps it too) */
    if (bq_ok && r == USB_ROLE_DEVICE) {
        int want = detect_ma < input_cap_ma ? detect_ma : input_cap_ma;
        int have = rd16(0x06);
        if (have >= 0 && (have & 0x1FF) * 10 != want)
            wr16(0x06, (uint16_t)(want / 10));
    }
}

void power_poll(void)
{
    uint32_t now = to_ms_since_boot(get_absolute_time());
    if (now - last_ms < 1000)
        return;
    uint32_t dt = now - last_ms;
    last_ms = now;
    link_battery_t b = {.percent = 255, .temp_c = -128};
    bool vbus = false;
    if (bq_ok) {
        int st0 = rd8(0x1B), st1 = rd8(0x1C);
        int vbat = rd16(0x3B), ibat = rd16(0x33);
        vbus = st0 >= 0 && (st0 & 1);
        if (vbat > 0) {
            b.millivolts = (uint16_t)vbat;
            b.charge_ma = (int16_t)ibat;
            int chg = st1 >= 0 ? (st1 >> 5) & 7 : 0;
            if (soc_mah < 0)                          /* first reading: start from the resting voltage */
                soc_mah = (float)PACK_MAH * (float)ocv_percent(vbat / 2) / 100.0f;
            soc_mah += (float)(int16_t)ibat * (float)dt / 3600000.0f;
            if (chg == 7)
                soc_mah = PACK_MAH;                   /* charge termination: full */
            else if ((int16_t)ibat > -80 && (int16_t)ibat < 80 && !vbus) {
                /* resting: drift slowly toward the voltage estimate (corrects counting errors) */
                float ocv = (float)PACK_MAH * (float)ocv_percent(vbat / 2) / 100.0f;
                soc_mah += (ocv - soc_mah) * 0.01f;
            }
            if (soc_mah < 0)
                soc_mah = 0;
            if (soc_mah > PACK_MAH)
                soc_mah = PACK_MAH;
            b.percent = (uint8_t)(soc_mah * 100.0f / PACK_MAH + 0.5f);
            if (chg >= 1 && chg <= 6)
                b.flags |= LINK_BAT_CHARGING;
            if (chg == 7)
                b.flags |= LINK_BAT_FULL;
        }
        if (vbus)
            b.flags |= LINK_BAT_USB;
        int f0 = rd8(0x20), f1 = rd8(0x21);
        if ((f0 > 0) || (f1 > 0))
            b.flags |= LINK_BAT_FAULT;
    }
    poll_usb_c(vbus);
    if (now - last_report >= 2000) {
        last_report = now;
        link_send(MSG_BATTERY, &b, sizeof b);
    }
}

void power_off(void)
{
    if (!bq_ok)
        return;
    set_otg(false);
    /* ship mode: the FET disconnects the pack (only without an adapter; with one the write is
     * ignored and the UI stays in its "plug out to switch off" wait). No 10 s delay. */
    set_bits(0x11, 0x07, 2 << 1 | 1);
}
