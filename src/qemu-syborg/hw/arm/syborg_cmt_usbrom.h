/*
 * The N8's (RAPU, BB5) boot ROM as far as a USB flash needs it: map line "usbrom CHARDEV FILE [ASICID]"
 * (docs/research/n8-usb-flash.md, docs/hacks.md H-n8-usbrom). Included by syborg_cmtprobe.c after its signature
 * helpers. The ROM itself is in no flash file; what it does is read from its callers, Nokia's BB5 flash programs
 * (the secondary boot RAPUv11_2nd.fg and the flash algorithm RAPUv11_XSR17_alg.fg), and from Phoenix's PC side.
 *
 * USB is carried at the level of endpoint-0 control transfers over a chardev (no USB controller model: both
 * programs do their USB through the ROM's routines [V: veneers to 0xfffd120f/0x1211/0x1215]). Framing, PC to
 * phone: u16 LE length, then the 8-byte setup packet and the OUT data; phone to PC: u16 LE length, then a status
 * byte (0 = done, 1 = stall) and the IN data.
 *
 * ROM stage (until a secondary boot runs), answered here [V requests: Phoenix's new boot-ROM dialect; I: answers]:
 *   0x59 (OUT) wait/sync; 0x56 (IN) configuration: TLVs {type, length, data}: 0x01 system ASIC id, 0x14 root key
 *   hash; 0x57 (OUT, 4 KB chunks, wValue 1 = more follows, 0 = last) the secondary boot, as it is to sit in SRAM at
 *   0x30000300 (its TOC: KEYS, SILO, PRIMAPP, ...) [I: what Phoenix puts in 0x57]. With "otp-rkh" the ROM checks
 *   KEYS against the OTP root key hash and their self-signature, and SILO's header signature and image hash (the
 *   N95's BB5 rules, which the files follow [V]); then it writes the boot info and starts SILO + 0x3d0 (Thumb) [V
 *   entry code; I: the ROM's rule].
 * After that every request goes to the program's USB callback, from inside its own usb_poll calls (both programs
 * poll [V]): event 1 (setup; 0 back = stall), for OUT 3 (buffer) and 4 (maximum length), then 2 (done; an IN's
 * data is what the callback hands to usb_send).
 * Security service 0xfffd1209 function 6 [V: the 2nd's command FB, FUN_30001720]: verify the image whose header
 * is at r2 with the KEYS the 2nd came with, and start it at header + [header + 0x148] (ARM) [V: the algorithm's
 * entry code there; I: the ROM's rule and its starting state].
 */

#define UR_H_WAIT  0xfffd9201u
#define UR_H_SEC   0xfffd9241u
#define UR_H_JUMP  0xfffd9281u
#define UR_H_SVC   0xfffd92c1u
#define UR_H_UINIT 0xfffd9301u
#define UR_H_UPOLL 0xfffd9341u
#define UR_H_UCB   0xfffd9381u
#define UR_H_URES  0xfffd93c1u
#define UR_H_USEND 0xfffd9401u
#define UR_H_U0B   0xfffd9441u
#define UR_H_U13   0xfffd9481u
#define UR_H_BOPEN 0xfffd94c1u      /* bulk mode: the algorithm's own USB media opened (see ur_bulk_patch) */
#define UR_H_BREAD 0xfffd9501u      /* its read(buf, len, cb, &status) */
#define UR_H_BWRITE 0xfffd9541u     /* its write(buf, len, cb, &status) */
#define UR_ROM     0xfffd1000u      /* tools/cmt/n8usbrom.S */
#define UR_DESC    0xfffd1800u      /* the transfer descriptor: 2 bytes, then the setup packet */
#define UR_2ND     0x30000300u      /* where the secondary boot sits [V: its own addresses] */
#define UR_INFO    0x3003f000u      /* boot info list 1 (memories); list 0 (media) 0x1000 below [I: where] */
#define UR_MAXDATA 0x10000

