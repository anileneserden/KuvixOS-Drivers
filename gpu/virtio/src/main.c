#include <stdint.h>
#include <stddef.h>
#include <kernel/kdf.h>

#define VIRTIO_VENDOR_ID          0x1AF4U
#define VIRTIO_GPU_DEV_ID_MIN     0x1050U
#define VIRTIO_GPU_DEV_ID_MAX     0x105FU

#define PCI_REG_ID                0x00U
#define PCI_REG_CMD_STATUS        0x04U
#define PCI_REG_CLASS_REV         0x08U
#define PCI_REG_HEADER_TYPE       0x0CU
#define PCI_REG_BAR0              0x10U
#define PCI_REG_CAP_PTR           0x34U

#define PCI_STATUS_CAP_LIST       0x0010U
#define PCI_CAP_ID_VNDR           0x09U

#define PCI_CMD_MEM               0x0002U
#define PCI_CMD_BUS_MASTER        0x0004U

#define VIRTIO_PCI_CAP_COMMON_CFG 1U
#define VIRTIO_PCI_CAP_NOTIFY_CFG 2U
#define VIRTIO_PCI_CAP_ISR_CFG    3U
#define VIRTIO_PCI_CAP_DEVICE_CFG 4U

#define VIRTIO_DEV_STATUS_RESET        0x00U
#define VIRTIO_DEV_STATUS_ACKNOWLEDGE  0x01U
#define VIRTIO_DEV_STATUS_DRIVER       0x02U
#define VIRTIO_DEV_STATUS_DRIVER_OK    0x04U
#define VIRTIO_DEV_STATUS_FEATURES_OK  0x08U
#define VIRTIO_DEV_STATUS_FAILED       0x80U

#define VGPU_COMMON_DEV_FEATURE_SEL    0x00U
#define VGPU_COMMON_DEV_FEATURE        0x04U
#define VGPU_COMMON_DRV_FEATURE_SEL    0x08U
#define VGPU_COMMON_DRV_FEATURE        0x0CU
#define VGPU_COMMON_DEV_STATUS         0x14U
#define VGPU_COMMON_QUEUE_SELECT       0x16U
#define VGPU_COMMON_QUEUE_SIZE         0x18U
#define VGPU_COMMON_QUEUE_NOTIFY_OFF   0x1EU
#define VGPU_COMMON_QUEUE_DESC_LO      0x20U
#define VGPU_COMMON_QUEUE_DESC_HI      0x24U
#define VGPU_COMMON_QUEUE_AVAIL_LO     0x28U
#define VGPU_COMMON_QUEUE_AVAIL_HI     0x2CU
#define VGPU_COMMON_QUEUE_USED_LO      0x30U
#define VGPU_COMMON_QUEUE_USED_HI      0x34U
#define VGPU_COMMON_QUEUE_ENABLE       0x1CU

#define VIRTQ_DESC_F_NEXT     1U
#define VIRTQ_DESC_F_WRITE    2U

static inline uint8_t mmio_read8(uint64_t addr, uint32_t off) {
    return *(volatile uint8_t*)(uint64_t)(addr + off);
}

static inline void mmio_write8(uint64_t addr, uint32_t off, uint8_t val) {
    *(volatile uint8_t*)(uint64_t)(addr + off) = val;
}

static inline uint16_t mmio_read16(uint64_t addr, uint32_t off) {
    return *(volatile uint16_t*)(uint64_t)(addr + off);
}

static inline void mmio_write16(uint64_t addr, uint32_t off, uint16_t val) {
    *(volatile uint16_t*)(uint64_t)(addr + off) = val;
}

static inline uint32_t mmio_read32(uint64_t addr, uint32_t off) {
    return *(volatile uint32_t*)(uint64_t)(addr + off);
}

static inline void mmio_write32(uint64_t addr, uint32_t off, uint32_t val) {
    *(volatile uint32_t*)(uint64_t)(addr + off) = val;
}

typedef struct {
    uint8_t  found;
    uint8_t  bus;
    uint8_t  slot;
    uint8_t  func;
    uint16_t vendor_id;
    uint16_t device_id;
    uint32_t class_rev;
    uint32_t bar[6];
} vgpu_pci_dev_t;

typedef struct {
    uint8_t  found;
    uint8_t  bar;
    uint32_t offset;
    uint32_t length;
} vgpu_pci_region_t;

typedef struct {
    vgpu_pci_region_t common;
    vgpu_pci_region_t notify;
    vgpu_pci_region_t isr;
    vgpu_pci_region_t device;
    uint32_t notify_off_multiplier;
} vgpu_caps_t;

typedef struct {
    uint8_t  valid;
    uint8_t  bar;
    uint64_t mmio_addr;
    uint32_t length;
} vgpu_mmio_region_t;

typedef struct {
    vgpu_mmio_region_t common;
    vgpu_mmio_region_t notify;
    vgpu_mmio_region_t isr;
    vgpu_mmio_region_t device;
    uint32_t notify_off_multiplier;
} vgpu_resolved_caps_t;

typedef struct {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} __attribute__((packed)) vq_desc_t;

typedef struct {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[];
} __attribute__((packed)) vq_avail_t;

typedef struct {
    uint32_t id;
    uint32_t len;
} __attribute__((packed)) vq_used_elem_t;

typedef struct {
    uint16_t flags;
    uint16_t idx;
    vq_used_elem_t ring[];
} __attribute__((packed)) vq_used_t;

