/* The NET end of the MCU link (UART0, GPIO28/29). */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "hardware/irq.h"
#include "hardware/sync.h"
#include "hardware/uart.h"
#include "pico/bootrom.h"
#include "net_fw.h"
#include "pico/stdlib.h"
#include "pins.h"

#define LINK_UART uart0
#define RX_SIZE 16384                 /* a TLS handshake step can keep the loop busy a moment */

static uint8_t rx_ring[RX_SIZE];
static volatile uint32_t rx_head, rx_tail;
static link_rx_t rx;

static void __not_in_flash_func(on_uart)(void)
{
    while (uart_is_readable(LINK_UART)) {
        uint8_t c = (uint8_t)uart_get_hw(LINK_UART)->dr;
        uint32_t next = (rx_head + 1) % RX_SIZE;
        if (next != rx_tail) {
            rx_ring[rx_head] = c;
            rx_head = next;
        }
    }
    __sev();
}

void link_init(void)
{
    uart_init(LINK_UART, LINK_BAUD);
    gpio_set_function(NET_PIN_LINK_TX, UART_FUNCSEL_NUM(LINK_UART, NET_PIN_LINK_TX));
    gpio_set_function(NET_PIN_LINK_RX, UART_FUNCSEL_NUM(LINK_UART, NET_PIN_LINK_RX));
    gpio_pull_up(NET_PIN_LINK_RX);
    uart_set_fifo_enabled(LINK_UART, true);
    irq_set_exclusive_handler(UART0_IRQ, on_uart);
    irq_set_enabled(UART0_IRQ, true);
    uart_set_irq_enables(LINK_UART, true, false);
}

void link_send(uint8_t type, const void *payload, size_t len)
{
    uint8_t f[LINK_MAX_PAYLOAD + 4];
    uart_write_blocking(LINK_UART, f, link_encode(f, type, payload, len));
}

void link_logf(const char *fmt, ...)
{
    char s[LINK_MAX_PAYLOAD];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(s, sizeof s, fmt, ap);
    va_end(ap);
    if (n > 0)
        link_send(MSG_LOG, s, (size_t)(n < (int)sizeof s ? n : (int)sizeof s - 1));
}

static void hello(void)
{
    uint8_t b[6];
    b[0] = LINK_PROTOCOL;
    link_put32(b + 1, NET_FW_VERSION);
    b[5] = 0;
    link_send(MSG_HELLO, b, sizeof b);
}

static void dispatch(uint8_t type, const uint8_t *p, size_t len)
{
    switch (type) {
    case MSG_PING: hello(); break;
    case MSG_POWER_OFF: power_off(); break;
    case MSG_KEY_RESCAN: keyscan_rescan(); break;
    case MSG_NET_UPDATE:                         /* a firmware update through USB-C port 2 */
        rom_reset_usb_boot_extra(-1, 0, false);
        break;
    case MSG_CHARGE_LIMIT:
        if (len >= 4)
            power_set_limits(link_u16(p), link_u16(p + 2));
        break;
    default:
        if (!wifi_on_frame(type, p, len))
            link_logf("unknown message 0x%02x", type);
    }
}

void link_poll(void)
{
    while (rx_tail != rx_head) {
        uint8_t c = rx_ring[rx_tail];
        rx_tail = (rx_tail + 1) % RX_SIZE;
        if (link_rx_byte(&rx, c))
            dispatch(rx.type, rx.buf, rx.len);
    }
}
