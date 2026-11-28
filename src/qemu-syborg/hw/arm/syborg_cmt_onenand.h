/*
 * Samsung OneNAND (16-bit, memory-mapped) for the n95-cmt probe machine: the N8's (RAPUYAMA) boot and code
 * flash, which its loader RAP3NAND reads through Samsung's XSR BML/LLD (docs/research/n8-cmt-emulation.md).
 *
 * Register semantics follow the OneNAND data sheet as QEMU's former hw/block/onenand.c (removed with the OMAP
 * N-series boards) implemented them; this is our own smaller model: 2 KB pages (4 x 512-byte sectors, 16-byte
 * spare per sector), 64 pages per block, one or two dies (DDP: device id bit 3, die select = start address 1
 * bit 15). Byte map of the window (BASE .. BASE + 0x20000):
 *   0x00000 BootRAM main (1 KB)      0x00400 DataRAM0 main (2 KB)    0x00c00 DataRAM1 main (2 KB)
 *   0x10000 BootRAM spare (32 B)     0x10020 DataRAM0 spare (64 B)   0x10060 DataRAM1 spare (64 B)
 *   0x1e000 + 2 * (reg - 0xf000) registers: 0xf000 manufacturer, 0xf001 device, 0xf002 version, 0xf003 data
 *   buffer size, 0xf100..0xf107 start addresses (1: FBA, die bit 15; 8: FPA << 2 | FSA), 0xf200 start buffer
 *   (BSA [11:8], BSC [1:0]), 0xf220 command, 0xf221/0xf222 configuration, 0xf240 controller status, 0xf241
 *   interrupt (write-and to clear), 0xf24c/0xf24d unlock block range, 0xf24e write protection status, 0xff00 ECC.
 * The array (main, then spare) is kept in host memory; FILE gives the main area from its start, FILE.spare (if
 * it exists) the spare area (16 bytes per 512-byte sector, else 0xff); neither is written back. Every command goes to the log as "ONENAND cmd .. die/block/page/sector".
 */
#ifndef SYBORG_CMT_ONENAND_H
#define SYBORG_CMT_ONENAND_H

typedef struct {
    MemoryRegion mr;
    FILE *log;
    uint16_t man, dev, ver;
    uint32_t blocks;            /* both dies */
    uint32_t density_mask;      /* block number offset of die 1 (0: one die) */
    uint64_t size;              /* main area bytes */
    uint8_t *main, *spare;      /* size, size / 32 */
    uint8_t ram[0x20000];       /* buffer RAMs, byte addressed as in the window (main and spare) */
    uint16_t addr[8], bufaddr, count, command, config[2], status, intstatus, unl[2], wpstatus;
    uint8_t *blockwp;
    uint64_t ncmd;
} CmtOneNand;

#define ONEN_BOOT_M  0x00000
#define ONEN_DATA_M  0x00400
#define ONEN_BOOT_S  0x10000
#define ONEN_DATA_S  0x10020

static uint8_t *onen_buf_main(CmtOneNand *s)
{
    uint8_t *b = s->ram + ((s->bufaddr & 8) ? ONEN_DATA_M + ((s->bufaddr >> 2) & 1) * 0x800 : ONEN_BOOT_M);
    return b + ((s->bufaddr & 3) << 9);
}

static uint8_t *onen_buf_spare(CmtOneNand *s)
{
    uint8_t *b = s->ram + ((s->bufaddr & 8) ? ONEN_DATA_S + ((s->bufaddr >> 2) & 1) * 0x40 : ONEN_BOOT_S);
    return b + ((s->bufaddr & 3) << 4);
}

/* first 512-byte sector addressed by start address block register BR and page register PR */
static int64_t onen_sector(CmtOneNand *s, int br, int pr)
{
    uint32_t blk = (s->addr[br] & 0xfff) | ((s->addr[br] >> 15) ? s->density_mask : 0);
    if (blk >= s->blocks) {
        return -1;
    }
    return (int64_t)(s->addr[pr] & 3) + ((((s->addr[pr] >> 2) & 0x3f) + ((int64_t)blk << 6)) << 2);
}

/* who issued a command: pc, lr and the Thumb code addresses on the stack (env ONENAND_TRACE_BLOCK=N: commands on
   block N; a debugging aid for the N8 flash algorithm's XSR layer) */