typedef struct {
    uint16_t queue_index;
    uint16_t q_size;
    uint16_t notify_off;
    uint8_t  ready;
    vq_desc_t*  desc;
    vq_avail_t* avail;
    vq_used_t*  used;
    uint16_t last_used_idx;
    uint16_t avail_idx;
} vgpu_virtqueue_t;

static KernelAPI* g_kapi = 0;
static vgpu_pci_dev_t g_vgpu_dev = {0};
static vgpu_caps_t g_vgpu_caps = {0};
static vgpu_resolved_caps_t g_vgpu_mmio = {0};
static vgpu_virtqueue_t g_ctrlq = {0};

static int is_virtio_gpu_device(uint16_t vendor, uint16_t device) {
    if (vendor != VIRTIO_VENDOR_ID) return 0;
    return (device >= VIRTIO_GPU_DEV_ID_MIN && device <= VIRTIO_GPU_DEV_ID_MAX);
}

static int pci_find_virtio_gpu(vgpu_pci_dev_t* out) {
    if (!out || !g_kapi || !g_kapi->pci_read32) return 0;

    for (uint16_t bus = 0; bus < 256; bus++) {
        for (uint8_t slot = 0; slot < 32; slot++) {
            uint32_t id0 = g_kapi->pci_read32((uint8_t)bus, slot, 0, PCI_REG_ID);
            uint16_t vendor0 = (uint16_t)(id0 & 0xFFFFU);
            if (vendor0 == 0xFFFFU || vendor0 == 0x0000U) continue;

            uint32_t hdr0 = g_kapi->pci_read32((uint8_t)bus, slot, 0, PCI_REG_HEADER_TYPE);
            uint8_t header_type = (uint8_t)((hdr0 >> 16) & 0xFFU);
            uint8_t max_func = (header_type & 0x80U) ? 8U : 1U;

            for (uint8_t func = 0; func < max_func; func++) {
                uint32_t id = (func == 0)
                    ? id0
                    : g_kapi->pci_read32((uint8_t)bus, slot, func, PCI_REG_ID);

                uint16_t vendor = (uint16_t)(id & 0xFFFFU);
                uint16_t device = (uint16_t)((id >> 16) & 0xFFFFU);

                if (vendor == 0xFFFFU || vendor == 0x0000U) continue;

                if (is_virtio_gpu_device(vendor, device)) {
                    out->found = 1;
                    out->bus = (uint8_t)bus;
                    out->slot = slot;
                    out->func = func;
                    out->vendor_id = vendor;
                    out->device_id = device;
                    out->class_rev = g_kapi->pci_read32((uint8_t)bus, slot, func, PCI_REG_CLASS_REV);

                    for (int b = 0; b < 6; b++) {
                        out->bar[b] = g_kapi->pci_read32(
                            (uint8_t)bus, slot, func, (uint8_t)(PCI_REG_BAR0 + b * 4)
                        );
                    }

                    uint32_t cmd_st = g_kapi->pci_read32(
                        (uint8_t)bus, slot, func, PCI_REG_CMD_STATUS
                    );
                    uint16_t cmd = (uint16_t)(cmd_st & 0xFFFFU);
                    cmd |= (PCI_CMD_MEM | PCI_CMD_BUS_MASTER);
                    if (g_kapi->pci_write32) {
                        g_kapi->pci_write32(
                            (uint8_t)bus, slot, func, PCI_REG_CMD_STATUS,
                            (cmd_st & 0xFFFF0000U) | cmd
                        );
                    }

                    return 1;
                }
            }
        }
    }

    return 0;
}

static void vgpu_scan_pci_caps(const vgpu_pci_dev_t* dev, vgpu_caps_t* caps) {
    if (!dev || !dev->found || !caps || !g_kapi || !g_kapi->pci_read32) return;

    for (int i = 0; i < (int)sizeof(*caps); i++) {
        ((uint8_t*)caps)[i] = 0;
    }

    uint32_t st = g_kapi->pci_read32(dev->bus, dev->slot, dev->func, PCI_REG_CMD_STATUS);
    uint16_t status = (uint16_t)((st >> 16) & 0xFFFFU);
    if (!(status & PCI_STATUS_CAP_LIST)) {
        if (g_kapi->printk) {
            g_kapi->printk("[virtio-gpu] PCI capability listesi yok (status=%x)\n", status);
        }
        return;
    }

    uint8_t ptr = (uint8_t)(g_kapi->pci_read32(dev->bus, dev->slot, dev->func, PCI_REG_CAP_PTR) & 0xFCU);
    int guard = 0;

    while (ptr != 0 && guard++ < 48) {
        uint32_t w0 = g_kapi->pci_read32(dev->bus, dev->slot, dev->func, ptr);
        uint8_t cap_id   = (uint8_t)(w0 & 0xFFU);
        uint8_t cap_next = (uint8_t)((w0 >> 8) & 0xFCU);

        if (cap_id == PCI_CAP_ID_VNDR) {
            uint32_t w1 = g_kapi->pci_read32(dev->bus, dev->slot, dev->func, (uint8_t)(ptr + 4));
            uint32_t w2 = g_kapi->pci_read32(dev->bus, dev->slot, dev->func, (uint8_t)(ptr + 8));
            uint32_t w3 = g_kapi->pci_read32(dev->bus, dev->slot, dev->func, (uint8_t)(ptr + 12));

            uint8_t cfg_type = (uint8_t)((w0 >> 24) & 0xFFU);
            uint8_t bar      = (uint8_t)(w1 & 0xFFU);
            uint32_t offset  = w2;
            uint32_t length  = w3;

            vgpu_pci_region_t* target = 0;
            const char* label = "OTHER";

            if (cfg_type == VIRTIO_PCI_CAP_COMMON_CFG) {
                target = &caps->common;
                label = "COMMON";
            } else if (cfg_type == VIRTIO_PCI_CAP_NOTIFY_CFG) {
                target = &caps->notify;
                label = "NOTIFY";
                if (ptr + 16 <= 252) {
                    caps->notify_off_multiplier = g_kapi->pci_read32(
                        dev->bus, dev->slot, dev->func, (uint8_t)(ptr + 16)
                    );
                }
            } else if (cfg_type == VIRTIO_PCI_CAP_ISR_CFG) {
                target = &caps->isr;
                label = "ISR";
            } else if (cfg_type == VIRTIO_PCI_CAP_DEVICE_CFG) {
                target = &caps->device;
                label = "DEVICE";
            }

            if (target && !target->found) {
                target->found  = 1;
                target->bar    = bar;
                target->offset = offset;
                target->length = length;
            }

            if (g_kapi->printk) {
                g_kapi->printk("[virtio-gpu] CAP(%s type=%u) bar=%u off=0x%x len=0x%x\n",
                             label, cfg_type, bar, offset, length);
            }
        }

        ptr = cap_next;
    }
}

