/*
 * QEMU Sun4m & Sun4d & Sun4c System Emulator
 *
 * Copyright (c) 2003-2005 Fabrice Bellard
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "qemu/osdep.h"
#include "../display/sbus-gx.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "qemu/datadir.h"
#include "target/sparc/cpu.h"
#include "exec/target_page.h"
#include "hw/core/sysbus.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "hw/sparc/sun4m_iommu.h"
#include "hw/rtc/m48t59.h"
#include "migration/vmstate.h"
#include "hw/sparc/sparc32_dma.h"
#include "hw/block/fdc.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "system/system.h"
#include "net/net.h"
#include "hw/core/boards.h"
#include "hw/scsi/esp.h"
#include "sun4-common.h"
#include "hw/nvram/sun_nvram.h"
#include "hw/core/qdev-properties.h"
#include "hw/nvram/chrp_nvram.h"
#include "hw/nvram/fw_cfg.h"
#include "hw/char/escc.h"
#include "hw/core/nmi.h"
#include "hw/misc/empty_slot.h"
#include "hw/misc/unimp.h"
#include "hw/core/irq.h"
#include "hw/core/or-irq.h"
#include "hw/core/loader.h"
#include "exec/target_page.h"
#include "elf.h"
#include "trace.h"
#include "qom/object.h"

/* L1 page table descriptor overlay backing (referenced by int32_helper.c) */
uint8_t l1_ptd_backing[16];

/*
 * Sun4m architecture was used in the following machines:
 *
 * SPARCserver 6xxMP/xx
 * SPARCclassic (SPARCclassic Server)(SPARCstation LC) (4/15),
 * SPARCclassic X (4/10)
 * SPARCstation LX/ZX (4/30)
 * SPARCstation Voyager
 * SPARCstation 10/xx, SPARCserver 10/xx
 * SPARCstation 5, SPARCserver 5
 * SPARCstation 20/xx, SPARCserver 20
 * SPARCstation 4
 *
 * See for example: http://www.sunhelp.org/faq/sunref1.html
 */

#define KERNEL_LOAD_ADDR     0x00004000
#define CMDLINE_ADDR         0x007ff000
#define INITRD_LOAD_ADDR     0x00800000
#define PROM_SIZE_MAX        (1 * MiB)
#define PROM_VADDR           0xffd00000
#define PROM_FILENAME        "openbios-sparc32"
#define CFG_ADDR             0xd00000510ULL
#define FW_CFG_SUN4M_DEPTH   (FW_CFG_ARCH_LOCAL + 0x00)
#define FW_CFG_SUN4M_WIDTH   (FW_CFG_ARCH_LOCAL + 0x01)
#define FW_CFG_SUN4M_HEIGHT  (FW_CFG_ARCH_LOCAL + 0x02)

#define MAX_CPUS 16
#define MAX_PILS 16
#define MAX_VSIMMS 4

#define ESCC_CLOCK 4915200

struct sun4m_hwdef {
    hwaddr iommu_base, iommu_pad_base, iommu_pad_len, slavio_base;
    hwaddr intctl_base, counter_base, nvram_base, ms_kb_base;
    hwaddr serial_base, fd_base;
    hwaddr afx_base, idreg_base, dma_base, esp_base, le_base;
    hwaddr tcx_base, cs_base, apc_base, aux1_base, aux2_base;
    hwaddr bpp_base, dbri_base, sx_base;
    struct {
        hwaddr reg_base, vram_base;
    } vsimm[MAX_VSIMMS];
    hwaddr ecc_base;
    uint64_t max_mem;
    uint32_t ecc_version;
    uint32_t iommu_version;
    uint16_t machine_id;
    uint8_t nvram_machine_id;
};

struct Sun4mMachineClass {
    /*< private >*/
    MachineClass parent_obj;
    /*< public >*/
    const struct sun4m_hwdef *hwdef;
};

typedef struct Sun4mMachineState {
    MachineState parent_obj;
    bool openboot_nvram;
    bool openboot_smp;
    MemoryRegion mxcc[MAX_CPUS];
} Sun4mMachineState;
typedef struct Sun4mMachineClass Sun4mMachineClass;

#define TYPE_SUN4M_MACHINE MACHINE_TYPE_NAME("sun4m-common")
DECLARE_OBJ_CHECKERS(Sun4mMachineState, Sun4mMachineClass, SUN4M_MACHINE,
                     TYPE_SUN4M_MACHINE)

const char *fw_cfg_arch_key_name(uint16_t key)
{
    static const struct {
        uint16_t key;
        const char *name;
    } fw_cfg_arch_wellknown_keys[] = {
        {FW_CFG_SUN4M_DEPTH, "depth"},
        {FW_CFG_SUN4M_WIDTH, "width"},
        {FW_CFG_SUN4M_HEIGHT, "height"},
    };

    for (size_t i = 0; i < ARRAY_SIZE(fw_cfg_arch_wellknown_keys); i++) {
        if (fw_cfg_arch_wellknown_keys[i].key == key) {
            return fw_cfg_arch_wellknown_keys[i].name;
        }
    }
    return NULL;
}

static void fw_cfg_boot_set(void *opaque, const char *boot_device,
                            Error **errp)
{
    fw_cfg_modify_i16(opaque, FW_CFG_BOOT_DEVICE, boot_device[0]);
}

/* NVRAM persistence for real Sun firmware support.
 * When QEMU_NVRAM_FILE is set, loads NVRAM from that file at startup
 * and saves it back on VM stop/shutdown so firmware-written config
 * survives reboots.
 *
 * The MK48T08 NVRAM chip has 0x2000 bytes total:
 *   0x0000-0x1FF7  NVRAM (8184 bytes) — config data + IDPROM
 *   0x1FF8-0x1FFF  Clock/TOD registers (8 bytes, not persisted)
 * We persist all 0x1FF8 NVRAM bytes (the original code only did 0x1FF0,
 * which missed 8 bytes that may be part of the firmware's checksum).
 *
 * IMPORTANT: We use qemu_add_vm_change_state_handler() instead of
 * atexit() because the VM state change handler fires inside
 * vm_shutdown() BEFORE device teardown, so the MK48T08 device and
 * its buffer are still fully accessible.  atexit() runs AFTER
 * qemu_cleanup() destroys devices, so reading NVRAM there gives
 * stale or freed data. */
#define NVRAM_PERSIST_SIZE 0x1FF8

static Nvram *nvram_persist_dev;
static char *nvram_persist_path;

static void nvram_save_on_stop(void *opaque, bool running, RunState state)
{
    NvramClass *k;
    uint8_t buf[NVRAM_PERSIST_SIZE];
    unsigned int i;

    /* Save only when VM transitions from running to stopped */
    if (running || !nvram_persist_dev || !nvram_persist_path) {
        return;
    }
    k = NVRAM_GET_CLASS(nvram_persist_dev);
    for (i = 0; i < NVRAM_PERSIST_SIZE; i++) {
        buf[i] = (k->read)(nvram_persist_dev, i);
    }
    fprintf(stderr, "[NVRAM] save-on-stop (state=%d): saving %d bytes, "
            "cksum bytes: %02x %02x\n",
            state, NVRAM_PERSIST_SIZE, buf[0], buf[1]);
    g_file_set_contents(nvram_persist_path, (const gchar *)buf,
                        NVRAM_PERSIST_SIZE, NULL);
}

/*
 * Stock SPARCstation 4 OpenBoot 2.20 configuration. The IDPROM has a
 * separate checksum and is initialized by Sun_init_header().
 */
static void ss4_openboot_nvram_init(uint8_t *image)
{
    static const struct {
        const char *name;
        unsigned int offset;
        unsigned int size;
        const char *value;
    } strings[] = {
        { "boot-device", 0x02a8, 0x184, "disk" },
        { "diag-device", 0x042c, 0x184, "disk" },
        { "input-device", 0x0769, 0x22, "ttya" },
        { "output-device", 0x078b, 0x22, "ttya" },
    };
    static const uint8_t defaults[0x07ae] = {
        [0x029e] = 5, '4', '0', '1', '2', '3',
        [0x05b1] = 0xff,
        [0x05b3] = 0x07,
        [0x05b7] = 0x01, 0x22, 0x50,
        [0x05bc] = 12,
                   '9', '6', '0', '0', ',', '8', ',', 'n', ',', '1', ',', '-',
        [0x05ce] = 12,
                   '9', '6', '0', '0', ',', '8', ',', 'n', ',', '1', ',', '-',
        [0x05e0] = 0xff,
        [0x05e2] = 0xff,
        [0x07ad] = 0xff,
    };
    const char *values[ARRAY_SIZE(strings)];
    uint8_t checksum = 0x8b;

    memcpy(image, defaults, sizeof(defaults));
    for (size_t i = 0; i < ARRAY_SIZE(strings); i++) {
        values[i] = strings[i].value;
    }

    for (int i = 0; i < nb_prom_envs; i++) {
        const char *option = prom_envs[i];
        size_t j;

        for (j = 0; j < ARRAY_SIZE(strings); j++) {
            size_t len = strlen(strings[j].name);

            if (!strncmp(option, strings[j].name, len) && option[len] == '=') {
                values[j] = option + len + 1;
                break;
            }
        }
        if (j < ARRAY_SIZE(strings)) {
            continue;
        }

        if (!strcmp(option, "auto-boot?=true")) {
            image[0x05b1] = 0xff;
        } else if (!strcmp(option, "auto-boot?=false")) {
            image[0x05b1] = 0;
        } else if (!strcmp(option, "diag-switch?=true")) {
            image[1] = 0xff;
        } else if (!strcmp(option, "diag-switch?=false")) {
            image[1] = 0;
        } else {
            error_report("Unsupported SS-4 OpenBoot -prom-env setting: %s",
                         option);
            exit(EXIT_FAILURE);
        }
    }

    for (size_t i = 0; i < ARRAY_SIZE(strings); i++) {
        size_t len = strlen(values[i]);
        unsigned int offset = strings[i].offset;

        if (len >= strings[i].size || len > UINT8_MAX) {
            error_report("SS-4 OpenBoot %s is too long", strings[i].name);
            exit(EXIT_FAILURE);
        }
        image[offset] = len;
        memcpy(&image[offset + 1], values[i], len);
    }

    /*
     * XOR residue for the 2.20 configuration. All nonzero bytes in the
     * seeded configuration are inside this range, except diag-switch?.
     * Leave the unused portion of the configuration zero-filled.
     */
    for (size_t i = 0x20; i < sizeof(defaults); i++) {
        checksum ^= image[i];
    }
    image[0] = checksum;
}

