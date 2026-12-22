#include <stdint.h>
#include <kernel/kdf.h>

#define PCI_VENDOR_AMD          0x1002u
#define PCI_DEVICE_CEDAR        0x68f9u

#define PCI_REG_VENDOR_DEV      0x00u
#define PCI_REG_COMMAND         0x04u
#define PCI_REG_BAR0            0x10u
#define PCI_REG_BAR2            0x18u

#define PCI_CMD_MEM_SPACE       (1u << 1)
#define PCI_CMD_BUS_MASTER      (1u << 2)

/* Cedar/Evergreen MMIO offsetleri (doğrulama amaçlı) */
#define RADEON_MM_INDEX         0x0000u
#define RADEON_CONFIG_MEMSIZE   0x5428u
#define RADEON_MMIO_SIZE        0x40000u /* 256 KB */

typedef volatile void* (*mmio_map_fn)(uint64_t phys, uint64_t size);

typedef struct {
    uint8_t  bus;
    uint8_t  slot;
    uint8_t  func;
    uint8_t  found;
    uint64_t vram_phys;
    uint64_t mmio_phys;
    uint32_t config_memsize;
    uint8_t  mmio_mapped;
} radeon_info_t;

static KernelAPI* g_kapi = 0;
static volatile uint8_t* g_mmio = 0;
static uint64_t g_vram_phys = 0;
static uint64_t g_mmio_phys = 0;
static uint32_t g_memsize = 0;
static uint8_t g_bus = 0, g_slot = 0, g_func = 0;
static int g_found = 0;

static int str_eq(const char* a, const char* b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        if (*a != *b) return 0;
        a++;
        b++;
    }
    return *a == *b;
}

static uint64_t read_bar64(uint8_t bus, uint8_t slot, uint8_t func, uint8_t bar_off) {
    uint32_t lo = g_kapi->pci_read32(bus, slot, func, bar_off);
    uint64_t addr = lo & ~0xFu;
    if ((lo & 0x6u) == 0x4u) { /* 64-bit BAR */
        uint32_t hi = g_kapi->pci_read32(bus, slot, func, bar_off + 4u);
        addr |= ((uint64_t)hi << 32);
    }
    return addr;
}

static int find_cedar_gpu(void) {
    for (uint16_t bus = 0; bus < 256; bus++) {
        for (uint8_t slot = 0; slot < 32; slot++) {
            for (uint8_t func = 0; func < 8; func++) {
                uint32_t id = g_kapi->pci_read32((uint8_t)bus, slot, func, PCI_REG_VENDOR_DEV);
                if (id == 0xFFFFFFFFu) {
                    if (func == 0) break;
                    continue;
                }
                uint16_t vendor = id & 0xFFFFu;
                uint16_t device = (id >> 16) & 0xFFFFu;
                if (vendor == PCI_VENDOR_AMD && device == PCI_DEVICE_CEDAR) {
                    g_bus = (uint8_t)bus;
                    g_slot = slot;
                    g_func = func;
                    g_found = 1;
                    return 1;
                }
            }
        }
    }
    return 0;
}

static uint32_t radeon_mmio_read32(uint32_t offset) {
    if (!g_mmio || (offset + 4u) > RADEON_MMIO_SIZE) return 0xFFFFFFFFu;
    volatile uint32_t* reg = (volatile uint32_t*)(g_mmio + offset);
    return *reg;
}

static int radeon_read(void* buffer, uint32_t size) {
    (void)buffer;
    (void)size;
    return 0;
}

static int radeon_write(const void* buffer, uint32_t size) {
    (void)buffer;
    (void)size;
    return 0;
}

static int radeon_control(const char* command, void* arg, uint32_t arg_size) {
    if (!command || !g_found) return -1;

    if (str_eq(command, "get_info")) {
        if (!arg || arg_size < sizeof(radeon_info_t)) return -2;
        radeon_info_t* out = (radeon_info_t*)arg;
        out->bus = g_bus;
        out->slot = g_slot;
        out->func = g_func;
        out->found = (uint8_t)g_found;
        out->vram_phys = g_vram_phys;
        out->mmio_phys = g_mmio_phys;
        out->config_memsize = g_memsize;
        out->mmio_mapped = (g_mmio != 0) ? 1u : 0u;
        return 0;
    }

    if (str_eq(command, "mmio_read32")) {
        if (!arg || arg_size < sizeof(uint32_t)) return -2;
        uint32_t* val = (uint32_t*)arg;
        *val = radeon_mmio_read32(*val);
        return 0;
    }

    return 0;
}

int driver_init(KernelAPI* kapi, KDF_Operations* ops) {
    g_kapi = kapi;
    if (!g_kapi || !g_kapi->pci_read32) return 0;

    if (!find_cedar_gpu()) {
        if (g_kapi->printk) g_kapi->printk("[radeon5450] 1002:68f9 bulunamadi\n");
        return 0;
    }

    /* Memory Space + Bus Master aktif et */
    uint32_t cmd = g_kapi->pci_read32(g_bus, g_slot, g_func, PCI_REG_COMMAND);
    cmd |= (PCI_CMD_MEM_SPACE | PCI_CMD_BUS_MASTER);
    g_kapi->pci_write32(g_bus, g_slot, g_func, PCI_REG_COMMAND, cmd);

    /* Bu kartta loglanan yerlesime gore BAR0=VRAM (0xD0000000), BAR2=MMIO (0xFE620000) */
    g_vram_phys = read_bar64(g_bus, g_slot, g_func, PCI_REG_BAR0);
    g_mmio_phys = read_bar64(g_bus, g_slot, g_func, PCI_REG_BAR2);

    if (g_kapi->printk) {
        g_kapi->printk("[radeon5450] %02x:%02x.%x VRAM(BAR0)=0x%llx MMIO(BAR2)=0x%llx\n",
                       g_bus, g_slot, g_func,
                       (unsigned long long)g_vram_phys,
                       (unsigned long long)g_mmio_phys);
    }

    mmio_map_fn map_fn = 0;
    if (g_kapi->getDriverFunction) {
        map_fn = (mmio_map_fn)g_kapi->getDriverFunction("kernel", "mmio_map");
    }

    if (map_fn && g_mmio_phys) {
        g_mmio = (volatile uint8_t*)map_fn(g_mmio_phys, RADEON_MMIO_SIZE);
        if (g_mmio) {
            g_memsize = radeon_mmio_read32(RADEON_CONFIG_MEMSIZE);
            if (g_kapi->printk) {
                g_kapi->printk("[radeon5450] MMIO virt=0x%llx CONFIG_MEMSIZE=0x%x\n",
                               (unsigned long long)(uintptr_t)g_mmio,
                               g_memsize);
            }
        } else if (g_kapi->printk) {
            g_kapi->printk("[radeon5450] mmio_map basarisiz\n");
        }
    } else if (g_kapi->printk) {
        g_kapi->printk("[radeon5450] mmio_map bulunamadi veya BAR2 bos\n");
    }

    if (ops) {
        ops->read = radeon_read;
        ops->write = radeon_write;
        ops->control = radeon_control;
    }
    return 1;
}

void driver_exit(void) {
    if (g_kapi && g_kapi->printk) {
        g_kapi->printk("[radeon5450] kaldiriliyor\n");
    }
}