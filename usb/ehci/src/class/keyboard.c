#include "usb/ehci_usb.h"

#define USB_HID_REQ_SET_IDLE     0x0Au
#define USB_HID_REQ_SET_PROTOCOL 0x0Bu
#define DEBUG_MODE               0

static char ehci_kbd_usage_to_ascii(uint8_t usage, uint8_t shift) {
    if (usage >= 0x04u && usage <= 0x1Du) {
        char base = (char)('a' + (usage - 0x04u));
        return shift ? (char)(base - 'a' + 'A') : base;
    }

    switch (usage) {
        case 0x1Eu: return shift ? '!' : '1';
        case 0x1Fu: return shift ? '@' : '2';
        case 0x20u: return shift ? '#' : '3';
        case 0x21u: return shift ? '$' : '4';
        case 0x22u: return shift ? '%' : '5';
        case 0x23u: return shift ? '^' : '6';
        case 0x24u: return shift ? '&' : '7';
        case 0x25u: return shift ? '*' : '8';
        case 0x26u: return shift ? '(' : '9';
        case 0x27u: return shift ? ')' : '0';
        case 0x28u: return '\n';
        case 0x29u: return 27;
        case 0x2Au: return '\b';
        case 0x2Bu: return '\t';
        case 0x2Cu: return ' ';
        case 0x2Du: return shift ? '_' : '-';
        case 0x2Eu: return shift ? '+' : '=';
        case 0x2Fu: return shift ? '{' : '[';
        case 0x30u: return shift ? '}' : ']';
        case 0x31u: return shift ? '|' : '\\';
        case 0x33u: return shift ? ':' : ';';
        case 0x34u: return shift ? '"' : '\'';
        case 0x35u: return shift ? '~' : '`';
        case 0x36u: return shift ? '<' : ',';
        case 0x37u: return shift ? '>' : '.';
        case 0x38u: return shift ? '?' : '/';
        default:    return 0;
    }
}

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

#if DEBUG_MODE == 1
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
        int changed = 0;
        for (int i = 0; i < 8; i++) {
            if (buf[i] != kbd->prev_report[i]) {
                changed = 1;
                break;
            }
        }
        if (!changed) {
            return 0;
        }
        if (changed) {
            uint8_t shift = (buf[0] & 0x22u) ? 1u : 0u;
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
                    char ch = ehci_kbd_usage_to_ascii(usage, shift);
#if DEBUG_MODE == 1
                    if (kapi->printk) {
                        if (ch >= 32 && ch < 127) {
                            kapi->printk("[EHCI-KBD] key_down usage=%x char='%c'\n",
                                         (uint32_t)usage, ch);
                        } else {
                            kapi->printk("[EHCI-KBD] key_down usage=%x code=%d\n",
                                         (uint32_t)usage, (int)ch);
                        }
                    }
#endif
                }
            }

            for (int i = 0; i < 8; i++) {
                kbd->prev_report[i] = buf[i];
            }
#if DEBUG_MODE == 1
            if (kapi->printk) {
                kapi->printk("[EHCI-KBD] mod=%x rsv=%x keys=%x %x %x %x %x %x\n",
                             buf[0], buf[1], buf[2], buf[3], buf[4], buf[5], buf[6], buf[7]);
            }
#endif
        }
    }

    return rc;
}