static void nvram_init(Nvram *nvram, uint8_t *macaddr,
                       const char *cmdline, const char *boot_devices,
                       ram_addr_t RAM_size, uint32_t kernel_size,
                       int width, int height, int depth,
                       int nvram_machine_id, const char *arch,
                       bool openboot_nvram)
{
    unsigned int i;
    uint8_t image[NVRAM_PERSIST_SIZE];
    NvramClass *k = NVRAM_GET_CLASS(nvram);
    const char *nvram_file = getenv("QEMU_NVRAM_FILE");
    int loaded = 0;

    memset(image, '\0', sizeof(image));

    if (openboot_nvram) {
        if (nvram_file && nvram_file[0]) {
            error_report("openboot-nvram cannot be used with QEMU_NVRAM_FILE");
            exit(EXIT_FAILURE);
        }
        ss4_openboot_nvram_init(image);
        Sun_init_header((struct Sun_nvram *)&image[0x1fd8], macaddr,
                        nvram_machine_id);
        for (i = 0; i < NVRAM_PERSIST_SIZE; i++) {
            (k->write)(nvram, i, image[i]);
        }
        return;
    }

    /* Try to load NVRAM from persistent file */
    if (nvram_file && nvram_file[0]) {
        gchar *data = NULL;
        gsize len = 0;
        fprintf(stderr, "[NVRAM] loading from %s\n", nvram_file);
        if (g_file_get_contents(nvram_file, &data, &len, NULL)) {
            fprintf(stderr, "[NVRAM] file size = %lu bytes\n", (unsigned long)len);
            if (len <= sizeof(image)) {
                memcpy(image, data, len);
                loaded = 1;
                fprintf(stderr, "[NVRAM] loaded OK, cksum bytes: %02x %02x\n",
                        image[0], image[1]);
            } else {
                fprintf(stderr, "[NVRAM] file too large (%lu > %lu), skipping\n",
                        (unsigned long)len, (unsigned long)sizeof(image));
            }
        } else {
            fprintf(stderr, "[NVRAM] file not found or unreadable\n");
        }
        g_free(data);

        /* Register save-on-stop handler — fires before device teardown */
        if (!nvram_persist_dev) {
            nvram_persist_path = g_strdup(nvram_file);
            nvram_persist_dev = nvram;
            qemu_add_vm_change_state_handler(nvram_save_on_stop, NULL);
        }
    }

    if (loaded) {
        /* File loaded — write it verbatim to the device.
         * The IDPROM, config variables, checksums — everything comes
         * from the file.  We do NOT call Sun_init_header() because
         * that would overwrite the file's IDPROM with QEMU's fake
         * 52:54:00 MAC.  The seed file (nvram-seed.py) or a previous
         * firmware session already has a correct IDPROM with a real
         * Sun OUI (08:00:20). */
        fprintf(stderr, "[NVRAM] writing %d bytes to device (verbatim from file)\n",
                NVRAM_PERSIST_SIZE);
        for (i = 0; i < NVRAM_PERSIST_SIZE; i++) {
            (k->write)(nvram, i, image[i]);
        }
    } else {
        /* No file — zero-fill NVRAM.  Firmware will detect bad
         * checksum, reset config to defaults, and our save-on-stop
         * handler persists the result for subsequent boots.
         * We still need Sun_init_header() here as a fallback so the
         * firmware has SOME IDPROM rather than all-zeros. */
        fprintf(stderr, "[NVRAM] no file loaded — writing IDPROM only "
                "(firmware will init defaults)\n");
        Sun_init_header((struct Sun_nvram *)&image[0x1fd8], macaddr,
                        nvram_machine_id);
        fprintf(stderr, "[NVRAM] writing %d bytes to device\n",
                NVRAM_PERSIST_SIZE);
        for (i = 0; i < NVRAM_PERSIST_SIZE; i++) {
            (k->write)(nvram, i, image[i]);
        }
    }

    /* Readback verify first 2 bytes */
    {
        uint8_t v0 = (k->read)(nvram, 0);
        uint8_t v1 = (k->read)(nvram, 1);
        fprintf(stderr, "[NVRAM] readback: bytes[0,1] = %02x %02x (expected %02x %02x) %s\n",
                v0, v1, image[0], image[1],
                (v0 == image[0] && v1 == image[1]) ? "OK" : "MISMATCH!");
    }
}

static void cpu_kick_irq(SPARCCPU *cpu)
{
    CPUSPARCState *env = &cpu->env;
    CPUState *cs = CPU(cpu);

    cs->halted = 0;
    cpu_check_irqs(env);
    qemu_cpu_kick(cs);
}

void sun4_cpu_set_irq(void *opaque, int irq, int level)
{
    SPARCCPU *cpu = opaque;
    CPUSPARCState *env = &cpu->env;

    if (level) {
        trace_sun4m_cpu_set_irq_raise(irq);
        env->pil_in |= 1 << irq;
        cpu_kick_irq(cpu);
    } else {
        trace_sun4m_cpu_set_irq_lower(irq);
        env->pil_in &= ~(1 << irq);
        cpu_check_irqs(env);
    }
}

static void sun4m_cpu_reset(void *opaque)
{
    SPARCCPU *cpu = opaque;
    CPUState *cs = CPU(cpu);

    cpu_reset(cs);
}


static uint64_t translate_kernel_address(void *opaque, uint64_t addr)
{
    return addr - 0xf0000000ULL;
}

static unsigned long sun4m_load_kernel(const char *kernel_filename,
                                       const char *initrd_filename,
                                       ram_addr_t RAM_size,
                                       uint32_t *initrd_size)
{
    int linux_boot;
    unsigned int i;
    long kernel_size;
    uint8_t *ptr;

    linux_boot = (kernel_filename != NULL);

    kernel_size = 0;
    if (linux_boot) {
        kernel_size = load_elf(kernel_filename, NULL,
                               translate_kernel_address, NULL,
                               NULL, NULL, NULL, NULL,
                               ELFDATA2MSB, EM_SPARC, 0, 0);
        if (kernel_size < 0)
            kernel_size = load_aout(kernel_filename, KERNEL_LOAD_ADDR,
                                    RAM_size - KERNEL_LOAD_ADDR, true,
                                    TARGET_PAGE_SIZE);
        if (kernel_size < 0)
            kernel_size = load_image_targphys(kernel_filename,
                                              KERNEL_LOAD_ADDR,
                                              RAM_size - KERNEL_LOAD_ADDR,
                                              NULL);
        if (kernel_size < 0) {
            error_report("could not load kernel '%s'", kernel_filename);
            exit(1);
        }

        /* load initrd */
        *initrd_size = 0;
        if (initrd_filename) {
            *initrd_size = load_image_targphys(initrd_filename,
                                               INITRD_LOAD_ADDR,
                                               RAM_size - INITRD_LOAD_ADDR,
                                               NULL);
            if ((int)*initrd_size < 0) {
                error_report("could not load initial ram disk '%s'",
                             initrd_filename);
                exit(1);
            }
        }
        if (*initrd_size > 0) {
            for (i = 0; i < 64 * TARGET_PAGE_SIZE; i += TARGET_PAGE_SIZE) {
                ptr = rom_ptr(KERNEL_LOAD_ADDR + i, 24);
                if (ptr && ldl_p(ptr) == 0x48647253) { /* HdrS */
                    stl_p(ptr + 16, INITRD_LOAD_ADDR);
                    stl_p(ptr + 20, *initrd_size);
                    break;
                }
            }
        }
    }
    return kernel_size;
}

static void *iommu_init(hwaddr addr, uint32_t version, qemu_irq irq,
                        bool per_cpu_mid)
{
    DeviceState *dev;
    SysBusDevice *s;

    dev = qdev_new(TYPE_SUN4M_IOMMU);
    qdev_prop_set_bit(dev, "per-cpu-mid", per_cpu_mid);
    qdev_prop_set_uint32(dev, "version", version);
    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);
    sysbus_connect_irq(s, 0, irq);
    sysbus_mmio_map(s, 0, addr);

    return s;
}

