/* Keyboard matrix: 6 rows (GPIO0-5, driven low one at a time) x 14 columns (GPIO6-19, pull-ups; the
 * diodes' anodes are on the column side, so a pressed key pulls its column low while its row is low).
 * Scanned every 1 ms from a timer interrupt; a key changes state after 2 agreeing scans of its row (debounce), and
 * each change goes to the UI MCU as MSG_KEY (row, col, down). */
#include <string.h>

#include "hardware/gpio.h"
#include "hardware/sync.h"
#include "net_fw.h"
#include "pico/stdlib.h"
#include "pins.h"

#define ROWS 6
#define COLS 14
#define DEBOUNCE 2                              /* equal scans of a row, 6 ms apart */

static uint16_t state[ROWS];                    /* debounced: bit c = pressed */
static uint8_t count[ROWS][COLS];
static volatile uint32_t events[64];            /* row << 16 | col << 8 | down */
static volatile unsigned ev_head, ev_tail;
static repeating_timer_t timer;
static int row;

static void push(int r, int c, bool down)
{
    unsigned next = (ev_head + 1) % 64;
    if (next != ev_tail) {
        events[ev_head] = (uint32_t)r << 16 | (uint32_t)c << 8 | down;
        ev_head = next;
    }
}

static bool __not_in_flash_func(scan)(repeating_timer_t *t)
{
    (void)t;
    /* one row per tick: settle time between driving the row and reading the columns is a whole tick */
    uint32_t cols = ~(gpio_get_all() >> NET_PIN_COL_FIRST) & ((1u << COLS) - 1);
    for (int c = 0; c < COLS; c++) {
        bool down = (cols >> c) & 1;
        bool was = (state[row] >> c) & 1;
        if (down == was) {
            count[row][c] = 0;
            continue;
        }
        if (++count[row][c] >= DEBOUNCE) {
            count[row][c] = 0;
            state[row] ^= (uint16_t)(1u << c);
            push(row, c, down);
        }
    }
    gpio_set_dir(NET_PIN_ROW_FIRST + (uint)row, GPIO_IN);     /* release: pulled up, no contention */
    row = (row + 1) % ROWS;
    gpio_set_dir(NET_PIN_ROW_FIRST + (uint)row, GPIO_OUT);    /* drive low (output value is 0) */
    if (ev_head != ev_tail)
        __sev();
    return true;
}

void keyscan_init(void)
{
    for (int r = 0; r < ROWS; r++) {
        gpio_init(NET_PIN_ROW_FIRST + (uint)r);
        gpio_put(NET_PIN_ROW_FIRST + (uint)r, 0);
        gpio_set_dir(NET_PIN_ROW_FIRST + (uint)r, GPIO_IN);
        gpio_pull_up(NET_PIN_ROW_FIRST + (uint)r);
    }
    for (int c = 0; c < COLS; c++) {
        gpio_init(NET_PIN_COL_FIRST + (uint)c);
        gpio_set_dir(NET_PIN_COL_FIRST + (uint)c, GPIO_IN);
        gpio_pull_up(NET_PIN_COL_FIRST + (uint)c);
    }
    row = 0;
    gpio_set_dir(NET_PIN_ROW_FIRST, GPIO_OUT);
    /* 6 rows at 1 ms each: a full scan every 6 ms, a press is reported within ~12 ms */
    add_repeating_timer_us(-1000, scan, NULL, &timer);
}

void keyscan_rescan(void)
{
    for (int r = 0; r < ROWS; r++)
        for (int c = 0; c < COLS; c++)
            if ((state[r] >> c) & 1) {
                uint8_t b[3] = {(uint8_t)r, (uint8_t)c, 1};
                link_send(MSG_KEY, b, 3);
            }
}

void keyscan_poll(void)
{
    while (ev_tail != ev_head) {
        uint32_t e = events[ev_tail];
        ev_tail = (ev_tail + 1) % 64;
        uint8_t b[3] = {(uint8_t)(e >> 16), (uint8_t)(e >> 8), (uint8_t)(e & 1)};
        link_send(MSG_KEY, b, 3);
    }
}
