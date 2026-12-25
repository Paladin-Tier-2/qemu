/* SPDX-License-Identifier: GPL-2.0-or-later
 * Experimental gesture-only USB Precision Touchpad for QEMU 11.1.
 * HID layout is generated from the live-validated VQT usbredir prototype.
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/usb/usb.h"
#include "chardev/char-fe.h"
#include "migration/vmstate.h"
#include "desc.h"
#include "ptp-protocol.h"
#include "ptp-descriptor.h"

#define TYPE_USB_PTP "usb-ptp"
OBJECT_DECLARE_SIMPLE_TYPE(USBPtpState, USB_PTP)

#define PTP_QUEUE 64
#define HID_GET_REPORT 0xa101
#define HID_GET_IDLE 0xa102
#define HID_SET_REPORT 0x2109
#define HID_SET_IDLE 0x210a

static const USBDescStrings ptp_strings = {
    [1] = "VQT experimental",
    [2] = "VQT Native USB Precision Touchpad",
    [3] = "VQT-PTP",
};

static const uint8_t hid_desc[] = {
    9, 0x21, 0x11, 0x01, 0, 1, 0x22,
    sizeof(ptp_descriptor_template) & 255,
    sizeof(ptp_descriptor_template) >> 8,
};

struct USBPtpState {
    USBDevice dev;
    CharFrontend chr;
    USBEndpoint *intr;
    QEMUTimer *wake;
    QEMUTimer *watchdog;

    uint32_t width_mm, height_mm, resolution, poll_ms, watchdog_ms;
    uint16_t max_x, max_y;
    uint8_t descriptor[sizeof(ptp_descriptor_template)];
    USBDescEndpoint ep;
    USBDescOther other;
    USBDescIface iface;
    USBDescConfig config;
    USBDescDevice device_desc;
    USBDesc desc;

    uint8_t mode, surface, buttons, latency, idle;
    uint8_t rx[PTP_WIRE_SIZE];
    unsigned rx_len;
    uint8_t queue[PTP_QUEUE][PTP_REPORT_SIZE];
    unsigned head, count;
    uint8_t last_report[PTP_REPORT_SIZE];
    bool draining_cancel;
    int64_t next_report_ns;
    uint64_t last_scan_tick;
};

static bool ptp_ready(const USBPtpState *s)
{
    return s->mode == 3 && s->surface && s->dev.attached;
}

static void ptp_wake(void *opaque)
{
    USBPtpState *s = opaque;
    if (s->count && s->dev.attached) {
        usb_wakeup(s->intr, 0);
    }
}

/* Preserve the prototype's paced reports, including down/up transitions. */
static void ptp_schedule(USBPtpState *s)
{
    if (!s->count || !ptp_ready(s)) {
        timer_del(s->wake);
    } else {
        /* Defer the controller wakeup until after the queue update.
         * usb_wakeup may synchronously enter the USB controller. */
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        timer_mod_ns(s->wake, MAX(now, s->next_report_ns));
    }
}

static void ptp_enqueue(USBPtpState *s, const uint8_t *report)
{
    assert(s->count < PTP_QUEUE);
    memcpy(s->queue[(s->head + s->count) % PTP_QUEUE], report,
           PTP_REPORT_SIZE);
    ++s->count;
    ptp_schedule(s);
}

static void ptp_clear(USBPtpState *s)
{
    s->count = s->head = 0;
    s->draining_cancel = false;
    timer_del(s->wake);
    timer_del(s->watchdog);
    memset(s->last_report, 0, sizeof(s->last_report));
    s->last_report[0] = 1;
    s->next_report_ns = 0;
}

/* A disconnected viewer must not leave the guest holding virtual fingers. */
static void ptp_cancel(USBPtpState *s)
{
    uint8_t cancel_down[PTP_REPORT_SIZE], cancel_up[PTP_REPORT_SIZE];
    bool active = ptp_cancel_report(s->last_report, cancel_down, true);
    ptp_cancel_report(s->last_report, cancel_up, false);
    s->head = s->count = 0;
    s->draining_cancel = false;
    timer_del(s->wake);
    timer_del(s->watchdog);
    if (active && ptp_ready(s)) {
        s->draining_cancel = true;
        ptp_enqueue(s, cancel_down);
        ptp_enqueue(s, cancel_up);
    } else {
        ptp_clear(s);
    }
}