static void *sparc32_dma_init(hwaddr dma_base,
                              hwaddr esp_base, qemu_irq espdma_irq,
                              hwaddr le_base, qemu_irq ledma_irq,
                              MACAddr *mac)
{
    DeviceState *dma;
    ESPDMADeviceState *espdma;
    LEDMADeviceState *ledma;
    SysBusESPState *esp;
    SysBusPCNetState *lance;
    NICInfo *nd = qemu_find_nic_info("lance", true, NULL);

    dma = qdev_new(TYPE_SPARC32_DMA);
    espdma = SPARC32_ESPDMA_DEVICE(object_resolve_path_component(
                                   OBJECT(dma), "espdma"));

    esp = SYSBUS_ESP(object_resolve_path_component(OBJECT(espdma), "esp"));

    ledma = SPARC32_LEDMA_DEVICE(object_resolve_path_component(
                                 OBJECT(dma), "ledma"));

    lance = SYSBUS_PCNET(object_resolve_path_component(
                         OBJECT(ledma), "lance"));

    if (nd) {
        qdev_set_nic_properties(DEVICE(lance), nd);
        memcpy(mac->a, nd->macaddr.a, sizeof(mac->a));
    } else {
        qemu_macaddr_default_if_unset(mac);
        qdev_prop_set_macaddr(DEVICE(lance), "mac", mac->a);
    }

    sysbus_realize_and_unref(SYS_BUS_DEVICE(dma), &error_fatal);

    sysbus_connect_irq(SYS_BUS_DEVICE(espdma), 0, espdma_irq);

    sysbus_connect_irq(SYS_BUS_DEVICE(ledma), 0, ledma_irq);

    sysbus_mmio_map(SYS_BUS_DEVICE(dma), 0, dma_base);

    sysbus_mmio_map(SYS_BUS_DEVICE(esp), 0, esp_base);
    scsi_bus_legacy_handle_cmdline(&esp->esp.bus);

    sysbus_mmio_map(SYS_BUS_DEVICE(lance), 0, le_base);

    return dma;
}

static DeviceState *slavio_intctl_init(hwaddr addr,
                                       hwaddr addrg,
                                       unsigned int smp_cpus,
                                       DeviceState **cpus)
{
    DeviceState *dev;
    SysBusDevice *s;
    unsigned int i, j;

    dev = qdev_new("slavio_intctl");

    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);

    for (i = 0; i < smp_cpus; i++) {
        for (j = 0; j < MAX_PILS; j++) {
            sysbus_connect_irq(s, i * MAX_PILS + j,
                               qdev_get_gpio_in_named(cpus[i], "pil", j));
        }
    }
    sysbus_mmio_map(s, 0, addrg);
    for (i = 0; i < MAX_CPUS; i++) {
        sysbus_mmio_map(s, i + 1, addr + i * TARGET_PAGE_SIZE);
    }

    return dev;
}

#define SYS_TIMER_OFFSET      0x10000ULL
#define CPU_TIMER_OFFSET(cpu) (0x1000ULL * cpu)

static void slavio_timer_init_all(hwaddr addr, qemu_irq master_irq,
                                  qemu_irq *cpu_irqs, unsigned int num_cpus)
{
    DeviceState *dev;
    SysBusDevice *s;
    unsigned int i;

    dev = qdev_new("slavio_timer");
    qdev_prop_set_uint32(dev, "num_cpus", num_cpus);
    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);
    sysbus_connect_irq(s, 0, master_irq);
    sysbus_mmio_map(s, 0, addr + SYS_TIMER_OFFSET);

    for (i = 0; i < MAX_CPUS; i++) {
        sysbus_mmio_map(s, i + 1, addr + (hwaddr)CPU_TIMER_OFFSET(i));
        sysbus_connect_irq(s, i + 1, cpu_irqs[i]);
    }
}

static qemu_irq  slavio_system_powerdown;

static void slavio_powerdown_req(Notifier *n, void *opaque)
{
    qemu_irq_raise(slavio_system_powerdown);
}

static Notifier slavio_system_powerdown_notifier = {
    .notify = slavio_powerdown_req
};

#define MISC_LEDS 0x01600000
#define MISC_CFG  0x01800000
#define MISC_DIAG 0x01a00000
#define MISC_MDM  0x01b00000
#define MISC_SYS  0x01f00000

static void slavio_misc_init(hwaddr base,
                             hwaddr aux1_base,
                             hwaddr aux2_base, qemu_irq irq,
                             qemu_irq fdc_tc)
{
    DeviceState *dev;
    SysBusDevice *s;

    dev = qdev_new("slavio_misc");
    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);
    if (base) {
        /* 8 bit registers */
        /* Slavio control */
        sysbus_mmio_map(s, 0, base + MISC_CFG);
        /* Diagnostics */
        sysbus_mmio_map(s, 1, base + MISC_DIAG);
        /* Modem control */
        sysbus_mmio_map(s, 2, base + MISC_MDM);
        /* 16 bit registers */
        /* ss600mp diag LEDs */
        sysbus_mmio_map(s, 3, base + MISC_LEDS);
        /* 32 bit registers */
        /* System control */
        sysbus_mmio_map(s, 4, base + MISC_SYS);
    }
    if (aux1_base) {
        /* AUX 1 (Misc System Functions) */
        sysbus_mmio_map(s, 5, aux1_base);
    }
    if (aux2_base) {
        /* AUX 2 (Software Powerdown Control) */
        sysbus_mmio_map(s, 6, aux2_base);
    }
    sysbus_connect_irq(s, 0, irq);
    sysbus_connect_irq(s, 1, fdc_tc);
    slavio_system_powerdown = qdev_get_gpio_in(dev, 0);
    qemu_register_powerdown_notifier(&slavio_system_powerdown_notifier);
}

static void ecc_init(hwaddr base, qemu_irq irq, uint32_t version)
{
    DeviceState *dev;
    SysBusDevice *s;

    dev = qdev_new("eccmemctl");
    qdev_prop_set_uint32(dev, "version", version);
    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);
    sysbus_connect_irq(s, 0, irq);
    sysbus_mmio_map(s, 0, base);
    if (version == 0) { // SS-600MP only
        sysbus_mmio_map(s, 1, base + 0x1000);
    }
}


static void tcx_init(hwaddr addr, qemu_irq irq, int vram_size, int width,
                     int height, int depth)
{
    DeviceState *dev;
    SysBusDevice *s;

    dev = qdev_new("sun-tcx");
    qdev_prop_set_uint32(dev, "vram_size", vram_size);
    qdev_prop_set_uint16(dev, "width", width);
    qdev_prop_set_uint16(dev, "height", height);
    qdev_prop_set_uint16(dev, "depth", depth);
    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);

    /* 10/ROM : FCode ROM */
    sysbus_mmio_map(s, 0, addr);
    /* 2/STIP : Stipple */
    sysbus_mmio_map(s, 1, addr + 0x04000000ULL);
    /* 3/BLIT : Blitter */
    sysbus_mmio_map(s, 2, addr + 0x06000000ULL);
    /* 5/RSTIP : Raw Stipple */
    sysbus_mmio_map(s, 3, addr + 0x0c000000ULL);
    /* 6/RBLIT : Raw Blitter */
    sysbus_mmio_map(s, 4, addr + 0x0e000000ULL);
    /* 7/TEC : Transform Engine */
    sysbus_mmio_map(s, 5, addr + 0x00700000ULL);
    /* 8/CMAP : BT458 DAC (legacy, kept at 0x200000 for OpenBIOS compat) */
    sysbus_mmio_map(s, 6, addr + 0x00200000ULL);
    /* 9/THC : Cursor, video control at 0x300000 (firmware uses this) */
    if (depth == 8) {
        sysbus_mmio_map(s, 7, addr + 0x00300000ULL);
    } else {
        sysbus_mmio_map(s, 7, addr + 0x00301000ULL);
    }
    /* 9b/THC mirror at 0x700000 (Solaris kernel driver uses this) */
    sysbus_mmio_map(s, 8, addr + 0x00700000ULL);
    /* 11/DAC-DATA : BT458 palette data at 0x240000 (real SS-4 FCode `dac`) */
    sysbus_mmio_map(s, 9, addr + 0x00240000ULL);
    /* 12/DAC-CTRL : BT458 address/overlay at 0x280000 (real SS-4 FCode `dhc`) */
    sysbus_mmio_map(s, 10, addr + 0x00280000ULL);
    /* 0/DFB8 : 8-bit plane */
    sysbus_mmio_map(s, 11, addr + 0x00800000ULL);
    /* 1/DFB24 : 24bit plane */
    sysbus_mmio_map(s, 12, addr + 0x02000000ULL);
    /* 4/RDFB32: Raw framebuffer. Control plane */
    sysbus_mmio_map(s, 13, addr + 0x0a000000ULL);
    /* 9/THC24bits : NetBSD writes here even with 8-bit display: dummy */
    if (depth == 8) {
        sysbus_mmio_map(s, 14, addr + 0x00301000ULL);
    }

    sysbus_connect_irq(s, 0, irq);
}

