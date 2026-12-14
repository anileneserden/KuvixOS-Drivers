#include <stdint.h>
#include <kernel/kdf.h>
#include "usb/ehci_usb.h"

#define EHCI_MSC_MAX_DEVICES   4u
#define EHCI_MSC_CBW_SIG       0x43425355u /* "USBC" */
#define EHCI_MSC_CSW_SIG       0x53425355u /* "USBS" */

#define SCSI_CMD_INQUIRY       0x12u
#define SCSI_CMD_READ_CAP10    0x25u
#define SCSI_CMD_READ10        0x28u
#define SCSI_CMD_WRITE10       0x2Au

typedef struct {
    uint8_t  active;
    uint8_t  dev_addr;
    uint8_t  ep_in;
    uint8_t  ep_out;
    uint16_t bulk_mps;
    uint8_t  toggle_in;
    uint8_t  toggle_out;
    uint32_t last_lba;
    uint32_t blk_size;
    char     vendor[9];
    char     product[17];
} ehci_msc_dev_t;

static KernelAPI*     g_msc_kapi    = 0;
static uint32_t       g_msc_op_base = 0u;
static ehci_qh_t*     g_msc_async   = 0;
static ehci_msc_dev_t g_msc_devs[EHCI_MSC_MAX_DEVICES];
static uint32_t       g_msc_count   = 0u;
static uint32_t       g_msc_tag     = 1u;

static void msc_memzero(void* dst, uint32_t len) {
    uint8_t* p = (uint8_t*)dst;
    for (uint32_t i = 0u; i < len; i++) {
        p[i] = 0u;
    }
}

static void msc_copy_trim(char* dst, const uint8_t* src, uint32_t len) {
    uint32_t i = 0u;
    while (i < len) {
        dst[i] = (char)src[i];
        i++;
    }
    dst[len] = '\0';
    while (len > 0u && (dst[len - 1u] == ' ' || dst[len - 1u] == '\0')) {
        dst[len - 1u] = '\0';
        len--;
    }
}

static uint32_t msc_be32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24)
         | ((uint32_t)p[1] << 16)
         | ((uint32_t)p[2] << 8)
         |  (uint32_t)p[3];
}

static void msc_write_be32(uint8_t* p, uint32_t val) {
    p[0] = (uint8_t)((val >> 24) & 0xFFu);
    p[1] = (uint8_t)((val >> 16) & 0xFFu);
    p[2] = (uint8_t)((val >> 8)  & 0xFFu);
    p[3] = (uint8_t)( val        & 0xFFu);
}

static void msc_write_be16(uint8_t* p, uint16_t val) {
    p[0] = (uint8_t)((val >> 8) & 0xFFu);
    p[1] = (uint8_t)( val       & 0xFFu);
}

