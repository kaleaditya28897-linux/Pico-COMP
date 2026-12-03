/* microSD over SPI0 (GPIO20-23, card detect GPIO24 to GND), block device for FatFs. SDv1, SDv2 and
 * SDHC/SDXC; 400 kHz while identifying, then 25 MHz. */
#include <string.h>

#include "blockdev.h"
#include "comp/sys.h"
#include "hardware/gpio.h"
#include "hardware/spi.h"
#include "pico/stdlib.h"
#include "pins.h"

#define SPI spi0

static bool ready, block_addr;
static uint32_t sectors;

static inline void cs(bool on) { gpio_put(UI_PIN_SD_CS, !on); }

static uint8_t xfer(uint8_t b)
{
    uint8_t r;
    spi_write_read_blocking(SPI, &b, &r, 1);
    return r;
}

static bool wait_ready(uint32_t ms)
{
    uint32_t t0 = sys_ms();
    while (xfer(0xFF) != 0xFF)
        if (sys_ms() - t0 > ms)
            return false;
    return true;
}

static void deselect(void)
{
    cs(false);
    xfer(0xFF);                                  /* release MISO */
}

static bool select_card(void)
{
    cs(true);
    xfer(0xFF);
    if (wait_ready(500))
        return true;
    deselect();
    return false;
}

static uint8_t cmd(uint8_t idx, uint32_t arg)
{
    if (idx & 0x80) {                            /* ACMD: CMD55 first */
        idx &= 0x7F;
        uint8_t r = cmd(55, 0);
        if (r > 1)
            return r;
    }
    deselect();
    if (!select_card())
        return 0xFF;
    uint8_t f[6] = {(uint8_t)(0x40 | idx), (uint8_t)(arg >> 24), (uint8_t)(arg >> 16), (uint8_t)(arg >> 8), (uint8_t)arg,
                    idx == 0 ? 0x95 : idx == 8 ? 0x87 : 0x01};
    spi_write_blocking(SPI, f, 6);
    if (idx == 12)
        xfer(0xFF);                              /* skip a stuff byte */
    uint8_t r;
    for (int n = 0; n < 10; n++)
        if (!((r = xfer(0xFF)) & 0x80))
            return r;
    return 0xFF;
}

static bool rx_block(uint8_t *buf, size_t n)
{
    uint32_t t0 = sys_ms();
    uint8_t t;
    while ((t = xfer(0xFF)) == 0xFF)
        if (sys_ms() - t0 > 200)
            return false;
    if (t != 0xFE)
        return false;
    memset(buf, 0xFF, n);
    spi_write_read_blocking(SPI, buf, buf, n);
    xfer(0xFF);                                  /* CRC (not checked in SPI mode) */
    xfer(0xFF);
    return true;
}

static bool tx_block(const uint8_t *buf, uint8_t token)
{
    if (!wait_ready(500))
        return false;
    xfer(token);
    if (token == 0xFD)                           /* stop transmission */
        return true;
    spi_write_blocking(SPI, buf, 512);
    xfer(0xFF);
    xfer(0xFF);
    return (xfer(0xFF) & 0x1F) == 0x05;          /* data accepted */
}

static bool sd_present(void) { return !gpio_get(UI_PIN_SD_DET); }

