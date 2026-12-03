/* eMMC (JESD84-B51) on the UI MCU: 64 GB, 4-bit bus at ~21 MHz (legacy timing), block device for FatFs.
 * CLK GPIO30, CMD 31, DAT0-3 32-35, RST_n 36 (pins.h). Commands are bit-banged (they are short);
 * data blocks go through PIO + DMA with a 4-line parallel CRC16 in software. */
#include <string.h>

#include "blockdev.h"
#include "comp/sys.h"
#include "emmc.pio.h"
#include "hardware/clocks.h"
#include "hardware/dma.h"
#include "hardware/gpio.h"
#include "hardware/pio.h"
#include "pico/stdlib.h"
#include "pins.h"

#define CLK UI_PIN_EMMC_CLK
#define CMD UI_PIN_EMMC_CMD
#define DAT0 UI_PIN_EMMC_DAT0
#define RST UI_PIN_EMMC_RST

static PIO pio = pio1;
static uint sm_rd, sm_wr, off_rd, off_wr;
static int dma_ch = -1;
static uint32_t rca = 1, sectors;
static bool ready;
static uint half_period_us = 2;              /* bit-banged clock: 400 kHz while identifying */

/* ---------- bit-banged command line ---------- */

static inline void half_wait(void)
{
    if (half_period_us)
        busy_wait_us_32(half_period_us);
    else
        __asm volatile("nop\n\tnop\n\tnop\n\tnop");     /* >= 25 ns: the card needs 10 ns high / low */
}

static inline void clk_pulse(void)
{
    gpio_put(CLK, 1);
    half_wait();
    gpio_put(CLK, 0);
    half_wait();
}

/* one clock, sampling a line while CLK is high: the card changes its outputs after falling edges */
static inline int clk_sample(uint pin)
{
    gpio_put(CLK, 1);
    half_wait();
    int v = gpio_get(pin);
    gpio_put(CLK, 0);
    half_wait();
    return v;
}

static void clk_to_sio(void)
{
    gpio_put(CLK, 0);
    gpio_set_dir(CLK, GPIO_OUT);
    gpio_set_function(CLK, GPIO_FUNC_SIO);
}

static void clk_to_pio(void) { gpio_set_function(CLK, pio == pio0 ? GPIO_FUNC_PIO0 : pio == pio1 ? GPIO_FUNC_PIO1 : GPIO_FUNC_PIO2); }

static uint8_t crc7(const uint8_t *p, int n)
{
    uint8_t crc = 0;
    for (int i = 0; i < n; i++)
        for (int b = 7; b >= 0; b--) {
            uint8_t bit = (uint8_t)(((p[i] >> b) & 1) ^ ((crc >> 6) & 1));
            crc = (uint8_t)((crc << 1) & 0x7F);
            if (bit)
                crc ^= 0x09;
        }
    return crc;
}

enum { R_NONE, R1, R1B, R2, R3 };

static bool wait_busy(uint32_t timeout_ms)
{
    gpio_set_function(DAT0, GPIO_FUNC_SIO);
    gpio_set_dir(DAT0, GPIO_IN);
    uint32_t t0 = sys_ms();
    while (!clk_sample(DAT0))
        if (sys_ms() - t0 > timeout_ms)
            return false;
    return true;
}