static void onen_trace(CmtOneNand *s)
{
    static int want = -2;
    if (want == -2) {
        const char *e = getenv("ONENAND_TRACE_BLOCK");
        want = e ? atoi(e) : -1;
    }
    if (want < 0 || !s->log || !current_cpu || (int)(s->addr[0] & 0xfff) != want) {
        return;
    }
    CPUARMState *env = cpu_env(current_cpu);
    uint32_t st[128] = { 0 };
    cpu_memory_rw_debug(current_cpu, env->regs[13], st, sizeof st, false);
    fprintf(s->log, "ONENAND trace cmd %02x block %d pc=%08x lr=%08x callers", s->command, want, env->regs[15],
            env->regs[14]);
    for (int i = 0; i < 128; i++) {
        if ((st[i] & 1) && st[i] >= 0x10000000 && st[i] < 0x10100000) {
            fprintf(s->log, " %08x", st[i]);
        }
    }
    fputc('\n', s->log);
}

static void onen_command(CmtOneNand *s)
{
    onen_trace(s);
    int64_t sec = -1;
    int n = s->count;
    uint32_t blk;

    switch (s->command) {
    case 0x00:      /* load sector(s) into the buffer (main; this model also fills the spare) */
    case 0x13:      /* load spare sector(s) */
        sec = onen_sector(s, 0, 7);
        if (sec < 0 || (uint64_t)(sec + n) * 512 > s->size) {
            s->status |= 1 << 10;
            break;
        }
        if (s->command == 0x00) {
            memcpy(onen_buf_main(s), s->main + sec * 512, n * 512);
        }
        memcpy(onen_buf_spare(s), s->spare + sec * 16, n * 16);
        s->intstatus |= 0x8080;
        break;
    case 0x0e:      /* Cache Read: the start address names the page to prefetch; the page before it (in the
                       cache) goes to the DataRAM [V: RAP3NAND reads a block as 0e(p1), 0e(p2) .. 0e(p63),
                       0c(p63) and takes 64 pages] */
    case 0x0c:      /* Finish Cache Read: the addressed page itself goes to the DataRAM */
        sec = onen_sector(s, 0, 7);
        if (sec >= 0 && s->command == 0x0e) {
            sec -= 4;                       /* the previous page (4 sectors) */
        }
        if (sec < 0 || (uint64_t)(sec + n) * 512 > s->size) {
            s->status |= 1 << 10;
            break;
        }
        {   /* the chip ping-pongs the DataRAMs itself, starting at the named one: page P lands in DataRAM
               (P & 1) ^ (named) [V: RAP3NAND names DataRAM0 for SOS+CORE and reads odd pages from DataRAM1;
               it names DataRAM1 for SOS*DSP0 / SOS*ISASW and their zlib streams then inflate] */
            uint16_t keep = s->bufaddr;
            s->bufaddr = 8 | ((((sec >> 2) ^ (s->bufaddr >> 2)) & 1) << 2) | (s->bufaddr & 3);
            memcpy(onen_buf_main(s), s->main + sec * 512, n * 512);
            memcpy(onen_buf_spare(s), s->spare + sec * 16, n * 16);
            s->bufaddr = keep;
        }
        s->intstatus |= 0x8080;
        break;
    case 0x80:      /* program sector(s) from the buffer (NAND: bits only go 1 -> 0) */
    case 0x1a:      /* program spare */
        sec = onen_sector(s, 0, 7);
        if (sec < 0 || (uint64_t)(sec + n) * 512 > s->size) {
            s->status |= 1 << 10;
            break;
        }
        blk = sec >> 8;
        if (s->blockwp[blk] != 4) {         /* not unlocked */
            s->status |= 1 << 10;
            s->intstatus |= 0x8040;
            break;
        }
        if (s->command == 0x80) {
            uint8_t *src = onen_buf_main(s), *dst = s->main + sec * 512;
            for (int i = 0; i < n * 512; i++) {
                dst[i] &= src[i];
            }
        }
        {
            uint8_t *src = onen_buf_spare(s), *dst = s->spare + sec * 16;
            for (int i = 0; i < n * 16; i++) {
                dst[i] &= src[i];
            }
        }
        s->intstatus |= 0x8040;
        break;
    case 0x7d:      /* 2X Program: DataRAM0 to page FPA of the even block FBA, DataRAM1 to the same page of FBA + 1
                       (the two planes) [V: Samsung MuxOneNAND 2G/4G data sheet 3.11.1; the N8's flash algorithm
                       writes its data so]. Spare like 0x80 [I: not stated]. Bug fixed: unknown here, it answered an
                       error and left the pages erased (the RM-596 core image from 0x3c00000 on) */
    case 0x7f: {    /* 2X Cache Program: the same here (no busy time; the last one of a series is a 0x7d) */
        uint16_t keep = s->bufaddr;
        uint32_t b0 = (s->addr[0] & 0xffe) | ((s->addr[0] >> 15) ? s->density_mask : 0);
        uint32_t pg = (s->addr[7] >> 2) & 0x3f;
        for (int k = 0; k < 2; k++) {
            uint32_t b = b0 + k;
            if (b >= s->blocks || s->blockwp[b] != 4) {
                s->status |= 1 << 10;
                continue;
            }
            s->bufaddr = 8 | (k << 2);
            int64_t sc = ((int64_t)b << 8) + (pg << 2);
            uint8_t *src = onen_buf_main(s), *dst = s->main + sc * 512;
            for (int i = 0; i < 4 * 512; i++) {
                dst[i] &= src[i];
            }
            uint8_t *ss = onen_buf_spare(s), *ds = s->spare + sc * 16;
            for (int i = 0; i < 4 * 16; i++) {
                ds[i] &= ss[i];
            }
        }
        s->bufaddr = keep;
        s->intstatus |= 0x8040;
        break;
    }
    case 0x94:      /* block erase */
    case 0x95:      /* multi-block erase */
        blk = (s->addr[0] & 0xfff) | ((s->addr[0] >> 15) ? s->density_mask : 0);
        if (blk >= s->blocks || s->blockwp[blk] != 4) {
            s->status |= 1 << 10;
        } else {
            memset(s->main + (uint64_t)blk * 0x20000, 0xff, 0x20000);
            memset(s->spare + (uint64_t)blk * 0x1000, 0xff, 0x1000);
        }
        s->intstatus |= 0x8020;
        break;
    case 0x71:      /* erase-verify read */
        s->intstatus |= 0x8020;
        break;
    case 0x23: case 0x2a: case 0x2c: {     /* unlock / lock / lock-tight the block range */
        uint8_t st = s->command == 0x23 ? 4 : s->command == 0x2a ? 2 : 1;
        uint32_t die = (s->addr[0] >> 15) ? s->density_mask : 0;
        for (uint32_t b = s->unl[0]; b <= s->unl[1] && b + die < s->blocks; b++) {
            s->blockwp[b + die] = st;
        }
        s->wpstatus = st;
        s->intstatus |= 0x8000;
        break;
    }
    case 0x27:      /* unlock all */
        memset(s->blockwp, 4, s->blocks);
        s->wpstatus = 4;
        s->intstatus |= 0x8000;
        break;
    case 0xf0: case 0xf3:   /* reset the NAND core / the whole chip */
        s->intstatus |= 0x8010;
        break;
    case 0x65:      /* OTP access */
        s->intstatus |= 0x8000;
        break;
    default:
        s->status |= 1 << 10;
        s->intstatus |= 0x8000;
        break;
    }
    if (s->log && s->ncmd++ < 200000) {
        const uint8_t *m = onen_buf_main(s), *sp = onen_buf_spare(s);
        fprintf(s->log, "ONENAND cmd %02x die %d block %d page %d sector %d count %d buf %x -> status %04x int %04x"
                " main %02x%02x%02x%02x%02x%02x%02x%02x spare %02x%02x%02x%02x%02x%02x%02x%02x\n",
                s->command, s->addr[0] >> 15, s->addr[0] & 0xfff, (s->addr[7] >> 2) & 0x3f, s->addr[7] & 3, n,
                s->bufaddr, s->status, s->intstatus, m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], sp[0], sp[1],
                sp[2], sp[3], sp[4], sp[5], sp[6], sp[7]);
    }
}