static void ptp_watchdog(void *opaque)
{
    USBPtpState *s = opaque;
    if (!s->count && !ptp_has_contacts(s->last_report)) {
        return;
    }
    qemu_log_mask(LOG_GUEST_ERROR, "usb-ptp: transport watchdog expired\n");
    ptp_cancel(s);
    qemu_chr_fe_disconnect(&s->chr);
}

static void ptp_reset(USBDevice *dev)
{
    USBPtpState *s = USB_PTP(dev);
    ptp_clear(s);
    s->mode = s->latency = s->idle = 0;
    s->surface = s->buttons = 1;
    s->last_scan_tick = 0;
    /* Do not discard a partially received stream frame on guest USB reset. */
    qemu_chr_fe_accept_input(&s->chr);
}

static void ptp_reply(USBPacket *p, uint8_t *data, int length,
                      const uint8_t *reply, size_t size)
{
    size_t n = MIN((size_t)MAX(length, 0), size);
    memcpy(data, reply, n);
    p->actual_length = n;
}

static void ptp_control(USBDevice *dev, USBPacket *p, int request,
                        int value, int index, int length, uint8_t *data)
{
    USBPtpState *s = USB_PTP(dev);
    uint8_t reply[257] = {0};
    unsigned id = value & 255;
    unsigned type = (value >> 8) & 255;
    int ret = usb_desc_handle_control(dev, p, request, value, index,
                                      length, data);
    if (ret >= 0) {
        if (request == (DeviceOutRequest | USB_REQ_SET_CONFIGURATION)) {
            ptp_reset(dev);
        }
        return;
    }
    if (index != 0) {
        goto stall;
    }

    switch (request) {
    case InterfaceRequest | USB_REQ_GET_DESCRIPTOR:
        if (type == 0x22) {
            ptp_reply(p, data, length, s->descriptor, sizeof(s->descriptor));
            return;
        }
        if (type == 0x21) {
            ptp_reply(p, data, length, hid_desc, sizeof(hid_desc));
            return;
        }
        break;
    case HID_GET_REPORT:
        reply[0] = id;
        if (type == 1 && id == 1) {
            ptp_reply(p, data, length, s->last_report, PTP_REPORT_SIZE);
            return;
        }
        if (type != 3) {
            break;
        }
        switch (id) {
        case 2: reply[1] = PTP_MAX_CONTACTS; break;
        case 3: /* Unsigned 256-byte certification status, as tested on Win10. */
            ptp_reply(p, data, length, reply, sizeof(reply));
            return;
        case 4: reply[1] = s->mode; break;
        case 5: reply[1] = s->surface | (s->buttons << 1); break;
        case 6: reply[1] = s->latency; break;
        default: goto stall;
        }
        ptp_reply(p, data, length, reply, 2);
        return;
    case HID_SET_REPORT:
        if (type != 3 || length < 1) {
            break;
        }
        {
            uint8_t val = length >= 2 ? data[1] : data[0];
            switch (id) {
            case 4:
                if ((val == 3 ? 3 : 0) != s->mode) {
                    ptp_clear(s);
                    s->mode = val == 3 ? 3 : 0;
                }
                break;
            case 5:
                if ((val & 1) != s->surface) {
                    ptp_clear(s);
                }
                s->surface = val & 1;
                s->buttons = (val >> 1) & 1;
                break;
            case 6:
                s->latency = val & 1;
                break;
            default: goto stall;
            }
        }
        qemu_chr_fe_accept_input(&s->chr);
        return;
    case HID_GET_IDLE:
        reply[0] = s->idle;
        ptp_reply(p, data, length, reply, 1);
        return;
    case HID_SET_IDLE:
        s->idle = value >> 8;
        return;
    }
stall:
    p->status = USB_RET_STALL;
}

