#ifndef KUVIX_EHCI_USB_H
#define KUVIX_EHCI_USB_H

#include <stdint.h>
#include <kernel/kdf.h>

#define EHCI_DEBUG_MODE          0
#define KBD_DEBUG_MODE           0
#define MOUSE_DEBUG_MODE         0

#define EHCI_USBCMD_RUN_STOP (1u << 0)
#define EHCI_USBCMD_HCRESET  (1u << 1)
#define EHCI_USBCMD_ASYNC_EN (1u << 5)
#define EHCI_USBSTS_HCHALTED (1u << 12)
#define EHCI_USBSTS_ASYNC_ST (1u << 15)

#define EHCI_QH_EP_CHAR_DTC  (1u << 14)
#define EHCI_QH_EP_CHAR_H    (1u << 15)

#define EHCI_PORTSC_CCS      (1u << 0)
#define EHCI_PORTSC_CSC      (1u << 1)
#define EHCI_PORTSC_PED      (1u << 2)
#define EHCI_PORTSC_PEDC     (1u << 3)
#define EHCI_PORTSC_RESET    (1u << 8)
#define EHCI_PORTSC_PO       (1u << 13)
#define EHCI_PORTSC_W1C_MASK (EHCI_PORTSC_CSC | EHCI_PORTSC_PEDC)

#define EHCI_TERMINATE       (1u << 0)
#define EHCI_TYP_QH          (1u << 1)

#define EHCI_QTD_STATUS_ACTIVE   (1u << 7)
#define EHCI_QTD_STATUS_HALTED   (1u << 6)
#define EHCI_QTD_STATUS_BUF_ERR  (1u << 5)
#define EHCI_QTD_STATUS_BABBLE   (1u << 4)
#define EHCI_QTD_STATUS_XACTERR  (1u << 3)

#define EHCI_QTD_PID_OUT         0u
#define EHCI_QTD_PID_IN          1u
#define EHCI_QTD_PID_SETUP       2u

#define EHCI_MAX_USB_DEVICES     16u

typedef struct __attribute__((aligned(32))) {
    uint32_t horiz_link;
    uint32_t ep_char;
    uint32_t ep_caps;
    uint32_t cur_qtd;
    uint32_t next_qtd;
    uint32_t alt_next_qtd;
    uint32_t token;
    uint32_t buf_ptr[5];
} ehci_qh_t;

typedef struct __attribute__((aligned(32))) {
    uint32_t next_qtd;
    uint32_t alt_next_qtd;
    uint32_t token;
    uint32_t buf_ptr[5];
} ehci_qtd_t;

typedef struct __attribute__((packed)) {
    uint8_t  bmRequestType;
    uint8_t  bRequest;
    uint16_t wValue;
    uint16_t wIndex;
    uint16_t wLength;
} usb_setup_pkt_t;

typedef struct __attribute__((packed)) {
    uint32_t dCBWSignature;
    uint32_t dCBWTag;
    uint32_t dCBWDataTransferLength;
    uint8_t  bmCBWFlags;
    uint8_t  bCBWLUN;
    uint8_t  bCBWCBLength;
    uint8_t  CBWCB[16];
} usb_msc_cbw_t;

typedef struct __attribute__((packed)) {
    uint32_t dCSWSignature;
    uint32_t dCSWTag;
    uint32_t dCSWDataResidue;
    uint8_t  bCSWStatus;
} usb_msc_csw_t;

typedef struct {
    uint8_t  dev_addr;
    uint8_t  if_num;
    uint8_t  ep_in;
    uint16_t max_pkt;
    uint8_t  interval;
    uint8_t  toggle;
    uint8_t  prev_report[8];
} ehci_hid_kbd_t;

typedef struct {
    uint8_t  dev_addr;
    uint8_t  if_num;
    uint8_t  ep_in;
    uint16_t max_pkt;
    uint8_t  interval;
    uint8_t  toggle;
    int32_t  x;
    int32_t  y;
    int32_t  max_x;
    int32_t  max_y;
    int32_t  last_dx;
    int32_t  last_dy;
    uint8_t  buttons;
    uint8_t  prev_buttons;
    uint8_t  btn_pressed;
    uint8_t  btn_held;
    uint8_t  btn_released;
    uint32_t idle_poll_cnt;
    uint8_t  prev_report[4];
} ehci_hid_mouse_t;