static uint16_t onen_reg_read(CmtOneNand *s, uint32_t r)
{
    switch (r) {
    case 0xf000: return s->man;
    case 0xf001: return s->dev;
    case 0xf002: return s->ver;
    case 0xf003: return 0x800;          /* data buffer size, bytes (2 KB pages) */
    case 0xf004: return 0x200;          /* boot buffer size */
    case 0xf005: return 1 | (2 << 8);   /* one boot buffer, two data buffers */
    case 0xf006: return 0;
    case 0xf100 ... 0xf107: return s->addr[r - 0xf100];
    case 0xf200: return (s->bufaddr << 8) | ((s->count - 1) & 3);
    case 0xf220: return s->command;
    case 0xf221: return s->config[0];
    case 0xf222: return s->config[1];
    case 0xf240: return s->status;
    case 0xf241: return s->intstatus;
    case 0xf24c: return s->unl[0];
    case 0xf24d: return s->unl[1];
    case 0xf24e: return s->wpstatus;
    default:     return 0;              /* ECC status / results: no errors */
    }
}

static void onen_reg_write(CmtOneNand *s, uint32_t r, uint16_t v)
{
    switch (r) {
    case 0xf100 ... 0xf107: s->addr[r - 0xf100] = v; break;
    case 0xf200: s->bufaddr = (v >> 8) & 0xf; s->count = (v & 3) ? (v & 3) : 4; break;
    case 0xf220:
        s->command = v;
        onen_command(s);
        break;
    case 0xf221: s->config[0] = v; break;
    case 0xf222: s->config[1] = v; break;
    case 0xf241:
        s->intstatus &= v;
        if (!(s->intstatus & 0x8000)) {
            s->status &= ~(1 << 10);
        }
        break;
    case 0xf24c: s->unl[0] = s->unl[1] = v & (s->blocks - 1); break;
    case 0xf24d: s->unl[1] = v & (s->blocks - 1); break;
    default: break;
    }
}