static void ptp_data(USBDevice *dev, USBPacket *p)
{
    USBPtpState *s = USB_PTP(dev);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint8_t *report;

    if (p->pid != USB_TOKEN_IN || p->ep->nr != 1) {
        p->status = USB_RET_STALL;
        return;
    }
    if (!ptp_ready(s) || !s->count || now < s->next_report_ns) {
        p->status = USB_RET_NAK;
        ptp_schedule(s);
        return;
    }
    if (p->iov.size < PTP_REPORT_SIZE) {
        p->status = USB_RET_STALL;
        return;
    }

    report = s->queue[s->head];
    /* Stamp the actual emitted report, not unrelated host clock epochs.
     * The endpoint is paced, so batched touchdown/motion never share a tick. */
    s->last_scan_tick = MAX((uint64_t)(now / 100000),
                            s->last_scan_tick + 1);
    ptp_write16(report + 26, s->last_scan_tick & 65535);
    usb_packet_copy(p, report, PTP_REPORT_SIZE);
    memcpy(s->last_report, report, PTP_REPORT_SIZE);
    s->head = (s->head + 1) % PTP_QUEUE;
    --s->count;
    s->next_report_ns = now + (int64_t)s->poll_ms * 1000000;
    if (!s->count) {
        s->draining_cancel = false;
        if (!ptp_has_contacts(s->last_report)) {
            timer_del(s->watchdog);
        }
    }
    ptp_schedule(s);
    qemu_chr_fe_accept_input(&s->chr);
}

static int ptp_can_read(void *opaque)
{
    USBPtpState *s = opaque;
    /* Backpressure, not dropping gesture transitions. */
    return s->draining_cancel || s->count == PTP_QUEUE
           ? 0 : PTP_WIRE_SIZE - s->rx_len;
}

static void ptp_read(void *opaque, const uint8_t *data, int len)
{
    USBPtpState *s = opaque;
    uint8_t report[PTP_REPORT_SIZE];

    while (len > 0) {
        unsigned n = MIN((unsigned)len, PTP_WIRE_SIZE - s->rx_len);
        memcpy(s->rx + s->rx_len, data, n);
        s->rx_len += n;
        data += n;
        len -= n;
        if (s->rx_len != PTP_WIRE_SIZE) {
            continue;
        }
        s->rx_len = 0;
        if (!ptp_decode(s->rx, s->max_x, s->max_y, report) ||
            s->count == PTP_QUEUE || s->draining_cancel) {
            qemu_log_mask(LOG_GUEST_ERROR, "usb-ptp: invalid or excess PTP1 data\n");
            ptp_cancel(s);
            qemu_chr_fe_disconnect(&s->chr);
            return;
        }
        if (!ptp_ready(s)) {
            continue; /* Guest has not enabled the digitizer yet. */
        }
        timer_mod(s->watchdog, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
                  s->watchdog_ms);
        ptp_enqueue(s, report);
    }
}

static void ptp_event(void *opaque, QEMUChrEvent event)
{
    USBPtpState *s = opaque;
    uint8_t hello[PTP_CONFIG_SIZE];

    if (event == CHR_EVENT_OPENED) {
        s->rx_len = 0;
        ptp_config(hello, s->width_mm, s->height_mm, s->resolution);
        /* Tiny nonblocking greeting; a short write fails the connection. */
        if (qemu_chr_fe_write(&s->chr, hello, PTP_CONFIG_SIZE) != PTP_CONFIG_SIZE) {
            qemu_chr_fe_disconnect(&s->chr);
        }
    } else if (event == CHR_EVENT_CLOSED) {
        s->rx_len = 0;
        ptp_cancel(s);
    }
}