/* sends a command; resp gets 4 words (R2) or 1 word (others). Returns false on timeout or CRC error. */
static bool command(uint8_t idx, uint32_t arg, int type, uint32_t *resp)
{
    uint8_t f[6] = {(uint8_t)(0x40 | idx), (uint8_t)(arg >> 24), (uint8_t)(arg >> 16), (uint8_t)(arg >> 8), (uint8_t)arg, 0};
    f[5] = (uint8_t)(crc7(f, 5) << 1 | 1);
    clk_to_sio();
    gpio_set_dir(CMD, GPIO_OUT);
    for (int i = 0; i < 6; i++)
        for (int b = 7; b >= 0; b--) {
            gpio_put(CMD, (f[i] >> b) & 1);
            clk_pulse();
        }
    gpio_set_dir(CMD, GPIO_IN);
    if (type == R_NONE) {
        for (int i = 0; i < 8; i++)
            clk_pulse();
        return true;
    }
    /* response: start bit within 64 clocks */
    int n;
    for (n = 0; n < 80 && clk_sample(CMD); n++)
        ;
    if (n == 80)
        return false;
    int bits = type == R2 ? 136 : 48;
    uint8_t r[17] = {0};
    for (int i = 1; i < bits; i++)               /* bit 0 was the start bit */
        if (clk_sample(CMD))
            r[i / 8] |= (uint8_t)(0x80 >> (i % 8));
    /* Nrc: clocks before the next command, except before read data, whose start bit may come at once */
    if (idx != 8 && idx != 17 && idx != 18)
        for (int i = 0; i < 8; i++)
            clk_pulse();
    if (type == R2) {
        for (int i = 0; i < 4; i++)
            resp[i] = (uint32_t)r[1 + 4 * i] << 24 | (uint32_t)r[2 + 4 * i] << 16 | (uint32_t)r[3 + 4 * i] << 8 | r[4 + 4 * i];
        return true;
    }
    *resp = (uint32_t)r[1] << 24 | (uint32_t)r[2] << 16 | (uint32_t)r[3] << 8 | r[4];
    if (type != R3 && (crc7(r, 5) << 1 | 1) != r[5])
        return false;
    if (type == R1 || type == R1B) {
        if (*resp & 0xFDF98080u)                 /* error bits of the card status (JESD84 6.13) */
            return false;
    }
    if (type == R1B)
        return wait_busy(2000);
    return true;
}

/* ---------- data blocks ---------- */

/* the four DAT lines' CRC16s at once: line l's bit j sits at bit 4j + l, and the 16 CRC nibbles sent
 * after the data are this register's nibbles, most significant first */
static uint64_t crc16_4bit(const uint8_t *buf, int n)
{
    uint64_t crc = 0;
    for (int i = 0; i < n; i++) {
        for (int h = 4; h >= 0; h -= 4) {
            uint64_t fb = ((crc >> 60) ^ (uint64_t)((buf[i] >> h) & 15)) & 15;
            crc = (crc << 4) ^ fb ^ (fb << 20) ^ (fb << 48);
        }
    }
    return crc;
}

static bool start_bit(uint32_t timeout_ms)
{
    clk_to_sio();
    gpio_set_function(DAT0, GPIO_FUNC_SIO);
    gpio_set_dir(DAT0, GPIO_IN);
    uint32_t t0 = sys_ms();
    while (clk_sample(DAT0))                     /* the clock that samples 0 is the start bit's */
        if (sys_ms() - t0 > timeout_ms)
            return false;
    return true;
}

static void dat_to_pio(bool out)
{
    for (int i = 0; i < 4; i++)
        pio_gpio_init(pio, DAT0 + i);
    pio_sm_set_consecutive_pindirs(pio, sm_wr, DAT0, 4, out);
}

static bool read_block(uint8_t *buf)
{
    static uint32_t words[130];                  /* 1024 data nibbles + 16 CRC nibbles */
    if (!start_bit(250))
        return false;
    dat_to_pio(false);
    pio_sm_set_enabled(pio, sm_rd, true);
    clk_to_pio();
    dma_channel_config c = dma_channel_get_default_config((uint)dma_ch);
    channel_config_set_transfer_data_size(&c, DMA_SIZE_32);
    channel_config_set_read_increment(&c, false);
    channel_config_set_write_increment(&c, true);
    channel_config_set_dreq(&c, pio_get_dreq(pio, sm_rd, false));
    channel_config_set_bswap(&c, true);          /* first nibble in the top bits: bytes in order */
    dma_channel_configure((uint)dma_ch, &c, words, &pio->rxf[sm_rd], 130, true);
    pio_sm_put_blocking(pio, sm_rd, 1040 - 1);
    uint32_t t0 = sys_ms();
    while (dma_channel_is_busy((uint)dma_ch))
        if (sys_ms() - t0 > 100) {
            dma_channel_abort((uint)dma_ch);
            clk_to_sio();
            pio_sm_set_enabled(pio, sm_rd, false);
            pio_sm_clear_fifos(pio, sm_rd);
            pio_sm_restart(pio, sm_rd);
            pio_sm_exec(pio, sm_rd, pio_encode_jmp(off_rd));
            return false;
        }
    clk_to_sio();
    pio_sm_set_enabled(pio, sm_rd, false);
    clk_pulse();                                 /* end bit */
    memcpy(buf, words, 512);
    const uint8_t *crc = (const uint8_t *)&words[128];
    uint64_t got = 0;
    for (int i = 0; i < 8; i++)
        got = got << 8 | crc[i];
    return got == crc16_4bit(buf, 512);
}

