#include "usb/ehci_usb.h"

#define USB_HID_REQ_SET_IDLE     0x0Au
#define USB_HID_REQ_SET_PROTOCOL 0x0Bu

int ehci_kbd_init(KernelAPI* kapi, uint32_t op_base, ehci_qh_t* async_qh,
                  ehci_hid_kbd_t* kbd) {
    if (!kapi || !async_qh || !kbd || op_base == 0u || kbd->ep_in == 0u) {
        return -1;
    }

    uint16_t mps = (kbd->max_pkt > 0u) ? kbd->max_pkt : 8u;
    kbd->max_pkt = mps;
    kbd->toggle  = 0u;

    for (int i = 0; i < 8; i++) {
        kbd->prev_report[i] = 0u;
    }

    /* SET_IDLE: duration=0 (sadece degisimde rapor), report_id=0 */
    usb_setup_pkt_t set_idle = {
        .bmRequestType = 0x21u,
        .bRequest      = USB_HID_REQ_SET_IDLE,
        .wValue        = 0x0000u,
        .wIndex        = (uint16_t)kbd->if_num,
        .wLength       = 0x0000u
    };
    int rc_idle = ehci_run_control_transfer(kapi, op_base, async_qh, kbd->dev_addr,
                                          64u, &set_idle, 0, 0u, 0u);

    /* SET_PROTOCOL: 0 = Boot Protocol */
    usb_setup_pkt_t set_boot = {
        .bmRequestType = 0x21u,
        .bRequest      = USB_HID_REQ_SET_PROTOCOL,
        .wValue        = 0x0000u,
        .wIndex        = (uint16_t)kbd->if_num,
        .wLength       = 0x0000u
    };
    int rc_proto = ehci_run_control_transfer(kapi, op_base, async_qh, kbd->dev_addr,
                                           64u, &set_boot, 0, 0u, 0u);

#if KBD_DEBUG_MODE == 1
    if (kapi->printk) {
        kapi->printk("[EHCI-KBD] init addr=%u if=%u ep_in=%u mps=%u idle=%d boot=%d\n",
                     (uint32_t)kbd->dev_addr, (uint32_t)kbd->if_num,
                     (uint32_t)kbd->ep_in, (uint32_t)mps, rc_idle, rc_proto);
    }
#endif

    return (rc_proto == 0) ? 0 : -1;
}

int ehci_kbd_poll_once(KernelAPI* kapi, uint32_t op_base, ehci_qh_t* async_qh,
                       ehci_hid_kbd_t* kbd, uint8_t report_out[8]) {
    if (!kapi || !async_qh || !kbd || !report_out || op_base == 0u || kbd->ep_in == 0u) {
        return -1;
    }

    uint8_t buf[8];
    for (int i = 0; i < 8; i++) {
        buf[i] = 0u;
    }

    int rc = ehci_run_bulk_transfer(kapi, op_base, async_qh, kbd->dev_addr,
                                    kbd->ep_in, kbd->max_pkt, 1u,
                                    buf, 8u, &kbd->toggle);

    for (int i = 0; i < 8; i++) {
        report_out[i] = buf[i];
    }

    if (rc == 0) {
        int all_zero_keys = 1;
        for (int i = 2; i < 8; i++) {
            if (buf[i] != 0u) {
                all_zero_keys = 0;
                break;
            }
        }

        int changed = 0;
        for (int i = 0; i < 8; i++) {
            if (buf[i] != kbd->prev_report[i]) {
                changed = 1;
                break;
            }
        }
        if (!changed) {
            if (all_zero_keys) {
                for (int i = 0; i < 8; i++) {
                    kbd->prev_report[i] = 0u;
                }
            }
            return 1;
        }

#if KBD_DEBUG_MODE == 1
        if (kapi->printk) {
            for (int idx = 2; idx < 8; idx++) {
                uint8_t usage = buf[idx];
                if (usage == 0u) continue;

                int was_pressed = 0;
                for (int p = 2; p < 8; p++) {
                    if (kbd->prev_report[p] == usage) {
                        was_pressed = 1;
                        break;
                    }
                }

                if (!was_pressed) {
                    kapi->printk("[EHCI-KBD] key_down usage=%x mod=%x\n",
                                 (uint32_t)usage, (uint32_t)buf[0]);
                }
            }
            kapi->printk("[EHCI-KBD] mod=%x rsv=%x keys=%x %x %x %x %x %x\n",
                         buf[0], buf[1], buf[2], buf[3], buf[4], buf[5], buf[6], buf[7]);
        }
#endif

        for (int i = 0; i < 8; i++) {
            kbd->prev_report[i] = buf[i];
        }
    }

    return rc;
}