static void ptp_realize(USBDevice *dev, Error **errp)
{
    USBPtpState *s = USB_PTP(dev);

    if (!qemu_chr_fe_backend_connected(&s->chr)) {
        error_setg(errp, "usb-ptp requires a chardev");
        return;
    }
    if (!ptp_geometry_valid(s->width_mm, s->height_mm, s->resolution) ||
        s->poll_ms < 1 || s->poll_ms > 16 ||
        s->watchdog_ms < 200 || s->watchdog_ms > 5000) {
        error_setg(errp, "usb-ptp: invalid geometry, resolution, or timing");
        return;
    }
    s->max_x = s->width_mm * s->resolution;
    s->max_y = s->height_mm * s->resolution;
    ptp_make_descriptor(s->descriptor, s->width_mm * 10, s->height_mm * 10,
                        s->max_x, s->max_y);
    s->ep = (USBDescEndpoint) {
        .bEndpointAddress = USB_DIR_IN | 1,
        .bmAttributes = USB_ENDPOINT_XFER_INT,
        .wMaxPacketSize = 64,
        .bInterval = s->poll_ms,
    };
    s->other = (USBDescOther) { .data = hid_desc };
    s->iface = (USBDescIface) {
        .bNumEndpoints = 1, .bInterfaceClass = USB_CLASS_HID,
        .ndesc = 1, .descs = &s->other, .eps = &s->ep,
    };
    s->config = (USBDescConfig) {
        .bNumInterfaces = 1, .bConfigurationValue = 1,
        .bmAttributes = USB_CFG_ATT_ONE, .bMaxPower = 50,
        .nif = 1, .ifs = &s->iface,
    };
    s->device_desc = (USBDescDevice) {
        .bcdUSB = 0x0200, .bMaxPacketSize0 = 64,
        .bNumConfigurations = 1, .confs = &s->config,
    };
    s->desc = (USBDesc) {
        /* Experimental VID/PID, not an assignment for public hardware. */
        .id = { .idVendor = 0x0627, .idProduct = 0xf002,
                .bcdDevice = 0x0100, .iManufacturer = 1,
                .iProduct = 2, .iSerialNumber = 3 },
        .full = &s->device_desc, .str = ptp_strings,
    };
    dev->usb_desc = &s->desc;
    usb_desc_create_serial(dev);
    usb_desc_init(dev);
    s->intr = usb_ep_get(dev, USB_TOKEN_IN, 1);
    s->wake = timer_new_ns(QEMU_CLOCK_VIRTUAL, ptp_wake, s);
    s->watchdog = timer_new_ms(QEMU_CLOCK_VIRTUAL, ptp_watchdog, s);
    ptp_reset(dev);
    qemu_chr_fe_set_handlers(&s->chr, ptp_can_read, ptp_read,
                             ptp_event, NULL, s, NULL, true);
}

static void ptp_unrealize(USBDevice *dev)
{
    USBPtpState *s = USB_PTP(dev);
    qemu_chr_fe_set_handlers(&s->chr, NULL, NULL, NULL, NULL, NULL, NULL, false);
    timer_free(s->watchdog);
    timer_free(s->wake);
}

static const Property ptp_properties[] = {
    DEFINE_PROP_CHR("chardev", USBPtpState, chr),
    DEFINE_PROP_UINT32("width-mm", USBPtpState, width_mm, PTP_DEFAULT_WIDTH),
    DEFINE_PROP_UINT32("height-mm", USBPtpState, height_mm, PTP_DEFAULT_HEIGHT),
    DEFINE_PROP_UINT32("units-per-mm", USBPtpState, resolution, PTP_DEFAULT_RESOLUTION),
    DEFINE_PROP_UINT32("poll-interval-ms", USBPtpState, poll_ms, 1),
    DEFINE_PROP_UINT32("watchdog-ms", USBPtpState, watchdog_ms, 400),
};

static const VMStateDescription ptp_vmstate = {
    .name = TYPE_USB_PTP,
    .unmigratable = 1,
};

static void ptp_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    USBDeviceClass *uc = USB_DEVICE_CLASS(klass);

    uc->product_desc = "VQT Native USB Precision Touchpad";
    uc->realize = ptp_realize;
    uc->unrealize = ptp_unrealize;
    uc->handle_attach = usb_desc_attach;
    uc->handle_reset = ptp_reset;
    uc->handle_control = ptp_control;
    uc->handle_data = ptp_data;
    dc->vmsd = &ptp_vmstate;
    device_class_set_props(dc, ptp_properties);
    set_bit(DEVICE_CATEGORY_INPUT, dc->categories);
}

static const TypeInfo ptp_info = {
    .name = TYPE_USB_PTP,
    .parent = TYPE_USB_DEVICE,
    .instance_size = sizeof(USBPtpState),
    .class_init = ptp_class_init,
};

static void ptp_register(void)
{
    type_register_static(&ptp_info);
}

type_init(ptp_register)