/* Harici sürücüler (ör. rtl8192eu) için USB cihaz bilgisi */
typedef struct {
    uint8_t  active;
    uint8_t  dev_addr;
    uint16_t vid;
    uint16_t pid;
    uint8_t  dev_class;
    uint8_t  dev_subclass;
    uint8_t  dev_protocol;
    uint8_t  if_class;
    uint8_t  if_subclass;
    uint8_t  if_protocol;
    uint8_t  ep_in;
    uint8_t  ep_out;
    uint16_t bulk_mps;
} ehci_usb_dev_info_t;

/* USB Mass Storage aygıt özeti (lsblk / mount için) */
typedef struct {
    uint8_t  active;
    uint8_t  dev_addr;
    uint32_t last_lba;
    uint32_t blk_size;
    char     vendor[9];
    char     product[17];
} ehci_msc_info_t;

/* ops->control("usb_msc_info", arg, sizeof(ehci_msc_info_req_t)) */
typedef struct {
    uint32_t        dev_idx;
    ehci_msc_info_t out_info;
} ehci_msc_info_req_t;

/* ops->control("usb_msc_read" / "usb_msc_write", arg, sizeof(ehci_msc_rw_req_t)) */
typedef struct {
    uint32_t dev_idx;
    uint32_t lba;
    uint16_t blocks;
    void*    buf;
} ehci_msc_rw_req_t;

/* ops->control("usb_find_dev", arg, sizeof(ehci_usb_find_req_t)) */
typedef struct {
    uint16_t            vid;          /* 0 = herhangi bir VID */
    uint16_t            pid;          /* 0 = herhangi bir PID */
    int16_t             if_class;     /* -1 = herhangi bir sınıf */
    ehci_usb_dev_info_t out_dev;
} ehci_usb_find_req_t;

/* ops->control("usb_ctrl", arg, sizeof(ehci_usb_ctrl_req_t)) */
typedef struct {
    uint8_t         dev_addr;
    uint16_t        max_pkt;
    uint8_t         is_in;
    uint16_t        data_len;
    void*           data_buf;
    usb_setup_pkt_t setup;
} ehci_usb_ctrl_req_t;

/* ops->control("usb_bulk", arg, sizeof(ehci_usb_bulk_req_t)) */
typedef struct {
    uint8_t  dev_addr;
    uint8_t  ep_num;
    uint16_t max_pkt;
    uint8_t  is_in;
    uint32_t len;
    void*    buf;
    uint8_t* toggle;
} ehci_usb_bulk_req_t;

int ehci_run_control_transfer(KernelAPI* kapi, uint32_t op_base, ehci_qh_t* async_qh,
                              uint32_t port_idx,
                              uint8_t dev_addr, uint16_t max_pkt,
                              const usb_setup_pkt_t* req,
                              void* data_buf, uint16_t data_len, uint8_t is_in);

int ehci_run_bulk_transfer(KernelAPI* kapi, uint32_t op_base, ehci_qh_t* async_qh,
                           uint8_t dev_addr, uint8_t ep_num, uint16_t max_pkt,
                           uint8_t is_in, void* buf, uint32_t len, uint8_t* toggle);

int ehci_msc_init(KernelAPI* kapi, uint32_t op_base, ehci_qh_t* async_qh,
                  uint8_t dev_addr, uint8_t ep_in, uint8_t ep_out, uint16_t bulk_mps);

int ehci_msc_read10(uint32_t dev_idx, uint32_t lba, uint16_t blocks, void* out_buf);

int ehci_msc_write10(uint32_t dev_idx, uint32_t lba, uint16_t blocks, const void* in_buf);

uint32_t ehci_msc_get_count(void);

int ehci_msc_get_info(uint32_t dev_idx, ehci_msc_info_t* out_info);

int ehci_kbd_init(KernelAPI* kapi, uint32_t op_base, ehci_qh_t* async_qh,
                  ehci_hid_kbd_t* kbd);

int ehci_kbd_poll_once(KernelAPI* kapi, uint32_t op_base, ehci_qh_t* async_qh,
                       ehci_hid_kbd_t* kbd, uint8_t report_out[8]);

int ehci_mouse_init(KernelAPI* kapi, uint32_t op_base, ehci_qh_t* async_qh,
                    ehci_hid_mouse_t* mouse, int32_t screen_w, int32_t screen_h);

int ehci_mouse_poll_once(KernelAPI* kapi, uint32_t op_base, ehci_qh_t* async_qh,
                         ehci_hid_mouse_t* mouse);

int ehci_mouse_set_bounds(ehci_hid_mouse_t* mouse, int32_t width, int32_t height);

int ehci_mouse_get_pos(int32_t* out_x, int32_t* out_y, uint8_t* out_buttons);

#endif