static void cg3_init(hwaddr addr, qemu_irq irq, int vram_size, int width,
                     int height, int depth)
{
    DeviceState *dev;
    SysBusDevice *s;

    dev = qdev_new("cgthree");
    qdev_prop_set_uint32(dev, "vram-size", vram_size);
    qdev_prop_set_uint16(dev, "width", width);
    qdev_prop_set_uint16(dev, "height", height);
    qdev_prop_set_uint16(dev, "depth", depth);
    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);

    /* FCode ROM */
    sysbus_mmio_map(s, 0, addr);
    /* DAC */
    sysbus_mmio_map(s, 1, addr + 0x400000ULL);
    /* 8-bit plane */
    sysbus_mmio_map(s, 2, addr + 0x800000ULL);

    sysbus_connect_irq(s, 0, irq);
}

/* NCR89C100/MACIO Internal ID register */

#define TYPE_MACIO_ID_REGISTER "macio_idreg"

static const uint8_t idreg_data[] = { 0xfe, 0x81, 0x01, 0x03 };

static void idreg_init(hwaddr addr)
{
    DeviceState *dev;
    SysBusDevice *s;

    dev = qdev_new(TYPE_MACIO_ID_REGISTER);
    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);

    sysbus_mmio_map(s, 0, addr);
    address_space_write_rom(&address_space_memory, addr,
                            MEMTXATTRS_UNSPECIFIED,
                            idreg_data, sizeof(idreg_data));
}

OBJECT_DECLARE_SIMPLE_TYPE(IDRegState, MACIO_ID_REGISTER)

struct IDRegState {
    SysBusDevice parent_obj;

    MemoryRegion mem;
};

static void idreg_realize(DeviceState *ds, Error **errp)
{
    IDRegState *s = MACIO_ID_REGISTER(ds);
    SysBusDevice *dev = SYS_BUS_DEVICE(ds);

    if (!memory_region_init_rom(&s->mem, OBJECT(ds), "sun4m.idreg",
                                sizeof(idreg_data), errp)) {
        return;
    }
    sysbus_init_mmio(dev, &s->mem);
}

static void idreg_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = idreg_realize;
}

static const TypeInfo idreg_info = {
    .name          = TYPE_MACIO_ID_REGISTER,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(IDRegState),
    .class_init    = idreg_class_init,
};

#define TYPE_TCX_AFX "tcx_afx"
OBJECT_DECLARE_SIMPLE_TYPE(AFXState, TCX_AFX)

struct AFXState {
    SysBusDevice parent_obj;

    MemoryRegion mem;
    uint32_t afx_reg;
};

/* SS-5 TCX AFX register */
static void afx_init(hwaddr addr)
{
    DeviceState *dev;
    SysBusDevice *s;

    dev = qdev_new(TYPE_TCX_AFX);
    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);

    sysbus_mmio_map(s, 0, addr);
}

static uint64_t afx_mem_read(void *opaque, hwaddr addr, unsigned size)
{
    /*
     * The SS-4 OBP firmware audio FCode probes my-address + 0xe000000
     * (the AFX register at 0x6e000000) via a byte read (c@) and aborts
     * if the result is zero.  Return non-zero so the firmware continues
     * to create the SUNW,CS4231 device node.
     */
    AFXState *s = opaque;
    uint32_t value = s->afx_reg;

    /* Extract the correct byte for sub-word big-endian access */
    if (size == 1) {
        unsigned byte_offset = addr & 3;
        return (value >> (8 * (3 - byte_offset))) & 0xff;
    }
    return value;
}

static void afx_mem_write(void *opaque, hwaddr addr,
                          uint64_t val, unsigned size)
{
    AFXState *s = opaque;
    s->afx_reg = val;
}

static const MemoryRegionOps afx_mem_ops = {
    .read = afx_mem_read,
    .write = afx_mem_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
};

static void afx_realize(DeviceState *ds, Error **errp)
{
    AFXState *s = TCX_AFX(ds);
    SysBusDevice *dev = SYS_BUS_DEVICE(ds);

    s->afx_reg = 0x01000000;  /* non-zero MSB for firmware byte probe */
    memory_region_init_io(&s->mem, OBJECT(ds), &afx_mem_ops, s,
                          "sun4m.afx", 4);
    sysbus_init_mmio(dev, &s->mem);
}

static void afx_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = afx_realize;
}

static const TypeInfo afx_info = {
    .name          = TYPE_TCX_AFX,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(AFXState),
    .class_init    = afx_class_init,
};

#define TYPE_OPENPROM "openprom"
typedef struct PROMState PROMState;
DECLARE_INSTANCE_CHECKER(PROMState, OPENPROM,
                         TYPE_OPENPROM)

struct PROMState {
    SysBusDevice parent_obj;

    MemoryRegion prom;
};

/* Boot PROM (OpenBIOS) */
static uint64_t translate_prom_address(void *opaque, uint64_t addr)
{
    hwaddr *base_addr = (hwaddr *)opaque;
    return addr + *base_addr - PROM_VADDR;
}

void sun4_prom_init(hwaddr addr, const char *bios_name, bool openboot_nvram)
{
    DeviceState *dev;
    SysBusDevice *s;
    char *filename;
    int ret;

    dev = qdev_new(TYPE_OPENPROM);
    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);

    sysbus_mmio_map(s, 0, addr);

    /* load boot prom */
    if (bios_name == NULL) {
        bios_name = PROM_FILENAME;
    }
    filename = qemu_find_file(QEMU_FILE_TYPE_BIOS, bios_name);
    if (filename && openboot_nvram) {
        g_autofree gchar *data = NULL;
        g_autofree gchar *digest = NULL;
        gsize len;

        if (g_file_get_contents(filename, &data, &len, NULL)) {
            digest = g_compute_checksum_for_data(G_CHECKSUM_SHA256,
                                                 (const guchar *)data, len);
        }
        if (g_strcmp0(digest, "af41b8710a11262bc1ce20b7738cdaec"
                              "2d03c2b1b2dc021e6b9ec83eb0d8b83b")) {
            error_report("openboot-nvram requires stock SS-4 OpenBoot 2.20");
            exit(EXIT_FAILURE);
        }
    }

    if (filename) {
        ret = load_elf(filename, NULL,
                       translate_prom_address, &addr, NULL,
                       NULL, NULL, NULL, ELFDATA2MSB, EM_SPARC, 0, 0);
        if (ret < 0 || ret > PROM_SIZE_MAX) {
            ret = load_image_targphys(filename, addr, PROM_SIZE_MAX, NULL);
        }
        g_free(filename);
    } else {
        ret = -1;
    }
    if (ret < 0 || ret > PROM_SIZE_MAX) {
        error_report("could not load prom '%s'", bios_name);
        exit(1);
    }
}

static void prom_realize(DeviceState *ds, Error **errp)
{
    PROMState *s = OPENPROM(ds);
    SysBusDevice *dev = SYS_BUS_DEVICE(ds);

    if (!memory_region_init_rom(&s->prom, OBJECT(ds), "sun4m.prom",
                                PROM_SIZE_MAX, errp)) {
        return;
    }
    sysbus_init_mmio(dev, &s->prom);
}

static void prom_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = prom_realize;
}

static const TypeInfo prom_info = {
    .name          = TYPE_OPENPROM,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(PROMState),
    .class_init    = prom_class_init,
};

#define TYPE_SUN4M_MEMORY "memory"
typedef struct RamDevice RamDevice;
DECLARE_INSTANCE_CHECKER(RamDevice, SUN4M_RAM,
                         TYPE_SUN4M_MEMORY)

struct RamDevice {
    SysBusDevice parent_obj;
    HostMemoryBackend *memdev;
};

/* System RAM */
static void ram_realize(DeviceState *dev, Error **errp)
{
    RamDevice *d = SUN4M_RAM(dev);
    MemoryRegion *ram = host_memory_backend_get_memory(d->memdev);

    sysbus_init_mmio(SYS_BUS_DEVICE(dev), ram);
}

static void ram_initfn(Object *obj)
{
    RamDevice *d = SUN4M_RAM(obj);
    object_property_add_link(obj, "memdev", TYPE_MEMORY_BACKEND,
                             (Object **)&d->memdev,
                             object_property_allow_set_link,
                             OBJ_PROP_LINK_STRONG);
    object_property_set_description(obj, "memdev", "Set RAM backend"
                                    "Valid value is ID of a hostmem backend");
}

static void ram_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = ram_realize;
}

static const TypeInfo ram_info = {
    .name          = TYPE_SUN4M_MEMORY,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RamDevice),
    .instance_init = ram_initfn,
    .class_init    = ram_class_init,
};

/* The SS20 PROM probes each module's MXCC via its MBus slot. */
static uint64_t ss20_mxcc_read(void *opaque, hwaddr addr, unsigned size)
{
    CPUSPARCState *env = opaque;

    switch (addr) {
    case 0x100:
    case 0x200:
        return sparc_mxcc_stream_status(env, addr == 0x200) >> 32;
    case 0x104:
    case 0x204:
        return (uint32_t)qatomic_read(&env->mxccregs[addr == 0x204]);
    case 0x300:
        return qatomic_read(&env->mxccregs[2]) >> 32;
    case 0x304:
        return (uint32_t)qatomic_read(&env->mxccregs[2]);
    case 0xa04:
        return (uint32_t)qatomic_read(&env->mxccregs[3]);
    case 0xf04:
        return (uint32_t)qatomic_read(&env->mxccregs[7]);
    default:
        return 0;
    }
}