static bool write_block(const uint8_t *buf)
{
    /* 7 idle nibbles (F), the start nibble (0), 1024 data nibbles, 16 CRC nibbles = 1048 nibbles =
     * 131 words; the end bit is clocked by hand afterwards */
    static uint8_t stream[524];
    memset(stream, 0xFF, 3);
    stream[3] = 0xF0;
    memcpy(stream + 4, buf, 512);
    uint64_t crc = crc16_4bit(buf, 512);
    for (int i = 0; i < 8; i++)
        stream[516 + i] = (uint8_t)(crc >> (56 - 8 * i));
    clk_to_sio();
    for (int i = 0; i < 2; i++)                  /* Nwr */
        clk_pulse();
    dat_to_pio(true);
    pio_sm_set_enabled(pio, sm_wr, true);
    clk_to_pio();
    dma_channel_config c = dma_channel_get_default_config((uint)dma_ch);
    channel_config_set_transfer_data_size(&c, DMA_SIZE_32);
    channel_config_set_read_increment(&c, true);
    channel_config_set_write_increment(&c, false);
    channel_config_set_dreq(&c, pio_get_dreq(pio, sm_wr, true));
    channel_config_set_bswap(&c, true);
    pio_sm_put_blocking(pio, sm_wr, 1048 - 1);
    dma_channel_configure((uint)dma_ch, &c, &pio->txf[sm_wr], stream, 131, true);
    uint32_t t0 = sys_ms();
    bool ok = true;
    while (dma_channel_is_busy((uint)dma_ch) || !pio_sm_is_tx_fifo_empty(pio, sm_wr) ||
           pio->sm[sm_wr].addr != off_wr) {      /* back at "pull" waiting for the next count */
        if (sys_ms() - t0 > 100) {
            dma_channel_abort((uint)dma_ch);
            ok = false;
            break;
        }
    }
    clk_to_sio();
    pio_sm_set_enabled(pio, sm_wr, false);
    if (!ok) {
        pio_sm_clear_fifos(pio, sm_wr);
        pio_sm_restart(pio, sm_wr);
        pio_sm_exec(pio, sm_wr, pio_encode_jmp(off_wr));
        return false;
    }
    /* end bit: DAT high for one clock, then release the lines */
    for (int i = 0; i < 4; i++) {
        gpio_set_function(DAT0 + i, GPIO_FUNC_SIO);
        gpio_put(DAT0 + i, 1);
        gpio_set_dir(DAT0 + i, GPIO_OUT);
    }
    clk_pulse();
    for (int i = 0; i < 4; i++)
        gpio_set_dir(DAT0 + i, GPIO_IN);
    /* CRC status token on DAT0: start 0, status 010 = accepted, end 1; then busy (low) */
    int n;
    for (n = 0; n < 16 && clk_sample(DAT0); n++)
        ;
    if (n == 16)
        return false;
    int status = 0;
    for (int i = 0; i < 3; i++)
        status = status << 1 | clk_sample(DAT0);
    clk_pulse();                                 /* end bit */
    if (status != 2)
        return false;
    return wait_busy(1000);
}

/* ---------- block device ---------- */

static int emmc_read(uint8_t *buf, uint32_t lba, uint32_t count)
{
    if (!ready)
        return -1;
    uint32_t r;
    for (int attempt = 0; attempt < 3; attempt++) {
        if (!command(23, count, R1, &r) || !command(18, lba, R1, &r))
            continue;
        uint32_t i;
        for (i = 0; i < count; i++)
            if (!read_block(buf + 512 * i))
                break;
        if (i == count)
            return 0;
        command(12, 0, R1B, &r);                 /* stop after an error, then try again */
    }
    sys_log("emmc: read %lu+%lu failed", (unsigned long)lba, (unsigned long)count);
    return -1;
}

static int emmc_write(const uint8_t *buf, uint32_t lba, uint32_t count)
{
    if (!ready)
        return -1;
    uint32_t r;
    for (int attempt = 0; attempt < 3; attempt++) {
        if (!command(23, count, R1, &r) || !command(25, lba, R1, &r))
            continue;
        uint32_t i;
        for (i = 0; i < count; i++)
            if (!write_block(buf + 512 * i))
                break;
        if (i == count && command(13, rca << 16, R1, &r))
            return 0;
        command(12, 0, R1B, &r);
    }
    sys_log("emmc: write %lu+%lu failed", (unsigned long)lba, (unsigned long)count);
    return -1;
}