static uint64_t onen_mmio_read(void *opaque, hwaddr off, unsigned size)
{
    CmtOneNand *s = opaque;
    if (off >= 0x1e000) {
        uint32_t r = 0xf000 + ((off - 0x1e000) >> 1);
        uint64_t v = onen_reg_read(s, r);
        if (size == 4) {
            v |= (uint64_t)onen_reg_read(s, r + 1) << 16;
        }
        return v;
    }
    uint64_t v = 0;
    for (unsigned i = 0; i < size; i++) {
        v |= (uint64_t)s->ram[(off + i) & 0x1ffff] << (8 * i);
    }
    return v;
}

static void onen_mmio_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    CmtOneNand *s = opaque;
    if (off >= 0x1e000) {
        uint32_t r = 0xf000 + ((off - 0x1e000) >> 1);
        onen_reg_write(s, r, v);
        if (size == 4) {
            onen_reg_write(s, r + 1, v >> 16);
        }
        return;
    }
    for (unsigned i = 0; i < size; i++) {
        s->ram[(off + i) & 0x1ffff] = v >> (8 * i);
    }
}

static const MemoryRegionOps onen_ops = {
    .read = onen_mmio_read,
    .write = onen_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* density: 16 MB << ((dev >> 4) & 0xf) (both dies) */
static void onen_init(CmtOneNand *s, MemoryRegion *sysmem, uint64_t base, uint16_t man, uint16_t dev,
                      uint16_t ver, const char *file, FILE *log)
{
    s->man = man; s->dev = dev; s->ver = ver; s->log = log;
    s->size = (16ull << 20) << ((dev >> 4) & 0xf);
    s->blocks = s->size >> 17;
    s->density_mask = (dev & 8) ? s->blocks / 2 : 0;
    s->main = g_malloc(s->size);
    s->spare = g_malloc(s->size / 32);
    memset(s->main, 0xff, s->size);
    memset(s->spare, 0xff, s->size / 32);
    memset(s->ram, 0xff, sizeof s->ram);
    s->blockwp = g_malloc(s->blocks);
    memset(s->blockwp, 2, s->blocks);       /* locked after reset */
    s->wpstatus = 2;
    s->count = 4;
    /* ready after power-up (INT set) [I: the chip's default; on the phone the boot ROM has used it before any
       loader]. Bug fixed: 0, and the N8's flash algorithm (RAPUv11_XSR17_alg, 0x100294d0) waited for INT before its
       first command forever */
    s->intstatus = 0x8000;
    if (file && *file && strcmp(file, "-")) {
        FILE *f = fopen(file, "rb");
        if (!f) {
            error_report("n95-cmt: onenand: cannot read %s", file);
            exit(1);
        }
        size_t got = fread(s->main, 1, s->size, f);
        fclose(f);
        if (log) {
            fprintf(log, "ONENAND %s: %zu bytes of %" PRIu64 "\n", file, got, s->size);
        }
        g_autofree char *sp = g_strdup_printf("%s.spare", file);   /* FILE.spare: the spare area, 16 B/sector */
        f = fopen(sp, "rb");
        if (f) {
            got = fread(s->spare, 1, s->size / 32, f);
            fclose(f);
            if (log) {
                fprintf(log, "ONENAND %s: %zu spare bytes\n", sp, got);
            }
        }
    }
    memory_region_init_io(&s->mr, NULL, &onen_ops, s, "cmt.onenand", 0x20000);
    memory_region_add_subregion(sysmem, base, &s->mr);
}

#endif
