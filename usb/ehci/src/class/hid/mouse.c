#include "usb/ehci_usb.h"

#define USB_HID_REQ_SET_IDLE     0x0Au
#define USB_HID_REQ_SET_PROTOCOL 0x0Bu

static ehci_hid_mouse_t g_mouse_state;
static int g_mouse_ready = 0;

static int32_t clamp_i32(int32_t val, int32_t lo, int32_t hi) {
    if (val < lo) return lo;
    if (val > hi) return hi;
    return val;
}

static void mouse_apply_buttons(KernelAPI* kapi, ehci_hid_mouse_t* mouse, uint8_t new_btn) {
    (void)kapi;
    uint8_t prev = mouse->prev_buttons;

    mouse->btn_pressed  = (uint8_t)(new_btn & (uint8_t)(~prev));
    mouse->btn_held     = (uint8_t)(new_btn & prev);
    mouse->btn_released = (uint8_t)(prev & (uint8_t)(~new_btn));
    mouse->buttons      = new_btn;
    mouse->prev_buttons = new_btn;

#if MOUSE_DEBUG_MODE == 1
    if (kapi && kapi->printk) {
        if (mouse->btn_pressed != 0u) {
            kapi->printk("[EHCI-MOUSE] BASILDI btn=%x held=%x prev=%x cur=%x\n",
                         (uint32_t)mouse->btn_pressed, (uint32_t)mouse->btn_held,
                         (uint32_t)prev, (uint32_t)mouse->buttons);
        }
        if (mouse->btn_released != 0u && mouse->buttons == 0u) {
            kapi->printk("[EHCI-MOUSE] BIRAKILDI btn=%x held=%x prev=%x cur=%x\n",
                         (uint32_t)mouse->btn_released, (uint32_t)mouse->btn_held,
                         (uint32_t)prev, (uint32_t)mouse->buttons);
        }
    }
#endif
}

int ehci_mouse_init(KernelAPI* kapi, uint32_t op_base, ehci_qh_t* async_qh,
                    ehci_hid_mouse_t* mouse, int32_t screen_w, int32_t screen_h) {
    if (!kapi || !async_qh || !mouse || op_base == 0u || mouse->ep_in == 0u) {
        return -1;
    }

    uint16_t mps = (mouse->max_pkt > 0u) ? mouse->max_pkt : 8u;
    int32_t sw = (screen_w > 0) ? screen_w : 1920;
    int32_t sh = (screen_h > 0) ? screen_h : 1080;

    mouse->max_pkt       = mps;
    mouse->toggle        = 0u;
    mouse->max_x         = sw - 1;
    mouse->max_y         = sh - 1;
    mouse->x             = sw / 2;
    mouse->y             = sh / 2;
    mouse->last_dx       = 0;
    mouse->last_dy       = 0;
    mouse->buttons       = 0u;
    mouse->prev_buttons  = 0u;
    mouse->btn_pressed   = 0u;
    mouse->btn_held      = 0u;
    mouse->btn_released  = 0u;
    mouse->idle_poll_cnt = 0u;

    for (int i = 0; i < 4; i++) {
        mouse->prev_report[i] = 0u;
    }

    usb_setup_pkt_t set_idle = {
        .bmRequestType = 0x21u,
        .bRequest      = USB_HID_REQ_SET_IDLE,
        .wValue        = 0x0000u,
        .wIndex        = (uint16_t)mouse->if_num,
        .wLength       = 0x0000u
    };
    (void)ehci_run_control_transfer(kapi, op_base, async_qh, 0u, mouse->dev_addr,
                                    64u, &set_idle, 0, 0u, 0u);

    usb_setup_pkt_t set_boot = {
        .bmRequestType = 0x21u,
        .bRequest      = USB_HID_REQ_SET_PROTOCOL,
        .wValue        = 0x0000u,
        .wIndex        = (uint16_t)mouse->if_num,
        .wLength       = 0x0000u
    };
    int rc_proto = ehci_run_control_transfer(kapi, op_base, async_qh, 0u, mouse->dev_addr,
                                           64u, &set_boot, 0, 0u, 0u);
    if (rc_proto != 0 && kapi->printk) {
        kapi->printk("[EHCI-MOUSE] SET_PROTOCOL rc=%d (devam ediliyor)\n", rc_proto);
    }

    g_mouse_state = *mouse;
    g_mouse_ready = 1;
    return 0;
}

