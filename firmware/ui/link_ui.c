/* The UI end of the MCU link (UART0, GPIO28/29): received bytes go to a ring from the interrupt and
 * are decoded in the main loop; frames are sent directly (2 Mbit/s: 255 bytes take 1.3 ms). */
#include <string.h>

#include "comp/app.h"
#include "comp/keymap.h"
#include "comp/keys.h"
#include "comp/sys.h"
#include "drivers/usb.h"
#include "hardware/irq.h"
#include "hardware/sync.h"
#include "hardware/uart.h"
#include "net_link.h"
#include "pico/stdlib.h"
#include "pins.h"
#include "platform_ui.h"

#define LINK_UART uart0
#define RX_SIZE 8192

static uint8_t rx_ring[RX_SIZE];
static volatile uint32_t rx_head, rx_tail;
static volatile uint32_t rx_overruns;
static link_rx_t rx;
static uint32_t net_version;

static void __not_in_flash_func(on_uart)(void)
{
    while (uart_is_readable(LINK_UART)) {
        uint8_t c = (uint8_t)uart_get_hw(LINK_UART)->dr;
        uint32_t next = (rx_head + 1) % RX_SIZE;
        if (next == rx_tail)
            rx_overruns++;
        else {
            rx_ring[rx_head] = c;
            rx_head = next;
        }
    }
    __sev();                                    /* wake the main loop */
}

void link_init(void)
{
    uart_init(LINK_UART, LINK_BAUD);
    gpio_set_function(UI_PIN_LINK_TX, UART_FUNCSEL_NUM(LINK_UART, UI_PIN_LINK_TX));
    gpio_set_function(UI_PIN_LINK_RX, UART_FUNCSEL_NUM(LINK_UART, UI_PIN_LINK_RX));
    gpio_pull_up(UI_PIN_LINK_RX);
    uart_set_fifo_enabled(LINK_UART, true);
    irq_set_exclusive_handler(UART0_IRQ, on_uart);
    irq_set_enabled(UART0_IRQ, true);
    uart_set_irq_enables(LINK_UART, true, false);
}

void link_send_frame(const uint8_t *frame, size_t n) { uart_write_blocking(LINK_UART, frame, n); }

void link_send(uint8_t type, const void *payload, size_t len)
{
    uint8_t f[LINK_MAX_PAYLOAD + 4];
    link_send_frame(f, link_encode(f, type, payload, len));
}

uint32_t link_net_version(void) { return net_version; }

static bool net_outdated;
bool link_net_outdated(void) { return net_outdated; }

static void dispatch(uint8_t type, const uint8_t *p, size_t len)
{
    switch (type) {
    case MSG_HELLO:
        if (len >= 5) {
            net_version = link_u32(p + 1);
            net_outdated = p[0] != LINK_PROTOCOL;
            if (net_outdated) {
                sys_log("link: NET MCU speaks protocol %d, this firmware %d: update the NET firmware", p[0], LINK_PROTOCOL);
                app_status("The network chip needs its firmware update: see Settings");
            }
        }
        break;
    case MSG_KEY:
        if (len >= 3) {
            int k = keymap_event(p[0], p[1], p[2] != 0, sys_ms());
            if (k)
                ui_push_key(k);
        }
        break;
    case MSG_BATTERY:
        if (len >= sizeof(link_battery_t)) {
            link_battery_t b;
            memcpy(&b, p, sizeof b);
            ui_set_battery(&b);
        }
        break;
    case MSG_POWER_KEY: break;                  /* the UI MCU reads the power key itself (GPIO37) */
    case MSG_TIME:
        if (len >= 4)
            ui_set_time_from_net(link_u32(p));
        break;
    case MSG_USB_ROLE:
        if (len >= 1)
            usb_set_role((link_usb_role_t)p[0]);
        break;
    case MSG_LOG: {
        char s[LINK_MAX_PAYLOAD + 1];
        memcpy(s, p, len);
        s[len] = 0;
        sys_log("net: %s", s);
        break;
    }
    default:
        if (!netlink_on_frame(type, p, len))
            sys_log("link: unknown message 0x%02x", type);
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
    if (rx_overruns) {
        sys_log("link: %lu bytes lost", (unsigned long)rx_overruns);
        rx_overruns = 0;
    }
    int k = keymap_repeat(sys_ms());
    if (k)
        ui_push_key(k);
}