static void ss20_mxcc_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    CPUSPARCState *env = opaque;

    if (addr == 0xa04) {
        uint64_t high = qatomic_read(&env->mxccregs[3]) & 0xffffffff00000000ULL;

        qatomic_set(&env->mxccregs[3], high | (uint32_t)val);
    }
}

static const MemoryRegionOps ss20_mxcc_ops = {
    .read = ss20_mxcc_read,
    .write = ss20_mxcc_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static DeviceState *cpu_devinit(const char *cpu_type, unsigned int id,
                                uint64_t prom_addr, bool openboot_smp)
{
    SPARCCPU *cpu;
    CPUSPARCState *env;
    DeviceState *cpudev;

    cpu = SPARC_CPU(object_new(cpu_type));
    env = &cpu->env;
    cpudev = DEVICE(cpu);

    qemu_register_reset(sun4m_cpu_reset, cpu);
    object_property_set_bool(OBJECT(cpu), "start-powered-off", id != 0,
                             &error_abort);
    qdev_init_gpio_in_named(cpudev, sun4_cpu_set_irq, "pil", MAX_PILS);
    qdev_realize_and_unref(cpudev, NULL, &error_fatal);
    cpu_sparc_set_id(env, id);
    env->ss20_smp = openboot_smp;
    env->prom_addr = prom_addr;
    return cpudev;
}

static void dummy_fdc_tc(void *opaque, int irq, int level)
{
}

static void sun4m_hw_init(MachineState *machine)
{
    const struct sun4m_hwdef *hwdef = SUN4M_MACHINE_GET_CLASS(machine)->hwdef;
    DeviceState *slavio_intctl;
    unsigned int i;
    Nvram *nvram;
    qemu_irq slavio_irq[32], slavio_cpu_irq[MAX_CPUS];
    qemu_irq fdc_tc;
    unsigned long kernel_size;
    uint32_t initrd_size;
    DriveInfo *fd[MAX_FD];
    FWCfgState *fw_cfg;
    DeviceState *dev, *ms_kb_orgate, *serial_orgate, *sbus3_orgate;
    DeviceState *cpus[MAX_CPUS];
    SysBusDevice *s;
    unsigned int smp_cpus = machine->smp.cpus;
    unsigned int max_cpus = machine->smp.max_cpus;
    bool openboot_smp = SUN4M_MACHINE(machine)->openboot_smp;
    HostMemoryBackend *ram_memdev = machine->memdev;
    MACAddr hostid;

    if (machine->ram_size > hwdef->max_mem) {
        error_report("Too much memory for this machine: %" PRId64 ","
                     " maximum %" PRId64,
                     machine->ram_size / MiB, hwdef->max_mem / MiB);
        exit(1);
    }

    /* Sun OpenBoot parks the other MBus modules in its own startup loop. */
    for (i = 0; i < smp_cpus; i++) {
        CPUSPARCState *env;

        cpus[i] = cpu_devinit(machine->cpu_type, i, hwdef->slavio_base,
                              openboot_smp);
        env = &SPARC_CPU(cpus[i])->env;
        if (openboot_smp && env->def.mxcc_version) {
            MemoryRegion *mr = &SUN4M_MACHINE(machine)->mxcc[i];

            memory_region_init_io(mr, OBJECT(machine), &ss20_mxcc_ops,
                                  env, "ss20-mxcc", 0x1000);
            memory_region_add_subregion(get_system_memory(),
                                        0xff8c00000ULL + (i << 24), mr);
        }
    }

    /* Create and map RAM frontend */
    dev = qdev_new("memory");
    object_property_set_link(OBJECT(dev), "memdev", OBJECT(ram_memdev), &error_fatal);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0);

    /* models without ECC don't trap when missing ram is accessed */
    if (!hwdef->ecc_base) {
        empty_slot_init("ecc", machine->ram_size,
                        hwdef->max_mem - machine->ram_size);
    }

    sun4_prom_init(hwdef->slavio_base, machine->firmware,
              SUN4M_MACHINE(machine)->openboot_nvram);

    slavio_intctl = slavio_intctl_init(hwdef->intctl_base,
                                       hwdef->intctl_base + 0x10000ULL,
                                       smp_cpus,
                                       cpus);

    for (i = 0; i < 32; i++) {
        slavio_irq[i] = qdev_get_gpio_in(slavio_intctl, i);
    }
    for (i = 0; i < MAX_CPUS; i++) {
        slavio_cpu_irq[i] = qdev_get_gpio_in(slavio_intctl, 32 + i);
    }

    if (hwdef->idreg_base) {
        idreg_init(hwdef->idreg_base);
    }

    if (hwdef->afx_base) {
        afx_init(hwdef->afx_base);
    }

    iommu_init(hwdef->iommu_base, hwdef->iommu_version, slavio_irq[30],
               openboot_smp);

    if (hwdef->iommu_pad_base) {
        /* On the real hardware (SS-5, LX) the MMU is not padded, but aliased.
           Software shouldn't use aliased addresses, neither should it crash
           when does. Using empty_slot instead of aliasing can help with
           debugging such accesses */
        empty_slot_init("iommu.alias",
                        hwdef->iommu_pad_base, hwdef->iommu_pad_len);
    }

    sparc32_dma_init(hwdef->dma_base,
                     hwdef->esp_base, slavio_irq[18],
                     hwdef->le_base, slavio_irq[16], &hostid);

    /* Default graphic_width/height/depth when no -g WxHxD specified
     * (QEMU default behaviour before commit 5f0aff17c8 accidentally
     * dropped all three blocks). Without these, any invocation without
     * an explicit -g fails with "Unsupported depth: 0" or
     * "Unsupported resolution: 0 x 0" before the VGA_NONE check has a
     * chance to gate on -nographic — surfaced as snapshot:bare boot
     * failure. */
    if (!graphic_width) {
        graphic_width = 1024;
    }
    if (!graphic_height) {
        graphic_height = 768;
    }
    if (!graphic_depth) {
        graphic_depth = 8;
    }
    if (graphic_depth != 8 && graphic_depth != 24) {
        error_report("Unsupported depth: %d", graphic_depth);
        exit (1);
    }
    /*
     * OR gate for SBus slot 3 level 5 interrupt (slavio bit 11 → PIL 9).
     * Shared between TCX/CG3 (display) and CS4231 (audio).
     */
    sbus3_orgate = qdev_new(TYPE_OR_IRQ);
    object_property_set_int(OBJECT(sbus3_orgate), "num-lines", 2,
                            &error_fatal);
    qdev_realize_and_unref(sbus3_orgate, NULL, &error_fatal);
    qdev_connect_gpio_out(sbus3_orgate, 0, slavio_irq[11]);

    if (vga_interface_type == VGA_TCX &&
        object_dynamic_cast(OBJECT(machine), MACHINE_TYPE_NAME("SS-20"))) {
        error_report("SS-20 has no TCX slot. Use -vga cg6, cg3 or none");
        exit(1);
    }
    if (vga_interface_type != VGA_NONE) {
        if (vga_interface_type == VGA_CG6) {
            sbus_gx_init(hwdef->tcx_base, qdev_get_gpio_in(sbus3_orgate, 0),
                         "sbus-gx.fc");
            vga_interface_created = true;
        } else if (vga_interface_type == VGA_CG3) {
            if (graphic_depth != 8) {
                error_report("Unsupported depth: %d", graphic_depth);
                exit(1);
            }

            if (!(graphic_width == 1024 && graphic_height == 768) &&
                !(graphic_width == 1152 && graphic_height == 900)) {
                error_report("Unsupported resolution: %d x %d", graphic_width,
                             graphic_height);
                exit(1);
            }

            /* sbus irq 5 — through sbus3_orgate shared with CS4231 */
            cg3_init(hwdef->tcx_base, qdev_get_gpio_in(sbus3_orgate, 0),
                     0x00200000,
                     graphic_width, graphic_height, graphic_depth);
            vga_interface_created = true;
        } else {
            /* If no display specified, default to TCX */
            if (graphic_depth != 8 && graphic_depth != 24) {
                error_report("Unsupported depth: %d", graphic_depth);
                exit(1);
            }

            if (!(graphic_width == 1024 && graphic_height == 768)) {
                error_report("Unsupported resolution: %d x %d",
                             graphic_width, graphic_height);
                exit(1);
            }

            tcx_init(hwdef->tcx_base, qdev_get_gpio_in(sbus3_orgate, 0),
                     0x00200000,
                     graphic_width, graphic_height, graphic_depth);
            vga_interface_created = true;
        }
    }

    for (i = 0; i < MAX_VSIMMS; i++) {
        /* vsimm registers probed by OBP */
        if (hwdef->vsimm[i].reg_base) {
            char *name = g_strdup_printf("vsimm[%d]", i);
            empty_slot_init(name, hwdef->vsimm[i].reg_base, 0x2000);
            g_free(name);
        }
    }

    if (hwdef->sx_base) {
        create_unimplemented_device("sun-sx", hwdef->sx_base, 0x2000);
    }

    dev = qdev_new("sysbus-m48t08");
    qdev_prop_set_int32(dev, "base-year", 1968);
    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);
    sysbus_connect_irq(s, 0, slavio_irq[0]);
    sysbus_mmio_map(s, 0, hwdef->nvram_base);
    nvram = NVRAM(dev);

    slavio_timer_init_all(hwdef->counter_base, slavio_irq[19], slavio_cpu_irq, smp_cpus);

    /* Slavio TTYA (base+4, Linux ttyS0) is the first QEMU serial device
       Slavio TTYB (base+0, Linux ttyS1) is the second QEMU serial device */
    dev = qdev_new(TYPE_ESCC);
    qdev_prop_set_uint32(dev, "disabled", !machine->enable_graphics);
    qdev_prop_set_uint32(dev, "frequency", ESCC_CLOCK);
    qdev_prop_set_uint32(dev, "it_shift", 1);
    qdev_prop_set_chr(dev, "chrB", NULL);
    qdev_prop_set_chr(dev, "chrA", NULL);
    qdev_prop_set_uint32(dev, "chnBtype", escc_mouse);
    qdev_prop_set_uint32(dev, "chnAtype", escc_kbd);
    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);
    sysbus_mmio_map(s, 0, hwdef->ms_kb_base);

    /* Logically OR both its IRQs together */
    ms_kb_orgate = qdev_new(TYPE_OR_IRQ);
    object_property_set_int(OBJECT(ms_kb_orgate), "num-lines", 2, &error_fatal);
    qdev_realize_and_unref(ms_kb_orgate, NULL, &error_fatal);
    sysbus_connect_irq(s, 0, qdev_get_gpio_in(ms_kb_orgate, 0));
    sysbus_connect_irq(s, 1, qdev_get_gpio_in(ms_kb_orgate, 1));
    qdev_connect_gpio_out(ms_kb_orgate, 0, slavio_irq[14]);

    dev = qdev_new(TYPE_ESCC);
    qdev_prop_set_uint32(dev, "disabled", 0);
    qdev_prop_set_uint32(dev, "frequency", ESCC_CLOCK);
    qdev_prop_set_uint32(dev, "it_shift", 1);
    qdev_prop_set_chr(dev, "chrB", serial_hd(1));
    qdev_prop_set_chr(dev, "chrA", serial_hd(0));
    qdev_prop_set_uint32(dev, "chnBtype", escc_serial);
    qdev_prop_set_uint32(dev, "chnAtype", escc_serial);

    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);
    sysbus_mmio_map(s, 0, hwdef->serial_base);

    /* Logically OR both its IRQs together */
    serial_orgate = qdev_new(TYPE_OR_IRQ);
    object_property_set_int(OBJECT(serial_orgate), "num-lines", 2,
                            &error_fatal);
    qdev_realize_and_unref(serial_orgate, NULL, &error_fatal);
    sysbus_connect_irq(s, 0, qdev_get_gpio_in(serial_orgate, 0));
    sysbus_connect_irq(s, 1, qdev_get_gpio_in(serial_orgate, 1));
    qdev_connect_gpio_out(serial_orgate, 0, slavio_irq[15]);

    if (hwdef->fd_base) {
        /* there is zero or one floppy drive */
        memset(fd, 0, sizeof(fd));
        fd[0] = drive_get(IF_FLOPPY, 0, 0);
        sun4m_fdctrl_init(slavio_irq[22], hwdef->fd_base, fd,
                          &fdc_tc);
    } else {
        fdc_tc = qemu_allocate_irq(dummy_fdc_tc, NULL, 0);
    }

    slavio_misc_init(hwdef->slavio_base, hwdef->aux1_base, hwdef->aux2_base,
                     slavio_irq[30], fdc_tc);

    if (hwdef->cs_base) {
        Object *iommu_obj;

        dev = qdev_new("sun-CS4231");

        /* Link to IOMMU for DMA address translation */
        iommu_obj = object_resolve_path_type("", TYPE_SUN4M_IOMMU, NULL);
        if (iommu_obj) {
            object_property_set_link(OBJECT(dev), "iommu", iommu_obj,
                                     &error_abort);
        }

        s = SYS_BUS_DEVICE(dev);
        sysbus_realize_and_unref(s, &error_fatal);

        /* Codec + APC DMA registers at cs_base (0x40 bytes) */
        sysbus_mmio_map(s, 0, hwdef->cs_base);
        /* CS4231 IRQ — SBus slot 3, level 5 → slavio bit 11 → PIL 9.
         * Shares slavio_irq[11] with TCX via the sbus3_orgate OR gate. */
        sysbus_connect_irq(s, 0, qdev_get_gpio_in(sbus3_orgate, 1));
    }

    if (hwdef->dbri_base) {
        /* ISDN chip with attached CS4215 audio codec */
        if (vga_interface_type == VGA_CG6) {
            /* OBP byte-loads the DBRI PROM before probing SBus video.
             * An unnamed node hides subsequent siblings from Solaris.
             * FCode: " SUNW,dbri" device-name
             *        " disabled" encode-string " status" property
             */
            static const uint8_t dbri_prom[] = {
                0xf1, 0x08, 0x09, 0x6c, 0x00, 0x00, 0x00, 0x2c,
                0x12, 0x09, 0x53, 0x55, 0x4e, 0x57, 0x2c, 0x64,
                0x62, 0x72, 0x69, 0x02, 0x01, 0x12, 0x08, 0x64,
                0x69, 0x73, 0x61, 0x62, 0x6c, 0x65, 0x64, 0x01,
                0x14, 0x12, 0x06, 0x73, 0x74, 0x61, 0x74, 0x75,
                0x73, 0x01, 0x10, 0x00,
            };
            MemoryRegion *prom = g_new0(MemoryRegion, 1);

            memory_region_init_rom(prom, NULL, "sun-DBRI.prom",
                                   0x40, &error_fatal);
            memcpy(memory_region_get_ram_ptr(prom), dbri_prom, sizeof(dbri_prom));
            memory_region_add_subregion(get_system_memory(),
                                        hwdef->dbri_base + 0x1000, prom);
        } else {
            create_unimplemented_device("sun-DBRI.prom",
                                        hwdef->dbri_base + 0x1000, 0x30);
        }
        /* reg space */
        create_unimplemented_device("sun-DBRI",
                                    hwdef->dbri_base + 0x10000, 0x100);
    }

    if (hwdef->bpp_base) {
        /* parallel port with MIDI bit-bang decoder */
        dev = qdev_new("sun-bpp");
        s = SYS_BUS_DEVICE(dev);
        sysbus_realize_and_unref(s, &error_fatal);
        sysbus_mmio_map(s, 0, hwdef->bpp_base);
    }

    initrd_size = 0;
    kernel_size = sun4m_load_kernel(machine->kernel_filename,
                                    machine->initrd_filename,
                                    machine->ram_size, &initrd_size);

    if (SUN4M_MACHINE(machine)->openboot_nvram && !machine->firmware) {
        error_report("openboot-nvram requires the stock SS-4 ROM via -bios");
        exit(EXIT_FAILURE);
    }

    nvram_init(nvram, hostid.a, machine->kernel_cmdline,
               machine->boot_config.order, machine->ram_size, kernel_size,
               graphic_width, graphic_height, graphic_depth,
               hwdef->nvram_machine_id, "Sun4m",
               SUN4M_MACHINE(machine)->openboot_nvram);

    if (hwdef->ecc_base)
        ecc_init(hwdef->ecc_base, slavio_irq[28],
                 hwdef->ecc_version);

    dev = qdev_new(TYPE_FW_CFG_MEM);
    fw_cfg = FW_CFG(dev);
    qdev_prop_set_uint32(dev, "data_width", 1);
    qdev_prop_set_bit(dev, "dma_enabled", false);
    object_property_add_child(OBJECT(qdev_get_machine()), TYPE_FW_CFG,
                              OBJECT(fw_cfg));
    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);
    sysbus_mmio_map(s, 0, CFG_ADDR);
    sysbus_mmio_map(s, 1, CFG_ADDR + 2);

    fw_cfg_add_i16(fw_cfg, FW_CFG_NB_CPUS, (uint16_t)smp_cpus);
    fw_cfg_add_i16(fw_cfg, FW_CFG_MAX_CPUS, (uint16_t)max_cpus);
    fw_cfg_add_i64(fw_cfg, FW_CFG_RAM_SIZE, (uint64_t)machine->ram_size);
    fw_cfg_add_i16(fw_cfg, FW_CFG_MACHINE_ID, hwdef->machine_id);
    fw_cfg_add_i16(fw_cfg, FW_CFG_SUN4M_DEPTH, graphic_depth);
    fw_cfg_add_i16(fw_cfg, FW_CFG_SUN4M_WIDTH, graphic_width);
    fw_cfg_add_i16(fw_cfg, FW_CFG_SUN4M_HEIGHT, graphic_height);
    fw_cfg_add_i32(fw_cfg, FW_CFG_KERNEL_ADDR, KERNEL_LOAD_ADDR);
    fw_cfg_add_i32(fw_cfg, FW_CFG_KERNEL_SIZE, kernel_size);
    if (machine->kernel_cmdline) {
        fw_cfg_add_i32(fw_cfg, FW_CFG_KERNEL_CMDLINE, CMDLINE_ADDR);
        pstrcpy_targphys("cmdline", CMDLINE_ADDR, TARGET_PAGE_SIZE,
                         machine->kernel_cmdline);
        fw_cfg_add_string(fw_cfg, FW_CFG_CMDLINE_DATA, machine->kernel_cmdline);
        fw_cfg_add_i32(fw_cfg, FW_CFG_CMDLINE_SIZE,
                       strlen(machine->kernel_cmdline) + 1);
    } else {
        fw_cfg_add_i32(fw_cfg, FW_CFG_KERNEL_CMDLINE, 0);
        fw_cfg_add_i32(fw_cfg, FW_CFG_CMDLINE_SIZE, 0);
    }
    fw_cfg_add_i32(fw_cfg, FW_CFG_INITRD_ADDR, INITRD_LOAD_ADDR);
    fw_cfg_add_i32(fw_cfg, FW_CFG_INITRD_SIZE, initrd_size);
    fw_cfg_add_i16(fw_cfg, FW_CFG_BOOT_DEVICE, machine->boot_config.order[0]);
    qemu_register_boot_set(fw_cfg_boot_set, fw_cfg);
}

