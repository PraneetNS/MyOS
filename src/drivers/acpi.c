/*
 * ACPI: finds the tables, and uses them to switch the machine off and to reset it.
 * There is no AML interpreter, so \_PTS and other methods are not run.
 */
#include "acpi.h"
#include "acpi_s5.h"
#include "../driver.h"
#include "../ioremap.h"
#include "../io.h"
#include "../multiboot2.h"
#include "../paging.h"
#include "../pci.h"
#include "../serial.h"
#include "../timer.h"
#include <string.h>

#define MB2_TAG_ACPI_OLD 14
#define MB2_TAG_ACPI_NEW 15

#define MAX_TABLE   (4u << 20) /* larger lengths are damage */
#define MAX_TABLES  128
#define SLP_EN      (1u << 13)
#define SCI_EN      1u
#define FADT_RESET  (1u << 10)
#define FADT_HW_REDUCED (1u << 20)

struct rsdp {
    char signature[8];
    uint8_t checksum;
    char oem[6];
    uint8_t revision;
    uint32_t rsdt;
    uint32_t length; /* from here on only with revision 2 */
    uint64_t xsdt;
    uint8_t checksum2;
    uint8_t reserved[3];
} __attribute__((packed));

struct table {
    char signature[4];
    uint32_t length;
    uint8_t revision;
    uint8_t checksum;
    char oem[6];
    char oem_table[8];
    uint32_t oem_revision;
    uint32_t creator;
    uint32_t creator_revision;
} __attribute__((packed));

struct address {
    uint8_t space; /* 0 memory, 1 ports, 2 PCI configuration */
    uint8_t bits;
    uint8_t offset;
    uint8_t access;
    uint64_t addr;
} __attribute__((packed));

struct fadt {
    struct table h;
    uint32_t facs;
    uint32_t dsdt;
    uint8_t reserved1;
    uint8_t profile;
    uint16_t sci_irq;
    uint32_t smi_cmd;
    uint8_t acpi_enable;
    uint8_t acpi_disable;
    uint8_t s4bios;
    uint8_t pstate;
    uint32_t pm1a_evt;
    uint32_t pm1b_evt;
    uint32_t pm1a_cnt;
    uint32_t pm1b_cnt;
    uint32_t pm2_cnt;
    uint32_t pm_timer;
    uint32_t gpe0;
    uint32_t gpe1;
    uint8_t pm1_evt_len;
    uint8_t pm1_cnt_len;
    uint8_t other[19];
    uint16_t boot_flags;
    uint8_t reserved2;
    uint32_t flags;
    struct address reset;
    uint8_t reset_value;
    uint16_t arm_flags;
    uint8_t minor;
    uint64_t x_facs;
    uint64_t x_dsdt;
    struct address x_pm1a_evt;
    struct address x_pm1b_evt;
    struct address x_pm1a_cnt;
    struct address x_pm1b_cnt;
    struct address x_pm2_cnt;
    struct address x_pm_timer;
    struct address x_gpe0;
    struct address x_gpe1;
    struct address sleep_control;
    struct address sleep_status;
} __attribute__((packed));

_Static_assert(__builtin_offsetof(struct fadt, flags) == 112, "FADT layout");
_Static_assert(__builtin_offsetof(struct fadt, x_dsdt) == 140, "FADT layout");
_Static_assert(sizeof(struct fadt) == 268, "FADT layout");

static struct rsdp s_boot_rsdp;
static int s_have_boot_rsdp = 0;
static struct fadt s_fadt; /* fields that the firmware's shorter table lacks are 0 */
static int s_have_fadt = 0;
static int s_have_s5 = 0;
static uint8_t s_s5[2];
/* Registers in memory are mapped at boot: mapping can fail and needs memory */
static volatile uint8_t* s_reset_mem;
static volatile uint8_t* s_sleep_mem;

static int sum_ok(const void* data, uint32_t len) {
    uint8_t sum = 0;
    for (uint32_t i = 0; i < len; i++) sum += ((const uint8_t*)data)[i];
    return sum == 0;
}

static int rsdp_ok(const struct rsdp* r) {
    if (memcmp(r->signature, "RSD PTR ", 8) != 0 || !sum_ok(r, 20)) return 0;
    return r->revision < 2 || (r->length == sizeof(struct rsdp) && sum_ok(r, sizeof(struct rsdp)));
}

