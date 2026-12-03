/* USB-C port 1 (UI MCU): device or host, as the TUSB320 on the NET MCU reports (MSG_USB_ROLE).
 *  - device: a CDC serial console (the system log) and, in USB drive mode, mass storage with two
 *    units: the eMMC and the microSD card. The volumes are unmounted here while the PC owns them.
 *  - host: USB printers (class 7, bulk OUT): raw bytes, like the serial printer.
 * VID/PID 1209:0001 is the pid.codes test ID; a production ID must be requested before sale. */
#include <stdio.h>
#include <string.h>

#include "blockdev.h"
#include "comp/sys.h"
#include "pico/unique_id.h"
#include "tusb.h"
#include "usb.h"

extern const blockdev_t emmc_dev, sd_dev;

static link_usb_role_t role = USB_NONE;
static bool drive_mode;
static uint32_t last_msc_ms;
static bool ejected[2];

/* ---------- descriptors ---------- */

enum { ITF_CDC = 0, ITF_CDC_DATA, ITF_MSC, ITF_COUNT };
#define EP_CDC_NOTIF 0x81
#define EP_CDC_OUT 0x02
#define EP_CDC_IN 0x82
#define EP_MSC_OUT 0x03
#define EP_MSC_IN 0x83

static const tusb_desc_device_t dev_desc = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bDeviceClass = TUSB_CLASS_MISC,
    .bDeviceSubClass = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = 0x1209,
    .idProduct = 0x0001,
    .bcdDevice = 0x0100,
    .iManufacturer = 1,
    .iProduct = 2,
    .iSerialNumber = 3,
    .bNumConfigurations = 1,
};

#define CONFIG_LEN (TUD_CONFIG_DESC_LEN + TUD_CDC_DESC_LEN + TUD_MSC_DESC_LEN)
static const uint8_t cfg_desc[] = {
    TUD_CONFIG_DESCRIPTOR(1, ITF_COUNT, 0, CONFIG_LEN, 0, 100),
    TUD_CDC_DESCRIPTOR(ITF_CDC, 4, EP_CDC_NOTIF, 8, EP_CDC_OUT, EP_CDC_IN, 64),
    TUD_MSC_DESCRIPTOR(ITF_MSC, 5, EP_MSC_OUT, EP_MSC_IN, 64),
};

const uint8_t *tud_descriptor_device_cb(void) { return (const uint8_t *)&dev_desc; }
const uint8_t *tud_descriptor_configuration_cb(uint8_t index)
{
    (void)index;
    return cfg_desc;
}

const uint16_t *tud_descriptor_string_cb(uint8_t index, uint16_t langid)
{
    (void)langid;
    static uint16_t buf[33];
    static const char *const strs[] = {NULL, "Pico-COMP", "Pico-COMP portable", NULL, "Pico-COMP console", "Pico-COMP drive"};
    char serial[17];
    const char *s;
    if (index == 0) {
        buf[1] = 0x0409;
        buf[0] = (uint16_t)(TUSB_DESC_STRING << 8 | 4);
        return buf;
    }
    if (index == 3) {
        pico_get_unique_board_id_string(serial, sizeof serial);
        s = serial;
    } else if (index < sizeof strs / sizeof strs[0])
        s = strs[index];
    else
        return NULL;
    size_t n = strlen(s);
    if (n > 32)
        n = 32;
    for (size_t i = 0; i < n; i++)
        buf[1 + i] = (uint8_t)s[i];
    buf[0] = (uint16_t)(TUSB_DESC_STRING << 8 | (2 * n + 2));
    return buf;
}

/* ---------- mass storage ---------- */

static const blockdev_t *lun_dev(uint8_t lun) { return lun == 0 ? &emmc_dev : &sd_dev; }

uint8_t tud_msc_get_maxlun_cb(void) { return 2; }

void tud_msc_inquiry_cb(uint8_t lun, uint8_t vendor_id[8], uint8_t product_id[16], uint8_t product_rev[4])
{
    memcpy(vendor_id, "PicoCOMP", 8);
    memcpy(product_id, lun == 0 ? "Internal storage" : "microSD card    ", 16);
    memcpy(product_rev, "1.0 ", 4);
}

bool tud_msc_test_unit_ready_cb(uint8_t lun)
{
    const blockdev_t *d = lun_dev(lun);
    if (!drive_mode || ejected[lun] || !d->present()) {
        tud_msc_set_sense(lun, SCSI_SENSE_NOT_READY, 0x3A, 0x00);   /* medium not present */
        return false;
    }
    return true;
}

void tud_msc_capacity_cb(uint8_t lun, uint32_t *block_count, uint16_t *block_size)
{
    *block_count = drive_mode ? lun_dev(lun)->sectors() : 0;
    *block_size = 512;
}

bool tud_msc_start_stop_cb(uint8_t lun, uint8_t power_condition, bool start, bool load_eject)
{
    (void)power_condition;
    if (load_eject && !start)
        ejected[lun] = true;                     /* "Eject" on the PC */
    return true;
}

int32_t tud_msc_read10_cb(uint8_t lun, uint32_t lba, uint32_t offset, void *buffer, uint32_t bufsize)
{
    (void)offset;                                /* offset is 0: the EP buffer is a multiple of 512 */
    last_msc_ms = sys_ms();
    return lun_dev(lun)->read(buffer, lba, bufsize / 512) == 0 ? (int32_t)bufsize : -1;
}

int32_t tud_msc_write10_cb(uint8_t lun, uint32_t lba, uint32_t offset, uint8_t *buffer, uint32_t bufsize)
{
    (void)offset;
    last_msc_ms = sys_ms();
    return lun_dev(lun)->write(buffer, lba, bufsize / 512) == 0 ? (int32_t)bufsize : -1;
}