static int sd_init(void)
{
    static bool pins;
    if (!pins) {
        pins = true;
        spi_init(SPI, 400000);
        gpio_set_function(UI_PIN_SD_SCK, GPIO_FUNC_SPI);
        gpio_set_function(UI_PIN_SD_MOSI, GPIO_FUNC_SPI);
        gpio_set_function(UI_PIN_SD_MISO, GPIO_FUNC_SPI);
        gpio_pull_up(UI_PIN_SD_MISO);
        gpio_init(UI_PIN_SD_CS);
        gpio_set_dir(UI_PIN_SD_CS, GPIO_OUT);
        gpio_init(UI_PIN_SD_DET);
        gpio_pull_up(UI_PIN_SD_DET);
    }
    ready = false;
    if (!sd_present())
        return -1;
    spi_set_baudrate(SPI, 400000);
    cs(false);
    for (int i = 0; i < 10; i++)                 /* 80 clocks with CS high */
        xfer(0xFF);
    if (cmd(0, 0) != 1) {
        deselect();
        return -1;
    }
    uint8_t ocr[4];
    bool v2 = false;
    if (cmd(8, 0x1AA) == 1) {
        for (int i = 0; i < 4; i++)
            ocr[i] = xfer(0xFF);
        if (ocr[2] != 0x01 || ocr[3] != 0xAA) {
            deselect();
            return -1;
        }
        v2 = true;
    }
    uint32_t t0 = sys_ms();
    while (cmd(0x80 | 41, v2 ? 0x40000000 : 0) != 0)
        if (sys_ms() - t0 > 1500) {
            deselect();
            return -1;
        }
    block_addr = false;
    if (v2 && cmd(58, 0) == 0) {
        for (int i = 0; i < 4; i++)
            ocr[i] = xfer(0xFF);
        block_addr = (ocr[0] & 0x40) != 0;
    }
    if (!block_addr)
        cmd(16, 512);
    /* capacity from the CSD */
    uint8_t csd[16];
    if (cmd(9, 0) != 0 || !rx_block(csd, 16)) {
        deselect();
        return -1;
    }
    if (csd[0] >> 6 == 1) {                      /* CSD v2 */
        uint32_t c_size = (uint32_t)(csd[7] & 0x3F) << 16 | (uint32_t)csd[8] << 8 | csd[9];
        sectors = (c_size + 1) * 1024;
    } else {
        uint32_t c_size = (uint32_t)(csd[6] & 3) << 10 | (uint32_t)csd[7] << 2 | csd[8] >> 6;
        uint32_t mult = (uint32_t)(csd[9] & 3) << 1 | csd[10] >> 7;
        uint32_t bl = csd[5] & 15;
        sectors = (c_size + 1) << (mult + 2 + bl - 9);
    }
    deselect();
    spi_set_baudrate(SPI, 25000000);
    ready = true;
    sys_log("sd: %lu MB%s", (unsigned long)(sectors / 2048), block_addr ? " (SDHC/SDXC)" : "");
    return 0;
}

static int sd_read(uint8_t *buf, uint32_t lba, uint32_t count)
{
    if (!ready || !sd_present())
        return -1;
    uint32_t a = block_addr ? lba : lba * 512;
    bool ok;
    if (count == 1)
        ok = cmd(17, a) == 0 && rx_block(buf, 512);
    else {
        ok = cmd(18, a) == 0;
        for (uint32_t i = 0; ok && i < count; i++)
            ok = rx_block(buf + 512 * i, 512);
        cmd(12, 0);
    }
    deselect();
    return ok ? 0 : -1;
}

static int sd_write(const uint8_t *buf, uint32_t lba, uint32_t count)
{
    if (!ready || !sd_present())
        return -1;
    uint32_t a = block_addr ? lba : lba * 512;
    bool ok;
    if (count == 1)
        ok = cmd(24, a) == 0 && tx_block(buf, 0xFE);
    else {
        cmd(0x80 | 23, count);                   /* pre-erase (a hint) */
        ok = cmd(25, a) == 0;
        for (uint32_t i = 0; ok && i < count; i++)
            ok = tx_block(buf + 512 * i, 0xFC);
        tx_block(NULL, 0xFD);
    }
    ok = wait_ready(500) && ok;
    deselect();
    return ok ? 0 : -1;
}

static int sd_sync(void)
{
    if (!ready)
        return -1;
    bool ok = select_card();
    deselect();
    return ok ? 0 : -1;
}

static uint32_t sd_sectors(void) { return sectors; }

const blockdev_t sd_dev = {"SD card", sd_present, sd_init, sd_read, sd_write, sd_sync, sd_sectors};