static struct {
    bool on, open;
    CharFrontend chr;
    uint8_t rx[2 + 8 + UR_MAXDATA];
    uint32_t rx_len;
    /* the control transfer the program's callback is working on */
    bool pend;
    uint8_t setup[8];
    uint8_t data[UR_MAXDATA];
    uint32_t dlen, ptr, max;
    int step;                       /* 1 setup, 2 buffer, 3 length, 4 done, 5 IN probe (wValue 1) */
    bool nak;                       /* an IN found no data in this usb_poll call: retried at the next one */
    GByteArray *in;
    int stage;                      /* 0 ROM, 1 secondary boot, 2 algorithm (its own usb_init) */
    GByteArray *img;                /* 0x57 */
    uint32_t entry, jump, cb, keys;
    uint8_t asic[16];
    uint32_t asic_len;
    uint64_t n_in, n_out;
    /* bulk mode (transmission protocol 0x0100) */
    bool bulk;
    GByteArray *bin;                /* PC -> phone bytes not yet read by the algorithm */
    uint32_t bmsg_left;             /* bytes left of the message being read */
    GQueue *bout;                   /* phone -> PC transfers (GByteArray each) */
    bool rd_pend, in_pend;          /* a read of the algorithm / a PC bulk IN waiting */
    uint32_t rd_buf, rd_len, rd_st;
    uint16_t in_wlen;
    uint64_t b_in, b_out;
} ur;

static void ur_log(const char *fmt, ...) G_GNUC_PRINTF(1, 2);
static void ur_log(const char *fmt, ...)
{
    if (!cmt.log) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    fprintf(cmt.log, "USBROM ");
    vfprintf(cmt.log, fmt, ap);
    fputc('\n', cmt.log);
    va_end(ap);
    fflush(cmt.log);
}

static void ur_bulk_try(void);
static void ur_bulk_patch(void);

static void ur_reply(uint8_t status, const uint8_t *d, uint32_t n)
{
    if (!ur.open) {
        return;
    }
    uint8_t h[3] = { (n + 1) & 0xff, (n + 1) >> 8, status };
    qemu_chr_fe_write_all(&ur.chr, h, 3);
    if (n) {
        qemu_chr_fe_write_all(&ur.chr, d, n);
    }
    ur.n_out++;
}

/* the programs run with their MMU on and hand the ROM virtual addresses */
static void ur_vread(uint32_t va, void *buf, uint32_t n)
{
    if (!current_cpu || cpu_memory_rw_debug(current_cpu, va, buf, n, false)) {
        memset(buf, 0, n);
    }
}

static void ur_vwrite(uint32_t va, const void *buf, uint32_t n)
{
    if (current_cpu) {
        cpu_memory_rw_debug(current_cpu, va, (void *)buf, n, true);
    }
}

static uint16_t ur_wvalue(void) { return ur.setup[2] | ur.setup[3] << 8; }
static uint16_t ur_wlength(void) { return ur.setup[6] | ur.setup[7] << 8; }

/* the boot info the secondary boot reads through the word at 0x30000000 [V: FUN_30002be8, FUN_300016cc: a list of
   {type, offset to the next, values}, type 2 ends; type 4 = a memory {+8 size (must be > 0x7fffff), +0xc base
   0x10000000}, type 10 = the started image's TOC (the 2nd writes it before starting the algorithm); the list
   0x1000 below is the 2nd's own (FUN_300017ec writes it)] [I: where the ROM puts it] */
static void ur_boot_info(void)
{
    const uint32_t l1[] = { 4, 0x18, 0x10000000, 0x10000000, 0, 0, 10, 0x10, 0, 0, 2, 8 };
    uint32_t p = UR_INFO;
    address_space_write(&address_space_memory, 0x30000000, MEMTXATTRS_UNSPECIFIED, &p, 4);
    address_space_write(&address_space_memory, UR_INFO, MEMTXATTRS_UNSPECIFIED, l1, sizeof l1);
}

