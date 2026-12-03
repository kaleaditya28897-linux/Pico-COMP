/* USB drive: lets a computer on USB-C port 1 open the internal storage and the microSD card as two
 * drives (to copy files in and out, or back everything up). Files are unavailable here meanwhile:
 * the volumes are unmounted, so nothing on this side can write while the computer does. */
#include "comp/app.h"
#include "comp/keys.h"
#include "comp/sys.h"
#include "comp/term.h"
#include "comp/ui.h"

static bool active;

static void stop(void)
{
    if (active) {
        sys_usb_drive_stop();
        active = false;
    }
}

static void usbdrive_tick(void)
{
    if (!active)
        active = sys_usb_drive_start();
    else if (sys_usb_drive_state() == USBDRIVE_EJECTED) {
        stop();
        app_status("Drives ejected: files are back");
        app_back();
        return;
    }
    app_redraw();
}

static void usbdrive_draw(void)
{
    int y = term_app_top() + 3;
    ui_center(y, A_BRIGHT, "U S B   D R I V E");
    if (!active) {
        ui_center(y + 3, A_NORMAL, "Connect USB-C port 1 (the left one) to a computer.");
        ui_center(y + 5, A_DIM, "The internal storage and the microSD card will appear there as two drives.");
        app_footer("Esc Back");
        return;
    }
    usbdrive_t st = sys_usb_drive_state();
    ui_center(y + 3, A_NORMAL, "The computer can open the internal storage and the microSD card now.");
    ui_center(y + 5, st == USBDRIVE_BUSY ? A_BRIGHT : A_DIM, st == USBDRIVE_BUSY ? "Reading and writing..." : "Idle");
    ui_center(y + 8, A_DIM, "Eject both drives on the computer before you unplug the cable,");
    ui_center(y + 9, A_DIM, "or press Esc here once the computer has finished copying.");
    app_footer("Esc Finish");
}

static void finish_cb(bool yes, void *ctx)
{
    (void)ctx;
    if (yes) {
        stop();
        app_back();
    }
}

static void usbdrive_key(int key)
{
    if (key != KEY_ESC)
        return;
    if (active && sys_usb_drive_state() == USBDRIVE_BUSY)
        ui_confirm("The computer is still copying. Finish anyway?", finish_cb, NULL);
    else {
        stop();
        app_back();
    }
}

static void usbdrive_enter(const char *arg)
{
    (void)arg;
    app_save_all();
    active = sys_usb_drive_start();
}

static void usbdrive_leave(void) { stop(); }

const app_t app_usbdrive = {
    .id = "usbdrive", .title = "USB drive", .blurb = "Open the storage from a computer over USB-C",
    .enter = usbdrive_enter, .leave = usbdrive_leave, .key = usbdrive_key, .tick = usbdrive_tick,
    .draw = usbdrive_draw,
};
