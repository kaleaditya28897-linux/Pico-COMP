/* Pico-COMP UI MCU: display, storage, USB, printer and every app (firmware/core). */
#include "blockdev.h"
#include "comp/app.h"
#include "comp/keymap.h"
#include "comp/sys.h"
#include "comp/term.h"
#include "comp/version.h"
#include "dvi_text.h"
#include "hardware/clocks.h"
#include "hardware/gpio.h"
#include "net_link.h"
#include "pico/stdlib.h"
#include "pins.h"
#include "platform_ui.h"

int main(void)
{
    set_sys_clock_khz(126000, true);            /* 25.2 MHz pixel clock for 640x480@60 */

    gpio_init(UI_PIN_PANEL_EN);
    gpio_set_dir(UI_PIN_PANEL_EN, GPIO_OUT);
    gpio_put(UI_PIN_PANEL_EN, 1);
    gpio_init(UI_PIN_BUZZER);
    gpio_set_dir(UI_PIN_BUZZER, GPIO_OUT);
    gpio_put(UI_PIN_BUZZER, 0);
    gpio_init(UI_PIN_LED);
    gpio_set_dir(UI_PIN_LED, GPIO_OUT);
    gpio_put(UI_PIN_LED, 1);

    term_init(TERM_MAX_ROWS);
    term_clear(A_NORMAL);
    term_puts(2, 2, A_BRIGHT, "Pico-COMP");
    term_puts(2, 4, A_DIM, "Starting...");
    dvi_init(term_cells(), term_rows(), DVI_SCHEME_AMBER);

    power_key_init();
    link_init();
    netlink_init(link_send_frame);
    keymap_reset();
    link_send(MSG_PING, NULL, 0);
    link_send(MSG_KEY_RESCAN, NULL, 0);

    storage_init();
    comp_init();
    gpio_put(UI_PIN_LED, 0);
    for (;;)
        comp_step();
}