/* the end of 0x57: check and place the secondary boot; false = refused (the ROM would not start it) */
static bool ur_load_2nd(const char **why)
{
    const uint8_t *img = ur.img->data;
    uint32_t n = ur.img->len;
    uint64_t silo, keys;
    uint32_t slen, klen;
    /* over USB the ROM starts the TOC entry "ULO" (the PC renames "SILO" so [V: Phoenix FUN_1000b4bb]; I: the
       ROM's lookup by that name) */
    if (n < 0x400 || n > 0x3c000 || !toc_area(img, n, 0, "ULO", &silo, &slen) ||
        !toc_area(img, n, 0, "KEYS", &keys, &klen)) {
        *why = "no TOC with KEYS and ULO (a USB loader)";
        return false;
    }
    if (otp.on) {
        const uint8_t *mods[8];
        int nk = keys_check(img, n, 0, mods, why);
        if (!nk || !image_check(img, n, silo, mods, nk, why)) {
            return false;
        }
        *why = "KEYS and SILO verify";
    } else {
        *why = "not checked (no otp-rkh)";
    }
    /* the boot media: the 2nd finds "BOOT_MEDIA" in its image and takes the next character as a digit (1 = USB,
       2 = the word FIFO at 0x20024600) [V: FUN_300017be, FUN_30000e18]; the PC sets it (Phoenix FUN_1000b4bb
       writes '1' over the file's 'X') [V]. Left 'X', the 2nd reads media 0x28, opens none and panics (media.c line
       0x101) as on a real N8 */
    address_space_write(&address_space_memory, UR_2ND, MEMTXATTRS_UNSPECIFIED, img, n);
    ur_boot_info();
    ur.keys = UR_2ND + keys;
    ur.entry = (UR_2ND + silo + 0x3d0) | 1;
    return true;
}

/* a request while no program runs: the ROM's own */
static void ur_rom_request(void)
{
    uint8_t req = ur.setup[1];
    if (req == 0x59) {
        ur_log("ROM 0x59 wait: ok");
        ur_reply(0, NULL, 0);
    } else if (req == 0x56) {
        /* the configuration as a real N8's boot ROM sends it [V layout: RM-596, 2026-11-26]: a frame 0x60, n,
           n x {type, length, ASIC index, value}, checksum. Type 0x01 = the system ASIC id (12 bytes of chip info, then
           a chip-list entry "60 0c" + the chip id), 0x02 = the EM ASIC ids, 0x14 = the root key hash. The real one
           also has 0x12 (a per-phone public id), 0x13 and 0x15: left out here [I: their use] */
        static const uint8_t info[12] = { 0, 0, 0, 3, 0, 0, 2, 0x26, 0, 1, 0, 7 };
        uint8_t a[96];
        uint32_t k = 2, n = 0;
        a[0] = 0x60;
        a[k++] = 0x01;
        a[k++] = 1 + 12 + 2 + ur.asic_len;
        a[k++] = 0;
        memcpy(a + k, info, 12);
        k += 12;
        a[k++] = 0x60;
        a[k++] = 0x0c;
        memcpy(a + k, ur.asic, ur.asic_len);
        k += ur.asic_len;
        n++;
        for (int e = 0; e < 2; e++) {
            const uint8_t em[7] = { 0x02, 5, 0, 0, 0, 0x0c, e ? 0x30 : 0x35 };
            memcpy(a + k, em, sizeof em);
            k += sizeof em;
            n++;
        }
        if (otp.on) {
            a[k++] = 0x14;
            a[k++] = 17;
            a[k++] = 0;
            memcpy(a + k, otp.rkh, 16);
            k += 16;
            n++;
        }
        a[1] = n;
        uint8_t sum = 0;
        for (uint32_t i = 1; i < k; i++) {
            sum += a[i];
        }
        a[k++] = 0xff - sum;
        ur_log("ROM 0x56 configuration: %u bytes", k);
        ur_reply(0, a, MIN(k, ur_wlength()));
    } else if (req == 0x57) {
        if (ur.entry) {
            ur_log("ROM 0x57 after the secondary boot started: stall");
            ur_reply(1, NULL, 0);
            return;
        }
        g_byte_array_append(ur.img, ur.data, ur.dlen);
        if (ur_wvalue()) {
            ur_reply(0, NULL, 0);
            return;
        }
        const char *why = "";
        bool ok = ur_load_2nd(&why);
        ur_log("ROM 0x57 secondary boot, %u bytes: %s%s", ur.img->len, ok ? "started, " : "REFUSED: ", why);
        if (ok) {
            ur_log("ROM starts the secondary boot at %08x", ur.entry);
            ur.stage = 1;
        }
        g_byte_array_set_size(ur.img, 0);
        ur_reply(ok ? 0 : 1, NULL, 0);
    } else {
        ur_log("ROM request 0x%02x (type %02x): not modelled, stall", req, ur.setup[0]);
        ur_reply(1, NULL, 0);
    }
}