void acpi_save_boot_info(uint64_t mb_info_addr) {
    if (!mb_info_addr) return;
    const uint8_t* p = (const uint8_t*)P2V(mb_info_addr);
    const uint8_t* end = p + *(const uint32_t*)p;
    p += 8;
    while (p + sizeof(struct mb2_tag) <= end) {
        const struct mb2_tag* tag = (const struct mb2_tag*)p;
        if (tag->type == MB2_TAG_TYPE_END || tag->size < sizeof(*tag) || tag->size > (uint64_t)(end - p)) return;
        if (tag->type == MB2_TAG_ACPI_OLD || tag->type == MB2_TAG_ACPI_NEW) {
            struct rsdp r;
            memset(&r, 0, sizeof(r));
            uint32_t n = tag->size - sizeof(*tag);
            memcpy(&r, tag + 1, n < sizeof(r) ? n : sizeof(r));
            if (n >= 20 && rsdp_ok(&r) && (!s_have_boot_rsdp || r.revision >= s_boot_rsdp.revision)) {
                s_boot_rsdp = r;
                s_have_boot_rsdp = 1;
            }
        }
        p += (tag->size + 7) & ~7u;
    }
}

static int scan_rsdp(uint64_t phys, uint32_t len, struct rsdp* out) {
    const uint8_t* p = (const uint8_t*)P2V(phys); /* the first megabyte is always mapped */
    for (uint32_t i = 0; i + sizeof(struct rsdp) <= len; i += 16) {
        if (memcmp(p + i, "RSD PTR ", 8) != 0) continue;
        memcpy(out, p + i, sizeof(*out));
        if (rsdp_ok(out)) return 0;
    }
    return -1;
}

static int find_rsdp(struct rsdp* out) {
    if (s_have_boot_rsdp) {
        *out = s_boot_rsdp;
        return 0;
    }
    uint32_t ebda = (uint32_t)*(const uint16_t*)P2V(0x40E) << 4;
    if (ebda >= 0x80000 && ebda <= 0x9FC00 && scan_rsdp(ebda, 1024, out) == 0) return 0;
    return scan_rsdp(0xE0000, 0x20000, out);
}

/* Maps a whole table after checking its length and checksum. Mappings are never given back. */
static const struct table* map_table(uint64_t phys) {
    if (!phys) return NULL;
    const struct table* h = ioremap(phys, sizeof(*h), 0);
    if (!h) return NULL;
    uint32_t len = h->length;
    char name[5] = { 0 };
    for (int i = 0; i < 4; i++) name[i] = h->signature[i] >= ' ' && h->signature[i] <= '~' ? h->signature[i] : '?';
    if (len < sizeof(*h) || len > MAX_TABLE) {
        kprintf("[acpi] %s at 0x%lx: bad length %u, ignored\n", name, (unsigned long)phys, len);
        return NULL;
    }
    if ((phys & 0xFFF) + len > 0x1000) h = ioremap(phys, len, 0);
    if (!h) return NULL;
    if (h->length != len || !sum_ok(h, len)) {
        kprintf("[acpi] %s at 0x%lx: bad checksum, ignored\n", name, (unsigned long)phys);
        return NULL;
    }
    kprintf("[acpi] %s at 0x%lx, %u bytes, revision %u\n", name, (unsigned long)phys, len, h->revision);
    return h;
}

static void look_for_s5(const struct table* t) {
    if (t && !s_have_s5 && acpi_find_s5((const uint8_t*)(t + 1), t->length - sizeof(*t), s_s5) == 0) s_have_s5 = 1;
}

static volatile uint8_t* map_register(const struct address* a) {
    return a->space == 0 && a->addr ? ioremap(a->addr, 1, IOMAP_NOCACHE) : NULL;
}