static int ehci_msc_scsi_exec(ehci_msc_dev_t* dev,
                               const uint8_t* cdb, uint8_t cdb_len,
                               uint8_t is_in, void* data_buf, uint32_t data_len,
                               uint8_t* out_csw_status) {
    if (!dev || !dev->active || !g_msc_kapi || !g_msc_async || g_msc_op_base == 0u) {
        return -1;
    }
    if (!cdb || cdb_len == 0u || cdb_len > 16u) {
        return -1;
    }

    usb_msc_cbw_t cbw;
    msc_memzero(&cbw, sizeof(cbw));
    cbw.dCBWSignature          = EHCI_MSC_CBW_SIG;
    cbw.dCBWTag                = g_msc_tag++;
    cbw.dCBWDataTransferLength = data_len;
    cbw.bmCBWFlags             = (data_len > 0u && is_in) ? 0x80u : 0x00u;
    cbw.bCBWLUN                = 0u;
    cbw.bCBWCBLength           = cdb_len;
    for (uint8_t i = 0u; i < cdb_len; i++) {
        cbw.CBWCB[i] = cdb[i];
    }

    int rc_cbw = ehci_run_bulk_transfer(g_msc_kapi, g_msc_op_base, g_msc_async,
                                        dev->dev_addr, dev->ep_out, dev->bulk_mps,
                                        0u, &cbw, sizeof(cbw), &dev->toggle_out);
    if (rc_cbw != 0) {
        if (g_msc_kapi->printk) {
            g_msc_kapi->printk("[EHCI-MSC-ERR] cmd=%x CBW rc=%d addr=%u ep_out=%u\n",
                               (uint32_t)cdb[0], rc_cbw, (uint32_t)dev->dev_addr, (uint32_t)dev->ep_out);
        }
        return -1;
    }

    int rc_data = 0;
    if (data_len > 0u && data_buf) {
        rc_data = ehci_run_bulk_transfer(g_msc_kapi, g_msc_op_base, g_msc_async,
                                         dev->dev_addr,
                                         is_in ? dev->ep_in : dev->ep_out,
                                         dev->bulk_mps,
                                         is_in, data_buf, data_len,
                                         is_in ? &dev->toggle_in : &dev->toggle_out);
        if (rc_data != 0) {
            if (g_msc_kapi->printk) {
                g_msc_kapi->printk("[EHCI-MSC-ERR] cmd=%x DATA rc=%d is_in=%u len=%u\n",
                                   (uint32_t)cdb[0], rc_data, (uint32_t)is_in, data_len);
            }
            return -1;
        }
    }

    usb_msc_csw_t csw;
    msc_memzero(&csw, sizeof(csw));
    int rc_csw = ehci_run_bulk_transfer(g_msc_kapi, g_msc_op_base, g_msc_async,
                                        dev->dev_addr, dev->ep_in, dev->bulk_mps,
                                        1u, &csw, sizeof(csw), &dev->toggle_in);
    if (rc_csw != 0 || csw.dCSWSignature != EHCI_MSC_CSW_SIG) {
        if (g_msc_kapi->printk) {
            g_msc_kapi->printk("[EHCI-MSC-ERR] cmd=%x CSW rc=%d sig=%x status=%u res=%u\n",
                               (uint32_t)cdb[0], rc_csw, csw.dCSWSignature,
                               (uint32_t)csw.bCSWStatus, csw.dCSWDataResidue);
        }
        return -1;
    }

    if (g_msc_kapi->printk) {
        g_msc_kapi->printk("[EHCI-MSC-DBG] cmd=%x rc(cbw=%d,data=%d,csw=%d) st=%u res=%u\n",
                           (uint32_t)cdb[0], rc_cbw, rc_data, rc_csw,
                           (uint32_t)csw.bCSWStatus, csw.dCSWDataResidue);
    }

    if (out_csw_status) {
        *out_csw_status = csw.bCSWStatus;
    }
    return (csw.bCSWStatus == 0u) ? 0 : -1;
}

