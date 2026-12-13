#include <stdint.h>
#include <kernel/kdf.h>
#include "usb/ehci_usb.h"

typedef int (*ehci_control_fn_t)(const char* command, void* arg, uint32_t arg_size);

static KernelAPI*          g_kapi      = 0;
static ehci_control_fn_t   g_ehci_ctrl = 0;
static ehci_usb_dev_info_t g_rtl_dev;
static int                 g_rtl_found = 0;

#define RTL_LOG(...) do { if (g_kapi && g_kapi->printk) g_kapi->printk(__VA_ARGS__); } while (0)

static void rtl_zero(void* dst, uint32_t len) {
    uint8_t* p = (uint8_t*)dst;
    for (uint32_t i = 0u; i < len; i++) {
        p[i] = 0u;
    }
}

static void rtl_delay(uint32_t loops) {
    for (volatile uint32_t i = 0u; i < loops; i++) {
    }
}

static int rtl_find_device(uint16_t vid, uint16_t pid) {
    if (!g_ehci_ctrl) {
        RTL_LOG("[RTL-DBG] find_dev: g_ehci_ctrl NULL\n");
        return -1;
    }

    ehci_usb_find_req_t req;
    rtl_zero(&req, sizeof(req));
    req.vid = vid;
    req.pid = pid;
    req.if_class = -1;

    RTL_LOG("[RTL-DBG] usb_find_dev cagiriliyor (vid=%x pid=%x sz=%u)\n",
            (uint32_t)vid, (uint32_t)pid, (uint32_t)sizeof(req));

    int rc = g_ehci_ctrl("usb_find_dev", &req, sizeof(req));

    RTL_LOG("[RTL-DBG] usb_find_dev dondu rc=%d\n", rc);

    if (rc == 0) {
        g_rtl_dev = req.out_dev;
        g_rtl_found = 1;
        RTL_LOG("[RTL8192EU] cihaz bulundu! addr=%u vid=%x pid=%x ep_in=%u ep_out=%u mps=%u\n",
                (uint32_t)g_rtl_dev.dev_addr, (uint32_t)g_rtl_dev.vid,
                (uint32_t)g_rtl_dev.pid, (uint32_t)g_rtl_dev.ep_in,
                (uint32_t)g_rtl_dev.ep_out, (uint32_t)g_rtl_dev.bulk_mps);
        return 0;
    }

    RTL_LOG("[RTL8192EU] cihaz bulunamadi (vid=%x pid=%x)\n", (uint32_t)vid, (uint32_t)pid);
    return -1;
}

static int rtl_ctrl_read8(uint16_t reg_addr, uint8_t* out_val) {
    if (!g_ehci_ctrl || !g_rtl_found || !out_val) {
        RTL_LOG("[RTL-DBG] ctrl_read8 gecersiz parametre\n");
        return -1;
    }

    uint8_t val = 0u;
    ehci_usb_ctrl_req_t r;
    rtl_zero(&r, sizeof(r));

    r.dev_addr          = g_rtl_dev.dev_addr;
    r.max_pkt           = 64u;
    r.setup.bmRequestType = 0xC0u;
    r.setup.bRequest      = 0x05u;
    r.setup.wValue        = reg_addr;
    r.setup.wIndex        = 0x0000u;
    r.setup.wLength       = 1u;
    r.data_buf          = &val;
    r.data_len          = 1u;
    r.is_in             = 1u;

    RTL_LOG("[RTL-DBG] usb_ctrl read cagiriliyor (addr=%u reg=0x%04x sz=%u)\n",
            (uint32_t)r.dev_addr, (uint32_t)reg_addr, (uint32_t)sizeof(r));

    int rc = g_ehci_ctrl("usb_ctrl", &r, sizeof(r));

    RTL_LOG("[RTL-DBG] usb_ctrl read dondu rc=%d val=0x%02x\n", rc, (uint32_t)val);

    if (rc == 0) {
        *out_val = val;
    }
    return rc;
}

