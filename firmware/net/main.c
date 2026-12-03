/* Pico-COMP NET MCU: keyboard, charger and USB-C, Wi-Fi. Everything is reported to the UI MCU over
 * the link; between events the core sleeps (the key scan timer and the UART wake it). */
#include "hardware/clocks.h"
#include "hardware/sync.h"
#include "net_fw.h"
#include "pico/stdlib.h"

int main(void)
{
    set_sys_clock_khz(48000, true);            /* plenty for the scan and the link; the radio's PIO */
                                               /* SPI divider follows clk_sys */
    link_init();
    keyscan_init();
    power_init();
    wifi_init();
    {
        uint8_t b[6] = {LINK_PROTOCOL};
        link_put32(b + 1, NET_FW_VERSION);
        link_send(MSG_HELLO, b, sizeof b);
    }
    for (;;) {
        link_poll();
        keyscan_poll();
        power_poll();
        wifi_poll();
        if (!wifi_busy())
            __wfe();                           /* the 1 ms scan timer wakes us */
    }
}