static int ur_can_receive(void *opaque)
{
    return sizeof ur.rx - ur.rx_len;
}

static void ur_receive(void *opaque, const uint8_t *buf, int size)
{
    memcpy(ur.rx + ur.rx_len, buf, size);
    ur.rx_len += size;
    while (ur.rx_len >= 2) {
        uint32_t n = ur.rx[0] | ur.rx[1] << 8;
        if (n < 8 || n > 8 + UR_MAXDATA) {
            ur_log("PC frame of %u bytes: stream reset", n);
            ur.rx_len = 0;
            return;
        }
        if (ur.rx_len < 2 + n) {
            return;
        }
        ur.n_in++;
        if (ur.rx[2] == 0x22 || ur.rx[2] == 0xa2) {
            /* bulk OUT 0x01 / IN 0x81 (nokia_flash transport/bulk.zig: pseudo setup packets 0x22 / 0xA2) */
            if (!ur.bulk) {
                ur_log("PC bulk %s before bulk mode: stall", ur.rx[2] == 0x22 ? "OUT" : "IN");
                ur_reply(1, NULL, 0);
            } else if (ur.rx[2] == 0x22) {
                g_byte_array_append(ur.bin, ur.rx + 10, n - 8);
                ur_reply(0, NULL, 0);
                ur_bulk_try();
            } else {
                ur.in_pend = true;
                ur.in_wlen = ur.rx[8] | ur.rx[9] << 8;
                ur_bulk_try();
            }
        } else if (ur.pend) {
            ur_log("PC request while one is pending: dropped");
        } else {
            memcpy(ur.setup, ur.rx + 2, 8);
            ur.dlen = n - 8;
            memcpy(ur.data, ur.rx + 10, ur.dlen);
            if (ur.stage == 0) {
                ur_rom_request();
            } else {
                char hx[3 * 16 + 1] = "";
                for (uint32_t i = 0; i < MIN(ur.dlen, 16u); i++) {
                    snprintf(hx + 2 * i, 3, "%02x", ur.data[i]);
                }
                ur_log("PC %s 0x%02x wValue %u wLength %u%s%s", ur.setup[0] & 0x80 ? "IN" : "OUT", ur.setup[1],
                       ur_wvalue(), ur_wlength(), ur.dlen ? ": " : "", hx);
                ur.pend = true;
                ur.step = 1;
                g_byte_array_set_size(ur.in, 0);
            }
        }
        memmove(ur.rx, ur.rx + 2 + n, ur.rx_len - 2 - n);
        ur.rx_len -= 2 + n;
    }
}

static void ur_event(void *opaque, QEMUChrEvent ev)
{
    if (ev == CHR_EVENT_OPENED) {
        ur.open = true;
        ur.rx_len = 0;
        ur_log("PC connected");
    } else if (ev == CHR_EVENT_CLOSED) {
        ur.open = false;
        ur_log("PC disconnected (in %" PRIu64 ", out %" PRIu64 "; bulk reads %" PRIu64 ", writes %" PRIu64 ")", ur.n_in,
               ur.n_out, ur.b_in, ur.b_out);
    }
}

/* function 6 of the security service: verify and start an image (the algorithm) */
static uint32_t ur_sec_start(uint32_t hdr, const char **why)
{
    uint8_t keys[0x580], h[0x400];
    address_space_read(&address_space_memory, ur.keys, MEMTXATTRS_UNSPECIFIED, keys, sizeof keys);
    ur_vread(hdr, h, sizeof h);
    uint32_t last = ldl_le_p(h + 0x20), entry = ldl_le_p(h + 0x148);
    if (otp.on) {
        const uint8_t *mods[8];
        int nk = 0;
        for (uint32_t o = 0; o + 136 <= 0x400 && nk < 8; o += 4) {
            static const uint8_t exp3[8] = { 3, 0, 0, 0, 0, 0, 0x40, 0 };
            if (!memcmp(keys + o, exp3, 8)) {
                mods[nk++] = keys + o + 8;
            }
        }
        if (last < 0x400 || last > 0x400000) {
            *why = "FAIL (image bounds)";
            return 0;
        }
        g_autofree uint8_t *img = g_malloc(last + 1);
        ur_vread(hdr, img, last + 1);
        if (!nk || !image_check(img, last + 1, 0, mods, nk, why)) {
            return 0;
        }
    }
    *why = otp.on ? "verified, started" : "not checked, started";
    ur.jump = hdr + entry;
    ur_bulk_patch();
    return 1;
}