static int acpi_init(void) {
    struct rsdp r;
    if (find_rsdp(&r) != 0) {
        kprintf("[acpi] no tables found\n");
        return -1;
    }
    const struct table* root = NULL;
    uint32_t width = 8;
    if (r.revision >= 2 && r.xsdt) root = map_table(r.xsdt);
    if (!root || memcmp(root->signature, "XSDT", 4) != 0) {
        width = 4;
        root = map_table(r.rsdt);
        if (!root || memcmp(root->signature, "RSDT", 4) != 0) {
            kprintf("[acpi] no usable root table\n");
            return -1;
        }
    }

    uint32_t count = (root->length - sizeof(*root)) / width;
    if (count > MAX_TABLES) count = MAX_TABLES;
    const uint8_t* entries = (const uint8_t*)(root + 1);
    const struct table* ssdt[8];
    int ssdts = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint64_t phys = 0;
        memcpy(&phys, entries + i * width, width);
        const struct table* t = map_table(phys);
        if (!t) continue;
        if (memcmp(t->signature, "FACP", 4) == 0 && !s_have_fadt) {
            memcpy(&s_fadt, t, t->length < sizeof(s_fadt) ? t->length : sizeof(s_fadt));
            s_have_fadt = 1;
        } else if (memcmp(t->signature, "SSDT", 4) == 0 && ssdts < 8) {
            ssdt[ssdts++] = t;
        }
    }
    if (!s_have_fadt) {
        kprintf("[acpi] no FADT\n");
        return -1;
    }

    const struct table* dsdt = map_table(s_fadt.x_dsdt ? s_fadt.x_dsdt : s_fadt.dsdt);
    if (dsdt && memcmp(dsdt->signature, "DSDT", 4) == 0) look_for_s5(dsdt);
    for (int i = 0; i < ssdts; i++) look_for_s5(ssdt[i]);

    if (s_fadt.flags & FADT_RESET) s_reset_mem = map_register(&s_fadt.reset);
    if (s_fadt.flags & FADT_HW_REDUCED) s_sleep_mem = map_register(&s_fadt.sleep_control);
    if (s_have_s5) kprintf("[acpi] power off: S5 type %u/%u, PM1 control 0x%x/0x%x\n", s_s5[0], s_s5[1],
                           s_fadt.pm1a_cnt, s_fadt.pm1b_cnt);
    else kprintf("[acpi] power off: no \\_S5 package\n");
    if (s_fadt.flags & FADT_RESET) kprintf("[acpi] reset register: space %u address 0x%lx value 0x%x\n",
                                          s_fadt.reset.space, (unsigned long)s_fadt.reset.addr, s_fadt.reset_value);
    return 0;
}
DRIVER_INIT(acpi_init);

static void wait_ticks(uint32_t n) {
    uint32_t start = timer_get_ticks();
    while (timer_get_ticks() - start < n) asm volatile ("pause");
}

/* The 32-bit field, or on firmware that leaves it empty the port in the extended one */
static uint16_t pm1_port(uint32_t legacy, const struct address* x) {
    if (legacy) return legacy <= 0xFFFF ? (uint16_t)legacy : 0;
    return x->space == 1 && x->addr <= 0xFFFF ? (uint16_t)x->addr : 0;
}

/* Interrupts must be on: the waits count timer ticks */
void acpi_power_off(void) {
    if (!s_have_s5) return;
    if (s_fadt.flags & FADT_HW_REDUCED) {
        uint8_t v = (uint8_t)(s_s5[0] << 2 | 1u << 5);
        kprintf("[acpi] power off through the sleep control register\n");
        if (s_sleep_mem) *s_sleep_mem = v;
        else if (s_fadt.sleep_control.space == 1 && s_fadt.sleep_control.addr <= 0xFFFF && s_fadt.sleep_control.addr)
            outb((uint16_t)s_fadt.sleep_control.addr, v);
        wait_ticks(100);
        return;
    }

    uint16_t a = pm1_port(s_fadt.pm1a_cnt, &s_fadt.x_pm1a_cnt);
    uint16_t b = pm1_port(s_fadt.pm1b_cnt, &s_fadt.x_pm1b_cnt);
    if (!a) return;
    if (!(inw(a) & SCI_EN) && s_fadt.smi_cmd && s_fadt.smi_cmd <= 0xFFFF && s_fadt.acpi_enable) {
        /* The firmware owns the registers until it is told to hand them over */
        outb((uint16_t)s_fadt.smi_cmd, s_fadt.acpi_enable);
        for (int i = 0; i < 300 && !(inw(a) & SCI_EN); i++) wait_ticks(1);
    }
    kprintf("[acpi] power off through port 0x%x\n", a);
    uint16_t keep = (uint16_t)~(7u << 10 | SLP_EN);
    uint16_t va = (uint16_t)((inw(a) & keep) | s_s5[0] << 10);
    uint16_t vb = b ? (uint16_t)((inw(b) & keep) | s_s5[1] << 10) : 0;
    outw(a, va); /* type first, then the same with the enable bit */
    if (b) outw(b, vb);
    outw(a, va | SLP_EN);
    if (b) outw(b, vb | SLP_EN);
    wait_ticks(100);
}

void acpi_reset(void) {
    if (!s_have_fadt || !(s_fadt.flags & FADT_RESET)) return;
    const struct address* r = &s_fadt.reset;
    kprintf("[acpi] reset through the register at 0x%lx\n", (unsigned long)r->addr);
    if (r->space == 0 && s_reset_mem) {
        *s_reset_mem = s_fadt.reset_value;
    } else if (r->space == 1 && r->addr && r->addr <= 0xFFFF) {
        outb((uint16_t)r->addr, s_fadt.reset_value);
    } else if (r->space == 2) {
        /* Device, function and offset on bus 0 */
        pci_write_config_byte(0, (r->addr >> 32) & 0x1F, (r->addr >> 16) & 7, r->addr & 0xFF, s_fadt.reset_value);
    } else {
        return;
    }
    wait_ticks(20);
}