static int rtl_ctrl_write8(uint16_t reg_addr, uint8_t val) {
    if (!g_ehci_ctrl || !g_rtl_found) {
        RTL_LOG("[RTL-DBG] ctrl_write8 gecersiz parametre\n");
        return -1;
    }

    uint8_t wval = val;
    ehci_usb_ctrl_req_t r;
    rtl_zero(&r, sizeof(r));

    r.dev_addr          = g_rtl_dev.dev_addr;
    r.max_pkt           = 64u;
    r.setup.bmRequestType = 0x40u;
    r.setup.bRequest      = 0x05u;
    r.setup.wValue        = reg_addr;
    r.setup.wIndex        = 0x0000u;
    r.setup.wLength       = 1u;
    r.data_buf          = &wval;
    r.data_len          = 1u;
    r.is_in             = 0u;

    RTL_LOG("[RTL-DBG] usb_ctrl write cagiriliyor (addr=%u reg=0x%04x val=0x%02x sz=%u)\n",
            (uint32_t)r.dev_addr, (uint32_t)reg_addr, (uint32_t)wval, (uint32_t)sizeof(r));

    int rc = g_ehci_ctrl("usb_ctrl", &r, sizeof(r));

    RTL_LOG("[RTL-DBG] usb_ctrl write dondu rc=%d\n", rc);
    return rc;
}

static void rtl_dump_sys_regs(const char* tag) {
    static const uint16_t sys_regs[] = { 0x0000u, 0x0002u, 0x0004u, 0x0008u };
    for (uint32_t i = 0u; i < (uint32_t)(sizeof(sys_regs) / sizeof(sys_regs[0])); i++) {
        uint8_t reg_val = 0u;
        int r_rc = rtl_ctrl_read8(sys_regs[i], &reg_val);
        RTL_LOG("[RTL8192EU] [%s] reg 0x%04x read rc=%d val=0x%02x\n",
                tag, (uint32_t)sys_regs[i], r_rc, (uint32_t)reg_val);
    }
}

static int my_driver_read(void* buffer, uint32_t size) {
    (void)buffer;
    (void)size;
    return 0;
}

static int my_driver_write(const void* buffer, uint32_t size) {
    (void)buffer;
    (void)size;
    return 0;
}

static int my_driver_control(const char* command, void* arg, uint32_t arg_size) {
    (void)command;
    (void)arg;
    (void)arg_size;
    return 0;
}

int driver_init(KernelAPI* kapi, KDF_Operations* ops) {
    g_kapi = kapi;

    RTL_LOG("[RTL8192EU] surucu baslatiliyor...\n");

    if (ops) {
        ops->read = my_driver_read;
        ops->write = my_driver_write;
        ops->control = my_driver_control;
    }

    if (!g_kapi || !g_kapi->getDriverFunction) {
        RTL_LOG("[RTL8192EU] HATA: getDriverFunction bulunamadi!\n");
        return 1;
    }

    RTL_LOG("[RTL-DBG] ehci control aliniyor...\n");
    g_ehci_ctrl = (ehci_control_fn_t)g_kapi->getDriverFunction("ehci", "control");
    RTL_LOG("[RTL8192EU] ehci control addr=%p\n", (void*)g_ehci_ctrl);

    if (!g_ehci_ctrl) {
        RTL_LOG("[RTL8192EU] HATA: ehci control fonksiyonu alinamadi!\n");
        return 1;
    }

    RTL_LOG("[RTL-DBG] cihaz arama basliyor...\n");
    if (rtl_find_device(0x0BDAu, 0x818Bu) != 0) {
        (void)rtl_find_device(0x0BDAu, 0x0000u);
    }

    RTL_LOG("[RTL-DBG] g_rtl_found=%d\n", g_rtl_found);
    if (g_rtl_found) {
        rtl_dump_sys_regs("PRE-PWR");

        uint8_t aps = 0u;
        if (rtl_ctrl_read8(0x0004u, &aps) == 0) {
            uint8_t next_aps = (uint8_t)(aps | 0x04u);
            if (next_aps != aps) {
                (void)rtl_ctrl_write8(0x0004u, next_aps);
                rtl_delay(100000u);
            }
        }

        rtl_dump_sys_regs("POST-PWR");
    }

    RTL_LOG("[RTL-DBG] driver_init tamamlandi\n");
    return 1;
}

void driver_exit(void) {
    RTL_LOG("[RTL8192EU] surucu kaldiriliyor...\n");
}