static uint64_t vgpu_get_bar_base(const vgpu_pci_dev_t* dev, uint8_t bar_idx) {
    if (!dev || !dev->found || bar_idx >= 6) return 0;

    uint32_t raw = dev->bar[bar_idx];
    if (raw == 0) return 0;
    if (raw & 0x1U) return 0;

    uint32_t mem_type = (raw >> 1) & 0x3U;
    uint64_t addr = (uint64_t)(raw & ~0xFU);

    if (mem_type == 0x2U && (bar_idx + 1) < 6) {
        addr |= ((uint64_t)dev->bar[bar_idx + 1]) << 32;
    }

    return addr;
}

static void vgpu_resolve_region(const vgpu_pci_dev_t* dev,
                                const vgpu_pci_region_t* src,
                                vgpu_mmio_region_t* dst) {
    if (!dev || !src || !dst) return;
    dst->valid = 0;
    dst->bar = src->bar;
    dst->mmio_addr = 0;
    dst->length = src->length;

    if (!src->found) return;

    uint64_t base = vgpu_get_bar_base(dev, src->bar);
    if (base == 0) return;

    dst->mmio_addr = base + (uint64_t)src->offset;
    dst->valid = 1;
}

static void vgpu_resolve_mmio_regions(const vgpu_pci_dev_t* dev,
                                    const vgpu_caps_t* caps,
                                    vgpu_resolved_caps_t* out) {
    if (!out) return;
    for (int i = 0; i < (int)sizeof(*out); i++) {
        ((uint8_t*)out)[i] = 0;
    }
    if (!dev || !dev->found || !caps) return;

    out->notify_off_multiplier = caps->notify_off_multiplier;
    vgpu_resolve_region(dev, &caps->common, &out->common);
    vgpu_resolve_region(dev, &caps->notify, &out->notify);
    vgpu_resolve_region(dev, &caps->isr,    &out->isr);
    vgpu_resolve_region(dev, &caps->device, &out->device);
}