enum {
    ss5_id = 32,
    vger_id,
    lx_id,
    ss4_id,
    scls_id,
    sbook_id,
    ss10_id = 64,
    ss20_id,
    ss600mp_id,
};

static void sun4m_nmi(NMIState *n, int cpu_index, Error **errp)
{
    /* Raise PIL 15 (NMI) on all CPUs — equivalent to Stop-A */
    CPUState *cs;
    CPU_FOREACH(cs) {
        SPARCCPU *cpu = SPARC_CPU(cs);
        CPUSPARCState *env = &cpu->env;
        env->pil_in |= (1 << 15);
        cs->halted = 0;
        cpu_check_irqs(env);
        qemu_cpu_kick(cs);
    }
}

static void sun4m_machine_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->init = sun4m_hw_init;
    mc->block_default_type = IF_SCSI;
    mc->default_boot_order = "c";
    mc->default_display = "tcx";
    mc->default_ram_id = "sun4m.ram";
    NMIClass *nc = NMI_CLASS(oc);
    nc->nmi_monitor_handler = sun4m_nmi;
}

static void ss5_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    Sun4mMachineClass *smc = SUN4M_MACHINE_CLASS(mc);
    static const struct sun4m_hwdef ss5_hwdef = {
        .iommu_base   = 0x10000000,
        .iommu_pad_base = 0x10004000,
        .iommu_pad_len  = 0x0fffb000,
        .tcx_base     = 0x50000000,
        .cs_base      = 0x6c000000,
        .slavio_base  = 0x70000000,
        .ms_kb_base   = 0x71000000,
        .serial_base  = 0x71100000,
        .nvram_base   = 0x71200000,
        .fd_base      = 0x71400000,
        .counter_base = 0x71d00000,
        .intctl_base  = 0x71e00000,
        .idreg_base   = 0x78000000,
        .dma_base     = 0x78400000,
        .esp_base     = 0x78800000,
        .le_base      = 0x78c00000,
        .apc_base     = 0x6a000000,
        .afx_base     = 0x6e000000,
        .aux1_base    = 0x71900000,
        .aux2_base    = 0x71910000,
        .nvram_machine_id = 0x80,
        .machine_id = ss5_id,
        .iommu_version = 0x05000000,
        .max_mem = 0x10000000,
    };

    mc->desc = "Sun4m platform, SPARCstation 5";
    mc->is_default = true;
    mc->default_cpu_type = SPARC_CPU_TYPE_NAME("Fujitsu-MB86904");
    smc->hwdef = &ss5_hwdef;
}