bool tud_msc_is_writable_cb(uint8_t lun)
{
    (void)lun;
    return true;
}

int32_t tud_msc_scsi_cb(uint8_t lun, const uint8_t scsi_cmd[16], void *buffer, uint16_t bufsize)
{
    (void)buffer;
    (void)bufsize;
    switch (scsi_cmd[0]) {
    case 0x1E:                                   /* prevent / allow medium removal */
        return 0;
    case 0x35:                                   /* synchronize cache */
        lun_dev(lun)->sync();
        return 0;
    default:
        tud_msc_set_sense(lun, SCSI_SENSE_ILLEGAL_REQUEST, 0x20, 0x00);
        return -1;
    }
}

/* ---------- printers (host role) ---------- */

static uint8_t prn_addr, prn_ep;
static uint16_t prn_mps;
static bool prn_busy;
static uint8_t prn_q[4096];
static uint16_t prn_head, prn_len;
static uint8_t prn_xfer[512];
static uint8_t cfg_buf[256];

static void prn_sent(tuh_xfer_t *x)
{
    prn_busy = false;
    if (x->result != XFER_RESULT_SUCCESS)
        sys_log("usb printer: transfer failed (%d)", (int)x->result);
}

static void prn_kick(void)
{
    if (!prn_ep || prn_busy || !prn_len)
        return;
    uint16_t n = 0;
    while (n < sizeof prn_xfer && prn_len) {
        prn_xfer[n++] = prn_q[prn_head];
        prn_head = (uint16_t)((prn_head + 1) % sizeof prn_q);
        prn_len--;
    }
    tuh_xfer_t x = {.daddr = prn_addr, .ep_addr = prn_ep, .buflen = n, .buffer = prn_xfer, .complete_cb = prn_sent};
    prn_busy = tuh_edpt_xfer(&x);
}

static void config_received(tuh_xfer_t *x)
{
    if (x->result != XFER_RESULT_SUCCESS)
        return;
    const uint8_t *p = cfg_buf, *end = cfg_buf + MIN(x->actual_len, sizeof cfg_buf);
    bool printer_itf = false;
    while (p + 2 <= end && p[0]) {
        if (p[1] == TUSB_DESC_INTERFACE)
            printer_itf = ((const tusb_desc_interface_t *)p)->bInterfaceClass == 7;
        else if (p[1] == TUSB_DESC_ENDPOINT && printer_itf && !prn_ep) {
            const tusb_desc_endpoint_t *ep = (const tusb_desc_endpoint_t *)p;
            if (ep->bmAttributes.xfer == TUSB_XFER_BULK && tu_edpt_dir(ep->bEndpointAddress) == TUSB_DIR_OUT &&
                tuh_edpt_open(x->daddr, ep)) {
                prn_addr = x->daddr;
                prn_ep = ep->bEndpointAddress;
                prn_mps = tu_edpt_packet_size(ep);
                sys_log("usb printer: ready (address %d)", prn_addr);
            }
        }
        p += p[0];
    }
}

void tuh_mount_cb(uint8_t daddr)
{
    tuh_descriptor_get_configuration(daddr, 0, cfg_buf, sizeof cfg_buf, config_received, 0);
}

void tuh_umount_cb(uint8_t daddr)
{
    if (daddr == prn_addr) {
        prn_ep = prn_addr = 0;
        prn_busy = false;
        prn_len = 0;
        sys_log("usb printer: removed");
    }
}

int usb_print(const void *data, size_t len)
{
    if (role != USB_ROLE_HOST || !prn_ep)
        return -1;
    usb_task();
    const uint8_t *d = data;
    size_t n = 0;
    while (n < len && prn_len < sizeof prn_q) {
        prn_q[(prn_head + prn_len) % sizeof prn_q] = d[n++];
        prn_len++;
    }
    prn_kick();
    return (int)n;
}

/* ---------- roles ---------- */

void usb_set_role(link_usb_role_t r)
{
    if (r == role)
        return;
    if (role == USB_ROLE_DEVICE)
        tud_deinit(0);
    else if (role == USB_ROLE_HOST) {
        tuh_deinit(0);
        prn_ep = prn_addr = 0;
        prn_len = 0;
        prn_busy = false;
    }
    role = r;
    if (r == USB_NONE)
        return;
    tusb_rhport_init_t init = {.role = r == USB_ROLE_HOST ? TUSB_ROLE_HOST : TUSB_ROLE_DEVICE, .speed = TUSB_SPEED_FULL};
    tusb_init(0, &init);
}

link_usb_role_t usb_role(void) { return role; }

void usb_task(void)
{
    if (role == USB_ROLE_DEVICE)
        tud_task();
    else if (role == USB_ROLE_HOST) {
        tuh_task();
        prn_kick();
    }
}

void usb_log(const char *s, size_t n)
{
    if (role != USB_ROLE_DEVICE || !tud_cdc_connected())
        return;
    tud_cdc_write(s, (uint32_t)n);
    tud_cdc_write_flush();
}

bool usb_drive(bool on)
{
    if (on && (role != USB_ROLE_DEVICE || !tud_mounted()))
        return false;
    drive_mode = on;
    ejected[0] = ejected[1] = false;
    return true;
}

bool usb_drive_busy(void) { return drive_mode && sys_ms() - last_msc_ms < 1500; }
bool usb_drive_ejected(void) { return drive_mode && ejected[0] && (ejected[1] || !sd_dev.present()); }