static int vgpu_handshake_and_setup_ctrlq(const vgpu_resolved_caps_t* mmio) {
    if (!mmio || !mmio->common.valid || mmio->common.mmio_addr == 0) {
        if (g_kapi && g_kapi->printk) {
            g_kapi->printk("[virtio-gpu] HATA: COMMON MMIO gecersiz\n");
        }
        return 0;
    }

    uint64_t c = mmio->common.mmio_addr;

    mmio_write8(c, VGPU_COMMON_DEV_STATUS, VIRTIO_DEV_STATUS_RESET);
    while (mmio_read8(c, VGPU_COMMON_DEV_STATUS) != 0) {
    }

    mmio_write8(c, VGPU_COMMON_DEV_STATUS, VIRTIO_DEV_STATUS_ACKNOWLEDGE);
    mmio_write8(c, VGPU_COMMON_DEV_STATUS,
                (uint8_t)(VIRTIO_DEV_STATUS_ACKNOWLEDGE | VIRTIO_DEV_STATUS_DRIVER));

    mmio_write32(c, VGPU_COMMON_DEV_FEATURE_SEL, 0);
    (void)mmio_read32(c, VGPU_COMMON_DEV_FEATURE);
    mmio_write32(c, VGPU_COMMON_DEV_FEATURE_SEL, 1);
    uint32_t feat1 = mmio_read32(c, VGPU_COMMON_DEV_FEATURE);

    #define VIRTIO_F_VERSION_1_BIT1 (1U << 0)

    mmio_write32(c, VGPU_COMMON_DRV_FEATURE_SEL, 0);
    mmio_write32(c, VGPU_COMMON_DRV_FEATURE, 0);
    mmio_write32(c, VGPU_COMMON_DRV_FEATURE_SEL, 1);
    mmio_write32(c, VGPU_COMMON_DRV_FEATURE, (feat1 & VIRTIO_F_VERSION_1_BIT1));

    uint8_t st = (uint8_t)(VIRTIO_DEV_STATUS_ACKNOWLEDGE |
                           VIRTIO_DEV_STATUS_DRIVER |
                           VIRTIO_DEV_STATUS_FEATURES_OK);
    mmio_write8(c, VGPU_COMMON_DEV_STATUS, st);

    uint8_t cur_st = mmio_read8(c, VGPU_COMMON_DEV_STATUS);
    if (!(cur_st & VIRTIO_DEV_STATUS_FEATURES_OK)) {
        if (g_kapi && g_kapi->printk) {
            g_kapi->printk("[virtio-gpu] HATA: FEATURES_OK kabul edilmedi (st=0x%x)\n", cur_st);
        }
        return 0;
    }

    mmio_write16(c, VGPU_COMMON_QUEUE_SELECT, 0);
    uint16_t qsz = mmio_read16(c, VGPU_COMMON_QUEUE_SIZE);
    uint16_t noff = mmio_read16(c, VGPU_COMMON_QUEUE_NOTIFY_OFF);

    if (qsz == 0 || !g_kapi || !g_kapi->dma_alloc) {
        if (g_kapi && g_kapi->printk) {
            g_kapi->printk("[virtio-gpu] HATA: qsz=%u veya dma_alloc eksik\n", qsz);
        }
        return 0;
    }

    uint32_t desc_bytes  = (uint32_t)qsz * 16U;
    uint32_t avail_bytes = 6U + 2U * (uint32_t)qsz;
    uint32_t used_bytes  = 6U + 8U * (uint32_t)qsz;

    vq_desc_t*  desc  = (vq_desc_t*)g_kapi->dma_alloc(desc_bytes, 4096);
    vq_avail_t* avail = (vq_avail_t*)g_kapi->dma_alloc(avail_bytes, 4096);
    vq_used_t*  used  = (vq_used_t*)g_kapi->dma_alloc(used_bytes, 4096);

    if (!desc || !avail || !used) {
        if (g_kapi && g_kapi->printk) {
            g_kapi->printk("[virtio-gpu] HATA: virtqueue dma_alloc basarisiz\n");
        }
        return 0;
    }

    for (uint32_t i = 0; i < desc_bytes; i++)  ((uint8_t*)desc)[i] = 0;
    for (uint32_t i = 0; i < avail_bytes; i++) ((uint8_t*)avail)[i] = 0;
    for (uint32_t i = 0; i < used_bytes; i++)  ((uint8_t*)used)[i] = 0;

    uint64_t pa_desc  = (uint64_t)(const void*)desc;
    uint64_t pa_avail = (uint64_t)(const void*)avail;
    uint64_t pa_used  = (uint64_t)(const void*)used;

    mmio_write32(c, VGPU_COMMON_QUEUE_DESC_LO,  (uint32_t)(pa_desc & 0xFFFFFFFFULL));
    mmio_write32(c, VGPU_COMMON_QUEUE_DESC_HI,  (uint32_t)(pa_desc >> 32));
    mmio_write32(c, VGPU_COMMON_QUEUE_AVAIL_LO, (uint32_t)(pa_avail & 0xFFFFFFFFULL));
    mmio_write32(c, VGPU_COMMON_QUEUE_AVAIL_HI, (uint32_t)(pa_avail >> 32));
    mmio_write32(c, VGPU_COMMON_QUEUE_USED_LO,  (uint32_t)(pa_used & 0xFFFFFFFFULL));
    mmio_write32(c, VGPU_COMMON_QUEUE_USED_HI,  (uint32_t)(pa_used >> 32));

    mmio_write16(c, VGPU_COMMON_QUEUE_ENABLE, 1);
    uint16_t q_en = mmio_read16(c, VGPU_COMMON_QUEUE_ENABLE);
    mmio_write8(c, VGPU_COMMON_DEV_STATUS, (uint8_t)(cur_st | VIRTIO_DEV_STATUS_DRIVER_OK));
    uint8_t final_st = mmio_read8(c, VGPU_COMMON_DEV_STATUS);
    (void)g_kapi->pci_read32(g_vgpu_dev.bus, g_vgpu_dev.slot, g_vgpu_dev.func, PCI_REG_CMD_STATUS);

    g_ctrlq.queue_index   = 0;
    g_ctrlq.q_size        = qsz;
    g_ctrlq.notify_off    = noff;
    g_ctrlq.desc          = desc;
    g_ctrlq.avail         = avail;
    g_ctrlq.used          = used;
    g_ctrlq.last_used_idx = 0;
    g_ctrlq.avail_idx     = 0;
    g_ctrlq.ready         = 1;

    uint32_t rb_desc_lo = mmio_read32(c, VGPU_COMMON_QUEUE_DESC_LO);
    uint32_t gpu_scanouts = (mmio->device.valid && mmio->device.mmio_addr)
        ? mmio_read32(mmio->device.mmio_addr, 4) : 0xFFFFFFFFU;

    uint32_t rb_avail_lo = mmio_read32(c, VGPU_COMMON_QUEUE_AVAIL_LO);
    uint32_t rb_used_lo  = mmio_read32(c, VGPU_COMMON_QUEUE_USED_LO);

    if (g_kapi && g_kapi->printk) {
        g_kapi->printk("[virtio-gpu] controlq hazir: qsz=%u q_en=%u st=0x%x desc=0x%x av=0x%x us=0x%x used_ptr=%p scanouts=%u\n",
                     qsz, (uint32_t)q_en, (uint32_t)final_st, rb_desc_lo, rb_avail_lo, rb_used_lo, (void*)used, gpu_scanouts);
    }

    return 1;
}

#define VIRTIO_GPU_CMD_GET_DISPLAY_INFO   0x0100U
#define VIRTIO_GPU_RESP_OK_DISPLAY_INFO   0x1101U
#define VIRTIO_GPU_MAX_SCANOUTS           16U

typedef struct {
    uint32_t type;
    uint32_t flags;
    uint64_t fence_id;
    uint32_t ctx_id;
    uint32_t padding;
} __attribute__((packed)) virtio_gpu_ctrl_hdr_t;

typedef struct {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
} __attribute__((packed)) virtio_gpu_rect_t;