int ehci_mouse_poll_once(KernelAPI* kapi, uint32_t op_base, ehci_qh_t* async_qh,
                         ehci_hid_mouse_t* mouse) {
    if (!kapi || !async_qh || !mouse || op_base == 0u || mouse->ep_in == 0u) {
        return -1;
    }

    mouse->btn_pressed  = 0u;
    mouse->btn_released = 0u;
    mouse->btn_held     = mouse->prev_buttons;

    uint8_t buf[8] = {0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
    uint32_t report_len = mouse->max_pkt;
    if (report_len < 3u) report_len = 3u;
    if (report_len > sizeof(buf)) report_len = sizeof(buf);
    int rc = ehci_run_bulk_transfer(kapi, op_base, async_qh, mouse->dev_addr,
                                    mouse->ep_in, mouse->max_pkt, 1u,
                                    buf, report_len, &mouse->toggle);
    if (rc == 1) {
        mouse->last_dx = 0;
        mouse->last_dy = 0;
        return 0;
    }
    if (rc != 0) {
        return rc;
    }

    mouse->idle_poll_cnt = 0u;

    int32_t dx = (int8_t)buf[1];
    int32_t dy = (int8_t)buf[2];
    mouse->last_dx = dx;
    mouse->last_dy = dy;
    mouse->x = clamp_i32(mouse->x + dx, 0, mouse->max_x);
    mouse->y = clamp_i32(mouse->y + dy, 0, mouse->max_y);

    mouse_apply_buttons(kapi, mouse, buf[0]);

    for (int i = 0; i < 3; i++) {
        mouse->prev_report[i] = buf[i];
    }

#if MOUSE_DEBUG_MODE == 1
    if ((dx != 0 || dy != 0 || buf[0] != mouse->prev_buttons) && kapi->printk) {
        kapi->printk("[EHCI-MOUSE] raw=[%x %x %x %x] dx=%d dy=%d x=%d y=%d btn=%x held=%x\n",
                     buf[0], buf[1], buf[2], buf[3],
                     dx, dy,
                     mouse->x, mouse->y,
                     (uint32_t)mouse->buttons, (uint32_t)mouse->btn_held);
    }
#endif

    g_mouse_state = *mouse;
    g_mouse_ready = 1;
    return 0;
}

int ehci_mouse_set_bounds(ehci_hid_mouse_t* mouse, int32_t width, int32_t height) {
    if (!mouse || width < 2 || height < 2) return -1;

    int32_t new_max_x = width - 1;
    int32_t new_max_y = height - 1;
    if (mouse->max_x > 0) {
        mouse->x = (mouse->x * new_max_x) / mouse->max_x;
    }
    if (mouse->max_y > 0) {
        mouse->y = (mouse->y * new_max_y) / mouse->max_y;
    }

    mouse->max_x = new_max_x;
    mouse->max_y = new_max_y;
    mouse->x = clamp_i32(mouse->x, 0, mouse->max_x);
    mouse->y = clamp_i32(mouse->y, 0, mouse->max_y);
    g_mouse_state = *mouse;
    g_mouse_ready = 1;
    return 0;
}

int ehci_mouse_get_pos(int32_t* out_x, int32_t* out_y, uint8_t* out_buttons) {
    if (!g_mouse_ready) return -1;
    if (out_x) *out_x = g_mouse_state.x;
    if (out_y) *out_y = g_mouse_state.y;
    if (out_buttons) *out_buttons = g_mouse_state.buttons;
    return 0;
}