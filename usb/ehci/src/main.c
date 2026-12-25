#include <kernel/kdf.h>
#include <string.h>
#include "usb/ehci_usb.h"

static KernelAPI*     g_kapi       = 0;
static uint32_t       g_op_base    = 0u;
static ehci_qh_t*     g_async_qh   = 0;
static uint32_t*      g_frame_list = 0;
static ehci_hid_kbd_t   g_kbd;
static int              g_kbd_ready = 0;
static ehci_hid_mouse_t g_mouse;
static int              g_mouse_ready = 0;

static uint8_t*       g_kbd_dma_buf = 0;
static ehci_qtd_t*    g_kbd_qtd     = 0;
static ehci_qh_t*     g_kbd_qh      = 0;
static int            g_kbd_dma_init = 0;
typedef int (*rtc_control_fn_t)(const char* command, void* arg, uint32_t arg_size);

static ehci_usb_dev_info_t g_usb_devs[EHCI_MAX_USB_DEVICES];
static uint32_t            g_usb_dev_count = 0u;
static rtc_control_fn_t    g_rtc_ctrl      = 0;
static char                g_kbd_ts[24]    = "00-00-0000 00:00:00";
static uint32_t            g_kbd_ts_tick   = 0u;
static uint8_t             g_held_usage   = 0u;
static uint32_t            g_repeat_ticks = 0u;

static void ehci_reset_port(KernelAPI* kapi, uint32_t op_base, uint32_t port_idx);

static void ehci_record_usb_device(const ehci_usb_dev_info_t* info) {
    if (!info || g_usb_dev_count >= EHCI_MAX_USB_DEVICES) return;
    g_usb_devs[g_usb_dev_count] = *info;
    g_usb_devs[g_usb_dev_count].active = 1u;
    g_usb_dev_count++;
}

static int ehci_find_usb_device(ehci_usb_find_req_t* req) {
    if (!req) return -1;
    for (uint32_t i = 0u; i < g_usb_dev_count; i++) {
        const ehci_usb_dev_info_t* d = &g_usb_devs[i];
        if (!d->active) continue;
        if (req->vid != 0u && d->vid != req->vid) continue;
        if (req->pid != 0u && d->pid != req->pid) continue;
        if (req->if_class >= 0 && (int16_t)d->if_class != req->if_class) continue;
        req->out_dev = *d;
        return 0;
    }
    return -1;
}

static const char* kbd_get_timestamp(void) {
    if (!g_kapi || !g_kapi->getDriverFunction) {
        return g_kbd_ts;
    }
    if (!g_rtc_ctrl) {
        g_rtc_ctrl = (rtc_control_fn_t)g_kapi->getDriverFunction("rtc", "control");
    }
    if (g_rtc_ctrl && ((g_kbd_ts_tick++ % 5000u) == 0u || g_kbd_ts[0] == '0')) {
        char tmp[24];
        int rc = g_rtc_ctrl("formatedTime_DD_MM_YYYY_HH_MM_SS", tmp, sizeof(tmp));
        if (rc > 0 && tmp[0] != '\0') {
            for (int i = 0; i < 20; i++) {
                g_kbd_ts[i] = tmp[i];
                if (tmp[i] == '\0') break;
            }
            g_kbd_ts[19] = '\0';
        }
    }
    return g_kbd_ts;
}