typedef struct {
    virtio_gpu_rect_t r;
    uint32_t enabled;
    uint32_t flags;
} __attribute__((packed)) virtio_gpu_display_one_t;

typedef struct {
    virtio_gpu_ctrl_hdr_t hdr;
    virtio_gpu_display_one_t pmodes[VIRTIO_GPU_MAX_SCANOUTS];
} __attribute__((packed)) virtio_gpu_resp_display_info_t;

static void vgpu_notify_queue(const vgpu_resolved_caps_t* mmio, vgpu_virtqueue_t* vq) {
    if (!mmio || !mmio->notify.valid || mmio->notify.mmio_addr == 0 || !vq) return;
    uint64_t q_notify_off = (uint64_t)vq->notify_off * (uint64_t)mmio->notify_off_multiplier;
    uint64_t target = mmio->notify.mmio_addr + q_notify_off;
    if (g_kapi && g_kapi->printk) {
        g_kapi->printk("[virtio-gpu] notify -> addr=0x%x q=%u\n",
                     (uint32_t)target, (uint32_t)vq->queue_index);
    }
    mmio_write16(mmio->notify.mmio_addr, (uint32_t)q_notify_off, vq->queue_index);
}

static int vgpu_setup_scanout_and_test_pattern(const vgpu_resolved_caps_t* mmio,
                                               vgpu_virtqueue_t* vq,
                                               uint32_t width,
                                               uint32_t height);

static int vgpu_get_display_info(const vgpu_resolved_caps_t* mmio, vgpu_virtqueue_t* vq) {
    if (!vq || !vq->ready || vq->q_size < 2 || !g_kapi || !g_kapi->dma_alloc) {
        if (g_kapi && g_kapi->printk) {
            g_kapi->printk("[virtio-gpu] HATA: get_display_info icin controlq hazir degil\n");
        }
        return 0;
    }

    virtio_gpu_ctrl_hdr_t* cmd =
        (virtio_gpu_ctrl_hdr_t*)g_kapi->dma_alloc((uint32_t)sizeof(*cmd), 4096);
    virtio_gpu_resp_display_info_t* resp =
        (virtio_gpu_resp_display_info_t*)g_kapi->dma_alloc((uint32_t)sizeof(*resp), 4096);

    if (!cmd || !resp) {
        if (g_kapi && g_kapi->printk) {
            g_kapi->printk("[virtio-gpu] HATA: display_info DMA buffer ayrilamadi\n");
        }
        return 0;
    }

    for (uint32_t i = 0; i < (uint32_t)sizeof(*cmd); i++)  ((uint8_t*)cmd)[i] = 0;
    for (uint32_t i = 0; i < (uint32_t)sizeof(*resp); i++) ((uint8_t*)resp)[i] = 0;

    cmd->type = VIRTIO_GPU_CMD_GET_DISPLAY_INFO;

    uint16_t d0 = (uint16_t)(vq->avail_idx % vq->q_size);
    uint16_t d1 = (uint16_t)((d0 + 1U) % vq->q_size);

    vq->desc[d0].addr  = (uint64_t)(const void*)cmd;
    vq->desc[d0].len   = (uint32_t)sizeof(*cmd);
    vq->desc[d0].flags = VIRTQ_DESC_F_NEXT;
    vq->desc[d0].next  = d1;

    vq->desc[d1].addr  = (uint64_t)(const void*)resp;
    vq->desc[d1].len   = (uint32_t)sizeof(*resp);
    vq->desc[d1].flags = VIRTQ_DESC_F_WRITE;
    vq->desc[d1].next  = 0;

    __asm__ __volatile__("" ::: "memory");

    uint16_t cur_avail_idx = *(volatile uint16_t*)&vq->avail->idx;
    uint16_t avail_slot = (uint16_t)(cur_avail_idx % vq->q_size);
    vq->avail->ring[avail_slot] = d0;
    __sync_synchronize();
    *(volatile uint16_t*)&vq->avail->idx = (uint16_t)(cur_avail_idx + 1U);
    vq->avail_idx = (uint16_t)(cur_avail_idx + 1U);

    __sync_synchronize();
    vgpu_notify_queue(mmio, vq);
    __sync_synchronize();

    uint32_t spins = 0;
    while (*(volatile uint16_t*)&vq->used->idx == vq->last_used_idx) {
        __sync_synchronize();
        if (++spins > 50000000U) {
            uint8_t isr_val = (mmio && mmio->isr.valid && mmio->isr.mmio_addr)
                ? mmio_read8(mmio->isr.mmio_addr, 0)
                : 0xFFU;
            uint32_t resp_t = *(volatile uint32_t*)&resp->hdr.type;
            if (g_kapi && g_kapi->printk) {
                g_kapi->printk("[virtio-gpu] UYARI: GET_DISPLAY_INFO zaman asimi "
                             "(used=%u avail=%u cmd_t=0x%x resp_t=0x%x a0=0x%x a1=0x%x f0=%u f1=%u isr=0x%x)\n",
                             (uint32_t)*(volatile uint16_t*)&vq->used->idx,
                             (uint32_t)*(volatile uint16_t*)&vq->avail->idx,
                             cmd->type,
                             resp_t,
                             (uint32_t)vq->desc[d0].addr,
                             (uint32_t)vq->desc[d1].addr,
                             (uint32_t)vq->desc[d0].flags,
                             (uint32_t)vq->desc[d1].flags,
                             (uint32_t)isr_val);
            }
            return 0;
        }
    }

    __asm__ __volatile__("" ::: "memory");
    vq->last_used_idx = (uint16_t)(vq->last_used_idx + 1U);

    if (g_kapi && g_kapi->printk) {
        g_kapi->printk("[virtio-gpu] DISPLAY_INFO resp.type=0x%x (spins=%u)\n",
                     resp->hdr.type, spins);
        for (uint32_t i = 0; i < VIRTIO_GPU_MAX_SCANOUTS; i++) {
            if (resp->pmodes[i].enabled) {
                g_kapi->printk("[virtio-gpu] scanout[%u]: %ux%u (+%u,+%u) enabled=%u\n",
                             i, resp->pmodes[i].r.width, resp->pmodes[i].r.height,
                             resp->pmodes[i].r.x, resp->pmodes[i].r.y,
                             resp->pmodes[i].enabled);
            }
        }
    }

    if (resp->hdr.type == VIRTIO_GPU_RESP_OK_DISPLAY_INFO) {
        uint32_t w = 0, h = 0;
        for (uint32_t i = 0; i < VIRTIO_GPU_MAX_SCANOUTS; i++) {
            if (resp->pmodes[i].enabled && resp->pmodes[i].r.width > 0 && resp->pmodes[i].r.height > 0) {
                w = resp->pmodes[i].r.width;
                h = resp->pmodes[i].r.height;
                break;
            }
        }
        if (w > 0 && h > 0) {
            vgpu_setup_scanout_and_test_pattern(mmio, vq, w, h);
        }
        return 1;
    }

    return 0;
}