static void ss10_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    Sun4mMachineClass *smc = SUN4M_MACHINE_CLASS(mc);
    static const struct sun4m_hwdef ss10_hwdef = {
        .iommu_base   = 0xfe0000000ULL,
        .tcx_base     = 0xe20000000ULL,
        .slavio_base  = 0xff0000000ULL,
        .ms_kb_base   = 0xff1000000ULL,
        .serial_base  = 0xff1100000ULL,
        .nvram_base   = 0xff1200000ULL,
        .fd_base      = 0xff1700000ULL,
        .counter_base = 0xff1300000ULL,
        .intctl_base  = 0xff1400000ULL,
        .idreg_base   = 0xef0000000ULL,
        .dma_base     = 0xef0400000ULL,
        .esp_base     = 0xef0800000ULL,
        .le_base      = 0xef0c00000ULL,
        .apc_base     = 0xefa000000ULL, /* XXX should not exist */
        .aux1_base    = 0xff1800000ULL,
        .aux2_base    = 0xff1a01000ULL,
        .ecc_base     = 0xf00000000ULL,
        .ecc_version  = 0x10000000, /* version 0, implementation 1 */
        .nvram_machine_id = 0x72,
        .machine_id = ss10_id,
        .iommu_version = 0x03000000,
        .max_mem = 0xf00000000ULL,
    };

    mc->desc = "Sun4m platform, SPARCstation 10";
    mc->max_cpus = 4;
    mc->default_cpu_type = SPARC_CPU_TYPE_NAME("TI-SuperSparc-II");
    smc->hwdef = &ss10_hwdef;
}

static void ss600mp_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    Sun4mMachineClass *smc = SUN4M_MACHINE_CLASS(mc);
    static const struct sun4m_hwdef ss600mp_hwdef = {
        .iommu_base   = 0xfe0000000ULL,
        .tcx_base     = 0xe20000000ULL,
        .slavio_base  = 0xff0000000ULL,
        .ms_kb_base   = 0xff1000000ULL,
        .serial_base  = 0xff1100000ULL,
        .nvram_base   = 0xff1200000ULL,
        .counter_base = 0xff1300000ULL,
        .intctl_base  = 0xff1400000ULL,
        .dma_base     = 0xef0081000ULL,
        .esp_base     = 0xef0080000ULL,
        .le_base      = 0xef0060000ULL,
        .apc_base     = 0xefa000000ULL, /* XXX should not exist */
        .aux1_base    = 0xff1800000ULL,
        .aux2_base    = 0xff1a01000ULL, /* XXX should not exist */
        .ecc_base     = 0xf00000000ULL,
        .ecc_version  = 0x00000000, /* version 0, implementation 0 */
        .nvram_machine_id = 0x71,
        .machine_id = ss600mp_id,
        .iommu_version = 0x01000000,
        .max_mem = 0xf00000000ULL,
    };

    mc->desc = "Sun4m platform, SPARCserver 600MP";
    mc->max_cpus = 4;
    mc->default_cpu_type = SPARC_CPU_TYPE_NAME("TI-SuperSparc-II");
    smc->hwdef = &ss600mp_hwdef;
}

static bool ss20_get_openboot_smp(Object *obj, Error **errp)
{
    return SUN4M_MACHINE(obj)->openboot_smp;
}

static void ss20_set_openboot_smp(Object *obj, bool value, Error **errp)
{
    SUN4M_MACHINE(obj)->openboot_smp = value;
}

static void ss20_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    Sun4mMachineClass *smc = SUN4M_MACHINE_CLASS(mc);
    static const struct sun4m_hwdef ss20_hwdef = {
        .iommu_base   = 0xfe0000000ULL,
        .tcx_base     = 0xe20000000ULL,
        .slavio_base  = 0xff0000000ULL,
        .ms_kb_base   = 0xff1000000ULL,
        .serial_base  = 0xff1100000ULL,
        .nvram_base   = 0xff1200000ULL,
        .fd_base      = 0xff1700000ULL,
        .counter_base = 0xff1300000ULL,
        .intctl_base  = 0xff1400000ULL,
        .idreg_base   = 0xef0000000ULL,
        .dma_base     = 0xef0400000ULL,
        .esp_base     = 0xef0800000ULL,
        .le_base      = 0xef0c00000ULL,
        .bpp_base     = 0xef4800000ULL,
        .apc_base     = 0xefa000000ULL, /* XXX should not exist */
        .aux1_base    = 0xff1800000ULL,
        .aux2_base    = 0xff1a01000ULL,
        .dbri_base    = 0xee0000000ULL,
        .sx_base      = 0xf80000000ULL,
        .vsimm        = {
            {
                .reg_base  = 0x9c000000ULL,
                .vram_base = 0xfc000000ULL
            }, {
                .reg_base  = 0x90000000ULL,
                .vram_base = 0xf0000000ULL
            }, {
                .reg_base  = 0x94000000ULL
            }, {
                .reg_base  = 0x98000000ULL
            }
        },
        .ecc_base     = 0xf00000000ULL,
        .ecc_version  = 0x20000000, /* version 0, implementation 2 */
        .nvram_machine_id = 0x72,
        .machine_id = ss20_id,
        .iommu_version = 0x13000000,
        .max_mem = 0xf00000000ULL,
    };

    mc->desc = "Sun4m platform, SPARCstation 20";
    mc->max_cpus = 4;
    mc->default_cpu_type = SPARC_CPU_TYPE_NAME("TI-SuperSparc-II");
    smc->hwdef = &ss20_hwdef;
    mc->default_display = "cg6";
    object_class_property_add_bool(oc, "openboot-smp", ss20_get_openboot_smp,
                                   ss20_set_openboot_smp);
    object_class_property_set_description(oc, "openboot-smp",
        "Release secondary CPUs on MBus grants and report per-CPU module IDs");
}