/* SMC from the algorithm: the ROM's secure call [V: the algorithm's client FUN_1001f580: r4 = the 16-byte service
   id, r5 = the argument block, both physical (translated with ROM entry 0x120b); after the SMC r4 = 1 means done
   with the result in r0 (2: retry with the MMU off, 3/5: wait, 4: run a normal-world function and come back)].
   The services themselves are the secure side's (PAs on the phone's keys); each is answered here as far as known */
extern bool (*arm_smc_board_hook)(ARMCPU *cpu);
static bool ur_smc(ARMCPU *cpu)
{
    CPUARMState *env = &cpu->env;
    uint8_t id[16] = { 0 };
    uint32_t a[8] = { 0 };
    address_space_read(&address_space_memory, env->regs[4], MEMTXATTRS_UNSPECIFIED, id, sizeof id);
    address_space_read(&address_space_memory, env->regs[5], MEMTXATTRS_UNSPECIFIED, a, sizeof a);
    unsigned fn = id[14] | id[15] << 8;
    uint32_t ret = 1;
    const char *what = "not modelled: OK (1) [I]";
    char pa[64] = "";
    if (fn == 0x12 && a[3] && a[4]) {
        /* run a protected application {0x1f, PA image, 0, in, out} [V: the algorithm's PA_SWD calls FUN_1001f12e,
           FUN_1001f190; the N8 ISASW's PA calls have the same form]: in + 2 = the command; out[0] = the PA status,
           which must be 1 like the HAL status in r0 (FUN_10011db6). The PAs (PASUBTOC: PA_LABEL, PA_LABEL2, PA_SWD,
           PA_MODEM) run on the secure side on the phone's keys; here every command answers status 1 with no data
           [I: what each command returns] */
        uint8_t in[8] = { 0 };
        uint32_t one = 1;
        address_space_read(&address_space_memory, a[3], MEMTXATTRS_UNSPECIFIED, in, sizeof in);
        address_space_write(&address_space_memory, a[4], MEMTXATTRS_UNSPECIFIED, &one, 4);
        snprintf(pa, sizeof pa, " PA image %08x command 0x%02x in=%02x%02x%02x%02x%02x%02x%02x%02x", a[1], in[2],
                 in[0], in[1], in[2], in[3], in[4], in[5], in[6], in[7]);
        what = "PA status 1 (OK), no data [I]";
    }
    ur_log("SMC secure call fn=0x%02x id=%02x%02x%02x%02x... args@%08x: %08x %08x %08x %08x %08x %08x %08x %08x%s "
           "-> r0=%u, done (%s)", fn, id[0], id[1], id[2], id[3], env->regs[5], a[0], a[1], a[2], a[3], a[4], a[5],
           a[6], a[7], pa, ret, what);
    env->regs[0] = ret;
    env->regs[4] = 1;
    return true;
}


/* ---- bulk mode (transmission protocol 0x0100) [hack H-n8-usbrom: the algorithm's USB driver stood in for] ----
   After 'Y' {54: 01 00 00 00} the algorithm closes the ROM's USB (0xfffd1213) and opens its own USB device stack,
   which drives the RAPU USB controller directly (media type 3, FUN_10016078 in Phoenix's build) [V: Ghidra]. That
   controller is not modelled; instead its media_open is replaced by a stub that hands out a media handle whose read
   (+4) and write (+8) are host hooks carrying the bulk endpoints over this chardev. Everything above the media (the
   algorithm's pipe and router: message framing, acks, the flash commands) runs as is. The handle contract [V:
   FUN_10013964/FUN_100139a6, the default callback 0x1001395f stores the transfer's result in *status]: read/write
   (buf, len, cb, &status) return at once; the caller spins while *status is 1 (read) / 2 (write); 0 = done. A read
   gets the next PC message (its BE32 length at byte 0) up to len bytes. */