#define VIRTIO_GPU_CMD_RESOURCE_CREATE_2D     0x0101U
#define VIRTIO_GPU_CMD_SET_SCANOUT            0x0103U
#define VIRTIO_GPU_CMD_RESOURCE_FLUSH         0x0104U
#define VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D    0x0105U
#define VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING 0x0106U

#define VIRTIO_GPU_RESP_OK_NODATA             0x1100U
#define VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM      1U

typedef struct {
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t resource_id;
    uint32_t format;
    uint32_t width;
    uint32_t height;
} __attribute__((packed)) virtio_gpu_resource_create_2d_t;

typedef struct {
    uint64_t addr;
    uint32_t len;
    uint32_t padding;
} __attribute__((packed)) virtio_gpu_mem_entry_t;

typedef struct {
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t resource_id;
    uint32_t num_entries;
} __attribute__((packed)) virtio_gpu_resource_attach_backing_t;

typedef struct {
    virtio_gpu_ctrl_hdr_t hdr;
    virtio_gpu_rect_t r;
    uint32_t scanout_id;
    uint32_t resource_id;
} __attribute__((packed)) virtio_gpu_set_scanout_t;

typedef struct {
    virtio_gpu_ctrl_hdr_t hdr;
    virtio_gpu_rect_t r;
    uint64_t offset;
    uint32_t resource_id;
    uint32_t padding;
} __attribute__((packed)) virtio_gpu_transfer_to_host_2d_t;

typedef struct {
    virtio_gpu_ctrl_hdr_t hdr;
    virtio_gpu_rect_t r;
    uint32_t resource_id;
    uint32_t padding;
} __attribute__((packed)) virtio_gpu_resource_flush_t;

static int vgpu_submit_cmd_resp(const vgpu_resolved_caps_t* mmio,
                                vgpu_virtqueue_t* vq,
                                const void* req_buf, uint32_t req_len,
                                void* resp_buf, uint32_t resp_len,
                                const char* tag) {
    if (!vq || !vq->ready || vq->q_size < 2 || !req_buf || !resp_buf) return 0;

    uint16_t d0 = (uint16_t)(vq->avail_idx % vq->q_size);
    uint16_t d1 = (uint16_t)((d0 + 1U) % vq->q_size);

    vq->desc[d0].addr  = (uint64_t)(const void*)req_buf;
    vq->desc[d0].len   = req_len;
    vq->desc[d0].flags = VIRTQ_DESC_F_NEXT;
    vq->desc[d0].next  = d1;

    vq->desc[d1].addr  = (uint64_t)(void*)resp_buf;
    vq->desc[d1].len   = resp_len;
    vq->desc[d1].flags = VIRTQ_DESC_F_WRITE;
    vq->desc[d1].next  = 0;

    uint16_t cur_avail_idx = *(volatile uint16_t*)&vq->avail->idx;
    uint16_t avail_slot = (uint16_t)(cur_avail_idx % vq->q_size);
    vq->avail->ring[avail_slot] = d0;
    __sync_synchronize();
    *(volatile uint16_t*)&vq->avail->idx = (uint16_t)(cur_avail_idx + 1U);
    vq->avail_idx = (uint16_t)(vq->avail_idx + 2U);

    __sync_synchronize();
    vgpu_notify_queue(mmio, vq);
    __sync_synchronize();

    uint32_t spins = 0;
    while (*(volatile uint16_t*)&vq->used->idx == vq->last_used_idx) {
        __sync_synchronize();
        if (++spins > 50000000U) {
            if (g_kapi && g_kapi->printk) {
                g_kapi->printk("[virtio-gpu] UYARI: %s zaman asimi (used=%u)\n",
                             tag ? tag : "cmd", (uint32_t)*(volatile uint16_t*)&vq->used->idx);
            }
            return 0;
        }
    }

    __sync_synchronize();
    vq->last_used_idx = (uint16_t)(vq->last_used_idx + 1U);

    uint32_t rtype = *(volatile uint32_t*)resp_buf;
    if (g_kapi && g_kapi->printk) {
        g_kapi->printk("[virtio-gpu] %s resp=0x%x (spins=%u)\n",
                     tag ? tag : "cmd", rtype, spins);
    }
    return 1;
}