static char kbd_usage_to_char(uint8_t usage, uint8_t mod) {
    uint8_t shift = (mod & 0x22u) ? 1u : 0u;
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

static char kbd_decode_report_char(const uint8_t rep[8], const uint8_t prev[8]) {
    if (g_held_usage != 0u) {
        int still_held = 0;
        for (int idx = 2; idx < 8; idx++) {
            if (rep[idx] == g_held_usage) {
                still_held = 1;
                break;
            }
        }
        if (!still_held) {
            g_held_usage = 0u;
            g_repeat_ticks = 0u;
        }
    }

    for (int idx = 2; idx < 8; idx++) {
        uint8_t usage = rep[idx];
        if (usage == 0u) continue;

        int was_pressed = 0;
        for (int p = 2; p < 8; p++) {
            if (prev[p] == usage) {
                was_pressed = 1;
                break;
            }
        }
        if (!was_pressed) {
            char ch = kbd_usage_to_char(usage, rep[0]);
            if (ch != 0) {
                g_held_usage = usage;
                g_repeat_ticks = 0u;
                return ch;
            }
        }
    }

    return 0;
}

uint32_t ehci_make_qtd_token(uint32_t total_bytes, uint32_t pid,
                             uint32_t data_toggle, uint32_t ioc) {
    return EHCI_QTD_STATUS_ACTIVE
         | ((pid & 0x3u) << 8)
         | (3u << 10)
         | ((total_bytes & 0x7FFFu) << 16)
         | ((data_toggle & 0x1u) << 31)
         | (ioc ? (1u << 15) : 0u);
}

int ehci_run_control_transfer(KernelAPI* kapi, uint32_t op_base, ehci_qh_t* async_qh,
                              uint32_t port_idx,
                              uint8_t dev_addr, uint16_t max_pkt,
                              const usb_setup_pkt_t* req,
                              void* data_buf, uint16_t data_len, uint8_t is_in) {
    if (!kapi || !kapi->printk || !kapi->dma_alloc || !async_qh || !req || op_base == 0) {
        return -1;
    }

    uint32_t portsc = *(volatile uint32_t*)(op_base + 0x44u + (4u * port_idx));
    uint32_t line_st = (portsc >> 10) & 0x3u;
    uint8_t dev_speed = (line_st == 1u) ? 1u : ((portsc & (1u << 9)) ? 2u : 0u);

    uint32_t dma_sz = (data_len > 64u) ? (uint32_t)data_len : 64u;

    usb_setup_pkt_t* setup = (usb_setup_pkt_t*)kapi->dma_alloc(32u, 32u);
    uint8_t* dma_data      = (data_len > 0u) ? (uint8_t*)kapi->dma_alloc(dma_sz, 32u) : 0;
    ehci_qtd_t* qtd_setup  = (ehci_qtd_t*)kapi->dma_alloc(sizeof(ehci_qtd_t), 32u);
    ehci_qtd_t* qtd_data   = (data_len > 0u) ? (ehci_qtd_t*)kapi->dma_alloc(sizeof(ehci_qtd_t), 32u) : 0;
    ehci_qtd_t* qtd_status = (ehci_qtd_t*)kapi->dma_alloc(sizeof(ehci_qtd_t), 32u);
    ehci_qh_t* dev_qh      = (ehci_qh_t*)kapi->dma_alloc(sizeof(ehci_qh_t), 32u);

    if (!setup || !qtd_setup || !qtd_status || !dev_qh || (data_len > 0u && (!dma_data || !qtd_data))) {
        kapi->printk("[EHCI-USB] HATA: Kontrol transferi DMA bellegi ayrilamadi!\n");
        return -1;
    }

    *setup = *req;
    if (dma_data) {
        for (uint32_t i = 0; i < dma_sz; i++) dma_data[i] = 0u;
    }

    ehci_qtd_t* after_setup = (data_len > 0u) ? qtd_data : qtd_status;

    qtd_setup->next_qtd     = (uint32_t)after_setup;
    qtd_setup->alt_next_qtd = EHCI_TERMINATE;
    qtd_setup->token        = ehci_make_qtd_token(8u, EHCI_QTD_PID_SETUP, 0u, 0u);
    qtd_setup->buf_ptr[0]   = (uint32_t)setup;
    for (int i = 1; i < 5; i++) qtd_setup->buf_ptr[i] = 0u;

    if (data_len > 0u) {
        uint32_t data_pid = is_in ? EHCI_QTD_PID_IN : EHCI_QTD_PID_OUT;
        qtd_data->next_qtd     = (uint32_t)qtd_status;
        qtd_data->alt_next_qtd = EHCI_TERMINATE;
        qtd_data->token        = ehci_make_qtd_token(data_len, data_pid, 1u, 0u);
        qtd_data->buf_ptr[0]   = (uint32_t)dma_data;
        for (int i = 1; i < 5; i++) qtd_data->buf_ptr[i] = 0u;
    }

    uint32_t status_pid = (data_len > 0u && is_in) ? EHCI_QTD_PID_OUT : EHCI_QTD_PID_IN;
    qtd_status->next_qtd     = EHCI_TERMINATE;
    qtd_status->alt_next_qtd = EHCI_TERMINATE;
    qtd_status->token        = ehci_make_qtd_token(0u, status_pid, 1u, 1u);
    qtd_status->buf_ptr[0]   = 0u;
    for (int i = 1; i < 5; i++) qtd_status->buf_ptr[i] = 0u;

    uint32_t async_link = ((uint32_t)async_qh & ~0x1Fu) | EHCI_TYP_QH;
    uint32_t dev_link   = ((uint32_t)dev_qh & ~0x1Fu) | EHCI_TYP_QH;
    uint32_t eps_field  = ((uint32_t)(dev_speed & 0x3u)) << 12;
    uint32_t mult_field = (dev_speed == 2u) ? (1u << 30) : 0u;
    uint32_t split_caps = 0u;

    dev_qh->horiz_link   = async_link;
    dev_qh->ep_char      = ((uint32_t)(dev_addr & 0x7Fu))
                         | (0u << 8)
                         | eps_field
                         | (((uint32_t)max_pkt & 0x7FFu) << 16);
    dev_qh->ep_caps      = mult_field | split_caps | (1u << 0);
    dev_qh->cur_qtd      = 0u;
    dev_qh->next_qtd     = (uint32_t)qtd_setup;
    dev_qh->alt_next_qtd = EHCI_TERMINATE;
    dev_qh->token        = 0u;
    for (int i = 0; i < 5; i++) dev_qh->buf_ptr[i] = 0u;

    __asm__ __volatile__("" : : : "memory");

    volatile uint32_t* usbcmd_reg     = (volatile uint32_t*)(op_base + 0x00u);
    volatile uint32_t* async_addr_reg = (volatile uint32_t*)(op_base + 0x18u);

    *async_addr_reg = async_link;
    async_qh->horiz_link = dev_link;
    dev_qh->horiz_link = async_link;
    __asm__ __volatile__("" : : : "memory");
    *usbcmd_reg |= EHCI_USBCMD_ASYNC_EN;
    kapi->printk("[EHCI-ASYNC] cmd=%x sts=%x async_reg=%x aq_link=%x dq_link=%x\n",
                 *usbcmd_reg, *(volatile uint32_t*)(op_base + 0x04u),
                 *async_addr_reg, async_qh->horiz_link, dev_qh->horiz_link);

    uint32_t timeout = 5000000u;
    while (((qtd_setup->token  & EHCI_QTD_STATUS_ACTIVE) ||
            (qtd_data && (qtd_data->token & EHCI_QTD_STATUS_ACTIVE)) ||
            (qtd_status->token & EHCI_QTD_STATUS_ACTIVE)) &&
           !(qtd_setup->token  & EHCI_QTD_STATUS_HALTED) &&
           !(qtd_data && (qtd_data->token & EHCI_QTD_STATUS_HALTED)) &&
           !(qtd_status->token & EHCI_QTD_STATUS_HALTED) &&
           timeout > 0u) {
        __asm__ __volatile__("" : : : "memory");
        timeout--;
    }

    uint32_t s_tok   = qtd_setup->token;
    uint32_t d_tok   = qtd_data ? qtd_data->token : 0u;
    uint32_t st_tok  = qtd_status->token;
    uint32_t qh_tok  = dev_qh->token;
    uint32_t dq_cur  = dev_qh->cur_qtd;
    uint32_t dq_nxt  = dev_qh->next_qtd;
    uint32_t cur_sts = *(volatile uint32_t*)(op_base + 0x04u);

    uint32_t s_err = s_tok & (EHCI_QTD_STATUS_HALTED | EHCI_QTD_STATUS_BUF_ERR |
                              EHCI_QTD_STATUS_BABBLE | EHCI_QTD_STATUS_XACTERR);
    uint32_t d_err = d_tok & (EHCI_QTD_STATUS_HALTED | EHCI_QTD_STATUS_BUF_ERR |
                              EHCI_QTD_STATUS_BABBLE | EHCI_QTD_STATUS_XACTERR);
    uint32_t st_err = st_tok & (EHCI_QTD_STATUS_HALTED | EHCI_QTD_STATUS_BUF_ERR |
                               EHCI_QTD_STATUS_BABBLE | EHCI_QTD_STATUS_XACTERR);

    kapi->printk("[EHCI-DMA-PTR] qh=%x qtd_s=%x setup=%x buf=%x\n",
                 (uint32_t)dev_qh, (uint32_t)qtd_setup, (uint32_t)setup, (uint32_t)dma_data);
    uint32_t cur_portsc = *(volatile uint32_t*)(op_base + 0x44u + (4u * port_idx));
    kapi->printk("[EHCI-XFER] req=%x val=%x len=%u spd=%u s_tok=%x d_tok=%x st_tok=%x qh_tok=%x dq_cur=%x dq_nxt=%x sts=%x err=%x/%x/%x tmo=%u portsc=%x\n",
                 req->bRequest, req->wValue, (uint32_t)data_len, (uint32_t)dev_speed,
                 s_tok, d_tok, st_tok, qh_tok, dq_cur, dq_nxt, cur_sts,
                 s_err, d_err, st_err, timeout, cur_portsc);

    if (qtd_setup->token & EHCI_QTD_STATUS_ACTIVE) {
        qtd_setup->token &= ~EHCI_QTD_STATUS_ACTIVE;
    }
    if (qtd_data && (qtd_data->token & EHCI_QTD_STATUS_ACTIVE)) {
        qtd_data->token &= ~EHCI_QTD_STATUS_ACTIVE;
    }
    if (qtd_status->token & EHCI_QTD_STATUS_ACTIVE) {
        qtd_status->token &= ~EHCI_QTD_STATUS_ACTIVE;
    }

    async_qh->horiz_link = async_link;
    __asm__ __volatile__("" : : : "memory");

    volatile uint32_t* usbsts_reg = (volatile uint32_t*)(op_base + 0x04u);
    *usbsts_reg = (1u << 5);
    *usbcmd_reg |= (1u << 6);

    uint32_t iaa_tmo = 1000000u;
    while (!(*usbsts_reg & (1u << 5)) && iaa_tmo > 0u) {
        __asm__ __volatile__("" : : : "memory");
        iaa_tmo--;
    }
    *usbsts_reg = (1u << 5);

    dev_qh->cur_qtd  = 0u;
    dev_qh->next_qtd = EHCI_TERMINATE;
    dev_qh->token    = 0u;
    __asm__ __volatile__("" : : : "memory");

    int halted = (s_tok & EHCI_QTD_STATUS_HALTED) ||
                 (d_tok & EHCI_QTD_STATUS_HALTED) ||
                 (st_tok & EHCI_QTD_STATUS_HALTED);
    int any_still_active = (s_tok & EHCI_QTD_STATUS_ACTIVE) ||
                           (d_tok & EHCI_QTD_STATUS_ACTIVE) ||
                           (st_tok & EHCI_QTD_STATUS_ACTIVE);

    if (halted || any_still_active || timeout == 0u) {
        return -1;
    }

    if (data_buf && dma_data && data_len > 0u) {
        uint8_t* dst = (uint8_t*)data_buf;
        for (uint16_t i = 0; i < data_len; i++) {
            dst[i] = dma_data[i];
        }
    }

    return 0;
}

int ehci_run_bulk_transfer(KernelAPI* kapi, uint32_t op_base, ehci_qh_t* async_qh,
                           uint8_t dev_addr, uint8_t ep_num, uint16_t max_pkt,
                           uint8_t is_in, void* buf, uint32_t len, uint8_t* toggle) {
    static uint8_t*    g_mouse_dma_buf  = 0;
    static ehci_qtd_t* g_mouse_qtd      = 0;
    static ehci_qh_t*  g_mouse_qh       = 0;
    static int         g_mouse_dma_init = 0;

    if (!kapi || !kapi->dma_alloc || !async_qh || !buf || len == 0u || op_base == 0u) {
        return -1;
    }

    int use_mouse_dma = (is_in && ep_num == g_mouse.ep_in && dev_addr == g_mouse.dev_addr);
    int use_kbd_dma   = (is_in && ep_num == g_kbd.ep_in && dev_addr == g_kbd.dev_addr && len == 8u);
    uint32_t alloc_len = (len < 64u) ? 64u : len;
    uint8_t* dma_buf   = 0;
    ehci_qtd_t* qtd    = 0;
    ehci_qh_t* ep_qh   = 0;

    if (use_mouse_dma) {
        if (!g_mouse_dma_init) {
            g_mouse_dma_buf = (uint8_t*)kapi->dma_alloc(64u, 32u);
            g_mouse_qtd     = (ehci_qtd_t*)kapi->dma_alloc(sizeof(ehci_qtd_t), 32u);
            g_mouse_qh      = (ehci_qh_t*)kapi->dma_alloc(sizeof(ehci_qh_t), 32u);
            if (!g_mouse_dma_buf || !g_mouse_qtd || !g_mouse_qh) {
                return -1;
            }
            g_mouse_dma_init = 1;
        }
        dma_buf = g_mouse_dma_buf;
        qtd     = g_mouse_qtd;
        ep_qh   = g_mouse_qh;
    } else if (use_kbd_dma) {
        if (!g_kbd_dma_init) {
            g_kbd_dma_buf = (uint8_t*)kapi->dma_alloc(64u, 32u);
            g_kbd_qtd     = (ehci_qtd_t*)kapi->dma_alloc(sizeof(ehci_qtd_t), 32u);
            g_kbd_qh      = (ehci_qh_t*)kapi->dma_alloc(sizeof(ehci_qh_t), 32u);
            if (!g_kbd_dma_buf || !g_kbd_qtd || !g_kbd_qh) {
                return -1;
            }
            g_kbd_dma_init = 1;
        }
        dma_buf = g_kbd_dma_buf;
        qtd     = g_kbd_qtd;
        ep_qh   = g_kbd_qh;
    } else {
        dma_buf = (uint8_t*)kapi->dma_alloc(alloc_len, 32u);
        qtd     = (ehci_qtd_t*)kapi->dma_alloc(sizeof(ehci_qtd_t), 32u);
        ep_qh   = (ehci_qh_t*)kapi->dma_alloc(sizeof(ehci_qh_t), 32u);
        if (!dma_buf || !qtd || !ep_qh) {
            return -1;
        }
    }

    for (uint32_t i = 0; i < alloc_len; i++) {
        dma_buf[i] = is_in ? 0u : ((const uint8_t*)buf)[i];
    }

    uint32_t buf_addr = (uint32_t)(uint64_t)dma_buf;
    uint8_t  dt       = toggle ? (*toggle & 1u) : 0u;
    uint32_t pid      = is_in ? EHCI_QTD_PID_IN : EHCI_QTD_PID_OUT;

    qtd->next_qtd     = EHCI_TERMINATE;
    qtd->alt_next_qtd = EHCI_TERMINATE;
    qtd->token        = ehci_make_qtd_token(len, pid, dt, 1u);
    qtd->buf_ptr[0]   = buf_addr;
    if (kapi->printk && !is_in && len == 31u) {
        kapi->printk("[EHCI-CBW-PTR] buf_arg=%x dma_buf=%x bptr0=%x\n",
                     (uint32_t)(uint64_t)buf, buf_addr, qtd->buf_ptr[0]);
    }
    qtd->buf_ptr[1]   = (buf_addr & ~0xFFFu) + 0x1000u;
    qtd->buf_ptr[2]   = (buf_addr & ~0xFFFu) + 0x2000u;
    qtd->buf_ptr[3]   = (buf_addr & ~0xFFFu) + 0x3000u;
    qtd->buf_ptr[4]   = (buf_addr & ~0xFFFu) + 0x4000u;

    uint32_t portsc0 = *(volatile uint32_t*)(op_base + 0x44u);
    uint32_t line_st = (portsc0 >> 10) & 0x3u;
    uint8_t dev_speed = (line_st == 1u) ? 1u : ((portsc0 & (1u << 9)) ? 2u : 0u);
    uint32_t eps_field  = ((uint32_t)(dev_speed & 0x3u)) << 12;
    uint32_t split_caps = (dev_speed == 1u) ? (0x1Cu << 8) : 0u;

    uint32_t async_link = ((uint32_t)(uint64_t)async_qh & ~0x1Fu) | EHCI_TYP_QH;
    uint32_t ep_link    = ((uint32_t)(uint64_t)ep_qh & ~0x1Fu) | EHCI_TYP_QH;

    uint32_t saved_async_link = async_qh->horiz_link;

    ep_qh->horiz_link   = saved_async_link;
    ep_qh->ep_char      = ((uint32_t)(dev_addr & 0x7Fu))
                        | (((uint32_t)(ep_num & 0x0Fu)) << 8)
                        | eps_field
                        | (((uint32_t)max_pkt & 0x7FFu) << 16)
                        | EHCI_QH_EP_CHAR_DTC;
    ep_qh->ep_caps      = split_caps;
    ep_qh->cur_qtd      = 0u;
    ep_qh->next_qtd     = (uint32_t)(uint64_t)qtd;
    ep_qh->alt_next_qtd = EHCI_TERMINATE;
    ep_qh->token        = 0u;
    for (int i = 0; i < 5; i++) ep_qh->buf_ptr[i] = 0u;

    __asm__ __volatile__("" : : : "memory");

    volatile uint32_t* usbcmd_reg     = (volatile uint32_t*)(op_base + 0x00u);
    volatile uint32_t* usbsts_reg     = (volatile uint32_t*)(op_base + 0x04u);
    volatile uint32_t* async_addr_reg = (volatile uint32_t*)(op_base + 0x18u);

    *usbcmd_reg         &= ~EHCI_USBCMD_ASYNC_EN;
    __asm__ __volatile__("" : : : "memory");
    *async_addr_reg      = async_link;
    async_qh->horiz_link = ep_link;
    ep_qh->horiz_link   = async_link;
    __asm__ __volatile__("" : : : "memory");
    *usbcmd_reg         |= EHCI_USBCMD_ASYNC_EN;

    uint32_t timeout = use_kbd_dma ? 16384u : 1000000u;
    volatile uint32_t* qtd_tok_reg = (volatile uint32_t*)&qtd->token;
    while ((*qtd_tok_reg & EHCI_QTD_STATUS_ACTIVE) &&
           !(*qtd_tok_reg & EHCI_QTD_STATUS_HALTED) &&
           timeout > 0u) {
        __asm__ __volatile__("" : : : "memory");
        timeout--;
    }

    uint32_t final_tok  = *qtd_tok_reg;
    uint32_t final_qtok = *(volatile uint32_t*)&ep_qh->token;
    uint32_t final_cur  = *(volatile uint32_t*)&ep_qh->cur_qtd;

    if (*qtd_tok_reg & EHCI_QTD_STATUS_ACTIVE) {
        *qtd_tok_reg &= ~EHCI_QTD_STATUS_ACTIVE;
    }

    if (!use_kbd_dma && !use_mouse_dma) {
        async_qh->horiz_link = saved_async_link;
        __asm__ __volatile__("" : : : "memory");
    }

    uint32_t iaa_tmo = 0u;
    (void)usbsts_reg;
    (void)usbcmd_reg;

    ep_qh->cur_qtd  = 0u;
    ep_qh->next_qtd = EHCI_TERMINATE;
    ep_qh->token    = 0u;
    __asm__ __volatile__("" : : : "memory");

    int ok = (!(final_tok & EHCI_QTD_STATUS_HALTED) &&
              !(final_tok & EHCI_QTD_STATUS_ACTIVE)) ? 1 : 0;

    if (ok && is_in) {
        uint8_t* dst = (uint8_t*)buf;
        for (uint32_t i = 0; i < len; i++) {
            dst[i] = dma_buf[i];
        }
    }

    if (ok && toggle) {
        uint32_t sent_or_rcvd = len - ((final_tok >> 16) & 0x7FFFu);
        uint32_t pkts = (sent_or_rcvd + max_pkt - 1u) / max_pkt;
        if (pkts == 0u) pkts = 1u;
        if (pkts & 1u) {
            *toggle ^= 1u;
        }
    }

    if (use_mouse_dma) {
        if (final_tok & EHCI_QTD_STATUS_ACTIVE) {
            return 1;
        }
        if (final_tok & EHCI_QTD_STATUS_HALTED) {
            return -1;
        }
        return 0;
    }

    if (use_kbd_dma) {
        if (final_tok & EHCI_QTD_STATUS_ACTIVE) {
            return 1;
        }
        if (final_tok & EHCI_QTD_STATUS_HALTED) {
            return -1;
        }
        return 0;
    }

    if (!ok && kapi->printk && dev_addr == g_mouse.dev_addr && ep_num == g_mouse.ep_in) {
        static uint32_t m_err_cnt = 0u;
        if ((m_err_cnt++ % 500u) == 0u) {
            kapi->printk("[EHCI-MOUSE-ERR] tok=%x tmo=%u toggle=%u\n",
                         final_tok, timeout, (uint32_t)(toggle ? *toggle : 0u));
        }
    }

    if (!ok && kapi->printk && use_kbd_dma) {
        static uint32_t k_err_cnt = 0u;
        if ((k_err_cnt++ % 5000u) == 0u) {
            kapi->printk("[EHCI-KBD-ERR] tok=%x tmo=%u dt=%u\n",
                         final_tok, timeout, (uint32_t)(toggle ? *toggle : 0u));
        }
    }

    if (!ok && kapi->printk) {
        kapi->printk("[EHCI-BULK-ERR] addr=%u ep=%u in=%u len=%u tok=%x qh_tok=%x cur=%x epc=%x bptr0=%x sts=%x iaa=%u tmo=%u\n",
                     (uint32_t)dev_addr, (uint32_t)ep_num, (uint32_t)is_in,
                     len, final_tok, final_qtok, final_cur, ep_qh->ep_char,
                     qtd->buf_ptr[0], *usbsts_reg, iaa_tmo, timeout);
    }

    return ok ? 0 : -1;
}

static void ehci_test_scsi_storage(KernelAPI* kapi, uint32_t op_base, ehci_qh_t* async_qh,
                                   uint8_t dev_addr, uint8_t ep_in, uint8_t ep_out, uint16_t mps,
                                   const uint8_t* inq) {
    uint8_t t_out = 0u;
    uint8_t t_in  = 0u;

    kapi->printk("[EHCI-MSC] vendor=%c%c%c%c%c%c%c%c product=%c%c%c%c%c%c%c%c\n",
                 inq[8], inq[9], inq[10], inq[11], inq[12], inq[13], inq[14], inq[15],
                 inq[16], inq[17], inq[18], inq[19], inq[20], inq[21], inq[22], inq[23]);

    usb_msc_cbw_t cbw_cap;
    for (uint32_t i = 0; i < sizeof(cbw_cap); i++) ((uint8_t*)&cbw_cap)[i] = 0u;
    cbw_cap.dCBWSignature          = 0x43425355u;
    cbw_cap.dCBWTag                = 0x01020305u;
    cbw_cap.dCBWDataTransferLength = 8u;
    cbw_cap.bmCBWFlags             = 0x80u;
    cbw_cap.bCBWLUN                = 0u;
    cbw_cap.bCBWCBLength           = 10u;
    cbw_cap.CBWCB[0]               = 0x25u;

    int rc_cbw = ehci_run_bulk_transfer(kapi, op_base, async_qh, dev_addr, ep_out, mps,
                                        0u, &cbw_cap, sizeof(cbw_cap), &t_out);
    if (rc_cbw != 0) {
        kapi->printk("[EHCI-MSC] READ_CAP CBW basarisiz rc=%d\n", rc_cbw);
        return;
    }

    uint8_t cap[8];
    for (int i = 0; i < 8; i++) cap[i] = 0u;
    ehci_run_bulk_transfer(kapi, op_base, async_qh, dev_addr, ep_in, mps,
                           1u, cap, sizeof(cap), &t_in);

    usb_msc_csw_t csw_cap;
    for (uint32_t i = 0; i < sizeof(csw_cap); i++) ((uint8_t*)&csw_cap)[i] = 0u;
    ehci_run_bulk_transfer(kapi, op_base, async_qh, dev_addr, ep_in, mps,
                           1u, &csw_cap, sizeof(csw_cap), &t_in);

    uint32_t last_lba = ((uint32_t)cap[0] << 24) | ((uint32_t)cap[1] << 16) |
                        ((uint32_t)cap[2] << 8)  | (uint32_t)cap[3];
    uint32_t blk_size = ((uint32_t)cap[4] << 24) | ((uint32_t)cap[5] << 16) |
                        ((uint32_t)cap[6] << 8)  | (uint32_t)cap[7];
    kapi->printk("[EHCI-MSC] READ_CAP status=%u last_lba=%u blk_size=%u\n",
                 (uint32_t)csw_cap.bCSWStatus, last_lba, blk_size);

    usb_msc_cbw_t cbw_rd;
    for (uint32_t i = 0; i < sizeof(cbw_rd); i++) ((uint8_t*)&cbw_rd)[i] = 0u;
    cbw_rd.dCBWSignature          = 0x43425355u;
    cbw_rd.dCBWTag                = 0x01020306u;
    cbw_rd.dCBWDataTransferLength = 512u;
    cbw_rd.bmCBWFlags             = 0x80u;
    cbw_rd.bCBWLUN                = 0u;
    cbw_rd.bCBWCBLength           = 10u;
    cbw_rd.CBWCB[0]               = 0x28u;
    cbw_rd.CBWCB[8]               = 1u;

    ehci_run_bulk_transfer(kapi, op_base, async_qh, dev_addr, ep_out, mps,
                           0u, &cbw_rd, sizeof(cbw_rd), &t_out);

    uint8_t sec0[512];
    for (int i = 0; i < 512; i++) sec0[i] = 0u;
    ehci_run_bulk_transfer(kapi, op_base, async_qh, dev_addr, ep_in, mps,
                           1u, sec0, sizeof(sec0), &t_in);

    usb_msc_csw_t csw_rd;
    for (uint32_t i = 0; i < sizeof(csw_rd); i++) ((uint8_t*)&csw_rd)[i] = 0u;
    ehci_run_bulk_transfer(kapi, op_base, async_qh, dev_addr, ep_in, mps,
                           1u, &csw_rd, sizeof(csw_rd), &t_in);

    kapi->printk("[EHCI-MSC] READ10(LBA=0) status=%u sec0[0..7]: %x %x %x %x %x %x %x %x\n",
                 (uint32_t)csw_rd.bCSWStatus,
                 sec0[0], sec0[1], sec0[2], sec0[3], sec0[4], sec0[5], sec0[6], sec0[7]);
}

static void ehci_enumerate_port(KernelAPI* kapi, uint32_t op_base, ehci_qh_t* async_qh,
                                uint32_t port_idx, uint8_t new_addr) {
    uint32_t portsc_now = *(volatile uint32_t*)(op_base + 0x44u + (4u * port_idx));
    kapi->printk("[EHCI-ENUM] port=%u adres=%u taraniyor (PORTSC=%x)...\n",
                 port_idx, (uint32_t)new_addr, portsc_now);

    if (portsc_now & EHCI_PORTSC_PO) {
        kapi->printk("[EHCI-ENUM] port=%u companion kontrolcude (PO=1), atlaniyor\n", port_idx);
        return;
    }

    if (!(portsc_now & EHCI_PORTSC_PED)) {
        kapi->printk("[EHCI-ENUM] port=%u devre disi (PED=0), atlaniyor\n", port_idx);
        return;
    }

    uint32_t line_status = (portsc_now >> 10) & 0x3u;
    uint8_t dev_speed = (line_status == 1u) ? 1u : 0u;
    kapi->printk("[EHCI-ENUM] port=%u line_status=%u spd=%u\n",
                 port_idx, line_status, (uint32_t)dev_speed);

    for (volatile uint32_t d = 0; d < 300000u; d++) {
    }

    uint8_t desc[18];
    for (int i = 0; i < 18; i++) desc[i] = 0u;

    usb_setup_pkt_t get_desc_8 = {
        .bmRequestType = 0x80u,
        .bRequest      = 0x06u,
        .wValue        = 0x0100u,
        .wIndex        = 0x0000u,
        .wLength       = 0x0008u
    };

    int rc8 = -1;
    for (int try_idx = 0; try_idx < 3; try_idx++) {
        rc8 = ehci_run_control_transfer(kapi, op_base, async_qh, port_idx, 0u, 8u,
                                      &get_desc_8, desc, 8u, 1u);
        if (rc8 == 0 && desc[0] != 0u) {
            break;
        }
        if (try_idx < 2) {
            ehci_reset_port(kapi, op_base, port_idx);
        }
        for (volatile uint32_t d = 0; d < 200000u; d++) {
        }
    }
    kapi->printk("[EHCI-ENUM] GET_DESC(8) rc=%d d0=%x d1=%x mps0=%u\n",
                 rc8, desc[0], desc[1], (uint32_t)desc[7]);

    uint32_t post_desc8_portsc = *(volatile uint32_t*)(op_base + 0x44u + (4u * port_idx));
    if (rc8 != 0 && !(post_desc8_portsc & EHCI_PORTSC_PED)) {
        kapi->printk("[EHCI-ENUM] port=%u GET_DESC(8) sonrasi PED=0 (PORTSC=%x), atlaniyor\n",
                     port_idx, post_desc8_portsc);
        return;
    }

    uint16_t init_mps = (desc[7] == 8u || desc[7] == 16u || desc[7] == 32u || desc[7] == 64u)
                        ? (uint16_t)desc[7] : 64u;

    usb_setup_pkt_t get_desc_18 = {
        .bmRequestType = 0x80u,
        .bRequest      = 0x06u,
        .wValue        = 0x0100u,
        .wIndex        = 0x0000u,
        .wLength       = 0x0012u
    };

    int rc = ehci_run_control_transfer(kapi, op_base, async_qh, port_idx, 0u, init_mps,
                                     &get_desc_18, desc, 18u, 1u);
    kapi->printk("[EHCI-ENUM] GET_DESC(18) rc=%d\n", rc);
    kapi->printk("[EHCI-ENUM] desc[0..17]: %x %x %x %x %x %x %x %x %x %x %x %x %x %x %x %x %x %x\n",
                 desc[0], desc[1], desc[2], desc[3], desc[4], desc[5], desc[6], desc[7],
                 desc[8], desc[9], desc[10], desc[11], desc[12], desc[13], desc[14], desc[15],
                 desc[16], desc[17]);

    if (rc != 0) {
        uint32_t after_portsc = *(volatile uint32_t*)(op_base + 0x44u + (4u * port_idx));
        kapi->printk("[EHCI-ENUM] port=%u GET_DESC basarisiz, PORTSC=%x PED=%u\n",
                     port_idx, after_portsc, (after_portsc & EHCI_PORTSC_PED) ? 1u : 0u);
        return;
    }

    uint16_t vid = (uint16_t)desc[8] | ((uint16_t)desc[9] << 8);
    uint16_t pid = (uint16_t)desc[10] | ((uint16_t)desc[11] << 8);
    kapi->printk("[EHCI-ENUM] VID=%x PID=%x class=%x sub=%x proto=%x\n",
                 vid, pid, desc[4], desc[5], desc[6]);

    usb_setup_pkt_t set_addr = {
        .bmRequestType = 0x00u,
        .bRequest      = 0x05u,
        .wValue        = new_addr,
        .wIndex        = 0x0000u,
        .wLength       = 0x0000u
    };

    rc = ehci_run_control_transfer(kapi, op_base, async_qh, port_idx, 0u, init_mps,
                                   &set_addr, 0, 0u, 0u);
    kapi->printk("[EHCI-ENUM] SET_ADDRESS(%u) rc=%d\n", (uint32_t)new_addr, rc);
    if (rc != 0) {
        return;
    }

    for (volatile uint32_t d = 0; d < 200000u; d++) {
    }

    for (int i = 0; i < 18; i++) desc[i] = 0u;
    rc = ehci_run_control_transfer(kapi, op_base, async_qh, port_idx, new_addr, init_mps,
                                   &get_desc_18, desc, 18u, 1u);
    kapi->printk("[EHCI-ENUM] GET_DESC(addr=%u) rc=%d desc0=%x desc1=%x\n",
                 (uint32_t)new_addr, rc, desc[0], desc[1]);

    uint8_t cfg_hdr[9];
    for (int i = 0; i < 9; i++) cfg_hdr[i] = 0u;

    usb_setup_pkt_t get_cfg_9 = {
        .bmRequestType = 0x80u,
        .bRequest      = 0x06u,
        .wValue        = 0x0200u,
        .wIndex        = 0x0000u,
        .wLength       = 0x0009u
    };

    rc = ehci_run_control_transfer(kapi, op_base, async_qh, port_idx, new_addr, init_mps,
                                   &get_cfg_9, cfg_hdr, 9u, 1u);
    uint16_t total_len = (uint16_t)cfg_hdr[2] | ((uint16_t)cfg_hdr[3] << 8);
    kapi->printk("[EHCI-ENUM] GET_CFG(9) rc=%d type=%x total_len=%u if_cnt=%u cfg_val=%u\n",
                 rc, cfg_hdr[1], (uint32_t)total_len, (uint32_t)cfg_hdr[4], (uint32_t)cfg_hdr[5]);

    uint8_t ep_in_num = 0u;
    uint8_t ep_out_num = 0u;
    uint16_t bulk_mps = 512u;

    uint8_t cur_if_class = 0u;
    uint8_t cur_if_sub   = 0u;
    uint8_t cur_if_proto = 0u;
    uint8_t cur_if_num   = 0u;

    ehci_hid_kbd_t kbd_dev;
    for (uint32_t i = 0; i < sizeof(kbd_dev); i++) ((uint8_t*)&kbd_dev)[i] = 0u;
    kbd_dev.dev_addr = new_addr;

    ehci_hid_mouse_t mouse_dev;
    for (uint32_t i = 0; i < sizeof(mouse_dev); i++) ((uint8_t*)&mouse_dev)[i] = 0u;
    mouse_dev.dev_addr = new_addr;

    if (total_len >= 9u && total_len <= 256u) {
        uint8_t* cfg_buf = (uint8_t*)kapi->dma_alloc(256u, 32u);
        if (cfg_buf) {
            for (uint32_t i = 0; i < 256u; i++) cfg_buf[i] = 0u;

            usb_setup_pkt_t get_cfg_full = {
                .bmRequestType = 0x80u,
                .bRequest      = 0x06u,
                .wValue        = 0x0200u,
                .wIndex        = 0x0000u,
                .wLength       = total_len
            };

            rc = ehci_run_control_transfer(kapi, op_base, async_qh, port_idx, new_addr, init_mps,
                                           &get_cfg_full, cfg_buf, total_len, 1u);
            kapi->printk("[EHCI-ENUM] GET_CFG_FULL rc=%d\n", rc);

            uint16_t idx = 0u;
            while (idx + 1u < total_len && cfg_buf[idx] >= 2u) {
                uint8_t bLen  = cfg_buf[idx];
                uint8_t bType = cfg_buf[idx + 1u];
                if (bType == 0x04u && idx + 7u < total_len) {
                    cur_if_num   = cfg_buf[idx + 2u];
                    cur_if_class = cfg_buf[idx + 5u];
                    cur_if_sub   = cfg_buf[idx + 6u];
                    cur_if_proto = cfg_buf[idx + 7u];
                    kapi->printk("[EHCI-IF] if_num=%u alt=%u class=%x sub=%x proto=%x eps=%u\n",
                                 cfg_buf[idx + 2u], cfg_buf[idx + 3u],
                                 cur_if_class, cur_if_sub, cur_if_proto,
                                 cfg_buf[idx + 4u]);
                } else if (bType == 0x05u && idx + 6u < total_len) {
                    uint8_t ep_addr = cfg_buf[idx + 2u];
                    uint8_t ep_attr = cfg_buf[idx + 3u];
                    uint16_t mps    = (uint16_t)cfg_buf[idx + 4u] | ((uint16_t)cfg_buf[idx + 5u] << 8);
                    kapi->printk("[EHCI-EP] addr=%x attr=%x mps=%u interval=%u\n",
                                 ep_addr, ep_attr, (uint32_t)mps, cfg_buf[idx + 6u]);

                    if ((ep_attr & 0x03u) == 0x02u) {
                        if (mps > 0u) bulk_mps = mps;
                        if (ep_addr & 0x80u) {
                            ep_in_num = ep_addr & 0x0Fu;
                        } else {
                            ep_out_num = ep_addr & 0x0Fu;
                        }
                    } else if ((ep_attr & 0x03u) == 0x03u && (ep_addr & 0x80u)) {
                        if (cur_if_class == 0x03u && cur_if_proto == 0x01u && kbd_dev.ep_in == 0u) {
                            kbd_dev.if_num   = cur_if_num;
                            kbd_dev.ep_in    = ep_addr & 0x0Fu;
                            kbd_dev.max_pkt  = (mps > 0u) ? mps : 8u;
                            kbd_dev.interval = cfg_buf[idx + 6u];
                        } else if (cur_if_class == 0x03u && cur_if_proto != 0x01u && mouse_dev.ep_in == 0u) {
                            mouse_dev.if_num   = cur_if_num;
                            mouse_dev.ep_in    = ep_addr & 0x0Fu;
                            mouse_dev.max_pkt  = (mps > 0u) ? mps : 8u;
                            mouse_dev.interval = cfg_buf[idx + 6u];
                            kapi->printk("[EHCI-MOUSE] ep addr=%u ep=%u mps=%u proto=%u\n",
                                         (uint32_t)new_addr, (uint32_t)mouse_dev.ep_in,
                                         (uint32_t)mouse_dev.max_pkt, (uint32_t)cur_if_proto);
                        }
                    }
                }
                idx = (uint16_t)(idx + bLen);
            }
        }
    }

    ehci_usb_dev_info_t dev_info;
    for (uint32_t i = 0; i < sizeof(dev_info); i++) ((uint8_t*)&dev_info)[i] = 0u;
    dev_info.active       = 1u;
    dev_info.dev_addr     = new_addr;
    dev_info.vid          = vid;
    dev_info.pid          = pid;
    dev_info.dev_class    = desc[4];
    dev_info.dev_subclass = desc[5];
    dev_info.dev_protocol = desc[6];
    dev_info.if_class     = cur_if_class;
    dev_info.if_subclass  = cur_if_sub;
    dev_info.if_protocol  = cur_if_proto;
    dev_info.ep_in        = ep_in_num;
    dev_info.ep_out       = ep_out_num;
    dev_info.bulk_mps     = bulk_mps;
    ehci_record_usb_device(&dev_info);

    uint8_t cfg_val = (cfg_hdr[5] != 0u) ? cfg_hdr[5] : 1u;
    usb_setup_pkt_t set_cfg = {
        .bmRequestType = 0x00u,
        .bRequest      = 0x09u,
        .wValue        = cfg_val,
        .wIndex        = 0x0000u,
        .wLength       = 0x0000u
    };
    rc = ehci_run_control_transfer(kapi, op_base, async_qh, port_idx, new_addr, init_mps,
                                   &set_cfg, 0, 0u, 0u);
    kapi->printk("[EHCI-ENUM] SET_CONFIGURATION(%u) rc=%d\n", (uint32_t)cfg_val, rc);

    if (cur_if_class == 0x08u && ep_in_num != 0u && ep_out_num != 0u) {
        int msc_rc = ehci_msc_init(kapi, op_base, async_qh,
                                   new_addr, ep_in_num, ep_out_num, bulk_mps);
        kapi->printk("[EHCI-MSC] init rc=%d\n", msc_rc);
    }

    if (kbd_dev.ep_in != 0u) {
        if (ehci_kbd_init(kapi, op_base, async_qh, &kbd_dev) == 0) {
            g_kbd = kbd_dev;
            g_kbd_ready = 1;
            if (kapi->printk) {
                kapi->printk("[EHCI-KBD] g_kbd_ready=1 (addr=%u ep_in=%u)\n",
                             (uint32_t)g_kbd.dev_addr, (uint32_t)g_kbd.ep_in);
            }
        }
    }

    if (mouse_dev.ep_in != 0u) {
        int m_rc = ehci_mouse_init(kapi, op_base, async_qh, &mouse_dev, 1920, 1080);
        kapi->printk("[EHCI-MOUSE] init rc=%d\n", m_rc);
        if (m_rc == 0) {
            g_mouse = mouse_dev;
            g_mouse_ready = 1;
        }
    }
}

static void ehci_setup_schedules(KernelAPI* kapi, uint32_t op_base, uint32_t n_ports) {
    if (!kapi || !kapi->printk || !kapi->dma_alloc || op_base == 0) return;

    uint32_t* frame_list = (uint32_t*)kapi->dma_alloc(4096u, 4096u);
    ehci_qh_t* async_qh  = (ehci_qh_t*)kapi->dma_alloc(sizeof(ehci_qh_t), 32u);

    if (!frame_list || !async_qh) {
        kapi->printk("[EHCI-DMA] HATA: DMA bellek ayrilamadi!\n");
        return;
    }

    for (uint32_t i = 0; i < 1024u; i++) {
        frame_list[i] = EHCI_TERMINATE;
    }

    async_qh->horiz_link   = ((uint32_t)async_qh & ~0x1Fu) | EHCI_TYP_QH;
    async_qh->ep_char      = EHCI_QH_EP_CHAR_H;
    async_qh->ep_caps      = 0u;
    async_qh->cur_qtd      = 0u;
    async_qh->next_qtd     = EHCI_TERMINATE;
    async_qh->alt_next_qtd = EHCI_TERMINATE;
    async_qh->token        = 0u;
    for (int b = 0; b < 5; b++) {
        async_qh->buf_ptr[b] = 0u;
    }

    volatile uint32_t* periodic_base_reg = (volatile uint32_t*)(op_base + 0x14u);
    volatile uint32_t* async_addr_reg    = (volatile uint32_t*)(op_base + 0x18u);
    volatile uint32_t* usbcmd_reg        = (volatile uint32_t*)(op_base + 0x00u);
    volatile uint32_t* usbsts_reg        = (volatile uint32_t*)(op_base + 0x04u);

    *periodic_base_reg = (uint32_t)frame_list;
    *async_addr_reg    = (uint32_t)async_qh;
    *usbcmd_reg       |= EHCI_USBCMD_ASYNC_EN | (1u << 4);

    uint32_t timeout = 1000000u;
    while (!(*usbsts_reg & EHCI_USBSTS_ASYNC_ST) && timeout > 0u) {
        timeout--;
    }

    g_kapi       = kapi;
    g_op_base    = op_base;
    g_async_qh   = async_qh;
    g_frame_list = frame_list;

    kapi->printk("[EHCI-DMA] frame_list=%x async_qh=%x PERIODICBASE=%x ASYNCLISTADDR=%x USBSTS=%x\n",
                 (uint32_t)frame_list, (uint32_t)async_qh,
                 *periodic_base_reg, *async_addr_reg, *usbsts_reg);

    uint8_t next_addr = 1u;
    for (uint32_t i = 0; i < n_ports; i++) {
        uint32_t portsc = *(volatile uint32_t*)(op_base + 0x44u + (4u * i));
        if (portsc & EHCI_PORTSC_CCS) {
            ehci_enumerate_port(kapi, op_base, async_qh, i, next_addr);
            next_addr++;
        }
    }
}

static void ehci_reset_port(KernelAPI* kapi, uint32_t op_base, uint32_t port_idx) {
    if (!kapi || !kapi->printk || op_base == 0) return;

    volatile uint32_t* portsc_reg = (volatile uint32_t*)(op_base + 0x44u + (4u * port_idx));
    uint32_t val = *portsc_reg;

    if (!(val & EHCI_PORTSC_CCS)) {
        kapi->printk("[EHCI-PORT] port=%u bagli aygit yok (PORTSC=%x)\n", port_idx, val);
        return;
    }

    uint32_t base_val = val & ~EHCI_PORTSC_W1C_MASK;
    *portsc_reg = (base_val | EHCI_PORTSC_CSC | EHCI_PORTSC_PEDC) | EHCI_PORTSC_RESET;

    for (volatile uint32_t d = 0; d < 200000u; d++) {
    }

    *portsc_reg = (*portsc_reg & ~EHCI_PORTSC_W1C_MASK) & ~EHCI_PORTSC_RESET;

    uint32_t timeout = 1000000u;
    while ((*portsc_reg & EHCI_PORTSC_RESET) && timeout > 0u) {
        timeout--;
    }

    for (volatile uint32_t d = 0; d < 200000u; d++) {
    }

    uint32_t post_reset = *portsc_reg;
    (void)post_reset;

    kapi->printk("[EHCI-PORT] port=%u reset sonrasi PORTSC=%x PED=%u PO=%u\n",
                 port_idx, *portsc_reg,
                 (*portsc_reg & EHCI_PORTSC_PED) ? 1u : 0u,
                 (*portsc_reg & EHCI_PORTSC_PO) ? 1u : 0u);
}

static int ehci_reset_and_start(KernelAPI* kapi, uint32_t op_base) {
    if (!kapi || !kapi->printk || op_base == 0) return -1;

    volatile uint32_t* usbcmd_reg     = (volatile uint32_t*)(op_base + 0x00u);
    volatile uint32_t* usbsts_reg     = (volatile uint32_t*)(op_base + 0x04u);
    volatile uint32_t* usbintr_reg    = (volatile uint32_t*)(op_base + 0x08u);
    volatile uint32_t* configflag_reg = (volatile uint32_t*)(op_base + 0x40u);

    *usbintr_reg = 0u;
    *usbcmd_reg |= EHCI_USBCMD_HCRESET;

    uint32_t timeout = 1000000u;
    while ((*usbcmd_reg & EHCI_USBCMD_HCRESET) && timeout > 0u) {
        timeout--;
    }

    if (*usbcmd_reg & EHCI_USBCMD_HCRESET) {
        kapi->printk("[EHCI-INIT] HATA: HCRESET zaman asimi!\n");
        return -1;
    }

    *configflag_reg = 1u;
    *usbcmd_reg |= EHCI_USBCMD_RUN_STOP;

    timeout = 1000000u;
    while ((*usbsts_reg & EHCI_USBSTS_HCHALTED) && timeout > 0u) {
        timeout--;
    }

    kapi->printk("[EHCI-INIT] Reset tamam. USBCMD=%x USBSTS=%x CONFIGFLAG=%x\n",
                 *usbcmd_reg, *usbsts_reg, *configflag_reg);
    return 0;
}

static void ehci_inspect_mmio(KernelAPI* kapi, uint32_t bar0_base) {
    if (!kapi || !kapi->printk || bar0_base == 0) return;

    volatile uint8_t* cap_base = (volatile uint8_t*)bar0_base;
    uint8_t cap_length = cap_base[0x00];
    uint16_t hci_version = *(volatile uint16_t*)(bar0_base + 0x02);
    uint32_t hcsparams = *(volatile uint32_t*)(bar0_base + 0x04);
    uint32_t n_ports = hcsparams & 0x0Fu;

    uint32_t op_base = bar0_base + (uint32_t)cap_length;
    uint32_t usbcmd = *(volatile uint32_t*)(op_base + 0x00);
    uint32_t usbsts = *(volatile uint32_t*)(op_base + 0x04);

    kapi->printk("[EHCI-MMIO] CAPLENGTH=%x HCIVERSION=%x HCSPARAMS=%x N_PORTS=%u\n",
                 (uint32_t)cap_length, (uint32_t)hci_version, hcsparams, n_ports);
    kapi->printk("[EHCI-MMIO] OP_BASE=%x USBCMD=%x USBSTS=%x\n",
                 op_base, usbcmd, usbsts);

    for (uint32_t i = 0; i < n_ports; i++) {
        uint32_t portsc = *(volatile uint32_t*)(op_base + 0x44u + (4u * i));
        kapi->printk("[EHCI-MMIO] PORT[%u] PORTSC=%x\n", i, portsc);
    }

    if (ehci_reset_and_start(kapi, op_base) == 0) {
        for (uint32_t i = 0; i < n_ports; i++) {
            uint32_t portsc = *(volatile uint32_t*)(op_base + 0x44u + (4u * i));
            kapi->printk("[EHCI-MMIO] AFTER START PORT[%u] PORTSC=%x\n", i, portsc);
            if (portsc & EHCI_PORTSC_CCS) {
                ehci_reset_port(kapi, op_base, i);
            }
        }

        ehci_setup_schedules(kapi, op_base, n_ports);
    }
}

static void ehci_scan_pci(KernelAPI* kapi) {
    if (!kapi || !kapi->printk || !kapi->pci_read32) return;

    kapi->printk("[EHCI-PCI] PCI taramasi basliyor...\n");

    uint32_t test_id = kapi->pci_read32(0, 0, 0, 0x00);
    kapi->printk("[EHCI-PCI] test 0:0.0 id=%x\n", test_id);

    int found_ehci = 0;

    for (uint16_t bus = 0; bus < 256; bus++) {
        for (uint8_t slot = 0; slot < 32; slot++) {
            for (uint8_t func = 0; func < 8; func++) {
                uint32_t id = kapi->pci_read32((uint8_t)bus, slot, func, 0x00);
                uint16_t vendor = (uint16_t)(id & 0xFFFFu);
                if (vendor == 0xFFFFu) {
                    if (func == 0) break;
                    continue;
                }

                uint16_t device = (uint16_t)((id >> 16) & 0xFFFFu);
                uint32_t class_reg = kapi->pci_read32((uint8_t)bus, slot, func, 0x08);
                uint8_t base_class = (uint8_t)((class_reg >> 24) & 0xFFu);
                uint8_t sub_class  = (uint8_t)((class_reg >> 16) & 0xFFu);
                uint8_t prog_if    = (uint8_t)((class_reg >> 8) & 0xFFu);

                kapi->printk("[EHCI-PCI] %x:%x.%x vid=%x did=%x class=%x sub=%x progif=%x\n",
                             (uint32_t)bus, (uint32_t)slot, (uint32_t)func,
                             (uint32_t)vendor, (uint32_t)device,
                             (uint32_t)base_class, (uint32_t)sub_class, (uint32_t)prog_if);

                if (base_class == 0x0Cu && sub_class == 0x03u && prog_if == 0x20u) {
                    if (kapi->pci_write32) {
                        uint32_t cmd_status = kapi->pci_read32((uint8_t)bus, slot, func, 0x04);
                        uint16_t cmd = (uint16_t)(cmd_status & 0xFFFFu);
                        if ((cmd & 0x0006u) != 0x0006u) {
                            cmd |= 0x0006u;
                            kapi->pci_write32((uint8_t)bus, slot, func, 0x04,
                                              (cmd_status & 0xFFFF0000u) | cmd);
                        }
                    }

                    uint32_t bar0 = kapi->pci_read32((uint8_t)bus, slot, func, 0x10);
                    uint32_t bar0_base = bar0 & ~0xFu;

                    kapi->printk("[EHCI-PCI] EHCI bulundu! %x:%x.%x BAR0_raw=%x base=%x\n",
                                 (uint32_t)bus, (uint32_t)slot, (uint32_t)func,
                                 bar0, bar0_base);

                    ehci_inspect_mmio(kapi, bar0_base);
                    found_ehci = 1;
                }

                if (func == 0) {
                    uint32_t hdr = kapi->pci_read32((uint8_t)bus, slot, func, 0x0C);
                    uint8_t hdr_type = (uint8_t)((hdr >> 16) & 0xFFu);
                    if ((hdr_type & 0x80u) == 0) break;
                }
            }
        }
    }

    if (!found_ehci) {
        kapi->printk("[EHCI-PCI] EHCI (0x0C0320) aygiti bulunamadi.\n");
    }
}

static int my_driver_read(void* buffer, uint32_t size) {
    static uint32_t poll_dbg_cnt = 0u;

    static int seen_first_read = 0;

    if (!g_kapi || !g_async_qh || g_op_base == 0u) {
        return 0;
    }

    if (!seen_first_read && g_kapi->printk) {
        seen_first_read = 1;
        g_kapi->printk("[EHCI-READ-1] kbd_ready=%d mouse_ready=%d msc_count=%u size=%u\n",
                       g_kbd_ready, g_mouse_ready, ehci_msc_get_count(), size);
    }

    if ((poll_dbg_cnt++ % 2000u) == 0u && g_kapi->printk) {
        #if EHCI_DEBUG_MODE == 1
        g_kapi->printk("[EHCI-READ] enter ready=%d cnt=%u\n", g_mouse_ready, poll_dbg_cnt);
        #endif
    }

    if (g_mouse_ready && (poll_dbg_cnt & 3u) == 0u) {
        (void)ehci_mouse_poll_once(g_kapi, g_op_base, g_async_qh, &g_mouse);
    }

    if (!buffer || size == 0u || !g_kbd_ready) {
        return 0;
    }

    uint8_t prev_rep[8];
    for (int i = 0; i < 8; i++) {
        prev_rep[i] = g_kbd.prev_report[i];
    }

    uint8_t rep[8];
    int rc = ehci_kbd_poll_once(g_kapi, g_op_base, g_async_qh, &g_kbd, rep);
    if (rc != 0) {
        if (rc < 0) {
            static uint32_t kbd_err_cnt = 0u;
            if ((kbd_err_cnt++ % 5000u) == 0u && g_kapi->printk) {
                g_kapi->printk("[EHCI-KBD-RC] rc=%d\n", rc);
            }
        }
        return 0;
    }

    char ch = kbd_decode_report_char(rep, prev_rep);

    if (ch == 0 && g_held_usage != 0u) {
        int still_held = 0;
        for (int idx = 2; idx < 8; idx++) {
            if (rep[idx] == g_held_usage) {
                still_held = 1;
                break;
            }
        }
        if (still_held) {
            g_repeat_ticks++;
            if (g_repeat_ticks >= 25u) {
                g_repeat_ticks = 12u;
                ch = kbd_usage_to_char(g_held_usage, rep[0]);
            }
        } else {
            g_held_usage = 0u;
            g_repeat_ticks = 0u;
        }
    }

    if (ch != 0) {
        if (g_kapi && g_kapi->printk) {
            const char* ts = kbd_get_timestamp();
            g_kapi->printk("[KBD-T] [%s] ch=%c (0x%x)\n",
                           ts, (unsigned char)ch, (uint32_t)(uint8_t)ch);
        }
        ((char*)buffer)[0] = ch;
        return 1;
    }
    return 0;
}

static int my_driver_write(const void* buffer, uint32_t size) {
    (void)buffer;
    (void)size;
    return 0;
}

static void ehci_buf_append(char* dst, uint32_t max_size, uint32_t* pos, const char* s) {
    if (!dst || !pos || !s || max_size == 0u) return;
    while (*s && (*pos + 1u) < max_size) {
        dst[*pos] = *s++;
        (*pos)++;
    }
    dst[*pos] = '\0';
}

static void ehci_buf_append_uint(char* dst, uint32_t max_size, uint32_t* pos, uint32_t val) {
    char tmp[16];
    int n = 0;
    if (val == 0u) {
        tmp[n++] = '0';
    } else {
        while (val > 0u && n < 15) {
            tmp[n++] = (char)('0' + (val % 10u));
            val /= 10u;
        }
    }
    while (n > 0) {
        ehci_buf_append(dst, max_size, pos, (const char[]){ tmp[--n], '\0' });
    }
}

static void ehci_buf_append_hex16(char* dst, uint32_t max_size, uint32_t* pos, uint16_t val) {
    static const char hex[] = "0123456789abcdef";
    char tmp[5];
    tmp[0] = hex[(val >> 12) & 0xFu];
    tmp[1] = hex[(val >> 8)  & 0xFu];
    tmp[2] = hex[(val >> 4)  & 0xFu];
    tmp[3] = hex[val & 0xFu];
    tmp[4] = '\0';
    ehci_buf_append(dst, max_size, pos, tmp);
}

static int ehci_format_usb_devs(char* out, uint32_t max_size) {
    if (!out || max_size == 0u) return -1;
    uint32_t pos = 0u;
    out[0] = '\0';

    for (uint32_t i = 0u; i < g_usb_dev_count; i++) {
        const ehci_usb_dev_info_t* d = &g_usb_devs[i];
        if (!d->active) continue;
        ehci_buf_append(out, max_size, &pos, "addr=");
        ehci_buf_append_uint(out, max_size, &pos, d->dev_addr);
        ehci_buf_append(out, max_size, &pos, " ");
        ehci_buf_append_hex16(out, max_size, &pos, d->vid);
        ehci_buf_append(out, max_size, &pos, ":");
        ehci_buf_append_hex16(out, max_size, &pos, d->pid);
        ehci_buf_append(out, max_size, &pos, " class=");
        ehci_buf_append_hex16(out, max_size, &pos, d->if_class);
        ehci_buf_append(out, max_size, &pos, " ep_in=");
        ehci_buf_append_uint(out, max_size, &pos, d->ep_in);
        ehci_buf_append(out, max_size, &pos, " ep_out=");
        ehci_buf_append_uint(out, max_size, &pos, d->ep_out);
        ehci_buf_append(out, max_size, &pos, "\n");
    }
    return (int)pos;
}

static int ehci_format_msc_list(char* out, uint32_t max_size) {
    if (!out || max_size == 0u) return -1;
    uint32_t pos = 0u;
    out[0] = '\0';

    uint32_t cnt = ehci_msc_get_count();
    for (uint32_t i = 0u; i < cnt; i++) {
        ehci_msc_info_t info;
        if (ehci_msc_get_info(i, &info) != 0 || !info.active) continue;
        ehci_buf_append(out, max_size, &pos, "msc");
        ehci_buf_append_uint(out, max_size, &pos, i);
        ehci_buf_append(out, max_size, &pos, " addr=");
        ehci_buf_append_uint(out, max_size, &pos, info.dev_addr);
        ehci_buf_append(out, max_size, &pos, " vendor='");
        ehci_buf_append(out, max_size, &pos, info.vendor);
        ehci_buf_append(out, max_size, &pos, "' product='");
        ehci_buf_append(out, max_size, &pos, info.product);
        ehci_buf_append(out, max_size, &pos, "' last_lba=");
        ehci_buf_append_uint(out, max_size, &pos, info.last_lba);
        ehci_buf_append(out, max_size, &pos, " blk=");
        ehci_buf_append_uint(out, max_size, &pos, info.blk_size);
        ehci_buf_append(out, max_size, &pos, "\n");
    }
    return (int)pos;
}

static int ehci_string_equal(const char* left, const char* right) {
    if (!left || !right) return 0;
    while (*left && *left == *right) {
        left++;
        right++;
    }
    return *left == *right;
}

static int my_driver_control(const char* command, void* arg, uint32_t arg_size) {
    if (!command || !arg) return -1;

    if (ehci_string_equal(command, "usb_mouse_set_bounds")) {
        if (arg_size < sizeof(int32_t) * 2u || !g_mouse_ready) return -1;
        const int32_t* bounds = (const int32_t*)arg;
        return ehci_mouse_set_bounds(&g_mouse, bounds[0], bounds[1]);
    }

    if (ehci_string_equal(command, "getMousePositionX") ||
        ehci_string_equal(command, "getMousePositionY") ||
        ehci_string_equal(command, "getMouseButtons") ||
        ehci_string_equal(command, "usb_mouse_state")) {
        if (!g_mouse_ready || !g_kapi || !g_async_qh || g_op_base == 0u) return -1;
        (void)ehci_mouse_poll_once(g_kapi, g_op_base, g_async_qh, &g_mouse);

        if (ehci_string_equal(command, "usb_mouse_state")) {
            if (arg_size < sizeof(int32_t) * 3u) return -1;
            int32_t* state = (int32_t*)arg;
            state[0] = g_mouse.x;
            state[1] = g_mouse.y;
            state[2] = (int32_t)g_mouse.buttons;
            return 0;
        }

        if (arg_size < sizeof(int32_t)) return -1;
        int32_t* value = (int32_t*)arg;
        if (ehci_string_equal(command, "getMousePositionX")) {
            *value = g_mouse.x;
        } else if (ehci_string_equal(command, "getMousePositionY")) {
            *value = g_mouse.y;
        } else {
            *value = (int32_t)g_mouse.buttons;
        }
        return 0;
    }

    if (ehci_string_equal(command, "usb_find_dev")) {
        if (arg_size < sizeof(ehci_usb_find_req_t)) return -1;
        return ehci_find_usb_device((ehci_usb_find_req_t*)arg);
    }

    if (ehci_string_equal(command, "usb_ctrl")) {
        if (arg_size < sizeof(ehci_usb_ctrl_req_t)) return -1;
        ehci_usb_ctrl_req_t* req = (ehci_usb_ctrl_req_t*)arg;
        return ehci_run_control_transfer(g_kapi, g_op_base, g_async_qh, 0u,
                                         req->dev_addr, req->max_pkt, &req->setup,
                                         req->data_buf, req->data_len, req->is_in);
    }

    if (ehci_string_equal(command, "usb_bulk")) {
        if (arg_size < sizeof(ehci_usb_bulk_req_t)) return -1;
        ehci_usb_bulk_req_t* req = (ehci_usb_bulk_req_t*)arg;
        return ehci_run_bulk_transfer(g_kapi, g_op_base, g_async_qh,
                                      req->dev_addr, req->ep_num, req->max_pkt,
                                      req->is_in, req->buf, req->len, req->toggle);
    }

    if (ehci_string_equal(command, "usb_msc_count")) {
        if (arg_size < sizeof(uint32_t)) return -1;
        *(uint32_t*)arg = ehci_msc_get_count();
        return 0;
    }

    if (ehci_string_equal(command, "usb_msc_info")) {
        if (arg_size < sizeof(ehci_msc_info_req_t)) return -1;
        ehci_msc_info_req_t* req = (ehci_msc_info_req_t*)arg;
        return ehci_msc_get_info(req->dev_idx, &req->out_info);
    }

    if (ehci_string_equal(command, "usb_msc_read")) {
        if (arg_size < sizeof(ehci_msc_rw_req_t)) return -1;
        ehci_msc_rw_req_t* req = (ehci_msc_rw_req_t*)arg;
        if (!req->buf || req->blocks == 0u) return -1;
        return ehci_msc_read10(req->dev_idx, req->lba, req->blocks, req->buf);
    }

    if (ehci_string_equal(command, "usb_msc_write")) {
        if (arg_size < sizeof(ehci_msc_rw_req_t)) return -1;
        ehci_msc_rw_req_t* req = (ehci_msc_rw_req_t*)arg;
        if (!req->buf || req->blocks == 0u) return -1;
        return ehci_msc_write10(req->dev_idx, req->lba, req->blocks, req->buf);
    }

    if (ehci_string_equal(command, "usb_devs")) {
        return ehci_format_usb_devs((char*)arg, arg_size);
    }

    if (ehci_string_equal(command, "usb_msc_list")) {
        return ehci_format_msc_list((char*)arg, arg_size);
    }

    return -1;
}

int driver_init(KernelAPI* kapi, KDF_Operations* ops) {
    if (kapi && kapi->printk) {
        kapi->printk("[EHCI-BUILD] %s %s\n", __DATE__, __TIME__);
        kapi->printk("EHCI surucusu baslatildi\n");
        kapi->printk("[EHCI-DBG-CFG] EHCI=%d KBD=%d MOUSE=%d\n",
                     EHCI_DEBUG_MODE, KBD_DEBUG_MODE, MOUSE_DEBUG_MODE);
    }

    if (ops) {
        ops->read = my_driver_read;
        ops->write = my_driver_write;
        ops->control = my_driver_control;
        if (kapi && kapi->printk) {
            kapi->printk("[EHCI-OPS] ops=%p read=%p fn_read=%p\n",
                         (void*)ops, (void*)ops->read, (void*)my_driver_read);
        }
    } else if (kapi && kapi->printk) {
        kapi->printk("[EHCI-OPS] UYARI: ops NULL geldi!\n");
    }

    ehci_scan_pci(kapi);
    return 1;
}

void driver_exit(void) {
}