static void voyager_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    Sun4mMachineClass *smc = SUN4M_MACHINE_CLASS(mc);
    static const struct sun4m_hwdef voyager_hwdef = {
        .iommu_base   = 0x10000000,
        .tcx_base     = 0x50000000,
        .slavio_base  = 0x70000000,
        .ms_kb_base   = 0x71000000,
        .serial_base  = 0x71100000,
        .nvram_base   = 0x71200000,
        .fd_base      = 0x71400000,
        .counter_base = 0x71d00000,
        .intctl_base  = 0x71e00000,
        .idreg_base   = 0x78000000,
        .dma_base     = 0x78400000,
        .esp_base     = 0x78800000,
        .le_base      = 0x78c00000,
        .apc_base     = 0x71300000, /* pmc */
        .aux1_base    = 0x71900000,
        .aux2_base    = 0x71910000,
        .nvram_machine_id = 0x80,
        .machine_id = vger_id,
        .iommu_version = 0x05000000,
        .max_mem = 0x10000000,
    };

    mc->desc = "Sun4m platform, SPARCstation Voyager";
    mc->default_cpu_type = SPARC_CPU_TYPE_NAME("Fujitsu-MB86904");
    smc->hwdef = &voyager_hwdef;
}

static void ss_lx_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    Sun4mMachineClass *smc = SUN4M_MACHINE_CLASS(mc);
    static const struct sun4m_hwdef ss_lx_hwdef = {
        .iommu_base   = 0x10000000,
        .iommu_pad_base = 0x10004000,
        .iommu_pad_len  = 0x0fffb000,
        .tcx_base     = 0x50000000,
        .slavio_base  = 0x70000000,
        .ms_kb_base   = 0x71000000,
        .serial_base  = 0x71100000,
        .nvram_base   = 0x71200000,
        .fd_base      = 0x71400000,
        .counter_base = 0x71d00000,
        .intctl_base  = 0x71e00000,
        .idreg_base   = 0x78000000,
        .dma_base     = 0x78400000,
        .esp_base     = 0x78800000,
        .le_base      = 0x78c00000,
        .aux1_base    = 0x71900000,
        .aux2_base    = 0x71910000,
        .nvram_machine_id = 0x80,
        .machine_id = lx_id,
        .iommu_version = 0x04000000,
        .max_mem = 0x10000000,
    };

    mc->desc = "Sun4m platform, SPARCstation LX";
    mc->default_cpu_type = SPARC_CPU_TYPE_NAME("TI-MicroSparc-I");
    smc->hwdef = &ss_lx_hwdef;
}

static bool ss4_get_openboot_nvram(Object *obj, Error **errp)
{
    return SUN4M_MACHINE(obj)->openboot_nvram;
}

static void ss4_set_openboot_nvram(Object *obj, bool value, Error **errp)
{
    SUN4M_MACHINE(obj)->openboot_nvram = value;
}

static void ss4_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    Sun4mMachineClass *smc = SUN4M_MACHINE_CLASS(mc);
    static const struct sun4m_hwdef ss4_hwdef = {
        .iommu_base   = 0x10000000,
        .tcx_base     = 0x50000000,
        .cs_base      = 0x6c000000,
        .slavio_base  = 0x70000000,
        .ms_kb_base   = 0x71000000,
        .serial_base  = 0x71100000,
        .nvram_base   = 0x71200000,
        .fd_base      = 0x71400000,
        .counter_base = 0x71d00000,
        .intctl_base  = 0x71e00000,
        .idreg_base   = 0x78000000,
        .dma_base     = 0x78400000,
        .esp_base     = 0x78800000,
        .le_base      = 0x78c00000,
        .bpp_base     = 0x7c800000,
        .apc_base     = 0x6a000000,
        .afx_base     = 0x6e000000,
        .aux1_base    = 0x71900000,
        .aux2_base    = 0x71910000,
        .nvram_machine_id = 0x80,
        .machine_id = ss4_id,
        .iommu_version = 0x05000000,
        .max_mem = 0x10000000,
    };

    mc->desc = "Sun4m platform, SPARCstation 4";
    mc->default_cpu_type = SPARC_CPU_TYPE_NAME("Fujitsu-MB86904");
    smc->hwdef = &ss4_hwdef;
    object_class_property_add_bool(oc, "openboot-nvram", ss4_get_openboot_nvram,
                                   ss4_set_openboot_nvram);
    object_class_property_set_description(oc, "openboot-nvram",
        "Initialize in-memory NVRAM for the stock SS-4 OpenBoot 2.20 ROM");
}

static void scls_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    Sun4mMachineClass *smc = SUN4M_MACHINE_CLASS(mc);
    static const struct sun4m_hwdef scls_hwdef = {
        .iommu_base   = 0x10000000,
        .tcx_base     = 0x50000000,
        .slavio_base  = 0x70000000,
        .ms_kb_base   = 0x71000000,
        .serial_base  = 0x71100000,
        .nvram_base   = 0x71200000,
        .fd_base      = 0x71400000,
        .counter_base = 0x71d00000,
        .intctl_base  = 0x71e00000,
        .idreg_base   = 0x78000000,
        .dma_base     = 0x78400000,
        .esp_base     = 0x78800000,
        .le_base      = 0x78c00000,
        .apc_base     = 0x6a000000,
        .aux1_base    = 0x71900000,
        .aux2_base    = 0x71910000,
        .nvram_machine_id = 0x80,
        .machine_id = scls_id,
        .iommu_version = 0x05000000,
        .max_mem = 0x10000000,
    };

    mc->desc = "Sun4m platform, SPARCClassic";
    mc->default_cpu_type = SPARC_CPU_TYPE_NAME("TI-MicroSparc-I");
    smc->hwdef = &scls_hwdef;
}

static void sbook_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    Sun4mMachineClass *smc = SUN4M_MACHINE_CLASS(mc);
    static const struct sun4m_hwdef sbook_hwdef = {
        .iommu_base   = 0x10000000,
        .tcx_base     = 0x50000000, /* XXX */
        .slavio_base  = 0x70000000,
        .ms_kb_base   = 0x71000000,
        .serial_base  = 0x71100000,
        .nvram_base   = 0x71200000,
        .fd_base      = 0x71400000,
        .counter_base = 0x71d00000,
        .intctl_base  = 0x71e00000,
        .idreg_base   = 0x78000000,
        .dma_base     = 0x78400000,
        .esp_base     = 0x78800000,
        .le_base      = 0x78c00000,
        .apc_base     = 0x6a000000,
        .aux1_base    = 0x71900000,
        .aux2_base    = 0x71910000,
        .nvram_machine_id = 0x80,
        .machine_id = sbook_id,
        .iommu_version = 0x05000000,
        .max_mem = 0x10000000,
    };

    mc->desc = "Sun4m platform, SPARCbook";
    mc->default_cpu_type = SPARC_CPU_TYPE_NAME("TI-MicroSparc-I");
    smc->hwdef = &sbook_hwdef;
}

static const TypeInfo sun4m_machine_types[] = {
    {
        .name           = MACHINE_TYPE_NAME("SS-5"),
        .parent         = TYPE_SUN4M_MACHINE,
        .class_init     = ss5_class_init,
    }, {
        .name           = MACHINE_TYPE_NAME("SS-10"),
        .parent         = TYPE_SUN4M_MACHINE,
        .class_init     = ss10_class_init,
    }, {
        .name           = MACHINE_TYPE_NAME("SS-600MP"),
        .parent         = TYPE_SUN4M_MACHINE,
        .class_init     = ss600mp_class_init,
    }, {
        .name           = MACHINE_TYPE_NAME("SS-20"),
        .parent         = TYPE_SUN4M_MACHINE,
        .class_init     = ss20_class_init,
    }, {
        .name           = MACHINE_TYPE_NAME("Voyager"),
        .parent         = TYPE_SUN4M_MACHINE,
        .class_init     = voyager_class_init,
    }, {
        .name           = MACHINE_TYPE_NAME("LX"),
        .parent         = TYPE_SUN4M_MACHINE,
        .class_init     = ss_lx_class_init,
    }, {
        .name           = MACHINE_TYPE_NAME("SS-4"),
        .parent         = TYPE_SUN4M_MACHINE,
        .class_init     = ss4_class_init,
    }, {
        .name           = MACHINE_TYPE_NAME("SPARCClassic"),
        .parent         = TYPE_SUN4M_MACHINE,
        .class_init     = scls_class_init,
    }, {
        .name           = MACHINE_TYPE_NAME("SPARCbook"),
        .parent         = TYPE_SUN4M_MACHINE,
        .class_init     = sbook_class_init,
    }, {
        .name           = TYPE_SUN4M_MACHINE,
        .parent         = TYPE_MACHINE,
        .class_size     = sizeof(Sun4mMachineClass),
        .instance_size  = sizeof(Sun4mMachineState),
        .class_init     = sun4m_machine_class_init,
        .abstract       = true,
        .interfaces = (InterfaceInfo[]) {
            { TYPE_NMI },
            { }
        },
    }
};

DEFINE_TYPES(sun4m_machine_types)

static void sun4m_register_types(void)
{
    type_register_static(&idreg_info);
    type_register_static(&afx_info);
    type_register_static(&prom_info);
    type_register_static(&ram_info);
}

type_init(sun4m_register_types)