int ehci_msc_init(KernelAPI* kapi, uint32_t op_base, ehci_qh_t* async_qh,
                  uint8_t dev_addr, uint8_t ep_in, uint8_t ep_out, uint16_t bulk_mps) {
    if (!kapi || !async_qh || op_base == 0u || ep_in == 0u || ep_out == 0u) {
        return -1;
    }
    if (g_msc_count >= EHCI_MSC_MAX_DEVICES) {
        return -1;
    }

    g_msc_kapi    = kapi;
    g_msc_op_base = op_base;
    g_msc_async   = async_qh;

    uint32_t idx = g_msc_count;
    ehci_msc_dev_t* dev = &g_msc_devs[idx];
    msc_memzero(dev, sizeof(*dev));
    dev->active     = 1u;
    dev->dev_addr   = dev_addr;
    dev->ep_in      = ep_in;
    dev->ep_out     = ep_out;
    dev->bulk_mps   = (bulk_mps > 0u) ? bulk_mps : 512u;
    dev->blk_size   = 512u;
    dev->toggle_in  = 0u;
    dev->toggle_out = 0u;

    uint8_t inq[36];
    msc_memzero(inq, sizeof(inq));
    uint8_t cdb_inq[6] = { SCSI_CMD_INQUIRY, 0u, 0u, 0u, 36u, 0u };
    uint8_t st = 0u;
    int rc_inq = ehci_msc_scsi_exec(dev, cdb_inq, sizeof(cdb_inq), 1u, inq, sizeof(inq), &st);
    if (kapi->printk) {
        kapi->printk("[EHCI-MSC-INQ] rc=%d st=%u b0..15: %x %x %x %x %x %x %x %x %x %x %x %x %x %x %x %x\n",
                     rc_inq, (uint32_t)st,
                     inq[0], inq[1], inq[2], inq[3], inq[4], inq[5], inq[6], inq[7],
                     inq[8], inq[9], inq[10], inq[11], inq[12], inq[13], inq[14], inq[15]);
    }
    if (rc_inq == 0) {
        msc_copy_trim(dev->vendor, &inq[8], 8u);
        msc_copy_trim(dev->product, &inq[16], 16u);
    }

    uint8_t cap[8];
    msc_memzero(cap, sizeof(cap));
    uint8_t cdb_cap[10] = { SCSI_CMD_READ_CAP10, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u };
    int rc_cap = ehci_msc_scsi_exec(dev, cdb_cap, sizeof(cdb_cap), 1u, cap, sizeof(cap), &st);
    if (kapi->printk) {
        kapi->printk("[EHCI-MSC-CAP] rc=%d st=%u cap[0..7]: %x %x %x %x %x %x %x %x\n",
                     rc_cap, (uint32_t)st,
                     cap[0], cap[1], cap[2], cap[3], cap[4], cap[5], cap[6], cap[7]);
    }
    if (rc_cap == 0) {
        uint32_t parsed_blk = msc_be32(&cap[4]);
        dev->last_lba = msc_be32(&cap[0]);
        dev->blk_size = (parsed_blk > 0u) ? parsed_blk : 512u;
    }

    g_msc_count++;
    if (kapi->printk) {
        kapi->printk("[EHCI-MSC] idx=%u addr=%u vendor='%s' product='%s' last_lba=%u blk=%u\n",
                     idx, (uint32_t)dev_addr, dev->vendor, dev->product,
                     dev->last_lba, dev->blk_size);
    }
    return (int)idx;
}

int ehci_msc_read10(uint32_t dev_idx, uint32_t lba, uint16_t blocks, void* out_buf) {
    if (dev_idx >= g_msc_count || !out_buf || blocks == 0u) {
        return -1;
    }
    ehci_msc_dev_t* dev = &g_msc_devs[dev_idx];
    uint8_t cdb[10];
    msc_memzero(cdb, sizeof(cdb));
    cdb[0] = SCSI_CMD_READ10;
    msc_write_be32(&cdb[2], lba);
    msc_write_be16(&cdb[7], blocks);

    uint8_t st = 0u;
    return ehci_msc_scsi_exec(dev, cdb, sizeof(cdb), 1u,
                              out_buf, (uint32_t)blocks * dev->blk_size, &st);
}

int ehci_msc_write10(uint32_t dev_idx, uint32_t lba, uint16_t blocks, const void* in_buf) {
    if (dev_idx >= g_msc_count || !in_buf || blocks == 0u) {
        return -1;
    }
    ehci_msc_dev_t* dev = &g_msc_devs[dev_idx];
    uint8_t cdb[10];
    msc_memzero(cdb, sizeof(cdb));
    cdb[0] = SCSI_CMD_WRITE10;
    msc_write_be32(&cdb[2], lba);
    msc_write_be16(&cdb[7], blocks);

    uint8_t st = 0u;
    return ehci_msc_scsi_exec(dev, cdb, sizeof(cdb), 0u,
                              (void*)in_buf, (uint32_t)blocks * dev->blk_size, &st);
}

uint32_t ehci_msc_get_count(void) {
    return g_msc_count;
}

int ehci_msc_get_info(uint32_t dev_idx, ehci_msc_info_t* out_info) {
    if (!out_info || dev_idx >= g_msc_count) {
        return -1;
    }
    const ehci_msc_dev_t* dev = &g_msc_devs[dev_idx];
    if (!dev->active) {
        return -1;
    }

    out_info->active   = dev->active;
    out_info->dev_addr = dev->dev_addr;
    out_info->last_lba = dev->last_lba;
    out_info->blk_size = dev->blk_size;

    for (uint32_t i = 0u; i < sizeof(out_info->vendor); i++) {
        out_info->vendor[i] = dev->vendor[i];
    }
    for (uint32_t i = 0u; i < sizeof(out_info->product); i++) {
        out_info->product[i] = dev->product[i];
    }
    return 0;
}