static int vgpu_setup_scanout_and_test_pattern(const vgpu_resolved_caps_t* mmio,
                                               vgpu_virtqueue_t* vq,
                                               uint32_t width,
                                               uint32_t height) {
    if (width == 0 || height == 0 || !g_kapi || !g_kapi->dma_alloc) return 0;

    const uint32_t res_id = 1U;
    uint32_t fb_bytes = width * height * 4U;

    uint8_t* fb_buf = (uint8_t*)g_kapi->dma_alloc(fb_bytes, 4096);
    virtio_gpu_ctrl_hdr_t* resp =
        (virtio_gpu_ctrl_hdr_t*)g_kapi->dma_alloc(64U, 4096);
    if (!fb_buf || !resp) {
        if (g_kapi && g_kapi->printk) {
            g_kapi->printk("[virtio-gpu] HATA: 2D framebuffer veya resp ayrilamadi (%u byte)\n", fb_bytes);
        }
        return 0;
    }

    /* 1) RESOURCE_CREATE_2D */
    virtio_gpu_resource_create_2d_t* c2d =
        (virtio_gpu_resource_create_2d_t*)g_kapi->dma_alloc((uint32_t)sizeof(*c2d), 4096);
    if (!c2d) return 0;
    for (uint32_t i = 0; i < (uint32_t)sizeof(*c2d); i++) ((uint8_t*)c2d)[i] = 0;
    c2d->hdr.type    = VIRTIO_GPU_CMD_RESOURCE_CREATE_2D;
    c2d->resource_id = res_id;
    c2d->format      = VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM;
    c2d->width       = width;
    c2d->height      = height;

    for (uint32_t i = 0; i < 64U; i++) ((uint8_t*)resp)[i] = 0;
    vgpu_submit_cmd_resp(mmio, vq, c2d, (uint32_t)sizeof(*c2d), resp, (uint32_t)sizeof(*resp), "CREATE_2D");
    if (resp->type != VIRTIO_GPU_RESP_OK_NODATA) return 0;

    /* 2) RESOURCE_ATTACH_BACKING */
    uint32_t attach_total = (uint32_t)sizeof(virtio_gpu_resource_attach_backing_t) +
                            (uint32_t)sizeof(virtio_gpu_mem_entry_t);
    uint8_t* attach_buf = (uint8_t*)g_kapi->dma_alloc(attach_total, 4096);
    if (!attach_buf) return 0;
    for (uint32_t i = 0; i < attach_total; i++) attach_buf[i] = 0;

    virtio_gpu_resource_attach_backing_t* att = (virtio_gpu_resource_attach_backing_t*)attach_buf;
    virtio_gpu_mem_entry_t* ent = (virtio_gpu_mem_entry_t*)(attach_buf + sizeof(*att));
    att->hdr.type    = VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING;
    att->resource_id = res_id;
    att->num_entries = 1U;
    ent->addr        = (uint64_t)(void*)fb_buf;
    ent->len         = fb_bytes;

    for (uint32_t i = 0; i < 64U; i++) ((uint8_t*)resp)[i] = 0;
    vgpu_submit_cmd_resp(mmio, vq, attach_buf, attach_total, resp, (uint32_t)sizeof(*resp), "ATTACH_BACKING");
    if (resp->type != VIRTIO_GPU_RESP_OK_NODATA) return 0;

    /* Basit test deseni: koyu zemin + ortada renkli blok (B, G, R, X) */
    uint32_t* px32 = (uint32_t*)fb_buf;
    for (uint32_t y = 0; y < height; y++) {
        for (uint32_t x = 0; x < width; x++) {
            uint32_t col = 0x00182030U;
            if (x >= width / 4U && x < (width * 3U) / 4U &&
                y >= height / 4U && y < (height * 3U) / 4U) {
                col = 0x0020A0FFU;
            }
            px32[y * width + x] = col;
        }
    }
    __sync_synchronize();

    /* 3) SET_SCANOUT */
    virtio_gpu_set_scanout_t* scan =
        (virtio_gpu_set_scanout_t*)g_kapi->dma_alloc((uint32_t)sizeof(*scan), 4096);
    if (!scan) return 0;
    for (uint32_t i = 0; i < (uint32_t)sizeof(*scan); i++) ((uint8_t*)scan)[i] = 0;
    scan->hdr.type    = VIRTIO_GPU_CMD_SET_SCANOUT;
    scan->r.x         = 0;
    scan->r.y         = 0;
    scan->r.width     = width;
    scan->r.height    = height;
    scan->scanout_id  = 0;
    scan->resource_id = res_id;

    for (uint32_t i = 0; i < 64U; i++) ((uint8_t*)resp)[i] = 0;
    vgpu_submit_cmd_resp(mmio, vq, scan, (uint32_t)sizeof(*scan), resp, (uint32_t)sizeof(*resp), "SET_SCANOUT");
    if (resp->type != VIRTIO_GPU_RESP_OK_NODATA) return 0;

    /* 4) TRANSFER_TO_HOST_2D */
    virtio_gpu_transfer_to_host_2d_t* xfer =
        (virtio_gpu_transfer_to_host_2d_t*)g_kapi->dma_alloc((uint32_t)sizeof(*xfer), 4096);
    if (!xfer) return 0;
    for (uint32_t i = 0; i < (uint32_t)sizeof(*xfer); i++) ((uint8_t*)xfer)[i] = 0;
    xfer->hdr.type    = VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D;
    xfer->r.x         = 0;
    xfer->r.y         = 0;
    xfer->r.width     = width;
    xfer->r.height    = height;
    xfer->offset      = 0;
    xfer->resource_id = res_id;

    for (uint32_t i = 0; i < 64U; i++) ((uint8_t*)resp)[i] = 0;
    vgpu_submit_cmd_resp(mmio, vq, xfer, (uint32_t)sizeof(*xfer), resp, (uint32_t)sizeof(*resp), "TRANSFER_2D");
    if (resp->type != VIRTIO_GPU_RESP_OK_NODATA) return 0;

    /* 5) RESOURCE_FLUSH */
    virtio_gpu_resource_flush_t* fl =
        (virtio_gpu_resource_flush_t*)g_kapi->dma_alloc((uint32_t)sizeof(*fl), 4096);
    if (!fl) return 0;
    for (uint32_t i = 0; i < (uint32_t)sizeof(*fl); i++) ((uint8_t*)fl)[i] = 0;
    fl->hdr.type    = VIRTIO_GPU_CMD_RESOURCE_FLUSH;
    fl->r.x         = 0;
    fl->r.y         = 0;
    fl->r.width     = width;
    fl->r.height    = height;
    fl->resource_id = res_id;

    for (uint32_t i = 0; i < 64U; i++) ((uint8_t*)resp)[i] = 0;
    vgpu_submit_cmd_resp(mmio, vq, fl, (uint32_t)sizeof(*fl), resp, (uint32_t)sizeof(*resp), "FLUSH");
    return (resp->type == VIRTIO_GPU_RESP_OK_NODATA) ? 1 : 0;
}