static int emmc_init(void)
{
    if (ready)
        return 0;
    if (dma_ch < 0) {
        dma_ch = dma_claim_unused_channel(true);
        pio_set_gpio_base(pio, 16);
        off_rd = pio_add_program(pio, &emmc_read_program);
        off_wr = pio_add_program(pio, &emmc_write_program);
        sm_rd = pio_claim_unused_sm(pio, true);
        sm_wr = pio_claim_unused_sm(pio, true);
        float div = (float)clock_get_hz(clk_sys) / (2 * 21000000.0f);  /* 2 cycles per bit: ~21 MHz */
        if (div < 1)
            div = 1;
        pio_sm_config c = emmc_read_program_get_default_config(off_rd);
        sm_config_set_sideset_pins(&c, CLK);
        sm_config_set_in_pins(&c, DAT0);
        sm_config_set_in_shift(&c, false, true, 32);
        sm_config_set_clkdiv(&c, div * 2 / 3);   /* the read loop takes 3 cycles a bit */
        pio_sm_init(pio, sm_rd, off_rd, &c);
        c = emmc_write_program_get_default_config(off_wr);
        sm_config_set_sideset_pins(&c, CLK);
        sm_config_set_out_pins(&c, DAT0, 4);
        sm_config_set_out_shift(&c, false, true, 32);
        sm_config_set_clkdiv(&c, div);
        pio_sm_init(pio, sm_wr, off_wr, &c);
        pio_sm_set_consecutive_pindirs(pio, sm_rd, CLK, 1, true);
        /* each state machine runs only during its own transfers, so only one ever drives CLK */
    }
    gpio_init(CLK);
    gpio_init(CMD);
    gpio_pull_up(CMD);
    for (int i = 0; i < 4; i++) {
        gpio_init(DAT0 + i);
        gpio_pull_up(DAT0 + i);
    }
    gpio_init(RST);
    gpio_set_dir(RST, GPIO_OUT);
    gpio_put(RST, 0);                            /* hardware reset (if enabled in EXT_CSD), then run */
    busy_wait_us_32(10);
    gpio_put(RST, 1);
    sleep_ms(2);
    clk_to_sio();
    half_period_us = 2;
    gpio_set_dir(CMD, GPIO_OUT);
    gpio_put(CMD, 1);
    for (int i = 0; i < 80; i++)                 /* at least 74 clocks */
        clk_pulse();
    uint32_t r, cid[4], ocr = 0;
    command(0, 0, R_NONE, &r);
    uint32_t t0 = sys_ms();
    do {                                         /* sector addressing, 2.7-3.6 V */
        if (!command(1, 0x40FF8080, R3, &ocr))
            ocr = 0;
        if (sys_ms() - t0 > 1500) {
            sys_log("emmc: no answer to CMD1");
            return -1;
        }
    } while (!(ocr & 0x80000000u));
    if (!command(2, 0, R2, cid) || !command(3, rca << 16, R1, &r) || !command(7, rca << 16, R1B, &r)) {
        sys_log("emmc: identification failed");
        return -1;
    }
    half_period_us = 0;                          /* bit-banged commands at full GPIO speed from here */
    if (!command(6, 0x03B70100, R1B, &r)) {      /* EXT_CSD[183] BUS_WIDTH = 1: 4-bit */
        sys_log("emmc: bus width switch failed");
        return -1;
    }
    uint8_t ext[512];
    if (!command(8, 0, R1, &r) || !read_block(ext)) {
        sys_log("emmc: EXT_CSD read failed");
        return -1;
    }
    sectors = (uint32_t)ext[212] | (uint32_t)ext[213] << 8 | (uint32_t)ext[214] << 16 | (uint32_t)ext[215] << 24;
    ready = sectors > 0;
    sys_log("emmc: %lu MB, CID %08lx", (unsigned long)(sectors / 2048), (unsigned long)cid[0]);
    return ready ? 0 : -1;
}

static bool emmc_present(void) { return true; }
static int emmc_sync(void) { return 0; }
static uint32_t emmc_sectors(void) { return sectors; }

const blockdev_t emmc_dev = {"eMMC", emmc_present, emmc_init, emmc_read, emmc_write, emmc_sync, emmc_sectors};