static void ur_mem_rw(uint32_t va, void *buf, uint32_t n, bool w)
{
    CPUState *cpu = current_cpu ? current_cpu : first_cpu;
    if (cpu_memory_rw_debug(cpu, va, buf, n, w) && !w) {
        memset(buf, 0, n);
    }
}

static void ur_bulk_try(void)
{
    if (ur.rd_pend) {
        if (!ur.bmsg_left && ur.bin->len >= 4) {
            ur.bmsg_left = ldl_be_p(ur.bin->data);
            if (ur.bmsg_left < 4) {
                ur_log("bulk: PC message length %u: stream reset", ur.bmsg_left);
                ur.bmsg_left = 0;
                g_byte_array_set_size(ur.bin, 0);
            }
        }
        uint32_t n = MIN(ur.rd_len, ur.bmsg_left);
        if (n && ur.bin->len >= n) {
            uint8_t z = 0;
            ur_mem_rw(ur.rd_buf, ur.bin->data, n, true);
            g_byte_array_remove_range(ur.bin, 0, n);
            ur.bmsg_left -= n;
            ur.rd_pend = false;
            ur_mem_rw(ur.rd_st, &z, 1, true);
            ur.b_in++;
        }
    }
    if (ur.in_pend && !g_queue_is_empty(ur.bout)) {
        GByteArray *t = g_queue_peek_head(ur.bout);
        uint32_t n = MIN(t->len, ur.in_wlen);
        ur.in_pend = false;
        ur_reply(0, t->data, n);
        g_byte_array_remove_range(t, 0, n);
        if (!t->len) {
            g_byte_array_free(g_queue_pop_head(ur.bout), true);
        }
    }
}

/* at the algorithm's start (security function 6): its own USB media open becomes "ldr r3, [pc]; bx r3; .word
   UR_H_BOPEN", if the code is the build we know [V bytes: Phoenix's RAPUv11_XSR17_alg.fg as sent to a real N8] */
static void ur_bulk_patch(void)
{
    static const uint8_t open3[8] = { 0xf8, 0xb5, 0x00, 0x24, 0x06, 0x46, 0x80, 0x48 };
    uint8_t cur[8];
    uint32_t hptr = 0;
    address_space_read(&address_space_memory, 0x10016078, MEMTXATTRS_UNSPECIFIED, cur, 8);
    address_space_read(&address_space_memory, 0x10016278, MEMTXATTRS_UNSPECIFIED, &hptr, 4);
    if (memcmp(cur, open3, 8) || hptr != 0x10043928) {
        ur_log("bulk mode: not this algorithm build (media 3 open not found): bulk not available");
        return;
    }
    const uint8_t stub[8] = { 0x00, 0x4b, 0x18, 0x47, UR_H_BOPEN & 0xff, UR_H_BOPEN >> 8 & 0xff,
                              UR_H_BOPEN >> 16 & 0xff, UR_H_BOPEN >> 24 };
    address_space_write(&address_space_memory, 0x10016078, MEMTXATTRS_UNSPECIFIED, stub, 8);
    ur_log("bulk mode: the algorithm's USB media (FUN_10016078) answered by the stand-in");
}

static uint32_t ur_bulk_open(uint32_t out)
{
    const uint32_t h = 0x1004392c;
    uint32_t fn[2] = { UR_H_BREAD, UR_H_BWRITE };
    uint8_t z = 0;
    ur_mem_rw(h, &z, 1, true);
    ur_mem_rw(h + 4, fn, 8, true);
    ur_mem_rw(out, (void *)&h, 4, true);
    ur.bulk = true;
    ur.bmsg_left = 0;
    ur.rd_pend = ur.in_pend = false;
    g_byte_array_set_size(ur.bin, 0);
    ur_log("bulk mode: media 3 opened (handle %08x): the PC's bulk OUT 0x01 / IN 0x81 from here", h);
    return 0;
}