static int virtio_gpu_read(void* buffer, uint32_t size) {
    (void)buffer;
    (void)size;
    if (g_kapi && g_kapi->printk) {
        g_kapi->printk("[virtio-gpu][KDF] read cagrildi\n");
    }
    return 0;
}

static int virtio_gpu_write(const void* buffer, uint32_t size) {
    (void)buffer;
    (void)size;
    if (g_kapi && g_kapi->printk) {
        g_kapi->printk("[virtio-gpu][KDF] write cagrildi\n");
    }
    return 0;
}

__attribute__((visibility("default")))
__attribute__((used))
int virtio_gpu_control(const char* command, void* arg, uint32_t arg_size) {
    (void)arg;
    (void)arg_size;
    if (g_kapi && g_kapi->printk) {
        g_kapi->printk("[virtio-gpu][KDF] control komutu: %s\n", command ? command : "(null)");
    }
    return 0;
}

__attribute__((visibility("default")))
int driver_init(KernelAPI* kapi, KDF_Operations* ops) {
    g_kapi = kapi;

    if (g_kapi && g_kapi->printk) {
        g_kapi->printk("[KDF] virtio-gpu surucusu baslatiliyor... kapi=%p ops=%p dma=%p pci_r=%p pci_w=%p\n",
                     (void*)kapi, (void*)ops,
                     (void*)kapi->dma_alloc,
                     (void*)kapi->pci_read32,
                     (void*)kapi->pci_write32);
    }

    if (pci_find_virtio_gpu(&g_vgpu_dev)) {
        if (g_kapi && g_kapi->printk) {
            g_kapi->printk("[virtio-gpu] PCI bulundu: %x:%x.%x vid=%x did=%x class_rev=%x\n",
                         g_vgpu_dev.bus, g_vgpu_dev.slot, g_vgpu_dev.func,
                         g_vgpu_dev.vendor_id, g_vgpu_dev.device_id, g_vgpu_dev.class_rev);
            g_kapi->printk("[virtio-gpu] BAR0=%x BAR1=%x BAR2=%x BAR3=%x BAR4=%x\n",
                         g_vgpu_dev.bar[0], g_vgpu_dev.bar[1], g_vgpu_dev.bar[2],
                         g_vgpu_dev.bar[3], g_vgpu_dev.bar[4]);
        }

        vgpu_scan_pci_caps(&g_vgpu_dev, &g_vgpu_caps);
        vgpu_resolve_mmio_regions(&g_vgpu_dev, &g_vgpu_caps, &g_vgpu_mmio);

        if (g_kapi && g_kapi->printk) {
            g_kapi->printk("[virtio-gpu] MMIO common=0x%x notify=0x%x(mul=%u) isr=0x%x dev=0x%x\n",
                         (uint32_t)g_vgpu_mmio.common.mmio_addr,
                         (uint32_t)g_vgpu_mmio.notify.mmio_addr,
                         g_vgpu_mmio.notify_off_multiplier,
                         (uint32_t)g_vgpu_mmio.isr.mmio_addr,
                         (uint32_t)g_vgpu_mmio.device.mmio_addr);
        }

        vgpu_handshake_and_setup_ctrlq(&g_vgpu_mmio);
        if (g_ctrlq.ready) {
            vgpu_get_display_info(&g_vgpu_mmio, &g_ctrlq);
        }
    } else if (g_kapi && g_kapi->printk) {
        g_kapi->printk("[virtio-gpu] UYARI: virtio-gpu-pci cihazi bulunamadi!\n");
    }

    if (ops) {
        ops->read    = virtio_gpu_read;
        ops->write   = virtio_gpu_write;
        ops->control = virtio_gpu_control;
    }

    if (g_kapi && g_kapi->printk) {
        g_kapi->printk("[KDF] virtio-gpu surucusu basariyla baslatildi!\n");
    }

    return 1;
}

__attribute__((visibility("default")))
void driver_exit(void) {
    if (g_kapi && g_kapi->printk) {
        g_kapi->printk("[virtio-gpu][KDF] surucu kaldiriliyor...\n");
    }
    g_kapi = 0;
}