/* the ROM's stubs; false = not ours (*entry may be rewritten to the plain service it stands for) */
static bool usbrom_call(uint32_t *entry, uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3, uint32_t *ret)
{
    if (!ur.on) {
        return false;
    }
    *ret = 0;
    switch (*entry) {
    case UR_H_WAIT:
        *ret = ur.entry;
        return true;
    case UR_H_SEC: {
        uint8_t id[16];
        ur_vread(r0, id, sizeof id);
        if ((id[14] | id[15] << 8) == 6) {
            const char *why = "";
            *ret = ur_sec_start(r2, &why);
            ur_log("security function 6 (verify and start the image at %08x): %s%s", r2, *ret ? "" : "REFUSED ",
                   why);
            if (*ret) {
                ur_log("starts %08x (ARM)", ur.jump);
            }
            return true;
        }
        *entry = 0xfffd1209;
        return false;
    }
    case UR_H_JUMP:
        *ret = ur.jump;
        ur.jump = 0;
        return true;
    case UR_H_SVC:
        *entry = 0xfffd120d;
        return false;
    case UR_H_UINIT:
        ur.cb = r0;
        if (ur.stage == 1 && r0 != 0x30001425) {
            ur.stage = 2;
        }
        ur_log("usb_init callback %08x (%s)", r0, ur.stage == 2 ? "the algorithm" : "the secondary boot");
        return true;
    case UR_H_UCB:
        *ret = ur.cb;
        return true;
    case UR_H_UPOLL: {
        if (!ur.pend || ur.nak) {
            ur.nak = false;
            *ret = 0xffffffffu;
            return true;
        }
        uint8_t d[10] = { 0, 0 };
        memcpy(d + 2, ur.setup, 8);
        if (ur.step == 5) {
            d[4] = 1;                   /* the probe: wValue 1 ("more follows") changes no transfer state */
            d[5] = 0;
        }
        memcpy(bootrom_mem + (UR_DESC - BOOTROM_BASE), d, sizeof d);
        *ret = ur.step == 1 ? 1 : ur.step == 2 ? 3 : ur.step == 3 ? 4 : 2;
        return true;
    }
    case UR_H_URES: {
        bool in = ur.setup[0] & 0x80;
        if (ur.step == 1) {
            if (!r0) {
                ur_log("request 0x%02x (type %02x): the program does not take it, stall", ur.setup[1], ur.setup[0]);
                ur.pend = false;
                ur_reply(1, NULL, 0);
            } else {
                /* an IN to the algorithm: on USB the ROM NAKs the data stage until the program has data and the
                   host retries. Bug fixed (2026-11-26): every IN went to the callback at once; with wValue 0 it ended
                   the algorithm's receive and the algorithm ran the frame still in its buffer again (each answer poll
                   after 'P' 3C formatted the whole OneNAND once more). So it is offered first with wValue 1 [V: the
                   algorithm's callback then only calls usb_send when it is sending, and changes no state]; only when
                   usb_send came is it delivered for real (the 2nd ignores wValue: delivered at once, as before) */
                ur.step = !in ? 2 : ur.stage == 2 ? 5 : 4;
                g_byte_array_set_size(ur.in, 0);
            }
        } else if (ur.step == 2) {
            ur.ptr = r0;
            ur.step = 3;
        } else if (ur.step == 3) {
            ur.max = r0;
            uint32_t n = MIN(ur.dlen, ur.max);
            if (n < ur.dlen) {
                ur_log("OUT 0x%02x: %u bytes, the program takes %u", ur.setup[1], ur.dlen, ur.max);
            }
            ur_vwrite(ur.ptr, ur.data, n);
            ur.step = 4;
        } else if (ur.step == 5) {
            if (ur.in->len) {
                g_byte_array_set_size(ur.in, 0);
                ur.step = 4;            /* data ready: the real done event (its usb_send gives the data again) */
            } else {
                ur.step = 1;            /* NAK: again at the program's next usb_poll */
                ur.nak = true;
            }
        } else {
            ur.pend = false;
            if (in) {
                ur_reply(0, ur.in->data, MIN(ur.in->len, ur_wlength()));
            } else {
                ur_reply(0, NULL, 0);
            }
        }
        return true;
    }
    case UR_H_USEND: {
        uint32_t n = MIN(r1, UR_MAXDATA);
        g_autofree uint8_t *b = g_malloc(n);
        ur_vread(r0, b, n);
        g_byte_array_append(ur.in, b, n);
        *ret = 0;
        return true;
    }
    case UR_H_U0B: {
        /* virtual -> physical [V: the algorithm's DMA driver FUN_1001dac2 and its secure-call client use the result
           as the physical address of a buffer] */
        TranslateForDebugResult t;
        *ret = current_cpu && cpu_translate_for_debug(current_cpu, r0, &t) ? (uint32_t)t.physaddr : r0;
        return true;
    }
    case UR_H_U13:
        /* the close of the ROM's USB [I: Ghidra, FUN_1001408c: wait, 0x1213(0x0c), wait; the PC sees the device go] */
        ur_log("ROM entry 0xfffd1213 (close the ROM's USB): r0=%08x -> 0", r0);
        return true;
    case UR_H_BOPEN:
        *ret = ur_bulk_open(r0);
        return true;
    case UR_H_BREAD:
        if (r2 != 0x1001395f) {
            ur_log("bulk read with callback %08x (not the default): status written directly", r2);
        }
        ur.rd_buf = r0;
        ur.rd_len = r1;
        ur.rd_st = r3;
        ur.rd_pend = true;
        ur_bulk_try();
        return true;
    case UR_H_BWRITE: {
        uint8_t z = 0;
        GByteArray *t = g_byte_array_sized_new(r1);
        g_byte_array_set_size(t, r1);
        ur_mem_rw(r0, t->data, r1, false);
        g_queue_push_tail(ur.bout, t);
        ur.b_out++;
        ur_mem_rw(r3, &z, 1, true);
        ur_bulk_try();
        return true;
    }
    }
    return false;
}

/* map "usbrom CHARDEV FILE [ASICID-hex]" */
static void usbrom_install(MemoryRegion *sysmem, const char *chr, const char *file, const char *asic, int line)
{
    g_autofree char *rom = NULL;
    gsize len = 0;
    GError *err = NULL;
    if (!g_file_get_contents(file, &rom, &len, &err) || len > 0x800) {
        error_report("n95-cmt: map line %d: usbrom %s: %s", line, file, err ? err->message : "over 2 KB");
        exit(1);
    }
    Chardev *c = qemu_chr_find(chr);
    if (!c) {
        error_report("n95-cmt: map line %d: usbrom: no chardev '%s'", line, chr);
        exit(1);
    }
    bootrom_region(sysmem);
    memcpy(bootrom_mem + (UR_ROM - BOOTROM_BASE), rom, len);
    bootrom_take(UR_ROM - BOOTROM_BASE, 0x800 + 0x20);       /* the program and the descriptor */
    static const uint32_t stubs[] = { UR_H_WAIT, UR_H_SEC, UR_H_JUMP, UR_H_SVC, UR_H_UINIT, UR_H_UPOLL, UR_H_UCB,
                                      UR_H_URES, UR_H_USEND, UR_H_U0B, UR_H_U13, UR_H_BOPEN,
                                      UR_H_BREAD, UR_H_BWRITE };
    for (size_t i = 0; i < ARRAY_SIZE(stubs); i++) {
        bootrom_install(sysmem, stubs[i]);
    }
    const char *a = asic ? asic : "19210203 1104";     /* a real N8: revision 02 03 [V] */
    ur.asic_len = 0;
    for (const char *p = a; *p && ur.asic_len < sizeof ur.asic; p++) {
        if (g_ascii_isxdigit(p[0]) && g_ascii_isxdigit(p[1])) {
            ur.asic[ur.asic_len++] = g_ascii_xdigit_value(p[0]) << 4 | g_ascii_xdigit_value(p[1]);
            p++;
        }
    }
    ur.in = g_byte_array_new();
    ur.img = g_byte_array_new();
    ur.bin = g_byte_array_new();
    ur.bout = g_queue_new();
    qemu_chr_fe_init(&ur.chr, c, &error_fatal);
    qemu_chr_fe_set_handlers(&ur.chr, ur_can_receive, ur_receive, ur_event, NULL, NULL, NULL, true);
    ur.on = true;
    arm_smc_board_hook = ur_smc;
    cmt_entry = UR_ROM | 1;
}
